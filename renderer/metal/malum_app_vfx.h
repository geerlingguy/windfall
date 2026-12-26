/*
 * SPDX-License-Identifier: MIT
 * VFX (Weather's clouds) fills argument buffers only where kern.hv_vmm_present is 0. Under Malum it is 1, so VFX alone is
 * told 0, in this process only. Everything else keeps the system's answer. Included by MalumAppMetal.m.
 */
extern int sysctlbyname(const char *name, void *old, size_t *len, void *in, size_t inlen);
extern int mprotect(void *at, size_t len, int prot);
extern void _dyld_register_func_for_add_image(void (*f)(const void *header, intptr_t slide));
static const char gVfxKey[] = "kern.hv_vmm_present";
static uintptr_t gVfxText, gVfxEnd;
#define VFX_BARE(p) ((uintptr_t)(p) & 0x7fffffffffffull) /* a pointer without its signature */
#define VFX_PAGE 16384u

/* the slot is shared by every system library, so only the caller tells who asks */
static int app_vfx_sysctl(const char *name, void *old, size_t *len, void *in, size_t inlen) {
    const uintptr_t from = VFX_BARE(__builtin_extract_return_addr(__builtin_return_address(0)));
    const int r = sysctlbyname(name, old, len, in, inlen);
    if (from < gVfxText || from >= gVfxEnd || r || !name || strcmp(name, gVfxKey) || !old || !len || *len > 8) return r;
    memset(old, 0, *len);
    app_log("app: VFX asked for %s, told 0", gVfxKey);
    return r;
}
static uintptr_t vfx_page(uintptr_t at, uint32_t adrp) {
    const int64_t pages = (int64_t)((uint64_t)((adrp >> 5 & 0x7ffff) << 2 | (adrp >> 29 & 3)) << 43) >> 43;
    return (at & ~4095ull) + (uintptr_t)(pages * 4096);
}
/* the slot behind every call that passes the string at `str`; NULL and why if anything looks different */
static uintptr_t *vfx_slot(const uint32_t *text, size_t words, uintptr_t str, const char **why) {
    uintptr_t *slot = NULL;
    for (size_t i = 0; i + 16 < words; i++) {
        if ((text[i] & 0x9f000000) != 0x90000000 || vfx_page((uintptr_t)(text + i), text[i]) != (str & ~4095ull)) continue;
        if (text[i + 1] != (0x91000000 | (uint32_t)(str & 4095) << 10 | (text[i] & 31) << 5)) continue; /* add x0, xN, #low */
        size_t j = i + 2;
        while (j < i + 16 && (text[j] & 0xfc000000) != 0x94000000) j++;
        if (j == i + 16) return *why = "no call after the name", NULL;
        const uint32_t *s = text + j + ((int32_t)(text[j] << 6) >> 6);
        /* adrp x17; add x17; ldr x16, [x17]; br x16. A stub that checks a signature ends in braa and is left alone */
        if ((s[0] & 0x9f00001f) != 0x90000011 || (s[1] & 0xffc003ff) != 0x91000231 || s[2] != 0xf9400230 || s[3] != 0xd61f0200)
            return *why = "another kind of stub", NULL;
        uintptr_t *at = (uintptr_t *)(vfx_page((uintptr_t)s, s[0]) + (s[1] >> 10 & 0xfff));
        if (*at != VFX_BARE(sysctlbyname) || (slot && slot != at)) return *why = "not sysctlbyname's slot", NULL;
        slot = at;
    }
    if (!slot) *why = "no use of the name";
    return slot;
}
static void app_vfx_image(const void *header, intptr_t slide) {
    const uint32_t *h = header, *c = h + 8;
    const char *id = NULL, *names = NULL, *why = "no such name";
    uintptr_t text = 0, str = 0;
    size_t size = 0, nsize = 0;
    if (gVfxEnd || h[0] != 0xfeedfacf || !(h[6] & 0x80000000)) return; /* 64-bit, from the shared cache */
    for (uint32_t i = 0; i < h[4]; i++, c += c[1] / 4) {
        if (c[0] == 0xd) id = (const char *)c + c[2]; /* LC_ID_DYLIB */
        if (c[0] != 0x19 || strcmp((const char *)(c + 2), "__TEXT")) continue; /* LC_SEGMENT_64 */
        for (uint32_t k = 0; k < c[16]; k++) {
            const char *sect = (const char *)(c + 18 + k * 20);
            const uint64_t *at = (const uint64_t *)(sect + 32);
            if (!strcmp(sect, "__text")) text = at[0] + slide, size = at[1];
            if (!strcmp(sect, "__cstring")) names = (const char *)(at[0] + slide), nsize = at[1];
        }
    }
    const size_t n = id ? strlen(id) : 0;
    static const char tail[] = "/VFX.framework/Versions/A/VFX";
    if (n < sizeof tail || strcmp(id + n - (sizeof tail - 1), tail) || !text) return;
    for (size_t i = 0; names && i + sizeof gVfxKey <= nsize && !str; i += strlen(names + i) + 1)
        if (!strcmp(names + i, gVfxKey)) str = (uintptr_t)names + i;
    uintptr_t *slot = str ? vfx_slot((const uint32_t *)text, size / 4, str, &why) : NULL;
    gVfxText = text;
    gVfxEnd = text + size;
    void *page = (void *)((uintptr_t)slot & ~(uintptr_t)(VFX_PAGE - 1));
    if (slot && mprotect(page, VFX_PAGE, 3)) slot = NULL, why = "the slot can't be written"; /* private to this process */
    if (!slot) {
        app_log("app: VFX keeps its own answer about virtual machines: %s", why);
        return;
    }
    __atomic_store_n(slot, VFX_BARE(app_vfx_sysctl), __ATOMIC_RELEASE);
    mprotect(page, VFX_PAGE, 1);
    app_log("app: VFX will be told that this is no virtual machine");
}
/* once a process, for the libraries that are loaded and those that come later */
static void app_vfx(void) {
    static int once;
    int32_t vm = 0;
    size_t len = sizeof vm;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_RELAXED) || sysctlbyname(gVfxKey, &vm, &len, NULL, 0) || !vm) return;
    _dyld_register_func_for_add_image(app_vfx_image);
}
