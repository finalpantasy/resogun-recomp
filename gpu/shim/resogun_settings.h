// SPDX-License-Identifier: GPL-2.0-or-later
// User settings, read once at start from settings.ini (RESOGUN_CONFIG overrides the path) and then
// from environment variables, which win. One "key=value" per line, '#' starts a comment.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "resogun_graphics.h"

namespace ResogunSettings {

/// Speaker layout the game's 7.1 audio is mixed down to (src/runtime_audio.c): the playback
/// device's own, stereo, 5.1 or 7.1. settings.ini and RESOGUN_AUDIO_CHANNELS name them as below.
enum AudioChannels : int { AudioChannelsAuto = 0, AudioStereo, Audio51, Audio71, AudioChannelsCount };
inline constexpr std::string_view AudioChannelKeys[AudioChannelsCount] = {"auto", "stereo", "5.1", "7.1"};
/// A layout key (also "2.0", "6" and "8"); anything else is automatic.
inline int ParseAudioChannels(std::string_view value) {
    for (int c = 0; c < AudioChannelsCount; ++c) {
        if (value == AudioChannelKeys[c]) return c;
    }
    if (value == "2.0" || value == "2") return AudioStereo;
    if (value == "6") return Audio51;
    if (value == "8") return Audio71;
    return AudioChannelsAuto;
}
/// The Cheats page's switches (keys cheat_*), one bit each in Values::cheats, in this order; the
/// game reads them at each flip (src/runtime_game.c).
enum Cheat : int { CheatInvulnerability, CheatInfiniteLives, CheatInfiniteBombs, CheatBoostRecharge,
                   CheatOverdriveRecharge, CheatMaxWeapon, CheatNoMultiplierDecay, CheatCount };
inline constexpr std::string_view CheatKeys[CheatCount] = {"cheat_invulnerability", "cheat_infinite_lives",
                                                           "cheat_infinite_bombs", "cheat_boost_recharge",
                                                           "cheat_overdrive_recharge", "cheat_max_weapon_level",
                                                           "cheat_no_multiplier_decay"};

/// Size the game renders at (key render_resolution): the PS4's 1080p, or the PS4 Pro's 2160p
/// (PS4 Pro mode and a 3840x2160 video out, loader.c mount_boot_config_4k).
enum RenderResolution : int { Render1080p = 0, Render4k, RenderResolutionCount };
inline constexpr std::string_view RenderResolutionKeys[RenderResolutionCount] = {"1080p", "4k"};

/// The game's display width at 2160 lines for an output of w x h: 3840 (16:9) for a 16:9 output
/// (within 1%: 1366x768 is 16:9), else from 2880 (4:3) to 7680 (32:9), in steps of 16 so the
/// 1080p row and the checkerboard scene (both half) stay whole: 1920x1200 gives 3456, 2560x1080
/// gives 5120, 3440x1440 gives 5168. The engine is resized to it at start (src/runtime_game.c runtime_game_widen).
inline int WideWidth4k(int w, int h) {
    if (w <= 0 || h <= 0) return 3840;
    const double aspect = std::clamp(double(w) / h, 4.0 / 3.0, 32.0 / 9.0);
    const int width = int(2160.0 * aspect / 16.0 + 0.5) * 16;
    return std::abs(width - 3840) <= 3840 / 100 ? 3840 : width;
}

/// "21:9" and the like for a size (within 3%: 2560x1080 and 3440x1440 are 21:9), else "2.10:1".
inline std::string AspectLabel(int w, int h) {
    static constexpr struct { double ratio; const char* name; } known[] = {
        {5.0 / 4, "5:4"}, {4.0 / 3, "4:3"}, {16.0 / 10, "16:10"}, {16.0 / 9, "16:9"},
        {21.0 / 9, "21:9"}, {32.0 / 10, "32:10"}, {32.0 / 9, "32:9"},
    };
    if (w <= 0 || h <= 0) return "";
    const double ratio = double(w) / h;
    for (const auto& k : known) {
        if (std::abs(ratio / k.ratio - 1.0) <= 0.03) return k.name;
    }
    char text[16];
    std::snprintf(text, sizeof text, "%.2f:1", ratio);
    return text;
}

/// The picture's shape (key aspect_ratio, RESOGUN_ASPECT_RATIO): 16:9 (the PS4's, the default),
/// 4:3, 16:10, 21:9 or 32:9. A window takes sizes of that shape; fullscreen picks one from the screen.
enum AspectRatio : int { Aspect4x3, Aspect16x9, Aspect16x10, Aspect21x9, Aspect32x9, AspectRatioCount };
inline constexpr std::string_view AspectRatioKeys[AspectRatioCount] = {"4:3", "16:9", "16:10", "21:9", "32:9"};
inline constexpr double AspectRatioValues[AspectRatioCount] = {4.0 / 3.0, 16.0 / 9.0, 16.0 / 10.0, 21.0 / 9.0, 32.0 / 9.0};

/// The AspectRatio a size is (as AspectLabel names it: 2560x1080 and 3440x1440 are 21:9), -1 none.
inline int AspectRatioOf(int w, int h) {
    const std::string label = AspectLabel(w, h);
    for (int r = 0; r < AspectRatioCount; ++r) {
        if (label == AspectRatioKeys[r]) return r;
    }
    return -1;
}

/// The largest size of `ratio` within w x h, in even pixels: w x h itself when it has that shape.
inline std::pair<int, int> FitAspect(int w, int h, int ratio) {
    if (w <= 0 || h <= 0 || AspectRatioOf(w, h) == ratio) return {w, h};
    const double aspect = AspectRatioValues[std::clamp(ratio, 0, AspectRatioCount - 1)];
    if (double(w) / h > aspect) return {int(h * aspect / 2.0 + 0.5) * 2, h};
    return {w, int(w / aspect / 2.0 + 0.5) * 2};
}

/// What a fullscreen mode shows for `ratio` on a screen with this desktop and these fullscreen
/// modes: `mode` is the display mode to switch to ({0, 0}: keep the desktop's) and `picture` the
/// game's size within it. Borderless keeps the desktop and fits the shape in it; exclusive
/// fullscreen takes the largest mode of that shape, else the desktop's with the shape fitted.
struct FullscreenChoice {
    std::pair<int, int> mode, picture;
};
inline FullscreenChoice PickFullscreen(bool exclusive, int ratio, std::pair<int, int> desktop,
                                       const std::vector<std::pair<int, int>>& modes) {
    if (exclusive) {
        std::pair<int, int> best{0, 0};
        for (const auto& m : modes) {
            if (AspectRatioOf(m.first, m.second) == ratio && m.first * m.second > best.first * best.second) best = m;
        }
        if (best.first > 0) return {best, best};
    }
    return {{0, 0}, FitAspect(desktop.first, desktop.second, ratio)};
}

/// The size of `sizes` (all of one shape) nearest in height to `height`; {0, 0} when empty.
inline std::pair<int, int> NearestHeight(const std::vector<std::pair<int, int>>& sizes, int height) {
    std::pair<int, int> best{0, 0};
    for (const auto& s : sizes) {
        if (!best.first || std::abs(s.second - height) < std::abs(best.second - height)) best = s;
    }
    return best;
}

/// The settings the Low graphics preset takes over (key low_graphics). It is pure data so the
/// preset can be checked in a unit test: LowGraphicsPreset() holds the cheap values, and
/// settings.ini keeps the player's own while the preset is on (Values::low_user).
struct GraphicsSnapshot {
    int render_resolution = Render4k;  ///< Render4k: PS4 Pro mode, which render_height needs
    int render_height = 0;
    bool frame_rate_priority = true;
    bool smaa = false;
    bool hd_textures = true;
    int anisotropy = 0;
    bool texture_lod_auto = false;
    bool frame_generation = false;
    bool operator==(const GraphicsSnapshot&) const = default;
};
/// The preset: PS4 Pro mode with a 720-line scene (FSR upscales it to the window) and the 60 FPS mode
/// kept, no SMAA, no texture pack, no raised filtering or texture LOD, no frame generation.
/// Sharpening (FSR) and VSync stay the player's. Measured on the course tee: the game's own size
/// costs about 8.0 ms of GPU per frame, 720 lines 6.0 ms and 540 lines 5.3 ms.
inline constexpr GraphicsSnapshot LowGraphicsPreset() {
    return {Render4k, 720, true, false, false, 0, false, false};
}

struct Values {
    /// ResogunGraphics::DisplayMode (key display_mode: windowed, borderless, fullscreen);
    /// borderless by default, so the picture is scaled to the desktop resolution.
    std::atomic<int> display_mode{ResogunGraphics::Borderless};
    std::atomic<bool> vsync{true};
    /// With VSync off: present at once, tearing allowed (Vulkan Immediate), instead of the newest
    /// frame at each refresh (Mailbox, which some drivers hold to twice the refresh rate).
    std::atomic<bool> tearing{false};
    /// Low latency (key low_latency, RESOGUN_EARLY_PRESENT): a finished frame goes to the
    /// display at once instead of at the next vblank tick, one refresh sooner; the game still
    /// sees its flip at the tick (VideoOutDriver::SubmitFlipInternal). Off by default.
    std::atomic<bool> low_latency{false};
    /// SDL display index the window opens on, -1 the primary (key monitor, RESOGUN_MONITOR).
    std::atomic<int> monitor{-1};
    int startup_monitor = -1;
    std::vector<int> monitors; ///< SDL indices, populated before the guest starts
    std::vector<std::string> monitor_names; ///< SDL's name of each of `monitors`
    /// AspectRatio (key aspect_ratio): the shape of the window's sizes and of what the fullscreen
    /// modes pick. The game takes the shape it starts with (startup_width_4k).
    std::atomic<int> aspect_ratio{Aspect16x9};
    int startup_aspect_ratio = Aspect16x9;
    /// Window size (key output_resolution, "1920x1080"), of aspect_ratio's shape (another is moved
    /// to the nearest of `resolutions` at start). The window follows changes.
    std::atomic<int> window_width{1920}, window_height{1080};
    /// Window sizes of each AspectRatio that fit the start display's desktop, largest first: its
    /// fullscreen modes of that shape and the common sizes of it. Listed before the guest starts.
    std::vector<std::pair<int, int>> resolutions[AspectRatioCount];
    /// The start display's fullscreen modes and desktop size (PickFullscreen's screen).
    std::vector<std::pair<int, int>> modes;
    int desktop_width = 0, desktop_height = 0;
    /// What the fullscreen modes show now (PickFullscreen's picture), set by the window thread.
    std::atomic<int> fullscreen_width{0}, fullscreen_height{0};
    /// WideWidth4k of the game's size at start (the window's, or the fullscreen pick): its display
    /// width at 2160 lines, 3840 at 16:9. Read once, before the game starts.
    std::atomic<int> startup_width_4k{3840};
    /// Skip the start-up logos and notices: the game starts with its own -nosplash switch
    /// (src/loader.c); read once, before the game starts. On by default.
    bool skip_intro = true;
    /// Everybody's Golf: the game's display option reads as frame rate priority, its 60 FPS mode
    /// (src/runtime_game.c); read once, before the game starts (startup_frame_rate_priority). On by
    /// default. The Display Settings panel saves a change for the next start.
    bool startup_frame_rate_priority = true;
    /// Everybody's Golf: the tie-in outfits no add-on grants (Level-5, Final Fantasy 30th, Atelier,
    /// Famitsu): 1 unlocked (granted with the add-ons, src/runtime_game.c, the default), 2 earn
    /// (sold in the shop, src/runtime_collab.c), 0 original (locked; also GOLF_ENTITLEMENTS=original),
    /// 3 classic and 4 hardcore (won in the collab cups the title server runs, also sold in the shop:
    /// 500 coins a part in classic, the earn prices in hardcore). Read once, before the game starts.
    int collab_items = 1;
    /// Everybody's Golf: the system language the game reads (sceSystemServiceParamGetInt, src/
    /// runtime_services.c), as a PS4 language ID. The disc (CUSA04687) has four: 1 English (the
    /// default), 2 French, 17 Portuguese (Brazil) and 20 Spanish (Latin America); the game uses
    /// English for any other. Key language: a name below or an ID. Read once, before the game starts.
    int language = 1;
    std::atomic<bool> frame_rate_priority{true};
    /// Everybody's Golf in PS4 Pro mode: the height the game renders its scene at, 16:9 (1080,
    /// 1440, 1800, 2160 or 2880), in either display mode (src/runtime_game.c); 0 leaves it to the
    /// game: 3200x1800 in resolution priority, 1920x1080 in frame rate priority. Read once at start
    /// (startup_render_height); the Display Settings panel changes it live up to what the memory
    /// pool set up at start holds (runtime_game_golf_set_render_height).
    int startup_render_height = 0;
    std::atomic<int> render_height{0};
    /// Whether the texture pack is drawn (key hd_textures, on by default). With a pack indexed at
    /// start the Display Settings panel switches it live; off at start, the pack is not read.
    bool startup_hd_textures = true;
    std::atomic<bool> hd_textures{true};
    /// Texture packs (gpu/shadps4/video_core/texture_cache/texture_pack.h): the folder of
    /// replacement PNGs, and a folder to dump the game's textures into; empty: off. Read once.
    std::string texture_pack, texture_dump;
    /// Back (Circle) on the title screen asks whether to close the game (src/runtime_pad.c and
    /// the overlay's exit prompt); read at each press. On by default.
    std::atomic<bool> title_back_exits{true};
    /// Everybody's Golf: the full-screen inverted flash the game draws when a swing is judged a miss
    /// (resogun_miss_flash.h). Off by default; read at each draw of that shader.
    std::atomic<bool> miss_shot_flash{false};
    /// Objects whose pipeline is still being built on a first visit are drawn a few frames late
    /// instead of the game pausing for it (Rasterizer, WaitDeferredPipeline). Off by default.
    std::atomic<bool> shader_pop_in{false};
    /// Builds the shaders of the whole game once, before the first start, instead of pausing for
    /// each at its first draw (PipelineCache::PrepareShaders). On by default; read at start.
    std::atomic<bool> prepare_shaders{true};
    /// The game's frame rate: 30, 60, 90, 120, 144 or 180 (ResogunGraphics::FrameRates). The PS4 vblank
    /// (videoout driver) and the engine's target frame rate (src/runtime_game.c, at each flip)
    /// follow it, so the game speed stays the same; the Display Settings panel changes it live.
    std::atomic<int> frame_rate{60};
    /// Speaker layout of the game's audio (AudioChannels), read when the game opens its ports.
    std::atomic<int> audio_channels{AudioChannelsAuto};
    /// Master volume of the game's audio, 0..100 percent (settings.ini audio_volume); live, applied per buffer.
    std::atomic<int> audio_volume{100};
    /// RenderResolution, 4k by default; read once, before the game starts.
    int startup_render_resolution = Render4k;
    /// What the Display Settings pages save for the next start.
    std::atomic<int> render_resolution{Render4k};
    /// FSR 1 RCAS sharpening of the picture as the window shows it (key sharpening,
    /// RESOGUN_SHARPENING; on by default): the presenter reads it at each frame.
    std::atomic<bool> sharpening{true};
    /// RCAS strength (key sharpening_strength: soft, default, strong; RESOGUN_SHARPENING_STRENGTH):
    /// an index into SharpeningStrengths; the presenter reads it at each frame.
    std::atomic<int> sharpening_strength{1};
    /// Anisotropic filtering override of the game's linear samplers (key anisotropy: off, 4, 8, 16;
    /// RESOGUN_ANISOTROPY): 0 keeps the game's own, else the level it is raised to at least.
    std::atomic<int> anisotropy{0};
    /// Texture LOD bias for render sizes above 1080 lines (key texture_lod_bias: off, auto;
    /// RESOGUN_TEXTURE_LOD_BIAS): auto sharpens by half a mip level above 1080 lines.
    std::atomic<bool> texture_lod_auto{false};
    /// SMAA 1x anti-aliasing of the game's picture at its render size (key smaa, RESOGUN_SMAA;
    /// off by default, the game's own look): the presenter reads it at each frame.
    std::atomic<bool> smaa{false};
    /// HDR output (key hdr, RESOGUN_HDR; off by default): the game is told the display takes
    /// BT.2020 PQ and switches its own output to HDR. Read once, before the game starts.
    bool startup_hdr = false;
    std::atomic<bool> hdr{false};
    /// NVIDIA DLSS Frame Generation (key frame_generation, RESOGUN_FRAME_GENERATION; off by
    /// default): a generated frame before each game frame (resogun_streamline.cpp). Vulkan has to
    /// come from Streamline's interposer, so turning it on takes a restart; off is at once.
    bool startup_frame_generation = false;
    std::atomic<bool> frame_generation{false};
    /// Low graphics (key low_graphics, RESOGUN_LOW_GRAPHICS / --low-graphics, off by default): the
    /// settings of LowGraphicsPreset() are in force. low_graphics is what runs now; low_graphics_saved
    /// is what settings.ini says (the command line only changes the run). While it is on, the keys
    /// the preset takes over are saved from low_user, the player's own values, so turning it off
    /// puts them back. Read at start; the Display Settings panel switches it (SetLowGraphics).
    std::atomic<bool> low_graphics{false};
    std::atomic<bool> low_graphics_saved{false};
    GraphicsSnapshot low_user;
    /// Whether the window's display offers an HDR10 surface: -1 not known yet, set by the
    /// swapchain (vk_swapchain.cpp).
    std::atomic<int> hdr_display{-1};
    /// The cheats on (1 << Cheat), all off by default: the Cheats page (L3+R3) changes them live.
    std::atomic<int> cheats{0};
};

Values& Get();

/// The preset's settings as `v` holds them now.
inline GraphicsSnapshot CaptureGraphics(const Values& v) {
    return {v.render_resolution, v.render_height, v.frame_rate_priority, v.smaa, v.hd_textures,
            v.anisotropy, v.texture_lod_auto, v.frame_generation};
}
/// Puts a snapshot's settings into `v`. With `startup`, also the ones read once before the game
/// starts (the start-up copies); live, those only take effect at the next start.
inline void ApplyGraphics(Values& v, const GraphicsSnapshot& g, bool startup) {
    v.render_resolution = g.render_resolution;
    v.render_height = g.render_height;
    v.frame_rate_priority = g.frame_rate_priority;
    v.smaa = g.smaa;
    v.hd_textures = g.hd_textures;
    v.anisotropy = g.anisotropy;
    v.texture_lod_auto = g.texture_lod_auto;
    v.frame_generation = g.frame_generation;
    if (startup) {
        v.startup_render_resolution = g.render_resolution;
        v.startup_render_height = g.render_height;
        v.startup_frame_rate_priority = g.frame_rate_priority;
        v.startup_hd_textures = g.hd_textures;
        v.startup_frame_generation = g.frame_generation;
    }
}
/// Turns the preset on or off in `v`: on keeps the player's values in low_user and applies the
/// preset; off puts low_user back. Returns whether anything changed.
inline bool SwitchLowGraphics(Values& v, bool on, bool startup) {
    if (v.low_graphics.load() == on) return false;
    if (on) {
        v.low_user = CaptureGraphics(v);
        ApplyGraphics(v, LowGraphicsPreset(), startup);
    } else {
        ApplyGraphics(v, v.low_user, startup);
    }
    v.low_graphics = on;
    return true;
}
/// Turns the preset on or off from the Display Settings panel and saves the choice for the next start.
void SetLowGraphics(bool on);

/// Reads the file, then the environment overrides. Called once at start. When the save folder has
/// no settings.ini yet (Path()), the default file is copied there so it always holds one.
void Load();

/// Writes the display keys (display_mode, monitor, aspect_ratio, window, vsync, tearing, frame_rate,
/// render_resolution, sharpening, smaa, hdr, low_graphics) and the cheat_* keys into Path() in place: their lines are replaced, missing ones
/// appended, the rest kept (from the default file until Path() exists).
void SaveDisplay();

/// SaveDisplay() when a display key differs from what Path() holds: called as the game closes, so
/// a change made on a page that was still open is not lost.
void SaveDisplayIfChanged();

/// Refresh rate of the window's display in Hz (0 unknown), looked up at most every 500 ms.
double DisplayRefresh();

/// Sharpness values of RCAS (FSR's exp2(-stops)): soft (1 stop), the default (0.25 stop), strong (none).
inline constexpr float SharpeningStrengths[3] = {0.5f, 0.8409f, 1.0f};
/// The mip bias the texture LOD option adds to the game's samplers at the current render height
/// (0 when off, or at 1080 lines and below).
float TextureLodBias();

/// The frame rate the game runs at: frame_rate, lowered to the highest of FrameRates the window's
/// display refreshes at, since a frame shown later than the engine's target slows the game (it
/// does not skip frames). VSync off with tearing is not bound to the refresh. Any thread.
int EffectiveFrameRate();

} // namespace ResogunSettings
