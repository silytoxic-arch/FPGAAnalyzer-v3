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

std::vector<fpga::analysis::Violation> runRule(const std::string& code, const std::string& ruleId) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::Analyzer analyzer(opts);
    const auto result = analyzer.analyzeSource(
        fpga::core::SourceFile("c3_case.sv", fpga::core::HdlLanguage::SystemVerilog, code));
    std::vector<fpga::analysis::Violation> hits;
    for (const auto& v : result.violations) {
        if (v.ruleId == ruleId) hits.push_back(v);
    }
    return hits;
}

std::vector<fpga::analysis::Violation> runR61(const std::string& code) {
    return runRule(code, "GJB10157.7.1.1");
}

std::vector<fpga::analysis::Violation> runR62(const std::string& code) {
    return runRule(code, "GJB10157.7.1.2");
}

bool hasTargetAtLine(const std::vector<fpga::analysis::Violation>& hits,
                     const std::string& targetName, std::size_t line) {
    const std::string needle = "“" + targetName + "”";
    return std::ranges::any_of(hits, [&](const auto& v) {
        return v.line == line && v.message.find(needle) != std::string::npos;
    });
}

} // namespace

int main() {
    // 1. Public counterexample: else if (load) without final else -> must report payload at line 7
    {
        const auto hits = runR61(
            "module m(input logic tick, clear_n, load, din, output logic valid, payload);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n)\n"
            "      valid <= 1'b0;\n"
            "    else if (load) begin\n"
            "      valid <= 1'b1;\n"
            "      payload <= din;\n"
            "    end\n"
            "endmodule\n");
        check(hits.size() == 1 && hasTargetAtLine(hits, "payload", 7),
              "C3 public counterexample: else if (load) without final else reports payload at line 7");
    }

    // 2. Equivalent wrapped in else begin if (load) ... end -> must report payload at line 8
    {
        const auto hits = runR61(
            "module m(input logic tick, clear_n, load, din, output logic valid, payload);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n)\n"
            "      valid <= 1'b0;\n"
            "    else begin\n"
            "      if (load) begin\n"
            "        valid <= 1'b1;\n"
            "        payload <= din;\n"
            "      end\n"
            "    end\n"
            "endmodule\n");
        check(hits.size() == 1 && hasTargetAtLine(hits, "payload", 8),
              "C3 wrapped else begin if (load) reports payload at line 8");
    }

    // 3. else if (load) WITH trailing else -> still reports payload at line 7
    {
        const auto hits = runR61(
            "module m(input logic tick, clear_n, load, din, output logic valid, payload);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n)\n"
            "      valid <= 1'b0;\n"
            "    else if (load) begin\n"
            "      valid <= 1'b1;\n"
            "      payload <= din;\n"
            "    end else begin\n"
            "      valid <= 1'b0;\n"
            "    end\n"
            "endmodule\n");
        check(hits.size() == 1 && hasTargetAtLine(hits, "payload", 7),
              "C3 else if (load) with trailing else reports payload at line 7");
    }

    // 4. Chained sync else-if arms & multiple unreset targets (a, b, c)
    {
        const auto hits = runR61(
            "module m(input logic clk, rst_n, en1, en2, d1, d2, d3, output logic v, a, b, c);\n"
            "  always_ff @(posedge clk or negedge rst_n)\n"
            "    if (!rst_n)\n"
            "      v <= 1'b0;\n"
            "    else if (en1) begin\n"
            "      v <= 1'b1;\n"
            "      a <= d1;\n"
            "    end else if (en2) begin\n"
            "      b <= d2;\n"
            "    end else begin\n"
            "      c <= d3;\n"
            "    end\n"
            "endmodule\n");
        check(hits.size() == 3 && hasTargetAtLine(hits, "a", 7) &&
              hasTargetAtLine(hits, "b", 9) && hasTargetAtLine(hits, "c", 11),
              "C3 chained sync else-if + final else reports all 3 unreset targets at exact lines");
    }

    // 5. Active-high async reset + explicit comparison polarity (`== 1'b1`, `!= 1'b1`)
    {
        const auto hitsPos = runR61(
            "module m(input logic clk, arst, en, d, output logic v, p);\n"
            "  always @(posedge clk or posedge arst)\n"
            "    if (arst == 1'b1)\n"
            "      v <= 1'b0;\n"
            "    else if (en) begin\n"
            "      v <= 1'b1;\n"
            "      p <= d;\n"
            "    end\n"
            "endmodule\n");
        check(hitsPos.size() == 1 && hasTargetAtLine(hitsPos, "p", 7),
              "C3 active-high async reset with else if (en) reports p at line 7");

        const auto hitsNeq = runR61(
            "module m(input logic clk, clear_n, en, d, output logic v, p);\n"
            "  always @(posedge clk or negedge clear_n)\n"
            "    if (clear_n != 1'b1)\n"
            "      v <= 1'b0;\n"
            "    else if (en) begin\n"
            "      v <= 1'b1;\n"
            "      p <= d;\n"
            "    end\n"
            "endmodule\n");
        check(hitsNeq.size() == 1 && hasTargetAtLine(hitsNeq, "p", 7),
              "C3 active-low != 1'b1 async reset with else if (en) reports p at line 7");
    }

    // 6. Real multi-async-control (rst_n + set_n) followed by sync enable else if (load)
    {
        const auto hitsMultiAsync = runR61(
            "module m(input logic clk, rst_n, set_n, load, da, db, dc, output logic a, b, c);\n"
            "  always @(posedge clk or negedge rst_n or negedge set_n)\n"
            "    if (!rst_n)\n"
            "      a <= 1'b0;\n"
            "    else if (!set_n)\n"
            "      b <= 1'b1;\n"
            "    else if (load) begin\n"
            "      a <= da;\n"
            "      b <= db;\n"
            "      c <= dc;\n"
            "    end\n"
            "endmodule\n");
        check(hitsMultiAsync.size() == 1 && hasTargetAtLine(hitsMultiAsync, "c", 10),
              "C3 real multi-async (rst_n + set_n) + sync else if (load) reports ONLY c at line 10");

        const auto hitsMultiAsyncFull = runR61(
            "module m(input logic clk, rst_n, set_n, load, da, db, output logic a, b);\n"
            "  always @(posedge clk or negedge rst_n or negedge set_n)\n"
            "    if (!rst_n)\n"
            "      a <= 1'b0;\n"
            "    else if (!set_n)\n"
            "      b <= 1'b1;\n"
            "    else if (load) begin\n"
            "      a <= da;\n"
            "      b <= db;\n"
            "    end\n"
            "endmodule\n");
        check(hitsMultiAsyncFull.empty(),
              "C3 real multi-async covering all sync targets produces 0 R-6-1");
    }

    // 7. False-positive controls: relational <= in condition, full reset, pure sync, separate processes, B07 loop index
    {
        check(runR61(
            "module m(input logic tick, clear_n, input logic [3:0] cnt, output logic valid);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n) valid <= 1'b0;\n"
            "    else if (cnt <= 4'd3) valid <= 1'b1;\n"
            "endmodule\n").empty(),
            "C3 relational <= inside else if (cnt <= 4'd3) does not false-positive on cnt");

        check(runR61(
            "module m(input logic tick, clear_n, load, din, output logic valid, payload);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n) begin valid <= 1'b0; payload <= 1'b0; end\n"
            "    else if (load) begin valid <= 1'b1; payload <= din; end\n"
            "endmodule\n").empty(),
            "C3 complete async reset coverage with else if (load) stays silent");

        check(runR61(
            "module m(input logic tick, load, din, output logic valid, payload);\n"
            "  always @(posedge tick)\n"
            "    if (load) begin valid <= 1'b1; payload <= din; end\n"
            "endmodule\n").empty(),
            "C3 purely synchronous process produces 0 R-6-1");

        check(runR61(
            "module m(input logic tick, clear_n, load, din, output logic valid, payload);\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n) valid <= 1'b0;\n"
            "    else if (load) valid <= 1'b1;\n"
            "  always @(posedge tick)\n"
            "    if (load) payload <= din;\n"
            "endmodule\n").empty(),
            "C3 separate reset and unreset processes produce 0 R-6-1");

        check(runR61(
            "module m(input logic tick, clear_n, load, input logic [3:0] din, output logic [3:0] q);\n"
            "  integer step;\n"
            "  always @(posedge tick or negedge clear_n)\n"
            "    if (!clear_n) q <= 4'b0;\n"
            "    else if (load) for (step = 0; step < 4; step = step + 1) q[step] <= din[step];\n"
            "endmodule\n").empty(),
            "C3 preserves B07 loop induction variable exclusion inside else if (load)");

        // 13. Single-block begin/end wrapping a real second async set branch
        {
            const auto hits = runR61(
                "module m(input logic clk, rst_n, set_n, en, da, db, dc, output logic a, b, c);\n"
                "  always @(posedge clk or negedge rst_n or negedge set_n)\n"
                "    if (!rst_n) a <= 1'b0;\n"
                "    else begin\n"
                "      if (!set_n) b <= 1'b1;\n"
                "      else if (en) begin\n"
                "        a <= da;\n"
                "        b <= db;\n"
                "        c <= dc;\n"
                "      end\n"
                "    end\n"
                "endmodule\n");
            check(hits.size() == 1 && hits[0].line == 9 &&
                      hits[0].message.find("c") != std::string::npos,
                  "C3 single-block wrapped real second async control reports only unreset c");
        }

        // 14. Ternary RHS containing relational `<=` must not trigger false R-6-1
        check(runR61(
            "module m(input logic clk, rst_n, sel, input logic [3:0] a, b, output logic flag);\n"
            "  always @(posedge clk or negedge rst_n)\n"
            "    if (!rst_n) flag <= 1'b0;\n"
            "    else flag <= sel ? 1'b1 : a <= b;\n"
            "endmodule\n").empty(),
            "C3 ternary RHS relational <= does not misclassify rhs operand as unreset flip-flop");

        // === C3-R2 Regression Tests: Nesting-aware statement boundaries (slices, parens, nested indices, concat, case) ===

        // 15. C3-R2 public counterexample 1: data arm whole-range bit-select unreset -> must report R-6-1 on buffer_q
        {
            const auto hits = runR61(
                "module m(input wire busclk, clear, go, input wire [11:0] payload, output reg ok, output reg [11:0] buffer_q);\n"
                "  always @(posedge busclk or posedge clear)\n"
                "    if (clear) ok <= 1'b0;\n"
                "    else begin\n"
                "      ok <= go;\n"
                "      buffer_q[11:0] <= payload;\n"
                "    end\n"
                "endmodule\n");
            check(hits.size() == 1 && hasTargetAtLine(hits, "buffer_q", 6),
                  "C3-R2 public 1: data arm buffer_q[11:0] <= payload reports R-6-1 at line 6");
        }

        // 16. C3-R2 public counterexample 2: reset arm buffer_q[11:0] <= 0 + data arm whole-word buffer_q -> 0 R-6-1 & 0 R-6-2
        {
            const std::string code =
                "module m(input wire busclk, clear, go, input wire [11:0] payload, output reg ok, output reg [11:0] buffer_q);\n"
                "  always @(posedge busclk or posedge clear)\n"
                "    if (clear) begin\n"
                "      ok <= 1'b0;\n"
                "      buffer_q[11:0] <= 12'd0;\n"
                "    end else begin\n"
                "      ok <= go;\n"
                "      buffer_q <= payload;\n"
                "    end\n"
                "endmodule\n";
            check(runR61(code).empty(),
                  "C3-R2 public 2: reset arm buffer_q[11:0] <= 0 + whole data arm produces 0 R-6-1");
            check(runR62(code).empty(),
                  "C3-R2 public 2: reset arm buffer_q[11:0] <= 0 + whole data arm produces 0 R-6-2");
        }

        // 17. C3-R2 public counterexample 3: single-edge whole-range slice write must retain R-6-2
        {
            const auto r62 = runR62(
                "module m(input wire busclk, input wire [11:0] payload, output reg [11:0] buffer_q);\n"
                "  always @(posedge busclk)\n"
                "    buffer_q[11:0] <= payload;\n"
                "endmodule\n");
            check(r62.size() == 1 && r62[0].message.find("buffer_q") != std::string::npos,
                  "C3-R2 public 3: single-edge buffer_q[11:0] <= payload reports R-6-2 on buffer_q");
        }

        // 18. Partial bit-range reset buffer_q[7:0] vs full data write -> 0 R-6-1, 1 partial-bit R-6-2
        {
            const std::string code =
                "module m(input wire busclk, clear, go, input wire [11:0] payload, output reg ok, output reg [11:0] buffer_q);\n"
                "  always @(posedge busclk or posedge clear)\n"
                "    if (clear) begin\n"
                "      ok <= 1'b0;\n"
                "      buffer_q[7:0] <= 8'd0;\n"
                "    end else begin\n"
                "      ok <= go;\n"
                "      buffer_q[11:0] <= payload;\n"
                "    end\n"
                "endmodule\n";
            check(runR61(code).empty(),
                  "C3-R2 partial bit reset produces 0 R-6-1 (handled by bit-level R-6-2)");
            const auto r62 = runR62(code);
            check(r62.size() == 1 && r62[0].message.find("buffer_q") != std::string::npos &&
                      r62[0].message.find("8,9,10,11") != std::string::npos,
                  "C3-R2 partial bit reset reports missing bits 8,9,10,11 via R-6-2");
        }

        // 19. Concatenation with bit-select slices on data side (unreset) and reset side (fully reset)
        {
            const auto hits = runR61(
                "module m(input wire clk, rst_n, go, input wire [11:0] payload, output reg ok, output reg [11:0] buffer_q);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) ok <= 1'b0;\n"
                "    else if (go) {ok, buffer_q[11:0]} <= {1'b1, payload};\n"
                "endmodule\n");
            check(hits.size() == 1 && hasTargetAtLine(hits, "buffer_q", 4),
                  "C3-R2 concat {ok, buffer_q[11:0]} in sync else-if reports unreset buffer_q");

            const std::string fullConcat =
                "module m(input wire clk, rst_n, go, input wire [11:0] payload, output reg ok, output reg [11:0] buffer_q);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) {ok, buffer_q[11:0]} <= 13'd0;\n"
                "    else if (go) {ok, buffer_q[11:0]} <= {1'b1, payload};\n"
                "endmodule\n";
            check(runR61(fullConcat).empty() && runR62(fullConcat).empty(),
                  "C3-R2 concat reset + data produces 0 R-6-1 and 0 R-6-2");
        }

        // 20. Parenthesized indices and indexed part-selects on data and reset sides
        {
            const auto hits = runR61(
                "module m(input wire clk, rst_n, go, input wire [2:0] idx, input wire [3:0] d, output reg ok, output reg [15:0] q);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) ok <= 1'b0;\n"
                "    else if (go) begin\n"
                "      ok <= 1'b1;\n"
                "      q[(idx + 1) * 2 +: 4] <= d;\n"
                "    end\n"
                "endmodule\n");
            check(hits.size() == 1 && hasTargetAtLine(hits, "q", 6),
                  "C3-R2 parenthesized indexed part-select q[(idx+1)*2 +: 4] reports R-6-1");

            const std::string parenReset =
                "module m(input wire clk, rst_n, go, input wire [11:0] d, output reg ok, output reg [11:0] q);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) begin\n"
                "      ok <= 1'b0;\n"
                "      q[(12 - 1) : (0)] <= 12'd0;\n"
                "    end else if (go) begin\n"
                "      ok <= 1'b1;\n"
                "      q <= d;\n"
                "    end\n"
                "endmodule\n";
            check(runR61(parenReset).empty() && runR62(parenReset).empty(),
                  "C3-R2 parenthesized reset range q[(12-1):(0)] covers full register with 0 R-6-1/R-6-2");
        }

        // 21. Nested subscripts mem[arr[i]][11:0] on data side and reset side
        {
            const auto hits = runR61(
                "module m(input wire clk, rst_n, go, input wire [1:0] i, input wire [1:0] arr [0:3], input wire [11:0] d, output reg ok, output reg [11:0] mem [0:3]);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) ok <= 1'b0;\n"
                "    else if (go) begin\n"
                "      ok <= 1'b1;\n"
                "      mem[arr[i]][11:0] <= d;\n"
                "    end\n"
                "endmodule\n");
            check(hits.size() == 1 && hasTargetAtLine(hits, "mem", 6),
                  "C3-R2 nested subscript mem[arr[i]][11:0] unreset reports R-6-1 on mem");

            const auto resetHits = runR61(
                "module m(input wire clk, rst_n, go, input wire [1:0] i, input wire [1:0] arr [0:3], input wire [11:0] d, output reg ok, output reg [11:0] mem [0:3]);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) begin\n"
                "      ok <= 1'b0;\n"
                "      mem[arr[i]][11:0] <= 12'd0;\n"
                "    end else if (go) begin\n"
                "      ok <= 1'b1;\n"
                "      mem[arr[i]][11:0] <= d;\n"
                "    end\n"
                "endmodule\n");
            check(resetHits.empty(),
                  "C3-R2 nested subscript present in reset arm produces 0 R-6-1");
        }

        // 22. Case labels (including slice/concat labels & named begin block) with bit-slice LHS
        {
            const auto hits = runR61(
                "module m(input wire clk, rst_n, input wire [1:0] sel, input wire [11:0] d, output reg ok, output reg [11:0] buf_a, output reg [11:0] buf_b);\n"
                "  always @(posedge clk or negedge rst_n)\n"
                "    if (!rst_n) begin : rst_blk\n"
                "      ok <= 1'b0;\n"
                "      buf_a[11:0] <= 12'd0;\n"
                "    end else case (1'b1)\n"
                "      sel[0]: buf_a[11:0] <= d;\n"
                "      sel[1]: begin : arm_b\n"
                "        buf_b[11:0] <= d;\n"
                "      end\n"
                "      default: ok <= 1'b1;\n"
                "    endcase\n"
                "endmodule\n");
            check(hits.size() == 1 && hasTargetAtLine(hits, "buf_b", 9),
                  "C3-R2 case labels + named begin blocks + bit slices report only unreset buf_b");
        }
    }

    if (failures == 0) {
        std::cout << "ALL C3 GJB10157 R-6-1 ASYNC/SYNC RESET TESTS PASSED!\n";
    }
    return failures == 0 ? 0 : 1;
}
