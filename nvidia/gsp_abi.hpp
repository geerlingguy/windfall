// SPDX-License-Identifier: MIT
// What the GSP firmware 570.144 reads and writes in memory. Layouts from nouveau's excerpt of Nvidia's headers (MIT,
// Copyright (c) NVIDIA CORPORATION): nvkm/subdev/gsp/rm/r535/nvrm/gsp.h and rm/r570/nvrm/gsp.h. They change with the version.
#pragma once
#include <cstddef>
#include <cstdint>

namespace windfall::nvidia::abi {

struct BinHeader { uint32_t magic, version, size, headerOffset, dataOffset, dataSize; };
struct HsHeader {
    uint32_t sigOffset, sigSize, patchLoc, patchSig, metaOffset, metaSize, numSig, loadOffset, loadSize;
};
struct HsLoadHeader { uint32_t codeOffset, codeSize, dataOffset, dataSize, apps, appOffset, appSize, appDataOffset, appDataSize; };
struct BootloaderDesc {
    uint32_t version, bootloaderOffset, bootloaderSize, paramOffset, paramSize, elfOffset, elfSize, appVersion;
    uint32_t manifestOffset, manifestSize, dataOffset, dataSize, codeOffset, codeSize;
};

struct FwsecDesc { // FALCON_UCODE_DESC_V3, in the VBIOS
    uint32_t header, storedSize, pkcDataOffset, interfaceOffset;
    uint32_t imemPhysBase, imemLoadSize, imemVirtBase, dmemPhysBase, dmemLoadSize;
    uint16_t engineIdMask;
    uint8_t ucodeId, signatureCount;
    uint16_t signatureVersions, reserved;
};
static_assert(sizeof(FwsecDesc) == 0x2c);
struct DmemMapper {
    uint32_t signature;
    uint16_t version, size;
    uint32_t commandOffset, commandSize, outOffset, outSize, imageOffset, imageSize, printfHeader, buildTime, ucodeSignature;
    uint32_t initCommand, features, commandMask0, commandMask1, targets;
};
static_assert(offsetof(DmemMapper, initCommand) == 0x2c);
struct FrtsCommand {
    struct { uint32_t version, header; uint64_t address; uint32_t size, flags; } readVbios;
    struct { uint32_t version, header, address, size, type; } region;
};
static_assert(offsetof(FrtsCommand, region) == 0x18);

struct WprMeta {
    uint64_t magic, revision;
    uint64_t radix3, elfSize, bootloader, bootloaderSize, bootloaderCode, bootloaderData, bootloaderManifest;
    uint64_t signature, signatureSize;
    uint64_t reservedStart, plainHeap, plainHeapSize, wprStart, heap, heapSize, elf, bootBin, frts, frtsSize, wprEnd;
    uint64_t fbSize, vgaWorkspace, vgaWorkspaceSize, bootCount;
    uint64_t partitionRpc[4];
    uint8_t partitions, flags, padding[2];
    uint32_t pmuReserved;
    uint64_t verified;
};
static_assert(sizeof(WprMeta) == 0x100 && offsetof(WprMeta, signature) == 0x48 && offsetof(WprMeta, frts) == 0x98 &&
              offsetof(WprMeta, partitionRpc) == 0xd0 && offsetof(WprMeta, verified) == 0xf8);
constexpr uint64_t kWprMagic = 0xdc3aae21371a60b3;

struct LibosRegion { uint64_t id, address, size; uint8_t kind, location, padding[6]; };
static_assert(sizeof(LibosRegion) == 32);

struct QueueHeader { uint32_t version, size, messageSize, messageCount, writePointer, flags, readerOffset, entryOffset; };
static_assert(sizeof(QueueHeader) == 0x20);

struct RmArguments {
    uint64_t queues;
    uint32_t pageCount, padding0;
    uint64_t commandOffset, statusOffset;
    uint32_t oldLevel, resumeFlags;
    uint8_t powerTransition, padding1[3];
    uint32_t gpuInstance;
    uint8_t dmemStack, padding2[7];
    uint64_t profiler[2];
};
static_assert(sizeof(RmArguments) == 0x48 && offsetof(RmArguments, gpuInstance) == 0x2c && offsetof(RmArguments, dmemStack) == 0x30);

struct Element { uint8_t authTag[16], aad[16]; uint32_t checksum, sequence, count, padding; };
struct RpcHeader { uint32_t version, signature, length, function, result, resultPrivate, sequence, spare; };
static_assert(sizeof(Element) == 0x30 && sizeof(RpcHeader) == 0x20);
constexpr uint32_t kRpcVersion = 0x03000000, kRpcSignature = 0x43505256; // "VRPC"

struct SystemInfo {
    uint64_t registers, vram, instance, io, busDevFn, simulation, notify, atomicsMask, consoleSize, maxUserAddress;
    uint32_t configMirror, configMirrorSize, pciId, pciSubsystem, pciRevision, atomicsCaps;
    uint8_t rest[0x3a0 - 0x68]; // host bridge, ACPI, virtual functions: none of it here
};
static_assert(sizeof(SystemInfo) == 0x3a0 && offsetof(SystemInfo, maxUserAddress) == 0x48 && offsetof(SystemInfo, pciId) == 0x58);

struct RegistryEntry { uint32_t name; uint8_t type, padding[3]; uint32_t data, length; };
static_assert(sizeof(RegistryEntry) == 16);

struct UnloadingDriver { uint8_t powerTransition, gc6, padding[2]; uint32_t level; };

// GspStaticConfigInfo, only what is read
namespace static_info {
constexpr size_t kSize = 0x678, kRegions = 0x158, kRegionList = 0x160, kRegionSize = 0x30, kMaxRegions = 16;
constexpr size_t kVram = 0x4c8, kBusWidth = 0x4d8, kL2 = 0x4e8, kName = 0x4ec, kShortName = 0x52c, kNameSize = 64;
constexpr size_t kClient = 0x640, kDevice = 0x644, kSubdevice = 0x648;
} // namespace static_info

enum Function : uint32_t {
    kUnloading = 47, kGetStaticInfo = 65, kSetSystemInfo = 72, kSetRegistry = 73,
    kInitDone = 0x1001, kSequencer = 0x1002, kRcTriggered = 0x1004, kMmuFault = 0x1005, kErrorLog = 0x1006,
};

} // namespace windfall::nvidia::abi
