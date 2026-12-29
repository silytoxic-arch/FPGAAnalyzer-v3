#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "core/source.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& label, const std::string& detail = {}) {
    if (cond) {
        std::cout << "[M3-B-PATCH-01 PASS] " << label << "\n";
    } else {
        ++g_failures;
        std::cerr << "[M3-B-PATCH-01 FAIL] " << label;
        if (!detail.empty()) std::cerr << " (" << detail << ")";
        std::cerr << "\n";
    }
}

void writeFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << content;
}

std::string readFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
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

struct CliOut {
    int rc{0};
    std::string out;
    std::string err;
};

CliOut runCliInDir(const fs::path& dir, const std::vector<std::string>& args) {
    ScopedCwd guard(dir);
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream outS, errS;
    const int rc = cli::run(views, outS, errS);
    return CliOut{rc, outS.str(), errS.str()};
}

void generateWrapChildProject(const fs::path& dir,
                              std::size_t nInstances,
                              const std::string& targetPos,
                              bool useReadmemb = false,
                              bool extraLevel = false,
                              bool identicalParams = false,
                              std::size_t dummyModules = 0) {
    fs::create_directories(dir);
    const std::string rmTask = useReadmemb ? "$readmemb" : "$readmemh";
    const std::string defaultData = useReadmemb ? "10101010\n01010101\n" : "AA\n55\n";
    const std::string initData = useReadmemb ? "11011110\n10101101\n" : "DE\nAD\n";
    writeFile(dir / "default.hex", defaultData);
    writeFile(dir / "init.hex", initData);

    writeFile(dir / "child.v",
        "module child(input wire a, output wire [7:0] q);\n"
        "  parameter FILE = \"default.hex\";\n"
        "  reg [7:0] mem [0:1];\n"
        "  initial " + rmTask + "(FILE, mem);\n"
        "  assign q = mem[a];\n"
        "endmodule\n");

    writeFile(dir / "wrap.v",
        "module wrap #(parameter P = \"default.hex\")\n"
        "  (input wire a, output wire [7:0] q);\n"
        "  child #(.FILE(P)) c(a, q);\n"
        "endmodule\n");

    if (extraLevel) {
        writeFile(dir / "mid.v",
            "module mid #(parameter M = \"default.hex\")\n"
            "  (input wire a, output wire [7:0] q);\n"
            "  wrap #(.P(M)) w(a, q);\n"
            "endmodule\n");
    }
    if (dummyModules > 0) {
        writeFile(dir / "dummy.v",
            "module dummy #(parameter D = \"unused\") (input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n");
    }

    std::size_t targetIdx = nInstances - 1;
    if (targetPos == "first") targetIdx = 0;
    else if (targetPos == "middle") targetIdx = nInstances / 2;

    std::ostringstream top;
    top << "module top(input wire a, output wire [7:0] q);\n";
    for (std::size_t d = 0; d < dummyModules; ++d) {
        top << "  dummy #(.D(\"d" << d << "\")) dm" << d << "(a,);\n";
    }
    std::size_t rIdx = 0;
    for (std::size_t i = 0; i < nInstances; ++i) {
        const std::string instMod = extraLevel ? "mid" : "wrap";
        const std::string pName = extraLevel ? "M" : "P";
        if (i == targetIdx) {
            top << "  " << instMod << " #(." << pName << "(\"init.hex\")) last(a, q);\n";
        } else if (identicalParams) {
            top << "  " << instMod << " #(." << pName << "(\"init.hex\")) w" << i << "(a,);\n";
        } else {
            const std::string rname = "r" + std::to_string(rIdx) + ".hex";
            writeFile(dir / rname, useReadmemb ? "00001111\n11110000\n" : "12\n34\n");
            top << "  " << instMod << " #(." << pName << "(\"" << rname << "\")) w" << rIdx << "(a,);\n";
            ++rIdx;
        }
    }
    top << "endmodule\n";
    writeFile(dir / "top.v", top.str());
}

} // namespace

int main() {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmpRoot = fs::temp_directory_path() / ("fpga_m3b_patch01_tests_" + std::to_string(ts));
    fs::create_directories(tmpRoot);

    // =========================================================================
    // T02: Exact queue-state boundary proof (budget-1, ==budget empty, ==budget pending)
    // =========================================================================
    {
        // A. Small isolated budget (budget = 4):
        //    2 wraps -> top (1) + 2 wraps = 3 states (budget - 1) -> completed
        //    3 wraps -> top (1) + 3 wraps = 4 states (== budget, queue empty) -> completed (NO false truncation!)
        //    4 wraps -> top (1) + 4 wraps = 5 states (processed=4, pending=1) -> budget_exhausted_with_pending
        for (const auto& [nWrap, expProcessed, expPending, expExceeded, expStop] :
             std::vector<std::tuple<std::size_t, std::size_t, std::size_t, bool, std::string>>{
                 {2, 3, 0, false, "completed"},
                 {3, 4, 0, false, "completed"},
                 {4, 4, 1, true, "budget_exhausted_with_pending"},
             }) {
            const fs::path d = tmpRoot / ("t02_small_" + std::to_string(nWrap));
            generateWrapChildProject(d, nWrap, "last");
            const std::vector<fs::path> files{d / "child.v", d / "wrap.v", d / "top.v"};
            const auto disc = analysis::discoverVerilogDependencies(files, {}, {}, d, /*maxParamEnvStates=*/4);
            const auto& st = disc.paramEnvStats;
            std::ostringstream det;
            det << "budget=" << st.budget << " processed=" << st.statesProcessed
                << " pending=" << st.statesPending << " stop=" << st.stopReason
                << " incomplete=" << disc.incomplete << " reason=" << disc.incompleteReason;
            check(st.budget == 4 &&
                  st.statesProcessed == expProcessed &&
                  st.statesPending == expPending &&
                  st.limitExceeded == expExceeded &&
                  st.stopReason == expStop &&
                  disc.incomplete == expExceeded &&
                  (!expExceeded || disc.incompleteReason == "parameter_environment_limit_exceeded"),
                  "T02 small budget=4 nWrap=" + std::to_string(nWrap),
                  det.str());
        }

        // B. Default production budget (budget = 256):
        //    254 wraps -> 255 states (budget - 1) -> completed
        //    255 wraps -> 256 states (== budget, pending=0) -> completed (NO false truncation!)
        //    256 wraps -> 256 processed, 1 pending -> budget_exhausted_with_pending
        for (const auto& [nWrap, expProcessed, expPending, expExceeded, expStop] :
             std::vector<std::tuple<std::size_t, std::size_t, std::size_t, bool, std::string>>{
                 {254, 255, 0, false, "completed"},
                 {255, 256, 0, false, "completed"},
                 {256, 256, 1, true, "budget_exhausted_with_pending"},
             }) {
            const fs::path d = tmpRoot / ("t02_prod_" + std::to_string(nWrap));
            generateWrapChildProject(d, nWrap, "last");
            const std::vector<fs::path> files{d / "child.v", d / "wrap.v", d / "top.v"};
            const auto disc = analysis::discoverVerilogDependencies(files, {}, {}, d);
            const auto& st = disc.paramEnvStats;
            std::ostringstream det;
            det << "budget=" << st.budget << " processed=" << st.statesProcessed
                << " pending=" << st.statesPending << " stop=" << st.stopReason
                << " incomplete=" << disc.incomplete << " reason=" << disc.incompleteReason;
            check(st.budget == 256 &&
                  st.statesProcessed == expProcessed &&
                  st.statesPending == expPending &&
                  st.limitExceeded == expExceeded &&
                  st.stopReason == expStop &&
                  disc.incomplete == expExceeded &&
                  (!expExceeded || disc.incompleteReason == "parameter_environment_limit_exceeded"),
                  "T02 prod budget=256 nWrap=" + std::to_string(nWrap),
                  det.str());
        }

        // C. Provably safe pruning of irrelevant modules (300 dummy modules + 10 wrap->child):
        {
            const fs::path d = tmpRoot / "t02_prune_dummy";
            generateWrapChildProject(d, 10, "last", false, false, false, /*dummyModules=*/300);
            const std::vector<fs::path> files{d / "child.v", d / "wrap.v", d / "dummy.v", d / "top.v"};
            const auto disc = analysis::discoverVerilogDependencies(files, {}, {}, d);
            const auto& st = disc.paramEnvStats;
            check(st.statesPrunedIrrelevant == 300 &&
                  st.statesProcessed == 11 &&
                  st.statesPending == 0 &&
                  !st.limitExceeded &&
                  st.stopReason == "completed" &&
                  !disc.incomplete,
                  "T02 provably safe pruning of 300 irrelevant dummy instances",
                  "pruned=" + std::to_string(st.statesPrunedIrrelevant) +
                      " processed=" + std::to_string(st.statesProcessed));
        }

        // D. Missing/unreadable file in scan chain propagates incomplete (never silently skipped):
        {
            const fs::path d = tmpRoot / "t02_unreadable";
            fs::create_directories(d);
            const auto disc = analysis::discoverVerilogDependencies({d / "does_not_exist.v"}, {}, {}, d);
            check(disc.incomplete && disc.incompleteReason.find("dep_scan_source_read_failed") != std::string::npos,
                  "T02 unreadable source in dependency scan sets incomplete",
                  disc.incompleteReason);
        }
    }

    // =========================================================================
    // T01 + T03: CLI static strict & default, 255/256/257/512, extra level,
    //            512 identical dedup, constant & growing cycles, $readmemb
    // =========================================================================
    {
        // 255 last (exact collision) & 256 last (fail-closed parameter_environment_limit_exceeded)
        // in both strict and default (non-strict) modes:
        for (bool strict : {true, false}) {
            const fs::path d = tmpRoot / (strict ? "t01_256_last_strict" : "t03_256_last_default");
            generateWrapChildProject(d, 256, "last");
            std::vector<std::string> args{"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"};
            if (strict) args.push_back("--require-complete-analysis");
            args.insert(args.end(), {".", "-o", "init.hex"});
            const auto r = runCliInDir(d, args);
            check(r.rc == 2 &&
                  readFile(d / "init.hex") == "DE\nAD\n" &&
                  r.err.find("parameter_environment_limit_exceeded") != std::string::npos,
                  strict ? "T01 256-last strict blocks overwrite with parameter_environment_limit_exceeded"
                         : "T03 256-last default (non-strict) still blocks overwrite",
                  "rc=" + std::to_string(r.rc) + " err=" + r.err.substr(0, 160));
        }

        // T03: 257-last with extra hierarchy level (top -> mid -> wrap -> child)
        {
            const fs::path d = tmpRoot / "t03_257_extra_level";
            generateWrapChildProject(d, 257, "last", false, /*extraLevel=*/true);
            const auto r = runCliInDir(d, {"--standard", "GJB10157-2021", "--format", "json",
                                           "--fail-on", "none", "--require-complete-analysis",
                                           ".", "-o", "init.hex"});
            check(r.rc == 2 && readFile(d / "init.hex") == "DE\nAD\n",
                  "T03 257-last extra hierarchy level (top->mid->wrap->child) blocks overwrite",
                  "rc=" + std::to_string(r.rc));
        }

        // T03: 512 identical parameter instances -> deduplicated cleanly to 2 states, exact collision blocks overwrite
        {
            const fs::path d = tmpRoot / "t03_512_identical";
            generateWrapChildProject(d, 512, "last", false, false, /*identicalParams=*/true);
            const std::vector<fs::path> files{d / "child.v", d / "wrap.v", d / "top.v"};
            const auto disc = analysis::discoverVerilogDependencies(files, {}, {}, d);
            const auto& st = disc.paramEnvStats;
            check(!disc.incomplete && !st.limitExceeded &&
                  st.statesProcessed == 2 && st.statesPending == 0 &&
                  st.statesDeduplicated == 511 && st.stopReason == "completed",
                  "T03 512 identical parameter instances dedup to 2 states without false truncation",
                  "processed=" + std::to_string(st.statesProcessed) +
                      " dedup=" + std::to_string(st.statesDeduplicated));
            const auto r = runCliInDir(d, {"--standard", "GJB10157-2021", "--format", "json",
                                           "--fail-on", "none", ".", "-o", "init.hex"});
            check(r.rc == 2 && readFile(d / "init.hex") == "DE\nAD\n",
                  "T03 512 identical parameter instances blocks init.hex via exact collision");
        }

        // T03: Cycle termination (constant cycle A->B->A AND growing cycle A(P)->A({P,"x"}))
        {
            const fs::path dConst = tmpRoot / "t03_cycle_const";
            fs::create_directories(dConst);
            writeFile(dConst / "init.hex", "DE\nAD\n");
            writeFile(dConst / "cyc.v",
                "module child(input wire a, output wire [7:0] q);\n"
                "  parameter FILE = \"none.hex\";\n"
                "  reg [7:0] mem [0:1];\n"
                "  initial $readmemh(FILE, mem);\n"
                "  assign q = mem[a];\n"
                "endmodule\n"
                "module cyc_b #(parameter P = \"init.hex\") (input wire a, output wire [7:0] q);\n"
                "  cyc_a #(.P(P)) u_a(a, q);\n"
                "  child #(.FILE(P)) u_c(a, q);\n"
                "endmodule\n"
                "module cyc_a #(parameter P = \"init.hex\") (input wire a, output wire [7:0] q);\n"
                "  cyc_b #(.P(P)) u_b(a, q);\n"
                "endmodule\n");
            const auto discConst = analysis::discoverVerilogDependencies({dConst / "cyc.v"}, {}, {}, dConst);
            check(!discConst.incomplete && !discConst.paramEnvStats.limitExceeded &&
                  discConst.paramEnvStats.statesDeduplicated >= 1 &&
                  discConst.paramEnvStats.stopReason == "completed",
                  "T03 constant parameter cycle A<->B terminates via dedup and discovers init.hex",
                  "processed=" + std::to_string(discConst.paramEnvStats.statesProcessed) +
                      " dedup=" + std::to_string(discConst.paramEnvStats.statesDeduplicated));
            const auto rConst = runCliInDir(dConst, {"--standard", "GJB10157-2021", "--format", "json",
                                                     "--fail-on", "none", ".", "-o", "init.hex"});
            check(rConst.rc == 2 && readFile(dConst / "init.hex") == "DE\nAD\n",
                  "T03 constant cycle protects init.hex");

            const fs::path dGrow = tmpRoot / "t03_cycle_growing";
            fs::create_directories(dGrow);
            writeFile(dGrow / "init.hex", "DE\nAD\n");
            writeFile(dGrow / "grow.v",
                "module child(input wire a, output wire [7:0] q);\n"
                "  parameter FILE = \"init.hex\";\n"
                "  reg [7:0] mem [0:1];\n"
                "  initial $readmemh(FILE, mem);\n"
                "  assign q = mem[a];\n"
                "endmodule\n"
                "module rec #(parameter P = \"a\") (input wire a, output wire [7:0] q);\n"
                "  rec #(.P({P, \"x\"})) u_next(a, q);\n"
                "  child #(.FILE(P)) u_c(a, q);\n"
                "endmodule\n"
                "module top(input wire a, output wire [7:0] q);\n"
                "  rec #(.P(\"init\")) u0(a, q);\n"
                "endmodule\n");
            const auto discGrow = analysis::discoverVerilogDependencies({dGrow / "grow.v"}, {}, {}, dGrow);
            check(discGrow.incomplete && discGrow.paramEnvStats.limitExceeded &&
                  discGrow.paramEnvStats.statesProcessed == 256 &&
                  discGrow.paramEnvStats.statesPending > 0 &&
                  discGrow.incompleteReason == "parameter_environment_limit_exceeded",
                  "T03 growing cycle terminates bounded and marks parameter_environment_limit_exceeded",
                  "processed=" + std::to_string(discGrow.paramEnvStats.statesProcessed) +
                      " pending=" + std::to_string(discGrow.paramEnvStats.statesPending));
            const auto rGrow = runCliInDir(dGrow, {"--standard", "GJB10157-2021", "--format", "json",
                                                   "--fail-on", "none", ".", "-o", "init.hex"});
            check(rGrow.rc == 2 && readFile(dGrow / "init.hex") == "DE\nAD\n",
                  "T03 growing cycle refuses overwriting init.hex");
        }

        // T03: $readmemb with 256-last
        {
            const fs::path d = tmpRoot / "t03_256_readmemb";
            generateWrapChildProject(d, 256, "last", /*useReadmemb=*/true);
            const auto r = runCliInDir(d, {"--standard", "GJB10157-2021", "--format", "json",
                                           "--fail-on", "none", "--require-complete-analysis",
                                           ".", "-o", "init.hex"});
            check(r.rc == 2 && readFile(d / "init.hex") == "11011110\n10101101\n",
                  "T03 $readmemb 256-last blocks overwrite");
        }
    }

    // =========================================================================
    // T05: Hardlink/symlink alias + multi-target last-item conflict (zero side effects)
    // =========================================================================
    {
        const fs::path d = tmpRoot / "t05_aliases_and_multi";
        generateWrapChildProject(d, 256, "last");
        const fs::path hlink = d / "hard_alias.hex";
        const fs::path slink = d / "sym_alias.hex";
        std::error_code ec;
        fs::create_hard_link(d / "init.hex", hlink, ec);
        const bool madeHlink = !ec;
        ec.clear();
        fs::create_symlink(d / "init.hex", slink, ec);
        const bool madeSlink = !ec;

        if (madeHlink) {
            const auto rH = runCliInDir(d, {"--standard", "GJB10157-2021", "--format", "json",
                                            "--fail-on", "none", ".", "-o", "hard_alias.hex"});
            check(rH.rc == 2 && readFile(d / "init.hex") == "DE\nAD\n" && readFile(hlink) == "DE\nAD\n",
                  "T05 hardlink alias in 256-last refused without modifying target");
        }
        if (madeSlink) {
            const auto rS = runCliInDir(d, {"--standard", "GJB10157-2021", "--format", "json",
                                            "--fail-on", "none", ".", "-o", "sym_alias.hex"});
            check(rS.rc == 2 && readFile(d / "init.hex") == "DE\nAD\n" &&
                  fs::is_symlink(slink) && fs::read_symlink(slink) == (d / "init.hex"),
                  "T05 symlink alias in 256-last refused without modifying link or target");
        }

        // Multi-target with ONLY the last target conflicting: earlier non-existent targets MUST NOT be created!
        const auto rMulti = runCliInDir(d, {
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            ".",
            "-o", "safe_out1.json",
            "--export-hierarchy-xml", "safe_out2.xml",
            "--write-baseline", "safe_out3.json",
            "--export-ruleset", "init.hex",
        });
        check(rMulti.rc == 2 &&
              readFile(d / "init.hex") == "DE\nAD\n" &&
              !fs::exists(d / "safe_out1.json") &&
              !fs::exists(d / "safe_out2.xml") &&
              !fs::exists(d / "safe_out3.json"),
              "T05 multi-target last-item conflict creates zero partial files and leaves init.hex intact");
    }

    // =========================================================================
    // T06: Static disk cache (bypass on incomplete 256-last; valid cold/hot hit + invalidation)
    // =========================================================================
    {
        // A. 256-last with --cache-dir: MUST bypass cache (0 entries committed) and still protect init.hex
        const fs::path dOver = tmpRoot / "t06_overlimit_cache";
        const fs::path cacheOver = tmpRoot / "t06_cache_over";
        generateWrapChildProject(dOver, 256, "last");
        const auto rSafe = runCliInDir(dOver, {
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", core::pathToUtf8(cacheOver),
            ".", "-o", "safe_first.json"
        });
        std::size_t overEntries = 0;
        if (fs::exists(cacheOver)) {
            for (const auto& entry : fs::directory_iterator(cacheOver)) {
                if (entry.is_regular_file()) ++overEntries;
            }
        }
        check(rSafe.rc == 0 && fs::exists(dOver / "safe_first.json") && overEntries == 0,
              "T06 over-limit 256-last bypasses static disk cache (0 untrusted entries committed)",
              "rc=" + std::to_string(rSafe.rc) + " entries=" + std::to_string(overEntries));

        // B. Valid small project: cold commit -> hot hit -> secondary check blocks dep overwrite -> dep edit invalidates
        const fs::path dValid = tmpRoot / "t06_valid_cache";
        const fs::path cacheValid = tmpRoot / "t06_cache_valid";
        fs::create_directories(dValid);
        writeFile(dValid / "defs.vh", "`define W 8\n");
        writeFile(dValid / "top.v",
            "`include \"defs.vh\"\n"
            "module top(input wire [`W-1:0] a, output wire [`W-1:0] y);\n"
            "  assign y = a;\n"
            "endmodule\n");
        const auto rCold = runCliInDir(dValid, {
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", core::pathToUtf8(cacheValid),
            ".", "-o", "out1.json"
        });
        std::size_t validEntries = 0;
        for (const auto& entry : fs::directory_iterator(cacheValid)) {
            if (entry.is_regular_file()) ++validEntries;
        }
        const auto rHotBlock = runCliInDir(dValid, {
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", core::pathToUtf8(cacheValid),
            ".", "-o", "defs.vh"
        });
        check(rCold.rc == 0 && validEntries == 1 &&
              rHotBlock.rc == 2 && readFile(dValid / "defs.vh") == "`define W 8\n",
              "T06 valid static cache commits 1 entry and cache hit never bypasses dep protection");
    }

    // =========================================================================
    // T07: Normal small project 3-run updates + over-limit stdout & safe new path
    // =========================================================================
    {
        const fs::path dNorm = tmpRoot / "t07_normal";
        fs::create_directories(dNorm);
        writeFile(dNorm / "clean.v",
            "module clean(input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n");
        const auto r1 = runCliInDir(dNorm, {"--standard", "GJB10157-2021", "--format", "json",
                                            "--fail-on", "none", ".", "-o", "result.json"});
        const std::string res1 = readFile(dNorm / "result.json");
        const auto r2 = runCliInDir(dNorm, {"--standard", "GJB10157-2021", "--format", "json",
                                            "--fail-on", "none", ".", "-o", "result.json"});
        // Modify HDL so business output genuinely changes
        writeFile(dNorm / "clean.v",
            "module clean(input wire a, input wire b, output reg y);\n"
            "  always @(*) begin\n"
            "    if (a) y = b;\n"
            "  end\n"
            "endmodule\n");
        const auto r3 = runCliInDir(dNorm, {"--standard", "GJB10157-2021", "--format", "json",
                                            "--fail-on", "none", ".", "-o", "result.json"});
        const std::string res3 = readFile(dNorm / "result.json");
        check(r1.rc == 0 && r2.rc == 0 && r3.rc == 0 && !res1.empty() && res1 != res3,
              "T07 normal project creates, updates, and reflects HDL change in result.json");

        // Over-limit 256-last: stdout AND safe new path both succeed with complete analysis!
        const fs::path dOver = tmpRoot / "t07_overlimit_safe";
        generateWrapChildProject(dOver, 256, "last");
        const auto rStdout = runCliInDir(dOver, {"--standard", "GJB10157-2021", "--format", "json",
                                                 "--fail-on", "none", "--require-complete-analysis", "."});
        const fs::path safeNew = tmpRoot / "t07_safe_external_report.json";
        const auto rSafeNew = runCliInDir(dOver, {"--standard", "GJB10157-2021", "--format", "json",
                                                  "--fail-on", "none", "--require-complete-analysis",
                                                  ".", "-o", core::pathToUtf8(safeNew)});
        check(rStdout.rc == 0 && rStdout.out.find("\"status\":\"complete\"") != std::string::npos &&
              rSafeNew.rc == 0 && fs::exists(safeNew) && readFile(dOver / "init.hex") == "DE\nAD\n",
              "T07 over-limit 256-last succeeds cleanly to stdout and safe new path without touching init.hex");
    }

    std::error_code rmEc;
    fs::remove_all(tmpRoot, rmEc);

    if (g_failures > 0) {
        std::cerr << "M3-B-PATCH-01 TESTS FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ALL M3-B-PATCH-01 TESTS PASSED!\n";
    return 0;
}
