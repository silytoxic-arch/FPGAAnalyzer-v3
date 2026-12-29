#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/completeness.h"
#include "analysis/report_diff.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[M3-B-R FAIL] " << msg << '\n';
        ++g_failures;
    } else {
        std::cout << "[M3-B-R PASS] " << msg << '\n';
    }
}

void writeTextFile(const fs::path& p, std::string_view text) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string readTextFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

int runCli(const std::vector<std::string>& args, std::string& outStr, std::string& errStr) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream out, err;
    const int rc = cli::run(views, out, err);
    outStr = out.str();
    errStr = err.str();
    return rc;
}

std::optional<fs::path> findRealYosys() {
    if (const char* envY = std::getenv("FPGA_TEST_YOSYS_PATH"); envY && envY[0] != '\0') {
        const fs::path p = core::pathFromUtf8(envY);
        if (fs::is_regular_file(p)) return p;
    }
    if (const auto found = analysis::findYosysExecutable(std::nullopt)) return found;
    return std::nullopt;
}

struct ScopedCwd {
    fs::path prev;
    explicit ScopedCwd(const fs::path& next) : prev(fs::current_path()) { fs::current_path(next); }
    ~ScopedCwd() {
        std::error_code ec;
        fs::current_path(prev, ec);
    }
};

constexpr std::string_view kDefsVh = "`define N 8\n";
constexpr std::string_view kMainV =
    "`include \"defs.vh\"\n"
    "module top(input wire [`N-1:0] a);\n"
    "endmodule\n";
constexpr std::string_view kCleanV =
    "module top(input wire clk, input wire d, output reg q);\n"
    "  always @(posedge clk) q <= d;\n"
    "endmodule\n";
constexpr std::string_view kLatchV =
    "module top(input wire en, input wire d, output reg q);\n"
    "  always @(*) begin\n"
    "    if (en) q = d;\n"
    "  end\n"
    "endmodule\n";

void testR01ProtectedInputsAndDependencies(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    const auto dir = root / "r01";
    fs::create_directories(dir);

    // 1. Exact original repro: main.v includes defs.vh -> -o defs.vh rejected in BOTH strict and default modes!
    {
        const auto p = dir / "orig_repro";
        writeTextFile(p / "defs.vh", kDefsVh);
        writeTextFile(p / "main.v", kMainV);
        ScopedCwd cwdGuard(p);

        std::string o, e;
        const int rcStrict = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "--require-complete-analysis", "main.v", "-o", "defs.vh"}, o, e);
        check(rcStrict == 2 && readTextFile(p / "defs.vh") == kDefsVh && !e.empty(),
              "R01 exact repro strict mode rejects -o defs.vh with exit 2 and preserves defs.vh");

        const int rcDef = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                  "--fail-on", "none", "main.v", "-o", "defs.vh"}, o, e);
        check(rcDef == 2 && readTextFile(p / "defs.vh") == kDefsVh,
              "R01 exact repro default mode rejects -o defs.vh with exit 2 and preserves defs.vh");

        // Relative path ./defs.vh
        const int rcRel = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                  "--fail-on", "none", "main.v", "-o", "./defs.vh"}, o, e);
        check(rcRel == 2 && readTextFile(p / "defs.vh") == kDefsVh,
              "R01 relative path -o ./defs.vh rejected with exit 2");

        // Case-insensitive alias on macOS/Windows (if filesystem folds DEFS.VH == defs.vh)
        if (core::pathsResolveToSameTarget(p / "defs.vh", p / "DEFS.VH")) {
            const int rcCase = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                       "--fail-on", "none", "main.v", "-o", "DEFS.VH"}, o, e);
            check(rcCase == 2 && readTextFile(p / "defs.vh") == kDefsVh,
                  "R01 case-alias -o DEFS.VH rejected with exit 2 on case-insensitive FS");
        }

        // Hardlink alias to defs.vh
        const auto hlPath = p / "hardlink_defs.json";
        std::error_code hlEc;
        fs::create_hard_link(p / "defs.vh", hlPath, hlEc);
        if (!hlEc && core::pathsResolveToSameTarget(p / "defs.vh", hlPath)) {
            const int rcHl = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "main.v", "-o", core::pathToUtf8(hlPath)}, o, e);
            check(rcHl == 2 && readTextFile(p / "defs.vh") == kDefsVh,
                  "R01 hardlink alias hardlink_defs.json -> defs.vh rejected with exit 2");
        }

        // Symlink alias to defs.vh (where OS/privileges allow)
        const auto slPath = p / "sym_defs.json";
        std::error_code slEc;
        fs::create_symlink(p / "defs.vh", slPath, slEc);
        if (!slEc && core::pathsResolveToSameTarget(p / "defs.vh", slPath)) {
            const int rcSl = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "main.v", "-o", core::pathToUtf8(slPath)}, o, e);
            check(rcSl == 2 && readTextFile(p / "defs.vh") == kDefsVh,
                  "R01 symlink alias sym_defs.json -> defs.vh rejected with exit 2");
        }

        // Directory symlink alias to project dir
        const auto dirSym = dir / "orig_repro_dir_alias";
        std::error_code dslEc;
        fs::create_directory_symlink(p, dirSym, dslEc);
        if (!dslEc && core::pathsResolveToSameTarget(p / "defs.vh", dirSym / "defs.vh")) {
            const int rcDsl = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                      "--fail-on", "none", "main.v", "-o", core::pathToUtf8(dirSym / "defs.vh")}, o, e);
            check(rcDsl == 2 && readTextFile(p / "defs.vh") == kDefsVh,
                  "R01 directory symlink alias rejected with exit 2");
        }

        // Retry with safe target succeeds cleanly!
        const int rcSafe = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--require-complete-analysis", "main.v", "-o", "safe_out.json"}, o, e);
        check(rcSafe == 0 && fs::is_regular_file(p / "safe_out.json") && readTextFile(p / "defs.vh") == kDefsVh,
              "R01 safe target succeeds after rejection and defs.vh remains intact");
    }

    // 2. Nested include, macro-expanded include, external -I header, and actual $readmemh ROM!
    {
        const auto p = dir / "deep_deps";
        const auto extInc = dir / "external_inc";
        writeTextFile(extInc / "ext_leaf.inc", "`define EXT_W 4\n");
        writeTextFile(p / "nested_mid.vh", "`include \"ext_leaf.inc\"\n");
        writeTextFile(p / "macro_hdr.dat", "`define M_VAL 4'hA\n");
        const std::string kRomData = "01\n02\n03\n04\n";
        writeTextFile(p / "rom_init.txt", kRomData);
        writeTextFile(p / "top_deps.v",
            "`define MHDR \"macro_hdr.dat\"\n"
            "`include \"nested_mid.vh\"\n"
            "`include `MHDR\n"
            "module top_deps(input wire [1:0] a, output wire [7:0] y);\n"
            "  reg [7:0] mem [0:3];\n"
            "  initial $readmemh(\"rom_init.txt\", mem);\n"
            "  assign y = mem[a];\n"
            "endmodule\n");
        ScopedCwd cwdGuard(p);
        std::string o, e;
        const std::vector<std::pair<std::string, fs::path>> targets = {
            {"nested_mid.vh", p / "nested_mid.vh"},
            {"ext_leaf.inc", extInc / "ext_leaf.inc"},
            {"macro_hdr.dat", p / "macro_hdr.dat"},
            {"rom_init.txt", p / "rom_init.txt"},
        };
        for (const auto& [label, target] : targets) {
            const std::string before = readTextFile(target);
            const int rc = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "-I", core::pathToUtf8(extInc),
                                   "top_deps.v", "-o", core::pathToUtf8(target)}, o, e);
            check(rc == 2 && readTextFile(target) == before,
                  "R01 protects dependency (" + label + ") regardless of extension");
        }

        // Baseline, hierarchy XML, and ruleset export collisions
        check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "-I", core::pathToUtf8(extInc),
                      "top_deps.v", "--write-baseline", core::pathToUtf8(p / "rom_init.txt")}, o, e) == 2 &&
              readTextFile(p / "rom_init.txt") == kRomData,
              "R01 --write-baseline refuses overwriting ROM dependency");
        check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "-I", core::pathToUtf8(extInc),
                      "top_deps.v", "--export-hierarchy-xml", core::pathToUtf8(extInc / "ext_leaf.inc")}, o, e) == 2,
              "R01 --export-hierarchy-xml refuses overwriting external -I header");
        check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "-I", core::pathToUtf8(extInc),
                      "top_deps.v", "--export-ruleset", core::pathToUtf8(p / "macro_hdr.dat")}, o, e) == 2,
              "R01 --export-ruleset refuses overwriting macro-expanded header");

        // Multi-output where ONLY the LAST output conflicts -> NONE of the earlier outputs may be created!
        const auto moBase = p / "mo_baseline.json";
        const auto moXml = p / "mo_hier.xml";
        const auto moRules = p / "mo_rules.json";
        const int rcMulti = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                    "--fail-on", "none", "-I", core::pathToUtf8(extInc),
                                    "--write-baseline", core::pathToUtf8(moBase),
                                    "--export-hierarchy-xml", core::pathToUtf8(moXml),
                                    "--export-ruleset", core::pathToUtf8(moRules),
                                    "-o", core::pathToUtf8(p / "rom_init.txt"),
                                    "top_deps.v"}, o, e);
        check(rcMulti == 2 && !fs::exists(moBase) && !fs::exists(moXml) && !fs::exists(moRules) &&
              readTextFile(p / "rom_init.txt") == kRomData,
              "R01 multi-output pre-check leaves ALL non-existent outputs absent when last output conflicts");
    }

    // 3. Static FPGACACHE5 hit + dependency edit recompute + Yosys L2 hit (Rust ON)
    {
        const auto p = dir / "cache_dep_guard";
        const auto diskCache = p / "fpgacache5";
        writeTextFile(p / "defs.vh", kDefsVh);
        writeTextFile(p / "main.v", kMainV);
        ScopedCwd cwdGuard(p);
        std::string o, e;
        // Cold run to populate FPGACACHE5
        const int rcCold = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--cache-dir", core::pathToUtf8(diskCache),
                                   "-o", "safe1.json", "main.v"}, o, e);
        check(rcCold == 0 && fs::is_regular_file(p / "safe1.json"), "R01 cold run populates FPGACACHE5 cleanly");
        // Cache HIT path attempting to overwrite defs.vh MUST be refused!
        const int rcHitBlock = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                       "--fail-on", "none", "--cache-dir", core::pathToUtf8(diskCache),
                                       "-o", "defs.vh", "main.v"}, o, e);
        check(rcHitBlock == 2 && readTextFile(p / "defs.vh") == kDefsVh,
              "R01 FPGACACHE5 cache hit still refuses overwriting defs.vh");
        // Edit defs.vh -> recompute -> still refuses overwriting defs.vh!
        const std::string kDefsV2 = "`define N 16\n";
        writeTextFile(p / "defs.vh", kDefsV2);
        const int rcEdited = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "--cache-dir", core::pathToUtf8(diskCache),
                                     "-o", "defs.vh", "main.v"}, o, e);
        check(rcEdited == 2 && readTextFile(p / "defs.vh") == kDefsV2,
              "R01 after dependency change recompute still refuses overwriting defs.vh");

#if defined(FPGA_HAS_RUST_KERNEL)
        if (yosysBin) {
            const auto l2Cache = p / "yosys_l2";
            const int rcY1 = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                     "--yosys-cache-dir", core::pathToUtf8(l2Cache),
                                     "-o", "ysafe1.json", "main.v"}, o, e);
            check(rcY1 == 0, "R01 Yosys cold run builds L2 cache cleanly");
            const int rcY2Hit = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                        "--fail-on", "none", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                        "--yosys-cache-dir", core::pathToUtf8(l2Cache),
                                        "-o", "ysafe2.json", "main.v"}, o, e);
            const auto y2Doc = core::parseJson(readTextFile(p / "ysafe2.json"));
            check(rcY2Hit == 0 && y2Doc.ok() &&
                  *y2Doc.value->field("yosysCache")->field("outcome")->asString() == "hit",
                  "R01 Yosys L2 hit confirmed on safe output");
            const int rcYHitBlock = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                            "--fail-on", "none", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                                            "--yosys-cache-dir", core::pathToUtf8(l2Cache),
                                            "-o", "defs.vh", "main.v"}, o, e);
            check(rcYHitBlock == 2 && readTextFile(p / "defs.vh") == kDefsV2,
                  "R01 Yosys L2 cache hit still refuses overwriting defs.vh");
        }
#endif
    }
}

void testR04RepeatedLegitimateReportOutput(const fs::path& root) {
    const auto p = root / "r04_proj";
    writeTextFile(p / "top.v", kCleanV);
    ScopedCwd cwdGuard(p);
    std::string o, e;

    // 1. Run 1 (create), Run 2 (repeat identical), Run 3 (after HDL modification) -> ALL exit 0!
    const int rc1 = runCli({"--format", "json", "--fail-on", "none", "-o", "result.json", "."}, o, e);
    const auto d1 = core::parseJson(readTextFile(p / "result.json"));
    const int rc2 = runCli({"--format", "json", "--fail-on", "none", "-o", "result.json", "."}, o, e);
    const auto d2 = core::parseJson(readTextFile(p / "result.json"));
    writeTextFile(p / "top.v", kLatchV);
    const int rc3 = runCli({"--format", "json", "--fail-on", "none", "-o", "result.json", "."}, o, e);
    const auto d3 = core::parseJson(readTextFile(p / "result.json"));

    check(rc1 == 0 && rc2 == 0 && rc3 == 0 && d1.ok() && d2.ok() && d3.ok(),
          "R04 repeated `-o result.json .` succeeds 3 times in project directory");
    check(d1.ok() && *d1.value->field("summary")->field("filesAnalyzed")->asInt() == 1 &&
          d2.ok() && *d2.value->field("summary")->field("filesAnalyzed")->asInt() == 1 &&
          d3.ok() && *d3.value->field("summary")->field("filesAnalyzed")->asInt() == 1,
          "R04 never counts result.json as an HDL input");
    check(d3.ok() && d3.value->field("violations")->asArray()->size() >
          d1.value->field("violations")->asArray()->size(),
          "R04 Run 3 updated report reflects modified HDL input");

    // Subdirectory & absolute path & FPGACACHE5 hit
    const int rcSub1 = runCli({"--format", "json", "--fail-on", "none", "-o", "sub/out.json", "."}, o, e);
    const int rcSub2 = runCli({"--format", "json", "--fail-on", "none", "-o", core::pathToUtf8(p / "sub/out.json"), "."}, o, e);
    check(rcSub1 == 0 && rcSub2 == 0, "R04 subdirectory & absolute report path repeated writes succeed");

    const auto cdir = root / "r04_cache";
    const int rcC1 = runCli({"--format", "json", "--fail-on", "none", "--cache-dir", core::pathToUtf8(cdir), "-o", "result.json", "."}, o, e);
    const int rcC2 = runCli({"--format", "json", "--fail-on", "none", "--cache-dir", core::pathToUtf8(cdir), "-o", "result.json", "."}, o, e);
    check(rcC1 == 0 && rcC2 == 0, "R04 repeated `-o result.json .` works with FPGACACHE5 disk cache hit");

    // Re-reject when result.json IS actually a compare-report, config, or alias to top.v!
    check(runCli({"--format", "json", "--fail-on", "none", "--compare-report", "result.json", "-o", "result.json", "."}, o, e) == 2,
          "R04 rejects -o result.json when result.json is also --compare-report");
    writeTextFile(p / "myconf.json", "standard = GJB10157-2021\n");
    check(runCli({"--config", "myconf.json", "--format", "json", "--fail-on", "none", "-o", "myconf.json", "."}, o, e) == 2,
          "R04 rejects -o myconf.json when myconf.json is --config");

    // Fault injection: ReplaceFailure preserves previous valid result.json byte-for-byte!
    const std::string beforeFault = readTextFile(p / "result.json");
    {
        core::ScopedAtomicWriteFault guard(core::AtomicWriteFault::ReplaceFailure, p / "result.json");
        const int rcFault = runCli({"--format", "json", "--fail-on", "none", "-o", "result.json", "."}, o, e);
        check(rcFault == 2 && readTextFile(p / "result.json") == beforeFault,
              "R04 atomic replace failure preserves previous valid result.json byte-for-byte");
    }
}

void testR02AndR03PreviousReportValidation(const fs::path& root) {
    const auto dir = root / "r02_r03";
    const auto proj = dir / "proj";
    writeTextFile(proj / "top.v", kCleanV);

    std::string o, e;
    // 1. Standalone --line-count returns 0 (never falsely treated as failed!)
    const int rcLc = runCli({"--line-count", "--format", "json", core::pathToUtf8(proj / "top.v")}, o, e);
    check(rcLc == 0, "R02 standalone --line-count returns 0");
    const auto lcPath = dir / "prev_count_only.json";
    writeTextFile(lcPath, o);

    // Using count_only as --compare-report in strict mode -> exit 3 (with & without --fail-on-regression), eligibleForGate=false!
    const int rcR02a = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                               "--fail-on", "none", "--require-complete-analysis",
                               "--compare-report", core::pathToUtf8(lcPath), core::pathToUtf8(proj / "top.v")}, o, e);
    const auto docR02a = core::parseJson(o);
    check(rcR02a == 3 && docR02a.ok() &&
          *docR02a.value->field("analysisCompleteness")->field("status")->asString() == "partial" &&
          *docR02a.value->field("qualityGate")->field("eligibleForGate")->asBool() == false,
          "R02 count_only previous report returns exit 3 in strict mode and eligibleForGate=false");

    const int rcR02b = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                               "--fail-on", "none", "--require-complete-analysis", "--fail-on-regression",
                               "--compare-report", core::pathToUtf8(lcPath), core::pathToUtf8(proj / "top.v")}, o, e);
    check(rcR02b == 3, "R02 count_only previous report with --fail-on-regression returns exit 3 in strict mode");

    // Default mode keeps backward-compatible exit 0 while still marking partial/provisional!
    const int rcR02Def = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                 "--fail-on", "none", "--compare-report", core::pathToUtf8(lcPath),
                                 core::pathToUtf8(proj / "top.v")}, o, e);
    const auto docR02Def = core::parseJson(o);
    check(rcR02Def == 0 && docR02Def.ok() &&
          *docR02Def.value->field("qualityGate")->field("provisional")->asBool() == true &&
          *docR02Def.value->field("qualityGate")->field("eligibleForGate")->asBool() == false,
          "R02 default mode stays exit 0 while marking provisional=true and eligibleForGate=false");

    // 2. Synthetic valid no_work previous report -> strict mode exit 3
    const auto noWorkPath = dir / "prev_no_work.json";
    writeTextFile(noWorkPath,
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true,"
        "\"scope\":\"no_work\",\"eligibleForProjectGate\":false,\"requestedStages\":[\"discovery\"],"
        "\"incompleteStages\":[],\"stages\":[{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}],"
        "\"reasons\":[]},\"qualityGate\":{\"grade\":\"A\",\"provisional\":false,\"eligibleForGate\":false},"
        "\"violations\":[],\"errors\":[]}\n");
    check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", "--compare-report", core::pathToUtf8(noWorkPath),
                  core::pathToUtf8(proj / "top.v")}, o, e) == 3,
          "R02 no_work previous report returns exit 3 in strict mode");

    // 3. Valid complete project baseline -> comparable (rc=0 unchanged, rc=1 on new violation), AND rule-scope mismatch -> exit 3!
    const auto validPrev = dir / "prev_valid_proj.json";
    const int rcGen = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                              "--fail-on", "none", "-o", core::pathToUtf8(validPrev),
                              core::pathToUtf8(proj / "top.v")}, o, e);
    check(rcGen == 0, "R02 generated valid complete project previous report");

    // Comparable unchanged -> 0
    check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", "--compare-report", core::pathToUtf8(validPrev),
                  core::pathToUtf8(proj / "top.v")}, o, e) == 0,
          "R02 valid comparable report with no changes returns 0 in strict mode");

    // Rule-scope mismatch: previous had mandatoryOnly=true, current has mandatoryOnly=false -> exit 3!
    check(runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", "--compare-report", core::pathToUtf8(validPrev),
                  core::pathToUtf8(proj / "top.v")}, o, e) == 3,
          "R02 mandatoryOnly mismatch returns exit 3 in strict mode");

    // Rule-scope mismatch: disabledRules mismatch -> exit 3!
    check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--disable", "R-7-1",
                  "--format", "json", "--fail-on", "none", "--require-complete-analysis",
                  "--compare-report", core::pathToUtf8(validPrev), core::pathToUtf8(proj / "top.v")}, o, e) == 3,
          "R02 disabledRules mismatch returns exit 3 in strict mode");

    // Valid comparable with new regression -> exit 1!
    writeTextFile(proj / "top.v", kLatchV);
    check(runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", "--compare-report", core::pathToUtf8(validPrev),
                  "--fail-on-regression", core::pathToUtf8(proj / "top.v")}, o, e) == 1,
          "R02 valid comparable report with new regression returns exit 1 under --fail-on-regression");
    writeTextFile(proj / "top.v", kCleanV);

    // 4. R03: All internal contradiction cases MUST return exit 2 with ZERO stdout pollution!
    const std::string validJson = readTextFile(validPrev);
    auto testContradiction = [&](const std::string& name, const std::string& jsonText) {
        const auto fp = dir / ("r03_" + name + ".json");
        writeTextFile(fp, jsonText);
        std::string so, se;
        const int rcStrict = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                     "--fail-on", "none", "--require-complete-analysis", "--fail-on-regression",
                                     "--compare-report", core::pathToUtf8(fp), core::pathToUtf8(proj / "top.v")}, so, se);
        const int rcDef = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                  "--fail-on", "none", "--compare-report", core::pathToUtf8(fp),
                                  core::pathToUtf8(proj / "top.v")}, so, se);
        check(rcStrict == 2 && rcDef == 2 && so.empty() && !se.empty(),
              "R03 contradiction [" + name + "] rejected with exit 2 (strict & default), empty stdout, diagnostic on stderr");
    };

    // 4a. Exact R03 repro: status=complete & complete=true, stage rules=failed & incompleteStages=["rules"]
    {
        std::string mut = validJson;
        auto pos = mut.find("{\"stage\":\"rules\",\"state\":\"succeeded\"");
        if (pos != std::string::npos) mut.replace(pos, 37, "{\"stage\":\"rules\",\"state\":\"failed\"");
        auto ipos = mut.find("\"incompleteStages\":[]");
        if (ipos != std::string::npos) mut.replace(ipos, 21, "\"incompleteStages\":[\"rules\"]");
        testContradiction("stage_failed_and_incomplete_while_complete", mut);
    }
    // 4b. Missing required stage (delete rules from stages)
    {
        std::string mut = validJson;
        const std::string target = ",{\"stage\":\"rules\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}";
        auto pos = mut.find(target);
        if (pos != std::string::npos) mut.erase(pos, target.size());
        testContradiction("missing_required_stage", mut);
    }
    // 4c. Duplicate stage in stages[]
    {
        std::string mut = validJson;
        const std::string target = "{\"stage\":\"rules\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}";
        auto pos = mut.find(target);
        if (pos != std::string::npos) mut.insert(pos, target + ",");
        testContradiction("duplicate_stage", mut);
    }
    // 4d. Invalid enum value
    testContradiction("invalid_status_enum",
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"bogus\",\"complete\":true},\"violations\":[],\"errors\":[]}");
    // 4e. status=complete vs complete=false
    testContradiction("status_vs_bool",
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":false},\"violations\":[],\"errors\":[]}");
    // 4f. Failed stage with empty reasons[]
    testContradiction("failed_stage_empty_reasons",
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"partial\",\"complete\":false,\"scope\":\"project\","
        "\"eligibleForProjectGate\":false,\"requestedStages\":[\"discovery\",\"preprocess\",\"parse\",\"semantic\",\"rules\"],"
        "\"incompleteStages\":[\"rules\"],\"stages\":[{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
        "{\"stage\":\"preprocess\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
        "{\"stage\":\"parse\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
        "{\"stage\":\"semantic\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
        "{\"stage\":\"rules\",\"state\":\"failed\",\"evidenceSource\":\"live_execution\"}],\"reasons\":[]},\"violations\":[],\"errors\":[]}");
    // 4g. Non-empty errors while status=complete
    testContradiction("errors_nonempty_while_complete",
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true,\"scope\":\"project\","
        "\"eligibleForProjectGate\":true},\"violations\":[],\"errors\":[\"fatal_io\"]}");
    // 4h. yosysBackend requested=true, state=failed while status=complete
    testContradiction("yosys_failed_while_complete",
        "{\"schemaVersion\":5,\"yosysBackend\":{\"requested\":true,\"executed\":false,\"state\":\"failed\","
        "\"parseStatus\":\"not_run\",\"analysisStatus\":\"not_run\"},"
        "\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true,\"scope\":\"project\",\"eligibleForProjectGate\":true},"
        "\"violations\":[],\"errors\":[]}");
    // 4i. qualityGate.eligibleForGate=true while scope=count_only
    testContradiction("gate_eligible_while_count_only",
        "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true,\"scope\":\"count_only\","
        "\"eligibleForProjectGate\":false},\"qualityGate\":{\"grade\":\"A\",\"provisional\":false,\"eligibleForGate\":true},"
        "\"violations\":[],\"errors\":[]}");
}

void testR06TimeoutFlags(const fs::path& root) {
    const auto p = root / "r06_timeout";
    writeTextFile(p / "top.v", kCleanV);
    std::string o, e;
    check(runCli({"--yosys-timeout-ms", "0", "--fail-on", "none", core::pathToUtf8(p / "top.v")}, o, e) == 0,
          "R06 --yosys-timeout-ms 0 (explicit unlimited) accepted");
    check(runCli({"--yosys-timeout-ms", "200", "--fail-on", "none", core::pathToUtf8(p / "top.v")}, o, e) == 0,
          "R06 --yosys-timeout-ms 200 (short timeout) accepted");
    check(runCli({"--yosys-timeout-ms", "-1", core::pathToUtf8(p / "top.v")}, o, e) == 2,
          "R06 --yosys-timeout-ms -1 rejected with exit 2");
    check(runCli({"--yosys-timeout-ms", "999999999999999999999999999", core::pathToUtf8(p / "top.v")}, o, e) == 2,
          "R06 --yosys-timeout-ms overflow rejected with exit 2");
}

} // namespace

int main() {
    const auto tmpRoot = fs::temp_directory_path() /
        ("fpga_m3_b_r_tests_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmpRoot);
    const auto yosysBin = findRealYosys();

    testR01ProtectedInputsAndDependencies(tmpRoot, yosysBin);
    testR04RepeatedLegitimateReportOutput(tmpRoot);
    testR02AndR03PreviousReportValidation(tmpRoot);
    testR06TimeoutFlags(tmpRoot);

    std::error_code rmEc;
    fs::remove_all(tmpRoot, rmEc);

    if (g_failures > 0) {
        std::cerr << "M3-B-R TARGETED TESTS FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ALL M3-B-R TARGETED TESTS PASSED!\n";
    return 0;
}
