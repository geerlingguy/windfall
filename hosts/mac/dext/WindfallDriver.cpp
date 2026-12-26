// SPDX-License-Identifier: MIT
// WindfallAccelerator on a stock Mac: opens the card, gives its BARs and a host window to clients, and leaves the rest
// to accel.hpp. Posting and firmware are windfall-amdgpu's, as on the other hosts.
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOUserClient.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSString.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "WindfallDriver.h"
#include "accel.hpp"

using namespace windfall::mac;

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "windfall: " fmt, ##__VA_ARGS__)

struct WindfallDriver_IVars {
    IOPCIDevice *pci;
    uint8_t vramIndex, regsIndex; // for MemoryRead32
    IOLock *lock;
    IOBufferMemoryDescriptor *hostMemory;
    IOMemoryDescriptor *hostView; // the part of hostMemory that is the host window
    IODMACommand *hostDma;
    Accel accel;
};

namespace {
WindfallDriver_IVars *vars(void *ctx) { return static_cast<WindfallDriver_IVars *>(ctx); }

void set_command(IOPCIDevice *pci, uint16_t set, uint16_t clear) {
    uint16_t v = 0;
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &v);
    pci->ConfigurationWrite16(kIOPCIConfigurationOffsetCommand, uint16_t((v & ~clear) | set));
}

constexpr Io kIo = {
    nullptr,
    [](void *c, uint64_t at) {
        uint32_t v = 0xffffffffu;
        vars(c)->pci->MemoryRead32(vars(c)->regsIndex, at, &v);
        return v;
    },
    [](void *c, uint64_t at, uint32_t v) { vars(c)->pci->MemoryWrite32(vars(c)->regsIndex, at, v); },
    [](void *c, uint64_t at) {
        uint32_t v = 0xffffffffu;
        vars(c)->pci->MemoryRead32(vars(c)->vramIndex, at, &v);
        return v;
    },
    [](void *c, uint64_t at, uint32_t v) { vars(c)->pci->MemoryWrite32(vars(c)->vramIndex, at, v); },
    [](void *c) { set_command(vars(c)->pci, kIOPCICommandBusMaster, 0); },
    [](void *c) { IOLockLock(vars(c)->lock); },
    [](void *c) { IOLockUnlock(vars(c)->lock); },
    [](void *, uint64_t us) { us < 1000 ? IODelay(us) : IOSleep(us / 1000); },
};

const char *model(uint16_t device, uint8_t revision) {
    switch (device) {
    case 0x73df: return revision == 0xc1 ? "AMD Radeon RX 6700 XT" : "AMD Radeon Graphics";
    case 0x7470: return "AMD Radeon PRO W7700";
    case 0x7550: return revision == 0xc0 ? "AMD Radeon RX 9070 XT" : revision == 0xc3 ? "AMD Radeon RX 9070" : "AMD Radeon Graphics";
    default: return "AMD Radeon Graphics";
    }
}
} // namespace

bool WindfallDriver::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallDriver_IVars, 1);
    if (!ivars) return false;
    ivars->lock = IOLockAlloc();
    return ivars->lock != nullptr;
}

void WindfallDriver::free() {
    if (ivars) {
        CloseCard();
        OSSafeReleaseNULL(ivars->pci);
        if (ivars->lock) IOLockFree(ivars->lock);
    }
    IOSafeDeleteNULL(ivars, WindfallDriver_IVars, 1);
    super::free();
}

// The card may use one piece of the Mac's memory: contiguous for it, and at an address its page table can map.
// Without one, clients copy with the CPU.
void WindfallDriver::MakeHostWindow() {
    constexpr uint64_t kPage = 2u << 20;
    for (uint64_t bytes = 256u << 20; bytes >= 16u << 20; bytes >>= 1) {
        IOBufferMemoryDescriptor *memory = nullptr;
        IODMACommand *dma = nullptr;
        IOMemoryDescriptor *view = nullptr;
        const uint64_t capacity = bytes + kPage; // room to start at a 2 MiB page
        if (IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, capacity, IOVMPageSize, &memory)) continue;
        memory->SetLength(capacity);
        IODMACommandSpecification spec = {};
        spec.options = kIODMACommandSpecificationNoOptions;
        spec.maxAddressBits = 39;
        uint64_t flags = 0, at = 0, usable = 0;
        IOAddressSegment segments[32] = {};
        uint32_t count = 32;
        if (!IODMACommand::Create(ivars->pci, kIODMACommandCreateNoOptions, &spec, &dma) &&
            !dma->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, memory, 0, capacity, &flags, &count, segments)) {
            if (count == 1) usable = host_window(segments[0].address, segments[0].length, at);
            if (usable > bytes) usable = bytes;
            LOG("%llu MiB for the host window: %u segments, the first at 0x%llx", bytes >> 20, count, segments[0].address);
            if (usable == bytes &&
                !IOMemoryDescriptor::CreateSubMemoryDescriptor(kIOMemoryDirectionInOut, at, usable, memory, &view)) {
                ivars->hostMemory = memory, ivars->hostDma = dma, ivars->hostView = view;
                ivars->accel.hostBus = segments[0].address + at;
                ivars->accel.hostBytes = usable;
                return;
            }
            dma->CompleteDMA(kIODMACommandCompleteDMANoOptions);
        }
        OSSafeReleaseNULL(dma);
        OSSafeReleaseNULL(memory);
    }
    LOG("no host window: clients copy with the CPU");
}

kern_return_t WindfallDriver::OpenCard() {
    IOPCIDevice *const pci = ivars->pci;
    Accel &a = ivars->accel;
    set_command(pci, kIOPCICommandMemorySpace, kIOPCICommandBusMaster); // no DMA before HANDOFF
    uint16_t vendor = 0, subsystemVendor = 0, subsystem = 0;
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetVendorID, &vendor);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetDeviceID, &a.device);
    pci->ConfigurationRead8(kIOPCIConfigurationOffsetRevisionID, &a.revision);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetSubSystemVendorID, &subsystemVendor);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetSubSystemID, &subsystem);
    a.subsystem = subsystemVendor | uint32_t(subsystem) << 16;
    uint8_t type = 0;
    kern_return_t r = pci->GetBARInfo(0, &ivars->vramIndex, &a.vramBytes, &type);
    if (!r) r = pci->GetBARInfo(5, &ivars->regsIndex, &a.regsBytes, &type);
    LOG("card %04x:%04x rev %02x: BAR0 %llu MiB, BAR5 %llu KiB (0x%x)", vendor, a.device, a.revision, a.vramBytes >> 20,
        a.regsBytes >> 10, r);
    if (r) return r;
    if (a.vramBytes < 224u << 20 || a.regsBytes < 256u << 10) { // what windfall-amdgpu needs
        LOG("macOS gave the card too little address space");
        return kIOReturnNoSpace;
    }
    a.io = kIo;
    a.io.ctx = ivars;
    MakeHostWindow();
    a.caps = WF_CAP_IDS | WF_CAP_COHERENT | (a.hostBytes ? WF_CAP_HOST_WINDOW : 0u);
    return kIOReturnSuccess;
}

void WindfallDriver::CloseCard() {
    ivars->accel.gone = true;
    ivars->accel.ready = false;
    if (ivars->hostDma) ivars->hostDma->CompleteDMA(kIODMACommandCompleteDMANoOptions);
    OSSafeReleaseNULL(ivars->hostDma);
    OSSafeReleaseNULL(ivars->hostView);
    OSSafeReleaseNULL(ivars->hostMemory);
}

kern_return_t IMPL(WindfallDriver, Start) {
    kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    IOPCIDevice *const pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return kIOReturnNoDevice;
    r = pci->Open(this, 0);
    if (r) {
        LOG("another driver has the card (0x%x); TinyGPU, for example, must be uninstalled first", r);
        return r;
    }
    pci->retain();
    ivars->pci = pci;
    r = OpenCard();
    if (r) {
        CloseCard(); // DMA was never on
        pci->Close(this, 0);
        OSSafeReleaseNULL(ivars->pci);
        return r;
    }
    if (OSDictionary *properties = OSDictionary::withCapacity(1)) { // the Metal device's name
        if (OSString *name = OSString::withCString(model(ivars->accel.device, ivars->accel.revision))) {
            properties->setObject("model", name);
            name->release();
        }
        SetProperties(properties);
        properties->release();
    }
    SetName(WF_SERVICE_CLASS); // clients look for it by this name: its class in the registry is IOUserService
    r = RegisterService();
    LOG("started (0x%x)", r);
    return r;
}

kern_return_t IMPL(WindfallDriver, Stop) {
    LOG("stopped");
    IOPCIDevice *const pci = ivars->pci;
    ivars->accel.gone = true;
    if (pci) set_command(pci, 0, kIOPCICommandBusMaster); // before the host window goes back to macOS
    CloseCard();
    if (pci) pci->Close(this, 0); // released in free(): a client's last WAIT may still look at it
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t IMPL(WindfallDriver, NewUserClient) {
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

kern_return_t WindfallDriver::Call(const void *client, uint64_t selector, IOUserClientMethodArguments *args) {
    return call(ivars->accel, client, selector, args->scalarInput, args->scalarInputCount, args->scalarOutput,
                &args->scalarOutputCount);
}

void WindfallDriver::Closed(const void *client) { client_closed(ivars->accel, client); }

kern_return_t WindfallDriver::CopyMemory(uint64_t type, uint64_t *options, IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    if (ivars->accel.gone) return kIOReturnNotAttached;
    if (options) *options = 0;
    switch (type) {
    case WF_MAP_VRAM: return ivars->pci->_CopyDeviceMemoryWithIndex(ivars->vramIndex, memory, this);
    case WF_MAP_REGS: return ivars->pci->_CopyDeviceMemoryWithIndex(ivars->regsIndex, memory, this);
    case WF_MAP_HOST_WINDOW:
    case WF_MAP_HOST_WINDOW | WF_MAP_CACHED:
        if (!ivars->hostView) return kIOReturnNotReady;
        ivars->hostView->retain();
        *memory = ivars->hostView;
        return kIOReturnSuccess;
    default: return kIOReturnUnsupported; // the VBIOS too: windfall-amdgpu takes it from a file
    }
}
