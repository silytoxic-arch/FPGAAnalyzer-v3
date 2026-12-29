#include "analysis/analyzer.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int checks = 0;
int failures = 0;

void check(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

fpga::analysis::AnalysisResult runSingle(
    const std::string& filename,
    const std::string& code,
    fpga::core::HdlLanguage lang,
    const std::string& standardId,
    fpga::analysis::AnalysisOptions opts = {}) {
    opts.standardId = standardId;
    const fpga::core::SourceFile src(std::filesystem::path(filename), lang, code);
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources({src});
}

int countRule(const fpga::analysis::AnalysisResult& r, const std::string& ruleId) {
    int c = 0;
    for (const auto& v : r.violations) {
        if (v.ruleId == ruleId) ++c;
    }
    return c;
}

} // namespace

int main() {
    using fpga::core::HdlLanguage;
    using fpga::analysis::AnalysisOptions;
    using fpga::analysis::FpgaTechnology;

    // -------------------------------------------------------------------------
    // B01: 10157 R-10-5 (GJB10157.8.2.5) - Condition-aware & symbolic index & (* attr *)
    // -------------------------------------------------------------------------
    check(countRule(runSingle("b01_1.sv",
        "module m(input clk,a,b,en,output reg q); always @* begin if(en) q=a; if(en) q=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 1,
        "B01: repeated identical if(en) triggers R-10-5");
    check(countRule(runSingle("b01_2.sv",
        "module m(input clk,a,b,en,output reg q); always @* begin if(en) q=a; if(!en) q=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 0,
        "B01: mutually exclusive if(en)/if(!en) silent");
    check(countRule(runSingle("b01_3.sv",
        "module m(input clk,a,b,en,output reg q); always @* begin if(a) q=en; if(a && b) q=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 1,
        "B01: implied guard if(a) then if(a && b) triggers R-10-5");
    check(countRule(runSingle("b01_4.sv",
        "module m(input clk,a,b,en,output reg q); always @* begin if(a) q=en; if(!a && b) q=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 0,
        "B01: contradictory guard if(a) then if(!a && b) silent");
    check(countRule(runSingle("b01_5.sv",
        "module m(input clk,input [2:0] i,input a,b,output reg [7:0] q); always @(posedge clk) begin q[i]<=a; q[i]<=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 1,
        "B01: stable symbolic index q[i]/q[i] triggers R-10-5");
    check(countRule(runSingle("b01_6.sv",
        "module m(input clk,input [2:0] i,input a,b,output reg [7:0] q); always @(posedge clk) begin q[i]<=a; q[i+1]<=b; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 0,
        "B01: distinct symbolic index q[i]/q[i+1] silent");
    check(countRule(runSingle("b01_7.sv",
        "module m(input s,a,b,output reg y); always @* begin (* parallel_case, full_case *) case(1'b1) s: begin y=a; y=b; end default: y=0; endcase end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.1.5") == 1,
        "B01: Verilog-2001 attribute (* ... *) does not abort override scan");

    // -------------------------------------------------------------------------
    // B02: 10157 R-7-1 (RTL-LATCH-INFERRED) - Interval bit coverage (>256) & const for loops
    // -------------------------------------------------------------------------
    check(countRule(runSingle("b02_1.sv",
        "module m(input en,input [4097:0] d,output reg [4097:0] q); always @* begin if(en) {q[4097:1],q[0]}=d; else q=0; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.1") == 0,
        "B02: 4098-bit full interval coverage silent");
    check(countRule(runSingle("b02_2.sv",
        "module m(input en,input [4097:0] d,output reg [4097:0] q); always @* begin if(en) {q[4097:1],q[0]}=d; else q[4097:1]=0; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.1") == 1,
        "B02: 4098-bit missing bit 0 hits R-7-1");
    check(countRule(runSingle("b02_3.sv",
        "module m(input [7:0] d,output reg [8:0] q); integer i; always_comb begin q[0]=d[0]; for(i=0;i<7;i=i+1) q[i+1]=d[i+1]; q[8]=1'b0; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.1") == 0,
        "B02: constant-bounded for-loop full coverage (F0668 pattern) silent");
    check(countRule(runSingle("b02_4.sv",
        "module m(input en,input [8:0] d,output reg [8:0] q); integer i; always_comb begin if(en) q=d; else begin q[0]=0; for(i=0;i<6;i=i+1) q[i+1]=0; q[8]=0; end end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.1") == 1,
        "B02: constant-bounded for-loop leaving bit 7 uncovered hits R-7-1");

    // -------------------------------------------------------------------------
    // G01: Scratch temp liveness (concat & exhaustive 1-bit case) vs real mixed latch
    // -------------------------------------------------------------------------
    check(countRule(runSingle("g01_1.sv",
        "module m(input en,sel,input [3:0] a,b,output reg [3:0] y,output reg f); reg [1:0] ovf; "
        "always @* begin y=a; f=0; if(en) begin case(sel) 1'b0: {ovf,y}=a+b; 1'b1: {ovf,y}=a-b; endcase if(ovf[1]) f=1; end end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.3") == 0,
        "G01: write-before-read concat scratch temp in exhaustive case has zero A-7-1 cascade");
    check(countRule(runSingle("g01_2.sv",
        "module m(input sel,a,b,output reg q_latch,output reg q_comb); always @* begin q_comb=a^b; if(sel) q_latch=a; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.2.3") >= 1,
        "G01: genuine latch mixed with combinational output still fires A-7-1");

    // -------------------------------------------------------------------------
    // B03: 10157 R-2-7 (GJB10157.5.2.7) - 1 report per active include site
    // -------------------------------------------------------------------------
    {
        const auto td = std::filesystem::temp_directory_path() / "rtl_acc_02_b03_test";
        std::filesystem::create_directories(td);
        const auto hdr = td / "hdr.vh";
        { std::ofstream out(hdr); out << "// ok\n"; }
        const std::string code =
            "`include \"" + hdr.string() + "\"\n"
            "module m0(input a,output b); assign b=a; endmodule\n"
            "module m1(input a,output b); assign b=a; endmodule\n"
            "module m2(input a,output b); assign b=a; endmodule\n";
        check(countRule(runSingle((td / "top.sv").string(), code, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                        "GJB10157.5.2.7") == 1,
              "B03: single absolute include across 3 modules reports exactly 1");
        std::filesystem::remove_all(td);
    }

    // -------------------------------------------------------------------------
    // B04: 10157 R-16-1 (GJB10157.12.1) - Preprocessor-condition-bound pragma
    // -------------------------------------------------------------------------
    const std::string pragmaCode =
        "module m(input clk,en,d,output reg q);\n"
        "`ifdef ENABLE_PRAGMA\n"
        "// synopsys sync_set_reset en\n"
        "`endif\n"
        "always @(posedge clk) q<=d;\nendmodule\n";
    check(countRule(runSingle("b04_off.sv", pragmaCode, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                    "GJB10157.12.1") == 0,
          "B04: inactive ifdef branch pragma is silent");
    {
        AnalysisOptions defOpts;
        defOpts.defines = {"ENABLE_PRAGMA"};
        check(countRule(runSingle("b04_on.sv", pragmaCode, HdlLanguage::SystemVerilog, "GJB10157-2021", defOpts),
                        "GJB10157.12.1") == 1,
              "B04: active -D ENABLE_PRAGMA branch pragma hits");
    }

    // -------------------------------------------------------------------------
    // B05a (R-5-3 / 6.2.3) & B05b (A-5-2 / 6.2.7) - Structural async control & split
    // -------------------------------------------------------------------------
    const std::string reconvNoname =
        "module m(input clk,aa,bb,en,output reg q); wire path=(aa & en) | (~aa & bb); "
        "always @(posedge clk or negedge path) if(!path) q<=0; else q<=en; endmodule\n";
    check(countRule(runSingle("b05a_1.sv", reconvNoname, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                    "GJB10157.6.2.3") == 1,
          "B05a: non-reset-named reconvergent async control hits R-5-3");
    check(countRule(runSingle("b05b_1.sv", reconvNoname, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                    "GJB10157.6.2.7") == 1,
          "B05b: non-reset-named reconvergent async control hits A-5-2");

    const std::string simpleGate =
        "module m(input clk,aa,bb,en,output reg q); wire path=aa & bb; "
        "always @(posedge clk or negedge path) if(!path) q<=0; else q<=en; endmodule\n";
    check(countRule(runSingle("b05b_2.sv", simpleGate, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                    "GJB10157.6.2.7") == 1,
          "B05b: single simple combinational gate hits A-5-2");
    check(countRule(runSingle("b05a_2.sv", simpleGate, HdlLanguage::SystemVerilog, "GJB10157-2021"),
                    "GJB10157.6.2.3") == 0,
          "B05a: single simple combinational gate without reconvergence does NOT hit R-5-3");

    // -------------------------------------------------------------------------
    // B06: 10157 R-5-5 (GJB10157.6.2.5) - Semantic constant expression evaluator
    // -------------------------------------------------------------------------
    AnalysisOptions nonSramAccept;
    nonSramAccept.powerOnPolicy.technology = FpgaTechnology::NonSram;
    nonSramAccept.powerOnPolicy.acceptInitialBlocks = true;
    check(countRule(runSingle("b06_1.sv",
        "module m(input clk,bb,output reg q); initial q=$clog2(8); always @(posedge clk) q<=bb; endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021", nonSramAccept), "GJB10157.6.2.5") == 0,
        "B06: initial q=$clog2(8) evaluates to static constant -> silent");
    check(countRule(runSingle("b06_2.sv",
        "module m(input clk,en,bb,output reg q); initial q=~en; always @(posedge clk) q<=bb; endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021", nonSramAccept), "GJB10157.6.2.5") == 1,
        "B06: initial q=~en runtime dependent -> hits R-5-5");

    // -------------------------------------------------------------------------
    // B07: 10157 R-6-1 (GJB10157.7.1.1) - Loop index excluded, real integer state kept
    // -------------------------------------------------------------------------
    check(countRule(runSingle("b07_1.sv",
        "module m(input clk,rst_n,input [3:0] d,output reg [3:0] q); integer step; "
        "always @(posedge clk or negedge rst_n) if(!rst_n) q<=0; else for(step=0;step<4;step=step+1) q[step]<=d[step]; endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.1.1") == 0,
        "B07: loop induction var `step` not misreported as unreset FF");
    check(countRule(runSingle("b07_2.sv",
        "module m(input clk,rst_n,input d,output reg q,output integer cnt); "
        "always @(posedge clk or negedge rst_n) if(!rst_n) q<=0; else begin q<=d; cnt<=cnt+1; end endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.7.1.1") == 1,
        "B07: real cross-cycle unreset integer state `cnt` still reported");

    // -------------------------------------------------------------------------
    // B08: 10157 R-12-3 (GJB10157.9.3.3) - Structural sync reset inside for (no name hack)
    // -------------------------------------------------------------------------
    check(countRule(runSingle("b08_1.sv",
        "module m(input clk,net_x,input [3:0] d,output reg [3:0] q); integer i; "
        "always @(posedge clk) for(i=0;i<4;i=i+1) if(!net_x) q[i]<=0; else q[i]<=d[i]; endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.3.3") == 1,
        "B08: non-reset-named scalar sync reset inside for hits R-12-3");
    check(countRule(runSingle("b08_2.sv",
        "module m(input clk,input [3:0] reset_n,d,output reg [3:0] q); integer i; "
        "always @(posedge clk) for(i=0;i<4;i=i+1) if(reset_n[i]) q[i]<=0; else q[i]<=d[i]; endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.3.3") == 0,
        "B08: per-bit mask reset_n[i] inside for stays silent");

    // -------------------------------------------------------------------------
    // B10: 9765 A-14-15 (GJB9765.4.14.d.4) - VHDL file object directly after `... is`
    // -------------------------------------------------------------------------
    check(countRule(runSingle("b10_1.vhd",
        "library std; use std.textio.all;\n"
        "entity t is end; architecture rtl of t is\n"
        "file f: text open read_mode is \"/tmp/a.txt\";\n"
        "begin end;\n",
        HdlLanguage::Vhdl, "GJB9765-2020"), "GJB9765.4.14.d.4") == 1,
        "B10: first file object directly after architecture ... is hits A-14-15");
    check(countRule(runSingle("b10_2.vhd",
        "library std; use std.textio.all;\n"
        "entity t is end; architecture rtl of t is\n"
        "type ft is file of integer;\n"
        "file f: text open read_mode is \"local.txt\";\n"
        "begin end;\n",
        HdlLanguage::Vhdl, "GJB9765-2020"), "GJB9765.4.14.d.4") == 0,
        "B10: file type decl + relative file object stays silent");

    // -------------------------------------------------------------------------
    // G04 genuine scope fixes (#25 task nested always, #44 VHDL 4.6.e nested mixed)
    // -------------------------------------------------------------------------
    check(countRule(runSingle("g04_25.sv",
        "module m(input d,output reg b); task broken; always @* b = d; endtask endmodule\n",
        HdlLanguage::SystemVerilog, "GJB10157-2021"), "GJB10157.9.4.1") == 0,
        "G04 #25: illegal nested always @* text inside task not misclassified as task @");
    check(countRule(runSingle("g04_44.vhd",
        "library ieee; use ieee.numeric_std.all;\n"
        "entity p is end; architecture rtl of p is\n"
        "signal s: signed(7 downto 0); signal u: unsigned(7 downto 0); signal q: signed(7 downto 0);\n"
        "begin q <= (s + u) * (s and u); end;\n",
        HdlLanguage::Vhdl, "GJB9765-2020"), "GJB9765.4.6.e") == 3,
        "G04 #44: nested mixed signed/unsigned subtrees report all 3 mixed nodes");

    std::cout << "rtl_acc_02_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
