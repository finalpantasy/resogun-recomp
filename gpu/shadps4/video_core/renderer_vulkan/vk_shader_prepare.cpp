// SPDX-License-Identifier: GPL-2.0-or-later
// resogun: builds the slow part of the game's pipelines before play.
//
// The first draw with a new pixel shader waits for the driver to compile it: 0.2 s on average, up
// to 6 s. vk_shader_list.cpp lists, from the player's own game files, the shaders the game can ask
// for and the draw states that change their translation. Each is translated here by the same code
// and with the same device profile as during a draw, and built into a library
// (VK_EXT_graphics_pipeline_library). A draw that comes to the same SPIR-V finds the library and
// only links; the translation is saved too, so that draw does not translate either.
//
// This runs once: <shader cache>/prepared holds the libraries, a note of what they were made from
// (prepared.bin) and one of what is being built (building.bin). While the game's files, the driver
// and the translator stay the same, later starts only read the note.
//
// RESOGUN_PREPARE_SHADERS=1 turns it on. For development: RESOGUN_PREPARE_LIST=<file> takes the
// list from a file instead (and always runs), RESOGUN_PREPARE_THREADS=N, RESOGUN_PREPARE_LIMIT=N
// (the first N entries), RESOGUN_PREPARE_BUILD=0 (translate only), RESOGUN_PREPARE_DUMP=<folder>
// (write the translations), RESOGUN_PREPARE_RAW=1 (translate as without a list), and
// RESOGUN_PREPARE_KEEP=1 (keep every library loaded).
//
// The list is little-endian 32-bit words after an 8-byte magic:
//   programs, entries
//   per program: hash (2 words), stage (0 fragment, 1 vertex), code words, the code
//   per entry: program index, payload words, payload:
//     props: user data, input VGPRs, allocated VGPRs, denorm 32, denorm 16/64, round 32, 16/64
//     input enable, input address, input count, inputs (param | default << 8 | flat << 16 |
//       default value << 24)      (vertex programs have the output control register instead of
//       this and the next two lines)
//     colour target mask; per target: data format | number format << 8 | conversion << 16 |
//       export format << 24, then swizzle r | g << 8 | b << 16 | a << 24
//     depth export format, samples, MRTZ mask, front face bits | dual source << 1 | clip << 2
//     16 user data words
//     table words, chunk count, chunks (position, words, data), fix-up count, fix-ups:
//       (position | 1 << 31 for user data, table position | 1 << 31 for a buffer descriptor)
//   A fix-up makes a pointer to a table position, or gives a buffer descriptor a readable address:
//   the translator walks these tables as it walks guest memory during a draw.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

#include <fmt/format.h>
#include <xxhash.h>

#include "common/assert.h"
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_shader_list.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "resogun_overlay.h"

extern "C" const char* runtime_file_app_root(void); // src/runtime_file.c
extern "C" int resogun_prepare_shaders(void);       // gpu/resogun_gpu.h

namespace Vulkan {
namespace {
using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Private memory of this process and its peak, in MiB.
std::pair<double, double> ProcessMemory() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters))) {
        return {counters.PrivateUsage / 1048576.0, counters.PeakPagefileUsage / 1048576.0};
    }
#endif
    return {0, 0};
}

struct Reader {
    std::span<const u32> words;
    size_t at = 0;

    u32 Next() {
        if (at >= words.size()) {
            throw std::runtime_error("list ends early");
        }
        return words[at++];
    }
    std::span<const u32> Take(size_t count) {
        if (count > words.size() - at) {
            throw std::runtime_error("list ends early");
        }
        const auto part = words.subspan(at, count);
        at += count;
        return part;
    }
};

struct ListedProgram {
    u64 hash;
    bool vertex;
    std::span<const u32> code;
};
struct ListedEntry {
    u32 program;
    std::span<const u32> payload;
};

/// One entry's draw state: what the registers and guest memory supply during a draw.
struct DrawState {
    Shader::RuntimeInfo runtime{};
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    std::vector<u32> tables;
};

void ReadFragment(Reader& in, Shader::HwFragmentRuntimeInfo& fs) {
    const u32 enable = in.Next(), address = in.Next();
    static_assert(sizeof(fs.en_flags) == sizeof(u32));
    std::memcpy(&fs.en_flags, &enable, sizeof(u32));
    std::memcpy(&fs.addr_flags, &address, sizeof(u32));
    fs.num_inputs = in.Next();
    if (fs.num_inputs > fs.inputs.size()) {
        throw std::runtime_error("too many inputs");
    }
    for (u32 i = 0; i < fs.num_inputs; ++i) {
        const u32 word = in.Next();
        fs.inputs[i] = {
            .param_index = u8(word),
            .is_default = (word >> 8 & 0xff) != 0,
            .is_flat = (word >> 16 & 0xff) != 0,
            .default_value = u8(word >> 24),
        };
    }
    const u32 targets = in.Next();
    for (u32 i = 0; i < Shader::MaxColorBuffers; ++i) {
        if (!(targets >> i & 1)) {
            continue;
        }
        const u32 format = in.Next(), swizzle = in.Next();
        auto& target = fs.color_buffers[i];
        target.data_format = AmdGpu::DataFormat(format & 0xff);
        target.num_format = AmdGpu::NumberFormat(format >> 8 & 0xff);
        target.num_conversion = AmdGpu::NumberConversion(format >> 16 & 0xff);
        target.export_format = AmdGpu::ShaderExportFormat(format >> 24);
        target.swizzle = {.r = AmdGpu::CompSwizzle(swizzle & 0xff),
                          .g = AmdGpu::CompSwizzle(swizzle >> 8 & 0xff),
                          .b = AmdGpu::CompSwizzle(swizzle >> 16 & 0xff),
                          .a = AmdGpu::CompSwizzle(swizzle >> 24)};
    }
    fs.z_export_format = AmdGpu::ShaderExportFormat(in.Next());
    fs.num_samples = u8(in.Next());
    fs.mrtz_mask = u8(in.Next());
    const u32 flags = in.Next();
    fs.front_face_all_bits = flags & 1;
    fs.dual_source_blending = flags >> 1 & 1;
    fs.clip_distance_emulation = flags >> 2 & 1;
}

/// `clip_control`: the device takes the console's clip space as it is.
void ReadState(std::span<const u32> payload, std::span<const u32> readable, bool vertex,
               bool clip_control, DrawState& out) {
    Reader in{payload};
    if (vertex) {
        out.runtime.Initialize(Shader::HwStage::Vertex, Shader::SwStage::Vertex);
    } else {
        out.runtime.Initialize(Shader::HwStage::Fragment, Shader::SwStage::Fragment);
    }
    auto& props = out.runtime.props;
    props.num_user_data = in.Next();
    props.num_input_vgprs = in.Next();
    props.num_allocated_vgprs = in.Next();
    props.fp_denorm_mode32 = AmdGpu::FpDenormMode(in.Next());
    props.fp_denorm_mode16_64 = AmdGpu::FpDenormMode(in.Next());
    props.fp_round_mode32 = AmdGpu::FpRoundMode(in.Next());
    props.fp_round_mode16_64 = AmdGpu::FpRoundMode(in.Next());
    if (vertex) {
        out.runtime.sw.vs.step_rate_0 = out.runtime.sw.vs.step_rate_1 = 1; // the game's setting
        auto& vs = out.runtime.hw.vs;
        const u32 control = in.Next();
        AmdGpu::VsOutputControl output_control;
        static_assert(sizeof(output_control) == sizeof(control));
        std::memcpy(&output_control, &control, sizeof(control));
        vs.num_outputs = MapOutputs(vs.outputs, output_control);
        vs.emulate_depth_negative_one_to_one = !clip_control;
    } else {
        ReadFragment(in, out.runtime.hw.fs);
    }

    for (auto& word : out.user_data) {
        word = in.Next();
    }
    out.tables.assign(in.Next(), 0);
    const u32 chunks = in.Next();
    for (u32 i = 0; i < chunks; ++i) {
        const u32 at = in.Next(), count = in.Next();
        const auto data = in.Take(count);
        if (at > out.tables.size() || count > out.tables.size() - at) {
            throw std::runtime_error("chunk outside its table");
        }
        std::ranges::copy(data, out.tables.begin() + at);
    }
    const u32 fixups = in.Next();
    for (u32 i = 0; i < fixups; ++i) {
        const u32 where = in.Next(), target = in.Next();
        const u32 at = where & 0x7fffffff;
        const std::span<u32> words = where >> 31 ? std::span<u32>{out.user_data}
                                                 : std::span<u32>{out.tables};
        if (at + 2 > words.size() || (!(target >> 31) && target > out.tables.size())) {
            throw std::runtime_error("fix-up outside its table");
        }
        if (target >> 31) {
            const u64 address64 = reinterpret_cast<u64>(readable.data());
            words[at] = u32(address64);
            words[at + 1] = (words[at + 1] & ~0xffu) | u32(address64 >> 32 & 0xff);
        } else {
            const u64 address64 = reinterpret_cast<u64>(out.tables.data() + target);
            words[at] = u32(address64);
            words[at + 1] = u32(address64 >> 32);
        }
    }
}

/// What sets two specializations of one program apart, for the build log.
std::string Differences(const Shader::StageSpecialization& a, const Shader::StageSpecialization& b) {
    std::string out;
    const auto note = [&](bool same, const std::string& what) {
        if (!same) {
            out += (out.empty() ? "" : ", ") + what;
        }
    };
    const auto lists = [&](const auto& x, const auto& y, u32 first, const char* what) {
        note(x.size() == y.size(), fmt::format("number of {}s", what));
        for (size_t i = 0; i < std::min(x.size(), y.size()); ++i) {
            const bool bound = a.bitset[first + i], other = b.bitset[first + i];
            note(x[i] == y[i] || !other, fmt::format("{} {}{}", what, i,
                                                      bound ? "" : " (unbound before)"));
        }
    };
    const auto &r = a.runtime_info, &s = b.runtime_info;
    note(r.props == s.props,
         fmt::format("registers ({} {} {} {} {} {} {} / {} {} {} {} {} {} {})", r.props.num_user_data,
                     r.props.num_input_vgprs, r.props.num_allocated_vgprs,
                     u32(r.props.fp_denorm_mode32), u32(r.props.fp_denorm_mode16_64),
                     u32(r.props.fp_round_mode32), u32(r.props.fp_round_mode16_64),
                     s.props.num_user_data, s.props.num_input_vgprs, s.props.num_allocated_vgprs,
                     u32(s.props.fp_denorm_mode32), u32(s.props.fp_denorm_mode16_64),
                     u32(s.props.fp_round_mode32), u32(s.props.fp_round_mode16_64)));
    if (r.sw_stage == Shader::SwStage::Vertex) {
        note(r.sw.vs == s.sw.vs,
             fmt::format("vertex settings (rates {} {} / {} {}, offsets {} {} / {} {}, rectangles {} / {})",
                         r.sw.vs.step_rate_0, r.sw.vs.step_rate_1, s.sw.vs.step_rate_0,
                         s.sw.vs.step_rate_1, r.sw.vs.vertex_sgpr_offset,
                         r.sw.vs.instance_sgpr_offset, s.sw.vs.vertex_sgpr_offset,
                         s.sw.vs.instance_sgpr_offset, r.sw.vs.tess_emulated_primitive,
                         s.sw.vs.tess_emulated_primitive));
        note(r.HasSameHwInfo(s.hw), "vertex outputs");
    } else if (r.hw_stage == Shader::HwStage::Fragment) {
        const auto &f = r.hw.fs, &g = s.hw.fs;
        for (size_t i = 0; i < f.color_buffers.size(); ++i) {
            const auto &x = f.color_buffers[i], &y = g.color_buffers[i];
            note(x == y, fmt::format("target {} (format {}/{} conversion {} export {} swizzle {}{}{}{} / {}/{} "
                                      "{} {} {}{}{}{})", i, u32(x.data_format), u32(x.num_format),
                                      u32(x.num_conversion), u32(x.export_format), u32(x.swizzle.r),
                                      u32(x.swizzle.g), u32(x.swizzle.b), u32(x.swizzle.a),
                                      u32(y.data_format), u32(y.num_format), u32(y.num_conversion),
                                      u32(y.export_format), u32(y.swizzle.r), u32(y.swizzle.g),
                                      u32(y.swizzle.b), u32(y.swizzle.a)));
        }
        note(f.num_inputs == g.num_inputs, "number of inputs");
        for (u32 i = 0; i < std::min(f.num_inputs, g.num_inputs); ++i) {
            note(f.inputs[i] == g.inputs[i],
                 fmt::format("input {} ({} {} {} {} / {} {} {} {})", i, f.inputs[i].param_index,
                             f.inputs[i].is_default, f.inputs[i].is_flat, f.inputs[i].default_value,
                             g.inputs[i].param_index, g.inputs[i].is_default, g.inputs[i].is_flat,
                             g.inputs[i].default_value));
        }
        note(f.num_samples == g.num_samples && f.mrtz_mask == g.mrtz_mask &&
                 f.z_export_format == g.z_export_format &&
                 f.front_face_all_bits == g.front_face_all_bits &&
                 f.dual_source_blending == g.dual_source_blending &&
                 f.clip_distance_emulation == g.clip_distance_emulation,
             fmt::format("pixel settings (samples {} depth {} {} face {} dual {} clip {} / {} {} {} {} {} {})",
                         f.num_samples, f.mrtz_mask, u32(f.z_export_format), f.front_face_all_bits,
                         f.dual_source_blending, f.clip_distance_emulation, g.num_samples, g.mrtz_mask,
                         u32(g.z_export_format), g.front_face_all_bits, g.dual_source_blending,
                         g.clip_distance_emulation));
    }
    note(a.fetch_shader_data == b.fetch_shader_data, "vertex fetch");
    const auto swizzle = [](const AmdGpu::CompMapping& map) {
        return fmt::format("{}{}{}{}", u32(map.r), u32(map.g), u32(map.b), u32(map.a));
    };
    for (size_t i = 0; i < std::min(a.vs_attribs.size(), b.vs_attribs.size()); ++i) {
        const auto &x = a.vs_attribs[i], &y = b.vs_attribs[i];
        const auto& input = a.fetch_shader_data->attributes[i];
        note(x == y, fmt::format("vertex input {} ({} channels; {} {} {} / {} {} {})", input.semantic,
                                  input.num_elements, x.divisor, u32(x.num_class),
                                  swizzle(x.dst_select), y.divisor, u32(y.num_class),
                                  swizzle(y.dst_select)));
    }
    note(a.start == b.start, "numbering");
    lists(a.buffers, b.buffers, 0, "buffer");
    lists(a.images, b.images, u32(a.buffers.size()), "texture");
    for (size_t i = 0; i < std::min(a.images.size(), b.images.size()); ++i) {
        const auto &x = a.images[i], &y = b.images[i];
        note(x == y || !b.bitset[a.buffers.size() + i],
             fmt::format("texture {} is {} int {} {} {} {} / {} int {} {} {} {}", i, u32(x.type),
                         x.is_integer, swizzle(x.dst_select), u32(x.num_conversion),
                         x.num_bindings, u32(y.type), y.is_integer, swizzle(y.dst_select),
                         u32(y.num_conversion), y.num_bindings));
    }
    note(a.samplers == b.samplers, "samplers");
    return out.empty() ? "nothing listed" : out;
}

double Percentile(std::vector<double>& sorted, double p) {
    return sorted.empty() ? 0 : sorted[std::min(sorted.size() - 1, size_t(sorted.size() * p))];
}

bool EnvIs(const char* name, char value) {
    const char* const text = std::getenv(name);
    return text && *text == value;
}

int EnvNumber(const char* name) {
    const char* const text = std::getenv(name);
    return text ? std::atoi(text) : 0;
}

/// Memory other programs and this one can still take, in MiB. A large number when unknown.
u64 FreeMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX memory{.dwLength = sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory)) {
        return std::min(memory.ullAvailPhys, memory.ullAvailPageFile) >> 20;
    }
#endif
    return 1 << 20;
}

/// All threads but one, less where memory is short: a build takes 150 MiB, large ones more
/// (PrepareJob::Work waits when it runs short on the way).
u32 NumThreads() {
    if (const int wanted = EnvNumber("RESOGUN_PREPARE_THREADS"); wanted > 0) {
        return u32(std::min(wanted, 64));
    }
    const u32 count = std::max(2u, std::min(std::thread::hardware_concurrency(), 65u)) - 1;
    const u64 free = FreeMemory();
    return std::min(count, std::max(1u, u32(free > 1024 ? (free - 1024) / 192 : 0)));
}

/// Names, sizes and times of the game's archives: when they are as before, so is the list.
u64 Fingerprint(const std::filesystem::path& data) {
    std::vector<std::string> files;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(data, error), end; !error && it != end;
         it.increment(error)) {
        std::error_code status;
        if (it->is_regular_file(status) && it->path().extension() == ".xb") {
            files.push_back(fmt::format(
                "{} {} {}\n", Common::FS::PathToUTF8String(it->path().lexically_relative(data)),
                it->file_size(status), it->last_write_time(status).time_since_epoch().count()));
        }
    }
    std::ranges::sort(files);
    std::string all;
    for (const auto& file : files) {
        all += file;
    }
    return XXH3_64bits(all.data(), all.size());
}

/// prepared.bin: what the libraries were made from, and what later starts need to know so that
/// their draws come to the same translations (SetKnownStrides, SetKnownTargets).
struct PreparedNote {
    static constexpr u32 Magic = 0x45525053, Version = 1;
    u64 source{};                                         ///< the game's files or the list
    u64 driver{};
    u64 translator{};
    struct Known {
        std::vector<u32> strides;
        bool has_targets{};
        std::array<Shader::PsColorBuffer, Shader::MaxColorBuffers> targets{};
    };
    std::unordered_map<u64, Known> programs;

    bool SameAs(const PreparedNote& other) const {
        return source == other.source && driver == other.driver && translator == other.translator;
    }

    bool Load(const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            return false;
        }
        std::vector<u32> words(size_t(in.tellg()) / 4);
        in.seekg(0);
        in.read(reinterpret_cast<char*>(words.data()), std::streamsize(words.size() * 4));
        try {
            const u64 check = XXH3_64bits(words.data(), (std::max<size_t>(words.size(), 2) - 2) * 4);
            Reader r{words};
            const auto wide = [&] {
                const u64 low = r.Next();
                return low | u64(r.Next()) << 32;
            };
            if (r.Next() != Magic || r.Next() != Version ||
                (words[words.size() - 2] | u64(words.back()) << 32) != check) {
                return false;
            }
            source = wide();
            driver = wide();
            translator = wide();
            for (u32 count = r.Next(); count; --count) {
                auto& known = programs[wide()];
                const auto strides = r.Take(r.Next());
                known.strides.assign(strides.begin(), strides.end());
                known.has_targets = r.Next() != 0;
                if (known.has_targets) {
                    static_assert(std::is_trivially_copyable_v<Shader::PsColorBuffer>);
                    const auto raw = r.Take((sizeof(known.targets) + 3) / 4);
                    std::memcpy(&known.targets, raw.data(), sizeof(known.targets));
                }
            }
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    bool Save(const std::filesystem::path& path) const {
        std::vector<u32> words{Magic, Version};
        const auto wide = [&](u64 value) {
            words.push_back(u32(value));
            words.push_back(u32(value >> 32));
        };
        wide(source);
        wide(driver);
        wide(translator);
        words.push_back(u32(programs.size()));
        for (const auto& [hash, known] : programs) {
            wide(hash);
            words.push_back(u32(known.strides.size()));
            words.insert(words.end(), known.strides.begin(), known.strides.end());
            words.push_back(known.has_targets);
            if (known.has_targets) {
                const size_t at = words.size();
                words.resize(at + (sizeof(known.targets) + 3) / 4);
                std::memcpy(words.data() + at, &known.targets, sizeof(known.targets));
            }
        }
        wide(XXH3_64bits(words.data(), words.size() * 4));
        auto part = path;
        part += ".part";
        {
            std::ofstream out(part, std::ios::binary);
            out.write(reinterpret_cast<const char*>(words.data()),
                      std::streamsize(words.size() * 4));
            if (!out) {
                return false;
            }
        }
        std::error_code error;
        std::filesystem::rename(part, path, error);
        return !error;
    }
};

/// building.bin: what each thread works on, written before it starts. What a run leaves there when
/// it ends without closing brought the process down (a driver fault, say); after the second time
/// it is left out, so that one bad shader cannot keep the game from starting.
class CrashGuard {
public:
    static constexpr u32 Slots = 64, First = Slots + 1, MaxStrikes = 2;

    ~CrashGuard() {
        Close();
    }

    /// Returns how many entries an earlier run left behind. `stamp` stands for the driver and the
    /// translator: what stopped the game under others is tried again.
    u32 Open(const std::filesystem::path& path, u64 stamp) {
        std::vector<u64> words;
        {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (in) {
                words.resize(size_t(in.tellg()) / 8);
                in.seekg(0);
                in.read(reinterpret_cast<char*>(words.data()), std::streamsize(words.size() * 8));
            }
        }
        words.resize(std::max<size_t>(words.size(), First));
        if (std::exchange(words[Slots], stamp) != stamp) {
            words.assign(First, 0);
            words[Slots] = stamp;
        }
        u32 left = 0;
        for (u32 i = 0; i < Slots; ++i) {
            if (const u64 id = std::exchange(words[i], 0)) {
                words.push_back(id);
                ++left;
            }
        }
        for (size_t i = First; i < words.size(); ++i) {
            ++strikes[words[i]];
        }
#ifdef _WIN32
        file = _wfopen(path.c_str(), L"wb+");
#else
        file = std::fopen(path.c_str(), "wb+");
#endif
        if (file && (std::fwrite(words.data(), 8, words.size(), file) != words.size() ||
                     std::fflush(file) != 0)) {
            std::fclose(std::exchange(file, nullptr));
        }
        return left;
    }
    bool IsOpen() const {
        return file != nullptr;
    }
    bool Refuses(u64 id) const {
        const auto it = strikes.find(id);
        return it != strikes.end() && it->second >= MaxStrikes;
    }
    void Note(u32 slot, u64 id) {
        std::scoped_lock lock{mutex};
        if (file && slot < Slots) {
            std::fseek(file, long(slot * 8), SEEK_SET);
            std::fwrite(&id, 8, 1, file);
            std::fflush(file);
        }
    }
    /// The player closes the window or skips the rest: nothing went wrong.
    void Close() {
        std::scoped_lock lock{mutex};
        if (file) {
            const std::array<u64, Slots> none{};
            std::fseek(file, 0, SEEK_SET);
            std::fwrite(none.data(), 8, none.size(), file);
            std::fclose(std::exchange(file, nullptr));
        }
    }

private:
    std::mutex mutex;
    std::FILE* file = nullptr;
    std::unordered_map<u64, u32> strikes;
};

/// Roughly how long an entry takes, in milliseconds on one thread of the machine it was fitted on:
/// only the proportions count, for the progress bar.
double ExpectedMs(const ListedProgram& program) {
    const double words = double(program.code.size());
    return program.vertex ? 40 + 0.1 * words : 30 + 0.2 * words + 3e-5 * words * words;
}
} // namespace

void PipelineCache::NoteNewPermutation(const Program& program,
                                       const Shader::StageSpecialization& spec) const {
    if (!BuildLogEnabled()) {
        return;
    }
    std::string closest;
    for (const auto& module : program.modules) {
        if (!module.spec.Valid()) {
            continue;
        }
        auto text = Differences(module.spec, spec);
        if (closest.empty() || text.size() < closest.size()) {
            closest = std::move(text);
        }
    }
    std::printf("Prepare unused: at %.2f s, %#llx has %zu permutations, the closest differs in: %s\n",
                BuildLogSeconds(), static_cast<unsigned long long>(program.info.pgm_hash),
                program.modules.size(), closest.c_str());
}

/// Everything the threads use, so that the last builds can end on their own when the player skips
/// the rest.
struct PipelineCache::PrepareJob {
    explicit PrepareJob(PipelineCache& cache_)
        : cache{cache_}, clip_control{cache_.instance.IsDepthClipControlSupported()},
          raw{EnvIs("RESOGUN_PREPARE_RAW", '1')}, build{!EnvIs("RESOGUN_PREPARE_BUILD", '0')},
          dump{std::getenv("RESOGUN_PREPARE_DUMP")} {}
    ~PrepareJob() {
        Stop();
        for (auto& thread : threads) {
            thread.join();
        }
    }

    PipelineCache& cache;
    const bool clip_control, raw, build;
    const char* const dump;
    std::vector<u32> list;
    std::vector<ListedProgram> programs;
    std::vector<ListedEntry> entries;
    std::vector<std::thread> threads;
    CrashGuard guard;
    PreparedNote note;
    std::atomic<u32> next{0}, done{0}, running{0};
    std::atomic<u32> not_stored{0};   ///< built, but the file could not be written
    std::atomic<u32> busy{0};         ///< threads that build right now
    std::atomic<u64> waited_ms{0};    ///< for memory, all threads
    std::atomic<bool> stopping{false};
    std::atomic<u32> failed{0}, repeated{0}, already{0}, saved{0}, refused{0};
    std::atomic<u64> done_us{0}; ///< ExpectedMs of what is done
    bool stopped = false;        ///< under prepared_mutex: nothing more may reach the draws
    std::mutex results_mutex;
    std::unordered_set<u64> seen;
    std::vector<double> build_times;
    double translate_total = 0, vertex_total = 0;
    u32 vertex_built = 0;

    void Stop() {
        stopping = true;
        next = u32(entries.size());
        std::scoped_lock lock{cache.prepared_mutex};
        stopped = true;
    }
    void ReadList();
    void NameTargets();
    void Work(u32 index);
    void Prepare(u32 index, u32 i, Shader::Pools& pools, std::span<const u32> readable,
                 vk::PipelineCache driver_cache);
};

void PipelineCache::PrepareJob::ReadList() {
    if (list.size() < 4 || std::memcmp(list.data(), "SHPREP2", 8) != 0) {
        throw std::runtime_error("not a prepare list");
    }
    Reader in{list, 2};
    const u32 num_programs = in.Next(), num_entries = in.Next();
    for (u32 i = 0; i < num_programs; ++i) {
        const u64 low = in.Next(), high = in.Next();
        const bool vertex = in.Next() != 0;
        const u32 count = in.Next();
        programs.push_back({low | high << 32, vertex, in.Take(count)});
    }
    for (u32 i = 0; i < num_entries; ++i) {
        const u32 program = in.Next(), count = in.Next();
        if (program >= programs.size()) {
            throw std::runtime_error("entry names no program");
        }
        entries.push_back({program, in.Take(count)});
    }
    if (const int limit = EnvNumber("RESOGUN_PREPARE_LIMIT"); limit > 0) {
        entries.resize(std::min(entries.size(), size_t(limit)));
    }
}

/// The first state of a program names its targets (FillUnboundTargets).
void PipelineCache::PrepareJob::NameTargets() {
    const std::vector<u32> readable(1 << 16);
    std::unordered_set<u32> named;
    for (const auto& entry : entries) {
        const auto& program = programs[entry.program];
        if (program.vertex || !named.insert(entry.program).second) {
            continue;
        }
        try {
            DrawState state;
            ReadState(entry.payload, readable, false, clip_control, state);
            const auto& fs = state.runtime.hw.fs;
            Shader::SetKnownTargets(program.hash, fs);
            if (!fs.dual_source_blending) {
                auto& known = note.programs[program.hash];
                known.has_targets = true;
                known.targets = fs.color_buffers;
            }
        } catch (const std::exception&) {
            // reported when its turn comes
        }
    }
}

void PipelineCache::PrepareJob::Work(u32 index) {
    SetAssertThrows(true);
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    Common::SetCurrentThreadName(("resogun:Prepare" + std::to_string(index)).c_str());
    Shader::Pools pools;
    const std::vector<u32> readable(1 << 16);
    auto [result, driver_cache] = cache.instance.GetDevice().createPipelineCacheUnique({});
    for (u32 i; (i = next.fetch_add(1)) < entries.size();) {
        const auto& entry = entries[i];
        const auto& program = programs[entry.program];
        const u64 id = XXH3_64bits_withSeed(entry.payload.data(), entry.payload.size_bytes(),
                                            program.hash);
        const auto name =
            GetShaderName(program.vertex ? Shader::HwStage::Vertex : Shader::HwStage::Fragment,
                          program.hash, std::nullopt);
        if (guard.Refuses(id)) {
            ++refused;
            std::printf("Prepare left out: state %u, %s stopped the game twice\n", i, name.c_str());
        } else {
            // Short of memory: leave it to the builds under way, one at least always goes on.
            const u64 least = EnvNumber("RESOGUN_PREPARE_LEAST_MEMORY") > 0
                                  ? EnvNumber("RESOGUN_PREPARE_LEAST_MEMORY")
                                  : 768;
            const auto waiting = Clock::now();
            while (++busy > 1 && !stopping && FreeMemory() < least) {
                --busy;
                std::this_thread::sleep_for(std::chrono::milliseconds(100 + index * 10));
            }
            waited_ms += u64(MsSince(waiting));
            guard.Note(index, id);
            try {
                Prepare(index, i, pools, readable, *driver_cache);
            } catch (const std::exception& e) {
                ++failed;
                std::printf("Prepare failed: state %u, %s: %s\n", i, name.c_str(), e.what());
            }
            guard.Note(index, 0);
            --busy;
        }
        done_us += u64(ExpectedMs(program) * 1000);
        ++done;
    }
    --running;
}

void PipelineCache::PrepareJob::Prepare(u32 index, u32 i, Shader::Pools& pools,
                                        std::span<const u32> readable,
                                        vk::PipelineCache driver_cache) {
    const auto& entry = entries[i];
    const auto& program = programs[entry.program];
    const auto& profile = cache.profile;
    const auto hw_stage = program.vertex ? Shader::HwStage::Vertex : Shader::HwStage::Fragment;
    const auto sw_stage = program.vertex ? Shader::SwStage::Vertex : Shader::SwStage::Fragment;
    const auto started = Clock::now();
    DrawState state;
    ReadState(entry.payload, readable, program.vertex, clip_control, state);
    if (!program.vertex && !raw) {
        Shader::FillUnboundTargets(program.hash, state.runtime.hw.fs);
    }
    const Shader::ShaderParams params{
        .user_data = state.user_data, .code = program.code, .hash = program.hash};
    if (!raw && !Shader::HasKnownStrides(program.hash)) {
        // The element sizes change the translation (BufferResource::known_stride), and only a
        // translation finds the buffers: the first one is for them alone.
        Shader::Info found(hw_stage, sw_stage, params);
        auto runtime = state.runtime;
        pools.ReleaseContents();
        Shader::TranslateProgram(program.code, pools, found, runtime, profile);
        std::vector<u32> strides;
        for (const auto& buffer : found.buffers) {
            strides.push_back(buffer.IsSpecial() ? 0 : u32(buffer.GetSharp(found).stride));
        }
        {
            std::scoped_lock lock{results_mutex};
            note.programs[program.hash].strides = strides;
        }
        std::scoped_lock lock{cache.prepared_mutex};
        if (stopped) {
            return; // the game draws: its translations of this program must stay alike
        }
        Shader::SetKnownStrides(program.hash, std::move(strides));
    }
    Shader::Info info(hw_stage, sw_stage, params);
    pools.ReleaseContents();
    const auto ir = Shader::TranslateProgram(program.code, pools, info, state.runtime, profile);
    Shader::Backend::Bindings binding{};
    const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, state.runtime, ir, binding);
    const double translate_ms = MsSince(started);
    const u64 content = XXH3_64bits(spirv.data(), spirv.size() * sizeof(u32));
    NotePrepared(content);
    if (!program.vertex) {
        Shader::NormalizeTargets(state.runtime.hw.fs, profile);
    }
    Shader::StageSpecialization spec{info, state.runtime, profile, {}};
    {
        std::scoped_lock lock{cache.prepared_mutex};
        if (stopped) {
            return; // the game runs: its draws add their own
        }
        saved += cache.AddPrepared(params, Shader::Info{info}, std::move(spec),
                                   std::vector<u32>{spirv}, content);
    }
    {
        std::scoped_lock lock{results_mutex};
        translate_total += translate_ms;
        if (!seen.insert(content).second) {
            ++repeated;
            return;
        }
    }
    if (dump) {
        std::ofstream out(fmt::format("{}/{}_{:016x}_{}.spv", dump,
                                      GetShaderName(hw_stage, program.hash, std::nullopt), content,
                                      i),
                          std::ios::binary);
        out.write(reinterpret_cast<const char*>(spirv.data()),
                  std::streamsize(spirv.size() * sizeof(u32)));
    }
    if (!build) {
        return;
    }
    const auto build_started = Clock::now();
    auto& libraries = *cache.pipeline_libraries;
    const auto result =
        program.vertex ? libraries.PrebuildVertex(info, spirv, driver_cache)
                       : libraries.PrebuildFragment(info, state.runtime, spirv, driver_cache);
    const double build_ms = MsSince(build_started);
    if (result == GraphicsPipelineLibraries::Prebuilt::Failed) {
        throw std::runtime_error("the driver refused it");
    }
    if (result == GraphicsPipelineLibraries::Prebuilt::NotStored) {
        ++not_stored;
        return;
    }
    if (result == GraphicsPipelineLibraries::Prebuilt::Already) {
        ++already;
        return;
    }
    if (BuildLogEnabled()) {
        std::printf("Prepare build: at %.2f s, thread %u, state %u, %s %016llx, "
                    "translate %.1f ms, build %.1f ms, %zu words\n",
                    BuildLogSeconds(), index, i,
                    GetShaderName(hw_stage, program.hash, std::nullopt).c_str(),
                    static_cast<unsigned long long>(content), translate_ms, build_ms, spirv.size());
    }
    std::scoped_lock lock{results_mutex};
    build_times.push_back(build_ms);
    vertex_built += program.vertex;
    vertex_total += program.vertex ? build_ms : 0;
}

/// Given to the progress callback in place of the seconds left (vk_shader_prepare's caller passes it
/// on to the overlay, which then says what is going on).
constexpr double LookingThroughFiles = -2;

void PipelineCache::PrepareShaders(const std::function<bool(float, double)>& progress) {
    const char* const path = std::getenv("RESOGUN_PREPARE_LIST");
    const bool from_file = path && *path;
    const auto store =
        Common::FS::GetShaderCachePath(Common::ElfInfo::Instance().GameSerial()) / "prepared";
    const auto note_path = store / "prepared.bin";
    std::error_code error;
    if (!pipeline_libraries) {
        // Draws now save translations of another kind over some of the prepared ones: when the
        // preparation is on again, it has to look at everything.
        std::filesystem::remove(note_path, error);
    }
    if (!from_file && !resogun_prepare_shaders()) {
        std::printf("Prepare: off (settings.ini prepare_shaders=0); shaders are built when they are "
                    "first drawn\n");
        return;
    }
    if (!pipeline_libraries) {
        std::printf("Prepare: off, this graphics driver cannot build shaders ahead and store them; "
                    "they are built when they are first drawn\n");
        return;
    }
    const auto started = Clock::now();
    prepare_job = std::make_shared<PrepareJob>(*this);
    auto& job = *prepare_job;
    const bool stored = !EnvIs("RESOGUN_PREPARE_KEEP", '1') && pipeline_libraries->UseStore(store);

    if (!stored && !from_file && !EnvIs("RESOGUN_PREPARE_KEEP", '1')) {
        // It would do everything again at each start.
        std::printf("Prepare: off, this graphics driver cannot store what it builds\n");
        prepare_job.reset();
        return;
    }

    // Is it all there already?
    const char* const root = runtime_file_app_root();
    const std::filesystem::path data{reinterpret_cast<const char8_t*>(root ? root : "")};
    auto& note = job.note;
    {
        const auto& driver = instance.GetPipelineBinaryGlobalKey();
        note.driver = XXH3_64bits(driver.key, driver.keySize);
        // The profile's members have no gaps between them, only after the last one.
        note.translator = XXH3_64bits_withSeed(
            &profile, offsetof(Shader::Profile, supports_shader_stencil_export) + 1,
            SavedShaderVersion() + (u64(ShaderListVersion) << 32));
    }
    if (!from_file) {
        note.source = Fingerprint(data);
        PreparedNote last;
        if (stored && last.Load(note_path)) {
            if (last.SameAs(note)) {
                for (auto& [hash, known] : last.programs) {
                    Shader::SetKnownStrides(hash, std::move(known.strides));
                    if (known.has_targets) {
                        Shader::HwFragmentRuntimeInfo fs{};
                        fs.color_buffers = known.targets;
                        Shader::SetKnownTargets(hash, fs);
                    }
                }
                std::printf("Prepare: nothing to do, an earlier start prepared the shaders "
                            "(checked in %.0f ms)\n",
                            MsSince(started));
                prepare_job.reset();
                return;
            }
            std::printf("Prepare: needed again, %s changed\n",
                        last.driver != note.driver           ? "the graphics driver"
                        : last.translator != note.translator ? "the shader translator or the device"
                                                             : "the game's files");
            if (last.driver != note.driver) {
                std::filesystem::remove_all(store, error); // no other driver can load them
            }
        }
    }
    // The guard goes with the job; closing the window may still call it until then.
    const auto finish = [&] {
        ResogunOverlay::OnPreparingClosed({});
        prepare_job.reset();
    };
    if (stored) {
        std::filesystem::create_directories(store, error);
        const auto space = std::filesystem::space(store, error);
        constexpr u64 Needed = 600ull << 20; // the parts and the translations, with room to spare
        const u32 left = job.guard.Open(store / "building.bin", note.driver ^ note.translator);
        if (!job.guard.IsOpen() || (!error && space.available < Needed)) {
            std::printf("Prepare: off, %s; shaders are built when they are first drawn\n",
                        job.guard.IsOpen()
                            ? "the drive of the shader cache has less than 600 MB free"
                            : "the shader cache folder cannot be written");
            return finish();
        }
        if (left) {
            std::printf("Prepare: the last start ended without closing, with %u builds under way\n",
                        left);
        }
        ResogunOverlay::OnPreparingClosed([guard = &job.guard] { guard->Close(); });
    }
    if (!progress(0, -1)) {
        return finish();
    }
    const u32 num_threads = NumThreads();
    try {
        if (from_file) {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in) {
                throw std::runtime_error("cannot open the list");
            }
            job.list.resize(size_t(in.tellg()) / 4);
            in.seekg(0);
            in.read(reinterpret_cast<char*>(job.list.data()),
                    std::streamsize(job.list.size() * 4));
        } else {
            // On a thread of its own, so that the picture keeps moving and the player can go on.
            ShaderListStats s;
            ShaderListProgress scan;
            auto listing = std::async(std::launch::async,
                                      [&] { return MakeShaderList(data, num_threads, s, &scan); });
            while (listing.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
                const double total = double(scan.total.load());
                const double part = total ? std::min(1.0, double(scan.done.load()) / total) : 0.0;
                if (!progress(float(part), LookingThroughFiles)) {
                    scan.stop = true;
                }
            }
            if (scan.stop) {
                try {
                    listing.get();
                } catch (const std::exception&) {
                }
                std::printf("Prepare: stopped by the player while looking through the game's files, "
                            "the next start does it again\n");
                return finish();
            }
            job.list = listing.get();
            std::printf("Prepare: looked through the game's files in %.0f ms%s: %u archives, %u "
                        "models, %u materials, %u mesh parts, %u unreadable, %.0f MB read\n"
                        "Prepare: they ask for %u pixel and %u vertex shaders, and there are %u "
                        "others; %u left out; %u states, listed in %.0f ms\n",
                        s.scan_ms, s.hard_disk ? " (hard disk)" : "", s.archives, s.models,
                        s.materials, s.parts, s.unreadable, s.bytes_read / 1e6, s.material_pixel, s.material_vertex, s.other, s.skipped,
                        s.states, s.build_ms);
        }
        job.ReadList();
    } catch (const std::exception& e) {
        std::printf("Prepare: off, %s\n", e.what());
        return finish();
    }
    const auto& entries = job.entries;
    const auto memory_before = ProcessMemory();
    std::printf("Prepare: at %.2f s, %zu shaders, %zu states, %u of %u threads, private memory "
                "%.0f MiB, %s\n",
                BuildLogSeconds(), job.programs.size(), entries.size(), num_threads,
                std::thread::hardware_concurrency(), memory_before.first,
                stored ? "saved to disk and loaded at the first draw" : "kept in memory");
    job.NameTargets();

    double expected_us = 1;
    for (const auto& entry : entries) {
        expected_us += ExpectedMs(job.programs[entry.program]) * 1000;
    }
    const auto building = Clock::now();
    job.running = num_threads;
    for (u32 i = 0; i < num_threads; ++i) {
        job.threads.emplace_back([&job, i] { job.Work(i); });
    }
    auto reported = Clock::now();
    const int skip_after = EnvNumber("RESOGUN_PREPARE_SKIP_AFTER"); // seconds, for tests
    bool skipped = false;
    while (job.running.load() && !skipped && job.not_stored.load() < 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const double part = std::min(1.0, double(job.done_us.load()) / expected_us);
        const double spent = MsSince(building) / 1000;
        skipped = !progress(float(part), spent > 4 && part > 0.02 ? spent * (1 - part) / part : -1) ||
                  (skip_after > 0 && spent > skip_after);
        if (MsSince(reported) >= 10000.0) {
            reported = Clock::now();
            std::printf("Prepare: at %.2f s, %u of %zu states (%.0f%% of the work), private memory "
                        "%.0f MiB\n",
                        BuildLogSeconds(), job.done.load(), entries.size(), part * 100,
                        ProcessMemory().first);
            std::fflush(stdout);
        }
    }
    if (job.running.load()) {
        job.Stop(); // the builds under way still end and are saved
        job.guard.Close();
        std::printf("Prepare: stopped %s at %u of %zu states, the next start goes on\n",
                    skipped ? "by the player" : "because its files cannot be written (drive full?)",
                    job.done.load(), entries.size());
        std::fflush(stdout);
        return;
    }
    for (auto& thread : job.threads) {
        thread.join();
    }
    job.threads.clear();
    job.guard.Close();
    const auto flush_started = Clock::now();
    Storage::DataBase::Instance().Flush();
    std::printf("Prepare: %u translations saved for the draws, %.0f ms to finish writing\n",
                job.saved.load(), MsSince(flush_started));
    if (const u64 ms = job.waited_ms.load(); ms > 1000) {
        std::printf("Prepare: short of memory, its threads waited %.0f s in all for others to end\n",
                    ms / 1000.0);
    }
    if (stored && !from_file && job.build && !job.raw && !EnvNumber("RESOGUN_PREPARE_LIMIT")) {
        if (const u32 lost = job.not_stored.load()) {
            std::printf("Prepare: %u could not be written, the next start tries again\n", lost);
        } else if (!note.Save(note_path)) {
            std::printf("Prepare: cannot write its note, the next start does this again\n");
        } else if (const u32 old = pipeline_libraries->CleanStore()) {
            std::printf("Prepare: %u files of earlier preparations removed\n", old);
        }
    }
    const auto memory = ProcessMemory();
    auto& times = job.build_times;
    double build_total = 0;
    for (const double ms : times) {
        build_total += ms;
    }
    std::ranges::sort(times);
    u64 on_disk = 0; // libraries share the driver's common binary, so less than their sum
    if (stored) {
        for (std::filesystem::recursive_directory_iterator it(store, error), end;
             !error && it != end; it.increment(error)) {
            std::error_code status;
            if (it->is_regular_file(status)) {
                on_disk += it->file_size(status);
            }
        }
    }
    std::printf("Prepare: done at %.2f s after %.1f s: %zu built (%u vertex, %.1f s of "
                "thread time), %u already there, %u repeats, %u failed, %u left out; %.1f MiB on "
                "disk; build %.1f s of thread time (median %.0f ms, 90%% %.0f ms, longest %.0f "
                "ms), translate %.1f s; private memory %.0f MiB, was %.0f, peak %.0f\n",
                BuildLogSeconds(), MsSince(started) / 1000.0, times.size(), job.vertex_built,
                job.vertex_total / 1000.0, job.already.load(), job.repeated.load(),
                job.failed.load(), job.refused.load(), on_disk / 1048576.0, build_total / 1000.0,
                Percentile(times, 0.5), Percentile(times, 0.9), times.empty() ? 0.0 : times.back(),
                job.translate_total / 1000.0, memory.first, memory_before.first, memory.second);
    std::fflush(stdout);
    finish();
}

} // namespace Vulkan
