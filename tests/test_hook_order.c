/* GPU notifications run in the order they were queued, even when two threads flush at once: a MAP
 * queued after an UNMAP of the same range must not finish first (Rasterizer::UnmapMemory drains and
 * clears its caches before it removes the range, so it would remove the new mapping).
 * Built by build.sh --test (RM_SOURCE defaults to ../src/runtime_memory.c; set it to test another copy):
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread -I. -Isrc [-DRM_SOURCE=...] tests/test_hook_order.c src/compat_win.c -lbcrypt -lonecore */
#ifndef RM_SOURCE
#define RM_SOURCE "../src/runtime_memory.c"
#endif
#include RM_SOURCE
#include <pthread.h>
#include <time.h>

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int runtime_verbose(void) { return 0; }
int runtime_kernel_neo_mode(void) { return 0; }
static __thread int32_t errno_slot;
int32_t *runtime_errno(void) { return &errno_slot; }

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

enum { X = 0x10000, X_SIZE = 0x4000 };
static int mapped = 1;         /* the GPU's view of X, as Rasterizer::mapped_ranges */
static int map_started, map_queued, map_flushed;
static void nap(long ms) { struct timespec t = {0, ms * 1000000L}; nanosleep(&t, NULL); }

static void on_map(uintptr_t address, uint64_t size) { if (address == X && size == X_SIZE) mapped = 1; }
/* Another thread maps X again while the GPU's unmap of X is still draining: wait (bounded) for its
 * MAP to be queued and its flush to return, then remove X, as UnmapMemory does after its drain.
 * In order, its flush waits for this unmap, so the second wait runs out (200 ms). */
static void on_unmap(uintptr_t address, uint64_t size) {
    if (address != X || size != X_SIZE) return;
    __atomic_store_n(&map_started, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 1000 && !__atomic_load_n(&map_queued, __ATOMIC_ACQUIRE); ++i) nap(2);
    for (int i = 0; i < 40 && !__atomic_load_n(&map_flushed, __ATOMIC_ACQUIRE); ++i) nap(5);
    mapped = 0;
}
static void on_invalidate(uintptr_t address, uint64_t size) { (void)address; (void)size; }

static void *mapper(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000 && !__atomic_load_n(&map_started, __ATOMIC_ACQUIRE); ++i) nap(1);
    write_lock(); queue_hook(HOOK_MAP, X, X_SIZE); write_unlock();
    __atomic_store_n(&map_queued, 1, __ATOMIC_RELEASE);
    flush_hooks();
    __atomic_store_n(&map_flushed, 1, __ATOMIC_RELEASE);
    return NULL;
}

int main(void) {
    runtime_memory_set_gpu_hooks(on_map, on_unmap, on_invalidate);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, mapper, NULL) == 0);
    write_lock(); queue_hook(HOOK_UNMAP, X, X_SIZE); write_unlock();
    flush_hooks();
    pthread_join(thread, NULL);
    CHECK(__atomic_load_n(&map_started, __ATOMIC_ACQUIRE) && __atomic_load_n(&map_queued, __ATOMIC_ACQUIRE));
    CHECK(mapped); /* the later MAP wins */

    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("PASS: GPU notifications from two flushing threads run in queue order\n");
    return 0;
}
