// SPDX-License-Identifier: MIT
#include <DriverKit/DriverKit.h>
#include <DriverKit/IOLib.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "WindfallSound.h"
#include "WindfallSoundClient.h"
#include "windfall_sound_abi.h"

struct WindfallSoundClient_IVars {
    WindfallSound *sound;
    bool taken;
};

bool WindfallSoundClient::init() {
    if (!super::init()) return false;
    ivars = IONewZero(WindfallSoundClient_IVars, 1);
    return ivars != nullptr;
}

void WindfallSoundClient::free() {
    if (ivars) OSSafeReleaseNULL(ivars->sound);
    IOSafeDeleteNULL(ivars, WindfallSoundClient_IVars, 1);
    super::free();
}

kern_return_t IMPL(WindfallSoundClient, Start) {
    const kern_return_t r = Start(provider, SUPERDISPATCH);
    if (r) return r;
    ivars->sound = OSDynamicCast(WindfallSound, provider);
    if (!ivars->sound) return kIOReturnBadArgument;
    ivars->sound->retain();
    ivars->taken = ivars->sound->Take();
    return ivars->taken ? kIOReturnSuccess : kIOReturnExclusiveAccess;
}

// Also when the client's process ends without closing it
kern_return_t IMPL(WindfallSoundClient, Stop) {
    if (ivars->taken) ivars->sound->Leave();
    ivars->taken = false;
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t WindfallSoundClient::ExternalMethod(uint64_t selector, IOUserClientMethodArguments *arguments,
                                                  const IOUserClientMethodDispatch *, OSObject *, void *) {
    if (!ivars->taken) return kIOReturnNotAttached;
    if (selector != WF_SOUND_WHERE || !arguments || !arguments->scalarOutput || arguments->scalarOutputCount < 1) return kIOReturnBadArgument;
    arguments->scalarOutput[0] = ivars->sound->Bus();
    arguments->scalarOutputCount = 1;
    return arguments->scalarOutput[0] ? kIOReturnSuccess : kIOReturnNotAttached;
}

kern_return_t IMPL(WindfallSoundClient, CopyClientMemoryForType) {
    if (!ivars->taken) return kIOReturnNotAttached;
    return ivars->sound->CopyMemory(type, options, memory);
}
