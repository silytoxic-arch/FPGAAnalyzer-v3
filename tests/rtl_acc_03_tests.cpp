#include "analysis/analyzer.h"

#include <filesystem>
#include <iostream>
#include <string>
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

fpga::analysis::AnalysisResult runVerilog(const std::string& code,
                                          const std::string& filename = "probe.sv") {
    const fpga::core::SourceFile src(std::filesystem::path(filename),
                                     fpga::core::HdlLanguage::SystemVerilog, code);
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources({src});
}

int countRule(const fpga::analysis::AnalysisResult& res, const std::string& ruleId) {
    int n = 0;
    for (const auto& v : res.violations) {
        if (v.ruleId == ruleId) ++n;
    }
    return n;
}

} // namespace

int main() {
    // --- P01: Bit-vector unary ~ width disjoint vs intersecting ---
    {
        // P10: ~bank[5:3] == 3'd1 (bank[5:3]==6) vs bank[5:3] == 3'd0 -> DISJOINT
        auto r = runVerilog(
            "module p10(input tick, input [7:0] bank, input [3:0] high, low, output reg [3:0] count);\n"
            "always @(negedge tick) begin\n"
            "  if (~bank[5:3] == 3'd1) count <= high;\n"
            "  if (bank[5:3] == 3'd0) count <= low;\n"
            "end\nendmodule\n", "p10.sv");
        check(countRule(r, "GJB10157.9.1.5") == 0, "P01 P10 ~bank[5:3]==3'd1 vs ==3'd0 disjoint");
    }
    {
        // P11: ~bank[5:3] == 3'd1 (bank[5:3]==6) vs bank[5:3] == 3'd6 -> INTERSECT at 6
        auto r = runVerilog(
            "module p11(input tick, input [7:0] bank, input [3:0] high, low, output reg [3:0] count);\n"
            "always @(negedge tick) begin\n"
            "  if (~bank[5:3] == 3'd1) count <= high;\n"
            "  if (bank[5:3] == 3'd6) count <= low;\n"
            "end\nendmodule\n", "p11.sv");
        check(countRule(r, "GJB10157.9.1.5") == 1, "P02 P11 ~bank[5:3]==3'd1 vs ==3'd6 intersects at 6");
    }
    {
        // P13: bank[5:3]==6 vs bank[5:3]==2 -> DISJOINT
        auto r = runVerilog(
            "module p13(input tick, input [7:0] bank, input [3:0] high, low, output reg [3:0] count);\n"
            "always @(negedge tick) begin\n"
            "  if (bank[5:3] == 6) count <= high;\n"
            "  if (bank[5:3] == 2) count <= low;\n"
            "end\nendmodule\n", "p13.sv");
        check(countRule(r, "GJB10157.9.1.5") == 0, "P01 P13 ==6 vs ==2 disjoint");
    }
    {
        // P14: bank[5:3]!=1 vs bank[5:3]!=0 -> INTERSECT on {2..7}
        auto r = runVerilog(
            "module p14(input tick, input [7:0] bank, input [3:0] high, low, output reg [3:0] count);\n"
            "always @(negedge tick) begin\n"
            "  if (bank[5:3] != 1) count <= high;\n"
            "  if (bank[5:3] != 0) count <= low;\n"
            "end\nendmodule\n", "p14.sv");
        check(countRule(r, "GJB10157.9.1.5") == 1, "P02 P14 !=1 vs !=0 intersects on {2..7}");
    }
    {
        // P01 relational ranges: idx<4 vs idx>=4 disjoint, idx<=4 vs idx>=4 intersect at 4
        auto rDisj = runVerilog(
            "module rel_d(input clk, input [3:0] idx, input [3:0] a, b, output reg [3:0] q);\n"
            "always @(posedge clk) begin\n"
            "  if (idx < 4'd4) q <= a;\n"
            "  if (idx >= 4'd4) q <= b;\n"
            "end\nendmodule\n");
        check(countRule(rDisj, "GJB10157.9.1.5") == 0, "P01 idx<4 vs idx>=4 disjoint");

        auto rInt = runVerilog(
            "module rel_i(input clk, input [3:0] idx, input [3:0] a, b, output reg [3:0] q);\n"
            "always @(posedge clk) begin\n"
            "  if (idx <= 4'd4) q <= a;\n"
            "  if (idx >= 4'd4) q <= b;\n"
            "end\nendmodule\n");
        check(countRule(rInt, "GJB10157.9.1.5") == 1, "P02 idx<=4 vs idx>=4 intersects at 4");
    }
    {
        // P02 NBA vs blocking scheduling on condition variable
        auto rNba = runVerilog(
            "module nba_sched(input clk, input [1:0] a, b, output reg [1:0] st, output reg [1:0] y);\n"
            "always @(posedge clk) begin\n"
            "  if (st == 2'd1) begin st <= 2'd2; y <= a; end\n"
            "  if (st == 2'd1) y <= b;\n"
            "end\nendmodule\n");
        check(countRule(rNba, "GJB10157.9.1.5") == 1, "P02 NBA st<=2 does not block same-cycle second if(st==1)");

        auto rBlk = runVerilog(
            "module blk_sched(input clk, input [1:0] a, b, output reg [1:0] st, output reg [1:0] y);\n"
            "always @(posedge clk) begin\n"
            "  if (st == 2'd1) begin st = 2'd2; y <= a; end\n"
            "  if (st == 2'd1) y <= b;\n"
            "end\nendmodule\n");
        check(countRule(rBlk, "GJB10157.9.1.5") == 0, "P02 blocking st=2 invalidates same-cycle second if(st==1)");
    }

    // --- P03 & P04: Parameterized & octal async reset control (R-5-3 + A-5-2) ---
    {
        // P200: parameter bit ENABLED=1'b1, reconvergent -> BOTH R-5-3 & A-5-2
        auto r = runVerilog(
            "module p200 #(parameter bit ENABLED = 1'b1)(input tick, a, b, sel, input [2:0] frame, output reg [2:0] data);\n"
            "wire flush;\n"
            "assign flush = (sel | a) & (~sel | b);\n"
            "always @(negedge tick or posedge flush)\n"
            "  if (flush == ENABLED) data <= 3'b000; else data <= frame;\n"
            "endmodule\n", "p200.sv");
        check(countRule(r, "GJB10157.6.2.3") == 1, "P03 P200 param ENABLED reconvergent R-5-3 == 1");
        check(countRule(r, "GJB10157.6.2.7") == 1, "P04 P200 param ENABLED reconvergent A-5-2 == 1");
    }
    {
        // P203: octal 1'o1, reconvergent -> BOTH R-5-3 & A-5-2
        auto r = runVerilog(
            "module p203(input tick, a, b, sel, input [2:0] frame, output reg [2:0] data);\n"
            "wire flush;\n"
            "assign flush = (sel | a) & (~sel | b);\n"
            "always @(negedge tick or posedge flush)\n"
            "  if (flush == 1'o1) data <= 3'b000; else data <= frame;\n"
            "endmodule\n", "p203.sv");
        check(countRule(r, "GJB10157.6.2.3") == 1, "P03 P203 octal 1'o1 reconvergent R-5-3 == 1");
        check(countRule(r, "GJB10157.6.2.7") == 1, "P04 P203 octal 1'o1 reconvergent A-5-2 == 1");
    }
    {
        // P210: param ENABLED, simple a & b -> A-5-2 ONLY, R-5-3 == 0
        auto r = runVerilog(
            "module p210 #(parameter bit ENABLED = 1'b1)(input tick, a, b, input [2:0] frame, output reg [2:0] data);\n"
            "wire flush;\n"
            "assign flush = a & b;\n"
            "always @(negedge tick or posedge flush)\n"
            "  if (flush == ENABLED) data <= 3'b000; else data <= frame;\n"
            "endmodule\n", "p210.sv");
        check(countRule(r, "GJB10157.6.2.3") == 0, "P03 P210 simple comb R-5-3 == 0");
        check(countRule(r, "GJB10157.6.2.7") == 1, "P04 P210 param ENABLED simple comb A-5-2 == 1");
    }
    {
        // P213: octal 1'o1, simple a & b -> A-5-2 ONLY, R-5-3 == 0
        auto r = runVerilog(
            "module p213(input tick, a, b, input [2:0] frame, output reg [2:0] data);\n"
            "wire flush;\n"
            "assign flush = a & b;\n"
            "always @(negedge tick or posedge flush)\n"
            "  if (flush == 1'o1) data <= 3'b000; else data <= frame;\n"
            "endmodule\n", "p213.sv");
        check(countRule(r, "GJB10157.6.2.3") == 0, "P03 P213 simple comb R-5-3 == 0");
        check(countRule(r, "GJB10157.6.2.7") == 1, "P04 P213 octal 1'o1 simple comb A-5-2 == 1");
    }
    {
        // P220: direct alias with param ENABLED -> BOTH silent
        auto r = runVerilog(
            "module p220 #(parameter bit ENABLED = 1'b1)(input tick, b, input [2:0] frame, output reg [2:0] data);\n"
            "wire flush;\n"
            "assign flush = b;\n"
            "always @(negedge tick or posedge flush)\n"
            "  if (flush == ENABLED) data <= 3'b000; else data <= frame;\n"
            "endmodule\n", "p220.sv");
        check(countRule(r, "GJB10157.6.2.3") == 0, "P03 P220 direct alias R-5-3 == 0");
        check(countRule(r, "GJB10157.6.2.7") == 0, "P04 P220 direct alias A-5-2 == 0");
    }
    {
        // Monotone unate cone (sel & u) | (u & v) -> A-5-2 == 1, R-5-3 == 0
        auto r = runVerilog(
            "module mono(input clk, sel, u, v, d, output reg q);\n"
            "wire p1 = sel & u;\n"
            "wire p2 = u & v;\n"
            "wire ctl = p1 | p2;\n"
            "always @(posedge clk or posedge ctl)\n"
            "  if (ctl == 1'h1) q <= 1'b0; else q <= d;\n"
            "endmodule\n");
        check(countRule(r, "GJB10157.6.2.3") == 0, "P03 monotone unate cone R-5-3 == 0");
        check(countRule(r, "GJB10157.6.2.7") == 1, "P04 monotone unate cone A-5-2 == 1");
    }

    std::cout << "rtl_acc_03_tests: " << gChecks << " checks, " << gFailures << " failures\n";
    return gFailures == 0 ? 0 : 1;
}
