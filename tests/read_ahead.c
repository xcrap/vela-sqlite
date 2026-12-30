// Compare scans that read ahead with SQLite's own reads of the same file.
#include <poll.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ahead.h"

#ifdef VELA_ASM_TEST
#include <stddef.h>
_Static_assert(sizeof(sqlite3_io_methods) == 152, "unexpected file method table");
_Static_assert(offsetof(vx_sql_ahead, data) == 184, "unexpected scan state");
extern vx_sql_ahead *test_read_ahead(sqlite3 *);
extern int test_ahead_read(sqlite3_file *, void *, int, sqlite3_int64);
#define vx_sql_read_ahead test_read_ahead
#define vx_ahead_read test_ahead_read
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void run(sqlite3 *db, const char *sql) {
    char *why = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &why) != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", sql, why);
        exit(1);
    }
}

static sqlite3 *reader(const char *path, vx_sql_ahead **ahead) {
    sqlite3 *db;
    CHECK(sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, NULL) == SQLITE_OK);
    if (ahead) CHECK((*ahead = vx_sql_read_ahead(db)));
    sqlite3_exec(db, "PRAGMA main.cache_size=-64", NULL, NULL, NULL);
    return db;
}

// Hash every value and the final status, so failures must match too.
static int status;
static uint64_t answer(sqlite3 *db, const char *sql) {
    sqlite3_stmt *q = NULL;
    uint64_t h = 1469598103934665603u;
    int rc = sqlite3_prepare_v2(db, sql, -1, &q, NULL);
    while (rc == SQLITE_OK || rc == SQLITE_ROW) {
        if ((rc = sqlite3_step(q)) != SQLITE_ROW) break;
        for (int i = 0; i < sqlite3_column_count(q); i++) {
            const unsigned char *s = sqlite3_column_blob(q, i);
            for (int n = sqlite3_column_bytes(q, i); n-- > 0;) h = (h ^ *s++) * 1099511628211u;
            h = (h ^ 0xff) * 1099511628211u;
        }
    }
    sqlite3_finalize(q);
    status = rc;
    return h ^ (uint64_t)rc << 48;
}

// Stopping early leaves a block with the first rows of u, which changes in
// place. Run first and last, a block kept past its lock gives old numbers.
#define START "select sum(n) from (select n from u limit 1500)"
static const char *QUERIES[] = {
    START,
    "select count(*), sum(n), sum(length(s)) from t",
    "select n, s from t where n % 97 = 5",
    "select n from t order by n desc limit 500",
    "select count(*), max(s) from t where n in (select n * 7919 % 9000 from t)",
    "select sum(a.n * b.n) from t a join t b on b.n = (a.n * 31) % 9000",
    "pragma integrity_check",
    START,
};
enum { COUNT = sizeof(QUERIES) / sizeof(*QUERIES) };

static void compare(const char *path) {
    vx_sql_ahead *a;
    sqlite3 *plain = reader(path, NULL), *ahead = reader(path, &a);
    for (int i = 0; i < COUNT; i++) CHECK(answer(plain, QUERIES[i]) == answer(ahead, QUERIES[i]));
    CHECK(sqlite3_close(plain) == SQLITE_OK && sqlite3_close(ahead) == SQLITE_OK);
    free(a);
}

static void remove_db(const char *path) {
    char name[64];
    const char *ends[] = {"", "-wal", "-shm", "-journal"};
    for (int i = 0; i < 4; i++) { snprintf(name, sizeof name, "%s%s", path, ends[i]); unlink(name); }
}

static sqlite3 *fill(const char *path, int page) {
    sqlite3 *db;
    char sql[128];
    remove_db(path);
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    snprintf(sql, sizeof sql, "pragma page_size=%d; create table t(n integer, s text)", page);
    run(db, sql);
    // Mix short rows, rows with overflow pages, an index and freed pages.
    run(db, "with recursive c(i) as (select 0 union all select i+1 from c where i<8999)"
            "insert into t select i, printf('%.*c', case when i%50=0 then 9000 else i%60 end, char(65+i%26)) from c;"
            "create index by_n on t(n);"
            "create table u(n integer); insert into u select n + 1000000 from t");
    return db;
}

static void page_sizes(void) {
    int sizes[] = {512, 1024, 4096, 16384, 32768, 65536};
    for (int i = 0; i < 6; i++) {
        sqlite3 *db = fill("pages.db", sizes[i]);
        compare("pages.db");
        run(db, "delete from t where n % 3 = 1; insert into t select n + 9000, s from t where n % 5 = 0");
        compare("pages.db");
        sqlite3_close(db);
        // A damaged file must fail, or answer, exactly as it does without us.
        long size;
        FILE *f = fopen("pages.db", "rb");
        CHECK(f && !fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0);
        fclose(f);
        long cuts[] = {size - 1, size - sizes[i], size - 40000, size / 2 + 77, size / 3};
        for (int k = 0; k < 5; k++) { CHECK(!truncate("pages.db", cuts[k])); compare("pages.db"); }
    }
    remove_db("pages.db");
}

// The same connections read again after another one has changed every row.
static void changes(const char *journal) {
    char sql[128];
    sqlite3 *writer = fill("change.db", 4096);
    snprintf(sql, sizeof sql, "pragma journal_mode=%s", journal);
    run(writer, sql);
    vx_sql_ahead *a;
    sqlite3 *plain = reader("change.db", NULL), *ahead = reader("change.db", &a);
    for (int round = 0; round < 12; round++) {
        for (int i = 0; i < COUNT; i++) CHECK(answer(plain, QUERIES[i]) == answer(ahead, QUERIES[i]));
        run(writer, "update u set n = n + 1; update t set n = n + 1, s = lower(s) || 'x'");
        if (round % 3 == 2) run(writer, "pragma wal_checkpoint(truncate)");
    }
    // It does read ahead, and forgets the block with the lock.
    run(ahead, "begin");
    answer(ahead, START);
    CHECK(a->length);
    run(ahead, "commit");
    CHECK(!a->length);
    CHECK(sqlite3_close(plain) == SQLITE_OK && sqlite3_close(ahead) == SQLITE_OK);
    free(a);
    sqlite3_close(writer);
    remove_db("change.db");
}

// A WAL reader keeps its snapshot while a writer commits and checkpoints.
static void snapshot(void) {
    sqlite3 *writer = fill("snap.db", 4096);
    run(writer, "pragma journal_mode=wal; pragma wal_autocheckpoint=0; pragma wal_checkpoint(truncate)");
    for (int start = 0; start < 2; start++) {
        // First with an empty log, then with earlier commits still in it.
        vx_sql_ahead *a;
        sqlite3 *db = reader("snap.db", &a);
        sqlite3_stmt *q;
        long long want = 0, got = 0, rows = 0;
        CHECK(sqlite3_prepare_v2(writer, "select sum(n) from t", -1, &q, NULL) == SQLITE_OK);
        CHECK(sqlite3_step(q) == SQLITE_ROW);
        want = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
        CHECK(sqlite3_prepare_v2(db, "select n from t not indexed", -1, &q, NULL) == SQLITE_OK);
        while (sqlite3_step(q) == SQLITE_ROW) {
            got += sqlite3_column_int64(q, 0);
            if (++rows % 1000 == 0) {
                run(writer, "update t set n = n + 1000000");
                sqlite3_wal_checkpoint_v2(writer, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
            }
        }
        CHECK(sqlite3_finalize(q) == SQLITE_OK);
        CHECK(rows == 9000 && got == want);
        CHECK(sqlite3_close(db) == SQLITE_OK);
        free(a);
    }
    sqlite3_close(writer);
    remove_db("snap.db");
}

// Fail reads that touch one range of the file, below any read-ahead.
static struct {
    sqlite3_io_methods methods;
    const sqlite3_io_methods *base;
    sqlite3_int64 from, to;
    int code, once, reads;
} faulty;

static int faulty_read(sqlite3_file *file, void *out, int n, sqlite3_int64 at) {
    faulty.reads++;
    if (at < faulty.to && at + n > faulty.from) {
        if (faulty.once) faulty.to = 0;
        memset(out, 0, n);
        return faulty.code;
    }
    return faulty.base->xRead(file, out, n, at);
}

static uint64_t with_fault(int ahead, const char *sql, sqlite3_int64 at, int code, int once) {
    sqlite3 *db = reader("fault.db", NULL);
    sqlite3_file *file = NULL;
    vx_sql_ahead *a = NULL;
    CHECK(sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &file) == SQLITE_OK);
    faulty.base = file->pMethods;
    faulty.methods = *faulty.base;
    faulty.methods.xRead = faulty_read;
    faulty.from = at;
    faulty.to = code ? at + 1 : 0;
    faulty.code = code;
    faulty.once = once;
    faulty.reads = 0;
    file->pMethods = &faulty.methods;
    if (ahead) CHECK((a = vx_sql_read_ahead(db)));
    uint64_t result = answer(db, sql);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    free(a);
    return result;
}

// A failed or short read has the result SQLite gives without read-ahead. If
// the read of a block fails and the page alone then succeeds, so does the scan.
static void faults(void) {
    const char *all = "select sum(n), sum(length(s)) from t not indexed";
    sqlite3 *db = fill("fault.db", 4096);
    long long pages;
    sqlite3_stmt *q;
    CHECK(sqlite3_prepare_v2(db, "pragma page_count", -1, &q, NULL) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW);
    pages = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    sqlite3_close(db);
    uint64_t good = with_fault(0, all, 0, SQLITE_OK, 0);
    int plain = faulty.reads;
    CHECK(with_fault(1, all, 0, SQLITE_OK, 0) == good);
    CHECK(faulty.reads < plain / 4);
    int codes[] = {SQLITE_IOERR_READ, SQLITE_IOERR_SHORT_READ}, failed = 0, recovered = 0;
    for (long long page = 0; page < pages; page += 3) {
        for (int k = 0; k < 2; k++) {
            sqlite3_int64 at = page * 4096 + (page * 577) % 4096;
            CHECK(with_fault(0, all, at, codes[k], 0) == with_fault(1, all, at, codes[k], 0));
            failed += status != SQLITE_DONE;
            uint64_t once = with_fault(1, all, at, codes[k], 1);
            CHECK(once == good || status != SQLITE_DONE);
            recovered += once == good;
        }
    }
    CHECK(failed > 100 && recovered > 100);
    remove_db("fault.db");
}

// Scans that interleave, restart or stop early, on shared and separate
// connections. Row k of t always holds the number k.
static void interleaved(void) {
    static int length[9000];
    sqlite3_stmt *lengths;
    sqlite3 *db = fill("mixed.db", 4096);
    CHECK(sqlite3_prepare_v2(db, "select length(s) from t order by n", -1, &lengths, NULL) == SQLITE_OK);
    for (int k = 0; k < 9000; k++) {
        CHECK(sqlite3_step(lengths) == SQLITE_ROW);
        length[k] = sqlite3_column_int(lengths, 0);
    }
    sqlite3_finalize(lengths);
    sqlite3_close(db);
    for (int turn = 0; turn < 20; turn++) {
        vx_sql_ahead *a, *b;
        sqlite3 *first = reader("mixed.db", &a), *second = reader("mixed.db", &b);
        sqlite3_stmt *q[4];
        int row[4] = {0};
        unsigned seed = turn + 1;
        for (int i = 0; i < 4; i++)
            CHECK(sqlite3_prepare_v2(i < 3 ? first : second, "select n, length(s) from t not indexed", -1, &q[i], NULL) == SQLITE_OK);
        for (int step = 0; step < 300; step++) {
            seed = seed * 1103515245 + 12345;
            int i = (seed >> 16) % 4;
            for (int n = (seed >> 8) % 200; n > 0; n--) {
                if (sqlite3_step(q[i]) != SQLITE_ROW) { CHECK(row[i] == 9000); row[i] = 0; break; }
                int k = row[i]++;
                CHECK(sqlite3_column_int(q[i], 0) == k && sqlite3_column_int(q[i], 1) == length[k]);
            }
            if (seed % 31 == 0) { sqlite3_reset(q[i]); row[i] = 0; }
        }
        for (int i = 0; i < 4; i++) sqlite3_finalize(q[i]);
        CHECK(sqlite3_close(first) == SQLITE_OK && sqlite3_close(second) == SQLITE_OK);
        free(a);
        free(b);
    }
    remove_db("mixed.db");
}

// Another process adds one to every row, commit after commit, until its input
// closes. A scan must never see two different numbers.
static int write_until_closed(const char *path) {
    sqlite3 *db;
    struct pollfd input = {.fd = 0, .events = POLLIN};
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    run(db, "pragma synchronous=off");
    for (int i = 0; !poll(&input, 1, 0); i++) {
        run(db, "update w set n = n + 1");
        // Move the commits into the database file, where scans read ahead.
        if (i % 2) sqlite3_exec(db, i % 4 == 1 ? "pragma wal_checkpoint" : "pragma wal_checkpoint(truncate)", NULL, NULL, NULL);
    }
    sqlite3_close(db);
    return 0;
}

static void processes(const char *self, const char *journal) {
    char text[256];
    sqlite3 *db = fill("shared.db", 4096);
    snprintf(text, sizeof text, "pragma journal_mode=%s; create table w(n integer);"
             "insert into w select 1000000 from t, (select 1 union select 2 union select 3)", journal);
    run(db, text);
    sqlite3_close(db);
    snprintf(text, sizeof text, "'%s' write shared.db", self);
    FILE *writer = popen(text, "w");
    CHECK(writer);
    vx_sql_ahead *kept;
    sqlite3 *same = reader("shared.db", &kept);
    sqlite3_busy_timeout(same, 5000);
    long long last = 0;
    int changed = 0, scans = 0;
    for (; scans < 100000 && changed < 60; scans++) {
        vx_sql_ahead *fresh = NULL;
        sqlite3 *one = scans % 2 ? reader("shared.db", &fresh) : same;
        sqlite3_stmt *q;
        sqlite3_busy_timeout(one, 5000);
        int early = scans % 4 == 0, rows = 0, rc;
        long long number = 0;
        CHECK(sqlite3_prepare_v2(one, "select n from w", -1, &q, NULL) == SQLITE_OK);
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            long long n = sqlite3_column_int64(q, 0);
            if (!rows++) number = n;
            CHECK(n == number);
            if (early && rows == 1200) break;
            if (rows % 6000 == 0) usleep(1500);  // Let commits land during the scan.
        }
        CHECK(early ? rc == SQLITE_ROW : rc == SQLITE_DONE && rows == 27000);
        CHECK(sqlite3_finalize(q) == SQLITE_OK);
        if (fresh) { CHECK(sqlite3_close(one) == SQLITE_OK); free(fresh); }
        CHECK(number >= last);
        changed += number != last;
        last = number;
    }
    CHECK(changed == 60);
    CHECK(sqlite3_close(same) == SQLITE_OK);
    free(kept);
    CHECK(!pclose(writer));
    remove_db("shared.db");
}

// In rollback mode a writer has to wait for the scan to end. SQLite calls the
// database busy. The build in macOS can report a failed lock instead.
static void blocked(void) {
    sqlite3 *writer = fill("block.db", 4096);
    vx_sql_ahead *a;
    sqlite3 *db = reader("block.db", &a);
    sqlite3_stmt *q;
    CHECK(sqlite3_prepare_v2(db, "select n from t not indexed", -1, &q, NULL) == SQLITE_OK);
    for (int k = 0; k < 9000; k++) {
        CHECK(sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0) == k);
        if (k % 1000 == 500) CHECK(sqlite3_exec(writer, "update t set n = -1", NULL, NULL, NULL) != SQLITE_OK);
    }
    CHECK(sqlite3_step(q) == SQLITE_DONE && sqlite3_finalize(q) == SQLITE_OK);
    run(writer, "update t set n = -1");
    CHECK(sqlite3_close(db) == SQLITE_OK);
    free(a);
    sqlite3_close(writer);
    remove_db("block.db");
}

// Any mix of offsets and sizes returns the bytes and status of a direct read.
enum { FILE_SIZE = 300123 };
static unsigned char memory[FILE_SIZE];
static int memory_read(sqlite3_file *file, void *out, int n, sqlite3_int64 at) {
    (void)file;
    int have = at >= FILE_SIZE ? 0 : FILE_SIZE - at < n ? (int)(FILE_SIZE - at) : n;
    if (have) memcpy(out, memory + at, have);
    memset((char *)out + have, 0, n - have);
    return have == n ? SQLITE_OK : SQLITE_IOERR_SHORT_READ;
}

static void offsets(void) {
    static const sqlite3_io_methods base = {.iVersion = 1, .xRead = memory_read};
    vx_sql_ahead *a = calloc(1, sizeof *a);
    CHECK(a);
    a->methods = base;
    a->methods.xRead = vx_ahead_read;
    a->base = &base;
    a->window = VX_AHEAD_MIN;
    sqlite3_file file = {&a->methods};
    unsigned seed = 9;
    for (int i = 0; i < FILE_SIZE; i++) memory[i] = (unsigned char)((seed = seed * 1103515245 + 12345) >> 16);
    static unsigned char x[70000], y[70000];
    sqlite3_int64 at = 0;
    for (int i = 0; i < 200000; i++) {
        seed = seed * 1103515245 + 12345;
        int n = 1 << ((seed >> 16) % 17);
        if ((seed >> 8) % 8 == 0) at = (seed >> 4) % (FILE_SIZE + 5000);
        int rx = file.pMethods->xRead(&file, x, n, at), ry = memory_read(&file, y, n, at);
        CHECK(rx == ry && !memcmp(x, y, n));
        at += n;
        if (at > FILE_SIZE + 5000) at = 0;
    }
    free(a);
}

int main(int argc, char **argv) {
    if (argc == 3) return write_until_closed(argv[2]);
    offsets();
    page_sizes();
    changes("delete");
    changes("truncate");
    changes("wal");
    snapshot();
    blocked();
    faults();
    interleaved();
    processes(argv[0], "delete");
    processes(argv[0], "wal");
    // Nothing to attach to: the connection stays as it was.
    sqlite3 *db;
    CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK && !vx_sql_read_ahead(db));
    sqlite3_close(db);
    return 0;
}
