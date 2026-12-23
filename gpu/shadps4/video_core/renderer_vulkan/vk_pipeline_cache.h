// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <variant>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_async_compiler.h"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

class Instance;
class Scheduler;
class ShaderCache;
struct AsyncShaderCompilation;
struct AsyncGraphicsCompilation;
struct DeferredGraphicsBuild;

struct Program {
    static constexpr u32 NoAlias = ~0u;
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
        /// resogun: saved in the disk store, module not created yet (PipelineCache::CreateDiskModule)
        bool on_disk = false;
        /// resogun: XXH3 of the SPIR-V, 0 while unknown (PipelineCache::ResolvePermutationAlias).
        u64 content = 0;
        /// resogun: the permutation whose stage hash pipelines use for this one (identical
        /// SPIR-V, runtime info and fetch shader); NoAlias until resolved, which means itself.
        u32 alias = NoAlias;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< resogun: permutation of the previous lookup, compared first
    /// resogun: `info` as translated, for draw-preparation workers (they must not read `info`,
    /// whose user data the GPU thread rewrites every draw). Guarded by programs_mutex.
    std::unique_ptr<Shader::Info> info_template;
    /// resogun: async builds in flight: the initial one alone, then permutations side by side,
    /// each at its own index.
    boost::container::small_vector<std::shared_ptr<AsyncShaderCompilation>, 2> pending;
    bool compilation_failed = false;
    /// resogun: every saved permutation is in `modules`. The background warm-up adds only those
    /// the saved pipelines use, so the first draw still has to read the others.
    bool disk_loaded = false;
    std::vector<Shader::StageSpecialization> failed_permutations;
    /// resogun: an async build failed; the next lookup builds it once on the GPU thread.
    bool retry_initial = false;
    std::vector<Shader::StageSpecialization> retry_permutations;
    /// resogun: GPU frame of the first draw skipped because no build could be queued.
    u64 skipped_since = ~u64{};

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    /// resogun: the permutation index pipeline keys use for `perm_idx` (itself unless aliased).
    [[nodiscard]] size_t KeyPermutation(size_t perm_idx) const {
        return perm_idx < modules.size() && modules[perm_idx].alias != NoAlias
                   ? modules[perm_idx].alias
                   : perm_idx;
    }

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

} // namespace Vulkan

namespace AmdGpu {
union Regs;
}

namespace Vulkan {

/// resogun: state of one graphics/compute pipeline selection. The GPU thread owns one
/// (PipelineCache::sel); draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const AmdGpu::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool compilation_pending = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
};

/// resogun: a draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;

/// The meaning of a vertex shader's extra position exports; returns how many there are.
u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl);

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    /// Loads the pipelines of earlier sessions. resogun: called by the presenter once the window
    /// can show a loading screen; `progress(done, total)` follows the pipelines read.
    void WarmUp(const std::function<void(u32 done, u32 total)>& progress = {});
    /// resogun: the same load on low-priority threads while the game runs; the GPU thread takes
    /// the results a few at a time (PumpWarmUp). False when it cannot (zip archive store).
    /// With `restore_only` (the on-demand preload) only graphics pipelines with a stored binary
    /// are made; the rest are left to the draws that need them.
    bool StartBackgroundWarmUp(bool restore_only = false);
    void StartOnDemand();
    /// resogun: before play, translates the shaders the game's files ask for and builds their
    /// pipeline libraries, on most CPU threads (vk_shader_prepare.cpp). Returns when done, at once
    /// when an earlier start did it. `progress` gets the part done and the seconds left (below 0:
    /// not known yet), and returns false to stop.
    void PrepareShaders(const std::function<bool(float done, double seconds_left)>& progress);
    /// resogun: saves one prepared translation as if a draw had made it, so the draws that come to
    /// the same specialization do not translate. False when the program has it already. The caller
    /// holds prepared_mutex.
    bool AddPrepared(const Shader::ShaderParams& params, Shader::Info&& info,
                     Shader::StageSpecialization&& spec, std::vector<u32>&& spirv, u64 content);
    /// resogun: build log: what sets a new permutation apart from the closest one there is.
    void NoteNewPermutation(const Program& program, const Shader::StageSpecialization& spec) const;
    void Sync();
    void ReportCompilerStats();

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage);

    /// resogun: with `no_skip` the draw waits for a pipeline still building instead of being
    /// skipped.
    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr,
                                                bool no_skip = false);

private:
    const GraphicsPipeline* GetGraphicsPipelineImpl(const DrawIndirectParams params,
                                                    const PreparedDraw* prepared, bool no_skip);

public:

    /// resogun: worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// resogun: GPU-thread side: the pipeline for a prepared draw after checking that registers
    /// and flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared);

    /// resogun: the prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    /// resogun: why the last GetGraphicsPipeline returned null (frame capture).
    [[nodiscard]] const char* MissReason() const noexcept {
        return miss_reason;
    }

    const ComputePipeline* GetComputePipeline();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule,
                              std::optional<Shader::Gcn::FetchShaderData>, u64>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

private:
    bool QueueShader(Program& program, Shader::HwStage stage, Shader::SwStage l_stage,
                     const Shader::ShaderParams& params, Shader::RuntimeInfo runtime_info,
                     Shader::Backend::Bindings binding, size_t permutation, bool initial,
                     std::optional<Shader::StageSpecialization> specialization = {});
    void PublishShaders(bool wait = false);
    void PublishGraphics(bool wait = false);
    /// resogun: true when the GPU thread is to stop skipping draws that need `build` of
    /// `program` (null: none could be queued): it then waits for the build and publishes it.
    bool BuildNow(Program& program, AsyncShaderCompilation* build);
    void FinishCompilations();
    void SeedWorkerCaches();
    bool CheckCacheProfile();
    struct BackgroundWarmup;
    struct WarmStage;
    void ReadWarmEntry(BackgroundWarmup& warm, std::vector<u8>&& data);
    bool MergeWarmStage(WarmStage& stage);
    void PumpWarmUp();
    void StopWarmUp();
    bool AsyncCompilation() const;
    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    CompilerPool<Shader::Pools> compiler_pools{8};
    std::unique_ptr<AsyncCompiler> compiler, capture_compiler;
    std::vector<vk::UniquePipelineCache> worker_pipeline_caches;
    /// resogun: RESOGUN_PIPELINE_LIBRARY=1; declared before the pipelines, so it outlives them.
    std::unique_ptr<GraphicsPipelineLibraries> pipeline_libraries;
    bool worker_caches_seeded = false;
    /// resogun: RESOGUN_PARALLEL_WARMUP: WarmUp builds the cached pipelines on these threads.
    struct WarmupPool;
    WarmupPool* warmup_pool = nullptr;
    std::mutex warmup_results_mutex;
    std::vector<std::pair<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>>> warmup_graphics;
    std::vector<std::pair<ComputePipelineKey, std::unique_ptr<ComputePipeline>>> warmup_compute;
    /// resogun: StartBackgroundWarmUp state; owned here, deleted by StopWarmUp.
    BackgroundWarmup* background = nullptr;
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<AsyncGraphicsCompilation>> pending_graphics;
    /// resogun: pipelines published before their Vulkan pipelines exist (DeferGraphicsPipeline).
    std::vector<std::pair<GraphicsPipelineKey, std::shared_ptr<DeferredGraphicsBuild>>> deferred_graphics;
    GraphicsPipeline* DeferGraphicsPipeline();
    u64 deferred_pipelines = 0;
    /// resogun: graphics keys whose draws are skipped: GPU frame of the first skip, and
    /// failures (1: the async build failed, the next draw builds it here; 2: that failed too).
    struct GraphicsMiss {
        u64 since = ~u64{};
        u8 failures = 0;
    };
    tsl::robin_map<GraphicsPipelineKey, GraphicsMiss> graphics_misses;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    std::vector<std::shared_ptr<AsyncShaderCompilation>> pending_shaders;
    /// resogun: exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    std::mutex prepared_mutex; ///< resogun: AddPrepared, called by the prepare threads
    struct PrepareJob;         ///< resogun: PrepareShaders and its threads
    std::shared_ptr<PrepareJob> prepare_job;
    u64 prepared_hits = 0, prepared_misses = 0;
    const PreparedDraw* used_prepared = nullptr;
    const char* miss_reason = "";
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    /// resogun: failed deferred pipelines, kept alive for binds already recorded.
    std::vector<std::unique_ptr<GraphicsPipeline>> retired_graphics;
    PipelineSelection sel{}; ///< GPU thread selection state
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start
    /// resogun (ResogunToggle::DiskShaders): with on-demand startup, a program missing from
    /// program_cache is first read from the store at its saved permutation indices, instead of
    /// being translated again (pop-in) and rewritten (antivirus scans every file).
    bool disk_shaders = false;
    bool disk_store_untrusted = false; ///< the bit went off live: marker reset to 0
    std::unordered_map<u64, std::vector<u32>> disk_permutations; ///< pgm hash -> saved indices
    std::unordered_set<std::string> disk_pipeline_keys;          ///< "g_0x..."/"c_0x..." saved
    struct DiskShaderStats {
        u64 programs, permutations, matched, compiled, keys_skipped, keys_written, load_ns;
    } disk_stats{}, disk_reported{};
    std::chrono::steady_clock::time_point disk_report{};
    [[nodiscard]] bool DiskShadersActive() const;
    void IndexDiskShaders();
    struct DiskPrefetch;
    DiskPrefetch* disk_prefetch = nullptr; ///< owned; deleted by StopDiskPrefetch
    void StartDiskPrefetch();
    void StopDiskPrefetch();
    struct BinaryConversion;
    BinaryConversion* binary_conversion = nullptr; ///< owned; deleted by StopBinaryConversion
    void StartBinaryConversion();
    void StopBinaryConversion();
    bool LoadDiskProgram(u64 hash);
    /// Creates the module of a saved permutation on its first use. False leaves the slot empty.
    bool CreateDiskModule(u64 hash, Program& program, size_t perm_idx);
    bool StandInsAllowed() const;
    vk::ShaderModule SavedModule(const Shader::Info& info, size_t perm_idx, u64 content);
    void DropUnreadable(u64 hash, Program& program, size_t perm_idx);
    /// resogun: once a permutation has its module, points it at the lowest permutation of the
    /// program with byte-identical SPIR-V, runtime info and fetch shader, so their draws share
    /// one pipeline key and the driver compiles it once. GPU thread.
    void ResolvePermutationAlias(u64 hash, Program& program, size_t perm_idx);
    struct {
        u32 resolved = 0, aliased = 0, same_spirv_other_state = 0, disk_reads = 0;
    } alias_stats{};
    /// Index for a new permutation: a slot the store left empty, else the next one.
    [[nodiscard]] size_t NewPermutationIndex(const Program& program) const;
    /// False when this pipeline key is already in the store (nothing to write).
    bool NewPipelineKey(const std::string& name);
    void ReportDiskShaders();
    /// resogun: shader translations started (async and on the GPU thread), for the corner note.
    u64 compiles_started = 0, compiles_reported = 0;
    u64 build_waits = 0, build_waits_reported = 0; ///< BuildNow and graphics waits
    u32 pending_reported = 0;
    void ReportCompiles();

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;
};

} // namespace Vulkan
