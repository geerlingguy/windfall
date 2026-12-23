/*
 * SPDX-License-Identifier: MIT
 * Starting an app's renderer (malum_app_start.h), with the app's surface missing in the child as on macOS:
 *   cc -Wall -Wextra -Irenderer/metal/rwa renderer/test/test_app_start.c -o /tmp/app-start && /tmp/app-start
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
/* the test isn't root */
#define setgid(id) ((void)(id), 0)
#define setuid(id) ((void)(id), 0)
#include "malum_app_start.h"

static int fails;
static void expect(const char *what, int ok) {
    printf("%-72s %s\n", what, ok ? "PASS" : "FAIL");
    fails += !ok;
}
/* files open past stderr, without the one that lists them */
static int open_files(void) {
    int n = 0;
    DIR *d = opendir("/proc/self/fd");
    for (struct dirent *e; (e = readdir(d));) n += atoi(e->d_name) > 2 && atoi(e->d_name) != dirfd(d);
    closedir(d);
    return n;
}
/* the renderer: exits with 10 + its open files, + 50 if it could write to its recording */
static int is(const char *name, const char *value) { return getenv(name) && !strcmp(getenv(name), value); }
static int renderer(int argc, char **argv) {
    if (getenv("RWA_RADEONSI")) { /* the card's renderer: 90 if its settings are right */
        if (getenv("TEST_NO_CARD")) use_software(argv);
        return is("TEST_CACHE", "card") && is("TEST_HEAP", "4") && !getenv("RWA_SOFTWARE") ? 90 : 91;
    }
    if (getenv("TEST_NO_CARD")) /* the CPU's, after the card's gave up: 95 */
        return is("TEST_CACHE", "cpu") && is("RWA_SOFTWARE", "1") && !getenv("MALUM_APP_SOFTWARE") && !strcmp(argv[2], "77") ? 95 : 96;
    int files = open_files(), wrote = argc == 4 && write(atoi(argv[3]), argv[2], strlen(argv[2])) == (ssize_t)strlen(argv[2]);
    return strcmp(argv[2], "77") ? 1 : 10 + files + (wrote ? 50 : 0);
}
/* its exit status, or -signal */
static int start(const int *surface) {
    int st;
    start_renderer("/proc/self/exe", 77, *surface);
    if (wait(&st) < 0) return -1000;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}
int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--serve")) return renderer(argc, argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int fd = 3; fd < 1024; fd++) close(fd); /* CI leaves files open for every step */
    char dir[] = "/tmp/app-start-XXXXXX", set[200], file[200], text[8] = "", name[64];
    int *surface = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (surface == MAP_FAILED || !mkdtemp(dir) || madvise(surface, 4096, MADV_DONTFORK)) return perror("setup"), 1;
    if (proc_name(getpid(), name, sizeof name) <= 0) return 1;
    *surface = getpid();
    int before = open_files();
    unsetenv("MALUM_APP_RECORD");
    expect("without the setting: a renderer with no extra file", start(surface) == 10);
    snprintf(set, sizeof set, "%s:%s", name, dir);
    setenv("MALUM_APP_RECORD", set, 1);
    expect("the named app: a renderer that writes to its one extra file", start(surface) == 61);
    snprintf(file, sizeof file, "%s/%s-%d.rec", dir, name, getpid());
    FILE *f = fopen(file, "r");
    expect("  and the recording has what it wrote", f && fgets(text, sizeof text, f) && !strcmp(text, "77"));
    if (f) fclose(f);
    expect("a recording that exists already: a renderer without one", start(surface) == 10);
    unlink(file);
    rmdir(dir);
    expect("a folder that doesn't exist: a renderer without a recording", start(surface) == 10);
    snprintf(set, sizeof set, "%sx:/tmp", name);
    setenv("MALUM_APP_RECORD", set, 1);
    expect("another app's name: a renderer without a recording", start(surface) == 10);
    /* an app whose renderer starts while another's recording is open */
    int other = open("/dev/null", O_WRONLY | O_CLOEXEC);
    expect("an open recording doesn't reach another app's renderer", start(surface) == 10);
    close(other);
    expect("the daemon keeps no recording open", open_files() == before);
    unsetenv("MALUM_APP_RECORD");
    setenv("RWA_SOFTWARE", "1", 1);
    setenv("TEST_CACHE", "cpu", 1);
    setenv("MALUM_APP_CARD_ENV", "TEST_CACHE=card,TEST_HEAP=4", 1);
    setenv("MALUM_APP_CARD", "/nowhere", 1);
    expect("the card's build is missing: the CPU's renderer", start(surface) == 10);
    setenv("MALUM_APP_CARD", "/proc/self/exe", 1);
    expect("the card's renderer has its own settings", start(surface) == 90);
    setenv("TEST_NO_CARD", "1", 1);
    expect("no usable card: the CPU's renderer, with its settings back", start(surface) == 95);
    printf("%s\n", fails ? "FAILED" : "all pass");
    return fails != 0;
}
