// Read ahead while a scan walks its database in file order. SQLite still asks
// for each page and holds its usual locks. Any change of lock drops the block,
// so its bytes come from the same read transaction as a direct read would.
enum { VX_AHEAD_MIN = 16384, VX_AHEAD_MAX = 65536 };

typedef struct {
    sqlite3_io_methods methods; // First, so a file's method table leads here.
    const sqlite3_io_methods *base;
    sqlite3_int64 start, next;  // Where the block begins, and where the last read ended.
    int length, window;
    char data[VX_AHEAD_MAX];
} vx_sql_ahead;

static vx_sql_ahead *vx_ahead(sqlite3_file *file) {
    return (vx_sql_ahead *)file->pMethods;
}

static int vx_ahead_read(sqlite3_file *file, void *out, int n, sqlite3_int64 at) {
    vx_sql_ahead *a = vx_ahead(file);
    if (at >= a->start && at - a->start <= a->length - n) {
        memcpy(out, a->data + (at - a->start), n);
        a->next = at + n;
        return SQLITE_OK;
    }
    int sequential = at && at == a->next;
    a->next = at + n;
    if (!sequential) {
        a->window = VX_AHEAD_MIN;
    } else if (n <= a->window / 2) {
        a->length = 0;
        if (a->base->xRead(file, a->data, a->window, at) == SQLITE_OK) {
            a->start = at;
            a->length = a->window;
            if (a->window < VX_AHEAD_MAX) a->window *= 2;
            memcpy(out, a->data, n);
            return SQLITE_OK;
        }
        // The file ends inside this window, or the read failed. Ask for the
        // page alone, so SQLite gets its own result. Next time try half as much.
        a->window /= 2;
    }
    return a->base->xRead(file, out, n, at);
}

static int vx_ahead_lock(sqlite3_file *file, int level) {
    vx_ahead(file)->length = 0;
    return vx_ahead(file)->base->xLock(file, level);
}

static int vx_ahead_unlock(sqlite3_file *file, int level) {
    vx_ahead(file)->length = 0;
    return vx_ahead(file)->base->xUnlock(file, level);
}

// A WAL reader fixes its snapshot with a shared-memory lock. While it holds
// that lock, no checkpoint may overwrite a page it reads from the database.
static int vx_ahead_shm_lock(sqlite3_file *file, int offset, int n, int flags) {
    vx_ahead(file)->length = 0;
    return vx_ahead(file)->base->xShmLock(file, offset, n, flags);
}

// Only for a read-only connection with a private cache. Return the state to
// free after closing it, or NULL to leave every read as SQLite issues it.
static vx_sql_ahead *vx_sql_read_ahead(sqlite3 *db) {
    sqlite3_file *file = NULL;
    if (sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &file) != SQLITE_OK ||
        !file || !file->pMethods) return NULL;
    vx_sql_ahead *a = malloc(sizeof(*a));
    if (!a) return NULL;
    a->base = file->pMethods;
    a->methods = *a->base;
    // Never claim methods that a newer SQLite has but this header does not.
    if (a->methods.iVersion > 3) a->methods.iVersion = 3;
    a->methods.xRead = vx_ahead_read;
    a->methods.xLock = vx_ahead_lock;
    a->methods.xUnlock = vx_ahead_unlock;
    if (a->base->iVersion >= 2 && a->base->xShmLock) a->methods.xShmLock = vx_ahead_shm_lock;
    a->start = a->next = 0;
    a->length = 0;
    a->window = VX_AHEAD_MIN;
    file->pMethods = &a->methods;
    return a;
}
