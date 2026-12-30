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
    if (is("TEST_SPARE", "1") && argc == 3) return is("TEST_CACHE", "card") ? 80 + (atoi(argv[2]) == 77) : 82; /* after a failed start */
    if (getenv("RWA_RADEONSI")) { /* the card's renderer: 90 if its settings are right */
        if (getenv("TEST_NO_CARD")) use_software(argv);
        return is("TEST_CACHE", "card") && is("TEST_HEAP", "4") && !getenv("RWA_SOFTWARE") ? 90 : 91;
    }
    if (getenv("TEST_NO_CARD")) /* the CPU's, after the card's gave up: 95 */
        return is("TEST_CACHE", "cpu") && is("RWA_SOFTWARE", "1") && !getenv("MALUM_APP_SOFTWARE") && !strcmp(argv[2], "77") ? 95 : 96;
    int files = open_files(), wrote = argc == 4 && write(atoi(argv[3]), argv[2], strlen(argv[2])) == (ssize_t)strlen(argv[2]);
    return strcmp(argv[2], "77") ? 1 : 10 + files + (wrote ? 50 : 0);
}
/* as the daemon does: waits for what comes next, then gives back what ended. The last one's status, or -1 */
static int ended(struct ma_ctl *c, int *hello, int *back) {
    struct started s;
    int st, last = -1;
    int said = 0;
    while (last == -1 && !said) { /* a signal can end the wait before its byte is read */
        said = wait_for_apps(*hello);
        while (started_ended(&s, &st)) last = st, *back += s.surface == 77 && claim_back(c, s.app);
    }
    *hello = said;
    return last;
}
static void retries(int *surface) {
    struct ma_ctl c = {.magic = MA_MAGIC, .version = MA_VERSION, .pid = (uint32_t)*surface, .claimed = 1};
    int hello[2], in, back = 0;
    if (pipe(hello) || watch_renderers()) return expect("the daemon can watch its renderers", 0);
    pid_t child = start_renderer("/proc/self/exe", 77, *surface);
    started_add(child, 77, *surface);
    in = hello[0];
    int st = ended(&c, &in, &back);
    expect("a renderer that ended before it was ready: the app can ask again",
           child > 0 && in == 0 && WIFEXITED(st) && back == 1 && c.claimed == 0 && !n_started);
    c.claimed = 1;
    started_add(start_renderer("/nowhere", 77, *surface), 77, *surface);
    in = hello[0], ended(&c, &in, &back);
    expect("the renderer's file is missing: the same", back == 2 && c.claimed == 0);
    c.claimed = 2;
    started_add(start_renderer("/proc/self/exe", 77, *surface), 77, *surface);
    in = hello[0], ended(&c, &in, &back);
    expect("a renderer that was ready: not another one", back == 2 && c.claimed == 2 && !n_started);
    c.claimed = 1;
    expect("another app's surface by now: left alone", !claim_back(&c, *surface + 1) && c.claimed == 1);
    c.claimed = MA_NO_RENDERER;
    expect("an app that gave up: left alone", !claim_back(&c, *surface) && c.claimed == MA_NO_RENDERER);
    /* one that still runs */
    c.claimed = 1;
    if (!(child = fork())) pause(), _exit(0);
    started_add(child, 77, *surface);
    (void)!write(hello[1], "", 1);
    in = hello[0], ended(&c, &in, &back);
    expect("another app's hello while a renderer starts: it keeps its claim", in == 1 && back == 2 && c.claimed == 1 && n_started == 1);
    kill(child, SIGKILL);
    in = -1, st = ended(&c, &in, &back);
    expect("  until it is killed", WIFSIGNALED(st) && back == 3 && c.claimed == 0);
    signal(SIGCHLD, SIG_DFL);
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
    if (argc > 2 && !strcmp(argv[1], "--spare")) {
        const uint32_t id = spare_wait(atoi(argv[2]));
        if (getenv("TEST_SPARE")) spare_again(argv[0], id);
        if (is("TEST_CACHE", "own")) return id == 77 && open_files() == 0 && !getenv("RWA_RADEONSI") && !getenv("MALUM_APP_SOFTWARE") ? 72 : 73;
        return id == 77 && open_files() == 0 && is("TEST_CACHE", "card") ? 70 : 71;
    }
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
    unsetenv("TEST_NO_CARD");
    int st;
    start_spares("/proc/self/exe");
    expect("a waiting renderer takes the app, another the next one",
           waiting[1] >= 0 && start(surface) == 70 && start(surface) == 70 && waiting[0] < 0);
    waiting_count = 1;
    start_spares("/proc/self/exe");
    kill(waiting_pid[0], SIGKILL);
    wait(&st);
    expect("a waiting renderer that died: a new one", start(surface) == 90);
    setenv("TEST_SPARE", "1", 1);
    start_spares("/proc/self/exe");
    expect("a waiting renderer without the card starts again for the app", start(surface) == 81);
    unsetenv("TEST_SPARE");
    start_spares("/proc/self/exe");
    close(waiting[0]);
    expect("the daemon is gone: the waiting renderer ends", wait(&st) > 0 && WIFEXITED(st) && !WEXITSTATUS(st));
    /* the Pi 5: the daemon is the card's build itself */
    unsetenv("MALUM_APP_CARD");
    setenv("TEST_CACHE", "own", 1);
    waiting_count = -1;
    start_spares("/proc/self/exe");
    expect("no other build for the card, and no number: none waits", !waiting_count && start(surface) == 10);
    setenv("MALUM_APP_SPARES", "1", 1);
    waiting_count = -1;
    start_spares("/proc/self/exe");
    expect("... with a number: the daemon's own build waits, in its settings", start(surface) == 72);
    if (waiting[0] >= 0) close(waiting[0]), wait(&st);
    waiting_count = 0;
    unsetenv("MALUM_APP_SPARES");
    unsetenv("TEST_CACHE");
    retries(surface);
    printf("%s\n", fails ? "FAILED" : "all pass");
    return fails != 0;
}
