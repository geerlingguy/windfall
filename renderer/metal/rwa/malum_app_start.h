/*
 * SPDX-License-Identifier: MIT
 * Starts the renderer of one app, with a file to record into if MALUM_APP_RECORD names the app (malum_app_record.h).
 * MALUM_APP_CARD=PATH starts that build of malum_gpud instead, which draws on the graphics card. If it can't use the
 * card (none, not started, no memory left on it), it becomes the CPU's build again, with the CPU's settings, before the
 * app hears of it. MALUM_APP_CARD_ENV=KEY=VALUE,... are settings for the card's renderers only.
 * Included by malum_appd.c; on its own so that test_app_start.c can run it on Linux.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../malum_app_proto.h"

#ifdef __APPLE__
extern int proc_name(int pid, void *buffer, uint32_t size);
#else
static int proc_name(int pid, void *buffer, uint32_t size) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/comm", pid);
    FILE *f = fopen(path, "r");
    char *s = f ? fgets(buffer, (int)size, f) : NULL;
    if (f) fclose(f);
    if (!s) return 0;
    s[strcspn(s, "\n")] = 0;
    return (int)strlen(s);
}
#endif
/* the recording's file, or -1. The daemon opens it: a renderer, as nobody, may not see the app's name or write there */
static int rec_open(int pid) {
    const char *e = getenv("MALUM_APP_RECORD"), *dir = e ? strchr(e, ':') : NULL;
    char name[64] = "", path[600];
    if (!dir || proc_name(pid, name, sizeof name) <= 0 || strlen(name) != (size_t)(dir - e) || strncmp(name, e, strlen(name))) return -1;
    snprintf(path, sizeof path, "%s/%s-%d.rec", dir + 1, name, pid);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) printf("app %d: not recorded: %s: %s\n", pid, path, strerror(errno));
    return fd;
}
extern char **environ;
#define CARD_PAIRS 16
/* The daemon's environment with the card's settings instead of its own; those it replaces go along in MALUM_APP_CPU_ENV */
static char **card_env(const char *self) {
    static char pairs[2048], back[600], cpu[2048];
    const char *set = getenv("MALUM_APP_CARD_ENV");
    unsigned n = 0, k = 0;
    size_t at = (size_t)snprintf(cpu, sizeof cpu, "MALUM_APP_CPU_ENV=");
    while (environ[n]) n++;
    char **e = calloc(n + CARD_PAIRS + 4, sizeof *e);
    if (!e) return NULL;
    snprintf(back, sizeof back, "MALUM_APP_SOFTWARE=%s", self);
    e[k++] = back;
    e[k++] = cpu;
    e[k++] = "RWA_RADEONSI=/dev/null";
    snprintf(pairs, sizeof pairs, "%s", set ? set : "");
    for (char *p = strtok(pairs, ","); p && k < CARD_PAIRS + 3; p = strtok(NULL, ",")) e[k++] = p;
    const unsigned set_here = k;
    for (unsigned i = 0; i < n; i++) {
        const char *eq = strchr(environ[i], '=');
        size_t len = eq ? (size_t)(eq - environ[i]) + 1 : 0;
        int replaced = !strncmp(environ[i], "RWA_SOFTWARE=", 13);
        for (unsigned j = 0; j < set_here; j++) replaced |= len && !strncmp(environ[i], e[j], len);
        if (!replaced) e[k++] = environ[i];
        else if (at + strlen(environ[i]) + 2 < sizeof cpu) at += (size_t)sprintf(cpu + at, "%s,", environ[i]);
    }
    return e;
}
/* From the card's renderer back to the CPU's and its settings; returns if there is none to go back to */
static void use_software(char **argv) {
    const char *self = getenv("MALUM_APP_SOFTWARE"), *set = getenv("MALUM_APP_CPU_ENV");
    char path[600], pairs[2048];
    if (!self) return;
    snprintf(path, sizeof path, "%s", self);
    snprintf(pairs, sizeof pairs, "%s", set ? set : "");
    unsetenv("MALUM_APP_SOFTWARE");
    unsetenv("RWA_RADEONSI");
    for (char *p = strtok(pairs, ","); p; p = strtok(NULL, ",")) {
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(p, eq + 1, 1);
    }
    printf("this app is drawn by the CPU\n");
    fflush(stdout);
    argv[0] = path;
    execv(path, argv);
}
/* As nobody, unless the daemon belongs to a user: then that user's */
static void run_renderer(const char *card, const char *self, char *const args[], char **env, int keep) {
    if (!geteuid() && (setgid((gid_t)-2) || setuid((uid_t)-2))) _exit(1);
    if (keep >= 0) fcntl(keep, F_SETFD, 0); /* for this renderer only; if it fails, the renderer runs without */
    if (env) execve(card, args, env);
    execv(self, args); /* also when the card's build is missing */
    _exit(1);
}
/*
 * Opening the card takes half a second, and an app's window stays empty for as long. So the daemon keeps WAITING renderers
 * that have opened it already and wait on a pipe for their app's surface. MALUM_APP_SPARES=N keeps another number, 0 none.
 * Without it and MALUM_APP_CARD there are none: the CPU's renderer starts fast, and its machine may have little memory.
 * A daemon that is the card's build itself, as on the Pi 5, has only MALUM_APP_SPARES.
 */
#define WAITING 2
#define WAITING_MAX 8
static int waiting[WAITING_MAX], waiting_count = -1; /* the pipes' ends to write to, or -1 */
static pid_t waiting_pid[WAITING_MAX];
static void start_spares(const char *self) {
    const char *card = getenv("MALUM_APP_CARD"), *want = getenv("MALUM_APP_SPARES");
    if (waiting_count < 0) {
        waiting_count = want ? atoi(want) : card && *card ? WAITING : 0;
        waiting_count = waiting_count < 0 ? 0 : waiting_count > WAITING_MAX ? WAITING_MAX : waiting_count;
        for (int i = 0; i < WAITING_MAX; i++) waiting[i] = -1;
        if (waiting_count) signal(SIGPIPE, SIG_IGN); /* a spare that died */
    }
    for (int i = 0; i < waiting_count; i++) {
        int fd[2];
        char from[16];
        if (waiting[i] >= 0 || pipe(fd)) continue;
        fcntl(fd[0], F_SETFD, FD_CLOEXEC);
        fcntl(fd[1], F_SETFD, FD_CLOEXEC);
        snprintf(from, sizeof from, "%d", fd[0]);
        char *const args[] = {(char *)self, "--spare", from, NULL};
        char **env = card && *card ? card_env(self) : NULL;
        pid_t child = env || !card || !*card ? fork() : -1;
        if (!child) run_renderer(card, self, args, env, fd[0]);
        free(env);
        close(fd[0]);
        if (child > 0) waiting[i] = fd[1], waiting_pid[i] = child;
        else close(fd[1]);
    }
}
/* the waiting renderer that took the app, or 0. The oldest comes first: it is the one most likely to be ready */
static pid_t use_spare(uint32_t id) {
    for (int i = 0; i < waiting_count; i++) {
        const int fd = waiting[0];
        const pid_t pid = waiting_pid[0];
        memmove(waiting, waiting + 1, sizeof waiting - sizeof *waiting);
        memmove(waiting_pid, waiting_pid + 1, sizeof waiting_pid - sizeof *waiting_pid);
        waiting[WAITING_MAX - 1] = -1;
        if (fd < 0) continue;
        const int took = write(fd, &id, sizeof id) == (ssize_t)sizeof id;
        close(fd);
        if (took) return pid;
    }
    return 0;
}
/* In a spare: the surface of its app. Ends the spare when the daemon is gone */
static uint32_t spare_wait(int fd) {
    uint32_t id;
    ssize_t n;
    while ((n = read(fd, &id, sizeof id)) < 0 && errno == EINTR) {}
    if (n != (ssize_t)sizeof id) _exit(0);
    close(fd);
    return id;
}
/* A spare that couldn't open the card (at boot it may not have started yet) tries again for its app, as a new renderer */
static void spare_again(char *self, uint32_t id) {
    char surface[16];
    const char *card = getenv("MALUM_APP_CARD");
    snprintf(surface, sizeof surface, "%u", id);
    char *const args[] = {self, "--serve", surface, NULL};
    if (getenv("RWA_RADEONSI") && card) execv(card, args);
    execv(self, args);
    _exit(1);
}
/* Everything is ready before fork(): the daemon has threads, and macOS doesn't give a child the app's surface, so the
 * child makes only system calls and touches neither. The renderer's process, which keeps its ID through every execv(), or -1 */
static pid_t start_renderer(const char *self, uint32_t id, int pid) {
    char surface[16], file[16];
    int fd = rec_open(pid);
    pid_t child = fd < 0 ? use_spare(id) : 0;
    if (child) return child;
    snprintf(surface, sizeof surface, "%u", id);
    snprintf(file, sizeof file, "%d", fd);
    char *const args[] = {(char *)self, "--serve", surface, fd < 0 ? NULL : file, NULL};
    const char *card = getenv("MALUM_APP_CARD");
    char **env = card && *card ? card_env(self) : NULL;
    if (!(child = fork())) run_renderer(card, self, args, env, fd);
    free(env);
    if (fd >= 0) close(fd);
    return child;
}
/*
 * A renderer that ended before it was ready: the app has nothing in it yet, so it can have another. The daemon takes its
 * claim back, and the app, which asks once a second while it has none, gets a new one. Only a process that wait() has
 * returned counts as ended, so an app never has two.
 */
static struct started { pid_t child; uint32_t surface; int app; } *started; /* the renderers that run */
static unsigned n_started, started_room;
static int ended_pipe[2] = {-1, -1};
static void child_ended(int sig) {
    const int e = errno;
    (void)sig, (void)!write(ended_pipe[1], "", 1); /* a full pipe wakes the daemon as well */
    errno = e;
}
static int watch_renderers(void) {
    struct sigaction a = {.sa_handler = child_ended, .sa_flags = SA_RESTART | SA_NOCLDSTOP};
    if (pipe(ended_pipe)) return -1;
    for (int i = 0; i < 2; i++) fcntl(ended_pipe[i], F_SETFD, FD_CLOEXEC), fcntl(ended_pipe[i], F_SETFL, O_NONBLOCK);
    return sigaction(SIGCHLD, &a, NULL);
}
/* without room it isn't watched: its app then waits in vain if it fails, as for a renderer that hangs */
static void started_add(pid_t child, uint32_t surface, int app) {
    if (n_started == started_room) {
        struct started *s = realloc(started, (started_room + 64) * sizeof *s);
        if (!s) return;
        started = s, started_room += 64;
    }
    started[n_started++] = (struct started){child, surface, app};
}
/* The next renderer of an app that has ended: 1, or 0 when there is no more. Also takes away spares that ended */
static int started_ended(struct started *s, int *status) {
    pid_t child;
    while ((child = waitpid(-1, status, WNOHANG)) > 0)
        for (unsigned i = 0; i < n_started; i++)
            if (started[i].child == child) {
                *s = started[i];
                started[i] = started[--n_started];
                return 1;
            }
    return 0;
}
/* 1 if the app may ask again: it is still that app's surface, and no renderer was ready on it */
static int claim_back(struct ma_ctl *c, int app) {
    uint32_t claimed = 1;
    return c->magic == MA_MAGIC && c->version == MA_VERSION && (int)c->pid == app &&
           __atomic_compare_exchange_n(&c->claimed, &claimed, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
/* until an app says hello on that descriptor, 1, or a renderer has ended, 0; -1 if it can't wait */
static int wait_for_apps(int hello) {
    struct pollfd p[2] = {{.fd = hello, .events = POLLIN}, {.fd = ended_pipe[0], .events = POLLIN}};
    char some[64];
    if (poll(p, 2, -1) < 0) return errno == EINTR ? 0 : -1;
    if (p[1].revents) while (read(ended_pipe[0], some, sizeof some) > 0) {}
    return p[0].revents != 0;
}
