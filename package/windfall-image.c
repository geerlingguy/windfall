/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Puts Windfall's kernel module into an installed kernel_2712.img of a host with an add-on slot (addon_slot.h), and
 * takes it out again. Works on the image file alone, on the Pi or any other computer; needs no kernel build.
 *
 *   windfall-image status IMAGE
 *   windfall-image install IMAGE OUT MODULE VERSION [PROGRAM...]   PROGRAMs: Mach-O files the kernel must trust
 *   windfall-image remove IMAGE OUT
 *
 * OUT may be IMAGE: it is replaced only once the new image is complete. install replaces an earlier Windfall.
 * remove gives back the host's own image, byte for byte. status exits 0 with Windfall in, 3 without it, 4 for an
 * image without a slot.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "addon_slot.h"

/* Little-endian fields are read in place: the Pi and every build machine are little-endian. */
struct buf {
    uint8_t *p;
    size_t n;
};

/* The tool's own record, behind the slot's header. */
#define RECORD_NAME "windfall"
struct record {
    char name[16], version[48];
    uint32_t hashes, reserved;
    uint8_t hash[ADDON_TRUST_SPARES][20]; /* trust cache entries this add-on took */
};
#define MODULE_OFFSET 0x1000u /* page aligned: the module's code uses adrp */
_Static_assert(sizeof(struct addon_slot) + sizeof(struct record) <= MODULE_OFFSET, "the record must fit");

struct image {
    struct buf file;
    uint8_t *kc; /* the kernel cache in it */
    size_t kcBytes;
    uint8_t *slot;
    uint64_t slotVa;
    uint8_t *trust; /* the trust cache's entries, 24 bytes each */
    uint32_t trustCount;
};

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("windfall-image: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static uint32_t le32(const void *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t le64(const void *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static uint32_t be32(const void *p) { return __builtin_bswap32(le32(p)); }

static struct buf load(const char *path) {
    struct buf b = {0};
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END)) die("%s: %s", path, strerror(errno));
    const long n = ftell(f);
    rewind(f);
    b.n = n > 0 ? (size_t)n : 0;
    b.p = malloc(b.n + 1);
    if (!b.p || fread(b.p, 1, b.n, f) != b.n) die("%s: cannot read it", path);
    b.p[b.n] = 0; /* ends a string table that does not */
    fclose(f);
    return b;
}

static void store(const char *path, const struct buf *b) {
    char tmp[4096];
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) die("%s: name too long", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) die("%s: %s", tmp, strerror(errno));
    const int bad = fwrite(b->p, 1, b->n, f) != b->n || fflush(f) || fsync(fileno(f));
    if (fclose(f) || bad || rename(tmp, path)) {
        const int e = errno;
        unlink(tmp);
        die("%s: %s", path, strerror(e));
    }
}

/* Bytes [off, off + len) of a file, or an error. */
static uint8_t *at(const uint8_t *p, size_t n, uint64_t off, uint64_t len, const char *what) {
    if (off > n || len > n - off) die("%s is damaged", what);
    return (uint8_t *)p + off;
}

static void sha256(const uint8_t *data, size_t n, uint8_t out[32]) { /* FIPS 180-4 */
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
#define ROR(x, r) ((x) >> (r) | (x) << (32 - (r)))
    const size_t blocks = (n + 8) / 64 + 1;
    for (size_t b = 0; b < blocks; ++b) {
        uint8_t m[64] = {0};
        const size_t from = b * 64;
        if (from < n) memcpy(m, data + from, n - from < 64 ? n - from : 64);
        if (n >= from && n < from + 64) m[n - from] = 0x80;
        if (b == blocks - 1)
            for (int i = 0; i < 8; ++i) m[56 + i] = (uint8_t)((uint64_t)n * 8 >> (56 - 8 * i));
        uint32_t w[64], v[8];
        for (int i = 0; i < 16; ++i) w[i] = be32(m + 4 * i);
        for (int i = 16; i < 64; ++i)
            w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
                   (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
        memcpy(v, h, sizeof v);
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
            const uint32_t t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            memmove(v + 1, v, 7 * sizeof *v);
            v[4] += t1;
            v[0] = t1 + t2;
        }
        for (int i = 0; i < 8; ++i) h[i] += v[i];
    }
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j) out[4 * i + j] = (uint8_t)(h[i] >> (24 - 8 * j));
}

/* ---- the kernel cache ---- */

/* The file offset in the kernel cache of a kernel address with len bytes behind it. */
static int kc_offset(const struct image *im, uint64_t va, uint64_t len, uint64_t *out) {
    const uint32_t ncmds = le32(im->kc + 16);
    uint64_t off = 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        const uint8_t *c = at(im->kc, im->kcBytes, off, 8, "the kernel's load commands");
        const uint32_t size = le32(c + 4);
        if (size < 8) die("the kernel's load commands are damaged");
        at(im->kc, im->kcBytes, off, size, "the kernel's load commands");
        if (le32(c) == 0x19 && size >= 72) { /* LC_SEGMENT_64 */
            const uint64_t start = le64(c + 24), file = le64(c + 40), stored = le64(c + 48);
            if (va >= start && va - start < stored && len <= stored - (va - start) && file <= im->kcBytes &&
                stored <= im->kcBytes - file) {
                *out = file + (va - start);
                return 1;
            }
        }
        off += size;
    }
    return 0;
}

/* The kernel address of a file offset in the kernel cache. */
static uint64_t kc_address(const struct image *im, uint64_t file) {
    const uint32_t ncmds = le32(im->kc + 16);
    uint64_t off = 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        const uint8_t *c = at(im->kc, im->kcBytes, off, 8, "the kernel's load commands");
        const uint32_t size = le32(c + 4);
        if (size < 8) die("the kernel's load commands are damaged");
        at(im->kc, im->kcBytes, off, size, "the kernel's load commands");
        if (le32(c) == 0x19 && size >= 72 && file >= le64(c + 40) && file - le64(c + 40) < le64(c + 48))
            return le64(c + 24) + (file - le64(c + 40));
        off += size;
    }
    return 0;
}

/* Looks the names up in the symbol table of the Mach-O at `header`. A file set has one for the kernel and one for each
 * driver, whose offsets all count from the file set's start. strength: 2 for a global symbol, 1 for a local one. */
static uint32_t member_symbols(const struct image *im, uint64_t header, const char *const *names, uint64_t *out,
                               uint8_t *strength, uint32_t n) {
    const uint32_t ncmds = le32(at(im->kc, im->kcBytes, header, 32, "a driver in the kernel") + 16);
    uint64_t off = header + 32;
    uint32_t tables = 0;
    for (uint32_t i = 0; i < ncmds; ++i) {
        const uint8_t *c = at(im->kc, im->kcBytes, off, 8, "the kernel's load commands");
        const uint32_t size = le32(c + 4);
        if (size < 8) die("the kernel's load commands are damaged");
        at(im->kc, im->kcBytes, off, size, "the kernel's load commands");
        off += size;
        if (le32(c) != 2 || size < 24) continue; /* LC_SYMTAB */
        const uint32_t count = le32(c + 12), strBytes = le32(c + 20);
        if (!count) continue;
        const uint8_t *sym = at(im->kc, im->kcBytes, le32(c + 8), (uint64_t)count * 16, "the kernel's symbol table");
        const char *str = (const char *)at(im->kc, im->kcBytes, le32(c + 16), strBytes, "the kernel's symbol names");
        if (!strBytes || str[strBytes - 1]) die("the kernel's symbol names are damaged");
        ++tables;
        for (uint32_t s = 0; s < count; ++s) {
            const uint8_t *e = sym + 16ull * s;
            /* N_STAB none, N_SECT or N_ABS */
            if (le32(e) >= strBytes || (e[4] & 0xe0) || ((e[4] & 0x0e) != 0x0e && (e[4] & 0x0e) != 0x02)) continue;
            const char *name = str + le32(e);
            const uint8_t strong = (e[4] & 1) && !(e[4] & 0x10) ? 2 : 1; /* N_EXT without N_PEXT */
            for (uint32_t k = 0; k < n; ++k) {
                if (strong < strength[k] || strength[k] == 3 || name[0] != names[k][0] || strcmp(name, names[k])) continue;
                if (strong == strength[k] && out[k] != le64(e + 8))
                    die("this kernel has two %s, at 0x%llx and 0x%llx", names[k], (unsigned long long)out[k],
                        (unsigned long long)le64(e + 8));
                out[k] = le64(e + 8);
                strength[k] = strong;
            }
        }
    }
    return tables;
}

/* Kernel addresses of the n names; 0 where the kernel has none. Names with an address already keep it. */
static void kc_symbols(const struct image *im, const char *const *names, uint64_t *out, uint32_t n) {
    uint8_t *strength = calloc(n, 1);
    if (!strength) die("out of memory");
    for (uint32_t k = 0; k < n; ++k) strength[k] = out[k] ? 3 : 0;
    uint32_t tables = member_symbols(im, 0, names, out, strength, n);
    const uint32_t ncmds = le32(im->kc + 16);
    uint64_t off = 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        const uint8_t *c = im->kc + off; /* member_symbols has checked these */
        if (le32(c) == 0x80000035 && le32(c + 4) >= 32) /* LC_FILESET_ENTRY */
            tables += member_symbols(im, le64(c + 16), names, out, strength, n);
        off += le32(c + 4);
    }
    free(strength);
    if (!tables) die("this kernel has no symbol table");
}

static int trust_cmp(const void *a, const void *b) { return memcmp(a, b, 20); }
static int is_spare(const uint8_t *e) { return !memcmp(e, ADDON_TRUST_PREFIX, 16); }

static void open_image(struct image *im, const char *path) {
    memset(im, 0, sizeof *im);
    im->file = load(path);
    uint8_t *p = im->file.p;
    const size_t n = im->file.n;
    /* The hosts put each part at a multiple of 64: the kernel cache (an arm64 Mach-O file set)... */
    for (size_t o = 0; o + 64 <= n && !im->kc; o += 64)
        if (le32(p + o) == 0xfeedfacf && le32(p + o + 4) == 0x0100000c && le32(p + o + 12) == 12)
            im->kc = p + o, im->kcBytes = n - o;
    if (!im->kc) die("%s: no macOS kernel in it", path);
    /* ...and the trust cache: one module at offset 8, version 2, sorted, with our spare entries. */
    for (size_t o = 0; o + 32 <= n && !im->trust; o += 64) {
        if (le32(p + o) != 1 || le32(p + o + 4) != 8 || le32(p + o + 8) != 2) continue;
        const uint32_t count = le32(p + o + 28);
        if (!count || count > (n - o - 32) / 24) continue;
        int sorted = 1;
        for (uint32_t i = 1; i < count && sorted; ++i) sorted = trust_cmp(p + o + 32 + 24 * (i - 1), p + o + 32 + 24 * i) < 0;
        if (sorted) im->trust = p + o + 32, im->trustCount = count;
    }
    static const char magic[] = ADDON_SLOT_MAGIC;
    for (size_t o = 0; o + ADDON_SLOT_BYTES <= im->kcBytes; o += 4) {
        if (im->kc[o] != magic[0] || memcmp(im->kc + o, magic, 16)) continue;
        const uint64_t va = kc_address(im, o);
        if (le32(im->kc + o + 16) != ADDON_SLOT_BYTES || !va || va & 0xfff) continue; /* a copy of the string */
        if (im->slot) die("%s: two add-on slots", path);
        im->slot = im->kc + o;
        im->slotVa = va;
    }
}

static struct record *record_of(const struct image *im) {
    struct record *r = (struct record *)(im->slot + sizeof(struct addon_slot));
    return le32(im->slot + 20) ? r : NULL;
}

static void need_slot(const struct image *im, const char *path) {
    if (!im->slot)
        die("%s: this kernel has no add-on slot. Update Pectin or Malum to a version with one, then try again", path);
    if (!im->trust) die("%s: no trust cache in it", path);
    const struct record *r = record_of(im);
    if (r && strcmp(r->name, RECORD_NAME)) die("%s: another add-on (%.15s) is in the slot", path, r->name);
    if (r && r->hashes > ADDON_TRUST_SPARES) die("%s: the slot's record is damaged", path);
}

/* Empties the slot and gives the spare trust entries back. */
static void take_out(struct image *im) {
    const struct record *r = record_of(im);
    if (!r) return;
    uint32_t put = 0;
    for (uint32_t h = 0; h < r->hashes; ++h) {
        uint8_t *e = bsearch(r->hash[h], im->trust, im->trustCount, 24, trust_cmp);
        if (!e) die("a trust cache entry of the installed Windfall is missing: reinstall the host's kernel");
        /* The spares taken were the first ones; mark in place, sort at the end. */
        uint8_t spare[24] = ADDON_TRUST_PREFIX;
        const uint32_t index = __builtin_bswap32(put++);
        memcpy(spare + 16, &index, 4);
        spare[20] = 2;
        memcpy(e, spare, 24);
        qsort(im->trust, im->trustCount, 24, trust_cmp);
    }
    memset(im->slot + 20, 0, ADDON_SLOT_BYTES - 20);
}

/* The SHA-256 code directory hashes of a Mach-O file's slices. */
static uint32_t code_hashes(const char *path, uint8_t (*out)[20], uint32_t room) {
    const struct buf b = load(path);
    uint32_t slices = 1, found = 0;
    const int fat = b.n >= 8 && be32(b.p) == 0xcafebabe;
    if (fat) slices = be32(b.p + 4);
    if (slices > 8) die("%s: not a Mach-O file", path);
    for (uint32_t s = 0; s < slices; ++s) {
        const uint8_t *p = b.p;
        size_t n = b.n;
        if (fat) {
            const uint8_t *a = at(b.p, b.n, 8 + 20 * s, 20, path);
            n = be32(a + 12);
            p = at(b.p, b.n, be32(a + 8), n, path);
        }
        if (n < 32 || le32(p) != 0xfeedfacf) die("%s: not a 64-bit Mach-O file", path);
        uint64_t off = 32;
        const uint8_t *cd = NULL;
        uint32_t cdBytes = 0;
        for (uint32_t i = 0; i < le32(p + 16) && !cd; ++i) {
            const uint8_t *c = at(p, n, off, 16, path);
            if (le32(c) == 0x1d) { /* LC_CODE_SIGNATURE */
                const uint32_t sigBytes = le32(c + 12);
                const uint8_t *sig = at(p, n, le32(c + 8), sigBytes, path);
                if (sigBytes < 12 || be32(sig) != 0xfade0cc0) die("%s: damaged signature", path);
                for (uint32_t k = 0; k < be32(sig + 8) && !cd; ++k) {
                    const uint32_t where = be32(at(sig, sigBytes, 12 + 8ull * k, 8, path) + 4);
                    const uint8_t *blob = at(sig, sigBytes, where, 8, path);
                    if (be32(blob) != 0xfade0c02) continue;
                    cdBytes = be32(blob + 4);
                    if (cdBytes < 44) die("%s: damaged signature", path);
                    at(sig, sigBytes, where, cdBytes, path);
                    if (blob[37] == 2) cd = blob; /* hashType SHA-256 */
                }
            }
            off += le32(c + 4);
        }
        if (!cd) die("%s: not signed (ad hoc is enough)", path);
        if (found == room) die("too many programs: the host has %u spare trust entries", ADDON_TRUST_SPARES);
        uint8_t digest[32];
        sha256(cd, cdBytes, digest);
        memcpy(out[found++], digest, 20);
    }
    free(b.p);
    return found;
}

/* ---- the module: an ELF shared object that imports kernel symbols by name (hosts/pi5) ---- */

struct module {
    struct buf file;
    uint64_t loadBytes; /* the part that goes into the slot, at address 0 */
    uint32_t entry, symCount, relCount[2];
    const uint8_t *load, *syms, *rel[2];
    const char *names;
};

/* The file bytes behind a module address. */
static const uint8_t *mod_at(const struct module *m, uint64_t va, uint64_t len) {
    const uint8_t *p = m->file.p;
    for (unsigned i = 0; i < p[56]; ++i) {
        const uint8_t *h = at(p, m->file.n, le64(p + 32) + 56ull * i, 56, "the module");
        if (le32(h) == 1 && va >= le64(h + 16) && va - le64(h + 16) <= le64(h + 32) && len <= le64(h + 32) - (va - le64(h + 16)))
            return at(p, m->file.n, le64(h + 8) + (va - le64(h + 16)), len, "the module");
    }
    die("the module is damaged");
    return NULL;
}

static void open_module(struct module *m, const char *path) {
    memset(m, 0, sizeof *m);
    m->file = load(path);
    const uint8_t *p = m->file.p, *dyn = NULL;
    uint64_t dynBytes = 0, dt[32] = {0};
    if (m->file.n < 64 || memcmp(p, "\177ELF\2\1", 6) || p[16] != 3 || p[18] != 183) die("%s: not a Windfall module", path);
    for (unsigned i = 0; i < p[56]; ++i) {
        const uint8_t *h = at(p, m->file.n, le64(p + 32) + 56ull * i, 56, path);
        if (le32(h) == 1 && !le64(h + 16)) {
            m->loadBytes = le64(h + 32);
            m->load = at(p, m->file.n, le64(h + 8), m->loadBytes, path);
            if (le64(h + 40) != m->loadBytes) die("%s: a module may not have writable data", path);
        } else if (le32(h) == 2) {
            dynBytes = le64(h + 32);
            dyn = at(p, m->file.n, le64(h + 8), dynBytes, path);
        }
    }
    if (!m->load || !dyn) die("%s: not a Windfall module", path);
    for (uint64_t o = 0; o + 16 <= dynBytes; o += 16)
        if (le64(dyn + o) < 32) dt[le64(dyn + o)] = le64(dyn + o + 8);
    if (!dt[4] || !dt[5] || !dt[6] || !dt[10]) die("%s: not a Windfall module", path);
    m->entry = (uint32_t)le64(p + 24);
    m->symCount = le32(mod_at(m, dt[4], 8) + 4); /* DT_HASH: nchain */
    m->syms = mod_at(m, dt[6], 24ull * m->symCount);
    m->names = (const char *)mod_at(m, dt[5], dt[10]);
    if (m->names[dt[10] - 1]) die("%s: damaged", path);
    m->rel[0] = dt[7] ? mod_at(m, dt[7], dt[8]) : NULL, m->relCount[0] = dt[7] ? (uint32_t)(dt[8] / 24) : 0; /* RELA */
    m->rel[1] = dt[23] ? mod_at(m, dt[23], dt[2]) : NULL, m->relCount[1] = dt[23] ? (uint32_t)(dt[2] / 24) : 0; /* JMPREL */
    for (uint32_t i = 1; i < m->symCount; ++i)
        if (le32(m->syms + 24ull * i) >= dt[10]) die("%s: damaged", path);
}

/* A method table entry: a plain address, or a chained pointer with a 30-bit offset from the kernel's start. */
static uint64_t method_at(const struct image *im, uint64_t va) {
    uint64_t off, word;
    if (!kc_offset(im, va, 8, &off)) die("the kernel's method tables are not where its symbols say");
    word = le64(im->kc + off);
    return !word || word >= 0xfffffe0000000000ull ? word : kc_address(im, 0) + (word & 0x3fffffff);
}

/* Links the module at the slot, against this kernel, and checks the method table slots it relies on. */
static void put_module(struct image *im, const struct module *m) {
    uint8_t *to = im->slot + MODULE_OFFSET;
    const uint64_t base = im->slotVa + MODULE_OFFSET;
    if (m->loadBytes > ADDON_SLOT_BYTES - MODULE_OFFSET) die("the module is larger than the slot");
    memcpy(to, m->load, m->loadBytes);

    const char **names = calloc(m->symCount, sizeof *names);
    uint64_t *addr = calloc(m->symCount, sizeof *addr), checks = 0;
    uint32_t missing = 0;
    if (!names || !addr) die("out of memory");
    for (uint32_t i = 0; i < m->symCount; ++i) {
        const uint8_t *s = m->syms + 24ull * i;
        names[i] = m->names + le32(s);
        if (!i || s[6] || s[7]) addr[i] = i ? base + le64(s + 8) : 1; /* the module's own */
        if (i && (s[6] || s[7]) && !strcmp(names[i], "windfall_vtable_checks")) checks = le64(s + 8);
    }
    kc_symbols(im, names, addr, m->symCount);
    for (uint32_t i = 1; i < m->symCount; ++i)
        if (!addr[i]) {
            fprintf(stderr, "windfall-image: this kernel has no %s\n", names[i]);
            ++missing;
        }
    if (missing) die("this macOS version is not the one this Windfall is for (27.2.1, 26B131)");

    for (int t = 0; t < 2; ++t)
        for (uint32_t i = 0; i < m->relCount[t]; ++i) {
            const uint8_t *r = m->rel[t] + 24ull * i;
            const uint64_t where = le64(r), add = le64(r + 16);
            const uint32_t type = le32(r + 8), sym = le32(r + 12);
            uint64_t v;
            if (where > m->loadBytes - 8 || sym >= m->symCount) die("the module is damaged");
            if (type == 1027) v = base + add;                                            /* RELATIVE */
            else if (type == 257 || type == 1025 || type == 1026) v = addr[sym] + add; /* ABS64, GLOB_DAT, JUMP_SLOT */
            else die("the module has a relocation of unknown type %u", type);
            memcpy(to + where, &v, 8);
        }

    if (!checks) die("the module has no method table checks");
    for (uint64_t o = checks; o + 24 <= m->loadBytes && le64(to + o); o += 24) {
        const uint64_t methods = le64(to + o) + 16, slot = le64(to + o + 8), want = le64(to + o + 16);
        int ok = 1;
        if (want) ok = method_at(im, methods + 8 * slot) == want;
        else /* the table ends after `slot` methods */
            for (uint64_t k = 0; k <= slot && ok; ++k) ok = !method_at(im, methods + 8 * k) == (k == slot);
        if (!ok)
            die("the kernel's method table at 0x%llx differs from macOS 27.2.1 (26B131) at slot %llu",
                (unsigned long long)methods, (unsigned long long)slot);
    }
    const uint32_t entry = MODULE_OFFSET + m->entry;
    memcpy(im->slot + 20, &entry, 4);
    free(names);
    free(addr);
}

static void install(const char *path, const char *out, const char *module, const char *version, char **programs, int count) {
    struct image im;
    struct module m;
    open_image(&im, path);
    need_slot(&im, path);
    open_module(&m, module);
    take_out(&im);
    struct record r = {.name = RECORD_NAME};
    snprintf(r.version, sizeof r.version, "%s", version);
    uint8_t hash[ADDON_TRUST_SPARES][20];
    uint32_t n = 0;
    for (int i = 0; i < count; ++i) n += code_hashes(programs[i], hash + n, ADDON_TRUST_SPARES - n);
    for (uint32_t i = 0; i < n; ++i) {
        if (bsearch(hash[i], im.trust, im.trustCount, 24, trust_cmp)) continue; /* the host trusts it already */
        uint8_t *e = NULL;
        for (uint32_t k = 0; k < im.trustCount && !e; ++k)
            if (is_spare(im.trust + 24ull * k)) e = im.trust + 24ull * k;
        if (!e) die("no spare trust entries left in %s", path);
        memcpy(e, hash[i], 20); /* the spare has the type and flags of a plain SHA-256 entry */
        qsort(im.trust, im.trustCount, 24, trust_cmp);
        memcpy(r.hash[r.hashes++], hash[i], 20);
    }
    put_module(&im, &m);
    memcpy(im.slot + sizeof(struct addon_slot), &r, sizeof r);
    store(out, &im.file);
    printf("Windfall %s is in %s: %llu bytes of driver at 0x%llx, %u trusted code hashes\n", r.version, out,
           (unsigned long long)m.loadBytes, (unsigned long long)im.slotVa, r.hashes);
}

int main(int argc, char **argv) {
    struct image im;
    if (argc == 3 && !strcmp(argv[1], "status")) {
        open_image(&im, argv[2]);
        if (!im.slot || !im.trust) {
            puts("no add-on slot: this Pectin or Malum kernel is older than the hook Windfall needs");
            return 4;
        }
        const struct record *r = record_of(&im);
        if (r && strcmp(r->name, RECORD_NAME)) {
            printf("another add-on (%.15s) is installed\n", r->name);
            return 3;
        }
        if (r) printf("Windfall %.47s is installed\n", r->version);
        else puts("ready for Windfall; not installed");
        return r ? 0 : 3;
    }
    if (argc >= 6 && !strcmp(argv[1], "install")) {
        install(argv[2], argv[3], argv[4], argv[5], argv + 6, argc - 6);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "remove")) {
        open_image(&im, argv[2]);
        need_slot(&im, argv[2]);
        const int had = record_of(&im) != NULL;
        take_out(&im);
        store(argv[3], &im.file);
        puts(had ? "Windfall is out of the kernel image" : "Windfall was not in the kernel image");
        return 0;
    }
    fputs("usage: windfall-image status IMAGE | install IMAGE OUT MODULE VERSION [PROGRAM...] | remove IMAGE OUT\n", stderr);
    return 2;
}
