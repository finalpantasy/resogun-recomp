/* direct_release (sceKernelReleaseDirectMemory) over mapped pages: the GPU hears of the unmap while
 * the old mapping is still in place, so a pending readback that retires during the GPU's unmap
 * lands in the released pages and never in memory another thread maps at the same address.
 * Build: clang -std=c11 -O2 -Wall -Wextra -Werror -pthread -I<wt> -I<wt>/src -DRM_SOURCE='"<path>/runtime_memory.c"'
 *        test_release_race.c <wt>/src/compat_win.c -lbcrypt -lonecore */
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
 * thread allocates and maps new memory (first fit: the freed address if it is free) and writes to
 * it, then a pending readback of the old range retires before the texture cache cancels it. */
static int race;
static unsigned char *raced_new;
static void on_map(uintptr_t address, uint64_t size) { (void)address; (void)size; ++maps; }
static void on_unmap(uintptr_t address, uint64_t size) {
    ++unmaps;
    size_t i = vma_index(address);
    if (!(i < vma_count && vmas[i].start <= address)) still_mapped_when_told = 0;
    if (!race) return;
    race = 0;
    int64_t phys = -1;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, size, PAGE, 0, &phys) == 0 && phys >= 0);
    void *p = NULL;
    CHECK(direct_map(&p, size, 3, 0, phys, 0) == 0 && p);
    raced_new = p;
    memset(raced_new, 0x22, size);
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

    /* 2. The race: a readback retiring during the GPU's unmap must not reach new memory. */
    phys = -1; p = NULL;
    CHECK(direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, &phys) == 0 && phys >= 0);
    CHECK(direct_map(&p, 2 * PAGE, 3, 0, phys, 0) == 0 && p);
    memset(p, 0x11, 2 * PAGE);
    race = 1;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) == 0);
    CHECK(raced_new != NULL);
    if (raced_new) {
        CHECK(raced_new[0] == 0x22 && raced_new[2 * PAGE - 1] == 0x22); /* the other thread's data survives */
        printf("new mapping %s the released one; first byte 0x%02x\n",
               (void *)raced_new == p ? "reused the address of" : "is beside", raced_new[0]);
    }

    /* 3. A release of unmapped or unallocated memory tells the GPU nothing. */
    before = unmaps;
    CHECK(direct_release((uint64_t)phys, 2 * PAGE) != 0);
    CHECK(unmaps == before);

    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("PASS: release tells the GPU before the pages go; raced readback misses new memory\n");
    return 0;
}
