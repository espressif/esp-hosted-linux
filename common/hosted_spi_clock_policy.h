/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef EH_HOSTED_SPI_CLOCK_POLICY_H
#define EH_HOSTED_SPI_CLOCK_POLICY_H

/* All inputs are in Hz. Board and controller ceilings are independent.
 * Zero means no additional ceiling. Only fresh boot recovery reduces the
 * requested rate; never silently accelerate past the advertised ceiling.
 * floor is the controller's supported minimum, if known. */
static inline unsigned int eh_spi_clock_cap(unsigned int requested,
                                            unsigned int board,
                                            unsigned int controller)
{
    if (board && requested > board)
        requested = board;
    if (controller && requested > controller)
        requested = controller;
    return requested;
}

/* MHz: an explicit host request is bounded by the firmware ceiling.
 * Zero request retains automatic negotiation; zero advertised means a
 * legacy missing TLV. Board/controller/protocol limits apply separately. */
static inline unsigned int eh_spi_runtime_clock(unsigned int requested,
                                                unsigned int advertised,
                                                unsigned int legacy_default)
{
    if (!requested)
        return advertised ? advertised : legacy_default;
    return eh_spi_clock_cap(requested, advertised, 0);
}

static inline unsigned int eh_spi_recovery_clock(unsigned int requested,
                                                 unsigned int floor,
                                                 unsigned int attempt)
{
    unsigned int candidate = requested;

    if (!attempt || !requested || floor > requested)
        return requested;
    if (!floor)
        floor = 1U;
    /* Bound iteration even for a malformed caller. */
    while (attempt-- && candidate > floor) {
        candidate /= 2U;
        if (candidate < floor)
            candidate = floor;
    }
    return candidate;
}
#endif
