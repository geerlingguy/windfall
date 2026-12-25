// SPDX-License-Identifier: MIT
#pragma once
// Compile-only stand-in for a host's kernel KPI layer (pectin's and Malum's vma2_kpi.hpp), so CI can build
// kernel/windfall_accel.cpp for every host configuration without Apple's kernel. Declarations only: never linked.
#include <stddef.h>
#include <stdint.h>

namespace wfci {
using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using task_t = void *;
struct OSObject;
struct OSMetaClass;
struct OSDictionary;
struct IOService;
struct IOUserClient;
struct IOMemoryDescriptor;
struct IOBufferMemoryDescriptor;
struct IOLock;
struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    const void *structureInput;
    uint32_t structureInputSize;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount;
};
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bcU);
inline constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bdU);
inline constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2U);
inline constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1U);
inline constexpr IOReturn kIOReturnBusy = static_cast<IOReturn>(0xe00002d5U);
inline constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8U);
inline constexpr uint32_t kIODirectionInOut = 3;

struct MmioRegion {
    bool map(uint64_t phys, uint64_t bytes) noexcept;
    bool valid() const noexcept;
    uint32_t rd32(uint64_t off) const noexcept;
    void wr32(uint64_t off, uint32_t v) const noexcept;
};
using MetaFactory = OSObject *(*)(const OSMetaClass *);
struct CustomMetaClass {
    bool init(const char *name, const void *super, uint32_t size, MetaFactory factory) noexcept;
    const OSMetaClass *as_meta() const noexcept;
};
uint64_t *clone_vtable(const void *vtable, unsigned slots) noexcept;
template <class F> void set_vslot(uint64_t *table, unsigned slot, F fn) noexcept {
    table[slot] = reinterpret_cast<uintptr_t>(fn);
}
void install_vptr(void *object, uint64_t *table) noexcept;
void mem_zero(void *p, size_t n) noexcept;
void klog(const char *fmt, ...) noexcept __attribute__((format(printf, 1, 2)));
void cpu_cache_clean_inv(void *p, size_t n) noexcept;
int make_current_thread_realtime(uint32_t period_us, uint32_t computation_us) noexcept;
struct DmaRegion {
    IOBufferMemoryDescriptor *desc;
    uint64_t phys;
    size_t size_bytes;
    bool alloc(size_t bytes, size_t alignment) noexcept;
};
struct ScanoutView {
    uint64_t phys;
    uint32_t width, height, pitch, flip;
    uint64_t cursor;
    int32_t cursor_x, cursor_y;
    uint32_t cursor_w, cursor_h, cursor_pitch;
    uint64_t swap;
};
namespace kpi {
enum : unsigned {
    kSlotDtorD1, kSlotDtorD0, kSlotGetMetaClass, kSlotNewUserClient4, kSlotNewUserClient5, kSlotUCClientClose,
    kSlotUCClientMemoryForType, kSlotUCExternalMethod, kVtableSlotsIOUserClient = 300, kVtableSlotsIOGPU = 300,
    kVtableSlotsIOAccelerator = 300,
};
}
} // namespace wfci

using namespace wfci;
extern "C" {
extern const uint64_t kpi_gMetaClass_IOGPU, kpi_gMetaClass_IOAccelerator, kpi_gMetaClass_IOUserClient;
extern const uint64_t kpi_vtable_IOUserClient[], kpi_vtable_IOGPU[], kpi_vtable_IOAccelerator[];
void *kpi_IOMallocData(size_t);
void kpi_IOFreeData(void *, size_t);
IOLock *kpi_IOLockAlloc();
void kpi_IOLockLock(IOLock *);
void kpi_IOLockUnlock(IOLock *);
void kpi_IODelay(uint32_t);
void kpi_IOSleep(uint32_t);
void kpi_clock_get_uptime(uint64_t *);
void kpi_absolutetime_to_nanoseconds(uint64_t, uint64_t *);
void kpi_nanoseconds_to_absolutetime(uint64_t, uint64_t *);
void *kpi_IOCreateThread(void (*)(void *), void *);
int kpi_IOLockSleep(IOLock *, void *, uint32_t);
int kpi_IOLockSleepDeadline(IOLock *, void *, uint64_t, uint32_t);
void kpi_IOLockWakeup(IOLock *, void *, bool);
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *);
IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(uint64_t, uint64_t, uint32_t);
void kpi_OSObject_retain(const OSObject *);
void kpi_OSObject_release(const OSObject *);
OSObject *kpi_OSData_withBytes(const void *, unsigned);
int kpi_OSKextLoadKextWithIdentifier(const char *);
void *kpi_OSMetaClass_preModLoad(const char *);
int kpi_OSMetaClass_postModLoad(void *);
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *);
void kpi_IOUserClient_ctor(void *, const OSMetaClass *);
void kpi_IOGPU_ctor(void *, const OSMetaClass *);
void kpi_IOAccelerator_ctor(void *, const OSMetaClass *);
IOReturn kpi_IOUserClient_clientHasPrivilege(void *, const char *);
bool kpi_IOUserClient_initWithTask4(void *, task_t, void *, uint32_t, OSDictionary *);
bool kpi_IOService_init(void *, OSDictionary *);
bool kpi_IOService_attach(void *, IOService *);
bool kpi_IOService_start(void *, IOService *);
void kpi_IOService_registerService(void *, uint32_t);
bool kpi_IOService_terminate(IOService *, uint32_t);
void kpi_IORegistryEntry_setName(void *, const char *, const void *);
void kpi_IORegistryEntry_setPropStr(void *, const char *, const char *);
void kpi_IORegistryEntry_setPropObj(void *, const char *, OSObject *);
void kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned);
}
