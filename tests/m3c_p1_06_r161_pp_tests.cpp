#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "cli/command_line.h"
#include "core/platform_path.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

int gFailures = 0;

void check(bool cond, const std::string& label) {
    if (!cond) {
        std::cerr << "[FAIL] " << label << "\n";
        ++gFailures;
    } else {
        std::cout << "[PASS] " << label << "\n";
    }
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / (prefix + "_" + std::to_string(stamp));
        fs::create_directories(dir);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

void writeFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

std::vector<fpga::analysis::Violation> filterR161(const fpga::analysis::AnalysisResult& res) {
    std::vector<fpga::analysis::Violation> out;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB10157.12.1") out.push_back(v);
    }
    return out;
}

bool hasHitAt(const std::vector<fpga::analysis::Violation>& vs,
              const fs::path& expectedFile,
              std::size_t expectedLine) {
    const auto normExpected = expectedFile.lexically_normal();
    return std::ranges::any_of(vs, [&](const auto& v) {
        return v.file.lexically_normal() == normExpected && v.line == expectedLine;
    });
}

std::string hexU64(std::uint64_t v) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << v;
    return ss.str();
}

std::uint64_t computePayloadChecksum64(std::string_view data) noexcept {
    constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
    constexpr std::uint64_t kMul1 = 0x9e3779b185ebca87ULL;
    constexpr std::uint64_t kMul2 = 0xc2b2ae3d27d4eb4fULL;
    constexpr std::uint64_t kMul3 = 0x165667b19e3779f9ULL;
    constexpr std::uint64_t kMul4 = 0x85ebca77c2b2ae63ULL;
    std::uint64_t s0 = kFnvOffset ^ kMul1;
    std::uint64_t s1 = kFnvOffset ^ kMul2;
    std::uint64_t s2 = kFnvOffset ^ kMul3;
    std::uint64_t s3 = kFnvOffset ^ kMul4;
    const char* p = data.data();
    std::size_t rem = data.size();
    while (rem >= 32) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        s0 = (s0 ^ w0) * kFnvPrime;
        s1 = (s1 ^ w1) * kFnvPrime;
        s2 = (s2 ^ w2) * kFnvPrime;
        s3 = (s3 ^ w3) * kFnvPrime;
        p += 32;
        rem -= 32;
    }
    std::uint64_t h = (s0 ^ (s1 << 13 | s1 >> 51) ^ (s2 << 29 | s2 >> 35) ^ (s3 << 47 | s3 >> 17));
    while (rem >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * kFnvPrime;
        p += 8;
        rem -= 8;
    }
    while (rem > 0) {
        h ^= static_cast<unsigned char>(*p++);
        h *= kFnvPrime;
        --rem;
    }
    h ^= static_cast<std::uint64_t>(data.size());
    h *= kFnvPrime;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return h;
}

int runCliCaptured(const std::vector<std::string>& args, std::string& outStr, std::string& errStr) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream out, err;
    const int rc = fpga::cli::run(views, out, err);
    outStr = out.str();
    errStr = err.str();
    return rc;
}

void testHeaderDefineAndUndefActiveBranches() {
    ScopedTempDir tmp("m3c_p1_06_t1_t2");
    const fs::path inc = tmp.dir / "inc";
    const fs::path defHdr = inc / "enable_flag.vh";
    const fs::path undefHdr = inc / "disable_flag.vh";
    const fs::path callerDef = tmp.dir / "caller_define.sv";
    const fs::path callerUndef = tmp.dir / "caller_undef.sv";

    writeFile(defHdr, "`define USE_ASYNC_RST\n");
    writeFile(undefHdr, "`undef USE_ASYNC_RST\n");

    writeFile(callerDef,
        "`include \"enable_flag.vh\"\n"
        "module caller_define(input clk, input rst, input d, output reg q);\n"
        "`ifdef USE_ASYNC_RST\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    writeFile(callerUndef,
        "`include \"disable_flag.vh\"\n"
        "module caller_undef(input clk, input rst, input d, output reg q);\n"
        "`ifdef USE_ASYNC_RST\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.includeDirectories = {inc};

    // T1: header `define activates ifdef branch (line 4), suppresses else branch (line 6)
    const auto r1 = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({callerDef}));
    check(r1.size() == 1 && hasHitAt(r1, callerDef, 4) && !hasHitAt(r1, callerDef, 6),
          "T1: header `define activates ifdef branch (line 4 hits, inactive else line 6 silent)");

    // T2: CLI -D overridden by header `undef deactivates ifdef (line 4), activates else (line 6)
    fpga::analysis::AnalysisOptions optsDef = opts;
    optsDef.defines = {"USE_ASYNC_RST"};
    const auto r2 = filterR161(fpga::analysis::Analyzer(optsDef).analyzePaths({callerUndef}));
    check(r2.size() == 1 && !hasHitAt(r2, callerUndef, 4) && hasHitAt(r2, callerUndef, 6),
          "T2: header `undef overrides -D (inactive ifdef line 4 silent, active else line 6 hits)");

    // T2b: Same caller_undef when -D is NOT set -> else branch (line 6) active
    const auto r2b = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({callerUndef}));
    check(r2b.size() == 1 && hasHitAt(r2b, callerUndef, 6),
          "T2b: header `undef without -D keeps else branch (line 6) active");
}

void testNestedIncludesAndHeaderOrigins() {
    ScopedTempDir tmp("m3c_p1_06_t3");
    const fs::path inc = tmp.dir / "inc";
    const fs::path lvl1 = inc / "level1.vh";
    const fs::path lvl2 = inc / "sub" / "level2.vh";
    const fs::path top = tmp.dir / "top_nested.sv";

    writeFile(lvl2,
        "`define DEEP_FLAG\n"
        "`ifdef EMIT_IN_HDR\n"
        "  // synopsys async_set_reset \"rst\"\n"
        "`endif\n");
    writeFile(lvl1, "`include \"sub/level2.vh\"\n");
    writeFile(top,
        "`include \"level1.vh\"\n"
        "module top_nested(input clk, input rst, input d, output reg q);\n"
        "`ifdef DEEP_FLAG\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.includeDirectories = {inc};

    // T3a: Nested include defines DEEP_FLAG; EMIT_IN_HDR is inactive so level2.vh stays silent
    const auto r3a = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({top}));
    check(r3a.size() == 1 && hasHitAt(r3a, top, 4) && !hasHitAt(r3a, lvl2, 3),
          "T3a: nested include activates caller line 4 while inactive pragma inside level2.vh stays silent");

    // T3b: Enabling -D EMIT_IN_HDR reports both top:4 and exact nested header origin level2.vh:3
    fpga::analysis::AnalysisOptions optsHdr = opts;
    optsHdr.defines = {"EMIT_IN_HDR"};
    const auto r3b = filterR161(fpga::analysis::Analyzer(optsHdr).analyzePaths({top}));
    check(r3b.size() == 2 && hasHitAt(r3b, top, 4) && hasHitAt(r3b, lvl2, 3),
          "T3b: nested include reports active pragma at exact level2.vh:3 alongside caller top:4");
}

void testConditionalSwitchingAndRepeatedInclude() {
    ScopedTempDir tmp("m3c_p1_06_t4_t5");
    const fs::path inc = tmp.dir / "inc";
    const fs::path sw = inc / "switch.vh";
    const fs::path rep = inc / "repeatable.vh";
    const fs::path topSw = tmp.dir / "top_switch.sv";
    const fs::path topRep = tmp.dir / "top_repeat.sv";

    writeFile(sw,
        "`ifdef SEL_A\n"
        "  `define ACTIVE_A\n"
        "  `undef ACTIVE_B\n"
        "`elsif SEL_B\n"
        "  `undef ACTIVE_A\n"
        "  `define ACTIVE_B\n"
        "`else\n"
        "  `undef ACTIVE_A\n"
        "  `undef ACTIVE_B\n"
        "`endif\n");

    writeFile(topSw,
        "`include \"switch.vh\"\n"
        "module top_switch(input clk, input rst, input d, output reg q);\n"
        "`ifdef ACTIVE_A\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`elsif ACTIVE_B\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`else\n"
        "  // ordinary comment, no pragma\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions baseOpts;
    baseOpts.standardId = "GJB10157-2021";
    baseOpts.includeDirectories = {inc};

    // T4: Conditional switching via `ifdef/`elsif/`else in header
    {
        auto oA = baseOpts; oA.defines = {"SEL_A"};
        const auto rA = filterR161(fpga::analysis::Analyzer(oA).analyzePaths({topSw}));
        check(rA.size() == 1 && hasHitAt(rA, topSw, 4),
              "T4a: header conditional switch (-D SEL_A) hits caller line 4 only");

        auto oB = baseOpts; oB.defines = {"SEL_B"};
        const auto rB = filterR161(fpga::analysis::Analyzer(oB).analyzePaths({topSw}));
        check(rB.size() == 1 && hasHitAt(rB, topSw, 6),
              "T4b: header conditional switch (-D SEL_B) hits caller line 6 only");

        const auto rNone = filterR161(fpga::analysis::Analyzer(baseOpts).analyzePaths({topSw}));
        check(rNone.empty(),
              "T4c: header conditional switch (else) suppresses both pragmas (0 hits)");
    }

    // T5: Repeated inclusion of the same header with macro state flipped mid-file
    writeFile(rep,
        "`ifdef PHASE_ONE\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n");

    writeFile(topRep,
        "module top_repeat(input clk, input rst, input d, output reg q);\n"
        "`define PHASE_ONE\n"
        "`include \"repeatable.vh\"\n"
        "`undef PHASE_ONE\n"
        "`include \"repeatable.vh\"\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    const auto rRep = filterR161(fpga::analysis::Analyzer(baseOpts).analyzePaths({topRep}));
    check(rRep.size() == 2 && hasHitAt(rRep, rep, 2) && hasHitAt(rRep, rep, 4),
          "T5: repeated include with macro flip hits both active header branches (rep:2 and rep:4)");

    // T5b: Repeated inclusion with macro changing caller branch after re-include
    const fs::path setH = inc / "set_f.vh";
    const fs::path clrH = inc / "clr_f.vh";
    const fs::path topToggle = tmp.dir / "top_toggle.sv";
    writeFile(setH, "`define TOGGLE_F\n");
    writeFile(clrH, "`undef TOGGLE_F\n");
    writeFile(topToggle,
        "module top_toggle(input clk, input rst, input d, output reg q);\n"
        "`include \"set_f.vh\"\n"
        "`ifdef TOGGLE_F\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "`include \"clr_f.vh\"\n"
        "`ifdef TOGGLE_F\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");
    const auto rTog = filterR161(fpga::analysis::Analyzer(baseOpts).analyzePaths({topToggle}));
    check(rTog.size() == 2 && hasHitAt(rTog, topToggle, 4) && hasHitAt(rTog, topToggle, 12) &&
              !hasHitAt(rTog, topToggle, 6) && !hasHitAt(rTog, topToggle, 10),
          "T5b: set_f.vh then clr_f.vh toggles caller branches accurately (hits 4 & 12, silent 6 & 10)");
}

void testCrossFileAndCliResetall() {
    ScopedTempDir tmp("m3c_p1_06_t6_t7");
    const fs::path inc = tmp.dir / "inc";
    const fs::path fDef = tmp.dir / "01_def.sv";
    const fs::path fUndef = tmp.dir / "01_undef.sv";
    const fs::path fUser = tmp.dir / "02_user.sv";
    const fs::path hReset = inc / "reset_macros.vh";
    const fs::path fReset = tmp.dir / "resetall_user.sv";

    writeFile(fDef, "`define CROSS_FLAG\nmodule m_def; endmodule\n");
    writeFile(fUndef, "`undef CROSS_FLAG\nmodule m_undef; endmodule\n");
    writeFile(fUser,
        "module m_user(input clk, input rst, input d, output reg q);\n"
        "`ifdef CROSS_FLAG\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.includeDirectories = {inc};

    // T6a: 01_def.sv defines CROSS_FLAG for 02_user.sv in file order
    const auto rCrossDef = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({fDef, fUser}));
    check(rCrossDef.size() == 1 && hasHitAt(rCrossDef, fUser, 3),
          "T6a: cross-file `define in earlier compilation unit activates line 3 in later file");

    // T6b: cross-file `define in 01_def.sv undone by `undef in 01_undef.sv before 02_user.sv
    const auto rCrossDefUndef =
        filterR161(fpga::analysis::Analyzer(opts).analyzePaths({fDef, fUndef, fUser}));
    check(rCrossDefUndef.size() == 1 && hasHitAt(rCrossDefUndef, fUser, 5),
          "T6b: cross-file `define then `undef in earlier files deactivates ifdef and activates line 5");

    // T6c: per-root CLI -D CROSS_FLAG=1 matches real Yosys read_verilog (stays active in later root)
    auto optsD = opts;
    optsD.defines = {"CROSS_FLAG=1"};
    const auto rCrossCli = filterR161(fpga::analysis::Analyzer(optsD).analyzePaths({fUndef, fUser}));
    check(rCrossCli.size() == 1 && hasHitAt(rCrossCli, fUser, 3),
          "T6c: CLI -D CROSS_FLAG=1 applies per root matching real Yosys frontend (activates line 3)");

    // T7: Header `resetall clears both CLI -D and built-in SYNTHESIS
    writeFile(hReset, "`resetall\n");
    writeFile(fReset,
        "`include \"reset_macros.vh\"\n"
        "module resetall_user(input clk, input rst, input d, output reg q);\n"
        "`ifdef CLI_MACRO\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`endif\n"
        "`ifdef SYNTHESIS\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");
    auto optsCli = opts;
    optsCli.defines = {"CLI_MACRO=1"};
    const auto rReset = filterR161(fpga::analysis::Analyzer(optsCli).analyzePaths({fReset}));
    check(rReset.empty(),
          "T7: header `resetall clears CLI -D and SYNTHESIS (0 hits)");
}

void testUnconsumedContentNeverAlerts() {
    ScopedTempDir tmp("m3c_p1_06_t8");
    const fs::path inc = tmp.dir / "inc";
    const fs::path unusedHdr = inc / "unused_with_pragma.vh";
    const fs::path deadHdr = inc / "dead_branch_hdr.vh";
    const fs::path top = tmp.dir / "clean_top.sv";
    const fs::path missingTop = tmp.dir / "missing_inc_top.sv";

    writeFile(unusedHdr, "// synthesis async_set_reset \"rst\"\n");
    writeFile(deadHdr, "// synopsys sync_set_reset \"rst\"\n");
    writeFile(top,
        "`ifdef NEVER_DEFINED\n"
        "`include \"dead_branch_hdr.vh\"\n"
        "`endif\n"
        "`define UNEXPANDED_PRAGMA // synthesis async_set_reset \"rst\"\n"
        "module clean_top(input clk, input rst, input d, output reg q);\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    writeFile(missingTop,
        "`include \"nonexistent_defs.vh\"\n"
        "module missing_inc_top(input clk, input rst, input d, output reg q);\n"
        "`ifdef UNKNOWN_FROM_MISSING\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.includeDirectories = {inc};

    const auto rClean = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({top}));
    check(rClean.empty(),
          "T8a: unincluded header in -I, inactive-branch include, and unexpanded macro body produce 0 alerts");

    const auto resMissing = fpga::analysis::Analyzer(opts).analyzePaths({missingTop});
    const auto rMissing = filterR161(resMissing);
    check(rMissing.empty(),
          "T8b: missing include does not fall back to raw scan to fabricate R-16-1 alerts");
}

void testPreservedLexicalAndDirectiveBoundaries() {
    ScopedTempDir tmp("m3c_p1_06_t9");
    const fs::path f = tmp.dir / "lexical_bounds.sv";
    writeFile(f,
        "module lexical_bounds(input clk, input rst, input d, output reg q);\n"
        "  // This note mentions sync_set_reset and async_set_reset directives.\n"
        "  // (* sync_set_reset = \"rst\" *)\n"
        "  // input rst; // synopsys async_set_reset \"rst\"\n"
        "  // // synopsys sync_set_reset \"rst\"\n"
        "  // synthesis ASYNC_SET_RESET \"rst\"\n"
        "  initial $display(\"// synthesis async_set_reset \\\"rst\\\"\");\n"
        "  initial $display(\"/* synopsys sync_set_reset */\");\n"
        "  /* ordinary block comment\n"
        "   * synthesis async_set_reset \"rst\"\n"
        "   */\n"
        "  //synthesis async_set_reset \"rst\"\n"
        "  /* synopsys sync_set_reset_local_all \"rst\" */\n"
        "  /* note */ // SYNTHESIS async_set_reset_local \"rst\"\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto r = filterR161(fpga::analysis::Analyzer(opts).analyzePaths({f}));
    check(r.size() == 3 && hasHitAt(r, f, 12) && hasHitAt(r, f, 13) && hasHitAt(r, f, 14),
          "T9: preserves strings, prose/commented-out RTL, case sensitivity, and normal directives (exact lines 12,13,14)");
    check(std::ranges::all_of(r, [](const auto& v) {
        return v.message == "禁止使用综合工具改变代码的复位属性.";
    }), "T9b: preserves exact native diagnostic message");
}

void testStaticDiskCacheInvalidationAndHeaderChange() {
    ScopedTempDir tmp("m3c_p1_06_t10");
    const auto gen = fpga::analysis::staticDiskCacheSemanticGeneration();
    check(!gen.empty() && gen != "disk-report-v15-m3c-p1-05-r62-bounded-loop-reset-cov",
          "T10a: staticDiskCacheSemanticGeneration bumped beyond P1-05 v15");

    const fs::path inc = tmp.dir / "inc";
    const fs::path hdr = inc / "mode.vh";
    const fs::path rtl = tmp.dir / "top_cache.sv";
    const fs::path cacheDir = tmp.dir / "static_cache";
    fs::create_directories(cacheDir);

    writeFile(hdr, "`define USE_ASYNC_RST\n");
    writeFile(rtl,
        "`include \"mode.vh\"\n"
        "module top_cache(input clk, input rst, input d, output reg q);\n"
        "`ifdef USE_ASYNC_RST\n"
        "  // synthesis async_set_reset \"rst\"\n"
        "`else\n"
        "  // synthesis sync_set_reset \"rst\"\n"
        "`endif\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    // Seed a synthetic legacy P1-05 (v15) cache entry with wrong stale line-6 violation
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.includeDirectories = {inc};
    const auto curFpOpt = fpga::analysis::computeProjectDiskFingerprint(
        {rtl}, opts, "json", "none", false, std::nullopt, std::nullopt, false);
    check(curFpOpt.has_value(), "T10b: current project disk fingerprint computed");
    const std::uint64_t legacyFp = (*curFpOpt) ^ 0x1506000000001506ULL;
    const std::string stalePayload =
        "{\"schemaVersion\":5,\"summary\":{\"filesAnalyzed\":1,\"designUnits\":1,\"violations\":1},"
        "\"analysisCompleteness\":{\"complete\":true,\"status\":\"complete\"},"
        "\"violations\":[{\"ruleId\":\"R-16-1\",\"line\":6,\"column\":1,\"message\":\"stale-v15\"}]}";
    const fs::path legacyFile = cacheDir / (hexU64(legacyFp) + "_json.cache");
    std::ostringstream lbuf;
    lbuf << "FPGACACHE6\n"
         << hexU64(legacyFp) << '\n'
         << "complete\n"
         << "1,1\n"
         << stalePayload.size() << '\n'
         << hexU64(computePayloadChecksum64(stalePayload)) << '\n'
         << 0 << '\n'
         << stalePayload;
    const std::string legacyRaw = lbuf.str();
    writeFile(legacyFile, legacyRaw);

    auto hasR161AtLine = [](const std::string& jsonStr, int lineNum) -> bool {
        const std::size_t pos = jsonStr.find("\"violations\":[");
        if (pos == std::string::npos) return false;
        const std::size_t endPos = jsonStr.find("],\"waivedViolations\":", pos);
        const std::string slice = (endPos == std::string::npos) ? jsonStr.substr(pos)
                                                                : jsonStr.substr(pos, endPos - pos);
        const std::string needleRule = "\"ruleId\":\"R-16-1\"";
        const std::string needleLine = "\"line\":" + std::to_string(lineNum) + ",";
        std::size_t cur = 0;
        while ((cur = slice.find(needleRule, cur)) != std::string::npos) {
            const std::size_t objEnd = slice.find('}', cur);
            const std::string obj = (objEnd == std::string::npos) ? slice.substr(cur)
                                                                  : slice.substr(cur, objEnd - cur);
            if (obj.find(needleLine) != std::string::npos) return true;
            cur += needleRule.size();
        }
        return false;
    };

    std::string outCold, errCold, outHot, errHot;
    const std::vector<std::string> baseArgs = {
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-I", fpga::core::pathToUtf8(inc),
        "--cache-dir", fpga::core::pathToUtf8(cacheDir),
        fpga::core::pathToUtf8(rtl)
    };
    const int rcCold = runCliCaptured(baseArgs, outCold, errCold);
    const int rcHot = runCliCaptured(baseArgs, outHot, errHot);
    check(rcCold == 0 && rcHot == 0, "T10c: CLI cold & hot runs exit 0");
    check(errCold.find("event=miss") != std::string::npos && errCold.find("committed=1") != std::string::npos,
          "T10d: cold run misses legacy v15 cache and commits new v16 entry");
    check(errHot.find("event=hit") != std::string::npos && errHot.find("recomputed=0") != std::string::npos,
          "T10e: hot run hits new v16 entry without recomputation");
    check(hasR161AtLine(outCold, 4) && !hasR161AtLine(outCold, 6) && outCold == outHot,
          "T10f: cold & hot both report line 4 only (not stale line 6) and match byte-for-byte");
    check(fs::exists(legacyFile) && readFile(legacyFile) == legacyRaw,
          "T10g: legacy v15 cache file preserved untouched on disk");

    // Flip header from `define -> `undef and verify cache invalidates cleanly to report line 6 only!
    writeFile(hdr, "`undef USE_ASYNC_RST\n");
    std::string outFlip, errFlip;
    const int rcFlip = runCliCaptured(baseArgs, outFlip, errFlip);
    check(rcFlip == 0 && errFlip.find("event=miss") != std::string::npos &&
              !hasR161AtLine(outFlip, 4) && hasR161AtLine(outFlip, 6),
          "T10h: editing included header (`define -> `undef) invalidates v16 cache and flips R-16-1 to line 6");
}

} // namespace

int main() {
    testHeaderDefineAndUndefActiveBranches();
    testNestedIncludesAndHeaderOrigins();
    testConditionalSwitchingAndRepeatedInclude();
    testCrossFileAndCliResetall();
    testUnconsumedContentNeverAlerts();
    testPreservedLexicalAndDirectiveBoundaries();
    testStaticDiskCacheInvalidationAndHeaderChange();

    if (gFailures == 0) {
        std::cout << "ALL M3C-P1-06 R-16-1 PREPROCESSOR ACTIVE-BRANCH TESTS PASSED!\n";
    }
    return gFailures == 0 ? 0 : 1;
}
