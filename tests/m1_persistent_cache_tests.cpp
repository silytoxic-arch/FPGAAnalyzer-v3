#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "report/report_writer.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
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

int runCliArgs(const std::vector<std::string>& args, std::ostream& out, std::ostream& err) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& s : args) views.emplace_back(s);
    return cli::run(views, out, err);
}

void writeFile(const fs::path& p, std::string_view content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    f.flush();
}

[[maybe_unused]] std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool isStrictUtf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= s.size() || (static_cast<unsigned char>(s[i + 1]) & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false;
            if (b0 == 0xEDu && b1 >= 0xA0u) return false;
            i += 3;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false;
            if (b0 == 0xF4u && b1 >= 0x90u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

fs::path bundledYosysPath() {
    if (const char* env = std::getenv("FPGA_TEST_YOSYS_PATH"); env && *env) {
        const fs::path ep = core::pathFromUtf8(env);
        std::error_code ec;
        if (fs::is_regular_file(ep, ec)) return ep;
    }
    const fs::path srcDir = core::pathFromUtf8(FPGA_SOURCE_DIR);
    const fs::path p = srcDir / "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/"
                                "FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return p;
    if (auto found = analysis::findYosysExecutable()) return *found;
    return {};
}

struct TempGuard {
    fs::path root;
    explicit TempGuard(const std::string& tag) {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("fpga_m1_ut_" + tag + "_" + std::to_string(nonce));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
    }
    ~TempGuard() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct CwdGuard {
    fs::path saved;
    explicit CwdGuard(const fs::path& next) : saved(fs::current_path()) {
        fs::current_path(next);
    }
    ~CwdGuard() {
        std::error_code ec;
        fs::current_path(saved, ec);
    }
};

void testObs01TclAndLeadingErrorLongPath(const fs::path& yosysExe) {
    std::cout << "[1/6] OBS-01: TCL dir & ERROR:-leading long path error visibility...\n";
    TempGuard tg("obs01");
    const std::vector<std::string> dirNames{
        "normal_dir",
        "TCL",
        "TCL项目长路径_TCL项目长路径_TCL项目长路径_TCL项目长路径_TCL项目长路径_TCL项目长路径_TCL项目长路径",
    };
    for (const auto& dn : dirNames) {
        const fs::path d = tg.root / core::pathFromUtf8(dn);
        fs::create_directories(d);
        const fs::path vFile = d / "top_rom.v";
        std::string romAbs = core::pathToGenericUtf8(d / "missing_rom_file.hex");
#ifdef _WIN32
        if (GetACP() != CP_UTF8 &&
            std::any_of(romAbs.begin(), romAbs.end(), [](unsigned char c) { return c >= 0x80; })) {
            wchar_t sbuf[4096]{};
            const DWORD slen = GetShortPathNameW(d.wstring().c_str(), sbuf, 4096);
            if (slen > 0 && slen < 4096) {
                romAbs = core::pathToGenericUtf8(fs::path(sbuf) / "missing_rom_file.hex");
            }
        }
#endif
        writeFile(vFile,
                  "module top_rom(input wire clk, output reg [7:0] q);\n"
                  "  reg [7:0] mem [0:1];\n"
                  "  initial $readmemh(\"" + romAbs + "\", mem);\n"
                  "  always @(posedge clk) q <= mem[0];\n"
                  "endmodule\n");
        std::ostringstream outJson, errJson, outText, errText;
        const std::vector<std::string> argsJson{
            "--standard", "gjb10157", "--format", "json",
            "--yosys", "--yosys-path", core::pathToUtf8(yosysExe),
            core::pathToUtf8(vFile),
        };
        const int rcJson = runCliArgs(argsJson, outJson, errJson);
        check(rcJson == 0 || rcJson == 1, "OBS-01 json rc ok for " + dn);
        const std::string js = outJson.str();
        check(isStrictUtf8(js), "OBS-01 strict UTF-8 JSON for " + dn);
        check(js.find("\"state\":\"failed\"") != std::string::npos, "OBS-01 state=failed for " + dn);
        check(js.find("Can not open") != std::string::npos || js.find("Can't open") != std::string::npos,
              "OBS-01 JSON preserves Can not open cause for " + dn + ": " + js.substr(0, 600));
        check(js.find("missing_rom_file.hex") != std::string::npos || js.find("for reading") != std::string::npos,
              "OBS-01 JSON preserves trailing filename/reason for " + dn);

        const std::vector<std::string> argsText{
            "--standard", "gjb10157", "--format", "text",
            "--yosys", "--yosys-path", core::pathToUtf8(yosysExe),
            core::pathToUtf8(vFile),
        };
        const int rcText = runCliArgs(argsText, outText, errText);
        check(rcText == rcJson, "OBS-01 text/json rc match for " + dn);
        const std::string txt = outText.str();
        check(isStrictUtf8(txt), "OBS-01 strict UTF-8 text for " + dn);
        check(txt.find("Can not open") != std::string::npos || txt.find("Can't open") != std::string::npos,
              "OBS-01 text preserves failure cause for " + dn);

        // Now create ROM -> normal success semantics preserved!
        writeFile(d / "missing_rom_file.hex", "AA\n55\n");
        std::ostringstream outOk, errOk;
        const int rcOk = runCliArgs(argsJson, outOk, errOk);
        check(rcOk == 0 || rcOk == 1, "OBS-01 recovery rc ok for " + dn);
        check(outOk.str().find("\"state\":\"succeeded\"") != std::string::npos,
              "OBS-01 recovery state=succeeded for " + dn);
    }
}

void testCliConflictsAndOptInDefaultOff(const fs::path& yosysExe) {
    std::cout << "[2/6] M1-01: CLI opt-in default-OFF, conflict checks, and no implicit Yosys...\n";
    TempGuard tg("cli_optin");
    const fs::path vFile = tg.root / "simple.v";
    writeFile(vFile,
              "module simple(input wire clk, input wire d, output reg q);\n"
              "  always @(posedge clk) q <= d;\n"
              "endmodule\n");
    const fs::path cacheDir = tg.root / "l2_cache";

    // Conflict 1: --no-yosys-cache + --yosys-cache-dir -> rc=2
    {
        std::ostringstream o, e;
        const int rc = runCliArgs(
            {"--standard", "gjb10157", "--no-yosys-cache", "--yosys-cache-dir", core::pathToUtf8(cacheDir),
             core::pathToUtf8(vFile)}, o, e);
        check(rc == 2, "CLI conflict --no-yosys-cache + --yosys-cache-dir returns rc=2");
        check(!fs::exists(cacheDir), "CLI conflict creates zero cache dir");
    }
    // Conflict 2: --refresh-yosys-cache without --yosys-cache-dir -> rc=2
    {
        std::ostringstream o, e;
        const int rc = runCliArgs(
            {"--standard", "gjb10157", "--refresh-yosys-cache", core::pathToUtf8(vFile)}, o, e);
        check(rc == 2, "CLI conflict --refresh-yosys-cache alone returns rc=2");
    }
    // No implicit Yosys when passing --yosys-cache-dir without --yosys
    {
        std::ostringstream o, e;
        const int rc = runCliArgs(
            {"--standard", "gjb10157", "--format", "json",
             "--yosys-cache-dir", core::pathToUtf8(cacheDir), core::pathToUtf8(vFile)}, o, e);
        check(rc == 0 || rc == 1, "No implicit Yosys run rc ok");
        check(o.str().find("\"requested\":false") != std::string::npos,
              "--yosys-cache-dir without --yosys does not request Yosys");
        check(!fs::exists(cacheDir), "No cache dir created when Yosys not requested");
    }
    // Default OFF with --yosys (no --yosys-cache-dir)
    {
        std::ostringstream o, e;
        const int rc = runCliArgs(
            {"--standard", "gjb10157", "--format", "json",
             "--yosys", "--yosys-path", core::pathToUtf8(yosysExe), core::pathToUtf8(vFile)}, o, e);
        check(rc == 0 || rc == 1, "Default OFF --yosys run ok");
        check(o.str().find("\"yosysCache\":{\"enabled\":false") != std::string::npos,
              "L2 disabled by default");
        check(!fs::exists(cacheDir), "Default OFF creates no L2 dir");
    }
}

#if defined(FPGA_HAS_RUST_KERNEL)
void testCacheAbiIndependenceAndMismatch() {
    std::cout << "[3/6] M1-01: Cache ABI v1 independence (global ABI stays v3) & mismatch rejection...\n";
    check(fpga_rust_abi_version() == 3, "Global FPGA_RUST_ABI_VERSION remains 3");
    check(fpga_rust_cache_abi_version() == FPGA_RUST_CACHE_ABI_VERSION,
          "Cache ABI version matches header (v1)");
    char hex[65]{};
    const auto stBad = fpga_rust_cache_sha256_bytes(
        FPGA_RUST_CACHE_ABI_VERSION + 100, reinterpret_cast<const std::uint8_t*>("abc"), 3, hex);
    check(stBad == FPGA_CACHE_STATUS_ABI_MISMATCH, "Mismatched cache ABI returns ABI_MISMATCH");
}

void testL2HitRuleChangeDepsNegativeProbesAndLateHint(const fs::path& yosysExe) {
    std::cout << "[4/6] M1-02/03: Cold commit -> Hot hit -> Rule-only hit -> Neg probe -> ROM same-mtime -> Late dep_hint...\n";
    TempGuard tg("l2_core");
    const fs::path proj = tg.root / "proj";
    const fs::path inc = proj / "inc";
    const fs::path cacheDir = tg.root / "l2_cache";
    writeFile(inc / "defs.vh", "localparam [7:0] PVAL = 8'hA5;\n");
    writeFile(proj / "rom.hex", "11\n22\n");
    writeFile(proj / "top.v",
              "`include \"defs.vh\"\n"
              "module top(input wire clk, input wire sel, input wire [7:0] d, output reg [7:0] q, output reg lat);\n"
              "  reg [7:0] mem [0:1];\n"
              "  initial $readmemh(\"rom.hex\", mem);\n"
              "  always @(posedge clk) q <= sel ? (d ^ PVAL) : mem[0];\n"
              "  always @(*) if (sel) lat = d[0];\n"
              "endmodule\n");

    CwdGuard cwd(proj);

    auto runOne = [&](const std::vector<std::string>& extraArgs, bool useCache, bool refresh = false) {
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = true;
        opts.yosysPath = yosysExe;
        opts.includeDirectories.push_back(inc);
        if (useCache) opts.yosysCacheDir = cacheDir;
        opts.refreshYosysCache = refresh;
        for (const auto& a : extraArgs) {
            if (a == "--mandatory-only") opts.mandatoryOnly = true;
            else if (a.starts_with("-D")) opts.defines.push_back(a.substr(2));
        }
        analysis::Analyzer az(opts);
        return az.analyzePaths({proj / "top.v"});
    };

    // 1. Cold run commits in 1 synthesis (all deps pre-discovered!)
    const auto rCold = runOne({}, true);
    check(rCold.yosysBackendExecuted, "Cold run executed");
    check(rCold.yosysNetlistSource == "fresh_synthesis", "Cold netlistSource=fresh_synthesis");
    check(rCold.yosysProcessSpawned, "Cold processSpawned=true");
    check(rCold.yosysCache.outcome == "miss_committed", "Cold outcome=miss_committed, got: " + rCold.yosysCache.outcome + " (" + rCold.yosysCache.reason + ")");
    check(rCold.yosysCache.synthesisSpawns == 1, "Cold synthesisSpawns=1");
    check(rCold.yosysCache.negativeProbeCount >= 1, "Cold recorded negative probes for inc/defs.vh");

    // 2. Hot hit -> 0 synthesis spawns, 0 tool probe spawns, 0.0 processMs!
    const auto rHot = runOne({}, true);
    check(rHot.yosysBackendExecuted, "Hot run executed");
    check(rHot.yosysNetlistSource == "l2_cache", "Hot netlistSource=l2_cache");
    check(!rHot.yosysProcessSpawned, "Hot processSpawned=false");
    check(rHot.yosysCache.outcome == "hit", "Hot outcome=hit");
    check(rHot.yosysCache.synthesisSpawns == 0, "Hot synthesisSpawns=0");
    check(rHot.yosysCache.toolProbeSpawns == 0, "Hot toolProbeSpawns=0");
    check(rHot.timings.yosysProcessMs == 0.0, "Hot yosysProcessMs==0.0");
    check(rHot.violations.size() == rCold.violations.size(), "Hot violations count matches cold");

    // 3. Rule-only change (--mandatory-only) -> STILL L2 HIT, re-evaluates rules to match uncached!
    const auto rRuleHit = runOne({"--mandatory-only"}, true);
    const auto rRuleRef = runOne({"--mandatory-only"}, false);
    check(rRuleHit.yosysNetlistSource == "l2_cache", "Rule-only change reuses L2 netlist");
    check(!rRuleHit.yosysProcessSpawned, "Rule-only change spawns 0 Yosys");
    check(rRuleHit.violations.size() == rRuleRef.violations.size(), "Rule-only change matches uncached ref");
    check(rRuleHit.violations.size() != rHot.violations.size(), "Rule-only change visibly changes diagnostics");

    // 4. Higher-priority negative probe shadow header in CWD -> INVALIDATES & re-synthesizes!
    writeFile(proj / "defs.vh", "localparam [7:0] PVAL = 8'h5A;\n");
    const auto rShadow = runOne({}, true);
    check(rShadow.yosysNetlistSource == "fresh_synthesis", "New higher-priority shadow header invalidates L2");
    check(rShadow.yosysCache.outcome == "stale_resynthesized_committed",
          "Shadow header outcome=stale_resynthesized_committed, got: " + rShadow.yosysCache.outcome);
    fs::remove(proj / "defs.vh");

    // 5. Same-length, SAME-mtime_ns ROM rewrite -> MUST invalidate via content SHA-256!
    const auto rBeforeRom = runOne({}, true);
    check(rBeforeRom.yosysBackendExecuted, "Re-established entry before ROM rewrite");
#ifndef _WIN32
    struct stat stBefore{};
    check(::stat((proj / "rom.hex").c_str(), &stBefore) == 0, "stat rom.hex before rewrite");
    writeFile(proj / "rom.hex", "33\n44\n"); // exact same 6 bytes!
    struct timespec ts[2]{stBefore.st_atimespec, stBefore.st_mtimespec};
    check(::utimensat(AT_FDCWD, (proj / "rom.hex").c_str(), ts, 0) == 0, "restore exact mtime_ns on rom.hex");
#else
    writeFile(proj / "rom.hex", "33\n44\n");
#endif
    const auto rAfterRom = runOne({}, true);
    check(rAfterRom.yosysNetlistSource == "fresh_synthesis",
          "Same-length same-mtime ROM rewrite MUST invalidate L2");
    check(rAfterRom.yosysCache.outcome == "stale_resynthesized_committed",
          "ROM rewrite outcome=stale_resynthesized_committed");

    // 6. ROM deletion -> fails cleanly & does NOT corrupt existing valid entry; restoring ROM hits!
    fs::remove(proj / "rom.hex");
    const auto rDelRom = runOne({}, true);
    check(!rDelRom.yosysBackendExecuted, "Deleted ROM fails Yosys synthesis");
    check(rDelRom.yosysCache.outcome == "synthesis_failed", "Deleted ROM does not commit");
    writeFile(proj / "rom.hex", "33\n44\n");
    const auto rRestRom = runOne({}, true);
    check(rRestRom.yosysBackendExecuted && rRestRom.yosysNetlistSource == "l2_cache",
          "Restored identical ROM hits verified L2 entry");

    // 7. Refresh flag bypasses read and re-synthesizes!
    const auto rRefresh = runOne({}, true, true);
    check(rRefresh.yosysNetlistSource == "fresh_synthesis", "Refresh forces fresh synthesis");
    check(rRefresh.yosysCache.outcome == "refresh_committed", "Refresh commits updated entry");

    // 8. M1-R01: Reliably resolved macro-expanded `include records search order & negative probes:
    //    Run 1 commits with negative probes -> Run 2 hits (0 spawns) -> adding higher-priority shadow in CWD invalidates!
    const fs::path lateDir = tg.root / "late_proj";
    const fs::path lateLowInc = tg.root / "late_low_inc";
    writeFile(lateLowInc / "hidden.vh",
              "always @(*) begin\n"
              "  if (en) q = d;\n"
              "end\n");
    writeFile(lateDir / "late_top.v",
              "`define MY_HDR \"hidden.vh\"\n"
              "module late_top(input wire clk, input wire en, input wire d, output reg q);\n"
              "`include `MY_HDR\n"
              "endmodule\n");
    const fs::path lateCache = tg.root / "late_l2_cache";
    {
        CwdGuard cwdLate(lateDir);
        analysis::AnalysisOptions lo;
        lo.standardId = "GJB10157-2021";
        lo.enableYosysBackend = true;
        lo.yosysPath = yosysExe;
        lo.includeDirectories.push_back(lateLowInc);
        lo.yosysCacheDir = lateCache;
        analysis::Analyzer az(lo);
        const auto l1 = az.analyzePaths({lateDir / "late_top.v"});
        check(l1.yosysBackendExecuted && l1.yosysCache.outcome == "miss_committed",
              "M1-R01 macro include run 1 commits with negative probes, got: " + l1.yosysCache.outcome + " (" + l1.yosysCache.reason + ")");
        check(l1.yosysCache.negativeProbeCount >= 1, "M1-R01 macro include recorded higher-priority negative probes");
        const auto l2 = az.analyzePaths({lateDir / "late_top.v"});
        check(l2.yosysBackendExecuted && l2.yosysNetlistSource == "l2_cache" && l2.yosysCache.outcome == "hit" &&
                  l2.yosysCache.synthesisSpawns == 0,
              "M1-R01 macro include run 2 hits L2 with 0 spawns");
        // Now add higher-priority shadowing hidden.vh in CWD (clean FF -> removes latch!)
        writeFile(lateDir / "hidden.vh",
                  "always @(posedge clk) begin\n"
                  "  if (en) q <= d;\n"
                  "end\n");
        const auto l3 = az.analyzePaths({lateDir / "late_top.v"});
        check(l3.yosysBackendExecuted && l3.yosysNetlistSource == "fresh_synthesis" &&
                  l3.yosysCache.outcome == "stale_resynthesized_committed",
              "M1-R01 higher-priority shadow invalidates macro-include cache entry, got: " + l3.yosysCache.outcome);
        // Unreconstructible function-like macro include -> conservative bypass with explicit reason
        const fs::path fnDir = tg.root / "fn_macro_proj";
        writeFile(fnDir / "h.vh", "localparam [7:0] X = 8'h11;\n");
        writeFile(fnDir / "fn_top.v",
                  "`define MK_HDR(a) a\n"
                  "module fn_top(input wire clk, output reg [7:0] q);\n"
                  "`include `MK_HDR(\"h.vh\")\n"
                  "  always @(posedge clk) q <= X;\n"
                  "endmodule\n");
        CwdGuard cwdFn(fnDir);
        analysis::AnalysisOptions fno;
        fno.standardId = "GJB10157-2021";
        fno.enableYosysBackend = true;
        fno.yosysPath = yosysExe;
        fno.yosysCacheDir = tg.root / "fn_cache";
        analysis::Analyzer azFn(fno);
        const auto rf = azFn.analyzePaths({fnDir / "fn_top.v"});
        check(rf.yosysCache.outcome == "bypassed" &&
                  rf.yosysCache.reason.find("macro_include_function_like") != std::string::npos,
              "M1-R01 function-like macro include conservatively bypasses L2, got: " + rf.yosysCache.outcome + " / " + rf.yosysCache.reason);
    }

    // 9. Dynamic non-literal $readmemh(fname) -> uncertain dependency -> conservative bypass even when synthesis succeeds!
    const fs::path dynDir = tg.root / "dyn_proj";
    writeFile(dynDir / "x.hex", "AA\n55\n");
    writeFile(dynDir / "dyn.v",
              "module dyn #(parameter [39:0] F = \"x.hex\") (input wire clk, output reg [7:0] q);\n"
              "  reg [7:0] m [0:1];\n"
              "  initial $readmemh(F, m);\n"
              "  always @(posedge clk) q <= m[0];\n"
              "endmodule\n");
    {
        CwdGuard cwdDyn(dynDir);
        analysis::AnalysisOptions dy;
        dy.standardId = "GJB10157-2021";
        dy.enableYosysBackend = true;
        dy.yosysPath = yosysExe;
        dy.yosysCacheDir = tg.root / "dyn_cache";
        analysis::Analyzer az(dy);
        const auto rd = az.analyzePaths({dynDir / "dyn.v"});
        check(rd.yosysBackendExecuted, "Dynamic readmem still succeeds via uncached synthesis");
        check(rd.yosysCache.outcome == "bypassed",
              "Dynamic readmem bypasses L2 cache, got: " + rd.yosysCache.outcome);
        check(rd.yosysCache.reason.find("dynamic_readmem") != std::string::npos,
              "Dynamic readmem reports explicit reason, got: " + rd.yosysCache.reason);
    }
}

void testCorruptionBudgetAndSecurity(const fs::path& yosysExe) {
    std::cout << "[5/6] M1-04: Corruption fallback, budget skip/eviction, external sentinel & symlink guard...\n";
    TempGuard tg("l2_sec");
    const fs::path v1 = tg.root / "m1.v";
    const fs::path v2 = tg.root / "m2.v";
    writeFile(v1, "module m1(input wire clk, input wire [7:0] d, output reg [7:0] q); always @(posedge clk) q <= d; endmodule\n");
    writeFile(v2, "module m2(input wire clk, input wire [7:0] d, output reg [7:0] q); always @(posedge clk) q <= ~d; endmodule\n");
    const fs::path cacheDir = tg.root / "l2_sec_cache";
    fs::create_directories(cacheDir);
    const fs::path sentinel = cacheDir / "external_user_sentinel.txt";
    writeFile(sentinel, "KEEP_ME_SAFE");

    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = true;
    opts.yosysPath = yosysExe;
    opts.yosysCacheDir = cacheDir;

    analysis::Analyzer az(opts);
    const auto c1 = az.analyzePaths({v1});
    check(c1.yosysCache.outcome == "miss_committed", "Initial commit succeeded");

    // Flip 1 byte in stored payload -> corrupt detection + fallback resynthesis + commit!
    const fs::path payloadFile = cacheDir / "fpga_analyzer_yosys_l2_v3/entries" / (c1.yosysCache.synthKeySha256 + ".payload.json");
    std::string pBytes = readFile(payloadFile);
    check(!pBytes.empty(), "Payload file exists on disk");
    pBytes[1] ^= 0x01;
    writeFile(payloadFile, pBytes);

    const auto cRecover = az.analyzePaths({v1});
    check(cRecover.yosysBackendExecuted && cRecover.yosysNetlistSource == "fresh_synthesis",
          "Corrupt payload triggers safe fallback fresh synthesis");
    check(cRecover.yosysCache.outcome == "corrupt_fallback_committed",
          "Corrupt recovery commits clean replacement, got: " + cRecover.yosysCache.outcome);
    check(cRecover.violations.size() == c1.violations.size(),
          "Corrupt fallback does not duplicate or lose diagnostics");

    // Tiny single-entry budget -> skipped_budget while preserving valid analysis!
    analysis::AnalysisOptions tinyOpts = opts;
    tinyOpts.yosysCacheMaxEntryBytes = 64; // smaller than any real RTLIL JSON
    analysis::Analyzer azTiny(tinyOpts);
    const auto cTiny = azTiny.analyzePaths({v2});
    check(cTiny.yosysBackendExecuted && cTiny.yosysNetlistSource == "fresh_synthesis",
          "Oversized entry still completes valid analysis");
    check(cTiny.yosysCache.outcome == "skipped_budget",
          "Oversized entry reports skipped_budget, got: " + cTiny.yosysCache.outcome);
    check(readFile(sentinel) == "KEEP_ME_SAFE", "External sentinel untouched");

    // Symlinked cache root AND ancestor symlink (non-existent leaf) rejected safely without touching sentinel!
#ifndef _WIN32
    const fs::path linkCache = tg.root / "symlink_cache_root";
    fs::create_directory_symlink(cacheDir, linkCache);
    analysis::AnalysisOptions symOpts = opts;
    symOpts.yosysCacheDir = linkCache;
    analysis::Analyzer azSym(symOpts);
    const auto cSym = azSym.analyzePaths({v1});
    check(cSym.yosysBackendExecuted && cSym.yosysNetlistSource == "fresh_synthesis",
          "Symlinked cache root falls back cleanly to uncached synthesis");
    check(cSym.yosysCache.outcome == "bypassed",
          "Symlinked cache root reports bypassed, got: " + cSym.yosysCache.outcome);

    const fs::path extSentinel = tg.root / "ext_sentinel_dir";
    fs::create_directories(extSentinel);
    writeFile(extSentinel / "keep.txt", "SENTINEL_INTACT");
    const fs::path ancLink = tg.root / "ancestor_link";
    fs::create_directory_symlink(extSentinel, ancLink);
    analysis::AnalysisOptions ancOpts = opts;
    ancOpts.yosysCacheDir = ancLink / "missing_leaf_dir";
    analysis::Analyzer azAnc(ancOpts);
    const auto cAnc = azAnc.analyzePaths({v1});
    check(cAnc.yosysBackendExecuted && cAnc.yosysNetlistSource == "fresh_synthesis",
          "M1-R03 ancestor symlink falls back cleanly to uncached synthesis");
    check(cAnc.yosysCache.outcome == "bypassed",
          "M1-R03 ancestor symlink reports bypassed, got: " + cAnc.yosysCache.outcome);
    check(!fs::exists(extSentinel / "missing_leaf_dir"),
          "M1-R03 ancestor symlink creates ZERO directories in external sentinel");
    check(readFile(extSentinel / "keep.txt") == "SENTINEL_INTACT",
          "M1-R03 external sentinel content untouched");
#endif

    // Inspect usage FFI reports exact JSON breakdown (cross-platform: POSIX + Windows)
    const std::string cfgJs = "{\"cache_dir\":\"" +
        [](const std::string& s) {
            std::string out;
            for (char c : s) {
                if (c == '\\') out += "\\\\";
                else if (c == '"') out += "\\\"";
                else out.push_back(c);
            }
            return out;
        }(core::pathToUtf8(cacheDir)) +
        "\"}";
    const fpga::rust::CacheTextResultPtr uRes(fpga_rust_cache_inspect_usage(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(), 1));
    check(uRes && uRes->status == FPGA_CACHE_STATUS_OK && uRes->json_text != nullptr,
          "M1-R04 inspect_usage FFI succeeds");
    if (uRes && uRes->json_text) {
        const std::string uStr(uRes->json_text);
        check(uStr.find("\"valid_entries_bytes\"") != std::string::npos &&
                  uStr.find("\"total_managed_bytes\"") != std::string::npos,
              "M1-R04 inspect_usage returns categorized byte breakdown");
    }
}
#else
void testRustOffGracefulFallback(const fs::path& yosysExe) {
    std::cout << "[3/6] OBS-05: Rust OFF graceful fallback (unsupported_rust_off, zero L2 files)...\n";
    TempGuard tg("rust_off_l2");
    const fs::path vFile = tg.root / "m_off.v";
    const fs::path cacheDir = tg.root / "should_not_exist_l2";
    writeFile(vFile, "module m_off(input wire clk, input wire d, output reg q); always @(posedge clk) q <= d; endmodule\n");
    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = true;
    opts.yosysPath = yosysExe;
    opts.yosysCacheDir = cacheDir;
    analysis::Analyzer az(opts);
    const auto r = az.analyzePaths({vFile});
    check(r.yosysBackendExecuted && r.yosysNetlistSource == "fresh_synthesis",
          "Rust OFF completes normal uncached synthesis");
    check(r.yosysCache.outcome == "unsupported_rust_off",
          "Rust OFF reports unsupported_rust_off, got: " + r.yosysCache.outcome);
    check(!fs::exists(cacheDir), "Rust OFF creates zero L2 cache files");
}
#endif

} // namespace

int main() {
    const fs::path yosysExe = bundledYosysPath();
    if (yosysExe.empty()) {
        std::cerr << "[FAIL] Bundled Yosys executable not found.\n";
        return 1;
    }
    testObs01TclAndLeadingErrorLongPath(yosysExe);
    testCliConflictsAndOptInDefaultOff(yosysExe);
#if defined(FPGA_HAS_RUST_KERNEL)
    testCacheAbiIndependenceAndMismatch();
    testL2HitRuleChangeDepsNegativeProbesAndLateHint(yosysExe);
    testCorruptionBudgetAndSecurity(yosysExe);
#else
    testRustOffGracefulFallback(yosysExe);
#endif
    std::cout << "[6/6] M1 persistent cache unit tests completed with failures=" << gFailures << "\n";
    return gFailures == 0 ? 0 : 1;
}
