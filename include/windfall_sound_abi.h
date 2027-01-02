/* SPDX-License-Identifier: MIT */
/* What the Mac's driver extension (hosts/mac/dext/WindfallSound.cpp) gives `windfall-amdgpu audio`: the HD Audio function of a card. */
#ifndef WINDFALL_SOUND_ABI_H
#define WINDFALL_SOUND_ABI_H

#define WF_SOUND_FUNCTION "WindfallSound" /* the service's name */
#define WF_SOUND_WHERE 0                  /* the only method: no input, one output, where the function sees WF_SOUND_RAM */
#define WF_SOUND_REGS 0                   /* memory to map: the registers */
#define WF_SOUND_RAM 1                    /* and memory that both reach */
#define WF_SOUND_REG_BYTES 0x4000u
#define WF_SOUND_RAM_BYTES 0x14000u       /* windfall::Hda::kRamBytes, in whole pages of 16 KiB */

#endif
