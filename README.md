# SQLite

Use `import sqlite` for prepared statements through the [native adapter](src/sqlite.c). `query` opens an existing database read-only and returns a JSON array of records. `exec` can create the database and accepts a statement without returned rows. Both accept one statement. Bind up to four text values per call using placeholders.

```vela
import sqlite

fn main() {
    rows = sqlite.query(arg(1), "select name from sqlite_master where type = ?", "table")?
    print(rows)
}
```

Use unique column aliases and JSON-compatible values. Blobs and nonfinite numbers are rejected. Consecutive calls do not share a transaction or an in-memory database.

## Multiple statements on one connection

```vela
import sqlite

fn main() {
    sql = "create table islands(name text); insert into islands values (?); select name from islands"
    print(sqlite.batch(":memory:", sql, "Pico")?)
}
```

`sqlite.batch(path, sql, ...)` opens one writable connection. SQLite parses each statement in order and consumes its bindings from the remaining arguments. Numbered placeholders start again at `?1` for each statement. Use trusted SQL and pass external values through placeholders. Only the final statement may return rows and it must then be read-only. A batch without a query returns an empty success string.

SQLite's usual autocommit rules apply. If a later statement fails, earlier committed changes persist. For atomic writes, include `BEGIN` and `COMMIT` in the script. A transaction left open at exit is rolled back and reported as an error. See [the expense app](../../apps/vela-expenses/README.md). Run `python3 packages/vela-sqlite/tests/sqlite_api.py` from the workspace root.

## Query encoding in 0.5

The [row encoder](src/rows.h) escapes each column name once after the first row arrives. Common schemas keep the keys on the stack. The [output buffer](src/output.h) grows as needed and becomes the returned Vela string. It includes the trailing NUL in SQLite's length limit. Integers and text go directly into this buffer when space permits. ASCII names and fields without control bytes, quotes or backslashes can be copied directly after one scan. The general encoder handles Unicode and escaped fields in bounded chunks when needed. The query validates every text field and discards the entire response if any row contains malformed UTF-8, NUL, a blob or a nonfinite number.

Each synchronous call creates its own connection and closes it before returning. It uses `SQLITE_OPEN_NOMUTEX` because its handles and statements are private to the calling thread. SQLite still coordinates access to the database file across connections and worker processes.
