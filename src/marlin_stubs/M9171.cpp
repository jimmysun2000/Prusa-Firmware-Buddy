#include "PrusaGcodeSuite.hpp"

#include <marlin_server.hpp>

/** \addtogroup G-Codes
 * @{
 */

/**
 *### M9171: Retract the parked tools after a stop (internal)
 *
 * The firmware enqueues it itself and waits for it before the stopped print
 * switches its motors off, so that the checks of the fans, temperatures and
 * MCUs and the requests from the screen, PrusaLink and Connect go on being
 * handled while several nozzles are hot. At most once, after a stop that
 * asked for it and that the firmware's rule allows, it lowers the bed, homes
 * X and Y over the print, parks the tool on the head and retracts the other
 * tools the print used. Skip on the print screen ends it early.
 *
 * It heats no nozzle while a fan, temperature or MCU check has failed or a
 * warning is shown; such a fault during it switches every nozzle off and
 * ends it.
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
