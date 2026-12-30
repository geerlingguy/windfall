/* Compiled kernels on disk, so that a program's next start doesn't compile them again: one file for each, named by a hash
 * of everything that the code depends on. */
#ifndef PACO_CACHE_H
#define PACO_CACHE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "paco_compile.h"

struct paco_cache_key {
   char name[65]; /* the file's */
};
/* The arguments are paco_compile_linked's. build: what tells this build of the compiler from every other one. gfx: as in
 * paco_set_gfx. in: the kernel's inputs, before it is compiled. */
void paco_cache_key(struct paco_cache_key *key, const void *build, size_t build_size, uint32_t gfx, const void *air, size_t air_size,
                    const char *kernel, const struct mf_air_linked_function *linked, unsigned linked_count,
                    const unsigned local[3], const uint32_t *tg_len, const struct paco_kernel *in);
/* False if dir doesn't have it, or not whole: then *out is untouched. */
bool paco_cache_load(const char *dir, const struct paco_cache_key *key, struct paco_kernel *out);
/* The same for several threads that want one kernel at the same time: while another one compiles it, waits for that. False: the
 * caller compiles it, stores it if it likes, and in any case calls paco_cache_release with the same claim. */
struct paco_cache_claim {
   struct paco_cache_key key;
   struct paco_cache_claim *next;
};
bool paco_cache_load_or_claim(const char *dir, struct paco_cache_claim *claim, struct paco_kernel *out);
void paco_cache_release(struct paco_cache_claim *claim);
/* Then removes the files that were used longest ago, if all of them together have more than max_bytes. */
bool paco_cache_store(const char *dir, const struct paco_cache_key *key, const struct paco_kernel *k, uint64_t max_bytes);
#endif
