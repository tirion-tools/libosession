// SPDX-License-Identifier: MIT
// Round-trip: write a small osession, read it back, verify everything.

#include "osession/osession.hpp"

#include <miniz.h>
#include <sqlite3.h>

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
        osession::File f(path.string(), osession::File::Mode::Write);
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
        osession::File f(path.string(), osession::File::Mode::Read);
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
            osession::File f(v1_path.string(),
                              osession::File::Mode::Write);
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
        osession::File f(v1_path.string(), osession::File::Mode::Read);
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
            osession::File f(v1_path.string(), osession::File::Mode::ReadWrite);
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
            osession::File f(v1_path.string(), osession::File::Mode::Read);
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

    // A present but malformed metadata table is not an old-schema absence.
    {
        sqlite3* sdb = nullptr;
        CHECK(sqlite3_open(path.string().c_str(), &sdb) == SQLITE_OK);
        CHECK(sqlite3_exec(sdb,
            "DROP TABLE procedure_definitions;"
            "CREATE TABLE procedure_definitions(object_id INTEGER PRIMARY KEY);",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_close(sdb) == SQLITE_OK);
        osession::File f(path.string(), osession::File::Mode::Read);
        bool rejected = false;
        try {
            f.procedure_definitions();
        } catch (const osession::Error&) {
            rejected = true;
        }
        CHECK(rejected);
    }

    std::filesystem::remove(path);
    std::printf("osession round-trip OK\n");
    return 0;
}
