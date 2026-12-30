// SPDX-License-Identifier: MIT
/* The IOKit user-client calls windfall-amdgpu makes on the Astra, declared for a build without Apple's SDK. */
#pragma once
#include <mach/mach.h>
#include <stdint.h>

constexpr kern_return_t kIOReturnBusy = kern_return_t(0xe00002d5), kIOReturnNotReady = kern_return_t(0xe00002d8), kIOReturnUnsupported = kern_return_t(0xe00002c7);

extern "C" {
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef struct __CFDictionary *CFMutableDictionaryRef;
CFMutableDictionaryRef IOServiceMatching(const char *name);
CFMutableDictionaryRef IOServiceNameMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching); /* consumes matching */
kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallScalarMethod(io_connect_t connection, uint32_t selector, const uint64_t *input,
                                        uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt);
kern_return_t IOConnectCallMethod(io_connect_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
                                  const void *inputStruct, size_t inputStructCnt, uint64_t *output, uint32_t *outputCnt,
                                  void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
                                   mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
}

#define kIOMainPortDefault MACH_PORT_NULL /* IOKit takes the null port as the main port */
constexpr uint32_t kIOMapAnywhere = 1u;
