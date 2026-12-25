// SPDX-License-Identifier: MIT
#pragma once
// The kernel interface of the Pi 5 module: the functions of macOS 27.2.1's vma2 kernel (26B131) that Windfall
// calls, under their Mach-O names. windfall-image binds them to the installed kernel by those names and checks
// the method table slots (kpi.cpp). Adapted from Pectin's kernel/runtime (MIT, copyright (c) 2026 pectin
// contributors), cut to what the module uses.
#include <stddef.h>
#include <stdint.h>

namespace windfall {
using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IOByteCount = uint64_t;
using task_t = void *;
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bcU);
inline constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bdU);
inline constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1U);
inline constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2U);
inline constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7U);
inline constexpr IOReturn kIOReturnBusy = static_cast<IOReturn>(0xe00002d5U);
inline constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8U);
inline constexpr IOReturn kIOReturnNotFound = static_cast<IOReturn>(0xe00002f0U);
inline constexpr uint32_t kIODirectionInOut = 3;
inline constexpr size_t kHostPageSize = 16384;

struct OSObject;
struct OSMetaClass;
struct OSDictionary;
struct OSArray;
struct OSData;
struct IORegistryPlane;
struct IOService;
struct IOUserClient;
struct IOMemoryDescriptor;
struct IOBufferMemoryDescriptor;
struct IOLock;
struct IORecursiveLock;
struct IOExternalMethodDispatch;

struct IOExternalMethodArguments { // macOS 27, arm64
    uint32_t version, selector, asyncWakePort, pad0;
    uint64_t *asyncReference;
    uint32_t asyncReferenceCount, pad1;
    const uint64_t *scalarInput;
    uint32_t scalarInputCount, pad2;
    const void *structureInput;
    uint32_t structureInputSize, pad3;
    IOMemoryDescriptor *structureInputDescriptor;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount, pad4;
    void *structureOutput;
    uint32_t structureOutputSize, pad5;
    IOMemoryDescriptor *structureOutputDescriptor;
    uint32_t structureOutputMaximumSize, pad6;
};

// Method table slots and lengths of 26B131; kpi.cpp lists what windfall-image must find in them.
namespace kpi {
inline constexpr uint32_t kSlotDtorD1 = 0, kSlotDtorD0 = 1, kSlotGetMetaClass = 7, kSlotMetaClassAlloc = 21,
                          kSlotMatchPropertyTableScore = 205, kSlotMatchPropertyTable = 206, kSlotNewUserClient5 = 244,
                          kSlotNewUserClient4 = 245, kSlotUCExternalMethod = 272, kSlotUCClientClose = 292,
                          kSlotUCClientMemoryForType = 298;
inline constexpr uint32_t kVtableSlotsOSMetaClass = 30, kVtableSlotsIOService = 272, kVtableSlotsIOUserClient = 306,
                          kVtableSlotsIOAccelerator = 272, kVtableSlotsIOGPU = 322;
} // namespace kpi
} // namespace windfall

#define KPI(symbol) __asm__(symbol)
extern "C" {
void kpi_IODelay(unsigned us) KPI("_IODelay");
void kpi_IOSleep(unsigned ms) KPI("_IOSleep");
uintptr_t kpi_ml_io_map(uint64_t phys, uint64_t bytes) KPI("_ml_io_map");
void *kpi_IOMallocData(size_t bytes) KPI("_IOMallocData");
void kpi_IOFreeData(void *p, size_t bytes) KPI("_IOFreeData");
windfall::IOLock *kpi_IOLockAlloc() KPI("_IOLockAlloc");
void kpi_IOLockLock(windfall::IOLock *) KPI("_IOLockLock");
void kpi_IOLockUnlock(windfall::IOLock *) KPI("_IOLockUnlock");
void kpi_IORecursiveLockLock(windfall::IORecursiveLock *) KPI("_IORecursiveLockLock");
void kpi_IORecursiveLockUnlock(windfall::IORecursiveLock *) KPI("_IORecursiveLockUnlock");
int kpi_PE_parse_boot_argn(const char *name, void *out, int bytes) KPI("_PE_parse_boot_argn");
void kpi_clock_get_uptime(uint64_t *) KPI("_clock_get_uptime");
void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *ns) KPI("_absolutetime_to_nanoseconds");
int kpi_OSKextLoadKextWithIdentifier(const char *id) KPI("_OSKextLoadKextWithIdentifier");

void *kpi_OSMetaClass_preModLoad(const char *kmod) KPI("__ZN11OSMetaClass10preModLoadEPKc");
int kpi_OSMetaClass_postModLoad(void *handle) KPI("__ZN11OSMetaClass11postModLoadEPv");
void kpi_OSMetaClass_ctor(windfall::OSMetaClass *, const char *name, const windfall::OSMetaClass *super,
                          unsigned bytes) KPI("__ZN11OSMetaClassC2EPKcPKS_j");
void kpi_OSMetaClass_instanceConstructed(const windfall::OSMetaClass *) KPI("__ZNK11OSMetaClass19instanceConstructedEv");
void kpi_OSObject_release(const windfall::OSObject *) KPI("__ZNK8OSObject7releaseEv");
windfall::OSData *kpi_OSData_withBytes(const void *, unsigned bytes) KPI("__ZN6OSData9withBytesEPKvj");
windfall::OSObject *kpi_OSNumber_withNumber(uint64_t value, uint32_t bits) KPI("__ZN8OSNumber10withNumberEyj");
windfall::OSDictionary *kpi_OSDictionary_withCapacity(uint32_t) KPI("__ZN12OSDictionary12withCapacityEj");
bool kpi_OSDictionary_setObject(windfall::OSDictionary *, const char *key, const windfall::OSObject *)
    KPI("__ZN12OSDictionary9setObjectEPKcPK15OSMetaClassBase");
windfall::OSObject *kpi_OSDictionary_getObject(const windfall::OSDictionary *, const char *key)
    KPI("__ZNK12OSDictionary9getObjectEPKc");
windfall::OSArray *kpi_OSArray_withCapacity(uint32_t) KPI("__ZN7OSArray12withCapacityEj");
bool kpi_OSArray_setObject(windfall::OSArray *, const windfall::OSObject *) KPI("__ZN7OSArray9setObjectEPK15OSMetaClassBase");

windfall::IOService *kpi_IOService_getResourceService() KPI("__ZN9IOService18getResourceServiceEv");
void kpi_IOService_ctor(windfall::IOService *, const windfall::OSMetaClass *) KPI("__ZN9IOServiceC2EPK11OSMetaClass");
bool kpi_IOService_init(windfall::IOService *, windfall::OSDictionary *) KPI("__ZN9IOService4initEP12OSDictionary");
bool kpi_IOService_attach(windfall::IOService *, windfall::IOService *provider) KPI("__ZN9IOService6attachEPS_");
bool kpi_IOService_start(windfall::IOService *, windfall::IOService *provider) KPI("__ZN9IOService5startEPS_");
void kpi_IOService_registerService(windfall::IOService *, windfall::IOOptionBits) KPI("__ZN9IOService15registerServiceEj");
bool kpi_IOService_terminate(windfall::IOService *, windfall::IOOptionBits) KPI("__ZN9IOService9terminateEj");
void kpi_IORegistryEntry_setName(void *, const char *name, const windfall::IORegistryPlane *)
    KPI("__ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane");
bool kpi_IORegistryEntry_setPropStr(void *, const char *key, const char *) KPI("__ZN15IORegistryEntry11setPropertyEPKcS1_");
bool kpi_IORegistryEntry_setPropU64(void *, const char *key, uint64_t, unsigned bits)
    KPI("__ZN15IORegistryEntry11setPropertyEPKcyj");
bool kpi_IORegistryEntry_setPropObj(void *, const char *key, windfall::OSObject *)
    KPI("__ZN15IORegistryEntry11setPropertyEPKcP8OSObject");

void kpi_IOUserClient_ctor(void *, const windfall::OSMetaClass *) KPI("__ZN12IOUserClientC2EPK11OSMetaClass");
bool kpi_IOUserClient_initWithTask4(void *, windfall::task_t, void *security, uint32_t type, windfall::OSDictionary *)
    KPI("__ZN12IOUserClient12initWithTaskEP4taskPvjP12OSDictionary");
windfall::IOReturn kpi_IOUserClient_clientHasPrivilege(void *security, const char *privilege)
    KPI("__ZN12IOUserClient18clientHasPrivilegeEPvPKc");
void kpi_IOAccelerator_ctor(void *, const windfall::OSMetaClass *) KPI("__ZN13IOAcceleratorC2EPK11OSMetaClass");
void kpi_IOGPU_ctor(void *, const windfall::OSMetaClass *) KPI("__ZN5IOGPUC2EPK11OSMetaClass");

windfall::IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(uint64_t phys, uint64_t bytes, uint32_t direction)
    KPI("__ZN18IOMemoryDescriptor19withPhysicalAddressEyyj");
windfall::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(windfall::IOOptionBits, size_t bytes, size_t align)
    KPI("__ZN24IOBufferMemoryDescriptor11withOptionsEjmm");
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(windfall::IOBufferMemoryDescriptor *)
    KPI("__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv");
windfall::IOReturn kpi_IOGeneralMemoryDescriptor_prepare(windfall::IOMemoryDescriptor *, uint32_t direction)
    KPI("__ZN25IOGeneralMemoryDescriptor7prepareEj");
windfall::IOReturn kpi_IOGeneralMemoryDescriptor_complete(windfall::IOMemoryDescriptor *, uint32_t direction)
    KPI("__ZN25IOGeneralMemoryDescriptor8completeEj");
uint64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(windfall::IOMemoryDescriptor *, uint64_t offset, uint64_t *bytes,
                                                          windfall::IOOptionBits)
    KPI("__ZN25IOGeneralMemoryDescriptor18getPhysicalSegmentEyPyj");

extern const uint64_t kpi_vtable_OSMetaClass[] KPI("__ZTV11OSMetaClass");
extern const uint64_t kpi_vtable_IOService[] KPI("__ZTV9IOService");
extern const uint64_t kpi_vtable_IOUserClient[] KPI("__ZTV12IOUserClient");
extern const uint64_t kpi_vtable_IOAccelerator[] KPI("__ZTV13IOAccelerator");
extern const uint64_t kpi_vtable_IOGPU[] KPI("__ZTV5IOGPU");
extern const windfall::OSMetaClass kpi_gMetaClass_IOUserClient KPI("__ZN12IOUserClient10gMetaClassE");
extern const windfall::OSMetaClass kpi_gMetaClass_IOAccelerator KPI("__ZN13IOAccelerator10gMetaClassE");
extern const windfall::OSMetaClass kpi_gMetaClass_IOGPU KPI("__ZN5IOGPU10gMetaClassE");
extern const windfall::OSMetaClass kpi_gMetaClass_IOPCIDevice KPI("__ZN11IOPCIDevice10gMetaClassE");

// kpi.cpp
void windfall_iolog(const char *fmt, const uint64_t *args, size_t count);
}

namespace windfall {
// Held while classes register, from before preModLoad to after postModLoad: OSKext::sKextLock, which XNU takes in
// that order itself, or a kext loading at the same time deadlocks. It has no symbol, so the host gives it.
struct KextLock {
    IORecursiveLock *lock;
    explicit KextLock(void *l) : lock(static_cast<IORecursiveLock *>(l)) {
        if (lock) kpi_IORecursiveLockLock(lock);
    }
    ~KextLock() {
        if (lock) kpi_IORecursiveLockUnlock(lock);
    }
    KextLock(const KextLock &) = delete;
    KextLock &operator=(const KextLock &) = delete;
};

template <typename T> inline uint64_t to_darwin_vararg(T v) noexcept {
    if constexpr (__is_pointer(T)) return reinterpret_cast<uint64_t>(v);
    else return static_cast<uint64_t>(v);
}
// Darwin passes variadic arguments on the stack, not in registers: windfall_iolog moves them there.
template <typename... Args> inline void klog(const char *fmt, Args... args) noexcept {
    const uint64_t packed[sizeof...(Args) + 1] = {to_darwin_vararg(args)..., 0};
    windfall_iolog(fmt, packed, sizeof...(Args));
}

inline void mem_zero(void *dst, size_t len) noexcept {
    auto *p = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

inline void mem_copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
}

inline uint64_t now_usec() noexcept {
    uint64_t abstime = 0;
    uint64_t ns = 0;
    kpi_clock_get_uptime(&abstime);
    kpi_absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000ULL;
}

/* Sub-millisecond hardware timer spin via ARM Generic Timer (CNTVCT_EL0 / CNTFRQ_EL0).
 * Deterministic across all cores without triggering a sleeping timer callout. */
inline void udelay(uint32_t us) noexcept {
    if (us == 0u) return;
    uint64_t freq = 0;
    uint64_t start = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0u) freq = 54000000ULL;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(start));
    const uint64_t ticks = (static_cast<uint64_t>(us) * freq + 999999ULL) / 1000000ULL;
    for (;;) {
        uint64_t cur = 0;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cur));
        if ((cur - start) >= ticks) break;
    }
}

inline void cpu_cache_clean_inv(void *vaddr, size_t len) noexcept {
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    const uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// ml_io_map maps whole pages. Device register offsets are relative to the
// requested physical byte, even when the device starts inside a page.
struct IoPages {
    uint64_t start, length, displacement;

    static constexpr IoPages covering(uint64_t physical, size_t bytes) noexcept {
        constexpr uint64_t mask = kHostPageSize - 1;
        static_assert((kHostPageSize & mask) == 0);
        if (!bytes || bytes - 1 > UINT64_MAX - physical) return {};
        const auto first = physical & ~mask;
        const auto last = (physical + (bytes - 1)) | mask;
        return {first, last - first + 1, physical & mask};
    }
};

class MmioRegion {
    volatile uint8_t *base_ = nullptr;
    size_t size_ = 0;

    template<class Word>
    Word load(uint32_t offset) const noexcept {
        Word value = *reinterpret_cast<volatile Word *>(base_ + offset);
        __asm__ volatile("dmb ld" ::: "memory");
        return value;
    }

    template<class Word>
    void store(uint32_t offset, Word value) const noexcept {
        __asm__ volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile Word *>(base_ + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

public:
    bool map(uint64_t address, size_t bytes) noexcept {
        const auto pages = IoPages::covering(address, bytes);
        if (!pages.length) return false;
        const auto mapped = kpi_ml_io_map(pages.start, pages.length);
        if (!mapped) return false;
        base_ = reinterpret_cast<volatile uint8_t *>(mapped + pages.displacement);
        size_ = bytes;
        return true;
    }

    bool valid() const noexcept { return size_ != 0; }
    volatile uint8_t *raw() const noexcept { return base_; }
    uint16_t rd16(uint32_t off) const noexcept { return load<uint16_t>(off); }
    uint32_t rd32(uint32_t off) const noexcept { return load<uint32_t>(off); }
    void wr16(uint32_t off, uint16_t v) const noexcept { store(off, v); }
    void wr32(uint32_t off, uint32_t v) const noexcept { store(off, v); }
};

// The linker supplies the start of the Itanium ABI table. An object's
// address point skips the signed top adjustment and type information.
struct MethodTable {
    int64_t adjustment;
    uint64_t type;
    uint64_t *methods() noexcept { return reinterpret_cast<uint64_t *>(this + 1); }

    static MethodTable *duplicate(const uint64_t *table, uint32_t count) noexcept {
        const size_t bytes = sizeof(MethodTable) + sizeof(uint64_t) * count;
        auto *result = static_cast<MethodTable *>(kpi_IOMallocData(bytes));
        if (result) mem_copy(result, table, bytes);
        return result;
    }
};
static_assert(sizeof(MethodTable) == 16);

inline uint64_t *clone_vtable(const uint64_t *table, uint32_t count) noexcept {
    auto *copy = MethodTable::duplicate(table, count);
    return copy ? copy->methods() : nullptr;
}

template<class Fn>
inline void set_vslot(uint64_t *methods, uint32_t index, Fn fn) noexcept {
    methods[index] = reinterpret_cast<uintptr_t>(fn);
}

inline void install_vptr(void *instance, const uint64_t *methods) noexcept {
    mem_copy(instance, &methods, sizeof methods);
}

struct alignas(8) CustomMetaClass {
    using Factory = OSObject *(*)(const OSMetaClass *);
    uint8_t storage[64];
    uint64_t *vptr;

    OSMetaClass *as_meta() noexcept { return reinterpret_cast<OSMetaClass *>(storage); }
    const OSMetaClass *as_meta() const noexcept {
        return reinterpret_cast<const OSMetaClass *>(storage);
    }

    bool init(const char *name, const OSMetaClass *parent, uint32_t bytes, Factory create) noexcept {
        static_assert(kpi::kSlotMetaClassAlloc < kpi::kVtableSlotsOSMetaClass);
        auto *table = MethodTable::duplicate(kpi_vtable_OSMetaClass, kpi::kVtableSlotsOSMetaClass);
        if (!table) return false;
        // Prepare the override privately. Construction installs XNU's own
        // address point, so publish our table only after it returns.
        auto *methods = table->methods();
        set_vslot(methods, kpi::kSlotMetaClassAlloc, create);
        mem_zero(storage, sizeof storage);
        kpi_OSMetaClass_ctor(as_meta(), name, parent, bytes);
        vptr = methods;
        install_vptr(storage, methods);
        return true;
    }
};
static_assert(sizeof(CustomMetaClass) == 72);

// Contiguous, zeroed RAM for the device, with no dirty line left to be written back over its data.
struct DeviceDmaRegion {
    IOBufferMemoryDescriptor *desc{};
    uint64_t phys{};
    size_t size_bytes{};

    void release() noexcept {
        if (desc) {
            kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(desc),
                                                   kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(desc));
        }
        *this = {};
    }

    bool alloc(size_t bytes, size_t alignment = 4096) noexcept {
        release();
        constexpr size_t mask = 4095;
        if (!bytes || (bytes & mask)) return false;
        constexpr IOOptionBits contiguous = 0x10;
        auto *storage = kpi_IOBufferMemoryDescriptor_withOptions(
            contiguous | kIODirectionInOut, bytes, alignment);
        if (!storage) return false;
        auto *memory = reinterpret_cast<IOMemoryDescriptor *>(storage);
        if (kpi_IOGeneralMemoryDescriptor_prepare(memory, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(storage));
            return false;
        }
        desc = storage;
        IOByteCount span = 0;
        const auto address = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(memory, 0, &span, 0);
        auto *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(storage);
        if (!address || span < bytes || !cached) {
            release();
            return false;
        }
        mem_zero(cached, bytes);
        cpu_cache_clean_inv(cached, bytes);
        __asm__ volatile ("dsb sy" ::: "memory");
        phys = address;
        size_bytes = bytes;
        return true;
    }
};
} // namespace windfall
