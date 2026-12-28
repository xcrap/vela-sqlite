"""Native integration tests for SQLite."""
import json
import sqlite3
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from native_case import NativeCase, VELA


class SQLite(NativeCase):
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
        # Cross full vector boundaries and the 64-byte inline key threshold.
        for n in (0, 15, 16, 17, 31, 32, 60, 61, 1024):
            key = "a" * n
            for suffix in ("", '"', '\\', '🍇'):
                value = key + suffix + "x" * 17
                sql = 'select ? as "' + key + '"'
                expected = json.dumps([{key: value}], ensure_ascii=False, separators=(",", ":"))
                self.assertEqual(self.run_cmd(exe, sql, value).stdout, expected + "\n")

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
        # Force both key storage paths and multiple growth steps while
        # holding onto the result across a second independent query.
        names = ["k" * n + '"🌊' + str(n) for n in (1, 3, 5, 6, 9, 12, 31, 255, 512)]
        sql = "select " + ",".join('?1 as "' + k.replace('"', '""') + '"' for k in names)
        value = '☃"\\' * 257
        rows = self.run_cmd(exe, sql, value).stdout.splitlines()
        self.assertEqual(json.loads(rows[0]), [dict.fromkeys(names, value)])
        self.assertEqual(rows[1], '[{"id":3}]')
        asm = self.run_cmd(VELA, "asm", "example.vel").stdout
        self.assertNotIn("_sqlite3_str_append", {word for word in asm.split() if word.startswith("_sqlite3")})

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
