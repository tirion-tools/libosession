// SPDX-License-Identifier: MIT
// Round-trip: write a small osession, read it back, verify everything.

#include "osession/osession.hpp"

#include <miniz.h>
#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

namespace {

template <class F>
bool rejects(F&& f) {
    try { f(); } catch (const osession::Error&) { return true; }
    return false;
}

void sql(const std::filesystem::path& path, const char* statement) {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db, statement, nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(db) == SQLITE_OK);
}

std::string query(const std::filesystem::path& path, const char* statement) {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* s = nullptr;
    CHECK(sqlite3_prepare_v2(db, statement, -1, &s, nullptr) == SQLITE_OK);
    std::string value;
    if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0))
        value = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
    sqlite3_finalize(s);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    return value;
}

// ── Oracle: the plan-shape normalizer and hash every released writer used
// before add_plan took raw XML (Calliper's pesession converter and live
// sink, byte-identical copies). Kept verbatim here only to prove that
// add_plan's dedup key did not change.
std::string oracle_strip_element(std::string_view xml, std::string_view tag) {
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
std::string oracle_blank_attr(std::string_view xml, std::string_view name) {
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
std::string oracle_normalize_plan_xml(std::string_view xml) {
    std::string s = oracle_strip_element(xml, "RunTimeInformation");
    s = oracle_strip_element(s, "QueryTimeStats");
    s = oracle_strip_element(s, "WaitStats");
    s = oracle_strip_element(s, "MemoryGrantInfo");
    s = oracle_blank_attr(s, "StatementId");
    s = oracle_blank_attr(s, "StatementCompId");
    s = oracle_blank_attr(s, "RetrievedFromCache");
    s = oracle_blank_attr(s, "ParameterRuntimeValue");
    s = oracle_blank_attr(s, "CompileTime");
    s = oracle_blank_attr(s, "CompileCPU");
    return s;
}
std::string oracle_plan_hash(std::string_view normalized) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : normalized) { h ^= c; h *= 1099511628211ULL; }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

// add_plan(raw) stores exactly the hash and size the old callers produced
// with normalize_plan_xml + add_plan, so new captures dedup against files
// written by every earlier release.
void plan_hash_compatibility() {
    const auto path = std::filesystem::temp_directory_path() / "osession_plan_hash.osession";
    std::filesystem::remove(path);
    const std::string actual =
        "<?xml version=\"1.0\" encoding=\"utf-16\"?>\n"
        "<ShowPlanXML xmlns=\"http://schemas.microsoft.com/sqlserver/2004/07/showplan\" Version=\"1.564\" Build=\"16.0.4105.2\">"
        "<BatchSequence><Batch><Statements>"
        "<StmtSimple StatementText=\"SELECT * FROM t WHERE id = @p\" StatementId=\"1\" StatementCompId=\"3\" "
        "StatementType=\"SELECT\" RetrievedFromCache=\"true\" StatementSubTreeCost=\"0.0032831\">"
        "<QueryPlan DegreeOfParallelism=\"1\" CachedPlanSize=\"16\" CompileTime=\"1\" CompileCPU=\"1\" CompileMemory=\"120\">"
        "<MemoryGrantInfo SerialRequiredMemory=\"0\" SerialDesiredMemory=\"0\" GrantedMemory=\"0\" MaxUsedMemory=\"0\" />"
        "<WaitStats><Wait WaitType=\"PAGEIOLATCH_SH\" WaitTimeMs=\"4\" WaitCount=\"1\" /></WaitStats>"
        "<QueryTimeStats CpuTime=\"2\" ElapsedTime=\"6\" />"
        "<RelOp NodeId=\"0\" PhysicalOp=\"Clustered Index Seek\" LogicalOp=\"Clustered Index Seek\">"
        "<RunTimeInformation>\r\n\t<RunTimeCountersPerThread Thread=\"0\" ActualRows=\"1\" ActualExecutions=\"1\" />"
        "</RunTimeInformation><IndexScan/></RelOp>"
        "<ParameterList><ColumnReference Column=\"@p\" ParameterDataType=\"int\" "
        "ParameterCompiledValue=\"(1)\" ParameterRuntimeValue=\"(42)\" /></ParameterList>"
        "</QueryPlan></StmtSimple></Statements></Batch></BatchSequence></ShowPlanXML>";
    std::string second_run = actual;
    second_run.replace(second_run.find("ActualRows=\"1\""), 14, "ActualRows=\"9\"");
    second_run.replace(second_run.find("(42)"), 4, "(77)");
    second_run.replace(second_run.find("StatementId=\"1\""), 15, "StatementId=\"8\"");
    const std::vector<std::string> plans = {
        actual,
        second_run,
        // Estimated plan: nothing to strip.
        "<ShowPlanXML><StmtSimple StatementText=\"SELECT 1\"/></ShowPlanXML>",
        // Look-alike names stay; self-closing and tab-separated forms strip.
        "<ShowPlanXML><WaitStatsSummary a=\"1\"/><RunTimeInformation/>"
        "<QueryTimeStats\tCpuTime=\"1\"/><X xStatementId=\"5\" ParentStatementId=\"6\"/></ShowPlanXML>",
        // Malformed / truncated input is hashed as the old rule left it.
        "<ShowPlanXML><RunTimeInformation><Unclosed",
        "<ShowPlanXML StatementId=\"7",
        "",
    };
    {
        auto f = osession::File::create(path.string());
        std::vector<int64_t> ids;
        for (const auto& xml : plans) ids.push_back(f.add_plan(xml));
        CHECK(ids[0] == ids[1]);  // Same shape, different execution.
        CHECK(ids[0] != ids[2]);
    }
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* s = nullptr;
    CHECK(sqlite3_prepare_v2(db, "SELECT uncompressed_size FROM plans WHERE plan_hash = ?",
                             -1, &s, nullptr) == SQLITE_OK);
    for (const auto& xml : plans) {
        const std::string normalized = oracle_normalize_plan_xml(xml);
        const std::string hash = oracle_plan_hash(normalized);
        sqlite3_reset(s);
        sqlite3_bind_text(s, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        CHECK(sqlite3_step(s) == SQLITE_ROW);
        CHECK(sqlite3_column_int64(s, 0) == static_cast<int64_t>(normalized.size()));
    }
    sqlite3_finalize(s);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    // A plan id from a file written with the old callers is found again.
    {
        auto f = osession::File::open_migrated(path.string());
        CHECK(f.add_plan(second_run) == f.add_plan(actual));
    }
    CHECK(query(path, "SELECT COUNT(*) FROM plans") == std::to_string(plans.size() - 1));
    std::filesystem::remove(path);
}

// Opens refuse formats this build does not understand, without touching them.
void format_version_gate() {
    CHECK(osession::is_supported_format_version("1"));
    CHECK(osession::is_supported_format_version(std::to_string(osession::kFormatVersion)));
    for (const std::string bad : {"", "0", "06", "+6", "6.1", "abc", "x6"})
        CHECK(!osession::is_supported_format_version(bad));
    CHECK(!osession::is_supported_format_version(std::to_string(osession::kFormatVersion + 1)));
    const auto path = std::filesystem::temp_directory_path() / "osession_newer_format.osession";
    std::filesystem::remove(path);
    { auto f = osession::File::create(path.string()); }
    const std::string newer = std::to_string(osession::kFormatVersion + 1);
    sql(path, ("UPDATE meta SET value='" + newer + "' WHERE key='format_version';"
               "ALTER TABLE statements DROP COLUMN trace_id;").c_str());
    CHECK(rejects([&] { osession::File::open_read(path.string()); }));
    CHECK(rejects([&] { osession::File::open_migrated(path.string()); }));
    CHECK(rejects([&] { osession::update_meta(path.string(), "filters", std::string("{}")); }));
    CHECK(query(path, "SELECT value FROM meta WHERE key='format_version'") == newer);
    CHECK(query(path, "SELECT COUNT(*) FROM pragma_table_info('statements') WHERE name='trace_id'") == "0");
    CHECK(query(path, "SELECT COUNT(*) FROM meta WHERE key='filters'") == "0");
    sql(path, "UPDATE meta SET value='six' WHERE key='format_version'");
    CHECK(rejects([&] { osession::File::open_read(path.string()); }));
    // Files from before format stamping carry no row and stay readable.
    sql(path, "DELETE FROM meta WHERE key='format_version'");
    CHECK(osession::File::open_read(path.string()).items().empty());
    // A new session is never created over an existing database.
    CHECK(rejects([&] { osession::File::create(path.string()); }));
    CHECK(query(path, "SELECT COUNT(*) FROM meta WHERE key='format_version'") == "0");
    std::filesystem::remove(path);
}

// update_meta edits one row of an older file in place: no migration, no stamp.
void meta_update_keeps_format() {
    const auto path = std::filesystem::temp_directory_path() / "osession_update_meta.osession";
    std::filesystem::remove(path);
    { auto f = osession::File::create(path.string()); f.checkpoint(); }
    sql(path, "UPDATE meta SET value='3' WHERE key='format_version';"
              "ALTER TABLE items DROP COLUMN comments;");
    osession::update_meta(path.string(), "filters", std::string("{\"a\":1}"));
    CHECK(osession::File::open_read(path.string()).meta("filters") == "{\"a\":1}");
    osession::update_meta(path.string(), "filters", std::nullopt);
    CHECK(query(path, "SELECT COUNT(*) FROM meta WHERE key='filters'") == "0");
    CHECK(query(path, "SELECT value FROM meta WHERE key='format_version'") == "3");
    CHECK(query(path, "SELECT COUNT(*) FROM pragma_table_info('items') WHERE name='comments'") == "0");
    CHECK(rejects([&] { osession::update_meta((path.string() + ".missing"), "k", std::string("v")); }));
    CHECK(!std::filesystem::exists(path.string() + ".missing"));
    std::filesystem::remove(path);
}

// Index metadata read after a capture was saved goes into the saved file in
// place: the item keeps its other fields, the file stays out of WAL mode, a
// reader holding the file only delays the write, and a missing item is an
// error.
void index_analysis_update_in_place() {
    const auto path = std::filesystem::temp_directory_path() / "osession_update_index.osession";
    std::filesystem::remove(path);
    {
        auto f = osession::File::create(path.string());
        osession::ItemMeta item;
        item.file_number = 1;
        item.instance = "server";
        item.batch_text = "SELECT 1";
        f.add_item(item);
        f.checkpoint();
    }
    {
        const auto reader = osession::File::open_read(path.string());  // open meanwhile
        CHECK(reader.items().size() == 1);
        osession::update_index_analysis(path.string(), 1, std::string("gz\0data", 7));
    }
    const auto items = osession::File::open_read(path.string()).items();
    CHECK(items.size() == 1 && items[0].index_analyzer_gz == std::string("gz\0data", 7));
    CHECK(items[0].instance == "server" && items[0].batch_text == "SELECT 1");
    CHECK(query(path, "PRAGMA journal_mode") == "delete");
    CHECK(!std::filesystem::exists(path.string() + "-wal"));
    CHECK(rejects([&] { osession::update_index_analysis(path.string(), 2, "gz"); }));
    std::filesystem::remove(path);
}

std::string deflate(const std::string& raw) {
    size_t n = 0;
    void* c = tdefl_compress_mem_to_heap(raw.data(), raw.size(), &n, TDEFL_DEFAULT_MAX_PROBES);
    CHECK(c != nullptr);
    std::string out(static_cast<char*>(c), n);
    mz_free(c);
    return out;
}

// Unknown, truncated or inconsistent trace blobs fail the read; no partial
// event list is ever returned.
void trace_blob_rejection() {
    osession::TraceEvent event;
    event.username = "u";
    event.trace_id = 4;
    const std::string two = osession::encode_trace_blob({event, event});
    CHECK(osession::decode_trace_blob(two, 2).size() == 2);
    const std::vector<std::pair<std::string, int64_t>> bad = {
        {"OEV5" + two.substr(4), 2},                     // newer layout
        {"OEV" + two.substr(4), 2},                      // magic without a version
        {two.substr(0, two.size() - 10), 2},              // truncated last record
        {two + "x", 2},                                   // trailing data
        {two, 1},                                         // count too small
        {two, 3},                                         // count too large
        {two, -1},
        {std::string(116 * 2 + 1, '\0'), 2},             // v1 records + stray byte
        {std::string(116 * 2, '\0'), 1},                 // v1 count mismatch
    };
    for (const auto& [raw, count] : bad)
        CHECK(rejects([&] { osession::decode_trace_blob(raw, count); }));
    CHECK(osession::decode_trace_blob(std::string(116 * 2, '\0'), 2).size() == 2);

    const auto path = std::filesystem::temp_directory_path() / "osession_bad_trace.osession";
    for (const auto& [raw, count] : bad) {
        std::filesystem::remove(path);
        {
            auto f = osession::File::create(path.string());
            f.add_trace_events(1, 1, {event});
            f.add_trace_events(1, 2, {event});
        }
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
        sqlite3_stmt* s = nullptr;
        CHECK(sqlite3_prepare_v2(db, "UPDATE trace_streams SET events_blob = ?, event_count = ? "
                                     "WHERE statement_id = 2", -1, &s, nullptr) == SQLITE_OK);
        const std::string compressed = deflate(raw);
        sqlite3_bind_blob(s, 1, compressed.data(), static_cast<int>(compressed.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 2, count);
        CHECK(sqlite3_step(s) == SQLITE_DONE);
        sqlite3_finalize(s);
        CHECK(sqlite3_close(db) == SQLITE_OK);
        const auto f = osession::File::open_read(path.string());
        CHECK(f.trace_events(1, 1).size() == 1);  // Other statements stay readable.
        CHECK(rejects([&] { f.trace_events(1); }));
        CHECK(rejects([&] { f.trace_events(1, 2); }));
    }
    std::filesystem::remove(path);
}

// Lookup-table writers report SQLite failures like every other writer.
void lookup_writers_report_failures() {
    const auto path = std::filesystem::temp_directory_path() / "osession_lookup_writers.osession";
    std::filesystem::remove(path);
    { auto f = osession::File::create(path.string()); }
    {
        auto f = osession::File::open_read(path.string());
        CHECK(rejects([&] { f.add_object_name(7, "dbo.p"); }));
        CHECK(rejects([&] { f.add_procedure_definition(7, "CREATE PROCEDURE dbo.p AS SELECT 1"); }));
    }
    sql(path, "DROP TABLE procedure_definitions");
    {
        auto f = osession::File::open_read(path.string());
        CHECK(rejects([&] { f.add_procedure_definition(7, "CREATE PROCEDURE dbo.p AS SELECT 1"); }));
    }
    std::filesystem::remove(path);
}

// A reader following a file another connection is writing gets each row
// once: new rows, and a statement rewritten for its statement_id (even the
// last-written one) as a replacement. Other items' rows never appear.
void appended_rows_follow_a_writer() {
    const auto path = std::filesystem::temp_directory_path() / "osession_appended.osession";
    std::filesystem::remove(path);
    auto writer = osession::File::create(path.string());
    const auto statement = [](int item, int id, const char* text) {
        osession::Statement st;
        st.item = item;
        st.statement_id = id;
        st.text = text;
        return st;
    };
    const auto event = [](int64_t cpu) {
        osession::TraceEvent e;
        e.cpu_us = cpu;
        return e;
    };
    const auto write = [&](int item, int id, const char* text, int64_t cpu) {
        writer.begin_transaction();
        writer.add_statement(statement(item, id, text));
        osession::RuntimeSample sample;
        sample.item = item;
        sample.statement_id = id;
        sample.cpu_us = cpu;
        writer.add_runtime(sample);
        writer.add_trace_events(item, id, {event(cpu)});
        writer.add_wait({item, -1, "CXPACKET", cpu, 0});
        osession::PlanSnapshot snapshot;
        snapshot.item = item;
        snapshot.snapshot_idx = id;
        const std::string xml = "<ShowPlanXML>" + std::string(text) + "</ShowPlanXML>";
        snapshot.plan_id = writer.add_plan(xml);
        writer.add_plan_snapshot(snapshot, xml);
        writer.commit();
    };
    for (const int item : {1, 2}) {
        osession::ItemMeta meta;
        meta.file_number = item;
        writer.add_item(meta);
    }
    write(1, 10, "SELECT 10", 100);
    write(2, 20, "SELECT 20", 200);
    write(1, 11, "SELECT 11", 110);

    const auto reader = osession::File::open_read(path.string());
    const auto first = reader.read_appended(1, {});
    CHECK(first.statements.size() == 2 && first.statements[0].text == "SELECT 10" &&
          first.statements[1].text == "SELECT 11");
    CHECK(first.runtime.size() == 2 && first.trace_events.size() == 2);
    CHECK(first.trace_events[0].statement_id == 10 && first.trace_events[1].cpu_us == 110);
    CHECK(first.waits.size() == 2 && first.waits[1].duration_ms == 110);
    CHECK(first.plan_snapshots.size() == 2 && first.plan_snapshots[1].snapshot_idx == 11);
    CHECK(reader.read_appended(1, first.cursor).statements.empty());

    // Rewrite the last-written statement, then add one more row of each.
    writer.add_statement(statement(1, 11, "SELECT 11 completed"));
    write(1, 12, "SELECT 12", 120);
    const auto second = reader.read_appended(1, first.cursor);
    CHECK(second.statements.size() == 2);
    CHECK(second.statements[0].statement_id == 11 && second.statements[0].text == "SELECT 11 completed");
    CHECK(second.statements[1].statement_id == 12);
    CHECK(second.runtime.size() == 1 && second.runtime[0].cpu_us == 120);
    CHECK(second.trace_events.size() == 1 && second.trace_events[0].statement_id == 12);
    CHECK(second.waits.size() == 1 && second.waits[0].duration_ms == 120);
    CHECK(second.plan_snapshots.size() == 1 && second.plan_snapshots[0].snapshot_idx == 12);
    const auto third = reader.read_appended(1, second.cursor);
    CHECK(third.statements.empty() && third.runtime.empty() && third.trace_events.empty() &&
          third.waits.empty() && third.plan_snapshots.empty());
    CHECK(reader.read_appended(2, {}).statements.size() == 1);
    std::filesystem::remove(path);
    std::filesystem::remove(path.string() + "-wal");
    std::filesystem::remove(path.string() + "-shm");
}

}  // namespace

int main() {
    constexpr uint64_t utc_start = (uint64_t(1) << 62) | 637000000000000000ULL;
    constexpr uint64_t utc_end = utc_start + 2000000;
    constexpr uint64_t captured_start = (uint64_t(2) << 62) | 637000198000000000ULL;
    constexpr uint64_t captured_end = (uint64_t(3) << 62) | 637000198002000000ULL;
    const std::string procedure_definition =
        "CREATE PROCEDURE dbo.test AS\nSELECT 1;";
    auto path = std::filesystem::temp_directory_path() / "osession_test.osession";
    std::filesystem::remove(path);

    // ── Write
    {
        auto f = osession::File::create(path.string());
        f.set_meta("source_pesession", "/tmp/test.pesession");

        f.begin_transaction();

        const std::string xml_a =
            "<ShowPlanXML>plan A: select * from t</ShowPlanXML>";
        const std::string xml_b =
            "<ShowPlanXML>plan B: select * from u</ShowPlanXML>";
        int64_t pa1 = f.add_plan(xml_a);
        int64_t pa2 = f.add_plan(xml_a);   // duplicate - should return same id
        int64_t pb  = f.add_plan(xml_b);
        CHECK(pa1 == pa2);
        CHECK(pa1 != pb);

        osession::ItemMeta m;
        m.file_number = 1;
        m.instance = "PRODSQL";
        m.database = "AdventureWorks";
        m.login = "user1";
        m.plan_type = 'A';
        m.actual_rows = 12345;
        m.total_time = "00:01:23";
        f.add_item(m);

        osession::Statement s;
        s.item = 1;
        s.statement_id = 1;
        s.text = "SELECT * FROM t";
        s.plan_id = pa1;
        s.plan_hash = "abc123";
        s.trace_id = 9001;
        s.handle_sequence_id = 17;
        s.snapshot_idx = 1;
        s.plan_statement_index = 2;
        s.parent_statement_id = 8;
        f.add_statement(s);

        osession::RuntimeSample r;
        r.item = 1;
        r.statement_id = 1;
        r.node_id = 0;
        r.cpu_us = 1500;
        r.elapsed_us = 4200;
        r.reads = 800;
        r.writes = 2;
        r.row_count = 9876;
        f.add_runtime(r);

        osession::WaitAggregate w;
        w.item = 1;
        w.statement_id = 1;
        w.wait_type = "CXPACKET";
        w.duration_ms = 555;
        w.signal_ms = 33;
        f.add_wait(w);

        // Lossless additions: capture two snapshots of plan A so we can
        // verify dedup-on-shape coexists with byte-exact reconstruction.
        const std::string snap_xml_1 =
            "<ShowPlanXML><RunTime cpu=\"100\"/>plan A: select * from t"
            "</ShowPlanXML>";
        const std::string snap_xml_2 =
            "<ShowPlanXML><RunTime cpu=\"250\"/>plan A: select * from t"
            "</ShowPlanXML>";
        osession::PlanSnapshot snap;
        snap.item = 1;
        snap.snapshot_idx = 0;
        snap.plan_id = pa1;
        int64_t snap_id_1 = f.add_plan_snapshot(snap, snap_xml_1);
        snap.snapshot_idx = 1;
        int64_t snap_id_2 = f.add_plan_snapshot(snap, snap_xml_2);
        CHECK(snap_id_1 != snap_id_2);

        // Two trace events for the same statement, batched into one
        // deflated blob in trace_streams. The second event leaves the
        // v2 identity fields empty so we exercise the empty-string
        // path through the length-prefixed serializer too.
        std::vector<osession::TraceEvent> evs;
        {
            osession::TraceEvent ev;
            ev.trace_pos = 0;
            ev.cpu_us = 100;
            ev.elapsed_us = 200;
            ev.reads = 10;
            ev.row_count = 1;
            ev.username        = "CORP\\arun";
            ev.client_hostname = "WS-ARUN01";
            ev.client_app_name = "SSMS 19.3";
            ev.node_name       = "NODE-A";
            ev.session_id      = 87;
            ev.trace_id = 9001;
            ev.handle_sequence_id = 17;
            ev.request_id = 4;
            ev.trace_server_id = 3;
            ev.offset_end_bytes = 140;
            ev.start_dt_raw = utc_start;
            ev.end_dt_raw = utc_end;
            ev.captured_start_dt_raw = captured_start;
            ev.captured_end_dt_raw = captured_end;
            evs.push_back(ev);
            ev = {};
            ev.trace_pos = 1;
            ev.cpu_us = 150;
            ev.elapsed_us = 300;
            ev.reads = 20;
            ev.row_count = 1;
            ev.start_dt_raw = utc_start + 10000000;
            ev.end_dt_raw = utc_end + 10000000;
            evs.push_back(ev);
        }
        f.add_trace_events(1, 1, evs);

        f.commit();
    }

    // ── Read
    {
        const auto f = osession::File::open_read(path.string());
        CHECK(f.meta("format_version") == std::to_string(osession::kFormatVersion));
        CHECK(f.meta("source_pesession") == "/tmp/test.pesession");

        auto items = f.items();
        CHECK(items.size() == 1);
        CHECK(items[0].file_number == 1);
        CHECK(items[0].instance == "PRODSQL");
        CHECK(items[0].plan_type == 'A');
        CHECK(items[0].actual_rows == 12345);

        auto stmts = f.statements(1);
        CHECK(stmts.size() == 1);
        CHECK(stmts[0].statement_id == 1);
        CHECK(stmts[0].text == "SELECT * FROM t");
        CHECK(stmts[0].plan_id > 0);
        CHECK(stmts[0].trace_id == 9001);
        CHECK(stmts[0].handle_sequence_id == 17);
        CHECK(stmts[0].snapshot_idx == 1);
        CHECK(stmts[0].plan_statement_index == 2);
        CHECK(stmts[0].parent_statement_id == 8);

        auto rt = f.runtime(1, 1);
        CHECK(rt.size() == 1);
        CHECK(rt[0].cpu_us == 1500);
        CHECK(rt[0].row_count == 9876);

        auto ws = f.waits(1, 1);
        CHECK(ws.size() == 1);
        CHECK(ws[0].wait_type == "CXPACKET");
        CHECK(ws[0].duration_ms == 555);

        auto snaps = f.plan_snapshots(1);
        CHECK(snaps.size() == 2);
        CHECK(snaps[0].snapshot_idx == 0);
        CHECK(snaps[1].snapshot_idx == 1);
        std::string s1 = f.plan_snapshot_xml(snaps[0].snapshot_id);
        std::string s2 = f.plan_snapshot_xml(snaps[1].snapshot_id);
        CHECK(s1 ==
              "<ShowPlanXML><RunTime cpu=\"100\"/>plan A: select * from t"
              "</ShowPlanXML>");
        CHECK(s2 ==
              "<ShowPlanXML><RunTime cpu=\"250\"/>plan A: select * from t"
              "</ShowPlanXML>");

        auto events = f.trace_events(1, 1);
        CHECK(events.size() == 2);
        CHECK(events[0].trace_pos == 0);
        CHECK(events[0].cpu_us == 100);
        CHECK(events[0].username == "CORP\\arun");
        CHECK(events[0].client_hostname == "WS-ARUN01");
        CHECK(events[0].client_app_name == "SSMS 19.3");
        CHECK(events[0].node_name == "NODE-A");
        CHECK(events[0].session_id == 87);
        CHECK(events[0].trace_id == 9001);
        CHECK(events[0].handle_sequence_id == 17);
        CHECK(events[0].request_id == 4);
        CHECK(events[0].trace_server_id == 3);
        CHECK(events[0].offset_end_bytes == 140);
        CHECK(events[0].start_dt_raw == utc_start);
        CHECK(events[0].end_dt_raw == utc_end);
        CHECK(events[0].captured_start_dt_raw == captured_start);
        CHECK(events[0].captured_end_dt_raw == captured_end);
        CHECK(events[1].trace_pos == 1);
        CHECK(events[1].cpu_us == 150);
        CHECK(events[1].username.empty());
        CHECK(events[1].session_id == 0);
        CHECK(events[1].trace_id == -1);
        CHECK(events[1].handle_sequence_id == -1);
        CHECK(events[1].request_id == -1);
        CHECK(events[1].trace_server_id == -1);
        CHECK(events[1].start_dt_raw == utc_start + 10000000);
        CHECK(events[1].end_dt_raw == utc_end + 10000000);
        CHECK(events[1].captured_start_dt_raw == 0);
        CHECK(events[1].captured_end_dt_raw == 0);
    }

    // Legacy schemas and all previous event layouts remain readable with
    // unavailable captured clocks. Writable reopening migrates additively.
    for (int version : {1, 2, 3}) {
        auto v1_path = std::filesystem::temp_directory_path() /
                        "osession_test_v1compat.osession";
        std::filesystem::remove(v1_path);
        // Create a baseline file, item, and statement via the normal
        // writer. Add a single trace event so a trace_streams row
        // exists, then we'll surgically replace the blob.
        {
            auto f = osession::File::create(v1_path.string());
            f.add_procedure_definition(987654, procedure_definition);
            osession::ItemMeta m;
            m.file_number = 1;
            f.add_item(m);
            osession::Statement s;
            s.item = 1;
            s.statement_id = 1;
            s.text = "SELECT 1";
            f.add_statement(s);
            osession::TraceEvent ev;
            ev.trace_pos = 0;
            std::vector<osession::TraceEvent> evs{ev};
            f.add_trace_events(1, 1, evs);
        }
        // Build the v1 record layout by hand. Field offsets / sizes
        // mirror the kTraceRecordSizeV1 = 116 documented layout in
        // file.cpp. One event, all fields set so we can confirm they
        // come back through the deserializer.
        auto put_le32 = [](std::string& out, uint32_t v) {
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<char>(v >> (8 * i)));
        };
        auto put_le64 = [](std::string& out, uint64_t v) {
            for (int i = 0; i < 8; ++i)
                out.push_back(static_cast<char>(v >> (8 * i)));
        };
        std::string raw_v1;
        put_le32(raw_v1, 42u);                          // trace_pos
        put_le64(raw_v1, 1000u);                        // ts_us
        put_le64(raw_v1, 111u);                         // cpu_us
        put_le64(raw_v1, 222u);                         // elapsed_us
        put_le64(raw_v1, 0u);                           // udf_cpu_us
        put_le64(raw_v1, 0u);                           // udf_elapsed_us
        put_le64(raw_v1, 333u);                         // reads
        put_le64(raw_v1, 0u);                           // writes
        put_le64(raw_v1, 7u);                           // row_count
        put_le64(raw_v1, utc_start);                    // start_dt_raw
        put_le64(raw_v1, utc_end);                      // end_dt_raw
        put_le64(raw_v1, 987654u);                      // object_id
        put_le32(raw_v1, 2u);                           // nest_level
        put_le32(raw_v1, 15u);                          // line_number
        put_le64(raw_v1, 5536u);                        // offset_bytes
        put_le64(raw_v1, 5636u);                        // offset_end_bytes
        CHECK(raw_v1.size() == 116);
        if (version >= 2) {
            raw_v1.insert(0, version == 2 ? "OEV2" : "OEV3");
            put_le64(raw_v1, 87);
            for (const std::string identity : {"legacy-user", "host", "app", "node"}) {
                put_le32(raw_v1, static_cast<uint32_t>(identity.size()));
                raw_v1 += identity;
            }
        }
        if (version >= 3) {
            put_le64(raw_v1, 9001);
            put_le32(raw_v1, 17);
            put_le32(raw_v1, 4);
            put_le32(raw_v1, 3);
        }
        // Deflate the v1 record - the reader unconditionally
        // decompresses the blob, regardless of which layout it holds.
        size_t comp_size = 0;
        void* comp = tdefl_compress_mem_to_heap(
            raw_v1.data(), raw_v1.size(), &comp_size,
            TDEFL_DEFAULT_MAX_PROBES);
        CHECK(comp != nullptr);
        sqlite3* sdb = nullptr;
        CHECK(sqlite3_open(v1_path.string().c_str(), &sdb) == SQLITE_OK);
        if (version < 3) CHECK(sqlite3_exec(sdb,
            "ALTER TABLE statements RENAME TO statements_new;"
            "CREATE TABLE statements AS SELECT item_id,statement_id,text,plan_id,"
            "sql_handle_hex,plan_handle_hex,query_hash,plan_hash,parent_object_id,"
            "nest_level,object_name,line_number,source_offset FROM statements_new;"
            "DROP TABLE statements_new;",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        if (version == 3) CHECK(sqlite3_exec(sdb,
            "CREATE TABLE old_items (item_id INTEGER PRIMARY KEY, instance TEXT,"
            "database TEXT,login TEXT,created_utc TEXT,total_time TEXT,actual_rows INTEGER,"
            "plan_type TEXT,batch_text TEXT,index_analyzer_gz BLOB,auth_type TEXT,server_version TEXT);"
            "INSERT INTO old_items SELECT item_id,instance,database,login,created_utc,"
            "total_time,actual_rows,plan_type,batch_text,index_analyzer_gz,auth_type,server_version FROM items;"
            "DROP TABLE items; ALTER TABLE old_items RENAME TO items;",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        if (version == 1) CHECK(sqlite3_exec(sdb,
            "DROP TABLE procedure_definitions;",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        const std::string old_version =
            "UPDATE meta SET value='" + std::to_string(version) + "' WHERE key='format_version';";
        CHECK(sqlite3_exec(sdb, old_version.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_stmt* upd = nullptr;
        sqlite3_prepare_v2(sdb,
            "UPDATE trace_streams SET event_count = ?, events_blob = ?",
            -1, &upd, nullptr);
        sqlite3_bind_int64(upd, 1, 1);
        sqlite3_bind_blob(upd, 2, comp, static_cast<int>(comp_size),
                          SQLITE_TRANSIENT);
        CHECK(sqlite3_step(upd) == SQLITE_DONE);
        sqlite3_finalize(upd);
        sqlite3_close(sdb);
        mz_free(comp);

        {
        const auto f = osession::File::open_read(v1_path.string());
        const auto definitions = f.procedure_definitions();
        if (version == 1) {
            CHECK(definitions.empty());
        } else {
            CHECK(definitions.size() == 1);
            CHECK(definitions[0].first == 987654);
            CHECK(definitions[0].second == procedure_definition);
        }
        if (version == 3) {
            CHECK(!f.items()[0].comments.has_value());
        }
        const auto statements = f.statements(1);
        CHECK(statements.size() == 1);
        CHECK(statements[0].text == "SELECT 1");
        CHECK(statements[0].trace_id == -1);
        CHECK(statements[0].handle_sequence_id == -1);
        CHECK(statements[0].snapshot_idx == -1);
        CHECK(statements[0].plan_statement_index == -1);
        CHECK(statements[0].parent_statement_id == -1);
        auto events = f.trace_events(1, 1);
        CHECK(events.size() == 1);
        CHECK(events[0].trace_pos == 42);
        CHECK(events[0].cpu_us == 111);
        CHECK(events[0].elapsed_us == 222);
        CHECK(events[0].reads == 333);
        CHECK(events[0].row_count == 7);
        CHECK(events[0].object_id == 987654);
        CHECK(events[0].nest_level == 2);
        CHECK(events[0].line_number == 15);
        CHECK(events[0].offset_bytes == 5536);
        CHECK(events[0].offset_end_bytes == 5636);
        CHECK(events[0].trace_id == (version >= 3 ? 9001 : -1));
        CHECK(events[0].handle_sequence_id == (version >= 3 ? 17 : -1));
        CHECK(events[0].request_id == (version >= 3 ? 4 : -1));
        CHECK(events[0].trace_server_id == (version >= 3 ? 3 : -1));
        CHECK(events[0].start_dt_raw == utc_start);
        CHECK(events[0].end_dt_raw == utc_end);
        CHECK(events[0].captured_start_dt_raw == 0);
        CHECK(events[0].captured_end_dt_raw == 0);
        CHECK(events[0].username == (version == 1 ? "" : "legacy-user"));
        CHECK(events[0].client_hostname == (version == 1 ? "" : "host"));
        CHECK(events[0].client_app_name == (version == 1 ? "" : "app"));
        CHECK(events[0].node_name == (version == 1 ? "" : "node"));
        CHECK(events[0].session_id == (version == 1 ? 0 : 87));
        CHECK(f.meta("format_version") == std::to_string(version)); // Read did not migrate.
        }
        {
            auto f = osession::File::open_migrated(v1_path.string());
            f.add_procedure_definition(987654, procedure_definition);
            auto statements = f.statements(1);
            CHECK(statements[0].trace_id == -1);
            CHECK(f.trace_events(1, 1)[0].cpu_us == 111);
            statements[0].statement_id = 2;
            statements[0].trace_id = 42;
            statements[0].parent_statement_id = 1;
            f.add_statement(statements[0]);
            auto event = f.trace_events(1, 1)[0];
            event.captured_start_dt_raw = captured_start;
            event.captured_end_dt_raw = captured_end;
            f.add_trace_events(1, 2, {event});
            if (version == 3) {
                auto item = f.items()[0];
                CHECK(!item.comments.has_value());
                item.comments = "Capture notes\nSecond line: <review> & timing";
                f.add_item(item);
            }
            CHECK(f.meta("format_version") == std::to_string(osession::kFormatVersion));
        }
        {
            const auto f = osession::File::open_read(v1_path.string());
            const auto definitions = f.procedure_definitions();
            CHECK(definitions.size() == 1);
            CHECK(definitions[0].first == 987654);
            CHECK(definitions[0].second == procedure_definition);
            if (version == 3) {
                CHECK(f.items()[0].comments ==
                      std::optional<std::string>("Capture notes\nSecond line: <review> & timing"));
            }
            auto statements = f.statements(1);
            CHECK(statements.size() == 2);
            CHECK(statements[1].trace_id == 42);
            CHECK(statements[1].parent_statement_id == 1);
            const auto legacy = f.trace_events(1, 1);
            const auto current = f.trace_events(1, 2);
            CHECK(legacy.size() == 1 && current.size() == 1);
            CHECK(legacy[0].start_dt_raw == utc_start);
            CHECK(legacy[0].end_dt_raw == utc_end);
            CHECK(legacy[0].captured_start_dt_raw == 0);
            CHECK(legacy[0].captured_end_dt_raw == 0);
            CHECK(current[0].start_dt_raw == utc_start);
            CHECK(current[0].end_dt_raw == utc_end);
            CHECK(current[0].captured_start_dt_raw == captured_start);
            CHECK(current[0].captured_end_dt_raw == captured_end);
        }
        std::filesystem::remove(v1_path);
    }

    // Calliper 1.2.x decodes any trace blob whose length is a multiple of
    // 116 as fixed v1 records. Every identity-string length must avoid that
    // while the current reader still round-trips the events exactly.
    {
        auto padded_path = std::filesystem::temp_directory_path() /
                           "osession_test_trace_padding.osession";
        std::filesystem::remove(padded_path);
        constexpr int kLengths = 2 * 116;
        {
            auto f = osession::File::create(padded_path.string());
            osession::ItemMeta m;
            m.file_number = 1;
            f.add_item(m);
            for (int length = 0; length < kLengths; ++length) {
                osession::TraceEvent ev;
                ev.trace_pos = length;
                ev.cpu_us = 1000 + length;
                ev.username = std::string(static_cast<size_t>(length), 'u');
                ev.trace_id = 5000 + length;
                ev.request_id = 3;
                ev.captured_end_dt_raw = captured_end;
                // Two events per blob exercise a multi-record stream too.
                f.add_trace_events(1, length, {ev, ev});
            }
        }
        sqlite3* sdb = nullptr;
        CHECK(sqlite3_open(padded_path.string().c_str(), &sdb) == SQLITE_OK);
        sqlite3_stmt* q = nullptr;
        CHECK(sqlite3_prepare_v2(sdb, "SELECT events_blob FROM trace_streams",
                                 -1, &q, nullptr) == SQLITE_OK);
        int blobs = 0;
        bool hit_padding = false;
        while (sqlite3_step(q) == SQLITE_ROW) {
            size_t raw_size = 0;
            void* raw = tinfl_decompress_mem_to_heap(sqlite3_column_blob(q, 0),
                static_cast<size_t>(sqlite3_column_bytes(q, 0)), &raw_size, 0);
            CHECK(raw != nullptr);
            CHECK(raw_size % 116 != 0);
            if (static_cast<const char*>(raw)[raw_size - 1] == '\0' && (raw_size - 1) % 116 == 0)
                hit_padding = true;
            mz_free(raw);
            ++blobs;
        }
        sqlite3_finalize(q);
        sqlite3_close(sdb);
        CHECK(blobs == kLengths && hit_padding);
        {
            const auto f = osession::File::open_read(padded_path.string());
            const auto events = f.trace_events(1);
            CHECK(events.size() == 2 * static_cast<size_t>(kLengths));
            for (size_t i = 0; i < events.size(); ++i) {
                const auto& ev = events[i];
                const int length = static_cast<int>(i / 2);
                CHECK(ev.statement_id == length && ev.trace_pos == length);
                CHECK(ev.cpu_us == 1000 + length && ev.trace_id == 5000 + length);
                CHECK(ev.username == std::string(static_cast<size_t>(length), 'u'));
                CHECK(ev.client_hostname.empty() && ev.node_name.empty());
                CHECK(ev.request_id == 3 && ev.captured_end_dt_raw == captured_end);
            }
        }
        std::filesystem::remove(padded_path);
    }

    // A present but malformed metadata table is not an old-schema absence.
    {
        sqlite3* sdb = nullptr;
        CHECK(sqlite3_open(path.string().c_str(), &sdb) == SQLITE_OK);
        CHECK(sqlite3_exec(sdb,
            "DROP TABLE procedure_definitions;"
            "CREATE TABLE procedure_definitions(object_id INTEGER PRIMARY KEY);",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_close(sdb) == SQLITE_OK);
        const auto f = osession::File::open_read(path.string());
        bool rejected = false;
        try {
            f.procedure_definitions();
        } catch (const osession::Error&) {
            rejected = true;
        }
        CHECK(rejected);
    }

    // A zero-row result set (e.g. SELECT TOP (0)) deflates to an empty stream;
    // it must read back as an empty set, while corrupt blobs still fail.
    {
        const auto empty_path = std::filesystem::temp_directory_path() /
            ("osession_empty_rows_" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()) + ".osession");
        {
            auto w = osession::File::create(empty_path.string());
            osession::ItemMeta m;
            m.file_number = 1;
            w.add_item(m);
            osession::File::ResultSetData rs;
            rs.item = 1;
            rs.column_count = 2;
            rs.column_names = {"a", "b"};
            w.add_result_set(rs);
        }
        {
            const auto r = osession::File::open_read(empty_path.string());
            const auto sets = r.result_sets(1);
            CHECK(sets.size() == 1 && sets[0].row_count == 0 && sets[0].rows.empty());
            CHECK(sets[0].column_names == std::vector<std::string>({"a", "b"}));
        }
        sqlite3* sdb = nullptr;
        CHECK(sqlite3_open(empty_path.string().c_str(), &sdb) == SQLITE_OK);
        CHECK(sqlite3_exec(sdb, "UPDATE statement_results SET rows_blob = x'ffff'",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_close(sdb) == SQLITE_OK);
        bool corrupt_rejected = false;
        try {
            const auto r = osession::File::open_read(empty_path.string());
            r.result_sets(1);
        } catch (const osession::Error&) {
            corrupt_rejected = true;
        }
        CHECK(corrupt_rejected);
        std::filesystem::remove(empty_path);
    }

    // Read-only opens leave nothing beside the user's file, including for
    // paths SQLite URIs must escape; an active writer's WAL stays visible.
    {
        std::string name = "read only %41 #hash";
#ifndef _WIN32
        name += " ?query";
#endif
        const auto dir = std::filesystem::temp_directory_path() /
            (name + "-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        CHECK(std::filesystem::create_directory(dir));
        const auto db_path = dir / "capture.osession";
        const auto exists = [&](const char* suffix) {
            return std::filesystem::exists(db_path.string() + suffix);
        };
        {
            auto w = osession::File::create(db_path.string());
            w.set_meta("probe", "committed");
        }
        // The header still selects WAL: a plain read-only open would leave
        // persistent -wal/-shm files here.
        CHECK(!exists("-wal") && !exists("-shm"));
        {
            const auto r = osession::File::open_read(db_path.string());
            CHECK(r.meta("probe") == "committed");
        }
        CHECK(!exists("-wal") && !exists("-shm") && !exists("-journal"));
        {
            auto w = osession::File::open_migrated(db_path.string());
            w.set_meta("probe", "in-wal");
            CHECK(exists("-wal"));
            {
                const auto r = osession::File::open_read(db_path.string());
                CHECK(r.meta("probe") == "in-wal");  // Not yet checkpointed.
            }
            CHECK(exists("-wal"));  // The reader left the writer's files alone.
            w.set_meta("probe", "after-reader");
        }
        {
            const auto r = osession::File::open_read(db_path.string());
            CHECK(r.meta("probe") == "after-reader");
        }
        CHECK(!exists("-wal") && !exists("-shm"));
        bool missing_rejected = false;
        try {
            osession::File::open_read((dir / "missing.osession").string());
        } catch (const osession::Error&) {
            missing_rejected = true;
        }
        CHECK(missing_rejected);
        CHECK(!std::filesystem::exists(dir / "missing.osession"));
        std::filesystem::remove_all(dir);
    }

    std::filesystem::remove(path);
    plan_hash_compatibility();
    format_version_gate();
    meta_update_keeps_format();
    trace_blob_rejection();
    lookup_writers_report_failures();
    index_analysis_update_in_place();
    appended_rows_follow_a_writer();
    std::printf("osession round-trip OK\n");
    return 0;
}
