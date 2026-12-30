/* SPDX-License-Identifier: MIT
 * For parallel.sh: kernels compiled on 8 threads at once are the same as one after the other, and the same again from the
 * cache on disk (paco_cache.h).
 * Usage: parallel_test GFX DIRECTORY FILE:KERNEL... (the directory: empty) */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "paco.h"
#include "paco_cache.h"

enum { THREADS = 8, ROUNDS = 6, MAX = 128 };
static struct job {
   const char *name;
   void *air;
   size_t size;
   bool wide;
   struct paco_kernel first;
} g_job[MAX];
static unsigned g_jobs;
static atomic_uint g_next, g_bad;
static uint32_t g_gfx;
static const unsigned k_local[3] = {64, 1, 1};

static bool
compile(const struct job *j, struct paco_kernel *k)
{
   char err[512];
   *k = (struct paco_kernel){.aligned = ~0u, .constants = ~0u, .wide = j->wide};
   if (paco_compile(j->air, j->size, j->name, k_local, NULL, false, false, k, err, sizeof(err)))
      return true;
   printf("%s: %s\n", j->name, err);
   return false;
}

static bool
same(const struct paco_kernel *a, const struct paco_kernel *b)
{
   struct paco_kernel x, y;
   memcpy(&x, a, sizeof(x));
   memcpy(&y, b, sizeof(y));
   x.code = y.code = NULL;
   return !memcmp(&x, &y, sizeof(x)) && !memcmp(a->code, b->code, (size_t)a->h.code_dw * 4);
}

static void *
work(void *arg)
{
   (void)arg;
   for (unsigned i; (i = atomic_fetch_add(&g_next, 1)) < g_jobs * ROUNDS;) {
      const struct job *j = &g_job[(i * 7 + i / g_jobs) % g_jobs];
      struct paco_kernel k;
      if (!compile(j, &k) || !same(&k, &j->first)) {
         printf("%s: not the same in parallel\n", j->name);
         atomic_fetch_add(&g_bad, 1);
      }
      paco_kernel_free(&k);
   }
   return NULL;
}

static void
check(bool ok, const char *what)
{
   printf("%s: %s\n", what, ok ? "PASS" : "FAIL");
   if (!ok)
      atomic_fetch_add(&g_bad, 1);
}

static struct paco_cache_key
key_of(const struct job *j, const char *build)
{
   struct paco_cache_key key;
   const struct paco_kernel in = {.aligned = ~0u, .constants = ~0u, .wide = j->wide};
   paco_cache_key(&key, build, strlen(build), g_gfx, j->air, j->size, j->name, NULL, 0, k_local, NULL, &in);
   return key;
}

static uint64_t
dir_bytes(const char *dir, unsigned *files)
{
   uint64_t n = 0;
   DIR *d = opendir(dir);
   *files = 0;
   for (struct dirent *f; d && (f = readdir(d));) {
      struct stat st;
      if (f->d_name[0] != '.' && !fstatat(dirfd(d), f->d_name, &st, 0)) {
         n += (uint64_t)st.st_size;
         ++*files;
      }
   }
   if (d)
      closedir(d);
   return n;
}

static void
test_cache(const char *dir)
{
   const uint64_t large = 1u << 30;
   bool ok = true, none = true;
   for (unsigned i = 0; i < g_jobs; i++) {
      const struct paco_cache_key key = key_of(&g_job[i], "a");
      struct paco_kernel k;
      none &= !paco_cache_load(dir, &key, &k);
      ok &= paco_cache_store(dir, &key, &g_job[i].first, large);
   }
   check(none, "an empty cache has nothing");
   for (unsigned i = 0; i < g_jobs; i++) {
      const struct paco_cache_key key = key_of(&g_job[i], "a");
      struct paco_kernel k;
      if (!paco_cache_load(dir, &key, &k)) {
         ok = false;
         continue;
      }
      ok &= same(&k, &g_job[i].first);
      paco_kernel_free(&k);
   }
   unsigned files;
   const uint64_t bytes = dir_bytes(dir, &files);
   check(ok && files == g_jobs, "every kernel comes back from the cache as it was, one file for each");

   struct job other = g_job[0];
   struct paco_kernel k;
   struct paco_cache_key key = key_of(&other, "b");
   none = !paco_cache_load(dir, &key, &k);
   other.size -= 4;
   key = key_of(&other, "a");
   check(none && !paco_cache_load(dir, &key, &k), "not for another build of the compiler, nor for other AIR");

   /* damage: one bit of the code, then a file cut short */
   char path[1200];
   key = key_of(&g_job[0], "a");
   snprintf(path, sizeof(path), "%s/%s", dir, key.name);
   struct stat st;
   int fd = open(path, O_RDWR);
   char c = 0;
   ok = fd >= 0 && !fstat(fd, &st) && pread(fd, &c, 1, st.st_size - 5) == 1;
   c ^= 4;
   ok = ok && pwrite(fd, &c, 1, st.st_size - 5) == 1 && !paco_cache_load(dir, &key, &k);
   ok = ok && !ftruncate(fd, st.st_size - 4) && !paco_cache_load(dir, &key, &k) && !ftruncate(fd, 3) &&
        !paco_cache_load(dir, &key, &k);
   close(fd);
   check(ok, "a damaged file isn't used");
   check(paco_cache_store(dir, &key, &g_job[0].first, large) && paco_cache_load(dir, &key, &k), "and is replaced");
   paco_kernel_free(&k);

   /* The files so far are from 1970, except one that is used now. Then one more, with room for half of them */
   for (unsigned i = 0; i < g_jobs; i++) {
      const struct paco_cache_key old = key_of(&g_job[i], "a");
      snprintf(path, sizeof(path), "%s/%s", dir, old.name);
      const struct timespec t[2] = {{.tv_sec = 1000 + i}, {.tv_sec = 1000 + i}};
      utimensat(AT_FDCWD, path, t, 0);
   }
   snprintf(path, sizeof(path), "%s/other", dir);
   fd = open(path, O_CREAT | O_WRONLY, 0600);
   close(fd);
   ok = paco_cache_load(dir, &key, &k);
   if (ok)
      paco_kernel_free(&k);
   const struct paco_cache_key new = key_of(&g_job[1], "b"), oldest = key_of(&g_job[1], "a");
   ok = ok && paco_cache_store(dir, &new, &g_job[1].first, bytes / 2) && dir_bytes(dir, &files) <= bytes / 2;
   ok = ok && !paco_cache_load(dir, &oldest, &k) && !access(path, F_OK);
   bool kept = paco_cache_load(dir, &key, &k);
   if (kept)
      paco_kernel_free(&k);
   kept = kept && paco_cache_load(dir, &new, &k);
   if (kept)
      paco_kernel_free(&k);
   check(ok && kept, "a full cache drops the kernels used longest ago, and no one else's files");
}

static const char *g_dir;
static atomic_uint g_compiles;

static void *
want_one(void *arg)
{
   const struct job *j = arg;
   struct paco_cache_claim claim = {.key = key_of(j, "once")};
   struct paco_kernel k;
   if (!paco_cache_load_or_claim(g_dir, &claim, &k)) {
      const unsigned before = atomic_fetch_add(&g_compiles, 1);
      const bool ok = compile(j, &k);
      usleep(100000); /* as long as a large kernel, for the others to come */
      if (ok && before) /* the first one fails, so another thread has to do it */
         paco_cache_store(g_dir, &claim.key, &k, 1u << 30);
      paco_cache_release(&claim);
   }
   if (!same(&k, &j->first))
      atomic_fetch_add(&g_bad, 1);
   paco_kernel_free(&k);
   return NULL;
}

static void
test_claims(const char *dir)
{
   pthread_t t[THREADS];
   g_dir = dir;
   const unsigned bad = atomic_load(&g_bad);
   for (unsigned i = 0; i < THREADS; i++)
      pthread_create(&t[i], NULL, want_one, &g_job[0]);
   for (unsigned i = 0; i < THREADS; i++)
      pthread_join(t[i], NULL);
   check(atomic_load(&g_bad) == bad && atomic_load(&g_compiles) == 2,
         "threads that want one kernel wait for the one that compiles it, or do it if that one stored nothing");
}

int
main(int argc, char **argv)
{
   g_gfx = !strcmp(argv[1], "sm86") ? PACO_SM86 : !strcmp(argv[1], "sm120") ? PACO_SM120 : (uint32_t)atoi(argv[1]);
   paco_set_gfx(g_gfx);
   for (int i = 3; i < argc && g_jobs + 2 <= MAX; i++) {
      char *colon = strrchr(argv[i], ':');
      *colon = 0;
      FILE *f = fopen(argv[i], "rb");
      struct job j = {.name = colon + 1, .air = malloc(1 << 20)};
      j.size = f ? fread(j.air, 1, 1 << 20, f) : 0;
      if (f)
         fclose(f);
      for (int wide = 0; wide < 2; wide++) {
         j.wide = wide;
         if (!compile(&j, &j.first))
            return 1;
         g_job[g_jobs++] = j;
      }
   }
   pthread_t t[THREADS];
   for (unsigned i = 0; i < THREADS; i++)
      pthread_create(&t[i], NULL, work, NULL);
   for (unsigned i = 0; i < THREADS; i++)
      pthread_join(t[i], NULL);
   char what[128];
   snprintf(what, sizeof(what), "%u compiles on %d threads give the code of one after the other", g_jobs * ROUNDS, THREADS);
   check(!atomic_load(&g_bad), what);
   test_cache(argv[2]);
   test_claims(argv[2]);
   return atomic_load(&g_bad) != 0;
}
