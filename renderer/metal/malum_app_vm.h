/*
 * SPDX-License-Identifier: MIT
 * Two libraries need another answer about virtual machines (kern.hv_vmm_present) than the system gives, in this process
 * only. VFX (Weather's clouds) fills argument buffers only where it is 0. CoreVideo hands out compressed surfaces where it
 * is 0, which this plug-in can't read: Safari's GPU process crashed on one. The rest keeps the system's answer.
 * Included by MalumAppMetal.m.
 */
extern int sysctlbyname(const char *name, void *old, size_t *len, void *in, size_t inlen);
extern int mprotect(void *at, size_t len, int prot);
extern void _dyld_register_func_for_add_image(void (*f)(const void *header, intptr_t slide));
static const char gVmKey[] = "kern.hv_vmm_present";
static struct vm_library {
    const char *tail;
    int answer;
    uintptr_t text, end;
} gVmLibrary[] = {{"/VFX.framework/Versions/A/VFX", 0, 0, 0}, {"/CoreVideo.framework/Versions/A/CoreVideo", 1, 0, 0}};
static int gVm; /* the system's answer */
#define VM_BARE(p) ((uintptr_t)(p) & 0x7fffffffffffull) /* a pointer without its signature */
#define VM_PAGE 16384u

/* the slot is shared by every system library, so only the caller tells who asks */
static int app_vm_sysctl(const char *name, void *old, size_t *len, void *in, size_t inlen) {
    const uintptr_t from = VM_BARE(__builtin_extract_return_addr(__builtin_return_address(0)));
    const int r = sysctlbyname(name, old, len, in, inlen);
    if (r || !name || !old || !len || !*len || *len > 8 || strcmp(name, gVmKey)) return r;
    for (size_t i = 0; i < sizeof gVmLibrary / sizeof *gVmLibrary; i++) {
        const struct vm_library *l = &gVmLibrary[i];
        if (from < l->text || from >= __atomic_load_n(&l->end, __ATOMIC_ACQUIRE)) continue;
        memset(old, 0, *len);
        *(uint8_t *)old = (uint8_t)l->answer;
    }
    return r;
}
static uintptr_t vm_page(uintptr_t at, uint32_t adrp) {
    const int64_t pages = (int64_t)((uint64_t)((adrp >> 5 & 0x7ffff) << 2 | (adrp >> 29 & 3)) << 43) >> 43;
    return (at & ~4095ull) + (uintptr_t)(pages * 4096);
}
/* the slot behind every call that passes the string at `str`; NULL and why if anything looks different */
static uintptr_t *vm_slot(const uint32_t *text, size_t words, uintptr_t str, const char **why) {
    uintptr_t *slot = NULL;
    for (size_t i = 0; i + 16 < words; i++) {
        if ((text[i] & 0x9f000000) != 0x90000000 || vm_page((uintptr_t)(text + i), text[i]) != (str & ~4095ull)) continue;
        if (text[i + 1] != (0x91000000 | (uint32_t)(str & 4095) << 10 | (text[i] & 31) << 5)) continue; /* add x0, xN, #low */
        size_t j = i + 2;
        while (j < i + 16 && (text[j] & 0xfc000000) != 0x94000000) j++;
        if (j == i + 16) return *why = "no call after the name", NULL;
        const uint32_t *s = text + j + ((int32_t)(text[j] << 6) >> 6);
        /* adrp x17; add x17; ldr x16, [x17]; br x16. A stub that checks a signature ends in braa and is left alone */
        if ((s[0] & 0x9f00001f) != 0x90000011 || (s[1] & 0xffc003ff) != 0x91000231 || s[2] != 0xf9400230 || s[3] != 0xd61f0200)
            return *why = "another kind of stub", NULL;
        uintptr_t *at = (uintptr_t *)(vm_page((uintptr_t)s, s[0]) + (s[1] >> 10 & 0xfff));
        const int ours = *at == VM_BARE(app_vm_sysctl); /* by way of the other library */
        if ((*at != VM_BARE(sysctlbyname) && !ours) || (slot && slot != at)) return *why = "not sysctlbyname's slot", NULL;
        slot = at;
    }
    if (!slot) *why = "no use of the name";
    return slot;
}
static void app_vm_image(const void *header, intptr_t slide) {
    const uint32_t *h = header, *c = h + 8;
    const char *id = NULL, *names = NULL, *why = "no such name";
    uintptr_t text = 0, str = 0;
    size_t size = 0, nsize = 0;
    if (h[0] != 0xfeedfacf || !(h[6] & 0x80000000)) return; /* 64-bit, from the shared cache */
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
    struct vm_library *l = NULL;
    for (size_t i = 0; i < sizeof gVmLibrary / sizeof *gVmLibrary; i++) {
        const size_t t = strlen(gVmLibrary[i].tail);
        if (n > t && !strcmp(id + n - t, gVmLibrary[i].tail)) l = &gVmLibrary[i];
    }
    if (!l || !text || l->end || l->answer == gVm) return;
    for (size_t i = 0; names && i + sizeof gVmKey <= nsize && !str; i += strlen(names + i) + 1)
        if (!strcmp(names + i, gVmKey)) str = (uintptr_t)names + i;
    uintptr_t *slot = str ? vm_slot((const uint32_t *)text, size / 4, str, &why) : NULL;
    l->text = text;
    __atomic_store_n(&l->end, text + size, __ATOMIC_RELEASE);
    if (slot && *slot != VM_BARE(app_vm_sysctl)) {
        void *page = (void *)((uintptr_t)slot & ~(uintptr_t)(VM_PAGE - 1));
        if (mprotect(page, VM_PAGE, 3)) slot = NULL, why = "the slot can't be written"; /* private to this process */
        else {
            __atomic_store_n(slot, VM_BARE(app_vm_sysctl), __ATOMIC_RELEASE);
            mprotect(page, VM_PAGE, 1);
        }
    }
    if (slot) app_log("app: %s will be told %d about virtual machines", l->tail + 1, l->answer);
    else app_log("app: %s keeps its own answer about virtual machines: %s", l->tail + 1, why);
}
/* once a process, for the libraries that are loaded and those that come later */
static void app_vm(void) {
    static int once;
    int32_t vm = 0;
    size_t len = sizeof vm;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_RELAXED) || sysctlbyname(gVmKey, &vm, &len, NULL, 0)) return;
    gVm = vm != 0;
    _dyld_register_func_for_add_image(app_vm_image);
}
