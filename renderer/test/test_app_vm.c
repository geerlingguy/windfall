/* SPDX-License-Identifier: GPL-3.0-or-later
 * The plug-in's answers about virtual machines (malum_app_vm.h): libraries as macOS lays them out, made here, that ask
 * for kern.hv_vmm_present through one shared slot. VFX is told 0 and CoreVideo 1, whatever the system says. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
static void app_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); puts(""); }
#include "malum_app_vm.h"

static int gSystem;
static void (*gAdded)(const void *, intptr_t);
int sysctlbyname(const char *name, void *old, size_t *len, void *in, size_t inlen) {
    (void)in, (void)inlen;
    if (strcmp(name, "kern.hv_vmm_present") && strcmp(name, "hw.other")) return -1;
    memset(old, 0, *len);
    memcpy(old, &gSystem, *len < 4 ? *len : 4);
    return 0;
}
void _dyld_register_func_for_add_image(void (*f)(const void *, intptr_t)) { gAdded = f; }

static uint32_t adrp(uint32_t reg, const void *at, const void *to) {
    const uint32_t pages = (uint32_t)(((intptr_t)((uintptr_t)to & ~4095ul) - (intptr_t)((uintptr_t)at & ~4095ul)) >> 12);
    return 0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5 | reg;
}
static uint32_t add(uint32_t to, uint32_t from, const void *of) {
    return 0x91000000 | (uint32_t)((uintptr_t)of & 4095) << 10 | from << 5 | to;
}
/* 64 KB: the header, code at 16 KB, names at 32 KB */
static void library(uint8_t *at, const char *id, uint32_t *stub) {
    uint32_t *h = (uint32_t *)at, *c = h + 8, *text = (uint32_t *)(at + 0x4000);
    char *names = (char *)at + 0x8000;
    h[0] = 0xfeedfacf, h[4] = 2, h[6] = 0x80000000;
    c[0] = 0xd, c[1] = 24 + 128, c[2] = 24;
    strcpy((char *)c + 24, id);
    c += c[1] / 4;
    c[0] = 0x19, c[1] = 72 + 2 * 80, c[16] = 2;
    strcpy((char *)(c + 2), "__TEXT");
    uint8_t *s = (uint8_t *)(c + 18);
    strcpy((char *)s, "__text");
    memcpy(s + 32, (uint64_t[]){(uintptr_t)text, 0x4000}, 16);
    strcpy((char *)s + 80, "__cstring");
    memcpy(s + 112, (uint64_t[]){(uintptr_t)names, 64}, 16);
    strcpy(names + 7, "kern.hv_vmm_present");
    text[40] = adrp(0, text + 40, names + 7);
    text[41] = add(0, 0, names + 7);
    text[43] = 0x94000000 | ((uint32_t)(stub - (text + 43)) & 0x3ffffff); /* bl */
}
/* the answer that code within `lib` gets: its range, but this function's code */
__attribute__((noinline)) static int ask(uintptr_t slot, const char *name) {
    int v = -7;
    size_t len = sizeof v;
    ((int (*)(const char *, void *, size_t *, void *, size_t))slot)(name, &v, &len, NULL, 0);
    __asm__ volatile("" ::: "memory");
    return v;
}
static int answer(int lib, uintptr_t slot, const char *name) {
    uintptr_t was[2][2];
    for (int i = 0; i < 2; i++) {
        was[i][0] = gVmLibrary[i].text, was[i][1] = gVmLibrary[i].end;
        const int here = i == lib && gVmLibrary[i].end;
        gVmLibrary[i].text = here ? (uintptr_t)ask : 0, gVmLibrary[i].end = here ? (uintptr_t)ask + 4096 : 0;
    }
    const int v = ask(slot, name);
    for (int i = 0; i < 2; i++) gVmLibrary[i].text = was[i][0], gVmLibrary[i].end = was[i][1];
    return v;
}

int main(int argc, char **argv) {
    (void)argv;
    gSystem = argc > 1;
    uint8_t *at = mmap(NULL, 0x44000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    at = (uint8_t *)(((uintptr_t)at + 0x3fff) & ~0x3ffful);
    uint32_t *stub = (uint32_t *)(at + 0x30000);
    uintptr_t *slot = (uintptr_t *)(at + 0x34010);
    *slot = (uintptr_t)sysctlbyname;
    stub[0] = adrp(17, stub, slot), stub[1] = add(17, 17, slot), stub[2] = 0xf9400230, stub[3] = 0xd61f0200;
    library(at, "/System/Library/PrivateFrameworks/VFX.framework/Versions/A/VFX", stub);
    library(at + 0x10000, "/System/Library/Frameworks/CoreVideo.framework/Versions/A/CoreVideo", stub);
    library(at + 0x20000, "/System/Library/Frameworks/Other.framework/Versions/A/Other", stub);
    app_vm();
    for (int i = 2; i >= 0; i--) gAdded(at + 0x10000 * i, 0);
    const struct { const char *who; int lib; const char *name; int want; } t[] = {
        {"VFX", 0, "kern.hv_vmm_present", 0}, {"CoreVideo", 1, "kern.hv_vmm_present", 1},
        {"another library", -1, "kern.hv_vmm_present", gSystem}, {"VFX, something else", 0, "hw.other", gSystem},
        {"CoreVideo, something else", 1, "hw.other", gSystem}};
    int bad = *slot == (uintptr_t)sysctlbyname;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        const int v = answer(t[i].lib, *slot, t[i].name);
        printf("%s %s, where the system says %d: %d\n", v == t[i].want ? "ok  " : "FAIL", t[i].who, gSystem, v);
        bad |= v != t[i].want;
    }
    return bad;
}
