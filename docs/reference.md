# libosession

Compact, queryable container for SQL Server plan / runtime capture data. A `.osession` file is a single SQLite database with a fixed schema designed for the openplan / Plan Explorer use case.

Replaces `.pesession`'s NRBF blobs with:

- **Plan-XML dedup** by hash. Long captures that snapshot the same plan repeatedly collapse to one row in `plans`.
- **Byte-exact plan snapshots.** Every captured `<ShowPlanXML>` block is preserved in `plan_snapshots.original_xml` (deflated), independently of plan-shape deduplication.
- **Indexed rows** for items / statements / runtime samples / waits via SQLite. Random access on `(item, statement)` is O(log n) instead of "stream-parse the whole NRBF blob".
- **deflate-compressed payloads** (plan XML, trace-event blobs, result rowsets) via vendored miniz.
- **WAL mode** so live capture can stream rows in without rewriting the file.
- **Inspectable**: `sqlite3 myfile.osession 'select count(*) from runtime'`.
- **Foreign-key cascades.** Deleting an item via `items.item_id` removes its rowsets, plan_snapshots, statements, runtime samples, trace_streams and waits.

## Schema

| table               | role                                                                                       |
|---------------------|--------------------------------------------------------------------------------------------|
| `meta`              | key/value: `app` marker, `format_version`, source path, capture time stamps                |
| `plans`             | deduped plan-shape index keyed by FNV-1a 64-bit hash of the normalized shape (see below)    |
| `plan_snapshots`    | byte-exact original `<ShowPlanXML>` per item (deflated). FK → `plans.plan_id`              |
| `items`             | one row per session item / per Get-Actual-Plan "version". Identity + auth + server version |
| `statements`        | `(item, statement_id)`: text, plan FK, hashes, **call-chain provenance**                   |
| `statement_results` | captured rowsets per `(item, statement, set_idx)`. FK → `items` with CASCADE               |
| `runtime`           | per-`(item, statement, node, ts)` cpu / elapsed / IO / rows                                |
| `trace_streams`     | deflated TraceRowEx blobs keyed by `(item, statement)`. Statement -1 = unresolved          |
| `objects`           | `object_id → "schema.name"` lookup table for trace-event labelling                         |
| `waits`             | per-`(item, statement)` wait_type + duration + signal                                      |

Indexes on `(item_id, statement_id)` for runtime / waits / trace_streams / statement_results, `plan_hash` on statements for cross-item plan history, `(item_id, snapshot_idx)` on plan_snapshots.

### Connection identity on `items`
Mirrors pesession's `Intercerve.SqlServer.ConnectionParameters`: `instance`, `database`, `login`, plus `auth_type` ("Integrated" / "SQL Auth") and `server_version` (the `@@VERSION` string). Captured at the time the version ran so reopening the file recovers what the consumer was connected to without a live handle.

### Call-chain provenance on `statements`
`parent_object_id` (sys.objects.object_id of the emitting module), `nest_level`, `object_name`, `line_number`, `source_offset`. Enables "at: schema.proc, Line: N, Nest Level: M, Start Offset: X" call-chain display the same way SQL Sentry shows it.

Format 3 also stores `trace_id`, `handle_sequence_id`, `snapshot_idx`,
`plan_statement_index` and `parent_statement_id`, all defaulting to `-1`.
The parent is another statement's ID in the same item, not a SQL object ID.
The snapshot/index pair identifies the exact parsed XML statement; `plan_id`
alone is a deduplicated shape and cannot identify a captured invocation.
Writers may leave these additive fields unknown; existing capture producers
continue to work without inventing identity or positional correspondence.

Format 6 extends runtime rows with `has_details`, logical/physical reads,
read-aheads, scan/rebind counts, UDF CPU/elapsed microseconds, independent UTC
and captured-clock DateTime bits, and the physical operator label. Older rows
default to `has_details=false`; consumers must not treat unavailable detail
as a newly captured zero. Node samples (`node_id >= 0`) remain separate from
statement aggregates (`node_id == -1`).

### Plan-shape dedup (`plans`)
`File::add_plan()` takes the raw `<ShowPlanXML>` and owns the shape rule:
it strips `RunTimeInformation`, `QueryTimeStats`, `WaitStats` and
`MemoryGrantInfo` elements and blanks the `StatementId`, `StatementCompId`,
`RetrievedFromCache`, `ParameterRuntimeValue`, `CompileTime` and `CompileCPU`
attribute values, then dedups on the FNV-1a hash of that text. The rule and
hash are byte-identical to every earlier writer's, so new captures dedup
against old files; `osession_round_trip` checks this against a verbatim copy
of the old normalizer.

### TraceEvent record layout (`trace_streams.events_blob`)
All records are little-endian and the complete blob is miniz-deflated.
`encode_trace_blob()` / `decode_trace_blob()` are the codec for the
uncompressed bytes; SQLite-level consumers (the Calliper anonymizer) use them
instead of their own byte offsets. Legacy v1 blobs contain fixed 116-byte
records with no header:

```
int32  trace_pos
int64  ts_us cpu_us elapsed_us
int64  udf_cpu_us udf_elapsed_us
int64  reads writes row_count
uint64 start_dt_raw end_dt_raw      (.NET DateTime raw bits, top 2 = Kind)
int64  object_id                    (sp_statement_completed.object_id)
int32  nest_level line_number
int64  offset_bytes offset_end_bytes
```

V2 blobs start with `OEV2`. Each record contains the v1 fields, then `int64
session_id` and four UTF-8 strings (`username`, `client_hostname`,
`client_app_name`, `node_name`), each prefixed by a little-endian `uint32`
byte length. V3 blobs use `OEV3` and append `int64 trace_id`, followed by
`int32 handle_sequence_id`, `int32 request_id`, `int32 trace_server_id`
to each complete v2 record. The added fields default to `-1` on v1/v2 reads.
V4 writers use `OEV4` and append `uint64 captured_start_dt_raw` and
`uint64 captured_end_dt_raw` to each complete v3 record. These retain the
original TraceRow `StartTime` / `EndTime` DateTime bits independently from
canonical `start_dt_raw` / `end_dt_raw` (`StartTimeUtc` / `EndTimeUtc`).
The captured clock is for display only: no timezone conversion or inferred
offset is applied. Zero means unavailable, including on v1/v2/v3 reads;
consumers should label a UTC display fallback rather than guess local time.
`trace_pos` preserves source ordering only; it is not a statement join key.

### Migration

`kFormatVersion` is 6. `File::open_read` does not alter old schemas: missing
statement identity/mapping columns are projected as `-1`, and missing runtime
detail columns as zero/empty with `has_details=false`. All older event layouts
remain readable. `File::open_migrated` adds missing columns and tables and
stamps format version 6; `File::create` makes a new file and refuses a path
that already holds a database. Every open and `update_meta()` refuse a file
whose `format_version` is newer than `kFormatVersion` or not a version number
(`is_supported_format_version()`); a file without the row is format 1.
Absent comments in older conversions remain `std::nullopt`; an empty string
means the capture had no comment. Existing trace blobs are not rewritten and
can coexist with OEV4 blobs. Versions 5 and 6 retain the OEV4 layout;
pre-OEV4 readers cannot decode it. OEV2+ writers append one zero byte when a
blob would otherwise be a multiple of the 116-byte v1 record size: pre-version
readers then return no events instead of misreading v1 records. Decoding is
strict: an unknown `OEV` version, a truncated record, bytes after the last
record (other than that pad) or an `event_count` that does not match the blob
raise `osession::Error`; no partial event list is returned.

Older captures may also lack the optional `procedure_definitions` table.
`procedure_definitions()` returns an empty collection in that case without
changing the file. A present table is read normally; malformed tables still
raise an error. `open_migrated` creates the table through the normal schema
setup. `schema_catalogue()` lists every table and column a current writer
creates, marking the parts older formats may lack as `optional`.

`update_meta(path, key, value)` changes one `meta` row of a closed file in
place (or deletes it for `std::nullopt`) without migrating or re-stamping, so
an older file keeps its format version and meaning.

.NET DateTime raw bits (`*_dt_raw`) have helpers in
`<osession/net_datetime.hpp>`: `kTicksMask`, `kKindUtc`, `kUnixEpochTicks`,
`kMaxTicks`, `ticks()`, `utc_raw()`, `utc_raw_from_unix_us()`.

A `File` is thread-confined: it owns one SQLite connection and its prepared
statements, and a transaction spans everything on that connection. Use it
from one thread at a time; a caller sharing one across threads must serialize
every call and every `begin_transaction()` … `commit()` span itself.

`osession_round_trip` covers identity, exact statement correspondence, independent
UTC/captured-clock round trips, legacy v1/v2/v3 event decoding, old-schema
read-only defaults, migration with mixed old/new trace blobs, plan-hash
compatibility, format-version refusal, strict trace decoding and `update_meta`.

Transactions report SQLite errors; `rollback()` is available after failure.
`checkpoint()` rejects active transactions, checks WAL truncation and switches
to rollback-journal mode so a closed, published database remains standalone on
read-only reopen. Busy readers and I/O failures are errors, not successful
finalization. Close the file before copying or atomically publishing it.

`File::open_read` (and `open_sqlite_read_only()` for raw SQLite readers) leaves no
files beside the database. When no `-wal`, `-shm` or `-journal` exists, no other
connection is active and the file is opened with SQLite's `immutable` URI flag,
so even WAL-mode files from older writers create no sidecars. When sidecars
exist (an active writer such as a running live capture, or another reader), a
normal read-only open stays coherent with the writer's WAL. If the immutable
form cannot be opened, the normal open is used. Readers never change the
journal mode. Sidecars already left by earlier versions are not deleted: their
owner cannot be proven absent.

### Result-set blobs (`statement_results.rows_blob`)
Length-prefixed UTF-8 cells, row-major, miniz-deflated. `int32 -1` is reserved for NULL; writers don't emit it yet (NULL stored as empty string today). A zero-row set stores a complete empty deflate stream, which reads back as no rows; corrupt streams still raise `osession::Error`.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

System dependency: `libsqlite3-dev` on Linux (`sudo apt install libsqlite3-dev`). On Windows the installer bundles `sqlite3.dll`.

## Use from CMake

```cmake
add_subdirectory(extern/libosession)
target_link_libraries(myapp PRIVATE osession::osession)
```

```cpp
#include <osession/osession.hpp>

auto f = osession::File::create("session.osession");
f.begin_transaction();

// Plan shape (deduped from the raw XML) + original XML.
int64_t plan_id = f.add_plan(original_xml);
osession::PlanSnapshot snap{};
snap.item = 1;
snap.plan_id = plan_id;
f.add_plan_snapshot(snap, original_xml);

// Per-version identity (everything pesession's ConnectionParameters
// carried, plus the user's submitted batch text).
osession::ItemMeta meta{};
meta.file_number    = 1;
meta.instance       = "PRODSQL";
meta.database       = "AdventureWorks";
meta.login          = "domain\\alice";
meta.auth_type      = "Integrated";
meta.server_version = "15.0.4188.2";
meta.batch_text     = "EXEC dbo.SomeProc @x = 1;";
f.add_item(meta);

osession::Statement st{};
st.item             = 1;
st.statement_id     = 0;
st.plan_id          = plan_id;
st.text             = "SELECT * FROM Sales.Orders ...";
st.parent_object_id = 1234567;
st.nest_level       = 2;
st.object_name      = "dbo.SomeProc";
f.add_statement(st);
f.add_object_name(1234567, "dbo.SomeProc");

f.commit();
```

A closed, published file can be changed in place without a migration or a
journal-mode change, so it stays a standalone file:

```cpp
osession::update_meta(path, "key", std::optional<std::string>("value")); // nullopt deletes
osession::update_index_analysis(path, item, index_analyzer_gz);          // waits up to 5 s for readers
```

## Read API

```cpp
const auto f = osession::File::open_read(path);
for (auto& item : f.items()) {
    for (auto& stmt : f.statements(item.file_number)) { /* ... */ }
    for (auto& rt   : f.runtime  (item.file_number)) { /* ... */ }
    for (auto& ev   : f.trace_events(item.file_number)) { /* ... */ }
    for (auto& rs   : f.result_sets(item.file_number)) { /* ... */ }
    for (auto& w    : f.waits    (item.file_number)) { /* ... */ }
}
```

All readers accept an optional `statement_id` filter so a UI can fetch just the selected statement's data without scanning the whole item.

To follow a file another connection is still writing (a live capture), read only what was added since the previous read:

```cpp
osession::ReadCursor cursor;                       // default: everything
auto rows = f.read_appended(item, cursor);         // one consistent snapshot
cursor = rows.cursor;                              // next read starts here
```

The cursor is the largest SQLite rowid read from each growing table. A statement written again for its `statement_id` comes back as a replacement row.

## Status

Format 6. Files carry `format_version` in `meta` (`osession::kFormatVersion` in C++); see the migration rules above.

## License

MIT. Links SQLite (public domain). Vendors miniz (MIT) under `third_party/miniz/`.
