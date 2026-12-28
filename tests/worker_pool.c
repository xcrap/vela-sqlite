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
    assert(sqlite3_realloc(p, 8192) == NULL);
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
            blocks[i] = pool.xMalloc(pool.xRoundup(128));
            assert(blocks[i] && (uintptr_t)blocks[i] % 8 == 0);
            memset(blocks[i], (int)(uintptr_t)tag + i, 128);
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
    assert(pool.xRoundup(65001) == 0);
    assert(pool.xRoundup(65002) >= 65536);
    probe_allocator();
    pthread_t threads[4];
    for (uintptr_t i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, exercise, (void *)i) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(threads[i], NULL) == 0);
    probe_allocator();
    assert(sqlite3_shutdown() == SQLITE_OK);
}
