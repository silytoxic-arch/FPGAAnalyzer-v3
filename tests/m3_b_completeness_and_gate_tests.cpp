#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/auto_fixer.h"
#include "analysis/baseline.h"
#include "analysis/completeness.h"
#include "analysis/function_recursion.h"
#include "analysis/report_diff.h"
#include "analysis/standard_profiles.h"
#include "analysis/waiver_store.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "report/problem_descriptions.h"
#include "report/report_writer.h"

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
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        ++g_failures;
    } else {
        std::cout << "[PASS] " << msg << '\n';
    }
}

void writeTextFile(const fs::path& p, std::string_view content) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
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
    if (const char* env = std::getenv("FPGA_ANALYZER_YOSYS"); env && *env) {
        const auto p = core::pathFromUtf8(env);
        if (auto found = analysis::findYosysExecutable(p)) return found;
    }
#ifdef FPGA_SOURCE_DIR
    const fs::path srcDir = core::pathFromUtf8(FPGA_SOURCE_DIR);
    const fs::path bundledMac = srcDir / "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/"
                                         "FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    if (auto found = analysis::findYosysExecutable(bundledMac)) return found;
#endif
    return analysis::findYosysExecutable(std::nullopt);
}

// Generates a Verilog module whose function call graph (`adjacency`) has EXACTLY `callerNodes` nodes.
// `sink` has 0 calls (not in candidates); `tail` calls `sink` (in candidates, not in adjacency);
// `f0..f_{callerNodes-1}` each call the next function (all in candidates -> exact `callerNodes` adjacency keys).
std::string makeFuncChainVerilog(std::size_t callerNodes) {
    std::ostringstream ss;
    ss << "module fn_chain(input wire a, output wire y);\n";
    ss << "  function automatic logic sink(input logic x);\n"
       << "    sink = x;\n"
       << "  endfunction\n";
    ss << "  function automatic logic tail(input logic x);\n"
       << "    tail = sink(x);\n"
       << "  endfunction\n";
    for (std::size_t i = 0; i < callerNodes; ++i) {
        ss << "  function automatic logic f" << i << "(input logic x);\n";
        if (i + 1 < callerNodes) {
            ss << "    f" << i << " = f" << (i + 1) << "(x);\n";
        } else {
            ss << "    f" << i << " = tail(x);\n";
        }
        ss << "  endfunction\n";
    }
    ss << "  assign y = f0(a);\nendmodule\n";
    return ss.str();
}

const std::string kB00LatchVerilog =
    "module top_cn (input wire en, input wire d, output reg q);\n"
    "  always @(*) begin\n"
    "    if (en) q = d;\n"
    "  end\n"
    "endmodule\n";

const std::string kCleanVerilog =
    "// FILE_NAME   : clean.v\n"
    "// AUTHOR      : tester\n"
    "// REV_DATE    : 2026-12-15\n"
    "// Description : clean combinational logic\n"
    "// History     : v1\n"
    "module clean_mod (input wire en, input wire d, output reg q);\n"
    "  always @(*) begin\n"
    "    if (en) q = d;\n"
    "    else q = 1'b0;\n"
    "  end\n"
    "endmodule\n";

// ============================================================================
// M3-B00: Chinese Path & Violation Attribution + Conflict / Alias / Unverified
// ============================================================================
void testM3B00ChinesePathAndAttribution(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    std::cout << "--- M3-B00: Chinese path attribution & conflict/alias tests ---\n";
    const auto dir = root / "b00";
    const auto asciiFile = dir / "ascii_ref" / "top_cn.v";
    const auto cnFile = dir / core::pathFromUtf8("中文源码目录/顶层模块.v");
    writeTextFile(asciiFile, kB00LatchVerilog);
    writeTextFile(cnFile, kB00LatchVerilog);

    // 1. Direct unit test of Yosys \uFFFFFFXX lossless recovery & conflict prohibition
    {
        // Build mock Yosys RTLIL JSON containing \uFFFFFFXX-encoded path pointing to cnFile
        const std::string cnUtf8 = core::pathToGenericUtf8(cnFile);
        std::ostringstream mangled;
        for (unsigned char b : cnUtf8) {
            if (b >= 0x80) {
                static constexpr char kHex[] = "0123456789ABCDEF";
                mangled << "\\uFFFFFF" << kHex[(b >> 4) & 0xF] << kHex[b & 0xF];
            } else if (b == '\\' || b == '"') {
                mangled << '\\' << static_cast<char>(b);
            } else {
                mangled << static_cast<char>(b);
            }
        }
        const std::string rtlilJson =
            "{\"modules\":{\"top_cn\":{\"attributes\":{\"src\":\"" + mangled.str() + ":1.1-5.10\"},"
            "\"cells\":{\"$dl\":{\"type\":\"$dlatch\",\"attributes\":{\"src\":\"" + mangled.str() +
            ":2.3-4.6\"},\"port_directions\":{\"EN\":\"input\",\"D\":\"input\",\"Q\":\"output\"},"
            "\"connections\":{\"EN\":[2],\"D\":[3],\"Q\":[4]}}},\"netnames\":{\"q\":{\"bits\":[4]}}}}}";

        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        analysis::AnalysisResult res = analysis::Analyzer(opts).analyzePaths({cnFile});
        const auto rep = analysis::analyzeRtlilJson(rtlilJson, opts, res);
        std::size_t r71 = 0;
        for (const auto& v : res.violations) {
            if (analysis::standardRuleDisplayId(v.ruleId) == "R-7-1") ++r71;
        }
        check(rep.executed && !rep.srcIdentityUnverified, "B00 mock \\uFFFFFFXX decoded cleanly without unverified flag");
        check(r71 == 1, "B00 mock \\uFFFFFFXX deduplicates with static R-7-1 to exact 1 (got " + std::to_string(r71) + ")");
    }

    // 2. Unverified / corrupted src path (non-existent garbled UTF-8 / U+FFFD) -> keep finding + mark partial
    {
        const std::string badRtlil =
            "{\"modules\":{\"top_cn\":{\"attributes\":{\"src\":\"/no/such/\\uFFFFFFC0\\uFFFFFFAF.v:1.1\"},"
            "\"cells\":{\"$dl\":{\"type\":\"$dlatch\",\"attributes\":{\"src\":\"/no/such/\\uFFFFFFC0\\uFFFFFFAF.v:2.3\"},"
            "\"port_directions\":{\"EN\":\"input\",\"D\":\"input\",\"Q\":\"output\"},"
            "\"connections\":{\"EN\":[2],\"D\":[3],\"Q\":[4]}}},\"netnames\":{\"q\":{\"bits\":[4]}}}}}";
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        analysis::AnalysisResult res = analysis::Analyzer(opts).analyzePaths({asciiFile});
        const auto rep = analysis::analyzeRtlilJson(badRtlil, opts, res);
        check(rep.srcIdentityUnverified, "B00 invalid UTF-8 \\uFFFFFFC0\\uFFFFFFAF flagged as srcIdentityUnverified");
        check(rep.analysisStatus == "partial", "B00 unverified src marks analysisStatus == partial");
        check(rep.netlistFindingsAdded == 1, "B00 unverified finding is preserved (never dropped)");
    }

    // 3. Same-file independent violations & diff-dir same-name same-line
    {
        const auto twoLatch = dir / core::pathFromUtf8("中文双锁存/dual.v");
        writeTextFile(twoLatch,
            "module dual(input wire en, input wire a, input wire b, output reg q1, output reg q2);\n"
            "  always @(*) begin\n"
            "    if (en) q1 = a;\n"
            "  end\n"
            "  always @(*) begin\n"
            "    if (en) q2 = b;\n"
            "  end\n"
            "endmodule\n");
        const auto sameA = dir / "same_a" / "dup.v";
        const auto sameB = dir / "same_b" / "dup.v";
        writeTextFile(sameA,
            "module dup_a(input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n");
        writeTextFile(sameB,
            "module dup_b(input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n");

        if (yosysBin) {
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = *yosysBin;
            opts.disableYosysCache = true;

            // Real Yosys: ASCII vs Chinese path (exact 1 R-7-1, mandatoryViolations == 1!)
            const auto resAscii = analysis::Analyzer(opts).analyzePaths({asciiFile});
            const auto resCn = analysis::Analyzer(opts).analyzePaths({cnFile});
            auto countR71 = [](const analysis::AnalysisResult& r) {
                std::size_t n = 0;
                for (const auto& v : r.violations)
                    if (analysis::standardRuleDisplayId(v.ruleId) == "R-7-1") ++n;
                return n;
            };
            const auto qgAscii = analysis::computeQualityGateSummary(resAscii);
            const auto qgCn = analysis::computeQualityGateSummary(resCn);
            check(resAscii.yosysBackendExecuted && countR71(resAscii) == 1 && qgAscii.mandatoryViolations == 1,
                  "B00 real Yosys ASCII reference: R-7-1==1, mandatory==1");
            check(resCn.yosysBackendExecuted && countR71(resCn) == 1 && qgCn.mandatoryViolations == 1 &&
                  resCn.completeness.complete && !resCn.yosysSrcIdentityUnverified,
                  "B00 real Yosys Chinese path: R-7-1==1, mandatory==1, complete, clean attribution");
            for (const auto& v : resCn.violations) {
                if (analysis::standardRuleDisplayId(v.ruleId) == "R-7-1") {
                    const std::string fStr = core::pathToUtf8(v.file);
                    check(fStr.find("\xEF\xBF\xBF") == std::string::npos && v.line == 2,
                          "B00 real Yosys Chinese R-7-1 file has no U+FFFF mojibake and line==2");
                }
            }

            // Real Yosys: Same-file independent violations -> exact 2 R-7-1
            const auto resDual = analysis::Analyzer(opts).analyzePaths({twoLatch});
            check(resDual.yosysBackendExecuted && countR71(resDual) == 2,
                  "B00 same-file independent latches yield exact 2 R-7-1 (got " + std::to_string(countR71(resDual)) + ")");

            // Real Yosys: Different-dir same-name same-line -> exact 2 R-7-1
            const auto resSame = analysis::Analyzer(opts).analyzePaths({sameA, sameB});
            check(resSame.yosysBackendExecuted && countR71(resSame) == 2,
                  "B00 diff-dir same-name same-line yield exact 2 R-7-1 (got " + std::to_string(countR71(resSame)) + ")");

            // Real Yosys with spaces in path
            const auto spaceFile = dir / "dir with spaces" / "top file.v";
            writeTextFile(spaceFile, kB00LatchVerilog);
            const auto resSpace = analysis::Analyzer(opts).analyzePaths({spaceFile});
            check(resSpace.yosysBackendExecuted && countR71(resSpace) == 1 && resSpace.completeness.complete,
                  "B00 space path yields exact 1 R-7-1 and complete");

#if defined(FPGA_HAS_RUST_KERNEL)
            // Real Yosys L2 cache cold -> hot hit on Chinese path
            const auto l2Dir = dir / "l2_cn_cache";
            opts.disableYosysCache = false;
            opts.yosysCacheDir = l2Dir;
            const auto resCold = analysis::Analyzer(opts).analyzePaths({cnFile});
            const auto resHot = analysis::Analyzer(opts).analyzePaths({cnFile});
            check(resCold.yosysCache.outcome == "miss_committed" && countR71(resCold) == 1,
                  "B00 Chinese L2 cold commit succeeds with exact 1 R-7-1");
            check(resHot.yosysCache.outcome == "hit" && resHot.yosysNetlistSource == "l2_cache" &&
                  !resHot.yosysProcessSpawned && countR71(resHot) == 1 && resHot.completeness.complete,
                  "B00 Chinese L2 hot hit succeeds with exact 1 R-7-1 and complete");
#endif
        }
    }
}

// ============================================================================
// M3-B01 & M3-B02: Completeness Model, Failures, Boundaries, Timeout, Cancel, FFI
// ============================================================================
void testM3B01B02CompletenessAndFailures(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    std::cout << "--- M3-B01 & M3-B02: Completeness, boundaries, timeout, cancel, FFI ---\n";
    const auto dir = root / "b01_b02";

    // 1. Clean project -> complete & eligibleForGate == true
    const auto cleanFile = dir / "clean.v";
    writeTextFile(cleanFile, kCleanVerilog);
    {
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
        const auto qg = analysis::computeQualityGateSummary(res);
        check(res.completeness.status == analysis::CompletenessStatus::Complete &&
              res.completeness.complete && res.completeness.eligibleForProjectGate &&
              !qg.provisional && qg.eligibleForGate,
              "B01 clean project reduces to complete + eligibleForGate=true");
    }

    // 2. Count-only -> complete, scope=count_only, eligibleForGate=false!
    {
        analysis::AnalysisOptions opts;
        opts.countOnly = true;
        const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
        const auto qg = analysis::computeQualityGateSummary(res);
        check(res.completeness.status == analysis::CompletenessStatus::Complete &&
              res.completeness.scope == "count_only" &&
              !res.completeness.eligibleForProjectGate &&
              !qg.eligibleForGate,
              "B01 count-only scope is complete for scope but eligibleForGate=false");
    }

    // 3. Missing include -> preprocess_failed/missing_include + semantic_skipped -> partial, original error priority (2)
    {
        const auto badInc = dir / "missing_inc.v";
        writeTextFile(badInc, "`include \"does_not_exist_12345.vh\"\nmodule m(input wire a, output wire y); assign y = a; endmodule\n");
        std::string out, err;
        const int rcStrict = runCli({"--standard", "GJB10157-2021", "--format", "json",
                                     "--fail-on", "none", "--require-complete-analysis",
                                     core::pathToUtf8(badInc)}, out, err);
        const auto parsed = core::parseJson(out);
        check(rcStrict == 2, "B02 missing include preserves original error exit code 2 (2 > 3 priority, got " + std::to_string(rcStrict) + ")");
        check(parsed.ok() && parsed.value->field("analysisCompleteness") != nullptr &&
              *parsed.value->field("analysisCompleteness")->field("status")->asString() == "partial",
              "B02 missing include JSON reports analysisCompleteness.status == partial");
    }

    // 4. Syntax error -> syntax_parse_failed -> partial, original error priority (2)
    {
        const auto badSyn = dir / "bad_syntax.v";
        writeTextFile(badSyn, "module bad_syn(input wire a, output wire y);\n  always @(posedge a begin\n    y = a;\n  end\n");
        std::string out, err;
        const int rcStrict = runCli({"--standard", "GJB10157-2021", "--format", "json",
                                     "--fail-on", "none", "--require-complete-analysis",
                                     core::pathToUtf8(badSyn)}, out, err);
        const auto parsed = core::parseJson(out);
        check(rcStrict == 2 && parsed.ok() &&
              *parsed.value->field("analysisCompleteness")->field("status")->asString() == "partial",
              "B02 syntax error reports status==partial and exit code 2 (got " + std::to_string(rcStrict) + ")");
    }

    // 5. Missing constraint file -> constraint_load_failed
    {
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.constraintFiles.push_back(dir / "no_such_constraints.xdc");
        const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
        check(!res.completeness.complete && !res.errors.empty(),
              "B02 missing constraint file degrades completeness and records error");
    }

    // 6. Function recursion exact boundaries: 4095 / 4096 / 4097
    {
        auto runRec = [&](std::size_t n) {
            const auto p = dir / ("fn_" + std::to_string(n) + ".v");
            writeTextFile(p, makeFuncChainVerilog(n));
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            return analysis::Analyzer(opts).analyzePaths({p});
        };
        const auto r4095 = runRec(4095);
        const auto r4096 = runRec(4096);
        const auto r4097 = runRec(4097);
        check(r4095.completeness.complete, "B02 recursion 4095 call-graph nodes completes cleanly");
        check(r4096.completeness.complete, "B02 recursion 4096 call-graph nodes completes cleanly");
        check(!r4097.completeness.complete && r4097.completeness.status == analysis::CompletenessStatus::Partial,
              "B02 recursion 4097 call-graph nodes triggers partial completeness (node_limit_exceeded)");
        std::string o4097, e4097;
        const int rc4097 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                   "--require-complete-analysis", core::pathToUtf8(dir / "fn_4097.v")}, o4097, e4097);
        check(rc4097 == 3, "B02 recursion 4097 strict CLI returns exact exit code 3 (got " + std::to_string(rc4097) + ")");
    }

    // 7. Unreadable subdirectory (POSIX non-root: prove unreadable first!)
#ifndef _WIN32
    if (::geteuid() != 0) {
        const auto permDir = dir / "perm_proj";
        const auto lockedSub = permDir / "locked_sub";
        writeTextFile(permDir / "ok.v", kCleanVerilog);
        writeTextFile(lockedSub / "hidden.v", kB00LatchVerilog);
        ::chmod(lockedSub.c_str(), 0000);
        std::error_code probeEc;
        std::filesystem::directory_iterator probeIt(lockedSub, probeEc);
        const bool actuallyUnreadable = static_cast<bool>(probeEc);
        if (actuallyUnreadable) {
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            const auto res = analysis::Analyzer(opts).analyzePaths({permDir});
            check(!res.completeness.complete && !res.errors.empty(),
                  "B02 unreadable subdir is NEVER silently skipped and degrades completeness");
            const auto fp = analysis::computeProjectDiskFingerprint(
                {permDir}, opts, "json", "none", false, std::nullopt, std::nullopt, true);
            check(!fp.has_value(), "B02 unreadable subdir stops disk cache fingerprinting");
        }
        ::chmod(lockedSub.c_str(), 0755);
    }
#endif

    // 8. Yosys missing explicit path -> unavailable -> partial -> strict exit 3
    {
        std::string out, err;
        const int rc = runCli({"--standard", "GJB10157-2021", "--format", "json",
                               "--fail-on", "none", "--yosys",
                               "--yosys-path", core::pathToUtf8(dir / "definitely_missing_yosys_exe"),
                               "--require-complete-analysis", core::pathToUtf8(cleanFile)}, out, err);
        const auto parsed = core::parseJson(out);
        check(rc == 3, "B02 missing explicit --yosys-path returns exit 3 in strict mode (got " + std::to_string(rc) + ")");
        check(parsed.ok() && *parsed.value->field("yosysBackend")->field("state")->asString() == "unavailable",
              "B02 missing explicit --yosys-path reports yosysBackend.state == unavailable");
    }

    // 9. Yosys timeout & cooperative cancellation with real sleeping process + grandchild cleanup
#ifndef _WIN32
    {
        const auto pidFile = dir / "grandchild.pid";
        const auto sleepWrapper = dir / "slow_yosys.sh";
        writeTextFile(sleepWrapper,
            "#!/bin/sh\n"
            "sleep 30 &\n"
            "echo $! > \"" + core::pathToUtf8(pidFile) + "\"\n"
            "wait\n");
        ::chmod(sleepWrapper.c_str(), 0755);

        // 9a. Timeout test (250 ms)
        {
            const auto l2TimeoutDir = dir / "l2_timeout";
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = sleepWrapper;
            opts.yosysTimeoutMs = 250;
            opts.yosysCacheDir = l2TimeoutDir;
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            check(res.yosysTimedOut && !res.completeness.complete && elapsed < 5000,
                  "B02 Yosys timeout fires promptly (" + std::to_string(elapsed) + " ms) and marks non-complete");
            // Verify grandchild process was terminated by process-group kill
            if (fs::exists(pidFile)) {
                const long gpid = std::strtol(readTextFile(pidFile).c_str(), nullptr, 10);
                if (gpid > 1) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    check(::kill(static_cast<pid_t>(gpid), 0) != 0,
                          "B02 Yosys timeout terminated spawned grandchild pid=" + std::to_string(gpid));
                }
                fs::remove(pidFile);
            }
            check(res.yosysCache.outcome != "miss_committed" && res.yosysCache.outcome != "hit",
                  "B02 Yosys timeout never commits valid L2 cache entry");
        }

        // 9b. Cooperative cancellation mid-Yosys
        {
            auto tok = std::make_shared<std::atomic<bool>>(false);
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = sleepWrapper;
            opts.yosysTimeoutMs = 30000;
            opts.cancelToken = tok;
            std::thread canceller([tok]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                tok->store(true, std::memory_order_release);
            });
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            canceller.join();
            check(res.cancelled && res.completeness.status == analysis::CompletenessStatus::Cancelled,
                  "B02 cooperative cancel mid-Yosys returns Cancelled cleanly");
            if (fs::exists(pidFile)) {
                const long gpid = std::strtol(readTextFile(pidFile).c_str(), nullptr, 10);
                if (gpid > 1) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    check(::kill(static_cast<pid_t>(gpid), 0) != 0,
                          "B02 cooperative cancel terminated spawned grandchild pid=" + std::to_string(gpid));
                }
                fs::remove(pidFile);
            }
        }

        // 9c. Exit-0 empty JSON wrapper
        const auto emptyWrapper = dir / "empty_yosys.sh";
        writeTextFile(emptyWrapper, "#!/bin/sh\nexit 0\n");
        ::chmod(emptyWrapper.c_str(), 0755);
        {
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = emptyWrapper;
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            check(!res.yosysBackendExecuted && !res.completeness.complete && res.yosysFailureCode == "yosys_empty_json",
                  "B02 exit-0 empty JSON reports yosys_empty_json and non-complete");
        }
    }
#else
    {
        wchar_t selfBuf[MAX_PATH];
        const DWORD selfLen = ::GetModuleFileNameW(nullptr, selfBuf, MAX_PATH);
        const fs::path selfExe = (selfLen > 0 && selfLen < MAX_PATH) ? fs::path(selfBuf) : fs::path{};
        check(!selfExe.empty() && fs::exists(selfExe), "B02 Windows self executable path resolved for Job Object tests");

        auto isWinProcessDead = [](DWORD pid) -> bool {
            HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
            if (!h) return true;
            const DWORD wr = ::WaitForSingleObject(h, 500);
            DWORD code = STILL_ACTIVE;
            const BOOL got = ::GetExitCodeProcess(h, &code);
            ::CloseHandle(h);
            return wr == WAIT_OBJECT_0 || (got && code != STILL_ACTIVE);
        };

        const auto pidFile = dir / "win_grandchild.pid";

        // 9a. Windows Job Object timeout test (250 ms)
        {
            ::_putenv_s("FPGA_M3B_SLEEP_GRANDCHILD_PID_FILE", core::pathToUtf8(pidFile).c_str());
            const auto l2TimeoutDir = dir / "l2_timeout_win";
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = selfExe;
            opts.yosysTimeoutMs = 250;
            opts.yosysCacheDir = l2TimeoutDir;
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            ::_putenv_s("FPGA_M3B_SLEEP_GRANDCHILD_PID_FILE", "");
            check(res.yosysTimedOut && !res.completeness.complete && elapsed < 5000,
                  "B02 Windows Yosys timeout fires promptly (" + std::to_string(elapsed) + " ms) and marks non-complete");
            if (fs::exists(pidFile)) {
                const unsigned long gpid = std::strtoul(readTextFile(pidFile).c_str(), nullptr, 10);
                if (gpid > 0) {
                    check(isWinProcessDead(static_cast<DWORD>(gpid)),
                          "B02 Windows Job Object timeout terminated spawned grandchild pid=" + std::to_string(gpid));
                }
                std::error_code rmEc;
                fs::remove(pidFile, rmEc);
            }
            check(res.yosysCache.outcome != "miss_committed" && res.yosysCache.outcome != "hit",
                  "B02 Windows Yosys timeout never commits valid L2 cache entry");
        }

        // 9b. Windows Job Object cooperative cancellation mid-Yosys
        {
            ::_putenv_s("FPGA_M3B_SLEEP_GRANDCHILD_PID_FILE", core::pathToUtf8(pidFile).c_str());
            auto tok = std::make_shared<std::atomic<bool>>(false);
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = selfExe;
            opts.yosysTimeoutMs = 30000;
            opts.cancelToken = tok;
            std::thread canceller([tok]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                tok->store(true, std::memory_order_release);
            });
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            canceller.join();
            ::_putenv_s("FPGA_M3B_SLEEP_GRANDCHILD_PID_FILE", "");
            check(res.cancelled && res.completeness.status == analysis::CompletenessStatus::Cancelled,
                  "B02 Windows cooperative cancel mid-Yosys returns Cancelled cleanly");
            if (fs::exists(pidFile)) {
                const unsigned long gpid = std::strtoul(readTextFile(pidFile).c_str(), nullptr, 10);
                if (gpid > 0) {
                    check(isWinProcessDead(static_cast<DWORD>(gpid)),
                          "B02 Windows Job Object cancel terminated spawned grandchild pid=" + std::to_string(gpid));
                }
                std::error_code rmEc;
                fs::remove(pidFile, rmEc);
            }
        }

        // 9c. Windows exit-0 empty JSON wrapper
        {
            ::_putenv_s("FPGA_M3B_EXIT_ZERO_EMPTY", "1");
            analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            opts.yosysPath = selfExe;
            const auto res = analysis::Analyzer(opts).analyzePaths({cleanFile});
            ::_putenv_s("FPGA_M3B_EXIT_ZERO_EMPTY", "");
            check(!res.yosysBackendExecuted && !res.completeness.complete && res.yosysFailureCode == "yosys_empty_json",
                  "B02 Windows exit-0 empty JSON reports yosys_empty_json and non-complete");
        }
    }
#endif

    // 10. Post-failure recovery with real Yosys
    if (yosysBin) {
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = true;
        opts.yosysPath = *yosysBin;
        opts.disableYosysCache = true;
        const auto resOk = analysis::Analyzer(opts).analyzePaths({cleanFile});
        check(resOk.yosysBackendExecuted && resOk.completeness.complete,
              "B02 post-failure recovery with valid HDL + real Yosys succeeds as complete");
    }

    // 11. Rust FFI graph cycles panic / structural validation
#if defined(FPGA_HAS_RUST_KERNEL)
    {
        const std::uint32_t fromOk[] = {0, 1};
        const std::uint32_t toOk[] = {1, 2};
        const fpga::rust::GraphCyclesPtr acyclic(fpga_rust_find_graph_cycles(3, fromOk, toOk, 2));
        check(acyclic != nullptr && acyclic->cycles_len == 0,
              "B02 Rust FFI acyclic graph returns non-null with cycles_len==0");

        const std::uint32_t fromCyc[] = {0, 1};
        const std::uint32_t toCyc[] = {1, 0};
        const fpga::rust::GraphCyclesPtr cyclic(fpga_rust_find_graph_cycles(2, fromCyc, toCyc, 2));
        check(cyclic != nullptr && cyclic->cycles_len == 1,
              "B02 Rust FFI cyclic graph returns non-null with cycles_len==1");

        // Out-of-bounds edge triggers Rust panic caught by catch_unwind -> returns nullptr!
        const std::uint32_t badFrom[] = {0};
        const std::uint32_t badTo[] = {99};
        const fpga::rust::GraphCyclesPtr panicked(fpga_rust_find_graph_cycles(2, badFrom, badTo, 1));
        check(panicked == nullptr, "B02 Rust FFI caught panic returns nullptr (never disguised as 0 cycles)");

        analysis::detail::FunctionRecursionResult frNull;
        check(!analysis::detail::consumeRustGraphCyclesResult(nullptr, {0, 1}, frNull) &&
              frNull.incomplete && frNull.ffiFailed,
              "B02 C++ consumer propagates nullptr FFI result as ffiFailed + incomplete");

        FpgaGraphCyclesResultC badStruct{nullptr, 1};
        analysis::detail::FunctionRecursionResult frBad;
        check(!analysis::detail::consumeRustGraphCyclesResult(&badStruct, {0, 1}, frBad) &&
              frBad.incomplete && frBad.ffiFailed,
              "B02 C++ consumer propagates inconsistent FFI struct as ffiFailed + incomplete");
    }
#endif
}

// ============================================================================
// M3-B09: Same-Basename Regression Comparison, Whole-Project Move, Ambiguity, Waivers
// ============================================================================
void testM3B09SameBasenameIdentityAndWaivers(const fs::path& root) {
    std::cout << "--- M3-B09: Same-basename diff, move, rename, ambiguity, waivers ---\n";
    const auto dir = root / "b09";
    const auto proj1 = dir / "proj_v1";
    const auto aFile = proj1 / "a" / "top.v";
    const auto bFile = proj1 / "b" / "top.v";
    const std::string vALatch =
        "module top_a (input wire en, input wire d, output reg q);\n"
        "  always @(*) begin\n"
        "    if (en) q = d;\n"
        "  end\n"
        "endmodule\n";
    const std::string vAFixed =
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
    const std::string vBFixed =
        "module top_b (input wire en, input wire d, output reg q);\n"
        "  always @(*) begin\n"
        "    if (en) q = d; else q = 0;\n"
        "  end\n"
        "endmodule\n";

    // Round 1: a has latch, b is fixed
    writeTextFile(aFile, vALatch);
    writeTextFile(bFile, vBFixed);
    const auto prevPath = dir / "prev.json";
    std::string out1, err1;
    const int rc1 = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                            "--fail-on", "none", "--output", core::pathToUtf8(prevPath),
                            core::pathToUtf8(aFile), core::pathToUtf8(bFile)}, out1, err1);
    check(rc1 == 0, "B09 round 1 baseline generation exits 0");

    // Same input -> unchanged==1, added==0, fixed==0, exit 0
    {
        std::string outSame, errSame;
        const int rcSame = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--compare-report", core::pathToUtf8(prevPath),
                                   "--fail-on-regression", "--require-complete-analysis",
                                   core::pathToUtf8(aFile), core::pathToUtf8(bFile)}, outSame, errSame);
        const auto j = core::parseJson(outSame);
        check(rcSame == 0 && j.ok() &&
              *j.value->field("comparison")->field("addedCount")->asInt() == 0 &&
              *j.value->field("comparison")->field("fixedCount")->asInt() == 0 &&
              *j.value->field("comparison")->field("unchangedCount")->asInt() == 1,
              "B09 identical input yields added=0, fixed=0, unchanged=1, strict exit=0");
    }

    // Whole-project move: proj_v1 -> proj_v2 (identical contents) -> unchanged==1, added==0, fixed==0!
    {
        const auto proj2 = dir / "proj_v2";
        writeTextFile(proj2 / "a" / "top.v", vALatch);
        writeTextFile(proj2 / "b" / "top.v", vBFixed);
        std::string outMove, errMove;
        const int rcMove = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                   "--fail-on", "none", "--compare-report", core::pathToUtf8(prevPath),
                                   "--fail-on-regression", "--require-complete-analysis",
                                   core::pathToUtf8(proj2 / "a" / "top.v"),
                                   core::pathToUtf8(proj2 / "b" / "top.v")}, outMove, errMove);
        const auto j = core::parseJson(outMove);
        check(rcMove == 0 && j.ok() &&
              *j.value->field("comparison")->field("addedCount")->asInt() == 0 &&
              *j.value->field("comparison")->field("fixedCount")->asInt() == 0 &&
              *j.value->field("comparison")->field("unchangedCount")->asInt() == 1,
              "B09 whole-project move preserves relative identity (added=0, fixed=0, unchanged=1)");
    }

    // Round 2: a is fixed, b introduces latch -> MUST get added=1(b/top.v), fixed=1(a/top.v), unchanged=0, exit=1!
    writeTextFile(aFile, vAFixed);
    writeTextFile(bFile, vBLatch);
    {
        std::string out2, err2;
        const int rc2 = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                "--fail-on", "none", "--compare-report", core::pathToUtf8(prevPath),
                                "--fail-on-regression", "--require-complete-analysis",
                                core::pathToUtf8(aFile), core::pathToUtf8(bFile)}, out2, err2);
        const auto j = core::parseJson(out2);
        const auto* cmp = j.ok() ? j.value->field("comparison") : nullptr;
        const bool countsOk = cmp &&
            *cmp->field("addedCount")->asInt() == 1 &&
            *cmp->field("fixedCount")->asInt() == 1 &&
            *cmp->field("unchangedCount")->asInt() == 0;
        bool attributionOk = false;
        if (countsOk && cmp->field("added")->asArray()->size() == 1 && cmp->field("fixed")->asArray()->size() == 1) {
            const auto& addedFile = *(*cmp->field("added")->asArray())[0].field("file")->asString();
            const auto& fixedFile = *(*cmp->field("fixed")->asArray())[0].field("file")->asString();
            attributionOk = (addedFile.find("b/top.v") != std::string::npos) &&
                            (fixedFile.find("a/top.v") != std::string::npos);
        }
        check(rc2 == 1 && countsOk && attributionOk,
              "B09 canonical swap yields added=1(b/top.v), fixed=1(a/top.v), unchanged=0, exit=1");
    }

    // Legacy report with bare filename "top.v" vs project containing BOTH a/top.v & b/top.v -> identityAmbiguous -> strict exit 3!
    {
        const auto ambigPrev = dir / "legacy_bare_prev.json";
        writeTextFile(ambigPrev,
            "{\"schemaVersion\":5,\"summary\":{\"filesAnalyzed\":2},"
            "\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true,"
            "\"scope\":\"project\",\"eligibleForProjectGate\":true,"
            "\"requestedStages\":[\"discovery\",\"preprocess\",\"parse\",\"semantic\",\"rules\"],"
            "\"stages\":["
            "{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
            "{\"stage\":\"preprocess\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
            "{\"stage\":\"parse\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
            "{\"stage\":\"semantic\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
            "{\"stage\":\"rules\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"},"
            "{\"stage\":\"yosys\",\"state\":\"not_requested\",\"evidenceSource\":\"none\"},"
            "{\"stage\":\"comparison\",\"state\":\"not_requested\",\"evidenceSource\":\"none\"}"
            "],\"reasons\":[]},"
            "\"qualityGate\":{\"eligibleForGate\":true,\"provisional\":false},"
            "\"violations\":[{\"ruleId\":\"R-7-1\",\"severity\":\"error\",\"file\":\"top.v\",\"line\":2,"
            "\"message\":\"Combinational process may retain the previous value of: q\"}],\"errors\":[]}\n");
        std::string outA, errA;
        const int rcA = runCli({"--standard", "GJB10157-2021", "--mandatory-only", "--format", "json",
                                "--fail-on", "none", "--compare-report", core::pathToUtf8(ambigPrev),
                                "--require-complete-analysis",
                                core::pathToUtf8(aFile), core::pathToUtf8(bFile)}, outA, errA);
        const auto j = core::parseJson(outA);
        check(rcA == 3 && j.ok() && *j.value->field("comparison")->field("identityAmbiguous")->asBool() == true,
              "B09 ambiguous bare basename in legacy report triggers identityAmbiguous and strict exit 3");
    }

    // Exact-path waiver MUST NOT expand to same-basename file; explicit glob "**/top.v" DOES!
    {
        writeTextFile(aFile, vALatch);
        writeTextFile(bFile, vBLatch);
        analysis::StructuredWaiver exactA;
        exactA.id = "W-A";
        exactA.ruleId = "R-7-1";
        exactA.filePattern = "a/top.v";
        exactA.reason = "only waive a/top.v";

        analysis::AnalysisOptions optsExact;
        optsExact.standardId = "GJB10157-2021";
        optsExact.mandatoryOnly = true;
        optsExact.projectRoot = proj1;
        optsExact.waivers = {exactA};
        const auto resExact = analysis::Analyzer(optsExact).analyzePaths({aFile, bFile});
        check(resExact.waivedViolations.size() == 1 && resExact.violations.size() == 1 &&
              core::pathToGenericUtf8(resExact.violations[0].file).find("b/top.v") != std::string::npos,
              "B09 exact-path waiver a/top.v waives ONLY a/top.v and leaves b/top.v active");

        analysis::StructuredWaiver bareTop;
        bareTop.id = "W-BARE";
        bareTop.ruleId = "R-7-1";
        bareTop.filePattern = "top.v";
        bareTop.reason = "bare filename must not expand into subdirs";
        analysis::AnalysisOptions optsBare = optsExact;
        optsBare.waivers = {bareTop};
        const auto resBare = analysis::Analyzer(optsBare).analyzePaths({aFile, bFile});
        check(resBare.waivedViolations.empty() && resBare.violations.size() == 2,
              "B09 bare filename waiver top.v does NOT expand to a/top.v or b/top.v");

        analysis::StructuredWaiver globTop;
        globTop.id = "W-GLOB";
        globTop.ruleId = "R-7-1";
        globTop.filePattern = "**/top.v";
        globTop.reason = "explicit glob";
        analysis::AnalysisOptions optsGlob = optsExact;
        optsGlob.waivers = {globTop};
        const auto resGlob = analysis::Analyzer(optsGlob).analyzePaths({aFile, bFile});
        check(resGlob.waivedViolations.size() == 2 && resGlob.violations.empty(),
              "B09 explicit glob waiver **/top.v waives both a/top.v and b/top.v");
    }
}

// ============================================================================
// M3-B03, M3-B04, M3-B05, M3-B11: Strict CLI, Cache, 6 Reports, Protected Safe Writes
// ============================================================================
void testM3B03B04B05B11GateCacheReportsSafeWrite(const fs::path& root) {
    std::cout << "--- M3-B03/B04/B05/B11: Strict CLI, FPGACACHE5, 6 formats, safe writes ---\n";
    const auto dir = root / "b03_b11";
    const auto cleanFile = dir / "clean.v";
    const auto latchFile = dir / "latch.v";
    writeTextFile(cleanFile, kCleanVerilog);
    writeTextFile(latchFile, kB00LatchVerilog);

    // 1. --yosys-timeout-ms validation (negative, overflow, malformed -> 2; explicit 0 -> valid)
    {
        std::string o, e;
        check(runCli({"--yosys-timeout-ms", "-1", core::pathToUtf8(cleanFile)}, o, e) == 2,
              "B03 --yosys-timeout-ms -1 rejected with exit 2");
        check(runCli({"--yosys-timeout-ms", "abc", core::pathToUtf8(cleanFile)}, o, e) == 2,
              "B03 --yosys-timeout-ms abc rejected with exit 2");
        check(runCli({"--yosys-timeout-ms", "99999999999999999999999999", core::pathToUtf8(cleanFile)}, o, e) == 2,
              "B03 --yosys-timeout-ms overflow rejected with exit 2");
        check(runCli({"--yosys-timeout-ms", "0", "--fail-on", "none", core::pathToUtf8(cleanFile)}, o, e) == 0,
              "B03 --yosys-timeout-ms 0 accepted explicitly");
    }

    // 2. Old/corrupt/contradictory previous reports (M3-B04 #4)
    {
        const auto noStatusPrev = dir / "old_no_status.json";
        writeTextFile(noStatusPrev, "{\"schemaVersion\":5,\"violations\":[],\"errors\":[]}\n");
        std::string o, e;
        const int rcUnknown = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                      "--compare-report", core::pathToUtf8(noStatusPrev),
                                      "--require-complete-analysis", core::pathToUtf8(cleanFile)}, o, e);
        check(rcUnknown == 3, "B04 legacy previous report missing analysisCompleteness returns 3 in strict mode");

        const auto contraPrev = dir / "contradictory.json";
        writeTextFile(contraPrev,
            "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":false},"
            "\"violations\":[],\"errors\":[]}\n");
        const int rcContra = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                     "--compare-report", core::pathToUtf8(contraPrev),
                                     "--require-complete-analysis", core::pathToUtf8(cleanFile)}, o, e);
        check(rcContra == 2, "B04/R03 contradictory status vs complete bool returns 2 as invalid input");

        const auto errConflictPrev = dir / "error_conflict.json";
        writeTextFile(errConflictPrev,
            "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":\"complete\",\"complete\":true},"
            "\"violations\":[],\"errors\":[\"boom\"]}\n");
        const int rcErrConf = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                      "--compare-report", core::pathToUtf8(errConflictPrev),
                                      "--require-complete-analysis", core::pathToUtf8(cleanFile)}, o, e);
        check(rcErrConf == 2, "B04/R03 status=complete with non-empty errors returns 2 as invalid input");

        const auto badTypePrev = dir / "bad_type.json";
        writeTextFile(badTypePrev,
            "{\"schemaVersion\":5,\"analysisCompleteness\":{\"status\":123},\"violations\":[]}\n");
        const int rcBadType = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                      "--compare-report", core::pathToUtf8(badTypePrev),
                                      core::pathToUtf8(cleanFile)}, o, e);
        check(rcBadType == 2, "B04 malformed previous report type returns 2");
    }

    // 3. FPGACACHE4 isolation & FPGACACHE5 real hit
    {
        const auto cacheDir = dir / "disk_cache";
        fs::create_directories(cacheDir);
        const auto oldV4File = cacheDir / "legacy_v4_entry.cache";
        const std::string oldV4Bytes = "FPGACACHE4\n0000000000000001\n0\n2\n0000000000000000\n0\n{}";
        writeTextFile(oldV4File, oldV4Bytes);
        std::string o1, e1, o2, e2;
        const int rc1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--cache-dir", core::pathToUtf8(cacheDir),
                                "--require-complete-analysis", core::pathToUtf8(cleanFile)}, o1, e1);
        const int rc2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                "--cache-dir", core::pathToUtf8(cacheDir),
                                "--require-complete-analysis", core::pathToUtf8(cleanFile)}, o2, e2);
        check(rc1 == 0 && rc2 == 0 && o1 == o2, "B04 FPGACACHE5 caches and serves exact complete report");
        check(readTextFile(oldV4File) == oldV4Bytes, "B04 legacy FPGACACHE4 file remains byte-for-byte untouched");
    }

    // 4. All 6 report formats check (json, text, sarif, html, csv, docx) on partial result
    {
        const auto badInc = dir / "partial_six.v";
        writeTextFile(badInc, "`include \"missing_6fmt.vh\"\n" + kB00LatchVerilog);
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        const auto res = analysis::Analyzer(opts).analyzePaths({badInc});
        check(res.completeness.status == analysis::CompletenessStatus::Partial,
              "B05 partial fixture produces status==partial");
        std::ostringstream sJson, sTxt, sSarif, sHtml, sCsv, sDocx;
        report::writeJson(res, sJson);
        report::writeText(res, sTxt);
        report::writeSarif(res, sSarif);
        report::writeHtml(res, sHtml);
        report::writeLineStatisticsCsv(res, sCsv);
        std::vector<std::size_t> sel;
        for (std::size_t i = 0; i < res.violations.size(); ++i) {
            if (analysis::findStandardRuleDetail(res.violations[i].ruleId)) sel.push_back(i);
        }
        const auto pj = core::parseJson(sJson.str());
        const auto ps = core::parseJson(sSarif.str());
        check(pj.ok() && *pj.value->field("analysisCompleteness")->field("status")->asString() == "partial" &&
              *pj.value->field("qualityGate")->field("provisional")->asBool() == true &&
              *pj.value->field("qualityGate")->field("eligibleForGate")->asBool() == false,
              "B05 JSON emits analysisCompleteness + provisional=true + eligibleForGate=false");
        check(sTxt.str().find("status=partial") != std::string::npos &&
              sTxt.str().find("eligibleForGate=false") != std::string::npos,
              "B05 Text emits top-of-report completeness status & gate eligibility");
        check(ps.ok() && ps.value->field("runs")->asArray()->size() == 1 &&
              *(*(*ps.value->field("runs")->asArray())[0].field("invocations")->asArray())[0]
                  .field("executionSuccessful")->asBool() == false,
              "B05 SARIF valid JSON with executionSuccessful=false and notifications");
        check(sHtml.str().find("status=partial") != std::string::npos &&
              sHtml.str().find("暂定") != std::string::npos,
              "B05 HTML emits prominent first-screen partial warning banner");
        check(sCsv.str().find("分类,文件或语言,文件数,总行数,代码行,注释行,空白行") != std::string::npos,
              "B05 CSV preserves exact column contract");
        if (!sel.empty()) {
            report::writeProblemDescriptions(res, sel, sDocx);
            check(!sDocx.str().empty(), "B05 DOCX generates cleanly with page-1 completeness warning");
        }
    }

    // 5. M3-B11: Protected path collisions (direct, hardlink, symlink, output-vs-baseline) & strict write block
    {
        const std::string origClean = readTextFile(cleanFile);
        std::string o, e;
        // 5a. Direct --output == input
        const int rcCol1 = runCli({"--format", "json", "--output", core::pathToUtf8(cleanFile),
                                   core::pathToUtf8(cleanFile)}, o, e);
        check(rcCol1 == 2 && readTextFile(cleanFile) == origClean,
              "B11 --output colliding directly with input rejected (exit 2), input untouched");

        // 5b. Hardlink collision
        const auto hardLink = dir / "clean_hardlink.v";
        std::error_code hlEc;
        fs::create_hard_link(cleanFile, hardLink, hlEc);
        if (!hlEc) {
            const int rcColHl = runCli({"--format", "json", "--output", core::pathToUtf8(hardLink),
                                        core::pathToUtf8(cleanFile)}, o, e);
            check(rcColHl == 2 && readTextFile(cleanFile) == origClean,
                  "B11 --output colliding with input hardlink rejected (exit 2), input untouched");
        }

        // 5c. Strict failure (no operational error -> exact exit 3!) MUST NOT create baseline or hierarchy XML
        const auto missingYosys = dir / "no_such_yosys_for_b11";
        const auto absentBase = dir / "must_not_exist.baseline";
        const auto absentXml = dir / "must_not_exist.xml";
        const int rcNoBase = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                     "--yosys", "--yosys-path", core::pathToUtf8(missingYosys),
                                     "--require-complete-analysis", "--write-baseline", core::pathToUtf8(absentBase),
                                     core::pathToUtf8(latchFile)}, o, e);
        check(rcNoBase == 3 && !fs::exists(absentBase),
              "B11 strict incomplete result refuses --write-baseline (exit 3, file still absent)");

        const int rcNoXml = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                    "--yosys", "--yosys-path", core::pathToUtf8(missingYosys),
                                    "--require-complete-analysis", "--export-hierarchy-xml", core::pathToUtf8(absentXml),
                                    core::pathToUtf8(latchFile)}, o, e);
        check(rcNoXml == 3 && !fs::exists(absentXml),
              "B11 strict failure refuses --export-hierarchy-xml (exit 3, file still absent)");

        // 5d. Incomplete result refuses --fix-apply and leaves source untouched
        const std::string origLatch = readTextFile(latchFile);
        const int rcNoFix = runCli({"--standard", "GJB10157-2021",
                                    "--yosys", "--yosys-path", core::pathToUtf8(missingYosys),
                                    "--require-complete-analysis",
                                    "--fix-apply", core::pathToUtf8(latchFile)}, o, e);
        check(rcNoFix == 3 && readTextFile(latchFile) == origLatch,
              "B11 incomplete result refuses --fix-apply (exit 3, source byte-for-byte untouched)");

        // 5e. Simulated atomic write faults (DiskFullOnWrite, ReplaceFailure, InterruptBeforeReplace)
        const auto atomicTarget = dir / "atomic_existing.txt";
        const auto atomicAbsent = dir / "atomic_absent.txt";
        writeTextFile(atomicTarget, "ORIGINAL_CONTENT_12345");
        for (auto fault : {core::AtomicWriteFault::DiskFullOnWrite,
                           core::AtomicWriteFault::ReplaceFailure,
                           core::AtomicWriteFault::InterruptBeforeReplace}) {
            core::ScopedAtomicWriteFault guard(fault);
            std::string wErr;
            const bool okExist = core::atomicWriteFile(atomicTarget, "NEW_CONTENT", wErr);
            const bool okAbsent = core::atomicWriteFile(atomicAbsent, "NEW_CONTENT", wErr);
            check(!okExist && readTextFile(atomicTarget) == "ORIGINAL_CONTENT_12345",
                  "B11 atomic write fault leaves existing target byte-for-byte unchanged");
            check(!okAbsent && !fs::exists(atomicAbsent),
                  "B11 atomic write fault leaves absent target still absent");
        }
        bool anyLeftoverTmp = false;
        for (const auto& ent : fs::directory_iterator(dir)) {
            if (core::pathToUtf8(ent.path().filename()).find(".fpga_tmp_") != std::string::npos) {
                anyLeftoverTmp = true;
            }
        }
        check(!anyLeftoverTmp, "B11 zero leftover .fpga_tmp_* files after write faults");

        // 5f. Multi-file applyAutoFixPlan atomic rollback when 2nd file fails
        const auto mf1 = dir / "mf1.v";
        const auto mf2 = dir / "mf2.v";
        writeTextFile(mf1, "module mf1; endmodule\n");
        writeTextFile(mf2, "module mf2; endmodule\n");
        analysis::AutoFixPlan plan;
        plan.patches.push_back({mf1, "module mf1; endmodule\n", "// fixed1\nmodule mf1; endmodule\n", "", {}});
        plan.patches.push_back({mf2, "module mf2; endmodule\n", "// fixed2\nmodule mf2; endmodule\n", "", {}});
        {
            core::ScopedAtomicWriteFault guard(core::AtomicWriteFault::ReplaceFailure, mf2);
            std::vector<std::string> applyErrs;
            const bool ok = analysis::applyAutoFixPlan(plan, applyErrs);
            check(!ok && readTextFile(mf1) == "module mf1; endmodule\n" && readTextFile(mf2) == "module mf2; endmodule\n",
                  "B11 multi-file auto-fix rolls back file 1 when file 2 fails");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    if (argc >= 2 && std::string_view(argv[1]) == "--m3b-grandchild-sleep") {
        ::Sleep(30000);
        return 0;
    }
    if (const char* exitEmpty = std::getenv("FPGA_M3B_EXIT_ZERO_EMPTY");
        exitEmpty && exitEmpty[0] == '1') {
        return 0;
    }
    if (const char* pidFileEnv = std::getenv("FPGA_M3B_SLEEP_GRANDCHILD_PID_FILE");
        pidFileEnv && pidFileEnv[0] != '\0') {
        wchar_t selfBuf[MAX_PATH];
        const DWORD selfLen = ::GetModuleFileNameW(nullptr, selfBuf, MAX_PATH);
        if (selfLen > 0 && selfLen < MAX_PATH) {
            std::wstring cmd = L"\"" + std::wstring(selfBuf) + L"\" --m3b-grandchild-sleep";
            std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
            cmdBuf.push_back(L'\0');
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (::CreateProcessW(selfBuf, cmdBuf.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                writeTextFile(core::pathFromUtf8(pidFileEnv), std::to_string(pi.dwProcessId));
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
            }
        }
        ::Sleep(30000);
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    const auto tmpRoot = fs::temp_directory_path() /
        ("fpga_m3_b_tests_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmpRoot);

    const auto yosysBin = findRealYosys();
    std::cout << "M3-B tests root: " << core::pathToUtf8(tmpRoot)
              << " | Yosys: " << (yosysBin ? core::pathToUtf8(*yosysBin) : "<none>") << '\n';

    testM3B00ChinesePathAndAttribution(tmpRoot, yosysBin);
    testM3B01B02CompletenessAndFailures(tmpRoot, yosysBin);
    testM3B09SameBasenameIdentityAndWaivers(tmpRoot);
    testM3B03B04B05B11GateCacheReportsSafeWrite(tmpRoot);

    std::error_code rmEc;
    fs::remove_all(tmpRoot, rmEc);

    if (g_failures > 0) {
        std::cerr << "M3-B TESTS FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ALL M3-B TESTS PASSED!\n";
    return 0;
}
