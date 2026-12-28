#include <sqlite3.h>
#include "worker_pool.h"
#ifdef __APPLE__
#include "worker_paths.h"
int (*vx_sql_worker_open)(const char *, sqlite3 **, int) = vx_worker_open_readonly;
#endif

// Called once by the standalone Web worker, before SQLite or any worker
// threads start. The process owns the storage for its entire lifetime.
// SQLite owns the pages and locks. No open file or data survives a close.
void vx_ext_setupWorkerPages(void) {
    setup_worker_pool();
    // Allow room for SQLite's page header on a typical 4 KiB database.
    // Larger pages and allocations beyond the pool use SQLite's heap.
    enum { SLOT_SIZE = 4096 + 512, SLOTS = 16 };
    static _Alignas(8) unsigned char storage[SLOT_SIZE * SLOTS];
    // A build that cannot accept the hint keeps its default allocator.
    if (sqlite3_config(SQLITE_CONFIG_PAGECACHE, storage, SLOT_SIZE, SLOTS) != SQLITE_OK)
        return;
#ifdef __APPLE__
    worker_paths_enabled = 1;
#endif
}
