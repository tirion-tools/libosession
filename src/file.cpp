// SPDX-License-Identifier: MIT
#include "osession/osession.hpp"

#include <miniz.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace osession {

int open_sqlite_read_only(const std::string& path, sqlite3** db) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path native = fs::u8path(path);
    bool quiescent = true;
    for (const char* suffix : {"-wal", "-shm", "-journal"}) {
        fs::path sidecar = native;
        sidecar += suffix;
        // An unreadable directory is not evidence of quiescence.
        if (fs::exists(sidecar, ec) || ec) { quiescent = false; break; }
    }
    if (quiescent) {
        const fs::path absolute = fs::absolute(native, ec);
        if (!ec) {
            // RFC 3986 file URI with an empty authority; SQLite decodes %HH and
            // stops the path at '?' or '#'. UNC paths keep their leading "//".
            const std::string generic = absolute.generic_u8string();
            std::string uri = "file://";
            if (generic.empty() || generic.front() != '/') uri += '/';
            for (char c : generic) {
                if (c == '%') uri += "%25";
                else if (c == '?') uri += "%3F";
                else if (c == '#') uri += "%23";
                else uri += c;
            }
            uri += "?immutable=1";
            const int rc = sqlite3_open_v2(uri.c_str(), db,
                                           SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
            if (rc == SQLITE_OK) return rc;
            if (*db) sqlite3_close(*db);
            *db = nullptr;
        }
    }
    return sqlite3_open_v2(path.c_str(), db, SQLITE_OPEN_READONLY, nullptr);
}

bool is_supported_format_version(std::string_view format_version) {
    if (format_version.empty() || format_version.size() > 9 || format_version[0] == '0')
        return false;
    int version = 0;
    for (char c : format_version) {
        if (c < '0' || c > '9') return false;
        version = version * 10 + (c - '0');
    }
    return version <= kFormatVersion;
}

namespace {

// FNV-1a 64-bit - fast, no extra dep. Plan dedup only needs collision
// resistance against accidental matches in a single capture; a 64-bit
// hash is plenty.
uint64_t fnv1a64(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string to_hex(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx",
                  static_cast<unsigned long long>(v));
    return std::string(buf, 16);
}

std::string deflate_compress(std::string_view in) {
    size_t out_size = 0;
    void* buf = tdefl_compress_mem_to_heap(
        in.data(), in.size(), &out_size, TDEFL_DEFAULT_MAX_PROBES);
    if (!buf) throw Error("compress failed");
    std::string out(static_cast<char*>(buf), out_size);
    mz_free(buf);
    return out;
}

std::string deflate_decompress(std::string_view in) {
    size_t out_size = 0;
    void* buf = tinfl_decompress_mem_to_heap(
        in.data(), in.size(), &out_size, 0);
    if (!buf) {
        // miniz returns NULL for a valid empty stream (e.g. a zero-row result
        // set) as well as for corrupt input. Only a complete stream is empty.
        unsigned char sink = 0;
        if (tinfl_decompress_mem_to_mem(&sink, 0, in.data(), in.size(), 0) == 0) return {};
        throw Error("decompress failed");
    }
    std::string out(static_cast<char*>(buf), out_size);
    mz_free(buf);
    return out;
}

std::string col_text(sqlite3_stmt* s, int c) {
    const unsigned char* t = sqlite3_column_text(s, c);
    return t ? std::string(reinterpret_cast<const char*>(t)) : std::string{};
}

struct Stmt {
    sqlite3_stmt* s = nullptr;
    Stmt() = default;
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) {
            std::string msg = std::string("prepare: ") + sqlite3_errmsg(db);
            throw Error(msg + " for SQL: " + sql);
        }
    }
    ~Stmt() { if (s) sqlite3_finalize(s); }
    Stmt(Stmt&& o) noexcept : s(o.s) { o.s = nullptr; }
    Stmt& operator=(Stmt&& o) noexcept {
        if (s) sqlite3_finalize(s);
        s = o.s;
        o.s = nullptr;
        return *this;
    }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
};

constexpr const char* kSchema = R"sql(
CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT
);
-- plans is a dedup index only. The actual XML lives in
-- plan_snapshots.original_xml; what's stored here is a hash of the
-- normalized shape so writers detect "I've seen this plan before"
-- cheaply. Multiple plan_snapshots rows can reference the same
-- plan_id (same plan shape, captured at different moments).
CREATE TABLE IF NOT EXISTS plans (
    plan_id           INTEGER PRIMARY KEY AUTOINCREMENT,
    plan_hash         TEXT UNIQUE NOT NULL,
    uncompressed_size INTEGER NOT NULL
);
-- Per-version session item - one row per Get-Actual-Plan run, one row
-- per item in a converted pesession. Mirrors pesession's PeSessionMeta
-- + Intercerve.SqlServer.ConnectionParameters so reopening recovers
-- the connection identity (server, db, auth, version) without a live
-- handle.
CREATE TABLE IF NOT EXISTS items (
    item_id           INTEGER PRIMARY KEY,
    instance          TEXT,
    database          TEXT,
    login             TEXT,
    created_utc       TEXT,
    total_time        TEXT,
    actual_rows       INTEGER,
    plan_type         TEXT,
    batch_text        TEXT,
    index_analyzer_gz BLOB,
    auth_type         TEXT,
    server_version    TEXT,
    comments          TEXT
);
CREATE TABLE IF NOT EXISTS statements (
    item_id          INTEGER NOT NULL,
    statement_id     INTEGER NOT NULL,
    text             TEXT,
    plan_id          INTEGER REFERENCES plans(plan_id),
    sql_handle_hex   TEXT,
    plan_handle_hex  TEXT,
    query_hash       TEXT,
    plan_hash        TEXT,
    -- Call-chain provenance: sourced from StmtSimple/ParentObjectId
    -- in script captures, sp_statement_completed columns in live
    -- captures. 0 / empty when not captured.
    parent_object_id INTEGER NOT NULL DEFAULT 0,
    nest_level       INTEGER NOT NULL DEFAULT 0,
    object_name      TEXT,
    line_number      INTEGER NOT NULL DEFAULT 0,
    source_offset    INTEGER NOT NULL DEFAULT 0,
    trace_id         INTEGER NOT NULL DEFAULT -1,
    handle_sequence_id INTEGER NOT NULL DEFAULT -1,
    snapshot_idx     INTEGER NOT NULL DEFAULT -1,
    plan_statement_index INTEGER NOT NULL DEFAULT -1,
    parent_statement_id INTEGER NOT NULL DEFAULT -1,
    PRIMARY KEY (item_id, statement_id)
);
CREATE INDEX IF NOT EXISTS idx_stmt_item ON statements(item_id);
CREATE INDEX IF NOT EXISTS idx_stmt_planhash ON statements(plan_hash);
CREATE TABLE IF NOT EXISTS runtime (
    item_id      INTEGER NOT NULL,
    statement_id INTEGER NOT NULL,
    node_id      INTEGER,
    ts_us        INTEGER,
    cpu_us       INTEGER,
    elapsed_us   INTEGER,
    reads        INTEGER,
    writes       INTEGER,
    row_count    INTEGER,
    has_details INTEGER NOT NULL DEFAULT 0,
    logical_reads INTEGER NOT NULL DEFAULT 0,
    physical_reads INTEGER NOT NULL DEFAULT 0,
    read_aheads INTEGER NOT NULL DEFAULT 0,
    end_of_scan_count INTEGER NOT NULL DEFAULT 0,
    rebind_count INTEGER NOT NULL DEFAULT 0,
    udf_cpu_us INTEGER NOT NULL DEFAULT 0,
    udf_elapsed_us INTEGER NOT NULL DEFAULT 0,
    start_dt_raw INTEGER NOT NULL DEFAULT 0,
    end_dt_raw INTEGER NOT NULL DEFAULT 0,
    captured_start_dt_raw INTEGER NOT NULL DEFAULT 0,
    captured_end_dt_raw INTEGER NOT NULL DEFAULT 0,
    physical_op TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_runtime_item_stmt
    ON runtime(item_id, statement_id);
-- Byte-exact original <ShowPlanXML> snapshot. plan_id is the deduped
-- shape from `plans`; original_xml is the snapshot the source capture
-- recorded (with per-sample RunTimeInformation / QueryTimeStats /
-- parameter values intact). Keeping both makes the conversion lossless:
-- `plan_xml` indexes the shape, `original_xml` lets us hand the original
-- bytes back if a caller needs them.
CREATE TABLE IF NOT EXISTS plan_snapshots (
    snapshot_id   INTEGER PRIMARY KEY AUTOINCREMENT,
    item_id       INTEGER NOT NULL,
    snapshot_idx  INTEGER NOT NULL,
    plan_id       INTEGER NOT NULL REFERENCES plans(plan_id),
    captured_us   INTEGER,
    original_xml  BLOB NOT NULL,
    original_size INTEGER NOT NULL,
    UNIQUE(item_id, snapshot_idx)
);
CREATE INDEX IF NOT EXISTS idx_plan_snapshots_item
    ON plan_snapshots(item_id, snapshot_idx);
-- One row per (item, statement) pair, with every TraceRowEx for that
-- pair packed into a deflated blob. Events whose PlanHandle didn't
-- resolve to a statement get statement_id = -1 and the reader falls
-- back to source-position attribution via trace_pos inside the blob.
-- Record layouts: encode_trace_blob / decode_trace_blob and README.md
-- (little-endian, deflated with miniz).
-- A (item, statement) bucket may have many rows across the lifetime
-- of a write - live capture appends one per poll batch; the converter
-- writes one big row up front. The reader concatenates rows in
-- stream_id order to reconstruct chronology.
CREATE TABLE IF NOT EXISTS trace_streams (
    stream_id    INTEGER PRIMARY KEY AUTOINCREMENT,
    item_id      INTEGER NOT NULL,
    statement_id INTEGER NOT NULL,    -- -1 if PlanHandle did not resolve
    event_count  INTEGER NOT NULL,
    events_blob  BLOB NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_trace_streams_item_stmt
    ON trace_streams(item_id, statement_id);
-- Resolves sp_statement_completed.object_id to "schema.name". Read
-- alongside trace_streams so a consumer can attach an object label
-- to each event.
CREATE TABLE IF NOT EXISTS objects (
    object_id INTEGER PRIMARY KEY,
    name      TEXT NOT NULL
);
-- Source-faithful procedure / trigger / function body, fetched from
-- sys.sql_modules.definition at capture time. The Statements grid
-- uses (object_id, line_number) to extract the inner-EXEC text for
-- Plan-Explorer parity.
CREATE TABLE IF NOT EXISTS procedure_definitions (
    object_id  INTEGER PRIMARY KEY,
    definition TEXT NOT NULL
);
-- Captured rowsets per statement per version (item). One row per
-- result set the statement emitted - a statement that produced no
-- rows (INSERT, DECLARE) has zero rows in this table. PK includes
-- item_id so two versions of the same script can't bleed into each
-- other. FK CASCADE keeps the file consistent if a row in items is
-- ever deleted.
--
-- columns_blob: length-prefixed UTF-8 column names (int32 len; bytes).
-- rows_blob:    miniz-deflated payload of length-prefixed UTF-8 cells,
--               row-major (int32 len; bytes). Length == -1 is reserved
--               for NULL but not currently emitted by writers.
CREATE TABLE IF NOT EXISTS statement_results (
    item_id      INTEGER NOT NULL,
    statement_id INTEGER NOT NULL,
    set_idx      INTEGER NOT NULL,
    column_count INTEGER NOT NULL,
    row_count    INTEGER NOT NULL,
    columns_blob BLOB NOT NULL,
    rows_blob    BLOB NOT NULL,
    PRIMARY KEY (item_id, statement_id, set_idx),
    FOREIGN KEY (item_id) REFERENCES items(item_id) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS idx_stmt_results_item_stmt
    ON statement_results(item_id, statement_id);
CREATE TABLE IF NOT EXISTS waits (
    item_id      INTEGER NOT NULL,
    statement_id INTEGER NOT NULL,
    wait_type    TEXT,
    duration_ms  INTEGER,
    signal_ms    INTEGER
);
CREATE INDEX IF NOT EXISTS idx_waits_item_stmt
    ON waits(item_id, statement_id);
)sql";

// Parts of kSchema that files of older supported formats may lack. Read
// opens project `absent` in their place; migrating opens ALTER them in with
// `definition` (identical to their kSchema declaration). Per table, the
// order here is the order readers select them in.
struct AddedColumn {
    const char* table;
    const char* name;
    const char* definition;
    const char* absent;
};
constexpr AddedColumn kAddedColumns[] = {
    {"items", "comments", "TEXT", "NULL"},
    {"statements", "trace_id", "INTEGER NOT NULL DEFAULT -1", "-1"},
    {"statements", "handle_sequence_id", "INTEGER NOT NULL DEFAULT -1", "-1"},
    {"statements", "snapshot_idx", "INTEGER NOT NULL DEFAULT -1", "-1"},
    {"statements", "plan_statement_index", "INTEGER NOT NULL DEFAULT -1", "-1"},
    {"statements", "parent_statement_id", "INTEGER NOT NULL DEFAULT -1", "-1"},
    {"runtime", "has_details", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "logical_reads", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "physical_reads", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "read_aheads", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "end_of_scan_count", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "rebind_count", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "udf_cpu_us", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "udf_elapsed_us", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "start_dt_raw", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "end_dt_raw", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "captured_start_dt_raw", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "captured_end_dt_raw", "INTEGER NOT NULL DEFAULT 0", "0"},
    {"runtime", "physical_op", "TEXT NOT NULL DEFAULT ''", "''"},
};
constexpr const char* kAddedTables[] = {"procedure_definitions"};

bool is_added_column(std::string_view table, std::string_view name) {
    for (const auto& c : kAddedColumns)
        if (table == c.table && name == c.name) return true;
    return false;
}
bool is_added_table(std::string_view table) {
    for (const char* t : kAddedTables)
        if (table == t) return true;
    return false;
}

void exec(sqlite3* db, const char* sql, const char* what) {
    char* errmsg = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        std::string e = errmsg ? errmsg : sqlite3_errmsg(db);
        sqlite3_free(errmsg);
        throw Error(std::string(what) + ": " + e);
    }
}

// Refuses a file this build does not understand before anything reads or
// writes it. A file without the row predates stamping: format 1.
void require_supported_format(sqlite3* db, const std::string& path) {
    Stmt q(db, "SELECT value FROM meta WHERE key = 'format_version'");
    const int rc = sqlite3_step(q.s);
    if (rc == SQLITE_DONE) return;
    if (rc != SQLITE_ROW)
        throw Error("Cannot read the format version of " + path + ": " + sqlite3_errmsg(db));
    const std::string version = col_text(q.s, 0);
    if (!is_supported_format_version(version))
        throw Error(path + " uses osession format version '" + version.substr(0, 32) +
                    "'; this build reads versions 1 to " + std::to_string(kFormatVersion));
}

// ── Plan-shape normalization for the `plans` dedup index ───────────────────
// The shape drops per-execution runtime elements and blanks per-call
// attribute values, so snapshots of one plan collapse to one `plans` row.
// Every released writer hashed exactly this text: changing it splits the
// dedup of files written before and after the change.
std::string strip_element(std::string_view xml, std::string_view tag) {
    std::string out;
    out.reserve(xml.size());
    const std::string open_prefix = "<" + std::string(tag);
    const std::string close       = "</" + std::string(tag) + ">";
    size_t pos = 0;
    while (pos < xml.size()) {
        size_t p = xml.find(open_prefix, pos);
        if (p == std::string_view::npos) {
            out.append(xml.data() + pos, xml.size() - pos);
            break;
        }
        char next = (p + open_prefix.size() < xml.size())
                        ? xml[p + open_prefix.size()] : '\0';
        if (next != ' ' && next != '/' && next != '>'
            && next != '\t' && next != '\r' && next != '\n') {
            out.append(xml.data() + pos, p + open_prefix.size() - pos);
            pos = p + open_prefix.size();
            continue;
        }
        out.append(xml.data() + pos, p - pos);
        size_t end = xml.find('>', p + open_prefix.size());
        if (end == std::string_view::npos) {
            out.append(xml.data() + p, xml.size() - p);
            break;
        }
        if (xml[end - 1] == '/') {
            pos = end + 1;
            continue;
        }
        size_t close_pos = xml.find(close, end + 1);
        if (close_pos == std::string_view::npos) {
            out.append(xml.data() + p, xml.size() - p);
            break;
        }
        pos = close_pos + close.size();
    }
    return out;
}

std::string blank_attr(std::string_view xml, std::string_view name) {
    std::string out;
    out.reserve(xml.size());
    const std::string needle = std::string(name) + "=\"";
    size_t pos = 0;
    while (pos < xml.size()) {
        size_t p = xml.find(needle, pos);
        if (p == std::string_view::npos) {
            out.append(xml.data() + pos, xml.size() - pos);
            break;
        }
        char prev = (p > 0) ? xml[p - 1] : '\0';
        if (prev != ' ' && prev != '\t' && prev != '\r' && prev != '\n'
            && prev != '<') {
            out.append(xml.data() + pos, p + needle.size() - pos);
            pos = p + needle.size();
            continue;
        }
        out.append(xml.data() + pos, p - pos);
        out.append(needle);
        size_t qpos = xml.find('"', p + needle.size());
        if (qpos == std::string_view::npos) {
            out.append(xml.data() + p + needle.size(),
                       xml.size() - p - needle.size());
            break;
        }
        out.append("\"");
        pos = qpos + 1;
    }
    return out;
}

std::string plan_shape(std::string_view xml) {
    std::string s = strip_element(xml, "RunTimeInformation");
    s = strip_element(s, "QueryTimeStats");
    s = strip_element(s, "WaitStats");
    s = strip_element(s, "MemoryGrantInfo");
    s = blank_attr(s, "StatementId");
    s = blank_attr(s, "StatementCompId");
    s = blank_attr(s, "RetrievedFromCache");
    s = blank_attr(s, "ParameterRuntimeValue");
    s = blank_attr(s, "CompileTime");
    s = blank_attr(s, "CompileCPU");
    return s;
}

}  // namespace

const std::vector<SchemaTable>& schema_catalogue() {
    // Derived from kSchema itself, so the DDL stays the single statement of
    // which tables and columns exist.
    static const std::vector<SchemaTable> catalogue = [] {
        sqlite3* raw = nullptr;
        const int rc = sqlite3_open_v2(":memory:", &raw,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        std::unique_ptr<sqlite3, int (*)(sqlite3*)> db(raw, sqlite3_close);
        if (rc != SQLITE_OK) throw Error("schema catalogue: cannot open a scratch database");
        exec(db.get(), kSchema, "schema catalogue");
        std::vector<SchemaTable> tables;
        {
            Stmt q(db.get(), "SELECT name FROM sqlite_master WHERE type = 'table' "
                             "AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY rowid");
            while (sqlite3_step(q.s) == SQLITE_ROW) {
                SchemaTable table;
                table.name = col_text(q.s, 0);
                table.optional = is_added_table(table.name);
                tables.push_back(std::move(table));
            }
        }
        for (auto& table : tables) {
            Stmt q(db.get(), ("PRAGMA table_info(\"" + table.name + "\")").c_str());
            while (sqlite3_step(q.s) == SQLITE_ROW) {
                SchemaColumn column;
                column.name = col_text(q.s, 1);
                column.optional = is_added_column(table.name, column.name);
                table.columns.push_back(std::move(column));
            }
        }
        return tables;
    }();
    return catalogue;
}

void update_meta(const std::string& path, const std::string& key,
                 const std::optional<std::string>& value) {
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    std::unique_ptr<sqlite3, int (*)(sqlite3*)> db(raw, sqlite3_close);
    if (rc != SQLITE_OK)
        throw Error("Cannot open " + path + ": " + (raw ? sqlite3_errmsg(raw) : "open failed"));
    require_supported_format(db.get(), path);
    Stmt s(db.get(), value ? "INSERT OR REPLACE INTO meta(key, value) VALUES (?1, ?2)"
                           : "DELETE FROM meta WHERE key = ?1");
    sqlite3_bind_text(s.s, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    if (value)
        sqlite3_bind_text(s.s, 2, value->data(), static_cast<int>(value->size()), SQLITE_TRANSIENT);
    if (sqlite3_step(s.s) != SQLITE_DONE)
        throw Error("update meta in " + path + ": " + sqlite3_errmsg(db.get()));
}

void update_index_analysis(const std::string& path, int item, std::string_view index_analyzer_gz) {
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    std::unique_ptr<sqlite3, int (*)(sqlite3*)> db(raw, sqlite3_close);
    if (rc != SQLITE_OK)
        throw Error("Cannot open " + path + ": " + (raw ? sqlite3_errmsg(raw) : "open failed"));
    // A reader of the file (e.g. a viewer loading it) holds it briefly.
    sqlite3_busy_timeout(db.get(), 5000);
    require_supported_format(db.get(), path);
    Stmt s(db.get(), "UPDATE items SET index_analyzer_gz = ?1 WHERE item_id = ?2");
    if (index_analyzer_gz.empty()) sqlite3_bind_null(s.s, 1);
    else sqlite3_bind_blob(s.s, 1, index_analyzer_gz.data(), static_cast<int>(index_analyzer_gz.size()),
                           SQLITE_TRANSIENT);
    sqlite3_bind_int(s.s, 2, item);
    if (sqlite3_step(s.s) != SQLITE_DONE)
        throw Error("update index analysis in " + path + ": " + sqlite3_errmsg(db.get()));
    if (sqlite3_changes(db.get()) != 1)
        throw Error(path + " has no item " + std::to_string(item));
}

struct File::Impl {
    sqlite3* db = nullptr;
    bool writable = false;       // true for create / open_migrated
    // Per table: ", col" for each kAddedColumns entry, or its `absent`
    // literal when this file lacks the column.
    std::map<std::string, std::string, std::less<>> added_projection;
    bool has_procedure_definitions = false;
    Stmt insert_plan;
    Stmt lookup_plan;
    Stmt insert_item;
    Stmt insert_stmt;
    Stmt insert_rt;
    Stmt insert_wait;
    Stmt insert_snap;
    Stmt insert_trace_stream;
    Stmt get_snap_xml;
    Stmt set_meta;
    Stmt get_meta;
    ~Impl() {
        if (db) {
            // Finalize prepared statements before any close - close
            // returns SQLITE_BUSY if statements are still active.
            insert_plan         = Stmt{};
            lookup_plan         = Stmt{};
            insert_item         = Stmt{};
            insert_stmt         = Stmt{};
            insert_rt           = Stmt{};
            insert_wait         = Stmt{};
            insert_snap         = Stmt{};
            insert_trace_stream = Stmt{};
            get_snap_xml        = Stmt{};
            set_meta            = Stmt{};
            get_meta            = Stmt{};
            // Only writable opens checkpoint. Read-only opens can't
            // touch the SHM/WAL files (SQLITE_IOERR) and don't need to:
            // any pending WAL would be checkpointed by whoever opened
            // the file in write mode.
            if (writable) {
                int rc = sqlite3_wal_checkpoint_v2(db, nullptr,
                    SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
                if (rc != SQLITE_OK) {
                    std::fprintf(stderr,
                        "osession: wal checkpoint returned %d (%s)\n",
                        rc, sqlite3_errmsg(db));
                }
            }
            sqlite3_close(db);
            db = nullptr;
        }
    }
};

File File::create(const std::string& path) { return File(path, Open::Create); }
File File::open_read(const std::string& path) { return File(path, Open::Read); }
File File::open_migrated(const std::string& path) { return File(path, Open::Migrate); }

File::File(const std::string& path, Open open)
    : impl_(std::make_unique<Impl>()) {
    int rc = SQLITE_OK;
    switch (open) {
    case Open::Create:
        rc = sqlite3_open_v2(path.c_str(), &impl_->db,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        break;
    case Open::Read:
        rc = open_sqlite_read_only(path, &impl_->db);
        break;
    case Open::Migrate:
        rc = sqlite3_open_v2(path.c_str(), &impl_->db, SQLITE_OPEN_READWRITE, nullptr);
        break;
    }
    if (rc != SQLITE_OK) {
        std::string err = impl_->db ? sqlite3_errmsg(impl_->db) : "open failed";
        if (impl_->db) sqlite3_close(impl_->db);
        impl_->db = nullptr;
        throw Error("Cannot open " + path + ": " + err);
    }
    // Nothing below may change a file this build should not touch.
    if (open == Open::Create) {
        Stmt tables(impl_->db, "SELECT 1 FROM sqlite_master WHERE type = 'table'");
        const int found = sqlite3_step(tables.s);
        if (found == SQLITE_ROW)
            throw Error("Cannot create " + path + ": a database already exists there");
        if (found != SQLITE_DONE)
            throw Error("Cannot create " + path + ": " + sqlite3_errmsg(impl_->db));
    } else {
        require_supported_format(impl_->db, path);
    }
    impl_->writable = (open != Open::Read);
    // Readers never change the journal; WAL and its sync level are writer-only.
    if (impl_->writable) {
        sqlite3_exec(impl_->db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
        sqlite3_exec(impl_->db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    }
    sqlite3_exec(impl_->db, "PRAGMA foreign_keys=ON;",  nullptr, nullptr, nullptr);

    if (impl_->writable) {
        // Creates every table on a new file; on migration only the
        // optional tables an older file lacks.
        exec(impl_->db, kSchema, "schema setup");
        // Identify the writer + format. On migration the existing `app`
        // row is kept; format_version is re-stamped after the columns.
        const std::string bootstrap =
            "INSERT OR IGNORE INTO meta(key,value) VALUES "
            "('app','calliper'),"
            "('format_version','" + std::to_string(kFormatVersion) + "');";
        exec(impl_->db, bootstrap.c_str(), "format stamp");
    }

    // Old files stay unchanged when read: missing added columns project
    // their `absent` value. Migration adds them before inserts are prepared.
    std::map<std::string, std::vector<std::string>, std::less<>> present;
    for (const auto& added : kAddedColumns) {
        auto [columns, inserted] = present.try_emplace(added.table);
        if (!inserted) continue;
        Stmt info(impl_->db, (std::string("PRAGMA table_info(") + added.table + ")").c_str());
        while (sqlite3_step(info.s) == SQLITE_ROW) columns->second.push_back(col_text(info.s, 1));
    }
    for (const auto& added : kAddedColumns) {
        const auto& columns = present[added.table];
        bool has = std::find(columns.begin(), columns.end(), added.name) != columns.end();
        if (!has && open == Open::Migrate) {
            const std::string sql = std::string("ALTER TABLE ") + added.table +
                " ADD COLUMN " + added.name + " " + added.definition;
            exec(impl_->db, sql.c_str(), "schema migration");
            has = true;
        }
        auto& projection = impl_->added_projection[added.table];
        projection += ", ";
        projection += has ? added.name : added.absent;
    }
    {
        Stmt table(impl_->db,
            "SELECT 1 FROM sqlite_master "
            "WHERE type = 'table' AND name = 'procedure_definitions'");
        const int result = sqlite3_step(table.s);
        if (result != SQLITE_ROW && result != SQLITE_DONE)
            throw Error(std::string("procedure definitions schema: ") +
                        sqlite3_errmsg(impl_->db));
        impl_->has_procedure_definitions = (result == SQLITE_ROW);
    }
    if (open == Open::Migrate) {
        const std::string sql = "INSERT OR REPLACE INTO meta(key,value) VALUES "
            "('format_version','" + std::to_string(kFormatVersion) + "')";
        exec(impl_->db, sql.c_str(), "version migration");
    }

    impl_->insert_plan = Stmt(impl_->db,
        "INSERT INTO plans(plan_hash, uncompressed_size) VALUES (?, ?)");
    impl_->lookup_plan = Stmt(impl_->db,
        "SELECT plan_id FROM plans WHERE plan_hash = ?");
    if (impl_->writable) impl_->insert_item = Stmt(impl_->db,
        "INSERT OR REPLACE INTO items(item_id, instance, database, login, "
        "created_utc, total_time, actual_rows, plan_type, batch_text, "
        "index_analyzer_gz, auth_type, server_version, comments) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    if (impl_->writable) impl_->insert_stmt = Stmt(impl_->db,
        "INSERT OR REPLACE INTO statements(item_id, statement_id, text, "
        "plan_id, sql_handle_hex, plan_handle_hex, query_hash, plan_hash, "
        "parent_object_id, nest_level, object_name, line_number, "
        "source_offset, trace_id, handle_sequence_id, snapshot_idx, "
        "plan_statement_index, parent_statement_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    if (impl_->writable) impl_->insert_rt = Stmt(impl_->db,
        "INSERT INTO runtime(item_id, statement_id, node_id, ts_us, cpu_us, "
        "elapsed_us, reads, writes, row_count, has_details, logical_reads, physical_reads, "
        "read_aheads, end_of_scan_count, rebind_count, udf_cpu_us, udf_elapsed_us, "
        "start_dt_raw, end_dt_raw, captured_start_dt_raw, captured_end_dt_raw, physical_op) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    impl_->insert_wait = Stmt(impl_->db,
        "INSERT INTO waits(item_id, statement_id, wait_type, duration_ms, "
        "signal_ms) VALUES (?, ?, ?, ?, ?)");
    impl_->insert_snap = Stmt(impl_->db,
        "INSERT INTO plan_snapshots(item_id, snapshot_idx, plan_id, "
        "captured_us, original_xml, original_size) "
        "VALUES (?, ?, ?, ?, ?, ?)");
    impl_->insert_trace_stream = Stmt(impl_->db,
        "INSERT INTO trace_streams(item_id, statement_id, event_count, "
        "events_blob) VALUES (?, ?, ?, ?)");
    impl_->get_snap_xml = Stmt(impl_->db,
        "SELECT original_xml, original_size FROM plan_snapshots "
        "WHERE snapshot_id = ?");
    impl_->set_meta = Stmt(impl_->db,
        "INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)");
    impl_->get_meta = Stmt(impl_->db,
        "SELECT value FROM meta WHERE key = ?");
}

File::~File() = default;
File::File(File&&) noexcept = default;
File& File::operator=(File&&) noexcept = default;

int64_t File::add_plan(std::string_view plan_xml) {
    const std::string shape = plan_shape(plan_xml);
    std::string hash = to_hex(fnv1a64(shape));
    sqlite3_stmt* look = impl_->lookup_plan.s;
    sqlite3_reset(look);
    sqlite3_bind_text(look, 1, hash.c_str(),
                      static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(look) == SQLITE_ROW) {
        return sqlite3_column_int64(look, 0);
    }
    sqlite3_stmt* ins = impl_->insert_plan.s;
    sqlite3_reset(ins);
    sqlite3_bind_text(ins, 1, hash.c_str(),
                      static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(ins, 2, static_cast<int64_t>(shape.size()));
    if (sqlite3_step(ins) != SQLITE_DONE) {
        throw Error(std::string("insert plan: ") + sqlite3_errmsg(impl_->db));
    }
    return sqlite3_last_insert_rowid(impl_->db);
}

void File::add_item(const ItemMeta& m) {
    if (!impl_->writable) throw Error("Cannot add an item to a read-only session");
    sqlite3_stmt* s = impl_->insert_item.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, m.file_number);
    sqlite3_bind_text (s, 2, m.instance.c_str(),    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 3, m.database.c_str(),    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 4, m.login.c_str(),       -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 5, m.created_utc.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 6, m.total_time.c_str(),  -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 7, m.actual_rows);
    char pt[2] = {m.plan_type, 0};
    sqlite3_bind_text (s, 8, pt, -1, SQLITE_TRANSIENT);
    if (m.batch_text.empty()) sqlite3_bind_null(s, 9);
    else sqlite3_bind_text (s, 9, m.batch_text.c_str(),
                            static_cast<int>(m.batch_text.size()),
                            SQLITE_TRANSIENT);
    if (m.index_analyzer_gz.empty()) sqlite3_bind_null(s, 10);
    else sqlite3_bind_blob (s, 10, m.index_analyzer_gz.data(),
                            static_cast<int>(m.index_analyzer_gz.size()),
                            SQLITE_TRANSIENT);
    if (m.auth_type.empty()) sqlite3_bind_null(s, 11);
    else sqlite3_bind_text (s, 11, m.auth_type.c_str(),
                            -1, SQLITE_TRANSIENT);
    if (m.server_version.empty()) sqlite3_bind_null(s, 12);
    else sqlite3_bind_text (s, 12, m.server_version.c_str(),
                            -1, SQLITE_TRANSIENT);
    if (m.comments)
        sqlite3_bind_text(s, 13, m.comments->data(),
                         static_cast<int>(m.comments->size()), SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(s, 13);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert item: ") + sqlite3_errmsg(impl_->db));
    }
}

void File::add_statement(const Statement& st) {
    sqlite3_stmt* s = impl_->insert_stmt.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, st.item);
    sqlite3_bind_int  (s, 2, st.statement_id);
    sqlite3_bind_text (s, 3, st.text.c_str(),            -1, SQLITE_TRANSIENT);
    if (st.plan_id > 0) sqlite3_bind_int64(s, 4, st.plan_id);
    else                sqlite3_bind_null(s, 4);
    sqlite3_bind_text (s, 5, st.sql_handle_hex.c_str(),  -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 6, st.plan_handle_hex.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 7, st.query_hash.c_str(),      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (s, 8, st.plan_hash.c_str(),       -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 9,  st.parent_object_id);
    sqlite3_bind_int  (s, 10, st.nest_level);
    sqlite3_bind_text (s, 11, st.object_name.c_str(),    -1, SQLITE_TRANSIENT);
    sqlite3_bind_int  (s, 12, st.line_number);
    sqlite3_bind_int64(s, 13, st.source_offset);
    sqlite3_bind_int64(s, 14, st.trace_id);
    sqlite3_bind_int  (s, 15, st.handle_sequence_id);
    sqlite3_bind_int  (s, 16, st.snapshot_idx);
    sqlite3_bind_int  (s, 17, st.plan_statement_index);
    sqlite3_bind_int  (s, 18, st.parent_statement_id);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert statement: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

void File::add_runtime(const RuntimeSample& r) {
    if (!impl_->writable) throw Error("Cannot add runtime to a read-only session");
    sqlite3_stmt* s = impl_->insert_rt.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, r.item);
    sqlite3_bind_int  (s, 2, r.statement_id);
    sqlite3_bind_int  (s, 3, r.node_id);
    sqlite3_bind_int64(s, 4, r.ts_us);
    sqlite3_bind_int64(s, 5, r.cpu_us);
    sqlite3_bind_int64(s, 6, r.elapsed_us);
    sqlite3_bind_int64(s, 7, r.reads);
    sqlite3_bind_int64(s, 8, r.writes);
    sqlite3_bind_int64(s, 9, r.row_count);
    sqlite3_bind_int(s, 10, r.has_details ? 1 : 0);
    sqlite3_bind_int64(s, 11, r.logical_reads);
    sqlite3_bind_int64(s, 12, r.physical_reads);
    sqlite3_bind_int64(s, 13, r.read_aheads);
    sqlite3_bind_int64(s, 14, r.end_of_scan_count);
    sqlite3_bind_int64(s, 15, r.rebind_count);
    sqlite3_bind_int64(s, 16, r.udf_cpu_us);
    sqlite3_bind_int64(s, 17, r.udf_elapsed_us);
    sqlite3_bind_int64(s, 18, static_cast<int64_t>(r.start_dt_raw));
    sqlite3_bind_int64(s, 19, static_cast<int64_t>(r.end_dt_raw));
    sqlite3_bind_int64(s, 20, static_cast<int64_t>(r.captured_start_dt_raw));
    sqlite3_bind_int64(s, 21, static_cast<int64_t>(r.captured_end_dt_raw));
    sqlite3_bind_text(s, 22, r.physical_op.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert runtime: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

int64_t File::add_plan_snapshot(PlanSnapshot snap,
                                std::string_view original_xml) {
    std::string comp = deflate_compress(original_xml);
    sqlite3_stmt* s = impl_->insert_snap.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, snap.item);
    sqlite3_bind_int  (s, 2, snap.snapshot_idx);
    sqlite3_bind_int64(s, 3, snap.plan_id);
    sqlite3_bind_int64(s, 4, snap.captured_us);
    sqlite3_bind_blob (s, 5, comp.data(),
                       static_cast<int>(comp.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 6, static_cast<int64_t>(original_xml.size()));
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert plan_snapshot: ") +
                    sqlite3_errmsg(impl_->db));
    }
    return sqlite3_last_insert_rowid(impl_->db);
}

namespace {

// trace_streams.events_blob layouts (uncompressed); see README.md.
// v1 (Calliper 1.2.x): fixed 116-byte records, blob = N * 116 bytes.
// OEV2: 'OEV2', then per record the v1 fields, int64 session_id and four
// uint32-length-prefixed strings. OEV3 appends int64 trace_id and int32
// handle_sequence_id, request_id, trace_server_id. OEV4 appends uint64
// captured_start_dt_raw, captured_end_dt_raw.
constexpr size_t kTraceRecordSizeV1 = 4 + 8 * 8 + 8 * 2 + 8 + 4 + 4 + 8 + 8;
constexpr char   kTraceMagic[3] = {'O', 'E', 'V'};
constexpr char   kCurrentTraceVersion = '4';

void put_le32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(v >> (8 * i)));
}
void put_le64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>(v >> (8 * i)));
}
void put_trace_string(std::string& out, const std::string& s) {
    put_le32(out, static_cast<uint32_t>(s.size()));
    out.append(s);
}
uint32_t get_le32(const unsigned char* p) {
    return uint32_t(p[0])      | uint32_t(p[1]) << 8
         | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
uint64_t get_le64(const unsigned char* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

// Sequential reader over one blob; every read is bounds-checked.
struct TraceReader {
    const unsigned char* p;
    size_t total;
    size_t pos = 0;
    void need(size_t n) const {
        if (total - pos < n) throw Error("trace stream: truncated record");
    }
    uint32_t le32() { need(4); const uint32_t v = get_le32(p + pos); pos += 4; return v; }
    uint64_t le64() { need(8); const uint64_t v = get_le64(p + pos); pos += 8; return v; }
    std::string text() {
        const uint32_t n = le32();
        need(n);
        std::string s(reinterpret_cast<const char*>(p + pos), n);
        pos += n;
        return s;
    }
};

}  // namespace

std::string encode_trace_blob(const std::vector<TraceEvent>& events) {
    std::string out;
    // Fixed fields + four length prefixes, plus ~24 bytes per string.
    out.reserve(4 + events.size() * 272);
    out.append(kTraceMagic, 3);
    out.push_back(kCurrentTraceVersion);
    for (const auto& e : events) {
        put_le32(out, static_cast<uint32_t>(e.trace_pos));
        put_le64(out, static_cast<uint64_t>(e.ts_us));
        put_le64(out, static_cast<uint64_t>(e.cpu_us));
        put_le64(out, static_cast<uint64_t>(e.elapsed_us));
        put_le64(out, static_cast<uint64_t>(e.udf_cpu_us));
        put_le64(out, static_cast<uint64_t>(e.udf_elapsed_us));
        put_le64(out, static_cast<uint64_t>(e.reads));
        put_le64(out, static_cast<uint64_t>(e.writes));
        put_le64(out, static_cast<uint64_t>(e.row_count));
        put_le64(out, e.start_dt_raw);
        put_le64(out, e.end_dt_raw);
        put_le64(out, static_cast<uint64_t>(e.object_id));
        put_le32(out, static_cast<uint32_t>(e.nest_level));
        put_le32(out, static_cast<uint32_t>(e.line_number));
        put_le64(out, static_cast<uint64_t>(e.offset_bytes));
        put_le64(out, static_cast<uint64_t>(e.offset_end_bytes));
        put_le64(out, static_cast<uint64_t>(e.session_id));
        put_trace_string(out, e.username);
        put_trace_string(out, e.client_hostname);
        put_trace_string(out, e.client_app_name);
        put_trace_string(out, e.node_name);
        put_le64(out, static_cast<uint64_t>(e.trace_id));
        put_le32(out, static_cast<uint32_t>(e.handle_sequence_id));
        put_le32(out, static_cast<uint32_t>(e.request_id));
        put_le32(out, static_cast<uint32_t>(e.trace_server_id));
        put_le64(out, e.captured_start_dt_raw);
        put_le64(out, e.captured_end_dt_raw);
    }
    // Calliper 1.2.x readers have no version gate and decode any blob whose
    // length is a multiple of 116 as v1 records. One trailing byte makes
    // them see nothing instead; decode_trace_blob accepts exactly this pad.
    if (out.size() % kTraceRecordSizeV1 == 0) out.push_back('\0');
    return out;
}

std::vector<TraceEvent> decode_trace_blob(std::string_view raw, int64_t event_count) {
    // Every layout spends at least kTraceRecordSizeV1 bytes per record, so
    // this also bounds the allocation below.
    if (event_count < 0 || static_cast<uint64_t>(event_count) > raw.size() / kTraceRecordSizeV1)
        throw Error("trace stream: event count does not match the blob");
    TraceReader in{reinterpret_cast<const unsigned char*>(raw.data()), raw.size()};
    int version = 1;
    if (raw.size() >= 3 && std::memcmp(raw.data(), kTraceMagic, 3) == 0) {
        if (raw.size() < 4 || raw[3] < '2' || raw[3] > kCurrentTraceVersion)
            throw Error("trace stream: unsupported layout version");
        version = raw[3] - '0';
        in.pos = 4;
    }
    std::vector<TraceEvent> out(static_cast<size_t>(event_count));
    for (auto& e : out) {
        e.trace_pos        = static_cast<int32_t>(in.le32());
        e.ts_us            = static_cast<int64_t>(in.le64());
        e.cpu_us           = static_cast<int64_t>(in.le64());
        e.elapsed_us       = static_cast<int64_t>(in.le64());
        e.udf_cpu_us       = static_cast<int64_t>(in.le64());
        e.udf_elapsed_us   = static_cast<int64_t>(in.le64());
        e.reads            = static_cast<int64_t>(in.le64());
        e.writes           = static_cast<int64_t>(in.le64());
        e.row_count        = static_cast<int64_t>(in.le64());
        e.start_dt_raw     = in.le64();
        e.end_dt_raw       = in.le64();
        e.object_id        = static_cast<int64_t>(in.le64());
        e.nest_level       = static_cast<int32_t>(in.le32());
        e.line_number      = static_cast<int32_t>(in.le32());
        e.offset_bytes     = static_cast<int64_t>(in.le64());
        e.offset_end_bytes = static_cast<int64_t>(in.le64());
        if (version >= 2) {
            e.session_id      = static_cast<int64_t>(in.le64());
            e.username        = in.text();
            e.client_hostname = in.text();
            e.client_app_name = in.text();
            e.node_name       = in.text();
        }
        if (version >= 3) {
            e.trace_id           = static_cast<int64_t>(in.le64());
            e.handle_sequence_id = static_cast<int32_t>(in.le32());
            e.request_id         = static_cast<int32_t>(in.le32());
            e.trace_server_id    = static_cast<int32_t>(in.le32());
        }
        if (version >= 4) {
            e.captured_start_dt_raw = in.le64();
            e.captured_end_dt_raw   = in.le64();
        }
    }
    const bool padded = version > 1 && in.total - in.pos == 1 && raw[in.pos] == '\0' &&
                        in.pos % kTraceRecordSizeV1 == 0;
    if (in.pos != in.total && !padded)
        throw Error("trace stream: data after the last record");
    return out;
}

void File::add_trace_events(int item_id, int statement_id,
                            const std::vector<TraceEvent>& events) {
    if (events.empty()) return;
    std::string comp = deflate_compress(encode_trace_blob(events));
    sqlite3_stmt* s = impl_->insert_trace_stream.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, item_id);
    sqlite3_bind_int  (s, 2, statement_id);
    sqlite3_bind_int64(s, 3, static_cast<int64_t>(events.size()));
    sqlite3_bind_blob (s, 4, comp.data(),
                       static_cast<int>(comp.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert trace_stream: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

void File::add_wait(const WaitAggregate& w) {
    sqlite3_stmt* s = impl_->insert_wait.s;
    sqlite3_reset(s);
    sqlite3_bind_int  (s, 1, w.item);
    sqlite3_bind_int  (s, 2, w.statement_id);
    sqlite3_bind_text (s, 3, w.wait_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 4, w.duration_ms);
    sqlite3_bind_int64(s, 5, w.signal_ms);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("insert wait: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

void File::add_procedure_definition(int64_t object_id,
                                     std::string_view definition) {
    if (object_id == 0 || definition.empty()) return;
    Stmt s(impl_->db,
        "INSERT OR IGNORE INTO procedure_definitions(object_id, definition) "
        "VALUES (?, ?)");
    sqlite3_bind_int64(s.s, 1, object_id);
    sqlite3_bind_text (s.s, 2, definition.data(),
                       static_cast<int>(definition.size()),
                       SQLITE_TRANSIENT);
    if (sqlite3_step(s.s) != SQLITE_DONE) {
        throw Error(std::string("insert procedure_definition: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

std::vector<std::pair<int64_t, std::string>>
File::procedure_definitions() const {
    // Earlier captures predate this optional table. Do not migrate a
    // read-only capture, or suppress errors in a table that is present.
    if (!impl_->has_procedure_definitions) return {};
    std::vector<std::pair<int64_t, std::string>> out;
    Stmt q(impl_->db,
        "SELECT object_id, definition FROM procedure_definitions");
    while (sqlite3_step(q.s) == SQLITE_ROW) {
        int64_t id = sqlite3_column_int64(q.s, 0);
        const unsigned char* t = sqlite3_column_text(q.s, 1);
        std::string def = t
            ? std::string(reinterpret_cast<const char*>(t))
            : std::string{};
        if (id != 0 && !def.empty()) out.emplace_back(id, std::move(def));
    }
    return out;
}

void File::add_object_name(int64_t object_id, const std::string& name) {
    if (object_id == 0 || name.empty()) return;
    // INSERT OR IGNORE - first writer wins. Names don't change for a
    // given object_id within a capture session.
    Stmt s(impl_->db,
        "INSERT OR IGNORE INTO objects(object_id, name) VALUES (?, ?)");
    sqlite3_bind_int64(s.s, 1, object_id);
    sqlite3_bind_text (s.s, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s.s) != SQLITE_DONE) {
        throw Error(std::string("insert object name: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

namespace {
// Length-prefixed UTF-8 strings, packed back to back.
// Per cell: int32 little-endian length followed by N bytes.
// Length == -1 reserved for NULL; writers don't emit it yet.
void put_lp_string(std::string& out, const std::string& s) {
    int32_t n = static_cast<int32_t>(s.size());
    char buf[4];
    for (int i = 0; i < 4; ++i) buf[i] = static_cast<char>(n >> (8 * i));
    out.append(buf, 4);
    out.append(s);
}

bool read_lp_string(const unsigned char* p, size_t total, size_t& pos,
                     std::string& out) {
    if (pos + 4 > total) return false;
    int32_t n = static_cast<int32_t>(
        uint32_t(p[pos])       | uint32_t(p[pos + 1]) << 8
      | uint32_t(p[pos + 2]) << 16 | uint32_t(p[pos + 3]) << 24);
    pos += 4;
    if (n < 0) {
        // NULL sentinel - surfaced as empty string for now.
        out.clear();
        return true;
    }
    if (pos + static_cast<size_t>(n) > total) return false;
    out.assign(reinterpret_cast<const char*>(p + pos),
                static_cast<size_t>(n));
    pos += static_cast<size_t>(n);
    return true;
}
}  // namespace

void File::add_result_set(const ResultSetData& rs) {
    if (rs.column_count <= 0) return;  // nothing useful to store
    std::string cols_blob;
    cols_blob.reserve(rs.column_names.size() * 32);
    for (const auto& n : rs.column_names) put_lp_string(cols_blob, n);

    std::string rows_raw;
    rows_raw.reserve(rs.rows.size() * 16);
    for (const auto& cell : rs.rows) put_lp_string(rows_raw, cell);
    // Deflate the rows blob; large result sets compress 5-10x. The
    // column blob is small and doesn't usefully compress.
    std::string rows_blob = deflate_compress(rows_raw);

    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(impl_->db,
        "INSERT OR REPLACE INTO statement_results"
        "(item_id, statement_id, set_idx, column_count, row_count, "
        "columns_blob, rows_blob) "
        "VALUES (?, ?, ?, ?, ?, ?, ?)",
        -1, &s, nullptr);
    if (!s) {
        throw Error(std::string("prepare add_result_set: ") +
                    sqlite3_errmsg(impl_->db));
    }
    sqlite3_bind_int  (s, 1, rs.item);
    sqlite3_bind_int  (s, 2, rs.statement_id);
    sqlite3_bind_int  (s, 3, rs.set_idx);
    sqlite3_bind_int  (s, 4, rs.column_count);
    sqlite3_bind_int  (s, 5, rs.row_count);
    sqlite3_bind_blob (s, 6, cols_blob.data(),
                       static_cast<int>(cols_blob.size()),
                       SQLITE_TRANSIENT);
    sqlite3_bind_blob (s, 7, rows_blob.data(),
                       static_cast<int>(rows_blob.size()),
                       SQLITE_TRANSIENT);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) {
        throw Error(std::string("insert statement_results: ") +
                    sqlite3_errmsg(impl_->db));
    }
}

void File::begin_transaction() {
    if (sqlite3_exec(impl_->db, "BEGIN TRANSACTION", nullptr, nullptr, nullptr) != SQLITE_OK)
        throw Error(std::string("begin transaction: ") + sqlite3_errmsg(impl_->db));
}

void File::commit() {
    if (sqlite3_exec(impl_->db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK)
        throw Error(std::string("commit: ") + sqlite3_errmsg(impl_->db));
}

void File::rollback() {
    if (sqlite3_get_autocommit(impl_->db)) return;
    if (sqlite3_exec(impl_->db, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK)
        throw Error(std::string("rollback: ") + sqlite3_errmsg(impl_->db));
}

void File::checkpoint() {
    if (!sqlite3_get_autocommit(impl_->db)) throw Error("Cannot checkpoint an active transaction");
    for (auto* statement = sqlite3_next_stmt(impl_->db, nullptr); statement;
         statement = sqlite3_next_stmt(impl_->db, statement))
        sqlite3_reset(statement);
    if (sqlite3_wal_checkpoint_v2(impl_->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                  nullptr, nullptr) != SQLITE_OK)
        throw Error(std::string("checkpoint: ") + sqlite3_errmsg(impl_->db));
    // Published sessions must remain standalone when opened read-only: leaving
    // WAL mode enabled would create persistent empty sidecars on those reads.
    Stmt journal(impl_->db, "PRAGMA journal_mode=DELETE");
    if (sqlite3_step(journal.s) != SQLITE_ROW ||
        !sqlite3_column_text(journal.s, 0) ||
        std::strcmp(reinterpret_cast<const char*>(sqlite3_column_text(journal.s, 0)), "delete") != 0)
        throw Error(std::string("finalize journal: ") + sqlite3_errmsg(impl_->db));
}

std::vector<ItemMeta> File::items() const {
    std::vector<ItemMeta> out;
    const std::string sql =
        "SELECT item_id, instance, database, login, created_utc, "
        "total_time, actual_rows, plan_type, batch_text, "
        "index_analyzer_gz, auth_type, server_version" +
        impl_->added_projection.at("items") + " FROM items ORDER BY item_id";
    Stmt q(impl_->db, sql.c_str());
    while (sqlite3_step(q.s) == SQLITE_ROW) {
        ItemMeta m;
        m.file_number = sqlite3_column_int(q.s, 0);
        m.instance    = col_text(q.s, 1);
        m.database    = col_text(q.s, 2);
        m.login       = col_text(q.s, 3);
        m.created_utc = col_text(q.s, 4);
        m.total_time  = col_text(q.s, 5);
        m.actual_rows = sqlite3_column_int64(q.s, 6);
        std::string pt = col_text(q.s, 7);
        m.plan_type   = pt.empty() ? '?' : pt[0];
        m.batch_text  = col_text(q.s, 8);
        const void* gz = sqlite3_column_blob(q.s, 9);
        int gz_size = sqlite3_column_bytes(q.s, 9);
        if (gz && gz_size > 0) {
            m.index_analyzer_gz.assign(static_cast<const char*>(gz),
                                       static_cast<size_t>(gz_size));
        }
        m.auth_type      = col_text(q.s, 10);
        m.server_version = col_text(q.s, 11);
        if (sqlite3_column_type(q.s, 12) != SQLITE_NULL)
            m.comments = col_text(q.s, 12);
        out.push_back(std::move(m));
    }
    return out;
}

namespace {

// Row decoders shared by the full and the appended-rows readers. Each reads
// the leading columns of the matching *_columns() select list.
std::string statement_columns(const std::string& added) {
    return "SELECT item_id, statement_id, text, plan_id, sql_handle_hex, "
           "plan_handle_hex, query_hash, plan_hash, parent_object_id, "
           "nest_level, object_name, line_number, source_offset" + added;
}

Statement statement_row(sqlite3_stmt* s) {
    Statement st;
    st.item              = sqlite3_column_int  (s, 0);
    st.statement_id      = sqlite3_column_int  (s, 1);
    st.text              = col_text(s, 2);
    st.plan_id           = sqlite3_column_int64(s, 3);
    st.sql_handle_hex    = col_text(s, 4);
    st.plan_handle_hex   = col_text(s, 5);
    st.query_hash        = col_text(s, 6);
    st.plan_hash         = col_text(s, 7);
    st.parent_object_id  = sqlite3_column_int64(s, 8);
    st.nest_level        = sqlite3_column_int  (s, 9);
    st.object_name       = col_text(s, 10);
    st.line_number       = sqlite3_column_int  (s, 11);
    st.source_offset     = sqlite3_column_int64(s, 12);
    st.trace_id             = sqlite3_column_int64(s, 13);
    st.handle_sequence_id   = sqlite3_column_int(s, 14);
    st.snapshot_idx         = sqlite3_column_int(s, 15);
    st.plan_statement_index = sqlite3_column_int(s, 16);
    st.parent_statement_id  = sqlite3_column_int(s, 17);
    return st;
}

std::string runtime_columns(const std::string& added) {
    return "SELECT item_id, statement_id, node_id, ts_us, cpu_us, elapsed_us, "
           "reads, writes, row_count" + added;
}

RuntimeSample runtime_row(sqlite3_stmt* s) {
    RuntimeSample r;
    r.item         = sqlite3_column_int  (s, 0);
    r.statement_id = sqlite3_column_int  (s, 1);
    r.node_id      = sqlite3_column_int  (s, 2);
    r.ts_us        = sqlite3_column_int64(s, 3);
    r.cpu_us       = sqlite3_column_int64(s, 4);
    r.elapsed_us   = sqlite3_column_int64(s, 5);
    r.reads        = sqlite3_column_int64(s, 6);
    r.writes       = sqlite3_column_int64(s, 7);
    r.row_count    = sqlite3_column_int64(s, 8);
    r.has_details = sqlite3_column_int(s, 9) != 0;
    r.logical_reads = sqlite3_column_int64(s, 10);
    r.physical_reads = sqlite3_column_int64(s, 11);
    r.read_aheads = sqlite3_column_int64(s, 12);
    r.end_of_scan_count = sqlite3_column_int64(s, 13);
    r.rebind_count = sqlite3_column_int64(s, 14);
    r.udf_cpu_us = sqlite3_column_int64(s, 15);
    r.udf_elapsed_us = sqlite3_column_int64(s, 16);
    r.start_dt_raw = static_cast<uint64_t>(sqlite3_column_int64(s, 17));
    r.end_dt_raw = static_cast<uint64_t>(sqlite3_column_int64(s, 18));
    r.captured_start_dt_raw = static_cast<uint64_t>(sqlite3_column_int64(s, 19));
    r.captured_end_dt_raw = static_cast<uint64_t>(sqlite3_column_int64(s, 20));
    r.physical_op = col_text(s, 21);
    return r;
}

constexpr const char* kSnapshotColumns =
    "SELECT snapshot_id, item_id, snapshot_idx, plan_id, captured_us";

PlanSnapshot snapshot_row(sqlite3_stmt* s) {
    PlanSnapshot snapshot;
    snapshot.snapshot_id  = sqlite3_column_int64(s, 0);
    snapshot.item         = sqlite3_column_int  (s, 1);
    snapshot.snapshot_idx = sqlite3_column_int  (s, 2);
    snapshot.plan_id      = sqlite3_column_int64(s, 3);
    snapshot.captured_us  = sqlite3_column_int64(s, 4);
    return snapshot;
}

constexpr const char* kTraceStreamColumns = "SELECT statement_id, event_count, events_blob";

// Appends the events of one trace_streams row of `item`.
void append_trace_stream(sqlite3_stmt* s, int item, std::vector<TraceEvent>& out) {
    const int sid = sqlite3_column_int(s, 0);
    const int64_t event_count = sqlite3_column_int64(s, 1);
    const void* blob = sqlite3_column_blob(s, 2);
    const int blob_size = sqlite3_column_bytes(s, 2);
    const std::string raw = deflate_decompress(std::string_view(
        static_cast<const char*>(blob), static_cast<size_t>(blob_size)));
    std::vector<TraceEvent> events;
    try {
        events = decode_trace_blob(raw, event_count);
    } catch (const Error& e) {
        throw Error("item " + std::to_string(item) + ", statement " +
                    std::to_string(sid) + ": " + e.what());
    }
    for (auto& e : events) {
        e.item = item;
        e.statement_id = sid;
        out.push_back(std::move(e));
    }
}

constexpr const char* kWaitColumns =
    "SELECT item_id, statement_id, wait_type, duration_ms, signal_ms";

WaitAggregate wait_row(sqlite3_stmt* s) {
    WaitAggregate w;
    w.item         = sqlite3_column_int  (s, 0);
    w.statement_id = sqlite3_column_int  (s, 1);
    w.wait_type    = col_text(s, 2);
    w.duration_ms  = sqlite3_column_int64(s, 3);
    w.signal_ms    = sqlite3_column_int64(s, 4);
    return w;
}

}  // namespace

std::vector<Statement> File::statements(int item) const {
    std::vector<Statement> out;
    const std::string sql = statement_columns(impl_->added_projection.at("statements")) +
                            " FROM statements WHERE item_id = ? ORDER BY statement_id";
    Stmt q(impl_->db, sql.c_str());
    sqlite3_bind_int(q.s, 1, item);
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(statement_row(q.s));
    return out;
}

std::vector<RuntimeSample> File::runtime(int item, int statement_id) const {
    std::vector<RuntimeSample> out;
    std::string sql = runtime_columns(impl_->added_projection.at("runtime")) +
                      " FROM runtime WHERE item_id = ?";
    if (statement_id >= 0) sql += " AND statement_id = ?";
    sql += " ORDER BY ts_us, node_id";
    Stmt q(impl_->db, sql.c_str());
    sqlite3_bind_int(q.s, 1, item);
    if (statement_id >= 0) sqlite3_bind_int(q.s, 2, statement_id);
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(runtime_row(q.s));
    return out;
}

std::vector<PlanSnapshot> File::plan_snapshots(int item) const {
    std::vector<PlanSnapshot> out;
    Stmt q(impl_->db, (std::string(kSnapshotColumns) +
                       " FROM plan_snapshots WHERE item_id = ? ORDER BY snapshot_idx").c_str());
    sqlite3_bind_int(q.s, 1, item);
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(snapshot_row(q.s));
    return out;
}

std::string File::plan_snapshot_xml(int64_t snapshot_id) const {
    sqlite3_stmt* s = impl_->get_snap_xml.s;
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, snapshot_id);
    if (sqlite3_step(s) != SQLITE_ROW) return {};
    const void* blob = sqlite3_column_blob(s, 0);
    int blob_size = sqlite3_column_bytes(s, 0);
    return deflate_decompress(std::string_view(
        static_cast<const char*>(blob), static_cast<size_t>(blob_size)));
}

std::vector<TraceEvent> File::trace_events(int item, int statement_id) const {
    std::vector<TraceEvent> out;
    std::string sql = std::string(kTraceStreamColumns) + " FROM trace_streams WHERE item_id = ?";
    if (statement_id >= 0) sql += " AND statement_id = ?";
    // ORDER BY (statement_id, stream_id) so chunks for the same
    // statement come back in insertion order - preserves chronology
    // for the live-capture append pattern.
    sql += " ORDER BY statement_id, stream_id";
    Stmt q(impl_->db, sql.c_str());
    sqlite3_bind_int(q.s, 1, item);
    if (statement_id >= 0) sqlite3_bind_int(q.s, 2, statement_id);
    while (sqlite3_step(q.s) == SQLITE_ROW) append_trace_stream(q.s, item, out);
    return out;
}

std::vector<WaitAggregate> File::waits(int item, int statement_id) const {
    std::vector<WaitAggregate> out;
    std::string sql = std::string(kWaitColumns) + " FROM waits WHERE item_id = ?";
    if (statement_id >= 0) sql += " AND statement_id = ?";
    sql += " ORDER BY duration_ms DESC";
    Stmt q(impl_->db, sql.c_str());
    sqlite3_bind_int(q.s, 1, item);
    if (statement_id >= 0) sqlite3_bind_int(q.s, 2, statement_id);
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(wait_row(q.s));
    return out;
}

AppendedRows File::read_appended(int item, const ReadCursor& after) const {
    // One read transaction: every list sees the same committed writes.
    // Inside a caller's transaction the reads are already consistent.
    struct ReadSnapshot {
        sqlite3* db;
        bool own;
        explicit ReadSnapshot(sqlite3* d) : db(d), own(sqlite3_get_autocommit(d) != 0) {
            if (own && sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
                throw Error(std::string("begin read: ") + sqlite3_errmsg(db));
        }
        ~ReadSnapshot() { if (own) sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr); }
        ReadSnapshot(const ReadSnapshot&) = delete;
        ReadSnapshot& operator=(const ReadSnapshot&) = delete;
    } snapshot(impl_->db);

    AppendedRows out;
    out.cursor = after;
    // Rows of `item` past `from`; the select list ends with the rowid.
    const auto newer = [&](const std::string& columns, const char* table, const char* order,
                           int64_t from, int64_t& last, const auto& each) {
        const std::string sql = columns + ", rowid FROM " + table +
                                " WHERE item_id = ? AND rowid > ? ORDER BY " + order;
        Stmt q(impl_->db, sql.c_str());
        sqlite3_bind_int(q.s, 1, item);
        sqlite3_bind_int64(q.s, 2, from);
        const int rowid = sqlite3_column_count(q.s) - 1;
        int step;
        while ((step = sqlite3_step(q.s)) == SQLITE_ROW) {
            each(q.s);
            last = std::max<int64_t>(last, sqlite3_column_int64(q.s, rowid));
        }
        if (step != SQLITE_DONE)
            throw Error(std::string("read ") + table + ": " + sqlite3_errmsg(impl_->db));
    };
    newer(statement_columns(impl_->added_projection.at("statements")), "statements",
          "statement_id", after.statements, out.cursor.statements,
          [&](sqlite3_stmt* s) { out.statements.push_back(statement_row(s)); });
    newer(runtime_columns(impl_->added_projection.at("runtime")), "runtime",
          "ts_us, node_id", after.runtime, out.cursor.runtime,
          [&](sqlite3_stmt* s) { out.runtime.push_back(runtime_row(s)); });
    newer(kSnapshotColumns, "plan_snapshots", "snapshot_idx", after.plan_snapshots,
          out.cursor.plan_snapshots,
          [&](sqlite3_stmt* s) { out.plan_snapshots.push_back(snapshot_row(s)); });
    newer(kTraceStreamColumns, "trace_streams", "statement_id, stream_id", after.trace_streams,
          out.cursor.trace_streams,
          [&](sqlite3_stmt* s) { append_trace_stream(s, item, out.trace_events); });
    newer(kWaitColumns, "waits", "rowid", after.waits, out.cursor.waits,
          [&](sqlite3_stmt* s) { out.waits.push_back(wait_row(s)); });
    return out;
}

std::vector<std::pair<int64_t, std::string>> File::object_names() const {
    std::vector<std::pair<int64_t, std::string>> out;
    Stmt q(impl_->db, "SELECT object_id, name FROM objects");
    while (sqlite3_step(q.s) == SQLITE_ROW) {
        int64_t id = sqlite3_column_int64(q.s, 0);
        std::string n = col_text(q.s, 1);
        if (id != 0 && !n.empty()) out.emplace_back(id, std::move(n));
    }
    return out;
}

std::vector<File::ResultSetData> File::result_sets(
        int item, int statement_id) const {
    std::vector<ResultSetData> out;
    std::string sql =
        "SELECT statement_id, set_idx, column_count, row_count, "
        "columns_blob, rows_blob "
        "FROM statement_results WHERE item_id = ?";
    if (statement_id >= 0) sql += " AND statement_id = ?";
    sql += " ORDER BY statement_id, set_idx";
    Stmt q(impl_->db, sql.c_str());
    sqlite3_bind_int(q.s, 1, item);
    if (statement_id >= 0) sqlite3_bind_int(q.s, 2, statement_id);
    while (sqlite3_step(q.s) == SQLITE_ROW) {
        ResultSetData rs;
        rs.item         = item;
        rs.statement_id = sqlite3_column_int(q.s, 0);
        rs.set_idx      = sqlite3_column_int(q.s, 1);
        rs.column_count = sqlite3_column_int(q.s, 2);
        rs.row_count    = sqlite3_column_int(q.s, 3);
        const void* cb  = sqlite3_column_blob(q.s, 4);
        int cb_n        = sqlite3_column_bytes(q.s, 4);
        const void* rb  = sqlite3_column_blob(q.s, 5);
        int rb_n        = sqlite3_column_bytes(q.s, 5);

        // Columns blob - never compressed; small.
        if (cb && cb_n > 0) {
            const unsigned char* p = static_cast<const unsigned char*>(cb);
            size_t pos = 0;
            rs.column_names.reserve(rs.column_count);
            for (int c = 0; c < rs.column_count; ++c) {
                std::string name;
                if (!read_lp_string(p, static_cast<size_t>(cb_n), pos, name))
                    break;
                rs.column_names.push_back(std::move(name));
            }
        }

        std::string raw;
        if (rb && rb_n > 0) {
            raw = deflate_decompress(std::string_view(
                static_cast<const char*>(rb), static_cast<size_t>(rb_n)));
        }
        const size_t total_cells = static_cast<size_t>(rs.row_count) *
                                    static_cast<size_t>(rs.column_count);
        rs.rows.reserve(total_cells);
        if (!raw.empty()) {
            const unsigned char* p =
                reinterpret_cast<const unsigned char*>(raw.data());
            size_t pos = 0;
            for (size_t i = 0; i < total_cells; ++i) {
                std::string cell;
                if (!read_lp_string(p, raw.size(), pos, cell)) break;
                rs.rows.push_back(std::move(cell));
            }
        }
        out.push_back(std::move(rs));
    }
    return out;
}

std::string File::meta(const std::string& key) const {
    sqlite3_stmt* s = impl_->get_meta.s;
    sqlite3_reset(s);
    sqlite3_bind_text(s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) == SQLITE_ROW) {
        return col_text(s, 0);
    }
    return {};
}

void File::set_meta(const std::string& key, const std::string& value) {
    sqlite3_stmt* s = impl_->set_meta.s;
    sqlite3_reset(s);
    sqlite3_bind_text(s, 1, key.c_str(),   -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) != SQLITE_DONE) {
        throw Error(std::string("set_meta: ") + sqlite3_errmsg(impl_->db));
    }
}

}  // namespace osession
