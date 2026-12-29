#include "analysis/analyzer.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

fpga::analysis::AnalysisResult analyzeVhdl(const std::string& code,
                                           const std::string& path = "b5_p1_case.vhd") {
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

} // namespace

int main() {
    // 1. Nonlinear 2**i barrel-shifter shape (F0750 equivalence & flips)
    expectR67("f0750_shifter_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh1 is\n"
        "  port(din : in std_ulogic_vector(31 downto 0); sh : in std_ulogic_vector(4 downto 0); dout : out std_ulogic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh1 is\n"
        "  type lvl_t is array (0 to 5) of std_ulogic_vector(31 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  lvl(0) <= din;\n"
        "  g: for i in 0 to 4 generate\n"
        "    lvl(i+1)(31 downto 32-2**i) <= (others => '0') when sh(i) = '1' else lvl(i)(31 downto 32-2**i);\n"
        "    lvl(i+1)(31-2**i downto 0)  <= lvl(i)(31 downto 2**i) when sh(i) = '1' else lvl(i)(31-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(5);\n"
        "end architecture;\n", 0);

    expectR67("f0750_shifter_1bit_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh2 is\n"
        "  port(din : in std_ulogic_vector(31 downto 0); sh : in std_ulogic_vector(4 downto 0); dout : out std_ulogic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh2 is\n"
        "  type lvl_t is array (0 to 5) of std_ulogic_vector(31 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  lvl(0) <= din;\n"
        "  g: for i in 0 to 4 generate\n"
        "    lvl(i+1)(31 downto 31-2**i) <= (others => '0');\n"
        "    lvl(i+1)(31-2**i downto 0)  <= lvl(i)(31-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(5);\n"
        "end architecture;\n", 1, 13);

    expectR67("shifter_unbounded_symbolic_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh3 is\n"
        "  generic(W : positive := 64; N : positive := 6);\n"
        "  port(din : in std_ulogic_vector(W-1 downto 0); dout : out std_ulogic_vector(W-1 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh3 is\n"
        "  type lvl_t is array (0 to N) of std_ulogic_vector(W-1 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  lvl(0) <= din;\n"
        "  g: for i in 0 to N-1 generate\n"
        "    lvl(i+1)(W-1 downto W-2**i) <= (others => '0');\n"
        "    lvl(i+1)(W-1-2**i downto 0) <= lvl(i)(W-1-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(N);\n"
        "end architecture;\n", 0);

    expectR67("shifter_unbounded_symbolic_1bit_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh4 is\n"
        "  generic(W : positive := 64; N : positive := 6);\n"
        "  port(din : in std_ulogic_vector(W-1 downto 0); dout : out std_ulogic_vector(W-1 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh4 is\n"
        "  type lvl_t is array (0 to N) of std_ulogic_vector(W-1 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  lvl(0) <= din;\n"
        "  g: for i in 0 to N-1 generate\n"
        "    lvl(i+1)(W-1 downto W-1-2**i) <= (others => '0');\n"
        "    lvl(i+1)(W-1-2**i downto 0)   <= lvl(i)(W-1-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(N);\n"
        "end architecture;\n", 1, 14);

    // Bounded cross-iteration nonlinear exact evaluation (Layer B)
    expectR67("cross_iter_nonlinear_bounded_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh5 is\n"
        "  port(din : in std_ulogic_vector(31 downto 0); dout : out std_ulogic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh5 is\n"
        "  type lvl_t is array (0 to 5) of std_ulogic_vector(31 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    lvl(i+1)(31 downto 32-2**i) <= (others => '0');\n"
        "    lvl(i)(31-2**i downto 0)    <= din(31-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(5);\n"
        "end architecture;\n", 0);

    expectR67("cross_iter_nonlinear_bounded_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh6 is\n"
        "  port(din : in std_ulogic_vector(31 downto 0); dout : out std_ulogic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh6 is\n"
        "  type lvl_t is array (0 to 5) of std_ulogic_vector(31 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    lvl(i+1)(31 downto 32-2**i) <= (others => '0');\n"
        "    lvl(i)(31 downto 28)        <= din(31 downto 28);\n"
        "  end generate;\n"
        "  dout <= lvl(5);\n"
        "end architecture;\n", 1, 12);

    // Unbounded cross-iteration nonlinear cannot be proven disjoint => must report!
    expectR67("cross_iter_nonlinear_unbounded_conservative_report",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity sh7 is\n"
        "  generic(N : positive := 5);\n"
        "  port(din : in std_ulogic_vector(31 downto 0); dout : out std_ulogic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of sh7 is\n"
        "  type lvl_t is array (0 to N) of std_ulogic_vector(31 downto 0);\n"
        "  signal lvl : lvl_t;\n"
        "begin\n"
        "  g: for i in 0 to N-1 generate\n"
        "    lvl(i+1)(31 downto 32-2**i) <= (others => '0');\n"
        "    lvl(i)(31-2**i downto 0)    <= din(31-2**i downto 0);\n"
        "  end generate;\n"
        "  dout <= lvl(N);\n"
        "end architecture;\n", 1, 13);

    // 1D power-of-2 slices: disjoint vs cross-iteration overlap at bit 1
    expectR67("pow2_1d_slices_disjoint_with_bit0",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity p2_1 is\n"
        "  port(a : in std_logic_vector(15 downto 0); q : out std_logic_vector(15 downto 0));\n"
        "end entity;\n"
        "architecture rtl of p2_1 is begin\n"
        "  q(0) <= a(0);\n"
        "  g: for i in 0 to 3 generate\n"
        "    q(2**(i+1)-1 downto 2**i) <= a(2**(i+1)-1 downto 2**i);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("pow2_1d_cross_iter_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity p2_2 is\n"
        "  port(a : in std_logic_vector(15 downto 0); q : out std_logic_vector(15 downto 0));\n"
        "end entity;\n"
        "architecture rtl of p2_2 is begin\n"
        "  g: for i in 0 to 3 generate\n"
        "    q(2**(i+1)-1 downto 2**i) <= a(2**(i+1)-1 downto 2**i);\n"
        "    q(2**i-1 downto 0)        <= a(2**i-1 downto 0);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 9);

    // 2. Cross-iteration overlap soundness inside same for-generate (#A vs #B)
    expectR67("same_for_gen_cross_iter_adjacent_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci1 is\n"
        "  port(a, b : in std_logic_vector(7 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of ci1 is begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    q(i)   <= a(i);\n"
        "    q(i+1) <= b(i);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 9);

    expectR67("same_for_gen_stride2_even_odd_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci2 is\n"
        "  port(a, b : in std_logic_vector(3 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of ci2 is begin\n"
        "  g: for i in 0 to 3 generate\n"
        "    q(2*i)   <= a(i);\n"
        "    q(2*i+1) <= b(i);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("for_gen_inner_if_else_outer_scalar_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci3 is\n"
        "  port(a, b : in std_logic; valid : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of ci3 is begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    b0: if i = 0 generate\n"
        "      valid <= a;\n"
        "    else generate\n"
        "      valid <= b;\n"
        "    end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 11);

    expectR67("for_gen_inner_if_else_indexed_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci4 is\n"
        "  port(a, b : in std_logic; q : out std_logic_vector(4 downto 0));\n"
        "end entity;\n"
        "architecture rtl of ci4 is begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    b0: if i = 0 generate\n"
        "      q(i) <= a;\n"
        "    else generate\n"
        "      q(i) <= b;\n"
        "    end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("for_gen_local_scalar_if_else_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci5 is\n"
        "  port(a, b : in std_logic; q : out std_logic_vector(4 downto 0));\n"
        "end entity;\n"
        "architecture rtl of ci5 is begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    signal s : std_logic;\n"
        "  begin\n"
        "    b0: if i = 0 generate\n"
        "      s <= a;\n"
        "    else generate\n"
        "      s <= b;\n"
        "    end generate;\n"
        "    q(i) <= s;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("for_gen_local_scalar_two_drivers_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity ci6 is\n"
        "  port(a, b : in std_logic; q : out std_logic_vector(4 downto 0));\n"
        "end entity;\n"
        "architecture rtl of ci6 is begin\n"
        "  g: for i in 0 to 4 generate\n"
        "    signal s : std_logic;\n"
        "  begin\n"
        "    s <= a;\n"
        "    s <= b;\n"
        "    q(i) <= s;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 11);

    // 3. Declared signal/port/subtype/array dims & IEEE 1076 attributes (F0101 & flips)
    expectR67("f0101_fifo_stage_high_attr_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fs1 is\n"
        "  generic(STAGES : natural := 4);\n"
        "  port(Got : in std_logic; Full_v : in std_logic_vector(0 to STAGES-1); q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of fs1 is\n"
        "begin\n"
        "  pg: if STAGES > 0 generate\n"
        "    signal got_v : std_logic_vector(0 to STAGES - 1);\n"
        "  begin\n"
        "    got_v(got_v'high) <= Got;\n"
        "    cg: for i in 1 to STAGES - 1 generate\n"
        "      got_v(i - 1) <= not Full_v(i);\n"
        "    end generate;\n"
        "    q <= got_v(0);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("f0101_fifo_stage_1bit_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fs2 is\n"
        "  generic(STAGES : natural := 4);\n"
        "  port(Got : in std_logic; Full_v : in std_logic_vector(0 to STAGES-1); q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of fs2 is\n"
        "begin\n"
        "  pg: if STAGES > 0 generate\n"
        "    signal got_v : std_logic_vector(0 to STAGES - 1);\n"
        "  begin\n"
        "    got_v(got_v'high) <= Got;\n"
        "    cg: for i in 1 to STAGES generate\n"
        "      got_v(i - 1) <= not Full_v(0);\n"
        "    end generate;\n"
        "    q <= got_v(0);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 14);

    expectR67("f0101_fifo_stage_low_attr_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fs3 is\n"
        "  generic(STAGES : natural := 4);\n"
        "  port(Got : in std_logic; Full_v : in std_logic_vector(0 to STAGES-1); q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of fs3 is\n"
        "begin\n"
        "  pg: if STAGES > 0 generate\n"
        "    signal got_v : std_logic_vector(0 to STAGES - 1);\n"
        "  begin\n"
        "    got_v(got_v'low) <= Got;\n"
        "    cg: for i in 1 to STAGES - 1 generate\n"
        "      got_v(i - 1) <= not Full_v(i);\n"
        "    end generate;\n"
        "    q <= got_v(0);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 14);

    expectR67("downto_low_attr_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity da1 is\n"
        "  generic(N : positive := 8);\n"
        "  port(a : in std_logic; b : in std_logic_vector(N-1 downto 0); s : out std_logic_vector(N-1 downto 0));\n"
        "end entity;\n"
        "architecture rtl of da1 is begin\n"
        "  s(s'low) <= a;\n"
        "  g: for i in 1 to N - 1 generate\n"
        "    s(i) <= b(i);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("downto_low_attr_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity da2 is\n"
        "  generic(N : positive := 8);\n"
        "  port(a : in std_logic; b : in std_logic_vector(N-1 downto 0); s : out std_logic_vector(N-1 downto 0));\n"
        "end entity;\n"
        "architecture rtl of da2 is begin\n"
        "  s(s'low) <= a;\n"
        "  g: for i in 0 to N - 1 generate\n"
        "    s(i) <= b(i);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 10);

    expectR67("port_range_vs_subtype_high_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity pr1 is\n"
        "  generic(W : positive := 8);\n"
        "  port(write_data : in std_logic_vector(W-1 downto 0); write_last : in std_logic; q : out std_logic_vector(W downto 0));\n"
        "end entity;\n"
        "architecture rtl of pr1 is\n"
        "  subtype word_t is std_logic_vector(W downto 0);\n"
        "  signal mem_w : word_t;\n"
        "begin\n"
        "  mem_w(write_data'range) <= write_data;\n"
        "  mem_w(mem_w'high) <= write_last;\n"
        "  q <= mem_w;\n"
        "end architecture;\n", 0);

    expectR67("port_range_vs_subtype_high_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity pr2 is\n"
        "  generic(W : positive := 8);\n"
        "  port(write_data : in std_logic_vector(W-1 downto 0); write_last : in std_logic; q : out std_logic_vector(W-1 downto 0));\n"
        "end entity;\n"
        "architecture rtl of pr2 is\n"
        "  subtype word_t is std_logic_vector(W-1 downto 0);\n"
        "  signal mem_w : word_t;\n"
        "begin\n"
        "  mem_w(write_data'range) <= write_data;\n"
        "  mem_w(mem_w'high) <= write_last;\n"
        "  q <= mem_w;\n"
        "end architecture;\n", 1, 12);

    expectR67("for_in_range_attr_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fr1 is\n"
        "  generic(N : positive := 4);\n"
        "  port(a : in std_logic; tail : in std_logic_vector(1 to N); q : out std_logic_vector(0 to N));\n"
        "end entity;\n"
        "architecture rtl of fr1 is begin\n"
        "  q(0) <= a;\n"
        "  g: for i in tail'range generate\n"
        "    q(i) <= tail(i);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("for_in_range_attr_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity fr2 is\n"
        "  generic(N : positive := 4);\n"
        "  port(a : in std_logic; tail : in std_logic_vector(0 to N); q : out std_logic_vector(0 to N));\n"
        "end entity;\n"
        "architecture rtl of fr2 is begin\n"
        "  q(0) <= a;\n"
        "  g: for i in tail'range generate\n"
        "    q(i) <= tail(i);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 10);

    // 4. One-sided bounds, opaque-RHS typed integer constants, & mod congruence
    expectR67("one_sided_for_bound_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity os1 is\n"
        "  generic(N : positive := 8);\n"
        "  port(a : in std_logic; q : out std_logic_vector(0 to 15));\n"
        "end entity;\n"
        "architecture rtl of os1 is begin\n"
        "  q(0) <= a;\n"
        "  g: for i in 1 to ext_levels(N) generate\n"
        "    q(i) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("one_sided_for_bound_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity os2 is\n"
        "  generic(N : positive := 8);\n"
        "  port(a : in std_logic; q : out std_logic_vector(0 to 15));\n"
        "end entity;\n"
        "architecture rtl of os2 is begin\n"
        "  q(0) <= a;\n"
        "  g: for i in 0 to ext_levels(N) generate\n"
        "    q(i) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 10);

    expectR67("one_sided_slice_bound_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity os3 is\n"
        "  generic(M : positive := 4; N : positive := 8);\n"
        "  port(a : in std_logic; q : out std_logic_vector(ext_hi(N) downto 0));\n"
        "end entity;\n"
        "architecture rtl of os3 is begin\n"
        "  q(q'left downto M + 1) <= (others => a);\n"
        "  g: for i in 0 to M - 1 generate\n"
        "    q(i + 1) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("one_sided_slice_bound_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity os4 is\n"
        "  generic(M : positive := 4; N : positive := 8);\n"
        "  port(a : in std_logic; q : out std_logic_vector(ext_hi(N) downto 0));\n"
        "end entity;\n"
        "architecture rtl of os4 is begin\n"
        "  q(q'left downto M) <= (others => a);\n"
        "  g: for i in 0 to M - 1 generate\n"
        "    q(i + 1) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 10);

    expectR67("opaque_typed_int_const_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity oc1 is\n"
        "  generic(G : positive := 8);\n"
        "  port(a : in std_logic; mask : out std_logic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of oc1 is\n"
        "  constant lsb_c : natural := index_size_f(G);\n"
        "begin\n"
        "  mask(lsb_c) <= '0';\n"
        "  g: for i in lsb_c + 1 to 31 generate\n"
        "    mask(i) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("opaque_typed_int_const_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity oc2 is\n"
        "  generic(G : positive := 8);\n"
        "  port(a : in std_logic; mask : out std_logic_vector(31 downto 0));\n"
        "end entity;\n"
        "architecture rtl of oc2 is\n"
        "  constant lsb_c : natural := index_size_f(G);\n"
        "begin\n"
        "  mask(lsb_c) <= '0';\n"
        "  g: for i in lsb_c to 31 generate\n"
        "    mask(i) <= a;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 12);

    expectR67("local_opaque_const_and_mod_congruence_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity bk1 is\n"
        "  generic(BLOCKS : positive := 8);\n"
        "  port(a : in std_logic; y : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of bk1 is begin\n"
        "  g_bk: if BLOCKS > 1 generate\n"
        "    subtype tLevel is std_logic_vector(BLOCKS-1 downto 0);\n"
        "    type tLevels is array(natural range <>) of tLevel;\n"
        "    constant LEVELS : positive := log2ceil(BLOCKS);\n"
        "    signal gg : tLevels(0 to 2*LEVELS-1);\n"
        "  begin\n"
        "    gg(0) <= (others => a);\n"
        "    g_m: for i in 1 to LEVELS generate\n"
        "      constant D : positive := 2**(i-1);\n"
        "    begin\n"
        "      g_b: for j in 0 to BLOCKS-1 generate\n"
        "        g_op: if j mod (2*D) = 2*D-1 generate\n"
        "          gg(i)(j) <= a;\n"
        "        end generate;\n"
        "        g_cp: if j mod (2*D) /= 2*D-1 generate\n"
        "          gg(i)(j) <= not a;\n"
        "        end generate;\n"
        "      end generate;\n"
        "    end generate;\n"
        "    g_s: for i in LEVELS+1 to 2*LEVELS-1 generate\n"
        "      gg(i) <= (others => a);\n"
        "    end generate;\n"
        "    y <= gg(0)(0);\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("local_opaque_const_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity bk2 is\n"
        "  generic(BLOCKS : positive := 8);\n"
        "  port(a : in std_logic; y : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of bk2 is begin\n"
        "  g_bk: if BLOCKS > 1 generate\n"
        "    subtype tLevel is std_logic_vector(BLOCKS-1 downto 0);\n"
        "    type tLevels is array(natural range <>) of tLevel;\n"
        "    constant LEVELS : positive := log2ceil(BLOCKS);\n"
        "    signal gg : tLevels(0 to 2*LEVELS-1);\n"
        "  begin\n"
        "    g_m: for i in 1 to LEVELS generate\n"
        "      gg(i) <= (others => a);\n"
        "    end generate;\n"
        "    g_s: for i in LEVELS to 2*LEVELS-1 generate\n"
        "      gg(i) <= (others => not a);\n"
        "    end generate;\n"
        "    y <= gg(0)(0);\n"
        "  end generate;\n"
        "end architecture;\n", 1, 18);

    // 5. VHDL `function ... end <name>;` inside `block` scoping
    expectR67("block_subprog_end_name_scoping_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity bs1 is\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of bs1 is begin\n"
        "  blkA: block\n"
        "    signal state : std_logic;\n"
        "    function helper(x : std_logic) return std_logic is\n"
        "    begin\n"
        "      return x;\n"
        "    end helper;\n"
        "  begin\n"
        "    state <= helper(a);\n"
        "    y <= state;\n"
        "  end block blkA;\n"
        "  blkB: block\n"
        "    signal state : std_logic;\n"
        "  begin\n"
        "    state <= b;\n"
        "    z <= state;\n"
        "  end block blkB;\n"
        "end architecture;\n", 0);

    expectR67("block_subprog_end_name_same_block_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity bs2 is\n"
        "  port(a, b : in std_logic; y, z : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of bs2 is begin\n"
        "  blkA: block\n"
        "    signal state : std_logic;\n"
        "    function helper(x : std_logic) return std_logic is\n"
        "    begin\n"
        "      return x;\n"
        "    end helper;\n"
        "  begin\n"
        "    state <= helper(a);\n"
        "    y <= state;\n"
        "  end block blkA;\n"
        "  blkB: block\n"
        "    signal state : std_logic;\n"
        "  begin\n"
        "    state <= a;\n"
        "    state <= b;\n"
        "    z <= state;\n"
        "  end block blkB;\n"
        "end architecture;\n", 1, 21);

    // 6. Unknown / unprovable expressions MUST NOT be skipped!
    expectR67("unknown_ext_slice_fns_must_report",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity uk1 is\n"
        "  port(a, b : in std_logic_vector(3 downto 0); q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of uk1 is begin\n"
        "  q(high(VEC, 0) downto low(VEC, 0)) <= a;\n"
        "  q(high(VEC, 1) downto low(VEC, 1)) <= b;\n"
        "end architecture;\n", 1, 8);

    expectR67("unknown_dynamic_index_must_report",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity uk2 is\n"
        "  port(idx_a, idx_b : in integer; a, b : in std_logic; q : out std_logic_vector(7 downto 0));\n"
        "end entity;\n"
        "architecture rtl of uk2 is begin\n"
        "  q(idx_a) <= a;\n"
        "  q(idx_b) <= b;\n"
        "end architecture;\n", 1, 8);

    expectR67("unknown_opaque_loop_cond_outer_scalar_must_report",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity uk3 is\n"
        "  port(a, b : in std_logic; valid : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of uk3 is begin\n"
        "  g: for i in 0 to 3 generate\n"
        "    g1: if ext_pred(i) generate valid <= a; end generate;\n"
        "    g2: if not ext_pred(i) generate valid <= b; end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 9);

    // 7. Division non-negativity axiom & discrete-equality symbolic congruence
    expectR67("div_range_axiom_disjoint_slices",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity dv1 is\n"
        "  generic(M : positive := 7);\n"
        "  port(a : in std_logic; q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of dv1 is\n"
        "  constant D : positive := M / 2;\n"
        "  signal pc : std_logic_vector(M - D downto 0);\n"
        "begin\n"
        "  pc(0) <= '0';\n"
        "  g: for j in 0 to D - 1 generate\n"
        "    pc(j + 1) <= a;\n"
        "  end generate;\n"
        "  g_odd: if M - D > D generate\n"
        "    pc(D + 1) <= not a;\n"
        "  end generate;\n"
        "  q <= pc(0);\n"
        "end architecture;\n", 0);

    expectR67("div_range_axiom_overlap_flip",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity dv2 is\n"
        "  generic(M : positive := 7);\n"
        "  port(a : in std_logic; q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of dv2 is\n"
        "  constant D : positive := M / 2;\n"
        "  signal pc : std_logic_vector(M - D downto 0);\n"
        "begin\n"
        "  pc(0) <= '0';\n"
        "  g: for j in 0 to D - 1 generate\n"
        "    pc(j + 1) <= a;\n"
        "  end generate;\n"
        "  g_odd: if M - D > D generate\n"
        "    pc(D) <= not a;\n"
        "  end generate;\n"
        "  q <= pc(0);\n"
        "end architecture;\n", 1, 16);

    expectR67("discrete_eq_sym_congruence_disjoint",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity de1 is\n"
        "  port(a, b : in std_logic; r : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of de1 is\n"
        "  type tKind is (K_A, K_B);\n"
        "begin\n"
        "  g: for i in tKind generate\n"
        "    g0: if COUNTS(i) = 0 generate\n"
        "      ga: if i = K_A generate r <= a; end generate;\n"
        "    end generate;\n"
        "    g1: if COUNTS(i) > 0 generate\n"
        "      gb: if i = K_A generate r <= b; end generate;\n"
        "    end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 0);

    expectR67("discrete_eq_sym_congruence_different_enum_overlap",
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity de2 is\n"
        "  port(a, b : in std_logic; r : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of de2 is\n"
        "  type tKind is (K_A, K_B);\n"
        "begin\n"
        "  g: for i in tKind generate\n"
        "    g0: if COUNTS(i) = 0 generate\n"
        "      ga: if i = K_A generate r <= a; end generate;\n"
        "    end generate;\n"
        "    g1: if COUNTS(i) > 0 generate\n"
        "      gb: if i = K_B generate r <= b; end generate;\n"
        "    end generate;\n"
        "  end generate;\n"
        "end architecture;\n", 1, 14);

    if (gFailures > 0) {
        std::cerr << "rtl_acc_05_b5_p1_slices_tests FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "rtl_acc_05_b5_p1_slices_tests PASSED (all 39 B5-P1 slice/attr/nonlinear/cross-iter checks).\n";
    return 0;
}
