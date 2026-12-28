#include <sqlite3.h>
#include <math.h>

#include "rows.h"
#include "ahead.h"

// SQL mode is selected at compile time. All modes share binding,
// lifetime and JSON checks. Only batch allows multiple prepared statements.
enum { VX_EXEC, VX_QUERY, VX_BATCH, VX_SCAN };

#ifdef __APPLE__
// A Mach-O common symbol is zero-filled for standalone programs. The
// native worker supplies the initialized slot at link time. A local weak
// function can bind too early in a single Vela assembly translation unit.
__attribute__((common)) int (*vx_sql_worker_open)(const char *, sqlite3 **, int);
#endif

static int vx_sql_open(const char *path, sqlite3 **db, int flags) {
#ifdef __APPLE__
    if (flags == SQLITE_OPEN_READONLY && vx_sql_worker_open)
        return vx_sql_worker_open(path, db, flags | SQLITE_OPEN_NOMUTEX);
#endif
    return sqlite3_open_v2(path, db, flags | SQLITE_OPEN_NOMUTEX, NULL);
}

// Some SQLite builds count every executed instruction for profiling tools,
// including the one in macOS. Nothing here reads those counts.
static void vx_sql_no_statistics(sqlite3 *db) {
#ifdef SQLITE_DBCONFIG_STMT_SCANSTATUS
    sqlite3_db_config(db, SQLITE_DBCONFIG_STMT_SCANSTATUS, 0, NULL);
#else
    (void)db;
#endif
}

vx_result vx_sql(const char *path, const char *sql, const char *a, const char *b,
                 const char *c, const char *d, uint64_t mode) {
    const char *args[] = { a, b, c, d };
    int count = 0, used = 0;
    while (count < 4 && args[count]) count++;
    if (!*path) return vx_error("expected SQLite database path");
    int scan = mode == VX_SCAN;
    int query = mode == VX_QUERY || scan;
    int flags = query ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    if (scan) flags |= SQLITE_OPEN_PRIVATECACHE;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    vx_sql_ahead *ahead = NULL;
    vx_sql_output out = {0};
    vx_sql_keys keys;
    keys.fields = NULL;
    vx_result result = { VX_EMPTY, VX_EMPTY };
    // A connection lives only within this synchronous call. No other thread
    // can access its handle or statements, even in a multi-worker server.
    if (vx_sql_open(path, &db, flags) != SQLITE_OK) goto sql_error;
    sqlite3_busy_timeout(db, 2000);
    vx_sql_no_statistics(db);
    // A one-pass scan rarely reuses pages. Bound cache churn and read ahead
    // without mapping the file or changing SQLite locking. URI filenames may
    // ask for shared caching, so never tune the pager for those connections.
    if (scan && strncmp(path, "file:", 5) != 0) {
        ahead = vx_sql_read_ahead(db);
        if (sqlite3_exec(db, "PRAGMA main.cache_size=-64", NULL, NULL, NULL) != SQLITE_OK)
            goto sql_error;
    }
    do {
        // SQLite locates statement boundaries, including quoted semicolons
        // and trigger bodies. Never substitute parameter text into SQL.
        const char *tail;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, &tail) != SQLITE_OK) goto sql_error;
        while (*tail && strchr(" \r\n\t", *tail)) tail++;
        if (!stmt || (*tail && mode != VX_BATCH)) {
            result = vx_error("expected one SQL statement"); goto done;
        }
        int needed = sqlite3_bind_parameter_count(stmt);
        if (needed > count - used || (!*tail && needed != count - used)) {
            result = vx_error("SQLite binding count mismatch"); goto done;
        }
        for (int i = 1; i <= needed; ++i) {
            const char *arg = args[used++];
            if (sqlite3_bind_text64(stmt, i, arg, vx_len(arg), SQLITE_STATIC, SQLITE_UTF8) != SQLITE_OK)
                goto sql_error;
        }
        int columns = sqlite3_column_count(stmt);
        if (query || (mode == VX_BATCH && columns)) {
            if (*tail || !sqlite3_stmt_readonly(stmt) || !columns) {
                result = vx_error("expected a final read-only query"); goto done;
            }
            // Match sqlite3_str by counting the terminating NUL too.
            int limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, -1);
            out.limit = limit > 0 ? (size_t)limit - 1 : 0;
            if (!vx_sql_char(&out, '[')) {
                result = vx_error("SQLite result too large"); goto done;
            }
        } else if (columns) {
            result = vx_error("use sqlite.query for statements that return rows"); goto done;
        }
        int rc, have_row = 0;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            if (!out.data) { result = vx_error("unexpected row"); goto done; }
            if ((have_row && !vx_sql_char(&out, ',')) || !vx_sql_row(stmt, &out, &keys)) {
                result = vx_error("cannot encode SQLite row as JSON"); goto done;
            }
            have_row = 1;
        }
        if (rc != SQLITE_DONE) goto sql_error;
        rc = sqlite3_finalize(stmt);
        stmt = NULL;
        if (rc != SQLITE_OK) goto sql_error;
        sql = tail;
    } while (*sql);
    if (mode == VX_BATCH && !sqlite3_get_autocommit(db)) {
        result = vx_error("SQLite batch left a transaction open"); goto done;
    }
    if (out.data) {
        result = vx_sql_char(&out, ']') ? vx_sql_finish(&out) : vx_error("SQLite result too large");
    }
    goto done;
sql_error:
    result = vx_error(db ? sqlite3_errmsg(db) : "could not open SQLite database");
done:
    vx_sql_free_keys(&keys);
    if (out.data) vx_release(out.data);
    sqlite3_finalize(stmt);
    // The file uses this state until its connection has closed.
    if (sqlite3_close(db) == SQLITE_OK) free(ahead);
    return result;
}
