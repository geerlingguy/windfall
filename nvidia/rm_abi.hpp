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
    kAmpereChannel = 0xc56f, kAmpere3d = 0xc797, kAmpereCompute = 0xc7c0,
};
enum Command : uint32_t {
    kSetPageDirectory = 0x801813, kUnsetPageDirectory = 0x801814, kPromoteContext = 0x2080012b,
    kContextBuffers = 0x20800a32, kDeviceTable = 0x20801112, kMethodBufferSize = 0x20802a08,
    kCopyReservedPdes = 0x90f10106, kSchedule = 0xa06f0103, kBind = 0xa06f0104,
};
constexpr uint32_t kGraphicsEngine = 1;

struct RootParams { uint32_t client, process; char name[100]; uint32_t padding; uint64_t pid; };
static_assert(sizeof(RootParams) == 0x78 && offsetof(RootParams, pid) == 0x70);
struct DeviceParams {
    uint32_t device, clientShare, targetClient, targetDevice, flags, padding0;
    uint64_t vaSize, vaStart, vaLimit;
    uint32_t vaMode, padding1;
};
static_assert(sizeof(DeviceParams) == 0x38);
struct SubdeviceParams { uint32_t subdevice; };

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
enum DeviceData { kEngineType = 2, kRunlist = 3 };
struct DeviceTable { uint32_t first, count; uint8_t more, padding[3]; DeviceEntry entry[32]; };
static_assert(sizeof(DeviceTable) == 12 + 32 * 0x64);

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

} // namespace windfall::nvidia::rm
