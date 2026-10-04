// SPDX-License-Identifier: MIT
// libosession - compact, queryable container for SQL Server plan / runtime
// capture data. A .osession file is a SQLite database with a fixed schema
// optimised for the openplan / Plan Explorer use case: plan-XML dedup,
// indexed runtime samples, queryable wait stats.
//
// Designed as a replacement for .pesession's NRBF blobs - same data, ~10x
// smaller and random-accessible per item/statement.
#pragma once

#include "osession/net_datetime.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace osession {

// Opens an existing database read-only without leaving files beside it.
// With no -wal, -shm or -journal present no other connection is active, so
// the file is opened immutable and SQLite creates nothing. Otherwise a normal
// read-only open stays coherent with the active writer (e.g. a running live
// capture). If the immutable form cannot be opened, the normal open is used.
// `path` is UTF-8. Returns the sqlite3_open_v2 result; *db is set as by it.
int open_sqlite_read_only(const std::string& path, sqlite3** db);

// Bumped whenever the on-disk schema changes in a way readers need to
// notice. Writers stamp this into meta('format_version') at create.
// There is no minor version: every File open and update_meta() refuses a
// file whose format_version is newer than this or not a version number.
// A file without the row is read as format 1.
//
// v6 adds extended statement diagnostics and per-node profile labels to runtime.
// Missing v6 columns in older read-only files remain explicitly unavailable.
// OEV4 capture-clock streams are unchanged; v1/v2/v3 events remain readable.
inline constexpr int kFormatVersion = 6;

// True for the decimal format versions this build reads: "1" .. kFormatVersion.
bool is_supported_format_version(std::string_view format_version);

class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Every table and column a current writer creates, in creation order.
// `optional` marks a table or column that files of an older supported
// format may lack; File reads treat it as unavailable. Consumers copying
// files at the SQLite level validate against this instead of their own list.
struct SchemaColumn {
    std::string name;
    bool optional = false;
};
struct SchemaTable {
    std::string name;
    bool optional = false;
    std::vector<SchemaColumn> columns;
};
const std::vector<SchemaTable>& schema_catalogue();

// Changes one meta row of an existing, closed session in place: no schema
// migration and no format_version stamp, so an older file keeps its exact
// meaning. `value == nullopt` deletes the row. Throws Error if the file
// cannot be opened for writing or has an unsupported format_version.
void update_meta(const std::string& path, const std::string& key,
                 const std::optional<std::string>& value);

// Replaces the index_analyzer_gz of item `item` (its file_number) in an
// existing, closed session, in place like update_meta: no migration, no
// journal mode change, so a published file stays standalone. Waits up to 5 s
// for readers of the file. Throws Error when the file cannot be written, has
// an unsupported format_version or has no such item.
void update_index_analysis(const std::string& path, int item, std::string_view index_analyzer_gz);

// Mirrors .pesession's PeSessionMeta. batch_text is the SQL the user
// submitted that produced this item's plans (the original script,
// preserved for display). index_analyzer_gz is the gzipped JSON
// payload from QueryAnalyzerInput.IndexAnalyzerResultsGz, stored
// verbatim so the consumer decompresses + parses on demand.
struct ItemMeta {
    int file_number = 0;
    std::string instance;
    std::string database;
    std::string login;
    std::string created_utc;
    std::string total_time;
    std::optional<std::string> comments;
    int64_t actual_rows = 0;
    char plan_type = '?';
    std::string batch_text;
    std::string index_analyzer_gz;
    // Connection-level identity. Captured at the time the version
    // ran, so reopening recovers the original auth method + server
    // build without a live handle.
    std::string auth_type;        // "Integrated" / "SQL Auth" / ...
    std::string server_version;   // @@VERSION or pesession's _Version
};

struct Statement {
    int item = 0;
    int statement_id = 0;
    std::string text;
    int64_t plan_id = 0;            // FK into the plans table
    std::string sql_handle_hex;
    std::string plan_handle_hex;
    std::string query_hash;
    std::string plan_hash;
    // Call-chain provenance. Sourced from StmtSimple/ParentObjectId
    // for script captures, sp_statement_completed columns for live
    // captures. Zero / empty when not captured.
    int64_t parent_object_id = 0;
    int     nest_level = 0;
    std::string object_name;
    int     line_number = 0;
    int64_t source_offset = 0;
    int64_t trace_id = -1;
    int handle_sequence_id = -1;
    int snapshot_idx = -1;
    int plan_statement_index = -1;
    int parent_statement_id = -1; // statement_id within this item, not object_id
};

struct RuntimeSample {
    int item = 0;
    int statement_id = 0;
    int node_id = -1;
    int64_t ts_us = 0;              // optional capture timestamp
    int64_t cpu_us = 0;
    int64_t elapsed_us = 0;
    int64_t reads = 0;
    int64_t writes = 0;
    int64_t row_count = 0;
    bool has_details = false;
    int64_t logical_reads = 0;
    int64_t physical_reads = 0;
    int64_t read_aheads = 0;
    int64_t end_of_scan_count = 0;
    int64_t rebind_count = 0;
    int64_t udf_cpu_us = 0;
    int64_t udf_elapsed_us = 0;
    uint64_t start_dt_raw = 0;
    uint64_t end_dt_raw = 0;
    uint64_t captured_start_dt_raw = 0;
    uint64_t captured_end_dt_raw = 0;
    std::string physical_op; // Latest per-node LQS sample; node_id >= 0.
};

struct WaitAggregate {
    int item = 0;
    int statement_id = 0;
    std::string wait_type;
    int64_t duration_ms = 0;
    int64_t signal_ms = 0;
};

// One captured <ShowPlanXML> instance. The plans table deduplicates by
// the shape of the XML; plan_snapshots preserves every original snapshot
// so the source .pesession can be reconstructed without loss.
struct PlanSnapshot {
    int64_t snapshot_id = 0;        // set by add_plan_snapshot on insert
    int item = 0;
    int snapshot_idx = 0;           // position within this item's blocks
    int64_t plan_id = 0;            // FK into plans (deduped shape)
    int64_t captured_us = 0;        // optional source timestamp
};

// One TraceRowEx event from a .queryanalysis NRBF stream - kept
// verbatim so per-execution analysis is possible; consumers can
// aggregate to per-statement at read time.
//
// trace_pos preserves source ordering, never statement attribution.
struct TraceEvent {
    int item = 0;
    int statement_id = -1;
    int32_t trace_pos = 0;
    int64_t ts_us = 0;
    int64_t cpu_us = 0;
    int64_t elapsed_us = 0;
    int64_t udf_cpu_us = 0;
    int64_t udf_elapsed_us = 0;
    int64_t reads = 0;
    int64_t writes = 0;
    int64_t row_count = 0;
    // Canonical StartTimeUtc / EndTimeUtc from TraceRowEx as .NET
    // DateTime raw bits (see net_datetime.hpp). 0 = unavailable. Used
    // for correlation and ordering.
    uint64_t start_dt_raw = 0;
    uint64_t end_dt_raw   = 0;
    // Original TraceRow StartTime / EndTime, retained bit-for-bit for
    // display without timezone reinterpretation. 0 = unavailable.
    uint64_t captured_start_dt_raw = 0;
    uint64_t captured_end_dt_raw = 0;
    // Provenance fields from sp_statement_completed (live XE capture)
    // or TraceRowEx (pesession). object_id resolves to "schema.name"
    // via the `objects` side-table.
    int64_t object_id        = 0;
    int32_t nest_level       = 0;
    int32_t line_number      = 0;
    int64_t offset_bytes     = 0;
    int64_t offset_end_bytes = 0;
    // Per-event identity, added in libosession v2 (Calliper 1.3).
    // Empty on v1 files (the reader leaves them default). node_name is an
    // AlwaysOn replica name that only pre-1.3.1 development builds' AlwaysOn
    // capture populated; no released writer sets it. It remains because it
    // is part of the OEV2+ on-disk layout and is round-tripped as stored.
    std::string username;
    std::string client_hostname;
    std::string client_app_name;
    std::string node_name;
    int64_t session_id = 0;
    int64_t trace_id = -1;
    int handle_sequence_id = -1;
    int request_id = -1;
    int trace_server_id = -1;
};

// trace_streams.events_blob codec, on the uncompressed bytes (the column
// stores them miniz-deflated). The layouts are documented in README.md.
// encode writes the current layout (OEV4). decode reads every layout
// (v1 records, OEV2, OEV3, OEV4) and throws Error on an unknown OEV
// version, a truncated record, trailing data or an event_count that does
// not match the blob; it never returns a partial result. Decoded events
// have the default item / statement_id.
std::string encode_trace_blob(const std::vector<TraceEvent>& events);
std::vector<TraceEvent> decode_trace_blob(std::string_view raw,
                                          int64_t event_count);

// Where a read of one item's growing tables stopped: the largest SQLite
// rowid read from each. Writers only append, except that a statement
// written again for its statement_id replaces the earlier row with one
// under a new, larger rowid. A default cursor reads everything.
struct ReadCursor {
    int64_t statements = 0;
    int64_t runtime = 0;
    int64_t plan_snapshots = 0;
    int64_t trace_streams = 0;
    int64_t waits = 0;
};

// One item's rows written after a ReadCursor, read in one consistent
// snapshot of the file. Each list is in its full reader's order, except
// waits, which are in written order.
struct AppendedRows {
    std::vector<Statement> statements;        // by statement_id; replace earlier rows
    std::vector<RuntimeSample> runtime;       // by ts_us, node_id
    std::vector<PlanSnapshot> plan_snapshots; // by snapshot_idx
    std::vector<TraceEvent> trace_events;     // by statement_id, then written order
    std::vector<WaitAggregate> waits;
    ReadCursor cursor;                        // pass to the next read
};

// One open .osession. A File and its prepared statements belong to one
// SQLite connection, so it is thread-confined: use it from one thread at
// a time (callers sharing one across threads serialize every call and
// every begin_transaction() ... commit() span themselves).
class File {
public:
    // A new session at `path` with the current schema, stamped
    // format_version = kFormatVersion. Throws if `path` already holds a
    // database with any table (an empty or absent file is fine).
    static File create(const std::string& path);
    // An existing session, read-only and unchanged. See
    // open_sqlite_read_only for the sidecar behaviour. Optional parts
    // missing from older formats read as unavailable.
    static File open_read(const std::string& path);
    // An existing session opened for more writes. Older formats are first
    // migrated additively (missing optional tables and columns are added)
    // and re-stamped format_version = kFormatVersion.
    static File open_migrated(const std::string& path);

    ~File();
    File(File&&) noexcept;
    File& operator=(File&&) noexcept;
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    // ── Writers ────────────────────────────────────────────────────────────
    // Register (or dedup) the shape of a raw <ShowPlanXML> and return its
    // row id. The shape strips per-execution elements (RunTimeInformation,
    // QueryTimeStats, WaitStats, MemoryGrantInfo) and blanks per-call
    // attributes (StatementId, StatementCompId, RetrievedFromCache,
    // ParameterRuntimeValue, CompileTime, CompileCPU); rows are keyed by
    // the FNV-1a hash of that text, so the hash is stable across releases.
    // The XML itself is NOT stored here - only the hash + shape byte
    // length. Use add_plan_snapshot for byte-exact storage.
    int64_t add_plan(std::string_view plan_xml);

    // Record a captured XML snapshot with byte-exact original text, so
    // the source .pesession can be reconstructed without loss. `plan_id`
    // is the row from add_plan() that holds the deduped shape.
    int64_t add_plan_snapshot(PlanSnapshot snap,
                              std::string_view original_xml);

    void add_item(const ItemMeta& meta);
    void add_statement(const Statement& stmt);
    void add_runtime(const RuntimeSample& sample);

    // Write all trace events for one (item, statement) pair as a single
    // deflated blob in trace_streams. Callers buffer events per
    // (item, statement) bucket and flush here. statement_id == -1 is
    // reserved for events whose PlanHandle could not be resolved at
    // conversion time.
    void add_trace_events(int item_id, int statement_id,
                          const std::vector<TraceEvent>& events);

    void add_wait(const WaitAggregate& wait);

    // Resolves a sys.objects.object_id to "schema.name". Idempotent -
    // safe to call repeatedly with the same id (first writer wins).
    // Like every writer, throws Error when SQLite rejects the write.
    void add_object_name(int64_t object_id, const std::string& name);

    // Stores the sys.sql_modules.definition body for a procedure /
    // trigger / function. Used by the Statements grid to surface
    // source-faithful inner-EXEC text (Plan Explorer parity, v1.3).
    // Idempotent: subsequent calls with the same object_id are
    // ignored so capture-time fetches don't fight each other.
    void add_procedure_definition(int64_t object_id,
                                   std::string_view definition);

    // One captured result set, written per (item, statement, set_idx).
    // `rows` is row-major flat: rows[r*column_count + c]. NULL cells
    // are currently stored as empty strings - the on-disk format
    // reserves a sentinel (length == -1) for future NULL preservation.
    struct ResultSetData {
        int item = 0;
        int statement_id = 0;
        int set_idx = 0;
        int column_count = 0;
        int row_count    = 0;
        std::vector<std::string> column_names;
        std::vector<std::string> rows;
    };
    void add_result_set(const ResultSetData& rs);

    // Wrap a batch of add_* calls in a single transaction for speed.
    void begin_transaction();
    void commit();
    void rollback();
    // Flush committed WAL pages and leave rollback-journal mode for standalone
    // publication after close. Future writes remain allowed.
    // Throws on an active transaction, busy reader or I/O failure.
    void checkpoint();

    // ── Readers ────────────────────────────────────────────────────────────
    std::vector<ItemMeta> items() const;
    std::vector<Statement> statements(int item) const;
    // Snapshots captured for an item, ordered by snapshot_idx.
    std::vector<PlanSnapshot> plan_snapshots(int item) const;
    // Byte-exact original XML for a snapshot, or empty if unknown.
    std::string plan_snapshot_xml(int64_t snapshot_id) const;
    // Pass statement_id < 0 for "all statements in the item".
    std::vector<RuntimeSample> runtime(int item, int statement_id = -1) const;
    // Expands the deflated trace_streams blobs into TraceEvent records.
    // Pass statement_id < 0 for "all statements". The returned vector
    // is ordered by (statement_id, trace_pos). Throws Error on a blob
    // decode_trace_blob rejects rather than returning partial events.
    std::vector<TraceEvent> trace_events(int item, int statement_id = -1) const;
    std::vector<WaitAggregate> waits(int item, int statement_id = -1) const;
    // Rows of `item` written after `after` (see ReadCursor), for following a
    // file another connection is still writing without re-reading it.
    // Throws Error like the full readers.
    AppendedRows read_appended(int item, const ReadCursor& after) const;

    // (object_id -> "schema.name") map written by add_object_name.
    std::vector<std::pair<int64_t, std::string>> object_names() const;

    // (object_id -> sys.sql_modules.definition) map. The Statements
    // grid uses these to swap placeholder inner-EXEC labels for the
    // actual source line at the captured line_number.
    // Empty for older captures without the optional definition table;
    // reading does not create the table or migrate the capture.
    std::vector<std::pair<int64_t, std::string>> procedure_definitions() const;

    // All captured rowsets for an item, optionally filtered to one
    // statement. Returns them sorted by (statement_id, set_idx) so
    // the order on disk = order at capture time.
    std::vector<ResultSetData> result_sets(int item,
                                            int statement_id = -1) const;

    // Misc
    std::string meta(const std::string& key) const;
    void set_meta(const std::string& key, const std::string& value);

private:
    struct Impl;
    enum class Open { Create, Read, Migrate };
    File(const std::string& path, Open open);
    std::unique_ptr<Impl> impl_;
};

}  // namespace osession
