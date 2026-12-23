// SPDX-License-Identifier: GPL-2.0-or-later
// resogun: which shaders the game can ask for, worked out on the player's PC from their own files.
#pragma once

#include <atomic>
#include <filesystem>
#include <vector>

#include "common/types.h"

namespace Vulkan {

/// Goes up when the same files would give another list: a list or a preparation kept from before is
/// then out of date.
inline constexpr u32 ShaderListVersion = 2;

/// How far MakeShaderList is, for a thread that watches it.
struct ShaderListProgress {
    std::atomic<u64> done{}, total{}; ///< bytes of archives
    std::atomic<bool> stop{false};    ///< set by the watcher: MakeShaderList throws soon after
};

struct ShaderListStats {
    u32 archives{};       ///< asset archives looked at
    u32 unreadable{};     ///< archives or models that could not be read (they are skipped)
    u32 models{};         ///< models found in them
    u32 materials{};      ///< materials of those models
    u32 parts{};          ///< mesh parts of those models
    u32 material_pixel{}; ///< pixel programs the materials ask for
    u32 material_vertex{};///< vertex programs the mesh parts ask for
    u32 other{};          ///< programs of no material: screen effects, particles, menus
    u32 skipped{};        ///< programs whose draw state could not be worked out
    u32 states{};         ///< entries in the list
    u64 bytes_read{};     ///< from the archives
    bool hard_disk{};     ///< the files are on a disk with moving heads
    double scan_ms{};     ///< reading the models
    double build_ms{};    ///< reading the programs and writing the list
};

/// The list vk_shader_prepare.cpp takes (its first comment has the layout), most needed first.
/// `data` is the folder with the game's archives. Throws std::runtime_error when the shader archive
/// is not there or not understood; other unreadable files are only counted.
std::vector<u32> MakeShaderList(const std::filesystem::path& data, u32 num_threads,
                                ShaderListStats& stats, ShaderListProgress* progress = nullptr);

} // namespace Vulkan
