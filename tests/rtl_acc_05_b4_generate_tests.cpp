#include "analysis/analyzer.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

fpga::analysis::AnalysisResult analyzeVhdl(const std::string& code,
                                           const std::string& path = "b4_case.vhd") {
    fpga::analysis::AnalysisOptions options;
    options.standardId = "GJB9765-2020";
    fpga::analysis::Analyzer analyzer(options);
    fpga::core::SourceFile file(std::filesystem::path(path), fpga::core::HdlLanguage::Vhdl, code);
    return analyzer.analyzeSources({file});
}

std::vector<fpga::analysis::Violation> r67Violations(const fpga::analysis::AnalysisResult& res) {
    std::vector<fpga::analysis::Violation> out;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB9765.4.6.f" || v.ruleId == "R-6-7") {
            out.push_back(v);
        }
    }
    return out;
}

void expectR67(const std::string& name, const std::string& code,
               std::size_t expectedCount, std::size_t expectedLine = 0) {
    const auto res = analyzeVhdl(code, name + ".vhd");
    const auto vs = r67Violations(res);
    if (vs.size() != expectedCount) {
        std::cerr << "[FAIL] " << name << ": expected " << expectedCount
                  << " R-6-7 violation(s), got " << vs.size() << "\n";
        for (const auto& v : vs) {
            std::cerr << "       got line=" << v.line << " col=" << v.column
                      << " msg=" << v.message << "\n";
        }
        ++gFailures;
        return;
    }
    if (expectedCount == 1 && expectedLine != 0 && vs.front().line != expectedLine) {
        std::cerr << "[FAIL] " << name << ": expected R-6-7 at line " << expectedLine
                  << ", got line " << vs.front().line << "\n";
        ++gFailures;
    }
}

std::string dialTemplate(const std::string& condA, const std::string& condB,
                         const std::string& genericDecl = "depth : integer range 1 to 15 := 7") {
    return "library ieee;\n"
           "use ieee.std_logic_1164.all;\n"
           "entity dial_test is\n"
           "  generic(" + genericDecl + ");\n"
           "  port(data_a, data_b : in std_logic; valid : out std_logic);\n"
           "end entity;\n"
           "architecture comb of dial_test is\n"
           "begin\n"
           "  bank_a: if " + condA + " generate\n"
           "    valid <= data_a;\n"
           "  end generate;\n"
           "  bank_b: if " + condB + " generate\n"
           "    valid <= data_b;\n"
           "  end generate;\n"
           "end architecture;\n";
}

} // namespace

int main() {
    // 1. Public dial0-dial5 equivalents (strict/non-strict, swapped, exact line 13 on odd)
    expectR67("dial0_equiv_le_gt", dialTemplate("depth <= 7", "depth > 7"), 0);
    expectR67("dial1_equiv_le_ge", dialTemplate("depth <= 7", "depth >= 7"), 1, 13);
    expectR67("dial2_equiv_eq_swapped_ne", dialTemplate("depth = 7", "7 /= depth"), 0);
    expectR67("dial3_equiv_eq_swapped_eq", dialTemplate("depth = 7", "7 = depth"), 1, 13);
    expectR67("dial4_equiv_lt8_gt7", dialTemplate("depth < 8", "depth > 7"), 0);
    expectR67("dial5_equiv_lt8_gt6", dialTemplate("depth < 8", "depth > 6"), 1, 13);

    // 2. Operand swaps & linear arithmetic shifts
    expectR67("swap_gt_lt_disjoint", dialTemplate("8 > depth", "7 < depth"), 0);
    expectR67("swap_gt_lt_overlap", dialTemplate("8 > depth", "6 < depth"), 1, 13);
    expectR67("swap_ge_lt_disjoint", dialTemplate("7 >= depth", "7 < depth"), 0);
    expectR67("swap_ge_le_overlap", dialTemplate("7 >= depth", "7 <= depth"), 1, 13);
    expectR67("arith_shift_disjoint", dialTemplate("depth + 1 <= 8", "depth > 7"), 0);
    expectR67("arith_shift_overlap", dialTemplate("depth + 1 <= 8", "depth >= 7"), 1, 13);
    expectR67("arith_scale_disjoint", dialTemplate("2 * depth <= 15", "2 * depth > 15"), 0);
    expectR67("arith_scale_overlap", dialTemplate("2 * depth <= 15", "2 * depth >= 14"), 1, 13);

    // Multi-generic linear & difference constraints
    expectR67("multi_gen_lt_ge_disjoint",
              dialTemplate("a < b", "a >= b", "a : integer := 4; b : integer := 8"), 0);
    expectR67("multi_gen_le_ge_overlap",
              dialTemplate("a <= b", "a >= b", "a : integer := 4; b : integer := 8"), 1, 13);
    expectR67("multi_gen_trans_disjoint",
              dialTemplate("a < b and b < c", "c <= a",
                           "a : integer := 1; b : integer := 2; c : integer := 3"), 0);
    expectR67("multi_gen_trans_overlap",
              dialTemplate("a <= b and b <= c", "c <= a",
                           "a : integer := 1; b : integer := 2; c : integer := 3"), 1, 13);

    // 3. Negation, De Morgan, double negation, boolean & discrete generics
    expectR67("neg_gt_disjoint", dialTemplate("not (depth > 7)", "depth > 7"), 0);
    expectR67("neg_gt_overlap", dialTemplate("not (depth > 7)", "depth >= 7"), 1, 13);
    expectR67("double_neg_disjoint", dialTemplate("not (not (depth < 8))", "depth >= 8"), 0);
    expectR67("double_neg_overlap", dialTemplate("not (not (depth <= 8))", "depth >= 8"), 1, 13);
    expectR67("demorgan_or_disjoint",
              dialTemplate("not (a = 1 or b = 1)", "a = 1",
                           "a : integer := 1; b : integer := 2"), 0);
    expectR67("demorgan_and_overlap",
              dialTemplate("not (a = 1 and b = 1)", "a = 1",
                           "a : integer := 1; b : integer := 2"), 1, 13);
    expectR67("bool_generic_disjoint",
              dialTemplate("en = true", "not en", "en : boolean := true"), 0);
    expectR67("bool_generic_false_disjoint",
              dialTemplate("en", "false = en", "en : boolean := true"), 0);
    expectR67("bool_xor_eq_disjoint",
              dialTemplate("en xor mode", "en = mode",
                           "en : boolean := true; mode : boolean := false"), 0);
    expectR67("bool_xor_overlap",
              dialTemplate("en xor mode", "en",
                           "en : boolean := true; mode : boolean := false"), 1, 13);
    expectR67("std_logic_generic_disjoint",
              dialTemplate("pol = '1'", "'1' /= pol", "pol : std_logic := '1'"), 0);
    expectR67("std_logic_generic_01_disjoint",
              dialTemplate("pol = '1'", "pol = '0'", "pol : std_logic := '1'"), 0);
    expectR67("bit_exhaustion_disjoint",
              dialTemplate("pol /= '0'", "pol /= '1'", "pol : bit := '0'"), 0);
    expectR67("two_generics_can_be_equal_overlap",
              dialTemplate("x = g1", "x = g2",
                           "x : integer := 1; g1 : integer := 1; g2 : integer := 2"), 1, 13);

    // Generic-derived boolean/integer architecture constants
    expectR67("derived_const_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity derived_c is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of derived_c is\n"
        "  constant THRESH : integer := 7;\n"
        "  constant IS_LOW : boolean := (depth <= THRESH);\n"
        "begin\n"
        "  g1: if IS_LOW generate z <= a; end generate;\n"
        "  g2: if depth > THRESH generate z <= b; end generate;\n"
        "end architecture;\n", 0);
    expectR67("derived_const_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity derived_c2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of derived_c2 is\n"
        "  constant THRESH : integer := 7;\n"
        "  constant IS_LOW : boolean := (depth <= THRESH);\n"
        "begin\n"
        "  g1: if IS_LOW generate z <= a; end generate;\n"
        "  g2: if depth >= THRESH generate z <= b; end generate;\n"
        "end architecture;\n", 1, 12);

    // 4. Different integer bounds, negative ranges, off-default witness, subtype clipping
    expectR67("neg_range_disjoint",
              dialTemplate("ofs < -4", "ofs >= -4", "ofs : integer range -10 to -1 := -5"), 0);
    expectR67("neg_range_overlap",
              dialTemplate("ofs <= -4", "ofs >= -4", "ofs : integer range -10 to -1 := -5"), 1, 13);
    // Witness at depth=3 is within [1, 15] even though default is 7! Must NOT suppress!
    expectR67("off_default_witness_overlap",
              dialTemplate("depth <= 3", "depth >= 3", "depth : integer range 1 to 15 := 7"), 1, 13);
    // Subtype clipping: depth < 1 is unsatisfiable over integer range 1 to 15
    expectR67("subtype_clip_dead_branch",
              dialTemplate("depth < 1", "depth >= 1", "depth : integer range 1 to 15 := 7"), 0);
    expectR67("natural_bound_disjoint",
              dialTemplate("cnt = 0", "cnt > 0", "cnt : natural := 0"), 0);
    expectR67("natural_bound_overlap",
              dialTemplate("cnt <= 0", "cnt >= 0", "cnt : natural := 0"), 1, 13);

    // 5. Nested generates, VHDL-2008 elsif/else, case generate, processes in generate
    expectR67("nested_gen_inner_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity nest1 is\n"
        "  generic(mode : integer := 0; depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of nest1 is\n"
        "begin\n"
        "  o1: if mode = 0 generate\n"
        "    i1: if depth <= 7 generate z <= a; end generate;\n"
        "  end generate;\n"
        "  o2: if mode = 0 generate\n"
        "    i2: if depth > 7 generate z <= b; end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("nested_gen_both_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity nest2 is\n"
        "  generic(mode : integer := 0; depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of nest2 is\n"
        "begin\n"
        "  o1: if mode = 0 generate\n"
        "    i1: if depth <= 7 generate z <= a; end generate;\n"
        "  end generate;\n"
        "  o2: if mode = 0 generate\n"
        "    i2: if depth >= 7 generate z <= b; end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 13);
    expectR67("nested_gen_outer_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity nest3 is\n"
        "  generic(mode : integer := 0; depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of nest3 is\n"
        "begin\n"
        "  o1: if mode = 0 generate\n"
        "    i1: if depth <= 7 generate z <= a; end generate;\n"
        "  end generate;\n"
        "  o2: if mode = 1 generate\n"
        "    i2: if depth <= 7 generate z <= b; end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("elsif_else_cross_frame_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ee1 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b, c : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ee1 is\n"
        "begin\n"
        "  g1: if alt_a : depth <= 7 generate\n"
        "    z <= a;\n"
        "  else alt_b : generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "  g2: if depth <= 7 generate\n"
        "    -- wait: this overlaps with alt_a; test disjointness against alt_b only below\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("else_branch_vs_separate_if_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ee2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z, y : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ee2 is\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    y <= a;\n"
        "  else generate\n"
        "    z <= a;\n"
        "  end generate;\n"
        "  g2: if depth <= 7 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("else_branch_vs_separate_if_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ee3 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z, y : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ee3 is\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    y <= a;\n"
        "  else generate\n"
        "    z <= a;\n"
        "  end generate;\n"
        "  g2: if depth >= 8 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 15);
    expectR67("case_generate_cross_frame_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity cg1 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of cg1 is\n"
        "begin\n"
        "  c1: case depth generate\n"
        "    when 1 to 7 => y <= a;\n"
        "    when 8 | 9 => y <= b;\n"
        "    when others => z <= a;\n"
        "  end generate;\n"
        "  g2: if depth <= 9 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("case_generate_cross_frame_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity cg2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of cg2 is\n"
        "begin\n"
        "  c1: case depth generate\n"
        "    when 1 to 7 => y <= a;\n"
        "    when 8 | 9 => y <= b;\n"
        "    when others => z <= a;\n"
        "  end generate;\n"
        "  g2: if depth >= 10 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 15);
    expectR67("process_in_gen_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity pg1 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of pg1 is\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    p1: process(a) begin z <= a; end process;\n"
        "  end generate;\n"
        "  g2: if depth > 7 generate\n"
        "    p2: process(b) begin z <= b; end process;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("process_in_gen_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity pg2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of pg2 is\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    p1: process(a) begin z <= a; end process;\n"
        "  end generate;\n"
        "  g2: if depth >= 7 generate\n"
        "    p2: process(b) begin z <= b; end process;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 13);

    // 6. Local same-name signals & scoping
    expectR67("local_shadow_outer_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ls1 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ls1 is\n"
        "  signal tmp : std_logic;\n"
        "begin\n"
        "  tmp <= a;\n"
        "  y <= tmp;\n"
        "  g1: if depth >= 1 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    tmp <= b;\n"
        "    z <= tmp;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("sibling_local_same_name_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ls2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ls2 is\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    tmp <= a;\n"
        "    y <= tmp;\n"
        "  end generate;\n"
        "  g2: if depth >= 7 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    tmp <= b;\n"
        "    z <= tmp;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("local_signal_multi_driver_detected",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ls3 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ls3 is\n"
        "begin\n"
        "  g1: if depth >= 1 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    tmp <= a;\n"
        "    tmp <= b;\n"
        "    z <= tmp;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 13);
    expectR67("nested_inherited_local_signal_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ls4 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ls4 is\n"
        "begin\n"
        "  g_out: if depth >= 1 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    i1: if depth <= 7 generate tmp <= a; end generate;\n"
        "    i2: if depth >= 7 generate tmp <= b; end generate;\n"
        "    z <= tmp;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 13);
    expectR67("nested_inherited_local_signal_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ls5 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ls5 is\n"
        "begin\n"
        "  g_out: if depth >= 1 generate\n"
        "    signal tmp : std_logic;\n"
        "  begin\n"
        "    i1: if depth <= 7 generate tmp <= a; end generate;\n"
        "    i2: if depth > 7 generate tmp <= b; end generate;\n"
        "    z <= tmp;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    // 7. Non-overlapping & overlapping slices, parameterized slices, for-generate, records
    expectR67("slice_downto_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl1 is\n"
        "  port(a, b : in std_logic_vector(3 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sl1 is begin\n"
        "  q(7 downto 4) <= a;\n"
        "  q(3 downto 0) <= b;\n"
        "end architecture;\n", 0);
    expectR67("slice_downto_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl2 is\n"
        "  port(a, b : in std_logic_vector(3 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sl2 is begin\n"
        "  q(5 downto 2) <= a;\n"
        "  q(3 downto 0) <= b;\n"
        "end architecture;\n", 1, 8);
    expectR67("slice_to_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl3 is\n"
        "  port(a, b : in std_logic_vector(0 to 3); q : out std_logic_vector(0 to 7));\n"
        "end entity;\n"
        "architecture rtl of sl3 is begin\n"
        "  q(0 to 3) <= a;\n"
        "  q(4 to 7) <= b;\n"
        "end architecture;\n", 0);
    expectR67("slice_to_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl4 is\n"
        "  port(a, b : in std_logic_vector(0 to 3); q : out std_logic_vector(0 to 7));\n"
        "end entity;\n"
        "architecture rtl of sl4 is begin\n"
        "  q(0 to 4) <= a;\n"
        "  q(4 to 7) <= b;\n"
        "end architecture;\n", 1, 8);
    expectR67("slice_param_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl5 is\n"
        "  generic(mid : integer range 1 to 7 := 4);\n"
        "  port(a, b : in std_logic_vector(7 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sl5 is begin\n"
        "  q(7 downto mid) <= a(7 downto mid);\n"
        "  q(mid - 1 downto 0) <= b(mid - 1 downto 0);\n"
        "end architecture;\n", 0);
    expectR67("slice_param_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sl6 is\n"
        "  generic(mid : integer range 1 to 7 := 4);\n"
        "  port(a, b : in std_logic_vector(7 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sl6 is begin\n"
        "  q(7 downto mid) <= a(7 downto mid);\n"
        "  q(mid downto 0) <= b(mid downto 0);\n"
        "end architecture;\n", 1, 9);
    expectR67("for_gen_disjoint_bits",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fg1 is\n"
        "  port(a, b : in std_logic_vector(7 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of fg1 is begin\n"
        "  g1: for i in 0 to 3 generate q(i) <= a(i); end generate;\n"
        "  g2: for i in 4 to 7 generate q(i) <= b(i); end generate;\n"
        "end architecture;\n", 0);
    expectR67("for_gen_overlap_bits",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fg2 is\n"
        "  port(a, b : in std_logic_vector(7 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of fg2 is begin\n"
        "  g1: for i in 0 to 4 generate q(i) <= a(i); end generate;\n"
        "  g2: for i in 4 to 7 generate q(i) <= b(i); end generate;\n"
        "end architecture;\n", 1, 8);
    expectR67("for_gen_symbolic_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fg3 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic_vector(15 downto 0); q : out std_logic_vector(15 downto 0));\n"
        "end entity;\n"
        "architecture rtl of fg3 is begin\n"
        "  g1: for i in 0 to depth - 1 generate q(i) <= a(i); end generate;\n"
        "  g2: for j in depth to 15 generate q(j) <= b(j); end generate;\n"
        "end architecture;\n", 0);
    expectR67("for_gen_symbolic_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fg4 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic_vector(15 downto 0); q : out std_logic_vector(15 downto 0));\n"
        "end entity;\n"
        "architecture rtl of fg4 is begin\n"
        "  g1: for i in 0 to depth - 1 generate q(i) <= a(i); end generate;\n"
        "  g2: for j in depth - 1 to 15 generate q(j) <= b(j); end generate;\n"
        "end architecture;\n", 1, 9);
    expectR67("opaque_gen_unknown_not_skipped",
        dialTemplate("ext_fn_a(depth)", "ext_fn_b(depth)"), 1, 13);
    expectR67("opaque_gen_negated_disjoint",
        dialTemplate("ext_fn(depth)", "not ext_fn(depth)"), 0);

    // 8. Component output port drivers inside generates
    expectR67("component_in_gen_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity cg_comp1 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of cg_comp1 is\n"
        "  component child is port(p_in : in std_logic; p_out : out std_logic); end component;\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    u0: child port map(p_in => a, p_out => z);\n"
        "  end generate;\n"
        "  g2: if depth > 7 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 0);
    expectR67("component_in_gen_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity cg_comp2 is\n"
        "  generic(depth : integer range 1 to 15 := 7);\n"
        "  port(a, b : in std_logic; z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of cg_comp2 is\n"
        "  component child is port(p_in : in std_logic; p_out : out std_logic); end component;\n"
        "begin\n"
        "  g1: if depth <= 7 generate\n"
        "    u0: child port map(p_in => a, p_out => z);\n"
        "  end generate;\n"
        "  g2: if depth >= 7 generate\n"
        "    z <= b;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 14);

    if (gFailures > 0) {
        std::cerr << "rtl_acc_05_b4_generate_tests FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "rtl_acc_05_b4_generate_tests PASSED (all 46 B4 generate/scope/slice checks).\n";
    return 0;
}
