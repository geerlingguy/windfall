/* SPDX-License-Identifier: MIT */
/* Finds the card's service on every host. Include it after IOKitLib.h, or what stands in for it. */
#ifndef WINDFALL_SERVICE_H
#define WINDFALL_SERVICE_H

#include "windfall_abi.h"

/* The caller releases it. 0: there is none. */
static inline io_service_t wf_find_accelerator(void) {
    const io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(WF_SERVICE_CLASS));
    /* A driver extension's service (hosts/mac) has this as its name: its class is IOUserService. */
    return s ? s : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching(WF_SERVICE_CLASS));
}

#endif
