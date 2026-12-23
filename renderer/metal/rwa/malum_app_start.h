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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
/* Everything is ready before fork(): the daemon has threads, and macOS doesn't give a child the app's surface, so the
 * child makes only system calls and touches neither */
static void start_renderer(const char *self, uint32_t id, int pid) {
    char surface[16], file[16];
    int fd = rec_open(pid);
    snprintf(surface, sizeof surface, "%u", id);
    snprintf(file, sizeof file, "%d", fd);
    char *const args[] = {(char *)self, "--serve", surface, fd < 0 ? NULL : file, NULL};
    const char *card = getenv("MALUM_APP_CARD");
    char **env = card && *card ? card_env(self) : NULL;
    if (!fork()) {
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(1);
        if (fd >= 0) fcntl(fd, F_SETFD, 0); /* for this renderer only; if it fails, the renderer runs without */
        if (env) execve(card, args, env);
        execv(self, args); /* also when the card's build is missing */
        _exit(1);
    }
    free(env);
    if (fd >= 0) close(fd);
}
