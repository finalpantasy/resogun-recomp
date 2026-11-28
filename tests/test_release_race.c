/* direct_release (sceKernelReleaseDirectMemory) over mapped pages: the GPU hears of the unmap while
 * the old mapping is still in place, so a pending readback that retires during the GPU's unmap
 * lands in the released pages and never in memory another thread maps at the same address.
 * Built by build.sh --test (RM_SOURCE defaults to ../src/runtime_memory.c; set it to test another copy):
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread -I. -Isrc [-DRM_SOURCE=...] tests/test_release_race.c src/compat_win.c -lbcrypt -lonecore */
#ifndef RM_SOURCE
#define RM_SOURCE "../src/runtime_memory.c"
#endif
#include RM_SOURCE

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int runtime_verbose(void) { return 0; }
int runtime_kernel_neo_mode(void) { return 0; }
static __thread int32_t errno_slot;
int32_t *runtime_errno(void) { return &errno_slot; }

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static size_t unmaps, maps;
static int still_mapped_when_told = 1;
/* With race set, the GPU's unmap models the interleaving the lock does not prevent: another guest
 * thread maps new memory at the released address (a fixed map that must not replace anything)
 * and writes to it, then a pending readback of the old range retires before the texture cache
 * cancels it. While the GPU is told early the address is still taken, so the fixed map fails and
 * the readback lands in the released pages. */
static int race;
static uintptr_t raced_at;
static int raced_map = -1;
static unsigned char *raced_new;
static uintptr_t last_map_at; static uint64_t last_map_size;
static void watch_note(uintptr_t address, uint64_t size, int mapped);
static void on_map(uintptr_t address, uint64_t size) { last_map_at = address; last_map_size = size; ++maps; watch_note(address, size, 1); }
/* With steal set, another thread releases the second page of the range while the GPU hears of the
 * release, so the release itself then fails. */
static int steal; static int64_t steal_phys;
/* With queue_map set, another thread maps memory at the address while the GPU hears of the
 * release: its MAP waits in the queue for hook_order, which the releasing thread holds. */
static int queue_map;
/* The GPU's view of the page at watch, as its mapped set: every MAP and UNMAP in the order they run. */
static uintptr_t watch; static int watch_mapped;
static void watch_note(uintptr_t address, uint64_t size, int mapped) {
    if (watch >= address && watch - address < size) watch_mapped = mapped;
}
static void on_unmap(uintptr_t address, uint64_t size) {
    ++unmaps;
    watch_note(address, size, 0);
    size_t i = vma_index(address);
    if (!(i < vma_count && vmas[i].start <= address)) still_mapped_when_told = 0;
    if (queue_map) {
        queue_map = 0;
        write_lock(); queue_hook(HOOK_MAP, address, size); write_unlock();
        return;
    }
    if (steal) {
        steal = 0;
        CHECK(direct_release((uint64_t)steal_phys + PAGE, PAGE) == 0);
        return;
    }
    if (!race) return;
    race = 0;
    raced_at = address;
    int64_t phys = -1;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, size, PAGE, 0, &phys) == 0 && phys >= 0);
    void *p = (void *)address;
    raced_map = direct_map(&p, size, 3, MAP_FIXED_FLAG | MAP_NO_OVERWRITE, phys, 0);
    if (raced_map == 0) {
        raced_new = p;
        memset(raced_new, 0x22, size);
    } else {
        CHECK(direct_release((uint64_t)phys, size) == 0);
    }
    static unsigned char gpu[2 * PAGE];
    memset(gpu, 0xEE, sizeof(gpu));
    runtime_memory_write_backing(address, gpu, size < sizeof(gpu) ? size : sizeof(gpu));
}
static void on_invalidate(uintptr_t address, uint64_t size) { (void)address; (void)size; }

int main(void) {
    runtime_memory_set_gpu_hooks(on_map, on_unmap, on_invalidate);

    /* 1. Release of mapped pages: the GPU is told once, while the range is still mapped. */
    int64_t phys = -1;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    void *p = NULL;
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    size_t before = unmaps;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0);
    CHECK(unmaps == before + 1);
    CHECK(still_mapped_when_told);

    /* 2. The race: a readback retiring during the GPU's unmap must not reach new memory mapped at
     *    the released address. */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    memset(p, 0x11, 2 * PAGE);
    race = 1;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0);
    CHECK(raced_at == (uintptr_t)p);
    unsigned first = 0;
    if (raced_new) { /* the other thread got the address: its data must survive */
        CHECK(raced_new == p);
        CHECK(raced_new[0] == 0x22 && raced_new[2 * PAGE - 1] == 0x22);
        first = raced_new[0];
    } else { /* the address was still taken; new memory mapped there now must not hold the readback */
        int64_t again = -1;
        CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &again) == 0 && again >= 0);
        void *q = p;
        CHECK(direct_map(&q, 2 * PAGE, 3, MAP_FIXED_FLAG | MAP_NO_OVERWRITE, again, 0) == 0 && q == p);
        CHECK(((unsigned char *)p)[0] != 0xEE && ((unsigned char *)p)[2 * PAGE - 1] != 0xEE);
        first = ((unsigned char *)p)[0];
        CHECK(direct_release((uint64_t)again, 2 * PAGE) == 0);
    }
    printf("raced fixed map at the released address: %s; first byte now 0x%02x\n",
           raced_map == 0 ? "succeeded" : "refused (still mapped)", first);

    /* 3. A release of unmapped or unallocated memory tells the GPU nothing. */
    before = unmaps;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) != 0);
    CHECK(unmaps == before);

    /* 4. A release that fails after the GPU was told early (another thread released part of it in
     *    between): the GPU gets back the part that is still mapped. */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    size_t maps_before = maps;
    steal = 1; steal_phys = phys;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) != 0);
    CHECK(maps == maps_before + 1 && last_map_at == (uintptr_t)p && last_map_size == PAGE);
    CHECK(direct_release((uint64_t)phys, PAGE) == 0);

    /* 5. A MAP of the range queued while the GPU hears of the release runs before the release's
     *    own late UNMAP, which stays: the GPU ends with the range unmapped, as the table has it. */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    watch = (uintptr_t)p; watch_mapped = 1;
    before = unmaps; maps_before = maps;
    queue_map = 1;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0);
    CHECK(maps == maps_before + 1 && unmaps == before + 2);
    CHECK(!watch_mapped);

    /* 6. The same for an unmap (direct_unmap told the GPU early and then dropped every late UNMAP,
     *    so the queued MAP left the GPU mapping the range). */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    watch = (uintptr_t)p; watch_mapped = 1;
    before = unmaps; maps_before = maps;
    queue_map = 1;
    CHECK(direct_unmap(p, 2 * PAGE) == 0);
    CHECK(maps == maps_before + 1 && unmaps == before + 2);
    CHECK(!watch_mapped);
    before = unmaps;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0); /* unmapped now: nothing to tell */
    CHECK(unmaps == before);

    /* 7. Without a queued notification in between, the early notice is the only one. */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    before = unmaps;
    CHECK(direct_unmap(p, 2 * PAGE) == 0);
    CHECK(unmaps == before + 1);
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0);
    CHECK(unmaps == before + 1);

    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("PASS: release tells the GPU before the pages go; raced readback misses new memory; a MAP queued meanwhile keeps the late UNMAP\n");
    return 0;
}
