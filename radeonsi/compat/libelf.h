/* SPDX-License-Identifier: MIT */
/* The libelf calls Mesa's AMD code names, declared for macOS. Nothing implements them there: mac_stubs.c
 * fails each one, which is fine because ACO shaders are raw code, not ELF. */
#ifndef WINDFALL_COMPAT_LIBELF_H
#define WINDFALL_COMPAT_LIBELF_H
#include <stddef.h>
#include <sys/types.h>
#include "elf.h"

#ifdef __cplusplus
extern "C" {
#endif
typedef struct Elf Elf;
typedef struct Elf_Scn Elf_Scn;
typedef enum { ELF_T_BYTE = 0 } Elf_Type;
typedef struct {
   void *d_buf;
   Elf_Type d_type;
   unsigned int d_version;
   size_t d_size;
   int64_t d_off;
   size_t d_align;
} Elf_Data;
typedef enum { ELF_K_NONE = 0, ELF_K_AR, ELF_K_COFF, ELF_K_ELF } Elf_Kind;
typedef enum { ELF_C_NULL = 0, ELF_C_READ, ELF_C_RDWR, ELF_C_WRITE, ELF_C_CLR, ELF_C_SET, ELF_C_FDDONE,
               ELF_C_FDREAD, ELF_C_READ_MMAP, ELF_C_RDWR_MMAP, ELF_C_WRITE_MMAP, ELF_C_READ_MMAP_PRIVATE,
               ELF_C_EMPTY, ELF_C_NUM } Elf_Cmd;

unsigned int elf_version(unsigned int version);
Elf *elf_memory(char *image, size_t size);
Elf *elf_begin(int fd, Elf_Cmd cmd, Elf *ref);
int elf_end(Elf *elf);
Elf_Kind elf_kind(Elf *elf);
Elf64_Ehdr *elf64_getehdr(Elf *elf);
Elf64_Shdr *elf64_getshdr(Elf_Scn *scn);
Elf64_Phdr *elf64_getphdr(Elf *elf);
Elf_Scn *elf_getscn(Elf *elf, size_t index);
Elf_Scn *elf_nextscn(Elf *elf, Elf_Scn *scn);
size_t elf_ndxscn(Elf_Scn *scn);
Elf_Data *elf_getdata(Elf_Scn *scn, Elf_Data *data);
char *elf_strptr(Elf *elf, size_t section, size_t offset);
int elf_getshdrnum(Elf *elf, size_t *dst);
int elf_getshdrstrndx(Elf *elf, size_t *dst);
int elf_errno(void);
const char *elf_errmsg(int error);
#ifdef __cplusplus
}
#endif
#endif
