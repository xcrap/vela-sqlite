// Isolate process-global SQLite configuration from the test driver.
#include <assert.h>
#include <sqlite3.h>

void vx_ext_setupWorkerPages(void);

static int current(int metric) {
    int used, peak;
    assert(sqlite3_status(metric, &used, &peak, 0) == SQLITE_OK);
    return used;
}

static void exercise(int large, int slots) {
    sqlite3 *db;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    const char *size = large ? "PRAGMA page_size=65536" : "PRAGMA page_size=4096";
    assert(sqlite3_exec(db, size, 0, 0, 0) == SQLITE_OK);
    // Both sizes need heap pages. The 4 KiB case also fills the worker pool.
    assert(sqlite3_exec(db, "CREATE TABLE t(v); INSERT INTO t VALUES(zeroblob(262144))",
                        0, 0, 0) == SQLITE_OK);
    if (!large) assert(current(SQLITE_STATUS_PAGECACHE_USED) == slots);
    assert(current(SQLITE_STATUS_PAGECACHE_OVERFLOW) > 0);
    assert(sqlite3_close(db) == SQLITE_OK);
    assert(current(SQLITE_STATUS_PAGECACHE_USED) == 0);
}

int main(int argc, char **argv) {
    assert(sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1) == SQLITE_OK);
    // An embedding host may have initialized SQLite before the worker.
    // The setup hint must leave the existing allocator usable in that case.
    int initialized = argc > 1;
    if (initialized) assert(sqlite3_initialize() == SQLITE_OK);
    vx_ext_setupWorkerPages();
    exercise(0, initialized ? 0 : 16);
    exercise(1, 0);
    exercise(0, initialized ? 0 : 16);
    return 0;
}
