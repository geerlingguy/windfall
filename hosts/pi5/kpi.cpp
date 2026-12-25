// SPDX-License-Identifier: MIT
// The Pi 5 module's log call, and what windfall-image checks in the kernel before it installs the module.
#include "vma2_kpi.hpp"

// windfall_iolog(fmt, args, count): Darwin's variadic call, args[0..count-1] on the stack. From Pectin's iokit.cpp (MIT).
__asm__(".text\n"
        ".balign 4\n"
        ".global windfall_iolog\n"
        ".hidden windfall_iolog\n"
        ".type windfall_iolog, %function\n"
        "windfall_iolog:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  adrp x5, :got:_IOLog\n"
        "  ldr x5, [x5, :got_lo12:_IOLog]\n"
        "  blr x5\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

// Each method table: a slot that must hold this method, or with method null, the number of slots (a null follows).
struct VtableCheck {
    const uint64_t *table;
    uint64_t slot;
    const char *method;
};
#define METHOD(name, symbol) extern "C" const char name[] KPI(symbol)
METHOD(m_alloc, "___cxa_pure_virtual");
METHOD(m_svc_meta, "__ZNK9IOService12getMetaClassEv");
METHOD(m_match_score, "__ZN9IOService18matchPropertyTableEP12OSDictionaryPi");
METHOD(m_match, "__ZN9IOService18matchPropertyTableEP12OSDictionary");
METHOD(m_new5, "__ZN9IOService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient");
METHOD(m_new4, "__ZN9IOService13newUserClientEP4taskPvjPP12IOUserClient");
METHOD(m_external, "__ZN12IOUserClient14externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv");
METHOD(m_close, "__ZN12IOUserClient11clientCloseEv");
METHOD(m_memory, "__ZN12IOUserClient19clientMemoryForTypeEjPjPP18IOMemoryDescriptor");

using namespace windfall::kpi;
extern "C" __attribute__((visibility("default"), used)) const VtableCheck windfall_vtable_checks[] = {
    {kpi_vtable_OSMetaClass, kVtableSlotsOSMetaClass, nullptr},
    {kpi_vtable_OSMetaClass, kSlotMetaClassAlloc, m_alloc},
    {kpi_vtable_IOService, kVtableSlotsIOService, nullptr},
    {kpi_vtable_IOService, kSlotGetMetaClass, m_svc_meta},
    {kpi_vtable_IOService, kSlotMatchPropertyTableScore, m_match_score},
    {kpi_vtable_IOService, kSlotMatchPropertyTable, m_match},
    {kpi_vtable_IOService, kSlotNewUserClient5, m_new5},
    {kpi_vtable_IOService, kSlotNewUserClient4, m_new4},
    {kpi_vtable_IOUserClient, kVtableSlotsIOUserClient, nullptr},
    {kpi_vtable_IOUserClient, kSlotUCExternalMethod, m_external},
    {kpi_vtable_IOUserClient, kSlotUCClientClose, m_close},
    {kpi_vtable_IOUserClient, kSlotUCClientMemoryForType, m_memory},
    {kpi_vtable_IOAccelerator, kVtableSlotsIOAccelerator, nullptr},
    {kpi_vtable_IOGPU, kVtableSlotsIOGPU, nullptr},
    {nullptr, 0, nullptr},
};
