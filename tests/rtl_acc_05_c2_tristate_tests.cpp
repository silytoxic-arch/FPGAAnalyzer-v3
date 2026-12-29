#include "analysis/analyzer.h"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& label) {
    if (!condition) {
        std::cerr << "FAIL: " << label << "\n";
        ++failures;
    }
}

std::vector<fpga::analysis::Violation> runGjb9765(
    const std::vector<fpga::core::SourceFile>& sources,
    std::optional<std::string> topModule = std::nullopt) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB9765-2020";
    opts.topModule = std::move(topModule);
    fpga::analysis::Analyzer analyzer(opts);
    const auto result = analyzer.analyzeSources(sources);
    std::vector<fpga::analysis::Violation> hits;
    for (const auto& v : result.violations) {
        if (v.ruleId == "GJB9765.4.2.c") hits.push_back(v);
    }
    return hits;
}

fpga::core::SourceFile vhd(const std::string& name, std::string content) {
    return fpga::core::SourceFile(name, fpga::core::HdlLanguage::Vhdl, std::move(content));
}

} // namespace

int main() {
    // 1. Public counterexample: internal std_logic_vector(11 downto 0) aggregate (others => 'Z')
    {
        const auto hits = runGjb9765({vhd("vec_agg.vhd",
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity vec_agg is\n"
            "  port(drive: in std_logic; payload: in std_logic_vector(11 downto 0); obs: out std_logic_vector(11 downto 0));\n"
            "end entity;\n"
            "architecture rtl of vec_agg is\n"
            "  signal lane: std_logic_vector(11 downto 0);\n"
            "begin\n"
            "  lane <= payload when drive='1' else (others => 'Z');\n"
            "  obs <= not lane;\n"
            "end architecture;\n")});
        check(hits.size() == 1 && hits[0].line == 8,
              "C2 internal vector aggregate (others => 'Z') hits R-2-3 at line 8");
    }

    // 2. Various aggregates, vector literals, bit-string literals, slices, and concatenations
    {
        const auto hitsAggs = runGjb9765({vhd("agg_variants.vhd",
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity agg_v is port(en: in std_logic; d: in std_logic_vector(7 downto 0); y: out std_logic_vector(7 downto 0)); end entity;\n"
            "architecture rtl of agg_v is\n"
            "  signal s1, s2, s3, s4, s5, s6, s7: std_logic_vector(7 downto 0);\n"
            "begin\n"
            "  s1 <= (7 downto 0 => 'z') when en='0' else d;\n"
            "  s2 <= (3 => 'Z', others => '0') when en='0' else d;\n"
            "  s3 <= \"1010ZZZZ\" when en='0' else d;\n"
            "  s4 <= x\"FZ\" when en='0' else d;\n"
            "  s5 <= 8b\"0000_ZZZZ\" when en='0' else d;\n"
            "  s6 <= d(7 downto 1) & 'Z';\n"
            "  s7(3 downto 0) <= (others => 'Z');\n"
            "  y <= s1 xor s2 xor s3 xor s4 xor s5 xor s6 xor s7;\n"
            "end architecture;\n")});
        check(hitsAggs.size() == 7,
              "C2 all 7 internal aggregate/literal/bit-string/concat/slice high-Z drives detected");
    }

    // 3. Concurrent with...select & process forms (if/else, case, VHDL-2008 conditional, variable, VHDL-93 generate)
    {
        const auto hitsForms = runGjb9765({vhd("forms.vhd",
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity forms is port(sel: in std_logic; d: in std_logic_vector(3 downto 0); y: out std_logic_vector(3 downto 0)); end entity;\n"
            "architecture rtl of forms is\n"
            "  signal a, b, c, e, f: std_logic_vector(3 downto 0);\n"
            "begin\n"
            "  with sel select a <= d when '1', (others => 'Z') when others;\n"
            "  p1: process(sel, d) variable v: std_logic_vector(3 downto 0); begin\n"
            "    if sel='1' then b <= d; else b <= (others => 'Z'); end if;\n"
            "    case sel is when '1' => c <= d; when others => c <= \"ZZZZ\"; end case;\n"
            "    e <= d when sel='1' else (others => 'Z');\n"
            "    v := (others => 'Z');\n"
            "  end process;\n"
            "  g1: if true generate f <= (others => 'Z'); end generate;\n"
            "  y <= a xor b xor c xor e xor f;\n"
            "end architecture;\n")});
        check(hitsForms.size() == 6,
              "C2 with-select, process if/else, case, VHDL-2008 cond, variable, and VHDL-93 generate all detected");
    }

    // 4. Comparisons vs assignment results & definite values MUST stay silent
    {
        const auto hitsSafe = runGjb9765({vhd("safe_cmp.vhd",
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity safe_cmp is port(s: in std_logic; v: in std_logic_vector(3 downto 0); y: out std_logic; vy: out std_logic_vector(3 downto 0)); end entity;\n"
            "architecture rtl of safe_cmp is\n"
            "  signal lane: std_logic_vector(3 downto 0);\n"
            "  signal flag: std_logic;\n"
            "  signal eq_b: boolean;\n"
            "begin\n"
            "  lane <= v when s = 'Z' else (others => '0');\n"
            "  with s select flag <= '1' when 'Z', '0' when others;\n"
            "  eq_b <= (s = 'Z') or (v = (others => 'Z')) or (v /= \"ZZZZ\");\n"
            "  p: process(s, v) begin\n"
            "    if s = 'Z' or v = (others => 'Z') then y <= '1'; else y <= '0'; end if;\n"
            "    case s is when 'Z' => vy <= x\"F\"; when others => vy <= \"0101\"; end case;\n"
            "  end process;\n"
            "end architecture;\n")});
        check(hitsSafe.empty(),
              "C2 comparisons with Z and definite non-Z assignments produce 0 R-2-3");
    }

    // 5. Top-level out & inout ports: same-file, split-file [ent, arch], split-file [arch, ent]
    {
        const std::string entSrc =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity top_pad is\n"
            "  port(oe, d: in std_logic; v: in std_logic_vector(7 downto 0); pad: out std_logic; vpad: out std_logic_vector(7 downto 0); io: inout std_logic);\n"
            "end entity;\n";
        const std::string archSrc =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "architecture rtl of top_pad is\n"
            "begin\n"
            "  pad  <= d when oe='1' else 'Z';\n"
            "  vpad <= v when oe='1' else (others => 'Z');\n"
            "  io   <= d when oe='1' else 'Z';\n"
            "end architecture;\n";
        check(runGjb9765({vhd("same.vhd", entSrc + archSrc)}, "top_pad").empty(),
              "C2 selected top same-file out/inout scalar & vector Z silent");
        check(runGjb9765({vhd("ent.vhd", entSrc), vhd("arch.vhd", archSrc)}, "top_pad").empty(),
              "C2 selected top split-file [ent, arch] out/inout silent");
        check(runGjb9765({vhd("arch.vhd", archSrc), vhd("ent.vhd", entSrc)}, "top_pad").empty(),
              "C2 selected top split-file [arch, ent] out/inout silent");
        check(runGjb9765({vhd("ent.vhd", entSrc), vhd("arch.vhd", archSrc)}).empty(),
              "C2 inferred top split-file [ent, arch] out/inout silent");
        check(runGjb9765({vhd("arch.vhd", archSrc), vhd("ent.vhd", entSrc)}).empty(),
              "C2 inferred top split-file [arch, ent] out/inout silent");
    }

    // 6. Child entity out/inout ports MUST NOT be exempted (same file, split files, both orders, with & without --top-module)
    {
        const std::string childEnt =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity child_drv is port(oe, d: in std_logic; bus_out: out std_logic; bus_io: inout std_logic_vector(3 downto 0)); end entity;\n";
        const std::string childArch =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "architecture rtl of child_drv is\n"
            "begin\n"
            "  bus_out <= d when oe='1' else 'Z';\n"
            "  bus_io  <= (others => d) when oe='1' else (others => 'Z');\n"
            "end architecture;\n";
        const std::string parentEnt =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity parent_top is port(oe, d: in std_logic; top_out: out std_logic; y: out std_logic); end entity;\n";
        const std::string parentArch =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "architecture rtl of parent_top is\n"
            "  signal mid: std_logic;\n"
            "  signal mid_v: std_logic_vector(3 downto 0);\n"
            "begin\n"
            "  u_c: entity work.child_drv port map(oe => oe, d => d, bus_out => mid, bus_io => mid_v);\n"
            "  top_out <= d when oe='1' else 'Z';\n"
            "  y <= not mid;\n"
            "end architecture;\n";

        check(runGjb9765({vhd("all.vhd", childEnt + childArch + parentEnt + parentArch)}, "parent_top").size() == 2,
              "C2 same-file hierarchy: child out & inout both hit (2), parent top_out exempt");
        check(runGjb9765({vhd("ce.vhd", childEnt), vhd("ca.vhd", childArch), vhd("pe.vhd", parentEnt), vhd("pa.vhd", parentArch)}, "parent_top").size() == 2,
              "C2 split-file hierarchy forward with --top-module: child hits (2), parent top_out exempt");
        check(runGjb9765({vhd("pa.vhd", parentArch), vhd("pe.vhd", parentEnt), vhd("ca.vhd", childArch), vhd("ce.vhd", childEnt)}, "parent_top").size() == 2,
              "C2 split-file hierarchy reverse with --top-module: child hits (2), parent top_out exempt");
        check(runGjb9765({vhd("pa.vhd", parentArch), vhd("pe.vhd", parentEnt), vhd("ca.vhd", childArch), vhd("ce.vhd", childEnt)}).size() == 2,
              "C2 split-file hierarchy reverse WITHOUT --top-module: cross-file parent inst demotes child, child hits (2)");
    }

    // 7. Non-selected sibling root entity with --top-module MUST hit (not globally exempt)
    {
        const auto hitsSib = runGjb9765({vhd("two_roots.vhd",
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity top_a is port(oe, d: in std_logic; qa: out std_logic); end entity;\n"
            "architecture rtl of top_a is begin qa <= d when oe='1' else 'Z'; end architecture;\n"
            "entity top_b is port(oe, d: in std_logic; qb: out std_logic); end entity;\n"
            "architecture rtl of top_b is begin qb <= d when oe='1' else 'Z'; end architecture;\n")}, "top_a");
        check(hitsSib.size() == 1 && hitsSib[0].line == 5,
              "C2 with --top-module top_a: top_a out exempt, sibling top_b out hits at line 5");
    }

    if (failures == 0) {
        std::cout << "ALL C2 GJB9765 R-2-3 TRISTATE TESTS PASSED!\n";
    }
    return failures == 0 ? 0 : 1;
}
