// SPDX-License-Identifier: GPL-2.0-or-later
// resogun: works out the shaders to build before play from the player's own game files.
//
// The game keeps every variant of its material shaders in one archive and picks one per draw by a
// number: one bit per feature of the material (layers, mask, normal map, ...) and of the pass. An
// archive entry's name hash is linear in those bits, so a number leads straight to its program.
//
// 1. Read every model in the asset archives and note, per material and mesh part, the numbers it
//    asks for in the passes the game draws (MaterialNumbers, PartNumbers).
// 2. Take those programs, and the few that belong to no material, from the shader archive.
// 3. A program's file header says what it reads. From it, write the draw state its translation
//    depends on (DrawStateOf) once per form that translates differently.
//
// Nothing of the game is in this file: the rules come from how its code picks a shader, the data
// from the player's installation, every time.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <miniz.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

#include "video_core/amdgpu/regs_shader.h"
#include "video_core/renderer_vulkan/vk_shader_list.h"

namespace Vulkan {
namespace {
using Clock = std::chrono::steady_clock;
using Bytes = std::span<const u8>;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

[[noreturn]] void Bad(const char* what) {
    throw std::runtime_error(what);
}

template <typename T>
T Little(Bytes data, size_t at) {
    if (at + sizeof(T) > data.size()) {
        Bad("file ends early");
    }
    T value;
    std::memcpy(&value, data.data() + at, sizeof(T));
    return value;
}

// ---- Archives ----------------------------------------------------------------------------------
// "FB\0\0", entry count, 8 bytes; 20 bytes per row; then the entries, one zlib stream each, aligned
// to 4 bytes. A row holds two things: a name's hash and the entry it stands for (sorted by hash), and
// the packed and full size of the entry at the row's own position.

struct ArchiveEntry {
    u32 packed;
    u32 full;
    u64 offset;
};

class Archive {
public:
    static constexpr size_t SmallWindow = 4_KB, LargeWindow = 2_MB;

    /// `window_`: how much to read at once at least. Small jumps from entry to entry: it reads a
    /// tenth of the bytes, but a disk with moving heads needs milliseconds for each jump.
    explicit Archive(const std::filesystem::path& path, size_t window_ = SmallWindow)
        : window{window_}, in{path, std::ios::binary} {
        std::error_code error;
        file_size = std::filesystem::file_size(path, error);
        if (!in || error) {
            Bad("cannot open an archive");
        }
        const auto head = Read(0, 16);
        if (std::memcmp(head.data(), "FB\0\0", 4) != 0) {
            Bad("not an archive");
        }
        const u32 count = Little<u32>(head, 4);
        if (u64(count) * 20 + 16 > file_size) {
            Bad("archive table too long");
        }
        const auto table = Read(16, count * 20);
        u64 offset = 16 + u64(count) * 20;
        entries.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            const size_t at = i * 20;
            offset = (offset + 3) & ~u64(3);
            names.emplace(Little<u32>(table, at), Little<u32>(table, at + 8));
            entries.push_back({Little<u32>(table, at + 12), Little<u32>(table, at + 16), offset});
            offset += entries.back().packed;
        }
    }

    /// Bytes of the file; valid until the next call.
    Bytes Read(u64 offset, size_t size) {
        if (offset + size > file_size) {
            Bad("archive ends early");
        }
        if (offset < start || offset + size > start + buffer.size()) {
            const size_t want = size_t(std::min<u64>(std::max(size, window), file_size - offset));
            buffer.resize(want);
            in.seekg(std::streamoff(offset));
            in.read(reinterpret_cast<char*>(buffer.data()), std::streamsize(want));
            if (!in) {
                Bad("cannot read an archive");
            }
            start = offset;
            bytes_read += want;
        }
        return Bytes{buffer}.subspan(size_t(offset - start), size);
    }

    /// The first bytes of an entry, unpacked: up to `size`.
    std::vector<u8> Peek(const ArchiveEntry& entry, size_t size) {
        std::vector<u8> out(std::min<size_t>(size, entry.full));
        const auto packed = Read(entry.offset, std::min<size_t>(entry.packed, size + 256));
        tinfl_decompressor inflator;
        tinfl_init(&inflator);
        size_t in_size = packed.size(), out_size = out.size();
        // The output is cut short on purpose, so the status says nothing.
        tinfl_decompress(&inflator, packed.data(), &in_size, out.data(), out.data(), &out_size,
                         TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT |
                             TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        out.resize(out_size);
        return out;
    }

    void Unpack(const ArchiveEntry& entry, std::vector<u8>& out) {
        if (entry.full > u64(entry.packed) * 1040 + 1024) {
            Bad("an entry is larger than its data can be"); // deflate packs 1032 : 1 at best
        }
        out.resize(entry.full);
        const auto packed = Read(entry.offset, entry.packed);
        if (tinfl_decompress_mem_to_mem(out.data(), out.size(), packed.data(), packed.size(),
                                        TINFL_FLAG_PARSE_ZLIB_HEADER) != out.size()) {
            Bad("cannot unpack an entry");
        }
    }

    /// The entry with this name hash.
    std::optional<u32> Find(u32 name_hash) const {
        const auto it = names.find(name_hash);
        return it != names.end() && it->second < entries.size() ? std::optional{it->second}
                                                                : std::nullopt;
    }

    std::vector<ArchiveEntry> entries;
    u64 bytes_read{};

private:
    size_t window;
    std::ifstream in;
    std::unordered_map<u32, u32> names;
    u64 file_size{};
    std::vector<u8> buffer;
    u64 start{};
};

/// Whether the folder is on a disk with moving heads. False when the system does not say.
bool OnHardDisk([[maybe_unused]] const std::filesystem::path& folder) {
    bool seeks = false;
#ifdef _WIN32
    wchar_t mount[MAX_PATH + 1]{}, volume[MAX_PATH + 1]{};
    if (!GetVolumePathNameW(folder.c_str(), mount, MAX_PATH) ||
        !GetVolumeNameForVolumeMountPointW(mount, volume, MAX_PATH)) {
        return false;
    }
    std::wstring device{volume};
    if (device.ends_with(L'\\')) {
        device.pop_back(); // the volume, not its root folder
    }
    const HANDLE handle = CreateFileW(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR answer{};
    DWORD size = 0;
    seeks = DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &answer,
                            sizeof(answer), &size, nullptr) &&
            size >= sizeof(answer) && answer.IncursSeekPenalty;
    CloseHandle(handle);
#endif
    return seeks;
}

// ---- Models ------------------------------------------------------------------------------------

/// Big-endian reader of a model file.
class ModelReader {
public:
    explicit ModelReader(Bytes data_) : data{data_} {}

    u16 Half() {
        const auto b = Take(2);
        return u16(b[0] << 8 | b[1]);
    }
    u32 Word() {
        const auto b = Take(4);
        return u32(b[0]) << 24 | u32(b[1]) << 16 | u32(b[2]) << 8 | b[3];
    }
    std::vector<u32> Words(size_t count) {
        if (count > (data.size() - at) / 4) {
            Bad("model ends early");
        }
        std::vector<u32> out(count);
        for (auto& word : out) {
            word = Word();
        }
        return out;
    }
    void Skip(u64 count) {
        if (count > data.size() - at) {
            Bad("model ends early");
        }
        at += size_t(count);
    }
    void SkipName() {
        const u32 length = Word();
        if (length > 4096) {
            Bad("name too long");
        }
        Skip(length);
    }
    u32 Count(u32 limit = 1u << 20) {
        const u32 count = Word();
        if (count > limit) {
            Bad("count too large");
        }
        return count;
    }
    /// A stream of `count` elements of `width` items; returns the count.
    u32 SkipStream(u32 item_size) {
        const u32 count = Word(), width = Word();
        if (count) {
            Skip(u64(count) * width * item_size);
        }
        return count;
    }
    /// An index buffer.
    void SkipIndices() {
        const u32 extra = Half(), count = Half();
        Skip(u64(count) * 2);
        if (extra >= 4) {
            Skip(extra);
        }
    }

private:
    Bytes Take(size_t count) {
        if (count > data.size() - at) {
            Bad("model ends early");
        }
        const auto part = data.subspan(at, count);
        at += count;
        return part;
    }
    Bytes data;
    size_t at{};
};

struct Texture {
    std::array<bool, 4> options{}; ///< features a layer with this texture turns on
};
struct Slot {
    u32 texture;
    u32 type; ///< 1 smoothness, 2 mask, 3 unused, others a colour layer
};
struct BlendNode {
    s32 left, right; ///< a layer, or below 0 for the next child
    s32 mask_layer;
    std::vector<BlendNode> children;
};

/// What a shader's number needs to know about a material.
struct Material {
    bool water{};
    bool soft{};
    bool normal_map{};
    bool tree{};
    bool mask{};
    bool smoothness{};
    u32 alpha_mode{};
    s32 slots{};
    u32 layers{};
    u32 tree_skip{}; ///< first layer the blend tree starts from
    bool options{};       ///< any layer option
    bool unlit_options{}; ///< a layer option that also works without lighting
    bool displaced{};
};

BlendNode ReadBlendNode(ModelReader& in, u32 depth = 0) {
    if (depth > 64) {
        Bad("blend tree too deep");
    }
    in.SkipName();
    const auto words = in.Words(16);
    BlendNode node{s32(words[0]), s32(words[1]), s32(words[2]), {}};
    const u32 count = in.Count(4096);
    for (u32 i = 0; i < count; ++i) {
        node.children.push_back(ReadBlendNode(in, depth + 1));
    }
    return node;
}

struct TreeWalk {
    const std::vector<std::array<bool, 4>>& layer_options;
    std::map<s32, s32> uses; ///< below 0: the layer only serves as a mask
    std::array<bool, 4> options{};

    std::vector<s32> Visit(const BlendNode& node, bool root) {
        uses[node.mask_layer] = -1;
        std::array<std::vector<s32>, 2> sides;
        size_t child = 0;
        for (u32 side = 0; side < 2; ++side) {
            const s32 layer = side ? node.right : node.left;
            if (layer < 0) {
                if (child < node.children.size()) {
                    sides[side] = Visit(node.children[child], false);
                }
                ++child;
                continue;
            }
            sides[side].push_back(layer);
            if (size_t(layer) < layer_options.size()) {
                for (u32 k = 0; k < 4; ++k) {
                    options[k] |= layer_options[layer][k];
                }
            }
        }
        auto all = sides[0];
        all.insert(all.end(), sides[1].begin(), sides[1].end());
        const bool both = !sides[0].empty() && !sides[1].empty();
        if (both || (root && all.size() == 1)) {
            for (const s32 layer : all) {
                ++uses[layer];
            }
        }
        return all;
    }
};

Material ReadMaterial(ModelReader& in, const std::vector<Texture>& textures,
                      const std::vector<Slot>& slots) {
    in.SkipName();
    auto words = in.Words(42);
    // `words` holds the material from byte 24 on; the extra words follow at byte 192.
    const auto extra = in.Words(words[32] / 4);
    words.insert(words.end(), extra.begin(), extra.end());
    words.resize(std::max<size_t>(words.size(), 110));
    const auto field = [&](u32 offset) { return words[(offset - 0x18) / 4]; };
    const auto positive = [](u32 word) { return word > 0 && word < 0x80000000; }; // as a float
    std::optional<BlendNode> tree;
    if (field(0x1c8)) {
        tree = ReadBlendNode(in);
    }

    Material m;
    m.water = field(0x78) != 0;
    m.alpha_mode = field(0x80);
    m.soft = positive(field(0x94));
    m.slots = s32(field(0xa4));
    m.displaced = s32(field(0x1c4)) > 0;
    const u32 normal_slot = field(0xb8);
    m.normal_map = normal_slot < slots.size() && slots[normal_slot].texture < textures.size();
    std::vector<std::array<bool, 4>> layer_options;
    for (s32 i = 0; i < std::min(m.slots, 14); ++i) {
        const u32 index = field(i < 4 ? 0xa8 + 4 * i : i == 4 ? 0x90 : 0xac + 4 * i);
        if (index >= slots.size()) {
            continue;
        }
        const auto& slot = slots[index];
        if (slot.type == 1) {
            m.smoothness = true;
        } else if (slot.type == 2) {
            m.mask = true;
        } else if (slot.type != 3) {
            layer_options.push_back(slot.texture < textures.size() ? textures[slot.texture].options
                                                                   : std::array<bool, 4>{});
            ++m.layers;
        }
    }
    std::array<bool, 4> options{};
    if (tree) {
        m.tree = true;
        TreeWalk walk{layer_options, {}, {}};
        walk.Visit(*tree, true);
        options = walk.options;
        while (m.tree_skip < m.layers && walk.uses.contains(s32(m.tree_skip)) &&
               walk.uses[s32(m.tree_skip)] < 0) {
            ++m.tree_skip;
        }
    } else {
        for (const auto& layer : layer_options) {
            for (u32 k = 0; k < 4; ++k) {
                options[k] |= layer[k];
            }
        }
    }
    m.options = options[0] || options[1] || options[2] || options[3];
    m.unlit_options = options[1] || options[2];
    return m;
}

struct Part {
    u32 material;
    bool normals;
    bool binormals;
    bool skin;
    bool grass;
    bool wrap;
    bool bends; ///< displaced or morphed by its own data
};

Part ReadPart(ModelReader& in) {
    const auto head = in.Words(16);
    Part p{.material = head[0],
           .normals = false,
           .binormals = head[1] != 0,
           .skin = head[2] != 0,
           .grass = head[7] >> 16 != 0 && (head[7] & 0xffff) != 0,
           .wrap = head[9] != 0,
           .bends = head[6] != 0};
    in.SkipIndices();
    if (head[8]) {
        in.SkipIndices();
    }
    in.SkipStream(4); // positions
    p.normals = in.SkipStream(4) != 0;
    in.SkipStream(1); // colours
    in.SkipStream(4); // texture coordinates
    if (head[1]) {
        for (u32 i = 0; i < 3; ++i) {
            in.SkipStream(4);
        }
    }
    if (head[2]) {
        in.SkipStream(1);
        in.SkipStream(4);
    }
    if (head[6]) {
        in.SkipStream(1);
    }
    if (head[7] & 0xffff) {
        in.SkipStream(4);
    }
    if (head[9]) {
        for (u32 i = 0; i < 3; ++i) {
            in.SkipStream(4);
        }
    }
    if (head[10]) {
        in.SkipStream(1);
    }
    const u32 morphs = in.Count();
    for (u32 i = 0; i < morphs; ++i) {
        if (const u32 count = in.Word()) {
            in.Skip(4 + u64(count) * 28);
        }
    }
    p.bends |= morphs != 0;
    if (head[3]) {
        in.Skip(u64(head[3]) * 4);
    }
    if (head[5]) {
        const s32 count = s32(head[5]);
        in.Skip(count > 0 ? u64(count) * 36 : 0);
        in.Skip(u64(s64(count) + 1) * 4);
    }
    return p;
}

struct Model {
    std::vector<Material> materials;
    std::vector<Part> parts;
};

Model ReadModel(Bytes data) {
    ModelReader in{data};
    if (in.Half() != 2) {
        Bad("not a model");
    }
    in.Half();
    const auto head = in.Words(7);
    const auto extra = in.Words(head[6] / 4);
    const s32 lists = extra.size() > 86 ? s32(extra[86]) : 0;
    for (s32 i = 0; i < lists; ++i) {
        const auto sizes = in.Words(4);
        in.Skip(s32(sizes[0]) > 0 ? sizes[0] : 0);
        in.Skip(s32(sizes[1]) > 0 ? u64(sizes[1]) * 4 : 0);
    }
    std::vector<Texture> textures(in.Count());
    for (auto& texture : textures) {
        in.SkipName();
        in.Words(2);
        const auto words = in.Words(in.Word() / 4);
        const u32 a = words.size() > 0 ? words[0] : 0, b = words.size() > 1 ? words[1] : 0;
        const auto on = [](u32 byte) { return s8(byte) > 0; };
        texture.options = {on(a >> 8 & 0xff), on(a >> 16 & 0xff), on(b & 0xff), on(a >> 24)};
    }
    std::vector<Slot> slots(in.Count());
    for (auto& slot : slots) {
        in.SkipName();
        const auto words = in.Words(8);
        in.Words(words[7] / 4);
        slot = {words[1], words[4]};
    }
    Model model;
    model.materials.resize(in.Count());
    for (auto& material : model.materials) {
        material = ReadMaterial(in, textures, slots);
    }
    const u32 objects = in.Count();
    for (u32 i = 0; i < objects; ++i) {
        const auto words = in.Words(16);
        in.SkipName();
        const u32 parts = in.Count();
        for (u32 j = 0; j < parts; ++j) {
            model.parts.push_back(ReadPart(in));
        }
        const u32 names = in.Count();
        for (u32 j = 0; j < names; ++j) {
            in.SkipName();
        }
        if (words[0]) {
            const auto sizes = in.Words(30);
            in.SkipName();
            in.Skip(u64(sizes[0]) * 8);
            if (sizes[0] && s32(sizes[17]) > 0) {
                in.Skip(u64(sizes[0]) * sizes[17] * 4);
            }
            in.Skip(u64(sizes[1]) * 16);
        }
        if (words[1]) {
            in.Words(48);
            in.SkipName();
        }
    }
    return model;
}

// ---- Shader numbers ----------------------------------------------------------------------------

enum PixelBit : u32 {
    Lit = 1u << 0,
    TreeSkipShift = 15,
    Caster = 1u << 18, ///< the shadow pass
    Mask = 1u << 19,
    Smoothness = 1u << 20,
    AlphaTest = 1u << 21,
    NormalMap = 1u << 22,
    Water = 1u << 23,
    Soft = 1u << 24,
    LayerOption = 1u << 25,
    Tree = 1u << 26,
    GBuffer = 1u << 27,
    Instanced = 1u << 28,
};
enum VertexBit : u32 {
    VertexLit = 1u << 0,
    VertexShadow = 1u << 15,
    Binormals = 1u << 16,
    Grass = 1u << 17,
    Skin = 1u << 18,
    Wrap = 1u << 19,
    InstancedCoordinates = 1u << 20,
    FollowsHeight = 1u << 21,
    Bends = 1u << 22,
};

/// Bits 1 to n, one per colour layer.
constexpr u32 LayerBits(u32 count) {
    return (2u << std::min(count, 14u)) - 2;
}

struct PixelDraw {
    bool shadow{}, gbuffer{}, instanced{};
    bool blended{};      ///< drawn with transparency
    bool blended_test{}; ///< ... that still tests alpha
    bool fades{};        ///< ... and fades near surfaces when the material is soft
    bool all_soft{};     ///< fades near surfaces whatever the material says
};

u32 PixelNumber(const Material& m, bool lit, PixelDraw d) {
    d.blended |= m.alpha_mode == 1 && !d.shadow;
    const bool alpha_test = d.blended ? d.blended_test : m.alpha_mode != 0 && !m.water;
    const bool fades = d.blended && d.fades;
    u32 number = alpha_test ? AlphaTest : 0;
    const bool textured = !(d.shadow && m.alpha_mode == 0) && m.slots > 0;
    const u32 layers = textured ? m.layers : 0;
    if (d.shadow) {
        number |= Caster;
    } else {
        if (lit) {
            number |= Lit;
            if (m.normal_map) {
                number |= m.water ? Water | NormalMap : u32(NormalMap);
            }
            if (textured && m.smoothness) {
                number |= Smoothness;
            }
        }
        if ((d.all_soft || m.soft) && (fades || m.water) && !d.gbuffer && !alpha_test) {
            number |= Soft;
        }
        if (textured && m.mask) {
            number |= Mask;
        }
        if (layers && (lit ? m.options : m.unlit_options)) {
            number |= LayerOption;
        }
    }
    number |= LayerBits(layers);
    if (textured && m.tree) {
        number |= (m.tree_skip & 7) << TreeSkipShift | Tree;
    }
    return number | (d.instanced ? Instanced : 0) | (d.gbuffer ? GBuffer : 0);
}

struct VertexDraw {
    bool lit = true;
    bool shadow{}, shadow_layers{};
    bool height{}, displaced{}, instanced_coordinates{};
};

u32 VertexNumber(const Part& p, const Material* m, const VertexDraw& d) {
    u32 number = d.shadow && !d.shadow_layers ? u32(VertexShadow)
                 : p.normals && d.lit         ? u32(VertexLit)
                                              : 0;
    const bool displaced = m && m->displaced;
    if (p.binormals && (displaced || d.displaced || (number & 0xff))) {
        number |= Binormals;
    }
    if (!d.shadow || displaced || (m && m->alpha_mode != 0)) {
        number |= LayerBits(m ? u32(std::max(m->slots, 0)) : 0);
        number |= d.instanced_coordinates ? InstancedCoordinates : 0;
    }
    number |= (p.skin ? Skin : 0) | (p.grass ? Grass : 0) | (p.wrap ? Wrap : 0);
    if (d.height) {
        number |= FollowsHeight;
    } else if (p.bends || displaced || d.displaced) {
        number |= Bends;
    }
    return number;
}

enum class Pass : u8 { GBuffer, Forward, Shadow, Count };

/// How often a number is asked for, and how early each pass needs it (99: never).
struct PixelUse {
    u32 uses{};
    std::array<u8, size_t(Pass::Count)> rank{99, 99, 99};
};
struct Numbers {
    std::unordered_map<u32, PixelUse> pixel;
    std::unordered_map<u32, u32> vertex;
};

/// The draws the game makes with a material: passes, with and without instancing and blending.
/// Rank 0 came up in nearly every shader's use, rank 1 now and then.
void MaterialNumbers(const Material& m, bool lit, bool unlit, Numbers& out) {
    struct Draw {
        Pass pass;
        u8 rank;
        PixelDraw draw;
    };
    static constexpr std::array<Draw, 9> Usual{{
        {Pass::GBuffer, 0, {.gbuffer = true}},
        {Pass::Forward, 0, {}},
        {Pass::Shadow, 0, {.shadow = true}},
        {Pass::GBuffer, 0, {.gbuffer = true, .instanced = true}},
        {Pass::Shadow, 0, {.shadow = true, .instanced = true}},
        {Pass::Forward, 0, {.blended = true, .fades = true}},
        {Pass::Forward, 0, {.blended = true}},
        {Pass::GBuffer, 1, {.gbuffer = true, .blended = true}},
        {Pass::GBuffer, 1, {.gbuffer = true, .blended = true, .blended_test = true}},
    }};
    // Without lighting: meshes without normals, and draws that turn it off.
    static constexpr std::array<Draw, 6> Unlit{{
        {Pass::Forward, 0, {}},
        {Pass::GBuffer, 1, {.gbuffer = true}},
        {Pass::Forward, 1, {.instanced = true}},
        {Pass::GBuffer, 1, {.gbuffer = true, .instanced = true}},
        {Pass::Forward, 1, {.instanced = true, .all_soft = true}},
        {Pass::GBuffer, 1, {.gbuffer = true, .blended = true, .blended_test = true}},
    }};
    std::array<u32, 32> seen;
    u32 count = 0;
    const auto note = [&](u32 number, const Draw& d) {
        auto& use = out.pixel[number];
        auto& rank = use.rank[size_t(d.pass)];
        rank = std::min(rank, d.rank);
        if (std::find(seen.begin(), seen.begin() + count, number) == seen.begin() + count) {
            seen[count++] = number;
            ++use.uses;
        }
    };
    for (const auto& d : Usual) {
        if (lit) {
            note(PixelNumber(m, true, d.draw), d);
        }
        if (unlit) {
            note(PixelNumber(m, false, d.draw), d);
        }
    }
    for (const auto& d : Unlit) {
        note(PixelNumber(m, false, d.draw), d);
    }
    // Objects (people, carts, props) also come as lit instances in the forward pass: in the
    // character editor and at the start of a hole. Ground, the layers of a blend tree, never did,
    // and its programs are the slowest to build.
    if (lit && !m.tree) {
        static constexpr Draw Objects{Pass::Forward, 1, {.instanced = true}};
        note(PixelNumber(m, true, Objects.draw), Objects);
    }
}

void PartNumbers(const Part& p, const Material* m, Numbers& out) {
    static constexpr std::array<VertexDraw, 11> Draws{{
        {},
        {.lit = false},
        {.shadow = true},
        {.shadow = true, .shadow_layers = true},
        {.height = true},
        {.shadow = true, .height = true},
        {.displaced = true},
        {.instanced_coordinates = true},
        {.lit = false, .instanced_coordinates = true},
        {.shadow = true, .instanced_coordinates = true},
        {.displaced = true, .instanced_coordinates = true},
    }};
    for (const auto& d : Draws) {
        ++out.vertex[VertexNumber(p, m, d)];
    }
}

/// The name hash of a program: that of number 0 plus a power of 31 per bit set.
u32 NameHash(u32 number, u32 name_of_zero) {
    u32 weight = 31u * 31 * 31 * 31; // four characters follow the last digit
    for (; number; number >>= 1, weight *= 31) {
        name_of_zero += number & 1 ? weight : 0;
    }
    return name_of_zero;
}
constexpr u32 PixelZero = 0xd3908cb4, VertexZero = 0x4c421094;

// ---- Program files -----------------------------------------------------------------------------

enum class SlotKind : u8 {
    Resource = 0x00,
    Sampler = 0x01,
    ConstantBuffer = 0x02,
    FetchPointer = 0x12,
    ResourceTable = 0x13,
    InternalTable = 0x14,
    SamplerTable = 0x15,
    ConstantTable = 0x16,
    VertexTable = 0x17,
    WritableTable = 0x19,
    GlobalTable = 0x1a,
    ExtendedData = 0x1b,
};
struct UserSlot {
    SlotKind kind;
    u8 index;
    u8 sgpr;
};
struct VertexInput {
    u8 semantic;
    u8 vgpr;
    u8 channels;
};
enum class ResourceType : u16 { Typed = 0x100, Structured = 0x10a, Constants = 0x416 };

/// A program as the archive has it: a header with the registers its draws set, the code and a table
/// of the resources it reads.
struct ProgramFile {
    std::vector<u8> data;
    u64 hash{};
    bool vertex{};
    Bytes code;
    std::vector<UserSlot> slots;
    u32 rsrc1{}, rsrc2{};
    // vertex programs
    u32 output_control{};
    std::vector<VertexInput> inputs;
    // pixel programs
    u32 z_format{}, color_format{}, input_enable{}, input_address{}, interpolants{};
    u32 barycentrics{}, depth_control{};
    std::vector<u16> semantics;
    // resources: slot -> kind of texture, or element size of a buffer
    std::map<u32, u32> textures, structured;
    std::set<u32> constants, typed;
};

constexpr u32 Tex1D = 8, Tex2D = 9, Tex3D = 10, TexCube = 11, Tex2DArray = 13;

std::optional<u32> TextureKind(u16 type) {
    switch (type) {
    case 0x503:
        return Tex3D;
    case 0x505:
        return Tex1D;
    case 0x502: // another texel type
    case 0x506:
        return Tex2D;
    case 0x507:
    case 0x509:
        return TexCube;
    case 0x508:
        return Tex2DArray;
    default:
        return std::nullopt;
    }
}

/// 1 vertex, 2 pixel, others stages that are not listed; 0 when the header is not there.
u32 ProgramStage(Bytes data) {
    return data.size() > 44 && std::memcmp(data.data() + 36, "Shdr", 4) == 0 ? data[44] : 0;
}

size_t FindFooter(Bytes data) {
    const auto it = std::ranges::search(data, AmdGpu::BinaryInfo::signature_ref).begin();
    if (it == data.end()) {
        Bad("program without a footer");
    }
    return size_t(it - data.begin());
}

/// The resource table has no pointer to it: it is the first run of records that make sense.
void ReadResources(ProgramFile& p, size_t footer) {
    const Bytes data{p.data};
    struct Record {
        u32 slot, size;
        u16 type;
    };
    std::vector<Record> records;
    for (size_t o = footer; o + 24 < data.size(); o += 4) {
        for (size_t at = o; at + 24 <= data.size(); at += 24) {
            const u32 slot = Little<u32>(data, at);
            const u16 type = Little<u16>(data, at + 8);
            if (slot >= 0x400 ||
                (type >> 8 != 1 && type != u16(ResourceType::Constants) && type >> 8 != 5)) {
                break;
            }
            const u32 name = Little<u32>(data, at + 20);
            const u64 text = u64(at) + 20 + name;
            if (text >= data.size()) {
                break;
            }
            const u8 c = data[size_t(text)];
            const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!(letter && name > 0 && name < data.size()) && c != '_') {
                break;
            }
            records.push_back({slot, Little<u32>(data, at + 4), type});
        }
        if (!records.empty()) {
            break;
        }
    }
    for (const auto& r : records) {
        if (r.type == u16(ResourceType::Constants)) {
            p.constants.insert(r.slot);
        } else if (r.type == u16(ResourceType::Structured)) {
            p.structured[r.slot] = r.size;
        } else if (r.type == u16(ResourceType::Typed) && p.vertex) {
            p.typed.insert(r.slot);
        } else if (const auto kind = TextureKind(r.type)) {
            p.textures[r.slot] = *kind;
        }
    }
}

ProgramFile ReadProgram(std::vector<u8> bytes) {
    ProgramFile p;
    p.data = std::move(bytes);
    const Bytes data{p.data};
    const u32 stage = ProgramStage(data);
    if (stage != 1 && stage != 2) {
        Bad("neither a vertex nor a pixel program");
    }
    p.vertex = stage == 1;
    const u32 num_slots = Little<u8>(data, 0x37);
    p.rsrc1 = Little<u32>(data, 0x44);
    p.rsrc2 = Little<u32>(data, 0x48);
    size_t at = p.vertex ? 0x5c : 0x70;
    const auto read_slots = [&] {
        for (u32 i = 0; i < num_slots; ++i, at += 4) {
            const u32 word = Little<u32>(data, at);
            p.slots.push_back({SlotKind(word & 0xff), u8(word >> 8), u8(word >> 16)});
        }
    };
    if (p.vertex) {
        p.output_control = Little<u32>(data, 0x54);
        const u32 num_inputs = Little<u8>(data, 0x58), num_exports = Little<u8>(data, 0x59);
        read_slots();
        for (u32 i = 0; i < num_inputs; ++i, at += 4) {
            const u32 word = Little<u32>(data, at);
            p.inputs.push_back({u8(word), u8(word >> 8), u8(word >> 16)});
        }
        at += 2 * num_exports;
    } else {
        p.z_format = Little<u32>(data, 0x4c);
        p.color_format = Little<u32>(data, 0x50);
        p.input_enable = Little<u32>(data, 0x54);
        p.input_address = Little<u32>(data, 0x58);
        p.interpolants = Little<u32>(data, 0x5c);
        p.barycentrics = Little<u32>(data, 0x60);
        p.depth_control = Little<u32>(data, 0x64);
        const u32 num_semantics = Little<u8>(data, 0x6c);
        read_slots();
        for (u32 i = 0; i < num_semantics; ++i, at += 2) {
            p.semantics.push_back(Little<u16>(data, at));
        }
        if (p.interpolants != num_semantics) {
            Bad("interpolants and inputs differ");
        }
    }
    at = (at + 3) & ~size_t(3);
    const size_t footer = FindFooter(data);
    const size_t length = Little<u32>(data, footer + 8) >> 8;
    p.hash = Little<u64>(data, footer + 16);
    if (Little<u32>(data, at) != 0xbeeb03ff || at + length > footer) {
        Bad("unexpected header layout");
    }
    p.code = data.subspan(at, length / 4 * 4);
    ReadResources(p, footer);
    return p;
}

/// The semantics a vertex program writes, from the start of its file.
std::vector<u8> WrittenSemantics(Bytes data) {
    const size_t at = 0x5c + 4 * size_t(Little<u8>(data, 0x37)) + 4 * size_t(Little<u8>(data, 0x58));
    std::vector<u8> out;
    for (u32 i = 0; i < Little<u8>(data, 0x59); ++i) {
        out.push_back(Little<u8>(data, at + 2 * i));
    }
    std::ranges::sort(out);
    return out;
}

// ---- Draw states -------------------------------------------------------------------------------

using Descriptor = std::array<u32, 8>;

/// Where a descriptor or pointer goes and what is filled in when the list is read.
struct Item {
    enum class Kind { Plain, Buffer, Pointer } kind;
    u32 at;                 ///< word in its table, or the register
    std::vector<u32> words;
    size_t table{};         ///< Pointer: the table
};

struct Table {
    u32 size;
    std::vector<Item> items;
};

constexpr u32 ChannelsRGBA = 4 | 5 << 3 | 6 << 6 | 7 << 9;

std::vector<u32> BufferWords(u32 stride, u32 records, u32 data_format, u32 number_format,
                             u32 channels = ChannelsRGBA) {
    return {0, stride << 16, records, channels | number_format << 12 | data_format << 15};
}

/// A 32-bit float texture (a depth comparison is only translated for one), 256 x 256, no mips.
std::vector<u32> TextureWords(u32 kind, u32 slot) {
    const u64 q0 = (0x10000 + slot) | u64(4) << 52 | u64(7) << 58;
    const u64 q1 = 255 | 255 << 14 | u64(ChannelsRGBA) << 32 | u64(13) << 52 | u64(kind) << 60;
    const u64 q2 = u64(255) << 13 | (kind == TexCube ? u64(5) << 45 : 0);
    return {u32(q0), u32(q0 >> 32), u32(q1), u32(q1 >> 32), u32(q2), u32(q2 >> 32), 0, 0};
}

/// The fetch code the console's library generates for a program's vertex inputs. Its registers start
/// at the user register count rounded up to 4; each batch of loads fills the rest of them.
std::vector<u32> FetchCode(const ProgramFile& p, u32 table_sgpr) {
    const u32 first = ((p.rsrc2 >> 1 & 31) + 3) / 4 * 4;
    const u32 registers = ((p.rsrc1 >> 6 & 15) + 1) * 8;
    const size_t batch = registers > first + 4 ? (registers - first) / 4 : 1;
    std::vector<u32> out;
    for (size_t start = 0; start < p.inputs.size(); start += batch) {
        const size_t count = std::min(batch, p.inputs.size() - start);
        for (u32 i = 0; i < count; ++i) {
            out.push_back(0xc0800000 | (first + 4 * i) << 15 | table_sgpr >> 1 << 9 | 1 << 8 |
                          p.inputs[start + i].semantic * 4u);
        }
        out.push_back(0xbf8c007f); // wait for the loads
        for (u32 i = 0; i < count; ++i) {
            const auto& input = p.inputs[start + i];
            out.push_back(0xe0000000 | (input.channels - 1u) << 18 | 1 << 13);
            out.push_back(0x80000000 | (first + 4 * i) / 4 << 16 | u32(input.vgpr) << 8);
        }
    }
    out.push_back(0xbf8c0000);
    out.push_back(0xbe802000); // return
    return out;
}

/// What one form of a program's draw state changes.
struct Form {
    std::map<u32, u32> texture_kinds;                ///< slot -> kind, where not the usual one
    std::vector<std::pair<u32, u32>> targets;        ///< pixel: target -> channel order (packed)
    std::vector<bool> written;                       ///< pixel: which inputs the vertex program writes
    bool third_is_integer{}, last_has_all{};         ///< vertex: how inputs 3 and 14 are stored
};

constexpr u32 OrderRGBA = 4 | 5 << 8 | 6 << 16 | 7 << 24, OrderBGRA = 6 | 5 << 8 | 4 << 16 | 7 << 24;
constexpr std::array<u32, 8> GBufferOrders{OrderRGBA, OrderBGRA, OrderRGBA, OrderBGRA,
                                           OrderBGRA, OrderRGBA, OrderRGBA, OrderRGBA};

/// The payload of one list entry.
std::vector<u32> DrawStateOf(const ProgramFile& p, const Form& form) {
    std::vector<u32> w{
        p.rsrc2 >> 1 & 31,
        // Vertex draws ask for every input register, whatever the header says.
        p.vertex ? 3 : p.rsrc1 >> 24 & 3,
        ((p.rsrc1 & 63) + 1) * 4,
        p.rsrc1 >> 16 & 3,
        p.rsrc1 >> 18 & 3,
        p.rsrc1 >> 12 & 3,
        p.rsrc1 >> 14 & 3,
    };
    if (p.vertex) {
        w.push_back(p.output_control);
    } else {
        w.insert(w.end(), {p.input_enable, p.input_address, u32(p.semantics.size())});
        for (size_t i = 0; i < p.semantics.size(); ++i) {
            const u32 s = p.semantics[i];
            const bool missing = i < form.written.size() && !form.written[i];
            w.push_back((s & 0xff) | (missing ? 1 : s >> 12 & 1) << 8 | (s >> 10 & 1) << 16 |
                        (s >> 8 & 3) << 24);
        }
        const size_t mask_at = w.size();
        w.push_back(0);
        for (const auto& [target, order] : form.targets) {
            const u32 format = p.color_format >> 4 * target & 15;
            if (format) {
                w[mask_at] |= 1u << target;
                w.push_back(10 | format << 24);
                w.push_back(order);
            }
        }
        const u32 c = p.depth_control;
        w.insert(w.end(), {p.z_format, 1,
                           (c & 1) | ((c >> 1 | c >> 2) & 1) << 1 | (c >> 8 & 1) << 2 |
                               (c >> 7 & 1) << 3,
                           p.barycentrics >> 24 & 1});
    }

    auto textures = p.textures;
    for (const auto& [slot, kind] : form.texture_kinds) {
        textures[slot] = kind;
    }
    const auto resource = [&](u32 slot, u32 at) -> Item {
        if (p.typed.contains(slot)) {
            return {Item::Kind::Buffer, at, BufferWords(4, 65536, 10, 0)};
        }
        if (const auto it = p.structured.find(slot); it != p.structured.end()) {
            return {Item::Kind::Buffer, at, BufferWords(it->second, 4096, 14, 7)};
        }
        const auto it = textures.find(slot);
        return {Item::Kind::Plain, at, TextureWords(it == textures.end() ? Tex2D : it->second, slot)};
    };
    const auto constants = [](u32 at) -> Item {
        return {Item::Kind::Buffer, at, BufferWords(16, 4096, 14, 7)};
    };

    std::vector<Table> tables;
    std::map<SlotKind, size_t> table_of;
    const auto add_table = [&](SlotKind kind, u32 at, u32 size, std::vector<Item> items) -> Item {
        const auto [it, added] = table_of.try_emplace(kind, tables.size());
        if (added) {
            tables.push_back({size, std::move(items)});
        }
        return {Item::Kind::Pointer, at, {0, 0}, it->second};
    };
    std::vector<Item> user, extended;
    for (const auto& slot : p.slots) {
        const u32 at = slot.sgpr >= 16 ? slot.sgpr - 16u : slot.sgpr;
        std::vector<Item> items;
        Item item;
        switch (slot.kind) {
        case SlotKind::Resource:
            item = resource(slot.index, at);
            break;
        case SlotKind::Sampler:
            item = {Item::Kind::Plain, at, {0, 0, 0, 0}};
            break;
        case SlotKind::ConstantBuffer:
            item = constants(at);
            break;
        case SlotKind::ResourceTable: {
            std::set<u32> all{p.typed};
            for (const auto& [index, kind] : textures) {
                all.insert(index);
            }
            for (const auto& [index, stride] : p.structured) {
                all.insert(index);
            }
            for (const u32 index : all) {
                items.push_back(resource(index, 8 * index));
            }
            item = add_table(slot.kind, at, 8 * 128, std::move(items));
            break;
        }
        case SlotKind::SamplerTable:
            item = add_table(slot.kind, at, 4 * 16 + 4, {});
            break;
        case SlotKind::ConstantTable:
            for (const u32 index : p.constants) {
                items.push_back(constants(4 * index));
            }
            item = add_table(slot.kind, at, 4 * 20, std::move(items));
            break;
        case SlotKind::ExtendedData:
            item = add_table(slot.kind, at, 48, {});
            break;
        case SlotKind::InternalTable:
        case SlotKind::GlobalTable:
        case SlotKind::WritableTable:
            item = add_table(slot.kind, at, 256, {});
            break;
        case SlotKind::FetchPointer: {
            const auto table = std::ranges::find(p.slots, SlotKind::VertexTable, &UserSlot::kind);
            if (!p.vertex || table == p.slots.end()) {
                Bad("vertex fetch without a buffer table");
            }
            items.push_back({Item::Kind::Plain, 0, FetchCode(p, table->sgpr)});
            item = add_table(slot.kind, at, 256, std::move(items));
            break;
        }
        case SlotKind::VertexTable:
            if (!p.vertex) {
                Bad("vertex buffers in a pixel program");
            }
            for (const auto& input : p.inputs) {
                // Channels, and constants for those the mesh does not store: xy01, xyz1.
                static constexpr std::array<u32, 5> Formats{0, 4, 11, 13, 14};
                static constexpr std::array<u32, 5> Channels{
                    0, 4 | 0 << 3 | 0 << 6 | 1 << 9, 4 | 5 << 3 | 0 << 6 | 1 << 9,
                    4 | 5 << 3 | 6 << 6 | 1 << 9, ChannelsRGBA};
                if (input.channels < 1 || input.channels > 4) {
                    Bad("vertex input without channels");
                }
                const bool integer = input.semantic == 11 ||
                                     (input.semantic == 3 && form.third_is_integer);
                const bool all = input.semantic == 14 && form.last_has_all;
                items.push_back({Item::Kind::Buffer, 4u * input.semantic,
                                 BufferWords(4u * input.channels, 65536, Formats[input.channels],
                                             integer ? 4 : 7,
                                             all ? ChannelsRGBA : Channels[input.channels])});
            }
            item = add_table(slot.kind, at, 4 * 32, std::move(items));
            break;
        default:
            Bad("unknown kind of user data");
        }
        (slot.sgpr >= 16 ? extended : user).push_back(std::move(item));
    }
    if (const auto it = table_of.find(SlotKind::ExtendedData); it != table_of.end()) {
        tables[it->second].items = std::move(extended);
    } else if (!extended.empty()) {
        Bad("extended user data without its pointer");
    }

    // Tables follow each other in one block; a pointer is an offset into it until it is read.
    std::vector<u32> table_at;
    u32 size = 0;
    for (const auto& table : tables) {
        table_at.push_back(size);
        u32 end = table.size;
        for (const auto& item : table.items) {
            end = std::max(end, item.at + std::max<u32>(8, u32(item.words.size())));
        }
        size += end;
    }
    std::vector<u32> chunks, fixups;
    u32 num_chunks = 0;
    const auto note_fixup = [&](const Item& item, u32 where) {
        if (item.kind != Item::Kind::Plain) {
            fixups.push_back(where);
            fixups.push_back(item.kind == Item::Kind::Buffer ? 0x80000000 : table_at[item.table]);
        }
    };
    for (size_t t = 0; t < tables.size(); ++t) {
        for (const auto& item : tables[t].items) {
            note_fixup(item, table_at[t] + item.at);
            if (std::ranges::any_of(item.words, [](u32 word) { return word != 0; })) {
                ++num_chunks;
                chunks.insert(chunks.end(), {table_at[t] + item.at, u32(item.words.size())});
                chunks.insert(chunks.end(), item.words.begin(), item.words.end());
            }
        }
    }
    std::array<u32, 16> registers{};
    for (const auto& item : user) {
        for (size_t i = 0; i < item.words.size() && item.at + i < registers.size(); ++i) {
            registers[item.at + i] = item.words[i];
        }
        if (item.at + 2 <= registers.size()) {
            note_fixup(item, item.at | 0x80000000);
        }
    }
    w.insert(w.end(), registers.begin(), registers.end());
    w.insert(w.end(), {size, num_chunks});
    w.insert(w.end(), chunks.begin(), chunks.end());
    w.push_back(u32(fixups.size() / 2));
    w.insert(w.end(), fixups.begin(), fixups.end());
    return w;
}

// ---- The list ----------------------------------------------------------------------------------

struct Entry {
    u32 rank;
    u32 uses;
    size_t program;
    std::vector<u32> payload;
};

/// Every archive under a folder.
std::vector<std::filesystem::path> ArchivesUnder(const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> out;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(folder, error), end; !error && it != end;
         it.increment(error)) {
        std::error_code status;
        if (it->is_regular_file(status) && it->path().extension() == ".xb") {
            out.push_back(it->path());
        }
    }
    return out;
}

/// Runs `work(index)` for 0 .. count-1 on several threads.
template <typename Work>
void ForEach(size_t count, u32 num_threads, const Work& work) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    for (u32 i = 0; i < num_threads; ++i) {
        threads.emplace_back([&] {
            for (size_t n; (n = next.fetch_add(1)) < count;) {
                work(n);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

/// `paths` with their sizes.
Numbers ScanModels(const std::vector<std::pair<u64, std::filesystem::path>>& paths, u32 num_threads,
                   ShaderListStats& stats, ShaderListProgress& progress) {
    Numbers all;
    std::mutex mutex;
    // More threads would only make the heads of a hard disk jump between files.
    const size_t window = stats.hard_disk ? Archive::LargeWindow : Archive::SmallWindow;
    ForEach(paths.size(), stats.hard_disk ? std::min(num_threads, 2u) : num_threads, [&](size_t index) {
        if (progress.stop) {
            return;
        }
        Numbers found;
        u32 models = 0, materials = 0, parts = 0, unreadable = 0;
        u64 bytes = 0;
        try {
            Archive archive{paths[index].second, window};
            std::vector<u8> data;
            u64 passed = 0;
            for (const auto& entry : archive.entries) {
                if (progress.stop) {
                    return;
                }
                progress.done += entry.offset - passed;
                passed = entry.offset;
                if (entry.full < 0x40) {
                    continue;
                }
                const auto start = archive.Peek(entry, 4);
                if (start.size() < 2 || start[0] != 0 || start[1] != 2) {
                    continue; // not a model
                }
                try {
                    archive.Unpack(entry, data);
                    const auto model = ReadModel(data);
                    ++models;
                    materials += u32(model.materials.size());
                    parts += u32(model.parts.size());
                    std::vector<std::array<bool, 2>> lit(model.materials.size());
                    for (const auto& part : model.parts) {
                        const bool known = part.material < model.materials.size();
                        if (known) {
                            lit[part.material][part.normals] = true;
                        }
                        PartNumbers(part, known ? &model.materials[part.material] : nullptr, found);
                    }
                    for (size_t i = 0; i < model.materials.size(); ++i) {
                        const bool unused = !lit[i][0] && !lit[i][1];
                        MaterialNumbers(model.materials[i], lit[i][1] || unused, lit[i][0], found);
                    }
                } catch (const std::exception&) {
                    ++unreadable;
                }
            }
            bytes = archive.bytes_read;
            progress.done += paths[index].first - std::min(passed, paths[index].first);
        } catch (const std::exception&) {
            ++unreadable;
        }
        std::scoped_lock lock{mutex};
        for (const auto& [number, use] : found.pixel) {
            auto& total = all.pixel[number];
            total.uses += use.uses;
            for (size_t i = 0; i < use.rank.size(); ++i) {
                total.rank[i] = std::min(total.rank[i], use.rank[i]);
            }
        }
        for (const auto& [number, uses] : found.vertex) {
            all.vertex[number] += uses;
        }
        stats.models += models;
        stats.materials += materials;
        stats.parts += parts;
        stats.unreadable += unreadable;
        stats.bytes_read += bytes;
    });
    return all;
}

/// The forms of a material's pixel program: the channel orders of the targets it is drawn to.
/// A pass with fewer targets needs none of its own (FillUnboundTargets).
void MaterialForms(u32 number, Pass pass, u32 rank, const auto& add) {
    Form form;
    if (pass == Pass::GBuffer) {
        for (u32 i = 0; i < 7; ++i) {
            form.targets.emplace_back(i, GBufferOrders[i]);
        }
        add(form, rank);
        return;
    }
    const bool lit = number & Lit;
    const bool one_order = pass == Pass::Shadow || number & Water;
    for (const u32 order : {OrderRGBA, OrderBGRA}) {
        form.targets = {{0, order}};
        if (lit && pass == Pass::Forward) {
            // Also drawn in the G-buffer pass without its first target: one shader does both.
            for (u32 i = 1; i < 6; ++i) {
                form.targets.emplace_back(i, GBufferOrders[i]);
            }
        }
        add(form, rank + (order == OrderBGRA && lit ? 1 : 0));
        if (one_order) {
            return;
        }
    }
}

/// The forms of a vertex program: how a mesh stores two of its inputs, and the kind of one texture.
void VertexForms(const ProgramFile& p, const auto& add) {
    const auto input = [&](u32 semantic) {
        return std::ranges::find(p.inputs, semantic, &VertexInput::semantic);
    };
    const bool third = input(3) != p.inputs.end();
    const auto last = input(14);
    const bool partial = last != p.inputs.end() && last->channels < 4;
    const bool layered = p.textures.contains(6) || p.structured.contains(6) ||
                         p.constants.contains(6) || p.typed.contains(6);
    for (u32 layers = 0; layers <= u32(layered); ++layers) {
        for (u32 all = 0; all <= u32(partial); ++all) {
            for (u32 integer = 0; integer <= u32(third); ++integer) {
                Form form;
                form.third_is_integer = integer;
                form.last_has_all = all;
                if (layers) {
                    form.texture_kinds[6] = Tex2DArray;
                }
                add(form, all || integer ? 1 : 0);
            }
        }
    }
}

/// The forms of a pixel program that belongs to no material. What it receives depends on the vertex
/// program it runs with: an input that one does not write reads as a constant, so each pattern of
/// written inputs is a form. Its targets take either channel order.
void OtherForms(const ProgramFile& p, const std::vector<std::vector<u8>>& written,
                const auto& add) {
    std::vector<u32> targets;
    for (u32 i = 0; i < 8; ++i) {
        if (p.color_format >> 4 * i & 15) {
            targets.push_back(i);
        }
    }
    std::vector<Form> forms;
    const auto add_order = [&](const auto& order_of) {
        auto& form = forms.emplace_back();
        for (const u32 target : targets) {
            form.targets.emplace_back(target, order_of(target));
        }
    };
    if (targets.size() > 4) {
        add_order([](u32 target) { return GBufferOrders[target]; });
    } else {
        add_order([](u32) { return OrderRGBA; });
        if (!targets.empty()) {
            add_order([](u32) { return OrderBGRA; });
        }
    }
    std::set<std::vector<bool>> seen;
    std::vector<std::vector<bool>> patterns;
    for (const auto& semantics : written) {
        std::vector<bool> pattern;
        for (const u16 semantic : p.semantics) {
            pattern.push_back(std::ranges::binary_search(semantics, u8(semantic)));
        }
        if (seen.insert(pattern).second) {
            patterns.push_back(std::move(pattern));
        }
    }
    if (patterns.empty()) {
        patterns.emplace_back();
    }
    for (auto form : forms) {
        for (const auto& pattern : patterns) {
            form.written = pattern;
            add(form, 1);
        }
    }
    // A texture one pixel high is bound as one-dimensional, which the program does not say; a lone
    // texture may have several layers.
    std::vector<u32> flat;
    for (const auto& [slot, kind] : p.textures) {
        if (kind == Tex2D) {
            flat.push_back(slot);
        }
    }
    const auto with_kind = [&](u32 slot, u32 kind) {
        for (auto form : forms) {
            form.written = patterns.front();
            form.texture_kinds[slot] = kind;
            add(form, 1);
        }
    };
    for (const u32 slot : flat) {
        if (flat.size() <= 6) {
            with_kind(slot, Tex1D);
        }
    }
    if (flat.size() == 1) {
        with_kind(flat[0], Tex2DArray);
    }
}

/// The archive of the shaders, known by what is in it: under the name of vertex shader 0, a vertex
/// program.
size_t FindShaderArchive(std::span<const std::pair<u64, std::filesystem::path>> archives) {
    for (size_t i = 0; i < archives.size(); ++i) {
        try {
            Archive archive{archives[i].second};
            const auto entry = archive.Find(VertexZero);
            if (entry && ProgramStage(archive.Peek(archive.entries[*entry], 64)) == 1) {
                return i;
            }
        } catch (const std::runtime_error&) {
            // Unreadable: ScanModels counts it.
        }
    }
    Bad("no archive with shaders");
}
} // namespace

std::vector<u32> MakeShaderList(const std::filesystem::path& data, u32 num_threads,
                                ShaderListStats& stats, ShaderListProgress* watched) {
    auto started = Clock::now();
    num_threads = std::max(num_threads, 1u);
    ShaderListProgress own;
    auto& progress = watched ? *watched : own;
    stats.hard_disk = OnHardDisk(data);
    auto paths = ArchivesUnder(data);
    // Large archives first, so that no thread is left alone with one at the end.
    std::vector<std::pair<u64, std::filesystem::path>> by_size;
    for (auto& path : paths) {
        std::error_code error;
        const u64 size = std::filesystem::file_size(path, error);
        by_size.emplace_back(error ? 0 : size, std::move(path));
    }
    std::ranges::sort(by_size, std::greater{});
    const size_t shader_archive = FindShaderArchive(by_size);
    const auto shader_path = by_size[shader_archive].second;
    Archive shaders{shader_path};
    by_size.erase(by_size.begin() + ptrdiff_t(shader_archive));
    for (const auto& [size, path] : by_size) {
        progress.total += size;
    }
    stats.archives = u32(by_size.size());
    const auto numbers = ScanModels(by_size, num_threads, stats, progress);
    if (progress.stop) {
        Bad("stopped");
    }
    stats.scan_ms = MsSince(started);
    started = Clock::now();

    // The archive holds the programs that belong to no material before all others.
    const auto num_others = shaders.Find(VertexZero);
    if (!num_others) {
        Bad("the shader archive changed");
    }

    // One request per program wanted; the vertex programs' outputs are read on the way.
    struct Request {
        u32 entry;
        u32 number;
        const PixelUse* pixel;
        u32 uses;
        bool other;
    };
    std::vector<Request> requests;
    for (const auto& [number, use] : numbers.pixel) {
        if (const auto entry = shaders.Find(NameHash(number, PixelZero))) {
            requests.push_back({*entry, number, &use, use.uses, false});
        }
    }
    for (const auto& [number, uses] : numbers.vertex) {
        if (const auto entry = shaders.Find(NameHash(number, VertexZero))) {
            requests.push_back({*entry, number, nullptr, uses, false});
        }
    }
    for (u32 i = 0; i < *num_others; ++i) {
        requests.push_back({i, 0, nullptr, 0, true});
    }
    // Same order whatever the hash tables did.
    std::ranges::sort(requests, {}, [](const Request& r) {
        return std::tuple{r.other, r.entry, r.number};
    });

    std::vector<std::optional<ProgramFile>> programs(requests.size());
    std::set<std::vector<u8>> outputs;
    std::mutex mutex;
    constexpr size_t Step = 256;
    ForEach((shaders.entries.size() + Step - 1) / Step, num_threads, [&](size_t block) {
        std::set<std::vector<u8>> found;
        try {
            Archive archive{shader_path, Archive::LargeWindow}; // all of it is read
            const size_t end = std::min(archive.entries.size(), (block + 1) * Step);
            for (size_t i = block * Step; i < end; ++i) {
                try {
                    const auto start = archive.Peek(archive.entries[i], 1024);
                    if (ProgramStage(start) == 1) {
                        found.insert(WrittenSemantics(start));
                    }
                } catch (const std::exception&) {
                }
            }
        } catch (const std::exception&) {
        }
        std::scoped_lock lock{mutex};
        outputs.merge(found);
    });
    ForEach((requests.size() + 15) / 16, num_threads, [&](size_t block) {
        u32 skipped = 0;
        try {
            Archive archive{shader_path};
            for (size_t i = block * 16; i < std::min(requests.size(), (block + 1) * 16); ++i) {
                try {
                    std::vector<u8> bytes;
                    archive.Unpack(archive.entries[requests[i].entry], bytes);
                    const u32 stage = ProgramStage(bytes);
                    // Others also hold compute and geometry programs. A number no program was made
                    // for can have the name hash of an unrelated one, of either stage.
                    const bool wanted = requests[i].other   ? stage == 1 || stage == 2
                                        : requests[i].pixel ? stage == 2
                                                            : stage == 1;
                    if (!wanted) {
                        continue;
                    }
                    programs[i] = ReadProgram(std::move(bytes));
                } catch (const std::exception&) {
                    ++skipped;
                }
            }
        } catch (const std::exception&) {
            ++skipped;
        }
        std::scoped_lock lock{mutex};
        stats.skipped += skipped;
    });
    std::vector<std::vector<u8>> written(outputs.begin(), outputs.end());
    std::ranges::stable_sort(written, std::greater{}, [](const auto& x) { return x.size(); });

    // Programs under several numbers count once, with the needs of all of them.
    std::map<std::pair<u64, bool>, size_t> index;
    std::vector<size_t> listed; // program -> request
    std::vector<u32> uses;
    std::vector<Entry> entries;
    std::set<std::pair<size_t, std::vector<u32>>> known;
    const auto program_of = [&](size_t request) {
        const auto& p = *programs[request];
        const auto [it, added] = index.try_emplace({p.hash, p.vertex}, listed.size());
        if (added) {
            listed.push_back(request);
            uses.push_back(0);
        }
        return std::pair{it->second, added};
    };
    for (size_t r = 0; r < requests.size(); ++r) {
        if (!programs[r]) {
            continue;
        }
        const auto& request = requests[r];
        const auto [program, added] = program_of(r);
        const auto& p = *programs[listed[program]];
        if (request.other && !added) {
            continue; // a material has it already
        }
        uses[program] += request.uses;
        stats.other += request.other;
        stats.material_pixel += added && !request.other && !p.vertex;
        stats.material_vertex += added && !request.other && p.vertex;
        const auto add = [&](const Form& form, u32 rank) {
            auto payload = DrawStateOf(p, form);
            if (known.emplace(program, payload).second) {
                entries.push_back({rank, 0, program, std::move(payload)});
            }
        };
        try {
            if (request.other) {
                if (p.vertex) {
                    add(Form{}, 1);
                } else {
                    OtherForms(p, written, add);
                }
            } else if (p.vertex) {
                VertexForms(p, add);
            } else {
                for (size_t pass = 0; pass < request.pixel->rank.size(); ++pass) {
                    if (request.pixel->rank[pass] < 99) {
                        MaterialForms(request.number, Pass(pass), request.pixel->rank[pass], add);
                    }
                }
            }
        } catch (const std::exception&) {
            ++stats.skipped;
        }
    }
    std::erase_if(entries, [](const Entry& entry) { return entry.rank > 1; });
    for (auto& entry : entries) {
        entry.uses = uses[entry.program];
    }
    std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) {
        return std::tuple{a.rank, ~a.uses, a.program} < std::tuple{b.rank, ~b.uses, b.program};
    });

    std::vector<u32> out(2);
    std::memcpy(out.data(), "SHPREP2", 8);
    out.insert(out.end(), {u32(listed.size()), u32(entries.size())});
    for (const size_t request : listed) {
        const auto& p = *programs[request];
        const size_t words = p.code.size() / 4;
        out.insert(out.end(), {u32(p.hash), u32(p.hash >> 32), u32(p.vertex), u32(words)});
        const size_t at = out.size();
        out.resize(at + words);
        std::memcpy(out.data() + at, p.code.data(), words * 4);
    }
    for (const auto& entry : entries) {
        out.insert(out.end(), {u32(entry.program), u32(entry.payload.size())});
        out.insert(out.end(), entry.payload.begin(), entry.payload.end());
    }
    stats.states = u32(entries.size());
    stats.build_ms = MsSince(started);
    return out;
}

} // namespace Vulkan
