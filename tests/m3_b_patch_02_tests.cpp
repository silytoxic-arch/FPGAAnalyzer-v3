#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "core/source.h"

#include <chrono>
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
        std::cout << "[M3-B-PATCH-02 PASS] " << label << "\n";
    } else {
        ++g_failures;
        std::cerr << "[M3-B-PATCH-02 FAIL] " << label;
        if (!detail.empty()) std::cerr << " (" << detail << ")";
        std::cerr << "\n";
    }
}

void writeFile(const fs::path& p, const std::string& content) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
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

void makeOuterRomProject(const fs::path& proj, const std::string& nestedMode) {
    writeFile(proj / "src/init.hex", "01\n02\n");
    writeFile(proj / "src/main.v",
        "module top(input wire a, output wire [7:0] q);\n"
        "  reg [7:0] ram [0:1];\n"
        "  initial $readmemh(\"init.hex\", ram);\n"
        "  assign q = ram[a];\n"
        "endmodule\n");
    if (nestedMode == "unrelated") {
        writeFile(proj / "src/src/main.v", "module other; endmodule\n");
    } else if (nestedMode == "other_rom") {
        writeFile(proj / "src/src/other.hex", "FF\nEE\n");
        writeFile(proj / "src/src/main.v",
            "module other(input wire a, output wire [7:0] q);\n"
            "  reg [7:0] mem [0:1];\n"
            "  initial $readmemh(\"other.hex\", mem);\n"
            "  assign q = mem[a];\n"
            "endmodule\n");
    }
}

} // namespace

int main() {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmpRoot = fs::temp_directory_path() / ("fpga_m3b_patch02_tests_" + std::to_string(ts));
    fs::create_directories(tmpRoot);

    // =========================================================================
    // T01: External `src/main.v` across 3 nested layouts x rel/abs x strict/default
    // =========================================================================
    for (const std::string& layout : {"absent", "unrelated", "other_rom"}) {
        for (bool useAbs : {false, true}) {
            for (bool strict : {true, false}) {
                const fs::path proj = tmpRoot / ("t01_" + layout + (useAbs ? "_abs" : "_rel") + (strict ? "_s" : "_d"));
                makeOuterRomProject(proj, layout);
                const std::string inp = useAbs ? core::pathToUtf8(proj / "src/main.v") : "src/main.v";
                std::vector<std::string> args{"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"};
                if (strict) args.push_back("--require-complete-analysis");
                args.insert(args.end(), {inp, "-o", "src/init.hex"});
                const auto r = runCliInDir(proj, args);
                const bool exactCollision = (r.err.find("拒绝覆盖受保护文件") != std::string::npos);
                const bool noBogusReadFail = (r.err.find("dep_scan_source_read_failed") == std::string::npos);
                check(r.rc == 2 && readFile(proj / "src/init.hex") == "01\n02\n" && exactCollision && noBogusReadFail,
                      "T01 layout=" + layout + (useAbs ? " abs" : " rel") + (strict ? " strict" : " default"),
                      "rc=" + std::to_string(r.rc) + " err=" + r.err.substr(0, 140));
            }
        }
    }

    // =========================================================================
    // T02: Normal 3-run updates across 6 spellings + multi-level relative dir
    // =========================================================================
    {
        for (const std::string& spelling : {"src", "./src", "src/main.v", "./src/main.v", "ABS_DIR", "ABS_FILE"}) {
            const fs::path proj = tmpRoot / ("t02_" + (spelling == "./src" ? "dotsrc" :
                                                       spelling == "src/main.v" ? "srcmain" :
                                                       spelling == "./src/main.v" ? "dotsrcmain" : spelling));
            makeOuterRomProject(proj, "absent");
            std::string arg = spelling;
            if (spelling == "ABS_DIR") arg = core::pathToUtf8(proj / "src");
            else if (spelling == "ABS_FILE") arg = core::pathToUtf8(proj / "src/main.v");

            const auto r1 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                               "--fail-on", "none", arg, "-o", "result.json"});
            const std::string out1 = readFile(proj / "result.json");
            const auto r2 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                               "--fail-on", "none", arg, "-o", "result.json"});
            const std::string out2 = readFile(proj / "result.json");
            // Modify HDL to introduce an explicit latch so business result genuinely changes
            writeFile(proj / "src/main.v",
                "module top(input wire a, input wire en, output reg [7:0] q);\n"
                "  reg [7:0] ram [0:1];\n"
                "  initial $readmemh(\"init.hex\", ram);\n"
                "  always @(*) begin\n"
                "    if (en) q = ram[a];\n"
                "  end\n"
                "endmodule\n");
            const auto r3 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                               "--fail-on", "none", arg, "-o", "result.json"});
            const std::string out3 = readFile(proj / "result.json");
            auto violationsSection = [](const std::string& json) {
                const auto vpos = json.find("\"violations\":[");
                if (vpos == std::string::npos) return std::string{};
                const auto endPos = json.find("],\"waivedViolations\"", vpos);
                return (endPos == std::string::npos) ? json.substr(vpos) : json.substr(vpos, endPos - vpos);
            };
            const std::string v1 = violationsSection(out1);
            const std::string v2 = violationsSection(out2);
            const std::string v3 = violationsSection(out3);
            check(r1.rc == 0 && r2.rc == 0 && r3.rc == 0 &&
                  fs::exists(proj / "result.json") && !fs::exists(proj / "src/result.json") &&
                  !v1.empty() && v1 == v2 &&
                  v1.find("\"ruleId\":\"R-7-1\"") == std::string::npos &&
                  v3.find("\"ruleId\":\"R-7-1\"") != std::string::npos,
                  "T02 3-run updates spelling=" + spelling,
                  "rcs=" + std::to_string(r1.rc) + "," + std::to_string(r2.rc) + "," + std::to_string(r3.rc));
        }

        // Multi-level relative directory a/b/c
        const fs::path projMulti = tmpRoot / "t02_multilevel";
        writeFile(projMulti / "a/b/c/init.hex", "01\n02\n");
        writeFile(projMulti / "a/b/c/main.v",
            "module top(input wire a, output wire [7:0] q);\n"
            "  reg [7:0] ram [0:1];\n"
            "  initial $readmemh(\"init.hex\", ram);\n"
            "  assign q = ram[a];\n"
            "endmodule\n");
        const auto m1 = runCliInDir(projMulti, {"--standard", "GJB10157-2021", "--format", "json",
                                                "--fail-on", "none", "a/b/c", "-o", "result.json"});
        const auto m2 = runCliInDir(projMulti, {"--standard", "GJB10157-2021", "--format", "json",
                                                "--fail-on", "none", "a/b/c", "-o", "result.json"});
        const auto mBlock = runCliInDir(projMulti, {"--standard", "GJB10157-2021", "--format", "json",
                                                    "--fail-on", "none", "a/b/c/main.v", "-o", "a/b/c/init.hex"});
        check(m1.rc == 0 && m2.rc == 0 && mBlock.rc == 2 &&
              readFile(projMulti / "a/b/c/init.hex") == "01\n02\n",
              "T02 multi-level relative dir a/b/c updates result.json and protects a/b/c/init.hex");
    }

    // =========================================================================
    // T03: Relative -I, nested include, shadowing, same-name different-content cwd vs src,
    //      $readmemb, parameterized ROM, and Chinese + space directory
    // =========================================================================
    {
        const fs::path proj = tmpRoot / core::pathFromUtf8("t03 中文 空格 工程");
        writeFile(proj / "init.hex", "AA\nBB\n");          // cwd resource (different content)
        writeFile(proj / "src/init.hex", "01\n02\n");      // src resource (different content)
        writeFile(proj / "src/bits.bin", "10101010\n01010101\n");
        writeFile(proj / "inc/defs.vh", "`include \"inner.vh\"\n");
        writeFile(proj / "inc/inner.vh", "`define ROM_NAME \"init.hex\"\n");
        writeFile(proj / "src/sub.v",
            "`include \"defs.vh\"\n"
            "module sub #(parameter F = \"default.hex\") (input wire a, output wire [7:0] q);\n"
            "  reg [7:0] m1 [0:1];\n"
            "  reg [7:0] m2 [0:1];\n"
            "  initial $readmemh(F, m1);\n"
            "  initial $readmemb(\"bits.bin\", m2);\n"
            "  assign q = m1[a] ^ m2[a];\n"
            "endmodule\n");
        writeFile(proj / "src/top.v",
            "`include \"defs.vh\"\n"
            "module top(input wire a, output wire [7:0] q);\n"
            "  sub #(.F(`ROM_NAME)) u(a, q);\n"
            "endmodule\n");

        // Both cwd/init.hex, src/init.hex, src/bits.bin, inc/defs.vh, and inc/inner.vh MUST be protected!
        for (const std::string& target : {"init.hex", "src/init.hex", "src/bits.bin", "inc/defs.vh", "inc/inner.vh"}) {
            const std::string before = readFile(proj / target);
            const auto r = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                              "--fail-on", "none", "-I", "inc", "src", "-o", target});
            check(r.rc == 2 && readFile(proj / target) == before,
                  "T03 Chinese+space + relative -I protects " + target,
                  "rc=" + std::to_string(r.rc));
        }
        // Safe output result.json still updates twice cleanly!
        const auto s1 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                           "--fail-on", "none", "-I", "inc", "src", "-o", "result.json"});
        const auto s2 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                           "--fail-on", "none", "-I", "inc", "src", "-o", "result.json"});
        check(s1.rc == 0 && s2.rc == 0, "T03 Chinese+space + relative -I updates result.json twice");
    }

    // =========================================================================
    // T04: Aliases (hardlink, symlink, symlink+`..`), same-name diff-dir, multi-target
    // =========================================================================
    {
        const fs::path proj = tmpRoot / "t04_aliases";
        makeOuterRomProject(proj, "unrelated");
        writeFile(proj / "other_dir/init.hex", "99\n88\n"); // Same basename in unrelated dir (safe to overwrite? No, test unrelated safe!)
        std::error_code ec;
        const fs::path hl = proj / "hard_init.hex";
        fs::create_hard_link(proj / "src/init.hex", hl, ec);
        const bool hasHl = !ec;
        ec.clear();
        const fs::path sl = proj / "sym_init.hex";
        fs::create_symlink(proj / "src/init.hex", sl, ec);
        const bool hasSl = !ec;
        ec.clear();
        fs::create_directories(proj / "src/deep");
        const fs::path srcLink = proj / "link_src";
        fs::create_directory_symlink(proj / "src", srcLink, ec);
        const bool hasSrcLink = !ec;
        ec.clear();
        const fs::path dirLink = proj / "link_deep";
        fs::create_directory_symlink(proj / "src/deep", dirLink, ec);
        const bool hasDirLink = !ec;

        if (hasHl) {
            const auto r = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                              "--fail-on", "none", "src/main.v", "-o", "hard_init.hex"});
            check(r.rc == 2 && readFile(proj / "src/init.hex") == "01\n02\n",
                  "T04 hardlink alias to src/init.hex refused");
        }
        if (hasSl) {
            const auto r = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                              "--fail-on", "none", "src/main.v", "-o", "sym_init.hex"});
            check(r.rc == 2 && readFile(proj / "src/init.hex") == "01\n02\n" && fs::is_symlink(sl),
                  "T04 symlink alias to src/init.hex refused");
        }
        if (hasSrcLink) {
            // Works under BOTH POSIX and Win32 semantics: link_src/init.hex and link_src/deep/../init.hex -> src/init.hex!
            const auto r1 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                               "--fail-on", "none", "src/main.v", "-o", "link_src/init.hex"});
            const auto r2 = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                               "--fail-on", "none", "src/main.v", "-o", "link_src/deep/../init.hex"});
            check(r1.rc == 2 && r2.rc == 2 && readFile(proj / "src/init.hex") == "01\n02\n",
                  "T04 dir symlink + .. alias (link_src/deep/../init.hex -> src/init.hex) refused");
        }
#ifndef _WIN32
        if (hasDirLink) {
            // POSIX kernel follows link_deep -> src/deep BEFORE evaluating `..` -> resolves to src/init.hex!
            const auto r = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                              "--fail-on", "none", "src/main.v", "-o", "link_deep/../init.hex"});
            check(r.rc == 2 && readFile(proj / "src/init.hex") == "01\n02\n",
                  "T04 POSIX symlink+.. alias (link_deep/../init.hex -> src/init.hex) refused");
        }
#else
        (void)hasDirLink;
#endif
        // Different directory same basename (`other_dir/init.hex`) is NOT falsely merged by basename!
        const auto rDiffDir = runCliInDir(proj, {"--standard", "GJB10157-2021", "--format", "json",
                                                 "--fail-on", "none", "src/main.v", "-o", "other_dir/init.hex"});
        check(rDiffDir.rc == 0 && readFile(proj / "src/init.hex") == "01\n02\n",
              "T04 same-basename file in unrelated directory is not falsely merged with src/init.hex");

        // Multi-target with last item conflicting
        const auto rMulti = runCliInDir(proj, {
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "src/main.v",
            "-o", "m1.json", "--export-hierarchy-xml", "m2.xml", "--export-ruleset", "src/init.hex"
        });
        check(rMulti.rc == 2 && !fs::exists(proj / "m1.json") && !fs::exists(proj / "m2.xml") &&
              readFile(proj / "src/init.hex") == "01\n02\n",
              "T04 multi-target last-item conflict creates zero partial files");
    }

    // =========================================================================
    // T05: Static disk cache isolation across different cwds, dep edit invalidation,
    //      unrelated nested file isolation, and post-hit protection
    // =========================================================================
    {
        const fs::path cacheDir = tmpRoot / "t05_shared_cache";
        const fs::path projA = tmpRoot / "t05_projA";
        const fs::path projB = tmpRoot / "t05_projB";
        makeOuterRomProject(projA, "unrelated");
        makeOuterRomProject(projB, "unrelated");
        writeFile(projB / "src/init.hex", "09\n0A\n"); // Different ROM content in projB

        // Cold build in projA
        const auto rA1 = runCliInDir(projA, {"--standard", "GJB10157-2021", "--format", "json",
                                             "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                             "src/main.v", "-o", "out1.json"});
        // Hot hit in projA (byte-identical payload proves cache hit!)
        const auto rA2 = runCliInDir(projA, {"--standard", "GJB10157-2021", "--format", "json",
                                             "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                             "src/main.v", "-o", "out2.json"});
        const bool hotHitA = (rA1.rc == 0 && rA2.rc == 0 &&
                              readFile(projA / "out1.json") == readFile(projA / "out2.json"));

        // Cache hit in projA MUST STILL block overwriting src/init.hex!
        const auto rAHitBlock = runCliInDir(projA, {"--standard", "GJB10157-2021", "--format", "json",
                                                    "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                                    "src/main.v", "-o", "src/init.hex"});

        // Modifying unrelated nested src/src/main.v does NOT change projA's cache key (still hits!)
        writeFile(projA / "src/src/main.v", "module other2; wire x = 1'b0; endmodule\n");
        const auto rA3 = runCliInDir(projA, {"--standard", "GJB10157-2021", "--format", "json",
                                             "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                             "src/main.v", "-o", "out3.json"});
        const bool unrelatedIgnored = (rA3.rc == 0 && readFile(projA / "out3.json") == readFile(projA / "out1.json"));

        // Running identical relative `src/main.v` in projB MUST NOT cross-hit projA's cache entry!
        std::size_t entriesBeforeB = 0;
        for (const auto& e : fs::directory_iterator(cacheDir)) {
            if (e.is_regular_file()) ++entriesBeforeB;
        }
        const auto rB1 = runCliInDir(projB, {"--standard", "GJB10157-2021", "--format", "json",
                                             "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                             "src/main.v", "-o", "outB.json"});
        std::size_t entriesAfterB = 0;
        for (const auto& e : fs::directory_iterator(cacheDir)) {
            if (e.is_regular_file()) ++entriesAfterB;
        }
        const bool noCrossCwdHit = (rB1.rc == 0 && entriesAfterB == entriesBeforeB + 1);

        // Editing actual dependency src/init.hex in projA MUST invalidate cache (creates a new entry)!
        writeFile(projA / "src/init.hex", "DE\nAD\n");
        const auto rA4 = runCliInDir(projA, {"--standard", "GJB10157-2021", "--format", "json",
                                             "--fail-on", "none", "--cache-dir", core::pathToUtf8(cacheDir),
                                             "src/main.v", "-o", "out4.json"});
        std::size_t entriesAfterRomEdit = 0;
        for (const auto& e : fs::directory_iterator(cacheDir)) {
            if (e.is_regular_file()) ++entriesAfterRomEdit;
        }
        const bool romEditInvalidated = (rA4.rc == 0 && entriesAfterRomEdit == entriesAfterB + 1);

        check(hotHitA && rAHitBlock.rc == 2 && readFile(projA / "src/init.hex") == "DE\nAD\n" &&
              unrelatedIgnored && noCrossCwdHit && romEditInvalidated,
              "T05 static cache: hot hit, post-hit protection, unrelated nested ignored, no cross-cwd hit, ROM edit invalidates",
              "hot=" + std::to_string(hotHitA) + " block=" + std::to_string(rAHitBlock.rc) +
                  " unrel=" + std::to_string(unrelatedIgnored) + " nocross=" + std::to_string(noCrossCwdHit) +
                  " romInv=" + std::to_string(romEditInvalidated));
    }

    std::error_code rmEc;
    fs::remove_all(tmpRoot, rmEc);

    if (g_failures > 0) {
        std::cerr << "M3-B-PATCH-02 TESTS FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ALL M3-B-PATCH-02 TESTS PASSED!\n";
    return 0;
}
