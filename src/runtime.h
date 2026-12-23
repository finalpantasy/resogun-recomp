#ifndef RESOGUN_RUNTIME_H
#define RESOGUN_RUNTIME_H
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in resogun_longjmp
 * (gpu/shim/resogun_toggles.h uses the same buffer type). */
typedef resogun_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) resogun_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (loader.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Debug: access faults on a thread that sets this are logged (first 40). */
extern __thread int runtime_fault_trace;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
/* RESOGUN_SLOW_WAITS=<ms>: log guest blocking calls (locks, waits, reads) longer than that.
 * runtime_wait_begin() returns 0 when it is off; runtime_wait_end() then does nothing. */
uint64_t runtime_wait_begin(void);
void runtime_wait_end(const char *what,uint64_t start,const char *detail,long long arg);
/* The calling guest thread's name ("host" off guest threads), for diagnostics. */
const char *runtime_current_thread_name(void);
/* The floating-point state a PS4 gives its threads (runtime_thread.c). */
void runtime_orbis_fpu(void);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
/* libc.prx's thread-local destructor runner (_sceKernelSetThreadDtors); NULL until it registers. */
extern GuestCallback runtime_guest_thread_dtors, runtime_guest_thread_atexit_count, runtime_guest_thread_atexit_report;
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
/* Called at the end of runtime_report (the loader adds its own counters). */
void runtime_set_report_hook(void (*hook)(void));
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
/* Host access to guest memory past page protection, through the backing view: write_backing
 * returns 0 when part of the range is unmapped, and skips GPU tracking. */
int runtime_memory_write_backing(uintptr_t address, const void *data, uint64_t size);
void runtime_memory_read_backing(uintptr_t address, void *data, uint64_t size);
/* Logs "Game: ..." (param.sfo TITLE_ID and APP_VER, and the eboot's SHA-256 from analysis.json
 * beside the image). */
void runtime_game_identify(const char *title_id, const char *app_version, const char *app0, const char *image_path);
/* The loaded image, for runtime_game_frame_rate. */
void runtime_game_set_image(unsigned char *image);
/* At each flip, on the game's thread (videoout, gnmdriver): settings.ini frame_rate onto the
 * engine's frame clock when they differ. */
void runtime_game_frame_rate(void);
/* A picture other than 16:9 (width_4k = resogun_width_4k(), not 3840): the engine's display size
 * table and scene targets are resized to it. At load, before the image is protected. 0, with a
 * log line, when the image is not eboot 01.10 as expected. */
int runtime_game_widen(unsigned char *image, uint32_t width_4k);
/* The width a render script's target of width x height (named `name`) gets: 16:9 and 8:9
 * (checkerboard) sizes scale by width_4k/3840; the main menu's panels keep theirs. */
/* The Cheats page's hooks (runtime_game.c): at load, before the image is protected. 0, with a log
 * line, when the image is not eboot 01.10 as expected. Which cheats are on is read at each flip. */
int runtime_game_cheats(unsigned char *image);
/* Everybody's Golf 1.17, settings.ini frame_rate_priority on: the game's frame rate priority
 * option, held on, keeps 60 Hz flips in every scene (runtime_game.c). At load, after imports are
 * bound and before the image is protected; 0 when the option is off or (with a log line) when the
 * eboot is not 1.17. */
int runtime_game_golf_sixty(unsigned char *image);
int runtime_game_golf_resolution(unsigned char *image);
int runtime_game_golf_cb_order(unsigned char *image);
int runtime_game_golf_collab(unsigned char *image);
/* Everybody's Golf 1.17: online rooms each get their own wind (runtime_game.c). At load, like the
 * patches above. runtime_game_golf_wind_room gives the room the game is in (0: none). */
int runtime_game_golf_room_wind(unsigned char *image);
void runtime_game_golf_wind_room(uint64_t room);
/* The tie-in parts runtime_game_golf_collab grants (savedataIDs). */
const uint16_t *runtime_game_golf_collab_list(size_t *count);
/* runtime_collab.c: the shop archive's patched copy for collab_items=earn, in place of `host`. */
void runtime_collab_redirect(const char *guest,char *host,size_t size);
int runtime_collab_patch_archive(const unsigned char *data,size_t size,unsigned char **out,size_t *out_size,
                                 unsigned *opened,unsigned *added);
int runtime_game_golf_set_render_height(int height);
int runtime_game_golf_render_height_limit(void);
uint32_t runtime_game_wide_width(const char *name, uint32_t width, uint32_t height, uint32_t width_4k);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
/* TLS module ids 2..RUNTIME_TLS_MODULES-1 (link.py numbers every module with TLS). */
#define RUNTIME_TLS_MODULES 32
/* A module of the linked image (RGIMAGE6, link.py). Addresses are image offsets. Deferred
 * modules are mapped and relocated at boot but start only when the game loads them. */
#define RUNTIME_MODULE_DEFERRED 1
typedef struct { char nid[16]; uint64_t address, kind; } RuntimeModuleExport;
typedef struct {
    uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module, flags, procparam;
    char name[64];
    uint64_t export_count;
    RuntimeModuleExport *exports;
    int started;
    /* sceKernelGetModuleInfoForUnwind, image offsets (RGIMAGE7): .eh_frame_hdr (0: none),
     * .eh_frame and its size, first segment and its size. */
    uint64_t eh_frame_hdr, eh_frame, eh_frame_size, seg0, seg0_size;
} RuntimeModule;
/* The loader hands over its module table once the image is mapped (runtime_module.c), and the
 * eboot's record (base 0, size up to the first module, name and unwind fields). */
void runtime_module_register(unsigned char *image, RuntimeModule *modules, uint64_t count);
void runtime_module_set_main(const RuntimeModule *main);
/* Candidate guest return addresses on this thread's stack as "Module.prx+0xoffset" (traces). */
void runtime_guest_backtrace(char *out, size_t size, int max);
/* RESOGUN_THROW_TRACE=1: log guest C++ throws (after runtime_module_set_main). */
void runtime_throw_trace_install(void);
/* RESOGUN_VERBOSE=1: log routine events too (runtime.c). */
int runtime_verbose(void);
uintptr_t runtime_module_resolve(const char *name);
void runtime_module_report(void);
/* Starts a linked module by file name ("libSceNpToolkit2.prx") unless it already runs: its
 * handle (>0) and, for a new start, the start routine's result; or a negative SCE error. */
int32_t runtime_module_start(const char *file, uint64_t args, const void *argp, int32_t *result);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
/* Counts a guest sched_yield (zero_sleep 0) or a zero-length sleep (1) for the report. */
void runtime_thread_count_yield(int zero_sleep);
/* Exits the calling guest thread if scePthreadCancel marked it (a cancellation point). */
void runtime_thread_testcancel(void);
/* True when scePthreadCancel marked the calling guest thread (testcancel would exit it). */
int runtime_thread_cancel_pending(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
/* The stack the calling thread runs guest code on, when it is not the one the host gave it (Linux:
 * the guest main stack below 1 TiB): scePthreadAttrGet reports it. */
void runtime_thread_set_stack(void *low, uint64_t size);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
uintptr_t runtime_eventflag_resolve(const char *name);
void runtime_eventflag_report(void);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
/* An extra folder of add-ons next to <user>/addcont/ (its <title_id>/ subfolder when it has one). */
void runtime_content_extra_dir(const char *folder,const char *title_id);
void runtime_content_set_title(const char *title_id);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
void runtime_kernel_set_neo_mode(int enabled);
/* 1 in PS4 Pro mode: set before the guest runs, so the direct memory pool can size itself from it. */
int runtime_kernel_neo_mode(void);
void runtime_memory_want_pool(uint64_t mb);
/* skip_intro's title screen press (runtime_pad.c): the AvPlayer reports title.mp4 starting (1) and
 * its player going away (0). */
void runtime_pad_title_movie(int playing);
/* The controller speaker (runtime_pad.c), played by AudioOut's pad speaker ports: the open gamepad's
 * kind when it is a DualShock 4 or DualSense on USB, where the speaker is behind the pad's own USB
 * audio device, else RUNTIME_PAD_SPEAKER_NONE. */
enum { RUNTIME_PAD_SPEAKER_NONE, RUNTIME_PAD_SPEAKER_DS4, RUNTIME_PAD_SPEAKER_DUALSENSE };
int runtime_pad_speaker(void);
/* 1 while a pad speaker port plays on the controller's audio device: a DualSense sends that audio to
 * its speaker instead of its headphone jack. 0 puts the jack back. */
void runtime_pad_speaker_route(int on);
/* 1 once a second gamepad has connected (runtime_pad.c): UserService then logs user 2 in. */
int runtime_pad_second_user(void);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
/* Offline networking (POSIX sockets, libSceHttp extras), PSN libraries and their dialogs, and
 * devices the PC lacks (camera, Audio3d, social screen): runtime_net.c, runtime_np.c, runtime_devices.c. */
uintptr_t runtime_net_resolve(const char *name);
uintptr_t runtime_np_resolve(const char *name);
/* Everybody's Golf's local PSN account (runtime_golf.c): set from the title id before imports resolve. */
void runtime_golf_set_title(const char *title_id);
int runtime_golf_local_account(void);
uint16_t runtime_golf_peer_socket_port(int32_t id);
/* The players in this player's online lobby, itself included; 0 offline. */
int runtime_golf_players(void);
enum { GOLF_LOBBY_REQUEST_BYTES=36, GOLF_LOBBY_RESPONSE_BYTES=920 };
int runtime_golf_lobby_exchange(const uint8_t *request,uint8_t *response,size_t *length);
/* Up to 64 packets each way (GOLF_RUDP_BATCH; server/lobby_registry.py PACKETS_PER_EXCHANGE): 36 + 64 * 16
 * request header bytes and 12 + 64 * 24 reply header bytes around at most 65536 payload bytes. */
enum { GOLF_PEER_REQUEST_MIN=36, GOLF_PEER_REQUEST_MAX=66596, GOLF_PEER_RESPONSE_MAX=67084 };
int runtime_golf_peer_exchange(const uint8_t *request,size_t size,uint8_t *response,size_t *length);
enum { GOLF_CHANNEL_REQUEST_BYTES=28, GOLF_CHANNEL_RESPONSE_BYTES=12, GOLF_CHANNEL_RESPONSE_MAX=20 };
int runtime_golf_channel_exchange(const uint8_t *request,uint8_t *response,size_t *length);
enum { GOLF_TRANSPORT_REQUEST_BYTES=28, GOLF_TRANSPORT_RESPONSE_BYTES=24 };
int runtime_golf_transport_exchange(const uint8_t *request,uint8_t *response,size_t *length);
enum { GOLF_ROOM_REQUEST_MAX=603, GOLF_ROOM_RESPONSE_MAX=6012 };
int runtime_golf_room_exchange(const uint8_t *request,size_t size,uint8_t *response,size_t *length);
enum { GOLF_ROOM_MESSAGE_REQUEST_MAX=1162, GOLF_ROOM_MESSAGE_RESPONSE_MAX=8306 };
int runtime_golf_room_message_exchange(const uint8_t *request,size_t size,uint8_t *response,size_t *length);
uintptr_t runtime_golf_resolve(const char *name);
uintptr_t runtime_devices_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_recent_missing(FILE *out);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
/* Zeroed, 64-byte aligned host records the guest sees by address, below 1 TiB (RESOGUN_LOW_HANDLES). */
void *runtime_low_alloc(size_t size);
void runtime_low_free(void *pointer);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
/* From a press of Cross to its picture on the display, for the log (runtime_press.c). */
uint64_t runtime_press_now(void);
void runtime_press_down(uint64_t us);
void runtime_press_read(int held, uint64_t us);
unsigned runtime_press_submit(uint64_t us);
int runtime_press_shown(unsigned id, uint64_t us, int players, char *line, size_t size);
/* resogun --gamepad: prints one "Gamepad:" line for the first pad found (returns 1) or none (0). */
int runtime_pad_describe(void);
uintptr_t runtime_rtc_resolve(const char *name);
uintptr_t runtime_ngs2_resolve(const char *name);
uintptr_t runtime_font_resolve(const char *name);
uintptr_t runtime_json_resolve(const char *name);
uintptr_t runtime_fiber_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
/* OrbisSaveDataParam (1328 bytes) of a save directory of the current title. */
#define RUNTIME_SAVE_PARAM_SIZE 1328
int runtime_savedata_param(int32_t user, const char *dir, void *param);
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size);
int64_t runtime_savedata_mtime(int32_t user, const char *dir);
void runtime_thread_attach_host(const char *name);
#endif
