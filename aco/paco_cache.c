/* See paco_cache.h. A file: struct file_head, struct paco_kernel, the code. The kernel's layout belongs to the build, which
 * is part of the name. */
#include "paco_cache.h"
#include "air2nir.h"
#include "util/mesa-blake3.h"
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct file_head {
   char magic[8];
   uint32_t kernel_bytes, code_dw;
   uint8_t hash[BLAKE3_KEY_LEN]; /* of all that follows */
};
static const char k_magic[8] = "wfpaco1";

/* with its length, so that two neighbors can't trade bytes */
static void
add(struct mesa_blake3 *h, const void *bytes, uint64_t n)
{
   _mesa_blake3_update(h, &n, sizeof(n));
   if (n)
      _mesa_blake3_update(h, bytes, n);
}

static void
add_string(struct mesa_blake3 *h, const char *s)
{
   add(h, s ? s : "", s ? strlen(s) + 1 : 0);
}

void
paco_cache_key(struct paco_cache_key *key, const void *build, size_t build_size, uint32_t gfx, const void *air, size_t air_size,
               const char *kernel, const struct mf_air_linked_function *linked, unsigned linked_count, const unsigned local[3],
               const uint32_t *tg_len, const struct paco_kernel *in)
{
   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   add(&h, build, build_size);
   add(&h, air, air_size);
   add_string(&h, kernel);
   for (unsigned i = 0; i < linked_count; i++) {
      add_string(&h, linked[i].name);
      add(&h, linked[i].bitcode, linked[i].size);
   }
   const uint32_t rest[] = {gfx, local[0], local[1], local[2], in->aligned, in->constants, in->wide, in->wave, tg_len != NULL};
   add(&h, rest, sizeof(rest));
   add(&h, tg_len, tg_len ? PACO_MAX_TG_BUFFERS * sizeof(*tg_len) : 0);
   /* what changes the compilers' output for debugging */
   static const char *const env[] = {"MFCS_NO_SPLIT", "WINDFALL_NO_REUSE", "WINDFALL_NV_VECTORS", "WINDFALL_NV_ROOM", "WINDFALL_NV_GPRS", "WINDFALL_NV_RAY_GPRS", "WINDFALL_WAVE", "WINDFALL_PASSES", "WINDFALL_CODE_PREFETCH", "WINDFALL_MIN_WAVES", "MFCS_NO_UNALIGNED", "MFCS_NO_MATRIX_UNROLL", "MFCS_NO_SGMAT_LAZY",
                                     "NAK_DEBUG",         "ACO_DEBUG",             "NIR_DEBUG"};
   for (unsigned i = 0; i < sizeof(env) / sizeof(*env); i++)
      add_string(&h, getenv(env[i]));
   uint8_t sum[BLAKE3_KEY_LEN];
   _mesa_blake3_final(&h, sum);
   for (unsigned i = 0; i < 32; i++)
      snprintf(key->name + 2 * i, 3, "%02x", sum[i]);
}

static void
hash_body(uint8_t sum[BLAKE3_KEY_LEN], const struct paco_kernel *k, const uint32_t *code)
{
   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, k, sizeof(*k));
   _mesa_blake3_update(&h, code, (size_t)k->h.code_dw * 4);
   _mesa_blake3_final(&h, sum);
}

static bool
read_all(int fd, void *to, size_t n)
{
   for (char *p = to; n;) {
      const ssize_t got = read(fd, p, n);
      if (got <= 0)
         return false;
      p += got;
      n -= (size_t)got;
   }
   return true;
}

static bool
write_all(int fd, const void *from, size_t n)
{
   for (const char *p = from; n;) {
      const ssize_t put = write(fd, p, n);
      if (put <= 0)
         return false;
      p += put;
      n -= (size_t)put;
   }
   return true;
}

bool
paco_cache_load(const char *dir, const struct paco_cache_key *key, struct paco_kernel *out)
{
   char path[1024];
   if (snprintf(path, sizeof(path), "%s/%s", dir, key->name) >= (int)sizeof(path))
      return false;
   const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
   if (fd < 0)
      return false;
   struct file_head head;
   struct paco_kernel k;
   struct stat st;
   uint32_t *code = NULL;
   uint8_t sum[BLAKE3_KEY_LEN];
   bool ok = !fstat(fd, &st) && read_all(fd, &head, sizeof(head)) && !memcmp(head.magic, k_magic, sizeof(k_magic)) &&
             head.kernel_bytes == sizeof(k) && head.code_dw &&
             (uint64_t)st.st_size == sizeof(head) + sizeof(k) + (uint64_t)head.code_dw * 4 && read_all(fd, &k, sizeof(k)) &&
             k.h.code_dw == head.code_dw && (code = malloc((size_t)head.code_dw * 4)) &&
             read_all(fd, code, (size_t)head.code_dw * 4);
   if (ok) {
      hash_body(sum, &k, code);
      ok = !memcmp(sum, head.hash, sizeof(sum));
   }
   if (ok) {
      futimens(fd, NULL); /* used now */
      k.code = code;
      *out = k;
   } else {
      free(code);
   }
   close(fd);
   return ok;
}

struct entry {
   struct timespec used;
   uint64_t size;
   char name[80];
};

static int
older_first(const void *a, const void *b)
{
   const struct timespec *x = &((const struct entry *)a)->used, *y = &((const struct entry *)b)->used;
   if (x->tv_sec != y->tv_sec)
      return x->tv_sec < y->tv_sec ? -1 : 1;
   return x->tv_nsec < y->tv_nsec ? -1 : x->tv_nsec > y->tv_nsec;
}

/* Only files that this cache wrote: 64 hexadecimal digits, and perhaps the end of a temporary name */
static bool
is_ours(const char *name)
{
   return strspn(name, "0123456789abcdef") == 64 && (!name[64] || !strncmp(name + 64, ".tmp", 4)) &&
          strlen(name) < sizeof(((struct entry *)0)->name);
}

static void
trim(const char *dir, uint64_t max_bytes)
{
   DIR *d = opendir(dir);
   if (!d)
      return;
   struct entry *e = NULL;
   size_t n = 0, cap = 0;
   uint64_t total = 0;
   for (struct dirent *f; (f = readdir(d));) {
      struct stat st;
      if (!is_ours(f->d_name) || fstatat(dirfd(d), f->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))
         continue;
      if (n == cap) {
         struct entry *more = realloc(e, (cap = cap ? 2 * cap : 256) * sizeof(*e));
         if (!more)
            break;
         e = more;
      }
#ifdef __APPLE__
      e[n].used = st.st_mtimespec;
#else
      e[n].used = st.st_mtim;
#endif
      e[n].size = (uint64_t)st.st_size;
      strcpy(e[n].name, f->d_name);
      total += e[n++].size;
   }
   if (total > max_bytes) {
      qsort(e, n, sizeof(*e), older_first);
      /* a quarter more than needed, so that not every new kernel has to do this */
      for (size_t i = 0; i < n && total > max_bytes / 4 * 3; i++)
         if (!unlinkat(dirfd(d), e[i].name, 0))
            total -= e[i].size;
   }
   free(e);
   closedir(d);
}

bool
paco_cache_store(const char *dir, const struct paco_cache_key *key, const struct paco_kernel *in, uint64_t max_bytes)
{
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   if (!in->h.code_dw || (uint64_t)in->h.code_dw * 4 > max_bytes / 4)
      return false;
   char path[1024], temp[1024];
   if (snprintf(path, sizeof(path), "%s/%s", dir, key->name) >= (int)sizeof(path) ||
       snprintf(temp, sizeof(temp), "%s/%s.tmpXXXXXX", dir, key->name) >= (int)sizeof(temp))
      return false;
   const int fd = mkstemp(temp);
   if (fd < 0)
      return false;
   struct paco_kernel k;
   memcpy(&k, in, sizeof(k));
   k.code = NULL;
   struct file_head head = {.kernel_bytes = sizeof(k), .code_dw = k.h.code_dw};
   memcpy(head.magic, k_magic, sizeof(k_magic));
   hash_body(head.hash, &k, in->code);
   bool ok = write_all(fd, &head, sizeof(head)) && write_all(fd, &k, sizeof(k)) &&
             write_all(fd, in->code, (size_t)k.h.code_dw * 4);
   ok = !close(fd) && ok && !rename(temp, path);
   if (!ok) {
      unlink(temp);
      return false;
   }
   pthread_mutex_lock(&lock);
   trim(dir, max_bytes);
   pthread_mutex_unlock(&lock);
   return true;
}

static pthread_mutex_t g_claims_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_claims_changed = PTHREAD_COND_INITIALIZER;
static struct paco_cache_claim *g_claims; /* the kernels that compile now */

bool
paco_cache_load_or_claim(const char *dir, struct paco_cache_claim *claim, struct paco_kernel *out)
{
   if (paco_cache_load(dir, &claim->key, out))
      return true;
   pthread_mutex_lock(&g_claims_lock);
   for (struct paco_cache_claim *c = g_claims; c;) {
      if (strcmp(c->key.name, claim->key.name)) {
         c = c->next;
         continue;
      }
      pthread_cond_wait(&g_claims_changed, &g_claims_lock);
      c = g_claims;
   }
   claim->next = g_claims;
   g_claims = claim;
   pthread_mutex_unlock(&g_claims_lock);
   /* another thread can have stored it since the first look, also without a wait */
   if (!paco_cache_load(dir, &claim->key, out))
      return false;
   paco_cache_release(claim);
   return true;
}

void
paco_cache_release(struct paco_cache_claim *claim)
{
   pthread_mutex_lock(&g_claims_lock);
   struct paco_cache_claim **at = &g_claims;
   while (*at != claim)
      at = &(*at)->next;
   *at = claim->next;
   pthread_cond_broadcast(&g_claims_changed);
   pthread_mutex_unlock(&g_claims_lock);
}
