#pragma once

#include <algorithm>
#include <cstdint>

/// Whether a stopped print homes X and Y, parks the tool on the head and retracts every other tool it used (Prusa XL),
/// and how far the bed is lowered for it.
namespace buddy::stop_retract {

/// Clearance above the highest printed layer that the bed is lowered to before the head homes over the print [mm]
inline constexpr float target_clearance = 50;

/// Least clearance above the highest printed layer with which the head may home over the print [mm]
inline constexpr float min_clearance = 20;

/// What the print was doing when the stop took effect
enum class Entry : uint8_t {
    /// Every state not listed below: paused by a fault, crash or tool recovery, power loss, resuming, media error recovery
    other,

    /// Printing, the start G-code of the print included
    printing,

    /// Running the last G-code of the file
    finishing,

    /// Paused at a request (the screen, PrusaLink, Connect, the print's G-code), not because of a fault
    paused,
};

/// Inputs of may_retract_tools(); the default values deny
struct Conditions {
    /// The caller of the stop explicitly asked for the retract of every used tool
    bool requested = false;

    Entry entry = Entry::other;

    /// A file print, not one streamed by a host
    bool file_print = false;

    /// A crash was being handled when the stop took effect
    bool crash_at_stop = false;

    /// A warning was shown, at the stop or since
    bool warning_shown = false;

    /// A fan, temperature or MCU check had failed, at the stop or since
    bool check_failed = false;

    /// A dialog other than the print screen was open, at the stop or when the retract is handed over, such as a
    /// filament runout or a quick pause waiting for the owner
    bool dialog_open = false;

    bool z_homed = false;

    /// How far above the highest printed layer the nozzle is once the bed is lowered to target_z() [mm]
    float clearance = 0;

    bool toolchanger_enabled = false;
    bool auto_retract_enabled = false;
    bool dry_run = true;

    /// At least one tool the print's G-code uses, other than the one on the head, needs a retract
    bool other_tool_needs_retract = false;
};

/// \returns whether a stopped print homes X and Y over the print, parks the tool on the head and retracts every other
/// tool it used. Every condition must hold; otherwise the stop goes on exactly as without the request.
constexpr bool may_retract_tools(const Conditions &c) {
    return c.requested
        && c.entry != Entry::other
        && c.file_print
        && !c.crash_at_stop
        && !c.warning_shown
        && !c.check_failed
        && !c.dialog_open
        && c.z_homed
        // Also false for NaN
        && c.clearance >= min_clearance
        && c.toolchanger_enabled
        && c.auto_retract_enabled
        && !c.dry_run
        && c.other_tool_needs_retract;
}

/// A stop requested for the print
enum class Stop : uint8_t {
    none,

    /// Stops as without the retract of the used tools
    plain,

    /// Stops and asks for the retract of every used tool
    retracting,
};

/// \returns the stop that stands when \p incoming is requested while \p pending is requested for the same print.
/// A plain stop wins over a retracting one, whichever came first: the person who declined the retract at the printer
/// is not overruled by a stop from elsewhere.
constexpr Stop combine_stops(Stop pending, Stop incoming) {
    if (pending == Stop::plain || incoming == Stop::plain) {
        return Stop::plain;
    }
    if (pending == Stop::retracting || incoming == Stop::retracting) {
        return Stop::retracting;
    }
    return Stop::none;
}

/// \returns the Z [mm] the bed is lowered to before the head homes: target_clearance above \p max_printed_z, at most
/// \p z_max, and never below \p current_z
constexpr float target_z(float current_z, float max_printed_z, float z_max) {
    return std::max(current_z, std::min(max_printed_z + target_clearance, z_max));
}

} // namespace buddy::stop_retract
