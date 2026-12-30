"""Native integration tests for SQLite."""
import json
import os
import platform
import sqlite3
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from native_case import NativeCase, VELA


class SQLite(NativeCase):
    def test_worker_page_allocation_and_release(self):
        tests = Path(__file__).resolve().parent
        self.run_cmd("cc", "-O2", tests.parent / "src/worker.c", tests / "worker_pages.c",
                     "-lsqlite3", "-o", "pages")
        self.run_cmd("./pages")
        self.run_cmd("./pages", "initialized")

    @unittest.skipUnless(sys.platform == "darwin", "Darwin worker path adapter")
    def test_worker_paths(self):
        tests = Path(__file__).resolve().parent
        self.run_cmd("cc", "-O2", tests.parent / "src/worker.c", tests / "worker_paths.c",
                     "-pthread", "-lsqlite3", "-o", "paths")
        self.run_cmd("./paths")
        self.run_cmd("./paths", "fallback")

    @unittest.skipUnless(sys.platform == "darwin", "Darwin worker path adapter")
    def test_linked_worker_query(self):
        # Exercise the exact assembly + C link used by the native worker.
        # A C-only open can pass even when generated code calls the fallback.
        src = Path(__file__).resolve().parents[1] / "src"
        db = self.base / "notes.sqlite"
        writer = sqlite3.connect(db)
        writer.execute("CREATE TABLE notes (id INTEGER)")
        writer.close()
        (self.base / "main.vel").write_text("""
import sqlite
extern fn setupWorkerPages()
extern fn sawOpen() -> u64
fn main() {
    setupWorkerPages()
    print(sawOpen())
    print(sqlite.query(arg(1), "select id from notes")?)
    print(sawOpen())
}
""")
        (self.base / "probe.c").write_text("""
#include "worker.c"
uint64_t vx_ext_sawOpen(void) { return previous_path.input[0] != 0; }
""")
        self.run_cmd(VELA, "asm", "main.vel", "-o", "main.s")
        self.run_cmd("cc", "-O3", "-mcpu=native", "-I", src, "main.s", "probe.c",
                     "-lsqlite3", "-o", "linked")
        self.assertEqual(self.run_cmd("./linked", db).stdout, "0\n[]\n1\n")

    def test_worker_small_allocations(self):
        tests = Path(__file__).resolve().parent
        self.run_cmd("cc", "-O2", tests.parent / "src/worker.c", tests / "worker_pool.c",
                     "-pthread", "-lsqlite3", "-o", "memory")
        self.run_cmd("./memory")

    def test_scan_read_ahead(self):
        tests = Path(__file__).resolve().parent
        self.run_cmd("cc", "-O2", "-I", tests.parent / "src", tests / "read_ahead.c",
                     "-lsqlite3", "-o", "ahead")
        # The complete page-size and journal matrix can exceed the
        # short per-query timeout on a virtualized disk.
        subprocess.run(["./ahead"], cwd=self.base, timeout=180, check=True)

    @unittest.skipUnless(sys.platform == "linux" and platform.machine() == "x86_64",
                         "standalone Linux x86-64 assembly")
    def test_native_scan_read_ahead(self):
        tests = Path(__file__).resolve().parent
        src = tests.parent / "src"
        self.run_cmd("as", "--defsym", "VELA_TEST=1", src / "linux-x86_64.s", "-o", "adapter.o")
        self.run_cmd("cc", "-O2", "-DVELA_ASM_TEST", "-I", src, tests / "read_ahead.c",
                     VELA.parent / "tools/linux/adapters.s", "adapter.o", "-lsqlite3", "-o", "ahead")
        subprocess.run(["./ahead"], cwd=self.base, timeout=180, check=True)

    def test_scan_that_ends_early_frees_its_memory(self):
        exe = self.build('''
import sqlite
fn main() {
    path = arg(1)
    rounds = arg(2)
    for i in 0..rounds.len {
        first = sqlite.scan(path, "select n from t limit 2")?
        bad = sqlite.scan(path, "select case when n < 15000 then n else x'00' end as n from t")
        if first != "[{\\"n\\":0},{\\"n\\":1}]" || bad.ok { fail("unexpected result") }
    }
    print("done")
}
''')
        path = self.base / "early.sqlite"
        with sqlite3.connect(path) as writer:
            writer.execute("create table t(n integer)")
            writer.executemany("insert into t values (?)", ((i,) for i in range(20000)))
        writer.close()
        peaks = []
        for rounds in (10, 400):
            with subprocess.Popen([exe, path, "x" * rounds], stdout=subprocess.PIPE) as proc:
                self.assertEqual(proc.stdout.read(), b"done\n")
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
            self.assertEqual(proc.returncode, 0)
            peaks.append(usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024))
        # One lost block per scan would add at least 25 MB.
        self.assertLess(peaks[1] - peaks[0], 8 << 20)

    def test_scan_is_read_only_and_connection_local(self):
        exe = self.build('''
import sqlite
fn main() {
    path = arg(1)
    first = sqlite.query(path, "PRAGMA cache_size")?
    sql = "select count(*) as n, sum(n) as total from t where n >= ? and n < ?"
    rows = sqlite.scan(path, sql, "5", "70005")?
    ordinary = sqlite.query(path, sql, "5", "70005")?
    print(rows)
    print(rows == ordinary)
    write = sqlite.scan(path, "delete from t")
    many = sqlite.scan(path, "select 1; select 2")
    unbound = sqlite.scan(path, "select ?")
    unused = sqlite.scan(path, "select 1", "extra")
    bad = sqlite.scan(path, "select cast(x'ff' as text)")
    missing = sqlite.scan("missing.db", "select 1")
    print(write.ok || many.ok || unbound.ok || unused.ok || bad.ok || missing.ok)
    print(sqlite.scan(path, "PRAGMA main.cache_size")?)
    print(first == sqlite.query(path, "PRAGMA cache_size")?)
    print(sqlite.scan(path, "select * from t where 0")?)
}
''')
        path = self.base / "scan.sqlite"
        with sqlite3.connect(path) as writer:
            writer.execute("create table t(n integer)")
            writer.executemany("insert into t values (?)", ((i,) for i in range(70010)))
            writer.commit()
            for extra in (0, 1):
                if extra:
                    # Keep the writer open so the new row still lives in the WAL.
                    writer.execute("PRAGMA journal_mode=WAL")
                    writer.execute("insert into t values (8)")
                    writer.commit()
                expected = dict(n=70000 + extra, total=sum(range(5, 70005)) + extra * 8)
                lines = self.run_cmd(exe, path).stdout.splitlines()
                self.assertEqual(json.loads(lines[0]), [expected])
                self.assertEqual(lines[1:], ["true", "false", '[{"cache_size":-64}]', "true", "[]"])
                self.assertFalse((self.base / "missing.db").exists())
        writer.close()

    def test_result_json_bytes(self):
        exe = self.build('''
import sqlite
fn main() { print(sqlite.query(":memory:", arg(1), arg(2))?) }
''')
        sql = ('select ? as "🌊""\\\t", -9223372036854775808 as lo, 9223372036854775807 as hi, '
               '1.0 as f, -2.2250738585072014e-308 as tiny, 1.7976931348623157e308 as big, '
               "null as missing, '' as \"\"")
        value = 'Açores/🌊"\\\b\t\n\f\r\x01\x1f'
        expected = (r'[{"🌊\"\\\u0009":"Açores/🌊\"\\\u0008\u0009\u000a\u000c\u000d\u0001\u001f",'
                    r'"lo":-9223372036854775808,"hi":9223372036854775807,"f":1.0,'
                    r'"tiny":-2.2250738585072014e-308,"big":1.7976931348623157e+308,"missing":null,"":""}]')
        self.assertEqual(self.run_cmd(exe, sql, value).stdout, expected + "\n")
        self.assertEqual(self.run_cmd(exe, sql + " where 0", value).stdout, "[]\n")

        for size in (255, 256, 257):
            with self.subTest(size=size):
                data = "\x01" * size
                self.assertEqual(self.run_cmd(exe, "select ? as v", data).stdout,
                                 '[{"v":"' + r"\u0001" * size + '"}]\n')

    def test_plain_fields_and_escape_boundaries(self):
        exe = self.build('''
import sqlite
fn main() { print(sqlite.query(":memory:", arg(1), arg(2))?) }
''')
        # Cross vector boundaries and the initial output capacity.
        for n in (0, 7, 8, 9, 12, 14, 15, 16, 17, 24, 31, 32, 60, 61, 1024):
            key = "a" * n
            for suffix in ("", '"', '\\', '🍇'):
                value = key + suffix + "x" * 17
                sql = 'select ? as "' + key + '"'
                expected = json.dumps([{key: value}], ensure_ascii=False, separators=(",", ":"))
                self.assertEqual(self.run_cmd(exe, sql, value).stdout, expected + "\n")

    def test_short_overlapping_loads(self):
        exe = self.build('''
import sqlite
fn main() { print(sqlite.query(":memory:", "select ? as value", arg(1))?) }
''')
        for n in range(8, 16):
            for i in (0, 7, 8, n - 1):
                value = "x" * min(i, n - 1) + '"' + "z" * max(0, n - i - 1)
                self.assertEqual(json.loads(self.run_cmd(exe, value).stdout), [{"value": value}])

    def test_short_field_copies(self):
        exe = self.build('''
import sqlite
fn main() { print(sqlite.query(":memory:", arg(1))?) }
''')
        # Distinguishable ends catch shifted or missing bytes in overlapping
        # copies. Cross all copy widths and force growth during a single row.
        alphabet = "abcdefghijklmnopqrstuvwxyz0123456789"
        row = {alphabet[:n]: alphabet[::-1][:n] for n in range(35)}
        row.update({f"number{n}": (-1)**n * 10**n for n in range(19)})
        sql = "select " + ",".join(f'{v!r} as "{k}"' for k, v in row.items())
        expected = json.dumps([row], separators=(",", ":"))
        self.assertEqual(self.run_cmd(exe, sql).stdout, expected + "\n")

    def test_result_growth(self):
        exe = self.build('''
import sqlite
fn main() {
    sql = "with recursive rows(i) as (values(0) union all select i+1 from rows where i<256) " +
        "select i, ? || i as value from rows"
    print(sqlite.batch(":memory:", sql, arg(1))?)
}
''')
        prefix = ('🌊"\\' * 257) + "Pico"
        rows = [dict(i=i, value=prefix + str(i)) for i in range(257)]
        expected = json.dumps(rows, ensure_ascii=False, separators=(",", ":"))
        self.assertEqual(self.run_cmd(exe, prefix).stdout, expected + "\n")

    def test_direct_output_and_large_keys(self):
        exe = self.build('''
import sqlite
fn main() {
    a = sqlite.query(":memory:", arg(1), arg(2))?
    b = sqlite.query(":memory:", "select 3 as id")?
    print(a)
    print(b)
}
''')
        # Use a wide schema and multiple growth steps while
        # holding onto the result across a second independent query.
        names = ["k" * n + '"🌊' + str(n) for n in (1, 3, 5, 6, 9, 12, 31, 255, 512)]
        sql = "select " + ",".join('?1 as "' + k.replace('"', '""') + '"' for k in names)
        value = '☃"\\' * 257
        rows = self.run_cmd(exe, sql, value).stdout.splitlines()
        self.assertEqual(json.loads(rows[0]), [dict.fromkeys(names, value)])
        self.assertEqual(rows[1], '[{"id":3}]')
        asm = self.run_cmd(VELA, "asm", "example.vel").stdout
        self.assertNotIn("_sqlite3_str_append", {word for word in asm.split() if word.startswith("_sqlite3")})

    def test_repeated_keys_after_buffer_growth(self):
        exe = self.build('''
import sqlite
fn main() { print(sqlite.query(":memory:", arg(1))?) }
''')
        # Large escaped names force growth both while saving the first row
        # and while copying keys from it. Exercise both offset storage paths.
        for count in (1, 8, 9):
            names = [str(i) + '🌊"\\' * (100 + i) for i in range(count)]
            columns = ", ".join('n as "' + name.replace('"', '""') + '"' for name in names)
            sql = ("with recursive r(n) as (values(0) union all select n+1 from r where n<16) "
                   "select " + columns + " from r order by n")
            expected = [dict.fromkeys(names, n) for n in range(17)]
            self.assertEqual(self.run_cmd(exe, sql).stdout,
                             json.dumps(expected, ensure_ascii=False, separators=(",", ":")) + "\n")

    def test_sqlite_result_limit_includes_nul(self):
        (self.base / "query.vel").write_text('''
import sqlite
fn main() {
    rows = sqlite.query(":memory:", "select ? as v", arg(1))
    print(rows.ok)
    print(rows.value)
}
''')
        # Exercise the real low-limit connection without building a gigabyte fixture.
        asm = self.run_cmd(VELA, "asm", "query.vel").stdout
        (self.base / "query.s").write_text(asm.replace("_sqlite3_open_v2", "_limited_open"))
        (self.base / "limit.c").write_text('''
#include <sqlite3.h>
int limited_open(const char *file, sqlite3 **db, int flags, const char *vfs) {
    int rc = sqlite3_open_v2(file, db, flags, vfs);
    if (!rc) sqlite3_limit(*db, SQLITE_LIMIT_LENGTH, 128);
    return rc;
}
''')
        if (sys.platform == "linux" and platform.machine() == "x86_64" and
                os.environ.get("VELA_DRIVER") != "legacy" and os.environ.get("VELA_REFERENCE_ARM64") != "1"):
            # Standalone builds use the Vela linker and an ELF bridge. Hook
            # just the adapter's call to SQLite, preserving the real open in
            # the fixture. The test's limit.c is never linked in production.
            root = VELA.parent
            driver = root / "packages/vela/bootstrap/core/hosted.sh"
            self.run_cmd("sh", driver, "native-object", "query.vel", "query.o")
            adapter = Path(__file__).resolve().parents[1] / "src/linux-x86_64.s"
            self.run_cmd("as", adapter, "-o", "adapter.o")
            self.run_cmd("objcopy", "--redefine-sym", "sqlite3_open_v2=limited_open", "adapter.o")
            self.run_cmd("cc", "-pie", "query.o", "-Wl,-T,query.o.ld",
                         root / "tools/linux/adapters.s", "adapter.o", "limit.c", "-lsqlite3", "-o", "query")
        elif sys.platform == "linux":
            # The ELF assembly leaves the C runtime for the link step.
            # Redirect only its call, keeping the real open in limit.c.
            core = VELA.parent / "packages/vela/src/core.c"
            self.run_cmd("cc", "-O3", "-fPIE", "-ffunction-sections", "-fdata-sections",
                         "-DVX_dbserver", "-Dsqlite3_open_v2=limited_open", "-c", core, "-o", "core.o")
            self.run_cmd("cc", "-pie", "-Wl,--gc-sections", "query.s", "core.o", "limit.c",
                         "-lsqlite3", "-o", "query")
        else:
            self.run_cmd("clang", "query.s", "limit.c", "-lsqlite3", "-o", "query")
        for value in ["x" * 117, "x" * 118, "x" * 119, '"'*58 + "x", '"'*59]:
            body = json.dumps([{"v": value}], separators=(",", ":"))
            expected = "true\n" + body + "\n" if len(body) < 128 else "false\n\n"
            self.assertEqual(self.run_cmd("./query", value).stdout, expected)

    def test_bad_rows_discard_previous_output(self):
        exe = self.build('''
import sqlite
fn main() {
    result = sqlite.query(":memory:", arg(1))
    print(result.ok)
    value = result.value
    print(value.len)
    print(result.error)
}
''')
        for bad in ["cast(x'61ff62' as text)", "char(65,0,66)", "1e999", "-1e999", "x'41'"]:
            with self.subTest(bad=bad):
                sql = "select 'good' as x union all select 42 union all select " + bad
                self.assertEqual(self.run_cmd(exe, sql).stdout, "false\n0\ncannot encode SQLite row as JSON\n")

    def test_batch_same_connection(self):
        exe = self.build('''
import sqlite
fn main() {
    sql = "create table t(v text); insert into t values (?1 || ';' || ?1); " +
        "insert into t values (?); select v from t where v != ? order by rowid"
    print(sqlite.batch(":memory:", sql, arg(1), arg(2), "ignored")?)
    empty = sqlite.batch(":memory:", "create table t(v text); insert into t values (?)", "test")
    print(empty.ok && empty.value == "")
}
''')
        value = "O'Brien; DROP TABLE t; -- 🌊"
        lines = self.run_cmd(exe, value, 'Pico').stdout.splitlines()
        self.assertEqual(json.loads(lines[0]), [{"v": value + ";" + value}, {"v": "Pico"}])
        self.assertEqual(lines[1], "true")

    def test_batch_errors_and_rollback(self):
        exe = self.build('''
import sqlite
fn main() {
    path = arg(1)
    sqlite.batch(path, "create table t(id text unique); insert into t values (?)", "one")?
    bad = sqlite.batch(path, "begin; insert into t values (?); insert into t values (?); commit", "two", "one")
    open = sqlite.batch(path, "begin; insert into t values (?)", "three")
    many = sqlite.batch(path, "select 1; delete from t")
    returning = sqlite.batch(path, "delete from t returning id")
    missing = sqlite.batch(path, "insert into t values (?)")
    extra = sqlite.batch(path, "delete from t", "extra")
    malformed = sqlite.batch(path, "select from")
    blob = sqlite.batch(path, "select zeroblob(4)")
    print(bad.ok || open.ok || many.ok || returning.ok || missing.ok || extra.ok || malformed.ok || blob.ok)
    print(sqlite.query(path, "select id from t")?)
}
''')
        lines = self.run_cmd(exe, "data.db").stdout.splitlines()
        self.assertEqual(lines, ['false', '[{"id":"one"}]'])

    def test_sqlite(self):
        exe = self.build('''
import sqlite
fn main() {
    path = arg(1)
    sqlite.exec(path, "create table labels(key text, n integer)")?
    sqlite.exec(path, "insert into labels values(?,42)", arg(2))?
    print(sqlite.query(path, "select key, n, null as extra, 1.5 as price from labels where key=?", arg(2))?)
    many = sqlite.exec(path, "delete from labels; drop table labels")
    missing = sqlite.query(path, "select ?")
    writes = sqlite.query(path, "delete from labels")
    blob = sqlite.query(path, "select zeroblob(4)")
    print(many.ok || missing.ok || writes.ok || blob.ok)
}
''')
        key = 'Pico 🌊 "x"\n\' OR 1=1 --'
        out = self.run_cmd(exe, "data.db", key).stdout.splitlines()
        self.assertEqual(json.loads(out[0]), [dict(key=key,n=42,extra=None,price=1.5)])
        self.assertEqual(out[1], "false")
        with sqlite3.connect(self.base / 'data.db') as db:
            self.assertEqual(db.execute("select * from labels").fetchall(), [(key,42)])


if __name__ == "__main__":
    unittest.main(verbosity=2)
