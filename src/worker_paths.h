// The Darwin unix VFS normally resolves each path component separately.
// A standalone worker can check its last resolution against a fresh kernel
// lookup. Keep the system VFS responsible for every actual file operation.
#include <pthread.h>
#include <sys/attr.h>
#include <sys/param.h>
#include <sys/vnode.h>
#include <unistd.h>

static int worker_paths_enabled;
static pthread_once_t worker_once = PTHREAD_ONCE_INIT;
static sqlite3_vfs worker_unix;
static sqlite3_vfs *system_unix;

typedef struct {
    char input[MAXPATHLEN], resolved[MAXPATHLEN];
    int result;
} worker_path;

static _Thread_local worker_path previous_path;
static _Thread_local const char *opening;

static int same_file_path(const char *path, const char *expected) {
    struct attrlist attrs = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_OBJTYPE | ATTR_CMN_FULLPATH,
        .fileattr = ATTR_FILE_LINKCOUNT
    };
    struct {
        uint32_t size, type;
        attrreference_t name;
        uint32_t links;
        char data[MAXPATHLEN];
    } info;
    // Do not infer the spelling of a hard link, symlink or absent file.
    // The full path also changes when a parent symlink is retargeted.
    if (getattrlist(path, &attrs, &info, sizeof info, FSOPT_NOFOLLOW) != 0 ||
        info.size < sizeof info - sizeof info.data || info.size > sizeof info ||
        info.type != VREG || info.links != 1 ||
        info.name.attr_dataoffset != sizeof info.name + sizeof info.links)
        return 0;
    size_t n = info.name.attr_length;
    return n <= info.size - (sizeof info - sizeof info.data) &&
           n == strlen(expected) + 1 && memcmp(info.data, expected, n) == 0;
}

static int worker_full_path(sqlite3_vfs *vfs, const char *path, int size, char *out) {
    (void)vfs;
    // Only the main database during a private read-only open is eligible.
    // ATTACH, journals, temporary databases and direct VFS users pass through.
    if (!opening || strcmp(opening, path) != 0)
        return system_unix->xFullPathname(system_unix, path, size, out);
    opening = NULL;
    worker_path *p = &previous_path;
    if (strcmp(path, p->input) == 0 && size > 0 && strlen(p->resolved) < (size_t)size &&
        same_file_path(path, p->resolved)) {
        memcpy(out, p->resolved, strlen(p->resolved) + 1);
        return p->result;
    }
    int rc = system_unix->xFullPathname(system_unix, path, size, out);
    p->input[0] = 0;
    if ((rc == SQLITE_OK || rc == SQLITE_OK_SYMLINK) &&
        strlen(path) < sizeof p->input && strlen(out) < sizeof p->resolved) {
        strcpy(p->input, path);
        strcpy(p->resolved, out);
        p->result = rc;
    }
    return rc;
}

static int worker_file_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *file,
                            int flags, int *out_flags) {
    (void)vfs;
    return system_unix->xOpen(system_unix, name, file, flags, out_flags);
}

static void register_worker_paths(void) {
    static const char name[] = "vela-worker-unix";
    sqlite3_vfs *base = sqlite3_vfs_find(NULL);
    if (!base || strcmp(base->zName, "unix") || sqlite3_vfs_find(name)) return;
    worker_unix = *base;
    worker_unix.zName = name;
    worker_unix.pNext = NULL;
    worker_unix.xFullPathname = worker_full_path;
    worker_unix.xOpen = worker_file_open;
    system_unix = base;
    if (sqlite3_vfs_register(&worker_unix, 0) != SQLITE_OK) system_unix = NULL;
}

int vx_worker_open_readonly(const char *path, sqlite3 **db, int flags) {
    // Defer initialization until the application actually uses SQLite.
    const int plain = SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX;
    if (!worker_paths_enabled || flags != plain || path[0] != '/' || opening ||
        pthread_once(&worker_once, register_worker_paths) || !system_unix ||
        sqlite3_vfs_find(NULL) != system_unix)
        return sqlite3_open_v2(path, db, flags, NULL);
    opening = path;
    int rc = sqlite3_open_v2(path, db, flags, worker_unix.zName);
    opening = NULL;
    return rc;
}
