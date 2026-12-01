#include "PrusaGcodeSuite.hpp"

#include <marlin_server.hpp>

/** \addtogroup G-Codes
 * @{
 */

/**
 *### M9171: Retract the parked tools for a finishing or stopping print (internal)
 *
 * The firmware enqueues it itself and waits for it before the print switches
 * its motors off, so that the checks of the fans, temperatures and MCUs and
 * the requests from the screen, PrusaLink and Connect go on being handled
 * while several nozzles are hot. It runs one of two retracts, at most once:
 *
 * - At the end of a print whose end G-code did not switch the motors off:
 *   the retract of every parked tool the print used.
 * - After a stop that asked for it and that the firmware's rule allows:
 *   lowers the bed, homes X and Y over the print, parks the tool on the head
 *   and retracts the other tools the print used. Skip on the print screen
 *   ends it early.
 *
 * Neither heats a nozzle while a fan, temperature or MCU check has failed.
 * The retract after a stop also does not while a warning is shown, and such
 * a fault during it switches every nozzle off and ends it.
 *
 * Does nothing unless the firmware has handed such a retract over for the
 * current print and it is still pending. Sent by a host, by Prusa Connect or
 * found in a file, it does nothing.
 *
 *#### Usage
 *
 *    M9171
 */
void PrusaGcodeSuite::M9171() {
    marlin_server::run_tools_retract_handover();
}

/** @}*/
