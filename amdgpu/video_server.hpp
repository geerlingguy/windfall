// SPDX-License-Identifier: MIT
#pragma once
// `windfall-amdgpu video`: shares the card's video encoder and decoder between programs (video/protocol.hpp).
#include "video_block.hpp"

#include <functional>
#include <memory>

struct VideoHost {
    volatile uint8_t *vram;                                            // the BAR
    std::function<std::unique_ptr<windfall::amdgpu::VideoBlock>()> start; // powers the block up; empty if it can't
    std::function<bool(uint64_t bytes, bool high, uint64_t &offset)> allocate; // 4 KiB aligned; high: may lie above the BAR
    std::function<bool(uint64_t offset, uint64_t bytes)> clear; // the CPU doesn't reach all of it. The block goes wrong over leftovers
    std::function<void(uint64_t offset)> release;
    // A piece of RAM that the card reaches. None or false: decoded pictures stay in VRAM.
    std::function<bool(uint64_t bytes, windfall::amdgpu::HostMemory &)> memory;
    std::function<void(const windfall::amdgpu::HostMemory &)> forget; // gives one back once the block is off. None: kept for good
    // Pictures and streams go through shared memory and that RAM, not through VRAM that programs map: where the CPU reaches little of it.
    // Needs `memory`, coherent unless there is `back` or `flush`, and `copy`: `bytes` from the start of those pieces to an offset in VRAM.
    bool everything = false;
    std::function<bool(const std::vector<windfall::amdgpu::HostMemory> &from, uint64_t bytes, uint64_t to)> copy;
    // With `everything`, for a block that reaches VRAM only: the way back. The RAM needn't be coherent then.
    std::function<bool(uint64_t from, uint64_t bytes, const std::vector<windfall::amdgpu::HostMemory> &to)> back;
    bool flush = false; // that RAM isn't coherent
    bool twoPipes = false; // Polaris 10's H.264 encoder
    unsigned idleMs = 5000; // without streams the block runs on for so long
};
// Serves until SIGTERM or SIGINT (0), or until the block hangs (1: a new process starts it afresh).
int serve_video(const VideoHost &host, const char *path);
