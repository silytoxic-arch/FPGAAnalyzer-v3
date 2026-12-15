#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/report_diff.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[M3-B-R-Final FAIL] " << msg << '\n';
        ++g_failures;
    } else {
        std::cout << "[M3-B-R-Final PASS] " << msg << '\n';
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

std::string getPidTag() {
#ifdef _WIN32
    return std::to_string(_getpid());
#else
    return std::to_string(getpid());
#endif
}

// =============================================================================
// F01: Parameterized / Override / Concat / Dynamic ROM Write Protection
// =============================================================================
void testF01ParameterizedAndDynamicRom(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    const fs::path base = root / "f01_rom";
    fs::create_directories(base);

    const std::string paramMain =
        "module top(input wire a, output wire [7:0] q);\n"
        "  parameter FILE = \"init.hex\";\n"
        "  reg [7:0] mem [0:1];\n"
        "  initial $readmemh(FILE, mem);\n"
        "  assign q = mem[a];\n"
        "endmodule\n";
    const std::string initHex = "01\n02\n";

    // 1. Exact 3-step real-Yosys control (missing ROM -> restored ROM -> conflict output)
    if (yosysBin) {
        const fs::path p3 = base / "three_step";
        fs::create_directories(p3);
        writeTextFile(p3 / "main.v", paramMain);
        ScopedCwd cwd(p3);

        // Step 1: missing init.hex -> Yosys synthesis MUST fail (strict exit 3)
        std::string o1, e1;
        const int rcMiss = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--no-yosys-cache", "."
        }, o1, e1);
        check(rcMiss == 3 && o1.find("\"state\":\"failed\"") != std::string::npos,
              "F01 Step 1: missing init.hex fails real Yosys synthesis (strict exit 3)");

        // Step 2: restore init.hex -> Yosys synthesis MUST succeed (strict exit 0)
        writeTextFile(p3 / "init.hex", initHex);
        std::string o2, e2;
        const int rcOk = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--no-yosys-cache", "."
        }, o2, e2);
        check(rcOk == 0 && o2.find("\"state\":\"succeeded\"") != std::string::npos,
              "F01 Step 2: restored init.hex succeeds real Yosys synthesis (strict exit 0)");

        // Step 3: conflict outputs (directory & single file, strict & default) MUST return 2 and preserve init.hex!
        for (bool strictMode : {true, false}) {
            for (const std::string& inputArg : {std::string("."), std::string("main.v")}) {
                std::vector<std::string> args = {
                    "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                    "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                    "-o", "init.hex"
                };
                if (strictMode) args.push_back("--require-complete-analysis");
                args.push_back(inputArg);
                std::string oc, ec;
                const int rcCol = runCli(args, oc, ec);
                check(rcCol == 2 && readTextFile(p3 / "init.hex") == initHex && !ec.empty(),
                      "F01 Step 3: conflict -o init.hex (" + inputArg + ", strict=" +
                          (strictMode ? "1" : "0") + ") rejected with exit 2 and preserves init.hex");
            }
        }

        // Hardlink alias to init.hex rejected with exit 2
        const fs::path hl = p3 / "hl_init.json";
        std::error_code hlec;
        fs::create_hard_link(p3 / "init.hex", hl, hlec);
        if (!hlec) {
            std::string oh, eh;
            const int rcHl = runCli({
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                "-o", core::pathToUtf8(hl), "."
            }, oh, eh);
            check(rcHl == 2 && readTextFile(p3 / "init.hex") == initHex,
                  "F01 hardlink alias to parameterized init.hex rejected with exit 2");
            fs::remove(hl, hlec);
        }

        // Symlink alias (where OS allows)
        const fs::path sym = p3 / "sym_init.json";
        std::error_code symec;
        fs::create_symlink(p3 / "init.hex", sym, symec);
        if (!symec) {
            std::string osy, esy;
            const int rcSym = runCli({
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                "-o", core::pathToUtf8(sym), "."
            }, osy, esy);
            check(rcSym == 2 && readTextFile(p3 / "init.hex") == initHex,
                  "F01 symlink alias to parameterized init.hex rejected with exit 2");
            fs::remove(sym, symec);
        }

        // Multi-output atomic pre-check: earlier -o safe_multi.json must NOT be created when --export-ruleset collides with init.hex!
        const fs::path multiEarly = p3 / "safe_multi_must_not_exist.json";
        std::string om, em;
        const int rcMulti = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "-o", core::pathToUtf8(multiEarly),
            "--export-ruleset", "init.hex",
            "."
        }, om, em);
        check(rcMulti == 2 && !fs::exists(multiEarly) && readTextFile(p3 / "init.hex") == initHex,
              "F01 multi-output collision leaves earlier target absent and preserves init.hex");

        // Legitimate in-project repeated `-o result.json .` MUST still succeed 3 times even with parameterized ROM!
        std::string or1, er1, or2, er2, or3, er3;
        const int r1 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "-o", "result.json", "."}, or1, er1);
        const int r2 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "-o", "result.json", "."}, or2, er2);
        writeTextFile(p3 / "extra_latch.v",
            "module extra_latch(input wire en, input wire d, output reg q);\n"
            "  always @(*) if (en) q = d;\n"
            "endmodule\n");
        const int r3 = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                               "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin), "-o", "result.json", "."}, or3, er3);
        const std::string res3 = readTextFile(p3 / "result.json");
        check(r1 == 0 && r2 == 0 && r3 == 0 && res3.find("R-7-1") != std::string::npos &&
                  readTextFile(p3 / "init.hex") == initHex,
              "F01 legitimate repeated `-o result.json .` succeeds 3x and reflects HDL edits while protecting init.hex");
    }

    // 2. Instance parameter override (actual overridden ROM protected, default absent!), localparam, concat, readmemb, macro, external ROM
    {
        const fs::path pOv = base / "param_override_and_variants";
        const fs::path extDir = base / "ext_rom_outside";
        fs::create_directories(pOv / "sub");
        fs::create_directories(extDir);

        const std::string ovContent = "AA\nBB\n";
        const std::string posContent = "11\n22\n";
        const std::string lpContent = "0101\n1010\n";
        const std::string catContent = "CC\nDD\n";
        const std::string macContent = "EE\nFF\n";
        const std::string extContent = "33\n44\n";

        writeTextFile(pOv / "actual_override.dat", ovContent);
        writeTextFile(pOv / "pos_override.rom", posContent);
        writeTextFile(pOv / "lp_bits.bin", lpContent);
        writeTextFile(pOv / "sub/cat_rom.txt", catContent);
        writeTextFile(pOv / "macro_rom.mem", macContent);
        writeTextFile(extDir / "external_init.dat", extContent);

        writeTextFile(pOv / "rom_leaf.v",
            "module rom_leaf #(parameter FILE = \"nonexistent_default.hex\") (\n"
            "  input wire a, output wire [7:0] q\n"
            ");\n"
            "  reg [7:0] mem [0:1];\n"
            "  initial $readmemh(FILE, mem);\n"
            "  assign q = mem[a];\n"
            "endmodule\n");
        writeTextFile(pOv / "top_variants.v",
            "`define MAC_ROM \"macro_rom.mem\"\n"
            "module top_variants(input wire a, output wire [7:0] q0, output wire [7:0] q1,\n"
            "                    output wire [3:0] q2, output wire [7:0] q3, output wire [7:0] q4, output wire [7:0] q5);\n"
            "  localparam LP_BIN = \"lp_bits.bin\";\n"
            "  localparam DIR_P = \"sub/\";\n"
            "  localparam CAT_P = {DIR_P, \"cat_rom\", \".txt\"};\n"
            "  rom_leaf #(.FILE(\"actual_override.dat\")) u_named (.a(a), .q(q0));\n"
            "  rom_leaf #(\"pos_override.rom\") u_pos (.a(a), .q(q1));\n"
            "  reg [3:0] m_bin [0:1];\n"
            "  reg [7:0] m_cat [0:1];\n"
            "  reg [7:0] m_mac [0:1];\n"
            "  reg [7:0] m_ext [0:1];\n"
            "  initial begin\n"
            "    $readmemb(LP_BIN, m_bin);\n"
            "    $readmemh(CAT_P, m_cat);\n"
            "    $readmemh(`MAC_ROM, m_mac);\n"
            "    $readmemh(\"../ext_rom_outside/external_init.dat\", m_ext);\n"
            "  end\n"
            "  assign q2 = m_bin[a];\n"
            "  assign q3 = m_cat[a];\n"
            "  assign q4 = m_mac[a];\n"
            "  assign q5 = m_ext[a];\n"
            "endmodule\n");

        ScopedCwd cwd(pOv);
        // Verify real Yosys elaborates this overridden project cleanly!
        if (yosysBin) {
            std::string oy, ey;
            const int rcY = runCli({
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--require-complete-analysis", "--top-module", "top_variants",
                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                "--no-yosys-cache", "."
            }, oy, ey);
            const auto jy = core::parseJson(oy);
            const bool yStateOk = jy.ok() && jy.value->field("yosysBackend") &&
                jy.value->field("yosysBackend")->field("state") &&
                jy.value->field("yosysBackend")->field("state")->asString() &&
                *jy.value->field("yosysBackend")->field("state")->asString() == "succeeded";
            check(rcY == 0 && yStateOk,
                  "F01 overridden/concat/localparam/macro/external ROM project elaborates cleanly with real Yosys");
        }

        const std::vector<std::pair<fs::path, std::string>> protectedTargets = {
            {pOv / "actual_override.dat", ovContent},
            {pOv / "pos_override.rom", posContent},
            {pOv / "lp_bits.bin", lpContent},
            {pOv / "sub/cat_rom.txt", catContent},
            {pOv / "macro_rom.mem", macContent},
            {extDir / "external_init.dat", extContent},
        };
        for (const auto& [targetP, expectedContent] : protectedTargets) {
            std::string oo, eo;
            const int rcP = runCli({
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "-o", core::pathToUtf8(targetP), "."
            }, oo, eo);
            check(rcP == 2 && readTextFile(targetP) == expectedContent,
                  "F01 protects resolved ROM variant (" + core::pathToUtf8(targetP.filename()) + ") with exit 2");
        }
    }

    // 3. Truly unresolvable dynamic ROM expression -> fail-closed refuses overwriting ANY existing file (no extension whitelist),
    //    both with and without Yosys, while allowing a brand-new non-existent safe path or stdout!
    {
        const fs::path pDyn = base / "dynamic_unresolvable";
        fs::create_directories(pDyn);
        const std::string dynRomContent = "55\n66\n";
        writeTextFile(pDyn / "secret_table.custom", dynRomContent);
        writeTextFile(pDyn / "dyn.v",
            "module dyn(input wire sel, input wire a, output wire [7:0] q);\n"
            "  reg [7:0] mem [0:1];\n"
            "  initial $readmemh(sel ? \"secret_table.custom\" : \"other.custom\", mem);\n"
            "  assign q = mem[a];\n"
            "endmodule\n");
        ScopedCwd cwd(pDyn);

        std::string od1, ed1;
        const int rcDynNoYosys = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "-o", "secret_table.custom", "."
        }, od1, ed1);
        check(rcDynNoYosys == 2 && readTextFile(pDyn / "secret_table.custom") == dynRomContent && !ed1.empty(),
              "F01 unresolvable dynamic ROM fail-closed blocks overwriting existing file without Yosys (exit 2)");

        if (yosysBin) {
            std::string od2, ed2;
            const int rcDynYosys = runCli({
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
                "-o", "secret_table.custom", "."
            }, od2, ed2);
            check(rcDynYosys == 2 && readTextFile(pDyn / "secret_table.custom") == dynRomContent,
                  "F01 unresolvable dynamic ROM fail-closed blocks overwriting existing file even if Yosys fails (exit 2)");
        }

        const fs::path brandNewOut = base / "safe_new_dynamic_report.json";
        std::string od3, ed3;
        const int rcDynSafe = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "-o", core::pathToUtf8(brandNewOut), "."
        }, od3, ed3);
        check(rcDynSafe == 0 && fs::is_regular_file(brandNewOut) &&
                  readTextFile(pDyn / "secret_table.custom") == dynRomContent,
              "F01 unresolvable dynamic ROM allows safe output to brand-new non-existent file (exit 0)");
    }
}

// =============================================================================
// F02: Strict Missing-Evidence & Contradiction Contract + Poisoned FPGACACHE5 Isolation
// =============================================================================
void testF02StrictComparisonEvidenceContract(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    const fs::path base = root / "f02_compare";
    fs::create_directories(base);

    const fs::path projA = base / "proj_a";
    fs::create_directories(projA);
    writeTextFile(projA / "top.v",
        "module top(input wire clk, input wire d, output reg q);\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    const fs::path validPrev = base / "valid_prev.json";
    {
        std::string o, e;
        const int rc = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "-o", core::pathToUtf8(validPrev), core::pathToUtf8(projA / "top.v")
        }, o, e);
        check(rc == 0 && fs::is_regular_file(validPrev), "F02 generated clean valid baseline report");
    }
    const std::string validJson = readTextFile(validPrev);

    auto replaceFirst = [](std::string text, const std::string& from, const std::string& to) -> std::string {
        const auto pos = text.find(from);
        if (pos != std::string::npos) text.replace(pos, from.size(), to);
        return text;
    };

    // Build exact F02 missing-evidence & contradiction variants (ALL must return exit 2, empty stdout, non-empty stderr!)
    std::vector<std::pair<std::string, std::string>> exit2Variants;

    // 1. Delete entire stages array
    {
        std::string s = validJson;
        const auto pos = s.find(",\"stages\":[");
        const auto endPos = s.find("],\"reasons\":", pos);
        if (pos != std::string::npos && endPos != std::string::npos) {
            s.erase(pos, endPos - pos + 1); // keep ",\"reasons\":"
        }
        exit2Variants.emplace_back("delete_stages", std::move(s));
    }
    // 2. Keep ONLY {"status":"complete"} inside analysisCompleteness
    {
        std::string s = validJson;
        const auto pos = s.find("\"analysisCompleteness\":{");
        const auto endPos = s.find("},\"qualityGate\":", pos);
        if (pos != std::string::npos && endPos != std::string::npos) {
            s.replace(pos, endPos - pos + 1, "\"analysisCompleteness\":{\"status\":\"complete\"}");
        }
        exit2Variants.emplace_back("only_status_complete", std::move(s));
    }
    // 3. discovery succeeded with evidenceSource="none"
    exit2Variants.emplace_back("discovery_succeeded_evidence_none",
        replaceFirst(validJson,
            "{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}",
            "{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"none\"}"));
    // 4. discovery succeeded with missing evidenceSource
    exit2Variants.emplace_back("discovery_succeeded_missing_evidence",
        replaceFirst(validJson,
            "{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}",
            "{\"stage\":\"discovery\",\"state\":\"succeeded\"}"));
    // 5. real project input (filesAnalyzed>0) marks discovery not_applicable
    exit2Variants.emplace_back("discovery_not_applicable_on_project",
        replaceFirst(validJson,
            "{\"stage\":\"discovery\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}",
            "{\"stage\":\"discovery\",\"state\":\"not_applicable\",\"evidenceSource\":\"live_execution\"}"));
    // 6. delete requestedStages
    {
        std::string s = validJson;
        const auto pos = s.find(",\"requestedStages\":[");
        const auto endPos = s.find("],\"incompleteStages\":", pos);
        if (pos != std::string::npos && endPos != std::string::npos) {
            s.erase(pos, endPos - pos + 1);
        }
        exit2Variants.emplace_back("delete_requestedStages", std::move(s));
    }
    // 7. delete scope
    exit2Variants.emplace_back("delete_scope", replaceFirst(validJson, ",\"scope\":\"project\"", ""));
    // 8. delete eligibleForProjectGate
    exit2Variants.emplace_back("delete_eligibleForProjectGate",
        replaceFirst(validJson, ",\"eligibleForProjectGate\":true", ""));
    // 9. delete qualityGate.eligibleForGate
    exit2Variants.emplace_back("delete_qualityGate_eligibleForGate",
        replaceFirst(validJson, ",\"eligibleForGate\":true", ""));
    // 10. delete required core stage `rules` from stages
    exit2Variants.emplace_back("delete_core_stage_rules",
        replaceFirst(validJson,
            ",{\"stage\":\"rules\",\"state\":\"succeeded\",\"evidenceSource\":\"live_execution\"}", ""));

    for (const auto& [name, content] : exit2Variants) {
        const fs::path vp = base / (name + ".json");
        writeTextFile(vp, content);
        const fs::path mustNotWriteBase = base / ("base_" + name + ".json");
        for (bool withReg : {false, true}) {
            std::vector<std::string> args = {
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--require-complete-analysis", "--compare-report", core::pathToUtf8(vp),
                "--write-baseline", core::pathToUtf8(mustNotWriteBase)
            };
            if (withReg) args.push_back("--fail-on-regression");
            args.push_back(core::pathToUtf8(projA / "top.v"));
            std::string o, e;
            const int rc = runCli(args, o, e);
            check(rc == 2 && o.empty() && !e.empty() && !fs::exists(mustNotWriteBase),
                  "F02 variant [" + name + "] (failOnReg=" + (withReg ? "1" : "0") +
                      ") returns exit 2, empty stdout, diagnostic stderr, no baseline written");
        }
    }

    // Valid same-scope complete report (unrequested Yosys): strict + fail-on-regression -> exit 0!
    {
        std::string o, e;
        const int rc = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--fail-on-regression",
            "--compare-report", core::pathToUtf8(validPrev), core::pathToUtf8(projA / "top.v")
        }, o, e);
        check(rc == 0 && o.find("\"status\":\"complete\"") != std::string::npos,
              "F02 valid same-scope complete report (unrequested Yosys) returns 0");
    }

    // VHDL-only legitimate Yosys not_applicable -> complete & comparable (exit 0)!
    if (yosysBin) {
        const fs::path vhdlDir = base / "vhdl_only";
        fs::create_directories(vhdlDir);
        writeTextFile(vhdlDir / "clean.vhd",
            "library ieee;\nuse ieee.std_logic_1164.all;\n"
            "entity clean is port(clk : in std_logic; d : in std_logic; q : out std_logic); end entity;\n"
            "architecture rtl of clean is begin process(clk) begin if rising_edge(clk) then q <= d; end if; end process; end architecture;\n");
        const fs::path vhdlPrev = base / "vhdl_prev.json";
        std::string o1, e1, o2, e2;
        const int rc1 = runCli({
            "--standard", "GJB9765-2020", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "-o", core::pathToUtf8(vhdlPrev), core::pathToUtf8(vhdlDir / "clean.vhd")
        }, o1, e1);
        const int rc2 = runCli({
            "--standard", "GJB9765-2020", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--fail-on-regression",
            "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--compare-report", core::pathToUtf8(vhdlPrev), core::pathToUtf8(vhdlDir / "clean.vhd")
        }, o2, e2);
        check(rc1 == 0 && rc2 == 0,
              "F02 VHDL-only legitimate Yosys not_applicable remains complete & comparable (exit 0)");
    }

    // Poisoned FPGACACHE5 isolation: old FPGACACHE5 file is never reused & stays untouched byte-for-byte!
    {
        const fs::path cacheDir = base / "cache_f02_iso";
        fs::create_directories(cacheDir);
        const fs::path oldV5 = cacheDir / "poisoned_v5_entry.cache";
        const std::string oldV5Bytes =
            "FPGACACHE5\n0000000000000001\n0\ncomplete\n1,0\n2\n0000000000000000\n0\n{}";
        writeTextFile(oldV5, oldV5Bytes);

        // Warmup in default mode with validPrev, then switch to strict mode -> both succeed cleanly on FPGACACHE6
        std::string od, ed, os, es;
        const int rcDef = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", core::pathToUtf8(cacheDir),
            "--compare-report", core::pathToUtf8(validPrev), core::pathToUtf8(projA / "top.v")
        }, od, ed);
        const int rcStr = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--cache-dir", core::pathToUtf8(cacheDir),
            "--compare-report", core::pathToUtf8(validPrev), core::pathToUtf8(projA / "top.v")
        }, os, es);
        check(rcDef == 0 && rcStr == 0 && readTextFile(oldV5) == oldV5Bytes,
              "F02 FPGACACHE5 isolated untouched byte-for-byte & default->strict cache warmup works cleanly");

        // Also confirm count_only default-mode warmup cannot poison strict mode via cache!
        const fs::path cntPrev = base / "cnt_prev.json";
        std::string oc0, ec0, oc1, ec1, oc2, ec2;
        runCli({"--line-count", "--format", "json", "-o", core::pathToUtf8(cntPrev), core::pathToUtf8(projA / "top.v")}, oc0, ec0);
        const int rcCntDef = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", core::pathToUtf8(cacheDir),
            "--compare-report", core::pathToUtf8(cntPrev), core::pathToUtf8(projA / "top.v")
        }, oc1, ec1);
        const int rcCntStr = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--cache-dir", core::pathToUtf8(cacheDir),
            "--compare-report", core::pathToUtf8(cntPrev), core::pathToUtf8(projA / "top.v")
        }, oc2, ec2);
        check(rcCntDef == 0 && rcCntStr == 3,
              "F02 default-mode warmup on count_only never poisons strict mode (strict still returns 3)");
    }
}

// =============================================================================
// F03: Real Static Cache Hit + Secondary Dependency Merge Protection Branch Proof
// =============================================================================
void testF03CacheHitSecondaryProtectionBranch(const fs::path& root, const std::optional<fs::path>& yosysBin) {
    const fs::path base = root / "f03_cache_branch";
    const fs::path proj = base / "proj";
    const fs::path cacheDir = base / "static_cache";
    fs::create_directories(proj);
    fs::create_directories(cacheDir);

    const std::string defsOrig = "`define WIDTH 8\n";
    writeTextFile(proj / "defs.vh", defsOrig);
    writeTextFile(proj / "top.v",
        "`include \"defs.vh\"\n"
        "module top(input wire clk, input wire [`WIDTH-1:0] d, output reg [`WIDTH-1:0] q);\n"
        "  always @(posedge clk) q <= d;\n"
        "endmodule\n");

    ScopedCwd cwd(proj);

    // 1. Safe cold run creates real FPGACACHE6 entry on disk
    const fs::path safeOut1 = base / "safe1.json";
    std::string o1, e1;
    const int rc1 = runCli({
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", core::pathToUtf8(cacheDir),
        "-o", core::pathToUtf8(safeOut1), "top.v"
    }, o1, e1);
    check(rc1 == 0 && fs::is_regular_file(safeOut1), "F03 Step 1: cold run succeeds and creates static cache");

    // Verify real FPGACACHE6 entry exists on disk and holds defs.vh in its dependency manifest
    analysis::AnalysisOptions opt;
    opt.standardId = "GJB10157-2021";
    const auto fpOpt = analysis::computeProjectDiskFingerprint(
        {fs::path("top.v")}, opt, "json", "none", false, std::nullopt, std::nullopt, false);
    check(fpOpt.has_value(), "F03 Step 1: computed deterministic FPGACACHE6 fingerprint");
    const auto loaded = fpOpt ? analysis::tryLoadDiskReportCache(cacheDir, *fpOpt, "json") : std::nullopt;
    check(loaded.has_value() && !loaded->cacheFilePath.empty() && loaded->dependencies.size() >= 1,
          "F03 Step 1: real FPGACACHE6 lookup=hit with verified entry path and persisted dependencies (deps=" +
              std::to_string(loaded ? loaded->dependencies.size() : 0) + ")");

    // Verify disk file starts with FPGACACHE6
    if (loaded) {
        const std::string rawCache = readTextFile(core::pathFromUtf8(loaded->cacheFilePath));
        check(rawCache.starts_with("FPGACACHE6\n"), "F03 Step 1: persisted cache entry uses FPGACACHE6 magic");
    }

    // 2. Prove cache-hit secondary dependency merge catches collision even when pre-discovery is empty!
    if (loaded) {
        const std::vector<fs::path> emptyPreCheck; // controlled empty pre-discovery -> precheck passes!
        const bool precheckPassed = !core::findProtectedPathCollision(proj / "defs.vh", emptyPreCheck).has_value();

        // Merge real cached dependencies loaded from FPGACACHE6
        std::vector<fs::path> mergedAfterHit = emptyPreCheck;
        for (const auto& dep : loaded->dependencies) {
            if (!dep.normalizedPath.empty()) {
                mergedAfterHit.push_back(core::pathFromUtf8(dep.normalizedPath));
            }
        }
        const auto secondaryHit = core::findProtectedPathCollision(proj / "defs.vh", mergedAfterHit);
        int writesPerformed = 0;
        if (!secondaryHit) {
            std::string we;
            if (core::atomicWriteFile(proj / "defs.vh", loaded->payload, we)) ++writesPerformed;
        }
        check(precheckPassed && secondaryHit.has_value() && writesPerformed == 0 &&
                  readTextFile(proj / "defs.vh") == defsOrig,
              "F03 Step 2: cache-hit merged-dependency secondary check rejects defs.vh (writes=0, orig intact)");

        // Safe target after cache hit succeeds and writes exact cached payload
        const fs::path safeOut2 = base / "safe2_from_cache.json";
        const auto safeCheck = core::findProtectedPathCollision(safeOut2, mergedAfterHit);
        std::string we2;
        const bool wroteSafe = !safeCheck.has_value() && core::atomicWriteFile(safeOut2, loaded->payload, we2);
        check(wroteSafe && readTextFile(safeOut2) == readTextFile(safeOut1) &&
                  readTextFile(proj / "defs.vh") == defsOrig,
              "F03 Step 2: safe output target succeeds after cache hit and matches cold payload byte-for-byte");
    }

    // 3. Production CLI hot hit with safe target + pre-check rejection on defs.vh
    const fs::path safeOut3 = base / "safe3_cli_hit.json";
    std::string o3, e3, oc, ec;
    const int rc3 = runCli({
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", core::pathToUtf8(cacheDir),
        "-o", core::pathToUtf8(safeOut3), "top.v"
    }, o3, e3);
    const int rcCol = runCli({
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", core::pathToUtf8(cacheDir),
        "-o", "defs.vh", "top.v"
    }, oc, ec);
    check(rc3 == 0 && readTextFile(safeOut3) == readTextFile(safeOut1) &&
              rcCol == 2 && readTextFile(proj / "defs.vh") == defsOrig,
          "F03 Step 3: production CLI hits cache for safe output and rejects defs.vh with exit 2");

    // 4. Rust ON real Yosys L2 cacheable hot hit + protection
#if defined(FPGA_HAS_RUST_KERNEL)
    if (yosysBin) {
        const fs::path l2Dir = base / "yosys_l2";
        const fs::path yOut1 = base / "y1.json";
        const fs::path yOut2 = base / "y2.json";
        std::string oy1, ey1, oy2, ey2, oyc, eyc;
        const int ryc1 = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--yosys-cache-dir", core::pathToUtf8(l2Dir),
            "-o", core::pathToUtf8(yOut1), "top.v"
        }, oy1, ey1);
        const int ryc2 = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--yosys-cache-dir", core::pathToUtf8(l2Dir),
            "-o", core::pathToUtf8(yOut2), "top.v"
        }, oy2, ey2);
        const int rycol = runCli({
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", core::pathToUtf8(*yosysBin),
            "--yosys-cache-dir", core::pathToUtf8(l2Dir),
            "-o", "defs.vh", "top.v"
        }, oyc, eyc);
        const std::string y2Text = readTextFile(yOut2);
        check(ryc1 == 0 && ryc2 == 0 &&
                  y2Text.find("\"outcome\":\"hit\"") != std::string::npos &&
                  y2Text.find("\"processSpawned\":false") != std::string::npos &&
                  rycol == 2 && readTextFile(proj / "defs.vh") == defsOrig,
              "F03 Step 4: Rust ON real Yosys L2 hot hit confirmed (outcome=hit, processSpawned=false) & defs.vh protected");
    }
#else
    (void)yosysBin;
#endif
}

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("fpga_m3_b_r_final_tests_" + getPidTag());
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    const auto yosysBin = findRealYosys();
    testF01ParameterizedAndDynamicRom(root, yosysBin);
    testF02StrictComparisonEvidenceContract(root, yosysBin);
    testF03CacheHitSecondaryProtectionBranch(root, yosysBin);

    fs::remove_all(root, ec);
    if (g_failures > 0) {
        std::cerr << "M3-B-R-Final tests FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "ALL M3-B-R-FINAL TESTS PASSED!\n";
    return 0;
}
