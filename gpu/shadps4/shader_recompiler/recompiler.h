// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "common/object_pool.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"

namespace Shader {

struct Profile;
struct RuntimeInfo;

struct Pools {
    static constexpr u32 InstPoolSize = 8192;
    static constexpr u32 BlockPoolSize = 32;

    Common::ObjectPool<IR::Inst> inst_pool;
    Common::ObjectPool<IR::Block> block_pool;

    explicit Pools() : inst_pool{InstPoolSize}, block_pool{BlockPoolSize} {}

    void ReleaseContents() {
        block_pool.ReleaseContents();
        inst_pool.ReleaseContents();
    }
};

/// resogun: the element sizes of a program's buffers, by its buffer list, when they are known before
/// any draw binds them (the prepare step has them from the program's own reflection). A draw that
/// leaves a buffer empty (a zero V#) is translated with them instead of a stride of 0: an empty
/// buffer reads as zero at any address, and the draw that binds it later needs the same shader.
void SetKnownStrides(u64 program_hash, std::vector<u32> strides);
[[nodiscard]] bool HasKnownStrides(u64 program_hash);
[[nodiscard]] u32 KnownStride(u64 program_hash, size_t buffer_index);
/// Whether a saved shader was translated with the strides known now. All permutations of a program
/// share one Info, and draws take from it which buffers get the "one element" flag. Strides not
/// known yet are taken over from the saved shader.
[[nodiscard]] bool AgreeOnStrides(const Info& info);

/// resogun: the colour targets a fragment program is known to be drawn with, from the prepare step.
/// A draw that leaves one of them unbound is translated as if it were bound: Vulkan discards an
/// output without an attachment, and one shader then serves passes with fewer targets.
void SetKnownTargets(u64 program_hash, const HwFragmentRuntimeInfo& fs);
void FillUnboundTargets(u64 program_hash, HwFragmentRuntimeInfo& fs);

/// resogun: a target's format changes a translation only by its number class (float or integer) and
/// the order of the channels it has, so draws to other formats use the same permutation.
void NormalizeTargets(HwFragmentRuntimeInfo& fs, const Profile& profile);

[[nodiscard]] IR::Program TranslateProgram(const std::span<const u32>& code, Pools& pools,
                                           Info& info, RuntimeInfo& runtime_info,
                                           const Profile& profile);

} // namespace Shader
