// SPDX-License-Identifier: MIT
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOUserClient.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "WindfallSound.h"
#include "WindfallSoundClient.h"
#include "windfall_sound_abi.h"

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "windfall sound: " fmt, ##__VA_ARGS__)

struct WindfallSound_IVars {
    IOPCIDevice *pci;
    uint8_t regsIndex;
    bool taken;
    IOBufferMemoryDescriptor *memory;
    IODMACommand *dma;
    uint64_t bus;
};

namespace {
void set_command(IOPCIDevice *pci, uint16_t set, uint16_t clear) {
    uint16_t v = 0;
    pci->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &v);
    pci->ConfigurationWrite16(kIOPCIConfigurationOffsetCommand, uint16_t((v & ~clear) | set));
}
} // namespace

bool WindfallSound::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallSound_IVars, 1);
    return ivars != nullptr;
}

void WindfallSound::free() {
    if (ivars) {
        CloseFunction();
        OSSafeReleaseNULL(ivars->pci);
    }
    IOSafeDeleteNULL(ivars, WindfallSound_IVars, 1);
    super::free();
}

kern_return_t WindfallSound::OpenFunction() {
    IOPCIDevice *const pci = ivars->pci;
    set_command(pci, kIOPCICommandMemorySpace, kIOPCICommandBusMaster);
    uint64_t bytes = 0;
    uint8_t type = 0;
    kern_return_t r = pci->GetBARInfo(0, &ivars->regsIndex, &bytes, &type);
    if (r || bytes < WF_SOUND_REG_BYTES) {
        LOG("no registers (0x%x, %llu bytes)", r, bytes);
        return r ? r : kIOReturnNoSpace;
    }
    r = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, WF_SOUND_RAM_BYTES, IOVMPageSize, &ivars->memory);
    if (r) return r;
    ivars->memory->SetLength(WF_SOUND_RAM_BYTES);
    IODMACommandSpecification spec = {};
    spec.options = kIODMACommandSpecificationNoOptions;
    spec.maxAddressBits = 39; // as for the card's host window
    r = IODMACommand::Create(pci, kIODMACommandCreateNoOptions, &spec, &ivars->dma);
    if (r) return r;
    uint64_t flags = 0;
    IOAddressSegment segments[8] = {};
    uint32_t count = 8;
    r = ivars->dma->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, ivars->memory, 0, WF_SOUND_RAM_BYTES, &flags, &count, segments);
    if (r) {
        OSSafeReleaseNULL(ivars->dma); // nothing to complete
        return r;
    }
    LOG("%llu KiB of registers; its memory: %u segments, the first at 0x%llx", bytes >> 10, count, segments[0].address);
    if (count != 1) return kIOReturnNoResources;
    ivars->bus = segments[0].address;
    return kIOReturnSuccess;
}

void WindfallSound::CloseFunction() {
    if (ivars->dma) ivars->dma->CompleteDMA(kIODMACommandCompleteDMANoOptions);
    OSSafeReleaseNULL(ivars->dma);
    OSSafeReleaseNULL(ivars->memory);
    ivars->bus = 0;
}

kern_return_t IMPL(WindfallSound, Start) {
    kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    IOPCIDevice *const pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return kIOReturnNoDevice;
    r = pci->Open(this, 0);
    if (r) {
        LOG("another driver has the function (0x%x)", r);
        return r;
    }
    pci->retain();
    ivars->pci = pci;
    r = OpenFunction();
    if (r) {
        CloseFunction(); // DMA was never on
        pci->Close(this, 0);
        OSSafeReleaseNULL(ivars->pci);
        return r;
    }
    SetName(WF_SOUND_FUNCTION); // programs look for it by this name
    r = RegisterService();
    LOG("started (0x%x)", r);
    return r;
}

kern_return_t IMPL(WindfallSound, Stop) {
    if (ivars->pci) set_command(ivars->pci, 0, kIOPCICommandBusMaster); // before its memory goes back to macOS
    CloseFunction();
    if (ivars->pci) ivars->pci->Close(this, 0);
    return Stop(provider, SUPERDISPATCH);
}

// The program lets go of the function while the card is stopped, which it is before the Mac sleeps
kern_return_t IMPL(WindfallSound, SetPowerState) {
    if (ivars->pci && ivars->bus) {
        if (powerFlags == kIOServicePowerCapabilityOff) set_command(ivars->pci, 0, kIOPCICommandBusMaster);
        else if (powerFlags == kIOServicePowerCapabilityOn) set_command(ivars->pci, kIOPCICommandMemorySpace | (ivars->taken ? kIOPCICommandBusMaster : 0), 0);
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
}

kern_return_t IMPL(WindfallSound, NewUserClient) {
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

bool WindfallSound::Take() {
    if (!ivars->bus || __atomic_exchange_n(&ivars->taken, true, __ATOMIC_ACQ_REL)) return false;
    set_command(ivars->pci, kIOPCICommandMemorySpace | kIOPCICommandBusMaster, 0);
    return true;
}
void WindfallSound::Leave() {
    if (ivars->pci) set_command(ivars->pci, 0, kIOPCICommandBusMaster); // the program may have died with the stream running
    __atomic_store_n(&ivars->taken, false, __ATOMIC_RELEASE);
}
uint64_t WindfallSound::Bus() { return ivars->bus; }

kern_return_t WindfallSound::CopyMemory(uint64_t type, uint64_t *options, IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    if (!ivars->bus) return kIOReturnNotAttached;
    if (options) *options = 0;
    if (type == WF_SOUND_REGS) return ivars->pci->_CopyDeviceMemoryWithIndex(ivars->regsIndex, memory, this);
    if (type != WF_SOUND_RAM) return kIOReturnUnsupported;
    ivars->memory->retain();
    *memory = ivars->memory;
    return kIOReturnSuccess;
}
