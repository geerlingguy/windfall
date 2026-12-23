/*
 * SPDX-License-Identifier: MIT
 * Starts the renderer of one app, with a file to record into if MALUM_APP_RECORD names the app (malum_app_record.h).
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
/* Everything is ready before fork(): the daemon has threads, and macOS doesn't give a child the app's surface, so the
 * child makes only system calls and touches neither */
static void start_renderer(const char *self, uint32_t id, int pid) {
    char surface[16], file[16];
    int fd = rec_open(pid);
    snprintf(surface, sizeof surface, "%u", id);
    snprintf(file, sizeof file, "%d", fd);
    char *const args[] = {(char *)self, "--serve", surface, fd < 0 ? NULL : file, NULL};
    if (!fork()) {
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(1);
        if (fd >= 0) fcntl(fd, F_SETFD, 0); /* for this renderer only; if it fails, the renderer runs without */
        execv(self, args);
        _exit(1);
    }
    if (fd >= 0) close(fd);
}
