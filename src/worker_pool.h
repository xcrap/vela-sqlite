// SQLite creates many small objects each time it opens a connection. Lend
// it a bounded pool of aligned slots. No database state survives a close.
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum { SLOT_BYTES = 128, GROUPS = 4, SLOT_COUNT = GROUPS * 64 };
static _Alignas(16) unsigned char slots[SLOT_COUNT][SLOT_BYTES];
static _Atomic uint64_t occupied[GROUPS];
static sqlite3_mem_methods heap;

static size_t slot_index(void *p) {
    // Unsigned distance also excludes allocations below the pool.
    return ((uintptr_t)p - (uintptr_t)slots) / SLOT_BYTES;
}

static int worker_roundup(int n) {
    // Charge for a complete slot. Ask the original allocator to round
    // this size too, since an exhausted pool must spill to that heap.
    if (n > 0 && n < SLOT_BYTES) n = SLOT_BYTES;
    int size = heap.xRoundup(n);
    return size >= n ? size : 0;
}

static void *worker_malloc(int n) {
    if (n > 0 && n <= SLOT_BYTES) {
        // SQLite can call the allocator without a mutex. Publish each slot
        // on release and claim it exclusively before reusing its contents.
        for (size_t group = 0; group < GROUPS; ++group) {
            uint64_t used = atomic_load_explicit(&occupied[group], memory_order_relaxed);
            while (used != UINT64_MAX) {
                unsigned bit = __builtin_ctzll(~used);
                uint64_t next = used | (UINT64_C(1) << bit);
                if (atomic_compare_exchange_weak_explicit(&occupied[group], &used, next,
                        memory_order_acquire, memory_order_relaxed))
                    return slots[group * 64 + bit];
            }
        }
    }
    return heap.xMalloc(n);
}

static void worker_free(void *p) {
    if (!p) return;
    size_t i = slot_index(p);
    if (i < SLOT_COUNT) {
        atomic_fetch_and_explicit(&occupied[i / 64], ~(UINT64_C(1) << (i % 64)),
                                  memory_order_release);
    } else {
        heap.xFree(p);
    }
}

static int worker_size(void *p) {
    return slot_index(p) < SLOT_COUNT ? SLOT_BYTES : heap.xSize(p);
}

static void *worker_realloc(void *p, int n) {
    if (!p) return worker_malloc(n);
    if (n <= 0) { worker_free(p); return NULL; }
    if (slot_index(p) >= SLOT_COUNT) return heap.xRealloc(p, n);
    if (n <= SLOT_BYTES) return p;
    void *next = heap.xMalloc(n);
    if (next) {
        memcpy(next, p, SLOT_BYTES);
        worker_free(p);
    }
    return next;
}

static void setup_worker_pool(void) {
    sqlite3_mem_methods memory;
    if (sqlite3_config(SQLITE_CONFIG_GETMALLOC, &memory) != SQLITE_OK ||
        memory.xMalloc == worker_malloc) return;
    // Keep the system allocator's initialization, shutdown and context.
    heap = memory;
    memory.xRoundup = worker_roundup;
    memory.xMalloc = worker_malloc;
    memory.xFree = worker_free;
    memory.xSize = worker_size;
    memory.xRealloc = worker_realloc;
    // Use a modest connection-local lookaside now that small objects
    // can also use this pool. Leave memory accounting and limits intact.
    if (sqlite3_config(SQLITE_CONFIG_MALLOC, &memory) == SQLITE_OK)
        (void)sqlite3_config(SQLITE_CONFIG_LOOKASIDE, 1024, 32);
}
