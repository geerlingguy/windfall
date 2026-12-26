// SPDX-License-Identifier: MIT
#pragma once
// What the VideoToolbox encoder and decoder of WindfallVideo.dylib share: CoreMedia's objects, the log, VRAM.
//
// VideoToolbox has no public interface for either. What its objects look like was worked out by
// https://github.com/mickys/nvenc (vt/nvencvt.c, docs/vt-encoder.md; MIT) for encoders, and is in WebKit's
// CMBaseObjectSPI.h and VTVideoDecoderSPI.h; the code is new.
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include "client.hpp"
#include "windfall_abi.h"

extern "C" {
typedef const struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClassID *CMBaseClassID;
#pragma pack(push, 4)
struct CMBaseClass {
    CMBaseClassVersion version;
    size_t derivedStorageSize;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
    OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const void *protocolTable;
};
#pragma pack(pop)
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, CMBaseClassID, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
}

namespace windfall::video {

// The version has 4 bytes on Intel and 8 on arm64. The padding puts the tables' pointers on 8-byte boundaries (the linker insists).
template <class T> struct alignas(8) Aligned {
    uint32_t padding[sizeof(CMBaseClassVersion) == 4 ? 1 : 2];
    T table;
};
static_assert(offsetof(Aligned<CMBaseClass>, table.derivedStorageSize) % 8 == 0);

// Not a global: what registers them runs before those are set.
inline bool logging() {
    static const bool on = getenv("WINDFALL_VIDEO_LOG") != nullptr;
    return on;
}
#define LOG(...) (logging() ? (void)(fprintf(stderr, "windfall video: " __VA_ARGS__), fputc('\n', stderr)) : (void)0)

// The VRAM aperture, mapped once for the process.
struct Vram {
    volatile uint8_t *at = nullptr;
    uint64_t bytes = 0;
    Vram() {
        const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(WF_SERVICE_CLASS));
        io_connect_t conn = 0;
        if (!service || IOServiceOpen(service, mach_task_self(), 0, &conn) != KERN_SUCCESS) return;
        IOObjectRelease(service);
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        if (IOConnectMapMemory64(conn, WF_MAP_VRAM, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS) return;
        at = reinterpret_cast<volatile uint8_t *>(address), bytes = size;
    }
};
inline const Vram &vram() {
    static const Vram v;
    return v;
}

template <class T> T *&self(CMBaseObjectRef o) { return *static_cast<T **>(CMBaseObjectGetDerivedStorage(o)); }

} // namespace windfall::video
