# SQLite

## Workspace checkout

This repository is pinned at `packages/vela-sqlite` in the [Vela workspace](https://github.com/xcrap/vela). Build and test from the workspace root so the compiler and shared fixtures match.

```sh
git clone --recurse-submodules https://github.com/xcrap/vela.git
cd vela
git -C packages/vela-sqlite switch -c my-change
```

For an existing workspace, run `git submodule update --init --recursive` before starting work. Commit changes inside this repository first, then update the workspace pin when the integration tests pass.

Use `import sqlite` for prepared statements. The self-hosted Linux x86-64 compiler uses the [assembly adapter](src/linux-x86_64.s). The legacy compiler uses the [C adapter](src/sqlite.c). `query` opens an existing database read-only and returns a JSON array of records. `exec` can create the database and accepts a statement without returned rows. Both accept one statement. Bind up to four text values per call using placeholders.

```vela
import sqlite

fn main() {
    rows = sqlite.query(arg(1), "select name from sqlite_master where type = ?", "table")?
    print(rows)
}
```

Use unique column aliases and JSON-compatible values. Blobs and nonfinite numbers are rejected. Consecutive calls do not share a transaction or an in-memory database.

## One-pass reads

Use `sqlite.scan` for aggregate queries or sequential reads that touch many pages once. It accepts the same parameters as `sqlite.query`, opens an existing database read-only, and returns a checked JSON array. The entire result still occupies memory. A scan does not stream rows.

```vela
import sqlite

fn main() {
    sql = "select count(*) as entries, sum(cents) as total from ledger where cents >= ?"
    print(sqlite.scan(arg(1), sql, "100")?)
}
```

For ordinary paths the adapter requests a private page cache and sets `PRAGMA main.cache_size=-64` on that connection only. This asks SQLite for approximately 64 KiB of data pages. SQLite remains responsible for page reads, locking and consistency. When SQLite reads pages in file order, the [adapter](src/ahead.h) fetches the next 16 to 64 KiB in one system call and serves the following pages from that block. It drops the block whenever SQLite changes a lock, so every page belongs to the same read transaction. The file is never memory-mapped. Both settings are skipped for `file:` URI names because they can request a shared cache. Use `query` for joins, index probes or other reads likely to benefit from cached pages. Its cache settings are unchanged.

## Multiple statements on one connection

```vela
import sqlite

fn main() {
    sql = "create table islands(name text); insert into islands values (?); select name from islands"
    print(sqlite.batch(":memory:", sql, "Pico")?)
}
```

`sqlite.batch(path, sql, ...)` opens one writable connection. SQLite parses each statement in order and consumes its bindings from the remaining arguments. Numbered placeholders start again at `?1` for each statement. Use trusted SQL and pass external values through placeholders. Only the final statement may return rows and it must then be read-only. A batch without a query returns an empty success string.

SQLite's usual autocommit rules apply. If a later statement fails, earlier committed changes persist. For atomic writes, include `BEGIN` and `COMMIT` in the script. A transaction left open at exit is rolled back and reported as an error. See [the expense app](https://github.com/xcrap/vela-expenses/blob/main/README.md). Run `python3 packages/vela-sqlite/tests/sqlite_api.py` from the workspace root.

## Standalone Linux x86-64

The standalone build uses Python, GNU `as`, GNU `ld` and the installed SQLite runtime (`libsqlite3.so.0`, version 3.24 or newer). It needs no SQLite headers, C compiler or Rust toolchain. The resulting program links to SQLite and glibc. A program that does not use SQLite has no SQLite dependency.

The adapter opens a private handle per call, binds text with its byte length and asks SQLite to parse each statement. It validates NUL-free UTF-8 before JSON escaping, rejects blobs and nonfinite numbers and discards the complete result on any error. The SQLite string builder enforces the connection’s length limit, including room for the terminating NUL. The finished bytes are copied into an owned Vela result. File scans use a private cache and bounded read-ahead, invalidated on every lock transition. URI connections retain SQLite’s own cache policy.

The package test suite compares the two adapters against the same SQLite VFS scenarios. Compiling the independent test fixtures requires development headers and a C compiler.

## Query encoding in the legacy adapter

The [row encoder](src/rows.h) escapes each column name directly into the first JSON row. Later rows reuse those bytes by offset, even when the output buffer moves. Up to eight columns keep their offsets and lengths on the stack. The [output buffer](src/output.h) grows as needed and becomes the returned Vela string. It includes the trailing NUL in SQLite's length limit. Integers and text go directly into this buffer when space permits. ASCII names and fields without control bytes, quotes or backslashes can be copied directly after one scan. The general encoder handles Unicode and escaped fields in bounded chunks when needed. The query validates every text field and discards the entire response if any row contains malformed UTF-8, NUL, a blob or a nonfinite number.

Each synchronous call creates its own connection and closes it before returning. It uses `SQLITE_OPEN_NOMUTEX` because its handles and statements are private to the calling thread. SQLite still coordinates access to the database file across connections and worker processes.

The connection also turns off [statement statistics](https://www.sqlite.org/c3ref/c_dbconfig_defensive.html#sqlitedbconfigstmtscanstatus) in SQLite builds that collect them, such as the one in macOS. They count each executed instruction for profiling tools and do not affect results.

For fields of eight to fifteen bytes, the [row encoder](src/rows.h) checks the first and last eight bytes together. Overlapping the reads covers every byte without reading past a field boundary. Quotes, escapes, control characters and non-ASCII text still go through validation and JSON escaping.

The [output buffer](src/output.h) copies short keys, numbers and plain text of 4 to 32 bytes using two fixed-width copies. The copies may overlap but stay inside the field and the reserved output space. Other sizes use ordinary `memcpy`.

## Native Web workers

At startup the standalone [notebook worker](https://github.com/xcrap/vela-web/blob/main/native/README.md) offers the system SQLite library 16 reusable page slots (72 KiB). The [worker allocator](src/worker_pool.h) also provides 256 slots of 128 bytes, 8 slots of 256 bytes, 6 slots of 4 KiB and one slot of 8 KiB for allocations the size of the connection lookaside hint. Total reserved storage is 138 KiB per process, or 4.31 MiB across 32 workers, plus bookkeeping.

Blocks of 4 KiB cover requests between 1 KiB and 4 KiB. Other sizes outside the pools and requests that exceed the available slots use the original allocator. SQLite charges the full slot size for pooled allocations when accounting is enabled. Setup preserves SQLite’s memory limits and threading mode and leaves an already initialized library alone.

The pools retain storage only. Every request still opens the database, prepares and executes its statements, and releases all handles. The application cannot reuse a previous response or an old view of the database. Ordinary CLI programs and the concurrent transport keep their default allocator.

### Read-only paths on macOS

The standalone worker links a [Darwin adapter](src/worker_paths.h) for ordinary read-only queries with absolute filenames. It remembers one filename and its SQLite resolution per thread. Before using that resolution again, it asks the kernel for the current full path and file attributes. Only a regular file with one link and a matching full path qualifies. A changed parent symlink, missing file, final symlink, ambiguous link or lookup error sends the request through SQLite’s normal path resolver.

The worker registers a private file system interface. The default stays unchanged. System SQLite opens and locks the database, reads the current contents and closes the handle for every request. Writes, scans, relative filenames, URI connections, other applications and Linux use their existing paths. The [worker tests](tests/worker_paths.c) compare the private and default interfaces across replacements, retargeted links and a writer with uncommitted changes.

## License

Vela SQLite is available under the [MIT License](LICENSE).
