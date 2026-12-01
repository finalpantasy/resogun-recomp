// SPDX-License-Identifier: GPL-2.0-or-later
// The Low graphics preset (resogun_settings.h): what it sets, and that turning it off puts the
// player's own values back.
#include <cassert>
#include <cstdio>

#include "../gpu/shim/resogun_settings.h"

using namespace ResogunSettings;

int main() {
    Values v;
    // The player's own choices: PS4 Pro, 1440 lines, 60 FPS mode, SMAA, HD textures, 8x, LOD, frame generation.
    v.render_resolution = Render4k;
    v.startup_render_resolution = Render4k;
    v.render_height = v.startup_render_height = 1440;
    v.frame_rate_priority = v.startup_frame_rate_priority = true;
    v.smaa = true;
    v.hd_textures = v.startup_hd_textures = true;
    v.anisotropy = 8;
    v.texture_lod_auto = true;
    v.frame_generation = v.startup_frame_generation = true;
    v.sharpening = true;
    v.vsync = false;
    v.frame_rate = 144;
    const GraphicsSnapshot own = CaptureGraphics(v);

    // At start: the preset replaces the eight settings and their start-up copies.
    assert(SwitchLowGraphics(v, true, true));
    assert(v.low_graphics);
    assert(CaptureGraphics(v) == LowGraphicsPreset());
    assert(v.render_resolution == Render4k && v.render_height == 720 && v.startup_render_height == 720);
    assert(v.frame_rate_priority && v.startup_frame_rate_priority);
    assert(!v.smaa && !v.hd_textures && !v.startup_hd_textures && v.anisotropy == 0 && !v.texture_lod_auto);
    assert(!v.frame_generation && !v.startup_frame_generation);
    assert(v.low_user == own); // kept for the save
    // Everything else stays the player's.
    assert(v.sharpening && !v.vsync && v.frame_rate == 144);

    // On again changes nothing, and does not overwrite the saved values with the preset.
    assert(!SwitchLowGraphics(v, true, true));
    assert(v.low_user == own);

    // Off live: the player's values come back; the start-up copies keep what this start used.
    assert(SwitchLowGraphics(v, false, false));
    assert(!v.low_graphics && CaptureGraphics(v) == own);
    assert(v.startup_render_height == 720); // read once, at start
    assert(!SwitchLowGraphics(v, false, false));

    // On live (the panel), then off at start: both ways round trip.
    assert(SwitchLowGraphics(v, true, false));
    assert(CaptureGraphics(v) == LowGraphicsPreset());
    assert(v.startup_render_height == 720 && CaptureGraphics(v).render_height == 720);
    assert(SwitchLowGraphics(v, false, true));
    assert(CaptureGraphics(v) == own && v.startup_render_resolution == Render4k && v.startup_hd_textures);

    // The preset needs PS4 Pro mode (render_height does nothing without it) and keeps the 60 FPS mode.
    assert(LowGraphicsPreset().render_resolution == Render4k && LowGraphicsPreset().frame_rate_priority);
    assert(LowGraphicsPreset().render_height > 0 && LowGraphicsPreset().render_height < 1080);
    // A player on PS4 mode (1080p) gets Pro mode from the preset and the old mode back after.
    Values p;
    p.render_resolution = p.startup_render_resolution = Render1080p;
    assert(SwitchLowGraphics(p, true, true) && p.startup_render_resolution == Render4k);
    assert(SwitchLowGraphics(p, false, true) && p.render_resolution == Render1080p && p.startup_render_resolution == Render1080p);
    std::puts("low graphics tests passed");
    return 0;
}
