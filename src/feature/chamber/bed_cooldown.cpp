#include "bed_cooldown.hpp"

#include <config_store/store_instance.hpp>
#include <feature/chamber_filtration/chamber_filtration.hpp>
#include <feature/print_status_message/print_status_message_mgr.hpp>
#include <marlin_server.hpp>
#include <module/temperature.h>
#include <option/has_dwarf.h>
#include <option/has_power_panic.h>
#include <option/has_remote_bed.h>
#include <timing.h>
#include <xl_enclosure.hpp>

#if HAS_POWER_PANIC()
    #include <power_panic.hpp>
#endif

namespace buddy {

namespace {

    /// The checks that need not run every cycle, and the status refresh
    constexpr uint32_t update_interval_ms = 1000;

    bool enclosure_heating_enabled() {
        return config_store().xl_enclosure_bed_heating.get() && xl_enclosure.is_active();
    }

    bool board_overheat_warning() {
        return marlin_server::is_warning_active(WarningType::BuddyMCUMaxTemp)
#if HAS_DWARF()
            || marlin_server::is_warning_active(WarningType::DwarfMCUMaxTemp)
#endif
#if HAS_REMOTE_BED()
            || marlin_server::is_warning_active(WarningType::BedMCUMaxTemp)
#endif
            ;
    }

    void show_status(const BedCooldownRamp &ramp, uint32_t elapsed_s) {
        print_status_message().set_background<PrintStatusMessage::bed_cooldown>({
            .progress = { .current = thermalManager.degBed(), .target = BedCooldownRamp::end_temperature },
            .minutes_left = ramp.minutes_left(elapsed_s),
        });
    }

    /// Not a function-local static, whose guarded initialization could block: the power-fail interrupt reads is_active()
    constinit BedCooldown instance;

} // namespace

BedCooldown &bed_cooldown() {
    return instance;
}

BedCooldown::Run::Run(const BedCooldownRamp &ramp, uint32_t start_ms)
    : ramp(ramp)
    , start_ms(start_ms)
    , last_update_ms(start_ms)
    , own_target(ramp.bed_target(0)) {
}

BedCooldown::Run::~Run() {
    if (safety_timer_blocker_.has_value()) {
        chamber_filtration().set_post_print_hold(false);
    }
}

void BedCooldown::Run::take_holds() {
    if (safety_timer_blocker_.has_value()) {
        return;
    }
    safety_timer_blocker_.emplace();
    chamber_filtration().set_post_print_hold(true);
}

void BedCooldown::take_holds_once_finishing() {
    // While the print still runs, its filtration, enclosure venting and nozzle safety timer stay as they are
    if (marlin_server::finishing_or_finished()) {
        run_->take_holds();
    }
}

bool BedCooldown::start(int16_t limit, uint8_t rate) {
    const int16_t bed_target = thermalManager.degTargetBed();
    const float bed_temperature = thermalManager.degBed();
    if (run_.has_value() || has_run_ || rate == 0 || !enclosure_heating_enabled() || !BedCooldownRamp::may_start(bed_target, bed_temperature)) {
        return false;
    }

    has_run_ = true;
    skip_requested_ = false;
    // Before the first target: a power loss from here on saves the bed as off
    active_ = true;

    const BedCooldownRamp ramp(BedCooldownRamp::start_temperature_for(limit, bed_target, bed_temperature), rate);
    run_.emplace(ramp, ticks_ms());
    take_holds_once_finishing();
    thermalManager.set_target_bed_without_activity(run_->own_target);
    show_status(ramp, 0);
    return true;
}

void BedCooldown::step(bool print_state_allows) {
    if (!run_.has_value()) {
        return;
    }

#if HAS_POWER_PANIC()
    // The power panic handling owns the heaters from the moment the power fails
    if (power_panic::panic_is_active()) {
        return;
    }
#endif

    if (BedCooldownRamp::is_overridden(thermalManager.degTargetBed(), run_->own_target)) {
        end(Bed::leave);
        return;
    }

    if (!print_state_allows || skip_requested_) {
        end(Bed::off);
        return;
    }

    // Every cycle: the marlin cycle steps the cool-down before the filtration, so the hold is in place for its first finishing step
    take_holds_once_finishing();

    const uint32_t now_ms = ticks_ms();
    if (ticks_diff(now_ms, run_->last_update_ms) < static_cast<int32_t>(update_interval_ms)) {
        return;
    }
    run_->last_update_ms = now_ms;

    if (!enclosure_heating_enabled() || board_overheat_warning()) {
        end(Bed::off);
        return;
    }

    const uint32_t elapsed_s = static_cast<uint32_t>(ticks_diff(now_ms, run_->start_ms)) / 1000;
    const auto target = run_->ramp.next_target(elapsed_s, thermalManager.degBed());
    if (!target.has_value()) {
        end(Bed::off);
        return;
    }

    if (*target != run_->own_target) {
        run_->own_target = *target;
        thermalManager.set_target_bed_without_activity(*target);
    }
    show_status(run_->ramp, elapsed_s);
}

void BedCooldown::release_bed() {
    if (run_.has_value()) {
        end(Bed::leave);
    }
}

void BedCooldown::end(Bed bed) {
    if (bed == Bed::off) {
        thermalManager.set_target_bed_without_activity(0);
    }
    run_.reset();
    print_status_message().clear_background();
    // Last: a power loss until here still saves the bed as off
    active_ = false;
}

} // namespace buddy
