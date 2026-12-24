/* Interface between windfall-amdgpu (C++) and Linux's powerplay (C) for SMU7 DPM. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* 10 or 11 for a Polaris 10/20/30 or Polaris 11 PCI ID, else 0: amdgpu's pciidlist, where four 0x67ff revisions
 * are Polaris 10 (asic_type_quirks). */
static inline int pectin_polaris_chip(uint16_t device, uint8_t revision) {
    switch (device) {
    case 0x67c0: case 0x67c1: case 0x67c2: case 0x67c4: case 0x67c7: case 0x67c8: case 0x67c9:
    case 0x67ca: case 0x67cc: case 0x67cf: case 0x67d0: case 0x67d4: case 0x67df: case 0x6fdf: return 10;
    case 0x67ff: return (revision == 0xe3 || revision == 0xe7 || revision == 0xf3 || revision == 0xf7) ? 10 : 11;
    case 0x67e0: case 0x67e1: case 0x67e3: case 0x67e7: case 0x67e8: case 0x67e9: case 0x67eb: case 0x67ef: return 11;
    /* Polaris 12 (Lexa: RX 540/550, Radeon 540/550/Pro WX 2100/3100): amdgpu_drv.c pciidlist */
    case 0x6980: case 0x6981: case 0x6985: case 0x6986: case 0x6987: case 0x6995: case 0x6997: case 0x699f: return 12;
    default: return 0;
    }
}
struct pectin_pm_host {
    void *cookie;
    uint32_t (*rd)(void *cookie, uint32_t dword);            /* MMIO register, dword offset */
    void (*wr)(void *cookie, uint32_t dword, uint32_t value);
    void *atom;                                              /* atom::Context */
    int (*atom_exec)(void *atom, int index, uint32_t *params, int params_size);
    int (*atom_data)(void *atom, int index, uint16_t *offset, uint16_t *size, uint8_t *frev, uint8_t *crev);
    int (*atom_cmd_rev)(void *atom, int index, uint8_t *frev, uint8_t *crev);
    uint8_t *bios;
    uint16_t device, subsystem_vendor, subsystem_device;
    uint8_t revision;
    uint32_t vram_width;
    uint32_t power_limit_w; /* nonzero: package power limit for the SMC (PkgPwrSetLimit) */
    uint32_t sclk_max_mhz;  /* nonzero: engine levels above this clock are disabled */
    uint32_t mclk_max_mhz;  /* nonzero: memory levels above this clock are disabled */
    uint32_t pp_feature;    /* nonzero: PowerPlay feature mask (amdgpu's ppfeaturemask) in place of the default */
    int mclk_high;          /* pin memory to its top level */
};
/* Runs what amdgpu's powerplay does at hw_init for a Polaris SMU7 part: reads the
 * PowerPlay table, builds and uploads the SMC DPM tables, enables DPM, thermal
 * protection and the fan controller. Returns 0 on success. */
int pectin_pm_enable(const struct pectin_pm_host *host, int verbose);
#ifdef __cplusplus
}
#endif
