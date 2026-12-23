// resogun: Liverpool parses hand-built command buffers (no rasterizer): nested buffers give their
// memory back when they are done, and WRITE_DATA writes its payload and nothing more.
#undef NDEBUG
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <malloc.h>
#include <new>
#include <vector>
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"

namespace {
std::atomic<long long> live_bytes{0};

// The sizes come from the C heap, not from a prefix: libc++'s shared library allocates with its
// own operator new, and such blocks are freed here.
size_t BlockSize(void* pointer) {
#ifdef _WIN32
    return _msize(pointer);
#else
    return malloc_usable_size(pointer);
#endif
}

void* Allocate(size_t size) {
    void* const pointer = std::malloc(size ? size : 1);
    if (!pointer) {
        std::abort();
    }
    live_bytes += static_cast<long long>(BlockSize(pointer));
    return pointer;
}

void Release(void* pointer) noexcept {
    if (pointer) {
        live_bytes -= static_cast<long long>(BlockSize(pointer));
        std::free(pointer);
    }
}
} // namespace

// Coroutine frames and command copies come from these.
void* operator new(size_t size) { return Allocate(size); }
void* operator new[](size_t size) { return Allocate(size); }
void operator delete(void* pointer) noexcept { Release(pointer); }
void operator delete[](void* pointer) noexcept { Release(pointer); }
void operator delete(void* pointer, size_t) noexcept { Release(pointer); }
void operator delete[](void* pointer, size_t) noexcept { Release(pointer); }

using namespace AmdGpu;

namespace {
using Words = std::vector<u32>;

/// Type 3 packet header; `body` is the number of words after it.
u32 Header(PM4ItOpcode opcode, u32 body) {
    return (3u << 30) | ((body - 1) << 16) | (static_cast<u32>(opcode) << 8);
}

Words Nops(u32 words) {
    Words out(words, 0);
    out[0] = Header(PM4ItOpcode::Nop, words - 1);
    return out;
}

/// `calls` packets that each run `nested`.
Words CallsTo(PM4ItOpcode opcode, const Words& nested, u32 calls) {
    const u64 address = reinterpret_cast<u64>(nested.data());
    Words out;
    for (u32 i = 0; i < calls; ++i) {
        out.insert(out.end(), {Header(opcode, 3), static_cast<u32>(address),
                               static_cast<u32>(address >> 32), static_cast<u32>(nested.size())});
    }
    return out;
}

constexpr u32 NestedWords = 1024;
constexpr u32 Calls = 16;
constexpr u32 Rounds = 64;

/// Memory still held after `Rounds` submissions, beyond what the first few left behind.
template <typename Submit>
long long Growth(Submit&& submit) {
    for (u32 i = 0; i < 8; ++i) {
        submit();
    }
    const long long before = live_bytes;
    for (u32 i = 0; i < Rounds; ++i) {
        submit();
    }
    return live_bytes - before;
}

bool Check(const char* what, long long growth) {
    // One word lost per nested buffer would be 4 KiB; queues may keep a block or two.
    const bool ok = growth < 4096;
    std::printf("%s: %lld bytes held after %u nested buffers%s\n", what, growth, Rounds * Calls,
                ok ? "" : "  FAILED");
    return ok;
}

bool NestedBuffers(Liverpool& liverpool) {
    const Words nested = Nops(NestedWords);
    const Words plain = Nops(8);
    const Words graphics = CallsTo(PM4ItOpcode::IndirectBuffer, nested, Calls);
    const Words constant = CallsTo(PM4ItOpcode::IndirectBufferConst, nested, Calls);
    bool ok = Check("graphics", Growth([&] {
        liverpool.SubmitGfx(graphics, {});
        liverpool.WaitGpuIdle();
    }));
    ok &= Check("constant", Growth([&] {
        liverpool.SubmitGfx(plain, constant);
        liverpool.WaitGpuIdle();
    }));

    u32 read_offset = 0;
    Liverpool::AscQueueInfo info{};
    info.map_addr = reinterpret_cast<VAddr>(graphics.data());
    info.read_addr = &read_offset;
    info.ring_size_dw = static_cast<u32>(graphics.size());
    const auto id = liverpool.asc_queues.insert(info);
    assert(id.index == 0);
    ok &= Check("compute", Growth([&] {
        liverpool.SubmitAsc(1, graphics);
        assert(liverpool.WaitAsc(1, std::chrono::seconds(10)));
        liverpool.WaitGpuIdle();
    }));
    return ok;
}

bool WriteData(Liverpool& liverpool) {
    constexpr u32 Guard = 0xA5A5A5A5;
    bool ok = true;
    for (u32 payload = 1; payload <= 4; ++payload) {
        std::array<u32, 6> target;
        target.fill(Guard);
        const u64 address = reinterpret_cast<u64>(target.data());
        Words dcb{Header(PM4ItOpcode::WriteData, 3 + payload), 5u << 8, static_cast<u32>(address),
                  static_cast<u32>(address >> 32)};
        for (u32 i = 0; i < payload; ++i) {
            dcb.push_back(0x100 + i);
        }
        assert(reinterpret_cast<const PM4CmdWriteData*>(dcb.data())->Size() == payload * 4);
        const Words after = Nops(4); // what a write one word too long would pick up
        dcb.insert(dcb.end(), after.begin(), after.end());
        liverpool.SubmitGfx(dcb, {});
        liverpool.WaitGpuIdle();
        for (u32 i = 0; i < target.size(); ++i) {
            const u32 expected = i < payload ? 0x100 + i : Guard;
            if (target[i] != expected) {
                std::printf("WRITE_DATA of %u word(s): word %u is %08x, expected %08x  FAILED\n",
                            payload, i, target[i], expected);
                ok = false;
            }
        }
    }
    return ok;
}
} // namespace

int main() {
    bool ok = true;
    {
        Liverpool liverpool;
        ok &= NestedBuffers(liverpool);
        ok &= WriteData(liverpool);
    }
    std::puts(ok ? "command buffers: ok" : "command buffers: FAILED");
    return ok ? 0 : 1;
}
