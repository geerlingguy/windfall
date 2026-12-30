// SPDX-License-Identifier: MIT
// WindfallAccelerator on a stock Mac: opens the card, gives its BARs and a host window to clients, and leaves the rest
// to accel.hpp. Posting and firmware are windfall-amdgpu's, as on the other hosts.
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOUserClient.h>
#include <DriverKit/OSData.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSString.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "WindfallDriver.h"
#include "accel.hpp"
#include "metal_entry.hpp"

using namespace windfall::mac;

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "windfall: " fmt, ##__VA_ARGS__)

struct WindfallDriver_IVars {
    IOPCIDevice *pci;
    uint8_t vramIndex, regsIndex; // for MemoryRead32
    IOLock *lock;
    IOBufferMemoryDescriptor *hostMemory;
    IOMemoryDescriptor *hostView; // the part of hostMemory that is the host window
    IODMACommand *hostDma;
    MetalEntry metal;
    Accel accel;
};

namespace {
WindfallDriver_IVars *vars(void *ctx) { return static_cast<WindfallDriver_IVars *>(ctx); }

void set_command(IOPCIDevice *pci, uint16_t set, uint16_t clear) {
    uint16_t v = 0;
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &v);
    pci->ConfigurationWrite16(kIOPCIConfigurationOffsetCommand, uint16_t((v & ~clear) | set));
}

void log_config(IOPCIDevice *pci, const char *when) {
    uint32_t v[10] = {}; // ID, command and status, ..., address registers
    for (uint32_t i = 0; i < 10; ++i) pci->ConfigurationRead32(i * 4, &v[i]);
    LOG("%s: card %08x, command %08x, addresses %08x %08x %08x %08x %08x %08x", when, v[0], v[1], v[4], v[5], v[6], v[7], v[8], v[9]);
}

// A card that lost its power while the Mac slept: macOS has given up on it, and dropped the configuration it had saved. A reset would
// save the empty one and restore that.
bool lost(IOPCIDevice *pci) {
    uint32_t id = 0, bar[2] = {};
    pci->ConfigurationRead32(kIOPCIConfigurationOffsetVendorID, &id);
    pci->ConfigurationRead32(kIOPCIConfigurationOffsetBaseAddress0, &bar[0]);
    pci->ConfigurationRead32(kIOPCIConfigurationOffsetBaseAddress1, &bar[1]);
    return id == 0xffffffffu || !id || (!(bar[0] & ~15u) && !(bar[1] & ~15u));
}

// macOS saves the PCI configuration before a reset and restores it afterwards. TinyGPU's order (MIT): an AMD card's function
// reset is left out, as only a reset of the bus is known to restart a Navi 22's security processor.
Result reset_card(void *c, uint64_t how) {
    IOPCIDevice *const pci = vars(c)->pci;
    if (how == WF_RESET_REPLUG) {
        uint32_t id = 0xffffffffu, tries = 0;
        do { // a dock's own power supply takes some seconds to turn on
            if (tries) IOSleep(100);
            pci->ConfigurationRead32(kIOPCIConfigurationOffsetVendorID, &id);
        } while ((id == 0xffffffffu || !id || id == 0xffff0001u) && ++tries < 150);
        log_config(pci, "before the reset");
        const kern_return_t r = pci->Reset(kIOPCIDeviceResetTypeHotReset, kIOPCIDeviceResetOptionTerminate);
        LOG("%s after %u ms; bus reset, and macOS looks for the card anew (0x%x)", tries < 150 ? "it answered" : "still no answer", tries * 100, r);
        return r;
    }
    if (lost(pci)) {
        LOG("the card has lost its PCI configuration");
        return kIOReturnNotAttached;
    }
    if (how == WF_RESET_RESTORE) {
        const kern_return_t r = pci->RestoreDeviceState();
        set_command(pci, kIOPCICommandMemorySpace, kIOPCICommandBusMaster); // it was saved with the DMA on
        return r;
    }
    kern_return_t r = vars(c)->accel.nvidia ? pci->Reset(kIOPCIDeviceResetTypeFunctionReset) : kIOReturnUnsupported;
    const bool function = !r;
    if (r) r = pci->Reset(kIOPCIDeviceResetTypeHotReset);
    LOG("%s reset of the card (0x%x)", function ? "function" : "bus", r);
    if (!r && lost(pci)) return kIOReturnNotAttached; // macOS says that a function reset worked even if nothing answered
    set_command(pci, kIOPCICommandMemorySpace, kIOPCICommandBusMaster);
    return r;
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
    [](void *c) {
        if (!lost(vars(c)->pci)) vars(c)->pci->SaveDeviceState();
        set_command(vars(c)->pci, 0, kIOPCICommandBusMaster);
    },
    reset_card,
    [](void *c) { IOLockLock(vars(c)->lock); },
    [](void *c) { IOLockUnlock(vars(c)->lock); },
    [](void *, uint64_t us) { us < 1000 ? IODelay(us) : IOSleep(us / 1000); },
};

const char *model(uint16_t device, uint8_t revision) {
    switch (device) {
    case 0x67df: return revision == 0xe7 ? "AMD Radeon RX 580" : "AMD Radeon RX 400/500 Series";
    case 0x67ef: // amdgpu.ids
        return revision == 0xc1 || revision == 0xc5 || revision == 0xcf || revision == 0xff ? "AMD Radeon RX 460"
               : revision == 0xe0 || revision == 0xe5 || revision == 0xe7                   ? "AMD Radeon RX 560"
                                                                                            : "AMD Radeon RX 400/500 Series";
    case 0x67ff: return revision == 0xc1 || revision == 0xcf || revision == 0xef ? "AMD Radeon RX 560" : "AMD Radeon RX 400/500 Series";
    case 0x73df: return revision == 0xc1 ? "AMD Radeon RX 6700 XT" : "AMD Radeon Graphics";
    case 0x2503:
    case 0x2504: return "NVIDIA GeForce RTX 3060";
    case 0x2571: return "NVIDIA RTX A2000 12GB";
    case 0x24b0: return "NVIDIA RTX A4000";
    case 0x2bb4: return "NVIDIA RTX PRO 6000 Blackwell Max-Q";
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
    ivars->metal.lock = IOLockAlloc();
    return ivars->lock && ivars->metal.lock;
}

void WindfallDriver::free() {
    if (ivars) {
        CloseCard();
        OSSafeReleaseNULL(ivars->pci);
        if (ivars->lock) IOLockFree(ivars->lock);
        metal_entry_free(ivars->metal);
    }
    IOSafeDeleteNULL(ivars, WindfallDriver_IVars, 1);
    super::free();
}

// The card may use one piece of the Mac's memory: contiguous for it, and at an address its page table can map.
// Without one, clients copy with the CPU.
void WindfallDriver::MakeHostWindow() {
    for (uint64_t bytes = 256u << 20; bytes >= 16u << 20; bytes >>= 1) {
        IOBufferMemoryDescriptor *memory = nullptr;
        IODMACommand *dma = nullptr;
        IOMemoryDescriptor *view = nullptr;
        const uint64_t capacity = bytes + kHostPage; // room to start at a 4 MiB piece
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
    set_command(pci, kIOPCICommandMemorySpace, kIOPCICommandBusMaster); // no DMA before HANDOFF on AMD's
    uint16_t vendor = 0, subsystemVendor = 0, subsystem = 0;
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetVendorID, &vendor);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetDeviceID, &a.device);
    pci->ConfigurationRead8(kIOPCIConfigurationOffsetRevisionID, &a.revision);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetSubSystemVendorID, &subsystemVendor);
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetSubSystemID, &subsystem);
    a.subsystem = subsystemVendor | uint32_t(subsystem) << 16;
    uint8_t type = 0;
    a.nvidia = vendor == 0x10de;
    kern_return_t r = pci->GetBARInfo(a.nvidia ? 1 : 0, &ivars->vramIndex, &a.vramBytes, &type);
    if (!r) r = pci->GetBARInfo(a.nvidia ? 0 : 5, &ivars->regsIndex, &a.regsBytes, &type);
    LOG("card %04x:%04x rev %02x: %llu MiB of VRAM in reach, %llu KiB of registers (0x%x)", vendor, a.device, a.revision,
        a.vramBytes >> 20, a.regsBytes >> 10, r);
    if (r) return r;
    // What windfall-amdgpu or windfall-nvidia needs
    if (a.nvidia ? a.vramBytes < 128u << 20 || a.regsBytes < 16u << 20 : a.vramBytes < 224u << 20 || a.regsBytes < 256u << 10) {
        LOG("macOS gave the card too little address space");
        return kIOReturnNoSpace;
    }
    a.io = kIo;
    a.io.ctx = ivars;
    MakeHostWindow();
    a.caps = WF_CAP_IDS | WF_CAP_COHERENT | WF_CAP_RESET | (a.hostBytes ? WF_CAP_HOST_WINDOW : 0u);
    // Nvidia's firmware works from the host window before HANDOFF. The IOMMU keeps the card from everything else.
    if (a.nvidia) set_command(pci, kIOPCICommandBusMaster, 0);
    return kIOReturnSuccess;
}

void WindfallDriver::CloseCard() {
    ivars->accel.closed = true;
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
    metal_entry(this, ivars->metal, false, nullptr); // it holds on to the driver
    if (pci) pci->Close(this, 0); // released in free(): a client's last WAIT may still look at it
    return Stop(provider, SUPERDISPATCH);
}

// A sleeping Mac turns the PCIe tunnel off, and an access to the card may then hang the Mac. windfall-keeper has stopped the card
// by now, if it runs. Otherwise the card's state is lost here, and the next start resets it.
kern_return_t IMPL(WindfallDriver, SetPowerState) {
    Accel &a = ivars->accel;
    if (a.io.ctx && !a.closed) {
        LOG("power state %u%s", powerFlags, a.ready ? ", the card is running" : "");
        log_config(ivars->pci, "PCI");
        if (powerFlags == kIOServicePowerCapabilityOff) {
            quiet(a);
        } else if (powerFlags == kIOServicePowerCapabilityOn && !a.ready) { // macOS has restored the PCI configuration
            a.io.lock(a.io.ctx);
            a.gone = false;
            set_command(ivars->pci, kIOPCICommandMemorySpace | (a.nvidia ? kIOPCICommandBusMaster : 0), a.nvidia ? 0 : kIOPCICommandBusMaster);
            a.io.unlock(a.io.ctx);
        }
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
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
    OSData *const data = args->structureInput;
    Accel &a = ivars->accel;
    const Result r = call(a, client, selector, args->scalarInput, args->scalarInputCount, args->scalarOutput,
                          &args->scalarOutputCount, data ? data->getBytesNoCopy() : nullptr, data ? data->getLength() : 0);
    metal_entry(this, ivars->metal, a.ready && !a.gone, model(a.device, a.revision)); // the card may have started or stopped
    return r;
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
