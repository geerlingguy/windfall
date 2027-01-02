// SPDX-License-Identifier: MIT
// The card's HDMI or DisplayPort sound as a Core Audio output: an AudioServerPlugIn (CoreAudio/AudioServerPlugIn.h),
// which coreaudiod loads from /Library/Audio/Plug-Ins/HAL. It only writes samples to memory that it shares with
// `windfall-amdgpu audio` (amdgpu/sound_shared.h), which has the hardware. The device is there while a monitor with
// sound is. 48 kHz, stereo, floating point; no controls, like any HDMI output.
#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <xpc/xpc.h>

#include "sound_shared.h"

enum { kPlugIn = kAudioObjectPlugInObject, kDevice = 2, kStream = 3 };
#define kUid "org.windfall.sound"
#ifndef WF_SOUND_RETRY // sound/test_restart.c has its own
#define WF_SOUND_RETRY 3 /* seconds */
#define WF_SOUND_DOMAIN XPC_CONNECTION_MACH_SERVICE_PRIVILEGED
#endif

static AudioServerPlugInHostRef g_host;
static dispatch_queue_t g_queue; // the connection, and changes of what follows
static xpc_connection_t g_program;
static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static struct wf_sound *_Atomic g_sound;
static bool g_there, g_dp;
static char g_name[32];
static atomic_uint g_running; // clients between StartIO and StopIO
static uint32_t g_starting;   // the same, on g_queue

static void changed(AudioObjectID object, UInt32 count, const AudioObjectPropertySelector *what) {
    AudioObjectPropertyAddress a[4];
    for (UInt32 i = 0; i < count; ++i)
        a[i] = (AudioObjectPropertyAddress){what[i], kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    g_host->PropertiesChanged(g_host, object, count, a);
}

// On g_queue: what the program says of the monitor. Without a name there is none.
static void monitor(xpc_object_t message) {
    const char *name = message ? xpc_dictionary_get_string(message, "name") : NULL;
    os_unfair_lock_lock(&g_lock);
    const bool differs = g_there != (name && atomic_load(&g_sound));
    g_there = name && atomic_load(&g_sound);
    if (name) {
        strlcpy(g_name, name, sizeof g_name);
        g_dp = xpc_dictionary_get_bool(message, "dp");
    }
    os_unfair_lock_unlock(&g_lock);
    if (!differs) return;
    os_log(OS_LOG_DEFAULT, "Windfall sound: %{public}s", name ? name : "no monitor");
    g_starting = 0;
    atomic_store(&g_running, 0);
    // Not from this queue: Core Audio may be waiting for it in start_io
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      changed(kPlugIn, 2, (const AudioObjectPropertySelector[]){kAudioPlugInPropertyDeviceList, kAudioObjectPropertyOwnedObjects});
    });
}

static void hello(void);
static void connect_program(void);
static bool g_waiting, g_over; // on g_queue: a try is on its way; the connection can't be used again
// At the Mac's start, launchd may offer the program only after coreaudiod has loaded this plug-in. XPC then gives the
// connection up for good (XPC_ERROR_CONNECTION_INVALID), so the next try needs a new one.
static void later(void) {
    if (g_waiting) return; // the connection's own event and a reply can both report the same end
    g_waiting = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, WF_SOUND_RETRY * (int64_t)NSEC_PER_SEC), g_queue, ^{
      g_waiting = false;
      if (!g_over) return hello();
      xpc_connection_cancel(g_program);
      xpc_release(g_program);
      connect_program();
    });
}
static void hello(void) {
    xpc_object_t ask = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(ask, "do", "hello");
    const xpc_connection_t asked = g_program;
    xpc_connection_send_message_with_reply(asked, ask, g_queue, ^(xpc_object_t reply) {
      if (asked != g_program) return; // from before the last connect_program()
      if (reply == XPC_ERROR_CONNECTION_INVALID) g_over = true;
      if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) return later(); // not running yet
      xpc_object_t memory = xpc_dictionary_get_value(reply, "memory");
      void *at = NULL;
      if (!memory || xpc_get_type(memory) != XPC_TYPE_SHMEM || xpc_shmem_map(memory, &at) < sizeof(struct wf_sound)) return later();
      // An old mapping stays: an IO thread may still be writing to it. The program starts again only rarely.
      atomic_store(&g_sound, at);
      monitor(reply);
    });
    xpc_release(ask);
}
static void connect_program(void) {
    const xpc_connection_t c = xpc_connection_create_mach_service(WF_SOUND_SERVICE, g_queue, WF_SOUND_DOMAIN);
    g_program = c, g_over = false;
    xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
      if (c != g_program) return; // the end of one that later() replaced
      if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) return monitor(event);
      monitor(NULL); // it went away, and hello() starts it again
      if (event == XPC_ERROR_CONNECTION_INVALID) g_over = true;
      later();
    });
    xpc_connection_resume(c);
    hello();
}
static bool ask(const char *what) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(message, "do", what);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(g_program, message);
    const bool ok = xpc_get_type(reply) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_bool(reply, "ok");
    xpc_release(message);
    xpc_release(reply);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------------
// The object model. Every property is constant but the device list, the name and whether it runs.
// ---------------------------------------------------------------------------------------------------------------------
static bool there(void) {
    os_unfair_lock_lock(&g_lock);
    const bool is = g_there;
    os_unfair_lock_unlock(&g_lock);
    return is;
}
static AudioStreamBasicDescription format(void) {
    return (AudioStreamBasicDescription){WF_SOUND_RATE, kAudioFormatLinearPCM,
                                         kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
                                         8, 1, 8, 2, 32, 0};
}

// The value of a property: its bytes in `out` (room for `room`), or their number alone without `out`. -1: no such one.
static int64_t value(AudioObjectID object, const AudioObjectPropertyAddress *a, UInt32 room, void *out) {
    union {
        UInt32 u;
        UInt32 many[4];
        Float64 f;
        CFStringRef s;
        AudioValueRange range;
        AudioStreamBasicDescription format;
        AudioStreamRangedDescription ranged;
        struct { AudioChannelLayout layout; AudioChannelDescription second; } speakers;
    } v;
    memset(&v, 0, sizeof v);
    size_t size = sizeof(UInt32);
    bool list = false, text = false; // lists may be cut to the room there is
    const bool output = a->mScope == kAudioObjectPropertyScopeOutput || a->mScope == kAudioObjectPropertyScopeGlobal;
    if (object != kPlugIn && (object < kDevice || object > kStream || !there())) return -1;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: v.u = kAudioObjectClassID; goto done;
    case kAudioObjectPropertyClass:
        v.u = object == kPlugIn ? kAudioPlugInClassID : object == kDevice ? kAudioDeviceClassID : kAudioStreamClassID;
        goto done;
    case kAudioObjectPropertyOwner: v.u = object == kPlugIn ? kAudioObjectUnknown : object == kDevice ? kPlugIn : kDevice; goto done;
    default: break;
    }
    if (object == kPlugIn) switch (a->mSelector) {
        case kAudioObjectPropertyManufacturer: text = true, v.s = CFSTR("Windfall"); break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: list = true, v.u = kDevice, size = there() ? 4 : 0; break;
        case kAudioPlugInPropertyResourceBundle: text = true, v.s = CFSTR(""); break;
        case kAudioPlugInPropertyTranslateUIDToDevice: break; // needs the qualifier: get_data
        default: return -1;
        }
    else if (object == kDevice) switch (a->mSelector) {
        case kAudioObjectPropertyName:
            text = true;
            if (out) {
                os_unfair_lock_lock(&g_lock);
                v.s = CFStringCreateWithCString(NULL, g_name, kCFStringEncodingUTF8);
                os_unfair_lock_unlock(&g_lock);
            }
            break;
        case kAudioObjectPropertyManufacturer: text = true, v.s = CFSTR("Windfall"); break;
        case kAudioDevicePropertyDeviceUID: text = true, v.s = CFSTR(kUid); break;
        case kAudioDevicePropertyModelUID: text = true, v.s = CFSTR(kUid ".model"); break;
        case kAudioDevicePropertyTransportType: v.u = g_dp ? kAudioDeviceTransportTypeDisplayPort : kAudioDeviceTransportTypeHDMI; break;
        case kAudioDevicePropertyRelatedDevices: list = true, v.u = kDevice; break;
        case kAudioDevicePropertyClockDomain: v.u = 0; break;
        case kAudioDevicePropertyDeviceIsAlive: v.u = 1; break;
        case kAudioDevicePropertyDeviceIsRunning: v.u = atomic_load(&g_running) > 0; break;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: v.u = output; break;
        case kAudioDevicePropertyLatency: v.u = 0; break;
        case kAudioDevicePropertySafetyOffset: v.u = output ? WF_SOUND_SAFETY : 0; break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: list = true, v.u = kStream, size = output ? 4 : 0; break;
        case kAudioObjectPropertyControlList: list = true, size = 0; break;
        case kAudioDevicePropertyNominalSampleRate: v.f = WF_SOUND_RATE, size = sizeof v.f; break;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            list = true, v.range = (AudioValueRange){WF_SOUND_RATE, WF_SOUND_RATE}, size = sizeof v.range;
            break;
        case kAudioDevicePropertyIsHidden: v.u = 0; break;
        case kAudioDevicePropertyZeroTimeStampPeriod: v.u = WF_SOUND_FRAMES; break;
        case kAudioDevicePropertyPreferredChannelsForStereo: v.many[0] = 1, v.many[1] = 2, size = 8; break;
        case kAudioDevicePropertyPreferredChannelLayout:
            v.speakers.layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            v.speakers.layout.mNumberChannelDescriptions = 2;
            v.speakers.layout.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            v.speakers.layout.mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            size = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
            break;
        default: return -1;
        }
    else switch (a->mSelector) {
        case kAudioObjectPropertyOwnedObjects: list = true, size = 0; break;
        case kAudioStreamPropertyIsActive: v.u = 1; break;
        case kAudioStreamPropertyDirection: v.u = 0; break; // output
        case kAudioStreamPropertyTerminalType: v.u = g_dp ? kAudioStreamTerminalTypeDisplayPort : kAudioStreamTerminalTypeHDMI; break;
        case kAudioStreamPropertyStartingChannel: v.u = 1; break;
        case kAudioStreamPropertyLatency: v.u = 0; break;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: v.format = format(), size = sizeof v.format; break;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            list = true, v.ranged = (AudioStreamRangedDescription){format(), {WF_SOUND_RATE, WF_SOUND_RATE}}, size = sizeof v.ranged;
            break;
        default: return -1;
        }
done:
    if (text) size = sizeof v.s;
    if (!out) return (int64_t)size;
    if (room < size) {
        if (!list) return -2;
        size = 0;
    }
    // The caller releases a text; the name was made for this call
    if (text && v.s && !(object == kDevice && a->mSelector == kAudioObjectPropertyName)) CFRetain(v.s);
    memcpy(out, &v, size);
    return (int64_t)size;
}

static Boolean has_property(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t p, const AudioObjectPropertyAddress *a) {
    (void)d, (void)p;
    return a && value(object, a, 0, NULL) >= 0;
}
static OSStatus settable(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t p, const AudioObjectPropertyAddress *a, Boolean *out) {
    if (!out || !has_property(d, object, p, a)) return kAudioHardwareUnknownPropertyError;
    // Setting the one rate and format there is has to succeed
    *out = (object == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
           (object == kStream && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat ||
                                  a->mSelector == kAudioStreamPropertyIsActive));
    return kAudioHardwareNoError;
}
static OSStatus data_size(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t p, const AudioObjectPropertyAddress *a, UInt32 qs,
                          const void *q, UInt32 *out) {
    (void)d, (void)p, (void)qs, (void)q;
    const int64_t n = a && out ? value(object, a, 0, NULL) : -1;
    if (n < 0) return kAudioHardwareUnknownPropertyError;
    *out = (UInt32)n;
    return kAudioHardwareNoError;
}
static OSStatus get_data(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t p, const AudioObjectPropertyAddress *a, UInt32 qs,
                         const void *q, UInt32 room, UInt32 *size, void *out) {
    (void)d, (void)p;
    if (!a || !size || !out) return kAudioHardwareIllegalOperationError;
    if (object == kPlugIn && a->mSelector == kAudioPlugInPropertyTranslateUIDToDevice) {
        if (qs != sizeof(CFStringRef) || !q || room < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        const bool ours = CFEqual(*(const CFStringRef *)q, CFSTR(kUid)) && there();
        *(AudioObjectID *)out = ours ? kDevice : kAudioObjectUnknown;
        *size = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    }
    const int64_t n = value(object, a, room, out);
    if (n < 0) return n == -2 ? kAudioHardwareBadPropertySizeError : kAudioHardwareUnknownPropertyError;
    *size = (UInt32)n;
    return kAudioHardwareNoError;
}
static OSStatus set_data(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t p, const AudioObjectPropertyAddress *a, UInt32 qs,
                         const void *q, UInt32 size, const void *in) {
    (void)qs, (void)q;
    Boolean can = false;
    if (settable(d, object, p, a, &can) || !can || !in) return kAudioHardwareUnknownPropertyError;
    if (a->mSelector == kAudioDevicePropertyNominalSampleRate)
        return size == sizeof(Float64) && *(const Float64 *)in == WF_SOUND_RATE ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    if (a->mSelector == kAudioStreamPropertyIsActive) return kAudioHardwareNoError;
    const AudioStreamBasicDescription *f = in, mine = format();
    return size == sizeof *f && f->mSampleRate == mine.mSampleRate && f->mFormatID == mine.mFormatID && f->mChannelsPerFrame == 2 &&
                   f->mBitsPerChannel == 32
               ? kAudioHardwareNoError
               : kAudioDeviceUnsupportedFormatError;
}

// ---------------------------------------------------------------------------------------------------------------------
// Playing
// ---------------------------------------------------------------------------------------------------------------------
static OSStatus start_io(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)d, (void)client;
    if (device != kDevice || !there()) return kAudioHardwareBadObjectError;
    __block bool ok = true;
    dispatch_sync(g_queue, ^{
      if (!g_starting) ok = ask("start");
      if (ok) atomic_store(&g_running, ++g_starting);
    });
    return ok ? kAudioHardwareNoError : kAudioHardwareNotRunningError;
}
static OSStatus stop_io(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)d, (void)client;
    if (device != kDevice) return kAudioHardwareBadObjectError;
    dispatch_sync(g_queue, ^{
      if (!g_starting) return; // the monitor went meanwhile
      if (!--g_starting) ask("stop");
      atomic_store(&g_running, g_starting);
    });
    return kAudioHardwareNoError;
}
static OSStatus zero_time(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, Float64 *frame, UInt64 *time, UInt64 *seed) {
    (void)d, (void)client;
    const struct wf_sound *s = atomic_load(&g_sound);
    if (device != kDevice || !s) return kAudioHardwareBadObjectError;
    for (;;) {
        const uint32_t n = __atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE);
        *frame = (Float64)__atomic_load_n(&s->zeroFrame, __ATOMIC_RELAXED);
        *time = __atomic_load_n(&s->zeroTime, __ATOMIC_RELAXED);
        *seed = __atomic_load_n(&s->seed, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(n & 1) && __atomic_load_n(&s->sequence, __ATOMIC_RELAXED) == n) return kAudioHardwareNoError;
    }
}
static OSStatus will_do(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 operation, Boolean *will, Boolean *in_place) {
    (void)d, (void)client;
    if (device != kDevice) return kAudioHardwareBadObjectError;
    if (will) *will = operation == kAudioServerPlugInIOOperationWriteMix;
    if (in_place) *in_place = true;
    return kAudioHardwareNoError;
}
static OSStatus io_nothing(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 operation, UInt32 frames,
                           const AudioServerPlugInIOCycleInfo *cycle) {
    (void)d, (void)device, (void)client, (void)operation, (void)frames, (void)cycle;
    return kAudioHardwareNoError;
}
static OSStatus do_io(AudioServerPlugInDriverRef d, AudioObjectID device, AudioObjectID stream, UInt32 client, UInt32 operation,
                      UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main, void *second) {
    (void)d, (void)client, (void)second;
    struct wf_sound *s = atomic_load(&g_sound);
    if (device != kDevice || stream != kStream) return kAudioHardwareBadObjectError;
    if (operation != kAudioServerPlugInIOOperationWriteMix || !s || !main || frames > WF_SOUND_FRAMES / 2) return kAudioHardwareNoError;
    const uint64_t first = (uint64_t)cycle->mOutputTime.mSampleTime, late = __atomic_load_n(&s->consumed, __ATOMIC_ACQUIRE);
    const float *in = main;
    for (UInt32 i = 0; i < frames; ++i) {
        if (first + i < late) continue; // too late: it would play a third of a second from now
        const uint32_t at = (uint32_t)((first + i) % WF_SOUND_FRAMES) * 2;
        s->ring[at] = in[2 * i], s->ring[at + 1] = in[2 * i + 1];
    }
    return kAudioHardwareNoError;
}

// ---------------------------------------------------------------------------------------------------------------------
// The plug-in itself
// ---------------------------------------------------------------------------------------------------------------------
static AudioServerPlugInDriverInterface g_interface;
static AudioServerPlugInDriverInterface *g_driver = &g_interface;

static HRESULT query(void *self, REFIID iid, LPVOID *out) {
    CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(NULL, iid);
    const bool known = CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(asked);
    if (!out || !known) return E_NOINTERFACE;
    *out = self;
    return S_OK;
}
static ULONG reference(void *self) { return (void)self, 1; } // there is one, for good
static OSStatus initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    g_host = host;
    g_queue = dispatch_queue_create("org.windfall.sound", DISPATCH_QUEUE_SERIAL);
    dispatch_async(g_queue, ^{ connect_program(); });
    return kAudioHardwareNoError;
}
static OSStatus create_device(AudioServerPlugInDriverRef d, CFDictionaryRef what, const AudioServerPlugInClientInfo *client, AudioObjectID *out) {
    (void)d, (void)what, (void)client, (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus destroy_device(AudioServerPlugInDriverRef d, AudioObjectID device) { return (void)d, (void)device, kAudioHardwareUnsupportedOperationError; }
static OSStatus client_info(AudioServerPlugInDriverRef d, AudioObjectID device, const AudioServerPlugInClientInfo *client) {
    (void)d, (void)client;
    return device == kDevice ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus configuration(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action, void *info) {
    (void)d, (void)action, (void)info;
    return device == kDevice ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

__attribute__((visibility("default"))) void *windfall_sound_create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    g_interface = (AudioServerPlugInDriverInterface){
        NULL, query, reference, reference, initialize, create_device, destroy_device, client_info, client_info, configuration,
        configuration, has_property, settable, data_size, get_data, set_data, start_io, stop_io, zero_time, will_do, io_nothing,
        do_io, io_nothing};
    return &g_driver;
}
