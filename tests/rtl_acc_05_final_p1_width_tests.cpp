#include "analysis/analyzer.h"

#include <algorithm>
#include <iostream>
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

std::vector<fpga::analysis::Violation> runA91(const std::string& code) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::Analyzer analyzer(opts);
    const auto result = analyzer.analyzeSource(
        fpga::core::SourceFile("final_p1_case.sv", fpga::core::HdlLanguage::SystemVerilog, code));
    std::vector<fpga::analysis::Violation> hits;
    for (const auto& v : result.violations) {
        if (v.ruleId == "GJB10157.8.8") hits.push_back(v);
    }
    return hits;
}

bool hasOpAtLine(const std::vector<fpga::analysis::Violation>& hits,
                 const std::string& opText, std::size_t line) {
    const std::string needle = "逻辑运算符 " + opText + " ";
    return std::ranges::any_of(hits, [&](const auto& v) {
        return v.line == line && v.message.find(needle) != std::string::npos;
    });
}

} // namespace

int main() {
    // 1. Exact public counterexamples: implicit precedence == > |, explicit parenthesization, and 1-bit control
    {
        const auto implicitPrec = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y);\n"
            "  assign y = go && (bus_a | bus_b == 0);\n"
            "endmodule\n");
        check(implicitPrec.size() == 1 && hasOpAtLine(implicitPrec, "&&", 2),
              "FINAL-P1 public 1: go && (bus_a | bus_b == 0) reports A-9-1 at &&");

        const auto explicitPrec = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y);\n"
            "  assign y = go && (bus_a | (bus_b == 0));\n"
            "endmodule\n");
        check(explicitPrec.size() == 1 && hasOpAtLine(explicitPrec, "&&", 2),
              "FINAL-P1 public 2: go && (bus_a | (bus_b == 0)) reports A-9-1 at &&");

        const auto cleanEq = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y);\n"
            "  assign y = go && ((bus_a | bus_b) == 0);\n"
            "endmodule\n");
        check(cleanEq.empty(),
              "FINAL-P1 public 3: go && ((bus_a | bus_b) == 0) is 1-bit and stays silent");
    }

    // 2. Operand direction swaps and logical OR / NOT outer operators
    {
        const auto swapped = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5);\n"
            "  assign y1 = (bus_a | bus_b == 0) && go;\n"
            "  assign y2 = go && (0 == bus_b | bus_a);\n"
            "  assign y3 = (0 == bus_b | bus_a) || go;\n"
            "  assign y4 = !(bus_a | bus_b == 0);\n"
            "  assign y5 = !((bus_a | bus_b) == 0);\n"
            "endmodule\n");
        check(swapped.size() == 4 &&
                  hasOpAtLine(swapped, "&&", 2) &&
                  hasOpAtLine(swapped, "&&", 3) &&
                  hasOpAtLine(swapped, "||", 4) &&
                  hasOpAtLine(swapped, "!", 5),
              "FINAL-P1 swapped operands and outer || / ! report accurately while !((a|b)==0) stays silent");
    }

    // 3. Mixed bitwise (&, ^, ^~, ~^, |) vs equality (==, !=, ===, !==, ==?, !=?) & relational (<, <=, >, >=)
    {
        const auto mixedReport = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5, y6);\n"
            "  assign y1 = go && (bus_a & bus_b != 0);\n"
            "  assign y2 = go && (bus_a ^ bus_b < 4);\n"
            "  assign y3 = go && (bus_a ^~ bus_b <= 4);\n"
            "  assign y4 = go && (bus_a ~^ bus_b === 6'd0);\n"
            "  assign y5 = go && (bus_a | bus_b !== 6'd0);\n"
            "  assign y6 = go && (bus_a | bus_b ==? 6'b000???);\n"
            "endmodule\n");
        check(mixedReport.size() == 6,
              "FINAL-P1 all bitwise-over-equality/relational mixes report 6 A-9-1 findings");

        const auto mixedClean = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4);\n"
            "  assign y1 = go && ((bus_a & bus_b) != 0);\n"
            "  assign y2 = go && ((bus_a ^ bus_b) < 4);\n"
            "  assign y3 = go && ((bus_a ^~ bus_b) <= 4);\n"
            "  assign y4 = go && ((bus_a | bus_b) ==? 6'b000???);\n"
            "endmodule\n");
        check(mixedClean.empty(),
              "FINAL-P1 parenthesized bitwise inside equality/relational comparisons stays silent");
    }

    // 4. Arithmetic and shift bind tighter than equality/relational
    {
        const auto tighterClean = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4);\n"
            "  assign y1 = go && (bus_a + bus_b == 0);\n"
            "  assign y2 = go && (bus_a * bus_b != 0);\n"
            "  assign y3 = go && (bus_a << 1 == 0);\n"
            "  assign y4 = go && (go << 1);\n"
            "endmodule\n");
        check(tighterClean.empty(),
              "FINAL-P1 arithmetic/shift tighter than == yields 1-bit comparison; 1-bit shift stays 1-bit");

        const auto tighterReport = runA91(
            "module m(input logic go, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3);\n"
            "  assign y1 = go && (bus_a + (bus_b == 0));\n"
            "  assign y2 = go && (bus_a << 1);\n"
            "  assign y3 = go && (bus_a | (bus_b >> 1));\n"
            "endmodule\n");
        check(tighterReport.size() == 3 &&
                  hasOpAtLine(tighterReport, "&&", 2) &&
                  hasOpAtLine(tighterReport, "&&", 3) &&
                  hasOpAtLine(tighterReport, "&&", 4),
              "FINAL-P1 outer arithmetic/shift on vector reports A-9-1");
    }

    // 5. Unary reductions (&, ~&, |, ~|, ^, ~^, ^~) and unary ! precedence
    {
        const auto redClean = runA91(
            "module m(input logic go, go2, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5, y6, y7, y8, y9);\n"
            "  assign y1 = go && &bus_a;\n"
            "  assign y2 = go && |bus_a;\n"
            "  assign y3 = go && ~&bus_a;\n"
            "  assign y4 = go && ~|bus_a;\n"
            "  assign y5 = go && ^bus_a;\n"
            "  assign y6 = go && ~^bus_a;\n"
            "  assign y7 = go && ^~bus_a;\n"
            "  assign y8 = go && (&bus_a | &bus_b);\n"
            "  assign y9 = go && |(bus_a | bus_b);\n"
            "endmodule\n");
        check(redClean.empty(),
              "FINAL-P1 unary reduction operands produce 1-bit results and remain silent");

        const auto redAndBang = runA91(
            "module m(input logic go, go2, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5);\n"
            "  assign y1 = go && (bus_a | &bus_b);\n"
            "  assign y2 = go && (bus_a | ~&bus_b);\n"
            "  assign y3 = go && (!bus_a | bus_b);\n"
            "  assign y4 = go && (!go | bus_b);\n"
            "  assign y5 = go && (!go | go2);\n"
            "endmodule\n");
        // Line 2: && (1); Line 3: && (1); Line 4: ! AND && (2); Line 5: && (1); Line 6: 0 => total 5
        check(redAndBang.size() == 5 &&
                  hasOpAtLine(redAndBang, "&&", 2) &&
                  hasOpAtLine(redAndBang, "&&", 3) &&
                  hasOpAtLine(redAndBang, "!", 4) &&
                  hasOpAtLine(redAndBang, "&&", 4) &&
                  hasOpAtLine(redAndBang, "&&", 5),
              "FINAL-P1 unary ! and reduction mixed with bitwise vector preserve exact precedence and anchors");
    }

    // 6. Associativity, nesting, ternary, procedural NBA, relational <=, and 1-bit controls
    {
        const auto assocNest = runA91(
            "module m(input logic clk, go, go2, sel, input logic [1:0] idx, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5, output logic q);\n"
            "  assign y1 = go && go2 && bus_a;\n"
            "  assign y2 = bus_a && go && go2;\n"
            "  assign y3 = go || bus_a && go2;\n"
            "  assign y4 = go && (bus_a | bus_b == 0 && go2);\n"
            "  assign y5 = go && (sel ? bus_a : bus_b);\n"
            "  always @(posedge clk) begin\n"
            "    if (go && (bus_a | bus_b <= 6'd4)) q <= go && (bus_a | bus_b == 0);\n"
            "  end\n"
            "endmodule\n");
        // Lines 2,3,4,5,6 each 1; line 8 has 2 (one in if cond, one on NBA RHS) => total 7
        check(assocNest.size() == 7,
              "FINAL-P1 associativity, nesting, ternary, if-cond relational <=, and NBA RHS all report accurately");

        const auto scalarControls = runA91(
            "module m(input logic go, go1, go2, sel, input logic [1:0] idx, input logic [5:0] bus_a, bus_b, output logic y1, y2, y3, y4, y5);\n"
            "  assign y1 = go && (go1 | go2 == 1'b0);\n"
            "  assign y2 = go && (bus_a[0] | bus_b[0] == 1'b0);\n"
            "  assign y3 = go && (sel ? go1 : go2);\n"
            "  assign y4 = go && (bus_a[idx +: 1] | go2);\n"
            "  assign y5 = go && (bus_a[idx +: 2] | go2);\n"
            "endmodule\n");
        check(scalarControls.size() == 1 && hasOpAtLine(scalarControls, "&&", 6),
              "FINAL-P1 1-bit scalar/bit-select/1-bit part-select controls stay silent while 2-bit part-select reports");
    }

    if (failures == 0) {
        std::cout << "ALL FINAL-P1 GJB10157 A-9-1 PRECEDENCE & WIDTH TESTS PASSED!\n";
    }
    return failures == 0 ? 0 : 1;
}
