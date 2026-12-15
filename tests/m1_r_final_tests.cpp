#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

void writeFile(const fs::path& p, std::string_view content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    f.flush();
}

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

fs::path findBundledYosys() {
    if (const char* env = std::getenv("FPGA_TEST_YOSYS_PATH"); env && *env) {
        const fs::path p = core::pathFromUtf8(env);
        if (fs::exists(p)) return p;
    }
    const fs::path srcRoot = core::pathFromUtf8(FPGA_SOURCE_DIR);
    const fs::path macBundled =
        srcRoot / "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    if (fs::exists(macBundled)) return macBundled;
    if (auto found = analysis::findYosysExecutable()) return *found;
    return {};
}

struct TempGuard {
    fs::path root;
    explicit TempGuard(const std::string& tag) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("fpga_m1rf_unit_" + tag + "_" + std::to_string(ns));
        std::error_code ec;
        fs::create_directories(root, ec);
    }
    ~TempGuard() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct CwdGuard {
    fs::path orig;
    explicit CwdGuard(const fs::path& target) : orig(fs::current_path()) {
        fs::current_path(target);
    }
    ~CwdGuard() {
        std::error_code ec;
        fs::current_path(orig, ec);
    }
};

using ViolKey = std::tuple<std::string, int, std::string, std::size_t, std::size_t, std::string>;

std::map<ViolKey, int> violationMultiset(const analysis::AnalysisResult& r) {
    std::map<ViolKey, int> m;
    for (const auto& v : r.violations) {
        ViolKey k{
            v.ruleId,
            static_cast<int>(v.severity),
            core::pathToGenericUtf8(v.file),
            v.line,
            v.column,
            v.message,
        };
        m[k] += 1;
    }
    return m;
}

int countRule(const analysis::AnalysisResult& r, std::string_view ruleId) {
    int n = 0;
    for (const auto& v : r.violations) {
        if (v.ruleId == ruleId) ++n;
    }
    return n;
}

analysis::AnalysisResult runAnalyze(const fs::path& topFile,
                                    const std::vector<fs::path>& incDirs,
                                    const fs::path& yosysBin,
                                    const fs::path& cacheDir,
                                    bool refresh = false) {
    analysis::AnalysisOptions opt;
    opt.standardId = "GJB10157-2021";
    opt.mandatoryOnly = true;
    opt.enableYosysBackend = true;
    opt.yosysPath = yosysBin;
    opt.includeDirectories = incDirs;
    if (!cacheDir.empty()) {
        opt.yosysCacheDir = cacheDir;
        opt.refreshYosysCache = refresh;
    }
    analysis::Analyzer analyzer(opt);
    return analyzer.analyzePaths({topFile});
}

bool createDirAlias(const fs::path& absTarget, const fs::path& linkPath) {
#ifdef _WIN32
    const std::string cmd = "cmd /C mklink /J \"" + core::pathToUtf8(linkPath) + "\" \"" +
                            core::pathToUtf8(absTarget) + "\" >NUL 2>&1";
    return std::system(cmd.c_str()) == 0;
#else
    std::error_code ec;
    const fs::path rel = fs::relative(absTarget, linkPath.parent_path(), ec);
    fs::create_directory_symlink(ec ? absTarget : rel, linkPath, ec);
    return !ec;
#endif
}

void removeDirAlias(const fs::path& linkPath) {
    std::error_code ec;
    fs::remove(linkPath, ec);
}

void testCounterexampleA_R52_SymlinkDotDot(const fs::path& yosysBin) {
    std::cout << "[1/5] M1-R-F01 Counterexample A (R-5-2 false negative via -I alias/..)...\n";
    TempGuard tg("ce_a");
    const fs::path proj = tg.root / "project";
    const fs::path cwd = tg.root / "work_cwd";
    const fs::path cacheDir = tg.root / "cache_root";
    fs::create_directories(proj / "src");
    fs::create_directories(proj / "inc");
    fs::create_directories(proj / "real/next");
    fs::create_directories(cwd);
#ifdef _WIN32
    // On Windows Win32, `alias\..` collapses lexically before Junction traversal;
    // point Junction `alias` directly to `real` and pass `-I proj/alias` to test real NTFS Junction shadowing.
    check(createDirAlias(proj / "real", proj / "alias"), "CE-A create dir alias");
#else
    check(createDirAlias(proj / "real/next", proj / "alias"), "CE-A create dir alias");
#endif

    const fs::path topV = proj / "src/top.v";
    writeFile(topV,
              "`timescale 1ns/1ps\n"
              "`define HDR \"hidden.vh\"\n"
              "`include `HDR\n"
              "module ce_a_top(input wire clk_i, input wire rst_n, input wire d_i, output reg q1_o, output reg q2_o);\n"
              "  always @(posedge clk_i or `RST_EDGE) begin\n"
              "    if (`RST_COND) q1_o <= 1'b0; else q1_o <= d_i;\n"
              "  end\n"
              "  always @(posedge clk_i or negedge rst_n) begin\n"
              "    if (!rst_n) q2_o <= 1'b0; else q2_o <= q1_o;\n"
              "  end\n"
              "endmodule\n");
    writeFile(proj / "inc/hidden.vh", "`define RST_EDGE negedge rst_n\n`define RST_COND !rst_n\n");

    CwdGuard cg(cwd);
#ifdef _WIN32
    const std::vector<fs::path> incs = {proj / "alias", proj / "inc"};
#else
    const std::vector<fs::path> incs = {proj / "alias/..", proj / "inc"};
#endif

    const auto r1 = runAnalyze(topV, incs, yosysBin, cacheDir);
    const auto r1Truth = runAnalyze(topV, incs, yosysBin, {});
    check(r1.yosysBackendExecuted && countRule(r1, "GJB10157.6.2.2") == 0, "CE-A step1 clean R-5-2 == 0");
    check(violationMultiset(r1) == violationMultiset(r1Truth), "CE-A step1 exact business equiv");

#if defined(FPGA_HAS_RUST_KERNEL)
    check(r1.yosysCache.outcome == "miss_committed", "CE-A step1 committed");
    const auto r2 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r2.yosysCache.outcome == "hit" && !r2.yosysProcessSpawned, "CE-A step2 hit with 0 spawns");
    check(violationMultiset(r2) == violationMultiset(r1Truth), "CE-A step2 exact business equiv");

    // Add higher-priority real/hidden.vh causing R-5-2 reset polarity conflict!
    writeFile(proj / "real/hidden.vh", "`define RST_EDGE posedge rst_n\n`define RST_COND rst_n\n");
    const auto r3 = runAnalyze(topV, incs, yosysBin, cacheDir);
    const auto r3Truth = runAnalyze(topV, incs, yosysBin, {});
    check(r3.yosysCache.outcome != "hit" && r3.yosysProcessSpawned,
          "CE-A step3 MUST NOT stale-hit after adding real/hidden.vh (got " + r3.yosysCache.outcome + ")");
    check(countRule(r3, "GJB10157.6.2.2") == 1 && countRule(r3Truth, "GJB10157.6.2.2") == 1, "CE-A step3 detects R-5-2");
    check(violationMultiset(r3) == violationMultiset(r3Truth), "CE-A step3 exact business equiv");

    // Repeat hit on real/hidden.vh
    const auto r4 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r4.yosysCache.outcome == "hit" && !r4.yosysProcessSpawned, "CE-A step4 hit after resynth");
    check(violationMultiset(r4) == violationMultiset(r3Truth), "CE-A step4 exact business equiv");

    // Delete real/hidden.vh -> must fall back to inc/hidden.vh (R-5-2 == 0)
    fs::remove(proj / "real/hidden.vh");
    const auto r5 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r5.yosysCache.outcome != "hit" && countRule(r5, "GJB10157.6.2.2") == 0, "CE-A step5 delete invalidates");
    check(violationMultiset(r5) == violationMultiset(r1Truth), "CE-A step5 exact business equiv");

    // Restore real/hidden.vh -> must re-detect R-5-2 == 1
    writeFile(proj / "real/hidden.vh", "`define RST_EDGE posedge rst_n\n`define RST_COND rst_n\n");
    const auto r6 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r6.yosysCache.outcome != "hit" && countRule(r6, "GJB10157.6.2.2") == 1, "CE-A step6 restore invalidates");
    check(violationMultiset(r6) == violationMultiset(r3Truth), "CE-A step6 exact business equiv");
#else
    check(r1.yosysCache.outcome == "unsupported_rust_off", "Rust OFF bypasses cleanly");
    check(!fs::exists(cacheDir / "fpga_analyzer_yosys_l2_v3"), "Rust OFF creates no v3 dir");
#endif
}

void testCounterexampleB_R71_SymlinkDotDot(const fs::path& yosysBin) {
    std::cout << "[2/5] M1-R-F01 Counterexample B (R-7-1 false positive via -I alias/..)...\n";
    TempGuard tg("ce_b");
    const fs::path proj = tg.root / "project";
    const fs::path cwd = tg.root / "work_cwd";
    const fs::path cacheDir = tg.root / "cache_root";
    fs::create_directories(proj / "src");
    fs::create_directories(proj / "inc");
    fs::create_directories(proj / "real/next");
    fs::create_directories(cwd);
#ifdef _WIN32
    check(createDirAlias(proj / "real", proj / "alias"), "CE-B create dir alias");
#else
    check(createDirAlias(proj / "real/next", proj / "alias"), "CE-B create dir alias");
#endif

    const fs::path topV = proj / "src/top.v";
    writeFile(topV,
              "`timescale 1ns/1ps\n"
              "`define HDR \"hidden.vh\"\n"
              "`include `HDR\n"
              "module ce_b_top(input wire sel_i, input wire d_i, output reg q_o);\n"
              "  always @(*) begin\n"
              "    if (sel_i) begin q_o = d_i; end `ELSE_BRANCH\n"
              "  end\n"
              "endmodule\n");
    writeFile(proj / "inc/hidden.vh", "`define ELSE_BRANCH\n");

    CwdGuard cg(cwd);
#ifdef _WIN32
    const std::vector<fs::path> incs = {proj / "alias", proj / "inc"};
#else
    const std::vector<fs::path> incs = {proj / "alias/..", proj / "inc"};
#endif

    const auto r1 = runAnalyze(topV, incs, yosysBin, cacheDir);
    const auto r1Truth = runAnalyze(topV, incs, yosysBin, {});
    check(r1.yosysBackendExecuted && countRule(r1, "GJB10157.7.2.1") == 1, "CE-B step1 latch R-7-1 == 1");
    check(violationMultiset(r1) == violationMultiset(r1Truth), "CE-B step1 exact business equiv");

#if defined(FPGA_HAS_RUST_KERNEL)
    check(r1.yosysCache.outcome == "miss_committed", "CE-B step1 committed");
    const auto r2 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r2.yosysCache.outcome == "hit" && !r2.yosysProcessSpawned, "CE-B step2 hit");

    // Add real/hidden.vh completing else branch -> R-7-1 disappears!
    writeFile(proj / "real/hidden.vh", "`define ELSE_BRANCH else begin q_o = 1'b0; end\n");
    const auto r3 = runAnalyze(topV, incs, yosysBin, cacheDir);
    const auto r3Truth = runAnalyze(topV, incs, yosysBin, {});
    check(r3.yosysCache.outcome != "hit" && r3.yosysProcessSpawned,
          "CE-B step3 MUST NOT stale-hit after adding real/hidden.vh (got " + r3.yosysCache.outcome + ")");
    check(countRule(r3, "GJB10157.7.2.1") == 0 && countRule(r3Truth, "GJB10157.7.2.1") == 0, "CE-B step3 clears R-7-1");
    check(violationMultiset(r3) == violationMultiset(r3Truth), "CE-B step3 exact business equiv");

    // Delete -> R-7-1 returns; restore -> R-7-1 disappears again
    fs::remove(proj / "real/hidden.vh");
    const auto r4 = runAnalyze(topV, incs, yosysBin, cacheDir);
    check(r4.yosysCache.outcome != "hit" && countRule(r4, "GJB10157.7.2.1") == 1, "CE-B step4 delete restores R-7-1");
    check(violationMultiset(r4) == violationMultiset(r1Truth), "CE-B step4 exact business equiv");
#endif
}

void testSymlinkRepointingNestedAndReadmem(const fs::path& yosysBin) {
    std::cout << "[3/5] M1-R-F01 T08/T09/T10: Symlink repointing, nested include, & $readmemh via alias/.....\n";
    TempGuard tg("repoint_nested_rom");
    const fs::path proj = tg.root / "project";
    const fs::path cacheDir = tg.root / "cache_root";
    fs::create_directories(proj / "dir_a/next");
    fs::create_directories(proj / "dir_b/next");
#ifdef _WIN32
    check(createDirAlias(proj / "dir_a", proj / "alias"), "T08 create initial dir alias");
#else
    check(createDirAlias(proj / "dir_a/next", proj / "alias"), "T08 create initial dir alias");
#endif

    // Nested include via dir alias: top.v -> outer.vh -> inner.vh
    writeFile(proj / "dir_a/outer.vh", "`include \"inner.vh\"\n");
    writeFile(proj / "dir_a/inner.vh", "`define ELSE_BRANCH\n");
    writeFile(proj / "dir_b/outer.vh", "`include \"inner.vh\"\n");
    writeFile(proj / "dir_b/inner.vh", "`define ELSE_BRANCH else begin q_o = 1'b0; end\n");

    const fs::path topNested = proj / "top_nested.v";
#ifdef _WIN32
    const std::string outerInc = "alias/outer.vh";
    const std::string romRelStr = "alias/rom.hex";
#else
    const std::string outerInc = "alias/../outer.vh";
    const std::string romRelStr = "alias/../rom.hex";
#endif
    writeFile(topNested,
              "`timescale 1ns/1ps\n"
              "`include \"" + outerInc + "\"\n"
              "module top_nested(input wire sel_i, input wire d_i, output reg q_o);\n"
              "  always @(*) begin if (sel_i) begin q_o = d_i; end `ELSE_BRANCH end\n"
              "endmodule\n");

    CwdGuard cg(proj);
    const auto n1 = runAnalyze(topNested, {}, yosysBin, cacheDir);
    check(n1.yosysBackendExecuted && countRule(n1, "GJB10157.7.2.1") == 1, "Nested alias/.. initial R-7-1 == 1");
#if defined(FPGA_HAS_RUST_KERNEL)
    check(n1.yosysCache.outcome == "miss_committed", "Nested alias/.. committed");
    const auto n2 = runAnalyze(topNested, {}, yosysBin, cacheDir);
    check(n2.yosysCache.outcome == "hit" && !n2.yosysProcessSpawned, "Nested alias/.. hit");

    // Re-point alias from dir_a -> dir_b (NOTE: alias is NOT in -I, only inside `include!)
    removeDirAlias(proj / "alias");
#ifdef _WIN32
    check(createDirAlias(proj / "dir_b", proj / "alias"), "T08 repoint dir alias");
#else
    check(createDirAlias(proj / "dir_b/next", proj / "alias"), "T08 repoint dir alias");
#endif
    const auto n3 = runAnalyze(topNested, {}, yosysBin, cacheDir);
    const auto n3Truth = runAnalyze(topNested, {}, yosysBin, {});
    check(n3.yosysCache.outcome != "hit" && countRule(n3, "GJB10157.7.2.1") == 0,
          "T08 symlink repointing MUST invalidate nested include cache");
    check(violationMultiset(n3) == violationMultiset(n3Truth), "T08 exact business equiv");

    // T10: $readmemh through alias
    writeFile(proj / "dir_b/rom.hex", "AA\n55\n");
    const fs::path topRom = proj / "top_rom.v";
    writeFile(topRom,
              "`timescale 1ns/1ps\n"
              "module top_rom(input wire a_i, output wire [7:0] y_o);\n"
              "  reg [7:0] mem [0:1];\n"
              "  initial $readmemh(\"" + romRelStr + "\", mem);\n"
              "  assign y_o = mem[a_i];\n"
              "endmodule\n");
    const auto rm1 = runAnalyze(topRom, {}, yosysBin, cacheDir);
    check(rm1.yosysBackendExecuted && rm1.yosysCache.outcome == "miss_committed", "T10 readmem alias/.. committed");
    const auto rm2 = runAnalyze(topRom, {}, yosysBin, cacheDir);
    check(rm2.yosysCache.outcome == "hit" && !rm2.yosysProcessSpawned, "T10 readmem alias/.. hit");

    // Delete dir_b/rom.hex -> MUST invalidate and fail Yosys cleanly (not stale hit!)
    fs::remove(proj / "dir_b/rom.hex");
    const auto rm3 = runAnalyze(topRom, {}, yosysBin, cacheDir);
    const auto rm3Truth = runAnalyze(topRom, {}, yosysBin, {});
    check(rm3.yosysCache.outcome != "hit" && !rm3.yosysBackendExecuted && !rm3Truth.yosysBackendExecuted,
          "T10 deleting rom.hex via alias/.. invalidates and matches uncached failure");
#endif
}

void testV1V2IsolationAndNonRegularCandidateBypass(const fs::path& yosysBin) {
    std::cout << "[4/5] M1-R-F02 T11: v1 & v2 pre-populated isolation + non-regular candidate bypass...\n";
    TempGuard tg("v1_v2_iso");
    const fs::path cacheDir = tg.root / "shared_cache";
    const fs::path v1File = cacheDir / "fpga_analyzer_yosys_l2_v1/entries/old_v1.manifest.json";
    const fs::path v2File = cacheDir / "fpga_analyzer_yosys_l2_v2/entries/old_v2.manifest.json";
    writeFile(v1File, "{\"format_version\":1,\"legacy\":\"v1\"}");
    writeFile(v2File, "{\"format_version\":2,\"legacy\":\"v2\"}");
    const std::string v1Before = readFile(v1File);
    const std::string v2Before = readFile(v2File);

    const fs::path topV = tg.root / "simple.v";
    writeFile(topV,
              "`timescale 1ns/1ps\n"
              "module simple(input wire clk_i, input wire d_i, output reg q_o);\n"
              "  always @(posedge clk_i) q_o <= d_i;\n"
              "endmodule\n");
    const auto r1 = runAnalyze(topV, {}, yosysBin, cacheDir);
#if defined(FPGA_HAS_RUST_KERNEL)
    check(r1.yosysCache.outcome == "miss_committed", "v3 cold commit succeeds alongside v1/v2");
    check(fs::exists(cacheDir / "fpga_analyzer_yosys_l2_v3"), "v3 namespace directory created");
    const auto r2 = runAnalyze(topV, {}, yosysBin, cacheDir);
    check(r2.yosysCache.outcome == "hit" && !r2.yosysProcessSpawned, "v3 hot hit succeeds");
    const auto r3 = runAnalyze(topV, {}, yosysBin, cacheDir, /*refresh=*/true);
    check(r3.yosysCache.outcome == "refresh_committed" && r3.yosysProcessSpawned, "v3 refresh works");
    check(readFile(v1File) == v1Before, "v1 legacy file byte-for-byte untouched");
    check(readFile(v2File) == v2Before, "v2 legacy file byte-for-byte untouched");

#ifndef _WIN32
    // Non-regular broken symlink sitting at higher-priority candidate path -> Yosys falls through to low_inc,
    // while our pre-discovery sees the non-absent symlink_status and safely bypasses L2 (never false hit)!
    const fs::path proj = tg.root / "nonreg_proj";
    fs::create_directories(proj / "high_inc");
    fs::create_symlink(proj / "does_not_exist_target.vh", proj / "high_inc/hidden.vh");
    writeFile(proj / "low_inc/hidden.vh", "`define X 1'b1\n");
    const fs::path topNr = proj / "top.v";
    writeFile(topNr, "`include \"hidden.vh\"\nmodule t(output wire y); assign y = `X; endmodule\n");
    CwdGuard cg(proj);
    const auto nr = runAnalyze(topNr, {proj / "high_inc", proj / "low_inc"}, yosysBin, cacheDir);
    const auto nrTruth = runAnalyze(topNr, {proj / "high_inc", proj / "low_inc"}, yosysBin, {});
    check(nr.yosysCache.outcome == "bypassed",
          "Broken symlink occupying higher-priority candidate triggers safe conservative bypass (got " +
              nr.yosysCache.outcome + ")");
    check(violationMultiset(nr) == violationMultiset(nrTruth), "Broken symlink candidate exact business equiv");
#endif
#else
    check(r1.yosysCache.outcome == "unsupported_rust_off", "Rust OFF bypass");
    check(readFile(v1File) == v1Before && readFile(v2File) == v2Before, "Rust OFF untouched v1/v2");
#endif
}

void testSmokeSummary() {
    std::cout << "[5/5] M1-R-Final unit suite checks complete.\n";
}

} // namespace

int main() {
    const fs::path yosysBin = findBundledYosys();
    if (yosysBin.empty()) {
        std::cerr << "[FAIL] Bundled/test Yosys not found (set FPGA_TEST_YOSYS_PATH); refusing silent skip.\n";
        return 1;
    }
    testCounterexampleA_R52_SymlinkDotDot(yosysBin);
    testCounterexampleB_R71_SymlinkDotDot(yosysBin);
    testSymlinkRepointingNestedAndReadmem(yosysBin);
    testV1V2IsolationAndNonRegularCandidateBypass(yosysBin);
    testSmokeSummary();
    std::cout << "M1-R-Final unit tests completed with failures=" << gFailures << "\n";
    return gFailures == 0 ? 0 : 1;
}
