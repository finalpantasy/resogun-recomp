// resogun: optimizations that can be switched off while the game runs (RESOGUN_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once
#include <atomic>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
// resogun (Windows): no signals. The loader's exception handler resumes the faulting thread
// in resogun_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int resogun_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) resogun_setjmp(buffer)
#endif

extern "C" std::uint64_t runtime_disabled_optimizations;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace ResogunToggle {
enum : std::uint64_t {
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    AccessMemo = 512,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048,
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    HotPages = 32768,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    AsyncFences = 262144,
    PoolSmallCopies = 524288,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    RecorderFences = 1ull << 41,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    OrderedGuestWrites = 1ull << 49,
    UpdateImageFastPath = 1u << 30,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves. Static-camera flicker of railings/window bars p99.9 -45% (2026-10-03).
    TaaKeepNearerHistory = 1ull << 55,
    /// A texture/storage request for the top rows of a cached image (same address and layout)
    /// uses that image, instead of creating and uploading a new one (texture_cache.cpp).
    PartialHeightViews = 1ull << 58,
    /// With stale readbacks: an image upload or free waits only for pending GPU-to-RAM copies
    /// that share bytes with the image, not just a 4 KB page (texture_cache.cpp).
    ExactReadbackWaits = 1ull << 59,
    /// On-demand pipeline startup reads saved shader permutations from the store instead of
    /// translating them again, and skips rewriting saved pipeline keys (vk_pipeline_cache.cpp).
    DiskShaders = 1ull << 60,
    /// Pipeline binaries are stored once each in pipeline-binaries/shared, the per-pipeline
    /// files hold their keys only; old files are converted at start (vk_pipeline_serialization).
    SharedBinaries = 1ull << 61,
    /// A CPU write next to a pending GPU-to-RAM copy, on its first or last page but not its bytes,
    /// releases that page instead of waiting for the copy (readback_queue.h, ReleaseEdge).
    ReadbackEdgeWrites = 1ull << 63,
    /// A read-only arena buffer read waits for pending GPU-to-RAM image copies only where it
    /// uploads guest memory, not over its whole range (buffer_cache.cpp, ObtainBuffer).
    ArenaReadNoWait = 1ull << 62,
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}
} // namespace ResogunToggle

namespace ResogunStats {
/// Guest writes caught by page protection, and pages currently left unprotected as hot.
inline std::atomic<std::uint64_t> tracker_faults{0};
inline std::atomic<std::int64_t> hot_pages{0};
/// Stall diagnostics (RESOGUN_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<unsigned long> gpu_thread_id{0}; ///< Windows thread id of the GPU command thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// Frames the GPU command thread has started (display pass), for per-frame diagnostics.
inline std::atomic<std::uint64_t> gpu_frames{0};
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0}, t_gc{0}, t_readback_wait{0};
/// Guest instruction of the last CPU access fault on tracked memory, bit 63 set for a write
/// (RESOGUN_PERF_DIAG readback report; taken by the download it causes).
inline std::atomic<std::uint64_t> fault_rip{0};
/// What the GPU thread binds for writing next (RESOGUN_PERF_DIAG readback report): the shader's
/// hash for storage buffers, or one of the GpuWriter tags.
inline thread_local std::uint64_t gpu_write_tag = 0;
enum GpuWriter : std::uint64_t { WriterFill = 1, WriterDma = 2, WriterHle = 3 };
/// Diagnostics are collected only with RESOGUN_FRAME_STATS=1.
inline const bool enabled = [] {
    const char* env = std::getenv("RESOGUN_FRAME_STATS");
    return env && env[0] == '1';
}();
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
/// sync_submit_ns and sync_large_ns: the parts of sync_recording_ns spent before a submission
/// and before a descriptor push or data block too large for a recording chunk.
inline std::atomic<std::uint64_t> sync_submit_ns{0}, sync_large_ns{0};
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// Recording-thread waits for a deferred graphics pipeline's handles (GraphicsPipeline::WaitHandles):
/// count and wall time (ns). The GPU thread's host-copy waits include them. handle_runs: those
/// where the build was still queued, so the recording thread ran it itself.
inline std::atomic<std::uint64_t> handle_waits{0}, handle_wait_ns{0}, handle_runs{0};
/// Draws the recording thread left out because their deferred pipeline was still building when
/// the frame's wait budget ran out (GraphicsPipeline::WaitHandlesFor).
inline std::atomic<std::uint64_t> handle_skips{0};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
} // namespace ResogunStats
