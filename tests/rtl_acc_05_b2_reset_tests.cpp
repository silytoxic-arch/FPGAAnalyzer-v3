#include "analysis/analyzer.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool cond, const std::string& label) {
    ++gChecks;
    if (!cond) {
        ++gFailures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

fpga::analysis::AnalysisResult runSvFiles(
    const std::vector<std::pair<std::string, std::string>>& files) {
    std::vector<fpga::core::SourceFile> sources;
    sources.reserve(files.size());
    for (const auto& [name, content] : files) {
        sources.emplace_back(std::filesystem::path(name),
                             fpga::core::HdlLanguage::SystemVerilog, content);
    }
    fpga::analysis::AnalysisOptions options;
    options.standardId = "GJB10157-2021";
    fpga::analysis::Analyzer analyzer(options);
    return analyzer.analyzeSources(sources);
}

fpga::analysis::AnalysisResult runSv(const std::string& code, const std::string& name = "test.sv") {
    return runSvFiles({{name, code}});
}

std::size_t countRule(const fpga::analysis::AnalysisResult& r, const std::string& ruleId) {
    std::size_t n = 0;
    for (const auto& v : r.violations) {
        if (v.ruleId == ruleId) ++n;
    }
    return n;
}

std::vector<std::tuple<std::string, std::size_t, std::size_t>> locsOf(
    const fpga::analysis::AnalysisResult& r, const std::string& ruleId) {
    std::vector<std::tuple<std::string, std::size_t, std::size_t>> out;
    for (const auto& v : r.violations) {
        if (v.ruleId == ruleId) out.emplace_back(v.file.generic_string(), v.line, v.column);
    }
    return out;
}

} // namespace

int main() {
    // 1. Constant bit-select & part-select on parameters (descending, ascending, non-zero LSB, part-select, literal slice)
    {
        auto rAsc = runSv(
            "module m_asc(input c, a, gate, b, d, output reg ready);\n"
            "  localparam [0:3] P = 4'b1011;\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (wake == P[1]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rAsc, "GJB10157.6.2.3") == 1, "ascending param P[1]==0 triggers R-5-3");
        check(countRule(rAsc, "GJB10157.6.2.7") == 1, "ascending param P[1]==0 triggers A-5-2");

        auto rNzLsb = runSv(
            "module m_nz(input c, a, gate, b, d, output reg ready);\n"
            "  localparam [4:1] P = 4'b1011;\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (P[3] === wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rNzLsb, "GJB10157.6.2.3") == 1, "non-zero LSB param P[3]==0 swapped === triggers R-5-3");
        check(countRule(rNzLsb, "GJB10157.6.2.7") == 1, "non-zero LSB param P[3]==0 swapped === triggers A-5-2");

        auto rPartSel = runSv(
            "module m_ps(input c, a, gate, b, d, output reg ready);\n"
            "  localparam [3:0] P = 4'b1011;\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (wake == P[2+:1]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rPartSel, "GJB10157.6.2.3") == 1, "param indexed part-select P[2+:1]==0 triggers R-5-3");
        check(countRule(rPartSel, "GJB10157.6.2.7") == 1, "param indexed part-select P[2+:1]==0 triggers A-5-2");

        auto rLitSlice = runSv(
            "module m_ls(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (wake == {1'b1, 1'b0}[0]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rLitSlice, "GJB10157.6.2.3") == 1, "concat constant bit-select {1'b1,1'b0}[0] triggers R-5-3");
        check(countRule(rLitSlice, "GJB10157.6.2.7") == 1, "concat constant bit-select {1'b1,1'b0}[0] triggers A-5-2");
    }

    // 2. Signal bit-select async reset & disjoint bus drivers & cone leaf bit-selects
    {
        auto rBusBad = runSv(
            "module m_bus_bad(input c, a, gate, b, d, output reg ready);\n"
            "  localparam IDX = 0;\n"
            "  wire [1:0] wake;\n"
            "  assign wake[0] = (a & gate) | (~a & b);\n"
            "  assign wake[1] = a;\n"
            "  always @(posedge c or negedge wake[IDX])\n"
            "    if (wake[0] === 1'b0) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rBusBad, "GJB10157.6.2.3") == 1, "bit-selected async reset wake[IDX] -> wake[0] hits R-5-3");
        check(countRule(rBusBad, "GJB10157.6.2.7") == 1, "bit-selected async reset wake[IDX] -> wake[0] hits A-5-2");

        auto rBusGood = runSv(
            "module m_bus_good(input c, a, gate, b, d, output reg ready);\n"
            "  wire [1:0] wake;\n"
            "  assign wake[0] = (a & gate) | (~a & b);\n"
            "  assign wake[1] = a;\n"
            "  always @(posedge c or negedge wake[1])\n"
            "    if (!wake[1]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rBusGood, "GJB10157.6.2.3") == 0, "clean bus bit wake[1]=a does not inherit wake[0] R-5-3");
        check(countRule(rBusGood, "GJB10157.6.2.7") == 0, "clean bus bit wake[1]=a does not inherit wake[0] A-5-2");

        auto rConcatBusGood = runSv(
            "module m_cbus_g(input c, a, gate, b, d, output reg ready);\n"
            "  wire [1:0] wake;\n"
            "  assign wake = {a, (a & gate) | (~a & b)};\n"
            "  always @(posedge c or negedge wake[1])\n"
            "    if (!wake[1]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rConcatBusGood, "GJB10157.6.2.3") == 0, "concat bus wake[1]=a clean R-5-3 == 0");
        check(countRule(rConcatBusGood, "GJB10157.6.2.7") == 0, "concat bus wake[1]=a clean A-5-2 == 0");

        auto rConcatBusBad = runSv(
            "module m_cbus_b(input c, a, gate, b, d, output reg ready);\n"
            "  wire [1:0] wake;\n"
            "  assign wake = {a, (a & gate) | (~a & b)};\n"
            "  always @(posedge c or negedge wake[0])\n"
            "    if (!wake[0]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rConcatBusBad, "GJB10157.6.2.3") == 1, "concat bus wake[0]=reconv hits R-5-3");
        check(countRule(rConcatBusBad, "GJB10157.6.2.7") == 1, "concat bus wake[0]=reconv hits A-5-2");

        // Distinct bit-selects in cone (`a[0]` vs `~a[1]`) must NOT falsely claim reconvergence!
        auto rDiffBits = runSv(
            "module m_diffbits(input c, input [1:0] a, input gate, b, d, output reg ready);\n"
            "  wire wake = (a[0] & gate) | (~a[1] & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rDiffBits, "GJB10157.6.2.3") == 0, "distinct cone bits a[0] and ~a[1] -> R-5-3 == 0");
        check(countRule(rDiffBits, "GJB10157.6.2.7") == 1, "distinct cone bits a[0] and ~a[1] -> A-5-2 == 1");

        // Same bit-select via parameter `a[K]` vs `~a[0]` IS complementary reconvergence!
        auto rSameBits = runSv(
            "module m_samebits(input c, input [1:0] a, input gate, b, d, output reg ready);\n"
            "  localparam K = 0;\n"
            "  wire wake = (a[K] & gate) | (~a[0] & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rSameBits, "GJB10157.6.2.3") == 1, "same cone bit a[K] and ~a[0] -> R-5-3 == 1");
        check(countRule(rSameBits, "GJB10157.6.2.7") == 1, "same cone bit a[K] and ~a[0] -> A-5-2 == 1");

        // Parameter inside cone must NOT be treated as a runtime reconverging leaf!
        auto rParamInCone = runSv(
            "module m_pcone(input c, a, b, d, output reg ready);\n"
            "  localparam [1:0] MASK = 2'b10;\n"
            "  wire wake = (a & MASK[0]) | (b & ~MASK[1]);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rParamInCone, "GJB10157.6.2.3") == 0, "parameter MASK in cone is not a runtime reconvergence leaf");
        check(countRule(rParamInCone, "GJB10157.6.2.7") == 1, "combinational driver still hits A-5-2");
    }

    // 3. Aliases (chained direct/inverted, bit-select alias, gate primitive buf/not)
    {
        auto rAliasChain = runSv(
            "module m_achain(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake, a1, a2;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  assign a1 = wake;\n"
            "  assign a2 = ~a1;\n"
            "  always @(posedge c or posedge a2)\n"
            "    if (1'b1 === a2) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rAliasChain, "GJB10157.6.2.3") == 1, "chained inverted alias hits upstream wake R-5-3");
        check(countRule(rAliasChain, "GJB10157.6.2.7") == 1, "chained inverted alias hits upstream wake A-5-2");
        auto lR = locsOf(rAliasChain, "GJB10157.6.2.3");
        auto lA = locsOf(rAliasChain, "GJB10157.6.2.7");
        check(lR.size() == 1 && std::get<1>(lR[0]) == 3 && lA.size() == 1 && std::get<1>(lA[0]) == 3,
              "both R-5-3 and A-5-2 point to upstream wake driver line 3");

        auto rGateAlias = runSv(
            "module m_galias(input c, a, d, output reg ready);\n"
            "  wire w1, w2;\n"
            "  not u_inv(w1, a);\n"
            "  buf u_buf(w2, w1);\n"
            "  always @(posedge c or negedge w2)\n"
            "    if (!w2) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rGateAlias, "GJB10157.6.2.3") == 0, "gate primitive not/buf alias to input clean R-5-3 == 0");
        check(countRule(rGateAlias, "GJB10157.6.2.7") == 0, "gate primitive not/buf alias to input clean A-5-2 == 0");
    }

    // 4. Case equality, operand swap, 2-state vs 4-state, negated signal comparisons
    {
        auto rNeqSwap = runSv(
            "module m_neqswap(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (1'b1 !== wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rNeqSwap, "GJB10157.6.2.3") == 1, "swapped 1'b1 !== wake hits R-5-3");
        check(countRule(rNeqSwap, "GJB10157.6.2.7") == 1, "swapped 1'b1 !== wake hits A-5-2");

        auto rNotCmp = runSv(
            "module m_notcmp(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (1'b1 === ~wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rNotCmp, "GJB10157.6.2.3") == 1, "1-bit 1'b1 === ~wake hits R-5-3");
        check(countRule(rNotCmp, "GJB10157.6.2.7") == 1, "1-bit 1'b1 === ~wake hits A-5-2");

        // 2-state IEEE 1800 width rule: (~wake) == 0 (32-bit unsized 0) is ALWAYS FALSE!
        auto rBitNot32Zero = runSv(
            "module m_bn32(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if ((~wake) == 0) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rBitNot32Zero, "GJB10157.6.2.3") == 0, "(~wake)==0 (32-bit unsized) is never true -> R-5-3 == 0");
        check(countRule(rBitNot32Zero, "GJB10157.6.2.7") == 0, "(~wake)==0 (32-bit unsized) is never true -> A-5-2 == 0");

        // 4-state x/z checks (even when named rst_n!) MUST NOT be misclassified as 2-state active-low async reset
        for (const char* expr : {"rst_n == 1'bx", "rst_n === 1'bx", "rst_n !== 1'bx", "rst_n === 1'bz", "rst_n ==? 1'bx"}) {
            auto r4s = runSv(
                std::string("module m_4s(input c, a, gate, b, d, output reg ready);\n"
                            "  wire rst_n = (a & gate) | (~a & b);\n"
                            "  always @(posedge c or negedge rst_n)\n"
                            "    if (") + expr + ") ready <= 1'b0; else ready <= d;\nendmodule\n");
            check(countRule(r4s, "GJB10157.6.2.3") == 0, std::string("4-state ") + expr + " does not trigger R-5-3");
            check(countRule(r4s, "GJB10157.6.2.7") == 0, std::string("4-state ") + expr + " does not trigger A-5-2");
        }
    }

    // 5. Flipped active edge (posedge), reversed if/else, and mismatched opposite edge (target flip)
    {
        auto rPosEdge = runSv(
            "module m_pos(input c, a, gate, b, d, output reg ready);\n"
            "  localparam [3:0] POLICY = 4'b1011;\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or posedge wake)\n"
            "    if (wake == POLICY[3]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rPosEdge, "GJB10157.6.2.3") == 1, "active-high posedge wake == POLICY[3] hits R-5-3");
        check(countRule(rPosEdge, "GJB10157.6.2.7") == 1, "active-high posedge wake == POLICY[3] hits A-5-2");

        auto rRevIfElse = runSv(
            "module m_rev(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (wake) ready <= d; else ready <= 1'b0;\n"
            "endmodule\n");
        check(countRule(rRevIfElse, "GJB10157.6.2.3") == 1, "reversed if(wake) data else const hits R-5-3");
        check(countRule(rRevIfElse, "GJB10157.6.2.7") == 1, "reversed if(wake) data else const hits A-5-2");

        // Mismatched opposite edge (posedge wake with active-low reset check) -> 0/0 regardless of name!
        auto rMismatchWake = runSv(
            "module m_mm_w(input c, a, gate, b, d, output reg ready);\n"
            "  localparam [3:0] POLICY = 4'b1011;\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or posedge wake)\n"
            "    if (wake == POLICY[2]) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rMismatchWake, "GJB10157.6.2.3") == 0, "mismatched posedge wake vs ==0 does not trigger R-5-3");
        check(countRule(rMismatchWake, "GJB10157.6.2.7") == 0, "mismatched posedge wake vs ==0 does not trigger A-5-2");

        auto rMismatchRst = runSv(
            "module m_mm_r(input c, a, gate, b, d, output reg ready);\n"
            "  wire rst_n = (a & gate) | (~a & b);\n"
            "  always @(posedge c or posedge rst_n)\n"
            "    if (!rst_n) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rMismatchRst, "GJB10157.6.2.3") == 0, "mismatched posedge rst_n vs !rst_n has no name-bias R-5-3");
        check(countRule(rMismatchRst, "GJB10157.6.2.7") == 0, "mismatched posedge rst_n vs !rst_n has no name-bias A-5-2");
    }

    // 6. Sync enable / sync reset vs async control distinction
    {
        auto rSyncRst = runSv(
            "module m_sync(input c, a, gate, b, d, output reg ready);\n"
            "  wire rst_n = (a & gate) | (~a & b);\n"
            "  always @(posedge c)\n"
            "    if (!rst_n) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rSyncRst, "GJB10157.6.2.3") == 0, "synchronous reset rst_n in single-edge always -> R-5-3 == 0");
        check(countRule(rSyncRst, "GJB10157.6.2.7") == 0, "synchronous reset rst_n in single-edge always -> A-5-2 == 0");

        auto rSyncEn = runSv(
            "module m_syncen(input c, ext_rst_n, a, gate, b, d, output reg ready);\n"
            "  wire wake = (a & gate) | (~a & b);\n"
            "  always @(posedge c or negedge ext_rst_n)\n"
            "    if (!ext_rst_n) ready <= 1'b0;\n"
            "    else if (wake) ready <= d;\n"
            "endmodule\n");
        check(countRule(rSyncEn, "GJB10157.6.2.3") == 0, "sync enable wake in else-if -> R-5-3 == 0");
        check(countRule(rSyncEn, "GJB10157.6.2.7") == 0, "sync enable wake in else-if -> A-5-2 == 0");
    }

    // 7. Procedural combinational cone & Ternary Shannon simplification & Target flips
    {
        auto rTernMux = runSv(
            "module m_tmux(input c, a, gate, b, d, output reg ready);\n"
            "  wire wake = a ? gate : b;\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rTernMux, "GJB10157.6.2.3") == 1, "ternary 2:1 mux a ? gate : b hits R-5-3");
        check(countRule(rTernMux, "GJB10157.6.2.7") == 1, "ternary 2:1 mux a ? gate : b hits A-5-2");

        auto rTernAnd = runSv(
            "module m_tand(input c, a, gate, d, output reg ready);\n"
            "  wire wake = a ? gate : 1'b0;\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rTernAnd, "GJB10157.6.2.3") == 0, "ternary a ? gate : 1'b0 (== a & gate) -> R-5-3 == 0");
        check(countRule(rTernAnd, "GJB10157.6.2.7") == 1, "ternary a ? gate : 1'b0 -> A-5-2 == 1");

        auto rProcMux = runSv(
            "module m_pmux(input c, a, gate, b, d, output reg ready);\n"
            "  reg wake;\n"
            "  always @* begin\n"
            "    if (a) wake = gate;\n"
            "    else wake = b;\n"
            "  end\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rProcMux, "GJB10157.6.2.3") == 1, "always @* if(a) wake=gate else wake=b hits R-5-3");
        check(countRule(rProcMux, "GJB10157.6.2.7") == 1, "always @* if(a) wake=gate else wake=b hits A-5-2");

        auto rProcAnd = runSv(
            "module m_pand(input c, a, gate, d, output reg ready);\n"
            "  reg wake;\n"
            "  always @* begin\n"
            "    if (a) wake = gate;\n"
            "    else wake = 1'b0;\n"
            "  end\n"
            "  always @(posedge c or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rProcAnd, "GJB10157.6.2.3") == 0, "always @* if(a) wake=gate else 1'b0 -> R-5-3 == 0");
        check(countRule(rProcAnd, "GJB10157.6.2.7") == 1, "always @* if(a) wake=gate else 1'b0 -> A-5-2 == 1");
    }

    // 8. Hierarchical ports (parent->child input, child->parent output, inline port expr, multi-hop, sibling isolation, cross-module reconvergence, multi-file!)
    {
        // Parent drives reconvergent wake into child async reset input port (named)
        auto rParentToChild = runSv(
            "module leaf(input clk, input arst_n, input d, output reg q);\n"
            "  always @(posedge clk or negedge arst_n)\n"
            "    if (!arst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n"
            "module top(input clk, a, gate, b, d, output q);\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  leaf u_leaf(.clk(clk), .arst_n(wake), .d(d), .q(q));\n"
            "endmodule\n");
        check(countRule(rParentToChild, "GJB10157.6.2.3") == 1, "hier parent->child named reconv hits R-5-3");
        check(countRule(rParentToChild, "GJB10157.6.2.7") == 1, "hier parent->child named reconv hits A-5-2");

        // Parent drives simple comb into child (positional port connection)
        auto rParentToChildSimple = runSv(
            "module leaf(input clk, input arst_n, input d, output reg q);\n"
            "  always @(posedge clk or negedge arst_n)\n"
            "    if (!arst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n"
            "module top(input clk, a, gate, d, output q);\n"
            "  wire wake = a & gate;\n"
            "  leaf u_leaf(clk, wake, d, q);\n"
            "endmodule\n");
        check(countRule(rParentToChildSimple, "GJB10157.6.2.3") == 0, "hier parent->child positional simple -> R-5-3 == 0");
        check(countRule(rParentToChildSimple, "GJB10157.6.2.7") == 1, "hier parent->child positional simple -> A-5-2 == 1");

        // Parent drives clean input or registered reset into child -> 0/0
        auto rParentToChildClean = runSv(
            "module leaf(input clk, input arst_n, input d, output reg q);\n"
            "  always @(posedge clk or negedge arst_n)\n"
            "    if (!arst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n"
            "module top(input clk, a, gate, b, d, output q0, q1);\n"
            "  reg ff_rst;\n"
            "  always @(posedge clk) ff_rst <= (a & gate) | (~a & b);\n"
            "  leaf u0(.clk(clk), .arst_n(a), .d(d), .q(q0));\n"
            "  leaf u1(.clk(clk), .arst_n(ff_rst), .d(d), .q(q1));\n"
            "endmodule\n");
        check(countRule(rParentToChildClean, "GJB10157.6.2.3") == 0, "hier clean/registered reset -> R-5-3 == 0");
        check(countRule(rParentToChildClean, "GJB10157.6.2.7") == 0, "hier clean/registered reset -> A-5-2 == 0");

        // Child generates combinational/reconvergent reset on output port -> parent async reset
        auto rChildToParent = runSv(
            "module rst_gen(input a, gate, b, output wake);\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "endmodule\n"
            "module top(input clk, a, gate, b, d, output reg ready);\n"
            "  wire w;\n"
            "  rst_gen u_gen(.a(a), .gate(gate), .b(b), .wake(w));\n"
            "  always @(posedge clk or negedge w)\n"
            "    if (!w) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rChildToParent, "GJB10157.6.2.3") == 1, "hier child output->parent reconv hits R-5-3");
        check(countRule(rChildToParent, "GJB10157.6.2.7") == 1, "hier child output->parent reconv hits A-5-2");

        // Inline combinational expression inside port map
        auto rInlinePort = runSv(
            "module leaf(input clk, input arst_n, input d, output reg q);\n"
            "  always @(posedge clk or negedge arst_n)\n"
            "    if (!arst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n"
            "module top(input clk, a, gate, b, d, output q);\n"
            "  leaf u_leaf(.clk(clk), .arst_n((a & gate) | (~a & b)), .d(d), .q(q));\n"
            "endmodule\n");
        check(countRule(rInlinePort, "GJB10157.6.2.3") == 1, "hier inline port expr reconv hits R-5-3");
        check(countRule(rInlinePort, "GJB10157.6.2.7") == 1, "hier inline port expr reconv hits A-5-2");

        // Context-sensitive sibling buffer isolation (must NOT taint unrelated sibling instance!)
        auto rSiblingIso = runSv(
            "module buf_m(input in_r, output out_r);\n"
            "  assign out_r = in_r;\n"
            "endmodule\n"
            "module top(input clk, a, gate, b, x, y, d, output reg ready, output other_out);\n"
            "  wire comb_bad = (a & gate) | (~a & b);\n"
            "  wire comb_unused = (x & y) | (~x & b);\n"
            "  wire rst_bad;\n"
            "  buf_m u_bad(.in_r(comb_bad), .out_r(rst_bad));\n"
            "  buf_m u_unused(.in_r(comb_unused), .out_r(other_out));\n"
            "  always @(posedge clk or negedge rst_bad)\n"
            "    if (!rst_bad) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rSiblingIso, "GJB10157.6.2.3") == 1, "sibling buffer isolation reports only comb_bad R-5-3 (1)");
        check(countRule(rSiblingIso, "GJB10157.6.2.7") == 1, "sibling buffer isolation reports only comb_bad A-5-2 (1)");

        // Cross-module reconvergence: u1 computes a & gate, u2 computes ~a & b, top computes p1 | p2
        auto rCrossReconv = runSv(
            "module m_pos_arm(input x, y, output z); assign z = x & y; endmodule\n"
            "module m_neg_arm(input x, y, output z); assign z = ~x & y; endmodule\n"
            "module top(input clk, a, gate, b, d, output reg ready);\n"
            "  wire p1, p2, wake;\n"
            "  m_pos_arm u1(.x(a), .y(gate), .z(p1));\n"
            "  m_neg_arm u2(.x(a), .y(b), .z(p2));\n"
            "  assign wake = p1 | p2;\n"
            "  always @(posedge clk or negedge wake)\n"
            "    if (!wake) ready <= 1'b0; else ready <= d;\n"
            "endmodule\n");
        check(countRule(rCrossReconv, "GJB10157.6.2.3") == 1, "cross-module reconvergence u1(a&gate)|u2(~a&b) hits R-5-3");
        check(countRule(rCrossReconv, "GJB10157.6.2.7") == 1, "cross-module reconvergence u1(a&gate)|u2(~a&b) hits A-5-2");

        // Multi-file hierarchy (order-independent: [top, leaf] and [leaf, top])
        const std::string leafCode =
            "module leaf(input clk, input arst_n, input d, output reg q);\n"
            "  always @(posedge clk or negedge arst_n)\n"
            "    if (!arst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n";
        const std::string topCode =
            "module top(input clk, a, gate, b, d, output q);\n"
            "  wire wake;\n"
            "  assign wake = (a & gate) | (~a & b);\n"
            "  leaf u_leaf(.clk(clk), .arst_n(wake), .d(d), .q(q));\n"
            "endmodule\n";
        auto rMF1 = runSvFiles({{"top.sv", topCode}, {"leaf.sv", leafCode}});
        auto rMF2 = runSvFiles({{"leaf.sv", leafCode}, {"top.sv", topCode}});
        check(countRule(rMF1, "GJB10157.6.2.3") == 1 && countRule(rMF1, "GJB10157.6.2.7") == 1,
              "multi-file [top, leaf] hits R-5-3 and A-5-2");
        check(countRule(rMF2, "GJB10157.6.2.3") == 1 && countRule(rMF2, "GJB10157.6.2.7") == 1,
              "multi-file [leaf, top] order-independent hits R-5-3 and A-5-2");
        check(locsOf(rMF1, "GJB10157.6.2.3") == locsOf(rMF2, "GJB10157.6.2.3") &&
              !locsOf(rMF1, "GJB10157.6.2.3").empty() &&
              std::get<0>(locsOf(rMF1, "GJB10157.6.2.3")[0]) == "top.sv" &&
              std::get<1>(locsOf(rMF1, "GJB10157.6.2.3")[0]) == 3,
              "multi-file R-5-3 maps identically to top.sv line 3");
    }

    // 9. P03a default policy preservation check (disputed XOR/XNOR/==/!= default MUST remain unchanged until ruled!)
    {
        for (const char* opExpr : {"a ^ b", "a ~^ b", "a == b", "a != b"}) {
            auto rP03a = runSv(
                std::string("module m_p03a(input c, a, b, d, output reg ready);\n"
                            "  wire wake = ") + opExpr + ";\n"
                            "  always @(posedge c or negedge wake)\n"
                            "    if (!wake) ready <= 1'b0; else ready <= d;\nendmodule\n");
            check(countRule(rP03a, "GJB10157.6.2.3") == 1 && countRule(rP03a, "GJB10157.6.2.7") == 1,
                  std::string("P03a default preserved (undecided, no suppression): ") + opExpr);
        }
    }

    std::cout << "rtl_acc_05_b2_reset_tests: " << gChecks << " checks, " << gFailures << " failures\n";
    return gFailures == 0 ? 0 : 1;
}
