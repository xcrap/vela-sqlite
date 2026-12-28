// SQLite creates many small objects each time it opens a connection. Lend
// it a bounded pool of aligned slots. No database state survives a close.
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum {
    SLOT_BYTES = 128, GROUPS = 4, SLOT_COUNT = GROUPS * 64,
    OBJECT_BYTES = 256, OBJECTS = 8, BLOCK_BYTES = 4096, BLOCKS = 6,
    LOOK_BYTES = 1024, LOOK_COUNT = 8, LOOKASIDE = LOOK_BYTES * LOOK_COUNT
};
static _Alignas(16) unsigned char slots[SLOT_COUNT][SLOT_BYTES];
static _Alignas(16) unsigned char objects[OBJECTS][OBJECT_BYTES];
static _Alignas(16) unsigned char blocks[BLOCKS][BLOCK_BYTES];
static _Alignas(16) unsigned char connection[LOOKASIDE];
static _Atomic uint64_t occupied[GROUPS], used_objects, used_blocks;
static atomic_flag lookaside_busy = ATOMIC_FLAG_INIT;
static sqlite3_mem_methods heap;

// SQLite can call the allocator without a mutex. Publish each slot
// on release and claim it exclusively before reusing its contents.
static inline int claim_slot(_Atomic uint64_t *bits, uint64_t full) {
    uint64_t used = atomic_load_explicit(bits, memory_order_relaxed);
    while (used != full) {
        // Adding one clears the trailing ones and sets the lowest free
        // bit. The fetch determines whether another caller claimed it first.
        uint64_t bit = (used + 1) & ~used;
        used = atomic_fetch_or_explicit(bits, bit, memory_order_acquire);
        if (!(used & bit)) return __builtin_ctzll(bit);
    }
    return -1;
}

// Keep medium-size requests near their original size on spill. The
// block pool only covers allocations between 1 KiB and one page.
static int slot_charge(int n) {
    if (n > 0 && n <= SLOT_BYTES) return SLOT_BYTES;
    if (n > SLOT_BYTES && n <= OBJECT_BYTES) return OBJECT_BYTES;
    if (n >= 1024 && n <= BLOCK_BYTES) return BLOCK_BYTES;
    return n;
}

static int worker_roundup(int n) {
    // Charge for a complete slot. If rounding on the original heap enters
    // a larger class, round that class too. Each retry moves up one class.
    int charge = slot_charge(n);
    for (;;) {
        int size = heap.xRoundup(charge);
        if (size < charge) return 0;
        charge = slot_charge(size);
        if (charge == size) return size;
    }
}

static void *worker_malloc(int n) {
    if (n > 0 && n <= SLOT_BYTES) {
        for (size_t group = 0; group < GROUPS; ++group) {
            int bit = claim_slot(&occupied[group], UINT64_MAX);
            if (bit >= 0) return slots[group * 64 + bit];
        }
    } else if (n > SLOT_BYTES && n <= OBJECT_BYTES) {
        int bit = claim_slot(&used_objects, (UINT64_C(1) << OBJECTS) - 1);
        if (bit >= 0) return objects[bit];
    } else if (n >= 1024 && n <= BLOCK_BYTES) {
        int bit = claim_slot(&used_blocks, (UINT64_C(1) << BLOCKS) - 1);
        if (bit >= 0) return blocks[bit];
    } else if (n == LOOKASIDE &&
               !atomic_flag_test_and_set_explicit(&lookaside_busy, memory_order_acquire)) {
        return connection;
    }
    return heap.xMalloc(n);
}

static inline size_t position(void *p, void *start, size_t width) {
    // Unsigned distance also excludes allocations below the pool.
    return ((uintptr_t)p - (uintptr_t)start) / width;
}

static inline void vacate(_Atomic uint64_t *bits, size_t i) {
    atomic_fetch_and_explicit(bits, ~(UINT64_C(1) << i), memory_order_release);
}

static void worker_free(void *p) {
    if (!p) return;
    size_t i = position(p, slots, SLOT_BYTES);
    if (i < SLOT_COUNT) { vacate(&occupied[i / 64], i % 64); return; }
    i = position(p, objects, OBJECT_BYTES);
    if (i < OBJECTS) { vacate(&used_objects, i); return; }
    i = position(p, blocks, BLOCK_BYTES);
    if (i < BLOCKS) { vacate(&used_blocks, i); return; }
    if (p == connection) atomic_flag_clear_explicit(&lookaside_busy, memory_order_release);
    else heap.xFree(p);
}

static int pooled_size(void *p) {
    if (position(p, slots, SLOT_BYTES) < SLOT_COUNT) return SLOT_BYTES;
    if (position(p, objects, OBJECT_BYTES) < OBJECTS) return OBJECT_BYTES;
    if (position(p, blocks, BLOCK_BYTES) < BLOCKS) return BLOCK_BYTES;
    return p == connection ? LOOKASIDE : 0;
}

static int worker_size(void *p) {
    int size = pooled_size(p);
    return size ? size : heap.xSize(p);
}

static void *worker_realloc(void *p, int n) {
    if (!p) return worker_malloc(n);
    if (n <= 0) { worker_free(p); return NULL; }
    int size = pooled_size(p);
    if (!size) return heap.xRealloc(p, n);
    if (n <= size) return p;
    void *next = worker_malloc(n);
    if (next) {
        memcpy(next, p, size);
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
        (void)sqlite3_config(SQLITE_CONFIG_LOOKASIDE, LOOK_BYTES, LOOK_COUNT);
}
