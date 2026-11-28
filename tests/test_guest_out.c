/* Guest out-params are written only outside the region lock. A guest page the GPU tracks is
 * write-protected, and the fault handler waits for GPU locks whose holders call read_lock runtime
 * functions, so a write to such a page under the region lock can deadlock. Here every out-param
 * lives on a read-only page; the fault handler notes whether this thread held the region lock, then
 * makes the page writable so the write goes through.
 * Built by build.sh --test (RM_SOURCE defaults to ../src/runtime_memory.c; set it to test another copy):
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread -I. -Isrc [-DRM_SOURCE=...] tests/test_guest_out.c src/compat_win.c -lbcrypt -lonecore */
#ifndef RM_SOURCE
#define RM_SOURCE "../src/runtime_memory.c"
#endif
#include RM_SOURCE
#ifndef _WIN32
#include <signal.h>
#endif

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int runtime_verbose(void) { return 0; }
int runtime_kernel_neo_mode(void) { return 0; }
static __thread int32_t errno_slot;
int32_t *runtime_errno(void) { return &errno_slot; }

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static void on_map(uintptr_t address, uint64_t size) { (void)address; (void)size; }
static void on_unmap(uintptr_t address, uint64_t size) { (void)address; (void)size; }
static void on_invalidate(uintptr_t address, uint64_t size) { (void)address; (void)size; }

static unsigned char *guest; /* one page of "guest" out-params */
static volatile int faults, locked_faults;

static void guest_writable(int writable) {
#ifdef _WIN32
    DWORD old;
    VirtualProtect(guest, PAGE, writable ? PAGE_READWRITE : PAGE_READONLY, &old);
#else
    mprotect(guest, PAGE, writable ? PROT_READ | PROT_WRITE : PROT_READ);
#endif
}
static int on_guest_fault(uintptr_t address) {
    if (address < (uintptr_t)guest || address >= (uintptr_t)guest + PAGE) return 0;
    ++faults;
#ifdef _WIN32
    const int held = exclusive_depth || read_depth;
#else /* no reader count on Linux: the test is single-threaded, so a refused trywrlock is this thread */
    const int held = exclusive_depth || (pthread_rwlock_trywrlock(&lock) ? 1 : (pthread_rwlock_unlock(&lock), 0));
#endif
    if (held) ++locked_faults;
    guest_writable(1);
    return 1;
}
#ifdef _WIN32
static LONG CALLBACK fault_filter(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *r = info->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
        on_guest_fault((uintptr_t)r->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static void fault_signal(int sig, siginfo_t *info, void *context) {
    (void)context;
    if (on_guest_fault((uintptr_t)info->si_addr)) return;
    signal(sig, SIG_DFL);
}
#endif

/* Runs one call with the out-param page read-only: the call must write it (one fault) and must not
 * hold the region lock when it does. */
#define GUEST_CALL(name, call) do { \
    faults = locked_faults = 0; guest_writable(0); \
    int32_t result_ = (call); \
    guest_writable(1); \
    CHECK(result_ == 0); \
    if (faults == 0) fprintf(stderr, "FAIL %s: never wrote its out-param\n", name), ++failures; \
    if (locked_faults) fprintf(stderr, "FAIL %s: wrote guest memory under the region lock\n", name), ++failures; \
} while (0)

int main(void) {
    runtime_memory_set_gpu_hooks(on_map, on_unmap, on_invalidate);
#ifdef _WIN32
    guest = VirtualAlloc(NULL, PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    AddVectoredExceptionHandler(1, fault_filter);
#else
    guest = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guest == MAP_FAILED) guest = NULL;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = fault_signal; action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL); sigaction(SIGBUS, &action, NULL);
#endif
    if (!guest) { fprintf(stderr, "FAIL: no page for the out-params\n"); return 1; }

    int64_t *phys = (int64_t *)guest;
    void **where = (void **)(guest + 64);
    VirtualQueryInfo *info = (VirtualQueryInfo *)(guest + 128);
    BatchEntry *entry = (BatchEntry *)(guest + 512);

    GUEST_CALL("direct_allocate", direct_allocate(0, (int64_t)POOL_SIZE, 2 * PAGE, PAGE, 0, phys));
    *where = NULL;
    GUEST_CALL("direct_map", direct_map(where, 2 * PAGE, 3, 0, *phys, 0));
    void *mapped = *where;
    CHECK(mapped != NULL);
    GUEST_CALL("virtual_query", virtual_query(mapped, 0, info, sizeof(*info)));
    CHECK(info->start == (uintptr_t)mapped && info->end == (uintptr_t)mapped + 2 * PAGE);
    *where = NULL;
    GUEST_CALL("map_flexible", map_flexible(where, PAGE, 3, 0));
    CHECK(*where != NULL);
    *where = NULL;
    GUEST_CALL("reserve_range", reserve_range(where, PAGE, 0, 0));
    CHECK(*where != NULL);
    CHECK(direct_unmap(mapped, 2 * PAGE) == 0);
    memset(entry, 0, sizeof(*entry));
    entry->start = mapped; entry->offset = (uint64_t)*phys; entry->length = 2 * PAGE; entry->prot = 3; entry->operation = 0;
    GUEST_CALL("batch_map", batch_map2(entry, 1, NULL, MAP_FIXED_FLAG));
    CHECK(entry->start == mapped);

    if (failures) { fprintf(stderr, "guest-out test: %d failure(s)\n", failures); return 1; }
    printf("guest-out test PASS: direct_allocate, direct_map, virtual_query, map_flexible, reserve_range and batch_map write guest out-params outside the region lock\n");
    return 0;
}
