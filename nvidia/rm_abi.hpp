// SPDX-License-Identifier: MIT
// What the GSP firmware 570.144 takes and gives when it is asked for channels and address spaces. Layouts from nouveau's
// excerpt of Nvidia's headers (MIT, Copyright (c) NVIDIA CORPORATION): nvkm/subdev/gsp/rm/r535/nvrm and rm/r570/nvrm.
#pragma once
#include <cstddef>
#include <cstdint>

namespace windfall::nvidia::rm {

enum Function : uint32_t { kFree = 10, kControl = 76, kAlloc = 103 };
struct AllocHeader { uint32_t client, parent, object, cls, status, size, flags, reserved; };
struct ControlHeader { uint32_t client, object, command, status, size, flags; };
struct Free { uint32_t client, parent, object, status; };

enum Class : uint32_t {
    kRoot = 0, kDevice = 0x80, kSubdevice = 0x2080, kAddressSpace = 0x90f1,
    kAmpereChannel = 0xc56f, kAmpere3d = 0xc797, kAmpereCompute = 0xc7c0, kAmpereCopy = 0xc7b5, kAmpereDecoder = 0xc7b0, kAmpereEncoder = 0xc7b7, kFermi2d = 0x902d, kKeplerInline = 0xa140,
    kAda3d = 0xc997, kAdaCompute = 0xc9c0, kAdaDecoder = 0xc9b0, kAdaEncoder = 0xc9b7, // the rest is Ampere's
    kBlackwellChannel = 0xca6f, kBlackwell3d = 0xce97, kBlackwellCompute = 0xcec0, kBlackwellCopy = 0xcab5, kBlackwellDecoder = 0xcfb0, kBlackwellEncoder = 0xcfb7, kBlackwellInline = 0xcd40,
};
enum Command : uint32_t {
    kSetPageDirectory = 0x801813, kUnsetPageDirectory = 0x801814, kPromoteContext = 0x2080012b,
    kContextBuffers = 0x20800a32, kDeviceTable = 0x20801112, kMethodBufferSize = 0x20802a08,
    kVideoStates = 0x208001b0, // NV2080_CTRL_CMD_GPU_GET_CONSTRUCTED_FALCON_INFO in 570
    kPerformanceState = 0x20802068, kBoost = 0x20800a9a, kShareReadings = 0x20800afe, kPollReadings = 0x20800aff,
    kCopyReservedPdes = 0x90f10106, kSchedule = 0xa06f0103, kBind = 0xa06f0104, kDoorbell = 0xc36f0108,
};
constexpr uint32_t kGraphicsEngine = 1, kFirstCopyEngine = 9, kLastCopyEngine = 18, kGraphicsCopyEngines = 4; // the last: Blackwell's, at the start
constexpr uint32_t kFirstDecoder = 0x13, kFirstEncoder = 0x1b, kVideoInTable = 10; // the device table counts them from 10 more

struct RootParams { uint32_t client, process; char name[100]; uint32_t padding; uint64_t pid; };
static_assert(sizeof(RootParams) == 0x78 && offsetof(RootParams, pid) == 0x70);
struct DeviceParams {
    uint32_t device, clientShare, targetClient, targetDevice, flags, padding0;
    uint64_t vaSize, vaStart, vaLimit;
    uint32_t vaMode, padding1;
};
static_assert(sizeof(DeviceParams) == 0x38);
struct SubdeviceParams { uint32_t subdevice; };
struct BoostParams { uint8_t level, padding[3]; uint32_t seconds; }; // level 0: none, 2: the highest state; seconds ~0: until the next command
static_assert(sizeof(BoostParams) == 8);

// The page of readings that the firmware keeps up to date in host memory: NV00DE_SHARED_DATA in Nvidia's cl00de.h (MIT), as 570.144
// has it (other versions order it differently). Each part starts with the time of its last change: 0 if there is none, ~0 while it is
// written, and from kReadingCount on a count that is odd while it is written.
struct Readings {
    uint64_t other0[9];
    struct { uint64_t time; uint32_t graphics, memory, video, shaders; } clocks; // MHz, what the firmware has set
    struct { uint64_t time; uint32_t reasons, padding; } throttle;
    struct { uint64_t time; uint32_t graphics, memory, engine[4][2]; } busy;
    uint64_t other1[13];
    struct { uint64_t time; uint32_t mask, padding; } state;
    struct { uint64_t time; uint32_t requested, enforced; } powerLimit; // all power in mW
    struct { uint64_t time; int32_t value, padding; } temperature[2];   // the GPU's and the memory's, in 1/256 degrees Celsius
    uint64_t other2[5];
    struct { uint64_t time; uint32_t card, module, memory, padding; } averagePower, power;
    uint64_t other3[6];
};
static_assert(offsetof(Readings, clocks) == 72 && offsetof(Readings, throttle) == 96 && offsetof(Readings, busy) == 112 && offsetof(Readings, state) == 264 &&
              offsetof(Readings, powerLimit) == 280 && offsetof(Readings, temperature) == 296 && offsetof(Readings, averagePower) == 368 &&
              offsetof(Readings, power) == 392 && sizeof(Readings) == 464);
constexpr uint64_t kReadingCount = 0xffull << 56;
struct ShareReadings { uint64_t address; }; // not 0
struct PollReadings { uint64_t what; uint32_t milliseconds, padding; };
static_assert(sizeof(PollReadings) == 16);
enum ReadingGroup : uint64_t { kReadClocks = 1, kReadPerformance = 2, kReadPower = 8, kReadTemperature = 16 };

struct AddressSpaceParams {
    uint32_t index, flags;
    uint64_t size, start, limit;
    uint32_t bigPage, padding;
    uint64_t base;
};
static_assert(sizeof(AddressSpaceParams) == 0x30);
constexpr uint32_t kExternallyOwned = 1 << 3;
struct PageDirectory { uint64_t address; uint32_t entries, flags, addressSpace, channel, subdevice, pasid; };
static_assert(sizeof(PageDirectory) == 0x20);
struct UnsetPageDirectory { uint32_t addressSpace, subdevice; };
struct ReservedPdes {
    uint32_t subdeviceHandle, subdevice;
    uint64_t pageSize, low, high;
    uint32_t levels, padding;
    struct { uint64_t address, size; uint32_t aperture; uint8_t shift, padding[3]; } level[6];
};
static_assert(sizeof(ReservedPdes) == 0xb8 && offsetof(ReservedPdes, level) == 0x28);
// The firmware keeps its own mappings here, in every address space it makes page tables for.
constexpr uint64_t kReservedStart = 0x100000000, kReservedSize = 0x20000000;

struct MemoryDesc { uint64_t base, size; uint32_t space, cache; };
enum Space : uint32_t { kHostMemory = 1, kVideoMemory = 2 };
struct ChannelParams {
    uint32_t errorObject, bufferObject;
    uint64_t ring;
    uint32_t ringEntries, flags, contextShare, addressSpace, userdObject[8];
    uint64_t userdOffset[8];
    uint32_t engine, id, subdevice, eccObject;
    MemoryDesc instance, userd, ramfc, methodBuffer;
    uint32_t group, internalFlags;
    MemoryDesc errorNotifier, eccNotifier;
    uint32_t process, subprocess, keys[3 + 3 + 8], tpcConfig, padding;
};
static_assert(offsetof(ChannelParams, userdOffset) == 0x40 && offsetof(ChannelParams, instance) == 0x90 &&
              offsetof(ChannelParams, errorNotifier) == 0xf8 && sizeof(ChannelParams) == 0x170);
struct Bind { uint32_t engine; };
struct Schedule { uint8_t enable, skipSubmit; };

struct DeviceEntry { uint32_t data[16], pbdma[2], pbdmaFault[2], pbdmas; char name[16]; };
struct CopyParams { uint32_t version, engine; }; // version 1: engine as in the device table
struct VideoParams { uint32_t size, alone, instance; }; // NV_BSP_ALLOCATION_PARAMETERS and NV_MSENC_ALLOCATION_PARAMETERS
enum DeviceData { kEngineDescription = 0, kEngineType = 2, kRunlist = 3 };
struct DeviceTable { uint32_t first, count; uint8_t more, padding[3]; DeviceEntry entry[32]; };
static_assert(sizeof(DeviceTable) == 12 + 32 * 0x64);

struct VideoStates { uint32_t count; struct { uint32_t engine, attributes, size, spaces, registers; } entry[0x40]; }; // engine: kEngineDescription
static_assert(sizeof(VideoStates) == 4 + 0x40 * 20);

struct ContextBuffers { struct { uint32_t size, alignment; } engine[8][0x1a]; };
struct PromoteContext {
    uint32_t engine, client, channel, channelClient, object, memory;
    uint64_t address, size;
    uint32_t count, padding;
    struct Entry { uint64_t physical, address, size; uint32_t attributes; uint16_t id; uint8_t initialize, notMapped; } entry[16];
};
static_assert(sizeof(PromoteContext::Entry) == 0x20 && offsetof(PromoteContext, entry) == 0x30);

struct ChannelFault { // rpc_rc_triggered_v17_02
    uint32_t engine, channel, function, level, type, scope;
    uint16_t partition, padding;
    uint32_t addressLow, addressHigh, faultType;
};
static_assert(sizeof(ChannelFault) == 0x28);

// --- events: an object that asks for one of the subdevice's, and the message that comes when it happens
constexpr uint32_t kEvent = 0x7e, kEventForHost = 0x04000000, kHotplug = 1, kPortInterrupt = 7;
constexpr uint32_t kSetNotification = 0x20800301, kRepeat = 2;
struct EventParams { uint32_t client, source, cls, index; uint64_t data; };
struct SetNotification { uint32_t event, action; uint8_t state, padding0[3]; uint32_t info; uint16_t info16, padding1; };
static_assert(sizeof(EventParams) == 24 && sizeof(SetNotification) == 20);
struct PostEvent { // rpc_post_event_v17_00
    uint32_t client, event, index, data;
    uint16_t info, padding;
    uint32_t status, size;
    uint8_t list;
    // the event's own data follows at once: kHotplug's are the displays that came and those that went, kPortInterrupt's the display
};
constexpr size_t kPostEventData = offsetof(PostEvent, list) + 1;
static_assert(kPostEventData == 29);

// --- the display. The "common" object answers questions about outputs; the channels below the root take the picture's settings
enum DisplayClass : uint32_t {
    kDisplayCommon = 0x73, kDisplayRoot = 0x70, kDisplayPointer = 0x7a, kDisplayCore = 0x7d, kDisplayWindow = 0x7e, // the lower byte
    kAmpereFamily = 0xc600, kAdaFamily = 0xc700 /* root and core; the others are Ampere's */, kBlackwellFamily = 0xca00 };
enum DisplayCommand : uint32_t {
    kDisplayStaticInfo = 0x20800a01, kDisplayMemory = 0x20800a49, kDisplayPushbuffer = 0x20800a58, // for the firmware's own subdevice
    kHeadCount = 0x730102, kSupported = 0x730107, kConnected = 0x730108, kEdid = 0x730245, kConnectorData = 0x730250, kHdmiEnable = 0x730273,
    kHeadMask = 0x730287, kOutputInfo = 0x73028b, kHdmiSink = 0x730293, kAssignSor = 0x731152, kManualDisplayPort = 0x731365,
    kSendPacket = 0x730288, kHdmiSoundMute = 0x730275, kSoundCaps = 0x731144, kSoundEnable = 0x731150, kPortSoundMute = 0x731359,
    kAuxChannel = 0x731341, kTrainLink = 0x731343, kConfigureStream = 0x731362, kDisplayPortCaps = 0x731369,
};
struct DisplayStaticInfo {
    uint32_t caps, windows;
    uint8_t remapper, padding0[3];
    uint32_t heads, i2cPort, internal, embeddedDisplayPort;
    uint8_t externalMux, internalMux, padding1[2];
    uint32_t channels;
};
static_assert(sizeof(DisplayStaticInfo) == 36);
struct DisplayMemory { uint64_t address, size; uint32_t space, cache; }; // space: Space; cache 2: write-combined
struct DisplayPushbuffer {
    uint32_t space, padding0;
    uint64_t address, limit;
    uint32_t snoop, cls, instance;
    uint8_t valid, padding1[3];
    uint32_t aperture, size, subdevices, padding2; // aperture 1: VRAM; size 0: 4 KiB; subdevices: a mask
};
static_assert(offsetof(DisplayPushbuffer, address) == 8 && offsetof(DisplayPushbuffer, cls) == 0x1c && sizeof(DisplayPushbuffer) == 0x38);
struct DisplayChannelParams {
    uint32_t instance, bufferObject, notifyObject, offset;
    uint64_t control;
    uint32_t flags, size, subdevices, padding;
};
static_assert(sizeof(DisplayChannelParams) == 0x28);
struct PointerChannelParams { uint32_t instance, notifyObject; uint64_t control; };
struct SubdeviceOnly { uint32_t subdevice; };
struct HeadCount { uint32_t subdevice, flags, heads; };
struct HeadMask { uint32_t subdevice, mask; };
struct Supported { uint32_t subdevice, mask, maskDdc; }; // displays are bits
struct Connected { uint32_t subdevice, flags, mask, retryMs; };
struct ConnectorData {
    uint32_t subdevice, display, flags, partners, count;
    struct { uint32_t index, type, location; } entry[4];
    uint32_t platform;
};
static_assert(sizeof(ConnectorData) == 72);
enum ConnectorType : uint32_t { kDisplayPort = 0x46, kMiniDisplayPort = 0x48, kHdmi = 0x61 }; // as in the VBIOS
struct OutputInfo {
    uint32_t subdevice, display, index, type, protocol, ditherType, ditherAlgorithm, location, rootPort, dcbIndex;
    uint64_t vbiosAddress;
    uint8_t litByVbios, dynamic, padding[6];
};
static_assert(sizeof(OutputInfo) == 56);
constexpr uint32_t kSor = 2; // OutputInfo::type
enum Protocol : uint32_t { kTmdsA = 1, kTmdsB = 2, kDualTmds = 5, kDpA = 8, kDpB = 9 };
struct Edid { uint32_t subdevice, display, size, flags; uint8_t bytes[2048]; };
struct AssignSor {
    uint32_t subdevice, display;
    uint8_t exclude, padding0[3];
    uint32_t secondary, sublink;
    uint8_t twoHeads, padding1[3];
    uint32_t list[4];
    struct { uint32_t displays, type; } sor[4];
    uint8_t reserved, padding2[3];
    uint32_t flags;
};
static_assert(offsetof(AssignSor, sor) == 40 && sizeof(AssignSor) == 80);
struct HdmiSink { uint32_t subdevice, display, caps; };
struct HdmiEnable { uint8_t subdevice, padding0[3]; uint32_t display; uint8_t enable, padding1[3]; };
static_assert(sizeof(HdmiEnable) == 12);
// Sound. The monitor's abilities go to the HD Audio codec as an ELD (HD Audio 1.0a, 7.3.3.34.1); entry: the codec's, one a head
struct SoundCaps { uint32_t subdevice, display, size; uint8_t eld[96]; uint32_t maxRate, present, entry; };
static_assert(sizeof(SoundCaps) == 120);
struct SoundEnable { uint32_t subdevice, display; uint8_t enable, padding[3]; }; // DisplayPort's
struct PortSoundMute { uint32_t subdevice, display, mute; };
struct HdmiSoundMute { uint8_t subdevice, padding0[3]; uint32_t display; uint8_t mute, padding1[3]; };
struct Packet { uint32_t subdevice, display, control, size, head; uint8_t selfRefresh, bytes[36], padding[3]; }; // HDMI's, beside the picture
static_assert(sizeof(SoundEnable) == 12 && sizeof(HdmiSoundMute) == 12 && sizeof(Packet) == 60);
// DisplayPort. One request to the monitor; command: the upper four bits of its first byte
struct AuxChannel {
    uint32_t subdevice, display;
    uint8_t addressOnly, padding[3];
    uint32_t command, address;
    uint8_t data[16];
    uint32_t size, reply, retryMs; // size: less one in the question, not in the answer; reply: AuxReply
};
static_assert(sizeof(AuxChannel) == 48);
constexpr uint32_t kAuxTimeout = 3; // the other replies are as the monitor sent them
struct TrainLink { uint32_t subdevice, display, command, data, error, retryMs, eightLanes; };
enum TrainCommand : uint32_t { kSetLanes = 1, kSetRate = 2, kEnhancedFraming = 1 << 7, kTrainRepeater = 1 << 13 };
struct DisplayPortCaps {
    uint32_t subdevice, sor, maxRate, versions, fasterRates, minCompressedClock;
    uint8_t multiStream, compression, moreWatermark, noPc2, singleHeadMst, errorCorrection, repeaters, overridesRate, flushes, spread, padding0[2];
    uint8_t compressionSupported, padding1[3];
    uint32_t compressionLimits[6];
};
static_assert(offsetof(DisplayPortCaps, compressionSupported) == 36 && sizeof(DisplayPortCaps) == 64);
struct ConfigureStream {
    uint32_t subdevice, head, sor, linkB;
    uint8_t override_, multiStream, padding0[2];
    uint32_t singleHeadMst, horizontalBlank, verticalBlank, colorFormat; // blanks: in symbols of the link
    uint8_t twoHeads, padding1[3];
    struct { uint32_t slotStart, slotEnd, bandwidth, timeslice, sendAct, pipeline, audioRight; } mst;
    uint8_t enhancedFraming, padding2[3];
    uint32_t unit, watermark, audioRight;
};
static_assert(offsetof(ConfigureStream, mst) == 40 && offsetof(ConfigureStream, unit) == 72 && sizeof(ConfigureStream) == 84);

} // namespace windfall::nvidia::rm
