// SPDX-License-Identifier: MIT
// The plug-in against a stand-in for `windfall-amdgpu audio`, as in test_restart.sh: does it find a program that launchd
// offers only after the plug-in was loaded, as at a Mac's start, and again after that program was taken out?
// Usage: test_restart serve | test_restart PLIST
#include "plugin.c"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static OSStatus properties_changed(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n, const AudioObjectPropertyAddress *a) {
    return (void)h, (void)o, (void)n, (void)a, kAudioHardwareNoError;
}
static const AudioServerPlugInHostInterface host = {.PropertiesChanged = properties_changed};

static int serve(void) {
    void *memory = mmap(NULL, sizeof(struct wf_sound), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    xpc_connection_t listener =
        xpc_connection_create_mach_service(WF_SOUND_SERVICE, dispatch_get_main_queue(), XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
      if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
      xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
        if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
        xpc_object_t reply = xpc_dictionary_create_reply(message), shared = xpc_shmem_create(memory, sizeof(struct wf_sound));
        xpc_dictionary_set_value(reply, "memory", shared);
        xpc_dictionary_set_string(reply, "name", "Test monitor");
        xpc_connection_send_message(peer, reply);
      });
      xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}

static void launchctl(const char *what, const char *plist) {
    char line[1024];
    snprintf(line, sizeof line, "launchctl %s user/%u '%s'", what, getuid(), plist);
    if (system(line)) printf("FAIL: %s\n", line), exit(1);
}
static void expect(bool want, int seconds, const char *what) {
    for (int i = 0; i < seconds * 10 && there() != want; ++i) usleep(100000);
    printf("%s: %s\n", there() == want ? "PASS" : "FAIL", what);
    if (there() != want) exit(1);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "serve")) return serve();
    const AudioServerPlugInHostInterface *ours = &host;
    initialize(NULL, &ours);
    sleep(3); // some tries without a program
    expect(false, 0, "no output without the program");
    launchctl("bootstrap", argv[1]);
    expect(true, 10, "an output once launchd has the program");
    launchctl("bootout", argv[1]);
    expect(false, 10, "none after the program was taken out");
    sleep(3);
    launchctl("bootstrap", argv[1]);
    expect(true, 10, "and again when it is back");
    launchctl("bootout", argv[1]);
    return 0;
}
