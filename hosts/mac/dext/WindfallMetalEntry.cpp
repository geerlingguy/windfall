// SPDX-License-Identifier: MIT
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSString.h>

#include "WindfallMetalEntry.h"
#include "metal_entry.hpp"

struct WindfallMetalEntry_IVars {
    IOService *driver;
};

bool WindfallMetalEntry::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallMetalEntry_IVars, 1);
    return ivars != nullptr;
}

void WindfallMetalEntry::free() {
    if (ivars) OSSafeReleaseNULL(ivars->driver);
    IOSafeDeleteNULL(ivars, WindfallMetalEntry_IVars, 1);
    super::free();
}

void WindfallMetalEntry::SetDriver(IOService *driver) {
    driver->retain();
    ivars->driver = driver;
}
IOService *WindfallMetalEntry::Driver() { return ivars->driver; }

kern_return_t IMPL(WindfallMetalEntry, Start) { return Start(provider, SUPERDISPATCH); }

// Metal gives the plug-in this service, not the driver's, and it opens what it gets
kern_return_t IMPL(WindfallMetalEntry, NewUserClient) {
    IOService *service = nullptr;
    const kern_return_t r = Create(this, "UserClientProperties", &service);
    if (r) return r;
    *client = OSDynamicCast(IOUserClient, service);
    if (!*client) {
        service->release();
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

void metal_entry(IOService *driver, MetalEntry &entry, bool running, const char *model) {
    if (entry.shown == running) return;
    IOLockLock(entry.lock);
    if (entry.shown != running) {
        entry.shown = running;
        kern_return_t r = kIOReturnSuccess;
        if (running) {
            IOService *service = nullptr;
            r = driver->Create(driver, "AcceleratorProperties", &service);
            entry.service = r ? nullptr : OSDynamicCast(WindfallMetalEntry, service);
            if (entry.service) {
                entry.service->SetDriver(driver);
                if (OSDictionary *properties = OSDictionary::withCapacity(1)) { // the Metal device's name
                    if (OSString *name = OSString::withCString(model)) {
                        properties->setObject("model", name);
                        name->release();
                    }
                    entry.service->SetProperties(properties);
                    properties->release();
                }
                entry.service->SetName("WindfallMetalEntry");
                r = entry.service->RegisterService();
            } else if (service) {
                service->release();
            }
        } else if (entry.service) {
            r = entry.service->Terminate(0);
            OSSafeReleaseNULL(entry.service);
        }
        os_log(OS_LOG_DEFAULT, "windfall: %{public}s Metal's list (0x%x)", running ? "in" : "out of", r);
    }
    IOLockUnlock(entry.lock);
}

void metal_entry_free(MetalEntry &entry) {
    OSSafeReleaseNULL(entry.service);
    if (entry.lock) IOLockFree(entry.lock);
    entry.lock = nullptr;
}
