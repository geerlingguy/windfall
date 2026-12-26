// SPDX-License-Identifier: MIT
// The IOKit calls device.m makes, declared by hand: the Astra builds with no Apple SDK.
#pragma once
#include <mach/mach.h>
#include <stdint.h>
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef io_object_t io_registry_entry_t;
typedef kern_return_t IOReturn;
typedef uint32_t IOOptionBits;
#define kIOReturnSuccess 0
#define kIOMainPortDefault ((mach_port_t)0)
typedef struct __CFDictionary *CFMutableDictionaryRef;
CFMutableDictionaryRef IOServiceMatching(const char *name);
CFMutableDictionaryRef IOServiceNameMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFMutableDictionaryRef matching);
#define kIOMapAnywhere 0x00000001u
kern_return_t IOServiceOpen(io_service_t service, task_port_t owner, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRetain(io_object_t object);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
                                        uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt);
kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
                                   mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);
kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
                                     mach_vm_address_t atAddress);
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry, uint64_t *entryID);
const void *IORegistryEntryCreateCFProperty(io_registry_entry_t entry, const void *key, const void *allocator,
                                            IOOptionBits options);
