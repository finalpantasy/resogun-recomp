// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <setjmp.h>
// Renderer tests have no guest process. Clock/host-thread services work; guest accesses abort.
extern "C" {
thread_local sigjmp_buf* runtime_fault_recover = nullptr;
uint64_t runtime_disabled_optimizations = 0; // resogun_toggles.h: 64 bits
uint64_t runtime_tsc_frequency() { return 1000000000; }
int runtime_file_translate(const char*, char*, size_t) { std::abort(); }
const char* runtime_file_app_root() { return nullptr; }
uint64_t runtime_memory_clamp(uintptr_t, uint64_t) { std::abort(); }
uint64_t runtime_process_time_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int runtime_memory_region(uintptr_t, uintptr_t*, uintptr_t*, int*) { std::abort(); }
void runtime_memory_set_gpu_hooks(void (*)(uintptr_t, uint64_t),
    void (*)(uintptr_t, uint64_t), void (*)(uintptr_t, uint64_t)) { std::abort(); }
void runtime_thread_attach_host(const char*) {}
void runtime_memory_gpu_protect(uintptr_t, uint64_t, int, int) { std::abort(); }
void runtime_restart() { std::abort(); }
uint64_t runtime_process_time_counter() { return runtime_process_time_us() * 1000; }
uint64_t runtime_read_tsc() { return runtime_process_time_counter(); }
int32_t* runtime_errno() { std::abort(); }
int runtime_memory_write_backing(uintptr_t, const void*, uint64_t) { std::abort(); }
void runtime_memory_read_backing(uintptr_t, void*, uint64_t) { std::abort(); }
void runtime_describe_address(char*, size_t, uintptr_t) { std::abort(); }
uint64_t runtime_wait_begin() { return 0; }
void runtime_wait_end(const char*, uint64_t, const char*, long long) {}
const char* runtime_current_thread_name() { return "host"; }
void runtime_report() {}
int runtime_memory_is_mapped(uintptr_t, uint64_t) { return 0; }
void runtime_game_frame_rate() {}
uint64_t runtime_press_now() { return 0; }
unsigned runtime_press_submit(uint64_t) { return 0; }
int runtime_press_shown(unsigned, uint64_t, int, char*, size_t) { return 0; }
int runtime_golf_players() { return 0; }
int runtime_game_golf_set_render_height(int) { return 0; }
int runtime_game_golf_render_height_limit() { return 0; }
void runtime_pad_title_movie(int) {}
}

