#include <marlin_stubs/PrusaGcodeSuite.hpp>

#include <config_store/store_instance.hpp>
#include <feature/chamber/bed_cooldown.hpp>
#include <marlin_server.hpp>
#include <module/temperature.h>

/** \addtogroup G-Codes
 * @{
 */

/**
 *### M9160: Start the bed cool-down in the XL enclosure
 *
 * Starts the controlled bed cool-down the firmware runs by itself after a
 * print that heated the enclosure through the bed, and returns at once; the
 * cool-down runs in the background. It steps the bed target down from the
 * measured bed temperature by whole degrees at the given rate and switches
 * the bed off at 50 °C, then waits for the bed to get to 50 °C, at most 60
 * minutes from the start. The filtration fan is held off meanwhile. Switches
 * the nozzles off when the cool-down starts.
 *
 * Does nothing unless the print is finishing or finished, Chamber Heating is
 * on, the enclosure is active and the bed is above 50 °C, or while a
 * cool-down runs. The cool-down ends with the bed off on Skip or Stop on the
 * print screen, when the print leaves the finishing and finished states, when
 * Chamber Heating or the enclosure is switched off, and when an electronics
 * overheat warning is shown. A bed temperature set by anything else ends it
 * and stays.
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
