// SPDX-License-Identifier: MIT
// In place of dext/WindfallDriver.cpp on a Mac without a card (GitHub's): the same service on some other PCI device that it never
// touches, with memory for VRAM and a ring that is done with everything at once. The programs, Metal and the plug-in are real.
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOUserClient.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSString.h>

#include "WindfallDriver.h"
#include "accel.hpp"
#include "metal_entry.hpp"

using namespace windfall::mac;

struct WindfallDriver_IVars {
    IOLock *lock;
    IOBufferMemoryDescriptor *memory;
    volatile uint32_t *vram;
    MetalEntry metal;
    Accel accel;
};

namespace {
constexpr uint64_t kVram = 256u << 20;
WindfallDriver_IVars *vars(void *ctx) { return static_cast<WindfallDriver_IVars *>(ctx); }

constexpr Io kIo = {
    .ctx = nullptr,
    .regRead = [](void *c, uint64_t at) {
        const Accel &a = vars(c)->accel;
        return at == uint64_t(a.rptrReg) * 4 ? uint32_t(a.wptr & a.ringMask) : 0u;
    },
    .regWrite = [](void *, uint64_t, uint32_t) {},
    .vramRead = [](void *c, uint64_t at) { return at == vars(c)->accel.fenceOffset ? vars(c)->accel.seq : vars(c)->vram[at / 4]; },
    .vramWrite = [](void *c, uint64_t at, uint32_t v) { vars(c)->vram[at / 4] = v; },
    .startDma = [](void *) {},
    .lock = [](void *c) { IOLockLock(vars(c)->lock); },
    .unlock = [](void *c) { IOLockUnlock(vars(c)->lock); },
    .sleepUs = [](void *, uint64_t us) { IODelay(us); },
};
} // namespace

bool WindfallDriver::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallDriver_IVars, 1);
    if (!ivars) return false;
    ivars->lock = IOLockAlloc();
    ivars->metal.lock = IOLockAlloc();
    return ivars->lock && ivars->metal.lock;
}

void WindfallDriver::free() {
    if (ivars) {
        OSSafeReleaseNULL(ivars->memory);
        if (ivars->lock) IOLockFree(ivars->lock);
        metal_entry_free(ivars->metal);
    }
    IOSafeDeleteNULL(ivars, WindfallDriver_IVars, 1);
    super::free();
}

kern_return_t IMPL(WindfallDriver, Start) {
    kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    r = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, kVram, IOVMPageSize, &ivars->memory);
    if (r) return r;
    ivars->memory->SetLength(kVram);
    IOAddressSegment range = {};
    r = ivars->memory->GetAddressRange(&range);
    if (r) return r;
    ivars->vram = reinterpret_cast<volatile uint32_t *>(range.address);
    Accel &a = ivars->accel;
    a.io = kIo;
    a.io.ctx = ivars;
    a.vramBytes = kVram, a.regsBytes = 1u << 20;
    a.device = 0x7550, a.revision = 0xc0;
    a.caps = WF_CAP_IDS | WF_CAP_COHERENT;
    SetName(WF_SERVICE_CLASS);
    return RegisterService();
}

kern_return_t IMPL(WindfallDriver, Stop) {
    ivars->accel.gone = true;
    ivars->accel.ready = false;
    metal_entry(this, ivars->metal, false, nullptr);
    return Stop(provider, SUPERDISPATCH);
}

#ifdef WF_POWER_STATE
kern_return_t IMPL(WindfallDriver, SetPowerState) { return SetPowerState(powerFlags, SUPERDISPATCH); }
#endif

kern_return_t IMPL(WindfallDriver, NewUserClient) {
    IOService *service = nullptr;
    const kern_return_t r = Create(this, "UserClientProperties", &service);
    if (!r) *client = OSDynamicCast(IOUserClient, service);
    return r;
}

kern_return_t WindfallDriver::Call(const void *client, uint64_t selector, IOUserClientMethodArguments *args) {
    Accel &a = ivars->accel;
    Result r = kSuccess;
    if (selector == WF_SEL_HANDOFF && args->scalarInputCount > 1 && !args->scalarInput[1]) a.ready = false; // as an Nvidia card stops
    else r = call(a, client, selector, args->scalarInput, args->scalarInputCount, args->scalarOutput, &args->scalarOutputCount);
    metal_entry(this, ivars->metal, a.ready && !a.gone, "Windfall stand-in");
    return r;
}

void WindfallDriver::Closed(const void *client) { client_closed(ivars->accel, client); }

kern_return_t WindfallDriver::CopyMemory(uint64_t type, uint64_t *options, IOMemoryDescriptor **memory) {
    if (type != WF_MAP_VRAM || !memory) return kIOReturnUnsupported;
    if (options) *options = 0;
    ivars->memory->retain();
    *memory = ivars->memory;
    return kIOReturnSuccess;
}
