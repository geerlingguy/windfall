// SPDX-License-Identifier: MIT
#pragma once
#include <DriverKit/IOLib.h>
#include <DriverKit/IOService.h>

class WindfallMetalEntry;

struct MetalEntry {
    IOLock *lock;
    WindfallMetalEntry *service;
    bool shown; // also when macOS refused it: not tried again until the card's next start
};

// Publishes the entry once the card runs, and takes it away once it doesn't. Programs that are open learn of both.
void metal_entry(IOService *driver, MetalEntry &entry, bool running, const char *model);
void metal_entry_free(MetalEntry &entry);
