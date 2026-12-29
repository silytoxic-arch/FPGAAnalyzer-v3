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

std::vector<fpga::analysis::Violation> runGjb10157(
    const std::vector<fpga::core::SourceFile>& sources,
    std::optional<std::string> topModule = std::nullopt) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.topModule = std::move(topModule);
    fpga::analysis::Analyzer analyzer(opts);
    const auto result = analyzer.analyzeSources(sources);
    std::vector<fpga::analysis::Violation> hits;
    for (const auto& v : result.violations) {
        if (v.ruleId == "GJB10157.9.1.5") hits.push_back(v);
    }
    return hits;
}

fpga::core::SourceFile sv(const std::string& name, std::string content) {
    return fpga::core::SourceFile(name, fpga::core::HdlLanguage::SystemVerilog, std::move(content));
}

} // namespace

int main() {
    // 1. Forward counterexample: default MODE=0, top chip overrides .MODE(2) -> 1 hit at line 8
    {
        const auto hits = runGjb10157({sv("fwd.sv",
            "module bank #(parameter int MODE = 0) (\n"
            "  input logic clk, a, b,\n"
            "  output logic flag\n"
            ");\n"
            "  always @(posedge clk) begin\n"
            "    if (MODE == 2) begin\n"
            "      flag <= a;\n"
            "      flag <= b;\n"
            "    end\n"
            "  end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(.MODE(2)) u_bank (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hits.size() == 1 && hits[0].line == 8,
              "C1 forward: default MODE=0 overridden to .MODE(2) hits R-10-5 at line 8");
    }

    // 2. Reverse counterexample: default MODE=2, top chip overrides .MODE(0) -> 0 hits
    {
        const auto hits = runGjb10157({sv("rev.sv",
            "module bank #(parameter int MODE = 2) (\n"
            "  input logic clk, a, b,\n"
            "  output logic flag\n"
            ");\n"
            "  always @(posedge clk) begin\n"
            "    if (MODE == 2) begin\n"
            "      flag <= a;\n"
            "      flag <= b;\n"
            "    end\n"
            "  end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(.MODE(0)) u_bank (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hits.empty(), "C1 reverse: default MODE=2 overridden to .MODE(0) produces 0 R-10-5");
    }

    // 3. Positional parameter overrides (single & multi-param)
    {
        const auto hitsPosFwd = runGjb10157({sv("pos_fwd.sv",
            "module bank #(parameter int A = 0, parameter int MODE = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(1, 2) u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsPosFwd.size() == 1, "C1 positional override #(1, 2) hits R-10-5");

        const auto hitsPosRev = runGjb10157({sv("pos_rev.sv",
            "module bank #(parameter int A = 0, parameter int MODE = 2) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(2, 0) u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsPosRev.empty(), "C1 positional override #(2, 0) prunes unreachable branch");
    }

    // 4. Cross-file instantiation in both file orders
    {
        const auto bankFile = sv("bank.sv",
            "module bank #(parameter int MODE = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n");
        const auto chipFile = sv("chip.sv",
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(.MODE(2)) u_bank (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n");
        check(runGjb10157({bankFile, chipFile}, "chip").size() == 1, "C1 cross-file [bank, chip] hits");
        check(runGjb10157({chipFile, bankFile}, "chip").size() == 1, "C1 cross-file [chip, bank] hits");
    }

    // 5. Multi-instance: any reachable hits; all unreachable prunes
    {
        const auto hitsMixed = runGjb10157({sv("multi_hit.sv",
            "module bank #(parameter int MODE = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic f0, f1);\n"
            "  bank #(.MODE(0)) u0 (.clk(clk), .a(a), .b(b), .flag(f0));\n"
            "  bank #(.MODE(2)) u1 (.clk(clk), .a(a), .b(b), .flag(f1));\n"
            "endmodule\n")}, "chip");
        check(hitsMixed.size() == 1, "C1 multi-instance (MODE=0 + MODE=2) detects reachable conflict once");

        const auto hitsSafe = runGjb10157({sv("multi_safe.sv",
            "module bank #(parameter int MODE = 2) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic f0, f1);\n"
            "  bank #(.MODE(0)) u0 (.clk(clk), .a(a), .b(b), .flag(f0));\n"
            "  bank #(.MODE(1)) u1 (.clk(clk), .a(a), .b(b), .flag(f1));\n"
            "endmodule\n")}, "chip");
        check(hitsSafe.empty(), "C1 multi-instance (MODE=0 + MODE=1) prunes when all instances unreachable");
    }

    // 6. Multi-level hierarchy + parameter expressions ($clog2, ternary, arithmetic) + derived localparam
    {
        const auto hitsHier = runGjb10157({sv("hier_expr.sv",
            "module leaf #(parameter int MODE = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  localparam int EN = (MODE == 2);\n"
            "  always @(posedge clk) if (EN) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module mid #(parameter int P = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  leaf #(.MODE(P)) u_leaf (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n"
            "module chip #(parameter int SEL = 1) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  mid #(.P(SEL ? $clog2(4) : 0)) u_mid (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsHier.size() == 1, "C1 multi-level hierarchy + ternary + $clog2 + localparam hits");

        const auto hitsHierSafe = runGjb10157({sv("hier_expr_safe.sv",
            "module leaf #(parameter int MODE = 2) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  localparam int EN = (MODE == 2);\n"
            "  always @(posedge clk) if (EN) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module mid #(parameter int P = 2) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  leaf #(.MODE(P)) u_leaf (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n"
            "module chip #(parameter int SEL = 0) (\n"
            "  input logic clk, a, b, output logic flag);\n"
            "  mid #(.P(SEL ? $clog2(4) : 0)) u_mid (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsHierSafe.empty(), "C1 multi-level hierarchy with SEL=0 prunes");
    }

    // 7. Standalone / no-override / local constant behavior preserved
    {
        check(runGjb10157({sv("standalone_0.sv",
            "module bank #(parameter int MODE = 0) (input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n")}).empty(), "C1 standalone default MODE=0 stays silent");
        check(runGjb10157({sv("standalone_2.sv",
            "module bank #(parameter int MODE = 2) (input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n")}).size() == 1, "C1 standalone default MODE=2 reports");
        check(runGjb10157({sv("local_const.sv",
            "module m (input logic clk, a, b, output logic flag);\n"
            "  localparam int K = 0;\n"
            "  always @(posedge clk) if (K == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n")}).empty(), "C1 localparam constant unreachable stays silent");
    }

    // 8. Unknown override / genvar override / defparam MUST NOT be treated as proven safe
    {
        const auto hitsUnk = runGjb10157({sv("unk_override.sv",
            "module bank #(parameter int MODE = 0) (input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(.MODE(EXT_UNKNOWN_PARAM)) u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsUnk.size() == 1, "C1 unknown override expression must not falsely prune R-10-5");

        const auto hitsUnkMutex = runGjb10157({sv("unk_mutex.sv",
            "module bank #(parameter int MODE = 0) (input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) flag <= a; else flag <= b;\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank #(.MODE(EXT_UNKNOWN_PARAM)) u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "endmodule\n")}, "chip");
        check(hitsUnkMutex.empty(), "C1 unknown override keeps if/else mutually exclusive");

        const auto hitsDefparam = runGjb10157({sv("defparam_case.sv",
            "module bank (input logic clk, a, b, output logic flag);\n"
            "  parameter int MODE = 0;\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip (input logic clk, a, b, output logic flag);\n"
            "  bank u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "  defparam u0.MODE = 2;\n"
            "endmodule\n")}, "chip");
        check(hitsDefparam.size() == 1, "C1 defparam prevents false pruning using default MODE=0");
    }

    // 9. Generate-if guarded instantiation
    {
        const auto hitsGenDead = runGjb10157({sv("gen_dead.sv",
            "module bank #(parameter int MODE = 0) (input logic clk, a, b, output logic flag);\n"
            "  always @(posedge clk) if (MODE == 2) begin flag <= a; flag <= b; end\n"
            "endmodule\n"
            "module chip #(parameter int USE = 0) (input logic clk, a, b, output logic flag);\n"
            "  if (USE) begin : g_on\n"
            "    bank #(.MODE(2)) u0 (.clk(clk), .a(a), .b(b), .flag(flag));\n"
            "  end\n"
            "endmodule\n")}, "chip");
        check(hitsGenDead.empty(), "C1 provably-dead generate-if instantiation does not report");
    }

    if (failures == 0) {
        std::cout << "ALL C1 PARAMETER OVERRIDE R-10-5 TESTS PASSED!\n";
    }
    return failures == 0 ? 0 : 1;
}
