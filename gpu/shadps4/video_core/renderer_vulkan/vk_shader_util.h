// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/**
 * @brief Creates a vulkan shader module from SPIR-V bytecode.
 * @param code The SPIR-V bytecode data.
 * @param device The vulkan device handle
 */
vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device);

/// resogun: RESOGUN_BUILD_LOG=1 (diagnostic): one line per shader and pipeline build, per use of a
/// pipeline part, and every frame over 25 ms. BuildLogSeconds() is the time since its first call.
bool BuildLogEnabled();
double BuildLogSeconds();
/// The guest program a module was made from, for that log.
void SetGuestName(vk::ShaderModule module, std::string name);
std::string FindGuestName(vk::ShaderModule module);
/// RESOGUN_DUMP_MISSES=<folder>: writes each translation that the prepare step did not list.
void NotePrepared(u64 content);
void DumpMiss(const std::string& name, std::span<const u32> spirv);

/// resogun: XXH3 of the SPIR-V a module was made from by CompileSPV (0 if unknown), for the
/// pipeline fingerprints of RESOGUN_PIPELINE_FINGERPRINT.
u64 ShaderModuleHash(vk::ShaderModule module);

/// resogun: a stand-in for a module whose SPIR-V is saved on disk. It counts as that module
/// everywhere (ShaderModuleHash gives `content`, the hash of the saved SPIR-V), but `load` reads the
/// file only when something has to be compiled from it (RealModule): a stage built before play is
/// restored without its SPIR-V, and a slow disk or a full memory made each of those reads last up
/// to 300 ms. Its own code draws nothing. `load` returns nothing when the file is lost or damaged.
vk::ShaderModule MakeStandIn(vk::Device device, vk::ShaderStageFlagBits stage, u64 content,
                             std::function<std::vector<u32>()> load);
bool IsStandIn(vk::ShaderModule module);
/// `module`, or for a stand-in the module of its SPIR-V, made at the first call. Null when that
/// cannot be read. Any thread.
vk::ShaderModule RealModule(vk::ShaderModule module);
/// Whether RealModule failed for this stand-in: its shader has to be translated again.
bool IsUnreadable(vk::ShaderModule module);
/// Before the device goes: the modules RealModule made.
void DestroyRealModules();

/// The stages of a pipeline as a driver may get them: with their real modules (RealModule), or for
/// a pipeline made from stored binaries without any where there is a stand-in.
struct DriverStages {
    enum class Use { Compile, Restore };
    DriverStages(const vk::GraphicsPipelineCreateInfo& info, Use use);
    /// `info` with these stages. It points into this object.
    vk::GraphicsPipelineCreateInfo info;
    bool stand_ins = false; ///< there was one
    bool complete = true;   ///< false: one could not be read and is still in place

private:
    std::vector<vk::PipelineShaderStageCreateInfo> stages;
};

} // namespace Vulkan
