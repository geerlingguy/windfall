// SPDX-License-Identifier: MIT
#include <DriverKit/DriverKit.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOLib.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "WindfallDriver.h"
#include "WindfallMetalEntry.h"
#include "WindfallUserClient.h"

struct WindfallUserClient_IVars {
    WindfallDriver *driver;
};

bool WindfallUserClient::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallUserClient_IVars, 1);
    return ivars != nullptr;
}

void WindfallUserClient::free() {
    if (ivars) OSSafeReleaseNULL(ivars->driver);
    IOSafeDeleteNULL(ivars, WindfallUserClient_IVars, 1);
    super::free();
}

kern_return_t IMPL(WindfallUserClient, Start) {
    kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    WindfallMetalEntry *const entry = OSDynamicCast(WindfallMetalEntry, provider); // Metal's plug-in opens this one
    ivars->driver = OSDynamicCast(WindfallDriver, entry ? entry->Driver() : provider);
    if (!ivars->driver) return kIOReturnBadArgument;
    ivars->driver->retain();
    // A queue of its own: one client's WAIT must not hold up the others
    IODispatchQueue *queue = nullptr;
    r = IODispatchQueue::Create("WindfallClient", 0, 0, &queue);
    if (!r) r = SetDispatchQueue(kIOUserClientQueueNameExternalMethod, queue);
    OSSafeReleaseNULL(queue);
    return r;
}

// Also when the client's process ends without closing it
kern_return_t IMPL(WindfallUserClient, Stop) {
    if (ivars->driver) ivars->driver->Closed(this);
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t WindfallUserClient::ExternalMethod(uint64_t selector, IOUserClientMethodArguments *arguments,
                                                 const IOUserClientMethodDispatch *, OSObject *, void *) {
    if (!arguments || !ivars->driver) return kIOReturnBadArgument;
    return ivars->driver->Call(this, selector, arguments);
}

kern_return_t IMPL(WindfallUserClient, CopyClientMemoryForType) {
    if (!ivars->driver) return kIOReturnNotAttached;
    return ivars->driver->CopyMemory(type, options, memory);
}
