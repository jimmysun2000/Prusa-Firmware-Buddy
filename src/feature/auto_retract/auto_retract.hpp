/// @file
#pragma once

#include "tool_index.hpp"
#include <optional>
#include <bitset>
#include <inplace_function.hpp>
#include <option/has_indx.h>
#include <option/has_wastebin.h>
#include <option/has_nextruder.h>
#include <option/has_toolchanger.h>
#include <printers.h>

namespace buddy {

namespace auto_retract_detail {
    using ProgressCallback = stdext::inplace_function<void(float progress_0_100)>;

    struct RetractFromNozzleParams {
        /// Callback for reporting progress of the retraction, called with values from 0 to 100. Optional.
        ProgressCallback progress_callback = nullptr;
#if HAS_WASTEBIN()
        /// Whether to park over the wastebin for the ramming sequence
        bool park_over_wastebin = true;
#endif
#if PRINTER_IS_PRUSA_XL()
        /// Leave the nozzle target alone: neither raise it to the filament's temperature before the heat-up wait nor put
        /// it back afterwards. For a caller that sets the target itself and must see any change someone else makes.
        bool keep_nozzle_target = false;
#endif
    };

#if HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    struct RetractParkedToolsParams {
        /// Retracted before the other tools, if it is one of those that get retracted; the others go by number
        std::optional<PhysicalToolIndex> first = std::nullopt;

        /// Whether a tool's nozzle target goes to 0 right after its retract completed, instead of back to its value from before
        bool switch_off_retracted = false;

        /// Whether to show the wait dialog; during a print the print screen shows the progress without it
        bool show_wait_dialog = true;

        /// Optional. Called on the marlin thread before each tool and on every idle cycle while the tools are retracted,
        /// so also during the heat-up waits. Once it returns true, no further tool is picked, the nozzle targets of the
        /// tools still waiting go to 0 at once, the tool in work finishes its retract and is parked, and the retract returns.
        stdext::inplace_function<bool()> stop_requested = nullptr;
    };
#endif
} // namespace auto_retract_detail

/// Class for managing automatic retraction after print or load, so that the printer keeps the nozzle empty for MBL and non-printing to prevent oozing.
/// Only to be managed from the marlin thread
class AutoRetract {
    friend AutoRetract &auto_retract();

public:
    using ToolVariant = std::variant<PhysicalToolIndex, NoTool>;

#if HAS_NEXTRUDER()
    /// Minimum retract distance for the filament to be considered auto-retracted. Auto-retracted filaments can be unloaded without heating.
    /// On the XL only the ramming gets this far, so every auto-retracted filament has a shaped tip.
    #if PRINTER_IS_PRUSA_XL()
    static constexpr float full_retract_distance = 55.f; // mm
    #else
    static constexpr float full_retract_distance = 20.f; // mm
    #endif

    /// Retract distance of the quick retract without ramming
    static constexpr float no_ramming_retract_distance = 20.f; // mm

    static constexpr bool supports_cold_unload = true;

#elif HAS_INDX_HEAD()
    /// Retraction distance for a standard auto retract sequence
    static constexpr float full_retract_distance = 8.f; // mm

    /// Retract distance of the quick retract without ramming
    static constexpr float no_ramming_retract_distance = full_retract_distance;

    /// In parked tools, the only thing holding the filament is the nozzle
    /// Thus we cannot auto-retract to the level that would allow cold unload
    static constexpr bool supports_cold_unload = false;
#else
    #error
#endif

    /// @returns whether the specified \param tool is retracted (some amount > 0.0f) and is a known value -> will deretract on positive Z move
    bool will_deretract(ToolVariant tool = PhysicalToolIndex::currently_selected()) const;

    /// @returns true if the filament retracted from the \param tool's nozzle for at least full_retract_distance
    bool is_fully_retracted(ToolVariant tool = PhysicalToolIndex::currently_selected()) const;

    /// @returns true if the filament is retracted enough for a cold unload (unloading without heating up the nozzle)
    bool can_cold_unload(PhysicalToolIndex physical_tool) const;

    /// How much is the filament retracted from the nozzle (mm), std::nullopt if retracted distance not a known value
    std::optional<float> retracted_distance(ToolVariant tool = PhysicalToolIndex::currently_selected()) const;

    /// If !is_fully_retracted(), executes the retraction process and saves retracted distance
    void maybe_retract_from_nozzle(const auto_retract_detail::RetractFromNozzleParams &params = {});

    /// If will_deretract(), executes the deretraction process and set retracted distance to unknown value (because it can be changed by printing moves without notice)
    void maybe_deretract_to_nozzle();

    /// Retracts the filament quickly to minimal distance, with no ramming
    /// @param purge_length if > 0.f, extrudes this much before retracting
    void ensure_retracted_no_ramming(float purge_length = 0.f);

    /// Save values to persistent storage
    void set_retracted_distance(PhysicalToolIndex tool, std::optional<float> distance);

#if HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    /// A set of physical tools, indexed by PhysicalToolIndex::to_raw()
    using ToolSet = std::bitset<PhysicalToolIndex::count>;

    /// Picks the parked \param tool, runs maybe_retract_from_nozzle(\p params) in front of its dock and parks the tool again.
    /// Does nothing if a tool is picked, the toolchanger is disabled, the Auto Retract switch is off, in dry run,
    /// while the planner is draining, or if the tool is disabled, its dock is not calibrated, or its filament
    /// (FilamentType::for_tool_heuristic()) is none, flexible or already fully retracted.
    void retract_parked_tool(PhysicalToolIndex tool, const auto_retract_detail::RetractFromNozzleParams &params = {});

    /// Runs retract_parked_tool() on each tool of \p tools that it would retract, after parking the picked tool.
    /// Those tools are heated together up front to the target maybe_retract_from_nozzle() would set, and until it returns
    /// only this function writes their targets: each tool's retract leaves its target alone.
    /// A tool's nozzle target goes back to its value from before the call right after its retract (or to 0 after a
    /// completed retract, see RetractParkedToolsParams::switch_off_retracted), and on every exit path, but only while it
    /// is still the target this function set. On a stop request the targets of the tools still waiting go to 0.
    /// A target that is not the one this function set was set by someone else (an error check switching the nozzles off,
    /// a remote cooldown) and stays: no further tool is picked, the other waiting tools get back their targets from before
    /// at once, and no nozzle is heated again. The tool in work finishes its turn and is parked. With its own nozzle
    /// switched off, its heat-up wait ends at once and it is too cold to ram, so its record and the new target stay as
    /// they are; with only another tool's target changed, it is retracted and ends at its target from before, or at 0.
    /// Stops at the first tool that is left unretracted or picked, when the planner drains, or on a stop request.
    /// Does nothing (no heating, no motion) with the toolchanger disabled or the Auto Retract switch off, in dry run,
    /// while the planner drains, or if no tool qualifies. Unlike retract_all_parked_tools(), it also runs during a print.
    /// @returns false if a tool of \p tools that retract_parked_tool() would retract is left unretracted.
    ///          Nothing qualifies with the toolchanger disabled, the Auto Retract switch off or in dry run.
    bool retract_parked_tools(ToolSet tools, const auto_retract_detail::RetractParkedToolsParams &params = {});

    /// @returns the tools of \p tools whose own conditions let retract_parked_tool() retract them: enabled, dock calibrated,
    /// with a filament that is neither flexible nor already fully retracted. The conditions that hold for every tool alike
    /// (toolchanger, Auto Retract switch, dry run, a picked tool) are not checked.
    ToolSet tools_needing_retract(ToolSet tools) const;

    /// Parks the picked tool and runs retract_parked_tool() on every tool that has a filament loaded
    /// (FilamentType::for_tool(); a record of a previously loaded filament does not count) and that it would retract.
    /// Those tools are heated together up front to the target maybe_retract_from_nozzle() would set.
    /// Each tool's nozzle target goes back to its value from before the call right after its retract, and on every exit path,
    /// unless someone else set another target meanwhile, which stays (see retract_parked_tools()).
    /// Stops at the first tool that is left unretracted or picked, when the planner drains, or when something else changes
    /// the nozzle target of a tool not yet done.
    /// Does nothing (no heating, no motion) during a print, with the toolchanger disabled or the Auto Retract switch off,
    /// in dry run, while the planner drains, or if no tool qualifies.
    void retract_all_parked_tools();
#endif

private:
    AutoRetract();

#if HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    /// @returns whether the tool-specific conditions of retract_parked_tool() allow retracting \param tool
    bool parked_tool_needs_retract(PhysicalToolIndex tool) const;

    /// retract_parked_tools() once its conditions hold and \p pending holds only the tools that qualify
    void retract_qualifying_parked_tools(ToolSet pending, const auto_retract_detail::RetractParkedToolsParams &params);
#endif

    /// Shadows the config_store variable to reduce mutex locking
    std::bitset<PhysicalToolIndex::count> retracted_hotends_bitset_ = 0;

    /// Keeps whether saved value in persistent storage is known or unknown (invalidated)
    std::bitset<PhysicalToolIndex::count> known_hotends_bitset_ = 0;

    bool is_checking_deretract_ = false;
};

AutoRetract &auto_retract();

} // namespace buddy
