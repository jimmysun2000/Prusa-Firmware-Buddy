#pragma once

#include "bed_cooldown_ramp.hpp"

#include <feature/safety_timer/safety_timer.hpp>
#include <utils/uncopyable.hpp>

#include <atomic>
#include <cstdint>
#include <optional>

namespace buddy {

/// The controlled bed cool-down after a print in the XL enclosure (see BedCooldownRamp), run in the background
/// while G-codes keep being processed.
///
/// It shows its progress as the background status message. Once the print is finishing or finished
/// (marlin_server::finishing_or_finished()), it holds the safety timer and the post-print filtration until it ends;
/// while the print still runs, it holds neither. Its own bed writes do not count as activity for the safety timer, so
/// during the print the timer still switches the nozzles off after its interval without activity, while the bed keeps
/// stepping down. It owns the bed target: as soon as anything else changes the target, it ends and leaves that value.
/// Every other way it ends switches the bed off.
///
/// Lives on the marlin thread. Only is_active() and request_skip() may be called from other threads.
class BedCooldown : public Uncopyable {
public:
    constexpr BedCooldown() = default;

    /// Starts the cool-down at the measured bed temperature rounded down, at most the current bed target and \p limit
    /// [°C], dropping at \p rate [0.1 °C/min]. Sets the first bed target right away, and takes the holds right away
    /// when the print is finishing or finished. Does not touch the nozzles.
    /// Does nothing if it already runs or has run since reset_for_print(), \p rate is 0, Chamber Heating is off or the
    /// enclosure is inactive, or the bed target or the measured bed is at or below BedCooldownRamp::end_temperature
    /// (see BedCooldownRamp::may_start()); so it never switches on a bed that is off.
    /// \returns whether it started
    bool start(int16_t limit, uint8_t rate);

    /// Allows start() again; a cool-down runs at most once per print, so its time limit cannot be extended.
    /// To be called when a print starts.
    void reset_for_print() {
        has_run_ = false;
    }

    /// To be called from every marlin cycle, nested loops included.
    /// \param print_state_allows whether the print is in a state the cool-down runs in; it ends with the bed off otherwise
    void step(bool print_state_allows);

    /// Ends a running cool-down, leaving the bed target alone: something else is about to set it
    void release_bed();

    /// Safe from any thread and from interrupts.
    /// Stays true until the cool-down has released the bed, so a power loss while it is true can save the bed as off.
    bool is_active() const {
        return active_;
    }

    /// Makes the running cool-down end with the bed off at its next step. Safe from any thread.
    void request_skip() {
        skip_requested_ = true;
    }

private:
    enum class Bed : bool {
        off,
        leave,
    };

    /// The only way a cool-down ends: releases everything it holds and clears its status message
    void end(Bed bed);

    /// Takes the holds of the running cool-down if the print is finishing or finished
    void take_holds_once_finishing();

    /// What a running cool-down holds; destroying it releases the holds it has taken
    class Run : public Uncopyable {
    public:
        Run(const BedCooldownRamp &ramp, uint32_t start_ms);
        ~Run();

        /// Takes the safety timer blocker and the post-print filtration hold; does nothing once they are held
        void take_holds();

        const BedCooldownRamp ramp;
        const uint32_t start_ms;
        uint32_t last_update_ms;

        /// The bed target the cool-down set last
        int16_t own_target;

    private:
        /// Held together with the post-print filtration hold
        std::optional<SafetyTimerBlocker> safety_timer_blocker_;
    };

    std::optional<Run> run_;
    bool has_run_ = false;

    static_assert(std::atomic<bool>::is_always_lock_free, "is_active() is read from the power-fail interrupt");
    std::atomic<bool> active_ = false;
    std::atomic<bool> skip_requested_ = false;
};

BedCooldown &bed_cooldown();

} // namespace buddy
