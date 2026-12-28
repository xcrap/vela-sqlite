// Run in a separate process. Compare the worker to SQLite's default VFS,
// including error cases where SQLite returns an open handle to be closed.
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void vx_ext_setupWorkerPages(void);
int vx_worker_open_readonly(const char *, sqlite3 **, int);

static sqlite3_vfs *system_vfs;
static int private_vfs;

static void sql(sqlite3 *db, const char *text) {
    assert(sqlite3_exec(db, text, NULL, NULL, NULL) == SQLITE_OK);
}

static void create(const char *name, int value) {
    sqlite3 *db = NULL;
    assert(sqlite3_open(name, &db) == SQLITE_OK);
    char text[100];
    snprintf(text, sizeof text, "CREATE TABLE t(v); INSERT INTO t VALUES(%d)", value);
    sql(db, text);
    assert(sqlite3_close(db) == SQLITE_OK);
}

static int read_value(sqlite3 *db, int *out) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT v FROM t", -1, &stmt, NULL);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) *out = sqlite3_column_int(stmt, 0);
    int end = sqlite3_finalize(stmt);
    return rc == SQLITE_ROW ? end : rc;
}

static void probe(const char *path, int expected) {
    sqlite3 *regular = NULL, *worker = NULL;
    int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX;
    int a = sqlite3_open_v2(path, &regular, flags, NULL);
    int b = vx_worker_open_readonly(path, &worker, flags);
    assert(sqlite3_vfs_find(NULL) == system_vfs);
    assert(a == b);
    if (a == SQLITE_OK) {
        assert(sqlite3_db_readonly(worker, "main") == 1);
        assert(!strcmp(sqlite3_db_filename(worker, "main"), sqlite3_db_filename(regular, "main")));
        int x = -1, y = -1;
        a = read_value(regular, &x);
        b = read_value(worker, &y);
        assert(a == b && x == y);
        if (a == SQLITE_OK) {
            assert(x == expected);
            sqlite3_vfs *vfs = NULL;
            assert(sqlite3_file_control(worker, "main", SQLITE_FCNTL_VFS_POINTER, &vfs) == SQLITE_OK);
            if (private_vfs && path[0] == '/') {
                assert(vfs != system_vfs && !strcmp(vfs->zName, "vela-worker-unix"));
            } else {
                assert(vfs == system_vfs);
            }
        }
    }
    assert((a == SQLITE_OK) == (expected >= 0));
    if (regular) assert(sqlite3_close(regular) == SQLITE_OK);
    if (worker) assert(sqlite3_close(worker) == SQLITE_OK);
}

static void absolute(char *out, const char *file) {
    assert(getcwd(out, PATH_MAX));
    assert(strlen(out) + strlen(file) + 2 <= PATH_MAX);
    strcat(out, "/");
    strcat(out, file);
}

static void links(void) {
    char path[PATH_MAX];
    assert(mkdir("left", 0700) == 0 && mkdir("right", 0700) == 0);
    create("left/db", 1);
    create("right/db", 2);
    absolute(path, "alias");
    assert(symlink("left/db", "alias") == 0);
    probe(path, 1);
    probe(path, 1);
    assert(unlink("alias") == 0 && symlink("right/db", "alias") == 0);
    probe(path, 2);
    assert(unlink("alias") == 0 && symlink("alias", "alias") == 0);
    probe(path, -1);
    assert(unlink("alias") == 0);

    // Repoint an intermediate component while its old target still exists.
    absolute(path, "via/db");
    assert(symlink("left", "via") == 0);
    probe(path, 1);
    probe(path, 1);
    assert(unlink("via") == 0 && symlink("right", "via") == 0);
    probe(path, 2);
    assert(unlink("via") == 0);
    probe(path, -1);

    // A relative name must follow a change of working directory.
    assert(chdir("left") == 0);
    probe("db", 1);
    assert(chdir("../right") == 0);
    probe("db", 2);
    assert(chdir("..") == 0);
    assert(unlink("left/db") == 0 && unlink("right/db") == 0);
    assert(rmdir("left") == 0 && rmdir("right") == 0);
}

static void replace(void) {
    char path[PATH_MAX];
    absolute(path, "main.db");
    probe(path, -1);
    create(path, 3);
    probe(path, 3);
    probe(path, 3);
    assert(link(path, "other") == 0);
    probe(path, 3);
    create("new", 4);
    assert(rename("new", path) == 0);
    probe(path, 4);
    probe("other", 3);
    assert(unlink("other") == 0 && unlink(path) == 0);
    assert(mkdir(path, 0700) == 0);
    probe(path, -1);
    assert(rmdir(path) == 0);
    FILE *bad = fopen(path, "wb");
    assert(bad && fprintf(bad, "%200s", "invalid header") == 200);
    assert(fclose(bad) == 0);
    probe(path, -1);
    assert(unlink(path) == 0);
}

static void live_wal(void) {
    char path[PATH_MAX];
    absolute(path, "main.db");
    create(path, 5);
    sqlite3 *writer = NULL;
    assert(sqlite3_open(path, &writer) == SQLITE_OK);
    sql(writer, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; UPDATE t SET v=6");
    assert(access("main.db-wal", F_OK) == 0);
    probe(path, 6);
    sql(writer, "BEGIN IMMEDIATE; UPDATE t SET v=7");
    probe(path, 6);
    sql(writer, "COMMIT");
    probe(path, 7);
    sql(writer, "BEGIN IMMEDIATE; UPDATE t SET v=8; ROLLBACK");
    probe(path, 7);
    assert(sqlite3_close(writer) == SQLITE_OK);
    probe(path, 7);
    assert(unlink(path) == 0);
    // A final read-only connection can leave empty WAL sidecars behind.
    assert(unlink("main.db-shm") == 0 || errno == ENOENT);
    assert(unlink("main.db-wal") == 0 || errno == ENOENT);
}

int main(int argc, char **argv) {
    char work[] = "worker-paths.XXXXXX";
    assert(mkdtemp(work) && chdir(work) == 0);
    system_vfs = sqlite3_vfs_find(NULL);
    assert(system_vfs && sqlite3_shutdown() == SQLITE_OK);
    if (argc == 1) {
        vx_ext_setupWorkerPages();
#ifdef __APPLE__
        private_vfs = !strcmp(system_vfs->zName, "unix");
#endif
    } else {
        assert(argc == 2 && !strcmp(argv[1], "fallback"));
    }
    links();
    replace();
    live_wal();
    assert(sqlite3_shutdown() == SQLITE_OK);
    assert(chdir("..") == 0 && rmdir(work) == 0);
}
