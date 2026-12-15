#include "analysis/analyzer.h"
#include "analysis/function_recursion.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#include "core/source.h"
#include "parser/design_parser.h"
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
        ("fpga_m05_unit_" + tag + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(base);
    return base;
}

void writeText(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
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

std::string makeFuncGraphVerilog(std::size_t n, bool cyclic) {
    std::ostringstream os;
    os << "module func_graph_test(input wire [7:0] a, output wire [7:0] y);\n";
    for (std::size_t i = 0; i < n; ++i) {
        os << "  function automatic [7:0] f" << i << "(input [7:0] x);\n";
        if (i + 1 < n) {
            os << "    f" << i << " = f" << (i + 1) << "(x);\n";
        } else if (cyclic) {
            os << "    f" << i << " = f0(x);\n";
        } else {
            os << "    f" << i << " = x;\n";
        }
        os << "  endfunction\n";
    }
    os << "  assign y = f0(a);\nendmodule\n";
    return os.str();
}

void testM05_01_02_YosysTclParamsMacrosIncludes(const std::filesystem::path& yosysExe) {
    using namespace fpga::analysis;
    const auto root = makeTempDir("tcl_inc_def");

    // 1. Input validation rejects illegal macro specs and top module injection without crashing
    {
        const auto vf = root / "val.v";
        writeText(vf, "module val(input wire a, output wire y); assign y = a; endmodule\n");
        for (const std::string& badDef : std::vector<std::string>{"", "-BAD", "1NUM", "BAD NAME=1", "A\nB"}) {
            AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = yosysExe;
            opts.defines = {badDef};
            const auto res = Analyzer(opts).analyzePaths({vf});
            check(!res.yosysBackendExecuted, "Illegal -D '" + badDef + "' rejected cleanly");
            check(res.yosysBackendStatus.find("参数校验失败") != std::string::npos,
                  "Illegal -D reports clear validation error");
        }
        for (const std::string& badTop : std::vector<std::string>{"top; write_json /tmp/pwn", "--auto", "top space"}) {
            AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = yosysExe;
            opts.topModule = badTop;
            const auto res = Analyzer(opts).analyzePaths({vf});
            check(!res.yosysBackendExecuted, "Illegal --top-module '" + badTop + "' rejected cleanly");
        }
    }

    // 2. Special characters in -I (Chinese, spaces, braces, brackets, $, ;, ') + -D flag & sized literal + repeated -D + nested include
    {
        const auto spInc = root / fpga::core::pathFromUtf8("含空格 目录_{b}_[k]_$v;q's");
        writeText(spInc / "nested_leaf.vh",
                  "`ifdef ENABLE_CONFLICT_BRANCH\n"
                  "localparam [7:0] CFG_VAL = `MACRO_VAL;\n"
                  "`else\n"
                  "localparam [7:0] CFG_VAL = 8'h55;\n"
                  "`endif\n");
        writeText(spInc / "conflict_cfg.vh", "`include \"nested_leaf.vh\"\n");
        const auto vf = root / "sp_top.v";
        writeText(vf,
                  "module sp_top(input wire clk, input wire rst_p, input wire rst_n, input wire [7:0] d, output reg [7:0] q1, output reg [7:0] q2);\n"
                  "  `include \"conflict_cfg.vh\"\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= CFG_VAL; else q1 <= d;\n"
                  "`ifdef ENABLE_CONFLICT_BRANCH\n"
                  "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= CFG_VAL; else q2 <= d;\n"
                  "`else\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q2 <= CFG_VAL; else q2 <= d;\n"
                  "`endif\n"
                  "endmodule\n");
        auto hasRtlilR52 = [](const AnalysisResult& r) {
            for (const auto& v : r.violations) {
                if (v.ruleId == "GJB10157.6.2.2" &&
                    v.message.find("[RTLIL细化校验]") != std::string::npos) return true;
            }
            return false;
        };
        // Without ENABLE_CONFLICT_BRANCH -> no RTLIL R-5-2 conflict
        AnalysisOptions optsOff;
        optsOff.standardId = "GJB10157-2021";
        optsOff.enableYosysBackend = true;
        optsOff.yosysPath = yosysExe;
        optsOff.includeDirectories = {spInc};
        const auto resOff = Analyzer(optsOff).analyzePaths({vf});
        check(resOff.yosysBackendExecuted, "Special-char -I + nested include elaborates cleanly without -D");
        check(!hasRtlilR52(resOff), "Without -D ENABLE_CONFLICT_BRANCH, RTLIL R-5-2 is NOT emitted");

        // With -D ENABLE_CONFLICT_BRANCH and repeated -D MACRO_VAL (last wins) -> RTLIL R-5-2 IS emitted!
        AnalysisOptions optsOn = optsOff;
        optsOn.defines = {"ENABLE_CONFLICT_BRANCH", "MACRO_VAL=8'h11", "MACRO_VAL=8'h3C"};
        const auto resOn = Analyzer(optsOn).analyzePaths({vf});
        check(resOn.yosysBackendExecuted, "Special-char -I + -D flag & repeated sized literal elaborates cleanly");
        check(hasRtlilR52(resOn), "With -D ENABLE_CONFLICT_BRANCH, RTLIL R-5-2 IS emitted");
    }

    // 3. Multi-top selection distinguishes top_with_conflict vs top_clean
    {
        const auto mf = root / "multi_top.v";
        writeText(mf,
                  "module top_with_conflict(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d;\n"
                  "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
                  "endmodule\n"
                  "module top_clean(input wire clk, input wire d, output reg q);\n"
                  "  always @(posedge clk) q <= d;\n"
                  "endmodule\n");
        auto hasRtlilR52 = [](const AnalysisResult& r) {
            for (const auto& v : r.violations) {
                if (v.ruleId == "GJB10157.6.2.2" &&
                    v.message.find("[RTLIL细化校验]") != std::string::npos) return true;
            }
            return false;
        };
        AnalysisOptions oA;
        oA.standardId = "GJB10157-2021";
        oA.enableYosysBackend = true;
        oA.yosysPath = yosysExe;
        oA.topModule = "top_with_conflict";
        const auto rA = Analyzer(oA).analyzePaths({mf});
        check(rA.yosysBackendExecuted && hasRtlilR52(rA), "Explicit --top-module top_with_conflict detects RTLIL R-5-2");

        AnalysisOptions oB = oA;
        oB.topModule = "top_clean";
        const auto rB = Analyzer(oB).analyzePaths({mf});
        check(rB.yosysBackendExecuted && !hasRtlilR52(rB), "Explicit --top-module top_clean has no RTLIL R-5-2");
    }

    // 4. Multiple -I order swapping changes selected header behavior
    {
        const auto inc1 = root / "inc_order_1";
        const auto inc2 = root / "inc_order_2";
        writeText(inc1 / "sel.vh", "`define MAKE_CONFLICT 1\n");
        writeText(inc2 / "sel.vh", "// clean version\n");
        const auto vf = root / "order_top.v";
        writeText(vf,
                  "module order_top(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
                  "  `include \"sel.vh\"\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d;\n"
                  "`ifdef MAKE_CONFLICT\n"
                  "  always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
                  "`else\n"
                  "  always @(posedge clk or posedge rst_p) if (rst_p) q2 <= 1'b0; else q2 <= d;\n"
                  "`endif\n"
                  "endmodule\n");
        auto hasRtlilR52 = [](const AnalysisResult& r) {
            for (const auto& v : r.violations) {
                if (v.ruleId == "GJB10157.6.2.2" &&
                    v.message.find("[RTLIL细化校验]") != std::string::npos) return true;
            }
            return false;
        };
        AnalysisOptions o12;
        o12.standardId = "GJB10157-2021"; o12.enableYosysBackend = true; o12.yosysPath = yosysExe;
        o12.includeDirectories = {inc1, inc2};
        const auto r12 = Analyzer(o12).analyzePaths({vf});
        check(r12.yosysBackendExecuted && hasRtlilR52(r12), "-I inc1 -I inc2 selects inc1 (RTLIL R-5-2)");

        AnalysisOptions o21 = o12;
        o21.includeDirectories = {inc2, inc1};
        const auto r21 = Analyzer(o21).analyzePaths({vf});
        check(r21.yosysBackendExecuted && !hasRtlilR52(r21), "-I inc2 -I inc1 selects inc2 (clean)");
    }

#ifndef _WIN32
    // 4b. Non-Tcl Yosys fallback rejects unsafe special chars cleanly and succeeds on plain ASCII
    {
        const auto noTclWrap = root / "notcl_yosys.sh";
        writeText(noTclWrap,
                  "#!/bin/sh\n"
                  "if [ \"$1\" = \"-q\" ] && [ \"$2\" = \"-c\" ]; then\n"
                  "  echo \"ERROR: Tcl support disabled\" >&2\n"
                  "  exit 1\n"
                  "fi\n"
                  "exec \"" + fpga::core::pathToUtf8(yosysExe) + "\" \"$@\"\n");
        ::chmod(noTclWrap.c_str(), 0700);
        const auto plainInc = root / "plain_inc";
        writeText(plainInc / "p.vh", "localparam [7:0] P = 8'hAA;\n");
        const auto vf = root / "plain_top.v";
        writeText(vf, "module plain_top(output wire [7:0] y); `include \"p.vh\"\n assign y = P; endmodule\n");

        AnalysisOptions oPlain;
        oPlain.standardId = "GJB10157-2021"; oPlain.enableYosysBackend = true; oPlain.yosysPath = noTclWrap;
        oPlain.includeDirectories = {plainInc};
        oPlain.defines = {"PLAIN_FLAG=1"};
        const auto rPlain = Analyzer(oPlain).analyzePaths({vf});
        check(rPlain.yosysBackendExecuted, "Non-Tcl Yosys fallback succeeds on safe plain ASCII paths & macros");

        const auto spaceInc = root / "dir with space";
        writeText(spaceInc / "p.vh", "localparam [7:0] P = 8'hBB;\n");
        AnalysisOptions oSpace = oPlain;
        oSpace.includeDirectories = {spaceInc};
        const auto rSpace = Analyzer(oSpace).analyzePaths({vf});
        check(!rSpace.yosysBackendExecuted, "Non-Tcl Yosys fallback cleanly rejects spaces/special chars");
        check(rSpace.yosysBackendStatus.find("未启用 Tcl 支持") != std::string::npos,
              "Non-Tcl rejection reports clear reason: " + rSpace.yosysBackendStatus);
    }
#endif

    // 5. Missing header produces locatable failure message
    {
        const auto vf = root / "missing_hdr.v";
        writeText(vf, "module mh(output wire y); `include \"nonexistent_m05.vh\"\n assign y = 1'b0; endmodule\n");
        AnalysisOptions o;
        o.standardId = "GJB10157-2021"; o.enableYosysBackend = true; o.yosysPath = yosysExe;
        const auto r = Analyzer(o).analyzePaths({vf});
        check(!r.yosysBackendExecuted, "Missing header fails Yosys elaboration");
        check(r.yosysBackendStatus.find("nonexistent_m05.vh") != std::string::npos ||
              r.yosysBackendStatus.find("Can't open") != std::string::npos,
              "Missing header surfaces locatable Yosys error: " + r.yosysBackendStatus);
    }

    std::filesystem::remove_all(root);
}

void testM05_03_04_BypassPrivateTempConcurrency(const std::filesystem::path& yosysExe) {
    using namespace fpga::analysis;
    const auto root = makeTempDir("bypass_priv");
    const auto rom = root / "rom.hex";
    const auto vf = root / "rom_top.v";
    writeText(rom, "AA\n55\n");
    writeText(vf,
              "module rom_top(input wire clk, output reg [7:0] q);\n"
              "  reg [7:0] mem [0:1];\n"
              "  initial $readmemh(\"" + fpga::core::pathToGenericUtf8(rom) + "\", mem);\n"
              "  always @(posedge clk) q <= mem[0];\n"
              "endmodule\n");

    AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = true;
    opts.yosysPath = yosysExe;
    const Analyzer analyzer(opts);

    // 1. Two sequential calls BOTH execute fresh synthesis (L1 bypassed!)
    const auto r1 = analyzer.analyzePaths({vf});
    const auto r2 = analyzer.analyzePaths({vf});
    check(r1.yosysBackendExecuted && !r1.timings.yosysCacheHit, "M0.5-03 run 1 executes fresh (no L1 hit)");
    check(r2.yosysBackendExecuted && !r2.timings.yosysCacheHit, "M0.5-03 run 2 bypasses L1 (no L1 hit)");

    // 2. Concurrent 2-thread Yosys calls on the exact same file succeed with zero temp dir collision
    auto fut1 = std::async(std::launch::async, [&] { return analyzer.analyzePaths({vf}); });
    auto fut2 = std::async(std::launch::async, [&] { return analyzer.analyzePaths({vf}); });
    const auto rc1 = fut1.get();
    const auto rc2 = fut2.get();
    check(rc1.yosysBackendExecuted && rc2.yosysBackendExecuted, "M0.5-04 concurrent Yosys analyses succeed without collision");

    // 3. Delete ROM -> immediate failure (never reuses stale L1!) -> restore ROM -> recovers cleanly!
    std::filesystem::remove(rom);
    const auto rDel = analyzer.analyzePaths({vf});
    check(!rDel.yosysBackendExecuted, "M0.5-03 deleting ROM fails elaboration instead of reusing stale L1");
    writeText(rom, "BB\n66\n");
    const auto rRec = analyzer.analyzePaths({vf});
    check(rRec.yosysBackendExecuted, "M0.5-04 restoring ROM recovers cleanly");

    // 4. Validate-before-use: corrupted JSON never returns executed=true
    {
        AnalysisResult corRes;
        const auto corRep = analyzeRtlilJson("{\"creator\":\"bad\",\"modules\":{BROKEN!", opts, corRes);
        check(!corRep.executed && corRes.violations.empty(), "M0.5-04 corrupted RTLIL JSON rejected before use");
    }

#ifndef _WIN32
    // 5. Inspect live temp dir permissions (0700) and script permissions (0600) + post-cleanup deletion!
    {
        const auto probeOut = root / "perm_probe.txt";
        const auto wrap = root / "perm_spy_yosys.sh";
        writeText(wrap,
                  "#!/bin/sh\n"
                  "SCRIPT=\"$3\"\n"
                  "DIR=\"$(dirname \"$SCRIPT\")\"\n"
                  "DMODE=$(stat -f '%OLp' \"$DIR\" 2>/dev/null || stat -c '%a' \"$DIR\")\n"
                  "SMODE=$(stat -f '%OLp' \"$SCRIPT\" 2>/dev/null || stat -c '%a' \"$SCRIPT\")\n"
                  "echo \"DIR=$DIR\" > \"" + fpga::core::pathToUtf8(probeOut) + "\"\n"
                  "echo \"DMODE=$DMODE\" >> \"" + fpga::core::pathToUtf8(probeOut) + "\"\n"
                  "echo \"SMODE=$SMODE\" >> \"" + fpga::core::pathToUtf8(probeOut) + "\"\n"
                  "exec \"" + fpga::core::pathToUtf8(yosysExe) + "\" \"$@\"\n");
        ::chmod(wrap.c_str(), 0700);
        AnalysisOptions pOpts = opts;
        pOpts.yosysPath = wrap;
        const auto rp = Analyzer(pOpts).analyzePaths({vf});
        check(rp.yosysBackendExecuted, "M0.5-04 perm-probe wrapper succeeded");
        std::ifstream pf(probeOut);
        std::string line, tempDirSeen, dmode, smode;
        while (std::getline(pf, line)) {
            if (line.starts_with("DIR=")) tempDirSeen = line.substr(4);
            else if (line.starts_with("DMODE=")) dmode = line.substr(6);
            else if (line.starts_with("SMODE=")) smode = line.substr(6);
        }
        check(dmode == "700", "M0.5-04 private temp dir mode is 0700 (got " + dmode + ")");
        check(smode == "600", "M0.5-04 private script mode is 0600 (got " + smode + ")");
        check(!tempDirSeen.empty() && !std::filesystem::exists(tempDirSeen),
              "M0.5-04 private temp dir auto-cleaned after completion");
    }
#endif

    std::filesystem::remove_all(root);
}

void testM05_05_CrossDirSameFilenameDedup(const std::filesystem::path& yosysExe) {
    using namespace fpga::analysis;
    const auto root = makeTempDir("dedup_same_name");
    const auto fa = root / "ip_a/ctrl.v";
    const auto fb = root / "ip_b/ctrl.v";
    const auto ftop = root / "top.v";
    // Line 2 async reset polarity conflict in BOTH files, both instantiated by top!
    const std::string bodyA =
        "module ctrl_a(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
        "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d; always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
        "endmodule\n";
    const std::string bodyB =
        "module ctrl_b(input wire clk, input wire rst_p, input wire rst_n, input wire d, output reg q1, output reg q2);\n"
        "  always @(posedge clk or posedge rst_p) if (rst_p) q1 <= 1'b0; else q1 <= d; always @(posedge clk or negedge rst_n) if (!rst_n) q2 <= 1'b0; else q2 <= d;\n"
        "endmodule\n";
    const std::string bodyTop =
        "module top(input wire clk, input wire rst_p, input wire rst_n, input wire d, output wire [3:0] q);\n"
        "  ctrl_a u_a(.clk(clk), .rst_p(rst_p), .rst_n(rst_n), .d(d), .q1(q[0]), .q2(q[1]));\n"
        "  ctrl_b u_b(.clk(clk), .rst_p(rst_p), .rst_n(rst_n), .d(d), .q1(q[2]), .q2(q[3]));\n"
        "endmodule\n";
    writeText(fa, bodyA);
    writeText(fb, bodyB);
    writeText(ftop, bodyTop);

    AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = true;
    opts.yosysPath = yosysExe;
    auto countRtlilR52 = [](const AnalysisResult& r) {
        std::size_t n = 0;
        for (const auto& v : r.violations) {
            if (v.ruleId == "GJB10157.6.2.2" &&
                v.message.find("[RTLIL细化校验]") != std::string::npos) ++n;
        }
        return n;
    };

    const auto rSoloA = Analyzer(opts).analyzePaths({fa});
    const auto rSoloB = Analyzer(opts).analyzePaths({fb});
    const auto rBothAB = Analyzer(opts).analyzePaths({ftop, fa, fb});
    const auto rBothBA = Analyzer(opts).analyzePaths({ftop, fb, fa});
    check(countRtlilR52(rSoloA) == 1, "M0.5-05 solo ip_a/ctrl.v emits 1 RTLIL R-5-2");
    check(countRtlilR52(rSoloB) == 1, "M0.5-05 solo ip_b/ctrl.v emits 1 RTLIL R-5-2");
    check(countRtlilR52(rBothAB) == 2, "M0.5-05 combined [top,a,b] preserves BOTH R-5-2 findings (got " + std::to_string(countRtlilR52(rBothAB)) + ")");
    check(countRtlilR52(rBothBA) == 2, "M0.5-05 combined [top,b,a] preserves BOTH R-5-2 findings (got " + std::to_string(countRtlilR52(rBothBA)) + ")");

    // Same real file with dot-segment AND symlink paths MUST deduplicate to 1 violation!
    {
        AnalysisResult dupRes;
        Violation existing;
        existing.ruleId = "GJB10157.7.2.1";
        existing.severity = Severity::Error;
        existing.file = fa;
        existing.line = 2;
        existing.message = "existing latch";
        dupRes.violations.push_back(existing);

        const std::string dotPath = fpga::core::pathToGenericUtf8(root / "ip_a/../ip_a/ctrl.v");
        const std::string rtlil =
            "{\"creator\":\"Yosys\",\"modules\":{\"ctrl_a\":{\"attributes\":{\"src\":\"" + dotPath + ":1.1\"},"
            "\"ports\":{},\"netnames\":{\"q\":{\"bits\":[2]}},\"cells\":{"
            "\"$l\":{\"type\":\"$dlatch\",\"attributes\":{\"src\":\"" + dotPath + ":2.1\"},"
            "\"port_directions\":{\"Q\":\"output\"},\"connections\":{\"Q\":[2]}}}}}}";
        const auto rep = analyzeRtlilJson(rtlil, opts, dupRes);
        check(rep.executed, "M0.5-05 dot-segment RTLIL analyzed");
        check(dupRes.violations.size() == 1, "M0.5-05 same real file via dot-segment path deduplicates cleanly to 1");
#ifndef _WIN32
        const auto symPath = root / "ctrl_alias.v";
        std::filesystem::create_symlink(fa, symPath);
        const std::string symStr = fpga::core::pathToGenericUtf8(symPath);
        const std::string rtlilSym =
            "{\"creator\":\"Yosys\",\"modules\":{\"ctrl_a\":{\"attributes\":{\"src\":\"" + symStr + ":1.1\"},"
            "\"ports\":{},\"netnames\":{\"q\":{\"bits\":[2]}},\"cells\":{"
            "\"$l\":{\"type\":\"$dlatch\",\"attributes\":{\"src\":\"" + symStr + ":2.1\"},"
            "\"port_directions\":{\"Q\":\"output\"},\"connections\":{\"Q\":[2]}}}}}}";
        const auto repSym = analyzeRtlilJson(rtlilSym, opts, dupRes);
        check(repSym.executed && dupRes.violations.size() == 1,
              "M0.5-05 same real file via symlink deduplicates cleanly to 1");
#endif
    }

    std::filesystem::remove_all(root);
}

void testM05_06_FunctionRecursionIncompletePropagation() {
    using namespace fpga::analysis;
    const auto root = makeTempDir("func_rec");

    // 1. 4095 & 4096 nodes: complete, exact cycle detection
    for (std::size_t n : {std::size_t{4095}, std::size_t{4096}}) {
        for (bool cyc : {false, true}) {
            const auto src = fpga::core::SourceFile(root / "fg.v", fpga::core::HdlLanguage::Verilog, makeFuncGraphVerilog(n, cyc));
            const auto r = detail::functionRecursion(src, fpga::parser::tokenize(src));
            check(!r.incomplete && !r.nodeLimitExceeded, "M0.5-06 n=" + std::to_string(n) + " is complete");
            check(r.cycles.size() == (cyc ? 1U : 0U), "M0.5-06 n=" + std::to_string(n) + " exact cycle count");
        }
    }

    // 2. 4097 & 5000 nodes: CLI text + JSON expose incomplete + node_limit_exceeded!
    for (std::size_t n : {std::size_t{4097}, std::size_t{5000}}) {
        const auto vf = root / ("over_" + std::to_string(n) + ".v");
        writeText(vf, makeFuncGraphVerilog(n, true));
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = false;
        const auto res = Analyzer(opts).analyzePaths({vf});
        bool foundAssessment = false;
        for (const auto& a : res.standardAssessments) {
            if (a.clauseId == "GJB10157.9.3.5") {
                foundAssessment = true;
                check(a.incomplete && a.incompleteReasonCode == "node_limit_exceeded",
                      "M0.5-06 n=" + std::to_string(n) + " assessment marks node_limit_exceeded");
                check(a.state == StandardRuleState::ManualReviewRequired,
                      "M0.5-06 n=" + std::to_string(n) + " state is ManualReviewRequired");
            }
        }
        check(foundAssessment, "M0.5-06 R-12-5 assessment present");
        std::ostringstream jsonOs, textOs;
        fpga::report::writeJson(res, jsonOs);
        fpga::report::writeText(res, textOs);
        check(jsonOs.str().find("\"ruleId\":\"R-12-5\",\"state\":\"manual-review-required\",\"incomplete\":true,\"incompleteReason\":\"node_limit_exceeded\"") != std::string::npos,
              "M0.5-06 JSON exposes machine-readable incomplete & node_limit_exceeded for n=" + std::to_string(n));
        check(textOs.str().find("检查未完成提示") != std::string::npos &&
              textOs.str().find("node_limit_exceeded") != std::string::npos,
              "M0.5-06 CLI text exposes incomplete notice for n=" + std::to_string(n));
    }

    // 3. Unresolved callee MUST NOT be mislabeled as node_limit_exceeded!
    {
        const auto vf = root / "unres.v";
        writeText(vf,
                  "module unres(input wire [7:0] a, output wire [7:0] y);\n"
                  "  function automatic [7:0] f_local(input [7:0] x);\n"
                  "    f_local = external_unknown_fn(x);\n"
                  "  endfunction\n"
                  "  assign y = f_local(a);\n"
                  "endmodule\n");
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = false;
        const auto res = Analyzer(opts).analyzePaths({vf});
        bool checked = false;
        for (const auto& a : res.standardAssessments) {
            if (a.clauseId == "GJB10157.9.3.5") {
                checked = true;
                check(a.incomplete && a.incompleteReasonCode == "unresolved_callee",
                      "M0.5-06 unresolved callee reports unresolved_callee (NOT node_limit_exceeded)");
            }
        }
        check(checked, "M0.5-06 unresolved callee assessment found");
    }

    // 4. Coexistence: file 1 has real recursion cycle + file 2 has 4097 nodes -> Violated preserved AND incomplete attached!
    {
        const auto fCyc = root / "real_cyc.v";
        const auto fOver = root / "over_coex.v";
        writeText(fCyc,
                  "module real_cyc(input wire [7:0] a, output wire [7:0] y);\n"
                  "  function automatic [7:0] fa(input [7:0] x); fa = fb(x); endfunction\n"
                  "  function automatic [7:0] fb(input [7:0] x); fb = fa(x); endfunction\n"
                  "  assign y = fa(a);\n"
                  "endmodule\n");
        writeText(fOver, makeFuncGraphVerilog(4097, true));
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = false;
        const auto res = Analyzer(opts).analyzePaths({fCyc, fOver});
        bool hasR125Viol = false;
        for (const auto& v : res.violations) {
            if (v.ruleId == "GJB10157.9.3.5") hasR125Viol = true;
        }
        check(hasR125Viol, "M0.5-06 coexistence preserves discovered R-12-5 cycle violation");
        bool coexOk = false;
        for (const auto& a : res.standardAssessments) {
            if (a.clauseId == "GJB10157.9.3.5") {
                coexOk = (a.state == StandardRuleState::Violated && a.incomplete && a.incompleteReasonCode == "node_limit_exceeded");
            }
        }
        check(coexOk, "M0.5-06 coexistence keeps state=Violated AND incomplete=true (no downgrade!)");
    }

    std::filesystem::remove_all(root);
}

} // namespace

int main() {
    testM05_06_FunctionRecursionIncompletePropagation();
    const auto yosys = locateTestYosys();
    if (!yosys) {
        std::cerr << "[FAIL] Could not locate bundled/system Yosys for M0.5 tests\n";
        return 1;
    }
    testM05_01_02_YosysTclParamsMacrosIncludes(*yosys);
    testM05_03_04_BypassPrivateTempConcurrency(*yosys);
    testM05_05_CrossDirSameFilenameDedup(*yosys);
    if (gFailures == 0) {
        std::cout << "ALL M0.5 CORRECTNESS UNIT TESTS PASSED\n";
        return 0;
    }
    std::cerr << "M0.5 CORRECTNESS UNIT TESTS FAILED: " << gFailures << " failure(s)\n";
    return 1;
}
