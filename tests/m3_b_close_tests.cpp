// FPGAAnalyzer V3.3.0 — M3-B-CLOSE Targeted Closing Tests
// Covers:
//   M3-B-CLOSE-01: Cross-file parameter override & ROM protection across ALL 12 HDL lexical
//                  equivalence forms (6 separators x named/positional), single-file, nested
//                  hierarchy, $readmemb, path alias (hardlink/symlink), fake instantiation inside
//                  string literal, real Yosys 3-step controls, and legitimate result.json updates.
//   M3-B-CLOSE-02: Authoritative stage/request/applicability/state/evidence legal combination
//                  validation with independent expected outcomes (rejecting discovery+succeeded+
//                  previous_report, discovery+reused_verified+l2_netlist_cache, inapplicable
//                  claiming succeeded, unrequested yosys claiming L2, comparison claiming cache,
//                  plus all prior F02 cases; accepting valid static, Yosys live/L2/VHDL-only,
//                  comparison, whole-project move, and same-basename swap).
//   M3-B-CLOSE-03: Real FPGACACHE6 disk cache creation/hit/protection + Rust ON Yosys L2 reuse.

#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/completeness.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/mini_json.h"
#include "core/platform_path.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        std::cout << "[M3-B-CLOSE PASS] " << msg << '\n';
    } else {
        std::cerr << "[M3-B-CLOSE FAIL] " << msg << '\n';
        ++gFailures;
    }
}

void writeTextFile(const fs::path& p, const std::string& content) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readTextFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

int runCli(const std::vector<std::string>& args, std::string& stdoutOut, std::string& stderrOut) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream out;
    std::ostringstream err;
    const int rc = cli::run(views, out, err);
    stdoutOut = out.str();
    stderrOut = err.str();
    return rc;
}

std::optional<fs::path> resolveTestYosys() {
    if (const char* envY = std::getenv("FPGA_TEST_YOSYS_PATH"); envY && *envY) {
        const fs::path p = core::pathFromUtf8(envY);
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return p;
    }
    return analysis::findYosysExecutable(std::nullopt);
}

struct ScopedCwd {
    fs::path prev;
    explicit ScopedCwd(const fs::path& next) : prev(fs::current_path()) {
        fs::current_path(next);
    }
    ~ScopedCwd() {
        std::error_code ec;
        fs::current_path(prev, ec);
    }
};

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / (prefix + "_" + std::to_string(stamp));
        fs::create_directories(dir);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// Minimal JSON serializer for mutated previous-report fixtures
void serializeJson(const core::JsonValue& v, std::ostringstream& os) {
    if (v.isNull()) { os << "null"; return; }
    if (const auto* b = v.asBool()) { os << (*b ? "true" : "false"); return; }
    if (v.isInt()) { os << *v.asInt(); return; }
    if (v.isDouble()) { os << std::get<double>(v.data); return; }
    if (const auto* s = v.asString()) {
        os << '"';
        for (unsigned char c : *s) {
            if (c == '"') os << "\\\"";
            else if (c == '\\') os << "\\\\";
            else if (c == '\n') os << "\\n";
            else if (c == '\r') os << "\\r";
            else if (c == '\t') os << "\\t";
            else os << static_cast<char>(c);
        }
        os << '"';
        return;
    }
    if (const auto* arr = v.asArray()) {
        os << '[';
        for (std::size_t i = 0; i < arr->size(); ++i) {
            if (i > 0) os << ',';
            serializeJson((*arr)[i], os);
        }
        os << ']';
        return;
    }
    if (const auto* obj = v.asObject()) {
        os << '{';
        bool first = true;
        for (const auto& [k, val] : *obj) {
            if (!first) os << ',';
            first = false;
            serializeJson(core::JsonValue(k), os);
            os << ':';
            serializeJson(val, os);
        }
        os << '}';
    }
}

std::string toJsonString(const core::JsonValue& v) {
    std::ostringstream os;
    serializeJson(v, os);
    return os.str();
}

void testClose01_SemanticEquivalenceAndRomProtection(const std::optional<fs::path>& yosysBin) {
    TempDirGuard tmp("m3b_close01");
    const fs::path base = tmp.dir;

    const std::string childSrc =
        "module child(input wire a, output wire [7:0] q);\n"
        "  parameter FILE = \"default.hex\";\n"
        "  reg [7:0] mem [0:1];\n"
        "  initial $readmemh(FILE, mem);\n"
        "  assign q = mem[a];\n"
        "endmodule\n";
    const std::string defContent = "11\n22\n";
    const std::string initContent = "AA\nBB\n";

    struct SepSpec {
        std::string name;
        std::string sep;
    };
    const std::vector<SepSpec> seps = {
        {"compact", "#("},
        {"space", "# ("},
        {"tab", "#\t("},
        {"newline", "#\n("},
        {"block_comment", "#/*foo*/("},
        {"line_comment_newline", "#//bar\n("},
    };
    const std::vector<std::pair<std::string, std::string>> styles = {
        {"named", ".FILE(\"init.hex\")"},
        {"positional", "\"init.hex\""},
    };

    // 1. All 12 semantic-equivalence combinations (pure static, strict & default, both init.hex & default.hex)
    for (const auto& sp : seps) {
        for (const auto& [stName, argBody] : styles) {
            const std::string caseId = sp.name + "_" + stName;
            const fs::path pDir = base / ("eq_" + caseId);
            fs::create_directories(pDir);
            writeTextFile(pDir / "child.v", childSrc);
            writeTextFile(pDir / "main.v",
                "module top(input wire a, output wire [7:0] q);\n"
                "  child " + sp.sep + argBody + ") u(a,q);\n"
                "endmodule\n");
            writeTextFile(pDir / "default.hex", defContent);
            writeTextFile(pDir / "init.hex", initContent);

            ScopedCwd cwd(pDir);
            for (const bool strict : {true, false}) {
                for (const auto& targetName : {"init.hex", "default.hex"}) {
                    std::vector<std::string> argv = {
                        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"
                    };
                    if (strict) argv.push_back("--require-complete-analysis");
                    argv.push_back(".");
                    argv.push_back("-o");
                    argv.push_back(targetName);
                    std::string out, err;
                    const int rc = runCli(argv, out, err);
                    const bool reasonOk = err.find("拒绝覆盖受保护文件") != std::string::npos;
                    const bool intact = (readTextFile(pDir / "init.hex") == initContent) &&
                                        (readTextFile(pDir / "default.hex") == defContent);
                    check(rc == 2 && out.empty() && reasonOk && intact,
                          "CLOSE-01 12-combo [" + caseId + "] strict=" + std::string(strict ? "1" : "0") +
                          " target=" + targetName + " rejected (rc=2, reason verified, files intact)");
                }
            }
        }
    }

    // 2. Real Yosys 3-step controls on compact, space, and block_comment (named override)
    if (yosysBin) {
        for (const auto& sp : {seps[0], seps[1], seps[4]}) {
            const fs::path pDir = base / ("yosys_" + sp.name);
            fs::create_directories(pDir);
            writeTextFile(pDir / "child.v", childSrc);
            writeTextFile(pDir / "main.v",
                "module top(input wire a, output wire [7:0] q);\n"
                "  child " + sp.sep + ".FILE(\"init.hex\")) u(a,q);\n"
                "endmodule\n");
            writeTextFile(pDir / "default.hex", defContent);

            ScopedCwd cwd(pDir);
            // Step A: missing init.hex -> Yosys fails
            {
                std::string o1, e1;
                const int rc1 = runCli({
                    "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                    "--require-complete-analysis", "--top-module", "top",
                    "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "--no-yosys-cache", "."
                }, o1, e1);
                const auto j1 = core::parseJson(o1);
                const bool yFail = j1.ok() && j1.value->field("yosysBackend") &&
                    j1.value->field("yosysBackend")->field("state") &&
                    *j1.value->field("yosysBackend")->field("state")->asString() == "failed";
                check(rc1 == 3 && yFail, "CLOSE-01 real Yosys [" + sp.name + "] missing init.hex fails synthesis");
            }
            // Step B: restore init.hex -> Yosys succeeds
            writeTextFile(pDir / "init.hex", initContent);
            {
                std::string o2, e2;
                const int rc2 = runCli({
                    "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                    "--require-complete-analysis", "--top-module", "top",
                    "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "--no-yosys-cache", "."
                }, o2, e2);
                const auto j2 = core::parseJson(o2);
                const bool yOk = j2.ok() && j2.value->field("yosysBackend") &&
                    j2.value->field("yosysBackend")->field("state") &&
                    *j2.value->field("yosysBackend")->field("state")->asString() == "succeeded";
                check(rc2 == 0 && yOk, "CLOSE-01 real Yosys [" + sp.name + "] restored init.hex succeeds synthesis");
            }
            // Step C: conflict -o init.hex with real Yosys -> exit 2, explicit reason, intact
            {
                std::string o3, e3;
                const int rc3 = runCli({
                    "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                    "--require-complete-analysis", "--top-module", "top",
                    "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "--no-yosys-cache",
                    ".", "-o", "init.hex"
                }, o3, e3);
                check(rc3 == 2 && o3.empty() && e3.find("拒绝覆盖受保护文件") != std::string::npos &&
                      readTextFile(pDir / "init.hex") == initContent,
                      "CLOSE-01 real Yosys [" + sp.name + "] conflict -o init.hex rejected (rc=2, intact)");
            }
        }
    }

    // 3. Representative cases: single-file, nested hierarchy, $readmemb, path alias (hardlink/symlink),
    //    fake instantiation inside string literal, and legitimate result.json 3-run updates.
    {
        // 3a. Single-file with block comment separator
        const fs::path pSingle = base / "single_file";
        fs::create_directories(pSingle);
        writeTextFile(pSingle / "single.hex", initContent);
        writeTextFile(pSingle / "all_in_one.v",
            childSrc +
            "module top(input wire a, output wire [7:0] q);\n"
            "  child #/*single*/(.FILE(\"single.hex\")) u(a,q);\n"
            "endmodule\n");
        ScopedCwd cwd(pSingle);
        std::string o, e;
        const int rc = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               core::pathToUtf8(pSingle / "all_in_one.v"), "-o", "single.hex"}, o, e);
        check(rc == 2 && e.find("拒绝覆盖受保护文件") != std::string::npos &&
              readTextFile(pSingle / "single.hex") == initContent,
              "CLOSE-01 single-file block-comment override protects single.hex (rc=2)");
    }
    {
        // 3b. Nested hierarchy: grand -> mid # (.P("nested.hex")) -> leaf #/*c*/(.FILE(P)) + $readmemb
        const fs::path pNest = base / "nested_hier";
        fs::create_directories(pNest);
        const std::string binData = "01010101\n10101010\n";
        writeTextFile(pNest / "nested_bits.bin", binData);
        writeTextFile(pNest / "leaf.v",
            "module leaf(input wire a, output wire [7:0] q);\n"
            "  parameter FILE = \"unused_leaf.bin\";\n"
            "  reg [7:0] mem [0:1];\n"
            "  initial $readmemb(FILE, mem);\n"
            "  assign q = mem[a];\n"
            "endmodule\n");
        writeTextFile(pNest / "mid.v",
            "module mid #(parameter P = \"unused_mid.bin\") (input wire a, output wire [7:0] q);\n"
            "  leaf #/*nested*/(.FILE(P)) u_leaf(a, q);\n"
            "endmodule\n");
        writeTextFile(pNest / "grand.v",
            "module grand(input wire a, output wire [7:0] q);\n"
            "  mid #\t(\n    \"nested_bits.bin\"\n  ) u_mid(a, q);\n"
            "endmodule\n");
        ScopedCwd cwd(pNest);
        std::string o, e;
        const int rc = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               ".", "-o", "nested_bits.bin"}, o, e);
        check(rc == 2 && e.find("拒绝覆盖受保护文件") != std::string::npos &&
              readTextFile(pNest / "nested_bits.bin") == binData,
              "CLOSE-01 nested hierarchy + $readmemb + tab/newline/comment protects nested_bits.bin (rc=2)");

        // Hardlink alias to nested_bits.bin
        const fs::path hl = base / "hl_nested_bits.bin";
        std::error_code hlEc;
        fs::create_hard_link(pNest / "nested_bits.bin", hl, hlEc);
        if (!hlEc) {
            std::string oh, eh;
            const int rch = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                    ".", "-o", core::pathToUtf8(hl)}, oh, eh);
            check(rch == 2 && eh.find("拒绝覆盖受保护文件") != std::string::npos &&
                  readTextFile(pNest / "nested_bits.bin") == binData,
                  "CLOSE-01 hardlink alias to nested_bits.bin rejected (rc=2)");
        }
#ifndef _WIN32
        const fs::path sl = base / "sl_nested_bits.bin";
        std::error_code slEc;
        fs::create_symlink(pNest / "nested_bits.bin", sl, slEc);
        if (!slEc) {
            std::string os, es;
            const int rcs = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                    ".", "-o", core::pathToUtf8(sl)}, os, es);
            check(rcs == 2 && es.find("拒绝覆盖受保护文件") != std::string::npos &&
                  readTextFile(pNest / "nested_bits.bin") == binData,
                  "CLOSE-01 symlink alias to nested_bits.bin rejected (rc=2)");
        }
#endif
    }
    {
        // 3c. Fake instantiation inside string literal MUST NOT trigger false protection, while real override DOES!
        const fs::path pStr = base / "fake_in_string";
        fs::create_directories(pStr);
        writeTextFile(pStr / "child.v", childSrc);
        writeTextFile(pStr / "real_init.hex", initContent);
        writeTextFile(pStr / "fake_in_str.json", "{\"old\":1}\n");
        writeTextFile(pStr / "main.v",
            "module top(input wire a, output wire [7:0] q);\n"
            "  localparam NOTE = \"child #(.FILE(\\\"fake_in_str.json\\\")) u_fake(a,q);\";\n"
            "  /* child #(.FILE(\"fake_in_str.json\")) u_comment(a,q); */\n"
            "  child # // line comment\n    (.FILE(\"real_init.hex\")) u(a,q);\n"
            "endmodule\n");
        ScopedCwd cwd(pStr);
        std::string oReal, eReal;
        const int rcReal = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                   ".", "-o", "real_init.hex"}, oReal, eReal);
        check(rcReal == 2 && eReal.find("拒绝覆盖受保护文件") != std::string::npos &&
              readTextFile(pStr / "real_init.hex") == initContent,
              "CLOSE-01 fake-string fixture still protects real_init.hex (rc=2)");

        std::string oFake, eFake;
        const int rcFake = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                   ".", "-o", "fake_in_str.json"}, oFake, eFake);
        check(rcFake == 0 && core::parseJson(readTextFile(pStr / "fake_in_str.json")).ok(),
              "CLOSE-01 fake instantiation in string/comment does NOT falsely block writing fake_in_str.json (rc=0)");

        // 3d. Normal result.json: create -> repeat -> edit HDL -> update reflects edit!
        std::string o1, e1, o2, e2, o3, e3;
        const int rc1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                ".", "-o", "result.json"}, o1, e1);
        const std::string r1Text = readTextFile(pStr / "result.json");
        const int rc2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                ".", "-o", "result.json"}, o2, e2);
        writeTextFile(pStr / "extra_latch.v",
            "module extra_latch(input wire en, input wire d, output reg q);\n"
            "  always @(*) if (en) q = d;\n"
            "endmodule\n");
        const int rc3 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                ".", "-o", "result.json"}, o3, e3);
        const auto j1 = core::parseJson(r1Text);
        const auto j3 = core::parseJson(readTextFile(pStr / "result.json"));
        const bool reflectedEdit = j1.ok() && j3.ok() &&
            *j3.value->field("summary")->field("filesAnalyzed")->asInt() ==
            *j1.value->field("summary")->field("filesAnalyzed")->asInt() + 1;
        check(rc1 == 0 && rc2 == 0 && rc3 == 0 && reflectedEdit &&
              readTextFile(pStr / "real_init.hex") == initContent,
              "CLOSE-01 normal result.json 3-run create/repeat/edit-update succeeds and reflects HDL edit");
    }
}

void testClose02_StageEvidenceCombinationTableAndReportDiff(const std::optional<fs::path>& yosysBin) {
    TempDirGuard tmp("m3b_close02");
    const fs::path base = tmp.dir;
    const fs::path cleanV = base / "clean.v";
    writeTextFile(cleanV, "module clean(input wire a, output wire y); assign y = a; endmodule\n");

    // 1. Generate real complete static report (unrequested Yosys)
    const fs::path realStatic = base / "real_static.json";
    {
        std::string o, e;
        const int rc = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               "-o", core::pathToUtf8(realStatic), core::pathToUtf8(cleanV)}, o, e);
        check(rc == 0, "CLOSE-02 generated real static baseline report");
    }
    const auto baseParsed = core::parseJson(readTextFile(realStatic));
    check(baseParsed.ok(), "CLOSE-02 parsed real static report JSON");
    if (!baseParsed.ok()) return;

    auto setStage = [](core::JsonValue& doc, const std::string& stg, const std::string& state, const std::string& ev) {
        auto& acObj = std::get<core::JsonValue::Object>(doc.data)["analysisCompleteness"];
        auto& stagesArr = std::get<core::JsonValue::Array>(std::get<core::JsonValue::Object>(acObj.data)["stages"].data);
        for (auto& item : stagesArr) {
            auto& obj = std::get<core::JsonValue::Object>(item.data);
            if (*obj["stage"].asString() == stg) {
                obj["state"] = core::JsonValue(state);
                obj["evidenceSource"] = core::JsonValue(ev);
                return;
            }
        }
    };

    // Helper: run independent expected-exit-2 check with & without --fail-on-regression
    auto assertRejectExit2 = [&](const std::string& name,
                                 const core::JsonValue& mutDoc,
                                 const std::string& mustMentionStage,
                                 const std::string& mustMentionEvidence) {
        const fs::path mp = base / ("mut_" + name + ".json");
        writeTextFile(mp, toJsonString(mutDoc));
        for (const bool withReg : {false, true}) {
            const fs::path baseOut = base / ("never_base_" + name + (withReg ? "_r" : "") + ".json");
            std::vector<std::string> argv = {
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--compare-report", core::pathToUtf8(mp),
                "--require-complete-analysis",
                "--write-baseline", core::pathToUtf8(baseOut)
            };
            if (withReg) argv.push_back("--fail-on-regression");
            argv.push_back(core::pathToUtf8(cleanV));
            std::string o, e;
            const int rc = runCli(argv, o, e);
            const bool mentionsStage = mustMentionStage.empty() || e.find(mustMentionStage) != std::string::npos;
            const bool mentionsEv = mustMentionEvidence.empty() || e.find(mustMentionEvidence) != std::string::npos;
            check(rc == 2 && o.empty() && !e.empty() && mentionsStage && mentionsEv && !fs::exists(baseOut),
                  "CLOSE-02 reject [" + name + "] failOnReg=" + std::string(withReg ? "1" : "0") +
                  " -> rc=2, stdout empty, stderr names conflict, no baseline written");
        }
    };

    // Required illegal combinations (independent expected outcomes = exit 2):
    {
        auto m = *baseParsed.value;
        setStage(m, "discovery", "succeeded", "previous_report");
        assertRejectExit2("discovery_succeeded_previous_report", m, "discovery", "previous_report");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "discovery", "reused_verified", "l2_netlist_cache");
        assertRejectExit2("discovery_reused_verified_l2_netlist_cache", m, "discovery", "l2_netlist_cache");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "yosys", "reused_verified", "l2_netlist_cache");
        assertRejectExit2("unrequested_yosys_reused_verified_l2", m, "yosys", "l2_netlist_cache");
    }
    {
        auto m = *baseParsed.value;
        auto& acObj = std::get<core::JsonValue::Object>(std::get<core::JsonValue::Object>(m.data)["analysisCompleteness"].data);
        std::get<core::JsonValue::Array>(acObj["requestedStages"].data).push_back(core::JsonValue(std::string("yosys")));
        auto& ybObj = std::get<core::JsonValue::Object>(std::get<core::JsonValue::Object>(m.data)["yosysBackend"].data);
        ybObj["requested"] = core::JsonValue(true);
        ybObj["state"] = core::JsonValue(std::string("skipped"));
        setStage(m, "yosys", "succeeded", "live_execution");
        assertRejectExit2("inapplicable_yosys_claims_succeeded", m, "yosys", "live_execution");
    }
    {
        auto m = *baseParsed.value;
        auto& acObj = std::get<core::JsonValue::Object>(std::get<core::JsonValue::Object>(m.data)["analysisCompleteness"].data);
        std::get<core::JsonValue::Array>(acObj["requestedStages"].data).push_back(core::JsonValue(std::string("comparison")));
        setStage(m, "comparison", "succeeded", "l2_netlist_cache");
        assertRejectExit2("comparison_succeeded_l2_netlist_cache", m, "comparison", "l2_netlist_cache");
    }
    {
        auto m = *baseParsed.value;
        auto& acObj = std::get<core::JsonValue::Object>(std::get<core::JsonValue::Object>(m.data)["analysisCompleteness"].data);
        std::get<core::JsonValue::Array>(acObj["requestedStages"].data).push_back(core::JsonValue(std::string("comparison")));
        setStage(m, "comparison", "reused_verified", "disk_report_cache");
        assertRejectExit2("comparison_reused_verified_disk_report_cache", m, "comparison", "disk_report_cache");
    }
    {
        // Whole-report cache incoherence: discovery claims disk_report_cache while rules stays live_execution
        auto m = *baseParsed.value;
        setStage(m, "discovery", "reused_verified", "disk_report_cache");
        assertRejectExit2("half_whole_report_cache_incoherent", m, "disk_report_cache", "");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "parse", "succeeded", "previous_report");
        assertRejectExit2("parse_succeeded_previous_report", m, "parse", "previous_report");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "rules", "reused_verified", "incremental_file_cache");
        assertRejectExit2("rules_reused_verified_incremental_file_cache", m, "rules", "incremental_file_cache");
    }
    // Retain prior F02 counterexamples
    {
        auto m = *baseParsed.value;
        std::get<core::JsonValue::Object>(std::get<core::JsonValue::Object>(m.data)["analysisCompleteness"].data).erase("stages");
        assertRejectExit2("delete_stages", m, "stages", "");
    }
    {
        auto m = *baseParsed.value;
        core::JsonValue::Object slim;
        slim["status"] = core::JsonValue(std::string("complete"));
        slim["complete"] = core::JsonValue(true);
        std::get<core::JsonValue::Object>(m.data)["analysisCompleteness"] = core::JsonValue(std::move(slim));
        assertRejectExit2("only_status_complete", m, "scope", "");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "discovery", "succeeded", "none");
        assertRejectExit2("discovery_succeeded_none", m, "discovery", "none");
    }
    {
        auto m = *baseParsed.value;
        setStage(m, "discovery", "not_applicable", "live_execution");
        assertRejectExit2("discovery_not_applicable", m, "discovery", "");
    }

    // 2. Valid reports MUST be accepted (no false rejections!):
    // 2a. Default warmup -> switch to strict mode
    {
        const fs::path warmCache = base / "warm_cache";
        std::string ow, ew, os, es;
        const int rcW = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--cache-dir", core::pathToUtf8(warmCache),
                                "--compare-report", core::pathToUtf8(realStatic), core::pathToUtf8(cleanV)}, ow, ew);
        const int rcS = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--cache-dir", core::pathToUtf8(warmCache),
                                "--compare-report", core::pathToUtf8(realStatic),
                                "--fail-on-regression", "--require-complete-analysis",
                                core::pathToUtf8(cleanV)}, os, es);
        check(rcW == 0 && rcS == 0, "CLOSE-02 default warmup -> strict compare switch returns 0");
    }
    // 2b. Real comparison report fed into another --compare-report (comparison=succeeded+previous_report)
    {
        const fs::path cmpPrev = base / "real_with_comparison.json";
        std::string o1, e1, o2, e2;
        const int rc1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--compare-report", core::pathToUtf8(realStatic),
                                "-o", core::pathToUtf8(cmpPrev), core::pathToUtf8(cleanV)}, o1, e1);
        const int rc2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--compare-report", core::pathToUtf8(cmpPrev),
                                "--fail-on-regression", "--require-complete-analysis",
                                core::pathToUtf8(cleanV)}, o2, e2);
        check(rc1 == 0 && rc2 == 0, "CLOSE-02 valid report containing real comparison stage accepted (rc=0)");
    }
    // 2c. Legacy report (no analysisCompleteness) -> strict exit 3, default exit 0
    {
        const fs::path legPrev = base / "legacy_v4.json";
        writeTextFile(legPrev, "{\"schemaVersion\":4,\"violations\":[],\"errors\":[]}\n");
        std::string oS, eS, oD, eD;
        const int rcS = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--compare-report", core::pathToUtf8(legPrev),
                                "--require-complete-analysis", core::pathToUtf8(cleanV)}, oS, eS);
        const int rcD = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--compare-report", core::pathToUtf8(legPrev),
                                core::pathToUtf8(cleanV)}, oD, eD);
        check(rcS == 3 && rcD == 0, "CLOSE-02 legacy report returns strict rc=3 and default rc=0");
    }
    // 2d. Real Yosys L2 netlist cache hit report (reused_verified + l2_netlist_cache) accepted on Rust ON
#if defined(FPGA_HAS_RUST_KERNEL)
    if (yosysBin) {
        const fs::path l2Dir = base / "l2_close02";
        const fs::path l2Rep = base / "real_l2_hit.json";
        std::string o1, e1, o2, e2, o3, e3;
        const int rc1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                "--yosys-cache-dir", core::pathToUtf8(l2Dir), core::pathToUtf8(cleanV)}, o1, e1);
        const int rc2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                "--yosys-cache-dir", core::pathToUtf8(l2Dir),
                                "-o", core::pathToUtf8(l2Rep), core::pathToUtf8(cleanV)}, o2, e2);
        const auto jl2 = core::parseJson(readTextFile(l2Rep));
        const bool isL2Hit = jl2.ok() &&
            *jl2.value->field("yosysCache")->field("outcome")->asString() == "hit" &&
            *jl2.value->field("yosysBackend")->field("netlistSource")->asString() == "l2_cache";
        const int rc3 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                "--yosys-cache-dir", core::pathToUtf8(l2Dir),
                                "--compare-report", core::pathToUtf8(l2Rep),
                                "--fail-on-regression", "--require-complete-analysis",
                                core::pathToUtf8(cleanV)}, o3, e3);
        check(rc1 == 0 && rc2 == 0 && isL2Hit && rc3 == 0,
              "CLOSE-02 real Yosys L2 reused_verified report accepted cleanly under strict compare (rc=0)");
    }
#else
    (void)yosysBin;
#endif
    // 2e. Whole-project move (rc=0) & same-basename violation swap (rc=1 with --fail-on-regression)
    {
        const std::string vALatch =
            "module top_a (input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n";
        const std::string vAClean =
            "module top_a (input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d; else q = 0;\n"
            "  end\n"
            "endmodule\n";
        const std::string vBLatch =
            "module top_b (input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n";
        const std::string vBClean =
            "module top_b (input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d; else q = 0;\n"
            "  end\n"
            "endmodule\n";
        const fs::path p1 = base / "move_v1";
        const fs::path p2 = base / "move_v2";
        writeTextFile(p1 / "a/top.v", vALatch);
        writeTextFile(p1 / "b/top.v", vBClean);
        writeTextFile(p2 / "a/top.v", vALatch);
        writeTextFile(p2 / "b/top.v", vBClean);
        const fs::path prevM = base / "move_prev.json";
        std::string o1, e1, oMove, eMove, oSwap, eSwap;
        const int rc1 = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                "--fail-on", "none", "-o", core::pathToUtf8(prevM),
                                core::pathToUtf8(p1 / "a/top.v"), core::pathToUtf8(p1 / "b/top.v")}, o1, e1);
        const int rcMove = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--compare-report", core::pathToUtf8(prevM),
                                   "--fail-on-regression", "--require-complete-analysis",
                                   core::pathToUtf8(p2 / "a/top.v"), core::pathToUtf8(p2 / "b/top.v")}, oMove, eMove);
        writeTextFile(p2 / "a/top.v", vAClean);
        writeTextFile(p2 / "b/top.v", vBLatch);
        const int rcSwap = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--compare-report", core::pathToUtf8(prevM),
                                   "--fail-on-regression", "--require-complete-analysis",
                                   core::pathToUtf8(p2 / "a/top.v"), core::pathToUtf8(p2 / "b/top.v")}, oSwap, eSwap);
        const auto jm = core::parseJson(oMove);
        const auto js = core::parseJson(oSwap);
        const bool moveOk = rc1 == 0 && rcMove == 0 && jm.ok() &&
            *jm.value->field("comparison")->field("addedCount")->asInt() == 0 &&
            *jm.value->field("comparison")->field("fixedCount")->asInt() == 0;
        const bool swapOk = rcSwap == 1 && js.ok() &&
            *js.value->field("comparison")->field("addedCount")->asInt() == 1 &&
            *js.value->field("comparison")->field("fixedCount")->asInt() == 1;
        check(moveOk && swapOk, "CLOSE-02 whole-project move (rc=0) & same-basename swap (rc=1, added=1, fixed=1)");
    }
}

void testClose03_ProductionStaticCacheAndL2Reuse(const std::optional<fs::path>& yosysBin) {
    TempDirGuard tmp("m3b_close03");
    const fs::path base = tmp.dir;
    const fs::path proj = base / "proj";
    const fs::path cacheDir = base / "static_cache";
    const std::string defsOrig = "`define W 8\n";
    writeTextFile(proj / "defs.vh", defsOrig);
    writeTextFile(proj / "main.v",
        "`include \"defs.vh\"\n"
        "module main(input wire [`W-1:0] a, output wire [`W-1:0] y); assign y = a; endmodule\n");

    ScopedCwd cwd(proj);
    const fs::path safe1 = base / "safe1.json";
    const fs::path safe2 = base / "safe2.json";
    std::string o1, e1, o2, e2, oc, ec;
    const int rc1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "--cache-dir", core::pathToUtf8(cacheDir),
                            "-o", core::pathToUtf8(safe1), "main.v"}, o1, e1);
    std::size_t c6Count = 0;
    for (const auto& entry : fs::directory_iterator(cacheDir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".cache") {
            const std::string raw = readTextFile(entry.path());
            if (raw.rfind("FPGACACHE6\n", 0) == 0) ++c6Count;
        }
    }
    const int rc2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "--cache-dir", core::pathToUtf8(cacheDir),
                            "-o", core::pathToUtf8(safe2), "main.v"}, o2, e2);
    const int rcCol = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                              "--cache-dir", core::pathToUtf8(cacheDir),
                              "-o", "defs.vh", "main.v"}, oc, ec);
    check(rc1 == 0 && c6Count == 1 && rc2 == 0 && readTextFile(safe1) == readTextFile(safe2) &&
          rcCol == 2 && readTextFile(proj / "defs.vh") == defsOrig,
          "CLOSE-03 FPGACACHE6 creation, cross-run hit, and defs.vh protection pass");

#if defined(FPGA_HAS_RUST_KERNEL)
    if (yosysBin) {
        const fs::path l2Dir = base / "l2_cache";
        std::string oy1, ey1, oy2, ey2;
        const int rcy1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                 "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                 "--yosys-cache-dir", core::pathToUtf8(l2Dir), "main.v"}, oy1, ey1);
        const int rcy2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                 "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                 "--yosys-cache-dir", core::pathToUtf8(l2Dir), "main.v"}, oy2, ey2);
        const auto jy2 = core::parseJson(oy2);
        const bool l2Hit = jy2.ok() &&
            *jy2.value->field("yosysCache")->field("outcome")->asString() == "hit" &&
            *jy2.value->field("yosysBackend")->field("processSpawned")->asBool() == false;
        check(rcy1 == 0 && rcy2 == 0 && l2Hit, "CLOSE-03 Rust ON real Yosys L2 normal reuse confirmed");
    }
#else
    (void)yosysBin;
#endif
}

} // namespace

int main() {
    const auto yosysBin = resolveTestYosys();
    testClose01_SemanticEquivalenceAndRomProtection(yosysBin);
    testClose02_StageEvidenceCombinationTableAndReportDiff(yosysBin);
    testClose03_ProductionStaticCacheAndL2Reuse(yosysBin);

    if (gFailures == 0) {
        std::cout << "ALL M3-B-CLOSE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << "M3-B-CLOSE TESTS FAILED (" << gFailures << " failures)\n";
    return 1;
}
