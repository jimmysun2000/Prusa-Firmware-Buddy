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
/// While it runs, it holds the safety timer and the post-print filtration and shows its progress as the background
/// status message. It owns the bed target: as soon as anything else changes the target, it ends and leaves that
/// value. Every other way it ends switches the bed off.
///
/// Lives on the marlin thread. Only is_active() and request_skip() may be called from other threads.
class BedCooldown : public Uncopyable {
public:
    constexpr BedCooldown() = default;

    /// Starts the cool-down at the measured bed temperature rounded down, at most \p limit [°C], dropping at \p rate
    /// [0.1 °C/min]. Sets the first bed target right away. Does not touch the nozzles.
    /// Does nothing if it already runs, \p rate is 0, Chamber Heating is off or the enclosure is inactive, or the
    /// measured bed is at or below BedCooldownRamp::end_temperature or invalid.
    /// \returns whether it started
    bool start(int16_t limit, uint8_t rate);

    /// To be called from every marlin cycle, nested loops included.
    /// \param print_state_allows whether the print is in a state the cool-down runs in; it ends with the bed off otherwise
    void step(bool print_state_allows);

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

    /// What a running cool-down holds; destroying it releases the holds
    class Run : public Uncopyable {
    public:
        Run(const BedCooldownRamp &ramp, uint32_t start_ms);
        ~Run();

        const BedCooldownRamp ramp;
        const uint32_t start_ms;
        uint32_t last_update_ms;

        /// The bed target the cool-down set last
        int16_t own_target;

    private:
        SafetyTimerBlocker safety_timer_blocker_;
    };

    std::optional<Run> run_;

    static_assert(std::atomic<bool>::is_always_lock_free, "is_active() is read from the power-fail interrupt");
    std::atomic<bool> active_ = false;
    std::atomic<bool> skip_requested_ = false;
};

BedCooldown &bed_cooldown();

} // namespace buddy
