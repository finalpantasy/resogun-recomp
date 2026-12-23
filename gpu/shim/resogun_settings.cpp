// SPDX-License-Identifier: GPL-2.0-or-later
#include <cmath>
#include "resogun_settings.h"
#include "resogun_miss_flash.h"
#include "resogun_graphics.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>

double ResogunWindowRefreshRate(); // resogun_gpu.cpp: the window's display, 0 when unknown

namespace ResogunSettings {

namespace {

const char* Path() {
    const char* env = std::getenv("RESOGUN_CONFIG");
    return env && env[0] ? env : "settings.ini";
}

// The file read: Path() when it exists, else RESOGUN_CONFIG_DEFAULT (the launcher's: the one the
// setup wrote next to the exe, while Path() is the save folder's). Writes always go to Path().
const char* ReadPath() {
    if (FILE* file = std::fopen(Path(), "r")) {
        std::fclose(file);
        return Path();
    }
    const char* fallback = std::getenv("RESOGUN_CONFIG_DEFAULT");
    return fallback && fallback[0] ? fallback : Path();
}

std::string Lower(std::string_view value) {
    std::string lower;
    for (const char c : value) lower += char(std::tolower(static_cast<unsigned char>(c)));
    return lower;
}

constexpr const char* SharpeningNames[3] = {"soft", "default", "strong"};

bool Truthy(std::string_view value) {
    std::string lower;
    for (const char c : value) lower += char(std::tolower(static_cast<unsigned char>(c)));
    return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

void Set(Values& v, const std::string& key, const std::string& value) {
    const int i = std::atoi(value.c_str());
    if (key == "display_mode") {
        v.display_mode = ResogunGraphics::ParseDisplayMode(value);
    } else if (key == "vsync") {
        v.vsync = Truthy(value);
    } else if (key == "tearing") {
        v.tearing = Truthy(value);
    } else if (key == "low_latency") {
        v.low_latency = Truthy(value);
    } else if (key == "monitor") {
        v.monitor = ResogunGraphics::ParseMonitor(value);
    } else if (key == "output_resolution" || key == "window") { // window: its name before Resogun
        const auto [w, h] = ResogunGraphics::ParseWindowSize(value);
        v.window_width = w;
        v.window_height = h;
    } else if (key == "aspect_ratio") {
        int ratio = Aspect16x9;
        for (int r = 0; r < AspectRatioCount; ++r) {
            if (value == AspectRatioKeys[r]) ratio = r;
        }
        if (!value.empty() && value != AspectRatioKeys[ratio]) {
            std::printf("Settings: aspect_ratio=%s is not 4:3, 16:9, 16:10, 21:9 or 32:9; using 16:9\n", value.c_str());
        }
        v.startup_aspect_ratio = v.aspect_ratio = ratio;
    } else if (key == "skip_intro") {
        v.skip_intro = Truthy(value);
    } else if (key == "frame_rate_priority") {
        v.startup_frame_rate_priority = v.frame_rate_priority = Truthy(value);
    } else if (key == "collab_items") {
        const std::string mode = Lower(value);
        if (mode == "unlocked") v.collab_items = 1;
        else if (mode == "earn") v.collab_items = 2;
        else if (mode == "original") v.collab_items = 0;
        else if (mode == "classic") v.collab_items = 3;
        else if (mode == "hardcore") v.collab_items = 4;
        else std::printf("Settings: collab_items=%s is not unlocked, earn, classic, hardcore or original; using unlocked\n",
                         value.c_str());
    } else if (key == "language") {
        static constexpr struct { const char* name; int id; } names[] = {
            {"english", 1}, {"en", 1}, {"french", 2}, {"fr", 2}, {"portuguese", 17}, {"pt", 17},
            {"spanish", 20}, {"es", 20}};
        const std::string name = Lower(value);
        int id = -1;
        for (const auto& n : names) {
            if (name == n.name) id = n.id;
        }
        if (id < 0 && !name.empty() && name.find_first_not_of("0123456789") == std::string::npos) id = i;
        if (id < 0 || id > 30) {
            if (!value.empty()) std::printf("Settings: language=%s is not english, french, portuguese or spanish; using english\n",
                                            value.c_str());
            id = 1;
        }
        v.language = id;
    } else if (key == "render_height") {
        const bool listed = i == 0 || i == 540 || i == 720 || i == 1080 || i == 1440 || i == 1800 || i == 2160 || i == 2880;
        v.startup_render_height = v.render_height = listed ? i : 0;
        if (!value.empty() && !listed) {
            std::printf("Settings: render_height=%s is not 0, 540, 720, 1080, 1440, 1800, 2160 or 2880; using 0\n", value.c_str());
        }
    } else if (key == "hd_textures") {
        v.startup_hd_textures = v.hd_textures = Truthy(value);
    } else if (key == "texture_pack") {
        v.texture_pack = value;
    } else if (key == "texture_dump") {
        v.texture_dump = value;
    } else if (key == "miss_shot_flash") {
        v.miss_shot_flash = ResogunMissFlash::ParseMissShotFlash(value);
    } else if (key == "shader_pop_in") {
        v.shader_pop_in = Truthy(value);
    } else if (key == "prepare_shaders") {
        v.prepare_shaders = Truthy(value);
    } else if (key == "logging") {
        // The launcher's, read before the game starts (src/launcher.c logging_on).
    } else if (key == "title_back_exits") {
        v.title_back_exits = Truthy(value);
    } else if (key == "sharpening") {
        v.sharpening = Truthy(value);
    } else if (key == "sharpening_strength") {
        const std::string t = Lower(value);
        v.sharpening_strength = t == "soft" || t == "low" ? 0 : t == "strong" || t == "high" ? 2 : 1;
    } else if (key == "anisotropy") {
        v.anisotropy = i >= 16 ? 16 : i >= 8 ? 8 : i >= 2 ? 4 : 0;
    } else if (key == "texture_lod_bias") {
        v.texture_lod_auto = Lower(value) == "auto" || Truthy(value);
    } else if (key == "smaa") {
        v.smaa = Truthy(value);
    } else if (key == "hdr") {
        v.startup_hdr = v.hdr = Truthy(value);
    } else if (key == "low_graphics") {
        v.low_graphics_saved = Truthy(value); // Load() switches the preset in once everything is read
    } else if (key == "frame_generation") {
        v.startup_frame_generation = v.frame_generation = Truthy(value);
    } else if (key == "frame_rate") {
        const bool listed = ResogunGraphics::IndexOf(ResogunGraphics::FrameRates, i, -1) >= 0;
        v.frame_rate = listed ? i : 60;
        if (!value.empty() && !listed) {
            std::printf("Settings: frame_rate=%s is not 30, 60, 90, 120, 144 or 180; using 60\n", value.c_str());
        }
    } else if (key == "audio_volume") {
        v.audio_volume = std::clamp(i, 0, 100);
    } else if (key == "audio_channels") {
        v.audio_channels = ParseAudioChannels(value);
    } else if (key == "render_resolution") {
        std::string lower;
        for (const char c : value) lower += char(std::tolower(static_cast<unsigned char>(c)));
        v.startup_render_resolution = v.render_resolution = lower == "1080p" ? Render1080p : Render4k;
        if (!lower.empty() && lower != "1080p" && lower != "4k" && lower != "2160p") {
            std::printf("Settings: render_resolution=%s is not 1080p or 4k; using 4k\n", value.c_str());
        }
    } else if (const auto cheat = std::find(std::begin(CheatKeys), std::end(CheatKeys), key);
               cheat != std::end(CheatKeys)) {
        const int bit = 1 << int(cheat - std::begin(CheatKeys));
        v.cheats = Truthy(value) ? (v.cheats | bit) : (v.cheats & ~bit);
    } else {
        std::printf("Settings: unknown key %s\n", key.c_str());
    }
}

std::vector<std::pair<std::string, std::string>> DisplayKeys() {
    const auto& v = Get();
    const int monitor = v.monitor;
    // The keys Low graphics takes over are saved as the player set them.
    const GraphicsSnapshot g = v.low_graphics ? v.low_user : CaptureGraphics(v);
    std::vector<std::pair<std::string, std::string>> keys{
        {"display_mode", std::string(ResogunGraphics::DisplayModeKeys[std::clamp(v.display_mode.load(), 0, 2)])},
        {"monitor", monitor < 0 ? std::string() : std::to_string(monitor)},
        {"aspect_ratio", std::string(AspectRatioKeys[std::clamp(v.aspect_ratio.load(), 0, AspectRatioCount - 1)])},
        {"output_resolution", std::to_string(v.window_width.load()) + "x" + std::to_string(v.window_height.load())},
        {"vsync", v.vsync ? "1" : "0"},
        {"tearing", v.tearing ? "1" : "0"},
        {"low_latency", v.low_latency ? "1" : "0"},
        {"frame_rate", std::to_string(v.frame_rate.load())},
        {"render_resolution", std::string(RenderResolutionKeys[std::clamp(g.render_resolution, 0, RenderResolutionCount - 1)])},
        {"sharpening", v.sharpening ? "1" : "0"},
        {"sharpening_strength", SharpeningNames[std::clamp(v.sharpening_strength.load(), 0, 2)]},
        {"anisotropy", g.anisotropy ? std::to_string(g.anisotropy) : std::string("off")},
        {"texture_lod_bias", g.texture_lod_auto ? "auto" : "off"},
        {"smaa", g.smaa ? "1" : "0"},
        {"hdr", v.hdr ? "1" : "0"},
        {"frame_generation", g.frame_generation ? "1" : "0"},
        {"render_height", std::to_string(g.render_height)},
        {"frame_rate_priority", g.frame_rate_priority ? "1" : "0"},
        {"hd_textures", g.hd_textures ? "1" : "0"},
        {"low_graphics", v.low_graphics_saved ? "1" : "0"},
        {"audio_volume", std::to_string(v.audio_volume.load())},
    };
    const int cheats = v.cheats;
    for (int c = 0; c < CheatCount; ++c) keys.emplace_back(CheatKeys[c], (cheats >> c) & 1 ? "1" : "0");
    return keys;
}

std::mutex save_mutex;
// The display keys as Path() holds them: loaded at start, updated by each save.
std::vector<std::pair<std::string, std::string>> saved_keys;

bool Exists(const char* path) {
    FILE* file = std::fopen(path, "r");
    if (file) std::fclose(file);
    return file != nullptr;
}

// save_mutex held. Writes the display keys into Path() in place, from ReadPath()'s lines.
void WriteDisplay() {
    auto keys = DisplayKeys();
    saved_keys = keys;
    std::vector<std::string> lines;
    if (FILE* file = std::fopen(ReadPath(), "r")) {
        char line[1024];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of("\r\n") + 1);
            lines.push_back(text);
        }
        std::fclose(file);
    }
    for (std::string& line : lines) {
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        // An old window= line becomes output_resolution= (the same setting, renamed).
        const std::string name = line.substr(0, eq) == "window" ? "output_resolution" : line.substr(0, eq);
        const auto key = std::find_if(keys.begin(), keys.end(), [&](const auto& k) { return name == k.first; });
        if (key == keys.end()) continue;
        line = key->first + "=" + key->second;
        keys.erase(key);
    }
    for (const auto& [key, value] : keys) lines.push_back(key + "=" + value);
    FILE* file = std::fopen(Path(), "wb");
    if (!file) {
        std::printf("Settings: cannot write %s\n", Path());
        return;
    }
    for (const std::string& line : lines) std::fprintf(file, "%s\n", line.c_str());
    std::fclose(file);
    std::printf("Settings: saved display settings to %s\n", Path());
}

// Gives the save folder its own settings.ini at start: the default file copied as it is (the
// environment overrides stay out of it), or the display keys when there is none.
void CopyToSaveFolder() {
    const char* env = std::getenv("RESOGUN_CONFIG"); /* the launcher's or run.py's save folder */
    if (!env || !env[0] || Exists(Path())) return;
    const char* source = ReadPath();
    if (std::string_view(source) == Path()) {
        WriteDisplay();
        return;
    }
    FILE* in = std::fopen(source, "rb");
    if (!in) return;
    std::string data;
    char buffer[4096];
    for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), in)) > 0;) data.append(buffer, n);
    std::fclose(in);
    FILE* out = std::fopen(Path(), "wb");
    if (!out) {
        std::printf("Settings: cannot write %s\n", Path());
        return;
    }
    const bool ok = std::fwrite(data.data(), 1, data.size(), out) == data.size();
    if (std::fclose(out) != 0 || !ok) {
        std::printf("Settings: cannot write %s\n", Path());
        std::remove(Path());
        return;
    }
    std::printf("Settings: copied %s to %s\n", source, Path());
}

} // namespace

Values& Get() {
    static Values values;
    return values;
}

void Load() {
    auto& v = Get();
    const char* path = ReadPath();
    if (FILE* file = std::fopen(path, "r")) {
        char line[1024];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            Set(v, text.substr(0, eq), text.substr(eq + 1));
        }
        std::fclose(file);
        std::printf("Settings: %s\n", path);
        if (std::string_view(path) != Path()) std::printf("Settings: changes are saved to %s\n", Path());
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"RESOGUN_DISPLAY_MODE", "display_mode"}, {"RESOGUN_VSYNC", "vsync"},
        {"RESOGUN_TEARING", "tearing"},           {"RESOGUN_EARLY_PRESENT", "low_latency"},
        {"RESOGUN_MONITOR", "monitor"},           {"RESOGUN_WINDOW", "output_resolution"},
        {"RESOGUN_OUTPUT_RESOLUTION", "output_resolution"},
        {"RESOGUN_ASPECT_RATIO", "aspect_ratio"},
        {"RESOGUN_AUDIO_CHANNELS", "audio_channels"}, {"RESOGUN_AUDIO_VOLUME", "audio_volume"},
        {"RESOGUN_SKIP_INTRO", "skip_intro"},     {"RESOGUN_FRAME_RATE", "frame_rate"},
        {"RESOGUN_TITLE_BACK_EXITS", "title_back_exits"},
        {"RESOGUN_MISS_SHOT_FLASH", "miss_shot_flash"},
        {"RESOGUN_SHADER_POP_IN", "shader_pop_in"},
        {"RESOGUN_PREPARE_SHADERS", "prepare_shaders"},
        {"RESOGUN_FRAME_RATE_PRIORITY", "frame_rate_priority"},
        {"RESOGUN_COLLAB_ITEMS", "collab_items"}, {"RESOGUN_LANGUAGE", "language"},
        {"RESOGUN_RENDER_HEIGHT", "render_height"},
        {"RESOGUN_TEXTURE_PACK", "texture_pack"}, {"RESOGUN_TEXTURE_DUMP", "texture_dump"},
        {"RESOGUN_RENDER_RESOLUTION", "render_resolution"},
        {"RESOGUN_HDR", "hdr"},
        {"RESOGUN_FRAME_GENERATION", "frame_generation"},
        {"RESOGUN_SHARPENING", "sharpening"},
        {"RESOGUN_SMAA", "smaa"},
        {"RESOGUN_SHARPENING_STRENGTH", "sharpening_strength"},
        {"RESOGUN_ANISOTROPY", "anisotropy"},
        {"RESOGUN_TEXTURE_LOD_BIAS", "texture_lod_bias"},
    };
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env); value && value[0]) {
            Set(v, key, value);
        }
    }
    v.startup_monitor = v.monitor;
    // Low graphics: settings.ini's choice, or RESOGUN_LOW_GRAPHICS (--low-graphics 0 or 1) for this run only.
    // The preset's settings replace the others, which are kept in low_user for the next save.
    bool low = v.low_graphics_saved;
    if (const char* value = std::getenv("RESOGUN_LOW_GRAPHICS"); value && value[0]) low = Truthy(value);
    if (SwitchLowGraphics(v, low, true)) std::puts("Settings: Low graphics is on (720-line scene, no SMAA, no HD textures)");
    std::scoped_lock lock{save_mutex};
    saved_keys = DisplayKeys();
    CopyToSaveFolder();
}

void SaveDisplay() {
    std::scoped_lock lock{save_mutex};
    WriteDisplay();
}

void SetLowGraphics(bool on) {
    std::scoped_lock lock{save_mutex};
    auto& v = Get();
    v.low_graphics_saved = on;
    SwitchLowGraphics(v, on, false);
}

void SaveDisplayIfChanged() {
    std::scoped_lock lock{save_mutex};
    if (DisplayKeys() != saved_keys) WriteDisplay();
}

double DisplayRefresh() {
    static std::atomic<double> refresh{0.0};
    static std::atomic<long long> next_check{0};
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (now >= next_check.load(std::memory_order_relaxed)) {
        next_check.store(now + 500, std::memory_order_relaxed);
        refresh.store(ResogunWindowRefreshRate(), std::memory_order_relaxed);
    }
    return refresh.load(std::memory_order_relaxed);
}

int EffectiveFrameRate() {
    const auto& v = Get();
    const int rate = v.frame_rate.load(std::memory_order_relaxed);
    const double refresh = DisplayRefresh();
    if ((!v.vsync && v.tearing) || refresh <= 0.0) return rate;
    int best = ResogunGraphics::FrameRates[0];
    for (const int r : ResogunGraphics::FrameRates) {
        if (r <= rate && r <= refresh + 0.5) best = std::max(best, r);
    }
    return best;
}

} // namespace ResogunSettings

extern "C" int resogun_skip_intro(void) {
    return ResogunSettings::Get().skip_intro ? 1 : 0;
}

extern "C" int resogun_frame_rate_priority(void) {
    return ResogunSettings::Get().startup_frame_rate_priority ? 1 : 0;
}

extern "C" int resogun_language(void) {
    return ResogunSettings::Get().language;
}

extern "C" int resogun_collab_items(void) {
    return ResogunSettings::Get().collab_items;
}

namespace ResogunSettings {
float TextureLodBias() {
    const Values& v = Get();
    if (!v.texture_lod_auto) return 0.0f;
    // The render height in use: the setting, else the game's own (1080 in 60 FPS mode, else 1800).
    const int height = v.render_height > 0 ? v.render_height.load() : v.frame_rate_priority ? 1080 : 1800;
    // Half a mip level, not log2(height / 1080): at the window's own size the GPU already picks
    // finer levels for a taller render, so a full level per doubling would mostly add shimmer.
    return height > 1080 ? -std::min(0.5f, std::log2(float(height) / 1080.0f)) : 0.0f;
}
} // namespace ResogunSettings

extern "C" int resogun_miss_shot_flash(void) {
    return ResogunSettings::Get().miss_shot_flash.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" int resogun_shader_pop_in(void) {
    return ResogunSettings::Get().shader_pop_in.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" int resogun_prepare_shaders(void) {
    return ResogunSettings::Get().prepare_shaders.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" int resogun_title_back_exits(void) {
    return ResogunSettings::Get().title_back_exits.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" int resogun_frame_rate(void) {
    return ResogunSettings::EffectiveFrameRate();
}

extern "C" void resogun_set_frame_rate(int rate) {
    ResogunSettings::Get().frame_rate = rate;
}

extern "C" int resogun_hdr(void) {
    return ResogunSettings::Get().startup_hdr ? 1 : 0;
}

extern "C" int resogun_width_4k(void) {
    return ResogunSettings::Get().startup_width_4k.load();
}

extern "C" void resogun_set_width_4k(int width) {
    ResogunSettings::Get().startup_width_4k = width;
}

extern "C" int resogun_cheats(void) {
    return ResogunSettings::Get().cheats.load(std::memory_order_relaxed);
}

extern "C" int resogun_render_height(void) {
    return ResogunSettings::Get().startup_render_height;
}

extern "C" int resogun_render_4k(void) {
    return ResogunSettings::Get().startup_render_resolution == ResogunSettings::Render4k;
}
