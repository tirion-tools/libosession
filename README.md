# libosession

SQLite container format (`.osession`, format version 6) for SQL Server query plans, statements, runtime samples, Extended Events traces, wait statistics, and captured result sets. Built by [Tirion](https://tirion.tools) for [Calliper](https://github.com/tirion-tools/calliper).

## Highlights

- **Single SQLite database:** inspect directly with `sqlite3` and query statements/runtime in `O(log n)` time.
- **Deduplicated plan shapes & exact snapshots:** deduplicates normalized plan shapes in `plans` while storing every raw `<ShowPlanXML>` snapshot deflated in `plan_snapshots`.
- **Live-capture friendly:** supports WAL mode streaming, incremental reads via `ReadCursor`, and clean `checkpoint()` publishing for standalone read-only opens without sidecar files.
- **Forward-compatible migrations:** reads older formats (v1–v5) without modifying files on disk, and upgrades explicitly via `File::open_migrated`.

## Usage

```cmake
add_subdirectory(extern/libosession)
target_link_libraries(myapp PRIVATE osession::osession)
```

```cpp
#include <osession/osession.hpp>

auto f = osession::File::create("session.osession");
f.begin_transaction();
int64_t plan_id = f.add_plan(original_xml);
f.add_plan_snapshot(osession::PlanSnapshot{.item = 1, .plan_id = plan_id}, original_xml);
f.commit();

const auto ro = osession::File::open_read("session.osession");
for (const auto& item : ro.items()) {
    for (const auto& stmt : ro.statements(item.file_number)) { /* ... */ }
}
```

## Build

Requires `libsqlite3-dev` on Linux (`sqlite3.dll` bundled on Windows); miniz is vendored.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Reference

See [`docs/reference.md`](docs/reference.md) for the complete table schema, binary `OEV1`–`OEV4` trace blob layout, migration rules, and incremental live-capture API.

## License

MIT ([`LICENSE`](LICENSE)). Links SQLite (public domain) and vendors miniz (MIT).
