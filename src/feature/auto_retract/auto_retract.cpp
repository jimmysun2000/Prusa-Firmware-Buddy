#include "auto_retract.hpp"

#include <config_store/store_instance.hpp>
#include <feature/ramming/standard_ramming_sequence.hpp>
#include <module/planner.h>
#include <raii/auto_restore.hpp>
#include <feature/gcode_exception/gcode_exception.hpp>
#include <feature/filament_sensor/filament_sensors_handler.hpp>
#include <logging/log.hpp>
#include <feature/print_status_message/print_status_message_guard.hpp>
#include <marlin_server.hpp>
#include <feature/prusa/e-stall_detector.h>
#include <mapi/motion.hpp>
#include <mapi/parking.hpp>
#include <mapi/feedrates/standard_feedrates.hpp>
#include <gcode/temperature/M104_M109.hpp>
#include <module/raii/include/raii/scope_guard.hpp>
#include <feature/safety_timer/safety_timer.hpp>

#include <option/has_mmu2.h>
#include <option/has_switchable_auto_retract.h>
#include <bsod/bsod.h>
#if HAS_MMU2()
    #include <Marlin/src/feature/prusa/MMU2/mmu2_mk4.h>
#endif
#if HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    #include <module/prusa/toolchanger.h>
    #include <module/tool_change.h>
#endif
#if PRINTER_IS_PRUSA_XL()
    #include <module/stepper.h>
    #include <feature/filament_tracker/filament_tracker.hpp>
    #include <power_panic.hpp>
#endif

LOG_COMPONENT_REF(MarlinServer);

using namespace buddy;
using namespace auto_retract_detail;

// If the STANDARD_RETRACT_LENGTH would get over full_retract_distance, it would start being considered rammed for cold unload
// We don't want that to happen, for cold unload, a proper ramming should be done
static_assert(!AutoRetract::supports_cold_unload || STANDARD_RETRACT_LENGTH < AutoRetract::full_retract_distance);

#if PRINTER_IS_PRUSA_XL()
// The quick retract leaves an unshaped tip, so it must not count as retracted
static_assert(AutoRetract::no_ramming_retract_distance < AutoRetract::full_retract_distance);

namespace {

/// @returns whether a stop has dropped moves since @p throw_count_before was taken, even one already over
bool stopped_since(uint32_t throw_count_before) {
    return gcode_exceptions().is_unwinding() || gcode_exceptions().throw_count() != throw_count_before;
}

/// Extruder position [steps] as far as the steppers really got; a stop leaves it where the extruder stopped
int32_t extruder_steps() {
    return stepper.position(E_AXIS_N(active_extruder));
}

/// Extruder distance [mm] the planner has counted but the steppers have not run.
/// It grows by every extruder move the planner drops, such as when the nozzle is too cold to extrude.
float unrun_extruder_mm() {
    return planner.position_float.e - extruder_steps() * planner.mm_per_step[E_AXIS_N(active_extruder)];
}

/// @returns whether the planner dropped extruder moves since @p unrun_before was taken with unrun_extruder_mm();
///   valid only while nothing sets the extruder position
bool extruder_moves_dropped_since(float unrun_before) {
    // Rounding to whole steps stays within hundredths of a millimetre
    return std::abs(unrun_extruder_mm() - unrun_before) > 1.0f;
}

/// @returns whether the nozzle of @p tool is, or is about to get, too cold to move the filament,
///   whether cold extrusion happens to be allowed or not
bool too_cold_to_extrude(PhysicalToolIndex tool) {
    // No filament can be set to a nozzle temperature below EXTRUDE_MINTEMP, so M302 cannot lower this
    const int16_t min_temp = std::max<int16_t>(thermalManager.extrude_min_temp, EXTRUDE_MINTEMP);
    const Hotend &hotend = Hotend::for_tool(tool);
    const auto temp = hotend.nozzle_temp();
    // A lowered target ends the heat-up wait at once, while the nozzle may still be hot; it then cools during the strokes
    return !temp.has_value() || *temp < min_temp || hotend.nozzle_target_temp() < min_temp;
}

} // namespace
#endif

AutoRetract &buddy::auto_retract() {
    static AutoRetract instance;
    return instance;
}

AutoRetract::AutoRetract() {
    for (auto tool : PhysicalToolIndex::all()) {
        const auto dist = config_store().get_filament_retracted_distance(tool);
        retracted_hotends_bitset_.set(tool.to_raw(), dist.value_or(0.0f) > 0.0f);
        known_hotends_bitset_.set(tool.to_raw(), dist.has_value());
    }
}
bool AutoRetract::will_deretract(ToolVariant tool) const {
    return match(
        tool, //
        [this](PhysicalToolIndex physical_tool) -> bool { return retracted_hotends_bitset_.test(physical_tool.to_raw()); }, //
        [](NoTool) -> bool { return false; } //
    );
}

bool AutoRetract::is_fully_retracted(ToolVariant tool) const {
    const auto dist = retracted_distance(tool);
    return dist.has_value() && dist.value() >= full_retract_distance;
}

std::optional<float> AutoRetract::retracted_distance(ToolVariant tool) const {
    return match(
        tool, //
        [](PhysicalToolIndex physical_tool) -> std::optional<float> { return config_store().get_filament_retracted_distance(physical_tool); }, //
        [](NoTool) -> std::optional<float> { return std::nullopt; } //
    );
}
bool AutoRetract::can_cold_unload([[maybe_unused]] PhysicalToolIndex physical_tool) const {
    if constexpr (supports_cold_unload) {
        return is_fully_retracted(physical_tool);
    } else {
        return false;
    }
}

void AutoRetract::set_retracted_distance(PhysicalToolIndex tool, std::optional<float> dist) {
    if (!dist.has_value() && !known_hotends_bitset_.test(tool.to_raw())) {
        // To reduce mutex locking
        return;
    }
    known_hotends_bitset_.set(tool.to_raw(), dist.has_value());
    retracted_hotends_bitset_.set(tool.to_raw(), dist.value_or(0.0f) > 0.0f);
    config_store().set_filament_retracted_distance(tool, dist);
}

void AutoRetract::maybe_retract_from_nozzle(const RetractFromNozzleParams &params) {
    if (gcode_exceptions().is_unwinding()) {
        return;
    }

    const auto maybe_tool = VirtualToolIndex::currently_selected();
    if (std::holds_alternative<NoTool>(maybe_tool)) {
        return;
    }
    const auto virtual_tool = std::get<VirtualToolIndex>(maybe_tool);
    const auto physical_tool = virtual_tool.to_physical();

    // Is already retracted -> exit
    if (is_fully_retracted(physical_tool)) {
        return;
    }

#if HAS_SWITCHABLE_AUTO_RETRACT()
    // Do not auto retract when disabled globally
    if (!config_store().auto_retract_enabled.get()) {
        return;
    }
#endif

    const auto filament_parameters = FilamentType::for_tool_heuristic(virtual_tool).parameters();

    // Do not auto retract flexible filaments, they might get tangled in the extruder (BFW-6953)
    if (filament_parameters.is_flexible) {
        return;
    }

#if PRINTER_IS_PRUSA_XL()
    const uint32_t throw_count_before = gcode_exceptions().throw_count();
#endif

    PrintStatusMessageGuard psm_guard;
    psm_guard.update<PrintStatusMessage::Type::auto_retracting>({});

    Hotend &hotend = Hotend::for_tool(physical_tool);

    safety_timer().reset_restore_nonblocking();

    // restore actual target temperature after autorectract
    const auto original_temp = hotend.nozzle_target_temp();

    // heat up the nozzle (especially important for INDX where nozzle can cool down before autoretract is finished)
    hotend.set_nozzle_target_temp(std::max(original_temp, filament_parameters.nozzle_temperature));
#if PRINTER_IS_PRUSA_XL()
    // Read back, the hotend limits the target
    const auto retract_temp = hotend.nozzle_target_temp();
#endif
    ScopeGuard temp_restorer([&]() {
#if PRINTER_IS_PRUSA_XL()
        // A target someone else set meanwhile, such as a nozzle switched off, is obeyed
        if (hotend.nozzle_target_temp() != retract_temp) {
            return;
        }
#endif
        hotend.set_nozzle_target_temp(original_temp);
    });
    thermalManager.wait_for_hotend(physical_tool, { .no_wait_for_cooling = true, .early_return_temperature = filament_parameters.nozzle_temperature });

#if HAS_WASTEBIN()
    if (params.park_over_wastebin) {
        mapi::home_if_needed_and_park(mapi::get_parking_position(mapi::ParkPosition::purge).without_z_move());
    }
#endif

    // Finish all pending movements so that the progress reporting is nice
    planner.synchronize();

#if PRINTER_IS_PRUSA_XL()
    // The heat-up wait also ends when something switches the nozzle off. The planner would then drop the strokes,
    // or with cold extrusion allowed pull on filament stuck in the nozzle. Nothing has moved, so the record stays.
    if (too_cold_to_extrude(physical_tool)) {
        log_warning(MarlinServer, "Auto retract: nozzle %u too cold, not retracting", physical_tool.to_raw());
        return;
    }
#endif

    // We might be retracted a bit, deretract to make sure the ramming sequence runs proper
    maybe_deretract_to_nozzle();

    const auto &sequence = standard_ramming_sequence(StandardRammingSequence::auto_retract, virtual_tool);
    [[maybe_unused]] bool ramming_completed = false;

#if PRINTER_IS_PRUSA_XL()
    // A deretract within the ramming would reset the extruder position
    const bool position_kept = !will_deretract(physical_tool);
    const int32_t start_steps = extruder_steps();
    const float unrun_before = unrun_extruder_mm();
    int32_t furthest_steps = start_steps;
    // The ramming first puts back what the tracker holds as retracted, so the filament fills the nozzle there
    const float filled_mm = filament_tracker().get_retracted_distance(physical_tool).value_or(0);
#endif
    {
        // No estall detection during the ramming; we may do so too fast sometimes
        // to the point where the motor skips, but we don't care, as it doesn't
        // damage the print.
        BlockEStallDetection estall_blocker;

        struct {
            uint32_t start_time;
            float progress_coef;
            const ProgressCallback &progress_callback;
        } progress_data {
            ticks_ms(),
            100.0f / sequence.duration_estimate_ms(),
            params.progress_callback
        };

#if PRINTER_IS_PRUSA_XL()
        Subscriber position_tracker(marlin_server::idle_publisher, [&furthest_steps] {
            furthest_steps = std::max(furthest_steps, extruder_steps());
        });
#endif
        Subscriber subscriber(marlin_server::idle_publisher, [&] {
            const float progress_0_100 = std::min((ticks_ms() - progress_data.start_time) * progress_data.progress_coef, 100.0f);
            psm_guard.update<PrintStatusMessage::Type::auto_retracting>({ progress_0_100 });
            if (progress_data.progress_callback) {
                progress_data.progress_callback(progress_0_100);
            }
        });
        ramming_completed = sequence.execute();
    }

#if PRINTER_IS_PRUSA_XL()
    // A stop drops the remaining moves, or all of them when it comes during the heat-up.
    // A nozzle switched off during the ramming gets the remaining strokes dropped once it is too cold,
    // and the ramming still completes.
    if (!ramming_completed || stopped_since(throw_count_before) || (position_kept && extruder_moves_dropped_since(unrun_before))) {
        const int32_t end_steps = extruder_steps();
        std::optional<float> distance;
        if (position_kept && end_steps != start_steps && !power_panic::ac_fault_triggered) {
            // Counted as the sequence counts it: back from the furthest point the filament got to,
            // which pushed out of the nozzle what went past where the filament filled it
            const float mm_per_step = planner.mm_per_step[E_AXIS_N(active_extruder)];
            const float furthest_mm = (std::max(furthest_steps, end_steps) - start_steps) * mm_per_step;
            const float end_mm = (end_steps - start_steps) * mm_per_step;
            distance = std::max(filled_mm, furthest_mm) - end_mm;
        }
        set_retracted_distance(physical_tool, distance);
        return;
    }
#endif

    debug_assert(!supports_cold_unload || sequence.retracted_distance() >= full_retract_distance);
    set_retracted_distance(physical_tool, sequence.retracted_distance());
}

#if HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
bool AutoRetract::parked_tool_needs_retract(PhysicalToolIndex tool) const {
    // Anything that needs the dock position redscreens on an uncalibrated dock
    if (!tool.is_enabled() || !prusa_toolchanger.is_tool_info_valid(tool)) {
        return false;
    }

    const auto virtual_tool = stdext::get_optional<VirtualToolIndex>(tool.currently_selected_virtual_tool());
    if (!virtual_tool.has_value()) {
        return false;
    }
    const auto filament = FilamentType::for_tool_heuristic(*virtual_tool);
    return filament && !filament.parameters().is_flexible && !is_fully_retracted(tool);
}

void AutoRetract::retract_parked_tool(PhysicalToolIndex tool) {
    if (!prusa_toolchanger.is_toolchanger_enabled()
        || !std::holds_alternative<NoTool>(PhysicalToolIndex::currently_selected())
        || prusa_toolchanger.detect_tool_nr() != PrusaToolChanger::MARLIN_NO_TOOL_PICKED
        || DEBUGGING(DRYRUN)
        || planner.draining()) {
        return;
    }

    #if HAS_SWITCHABLE_AUTO_RETRACT()
    if (!config_store().auto_retract_enabled.get()) {
        return;
    }
    #endif

    if (!parked_tool_needs_retract(tool)) {
        return;
    }

    log_info(MarlinServer, "Auto retract: picking parked tool %u", tool.to_raw());

    if (!mapi::park(mapi::ParkingPosition { .z = mapi::ParkingPosition::AtLeast { .above_print = TOOLCHANGE_ZRAISE } })) {
        return;
    }

    if (!tool_change(tool, tool_return_t::no_return, tool_change_lift_t::no_lift, false)
        || !stdext::holds_value(PhysicalToolIndex::currently_selected(), tool)) {
        log_warning(MarlinServer, "Auto retract: failed to pick tool %u", tool.to_raw());
        return;
    }

    const xy_pos_t purge_position = prusa_toolchanger.tool_purge_position(tool);
    PrusaToolChanger::move(purge_position.x, purge_position.y, feedrate_mm_s);

    maybe_retract_from_nozzle();

    if (!tool_change(NoTool {}, tool_return_t::no_return, tool_change_lift_t::no_lift, false)) {
        log_warning(MarlinServer, "Auto retract: failed to park tool %u", tool.to_raw());
    }
}

void AutoRetract::retract_all_parked_tools() {
    if (marlin_server::is_printing()
        || !prusa_toolchanger.is_toolchanger_enabled()
        || DEBUGGING(DRYRUN)
        || planner.draining()
        || gcode_exceptions().is_unwinding()) {
        return;
    }

    #if HAS_SWITCHABLE_AUTO_RETRACT()
    if (!config_store().auto_retract_enabled.get()) {
        return;
    }
    #endif

    ToolSet pending;
    for (auto tool : PhysicalToolIndex::all()) {
        pending.set(tool.to_raw(), FilamentType::for_tool(tool.currently_selected_virtual_tool()) && parked_tool_needs_retract(tool));
    }
    if (pending.none()) {
        return;
    }

    retract_parked_tools(pending);
}

bool AutoRetract::retract_parked_tools(ToolSet tools, const RetractParkedToolsParams &params) {
    if (!prusa_toolchanger.is_toolchanger_enabled() || DEBUGGING(DRYRUN)) {
        return true;
    }

    #if HAS_SWITCHABLE_AUTO_RETRACT()
    if (!config_store().auto_retract_enabled.get()) {
        return true;
    }
    #endif

    ToolSet qualifying;
    for (auto tool : PhysicalToolIndex::all()) {
        qualifying.set(tool.to_raw(), tools.test(tool.to_raw()) && parked_tool_needs_retract(tool));
    }

    if (qualifying.any() && !planner.draining() && !gcode_exceptions().is_unwinding()) {
        retract_qualifying_parked_tools(qualifying, params);
    }

    for (auto tool : PhysicalToolIndex::all()) {
        if (qualifying.test(tool.to_raw()) && !is_fully_retracted(tool)) {
            return false;
        }
    }
    return true;
}

void AutoRetract::retract_qualifying_parked_tools(ToolSet pending, const RetractParkedToolsParams &params) {
    safety_timer().reset_restore_nonblocking();

    using TargetTemperatures = StrongIndexArray<Hotend::TargetTemperature, PhysicalToolIndex::count, PhysicalToolIndex, PhysicalToolIndex::to_raw_static>;
    TargetTemperatures original_targets {};
    for (auto tool : PhysicalToolIndex::all()) {
        if (pending.test(tool.to_raw())) {
            original_targets[tool] = Hotend::for_tool(tool).nozzle_target_temp();
        }
    }

    /// Targets as this function set them; any other value was set by someone else and is obeyed
    TargetTemperatures loop_targets {};
    /// Tool in work whose target someone else changed; its own retract puts the loop's target back
    ToolSet overridden;
    TargetTemperatures overriding_targets {};

    const auto restore_target = [&](PhysicalToolIndex tool) {
        Hotend &hotend = Hotend::for_tool(tool);
        if (overridden.test(tool.to_raw())) {
            hotend.set_nozzle_target_temp(overriding_targets[tool]);
        } else if (hotend.nozzle_target_temp() == loop_targets[tool]) {
            hotend.set_nozzle_target_temp(original_targets[tool]);
        }
        overridden.reset(tool.to_raw());
        pending.reset(tool.to_raw());
    };
    ScopeGuard target_temp_restorer = [&] {
        for (auto tool : PhysicalToolIndex::all()) {
            if (pending.test(tool.to_raw())) {
                restore_target(tool);
            }
        }
    };

    // The same target the retract of each tool sets, so the later tools are already hot when their turn comes
    for (auto tool : PhysicalToolIndex::all()) {
        if (pending.test(tool.to_raw())) {
            const auto nozzle_temperature = FilamentType::for_tool_heuristic(tool.currently_selected_virtual_tool()).parameters().nozzle_temperature;
            Hotend::for_tool(tool).set_nozzle_target_temp(std::max(original_targets[tool], nozzle_temperature));
            // Read back, the hotend limits the target
            loop_targets[tool] = Hotend::for_tool(tool).nozzle_target_temp();
        }
    }

    std::optional<PhysicalToolIndex> tool_in_work;

    // Someone else switched a nozzle off or set another target (an error check, a remote cooldown):
    // no further tool is picked and nothing is heated again
    bool targets_overridden = false;
    const auto check_targets = [&] {
        for (auto tool : PhysicalToolIndex::all()) {
            if (!pending.test(tool.to_raw())) {
                continue;
            }
            Hotend &hotend = Hotend::for_tool(tool);
            const auto target = hotend.nozzle_target_temp();
            if (overridden.test(tool.to_raw())) {
                if (target == loop_targets[tool]) {
                    hotend.set_nozzle_target_temp(overriding_targets[tool]);
                } else {
                    overriding_targets[tool] = target;
                }
            } else if (target != loop_targets[tool]) {
                targets_overridden = true;
                if (tool_in_work == tool) {
                    overridden.set(tool.to_raw());
                    overriding_targets[tool] = target;
                } else {
                    pending.reset(tool.to_raw());
                }
            }
        }
        if (!targets_overridden) {
            return;
        }
        for (auto tool : PhysicalToolIndex::all()) {
            if (pending.test(tool.to_raw()) && tool_in_work != tool) {
                restore_target(tool);
            }
        }
    };

    bool stopping = false;
    const auto poll_stop_request = [&] {
        if (stopping || !params.stop_requested || !params.stop_requested()) {
            return;
        }
        stopping = true;
        for (auto tool : PhysicalToolIndex::all()) {
            if (pending.test(tool.to_raw()) && tool_in_work != tool) {
                Hotend::for_tool(tool).set_nozzle_target_temp(0);
                pending.reset(tool.to_raw());
            }
        }
    };
    // Also polled during the waits and moves inside each tool's retract
    Subscriber idle_poller(marlin_server::idle_publisher, [&check_targets, &poll_stop_request] {
        check_targets();
        poll_stop_request();
    });

    std::optional<marlin_server::FSM_Holder> wait_dialog;
    if (params.show_wait_dialog) {
        wait_dialog.emplace(PhaseWait::print_status_message);
    }

    if (!mapi::park(mapi::ParkingPosition { .z = mapi::ParkingPosition::AtLeast { .above_print = TOOLCHANGE_ZRAISE } })) {
        return;
    }

    if (!std::holds_alternative<NoTool>(PhysicalToolIndex::currently_selected())
        && !tool_change(NoTool {}, tool_return_t::no_return, tool_change_lift_t::no_lift, false)) {
        return;
    }

    /// @returns whether to go on with the next tool
    const auto retract_tool = [&](PhysicalToolIndex tool) -> bool {
        check_targets();
        poll_stop_request();
        if (targets_overridden || stopping || planner.draining() || gcode_exceptions().is_unwinding()) {
            return false;
        }

        tool_in_work = tool;
        retract_parked_tool(tool);
        check_targets();
        tool_in_work = std::nullopt;

        if (overridden.test(tool.to_raw())) {
            restore_target(tool);
        } else if (targets_overridden || (params.switch_off_retracted && is_fully_retracted(tool))) {
            // The tool's own retract puts its target back at the end, which can hide that its nozzle was switched off too
            Hotend::for_tool(tool).set_nozzle_target_temp(0);
            pending.reset(tool.to_raw());
        } else {
            restore_target(tool);
        }

        // A failed pick leaves the tool unretracted, a failed park leaves it picked
        return is_fully_retracted(tool) && std::holds_alternative<NoTool>(PhysicalToolIndex::currently_selected());
    };

    if (params.first.has_value() && pending.test(params.first->to_raw()) && !retract_tool(*params.first)) {
        return;
    }

    for (auto tool : PhysicalToolIndex::all()) {
        if (pending.test(tool.to_raw()) && !retract_tool(tool)) {
            return;
        }
    }
}
#endif

void AutoRetract::maybe_deretract_to_nozzle() {
    // Prevent deretract nesting
    if (is_checking_deretract_) {
        return;
    }
    AutoRestore ar(is_checking_deretract_, true);

    const auto physical_tool_opt = stdext::get_optional<PhysicalToolIndex>(PhysicalToolIndex::currently_selected());
    if (!physical_tool_opt.has_value()) {
        return;
    }

    const auto physical_tool = *physical_tool_opt;

    // Is not retracted -> exit
    if (!will_deretract(physical_tool)) {
        return;
    }

    if (thermalManager.tooColdToExtrude(physical_tool) || gcode_exceptions().is_unwinding()) {
        if (!DEBUGGING(DRYRUN)) {
            // With dry run this spams logs and overflows the RTT buffers
            log_error(MarlinServer, "auto_retract: Cannot perform deretract");
        }
        return;
    }

    // Necessary before we sample the positions
    planner.synchronize();

    const auto orig_e_position = current_position.e;
    const auto orig_e_planner_position = planner.get_axis_position_mm(E_AXIS_N(active_extruder));

    {
        // No estall detection during the ramming; we may do so too fast sometimes
        // to the point where the motor skips, but we don't care, as it doesn't
        // damage the print.
        BlockEStallDetection estall_blocker;
        mapi::extruder_move(retracted_distance(physical_tool).value_or(0.0f), standard_feedrates::current_extruder(standard_feedrates::Extruder::deretract));
        planner.synchronize();
    }

    // "Fake" original extruder position - we are interrupting various movements by this function,
    // firmware gets very confused if the current position changes while it is planning a move
    current_position.e = orig_e_position;

    // We need to fake the planner position separately, because some rogue functions update the current_position BEFORE issuing the raw move
    // So precondition that current_position == planner.position_float does not hold
    planner.set_e_position_mm(orig_e_planner_position);

    set_retracted_distance(physical_tool, 0.0f);
}

void AutoRetract::ensure_retracted_no_ramming(float purge_length) {
    const auto virtual_tool_opt = stdext::get_optional<VirtualToolIndex>(VirtualToolIndex::currently_selected());
    if (!virtual_tool_opt.has_value()) {
        return;
    }

    const auto virtual_tool = *virtual_tool_opt;
    const auto physical_tool = virtual_tool.to_physical();

    debug_assert(purge_length >= 0.0f); // no sense having negative purge length
    if (this->retracted_distance(physical_tool) >= no_ramming_retract_distance) {
        return; // should not do anything when already retracted more than standard distance
    }

#if PRINTER_IS_PRUSA_XL()
    const uint32_t throw_count_before = gcode_exceptions().throw_count();
#endif

    planner.synchronize();
    const auto temp_before = thermalManager.degTargetHotend(physical_tool);
    const M109Flags flags_pre = {
        .target_temp = FilamentType::for_tool_heuristic(virtual_tool).parameters().nozzle_temperature,
    };
#if PRINTER_IS_PRUSA_XL()
    // Set ahead of the wait, so that a target someone else sets during it can be told apart; a dry run neither sets nor waits
    Hotend &hotend = Hotend::for_tool(physical_tool);
    std::optional<Hotend::TargetTemperature> pull_temp;
    if (!DEBUGGING(DRYRUN)) {
        hotend.set_nozzle_target_temp(flags_pre.target_temp);
        // Read back, the hotend limits the target
        pull_temp = hotend.nozzle_target_temp();
    }
#endif
    M109_no_parser(physical_tool, flags_pre);

#if PRINTER_IS_PRUSA_XL()
    // As for the ramming; nothing has moved, so the record stays
    const bool too_cold = too_cold_to_extrude(physical_tool);
    if (too_cold) {
        log_warning(MarlinServer, "Auto retract: nozzle %u too cold, not pulling", physical_tool.to_raw());
    }
#else
    constexpr bool too_cold = false;
#endif
    if (!too_cold) {
        const auto filament = FilamentType::for_current_tool_heuristic();

        BlockEStallDetection estall_blocker;
        // Purge a little
        if (purge_length > 0.f) {
            mapi::extruder_move(purge_length, buddy::standard_feedrates::extruder(buddy::standard_feedrates::Extruder::advanced_pause_purge, filament));
            planner.synchronize();
        }
        // Retract
        const float retracted_distance = this->retracted_distance(physical_tool).value_or(0.f);
        const float retract_amount = no_ramming_retract_distance - retracted_distance;
#if PRINTER_IS_PRUSA_XL()
        const float unrun_before = unrun_extruder_mm();
#endif
        mapi::extruder_move(-retract_amount, buddy::standard_feedrates::extruder(buddy::standard_feedrates::Extruder::retract, filament));
        planner.synchronize();
#if PRINTER_IS_PRUSA_XL()
        // A stop drops the pull, or all of it when it comes during the heat-up; a nozzle gone too cold drops it too
        const bool completed = !stopped_since(throw_count_before) && !extruder_moves_dropped_since(unrun_before);
#else
        constexpr bool completed = true;
#endif
        set_retracted_distance(physical_tool, completed ? std::optional<float>(no_ramming_retract_distance) : std::nullopt);
    }

#if PRINTER_IS_PRUSA_XL()
    // A target someone else set meanwhile, such as a nozzle switched off, is obeyed: neither set back nor waited for
    if (pull_temp.has_value() && hotend.nozzle_target_temp() != *pull_temp) {
        return;
    }
#endif

    // Reach back to original temp
    const M109Flags flags_post = {
        .target_temp = temp_before,
        .wait_heat_or_cool = true,
        .autotemp = true, // Use fans to cool
    };
    M109_no_parser(physical_tool, flags_post);
}
