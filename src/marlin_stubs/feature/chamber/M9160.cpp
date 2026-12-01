#include <marlin_stubs/PrusaGcodeSuite.hpp>

#include <config_store/store_instance.hpp>
#include <core/serial.h>
#include <feature/chamber/bed_cooldown.hpp>
#include <gcode/parser.h>
#include <marlin_server.hpp>
#include <module/temperature.h>

/** \addtogroup G-Codes
 * @{
 */

/**
 *### M9160: Start the bed cool-down in the XL enclosure
 *
 * Starts the controlled bed cool-down and returns at once; the cool-down runs
 * in the background. It steps the bed target down from the measured bed
 * temperature by whole degrees at the given rate and switches the bed off at
 * 50 °C, then waits for the bed to get to 50 °C, at most 60 minutes from the
 * start. Once the print is finishing or finished, the filtration fan is held
 * off and the safety timer is held until the cool-down ends. Switches the
 * nozzles off when the cool-down starts.
 *
 * For a file print that heated the enclosure through the bed, the firmware
 * starts the same cool-down by itself: at a bed-off in the print's G-code,
 * wherever it is in the file; when the print switches its X and Y motors off
 * with every tool parked; and when the print finishes with the bed still on.
 *
 * Does nothing unless the print is finishing or finished, Chamber Heating is
 * on, the enclosure is active, and both the bed target and the bed are above
 * 50 °C; nor while a cool-down runs or once one has run in this print. The
 * cool-down never starts above the bed target and never raises it. It ends
 * with the bed off on Skip or Stop on the print screen, when the print leaves
 * the printing, finishing and finished states, when Chamber Heating or the
 * enclosure is switched off, and when an electronics overheat warning is
 * shown. A bed temperature set by anything else ends it and stays.
 *
 *#### Usage
 *
 *    M9160 S [ R ]
 *
 *#### Parameters
 *
 * - `S` - Highest bed target to start at [°C]
 * - `R` - Rate [0.1 °C/min], clamped to 5-30; the Cooldown Rate setting if omitted, 0 does nothing
 *
 *#### Examples
 *
 *    M9160 S105     ; Cool down from at most 105 °C at the Cooldown Rate setting
 *    M9160 S100 R5  ; Cool down from at most 100 °C at 0.5 °C/min
 */
void PrusaGcodeSuite::M9160() {
    GCodeParser2 p;
    if (!p.parse_marlin_command()) {
        return;
    }

    const auto start_limit = p.option<int16_t>('S');
    const uint8_t rate = p.option<uint8_t>('R').value_or(config_store().xl_enclosure_cooldown_rate.get());
    if (!start_limit.has_value() || !marlin_server::finishing_or_finished()) {
        return;
    }

    if (buddy::bed_cooldown().start(*start_limit, rate)) {
        thermalManager.disable_hotend();
    }
}

/** @}*/

bool PrusaGcodeSuite::M140_M190_pre_hook() {
    // Marlin's handlers ignore the command then
    if (DEBUGGING(DRYRUN)) {
        return false;
    }

    // Reads the target the way Marlin's handlers do: S, or R for M190 only without S
    if (!parser.seenval('S') && !(parser.codenum == 190 && parser.seenval('R'))) {
        return false;
    }

    if (static_cast<int16_t>(parser.value_celsius()) != 0) {
        buddy::bed_cooldown().release_bed();
        return false;
    }

    return marlin_server::take_over_print_bed_off();
}
