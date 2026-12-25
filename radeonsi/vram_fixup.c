/*
 * SPDX-License-Identifier: MIT
 * vram_fixup: lets ordinary code (memcpy, memset, Mesa's packing) use a VRAM mapping on macOS on the Astra.
 * XNU maps the aperture as Device memory even when asked to write-combine (measured on boot 14, run m13-render1):
 * aligned accesses work, but an unaligned access or DC ZVA raises SIGBUS. For a fault inside the mapping, this
 * handler performs the faulting load, store or DC ZVA one byte at a time and resumes after it. Decoding follows
 * the Arm A64 encodings of the load/store register and pair classes (Arm ARM, C4.1.66 onwards).
 */
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/ucontext.h>
#include <unistd.h>

static uintptr_t vram_lo, vram_hi;
void vram_fixup_install(void *base, uint64_t size);
static struct sigaction previous;
static unsigned long fixups, log_left; /* AC_WINDFALL_FIXUP_LOG=N: report the first N fixups on stderr */

static uint64_t *xreg(mcontext_t mc, unsigned r, bool sp)
{
   static uint64_t zero;
   if (r < 29)
      return &mc->__ss.__x[r];
   if (r == 29)
      return &mc->__ss.__fp;
   if (r == 30)
      return &mc->__ss.__lr;
   if (sp)
      return &mc->__ss.__sp;
   zero = 0;
   return &zero; /* XZR: reads 0, writes vanish */
}

static int64_t sext(uint64_t v, unsigned bits)
{
   return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static bool in_vram(uintptr_t a, uint64_t n)
{
   return a >= vram_lo && a + n <= vram_hi;
}

/* One register's worth of bytes: loads read the aligned words around them (each VRAM read is a slow PCIe round
 * trip), stores write single bytes (posted, and always aligned). */
static void load_bytes(uintptr_t a, void *dst, unsigned n)
{
   for (uintptr_t w = a & ~(uintptr_t)7; w < a + n; w += 8) {
      const uint64_t v = *(volatile uint64_t *)w;
      for (unsigned i = 0; i < 8; i++)
         if (w + i >= a && w + i < a + n)
            ((uint8_t *)dst)[w + i - a] = (uint8_t)(v >> (8 * i));
   }
}
static void store_bytes(uintptr_t a, const void *src, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      ((volatile uint8_t *)a)[i] = ((const uint8_t *)src)[i];
}

/* Moves one register: GPR (zero- or sign-extended to 32 or 64 bits) or SIMD&FP (zeroing the rest of V). */
static bool transfer(mcontext_t mc, bool simd, unsigned rt, uintptr_t a, unsigned size, bool load, int sign_to)
{
   if (!in_vram(a & ~(uintptr_t)7, size + (a & 7)))
      return false;
   if (simd) {
      __uint128_t *v = &mc->__ns.__v[rt];
      if (load) {
         __uint128_t x = 0;
         load_bytes(a, &x, size);
         *v = x;
      } else {
         store_bytes(a, v, size);
      }
      return true;
   }
   uint64_t *x = xreg(mc, rt, false);
   if (load) {
      uint64_t v = 0;
      load_bytes(a, &v, size);
      if (sign_to)
         v = (uint64_t)sext(v, size * 8);
      if (sign_to == 32 || (!sign_to && size <= 4))
         v &= 0xffffffff;
      *x = v;
   } else {
      store_bytes(a, x, size);
   }
   return true;
}

static bool emulate(mcontext_t mc, uint32_t insn)
{
   const unsigned rt = insn & 31, rn = (insn >> 5) & 31;
   uint64_t *base = xreg(mc, rn, true);

   /* DC ZVA, Xt */
   if ((insn & 0xffffffe0) == 0xd50b7420) {
      uint64_t dczid;
      __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
      const uint64_t block = 4u << (dczid & 15);
      const uintptr_t a = *xreg(mc, rt, false) & ~(block - 1);
      if (!in_vram(a, block))
         return false;
      for (uint64_t i = 0; i < block; i += 8)
         *(volatile uint64_t *)(a + i) = 0;
      return true;
   }

   /* LDP/STP/LDNP/STNP/LDPSW: opc 31:30, V 26, mode 24:23, L 22, imm7 21:15, Rt2 14:10 */
   if ((insn & 0x3a000000) == 0x28000000) {
      const unsigned opc = insn >> 30, mode = (insn >> 23) & 3, rt2 = (insn >> 10) & 31;
      const bool simd = insn >> 26 & 1, load = insn >> 22 & 1;
      if (opc == 3 || (!simd && opc == 1 && !load))
         return false;
      const unsigned size = simd ? 4u << opc : (opc == 2 ? 8 : 4);
      const int64_t off = sext(insn >> 15 & 0x7f, 7) * size;
      const uintptr_t a = *base + (mode == 1 ? 0 : off);
      const int sign_to = !simd && opc == 1 ? 64 : 0;
      if (!transfer(mc, simd, rt2, a + size, size, load, sign_to))
         return false;
      if (load && !simd && rt == rt2)
         return false; /* unpredictable by the architecture; never emitted */
      if (!transfer(mc, simd, rt, a, size, load, sign_to))
         return false;
      if (mode == 1 || mode == 3)
         *base += off;
      return true;
   }

   /* Single register: size 31:30, V 26, opc 23:22 */
   if ((insn & 0x3a000000) != 0x38000000)
      return false;
   const unsigned sz = insn >> 30, opc = (insn >> 22) & 3;
   const bool simd = insn >> 26 & 1;
   unsigned size;
   bool load;
   int sign_to = 0;
   if (simd) {
      size = (opc & 2) ? (sz == 0 ? 16 : 0) : 1u << sz;
      load = opc & 1;
      if (!size)
         return false;
   } else {
      size = 1u << sz;
      load = opc != 0;
      if (opc >= 2) {
         if (sz == 3 || (sz == 2 && opc == 3))
            return false; /* PRFM and unallocated */
         sign_to = opc == 2 ? 64 : 32;
      }
   }
   uintptr_t a;
   int64_t writeback = 0;
   bool wb = false;
   if (insn & (1u << 24)) {
      /* unsigned 12-bit offset, scaled */
      a = *base + ((insn >> 10 & 0xfff) * size);
   } else if (!(insn & (1u << 21))) {
      /* 9-bit signed: 00 unscaled, 01 post-index, 10 unprivileged, 11 pre-index */
      const int64_t imm = sext(insn >> 12 & 0x1ff, 9);
      const unsigned mode = (insn >> 10) & 3;
      a = *base + (mode == 1 ? 0 : imm);
      if (mode == 1 || mode == 3)
         wb = true, writeback = imm;
   } else if (((insn >> 10) & 3) == 2) {
      /* register offset: Rm 20:16, option 15:13, S 12 */
      const unsigned option = (insn >> 13) & 7;
      uint64_t m = *xreg(mc, (insn >> 16) & 31, false);
      if (option == 2)
         m = (uint32_t)m;
      else if (option == 6)
         m = (uint64_t)(int64_t)(int32_t)m;
      else if (option != 3 && option != 7)
         return false;
      unsigned shift = 0;
      if (insn & (1u << 12))
         shift = __builtin_ctz(size);
      a = *base + (m << shift);
   } else {
      return false; /* atomics and others: not handled */
   }
   if (!transfer(mc, simd, rt, a, size, load, sign_to))
      return false;
   if (wb)
      *base += writeback;
   return true;
}

/* async-signal-safe: one line of hex fields */
static void log_fixup(uint64_t pc, uint32_t insn, uintptr_t far, bool ok)
{
   const uint64_t v[4] = {pc - (uint64_t)(uintptr_t)&vram_fixup_install, insn, far - vram_lo, ok};
   static const char *const names[4] = {"vram_fixup: pc-install ", " insn ", " offset ", " emulated "};
   char line[160];
   unsigned n = 0;
   for (unsigned f = 0; f < 4; f++) {
      for (const char *c = names[f]; *c; c++)
         line[n++] = *c;
      line[n++] = '0', line[n++] = 'x';
      for (int b = 60; b >= 0; b -= 4)
         line[n++] = "0123456789abcdef"[v[f] >> b & 15];
   }
   line[n++] = '\n';
   (void)write(2, line, n);
}

static void on_sigbus(int sig, siginfo_t *info, void *ctx)
{
   mcontext_t mc = ((ucontext_t *)ctx)->uc_mcontext;
   const uintptr_t far = (uintptr_t)info->si_addr;
   const bool ok = far >= vram_lo && far < vram_hi && emulate(mc, *(const uint32_t *)mc->__ss.__pc);
   if (log_left && far >= vram_lo && far < vram_hi) {
      log_left--;
      log_fixup(mc->__ss.__pc, *(const uint32_t *)mc->__ss.__pc, far, ok);
   }
   if (ok) {
      mc->__ss.__pc += 4;
      fixups++;
      return;
   }
   /* not ours: as if this handler had never been there */
   if (previous.sa_flags & SA_SIGINFO && previous.sa_sigaction) {
      previous.sa_sigaction(sig, info, ctx);
      return;
   }
   if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN && previous.sa_handler) {
      previous.sa_handler(sig);
      return;
   }
   signal(sig, SIG_DFL); /* returning re-runs the access, which now ends the process */
}

void vram_fixup_install(void *base, uint64_t size)
{
   vram_lo = (uintptr_t)base;
   vram_hi = vram_lo + size;
   if (getenv("AC_WINDFALL_FIXUP_LOG"))
      log_left = strtoul(getenv("AC_WINDFALL_FIXUP_LOG"), NULL, 0);
   struct sigaction sa;
   memset(&sa, 0, sizeof(sa));
   sa.sa_sigaction = on_sigbus;
   sa.sa_flags = SA_SIGINFO | SA_NODEFER;
   sigemptyset(&sa.sa_mask);
   sigaction(SIGBUS, &sa, &previous);
}

unsigned long vram_fixup_count(void)
{
   return fixups;
}
