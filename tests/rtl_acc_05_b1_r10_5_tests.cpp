#include "analysis/analyzer.h"

#include <algorithm>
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

fpga::analysis::AnalysisResult runSv(const std::string& code,
                                     const std::string& filename = "b1_r10_5_probe.sv") {
    const fpga::core::SourceFile src(std::filesystem::path(filename),
                                     fpga::core::HdlLanguage::SystemVerilog, code);
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources({src});
}

std::vector<fpga::analysis::Violation> r105Violations(const fpga::analysis::AnalysisResult& res) {
    std::vector<fpga::analysis::Violation> out;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB10157.9.1.5" || v.ruleId == "R-10-5") out.push_back(v);
    }
    return out;
}

int countR105(const fpga::analysis::AnalysisResult& res) {
    return static_cast<int>(r105Violations(res).size());
}

} // namespace

int main() {
    // 1. Modulo (%) & Multiplication (*) — renamed signals & varied constants
    {
        auto rHit = runSv(
            "module mod_hit(input clk, input [5:0] code, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ((code % 7) == 3) dst <= d0;\n"
            "  if (code == 6'd24) dst <= d1;\n"
            "end\nendmodule\n");
        const auto vs = r105Violations(rHit);
        check(vs.size() == 1 && vs[0].line == 4, "modulo intersect (24 % 7 == 3) hits once on line 4");

        auto rMiss = runSv(
            "module mod_miss(input clk, input [5:0] code, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ((code % 7) == 3) dst <= d0;\n"
            "  if (code == 6'd25) dst <= d1;\n"
            "end\nendmodule\n");
        check(countR105(rMiss) == 0, "modulo disjoint (25 % 7 != 3) silent");

        auto rMulHit = runSv(
            "module mul_hit(input clk, input [5:0] code, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ((code * 5) == 145) dst <= d0;\n"
            "  if (code == 6'd29) dst <= d1;\n"
            "end\nendmodule\n");
        check(countR105(rMulHit) == 1, "multiplication intersect (29 * 5 == 145) hits once");

        auto rMulMiss = runSv(
            "module mul_miss(input clk, input [5:0] code, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ((code * 5) == 145) dst <= d0;\n"
            "  if (code == 6'd30) dst <= d1;\n"
            "end\nendmodule\n");
        check(countR105(rMulMiss) == 0, "multiplication disjoint (30 * 5 != 145) silent");

        // Div/mod by zero safety: must stay conservative Unknown (no crash, no false hit)
        auto rDiv0 = runSv(
            "module div_zero(input clk, input [3:0] k, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((4'd10 % k) == 1) y <= a;\n"
            "  if (k == 4'd0) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rDiv0) == 0, "modulo-by-zero stays conservative (no false hit)");
    }

    // 2. Concatenation {...} & Replication {N{...}}
    {
        auto rCatHit = runSv(
            "module cat_hit(input clk, input [5:0] bus, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ({bus[5:4], bus[1:0]} == 4'b1001) dst <= d0;\n"
            "  if (bus == 6'd37) dst <= d1;\n"
            "end\nendmodule\n");
        check(countR105(rCatHit) == 1, "concat intersect hits once");

        auto rCatMiss = runSv(
            "module cat_miss(input clk, input [5:0] bus, input [3:0] d0, d1, output reg [3:0] dst);\n"
            "always @(posedge clk) begin\n"
            "  if ({bus[5:4], bus[1:0]} == 4'b1001) dst <= d0;\n"
            "  if (bus == 6'd38) dst <= d1;\n"
            "end\nendmodule\n");
        check(countR105(rCatMiss) == 0, "concat disjoint silent");

        auto rRepHit = runSv(
            "module rep_hit(input clk, input [3:0] bus, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ({2{bus[1:0]}} == 4'b1010) y <= a;\n"
            "  if (bus == 4'b0110) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rRepHit) == 1, "replication intersect hits once");

        auto rRepMiss = runSv(
            "module rep_miss(input clk, input [3:0] bus, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ({2{bus[1:0]}} == 4'b1010) y <= a;\n"
            "  if (bus == 4'b0111) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rRepMiss) == 0, "replication disjoint silent");
    }

    // 3. Shifts (<<, >>, <<<, >>>) & Signedness ($signed / $unsigned)
    {
        auto rShrHit = runSv(
            "module shr_hit(input clk, input [5:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((v >> 2) == 9) y <= a;\n"
            "  if (v == 6'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rShrHit) == 1, "logical right shift intersect hits once");

        auto rShlHit = runSv(
            "module shl_hit(input clk, input [5:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((v << 1) == 6'd10) y <= a;\n"
            "  if (v == 6'd5) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rShlHit) == 1, "left shift intersect hits once");

        // Arithmetic right shift `>>>` on signed vs logical right shift `>>`
        auto rAshrHit = runSv(
            "module ashr_hit(input clk, input signed [5:0] sv, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((sv >>> 2) == -6'sd4) y <= a;\n"
            "  if (sv == -6'sd16) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rAshrHit) == 1, "arithmetic right shift >>> on signed intersects at -16");

        auto rSignedHit = runSv(
            "module sgn_hit(input clk, input [5:0] raw, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ($signed(raw) <= -20) y <= a;\n"
            "  if (raw == 6'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rSignedHit) == 1, "$signed(raw)<=-20 vs 6'd37 (-27) hits once");

        auto rSignedMiss = runSv(
            "module sgn_miss(input clk, input [5:0] raw, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ($signed(raw) <= -20) y <= a;\n"
            "  if (raw == 6'd57) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rSignedMiss) == 0, "$signed(raw)<=-20 vs 6'd57 (-7) silent");

        auto rUnsignMiss = runSv(
            "module usgn_miss(input clk, input signed [5:0] raw, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ($unsigned(raw) < 6'd10) y <= a;\n"
            "  if (raw == -6'sd1) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rUnsignMiss) == 0, "$unsigned(-1)==63 is not < 10 -> disjoint");
    }

    // 4. All-ones '1 literal, Reductions (&, ~&, |, ~|, ^, ^~), Ternary, Truncation/Inversion
    {
        auto rAll1Hit = runSv(
            "module all1_hit(input clk, input [5:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (v == '1) y <= a;\n"
            "  if (v == 6'd63) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rAll1Hit) == 1, "all-ones '1 matches 6'd63");

        auto rAll1Miss = runSv(
            "module all1_miss(input clk, input [5:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (v == '1) y <= a;\n"
            "  if (v == 6'd1) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rAll1Miss) == 0, "all-ones '1 does NOT match 6'd1 (proper fill width)");

        auto rRedHit = runSv(
            "module red_hit(input clk, input [3:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (^v) y <= a;\n"
            "  if (v == 4'b0111) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rRedHit) == 1, "XOR reduction ^4'b0111 == 1 hits once");

        auto rRedMiss = runSv(
            "module red_miss(input clk, input [3:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (&v) y <= a;\n"
            "  if (v == 4'b1110) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rRedMiss) == 0, "AND reduction &4'b1110 == 0 silent");

        auto rTernHit = runSv(
            "module tern_hit(input clk, input [5:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((v[5] ? v[2:0] : 3'd0) == 3'd5) y <= a;\n"
            "  if (v == 6'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rTernHit) == 1, "ternary with bit/part slice hits at 37");

        auto rInvHit = runSv(
            "module inv_hit(input clk, input [3:0] v, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((~v) == 4'hA) y <= a;\n"
            "  if (v == 4'h5) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rInvHit) == 1, "bitwise inversion ~4'h5 == 4'hA hits once");
    }

    // 5. Blocking assignment versioning (=), Truncation alias, and Wire alias
    {
        auto rBlkAliasHit = runSv(
            "module blk_alias_hit(input clk, input [5:0] tag, input a, b, output reg y);\n"
            "reg [2:0] lo3;\n"
            "always @(posedge clk) begin\n"
            "  lo3 = tag;\n"
            "  if (lo3 == 3'd5) y <= a;\n"
            "  if (tag == 6'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rBlkAliasHit) == 1, "blocking truncation alias lo3=tag intersects at 37 (37&7==5)");

        auto rBlkAliasMiss = runSv(
            "module blk_alias_miss(input clk, input [5:0] tag, input a, b, output reg y);\n"
            "reg [2:0] lo3;\n"
            "always @(posedge clk) begin\n"
            "  lo3 = tag;\n"
            "  if (lo3 == 3'd5) y <= a;\n"
            "  if (tag == 6'd38) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rBlkAliasMiss) == 0, "blocking truncation alias lo3=tag disjoint at 38");

        auto rBlkVerHit = runSv(
            "module blk_ver_hit(input clk, input [3:0] a, b, output reg [3:0] st, output reg [3:0] y);\n"
            "always @(posedge clk) begin\n"
            "  if (st == 4'd1) begin st = 4'd2; y <= a; end\n"
            "  if (st == 4'd2) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rBlkVerHit) == 1, "blocking SSA phi: st=2 inside if(st==1) triggers second if(st==2)");

        auto rWireAliasHit = runSv(
            "module wire_alias_hit(input clk, input [5:0] tag, input a, b, output reg y);\n"
            "wire [5:0] t_copy = tag;\n"
            "wire hit;\n"
            "assign hit = (t_copy % 5) == 2;\n"
            "always @(posedge clk) begin\n"
            "  if (hit) y <= a;\n"
            "  if (tag == 6'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWireAliasHit) == 1, "multi-hop wire/assign alias hits at 37");

        auto rWireAliasMiss = runSv(
            "module wire_alias_miss(input clk, input [5:0] tag, input a, b, output reg y);\n"
            "wire [5:0] t_copy = tag;\n"
            "wire hit;\n"
            "assign hit = (t_copy % 5) == 2;\n"
            "always @(posedge clk) begin\n"
            "  if (hit) y <= a;\n"
            "  if (tag == 6'd38) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWireAliasMiss) == 0, "multi-hop wire/assign alias disjoint at 38");
    }

    // 6. NBA indexing (<=), Partial bit overlap, and Interval subtraction
    {
        auto rNbaIdxHit = runSv(
            "module nba_idx_hit(input clk, input a, b, output reg [2:0] idx, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[idx] <= a;\n"
            "  idx <= idx + 3'd1;\n"
            "  q[idx] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rNbaIdxHit) == 1, "NBA idx<=idx+1 does not change same-cycle q[idx] -> hits");

        auto rBlkIdxMiss = runSv(
            "module blk_idx_miss(input clk, input a, b, output reg [2:0] idx, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[idx] <= a;\n"
            "  idx = idx + 3'd1;\n"
            "  q[idx] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rBlkIdxMiss) == 0, "blocking idx=idx+1 shifts q[idx] to distinct bit -> disjoint");

        auto rPartOv = runSv(
            "module part_ov(input clk, input en, input [3:0] a, b, c, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[3:0] <= a;\n"
            "  if (en) q[7:4] <= b;\n"
            "  if (en) q[5:2] <= c;\n"
            "end\nendmodule\n");
        check(countR105(rPartOv) == 1, "partial bit overlap q[5:2] with q[3:0]/q[7:4] hits once");

        auto rPartSub = runSv(
            "module part_sub(input clk, input en, input [3:0] a, input [5:0] b, input [3:0] c, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[3:0] <= a;\n"
            "  if (en) q[7:2] <= b;\n"
            "  if (en) q[7:4] <= c;\n"
            "end\nendmodule\n");
        check(countR105(rPartSub) == 2, "interval subtraction retains [7:4] under guard en so both q[7:2] and q[7:4] hit");

        auto rDynPartHit = runSv(
            "module dyn_part_hit(input clk, input [2:0] i, input [1:0] a, input b, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[i +: 2] <= a;\n"
            "  q[i + 1] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rDynPartHit) == 1, "dynamic indexed part-select q[i+:2] overlaps q[i+1]");

        auto rDynPartMiss = runSv(
            "module dyn_part_miss(input clk, input [2:0] i, input [1:0] a, input b, output reg [7:0] q);\n"
            "always @(posedge clk) begin\n"
            "  q[i +: 2] <= a;\n"
            "  q[i + 2] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rDynPartMiss) == 0, "dynamic indexed part-select q[i+:2] disjoint from q[i+2]");
    }

    // 7. Cross-enumeration-limit consistency (>12-bit / 32-bit) & Intersect/Disjoint/Unknown
    {
        auto rWide32Hit = runSv(
            "module wide32_hit(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((tag % 5) == 2) y <= a;\n"
            "  if (tag == 32'd37) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWide32Hit) == 1, "32-bit wide modulo intersect matches narrow semantics");

        auto rWide32Miss = runSv(
            "module wide32_miss(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((tag % 5) == 2) y <= a;\n"
            "  if (tag == 32'd38) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWide32Miss) == 0, "32-bit wide modulo disjoint matches narrow semantics");

        auto rWide32SignedHit = runSv(
            "module wide32_sgn_hit(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ($signed(tag) <= -20) y <= a;\n"
            "  if (tag == 32'hFFFF_FFE5) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWide32SignedHit) == 1, "32-bit wide $signed <= -20 intersects at -27");

        auto rWide16All1Hit = runSv(
            "module wide16_all1(input clk, input [15:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (tag == '1) y <= a;\n"
            "  if (tag == 16'hFFFF) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWide16All1Hit) == 1, "16-bit wide '1 matches 16'hFFFF");

        auto rWideSliceHit = runSv(
            "module wide_slice_hit(input clk, input [15:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (tag[3:0] == 4'h5) y <= a;\n"
            "  if (tag == 16'h1235) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideSliceHit) == 1, "16-bit wide slice tag[3:0]==4'h5 intersects 16'h1235");

        auto rWideSliceMiss = runSv(
            "module wide_slice_miss(input clk, input [15:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (tag[3:0] == 4'h5) y <= a;\n"
            "  if (tag == 16'h1234) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideSliceMiss) == 0, "16-bit wide slice tag[3:0]==4'h5 disjoint from 16'h1234");

        auto rWideRangeHit = runSv(
            "module wide_range_hit(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (tag >= 32'd100 && tag <= 32'd110) y <= a;\n"
            "  if ((tag % 5) == 2) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideRangeHit) == 1, "32-bit bounded range [100..110] intersects tag%5==2 at 102");

        // Cross-enumeration-limit consistency: 32-bit CRT (tag%5==2 && tag%7==3) intersects at tag=17, matching narrow!
        auto rWideCrtHit = runSv(
            "module wide_crt_hit(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((tag % 5) == 2) y <= a;\n"
            "  if ((tag % 7) == 3) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideCrtHit) == 1, "32-bit CRT (tag%5==2 && tag%7==3) finds witness tag=17 consistently");

        // Truly disjoint/unprovable 32-bit non-linear pair -> Unknown -> MUST NOT falsely trigger R-10-5
        auto rWideUnknown = runSv(
            "module wide_unknown(input clk, input [31:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((tag % 6) == 1) y <= a;\n"
            "  if ((tag % 6) == 2) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideUnknown) == 0, "unprovable/disjoint 32-bit wide modulo pair stays safe (0 false positive)");

        // Opaque function call condition -> Unknown -> MUST NOT falsely trigger R-10-5
        auto rOpaqueFnUnknown = runSv(
            "module opaque_fn_unk(input clk, input [3:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (ext_pred(tag)) y <= a;\n"
            "  if (tag == 4'd3) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rOpaqueFnUnknown) == 0, "unknown function predicate stays Unknown (0 false positive)");

        // Independent enables stay Unknown (0 false positive)
        auto rIndepUnknown = runSv(
            "module indep_unknown(input clk, input en_a, en_b, a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (en_a) y <= a;\n"
            "  if (en_b) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rIndepUnknown) == 0, "independent enable signals stay Unknown (0 false positive)");

        // 32-bit bit-usage projection: only slices accessed -> exact Intersect / Disjoint!
        auto rWideProjHit = runSv(
            "module wide_proj_hit(input clk, input [31:0] bank, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (~bank[25:23] == 3'd1) y <= a;\n"
            "  if (bank[25:23] == 3'd6) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideProjHit) == 1, "32-bit slice-only ~bank[25:23]==1 vs ==6 intersects");

        auto rWideProjMiss = runSv(
            "module wide_proj_miss(input clk, input [31:0] bank, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (~bank[25:23] == 3'd1) y <= a;\n"
            "  if (bank[25:23] == 3'd0) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideProjMiss) == 0, "32-bit slice-only ~bank[25:23]==1 vs ==0 disjoint");

        // 16-bit shift-interval tightening: (tag >> 3) == 4 constrains tag to [32..39], intersects (tag & 7) == 5 at 37
        auto rWideShiftMaskHit = runSv(
            "module wide_sh_mask_hit(input clk, input [15:0] tag, input a, b, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if ((tag >> 3) == 4) y <= a;\n"
            "  if ((tag & 16'd7) == 5) y <= b;\n"
            "end\nendmodule\n");
        check(countR105(rWideShiftMaskHit) == 1, "16-bit (tag>>3)==4 intersects (tag&7)==5 at 37");

        // Nested blocking mutation inside activeGuard: en=0 makes inner if(!en) active, inner if(en) dead
        auto rNestedBlkHit = runSv(
            "module nested_blk_hit(input clk, input a, b, output reg en, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (en) begin\n"
            "    en = 1'b0;\n"
            "    if (!en) y <= a;\n"
            "    y <= b;\n"
            "  end\n"
            "end\nendmodule\n");
        check(countR105(rNestedBlkHit) == 1, "nested blocking en=0 makes inner if(!en) active -> override hits");

        auto rNestedBlkDead = runSv(
            "module nested_blk_dead(input clk, input a, b, output reg en, output reg y);\n"
            "always @(posedge clk) begin\n"
            "  if (en) begin\n"
            "    en = 1'b0;\n"
            "    if (en) y <= a;\n"
            "    y <= b;\n"
            "  end\n"
            "end\nendmodule\n");
        check(countR105(rNestedBlkDead) == 0, "nested blocking en=0 makes inner if(en) dead -> no override");

        // Multi-dim NBA indexing vs blocking indexing
        auto rMultiDimNba = runSv(
            "module md_nba(input clk, input a, b, input [1:0] j, output reg [1:0] i, output reg [3:0] mem [0:3]);\n"
            "always @(posedge clk) begin\n"
            "  mem[i][j] <= a;\n"
            "  i <= i + 2'd1;\n"
            "  mem[i][j] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rMultiDimNba) == 1, "multi-dim NBA i<=i+1 keeps same-cycle mem[i][j] overlap");

        auto rMultiDimBlk = runSv(
            "module md_blk(input clk, input a, b, input [1:0] j, output reg [1:0] i, output reg [3:0] mem [0:3]);\n"
            "always @(posedge clk) begin\n"
            "  mem[i][j] <= a;\n"
            "  i = i + 2'd1;\n"
            "  mem[i][j] <= b;\n"
            "end\nendmodule\n");
        check(countR105(rMultiDimBlk) == 0, "multi-dim blocking i=i+1 shifts mem[i][j] to distinct version");

        // Continuous wire alias used with relational `<=` inside if-condition (must NOT be misclassified as procedural!)
        auto rAliasLeHit = runSv(
            "module alias_le_hit(input [5:0] tag, output reg [3:0] port_id);\n"
            "wire [5:0] alias_tag = tag + 6'd1;\n"
            "always @* begin\n"
            "  if (alias_tag <= 6'd5) port_id = 4'd1;\n"
            "  if (tag == 6'd2) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rAliasLeHit) == 1, "wire alias tested with <= still expands and detects overlap");

        auto rAliasLeMiss = runSv(
            "module alias_le_miss(input [5:0] tag, output reg [3:0] port_id);\n"
            "wire [5:0] alias_tag = tag + 6'd1;\n"
            "always @* begin\n"
            "  if (alias_tag <= 6'd2) port_id = 4'd1;\n"
            "  if (tag == 6'd5) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rAliasLeMiss) == 0, "wire alias tested with <= detects disjoint tag==5");

        // Concatenation postfix slice `{hi, lo}[2:1]`
        auto rConcatSliceHit = runSv(
            "module concat_slice_hit(input [1:0] hi, input [1:0] lo, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ({hi, lo}[2:1] == 2'b10) port_id = 4'd1;\n"
            "  if (hi[0] == 1'b1 && lo[1] == 1'b0) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rConcatSliceHit) == 1, "concat postfix slice {hi,lo}[2:1]==2'b10 intersects hi[0]&&!lo[1]");

        auto rConcatSliceMiss = runSv(
            "module concat_slice_miss(input [1:0] hi, input [1:0] lo, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ({hi, lo}[2:1] == 2'b10) port_id = 4'd1;\n"
            "  if (hi[0] == 1'b0) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rConcatSliceMiss) == 0, "concat postfix slice {hi,lo}[2:1]==2'b10 disjoint from hi[0]==0");

        // Wide 32-bit masked bit-usage projection
        auto rWideMaskHit = runSv(
            "module wide_mask_hit(input [31:0] w, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ((w & 32'h00ff) == 32'h005a) port_id = 4'd1;\n"
            "  if ((w & 32'h000f) == 32'h000a) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rWideMaskHit) == 1, "32-bit masked bit-usage projection intersects");

        auto rWideMaskMiss = runSv(
            "module wide_mask_miss(input [31:0] w, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ((w & 32'h00ff) == 32'h005a) port_id = 4'd1;\n"
            "  if ((w & 32'h000f) == 32'h000b) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rWideMaskMiss) == 0, "32-bit masked bit-usage projection disjoint");

        // Wide 16-bit cross-enum-limit witness consistency (modulo + multiply)
        auto rWideModMulHit = runSv(
            "module wide_mod_mul_hit(input [15:0] tag, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ((tag % 16'd7) == 16'd3) port_id = 4'd1;\n"
            "  if ((tag * 16'd2) == 16'd6) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rWideModMulHit) == 1, "16-bit (tag%7)==3 intersects (tag*2)==6 at tag=3");

        auto rWideModUnknown = runSv(
            "module wide_mod_unk(input [15:0] tag, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  if ((tag % 16'd7) == 16'd3) port_id = 4'd1;\n"
            "  if ((tag % 16'd7) == 16'd4) port_id = 4'd2;\n"
            "end\nendmodule\n");
        check(countR105(rWideModUnknown) == 0, "16-bit (tag%7)==3 vs ==4 does not false-positive");

        // Dead branch after definite write must NOT report false override
        auto rDeadAfterDef = runSv(
            "module dead_after_def(input [2:0] tag, output reg [3:0] port_id);\n"
            "always @* begin\n"
            "  port_id = 4'd0;\n"
            "  if (tag == 3'd1 && tag == 3'd2) port_id = 4'd1;\n"
            "end\nendmodule\n");
        check(countR105(rDeadAfterDef) == 0, "unsatisfiable branch after definite write does not false-positive");
    }

    std::cout << "rtl_acc_05_b1_r10_5_tests: " << gChecks << " checks, " << gFailures << " failures\n";
    return gFailures == 0 ? 0 : 1;
}
