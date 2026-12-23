// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/assert.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {
std::mutex module_hash_mutex;
std::unordered_map<VkShaderModule, u64> module_hashes;
std::unordered_map<VkShaderModule, std::string> guest_names;

struct StandIn {
    vk::Device device;
    std::function<std::vector<u32>()> load;
    std::once_flag once;
    vk::ShaderModule real;
};
std::unordered_map<VkShaderModule, std::shared_ptr<StandIn>> stand_ins; // module_hash_mutex
std::unordered_set<VkShaderModule> unreadable;                          // module_hash_mutex
std::atomic<bool> any_unreadable{false};

std::shared_ptr<StandIn> FindStandIn(vk::ShaderModule module) {
    std::scoped_lock lock{module_hash_mutex};
    const auto it = stand_ins.find(static_cast<VkShaderModule>(module));
    return it == stand_ins.end() ? nullptr : it->second;
}
} // namespace

u64 ShaderModuleHash(vk::ShaderModule module) {
    std::scoped_lock lock{module_hash_mutex};
    const auto it = module_hashes.find(static_cast<VkShaderModule>(module));
    return it == module_hashes.end() ? 0 : it->second;
}

bool BuildLogEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("RESOGUN_BUILD_LOG");
        return env && *env == '1';
    }();
    return enabled;
}

double BuildLogSeconds() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

void SetGuestName(vk::ShaderModule module, std::string name) {
    if (BuildLogEnabled()) {
        std::scoped_lock lock{module_hash_mutex};
        guest_names[static_cast<VkShaderModule>(module)] = std::move(name);
    }
}

namespace {
std::mutex prepared_mutex;
std::unordered_set<u64> prepared_contents;
} // namespace

void NotePrepared(u64 content) {
    std::scoped_lock lock{prepared_mutex};
    prepared_contents.insert(content);
}

void DumpMiss(const std::string& name, std::span<const u32> spirv) {
    static const char* const folder = std::getenv("RESOGUN_DUMP_MISSES");
    if (!folder) {
        return;
    }
    const u64 content = XXH3_64bits(spirv.data(), spirv.size_bytes());
    {
        std::scoped_lock lock{prepared_mutex};
        if (!prepared_contents.insert(content).second) {
            return;
        }
    }
    std::ofstream out(std::string{folder} + "/" + name + "_" + fmt::format("{:016x}", content) +
                          ".spv",
                      std::ios::binary);
    out.write(reinterpret_cast<const char*>(spirv.data()), std::streamsize(spirv.size_bytes()));
}

std::string FindGuestName(vk::ShaderModule module) {
    std::scoped_lock lock{module_hash_mutex};
    const auto it = guest_names.find(static_cast<VkShaderModule>(module));
    return it == guest_names.end() ? std::string{"runtime's own"} : it->second;
}

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device) {
    const vk::ShaderModuleCreateInfo shader_info = {
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    };

    auto [module_result, module] = device.createShaderModule(shader_info);
    ASSERT_MSG(module_result == vk::Result::eSuccess, "Failed to compile SPIR-V shader: {}",
               vk::to_string(module_result));
    const u64 hash = XXH3_64bits(code.data(), code.size_bytes());
    std::scoped_lock lock{module_hash_mutex};
    module_hashes[static_cast<VkShaderModule>(module)] = hash;
    // A destroyed stand-in's handle may come back for this module.
    stand_ins.erase(static_cast<VkShaderModule>(module));
    unreadable.erase(static_cast<VkShaderModule>(module));
    return module;
}

vk::ShaderModule MakeStandIn(vk::Device device, vk::ShaderStageFlagBits stage, u64 content,
                             std::function<std::vector<u32>()> load) {
    // void main() {} for the stage. The content is in it as a string, so no two are the same code
    // (Vulkan allows a driver to give equal modules one handle).
    const bool fragment = stage == vk::ShaderStageFlagBits::eFragment;
    const auto op = [](u32 words, u32 code) { return words << 16 | code; };
    std::vector<u32> code{
        0x07230203, 0x00010300, 0, 6, 0,
        op(2, 17), 1,                                        // OpCapability Shader
        op(3, 14), 0, 1,                                     // OpMemoryModel Logical GLSL450
        op(5, 15), fragment ? 4u : 0u, 1, 0x6e69616d, 0,     // OpEntryPoint %1 "main"
    };
    if (fragment) {
        code.insert(code.end(), {op(3, 16), 1, 7}); // OpExecutionMode %1 OriginUpperLeft
    }
    std::array<char, 20> name{};
    fmt::format_to_n(name.data(), name.size() - 1, "{:016x}", content);
    code.insert(code.end(), {op(7, 7), 5}); // OpString
    for (size_t i = 0; i < name.size(); i += 4) {
        u32 word;
        std::memcpy(&word, name.data() + i, 4);
        code.push_back(word);
    }
    code.insert(code.end(), {
        op(2, 19), 2,           // %2 = OpTypeVoid
        op(3, 33), 3, 2,        // %3 = OpTypeFunction %2
        op(5, 54), 2, 1, 0, 3,  // %1 = OpFunction
        op(2, 248), 4,          // OpLabel
        op(1, 253), op(1, 56),  // OpReturn, OpFunctionEnd
    });
    const auto module = CompileSPV(code, device);
    auto stand_in = std::make_shared<StandIn>();
    stand_in->device = device;
    stand_in->load = std::move(load);
    std::scoped_lock lock{module_hash_mutex};
    module_hashes[static_cast<VkShaderModule>(module)] = content;
    stand_ins[static_cast<VkShaderModule>(module)] = std::move(stand_in);
    return module;
}

bool IsStandIn(vk::ShaderModule module) {
    return FindStandIn(module) != nullptr;
}

vk::ShaderModule RealModule(vk::ShaderModule module) {
    const auto stand_in = FindStandIn(module);
    if (!stand_in) {
        return module;
    }
    std::call_once(stand_in->once, [&] {
        std::vector<u32> code;
        try {
            code = stand_in->load();
        } catch (const std::exception&) {
        }
        if (!code.empty()) {
            stand_in->real = CompileSPV(code, stand_in->device);
            return;
        }
        std::scoped_lock lock{module_hash_mutex};
        unreadable.insert(static_cast<VkShaderModule>(module));
        any_unreadable = true;
    });
    return stand_in->real;
}

bool IsUnreadable(vk::ShaderModule module) {
    if (!any_unreadable.load(std::memory_order_relaxed)) {
        return false;
    }
    std::scoped_lock lock{module_hash_mutex};
    return unreadable.contains(static_cast<VkShaderModule>(module));
}

void DestroyRealModules() {
    std::scoped_lock lock{module_hash_mutex};
    for (auto& [module, stand_in] : stand_ins) {
        if (stand_in->real) {
            stand_in->device.destroyShaderModule(stand_in->real);
        }
    }
    stand_ins.clear();
}

DriverStages::DriverStages(const vk::GraphicsPipelineCreateInfo& info_, Use use) : info{info_} {
    stages.assign(info_.pStages, info_.pStages + info_.stageCount);
    for (auto& stage : stages) {
        if (!IsStandIn(stage.module)) {
            continue;
        }
        stand_ins = true;
        if (use == Use::Restore) {
            stage.module = nullptr;
        } else if (const auto real = RealModule(stage.module)) {
            stage.module = real;
        } else {
            complete = false;
        }
    }
    info.pStages = stages.data();
}

} // namespace Vulkan
