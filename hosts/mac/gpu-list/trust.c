/* SPDX-License-Identifier: MIT */
/* Asks the check that Metal uses (libsystem_sandbox) whether it takes a GPU plug-in: trust NAME... */
#include <errno.h>
#include <stdio.h>
#include <string.h>
int gpu_bundle_find_trusted(const char *name, char *path, size_t size);
int gpu_bundle_is_path_trusted(const char *path);
int rootless_check_trusted_class(const char *path, const char *cls);
int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        char path[1024] = "", direct[1024];
        errno = 0;
        const int r = gpu_bundle_find_trusted(argv[i], path, sizeof path);
        printf("%s: find %d (%s) %s\n", argv[i], r, r < 0 ? strerror(errno) : "-", path);
        snprintf(direct, sizeof direct, "/Library/GPUBundles/%s.bundle", argv[i]);
        printf("  /Library: trusted %d, class %d\n", gpu_bundle_is_path_trusted(direct),
               rootless_check_trusted_class(direct, "KernelExtensionManagement"));
    }
}
