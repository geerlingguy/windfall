// SPDX-License-Identifier: MIT
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOLib.h>
#include "GpuListAccelerator.h"
#include "GpuListDriver.h"
#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "gpulist: " fmt, ##__VA_ARGS__)

kern_return_t IMPL(GpuListAccelerator, Start) { return Start(provider, SUPERDISPATCH); }

kern_return_t IMPL(GpuListDriver, Start) {
    kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    IOService *accel = nullptr;
    r = Create(this, "AcceleratorProperties", &accel);
    LOG("Create: 0x%x, %d", r, accel != nullptr);
    if (accel) {
        r = accel->RegisterService();
        LOG("RegisterService: 0x%x", r);
    }
    RegisterService();
    return kIOReturnSuccess;
}
