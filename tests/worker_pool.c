// Run in its own process because SQLite configures its allocator at startup.
#include <assert.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdint.h>
#include <string.h>

void vx_ext_setupWorkerPages(void);

static sqlite3_mem_methods original, pool;
static int deny_heap;

static int guarded_roundup(int size) {
    // Simulate an allocator that rejects an unrepresentable size and
    // another with a larger granularity than the worker's small slots.
    if (size == 1017) return 1024;
    if (size == 65001) return 0;
    if (size == 65002) return original.xRoundup(65536);
    return original.xRoundup(size);
}

static void *guarded_malloc(int size) {
    return deny_heap ? NULL : original.xMalloc(size);
}

static void probe_allocator(void) {
    sqlite3_int64 before = sqlite3_memory_used();
    unsigned char *p = sqlite3_malloc(7);
    assert(p && sqlite3_msize(p) == 128);
    assert(sqlite3_memory_used() == before + 128);
    memset(p, 0x6a, 7);
    deny_heap = 1;
    void *reserved = sqlite3_malloc(8192);
    assert(reserved);
    assert(sqlite3_realloc(p, 8192) == NULL);
    assert(sqlite3_realloc(p, 16384) == NULL);
    sqlite3_free(reserved);
    deny_heap = 0;
    for (int i = 0; i < 7; ++i) assert(p[i] == 0x6a);
    p = sqlite3_realloc(p, 128);
    assert(p);
    memset(p, 0x3c, 128);
    p = sqlite3_realloc(p, 129);
    assert(p && sqlite3_msize(p) >= 129);
    for (int i = 0; i < 128; ++i) assert(p[i] == 0x3c);
    sqlite3_free(p);
    assert(sqlite3_memory_used() == before);
}

// Call the installed methods directly so SQLite's accounting mutex cannot
// serialize this contention check. Grow past all 256 slots into the heap.
// A broken ownership bit or an overlapping spill corrupts another block.
static void *exercise(void *tag) {
    unsigned char *blocks[300];
    for (int r = 0; r < 8; ++r) {
        for (int i = 0; i < 300; ++i) {
            int size = i < 10 ? 1500 : i < 30 ? 180 : i < 32 ? 8192 : 128;
            blocks[i] = pool.xMalloc(pool.xRoundup(size));
            assert(blocks[i] && (uintptr_t)blocks[i] % 8 == 0);
            assert(pool.xSize(blocks[i]) >= size);
            memset(blocks[i], (int)(uintptr_t)tag + i, size);
        }
        for (int i = 299; i >= 0; --i) {
            unsigned char *p = pool.xRealloc(blocks[i], pool.xRoundup(512));
            assert(p);
            for (int n = 0; n < 128; ++n)
                assert(p[n] == (unsigned char)((uintptr_t)tag + i));
            p = pool.xRealloc(p, pool.xRoundup(9));
            assert(p && p[8] == (unsigned char)((uintptr_t)tag + i));
            pool.xFree(p);
        }
    }
    return NULL;
}

// A worker can reuse connection storage and medium objects even when
// the ordinary heap cannot satisfy another allocation. The one large
// slot is reserved for the configured connection lookaside size.
static void probe_sizes(void) {
    sqlite3_int64 before = sqlite3_memory_used();
    deny_heap = 1;
    unsigned char *a = sqlite3_malloc(180);
    unsigned char *b = sqlite3_malloc(1500);
    unsigned char *c = sqlite3_malloc(8192);
    assert(a && b && c && a != b && b != c && a != c);
    assert(sqlite3_msize(a) == 256 && sqlite3_msize(b) == 4096);
    assert(sqlite3_msize(c) == 8192 && !sqlite3_malloc(8192));
    assert(sqlite3_memory_used() == before + 256 + 4096 + 8192);
    memset(a, 0x7a, 180);
    memset(b, 0x64, 1500);
    assert(!sqlite3_realloc(b, 8192));
    unsigned char *larger = sqlite3_realloc(a, 2000);
    assert(larger);
    for (int i = 0; i < 180; ++i) assert(larger[i] == 0x7a);
    for (int i = 0; i < 1500; ++i) assert(b[i] == 0x64);
    sqlite3_free(larger);
    sqlite3_free(b);
    sqlite3_free(c);
    deny_heap = 0;
    assert(sqlite3_memory_used() == before);
}

int main(void) {
    assert(sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1) == SQLITE_OK);
    assert(sqlite3_config(SQLITE_CONFIG_GETMALLOC, &original) == SQLITE_OK);
    sqlite3_mem_methods guarded = original;
    guarded.xMalloc = guarded_malloc;
    guarded.xRoundup = guarded_roundup;
    assert(sqlite3_config(SQLITE_CONFIG_MALLOC, &guarded) == SQLITE_OK);
    vx_ext_setupWorkerPages();
    vx_ext_setupWorkerPages();
    assert(sqlite3_config(SQLITE_CONFIG_GETMALLOC, &pool) == SQLITE_OK);
    assert(sqlite3_initialize() == SQLITE_OK);
    assert(pool.xRoundup(1017) == 4096);
    assert(pool.xRoundup(65001) == 0);
    assert(pool.xRoundup(65002) >= 65536);
    probe_allocator();
    probe_sizes();
    pthread_t threads[4];
    for (uintptr_t i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, exercise, (void *)i) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(threads[i], NULL) == 0);
    probe_allocator();
    probe_sizes();
    assert(sqlite3_shutdown() == SQLITE_OK);
}
