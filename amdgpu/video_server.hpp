// SPDX-License-Identifier: MIT
#pragma once
// `windfall-amdgpu video`: shares the card's video encoder between programs (video/protocol.hpp).
#include "gfx11.hpp"

#include <functional>
#include <memory>

struct VideoHost {
    volatile uint8_t *vram;                                            // the BAR
    std::function<std::unique_ptr<windfall::amdgpu::VideoBlock>()> start; // powers the block up; empty if it can't
    std::function<bool(uint64_t bytes, uint64_t &offset)> allocate;     // inside the BAR, 4 KiB aligned
    std::function<void(uint64_t offset)> release;
    unsigned idleMs = 5000; // without streams the block runs on for so long
};
// Serves until SIGTERM or SIGINT (0), or until the block hangs (1: a new process starts it afresh).
int serve_video(const VideoHost &host, const char *path);
