/* SPDX-License-Identifier: MIT */
/* gelf.h for macOS: the 64-bit types under their generic names. */
#ifndef WINDFALL_COMPAT_GELF_H
#define WINDFALL_COMPAT_GELF_H
#include "libelf.h"
typedef Elf64_Ehdr GElf_Ehdr;
typedef Elf64_Shdr GElf_Shdr;
typedef Elf64_Sym GElf_Sym;
typedef Elf64_Rel GElf_Rel;
typedef Elf64_Rela GElf_Rela;
typedef Elf64_Phdr GElf_Phdr;
typedef Elf64_Nhdr GElf_Nhdr;
#define GELF_ST_BIND ELF64_ST_BIND
#define GELF_ST_TYPE ELF64_ST_TYPE
#define GELF_R_SYM ELF64_R_SYM
#define GELF_R_TYPE ELF64_R_TYPE
#endif
