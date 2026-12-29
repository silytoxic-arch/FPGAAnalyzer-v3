#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#include "report/report_writer.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

std::filesystem::path makeTempDir(const std::string& tag) {
    const auto base = std::filesystem::temp_directory_path() /
        ("fpga_m05r_unit_" + tag + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(base);
    return base;
}

void writeText(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

std::string readText(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::optional<std::filesystem::path> locateTestYosys() {
    if (const char* env = std::getenv("FPGA_TEST_YOSYS_PATH"); env && env[0] != '\0') {
        const auto p = fpga::core::pathFromUtf8(env);
        if (std::filesystem::is_regular_file(p)) return p;
    }
    const std::filesystem::path bundled =
        std::filesystem::path(FPGA_SOURCE_DIR) /
        "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    if (std::filesystem::is_regular_file(bundled)) return bundled;
    return fpga::analysis::findYosysExecutable(std::nullopt);
}

struct ScopedCwd {
    std::filesystem::path orig;
    explicit ScopedCwd(const std::filesystem::path& target)
        : orig(std::filesystem::current_path()) {
        std::filesystem::current_path(target);
    }
    ~ScopedCwd() {
        std::error_code ec;
        std::filesystem::current_path(orig, ec);
    }
    ScopedCwd(const ScopedCwd&) = delete;
    ScopedCwd& operator=(const ScopedCwd&) = delete;
};

#ifndef _WIN32
std::filesystem::path makeCountingYosysWrapper(const std::filesystem::path& dir,
                                               const std::string& name,
                                               const std::filesystem::path& realYosys,
                                               const std::filesystem::path& countLog) {
    const auto wrap = dir / name;
    writeText(wrap,
              "#!/bin/sh\n"
              "echo \"CALL $*\" >> \"" + fpga::core::pathToUtf8(countLog) + "\"\n"
              "exec \"" + fpga::core::pathToUtf8(realYosys) + "\" \"$@\"\n");
    ::chmod(wrap.c_str(), 0700);
    return wrap;
}

std::size_t countLines(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::size_t n = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) ++n;
    }
    return n;
}
#endif

// M05-R01: Yosys failure & degradation visibility across text + JSON + unrequested/succeeded/skipped/failed states
void testM05R01_YosysVisibility(const std::filesystem::path& yosysExe) {
    using namespace fpga::analysis;
    const auto root = makeTempDir("r01_vis");
    const auto plainV = root / "plain_mod.v";
    const auto spaceV = root / "space design.v";
    const auto vhdlF = root / "only_vhdl.vhd";
    writeText(plainV, "module plain_mod(input wire a, output wire y); assign y = a; endmodule\n");
    writeText(spaceV, "module space_mod(input wire a, output wire y); assign y = a; endmodule\n");
    writeText(vhdlF,
              "library ieee; use ieee.std_logic_1164.all;\n"
              "entity only_vhdl is port(a : in std_logic; y : out std_logic); end entity;\n"
              "architecture rtl of only_vhdl is begin y <= a; end architecture;\n");

    // 1. Unrequested pure static
    {
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = false;
        const auto r = Analyzer(o).analyzePaths({plainV});
        check(!r.yosysBackendRequested && !r.yosysBackendExecuted && r.yosysBackendState == "not-requested",
              "R01 unrequested state is not-requested");
        std::ostringstream js, tx;
        fpga::report::writeJson(r, js);
        fpga::report::writeText(r, tx);
        check(js.str().find("\"yosysBackend\":{\"requested\":false,\"executed\":false,\"state\":\"not-requested\"") != std::string::npos,
              "R01 unrequested JSON exposes state=not-requested");
        check(tx.str().find("RTLIL 综合细化校验未完成") == std::string::npos,
              "R01 unrequested text does not emit false failure");
    }

    // 2. Real Tcl normal path
    {
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto r = Analyzer(o).analyzePaths({spaceV});
        check(r.yosysBackendRequested && r.yosysBackendExecuted && r.yosysBackendState == "succeeded",
              "R01 real Tcl space path succeeds");
        std::ostringstream js, tx;
        fpga::report::writeJson(r, js);
        fpga::report::writeText(r, tx);
        check(js.str().find("\"yosysBackend\":{\"requested\":true,\"executed\":true,\"state\":\"succeeded\"") != std::string::npos,
              "R01 real Tcl JSON exposes state=succeeded");
        check(tx.str().find("RTLIL 综合细化校验：") != std::string::npos &&
              tx.str().find("未完成") == std::string::npos,
              "R01 real Tcl text reports success without false failure");
    }

    // 3. Pure VHDL skipped (not mislabeled as failed!)
    {
        AnalysisOptions o;
        o.standardId = "GJB9765-2020";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto r = Analyzer(o).analyzePaths({vhdlF});
        check(r.yosysBackendRequested && !r.yosysBackendExecuted && r.yosysBackendState == "skipped",
              "R01 pure VHDL reports state=skipped");
        std::ostringstream js, tx;
        fpga::report::writeJson(r, js);
        fpga::report::writeText(r, tx);
        check(js.str().find("\"state\":\"skipped\"") != std::string::npos, "R01 VHDL JSON state=skipped");
        check(tx.str().find("RTLIL 综合细化校验（已跳过）") != std::string::npos, "R01 VHDL text shows skipped");
    }

    // 4. External process failure (missing header) -> failed + locatable reason + static preserved
    {
        const auto badV = root / "missing_hdr.v";
        writeText(badV, "module mh(input wire en, input wire d, output reg q); `include \"no_such_r01.vh\"\n always @(*) if (en) q = d; endmodule\n");
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto r = Analyzer(o).analyzePaths({badV});
        check(r.yosysBackendRequested && !r.yosysBackendExecuted && r.yosysBackendState == "failed",
              "R01 missing header reports state=failed");
        check(!r.violations.empty(), "R01 missing header preserves static findings");
        std::ostringstream js, tx;
        fpga::report::writeJson(r, js);
        fpga::report::writeText(r, tx);
        check(js.str().find("\"yosysBackend\":{\"requested\":true,\"executed\":false,\"state\":\"failed\"") != std::string::npos,
              "R01 missing header JSON reports state=failed");
        check(tx.str().find("RTLIL 综合细化校验未完成（已降级，保留内置静态分析结果）") != std::string::npos,
              "R01 missing header text surfaces failure and degradation notice");
    }

#ifndef _WIN32
    // 5. Simulated non-Tcl Yosys: safe ASCII succeeds, space path fails visibly, then recovery succeeds!
    {
        const auto noTcl = root / "notcl_r01.sh";
        writeText(noTcl,
                  "#!/bin/sh\n"
                  "if [ \"$1\" = \"-q\" ] && [ \"$2\" = \"-c\" ]; then\n"
                  "  echo \"ERROR: This version of Yosys is built without TCL support.\" >&2\n"
                  "  exit 1\n"
                  "fi\n"
                  "exec \"" + fpga::core::pathToUtf8(yosysExe) + "\" \"$@\"\n");
        ::chmod(noTcl.c_str(), 0700);

        AnalysisOptions oSafe;
        oSafe.standardId = "GJB10157-2021";
        oSafe.enableYosysBackend = true;
        oSafe.yosysPath = noTcl;
        const auto rSafe = Analyzer(oSafe).analyzePaths({plainV});
        check(rSafe.yosysBackendRequested && rSafe.yosysBackendExecuted && rSafe.yosysBackendState == "succeeded",
              "R01 non-Tcl plain ASCII succeeds");

        const auto rSpace = Analyzer(oSafe).analyzePaths({spaceV});
        check(rSpace.yosysBackendRequested && !rSpace.yosysBackendExecuted && rSpace.yosysBackendState == "failed",
              "R01 non-Tcl space filename fails cleanly with state=failed");
        std::ostringstream js, tx;
        fpga::report::writeJson(rSpace, js);
        fpga::report::writeText(rSpace, tx);
        check(js.str().find("\"state\":\"failed\"") != std::string::npos &&
              js.str().find("未启用 Tcl 支持") != std::string::npos,
              "R01 non-Tcl space JSON exposes machine-readable failure and reason");
        check(tx.str().find("RTLIL 综合细化校验未完成") != std::string::npos &&
              tx.str().find("未启用 Tcl 支持") != std::string::npos,
              "R01 non-Tcl space text exposes failure and reason");

        // Recovery with real Tcl Yosys
        oSafe.yosysPath = yosysExe;
        const auto rRec = Analyzer(oSafe).analyzePaths({spaceV});
        check(rRec.yosysBackendExecuted && rRec.yosysBackendState == "succeeded",
              "R01 recovery to real Tcl Yosys succeeds on space filename");
    }
#endif

    std::filesystem::remove_all(root);
}

// M05-R02: Legacy FPGACACHE3 disk report cache isolation without overwriting/deleting old files
void testM05R02_DiskCacheSchemaIsolation() {
    using namespace fpga::analysis;
    const auto root = makeTempDir("r02_cache");
    const auto cacheDir = root / "cache";
    std::filesystem::create_directories(cacheDir);
    const auto vf = root / "sample.v";
    writeText(vf, "module s(input wire a, output wire y); assign y = a; endmodule\n");

    AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = false;

    const auto fpOpt = computeProjectDiskFingerprint({vf}, opts, "json", "error", false, std::nullopt, std::nullopt);
    check(fpOpt.has_value(), "R02 computes new FPGACACHE4 fingerprint");

    // Seed a fake legacy FPGACACHE3 file even at the exact target filename -> must be rejected!
    std::ostringstream hexFp;
    hexFp << std::hex << std::setfill('0') << std::setw(16) << *fpOpt;
    const auto legacySamePath = cacheDir / (hexFp.str() + "_json.cache");
    writeText(legacySamePath, "FPGACACHE3\n" + hexFp.str() + "\n0\n2\n0000000000000000\n0\n{}");
    const auto loadedLegacy = tryLoadDiskReportCache(cacheDir, *fpOpt, "json");
    check(!loadedLegacy.has_value(), "R02 rejects FPGACACHE3 magic even if placed at same fingerprint path");

    // Seed an untouched legacy file with different fingerprint -> save new entry -> old file untouched!
    const auto oldUntouched = cacheDir / "0123456789abcdef_json.cache";
    const std::string oldContent = "FPGACACHE3\n0123456789abcdef\n0\n2\n0000000000000000\n0\n{}";
    writeText(oldUntouched, oldContent);

    DiskReportCacheEntry entry;
    entry.exitCode = 0;
    entry.payload = "{\"ok\":true}";
    entry.dependencies = buildDiskCacheDependencies({vf});
    saveDiskReportCache(cacheDir, *fpOpt, "json", entry);

    const auto loadedNew = tryLoadDiskReportCache(cacheDir, *fpOpt, "json");
    check(loadedNew.has_value() && loadedNew->payload == "{\"ok\":true}", "R02 loads new FPGACACHE4 entry cleanly");
    check(readText(oldUntouched) == oldContent, "R02 preserves untouched legacy FPGACACHE3 file verbatim");

    // Editing source invalidates the new entry
    writeText(vf, "module s(input wire a, output wire y); assign y = ~a; endmodule\n");
    const auto invalidated = tryLoadDiskReportCache(cacheDir, *fpOpt, "json");
    check(!invalidated.has_value(), "R02 invalidates pure-static cache on source edit");

    std::filesystem::remove_all(root);
}

// M05-R03: Single-process, single-Analyzer instance dependency mutation matrix
void testM05R03_InProcessDependencyMutations(const std::filesystem::path& yosysExe) {
#ifndef _WIN32
    using namespace fpga::analysis;
    const auto root = makeTempDir("r03_inproc");
    const auto countLog = root / "yosys_calls.log";
    const auto wrap = makeCountingYosysWrapper(root, "count_yosys.sh", yosysExe, countLog);

    auto hasRtlilR52 = [](const AnalysisResult& r) {
        for (const auto& v : r.violations) {
            if (v.ruleId == "GJB10157.6.2.2" &&
                v.message.find("[RTLIL细化校验]") != std::string::npos) return true;
        }
        return false;
    };

    // 1. $readmemh and $readmemb 4-step (init -> same-len overwrite -> delete -> restore) on SINGLE Analyzer
    for (const std::string& kind : std::vector<std::string>{"readmemh", "readmemb"}) {
        const auto work = root / ("mem_" + kind);
        const auto rom = work / (kind == "readmemh" ? "rom.hex" : "rom.bin");
        const auto vf = work / "rom_top.v";
        const std::string initData = (kind == "readmemh") ? "AA\n55\n" : "10101010\n01010101\n";
        const std::string overData = (kind == "readmemh") ? "BB\n66\n" : "11001100\n00110011\n";
        writeText(rom, initData);
        writeText(vf,
                  "module rom_top(input wire clk, output reg [7:0] q);\n"
                  "  reg [7:0] mem [0:1];\n"
                  "  initial $" + kind + "(\"" + fpga::core::pathToGenericUtf8(rom) + "\", mem);\n"
                  "  always @(posedge clk) q <= mem[0];\n"
                  "endmodule\n");

        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = true;
        opts.yosysPath = wrap;
        const Analyzer singleAnalyzer(opts);

        const std::size_t before = countLines(countLog);
        const auto r1 = singleAnalyzer.analyzePaths({vf});
        check(r1.yosysBackendExecuted && !r1.timings.yosysCacheHit && countLines(countLog) == before + 1,
              "R03 inproc " + kind + " step 1 init spawns fresh synthesis");

        writeText(rom, overData);
        const auto r2 = singleAnalyzer.analyzePaths({vf});
        check(r2.yosysBackendExecuted && !r2.timings.yosysCacheHit && countLines(countLog) == before + 2,
              "R03 inproc " + kind + " step 2 same-len overwrite spawns fresh synthesis");

        std::filesystem::remove(rom);
        const auto r3 = singleAnalyzer.analyzePaths({vf});
        check(!r3.yosysBackendExecuted && r3.yosysBackendState == "failed" &&
              !r3.timings.yosysCacheHit && countLines(countLog) == before + 3,
              "R03 inproc " + kind + " step 3 delete fails immediately without L1 reuse");

        writeText(rom, initData);
        const auto r4 = singleAnalyzer.analyzePaths({vf});
        check(r4.yosysBackendExecuted && r4.yosysBackendState == "succeeded" &&
              !r4.timings.yosysCacheHit && countLines(countLog) == before + 4,
              "R03 inproc " + kind + " step 4 restore recovers cleanly");
    }

    // 2. Header content mutation toggles real RTLIL R-5-2 violation on SINGLE Analyzer
    {
        const auto work = root / "hdr_mut";
        const auto hdr = work / "inc/local.vh";
        const auto vf = work / "hdr_top.v";
        writeText(hdr, "`define HDR_TRIG 1\n");
        writeText(vf,
                  "module hdr_top(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
                  "  `include \"local.vh\"\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d;\n"
                  "`ifdef HDR_TRIG\n"
                  "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
                  "`else\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q2 <= 1'b0; else q2 <= d;\n"
                  "`endif\n"
                  "endmodule\n");
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = true;
        opts.yosysPath = wrap;
        opts.includeDirectories = {work / "inc"};
        const Analyzer singleAnalyzer(opts);

        const std::size_t before = countLines(countLog);
        const auto r1 = singleAnalyzer.analyzePaths({vf});
        check(r1.yosysBackendExecuted && hasRtlilR52(r1) && countLines(countLog) == before + 1,
              "R03 inproc header step 1 active branch emits RTLIL R-5-2");

        writeText(hdr, "// clean\n");
        const auto r2 = singleAnalyzer.analyzePaths({vf});
        check(r2.yosysBackendExecuted && !hasRtlilR52(r2) && countLines(countLog) == before + 2,
              "R03 inproc header step 2 edited header clears RTLIL R-5-2");

        // Unchanged repeat still re-elaborates fresh (0 L1 reuse)
        const auto r3 = singleAnalyzer.analyzePaths({vf});
        check(r3.yosysBackendExecuted && !r3.timings.yosysCacheHit && !hasRtlilR52(r3) &&
              countLines(countLog) == before + 3,
              "R03 inproc unchanged repeat re-elaborates with 0 L1 reuse");
    }

    // 3. Relative path CWD switch & restore on SINGLE Analyzer (serial, RAII CWD restore)
    {
        const auto work = root / "cwd_mut";
        const auto dirA = work / "dir_a";
        const auto dirB = work / "dir_b";
        writeText(dirA / "cwd_cfg.vh", "`define CWD_TRIG 1\n");
        writeText(dirB / "cwd_cfg.vh", "// clean\n");
        const auto vf = work / "cwd_top.v";
        writeText(vf,
                  "module cwd_top(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
                  "  `include \"cwd_cfg.vh\"\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d;\n"
                  "`ifdef CWD_TRIG\n"
                  "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
                  "`else\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q2 <= 1'b0; else q2 <= d;\n"
                  "`endif\n"
                  "endmodule\n");
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = true;
        opts.yosysPath = wrap;
        const Analyzer singleAnalyzer(opts);

        const std::size_t before = countLines(countLog);
        {
            ScopedCwd guard(dirA);
            const auto rA = singleAnalyzer.analyzePaths({vf});
            check(rA.yosysBackendExecuted && hasRtlilR52(rA) && countLines(countLog) == before + 1,
                  "R03 inproc CWD dir_a emits RTLIL R-5-2");
        }
        {
            ScopedCwd guard(dirB);
            const auto rB = singleAnalyzer.analyzePaths({vf});
            check(rB.yosysBackendExecuted && !hasRtlilR52(rB) && countLines(countLog) == before + 2,
                  "R03 inproc CWD dir_b clears RTLIL R-5-2");
        }
        {
            ScopedCwd guard(dirA);
            const auto rA2 = singleAnalyzer.analyzePaths({vf});
            check(rA2.yosysBackendExecuted && hasRtlilR52(rA2) && countLines(countLog) == before + 3,
                  "R03 inproc CWD switch back to dir_a restores RTLIL R-5-2");
        }
    }

    std::filesystem::remove_all(root);
#else
    (void)yosysExe;
#endif
}

// M05-R04: Abnormal netlist end-to-end rejection (rc=0 with 0B, corrupt, truncated, {}, null, empty modules) + recovery
void testM05R04_AbnormalNetlistAndRecovery(const std::filesystem::path& yosysExe) {
#ifndef _WIN32
    using namespace fpga::analysis;
    const auto root = makeTempDir("r04_netlist");
    const auto sentinel = root / "external_sentinel.txt";
    writeText(sentinel, "DO_NOT_TOUCH");

    const auto realV = root / "real_mod.v";
    writeText(realV,
              "module real_mod(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
              "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d;\n"
              "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
              "endmodule\n");

    struct BadPayloadCase {
        std::string name;
        std::string payload;
    };
    const std::vector<BadPayloadCase> badCases{
        {"zero_bytes", ""},
        {"corrupt_nonempty", "{BROKEN_JSON_NOT_VALID"},
        {"truncated_json", "{\"creator\":\"yosys\",\"modules\":{\"real_mod\":{\"cells\":{"},
        {"empty_object", "{}"},
        {"null_modules", "{\"creator\":\"yosys\",\"modules\":null}"},
        {"empty_modules_with_real_input", "{\"creator\":\"yosys\",\"modules\":{}}"},
    };

    const auto dirProbeFile = root / "seen_temp_dirs.txt";
    for (const auto& tc : badCases) {
        const auto payloadFile = root / ("payload_" + tc.name + ".json");
        writeText(payloadFile, tc.payload);
        const auto fakeYosys = root / ("fake_" + tc.name + ".sh");
        writeText(fakeYosys,
                  "#!/bin/sh\n"
                  "DIR=\"$(dirname \"$3\")\"\n"
                  "echo \"$DIR\" >> \"" + fpga::core::pathToUtf8(dirProbeFile) + "\"\n"
                  "cp \"" + fpga::core::pathToUtf8(payloadFile) + "\" \"$DIR/design.json\"\n"
                  "exit 0\n");
        ::chmod(fakeYosys.c_str(), 0700);

        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = fakeYosys;
        const auto res = Analyzer(o).analyzePaths({realV});
        check(res.yosysBackendRequested && !res.yosysBackendExecuted && res.yosysBackendState == "failed",
              "R04 rc=0 abnormal payload '" + tc.name + "' rejected with executed=false state=failed (got state=" + res.yosysBackendState + ")");
        check(!res.yosysBackendStatus.empty(), "R04 '" + tc.name + "' surfaces visible failure status");
        check(!res.violations.empty(), "R04 '" + tc.name + "' preserves static findings");
        bool hasRtlilFinding = false;
        for (const auto& v : res.violations) {
            if (v.message.find("[RTLIL细化校验]") != std::string::npos) hasRtlilFinding = true;
        }
        check(!hasRtlilFinding, "R04 '" + tc.name + "' produces zero spurious netlist findings");
    }

    // Verify every private temp dir created during all abnormal-payload runs was cleaned up!
    {
        std::ifstream in(dirProbeFile);
        std::string d;
        std::size_t checkedCount = 0;
        while (std::getline(in, d)) {
            if (d.empty()) continue;
            ++checkedCount;
            check(!std::filesystem::exists(d), "R04 private temp dir cleaned after abnormal payload: " + d);
        }
        check(checkedCount == badCases.size(), "R04 recorded & verified cleanup of all abnormal-payload temp dirs");
    }

    // Legitimate all-blackbox netlist MUST succeed (not falsely rejected as empty!)
    {
        const auto bbPayload = root / "payload_blackbox.json";
        writeText(bbPayload, "{\"creator\":\"yosys\",\"modules\":{\"bb_ip\":{\"attributes\":{\"blackbox\":\"00000000000000000000000000000001\"},\"ports\":{},\"cells\":{}}}}");
        const auto bbYosys = root / "fake_blackbox.sh";
        writeText(bbYosys,
                  "#!/bin/sh\n"
                  "DIR=\"$(dirname \"$3\")\"\n"
                  "cp \"" + fpga::core::pathToUtf8(bbPayload) + "\" \"$DIR/design.json\"\n"
                  "exit 0\n");
        ::chmod(bbYosys.c_str(), 0700);
        const auto bbV = root / "bb_ip.v";
        writeText(bbV, "(* blackbox *) module bb_ip(input wire a, output wire y); endmodule\n");
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = bbYosys;
        const auto res = Analyzer(o).analyzePaths({bbV});
        check(res.yosysBackendExecuted && res.yosysBackendState == "succeeded",
              "R04 legitimate all-blackbox design is NOT falsely rejected");
    }

    // Legitimate comment-only empty Verilog file -> skipped (not crash)
    {
        const auto emptyV = root / "comment_only.v";
        writeText(emptyV, "// just comments, no module declaration\n");
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto res = Analyzer(o).analyzePaths({emptyV});
        check(!res.yosysBackendExecuted && res.yosysBackendState == "skipped",
              "R04 comment-only Verilog without modules reports state=skipped (got " + res.yosysBackendState + ")");
    }

    // Recovery to real Yosys succeeds & finds real RTLIL R-5-2, plus 2-way concurrency + own dir cleanup check
    {
        const auto concDirProbe = root / "conc_temp_dirs.txt";
        const auto concWrap = root / "conc_probe_yosys.sh";
        writeText(concWrap,
                  "#!/bin/sh\n"
                  "DIR=\"$(dirname \"$3\")\"\n"
                  "echo \"$DIR\" >> \"" + fpga::core::pathToUtf8(concDirProbe) + "\"\n"
                  "exec \"" + fpga::core::pathToUtf8(yosysExe) + "\" \"$@\"\n");
        ::chmod(concWrap.c_str(), 0700);
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = concWrap;
        auto f1 = std::async(std::launch::async, [&] { return Analyzer(o).analyzePaths({realV}); });
        auto f2 = std::async(std::launch::async, [&] { return Analyzer(o).analyzePaths({realV}); });
        const auto r1 = f1.get();
        const auto r2 = f2.get();
        check(r1.yosysBackendExecuted && r1.yosysBackendState == "succeeded", "R04 recovery concurrent #1 succeeds");
        check(r2.yosysBackendExecuted && r2.yosysBackendState == "succeeded", "R04 recovery concurrent #2 succeeds");
        bool foundR52 = false;
        for (const auto& v : r1.violations) {
            if (v.ruleId == "GJB10157.6.2.2" && v.message.find("[RTLIL细化校验]") != std::string::npos) foundR52 = true;
        }
        check(foundR52, "R04 recovery emits real RTLIL R-5-2 finding");
        std::ifstream in(concDirProbe);
        std::string d;
        std::size_t concCount = 0;
        while (std::getline(in, d)) {
            if (d.empty()) continue;
            ++concCount;
            check(!std::filesystem::exists(d), "R04 concurrent private temp dir cleaned: " + d);
        }
        check(concCount == 2, "R04 concurrent runs created 2 distinct cleaned temp dirs");
    }

    check(readText(sentinel) == "DO_NOT_TOUCH", "R04 external sentinel untouched");
    std::filesystem::remove_all(root);
#else
    (void)yosysExe;
#endif
}

} // namespace

int main() {
    testM05R02_DiskCacheSchemaIsolation();
    const auto yosys = locateTestYosys();
    if (!yosys) {
        std::cerr << "[FAIL] Could not locate Yosys executable\n";
        return 1;
    }
    testM05R01_YosysVisibility(*yosys);
    testM05R03_InProcessDependencyMutations(*yosys);
    testM05R04_AbnormalNetlistAndRecovery(*yosys);

    if (gFailures == 0) {
        std::cout << "ALL M0.5-R CORRECTNESS UNIT TESTS PASSED\n";
        return 0;
    }
    std::cerr << "M0.5-R CORRECTNESS UNIT TESTS FAILED: " << gFailures << " failure(s)\n";
    return 1;
}
