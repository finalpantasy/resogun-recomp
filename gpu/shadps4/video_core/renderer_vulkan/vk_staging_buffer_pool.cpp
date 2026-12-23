// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "resogun_toggles.h"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/devtools/widget/gpu_memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace Vulkan {

using VideoCore::MemoryType;

namespace {

// resogun: staging memory is populated (allocated and cleared) by the kernel on first CPU access,
// ~2 ms per 16 MiB block. Streaming bursts a few seconds apart re-created the blocks trimmed
// in between and copies into them ran at 0.3 GB/s (stutter). Blocks now live 30 s idle.
// A course or 3D menu load reads and detiles ~900 MB of textures in one frame, each through its
// own range of the upload ring and of the detile (device-local) ring, and nothing is reusable
// before that frame is submitted. Creating that memory on demand took ~270 ms of a 616 ms frame
// (49 device buffers at ~4 ms, 46 host buffers at ~1.3 ms). Both rings now use 64 MiB blocks,
// which take most textures (many are over 16 MiB), and are made at startup and kept. Sizes follow
// the machine, so a small GPU or PC is not left short for the game's own data: the upload ring is
// 1/16 of RAM and the detile ring 1/6 of the GPU memory budget, each at most 1 GiB, in whole
// blocks (16 GB RAM and an 8 GB card give 1 GiB each; 8 GB RAM gives 448 MiB, a 4 GB card
// 576 MiB). Where little memory is free at startup the upload ring is smaller, down to 256 MiB: the
// game takes about 6 GB more, and once Windows starts to swap, menus and loads froze for up to 11 s,
// far worse than making blocks during a burst. A burst larger than the rings adds 64 MiB blocks, released after 30 s idle.
// RESOGUN_STAGING_KEEP_MB and RESOGUN_STAGING_DEVICE_MB set them in MiB; 0, or a share under one
// block, gives the previous on-demand 16 MiB blocks for that ring.
constexpr u64 RING_IDLE_FRAMES = 3000;
constexpr u64 LARGE_IDLE_FRAMES = 3000;
constexpr u64 PREWARM_BLOCKS = 8;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;
constexpr u64 LARGE_BLOCK_SIZE = 64_MB;
constexpr u64 READBACK_KEEP = 512_MB;
constexpr u64 MAX_RESERVE = 1024_MB;

u64 SystemMemoryBytes() {
#ifdef _WIN32
    MEMORYSTATUSEX status{.dwLength = sizeof(status)};
    return GlobalMemoryStatusEx(&status) ? status.ullTotalPhys : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && page > 0 ? u64(pages) * u64(page) : 0;
#endif
}

/// Memory that programs can still take without swapping; the largest number when unknown.
u64 FreeMemoryBytes() {
#ifdef _WIN32
    MEMORYSTATUSEX status{.dwLength = sizeof(status)};
    if (GlobalMemoryStatusEx(&status)) {
        return status.ullAvailPhys;
    }
#else
    if (std::FILE* const file = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        unsigned long long kib = 0;
        bool found = false;
        while (!found && std::fgets(line, sizeof(line), file)) {
            found = std::sscanf(line, "MemAvailable: %llu kB", &kib) == 1;
        }
        std::fclose(file);
        if (found) {
            return kib << 10;
        }
    }
#endif
    return ~u64{0};
}

/// The upload ring's share of the machine's memory.
u64 UploadShare(u64 total, u64 free) {
    constexpr u64 GameNeeds = 6144_MB, Least = 256_MB;
    const u64 spare = free > GameNeeds ? free - GameNeeds : 0;
    return (std::min)(total / 16, (std::max)(spare / 4, Least));
}

/// Blocks of LARGE_BLOCK_SIZE for a ring: the variable's MiB if set, else the machine's share.
u64 ReserveBlocks(const char* name, u64 share) {
    if (const char* env = std::getenv(name)) {
        return std::strtoull(env, nullptr, 10) * 1_MB / LARGE_BLOCK_SIZE;
    }
    return (std::min)(share, MAX_RESERVE) / LARGE_BLOCK_SIZE;
}

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    for (Ring& ring : rings) {
        ring.block_size = BLOCK_SIZE;
        ring.keep_blocks = READBACK_KEEP / BLOCK_SIZE;
    }
    const auto prewarm = [&](MemoryType type, u64 blocks, bool populate) {
        Ring& ring = rings[u32(type)];
        for (u64 i = 0; i < blocks; ++i) {
            auto& block = ring.blocks.emplace_back(Block{
                .buffer = std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, type,
                                                                    ring.block_size),
                .last_used_frame = frame,
            });
            if (populate && !block.buffer->mapped_data.empty()) {
                std::memset(block.buffer->mapped_data.data(), 0, block.buffer->mapped_data.size());
            }
        }
    };

    Ring& upload = rings[u32(MemoryType::HostUncached)];
    const u64 free_memory = FreeMemoryBytes();
    const u64 upload_blocks =
        ReserveBlocks("RESOGUN_STAGING_KEEP_MB", UploadShare(SystemMemoryBytes(), free_memory));
    const u64 device_blocks =
        ReserveBlocks("RESOGUN_STAGING_DEVICE_MB", instance.GetTotalMemoryBudget() / 6);
    std::printf("Staging: %llu MiB upload ring, %llu MiB detile ring reserved\n",
                static_cast<unsigned long long>(upload_blocks * LARGE_BLOCK_SIZE / 1_MB),
                static_cast<unsigned long long>(device_blocks * LARGE_BLOCK_SIZE / 1_MB));
    if (const u64 keep = upload_blocks) {
        upload.block_size = LARGE_BLOCK_SIZE;
        upload.keep_blocks = keep;
        prewarm(MemoryType::HostUncached, keep, true);
    } else {
        upload.keep_blocks = 0;
        prewarm(MemoryType::HostUncached, PREWARM_BLOCKS, true);
    }

    Ring& device = rings[u32(MemoryType::DeviceLocal)];
    if (const u64 keep = device_blocks) {
        device.block_size = LARGE_BLOCK_SIZE;
        device.keep_blocks = keep;
        prewarm(MemoryType::DeviceLocal, keep, false);
    }
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment,
                                            bool deferred) {
    Ring& ring = rings[u32(type)];
    if (deferred || size > ring.block_size) {
        return RequestLarge(size, type, deferred);
    }
    return RequestFromRing(ring, size, alignment, type);
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    if (!best) {
        best = &ring.blocks.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, type,
                                                                ring.block_size),
            .last_used_frame = frame,
        });
        ring.current = ring.blocks.size() - 1;
        best_offset = *best->buffer->Reserve(size, alignment, false);
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred) {
    auto& cache = large_caches[u32(type)];
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = std::make_unique<VideoCore::Buffer>(instance, 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    VideoCore::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    ++frame;
    for (Ring& ring : rings) {
        TrimRing(ring);
    }
    for (auto& cache : large_caches) {
        TrimLarge(cache);
    }
    PublishStats();
}

void StagingBufferPool::TrimRing(Ring& ring) {
    auto& blocks = ring.blocks;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        if (blocks.size() <= ring.keep_blocks ||
            frame - block.last_used_frame < RING_IDLE_FRAMES ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        blocks.erase(blocks.begin() + i);
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache) {
    std::erase_if(cache, [this](const LargeBuffer& entry) {
        return !entry.held && frame - entry.last_used_frame >= LARGE_IDLE_FRAMES &&
               scheduler.IsFree(entry.tick);
    });
}

void StagingBufferPool::PublishStats() const {
    using namespace Core::Devtools::Widget;
    if (!GpuMemoryViewer::IsEnabled()) {
        return;
    }
    static constexpr std::array<const char*, NUM_TYPES> names = {"DeviceLocal", "HostUncached",
                                                                 "HostCached"};
    GpuMemoryGroup group{.name = "Staging"};
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        u64 bytes = 0;
        for (const Block& block : rings[i].blocks) {
            bytes += block.buffer->SizeBytes();
        }
        for (const LargeBuffer& entry : large_caches[i]) {
            bytes += entry.buffer->SizeBytes();
        }
        if (bytes != 0) {
            group.rows.push_back({.name = names[i], .bytes = bytes});
        }
    }
    GpuMemoryViewer::Publish(std::move(group));
}

} // namespace Vulkan
