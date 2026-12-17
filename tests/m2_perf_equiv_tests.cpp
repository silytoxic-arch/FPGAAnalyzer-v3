#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#include "core/source.h"
#include "parser/design_parser.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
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

fs::path findBundledYosys() {
    if (const char* env = std::getenv("FPGA_TEST_YOSYS_PATH"); env && *env) {
        const fs::path p = core::pathFromUtf8(env);
        if (fs::exists(p)) return p;
    }
    const fs::path srcRoot = core::pathFromUtf8(FPGA_SOURCE_DIR);
    const fs::path macBundled =
        srcRoot / "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    if (fs::exists(macBundled)) return macBundled;
    return {};
}

fs::path makeTempDir(const std::string& tag) {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() / ("fpga_m2_test_" + tag + "_" + std::to_string(ts));
    fs::create_directories(dir);
    return dir;
}

void setEnvThreads(const char* val) {
#ifdef _WIN32
    _putenv_s("FPGA_ANALYZER_THREADS", val ? val : "");
#else
    if (val) setenv("FPGA_ANALYZER_THREADS", val, 1);
    else unsetenv("FPGA_ANALYZER_THREADS");
#endif
}

// 1. M2-02 NetlistViolationDedupIndex ISSUE-017 distinct-dir same-basename & symlink equivalence
void testNetlistDedupDistinctDirAndSymlink() {
    const fs::path yosysBin = findBundledYosys();
    if (yosysBin.empty()) {
        std::cout << "[SKIP] testNetlistDedupDistinctDirAndSymlink (bundled yosys not found)\n";
        return;
    }
    const fs::path tmp = makeTempDir("dedup");
    const fs::path fA = tmp / "dir_a" / "shared_name.v";
    const fs::path fB = tmp / "dir_b" / "shared_name.v";

    // Both dir_a/shared_name.v and dir_b/shared_name.v have a Yosys-detected
    // RTLIL combinational loop (GJB10157.7.2.2) at the exact same line number
    // and identical basename. NetlistViolationDedupIndex must preserve BOTH!
    writeFile(fA,
        "module mod_a(input wire a, output wire y);\n"
        "  wire w1, w2;\n"
        "  assign w1 = w2 & a;\n"
        "  assign w2 = ~w1;\n"
        "  assign y = w2;\n"
        "endmodule\n");
    writeFile(fB,
        "module mod_b(input wire a, output wire y);\n"
        "  wire w1, w2;\n"
        "  assign w1 = w2 & a;\n"
        "  assign w2 = ~w1;\n"
        "  assign y = w2;\n"
        "endmodule\n");

    const fs::path fTop = tmp / "top.v";
    writeFile(fTop,
        "module top(input wire a, output wire y1, output wire y2);\n"
        "  mod_a u_a(.a(a), .y(y1));\n"
        "  mod_b u_b(.a(a), .y(y2));\n"
        "endmodule\n");

    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = true;
    opts.yosysPath = yosysBin;
    opts.disableYosysCache = true;

    analysis::Analyzer analyzer(opts);
    const auto res = analyzer.analyzePaths({fTop, fA, fB});

    std::size_t rtlilLoopA = 0;
    std::size_t rtlilLoopB = 0;
    std::size_t nativeLoopCount = 0;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB10157.7.2.2") {
            const bool isRtlil = v.message.find("[RTLIL细化校验]") != std::string::npos;
            if (isRtlil) {
                if (v.module && *v.module == "mod_a") ++rtlilLoopA;
                if (v.module && *v.module == "mod_b") ++rtlilLoopB;
            } else {
                ++nativeLoopCount;
            }
        }
    }
    check(rtlilLoopA == 1 && rtlilLoopB == 1 && nativeLoopCount == 2,
          "M2-02 ISSUE-017: distinct-directory same-basename files must NOT falsely dedup (got rtlilA=" +
              std::to_string(rtlilLoopA) + ", rtlilB=" + std::to_string(rtlilLoopB) +
              ", native=" + std::to_string(nativeLoopCount) + ")");

#ifndef _WIN32
    // 1b. Symlink alias pointing to fA: exact native vs RTLIL counts must match direct fA analysis (no duplicates)
    const auto resDirectA = analyzer.analyzePaths({fA});
    std::size_t directNativeLoops = 0, directRtlilLoops = 0;
    for (const auto& v : resDirectA.violations) {
        if (v.ruleId == "GJB10157.7.2.2") {
            if (v.message.find("[RTLIL细化校验]") != std::string::npos) ++directRtlilLoops;
            else ++directNativeLoops;
        }
    }
    check(directRtlilLoops == 1, "direct fA must emit exactly 1 RTLIL comb loop (got " + std::to_string(directRtlilLoops) + ")");

    const fs::path linkA = tmp / "alias_a.v";
    std::error_code ec;
    fs::create_symlink(fA, linkA, ec);
    check(!ec, "create_symlink(fA, alias_a.v) must succeed");
    if (!ec) {
        const auto resLink = analyzer.analyzePaths({linkA});
        std::size_t linkNativeLoops = 0, linkRtlilLoops = 0;
        for (const auto& v : resLink.violations) {
            if (v.ruleId == "GJB10157.7.2.2") {
                if (v.message.find("[RTLIL细化校验]") != std::string::npos) ++linkRtlilLoops;
                else ++linkNativeLoops;
            }
        }
        check(linkNativeLoops == directNativeLoops && linkRtlilLoops == 1,
              "M2-R07 symlink alias must emit exact same native (" + std::to_string(linkNativeLoops) +
                  " vs " + std::to_string(directNativeLoops) + ") and RTLIL (" +
                  std::to_string(linkRtlilLoops) + " vs 1) comb loop counts without duplication");
    }

    // 1c. Symlink alias dedup across native + RTLIL for the SAME physical file:
    // Native static check emits GJB10157.7.2.1 on line 2; Yosys RTLIL also detects $dlatch on line 2.
    // Even when accessed through a symlink alias in a different directory, NetlistViolationDedupIndex
    // must recognize same physical file identity and deduplicate RTLIL against native (native==1, rtlil==0).
    const fs::path fLatchReal = tmp / "real_dir" / "latch_unit.v";
    writeFile(fLatchReal,
        "module latch_unit(input wire en, input wire d, output reg q);\n"
        "  always @(*) begin\n"
        "    if (en) q = d;\n"
        "  end\n"
        "endmodule\n");
    const fs::path fLatchLink = tmp / "link_dir" / "latch_alias.v";
    fs::create_directories(fLatchLink.parent_path(), ec);
    ec.clear();
    fs::create_symlink(fLatchReal, fLatchLink, ec);
    check(!ec, "create_symlink(fLatchReal, fLatchLink) must succeed");
    if (!ec) {
        const auto resLatchLink = analyzer.analyzePaths({fLatchLink});
        std::size_t nativeLatch = 0, rtlilLatch = 0;
        for (const auto& v : resLatchLink.violations) {
            if (v.ruleId == "GJB10157.7.2.1") {
                if (v.message.find("[RTLIL细化校验]") != std::string::npos) ++rtlilLatch;
                else ++nativeLatch;
            }
        }
        check(nativeLatch == 1 && rtlilLatch == 0,
              "M2-R07 symlink alias same physical file must deduplicate RTLIL latch against native (native=" +
                  std::to_string(nativeLatch) + ", rtlil=" + std::to_string(rtlilLatch) + ")");
    }
#endif
    fs::remove_all(tmp);
}

// 2. M2-03 Read-only shared ParseCacheScope snapshot across concurrent workers
void testReadOnlySharedParseCache() {
    const fs::path tmp = makeTempDir("parsecache");
    std::vector<core::SourceFile> sources;
    for (int i = 0; i < 8; ++i) {
        const fs::path p = tmp / ("m" + std::to_string(i) + ".v");
        const std::string code =
            "module m" + std::to_string(i) + "(input wire clk, input wire d, output reg q);\n"
            "  always @(posedge clk) q <= d;\n"
            "endmodule\n";
        writeFile(p, code);
        sources.emplace_back(p, core::HdlLanguage::Verilog, code);
    }

    parser::ParseCacheScope parent;
    {
        std::vector<parser::ParseCacheStatePtr> shards(4);
        std::vector<std::thread> prewarm;
        for (std::size_t w = 0; w < 4; ++w) {
            prewarm.emplace_back([&, w] {
                parser::ParseCacheScope local;
                for (std::size_t i = w; i < sources.size(); i += 4) {
                    (void)parser::tokenizeView(sources[i]);
                    (void)parser::parseDesignUnitsView(sources[i]);
                }
                shards[w] = local.extractState();
            });
        }
        for (auto& t : prewarm) t.join();
        for (auto& s : shards) parent.mergeState(std::move(s));
    }

    std::atomic<std::size_t> totalTokHits{0};
    std::atomic<std::size_t> totalUnitHits{0};
    std::atomic<std::size_t> totalMisses{0};
    std::vector<std::thread> readers;
    for (int w = 0; w < 4; ++w) {
        readers.emplace_back([&] {
            parser::ParseCacheScope child(parent.state());
            for (const auto& src : sources) {
                const auto toks = parser::tokenizeView(src);
                const auto units = parser::parseDesignUnitsView(src);
                check(!toks->empty() && units->size() == 1, "shared read-only parse snapshot returned valid tokens/units");
            }
            const auto st = child.stats();
            totalTokHits.fetch_add(st.tokenizeHits);
            totalUnitHits.fetch_add(st.parseUnitHits);
            totalMisses.fetch_add(st.tokenizeMisses + st.parseUnitMisses);
        });
    }
    for (auto& t : readers) t.join();

    check(totalTokHits.load() == 32, "expected 32 tokenize hits from read-only parent (got " + std::to_string(totalTokHits.load()) + ")");
    check(totalUnitHits.load() == 32, "expected 32 parseUnit hits from read-only parent (got " + std::to_string(totalUnitHits.load()) + ")");
    check(totalMisses.load() == 0, "expected 0 cache misses when pre-warmed (got " + std::to_string(totalMisses.load()) + ")");
    fs::remove_all(tmp);
}

// 3. M2-03 Single-thread vs default-parallel determinism on multi-file Verilog project
void testSingleThreadVsParallelDeterminism() {
    const fs::path tmp = makeTempDir("det");
    std::vector<fs::path> paths;
    for (int i = 0; i < 8; ++i) {
        const fs::path p = tmp / ("unit_" + std::to_string(i) + ".v");
        writeFile(p,
            "module unit_" + std::to_string(i) + "(\n"
            "  input wire clk,\n"
            "  input wire rst_n,\n"
            "  input wire [7:0] din,\n"
            "  output reg [7:0] dout\n"
            ");\n"
            "  reg [3:0] tmp_v;\n"
            "  always @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) dout <= 8'h00;\n"
            "    else dout <= din + 1;\n"
            "  end\n"
            "  always @(*) begin\n"
            "    if (din[0]) tmp_v = din[3:0];\n"
            "  end\n"
            "endmodule\n");
        paths.push_back(p);
    }

    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = false;

    setEnvThreads("1");
    const auto stRes = analysis::Analyzer(opts).analyzePaths(paths);
    setEnvThreads(nullptr);
    const auto parRes = analysis::Analyzer(opts).analyzePaths(paths);

    check(stRes.violations.size() == parRes.violations.size(),
          "ST vs PAR violation count must match (" + std::to_string(stRes.violations.size()) +
              " vs " + std::to_string(parRes.violations.size()) + ")");
    const std::size_t n = std::min(stRes.violations.size(), parRes.violations.size());
    bool allExact = true;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& a = stRes.violations[i];
        const auto& b = parRes.violations[i];
        if (a.ruleId != b.ruleId || a.severity != b.severity || a.file != b.file ||
            a.line != b.line || a.column != b.column || a.message != b.message) {
            allExact = false;
            std::cerr << "[DIFF] idx=" << i << " ST=(" << a.ruleId << "," << a.line << ") PAR=("
                      << b.ruleId << "," << b.line << ")\n";
            break;
        }
    }
    check(allExact, "ST vs PAR ordered violations must be 100% identical");
    fs::remove_all(tmp);
}

} // namespace

int main() {
    testNetlistDedupDistinctDirAndSymlink();
    testReadOnlySharedParseCache();
    testSingleThreadVsParallelDeterminism();
    if (gFailures != 0) {
        std::cerr << "m2_perf_equiv_unit FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "m2_perf_equiv_unit PASSED.\n";
    return 0;
}
