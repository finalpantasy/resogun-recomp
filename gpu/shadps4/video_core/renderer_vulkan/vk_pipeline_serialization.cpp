// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <type_traits>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <string>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <fstream>
#include <map>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/hash.h"
#include "common/serdes.h"
#include "common/scope_exit.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "common/thread.h"
#include "resogun_overlay.h"
#include "resogun_toggles.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_amd_paths.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_permutation_alias.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
// resogun: 10 = relative VGPR access through a private array in programs with long select chains
// (VgprArrayPass); 12 = spilled SGPR reloads resolved per lane, v_writelane lowered in IR;
// 13 = implicit-LOD samples in divergent control flow take level 0 of single-level views.
static constexpr u32 ShaderBinaryVersion = 13u;
// resogun: 11 = image and sampler specializations without LOD fields (shader meta layout);
// 12 = resource list sizes measured from the game (Info layout).
static constexpr u32 ShaderMetaVersion = 14u;
// resogun: 7 = resource list sizes measured from the game (Info layout).
static constexpr u32 PipelineKeyVersion = 7u;
} // namespace Serialization

namespace Vulkan {

namespace {
// resogun: RESOGUN_AMD_PATHS_OFF=shaderext changes recompiled SPIR-V, so it gets its own shader
// binary cache version (distinct from every plain version bump).
u32 CurrentShaderBinaryVersion() {
    // resogun: RESOGUN_VGPR_ARRAY also changes recompiled SPIR-V (VgprArrayPass).
    return Serialization::ShaderBinaryVersion + (AmdPathsOff::Current().shaderext ? 32u : 0u) +
           Shader::Optimization::VgprArrayMode() * 64u +
           // resogun: pipeline libraries put non-fragment graphics resources in set 1.
           (Shader::Backend::SplitStageSets() ? 512u : 0u) +
           (Shader::MergeOneLayerArrays() ? 1024u : 0u) +
           // resogun: and number them apart from the fragment shader (Info::StageStart).
           (Shader::Backend::SplitStageSets() ? 2048u + 4096u : 0u) +
           Shader::Optimization::VgprArrayReduction() * 8192u;
}
} // namespace

namespace PipelineBinaryCache {
bool ValidKey(const Key& key) {
    return !key.empty() && key.size() <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
}
namespace {
// Version 1 holds the driver binaries; version 2 (resogun) their keys and content hashes, each
// binary being stored once in shared/ (StoreShared): one ~2 MB binary was in thousands of files.
std::vector<u8> EncodeVersion(const Key& global, const Key& pipeline, u64 graphics_hash,
                              const std::vector<Binary>& binaries, u32 version) {
    if (!ValidKey(global) || !ValidKey(pipeline) || binaries.empty() ||
        binaries.size() > MaxBinaries) {
        return {};
    }
    std::vector<u8> bytes;
    const auto append = [&](const auto& value) {
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    const auto blob = [&](const auto& data) {
        append(u32(data.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    };
    append(u32{0x31425047}); // GPB1, little-endian Windows/Linux cache format.
    append(version);
    append(graphics_hash);
    blob(global);
    blob(pipeline);
    append(u32(binaries.size()));
    for (const auto& binary : binaries) {
        const size_t data = version == 1 ? binary.data.size() : 0;
        if (!ValidKey(binary.key) || (version == 1 && binary.data.empty()) ||
            data > MaxFileSize || bytes.size() + binary.key.size() + data + 16 > MaxFileSize) {
            return {};
        }
        blob(binary.key);
        if (version == 1) {
            blob(binary.data);
        } else {
            append(u64{XXH3_64bits(binary.data.data(), binary.data.size())});
        }
    }
    append(u64{XXH3_64bits(bytes.data(), bytes.size())});
    return bytes;
}

struct Parsed {
    u32 version;
    u64 graphics_hash;
    Key global, pipeline;
    std::vector<Binary> binaries; ///< version 2: keys only
};

std::optional<Parsed> Parse(std::span<const u8> bytes) {
    if (bytes.size() < 8 || bytes.size() > MaxFileSize) {
        return std::nullopt;
    }
    u64 checksum;
    std::memcpy(&checksum, bytes.data() + bytes.size() - 8, 8);
    bytes = bytes.first(bytes.size() - 8);
    if (checksum != XXH3_64bits(bytes.data(), bytes.size())) {
        return std::nullopt;
    }
    size_t offset = 0;
    const auto read = [&](auto& value) {
        if (sizeof(value) > bytes.size() - offset) {
            return false;
        }
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        offset += sizeof(value);
        return true;
    };
    const auto blob = [&](auto& data, size_t limit) {
        u32 size;
        if (!read(size) || !size || size > limit || size > bytes.size() - offset) {
            return false;
        }
        data.assign(bytes.begin() + offset, bytes.begin() + offset + size);
        offset += size;
        return true;
    };
    Parsed parsed{};
    u32 magic, count;
    if (!read(magic) || magic != 0x31425047 || !read(parsed.version) ||
        (parsed.version != 1 && parsed.version != 2) || !read(parsed.graphics_hash) ||
        !blob(parsed.global, 32) || !blob(parsed.pipeline, 32) || !read(count) || !count ||
        count > MaxBinaries) {
        return std::nullopt;
    }
    parsed.binaries.resize(count);
    for (auto& binary : parsed.binaries) {
        if (!blob(binary.key, 32) || (parsed.version == 1 && !blob(binary.data, MaxFileSize)) ||
            (parsed.version == 2 && !read(binary.content))) {
            return std::nullopt;
        }
    }
    return offset == bytes.size() ? std::optional{std::move(parsed)} : std::nullopt;
}

std::optional<std::vector<u8>> ReadFile(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    if (!stream) {
        return std::nullopt;
    }
    const auto size = stream.tellg();
    if (size <= 0 || size > std::streamoff(MaxFileSize)) {
        return std::nullopt;
    }
    std::vector<u8> bytes(static_cast<size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
        return std::nullopt;
    }
    return bytes;
}
} // namespace

std::atomic<u64> shared_written{}, shared_reused{}, shared_bytes{};

std::vector<u8> Encode(const Key& global, const Key& pipeline, u64 graphics_hash,
                       const std::vector<Binary>& binaries) {
    return EncodeVersion(global, pipeline, graphics_hash, binaries, 1);
}
std::vector<u8> EncodeShared(const Key& global, const Key& pipeline, u64 graphics_hash,
                             const std::vector<Binary>& binaries) {
    return EncodeVersion(global, pipeline, graphics_hash, binaries, 2);
}
std::optional<std::vector<Binary>> Decode(std::span<const u8> bytes, const Key& global,
                                          const Key& pipeline, u64 graphics_hash) {
    if (!ValidKey(global) || !ValidKey(pipeline)) {
        return std::nullopt;
    }
    auto parsed = Parse(bytes);
    if (!parsed || parsed->graphics_hash != graphics_hash || parsed->global != global ||
        parsed->pipeline != pipeline) {
        return std::nullopt;
    }
    return std::move(parsed->binaries);
}
std::filesystem::path SharedPath(const std::filesystem::path& directory, const Key& global,
                                 const Key& binary, u64 content) {
    Key name = global;
    name.insert(name.end(), binary.begin(), binary.end());
    const auto* bytes = reinterpret_cast<const u8*>(&content);
    name.insert(name.end(), bytes, bytes + sizeof(content));
    return directory / "shared" /
           fmt::format("{:016x}.bin", XXH3_64bits(name.data(), name.size()));
}
bool Save(const std::filesystem::path& file, std::span<const u8> bytes) {
    if (bytes.empty() || bytes.size() > MaxFileSize) {
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) {
        return false;
    }
    // Unique siblings avoid concurrent writers truncating one another's temporary data.
    static std::atomic<u64> sequence{0};
    auto temp = file;
    temp += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "." + std::to_string(sequence++) + ".tmp";
    bool written = false;
    {
        std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
        if (stream) {
            stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            stream.flush();
            written = bool(stream);
            stream.close();
            written = written && !stream.fail();
        }
    }
    bool renamed = false;
    if (written) {
#ifdef _WIN32
        renamed = MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
        std::filesystem::rename(temp, file, error);
        renamed = !error;
#endif
    }
    if (!renamed) {
        std::filesystem::remove(temp, error);
    }
    return renamed;
}
std::optional<std::vector<Binary>> Load(const std::filesystem::path& file, const Key& global,
                                        const Key& pipeline, u64 graphics_hash) {
    const auto bytes = ReadFile(file);
    auto binaries = bytes ? Decode(*bytes, global, pipeline, graphics_hash) : std::nullopt;
    if (!binaries) {
        return std::nullopt;
    }
    // Version 2: each binary from its shared file, which holds it under its own key.
    for (auto& binary : *binaries) {
        if (!binary.data.empty()) {
            continue;
        }
        // Every pipeline of a driver names the same few large binaries (NVIDIA: one of 2 MB):
        // read once, or each restore read it again.
        static std::mutex large_mutex;
        static std::map<std::pair<std::string, u64>, std::shared_ptr<const Binary>> large;
        const auto path = SharedPath(file.parent_path(), global, binary.key, binary.content);
        const std::pair name{path.string(), binary.content};
        std::shared_ptr<const Binary> held;
        {
            std::scoped_lock lock{large_mutex};
            if (const auto it = large.find(name); it != large.end()) {
                held = it->second;
            }
        }
        if (held && held->key == binary.key) {
            binary.data = held->data;
            continue;
        }
        auto shared = Load(path, global, binary.key, 0);
        if (!shared || shared->size() != 1 || (*shared)[0].key != binary.key ||
            (*shared)[0].data.empty() ||
            XXH3_64bits((*shared)[0].data.data(), (*shared)[0].data.size()) != binary.content) {
            return std::nullopt;
        }
        binary.data = std::move((*shared)[0].data);
        if (binary.data.size() >= 1024 * 1024) {
            std::scoped_lock lock{large_mutex};
            if (large.size() < 8) {
                large.try_emplace(name, std::make_shared<const Binary>(binary));
            }
        }
    }
    return binaries;
}
// resogun: each binary is written once to shared/ (kept when it already reads back the same),
// then the pipeline file with the keys only.
bool StoreShared(const std::filesystem::path& file, const Key& global, const Key& pipeline,
                 u64 graphics_hash, const std::vector<Binary>& binaries) {
    for (const auto& binary : binaries) {
        const auto shared =
            SharedPath(file.parent_path(), global, binary.key,
                       XXH3_64bits(binary.data.data(), binary.data.size()));
        if (const auto existing = Load(shared, global, binary.key, 0);
            existing && existing->size() == 1 && (*existing)[0].data == binary.data) {
            ++shared_reused;
            Touch(shared);
            continue;
        }
        const auto encoded = Encode(global, binary.key, 0, {binary});
        if (!Save(shared, encoded)) {
            return false;
        }
        ++shared_written;
        shared_bytes += encoded.size();
    }
    return Save(file, EncodeShared(global, pipeline, graphics_hash, binaries));
}
bool Store(const std::filesystem::path& file, const Key& global, const Key& pipeline,
           u64 graphics_hash, const std::vector<Binary>& binaries) {
    if (ResogunToggle::Disabled(ResogunToggle::SharedBinaries)) {
        return Save(file, Encode(global, pipeline, graphics_hash, binaries));
    }
    return StoreShared(file, global, pipeline, graphics_hash, binaries);
}
std::pair<u64, s64> ConvertToShared(const std::filesystem::path& directory,
                                    const std::function<bool()>& stop) {
    u64 files = 0;
    s64 freed = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        if (stop && stop()) {
            break;
        }
        std::error_code status;
        if (it->path().extension() != ".bin" || !it->is_regular_file(status)) {
            continue;
        }
        const auto bytes = ReadFile(it->path());
        auto parsed = bytes ? Parse(*bytes) : std::nullopt;
        if (!parsed || parsed->version != 1) {
            continue;
        }
        const u64 shared_before = shared_bytes;
        if (!StoreShared(it->path(), parsed->global, parsed->pipeline, parsed->graphics_hash,
                         parsed->binaries)) {
            continue;
        }
        ++files;
        freed += s64(bytes->size()) - s64(std::filesystem::file_size(it->path(), status)) -
                 s64(shared_bytes - shared_before);
    }
    return {files, freed};
}
void Touch(const std::filesystem::path& file) {
    std::error_code error;
    const auto now = std::filesystem::file_time_type::clock::now();
    const auto time = std::filesystem::last_write_time(file, error);
    if (!error && now - time > std::chrono::minutes{10}) {
        std::filesystem::last_write_time(file, now, error);
    }
}
u32 KeepOnly(const std::filesystem::path& directory, const std::unordered_set<std::string>& names) {
    namespace fs = std::filesystem;
    std::unordered_set<std::string> shared;
    std::vector<fs::path> unused;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        std::error_code status;
        if (!it->is_regular_file(status)) {
            continue;
        }
        const auto name = it->path().filename().string();
        if (names.contains(name)) {
            const auto bytes = ReadFile(it->path());
            const auto parsed = bytes ? Parse(*bytes) : std::nullopt;
            if (!parsed) {
                return 0; // what it needs is not known
            }
            for (const auto& binary : parsed->binaries) {
                shared.insert(SharedPath(directory, parsed->global, binary.key, binary.content)
                                  .filename()
                                  .string());
            }
        } else if (it->path().extension() == ".tmp" ||
                   (it->path().extension() == ".bin" && it->path().stem().string().size() == 32)) {
            unused.push_back(it->path());
        }
    }
    if (error) {
        return 0;
    }
    for (fs::directory_iterator it(directory / "shared", error), end; !error && it != end;
         it.increment(error)) {
        if (!shared.contains(it->path().filename().string())) {
            unused.push_back(it->path());
        }
    }
    u32 removed = 0;
    for (const auto& path : unused) {
        std::error_code status;
        removed += fs::remove(path, status);
    }
    return removed;
}
std::pair<u64, u64> Prune(const std::filesystem::path& directory, const Key& global, u64 budget,
                          const std::function<bool()>& stop) {
    namespace fs = std::filesystem;
    struct Shared {
        u32 references = 0;
        u64 size = 0;
    };
    struct Entry {
        fs::file_time_type time;
        fs::path path;
        u64 size;
        bool foreign;
        std::vector<std::string> shared;
    };
    std::unordered_map<std::string, Shared> shared;
    std::vector<Entry> entries;
    std::vector<fs::path> temporary;
    u64 total = 0;
    // A pipeline file that could not be read (locked, or a read error) is skipped, not treated as
    // foreign; its shared references are then unknown, so no shared file counts as an orphan.
    bool unread = false;
    std::error_code error;
    for (fs::directory_iterator it(directory / "shared", error), end; !error && it != end;
         it.increment(error)) {
        std::error_code status;
        if (!it->is_regular_file(status)) {
            continue;
        }
        if (it->path().extension() == ".tmp") {
            temporary.push_back(it->path());
        } else if (it->path().extension() == ".bin") {
            // A size that cannot be read counts as 0 (file_size returns -1, which would wrap total).
            const u64 size = it->file_size(status);
            shared[it->path().filename().string()].size = status ? 0 : size;
            total += status ? 0 : size;
        }
    }
    error.clear();
    for (fs::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        if (stop && stop()) {
            return {};
        }
        std::error_code status;
        if (!it->is_regular_file(status)) {
            continue;
        }
        if (it->path().extension() == ".tmp") {
            temporary.push_back(it->path());
            continue;
        }
        if (it->path().extension() != ".bin") {
            continue;
        }
        const auto bytes = ReadFile(it->path());
        const auto time = it->last_write_time(status);
        const u64 size = status ? 0 : it->file_size(status);
        // Empty or oversized files are junk (foreign); any other failure to read is skipped.
        if (status || (!bytes && size != 0 && size <= MaxFileSize)) {
            unread = true;
            continue;
        }
        const auto parsed = bytes ? Parse(*bytes) : std::nullopt;
        Entry entry{time, it->path(), size, !parsed || parsed->global != global, {}};
        total += entry.size;
        if (parsed && parsed->version == 2) {
            for (const auto& binary : parsed->binaries) {
                auto name =
                    SharedPath(directory, parsed->global, binary.key, binary.content).filename().string();
                if (const auto found = shared.find(name); found != shared.end()) {
                    ++found->second.references;
                    entry.shared.push_back(std::move(name));
                }
            }
        }
        entries.push_back(std::move(entry));
    }
    // Writers put a shared file down before the pipeline file that names it, and Touch a shared
    // file they reuse, so anything used in the last hour may have a reference this scan missed.
    const auto recent = fs::file_time_type::clock::now() - std::chrono::hours{1};
    u64 removed = 0, freed = 0;
    const auto remove = [&](const fs::path& path, u64 size) {
        std::error_code status;
        const auto time = fs::last_write_time(path, status);
        if (status || time > recent || !fs::remove(path, status)) {
            return false;
        }
        ++removed;
        freed += size;
        total -= std::min(total, size);
        return true;
    };
    const auto remove_pipeline = [&](const Entry& entry) {
        if (!remove(entry.path, entry.size)) {
            return;
        }
        std::error_code status;
        fs::remove(fs::path{entry.path} += ".fp", status); // RESOGUN_BINARY_FINGERPRINT notes
        for (const auto& name : entry.shared) {
            auto& file = shared[name];
            if (--file.references == 0) {
                remove(directory / "shared" / name, file.size);
            }
        }
    };
    for (const auto& path : temporary) {
        remove(path, 0);
    }
    for (const auto& [name, file] : shared) {
        if (file.references == 0 && !unread) {
            remove(directory / "shared" / name, file.size);
        }
    }
    // Other drivers' files first, then the oldest.
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        return a.foreign != b.foreign ? a.foreign : a.time < b.time;
    });
    const bool over = budget && total > budget;
    for (const auto& entry : entries) {
        if (stop && stop()) {
            break;
        }
        if (!entry.foreign && (!over || total <= budget / 4 * 3)) {
            break;
        }
        remove_pipeline(entry);
    }
    return {removed, freed};
}
} // namespace PipelineBinaryCache

namespace {
std::atomic<u64> binary_hits{}, binary_misses{}, binary_rejected{}, binary_saved{}, binary_errors{};
std::atomic<u64> binary_rejected_handles{}, binary_rejected_create{}, binary_key_shared{};
std::atomic<u64> binary_rejected_from[3]{};
// Hits and rejections split by whether the pipeline has a binary over 1 MiB (NVIDIA gives some
// pipelines one of exactly 2 MiB), and RESOGUN_BINARY_SELFTEST's same-process restores.
std::atomic<u64> binary_hits_big{}, binary_rejected_big{}, selftest_ok{}, selftest_rejected{},
    selftest_rejected_big{};
bool HasBigBinary(const std::vector<PipelineBinaryCache::Binary>& binaries) {
    return std::ranges::any_of(binaries, [](const PipelineBinaryCache::Binary& b) { return b.data.size() > (1u << 20); });
}
// NVIDIA adds a ~2 MiB compression dictionary to some pipelines' binaries. Its key holds
// "NVDICT_" and is the same in every process while its contents differ from run to run (newer
// ones do not contain older ones), and a later process rejects most pipelines that use one, so
// those compile again on every load. The device turns the driver's internal cache off
// (vk_instance.cpp), which leaves fewer pipelines with a dictionary. Restores and captures are
// counted per dictionary (by content hash).
u64 DictionaryHash(const std::vector<PipelineBinaryCache::Binary>& binaries) {
    static constexpr std::string_view tag{"NVDICT_"};
    for (const auto& b : binaries) {
        const std::string_view key{reinterpret_cast<const char*>(b.key.data()), b.key.size()};
        if (key.find(tag) != std::string_view::npos) {
            return XXH3_64bits(b.data.data(), b.data.size());
        }
    }
    return 0;
}
struct DictionaryCounts {
    u64 hits = 0, rejected = 0, captured = 0;
};
std::mutex dictionary_mutex;
std::map<u64, DictionaryCounts> dictionary_counts;
void CountDictionary(u64 hash, u64 DictionaryCounts::* field) {
    if (!hash) {
        return;
    }
    std::scoped_lock lock{dictionary_mutex};
    ++(dictionary_counts[hash].*field);
}
bool SelftestEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("RESOGUN_BINARY_SELFTEST");
        return value && value[0] == '1';
    }();
    return enabled;
}
std::atomic<u64> binary_restore_ns{}, binary_compile_ns{};
std::atomic<u64> binary_restore_calls{}, binary_compile_calls{};
std::atomic<u64> binary_key_ns{}, binary_load_ns{}, binary_handles_ns{};
u64 ElapsedNs(std::chrono::steady_clock::time_point started) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - started).count());
}
// resogun: RESOGUN_PIPELINE_FINGERPRINT=1 (diagnostic). Each saved binary gets a .fp file with a
// hash of each part of the pipeline's create info; when a binary is rejected, the parts that hash
// differently now are printed, to find what changes between runs. Fields are hashed one by one
// (struct padding is not), and of the pNext chains the structures this renderer links.
constexpr std::array<const char*, 12> kFingerprintParts{
    "flags",         "shaders",      "specialization", "vertex input",
    "input assembly and tessellation", "viewport",     "rasterization", "multisample",
    "depth stencil", "color blend",  "dynamic states", "rendering formats"};
using Fingerprint = std::array<u64, kFingerprintParts.size()>;
bool FingerprintEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("RESOGUN_PIPELINE_FINGERPRINT");
        return value && value[0] == '1';
    }();
    return enabled;
}
struct FieldHash {
    std::vector<u8> bytes;
    template <typename T>
    void Add(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(T));
    }
    void AddBytes(const void* data, size_t size) {
        const auto* p = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), p, p + size);
    }
    void AddChain(const void* next) {
        for (auto* node = static_cast<const VkBaseInStructure*>(next); node; node = node->pNext) {
            Add(node->sType);
            switch (node->sType) {
            case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT:
                Add(reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(node)
                        ->provokingVertexMode);
                break;
            case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: {
                const auto* s = reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(node);
                Add(s->flags);
                Add(s->depthClipEnable);
                break;
            }
            case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT:
                Add(reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(node)
                        ->negativeOneToOne);
                break;
            case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO: {
                const auto* s = reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfo*>(node);
                Add(s->vertexBindingDivisorCount);
                AddBytes(s->pVertexBindingDivisors,
                         s->vertexBindingDivisorCount * sizeof(*s->pVertexBindingDivisors));
                break;
            }
            case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
                Add(reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(node)
                        ->requiredSubgroupSize);
                break;
            case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
                const auto* s = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(node);
                Add(s->viewMask);
                Add(s->colorAttachmentCount);
                AddBytes(s->pColorAttachmentFormats,
                         s->colorAttachmentCount * sizeof(*s->pColorAttachmentFormats));
                Add(s->depthAttachmentFormat);
                Add(s->stencilAttachmentFormat);
                break;
            }
            case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: {
                const auto* s = reinterpret_cast<const VkAttachmentSampleCountInfoAMD*>(node);
                Add(s->colorAttachmentCount);
                AddBytes(s->pColorAttachmentSamples,
                         s->colorAttachmentCount * sizeof(*s->pColorAttachmentSamples));
                Add(s->depthStencilAttachmentSamples);
                break;
            }
            default:
                break;
            }
        }
    }
    u64 Take() {
        const u64 hash = XXH3_64bits(bytes.data(), bytes.size());
        bytes.clear();
        return hash;
    }
};
Fingerprint MakeFingerprint(const vk::GraphicsPipelineCreateInfo& info) {
    Fingerprint out{};
    FieldHash h;
    h.Add(info.flags);
    out[0] = h.Take();
    for (u32 i = 0; i < info.stageCount; ++i) {
        const auto& stage = info.pStages[i];
        h.Add(stage.flags);
        h.Add(stage.stage);
        h.Add(Vulkan::ShaderModuleHash(stage.module));
        h.AddBytes(stage.pName, std::strlen(stage.pName));
        h.AddChain(stage.pNext);
    }
    out[1] = h.Take();
    for (u32 i = 0; i < info.stageCount; ++i) {
        if (const auto* spec = info.pStages[i].pSpecializationInfo) {
            h.Add(spec->mapEntryCount);
            for (u32 e = 0; e < spec->mapEntryCount; ++e) {
                h.Add(spec->pMapEntries[e].constantID);
                h.Add(spec->pMapEntries[e].offset);
                h.Add(u64(spec->pMapEntries[e].size));
            }
            h.AddBytes(spec->pData, spec->dataSize);
        }
    }
    out[2] = h.Take();
    if (const auto* s = info.pVertexInputState) {
        h.Add(s->flags);
        for (u32 i = 0; i < s->vertexBindingDescriptionCount; ++i) {
            h.Add(s->pVertexBindingDescriptions[i]);
        }
        for (u32 i = 0; i < s->vertexAttributeDescriptionCount; ++i) {
            h.Add(s->pVertexAttributeDescriptions[i]);
        }
        h.AddChain(s->pNext);
    }
    out[3] = h.Take();
    if (const auto* s = info.pInputAssemblyState) {
        h.Add(s->topology);
        h.Add(s->primitiveRestartEnable);
    }
    if (const auto* s = info.pTessellationState) {
        h.Add(s->patchControlPoints);
    }
    out[4] = h.Take();
    if (const auto* s = info.pViewportState) {
        h.Add(s->viewportCount);
        h.Add(s->scissorCount);
        h.AddChain(s->pNext);
    }
    out[5] = h.Take();
    if (const auto* s = info.pRasterizationState) {
        h.Add(s->depthClampEnable);
        h.Add(s->rasterizerDiscardEnable);
        h.Add(s->polygonMode);
        h.Add(s->cullMode);
        h.Add(s->frontFace);
        h.Add(s->depthBiasEnable);
        h.Add(s->depthBiasConstantFactor);
        h.Add(s->depthBiasClamp);
        h.Add(s->depthBiasSlopeFactor);
        h.Add(s->lineWidth);
        h.AddChain(s->pNext);
    }
    out[6] = h.Take();
    if (const auto* s = info.pMultisampleState) {
        h.Add(s->rasterizationSamples);
        h.Add(s->sampleShadingEnable);
        h.Add(s->minSampleShading);
        if (s->pSampleMask) {
            h.Add(s->pSampleMask[0]);
        }
        h.Add(s->alphaToCoverageEnable);
        h.Add(s->alphaToOneEnable);
    }
    out[7] = h.Take();
    if (const auto* s = info.pDepthStencilState) {
        h.Add(s->depthTestEnable);
        h.Add(s->depthWriteEnable);
        h.Add(s->depthCompareOp);
        h.Add(s->depthBoundsTestEnable);
        h.Add(s->stencilTestEnable);
        h.Add(s->front);
        h.Add(s->back);
        h.Add(s->minDepthBounds);
        h.Add(s->maxDepthBounds);
    }
    out[8] = h.Take();
    if (const auto* s = info.pColorBlendState) {
        h.Add(s->logicOpEnable);
        h.Add(s->logicOp);
        for (u32 i = 0; i < s->attachmentCount; ++i) {
            h.Add(s->pAttachments[i]);
        }
        h.Add(s->blendConstants);
    }
    out[9] = h.Take();
    if (const auto* s = info.pDynamicState) {
        h.AddBytes(s->pDynamicStates, s->dynamicStateCount * sizeof(*s->pDynamicStates));
    }
    out[10] = h.Take();
    h.AddChain(info.pNext);
    out[11] = h.Take();
    return out;
}
void StoreFingerprint(const std::filesystem::path& file, const Fingerprint& fingerprint) {
    std::ofstream out(file.string() + ".fp", std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(fingerprint.data()), sizeof(fingerprint));
}
void ReportFingerprint(const std::filesystem::path& file, const Fingerprint& now) {
    static std::atomic<u32> reported{};
    if (reported++ >= 40) {
        return;
    }
    Fingerprint saved{};
    std::ifstream in(file.string() + ".fp", std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(saved.data()), sizeof(saved))) {
        std::printf("Pipeline fingerprint: %s rejected, no fingerprint saved with it\n",
                    file.filename().string().c_str());
        return;
    }
    std::string parts;
    for (size_t i = 0; i < now.size(); ++i) {
        if (saved[i] != now[i]) {
            parts += parts.empty() ? "" : ", ";
            parts += kFingerprintParts[i];
        }
    }
    std::printf("Pipeline fingerprint: %s rejected; differs in: %s\n",
                file.filename().string().c_str(), parts.empty() ? "nothing hashed" : parts.c_str());
}
PipelineBinaryCache::Key BinaryKey(const vk::PipelineBinaryKeyKHR& key) {
    if (!key.keySize || key.keySize > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR) {
        return {};
    }
    return {key.key.begin(), key.key.begin() + key.keySize};
}

std::optional<std::vector<PipelineBinaryCache::Binary>> LoadLegacyBinary(
    const std::filesystem::path& directory, const std::string& name,
    const PipelineBinaryCache::Key& global, const PipelineBinaryCache::Key& pipeline) {
    using Index = std::unordered_multimap<std::string, std::pair<std::filesystem::path, u64>>;
    static std::mutex mutex;
    static std::map<std::filesystem::path, Index> indexes;
    std::vector<std::pair<std::filesystem::path, u64>> candidates;
    {
        std::scoped_lock lock{mutex};
        auto [it, inserted] = indexes.try_emplace(directory);
        if (inserted) {
            std::error_code error;
            for (std::filesystem::directory_iterator files(directory, error), end;
                 !error && files != end; files.increment(error)) {
                const auto stem = files->path().stem().string();
                if (files->path().extension() != ".bin" || stem.size() < 18 || stem[16] != '_') {
                    continue;
                }
                try {
                    size_t used = 0;
                    const auto hash = std::stoull(stem.substr(0, 16), &used, 16);
                    if (used == 16) {
                        it->second.emplace(stem.substr(17), std::pair{files->path(), hash});
                    }
                } catch (const std::exception&) {
                }
            }
        }
        const auto [first, last] = it->second.equal_range(name);
        for (auto entry = first; entry != last; ++entry) {
            candidates.push_back(entry->second);
        }
    }
    for (const auto& [file, hash] : candidates) {
        if (auto binaries = PipelineBinaryCache::Load(file, global, pipeline, hash)) {
            return binaries;
        }
    }
    return std::nullopt;
}
} // namespace

void ReportPipelineBinaryCache() {
    std::printf("Pipeline binaries over 1 MiB: %llu hits, %llu rejected",
                static_cast<unsigned long long>(binary_hits_big.load()),
                static_cast<unsigned long long>(binary_rejected_big.load()));
    if (SelftestEnabled()) {
        std::printf("; self-test restores: %llu ok, %llu rejected (%llu over 1 MiB)",
                    static_cast<unsigned long long>(selftest_ok.load()),
                    static_cast<unsigned long long>(selftest_rejected.load()),
                    static_cast<unsigned long long>(selftest_rejected_big.load()));
    }
    std::printf("\n");
    {
        std::scoped_lock lock{dictionary_mutex};
        std::string line;
        for (const auto& [hash, c] : dictionary_counts) {
            line += fmt::format(" {:04x}: {} hits, {} rejected, {} captured;", hash >> 48, c.hits,
                                c.rejected, c.captured);
        }
        if (!line.empty()) {
            std::printf("Pipeline binary dictionaries:%s\n", line.c_str());
        }
    }
    const auto hits = binary_hits.load();
    const auto misses = binary_misses.load();
    std::printf("Pipeline binary cache: %llu hits, %llu compiled, %llu rejected, %llu saved, "
                "%llu cache errors (restore %.3f ms, compile %.3f ms each)\n",
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                static_cast<unsigned long long>(binary_rejected.load()),
                static_cast<unsigned long long>(binary_saved.load()),
                static_cast<unsigned long long>(binary_errors.load()),
                binary_restore_ns.load() / 1e6 / std::max(u64{1}, binary_restore_calls.load()),
                binary_compile_ns.load() / 1e6 / std::max(u64{1}, binary_compile_calls.load()));
    std::printf("Pipeline binaries: %llu shared binaries written, %llu already shared\n",
                static_cast<unsigned long long>(PipelineBinaryCache::shared_written.load()),
                static_cast<unsigned long long>(PipelineBinaryCache::shared_reused.load()));
    std::printf("Pipeline binary rejections: %llu at binary creation, %llu at pipeline creation; "
                "%llu driver keys shared by different draw states\n",
                static_cast<unsigned long long>(binary_rejected_handles.load()),
                static_cast<unsigned long long>(binary_rejected_create.load()),
                static_cast<unsigned long long>(binary_key_shared.load()));
    std::printf("Pipeline binary rejections by file: %llu state-named, %llu driver-key-only, "
                "%llu legacy\n",
                static_cast<unsigned long long>(binary_rejected_from[0].load()),
                static_cast<unsigned long long>(binary_rejected_from[1].load()),
                static_cast<unsigned long long>(binary_rejected_from[2].load()));
}

vk::ResultValue<vk::UniquePipeline> BuildStoredLibrary(vk::Device device,
                                                       const vk::GraphicsPipelineCreateInfo& info,
                                                       const vk::PipelineBinaryKeyKHR& global_key,
                                                       const std::filesystem::path& file,
                                                       const PipelineBinaryCache::Key& id,
                                                       size_t* stored_bytes) {
    using namespace PipelineBinaryCache;
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    vk::PipelineCreateFlags2CreateInfoKHR flags{
        .pNext = info.pNext,
        .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                 vk::PipelineCreateFlagBits2::eCaptureDataKHR,
    };
    auto captured = info;
    captured.pNext = &flags;
    auto result = device.createGraphicsPipelineUnique(nullptr, captured);
    if (result.result != vk::Result::eSuccess) {
        return result;
    }
    VkReleaseCapturedPipelineDataInfoKHR release{
        VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR};
    release.pipeline = *result.value;
    std::vector<VkPipelineBinaryKHR> handles;
    SCOPE_EXIT {
        for (const auto handle : handles) {
            dispatch.vkDestroyPipelineBinaryKHR(device, handle, nullptr);
        }
        dispatch.vkReleaseCapturedPipelineDataKHR(device, &release, nullptr);
    };
    VkPipelineBinaryCreateInfoKHR binary_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
    binary_info.pipeline = *result.value;
    VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) != VK_SUCCESS ||
        !output.pipelineBinaryCount || output.pipelineBinaryCount > MaxBinaries) {
        return result;
    }
    std::vector<VkPipelineBinaryKHR> made(output.pipelineBinaryCount);
    output.pPipelineBinaries = made.data();
    if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) != VK_SUCCESS) {
        return result;
    }
    handles = std::move(made);
    std::vector<Binary> binaries;
    size_t total = 0;
    for (const auto handle : handles) {
        VkPipelineBinaryDataInfoKHR data_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
        data_info.pipelineBinary = handle;
        vk::PipelineBinaryKeyKHR binary_key;
        auto* raw_key = reinterpret_cast<VkPipelineBinaryKeyKHR*>(&binary_key);
        size_t size = 0;
        if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size, nullptr) !=
                VK_SUCCESS ||
            !size || size > MaxFileSize) {
            return result;
        }
        std::vector<u8> data(size);
        if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size, data.data()) !=
                VK_SUCCESS ||
            size > data.size()) {
            return result;
        }
        data.resize(size);
        total += size;
        binaries.push_back({BinaryKey(binary_key), std::move(data)});
    }
    // The driver gives every library the same ~2 MB binary: shared/ keeps one. Another thread may
    // be putting the same file in place, hence the second try.
    const auto global = BinaryKey(global_key);
    if ((StoreShared(file, global, id, 0, binaries) || StoreShared(file, global, id, 0, binaries)) &&
        stored_bytes) {
        *stored_bytes = total;
    }
    return result;
}

bool IsStoredLibraryIntact(const vk::PipelineBinaryKeyKHR& global_key,
                           const std::filesystem::path& file, const PipelineBinaryCache::Key& id) {
    return PipelineBinaryCache::Load(file, BinaryKey(global_key), id, 0).has_value();
}

vk::UniquePipeline RestoreStoredLibrary(vk::Device device,
                                        const vk::GraphicsPipelineCreateInfo& info,
                                        const vk::PipelineBinaryKeyKHR& global_key,
                                        const std::filesystem::path& file,
                                        const PipelineBinaryCache::Key& id) {
    using namespace PipelineBinaryCache;
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const auto binaries = Load(file, BinaryKey(global_key), id, 0);
    if (!binaries) {
        return {};
    }
    std::vector<VkPipelineBinaryKeyKHR> keys(binaries->size());
    std::vector<VkPipelineBinaryDataKHR> data(binaries->size());
    for (size_t i = 0; i < binaries->size(); ++i) {
        const auto& binary = (*binaries)[i];
        keys[i].sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR;
        keys[i].keySize = u32(binary.key.size());
        std::ranges::copy(binary.key, keys[i].key);
        data[i] = {binary.data.size(), const_cast<u8*>(binary.data.data())};
    }
    const VkPipelineBinaryKeysAndDataKHR stored{u32(keys.size()), keys.data(), data.data()};
    VkPipelineBinaryCreateInfoKHR binary_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
    binary_info.pKeysAndDataInfo = &stored;
    std::vector<VkPipelineBinaryKHR> handles(keys.size());
    VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    output.pipelineBinaryCount = u32(handles.size());
    output.pPipelineBinaries = handles.data();
    const auto made = dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output);
    SCOPE_EXIT {
        for (const auto handle : handles) {
            if (handle) {
                dispatch.vkDestroyPipelineBinaryKHR(device, handle, nullptr);
            }
        }
    };
    if (made != VK_SUCCESS) {
        return {};
    }
    const vk::PipelineCreateFlags2CreateInfoKHR plain{
        .pNext = info.pNext,
        .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)},
    };
    VkPipelineBinaryInfoKHR restored{VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR};
    restored.pNext = &plain;
    restored.binaryCount = u32(handles.size());
    restored.pPipelineBinaries = handles.data();
    // The binaries replace the shader code (VUID-VkPipelineShaderStageCreateInfo-stage-06845); a
    // driver that asks for it all the same gets it, from then on at once.
    static std::atomic<bool> wants_code{false};
    for (bool with_code = wants_code.load();; with_code = true) {
        const DriverStages stages{info, with_code ? DriverStages::Use::Compile
                                                  : DriverStages::Use::Restore};
        if (!stages.complete) {
            return {};
        }
        auto restored_info = stages.info;
        restored_info.pNext = &restored;
        auto result = device.createGraphicsPipelineUnique(nullptr, restored_info);
        if (result.result == vk::Result::eSuccess) {
            if (with_code && stages.stand_ins && !wants_code.exchange(true)) {
                std::printf("Pipeline parts: this driver restores them only with their shader code\n");
            }
            return std::move(result.value);
        }
        if (with_code || !stages.stand_ins) {
            return {};
        }
    }
}

thread_local bool g_resogun_background_compile = false;
thread_local bool g_resogun_restore_only = false;

vk::ResultValue<vk::UniquePipeline> CreateCachedGraphicsPipeline(
    vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& given,
    const GraphicsPipelineKey& key, const vk::PipelineBinaryKeyKHR& global_key,
    const std::filesystem::path& directory, bool restore_only) {
    using namespace PipelineBinaryCache;
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const bool enabled = global_key.keySize && EmulatorSettings.IsPipelineCacheEnabled();
    const auto compile_required = [] {
        return vk::ResultValue<vk::UniquePipeline>{vk::Result::ePipelineCompileRequired,
                                                   vk::UniquePipeline{}};
    };
    if (restore_only && (!enabled || std::any_of(given.pStages, given.pStages + given.stageCount,
                                                 [](const auto& s) { return IsStandIn(s.module); }))) {
        // The driver names a whole pipeline by its shader code. Stand-ins are used only where whole
        // pipelines are not stored (PipelineCache::StandInsAllowed), so nothing is missed.
        return compile_required();
    }
    const DriverStages stages{given, DriverStages::Use::Compile};
    if (!stages.complete) {
        return {vk::Result::eErrorUnknown, vk::UniquePipeline{}};
    }
    const auto& info = stages.info;
    const auto create = [&](vk::PipelineCache used_cache, const auto& used_info, bool restored) {
        const auto started = std::chrono::steady_clock::now();
        auto result = device.createGraphicsPipelineUnique(used_cache, used_info);
        const auto ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
        extern std::atomic<u64> g_resogun_pipeline_driver_ns;
        if (!g_resogun_background_compile) {
            g_resogun_pipeline_driver_ns += ns;
        }
        if (BuildLogEnabled()) {
            std::string stages;
            for (u32 i = 0; i < info.stageCount; ++i) {
                stages += fmt::format(" {} {:016x}", FindGuestName(info.pStages[i].module),
                                      ShaderModuleHash(info.pStages[i].module));
            }
            std::printf("Pipeline build: at %.2f s, %.1f ms, graphics%s,%s\n", BuildLogSeconds(),
                        ns / 1e6, g_resogun_background_compile ? " background" : "",
                        stages.c_str());
        }
        if (enabled) {
            (restored ? binary_restore_ns : binary_compile_ns) += ns;
            ++(restored ? binary_restore_calls : binary_compile_calls);
        }
        return result;
    };
    if (!enabled) {
        return create(cache, info, false);
    }
    SCOPE_EXIT {
        const auto count = binary_hits.load() + binary_misses.load();
        if (count && count % 128 == 0) {
            ReportPipelineBinaryCache();
        }
    };
    const auto global = BinaryKey(global_key);
    vk::PipelineCreateFlags2CreateInfoKHR flags{
        .pNext = info.pNext,
        .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                 vk::PipelineCreateFlagBits2::eCaptureDataKHR,
    };
    auto captured_info = info;
    captured_info.pNext = &flags;
    vk::PipelineCreateInfoKHR key_info{.pNext = &captured_info};
    vk::PipelineBinaryKeyKHR pipeline_key;
    const auto key_started = std::chrono::steady_clock::now();
    const auto key_result = device.getPipelineKeyKHR(&key_info, &pipeline_key);
    binary_key_ns += ElapsedNs(key_started);
    if (key_result != vk::Result::eSuccess ||
        !ValidKey(global) || !ValidKey(BinaryKey(pipeline_key))) {
        if (restore_only) {
            return compile_required();
        }
        ++binary_errors;
        ++binary_misses;
        return create(cache, info, false);
    }
    const auto pipeline_id = BinaryKey(pipeline_key);
    std::string name;
    for (const auto byte : pipeline_id) {
        name += fmt::format("{:02x}", byte);
    }
    // resogun: NVIDIA gives pipelines that differ in draw state (such as a squaring pass's blend)
    // the same driver key, and restoring one's binaries for the other returns
    // VK_PIPELINE_COMPILE_REQUIRED. The two then overwrote one file every run and both compiled
    // again. The file is named by the driver key and a hash of the emulator key and blend state;
    // the binaries stay shared through shared/. A file under the older driver-key-only name is
    // still tried once.
    u64 state = XXH3_64bits(&key, sizeof(key));
    if (const auto* blend = info.pColorBlendState) {
        state = XXH3_64bits_withSeed(blend->pAttachments,
                                     blend->attachmentCount * sizeof(*blend->pAttachments),
                                     state ^ (u64(blend->logicOpEnable) << 32 | u64(blend->logicOp)));
    }
    {
        static std::mutex seen_mutex;
        static std::unordered_map<std::string, u64> seen;
        std::scoped_lock lock{seen_mutex};
        if (const auto [it, inserted] = seen.try_emplace(name, state); !inserted && it->second != state) {
            ++binary_key_shared;
        }
    }
    const auto file = directory / fmt::format("{}-{:016x}.bin", name, state);
    const auto old_file = directory / (name + ".bin");
    std::vector<VkPipelineBinaryKHR> handles;
    const auto destroy = [&] {
        for (auto handle : handles) {
            if (handle) {
                dispatch.vkDestroyPipelineBinaryKHR(device, handle, nullptr);
            }
        }
        handles.clear();
    };
    SCOPE_EXIT { destroy(); };
    // Creates the pipeline from binaries; nullopt when the driver refuses the binaries themselves.
    const auto restore = [&](const std::vector<Binary>& binaries, VkResult& handles_result)
        -> std::optional<vk::ResultValue<vk::UniquePipeline>> {
        std::vector<VkPipelineBinaryKeyKHR> keys(binaries.size());
        std::vector<VkPipelineBinaryDataKHR> data(binaries.size());
        for (size_t i = 0; i < binaries.size(); ++i) {
            keys[i].sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR;
            keys[i].keySize = u32(binaries[i].key.size());
            std::ranges::copy(binaries[i].key, keys[i].key);
            data[i] = {binaries[i].data.size(), const_cast<u8*>(binaries[i].data.data())};
        }
        VkPipelineBinaryKeysAndDataKHR stored{u32(keys.size()), keys.data(), data.data()};
        VkPipelineBinaryCreateInfoKHR binary_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
        binary_info.pKeysAndDataInfo = &stored;
        destroy();
        handles.resize(keys.size());
        VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
        output.pipelineBinaryCount = u32(handles.size());
        output.pPipelineBinaries = handles.data();
        const auto handles_started = std::chrono::steady_clock::now();
        handles_result = dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output);
        binary_handles_ns += ElapsedNs(handles_started);
        if (handles_result != VK_SUCCESS) {
            return std::nullopt;
        }
        VkPipelineBinaryInfoKHR restored{VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR};
        // CAPTURE_DATA is only for compilation, never for binary-backed creation.
        vk::PipelineCreateFlags2CreateInfoKHR plain{
            .pNext = info.pNext,
            .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)},
        };
        restored.pNext = &plain;
        restored.binaryCount = u32(handles.size());
        restored.pPipelineBinaries = handles.data();
        auto restored_info = info;
        restored_info.pNext = &restored;
        return create(nullptr, restored_info, true);
    };
    try {
        const auto load_started = std::chrono::steady_clock::now();
        int source = 0; // the state-named file, the driver-key-only file, a legacy file
        auto binaries = Load(file, global, pipeline_id, 0);
        if (!binaries) {
            source = 1;
            binaries = Load(old_file, global, pipeline_id, 0);
            if (!binaries) {
                source = 2;
                binaries = LoadLegacyBinary(directory, name, global, pipeline_id);
            }
            if (binaries) {
                Store(file, global, pipeline_id, 0, *binaries);
            }
        }
        binary_load_ns += ElapsedNs(load_started);
        if (binaries) {
            VkResult handles_result = VK_SUCCESS;
            if (auto restored = restore(*binaries, handles_result)) {
                auto& result = *restored;
                if (result.result == vk::Result::eSuccess) {
                    ++binary_hits;
                    if (source == 0) {
                        Touch(file);
                    }
                    if (HasBigBinary(*binaries)) ++binary_hits_big;
                    CountDictionary(DictionaryHash(*binaries), &DictionaryCounts::hits);
                    return std::move(result);
                }
                ++binary_rejected_create;
                if (HasBigBinary(*binaries)) ++binary_rejected_big;
                CountDictionary(DictionaryHash(*binaries), &DictionaryCounts::rejected);
                ++binary_rejected_from[source];
                if (source == 0 && FingerprintEnabled()) {
                    ReportFingerprint(file, MakeFingerprint(info));
                }
                if (binary_rejected_create.load() <= 12) {
                    std::string sizes;
                    for (const auto& b : *binaries) {
                        sizes += fmt::format(" {}", b.data.size());
                    }
                    u32 stage_mask = 0;
                    for (u32 i = 0; i < info.stageCount; ++i) {
                        stage_mask |= u32(info.pStages[i].stage);
                    }
                    std::printf("Pipeline binary rejected at pipeline creation: %s (%zu binaries:%s; "
                                "stages %#x; %s)\n",
                                vk::to_string(result.result).c_str(), handles.size(),
                                sizes.c_str(), stage_mask, file.filename().string().c_str());
                }
            } else {
                ++binary_rejected_handles;
                if (binary_rejected_handles.load() <= 6) {
                    std::printf("Pipeline binary rejected at binary creation: %d (%zu binaries)\n",
                                int(handles_result), handles.size());
                }
            }
            ++binary_rejected;
            destroy();
        }
    } catch (const std::exception&) {
        ++binary_errors;
        destroy();
    }
    if (restore_only) {
        return compile_required();
    }
    ++binary_misses;
    flags.flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                  vk::PipelineCreateFlagBits2::eCaptureDataKHR;
    const auto compile_started = std::chrono::steady_clock::now();
    auto result = create(nullptr, captured_info, false);
    const double compile_ms = ElapsedNs(compile_started) / 1e6;
    if (result.result != vk::Result::eSuccess) {
        ++binary_errors;
        return create(cache, info, false);
    }
    VkReleaseCapturedPipelineDataInfoKHR release{
        VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR};
    release.pipeline = *result.value;
    SCOPE_EXIT {
        if (dispatch.vkReleaseCapturedPipelineDataKHR(device, &release, nullptr) != VK_SUCCESS) {
            ++binary_errors;
        }
    };
    try {
        VkPipelineBinaryCreateInfoKHR binary_info{
            VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
        binary_info.pipeline = *result.value;
        VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
                VK_SUCCESS ||
            !output.pipelineBinaryCount || output.pipelineBinaryCount > MaxBinaries) {
            ++binary_errors;
            return result;
        }
        handles.resize(output.pipelineBinaryCount);
        output.pPipelineBinaries = handles.data();
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
            VK_SUCCESS) {
            ++binary_errors;
            return result;
        }
        std::vector<Binary> binaries;
        size_t total_size = 0;
        for (const auto handle : handles) {
            VkPipelineBinaryDataInfoKHR data_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
            data_info.pipelineBinary = handle;
            vk::PipelineBinaryKeyKHR binary_key;
            size_t size = 0;
            auto* raw_key = reinterpret_cast<VkPipelineBinaryKeyKHR*>(&binary_key);
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size, nullptr) !=
                    VK_SUCCESS ||
                !size || size > MaxFileSize || total_size + size > MaxFileSize ||
                !ValidKey(BinaryKey(binary_key))) {
                ++binary_errors;
                return result;
            }
            total_size += size;
            Binary binary{BinaryKey(binary_key), std::vector<u8>(size)};
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size,
                                                    binary.data.data()) != VK_SUCCESS ||
                size > binary.data.size()) {
                ++binary_errors;
                return result;
            }
            binary.key = BinaryKey(binary_key);
            binary.data.resize(size);
            binaries.push_back(std::move(binary));
        }
        CountDictionary(DictionaryHash(binaries), &DictionaryCounts::captured);
        // resogun: a compile this long stalls a load when the GPU thread waits for it.
        // RESOGUN_PIPELINE_SLOW_MS lowers the threshold (0 logs every compile).
        static const double slow_ms = [] {
            const char* const env = std::getenv("RESOGUN_PIPELINE_SLOW_MS");
            return env ? std::atof(env) : 1000.0;
        }();
        if (compile_ms >= slow_ms) {
            std::printf("Pipeline slow compile: %.0f ms, %s, dictionary %s, stages %016zx %016zx %016zx\n",
                        compile_ms, file.filename().string().c_str(),
                        DictionaryHash(binaries) ? "yes" : "no", key.stage_hashes[0],
                        key.stage_hashes[1], key.stage_hashes[MaxShaderStages - 1]);
        }
        if (SelftestEnabled()) {
            VkResult handles_result = VK_SUCCESS;
            const auto again = restore(binaries, handles_result);
            if (again && again->result == vk::Result::eSuccess) {
                ++selftest_ok;
            } else {
                ++selftest_rejected;
                if (HasBigBinary(binaries)) ++selftest_rejected_big;
                if (selftest_rejected.load() <= 8) {
                    std::printf("Pipeline binary self-test: rejected (%s), %zu binaries of",
                                again ? vk::to_string(again->result).c_str() : "at binary creation",
                                binaries.size());
                    for (const auto& b : binaries) std::printf(" %zu", b.data.size());
                    std::printf(" bytes\n");
                }
            }
            destroy();
        }
        if (Store(file, global, pipeline_id, 0, binaries)) {
            ++binary_saved;
            if (FingerprintEnabled()) {
                StoreFingerprint(file, MakeFingerprint(info));
            }
        } else {
            ++binary_errors;
        }
    } catch (const std::exception&) {
        ++binary_errors;
    }
    return result;
}

// resogun: RESOGUN_PARALLEL_WARMUP=1. The cache store is still read and the shader modules created in
// order on the calling thread (program_cache and its permutation checks are not thread-safe);
// only the pipeline objects, the slow part, are built here. The runtime compiler builds
// pipelines on worker threads the same way (vk_pipeline_cache.cpp).
struct PipelineCache::WarmupPool {
    explicit WarmupPool(u32 count, bool low_priority = false) {
        for (u32 i = 0; i < count; ++i) {
            threads.emplace_back([this, low_priority] {
                if (low_priority) {
                    Common::SetCurrentThreadName("ShaderWarmup");
                    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                }
                Run();
            });
        }
    }
    ~WarmupPool() {
        {
            std::scoped_lock lock{mutex};
            jobs.clear(); // only the running ones finish
            closing = true;
        }
        cv.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    }
    void Push(std::function<bool()> job) {
        {
            std::scoped_lock lock{mutex};
            jobs.push_back(std::move(job));
        }
        cv.notify_one();
    }
    /// Waits for every job; `tick` runs on this thread meanwhile (the loading screen).
    void Wait(const std::function<void()>& tick) {
        std::unique_lock lock{mutex};
        while (!jobs.empty() || running) {
            idle.wait_for(lock, std::chrono::milliseconds(50));
            lock.unlock();
            tick();
            lock.lock();
        }
    }
    /// Drops the queued jobs and waits for the running ones; the threads stay parked.
    void Drain() {
        std::unique_lock lock{mutex};
        jobs.clear();
        idle.wait(lock, [this] { return running == 0; });
    }
    bool Idle() {
        std::scoped_lock lock{mutex};
        return jobs.empty() && !running;
    }
    static u32 Threads() {
        const char* env = std::getenv("RESOGUN_PARALLEL_WARMUP");
        if (!env || !*env || *env == '0') {
            return 0;
        }
        const u32 cores = std::max(1u, std::thread::hardware_concurrency());
        return std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 6u);
    }

    std::atomic<u32> built{0};
    std::atomic<u32> failed{0};

private:
    void Run() {
        std::unique_lock lock{mutex};
        while (true) {
            cv.wait(lock, [this] { return closing || !jobs.empty(); });
            if (jobs.empty()) {
                return;
            }
            auto job = std::move(jobs.front());
            jobs.pop_front();
            ++running;
            lock.unlock();
            bool ok = false;
            try {
                ok = job();
            } catch (const std::exception& e) {
                LOG_ERROR(Render_Vulkan, "resogun: warm-up pipeline failed: {}", e.what());
            } catch (...) {
                LOG_ERROR(Render_Vulkan, "resogun: warm-up pipeline failed");
            }
            (ok ? built : failed).fetch_add(1, std::memory_order_relaxed);
            lock.lock();
            --running;
            idle.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable cv, idle;
    std::deque<std::function<bool()>> jobs;
    std::vector<std::thread> threads;
    u32 running = 0;
    bool closing = false;
};

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx, u64 content) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(CurrentShaderBinaryVersion());

    meta.Write(perm_hash);
    meta.Write(perm_idx);
    meta.Write(content); // Program::Module::content, 0 when unknown

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64* content = nullptr) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != CurrentShaderBinaryVersion()) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);
    u64 saved_content{};
    meta.Read(saved_content);
    if (content) {
        *content = saved_content;
    }

    spec.Deserialize(ar);
    info.Deserialize(ar);

    fetch_shader_data = spec.fetch_shader_data;
    return (info.sw_stage != Shader::SwStage::Vertex &&
            info.sw_stage != Shader::SwStage::Fragment) ||
           Shader::AgreeOnStrides(info);
}

/// Whether a loaded translation is the one its meta was written for. A prepared one can stand for
/// several permutations (PipelineCache::AddPrepared), so its file may have been written anew.
/// `content` is 0 for patched shaders and in stores of older versions.
bool IsSavedContent(const std::vector<u32>& spv, u64 content) {
    return !content || XXH3_64bits(spv.data(), spv.size() * sizeof(u32)) == content;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    if (warmup_pool) {
        // The slot stays null until WarmUp moves the built pipeline in (the map may rehash).
        warmup_pool->Push([this, key = compute_key, info = sel.infos[0], module = sel.modules[0],
                           sdata]() mutable {
            auto pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap,
                                                              profile, *pipeline_cache, key, *info,
                                                              module, sdata, true);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_compute.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key,
                                                       *sel.infos[0], sel.modules[0], sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    sel.graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    ASSERT(is_new);

    if (warmup_pool) {
        warmup_pool->Push([this, key = sel.graphics_key, infos = sel.infos,
                           runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                           modules = sel.modules, sdata]() mutable {
            auto pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, key, *pipeline_cache, infos,
                runtime_infos, fetch, modules, sdata, true);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_graphics.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    u64 content{};
    if (!LoadShaderMeta(ar, program->info, sel.fetch_shader, spec, perm_idx, &content)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty() || !IsSavedContent(spv, content)) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module ? it->module : CompileSPV(spv, instance.GetDevice());
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;

    return true;
}

u32 SavedShaderVersion() {
    return Serialization::ShaderMetaVersion << 16 | Serialization::ShaderBinaryVersion;
}

bool PipelineCache::CheckCacheProfile() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return false;
    }

    Storage::DataBase::Instance().Open();

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return false;
    }
    if (profile_data.size() != sizeof(Shader::Profile)) {
        LOG_WARNING(Render, "Pipeline cache profile has unexpected size ({} != {})",
                    profile_data.size(), sizeof(Shader::Profile));
    }
    Shader::Profile cached_profile{};
    if (profile_data.size() == sizeof(Shader::Profile)) {
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
    }
    if (profile_data.size() != sizeof(Shader::Profile) || cached_profile != profile) {
        // resogun: upstream closed the cache for the session here, so it was never rewritten
        // and every later session compiled every shader again (stutters on each new area).
        // Start a fresh cache for this build and GPU instead.
        LOG_WARNING(Render, "Pipeline cache isn't compatible with current system: rebuilding it");
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return false;
    }
    return true;
}

void PipelineCache::WarmUp(const std::function<void(u32, u32)>& progress) {
    if (!CheckCacheProfile()) {
        return;
    }

    u32 num_pipelines{};
    u32 num_total_pipelines{};
    const u32 expected =
        u32(Storage::DataBase::Instance().CountBlobs(Storage::BlobType::PipelineKey));
    const auto started = std::chrono::steady_clock::now();
    const u32 warmup_threads = WarmupPool::Threads();
    std::unique_ptr<WarmupPool> pool;
    if (warmup_threads) {
        pool = std::make_unique<WarmupPool>(warmup_threads);
        warmup_pool = pool.get();
    }
    // In parallel mode the screen follows the pipelines built, not the ones read.
    const auto report = [&] {
        if (progress) {
            const u32 done = pool ? pool->built + pool->failed : num_total_pipelines;
            progress(done, std::max(expected, num_total_pipelines));
        }
    };

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            report();

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar);
            } else {
                result = LoadGraphicsPipeline(ar);
            }

            if (result) {
                ++num_pipelines;
            }
        });

    if (pool) {
        pool->Wait(report);
        warmup_pool = nullptr;
        // Every slot was reserved by the loaders; the ones whose build failed stay out.
        for (auto& [key, pipeline] : warmup_graphics) {
            graphics_pipelines[key] = std::move(pipeline);
        }
        for (auto& [key, pipeline] : warmup_compute) {
            compute_pipelines[key] = std::move(pipeline);
        }
        for (auto it = graphics_pipelines.begin(); it != graphics_pipelines.end();) {
            it = it->second ? std::next(it) : graphics_pipelines.erase(it);
        }
        for (auto it = compute_pipelines.begin(); it != compute_pipelines.end();) {
            it = it->second ? std::next(it) : compute_pipelines.erase(it);
        }
        num_pipelines -= pool->failed;
        warmup_graphics.clear();
        warmup_compute.clear();
        pool.reset();
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s (%u threads)\n", num_pipelines,
                num_total_pipelines,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                warmup_threads);
    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    ReportPipelineBinaryCache();
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::StartOnDemand() {
    const bool compatible = CheckCacheProfile();
    auto& db = Storage::DataBase::Instance();
    // resogun: compiled shaders are reused from disk (RESOGUN_DISK_SHADERS=0 turns it off).
    const bool disk_on = EmulatorSettingsImpl::Flag("RESOGUN_DISK_SHADERS", true) &&
                         !ResogunToggle::Disabled(ResogunToggle::DiskShaders);
    if (db.IsOpened() && db.ConcurrentReads() && !disk_on) {
        // This session numbers permutations by first use again: the store is rebuilt at the
        // next start with the bit on.
        db.Save(Storage::BlobType::ShaderProfile, "disk_shaders", std::vector<u8>{0});
    } else if (db.IsOpened() && db.ConcurrentReads()) {
        std::vector<u8> marker;
        if (compatible) {
            db.Load(Storage::BlobType::ShaderProfile, "disk_shaders", marker);
        }
        if (marker != std::vector<u8>{1}) {
            // Earlier on-demand sessions numbered permutations by first use and overwrote the
            // files by name, so a name may hold another session's shader: rebuilt once.
            db.Clear();
            std::vector<u8> profile_data(sizeof(profile));
            std::memcpy(profile_data.data(), &profile, sizeof(profile));
            db.Save(Storage::BlobType::ShaderProfile, "profile", std::move(profile_data));
            db.Save(Storage::BlobType::ShaderProfile, "disk_shaders", std::vector<u8>{1});
            std::printf("Pipeline startup: shader store rebuilt for on-demand reads\n");
        } else {
            IndexDiskShaders();
            // resogun: the shader cache is read into memory at start (RESOGUN_SHADER_PREFETCH=0 turns it off).
            if (EmulatorSettingsImpl::Flag("RESOGUN_SHADER_PREFETCH", true)) {
                StartDiskPrefetch();
            }
        }
        disk_shaders = true;
    }
    db.FinishPreload();
    StartBinaryConversion();
    size_t permutations = 0;
    for (const auto& [hash, indices] : disk_permutations) {
        permutations += indices.size();
    }
    std::printf("Pipeline startup: on demand, no bulk warm-up (%zu saved programs, %zu "
                "permutations)\n",
                disk_permutations.size(), permutations);
}

bool PipelineCache::DiskShadersActive() const {
    return disk_shaders && !ResogunToggle::Disabled(ResogunToggle::DiskShaders);
}

// resogun: the store loads this many permutations of a program.
static constexpr size_t MaxSavedPermutations = 64;

void PipelineCache::IndexDiskShaders() {
    auto& db = Storage::DataBase::Instance();
    for (const auto& name : db.ListBlobs(Storage::BlobType::ShaderBinary)) {
        const auto sep = name.rfind('_');
        if (sep == std::string::npos) {
            continue;
        }
        const u64 hash = std::strtoull(name.substr(0, sep).c_str(), nullptr, 16);
        const auto idx = std::strtoul(name.c_str() + sep + 1, nullptr, 10);
        if (hash && idx < MaxSavedPermutations) {
            disk_permutations[hash].push_back(u32(idx));
        }
    }
    for (auto& [hash, indices] : disk_permutations) {
        std::ranges::sort(indices);
    }
    for (auto& name : db.ListBlobs(Storage::BlobType::PipelineKey)) {
        disk_pipeline_keys.insert(std::move(name));
    }
}

// resogun: the saved metas of one program, read off the GPU thread (DiskPrefetch) or on it. The
// SPIR-V is read only when a permutation is first used (CreateDiskModule): the driver keeps a copy
// of every module, so creating them all at load held about 0.8 GB for shaders never drawn.
struct DiskBlob {
    u32 idx;
    std::vector<u8> meta;
};

// With spv_bytes, the SPIR-V files are also read once (and dropped) so the OS file cache holds them.
static std::vector<DiskBlob> ReadDiskProgram(u64 hash, const std::vector<u32>& indices,
                                             u64* spv_bytes = nullptr) {
    auto& db = Storage::DataBase::Instance();
    std::vector<DiskBlob> blobs;
    for (const u32 idx : indices) {
        DiskBlob blob{idx};
        db.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", HashCombine(hash, u64{idx})),
                blob.meta);
        if (spv_bytes) {
            std::vector<u32> spv;
            db.Load(Storage::BlobType::ShaderBinary, fmt::format("{:#018x}_{}", hash, idx), spv);
            *spv_bytes += spv.size() * sizeof(u32);
        }
        if (!blob.meta.empty()) {
            blobs.push_back(std::move(blob));
        }
    }
    return blobs;
}

// resogun: one low-priority thread reads every saved program at startup, so the GPU thread only
// deserializes and creates the modules. A program the GPU thread needs first is claimed and read
// there instead. Programs are kept in memory up to RESOGUN_SHADER_PREFETCH_MB (default 64); past
// that they are only read once, so the GPU thread's read comes from the OS file cache (a golf
// cache held 544 MB of SPIR-V, most of it for scenes not yet visited).
struct PipelineCache::DiskPrefetch {
    std::mutex mutex;
    std::unordered_map<u64, std::vector<DiskBlob>> ready;
    std::unordered_set<u64> claimed;
    std::jthread thread;
};

void PipelineCache::StartDiskPrefetch() {
    std::vector<std::pair<u64, std::vector<u32>>> work(disk_permutations.begin(),
                                                       disk_permutations.end());
    if (work.empty()) {
        return;
    }
    disk_prefetch = new DiskPrefetch;
    const auto prepared =
        Common::FS::GetShaderCachePath(Common::ElfInfo::Instance().GameSerial()) / "prepared";
    disk_prefetch->thread = std::jthread{[prefetch = disk_prefetch, work = std::move(work),
                                          prepared,
                                          with_code = !StandInsAllowed()](std::stop_token stop) {
        Common::SetCurrentThreadName("resogun:ShaderPrefetch");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        const auto started = std::chrono::steady_clock::now();
        const u32 total = u32(work.size());
        u32 done = 0;
        u64 programs = 0, bytes = 0, warmed = 0, warmed_bytes = 0;
        u64 budget = 64ull << 20;
        if (const char* mb = std::getenv("RESOGUN_SHADER_PREFETCH_MB")) {
            budget = std::strtoull(mb, nullptr, 10) << 20;
        }
        for (const auto& [hash, indices] : work) {
            if (stop.stop_requested()) {
                ResogunOverlay::SetShaderPrefetch(0, 0);
                return;
            }
            ResogunOverlay::SetShaderPrefetch(done++, total);
            {
                std::scoped_lock lock{prefetch->mutex};
                if (prefetch->claimed.contains(hash)) {
                    continue;
                }
            }
            u64 spv_bytes = 0;
            auto blobs = ReadDiskProgram(hash, indices, with_code ? &spv_bytes : nullptr);
            warmed_bytes += spv_bytes;
            u64 size = 0;
            for (const auto& blob : blobs) {
                size += blob.meta.size();
            }
            if (bytes + size > budget) {
                ++warmed; // the GPU thread reads these metas again, from the file cache
                continue;
            }
            bytes += size;
            std::scoped_lock lock{prefetch->mutex};
            if (!prefetch->claimed.contains(hash)) {
                prefetch->ready.emplace(hash, std::move(blobs));
                ++programs;
            }
        }
        // The parts prepared before play (vk_shader_prepare.cpp) too: a draw that needs one then
        // finds it in the file cache instead of waiting for the disk.
        const auto parts_started = std::chrono::steady_clock::now();
        u64 parts = 0, part_bytes = 0;
        std::vector<char> scrap(1 << 20);
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator it(prepared, error), end;
             !error && it != end; it.increment(error)) {
            if (stop.stop_requested() || part_bytes > 512ull << 20) {
                break;
            }
            std::error_code status;
            if (!it->is_regular_file(status)) {
                continue;
            }
            std::ifstream in(it->path(), std::ios::binary);
            while (in.read(scrap.data(), std::streamsize(scrap.size())) || in.gcount()) {
                part_bytes += u64(in.gcount());
            }
            ++parts;
        }
        if (parts) {
            std::printf("Disk shaders: prefetch read %llu prepared parts (%.1f MB) for the file "
                        "cache in %.0f ms\n",
                        static_cast<unsigned long long>(parts), part_bytes / 1048576.0,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  parts_started)
                            .count());
        }
        ResogunOverlay::SetShaderPrefetch(total, total);
        std::printf("Disk shaders: prefetch kept the metas of %llu programs (%.1f MB), %llu more "
                    "and %.1f MB of SPIR-V read for the file cache in %.0f ms\n",
                    static_cast<unsigned long long>(programs), bytes / 1048576.0,
                    static_cast<unsigned long long>(warmed), warmed_bytes / 1048576.0,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              started)
                        .count());
    }};
}

// resogun (ResogunToggle::SharedBinaries): files written before shared storage (or with the bit off)
// are rewritten once, on a lowest-priority thread, so the folder shrinks without a cache loss.
struct PipelineCache::BinaryConversion {
    std::jthread thread;
};

void PipelineCache::StartBinaryConversion() {
    if (ResogunToggle::Disabled(ResogunToggle::SharedBinaries) ||
        !instance.GetPipelineBinaryGlobalKey().keySize ||
        !EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const auto directory = Common::FS::GetShaderCachePath(Common::ElfInfo::Instance().GameSerial()) /
        "pipeline-binaries";
    // RESOGUN_SHADER_STORE_MB caps the folder (default 1024; 0 keeps everything of this driver).
    u64 budget = u64{1024} << 20;
    if (const char* env = std::getenv("RESOGUN_SHADER_STORE_MB"); env && *env) {
        budget = std::strtoull(env, nullptr, 10) << 20;
    }
    binary_conversion = new BinaryConversion;
    binary_conversion->thread = std::jthread{[directory, budget,
                                              global = BinaryKey(instance.GetPipelineBinaryGlobalKey())](
                                                 std::stop_token stop) {
        Common::SetCurrentThreadName("resogun:BinaryConvert");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        const auto started = std::chrono::steady_clock::now();
        const auto seconds = [&started] {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        };
        const auto stopped = [&stop] { return stop.stop_requested(); };
        const auto [files, freed] = PipelineBinaryCache::ConvertToShared(directory, stopped);
        if (files) {
            std::printf("Pipeline binaries: %llu files moved to shared storage, %.0f MB freed "
                        "in %.1f s\n",
                        static_cast<unsigned long long>(files), freed / 1048576.0, seconds());
        }
        const auto [removed, pruned] = PipelineBinaryCache::Prune(directory, global, budget, stopped);
        if (removed) {
            std::printf("Pipeline binaries: %llu unused files removed, %.0f MB freed in %.1f s\n",
                        static_cast<unsigned long long>(removed), pruned / 1048576.0, seconds());
        }
    }};
}

void PipelineCache::StopBinaryConversion() {
    delete binary_conversion; // the jthread member asks the thread to stop and joins it
    binary_conversion = nullptr;
}

void PipelineCache::StopDiskPrefetch() {
    delete disk_prefetch; // the jthread member asks the thread to stop and joins it
    disk_prefetch = nullptr;
}

// resogun: GPU thread, once per program: every saved permutation at its saved index, so names and
// pipeline keys stay those of the store. Rejected metas (other versions, motion vertex
// shaders) leave their slot empty for the next compile (NewPermutationIndex).
bool PipelineCache::LoadDiskProgram(u64 hash) {
    const auto found = disk_permutations.find(hash);
    if (found == disk_permutations.end()) {
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    std::optional<std::vector<DiskBlob>> blobs;
    if (disk_prefetch) {
        std::scoped_lock lock{disk_prefetch->mutex};
        if (const auto it = disk_prefetch->ready.find(hash); it != disk_prefetch->ready.end()) {
            blobs = std::move(it->second);
            disk_prefetch->ready.erase(it);
        } else {
            disk_prefetch->claimed.insert(hash);
        }
    }
    if (!blobs) {
        blobs = ReadDiskProgram(hash, found->second);
    }
    // The program may be there already, with the permutations of the saved pipelines only.
    const auto known = program_cache.find(hash);
    auto fresh = known == program_cache.end() ? std::make_unique<Program>() : nullptr;
    Program* const program = fresh ? fresh.get() : known->second.get();
    bool have_info = !fresh;
    size_t inserted = 0;
    for (auto& blob : *blobs) {
        Serialization::Archive meta_ar{std::move(blob.meta)};
        Shader::Info info{};
        Shader::StageSpecialization spec{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        size_t perm_idx{};
        u64 content{};
        if (!LoadShaderMeta(meta_ar, info, fetch, spec, perm_idx, &content) || perm_idx != blob.idx ||
            info.pgm_hash != hash) {
            continue;
        }
        if (!have_info) {
            program->info = std::move(info);
            have_info = true;
        }
        if (blob.idx < program->modules.size() &&
            (program->modules[blob.idx].module || program->modules[blob.idx].on_disk)) {
            continue;
        }
        spec.info = &program->info;
        std::unique_lock lock{programs_mutex, std::defer_lock};
        if (!fresh) {
            lock.lock();
        }
        program->InsertPermut(vk::ShaderModule{}, std::move(spec), blob.idx);
        program->modules[blob.idx].on_disk = true;
        program->modules[blob.idx].content = content;
        ++inserted;
        ++disk_stats.permutations;
    }
    if (inserted) {
        std::unique_lock lock{programs_mutex};
        program->modules.resize(std::max<size_t>(program->modules.size(), found->second.back() + 1));
        if (fresh) {
            program->disk_loaded = true;
            program->info_template = std::make_unique<Shader::Info>(program->info);
            program_cache.emplace(hash, std::move(fresh));
        }
        ++disk_stats.programs;
    }
    disk_permutations.erase(found);
    disk_stats.load_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - started)
                                  .count());
    return inserted != 0;
}

// resogun: a prepare thread, before the game starts: the GPU thread draws nothing yet.
bool PipelineCache::AddPrepared(const Shader::ShaderParams& params, Shader::Info&& info,
                                Shader::StageSpecialization&& spec, std::vector<u32>&& spirv,
                                u64 content) {
    if (!DiskShadersActive()) {
        return false;
    }
    if (!program_cache.contains(params.hash) && !LoadDiskProgram(params.hash)) {
        auto program = std::make_unique<Program>();
        program->info = std::move(info);
        program->info.user_data = {}; // refreshed at each lookup
        program->info_template = std::make_unique<Shader::Info>(program->info);
        std::unique_lock lock{programs_mutex};
        program_cache.emplace(params.hash, std::move(program));
    }
    auto& program = *program_cache.find(params.hash).value();
    spec.info = &program.info;
    if (std::ranges::find(program.modules, spec, &Program::Module::spec) != program.modules.end()) {
        return false;
    }
    const size_t idx = NewPermutationIndex(program);
    if (idx >= MaxSavedPermutations) {
        return false;
    }
    const auto same = std::ranges::find_if(program.modules, [&](const auto& module) {
        return module.spec.Valid() && module.content == content;
    });
    if (same != program.modules.end()) {
        // One file per translation: this one names the other (Storage::DataBase::Load).
        spirv = {Storage::SameBlobMagic, u32(std::distance(program.modules.begin(), same))};
    }
    RegisterShaderMeta(program.info, spec.fetch_shader_data, spec,
                       HashCombine(params.hash, u64{idx}), idx, content);
    RegisterShaderBinary(std::move(spirv), params.hash, idx);
    std::unique_lock lock{programs_mutex};
    program.InsertPermut(vk::ShaderModule{}, std::move(spec), idx);
    program.modules[idx].on_disk = true;
    program.modules[idx].content = content;
    return true;
}

// resogun: whether whole pipelines never need the code of a saved shader to be found: the parts
// come from the store built before play, and no optimized pipelines follow behind them.
bool PipelineCache::StandInsAllowed() const {
    static const bool enabled = EmulatorSettingsImpl::Flag("RESOGUN_SHADER_STAND_INS", true);
    return enabled && pipeline_libraries && !pipeline_libraries->Optimizes() &&
           instance.GetPipelineBinaryGlobalKey().keySize && !EmulatorSettings.IsPatchShaders() &&
           !EmulatorSettings.IsDumpShaders();
}

// resogun: the module of a saved translation, null when its file is lost or damaged. Vertex and
// fragment shaders get a stand-in, whose file is read (and checked) if a part has to be built.
vk::ShaderModule PipelineCache::SavedModule(const Shader::Info& info, size_t perm_idx, u64 content) {
    const auto load = [name = fmt::format("{:#018x}_{}", info.pgm_hash, perm_idx), content] {
        std::vector<u32> spv;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary, name, spv);
        if (!IsSavedContent(spv, content)) {
            spv.clear();
        }
        return spv;
    };
    const bool vertex = info.hw_stage == Shader::HwStage::Vertex &&
                        info.sw_stage == Shader::SwStage::Vertex;
    if (content && (vertex || info.hw_stage == Shader::HwStage::Fragment) && StandInsAllowed()) {
        return MakeStandIn(instance.GetDevice(),
                           vertex ? vk::ShaderStageFlagBits::eVertex
                                  : vk::ShaderStageFlagBits::eFragment,
                           content, load);
    }
    const auto spv = load();
    return spv.empty() ? vk::ShaderModule{} : CompileSPV(spv, instance.GetDevice());
}

// resogun: GPU thread, for a permutation whose saved translation turned out unreadable when a part
// needed it. Its slot stays taken, so the new translation gets a number, and pipelines, of its own.
// Permutations of the same code share a number for their pipelines (ResolvePermutationAlias), and
// the one that failed may be under it: the others take a new one. The next start skips the saved
// translation.
void PipelineCache::DropUnreadable(u64 hash, Program& program, size_t perm_idx) {
    std::printf("Disk shaders: the saved translation %016llx_%zu is damaged, translating it again\n",
                static_cast<unsigned long long>(hash), perm_idx);
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", HashCombine(hash, u64{perm_idx})),
                                       std::vector<u8>{});
    std::unique_lock lock{programs_mutex};
    constexpr size_t Unused = 0x10000; // no program has that many permutations
    const size_t shared = program.KeyPermutation(perm_idx);
    for (size_t i = 0; i < program.modules.size(); ++i) {
        if (i != perm_idx && program.KeyPermutation(i) == shared) {
            program.modules[i].alias = u32(shared + Unused);
        }
    }
    auto& slot = program.modules[perm_idx];
    slot.spec = {};
    slot.content = 0;
    slot.alias = Program::NoAlias;
}

// resogun: GPU thread, on the first draw that uses a saved permutation (LoadDiskProgram).
bool PipelineCache::CreateDiskModule(u64 hash, Program& program, size_t perm_idx) {
    const auto started = std::chrono::steady_clock::now();
    const auto module = SavedModule(program.info, perm_idx, program.modules[perm_idx].content);
    {
        std::unique_lock lock{programs_mutex};
        auto& slot = program.modules[perm_idx];
        slot.on_disk = false;
        if (module) {
            slot.module = module;
        } else {
            slot = {};
        }
    }
    disk_stats.load_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - started)
                                  .count());
    disk_stats.matched += bool(module);
    if (module) {
        ResolvePermutationAlias(hash, program, perm_idx);
    }
    return bool(module);
}

// resogun: a program's permutations differ in their specialization (resource formats, strides,
// runtime info), but many translate to byte-identical SPIR-V: a fresh boot to the island hub made 746
// permutations with 522 distinct modules. Each still had its own stage hash, so every pipeline
// using one was built again, and the NVIDIA driver spent up to 14 s on each copy of one large
// pixel shader. A permutation whose SPIR-V, runtime info and fetch shader all equal another's
// gives the same Vulkan pipeline for the same remaining key, so it takes the lowest such
// permutation's stage hash. Draw-time binding reads the program's Info, not the permutation, and
// identical SPIR-V has identical bindings. Only the key changes: a key built under another alias
// in an earlier session is a cache miss, never a wrong pipeline. RESOGUN_PERMUTATION_ALIAS=0: off.
void PipelineCache::ResolvePermutationAlias(u64 hash, Program& program, size_t perm_idx) {
    static const bool enabled = EmulatorSettingsImpl::Flag("RESOGUN_PERMUTATION_ALIAS", true);
    if (!enabled || perm_idx >= program.modules.size()) {
        return;
    }
    auto& self = program.modules[perm_idx];
    if (!self.module || !self.spec.Valid()) {
        return;
    }
    const u64 content = ShaderModuleHash(self.module);
    if (!content) {
        return;
    }
    const auto choice = ChooseKeyPermutation(
        perm_idx, program.modules.size(), content,
        [&](size_t j) -> std::optional<PermutationCandidate> {
            const auto& other = program.modules[j];
            if (!other.spec.Valid() || (!other.module && !other.on_disk)) {
                return std::nullopt;
            }
            // A resolved permutation stands for its alias.
            return PermutationCandidate{
                other.alias != Program::NoAlias ? other.alias : j,
                other.spec.runtime_info == self.spec.runtime_info &&
                    other.spec.fetch_shader_data == self.spec.fetch_shader_data};
        },
        [&](size_t j) -> std::optional<u64> {
            auto& other = program.modules[j];
            if (other.content) {
                return other.content;
            }
            if (other.module) {
                return ShaderModuleHash(other.module);
            }
            // Saved, not used yet: hash its stored SPIR-V without creating the module.
            std::vector<u32> spv;
            Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                               fmt::format("{:#018x}_{}", hash, j), spv);
            ++alias_stats.disk_reads;
            if (spv.empty()) {
                return std::nullopt;
            }
            std::unique_lock lock{programs_mutex};
            other.content = XXH3_64bits(spv.data(), spv.size() * sizeof(u32));
            return other.content;
        });
    const size_t alias = choice.index;
    const bool same_spirv = choice.same_spirv;
    {
        std::unique_lock lock{programs_mutex};
        self.content = content;
        self.alias = u32(alias);
    }
    ++alias_stats.resolved;
    alias_stats.aliased += alias != perm_idx;
    alias_stats.same_spirv_other_state += same_spirv && alias == perm_idx;
}

bool PipelineCache::NewPipelineKey(const std::string& name) {
    if (!DiskShadersActive()) {
        return true;
    }
    if (!disk_pipeline_keys.insert(name).second) {
        ++disk_stats.keys_skipped;
        return false;
    }
    ++disk_stats.keys_written;
    return true;
}

void PipelineCache::ReportDiskShaders() {
    if (disk_shaders && !disk_store_untrusted && ResogunToggle::Disabled(ResogunToggle::DiskShaders)) {
        // Switched off live: later permutations follow first-use order again (see StartOnDemand).
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "disk_shaders",
                                           std::vector<u8>{0});
        disk_store_untrusted = true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!disk_shaders || now - disk_report < std::chrono::seconds(5)) {
        return;
    }
    disk_report = now;
    const auto& s = disk_stats;
    if (std::memcmp(&s, &disk_reported, sizeof(s)) == 0) {
        return;
    }
    disk_reported = s;
    std::printf("Disk shaders: %llu programs, %llu permutations read (%.1f ms GPU thread); "
                "%llu used, %llu compiled; pipeline keys %llu written, %llu already saved\n",
                static_cast<unsigned long long>(s.programs),
                static_cast<unsigned long long>(s.permutations), s.load_ns / 1e6,
                static_cast<unsigned long long>(s.matched),
                static_cast<unsigned long long>(s.compiled),
                static_cast<unsigned long long>(s.keys_written),
                static_cast<unsigned long long>(s.keys_skipped));
}

// resogun: one cached shader stage read by the background warm-up, shared by every cached
// pipeline that uses it. A pool thread fills it; the GPU thread merges it into program_cache
// once (MergeWarmStage).
struct PipelineCache::WarmStage {
    vk::Device device;
    std::unique_ptr<Program> program;
    Shader::StageSpecialization spec{};
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    size_t perm_idx{};
    vk::ShaderModule module{};
    // GPU thread, from the merge on.
    bool merged = false;
    bool module_kept = false;           ///< the module now belongs to a Program
    const Shader::Info* info = nullptr; ///< null: not usable (read failed or conflict)
    vk::ShaderModule result{};

    ~WarmStage() {
        if (module && !module_kept) {
            device.destroyShaderModule(module);
        }
    }
};

// resogun: StartBackgroundWarmUp. The pool reads the store and builds the pipelines at low
// priority; the GPU thread merges the stages and publishes the pipelines a few at a time.
struct PipelineCache::BackgroundWarmup {
    struct Entry {
        std::chrono::steady_clock::time_point queued;
        bool compute = false;
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        GraphicsPipeline::SerializationSupport sdata{};
        std::array<std::shared_ptr<WarmStage>, MaxShaderStages> stages{};
    };
    struct Built {
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        std::unique_ptr<GraphicsPipeline> graphics;
        std::unique_ptr<ComputePipeline> compute;
    };

    std::unordered_map<u64, std::shared_ptr<WarmStage>> stages; ///< read job only
    WarmupInbox<Entry> read;
    WarmupInbox<Built> built;
    std::atomic<u32> total{0}, done{0};
    std::atomic<bool> reading{true}, stopping{false};
    std::atomic<u64> reader_ns{0}, entry_ns{0}, shader_io_ns{0}, module_ns{0};
    std::atomic<u64> read_queue_ns{0}, build_queue_ns{0}, build_ns{0};
    std::atomic<u32> entries{0}, modules{0}, submitted{0}, completed{0};
    u64 pump_ns = 0, pump_max_ns = 0, pump_gap_max_ns = 0;
    u32 batches = 0;
    bool finished = false;
    bool restore_only = false; ///< on demand: stored binaries only, no compiles, no compute
    std::atomic<u32> missed{0};
    /// resogun: restore misses, compiled one at a time once the restores are done.
    struct Missed {
        GraphicsPipelineKey key{};
        GraphicsPipeline::SerializationSupport sdata{};
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
    };
    std::mutex missed_mutex;
    std::vector<Missed> missed_list;
    bool compiling = false;
    std::atomic<u32> compiled{0};
    u32 loaded = 0, threads = 0;
    std::chrono::steady_clock::time_point started, last_batch;
    std::chrono::steady_clock::time_point last_pump{}, last_report{};
    std::unique_ptr<WarmupPool> pool; ///< last: its jobs use the members above
};

bool PipelineCache::StartBackgroundWarmUp(bool restore_only) {
    if (!Storage::DataBase::Instance().ConcurrentReads()) {
        return false;
    }
    if (!CheckCacheProfile()) {
        return true; // nothing cached yet
    }
    background = new BackgroundWarmup;
    auto& warm = *background;
    warm.started = std::chrono::steady_clock::now();
    warm.restore_only = restore_only;
    warm.threads = WarmupThreadCount(std::max(1u, std::thread::hardware_concurrency()));
    if (restore_only) {
        // Restores contend for the driver: with 6 threads 5,400 of them took 20 s, with 2 they
        // took 9-12 s and left more of the CPU to the game (RESOGUN_PRELOAD_THREADS overrides).
        warm.threads = std::min(warm.threads, 2u);
        if (const char* n = std::getenv("RESOGUN_PRELOAD_THREADS"); n && std::atoi(n) > 0) {
            warm.threads = u32(std::atoi(n));
        }
    }
    warm.pool = std::make_unique<WarmupPool>(warm.threads, true);
    // The first job reads the whole store; with one thread the builds queue behind it.
    warm.pool->Push([this, &warm] {
        const auto reader_started = std::chrono::steady_clock::now();
        auto& db = Storage::DataBase::Instance();
        warm.total = u32(db.CountBlobs(Storage::BlobType::PipelineKey));
        db.ForEachBlob(
            Storage::BlobType::PipelineKey,
            [&](std::vector<u8>&& data) { ReadWarmEntry(warm, std::move(data)); },
            [&] { return warm.stopping.load(std::memory_order_relaxed); });
        warm.stages.clear();
        warm.reader_ns = ElapsedNs(reader_started);
        warm.reading = false;
        return true;
    });
    std::printf("Pipeline warm-up: loading in the background (%u threads%s)\n", warm.threads,
                restore_only ? ", stored binaries only" : "");
    return true;
}

void PipelineCache::ReadWarmEntry(BackgroundWarmup& warm, std::vector<u8>&& data) {
    const auto entry_started = std::chrono::steady_clock::now();
    SCOPE_EXIT { warm.entry_ns += ElapsedNs(entry_started); ++warm.entries; };
    const auto skip = [&] { warm.done.fetch_add(1, std::memory_order_relaxed); };
    Serialization::Archive ar{std::move(data)};
    Serialization::Reader pldata{ar};
    u32 version{};
    pldata.Read(version);
    if (version != Serialization::PipelineKeyVersion) {
        return skip();
    }
    u32 is_compute{};
    pldata.Read(is_compute);

    BackgroundWarmup::Entry entry{};
    entry.compute = is_compute != 0;
    std::array<u64, MaxShaderStages> hashes{};
    if (entry.compute) {
        entry.compute_key.Deserialize(ar);
        ComputePipeline::SerializationSupport sdata{};
        sdata.Deserialize(ar);
        hashes[0] = entry.compute_key.value;
    } else {
        entry.graphics_key.Deserialize(ar);
        entry.sdata.Deserialize(ar);
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            hashes[i] = entry.graphics_key.stage_hashes[i];
        }
    }

    auto& db = Storage::DataBase::Instance();
    for (u32 i = 0; i < MaxShaderStages; ++i) {
        if (!hashes[i]) {
            continue;
        }
        auto& stage = warm.stages[hashes[i]];
        if (!stage) {
            stage = std::make_shared<WarmStage>();
            stage->device = instance.GetDevice();
            stage->program = std::make_unique<Program>();
            stage->spec.info = &stage->program->info;
            const auto io_started = std::chrono::steady_clock::now();
            u64 module_time = 0;
            std::vector<u8> meta_blob;
            db.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", hashes[i]), meta_blob);
            if (!meta_blob.empty()) {
                Serialization::Archive meta_ar{std::move(meta_blob)};
                u64 content{};
                if (LoadShaderMeta(meta_ar, stage->program->info, stage->fetch, stage->spec,
                                   stage->perm_idx, &content)) {
                    const auto module_started = std::chrono::steady_clock::now();
                    stage->module = SavedModule(stage->program->info, stage->perm_idx, content);
                    if (stage->module) {
                        module_time = ElapsedNs(module_started);
                        warm.module_ns += module_time;
                        ++warm.modules;
                    }
                }
            }
            warm.shader_io_ns += ElapsedNs(io_started) - module_time;
            if (!stage->module) {
                stage->merged = true; // unusable: info stays null
            }
        }
        entry.stages[i] = stage;
    }
    entry.queued = std::chrono::steady_clock::now();
    warm.read.Push(std::move(entry));
}

bool PipelineCache::MergeWarmStage(WarmStage& stage) {
    stage.merged = true;
    const u64 hash = stage.program->info.pgm_hash;
    const auto it_pgm = program_cache.find(hash);
    if (it_pgm == program_cache.end()) {
        Program* program = stage.program.get();
        program->InsertPermut(stage.module, std::move(stage.spec), stage.perm_idx);
        program_cache.emplace(hash, std::move(stage.program));
        stage.module_kept = true;
        stage.result = stage.module;
        stage.info = &program->info;
        return true;
    }
    // The game already uses this shader: its permutations are the ones that count.
    Program& program = *it_pgm->second;
    if (!program.pending.empty()) {
        return false; // the game is compiling a permutation that takes the next index
    }
    const auto it = std::ranges::find(program.modules, stage.spec, &Program::Module::spec);
    if (it != program.modules.end()) {
        if (size_t(std::distance(program.modules.begin(), it)) != stage.perm_idx) {
            return false;
        }
        if (it->on_disk) {
            // resogun: the warm-up built the saved permutation's module first; it is the slot's.
            it->module = stage.module;
            it->on_disk = false;
            stage.module_kept = true;
            ++disk_stats.matched;
        }
        stage.result = it->module;
    } else {
        if (stage.perm_idx < program.modules.size() &&
            (program.modules[stage.perm_idx].module || program.modules[stage.perm_idx].on_disk)) {
            return false;
        }
        stage.spec.info = &program.info;
        program.InsertPermut(stage.module, std::move(stage.spec), stage.perm_idx);
        stage.module_kept = true;
        stage.result = stage.module;
    }
    stage.info = &program.info;
    return true;
}

void PipelineCache::PumpWarmUp() {
    if (!background || background->finished) {
        return;
    }
    auto& warm = *background;
    using namespace std::chrono_literals;
    const auto pump_started = std::chrono::steady_clock::now();
    if (warm.last_pump.time_since_epoch().count()) {
        warm.pump_gap_max_ns = std::max(warm.pump_gap_max_ns,
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    pump_started - warm.last_pump).count()));
    }
    warm.last_pump = pump_started;
    SCOPE_EXIT {
        const auto ns = ElapsedNs(pump_started);
        warm.pump_ns += ns;
        warm.pump_max_ns = std::max(warm.pump_max_ns, ns);
    };

    // Built pipelines: the first one ready for a key wins (the game may have compiled it).
    for (auto& built : warm.built.Take(64)) {
        const bool kept =
            built.graphics
                ? PublishFirst(graphics_pipelines, built.graphics_key, std::move(built.graphics))
                : PublishFirst(compute_pipelines, built.compute_key, std::move(built.compute));
        warm.loaded += kept;
        warm.done.fetch_add(1, std::memory_order_relaxed);
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - warm.last_batch < 4ms) {
        return;
    }
    warm.last_batch = now;
    ++warm.batches;
    const u32 done = warm.done + warm.pool->failed;
    ResogunOverlay::SetBackgroundLoading(done, std::max(warm.total.load(), done));

    static const std::array<Shader::RuntimeInfo, MaxShaderStages> no_runtime_infos{};
    for (auto& entry : warm.read.Take(32)) {
        warm.read_queue_ns += ElapsedNs(entry.queued);
        if (entry.compute ? compute_pipelines.contains(entry.compute_key)
                          : graphics_pipelines.contains(entry.graphics_key)) {
            warm.done.fetch_add(1, std::memory_order_relaxed); // the game compiled it first
            continue;
        }
        if (warm.restore_only && entry.compute) {
            warm.done.fetch_add(1, std::memory_order_relaxed); // compute keeps no binaries
            continue;
        }
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        bool usable = true;
        {
            std::unique_lock lock{programs_mutex};
            for (u32 i = 0; i < MaxShaderStages && usable; ++i) {
                if (!entry.stages[i]) {
                    continue;
                }
                auto& stage = *entry.stages[i];
                if (!stage.merged) {
                    MergeWarmStage(stage);
                }
                usable = stage.info != nullptr;
                infos[i] = stage.info;
                modules[i] = stage.result;
                fetch = stage.fetch; // the blocking load keeps the last stage's too
            }
        }
        if (!usable) {
            warm.done.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        ++warm.submitted;
        warm.pool->Push([this, &warm, queued = std::chrono::steady_clock::now(),
                          compute = entry.compute, graphics_key = entry.graphics_key,
                         compute_key = entry.compute_key, sdata = entry.sdata, infos, modules,
                         fetch]() mutable {
            const auto build_started = std::chrono::steady_clock::now();
            warm.build_queue_ns += ElapsedNs(queued);
            SCOPE_EXIT { warm.build_ns += ElapsedNs(build_started); ++warm.completed; };
            BackgroundWarmup::Built built{graphics_key, compute_key};
            if (compute) {
                ComputePipeline::SerializationSupport compute_data{};
                built.compute = std::make_unique<ComputePipeline>(
                    instance, scheduler, desc_heap, profile, *pipeline_cache, compute_key,
                    *infos[0], modules[0], compute_data, true);
            } else {
                g_resogun_restore_only = warm.restore_only;
                SCOPE_EXIT { g_resogun_restore_only = false; };
                built.graphics = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
                    no_runtime_infos, fetch, modules, sdata, true);
                if (built.graphics->RestoreMissed()) {
                    // No stored binary: compiling it now would compete with the restores and
                    // the game for the driver (thousands at once made frames of 1-2 s). It is
                    // compiled after them, one at a time (CompileMissed).
                    warm.missed.fetch_add(1, std::memory_order_relaxed);
                    warm.done.fetch_add(1, std::memory_order_relaxed);
                    std::scoped_lock lock{warm.missed_mutex};
                    warm.missed_list.push_back({graphics_key, sdata, infos, modules, fetch});
                    return true;
                }
            }
            warm.built.Push(std::move(built));
            return true;
        });
    }

    if (now - warm.last_report >= 1s) {
        warm.last_report = now;
        std::printf("Warm-up progress: %.2f s, read %u, submitted %u, completed %u, done %u/%u, "
                    "batches %u, reading %u\n",
                    std::chrono::duration<double>(now - warm.started).count(),
                    warm.entries.load(), warm.submitted.load(), warm.completed.load(),
                    warm.done.load(), warm.total.load(), warm.batches, unsigned(warm.reading.load()));
    }

    if (warm.reading || !warm.read.Empty() || !warm.pool->Idle() || !warm.built.Empty()) {
        return;
    }
    // resogun: the saved keys the restores missed (about 100 in every session: their binaries
    // were never stored) are compiled now, one at a time on one warm-up thread, and their
    // binaries stored, so the next start restores them too and no draw waits for them.
    // RESOGUN_PRELOAD_COMPILE=0 leaves them to their draws.
    if (warm.restore_only && !warm.compiling && !warm.missed_list.empty() &&
        EmulatorSettingsImpl::Flag("RESOGUN_PRELOAD_COMPILE", true)) {
        warm.compiling = true;
        std::printf("Pipeline warm-up: %u of %u restored in %.2f s; compiling %zu without a stored "
                    "binary on one thread\n",
                    warm.loaded, warm.total.load(),
                    std::chrono::duration<double>(now - warm.started).count(),
                    warm.missed_list.size());
        warm.pool->Push([this, &warm] {
            for (auto& m : warm.missed_list) {
                if (warm.stopping.load(std::memory_order_relaxed)) {
                    break;
                }
                BackgroundWarmup::Built built{m.key, {}};
                built.graphics = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, m.key, *pipeline_cache, m.infos,
                    no_runtime_infos, m.fetch, m.modules, m.sdata, true);
                warm.compiled.fetch_add(1, std::memory_order_relaxed);
                warm.built.Push(std::move(built));
            }
            return true;
        });
        return;
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s in the background (%u threads); "
                "%u without a stored binary, %u of them compiled\n",
                warm.loaded, warm.total.load(),
                std::chrono::duration<double>(now - warm.started).count(), warm.threads,
                warm.missed.load(), warm.compiled.load());
    LOG_INFO(Render, "Preloaded {} pipelines in the background", warm.loaded);
    ReportPipelineBinaryCache();
    std::printf("Warm-up profile: reader wall %.3f s, entries %.3f s, shader IO/meta %.3f s, "
                "modules %.3f s (%u); GPU pump %.3f s, max %.3f ms, gap max %.3f ms, "
                "batches %u; builds %.3f thread-s, read queue %.3f item-s, "
                "build queue %.3f item-s\n",
                warm.reader_ns.load() / 1e9, warm.entry_ns.load() / 1e9,
                warm.shader_io_ns.load() / 1e9, warm.module_ns.load() / 1e9, warm.modules.load(),
                warm.pump_ns / 1e9, warm.pump_max_ns / 1e6, warm.pump_gap_max_ns / 1e6,
                warm.batches, warm.build_ns.load() / 1e9, warm.read_queue_ns.load() / 1e9,
                warm.build_queue_ns.load() / 1e9);
    std::printf("Pipeline binary profile: keys %.3f thread-s, disk/decode/migration %.3f thread-s, "
                "binary handles %.3f thread-s, driver restore %.3f thread-s, "
                "driver compile %.3f thread-s\n",
                binary_key_ns.load() / 1e9, binary_load_ns.load() / 1e9,
                binary_handles_ns.load() / 1e9, binary_restore_ns.load() / 1e9,
                binary_compile_ns.load() / 1e9);
    extern std::atomic<u64> g_resogun_pipeline_total_ns, g_resogun_pipeline_driver_ns;
    extern std::atomic<u32> g_resogun_pipelines_built;
    const u32 built = std::max(1u, g_resogun_pipelines_built.load());
    std::printf("Pipeline build time: %u graphics pipelines, %.1f ms each (driver %.1f ms, the rest "
                "%.1f ms), %.1f s in all\n",
                built, g_resogun_pipeline_total_ns / 1e6 / built, g_resogun_pipeline_driver_ns / 1e6 / built,
                (g_resogun_pipeline_total_ns - g_resogun_pipeline_driver_ns) / 1e6 / built,
                g_resogun_pipeline_total_ns / 1e9);
    // The idle threads stay parked (StopWarmUp).
    warm.finished = true;
    ResogunOverlay::SetBackgroundLoading(0, 0);
    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::StopWarmUp() {
    if (!background) {
        return;
    }
    background->stopping = true;
    background->pool->Drain();
    // resogun: leaked with its parked threads (this runs at exit only): a thread that ended
    // while the game ran crashed in ntdll (RtlWakeAllConditionVariable). Join them once the
    // cause is known.
    background = nullptr;
    ResogunOverlay::SetBackgroundLoading(0, 0);
}

void PipelineCache::Sync() {
    StopWarmUp();
    FinishCompilations();
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
