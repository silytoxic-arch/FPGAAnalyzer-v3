#include "analysis/analyzer.h"
#include "cli/command_line.h"
#include "project/config_file.h"
#include "report/problem_descriptions.h"
#include "report/report_writer.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

struct Harness {
    int failures{0};
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    }
};

bool hasRule(const fpga::analysis::AnalysisResult& result, std::string_view ruleId) {
    return std::ranges::any_of(result.violations, [&](const auto& v) { return v.ruleId == ruleId; });
}

} // namespace

int main() {
    Harness test;
    fpga::analysis::Analyzer analyzer;

    // 1. Ordinary counters/flags containing "rst"/"reset" must not be misclassified as resets.
    {
        const fpga::core::SourceFile src(
            "rtl/rst_counter.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module rst_counter(input logic clk, input logic rst_n, output logic reset_done);
logic [7:0] rst_cnt;
always_ff @(posedge clk or negedge rst_n) begin
  if (!rst_n) begin
    rst_cnt <= 8'd0;
    reset_done <= 1'b0;
  end else if (rst_cnt < 8'd10) begin
    rst_cnt <= rst_cnt + 8'd1;
    reset_done <= 1'b0;
  end else begin
    reset_done <= 1'b1;
  end
end
endmodule
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(!hasRule(res, "RTL-RESET-POLARITY-CONFLICT"),
                   "rst_cnt/reset_done must not cause false RTL-RESET-POLARITY-CONFLICT");
        test.check(res.structure.size() == 1 && res.structure[0].resets.size() == 1 &&
                   res.structure[0].resets[0].signal == "rst_n",
                   "only true reset signal rst_n is recorded, not rst_cnt or reset_done");
        const auto& reads = res.structure[0].sequentialProcesses[0].reads;
        test.check(std::ranges::none_of(reads, [](const std::string& s) {
                       return s == "if" || s == "else" || s == "begin" || s == "end";
                   }),
                   "Verilog keywords are filtered out of sequential process reads");
    }

    // 2. Bitwise ~rst_n and != 1'b0 polarity detection.
    {
        const fpga::core::SourceFile src(
            "rtl/reset_polarity_forms.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module reset_polarity_forms(
  input logic clk, input logic rst_n, input logic rst_hi, input logic d,
  output logic q1, output logic q2, output logic q3, output logic q4
);
always_ff @(posedge clk) begin
  if (~rst_n) q1 <= 1'b0; else q1 <= d;
end
always_ff @(posedge clk) begin
  if (rst_n == 1'b0) q2 <= 1'b0; else q2 <= d;
end
always_ff @(posedge clk) begin
  if (rst_hi != 1'b0) q3 <= 1'b0; else q3 <= d;
end
always_ff @(posedge clk) begin
  if (rst_hi) q4 <= 1'b0; else q4 <= d;
end
endmodule
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(!hasRule(res, "RTL-RESET-POLARITY-CONFLICT"),
                   "~rst_n matches rst_n==1'b0 (active-low) and rst_hi!=1'b0 matches rst_hi (active-high)");
        test.check(res.structure.size() == 1 && res.structure[0].resets.size() == 2,
                   "both rst_n and rst_hi are tracked");
    }

    // 3. Single-statement always if/else without begin...end must not truncate else branch.
    {
        const fpga::core::SourceFile src(
            "rtl/always_no_begin_cdc.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module always_no_begin_cdc(
  input logic clk_a, input logic clk_b, input logic rst_n, input logic d,
  output logic q_a, output logic q_b
);
always_ff @(posedge clk_a)
  if (!rst_n) q_a <= 1'b0;
  else q_a <= d;
always_ff @(posedge clk_b)
  if (!rst_n) q_b <= 1'b0;
  else q_b <= q_a;
endmodule
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(hasRule(res, "CDC-DIRECT-CROSSING"),
                   "else branch of begin-less if/else in always_ff is preserved for CDC detection");
    }

    // 4. Verilog case sensitivity for clock names (CLK vs clk).
    {
        const fpga::core::SourceFile src(
            "rtl/verilog_clock_case.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module verilog_clock_case(
  input logic CLK, input logic clk, input logic d,
  output logic q1, output logic q2
);
always_ff @(posedge CLK) q1 <= d;
always_ff @(negedge clk) q2 <= d;
endmodule
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(!hasRule(res, "RTL-MIXED-CLOCK-EDGE"),
                   "Verilog treats CLK and clk as distinct clocks without false mixed-edge warning");
        test.check(res.structure.size() == 1 && res.structure[0].clocks.size() == 2,
                   "both CLK and clk are retained separately");
    }

    // 5. VHDL bare `end;` terminates architecture properly without bleeding into next architecture.
    {
        const fpga::core::SourceFile src(
            "rtl/vhdl_bare_end.vhd", fpga::core::HdlLanguage::Vhdl,
R"(entity e1 is
  port (clk_a : in std_logic; d : in std_logic; q : out std_logic);
end entity;
architecture rtl of e1 is
begin
  process(clk_a)
  begin
    if rising_edge(clk_a) then
      q <= d;
    end if;
  end process;
end;

entity e2 is
  port (clk_b : in std_logic; d : in std_logic; q : out std_logic);
end entity;
architecture rtl of e2 is
begin
  process(clk_b)
  begin
    if rising_edge(clk_b) then
      q <= d;
    end if;
  end process;
end;
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(res.structure.size() == 2, "two VHDL entities parsed");
        if (res.structure.size() == 2) {
            test.check(res.structure[0].clocks.size() == 1 && res.structure[0].clocks[0].signal == "clk_a",
                       "first architecture ends at bare `end;` and only owns clk_a");
            test.check(res.structure[1].clocks.size() == 1 && res.structure[1].clocks[0].signal == "clk_b",
                       "second architecture owns clk_b");
        }
    }

    // 6. Empty Verilog file under GJB10157 must not divide by zero (NaN) on 5.1.8 comment ratio.
    {
        fpga::analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        fpga::analysis::Analyzer gjbAnalyzer(opts);
        const fpga::core::SourceFile empty("rtl/empty.v", fpga::core::HdlLanguage::Verilog, "");
        const auto res = gjbAnalyzer.analyzeSource(empty);
        test.check(!hasRule(res, "GJB10157.5.1.8"),
                   "empty Verilog file does not emit NaN-induced GJB10157.5.1.8 violation");
    }

    // 7. Config file accepts shared public rule IDs (e.g. R-2-1) and `#` inside quoted keywords.
    {
        const auto tmpDir = std::filesystem::temp_directory_path() / "fpga_p0_regression_test";
        std::filesystem::create_directories(tmpDir);
        const auto confPath = tmpDir / "shared_rule.conf";
        {
            std::ofstream out(confPath);
            out << "disable R-2-1 # trailing comment\n";
            out << "standard gjb10157\n";
            out << "header-policy explicit\n";
            out << "header-keyword sensitive \"File#\"\n";
        }
        const auto loaded = fpga::project::loadConfigFile(confPath);
        test.check(loaded.errors.empty(),
                   "config accepts shared public rule ID R-2-1 even before standard directive and # in quotes");
        test.check(loaded.config.analysis.disabledRules == std::vector<std::string>{"R-2-1"},
                   "disabled rule R-2-1 stored in config");
        test.check(loaded.config.analysis.verilogHeaderPolicy.requirements.size() == 1 &&
                   loaded.config.analysis.verilogHeaderPolicy.requirements[0].keyword == "File#",
                   "quoted # in header-keyword is preserved");

        // 8. CLI flag order independence: --disable before --standard gjb9765.
        const auto vhdlPath = tmpDir / "sample.vhd";
        {
            std::ofstream out(vhdlPath);
            out << "entity s is port (a : in std_logic); end entity;\n"
                << "architecture rtl of s is begin end architecture;\n";
        }
        const auto vhdlStr = vhdlPath.string();
        const std::array<std::string_view, 7> cliArgs{
            "--disable", "R-12-3", "--standard", "gjb9765", "--fail-on", "none", vhdlStr};
        std::ostringstream cliOut, cliErr;
        const int rc = fpga::cli::run(cliArgs, cliOut, cliErr);
        test.check(rc == 0 && cliErr.str().empty(),
                   "CLI accepts --disable R-12-3 before --standard gjb9765");
        std::filesystem::remove_all(tmpDir);
    }

    // 9. writeText includes specific violation.message alongside rule summary.
    {
        fpga::analysis::AnalysisResult res;
        res.standardId = "GJB10157-2021";
        res.filesAnalyzed = 1;
        res.violations.push_back({"GJB10157.9.4.8", fpga::analysis::Severity::Error,
            "信号arr_data索引超出指定的数组范围", "desc", "rec", "rtl/demo.v", 12, 1,
            "demo", "arr_data"});
        std::ostringstream text;
        fpga::report::writeText(res, text);
        test.check(text.str().find("信号arr_data索引超出指定的数组范围") != std::string::npos,
                   "writeText includes dynamic violation.message with signal details");
        test.check(text.str().find("GJB10157.") == std::string::npos,
                   "writeText does not leak internal GJB10157 clause IDs");
    }

    // 10. decodeSourceToUtf8 handles UTF-8 and GB18030 Chinese comments.
    {
        const std::string utf8Sample = "// 中文注释\nmodule m; endmodule\n";
        test.check(fpga::report::decodeSourceToUtf8(utf8Sample) == utf8Sample,
                   "decodeSourceToUtf8 preserves valid UTF-8");
        // GB18030 bytes for "中文" are 0xD6 0xD0 0xCE 0xC4
        const std::string gbSample = std::string("// ") + "\xD6\xD0\xCE\xC4" + "\n";
        const auto decoded = fpga::report::decodeSourceToUtf8(gbSample);
        test.check(decoded == "// 中文\n", "decodeSourceToUtf8 decodes GB18030 to UTF-8");
    }

    // 11. ParseCacheScope caches tokenize() and parseDesignUnits() and respects content changes.
    {
        fpga::parser::ParseCacheScope scope;
        const fpga::core::SourceFile s1("rtl/cache_demo.v", fpga::core::HdlLanguage::Verilog,
                                        "module m1(input a, output b); assign b = a; endmodule\n");
        const auto t1 = fpga::parser::tokenize(s1);
        const auto t2 = fpga::parser::tokenize(s1);
        const auto u1 = fpga::parser::parseDesignUnits(s1);
        const auto u2 = fpga::parser::parseDesignUnits(s1);
        const auto st = scope.stats();
        test.check(t1.size() == t2.size() && u1.size() == 1 && u2.size() == 1,
                   "ParseCacheScope returns identical tokens and units");
        test.check(st.tokenizeMisses == 1 && st.tokenizeHits >= 2 &&
                       st.parseUnitMisses == 1 && st.parseUnitHits == 1,
                   "ParseCacheScope records cache hits for repeated tokenize and parseDesignUnits");
        const fpga::core::SourceFile s2("rtl/cache_demo.v", fpga::core::HdlLanguage::Verilog,
                                        "module m2(input x, output y); assign y = x; endmodule\n");
        const auto u3 = fpga::parser::parseDesignUnits(s2);
        test.check(u3.size() == 1 && u3[0].name == "m2",
                   "ParseCacheScope distinguishes modified content at the same path");
    }

    // 12. Shift-register 2-FF synchronizer idiom `sync_ff <= {sync_ff[0], src};` suppresses CDC false positive.
    {
        const fpga::core::SourceFile src(
            "rtl/shift_sync.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module shift_sync(
  input logic clk_a, input logic clk_b, input logic rst_n, input logic d,
  output logic q_out
);
logic src_a;
logic [1:0] sync_ff;
always_ff @(posedge clk_a or negedge rst_n) begin
  if (!rst_n) src_a <= 1'b0;
  else src_a <= d;
end
always_ff @(posedge clk_b or negedge rst_n) begin
  if (!rst_n) sync_ff <= 2'b00;
  else sync_ff <= {sync_ff[0], src_a};
end
assign q_out = sync_ff[1];
endmodule
)");
        const auto res = analyzer.analyzeSource(src);
        test.check(!hasRule(res, "CDC-DIRECT-CROSSING"),
                   "Verilog shift-register 2-FF synchronizer suppresses CDC-DIRECT-CROSSING");
        test.check(res.structure.size() == 1 && res.structure[0].cdcSynchronizers.size() == 1 &&
                       res.structure[0].cdcSynchronizers[0].sourceSignal == "src_a",
                   "shift-register 2-FF synchronizer is recorded in cdcSynchronizers");
    }

    // 13. Hierarchical cross-module CDC detection (unsafe vs same-clock vs synchronized child).
    {
        const fpga::core::SourceFile tx(
            "rtl/hier_tx.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_tx(input logic clk, input logic d, output logic flag_o);
always_ff @(posedge clk) flag_o <= d;
endmodule
)");
        const fpga::core::SourceFile rxUnsafe(
            "rtl/hier_rx_unsafe.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_rx_unsafe(input logic clk, input logic flag_i, output logic q_o);
always_ff @(posedge clk) q_o <= flag_i;
endmodule
)");
        const fpga::core::SourceFile rxSynced(
            "rtl/hier_rx_synced.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_rx_synced(input logic clk, input logic flag_i, output logic q_o);
logic [1:0] sync_ff;
always_ff @(posedge clk) sync_ff <= {sync_ff[0], flag_i};
assign q_o = sync_ff[1];
endmodule
)");
        const fpga::core::SourceFile topUnsafe(
            "rtl/hier_top_unsafe.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_top_unsafe(input logic clk_a, input logic clk_b, input logic d, output logic q);
logic link;
hier_tx u_tx(.clk(clk_a), .d(d), .flag_o(link));
hier_rx_unsafe u_rx(.clk(clk_b), .flag_i(link), .q_o(q));
endmodule
)");
        const auto unsafeRes = analyzer.analyzeSources({tx, rxUnsafe, topUnsafe});
        test.check(hasRule(unsafeRes, "CDC-DIRECT-CROSSING"),
                   "hierarchical cross-module CDC crossing between clk_a and clk_b is detected");

        const fpga::core::SourceFile topSameClk(
            "rtl/hier_top_same.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_top_same(input logic sys_clk, input logic d, output logic q);
logic link;
hier_tx u_tx(.clk(sys_clk), .d(d), .flag_o(link));
hier_rx_unsafe u_rx(.clk(sys_clk), .flag_i(link), .q_o(q));
endmodule
)");
        const auto sameRes = analyzer.analyzeSources({tx, rxUnsafe, topSameClk});
        test.check(!hasRule(sameRes, "CDC-DIRECT-CROSSING"),
                   "same parent clock across child instances produces no false CDC warning");

        const fpga::core::SourceFile topSynced(
            "rtl/hier_top_synced.sv", fpga::core::HdlLanguage::SystemVerilog,
R"(module hier_top_synced(input logic clk_a, input logic clk_b, input logic d, output logic q);
logic link;
hier_tx u_tx(.clk(clk_a), .d(d), .flag_o(link));
hier_rx_synced u_rx(.clk(clk_b), .flag_i(link), .q_o(q));
endmodule
)");
        const auto syncedRes = analyzer.analyzeSources({tx, rxSynced, topSynced});
        test.check(!hasRule(syncedRes, "CDC-DIRECT-CROSSING"),
                   "child module with 2-FF shift synchronizer suppresses hierarchical CDC warning");

        // 14. Analyzer::buildDesignDatabase populates live DesignDatabase from AnalysisResult.
        const auto db = fpga::analysis::Analyzer::buildDesignDatabase(unsafeRes);
        test.check(db.getModules().size() == 3, "DesignDatabase contains all 3 analyzed modules");
        const auto txMod = db.findModule("hier_tx");
        test.check(txMod && txMod->get().ports().size() == 3 && txMod->get().clocks().size() == 1,
                   "DesignDatabase module retains ports and clocks");
        const auto flagSig = db.findSignal("hier_tx", "flag_o");
        test.check(flagSig && !flagSig->get().drivers().empty() &&
                       flagSig->get().clockDomain() == std::optional<std::string>{"clk:rising"},
                   "DesignDatabase signal retains sequential driver and clock domain");
    }

    // 15. HTML dashboard renders dynamic violation.message, actual recommendation, and interactive filter.
    {
        fpga::analysis::AnalysisResult res;
        res.standardId = "GJB10157-2021";
        res.filesAnalyzed = 1;
        res.violations.push_back({"GJB10157.9.4.8", fpga::analysis::Severity::Error,
            "信号bus_arr索引超出指定的数组范围", "desc", "检查数组上下界与索引位宽。",
            "rtl/demo.v", 9, 1, "demo", "bus_arr"});
        std::ostringstream html;
        fpga::report::writeHtml(res, html);
        const auto out = html.str();
        test.check(out.find("信号bus_arr索引超出指定的数组范围") != std::string::npos,
                   "HTML report includes dynamic violation message");
        test.check(out.find("检查数组上下界与索引位宽。") != std::string::npos,
                   "HTML report includes per-violation recommendation");
        test.check(out.find("id=\"issueSearch\"") != std::string::npos &&
                       out.find("GJB10157.") == std::string::npos,
                   "HTML report includes interactive search bar without leaking internal clause IDs");
    }

    return test.failures == 0 ? 0 : 1;
}
