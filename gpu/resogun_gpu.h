/* C interface of the GPU library (gpu/): shadPS4's Liverpool/Vulkan video core,
 * GnmDriver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef RESOGUN_GPU_H
#define RESOGUN_GPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
    const char *splash;         /* start-up picture (the dump's sce_sys/pic1.png), NULL: none */
} ResogunGpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void resogun_gpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int resogun_gpu_init(const ResogunGpuConfig *config);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t resogun_gpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int resogun_gpu_handle_fault(void *ucontext, void *address);
/* Keyboard text entry through the game window (IME dialog). begin returns 0 when
 * no window exists; poll returns 0 typing, 1 confirmed, 2 cancelled (UTF-8 text). */
int resogun_gpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int resogun_gpu_text_input_poll(char *out_utf8, uint64_t size);
/* A list for the player to choose from, drawn over the game (save list). images: a PNG path per
 * item drawn beside it (NULL array or entry: none). begin: 0 when no window exists.
 * poll: -1 while open, -2 cancelled, else the chosen index. */
int resogun_gpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus);
int resogun_gpu_choice_poll(void);
/* Confirmation with a separate preview of the new save; PNG data is decoded before returning. */
int resogun_gpu_choice_confirm(const char *title, const char *const *items, int count, int focus,
                                 const unsigned char *png, uint64_t size, const char *caption, const char *unavailable);
/* 1 while a dialog (save list, text entry) is shown: the game's pad input is held neutral. */
int resogun_gpu_overlay_captures_input(void);
/* Opens the Display Settings panel (F10, or Select held for 2 s: runtime_pad.c); 1 while it is open. */
void resogun_display_settings_open(void);
int resogun_display_settings_is_open(void);
/* Opens the Cheats page (L3+R3: runtime_pad.c). Any thread. */
void resogun_cheats_open(void);
/* The cheats on, one bit each (runtime_game.c): 1 invulnerability, 2 infinite lives, 4 infinite
 * bombs, 8 boost recharges at once, 16 overdrive recharges at once, 32 maximum weapon level, 64 no
 * score multiplier decay. settings.ini cheat_* and the
 * Cheats page set them; any thread. */
int resogun_cheats(void);
/* Asks "Exit Resogun?" (No focused); Yes closes the game as closing its window does. Any thread. */
void resogun_exit_prompt_open(void);
/* settings.ini title_back_exits (RESOGUN_TITLE_BACK_EXITS, default on): Back on the title screen
 * opens the exit prompt (runtime_pad.c). Any thread. */
int resogun_title_back_exits(void);
/* settings.ini miss_shot_flash (RESOGUN_MISS_SHOT_FLASH, default off): 1 draws the inverted
 * full-screen flash the game shows on a missed swing. Any thread. */
int resogun_miss_shot_flash(void);
/* settings.ini shader_pop_in (RESOGUN_SHADER_POP_IN, default off): 1 draws objects whose pipeline
 * is still building a few frames late instead of pausing the game for it. Any thread. */
int resogun_shader_pop_in(void);
/* settings.ini prepare_shaders (RESOGUN_PREPARE_SHADERS, default on): 1 builds the game's shaders
 * once, before the first start. Any thread. */
int resogun_prepare_shaders(void);
/* Ends the game as closing its window does (any thread). */
void resogun_gpu_request_quit(void);
/* 1 when settings.ini render_resolution (RESOGUN_RENDER_RESOLUTION) is 4k: the game runs in PS4
 * Pro mode with a 3840x2160 video out. Valid once resogun_gpu_init returned. */
int resogun_render_4k(void);
/* The game's display width at 2160 lines: 3840 (16:9) for a 16:9 or narrower output, up to 7680
 * (32:9) for a wider one; the output at start decides (the window's size, the desktop's in
 * borderless). The video out is that wide (half with render_resolution=1080p) and
 * runtime_game_widen widens the engine to match. Valid once resogun_gpu_init returned. */
int resogun_width_4k(void);
/* Sets it back (3840) when the engine could not be widened; before the game opens its video out. */
void resogun_set_width_4k(int width);
/* 1 when settings.ini hdr (RESOGUN_HDR) is on: the video out offers BT.2020 PQ when the display
 * has an HDR10 surface, and the game then outputs HDR. Valid once resogun_gpu_init returned. */
int resogun_hdr(void);
/* 1 when settings.ini skip_intro (RESOGUN_SKIP_INTRO, default on) is on: the game starts without
 * its start-up logos and notices (-nosplash). Valid once resogun_gpu_init returned. */
int resogun_skip_intro(void);
/* settings.ini frame_rate_priority (RESOGUN_FRAME_RATE_PRIORITY, default on): Everybody's Golf runs
 * in its PS4 Pro frame rate priority mode (60 FPS). Valid once resogun_gpu_init returned. */
int resogun_frame_rate_priority(void);
/* settings.ini collab_items (RESOGUN_COLLAB_ITEMS): Everybody's Golf's tie-in outfits that no add-on
 * grants: 1 unlocked (default), 2 earn (sold in the shop), 0 original, 3 classic and 4 hardcore (won
 * in the server's collab cups, also sold in the shop). Valid once resogun_gpu_init returned. */
int resogun_collab_items(void);
/* settings.ini language (RESOGUN_LANGUAGE): the PS4 system language ID the game reads (1 English,
 * 2 French, 17 Portuguese (Brazil), 20 Spanish (Latin America)). Valid once resogun_gpu_init returned. */
int resogun_language(void);
/* settings.ini render_height (RESOGUN_RENDER_HEIGHT): Everybody's Golf's scene height in PS4 Pro
 * mode, 16:9; 0 leaves it to the game. Valid once resogun_gpu_init returned. */
int resogun_render_height(void);
/* settings.ini frame_rate (RESOGUN_FRAME_RATE): 30, 60, 90, 120, 144 or 180; the Display Settings panel
 * changes it while the game runs. The PS4 vblank runs at it and the engine's target frame rate is set to
 * match at each flip (runtime_game.c). Valid once resogun_gpu_init returned; any thread. */
int resogun_frame_rate(void);
/* Sets frame_rate (one of 30, 60, 90, 120, 144, 180) until the next start; any thread. */
void resogun_set_frame_rate(int rate);
/* sceCommonDialogInitialize ran (runtime_services.c): the upstream dialog libraries check it. */
void resogun_gpu_common_dialog_initialized(void);
/* Speaker layout for the game's 7.1 audio (settings.ini audio_channels): 0 automatic (the
 * device's), 1 stereo, 2 5.1, 3 7.1. Read when an audio port is opened. */
int resogun_gpu_audio_channels(void);
/* Master volume of the game's audio, 0..100 percent (settings.ini audio_volume), read live. */
int resogun_gpu_audio_volume(void);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned resogun_gpu_symbol_count(void);
/* Yields of threads waiting for guest memory copies (CPU report). */
unsigned long long resogun_gpu_copy_yields(void);
/* End-of-run report: GPU command thread waits by reason and call site. */
void resogun_gpu_sync_report(void);
/* Frames handed to the presenter since start (hang dump). */
unsigned long long resogun_gpu_flips(void);
/* Nonzero while the Cheats page is open: the game is held at its next flip (runtime_game.c) and
 * the presenter shows its last frame under the page. */
int resogun_game_held(void);
/* A notice in the corner for `milliseconds` (any thread; the runtime's messages to the player). */
void resogun_gpu_notice(const char *text, int milliseconds);
/* Trophy unlocked (any thread): its name and grade ("" when unknown) as a notice in the corner for
 * 4 s. The other arguments are kept for the runtime's call: id, description and PNG icon. */
void resogun_gpu_toast_trophy(int id, const char *title, const char *detail, const char *grade,
                                 const unsigned char *png, uint64_t png_size);
#ifdef __cplusplus
}
#endif
#endif
