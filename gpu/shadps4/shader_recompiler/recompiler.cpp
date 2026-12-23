// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <array>
#include <cstdio>
#include <mutex>
#include "common/logging/classes.h"
#include "shader_recompiler/frontend/control_flow_graph.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/structured_control_flow.h"
#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"

namespace Shader {

IR::BlockList GenerateBlocks(const IR::AbstractSyntaxList& syntax_list) {
    size_t num_syntax_blocks{};
    for (const auto& [_, type] : syntax_list) {
        if (type == IR::AbstractSyntaxNode::Type::Block) {
            ++num_syntax_blocks;
        }
    }
    IR::BlockList blocks{};
    blocks.reserve(num_syntax_blocks);
    for (const auto& [data, type] : syntax_list) {
        if (type == IR::AbstractSyntaxNode::Type::Block) {
            blocks.push_back(data.block);
        }
    }
    return blocks;
}

void EmitControlFlowGraph(IR::Program& program, Pools& pools, Gcn::CFG& cfg,
                          RuntimeInfo& runtime_info, const Profile& profile) {
    Gcn::Translator translator{program.info, runtime_info, profile};
    for (auto& block : cfg) {
        const u32 start = block.begin_index;
        const u32 size = block.end_index - start + 1;
        auto* ir_block = pools.block_pool.Create(pools.inst_pool);
        ir_block->cfg_block = &block;
        block.ir_block = ir_block;
        translator.Translate(ir_block, block.begin, block.cond,
                             std::span{program.ins_list}.subspan(start, size));
        program.blocks.push_back(ir_block);
    }
    translator.EmitPrologue(program.blocks.front());
    ASSERT_MSG(!program.info.translation_failed, "Shader translation has failed");
    for (auto& block : cfg) {
        auto* ir_block = block.ir_block;
        if (block.branch_true) {
            auto* true_block = block.branch_true->ir_block;
            ir_block->AddBranch(true_block);
        }
        if (block.branch_false) {
            auto* false_block = block.branch_false->ir_block;
            ir_block->AddBranch(false_block);
        }
    }
    program.post_order_blocks = Shader::IR::PostOrder(program.blocks.front());
}

// resogun: the longest resource lists one stage has needed so far, printed when one grows; the
// NUM_* limits in resource.h are set from what the game binds.
static void NoteResourceCounts(const Info& info) {
    static std::mutex mutex;
    static std::array<size_t, 4> most{};
    const std::array<size_t, 4> now{info.buffers.size(), info.images.size(), info.samplers.size(),
                                    info.fmasks.size()};
    std::scoped_lock lock{mutex};
    bool grew = false;
    for (size_t i = 0; i < now.size(); ++i) {
        if (now[i] > most[i]) {
            most[i] = now[i];
            grew = true;
        }
    }
    if (grew) {
        std::printf("Shader resources: most per stage so far %zu buffers, %zu images, %zu samplers, "
                    "%zu fmasks (shader %016llx: %zu, %zu, %zu, %zu)\n",
                    most[0], most[1], most[2], most[3],
                    static_cast<unsigned long long>(info.pgm_hash), now[0], now[1], now[2],
                    now[3]);
    }
}

IR::Program TranslateProgram(const std::span<const u32>& code, Pools& pools, Info& info,
                             RuntimeInfo& runtime_info, const Profile& profile) {
    if (code.empty()) {
        UNREACHABLE_MSG("TranslateProgram received an empty instruction stream");
    }

    // Ensure first instruction is expected.
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    if (code[0] != token_mov_vcchi) {
        LOG_WARNING(Render_Recompiler, "First instruction is not s_mov_b32 vcc_hi, #imm");
    }

    Gcn::GcnCodeSlice slice(code.data(), code.data() + code.size());
    Gcn::GcnDecodeContext decoder;

    // Decode and save instructions
    IR::Program program{info};
    program.ins_list.reserve(code.size());
    while (!slice.atEnd()) {
        program.ins_list.emplace_back(decoder.decodeInstruction(slice));
    }

    // Clear any previous pooled data.
    pools.ReleaseContents();

    // Create control flow graph
    Common::ObjectPool<Gcn::Block> gcn_block_pool{64};
    Gcn::CFG cfg{gcn_block_pool, program.ins_list};
    EmitControlFlowGraph(program, pools, cfg, runtime_info, profile);

    // resogun: relative VGPR access goes through a private array, before SSA sees the registers.
    Shader::Optimization::VgprArrayPass(program, runtime_info.props.num_allocated_vgprs);

    // On NVIDIA GPUs HW interpolation of clip distance values seems broken, and we need to emulate
    // it with expensive discard in PS.
    Shader::InjectClipDistanceAttributes(program, runtime_info);

    // Run optimization passes on unstructured graph
    if (!profile.support_float64) {
        Shader::Optimization::LowerFp64ToFp32(program);
    }
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::ConstantPropagationPass(program.post_order_blocks);
    if (info.sw_stage == SwStage::TessellationControl) {
        Shader::Optimization::TessellationPreprocess(program, runtime_info);
        Shader::Optimization::HullShaderTransform(program, runtime_info);
    } else if (info.sw_stage == SwStage::TessellationEval) {
        Shader::Optimization::TessellationPreprocess(program, runtime_info);
        Shader::Optimization::DomainShaderTransform(program, runtime_info);
    }
    Shader::Optimization::RingAccessElimination(program, runtime_info);
    Shader::Optimization::ReadLaneEliminationPass(program);
    Shader::IR::DumpProgram(program, info, "pre-res-discover.");
    auto resources = Shader::Optimization::ResourceDiscoverPass(program, profile);
    Shader::Optimization::FlattenExtendedUserdataPass(program);
    Shader::IR::DumpProgram(program, info, "pre-res-patch.");
    Shader::Optimization::ResourcePatchingPass(program.info, resources, profile);
    Shader::Optimization::LowerBufferFormatToRaw(program);
    Shader::Optimization::SharedMemorySimplifyPass(program, profile);
    Shader::Optimization::SharedMemoryToStoragePass(program, runtime_info, profile);
    Shader::Optimization::LowerUserClipPlanes(program, runtime_info);
    Shader::Optimization::PhiSimplificationPass(program);
    Shader::Optimization::InverseBallotEliminationPass(program);
    Shader::Optimization::LowerHardwareIntrinsics(program);
    Shader::IR::DumpProgram(program, info, "pre-lower-phi.");

    // Through the array, values packed to 16 bits came back rounded, as on the console. The
    // registers must not lose that to the folding of inverse operations below.
    const bool keep_rounding = Shader::Optimization::VgprArrayToRegistersPass(program);

    // Prepare for structurization by clearing flow graph and lowering phis
    for (auto* ir_block : program.blocks) {
        ir_block->imm_predecessors.clear();
        ir_block->imm_successors.clear();
        ir_block->ssa_state.Reset();
    }
    Shader::Optimization::LowerPhisToRegsPass(program);

    // Structurize control flow graph and create program.
    program.syntax_list = Shader::Gcn::BuildASL(pools, cfg, info);
    program.blocks = GenerateBlocks(program.syntax_list);
    program.post_order_blocks = Shader::IR::PostOrder(program.syntax_list.front().data.block);

    // Run optimization passes on structured graph
    Shader::Optimization::SsaRepairPass(program);
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::SharedMemoryBarrierPass(program, runtime_info, profile);
    Shader::Optimization::DeadCodeEliminationPass(program);
    Shader::Optimization::LowerWave64BallotPass(program, runtime_info, profile);
    Shader::Optimization::ConstantPropagationPass(program.post_order_blocks, keep_rounding);
    Shader::Optimization::VgprArrayDeadWritePass(program);
    Shader::Optimization::DeadCodeEliminationPass(program);
    if (info.sw_stage == SwStage::Fragment && profile.needs_integer_interpolation_fix) {
        Shader::Optimization::InterpolatedIntegerPass(program);
    }
    Shader::Optimization::DivergentLodPass(program);
    Shader::Optimization::CollectShaderInfoPass(program, profile);
    NoteResourceCounts(program.info);
    Shader::IR::DumpProgram(program, info);

    return program;
}

namespace {
std::shared_mutex known_strides_mutex;
std::unordered_map<u64, std::vector<u32>> known_strides;
std::unordered_map<u64, std::array<PsColorBuffer, MaxColorBuffers>> known_targets;
} // namespace

void SetKnownStrides(u64 program_hash, std::vector<u32> strides) {
    std::unique_lock lock{known_strides_mutex};
    known_strides.try_emplace(program_hash, std::move(strides));
}

bool HasKnownStrides(u64 program_hash) {
    std::shared_lock lock{known_strides_mutex};
    return known_strides.contains(program_hash);
}

void SetKnownTargets(u64 program_hash, const HwFragmentRuntimeInfo& fs) {
    if (!fs.dual_source_blending) {
        std::unique_lock lock{known_strides_mutex};
        known_targets.try_emplace(program_hash, fs.color_buffers);
    }
}

void FillUnboundTargets(u64 program_hash, HwFragmentRuntimeInfo& fs) {
    if (fs.dual_source_blending) {
        return;
    }
    std::shared_lock lock{known_strides_mutex};
    const auto it = known_targets.find(program_hash);
    if (it == known_targets.end()) {
        return;
    }
    for (size_t i = 0; i < fs.color_buffers.size(); ++i) {
        if (fs.color_buffers[i] == PsColorBuffer{}) {
            fs.color_buffers[i] = it->second[i];
        }
    }
}

void NormalizeTargets(HwFragmentRuntimeInfo& fs, const Profile& profile) {
    if (profile.needs_unorm_fixup) {
        return; // the translation then depends on 8-bit formats
    }
    for (auto& target : fs.color_buffers) {
        if (target == PsColorBuffer{}) {
            continue;
        }
        target.data_format = AmdGpu::DataFormat::Format8_8_8_8;
        if (!AmdGpu::IsInteger(target.num_format)) {
            target.num_format = AmdGpu::NumberFormat::Unorm;
        }
        // Channels the format lacks are written as they are (CompMapping::Map).
        for (u32 i = 0; i < 4; ++i) {
            target.swizzle.array[i] =
                AmdGpu::CompSwizzle(u32(AmdGpu::CompSwizzle::Red) + target.swizzle.Map(i));
        }
    }
}

bool AgreeOnStrides(const Info& info) {
    if (!HasKnownStrides(info.pgm_hash)) {
        std::vector<u32> strides;
        for (const auto& buffer : info.buffers) {
            strides.push_back(buffer.known_stride);
        }
        if (std::ranges::any_of(strides, [](u32 stride) { return stride != 0; })) {
            SetKnownStrides(info.pgm_hash, std::move(strides));
        }
        return true;
    }
    for (size_t i = 0; i < info.buffers.size(); ++i) {
        const auto& buffer = info.buffers[i];
        // As in ResourcePatchingPass.
        if (!buffer.IsSpecial() && !buffer.is_formatted && !buffer.is_written &&
            buffer.known_stride != KnownStride(info.pgm_hash, i)) {
            return false;
        }
    }
    return true;
}

u32 KnownStride(u64 program_hash, size_t buffer_index) {
    std::shared_lock lock{known_strides_mutex};
    const auto it = known_strides.find(program_hash);
    return it != known_strides.end() && buffer_index < it->second.size() ? it->second[buffer_index]
                                                                          : 0;
}

} // namespace Shader
