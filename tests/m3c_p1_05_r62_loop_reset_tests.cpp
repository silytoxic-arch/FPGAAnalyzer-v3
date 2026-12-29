#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "cli/command_line.h"
#include "core/platform_path.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const std::string& label) {
    if (!cond) {
        std::cerr << "[FAIL] " << label << "\n";
        ++gFailures;
    } else {
        std::cout << "[PASS] " << label << "\n";
    }
}

std::vector<fpga::analysis::Violation> runR62(const std::string& code,
                                              const std::string& filename = "loop_reset.sv") {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::core::SourceFile src(filename, fpga::core::HdlLanguage::SystemVerilog, code);
    fpga::analysis::Analyzer analyzer(opts);
    const auto res = analyzer.analyzeSource(src);
    std::vector<fpga::analysis::Violation> out;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB10157.7.1.2") out.push_back(v);
    }
    return out;
}

std::size_t countR62(const std::string& code, const std::string& filename = "loop_reset.sv") {
    return runR62(code, filename).size();
}

std::string hexU64(std::uint64_t v) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << v;
    return ss.str();
}

std::uint64_t computePayloadChecksum64(std::string_view data) noexcept {
    constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
    constexpr std::uint64_t kMul1 = 0x9e3779b185ebca87ULL;
    constexpr std::uint64_t kMul2 = 0xc2b2ae3d27d4eb4fULL;
    constexpr std::uint64_t kMul3 = 0x165667b19e3779f9ULL;
    constexpr std::uint64_t kMul4 = 0x85ebca77c2b2ae63ULL;
    std::uint64_t s0 = kFnvOffset ^ kMul1;
    std::uint64_t s1 = kFnvOffset ^ kMul2;
    std::uint64_t s2 = kFnvOffset ^ kMul3;
    std::uint64_t s3 = kFnvOffset ^ kMul4;
    const char* p = data.data();
    std::size_t rem = data.size();
    while (rem >= 32) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        s0 = (s0 ^ w0) * kFnvPrime;
        s1 = (s1 ^ w1) * kFnvPrime;
        s2 = (s2 ^ w2) * kFnvPrime;
        s3 = (s3 ^ w3) * kFnvPrime;
        p += 32;
        rem -= 32;
    }
    std::uint64_t h = (s0 ^ (s1 << 13 | s1 >> 51) ^ (s2 << 29 | s2 >> 35) ^ (s3 << 47 | s3 >> 17));
    while (rem >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * kFnvPrime;
        p += 8;
        rem -= 8;
    }
    while (rem > 0) {
        h ^= static_cast<unsigned char>(*p++);
        h *= kFnvPrime;
        --rem;
    }
    h ^= static_cast<std::uint64_t>(data.size());
    h *= kFnvPrime;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return h;
}

void testPositiveCompleteLoopResets() {
    // P1: Unpacked vector array + scalar array with parameter DEPTH (`[DEPTH-1:0]`, `i < DEPTH`)
    check(countR62(R"SV(
module m #(parameter WIDTH = 32, parameter DEPTH = 8) (
    input clk, input rst, input wr_en, input [2:0] wr_ptr, input [WIDTH-1:0] din,
    output reg [WIDTH-1:0] dout
);
    reg [WIDTH-1:0] mem_q [DEPTH-1:0];
    reg             vld_q [DEPTH-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) begin
            mem_q[i] <= {WIDTH{1'b0}};
            vld_q[i] <= 1'b0;
        end
    end else if (wr_en) begin
        mem_q[wr_ptr] <= din;
        vld_q[wr_ptr] <= 1'b1;
    end
    always @* dout = mem_q[wr_ptr];
endmodule
)SV") == 0, "P1: parameter-sized unpacked vector+scalar arrays fully reset by `for (i=0; i<DEPTH; i=i+1)`");

    // P2: Ascending unpacked range `[0:DEPTH-1]`, `<= DEPTH-1`, SV `for (int i = 0; ...; i++)`
    check(countR62(R"SV(
module m #(parameter DEPTH = 6) (
    input clk, input rst_n, input [2:0] idx, input [15:0] din
);
    reg [15:0] arr [0:DEPTH-1];
    always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
        for (int i = 0; i <= DEPTH - 1; i++)
            arr[i] <= 16'd0;
    end else begin
        arr[idx] <= din;
    end
endmodule
)SV") == 0, "P2: ascending `[0:DEPTH-1]` with `<= DEPTH-1` and `i++`");

    // P3: Decrementing loop `for (i = DEPTH - 1; i >= 0; i = i - 1)` and reversed condition `DEPTH > i`
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] a [DEPTH-1:0];
    reg [7:0] b [DEPTH-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = DEPTH - 1; i >= 0; i = i - 1) a[i] <= 8'd0;
        for (i = 0; DEPTH > i; i += 1) b[i] <= 8'd0;
    end else begin
        a[idx] <= din;
        b[idx] <= din;
    end
endmodule
)SV") == 0, "P3: decrementing `i = DEPTH-1; i >= 0; i = i - 1` and reversed bound `DEPTH > i`");

    // P4: Non-zero lower bound `[1:DEPTH]` with `for (i = 1; i <= DEPTH; i = i + 1)`
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] slot [1:DEPTH];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 1; i <= DEPTH; i = i + 1) slot[i] <= 8'h00;
    end else begin
        slot[idx] <= din;
    end
endmodule
)SV") == 0, "P4: non-zero lower bound `[1:DEPTH]` covered by `for (i=1; i<=DEPTH; i=i+1)`");

    // P5: `localparam` power-of-2 (`1 << ADDR_W`, `2**ADDR_W`) and immutable `localparam` literal folding
    check(countR62(R"SV(
module m #(parameter ADDR_W = 3) (
    input clk, input rst, input [ADDR_W-1:0] idx, input [7:0] din
);
    localparam DEPTH = (1 << ADDR_W);
    localparam FIXED_N = 4;
    reg [7:0] p2_arr [0:DEPTH-1];
    reg [7:0] fix_arr [FIXED_N-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < (2 ** ADDR_W); i = i + 1) p2_arr[i] <= 8'd0;
        for (i = 0; i < 4; i = i + 1) fix_arr[i] <= 8'd0;
    end else begin
        p2_arr[idx] <= din;
        fix_arr[idx[1:0]] <= din;
    end
endmodule
)SV") == 0, "P5: `1<<ADDR_W` == `2**ADDR_W` symbolic match + immutable `localparam` literal match");

    // P6: Tiled consecutive unconditional resets (`arr[0] <= 0; for (i=1; i<DEPTH; i++) arr[i] <= 0;`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        arr[0] <= 8'd1;
        for (i = 1; i < DEPTH; i = i + 1) arr[i] <= 8'd0;
    end else begin
        arr[idx] <= din;
    end
endmodule
)SV") == 0, "P6: tiled `arr[0]` + `for (i=1; i<DEPTH; i=i+1)` covers `[0:DEPTH-1]`");

    // P7: Packed vector reset via static bounded loop (single-bit + indexed part-select `i*8 +: 8`)
    check(countR62(R"SV(
module m #(parameter W = 16) (
    input clk, input rst, input [W-1:0] d1, input [31:0] d2,
    output reg [W-1:0] q1, output reg [31:0] q2
);
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < W; i = i + 1) q1[i] <= 1'b0;
        for (i = 0; i < 4; i = i + 1) q2[i*8 +: 8] <= 8'd0;
    end else begin
        q1 <= d1;
        q2 <= d2;
    end
endmodule
)SV") == 0, "P7: packed vector covered by unit-bit loop and contiguous `+:` part-select loop");

    // P8: Unpacked array covered via two complementary packed slices + nested (i, j) element/bit loop
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [1:0] idx, input [31:0] din
);
    reg [31:0] a [0:DEPTH-1];
    reg [7:0]  b [0:DEPTH-1];
    integer i, j;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) begin
            a[i][31:16] <= 16'd0;
            a[i][15:0]  <= 16'd0;
            for (j = 0; j < 8; j = j + 1) b[i][j] <= 1'b0;
        end
    end else begin
        a[idx] <= din;
        b[idx] <= din[7:0];
    end
endmodule
)SV") == 0, "P8: unpacked array covered by complementary packed slices and nested (i,j) bit loop");

    // P9: 2D unpacked array with independent nested `(r, c)` loops + generate block scope
    check(countR62(R"SV(
module m #(parameter EN = 1, parameter ROWS = 4, parameter COLS = 8) (
    input clk, input rst, input [1:0] r_i, input [2:0] c_i, input [7:0] din
);
    generate
    if (EN) begin : g_blk
        reg [7:0] grid [0:ROWS-1][0:COLS-1];
        integer r, c;
        always @(posedge clk or posedge rst)
        if (rst) begin
            for (r = 0; r < ROWS; r = r + 1)
                for (c = 0; c < COLS; c = c + 1)
                    grid[r][c] <= 8'd0;
        end else begin
            grid[r_i][c_i] <= din;
        end
    end
    endgenerate
endmodule
)SV") == 0, "P9: 2D unpacked array inside generate block covered by independent nested loops");

    // P10: SV shorthand unpacked size `logic [15:0] mem [DEPTH];`
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [15:0] din
);
    logic [15:0] mem [DEPTH];
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (int i = 0; i < DEPTH; i++) mem[i] <= 16'd0;
    end else begin
        mem[idx] <= din;
    end
endmodule
)SV") == 0, "P10: SystemVerilog shorthand unpacked size `[DEPTH]` covered by `for (int i=0; i<DEPTH; i++)`");
}

void testNegativeMustReportR62() {
    // N1: Off-by-one partial coverage (`i < DEPTH - 1` misses last element)
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [DEPTH-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH - 1; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N1: off-by-one `i < DEPTH - 1` MUST report R-6-2");

    // N2: Partial coverage starting at 1 (`i = 1; i < DEPTH` misses element 0)
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [DEPTH-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 1; i < DEPTH; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N2: `i = 1; i < DEPTH` missing element 0 MUST report R-6-2");

    // N3: Decrementing loop missing 0 (`i = DEPTH - 1; i > 0; i = i - 1`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [DEPTH-1:0];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = DEPTH - 1; i > 0; i = i - 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N3: decrementing `i > 0` missing element 0 MUST report R-6-2");

    // N4: Non-unit step (`i = i + 2`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 8) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 2) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N4: stride-2 loop `i = i + 2` MUST report R-6-2");

    // N5: Non-zero lower bound mismatch (`[1:DEPTH]` reset with `0..DEPTH-1` misses `DEPTH`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [1:DEPTH];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N5: non-zero lower bound `[1:DEPTH]` with `0..DEPTH-1` MUST report R-6-2");

    // N6: Overridable `parameter DEPTH = 4` vs hardcoded literal `4` (unsafe under override!)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < 4; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N6: overridable `parameter DEPTH=4` vs hardcoded `i < 4` MUST report R-6-2");

    // N7: Two distinct overridable parameters with same default (`DEPTH_A` vs `DEPTH_B`)
    check(countR62(R"SV(
module m #(parameter DEPTH_A = 4, parameter DEPTH_B = 4) (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH_A-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH_B; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N7: distinct overridable parameters `DEPTH_A` vs `DEPTH_B` MUST report R-6-2");

    // N8: Conditional skip inside loop (`if (en) arr[i] <= 0;`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input en, input [1:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1)
            if (en) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N8: conditional write `if (en) arr[i] <= 0` inside loop MUST report R-6-2");

    // N9: `continue` / `break` inside loop body
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input stop, input [1:0] idx, input [7:0] din
);
    reg [7:0] a [0:DEPTH-1];
    reg [7:0] b [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) begin
            if (i == 1) continue;
            a[i] <= 8'd0;
        end
        for (i = 0; i < DEPTH; i = i + 1) begin
            if (stop) break;
            b[i] <= 8'd0;
        end
    end else begin
        a[idx] <= din;
        b[idx] <= din;
    end
endmodule
)SV") >= 2, "N9: `continue` and `break` inside reset loops MUST report R-6-2 for both arrays");

    // N10: Loop variable mutated inside loop body (`i = i + 1;`, `i++;`, `i += 1;`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [1:0] idx, input [7:0] din
);
    reg [7:0] a [0:DEPTH-1];
    reg [7:0] b [0:DEPTH-1];
    reg [7:0] c [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) begin
            a[i] <= 8'd0;
            i = i + 1;
        end
        for (i = 0; i < DEPTH; i = i + 1) begin
            b[i] <= 8'd0;
            i++;
        end
        for (i = 0; i < DEPTH; i = i + 1) begin
            c[i] <= 8'd0;
            i += 1;
        end
    end else begin
        a[idx] <= din;
        b[idx] <= din;
        c[idx] <= din;
    end
endmodule
)SV") == 3, "N10: loop variable mutated inside body (assign/++/+=) MUST report R-6-2 for all 3 arrays");

    // N11: Entire reset loop guarded by condition (`if (clear_all) for (...)`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input clear_all, input [1:0] idx, input [7:0] din
);
    reg [7:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        if (clear_all)
            for (i = 0; i < DEPTH; i = i + 1) arr[i] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N11: conditionally guarded reset loop MUST report R-6-2");

    // N12: Real runtime index (`arr[wr_ptr] <= 0` and `arr[i + off] <= 0`) & runtime bound (`i < limit`)
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [1:0] wr_ptr, input [1:0] off, input [2:0] limit, input [7:0] din
);
    reg [7:0] a [0:DEPTH-1];
    reg [7:0] b [0:DEPTH-1];
    reg [7:0] c [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        a[wr_ptr] <= 8'd0;
        for (i = 0; i < DEPTH; i = i + 1) b[i + off] <= 8'd0;
        for (i = 0; i < limit; i = i + 1) c[i] <= 8'd0;
    end else begin
        a[wr_ptr] <= din;
        b[wr_ptr] <= din;
        c[wr_ptr] <= din;
    end
endmodule
)SV") >= 3, "N12: runtime index, `i + runtime_off`, and runtime bound MUST all report R-6-2");

    // N13: Packed-vs-unpacked distinction: `arr[i][15:0] <= 0` leaves `[31:16]` unreset!
    check(countR62(R"SV(
module m #(parameter DEPTH = 4) (
    input clk, input rst, input [1:0] idx, input [31:0] din
);
    reg [31:0] arr [0:DEPTH-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < DEPTH; i = i + 1) arr[i][15:0] <= 16'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N13: partial packed slice `arr[i][15:0]` on 32-bit unpacked array MUST report R-6-2");

    // N14: 2D unpacked diagonal-only bug (`grid[i][i] <= 0` reuses same induction var!)
    check(countR62(R"SV(
module m #(parameter N = 4) (
    input clk, input rst, input [1:0] r, input [1:0] c, input [7:0] din
);
    reg [7:0] grid [0:N-1][0:N-1];
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < N; i = i + 1) grid[i][i] <= 8'd0;
    end else grid[r][c] <= din;
endmodule
)SV") >= 1, "N14: 2D diagonal-only `grid[i][i]` MUST report R-6-2");

    // N15: Narrow unsigned loop variable wraparound (`reg [1:0] u; for (u=0; u<4; u=u+1)`)
    check(countR62(R"SV(
module m (
    input clk, input rst, input [1:0] idx, input [7:0] din
);
    reg [7:0] a [0:3];
    reg [7:0] b [0:3];
    reg [1:0] u;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (u = 0; u < 4; u = u + 1) a[u] <= 8'd0;
        for (u = 3; u >= 0; u = u - 1) b[u] <= 8'd0;
    end else begin
        a[idx] <= din;
        b[idx] <= din;
    end
endmodule
)SV") >= 2, "N15: narrow unsigned loop variable wraparound (`u < 4`, `u >= 0`) MUST report R-6-2");

    // N16: Packed vector partial loop (`i < W - 1` and gapped part-select `i*8 +: 4`)
    check(countR62(R"SV(
module m #(parameter W = 8) (
    input clk, input rst, input [W-1:0] d1, input [31:0] d2,
    output reg [W-1:0] q1, output reg [31:0] q2
);
    integer i;
    always @(posedge clk or posedge rst)
    if (rst) begin
        for (i = 0; i < W - 1; i = i + 1) q1[i] <= 1'b0;
        for (i = 0; i < 4; i = i + 1) q2[i*8 +: 4] <= 4'd0;
    end else begin
        q1 <= d1;
        q2 <= d2;
    end
endmodule
)SV") >= 2, "N16: packed vector partial loop (`i < W-1`) and gapped `+:` stride MUST report R-6-2");

    // N17: Partial constant unpacked reset without loop (`arr[0] <= 0; arr[1] <= 0;` on `[0:3]`)
    check(countR62(R"SV(
module m (
    input clk, input rst, input [1:0] idx, input [7:0] din
);
    reg [7:0] arr [0:3];
    always @(posedge clk or posedge rst)
    if (rst) begin
        arr[0] <= 8'd0;
        arr[1] <= 8'd0;
    end else arr[idx] <= din;
endmodule
)SV") >= 1, "N17: partial constant unpacked reset (2 of 4 elements) MUST report R-6-2");

    // N18: Generate-scoped localparam isolation (generate block A's localparam must not satisfy block B)
    check(countR62(R"SV(
module m (
    input clk, input rst, input [2:0] idx, input [7:0] din
);
    localparam DEPTH = 8;
    generate
    if (1) begin : g_a
        localparam DEPTH = 4;
        wire dummy = DEPTH[0];
    end
    if (1) begin : g_b
        reg [7:0] arr [0:DEPTH-1];
        integer i;
        always @(posedge clk or posedge rst)
        if (rst) begin
            for (i = 0; i < 4; i = i + 1) arr[i] <= 8'd0;
        end else arr[idx] <= din;
    end
    endgenerate
endmodule
)SV") >= 1, "N18: generate-scoped `localparam DEPTH=4` in sibling block must not leak into `DEPTH=8` array");
}

void testStaticDiskCacheInvalidationFromP104() {
    namespace fs = std::filesystem;
    const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmpRoot = fs::temp_directory_path() / ("fpga_m3c_p1_05_cache_" + std::to_string(ns));
    fs::create_directories(tmpRoot);
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } cleanup{tmpRoot};

    // Confirm semantic generation advanced beyond M3C-P1-02/P1-04 v14
    const auto gen = fpga::analysis::staticDiskCacheSemanticGeneration();
    check(gen != "disk-report-v14-m3c-p1-02-final-p1-a91-semantic-safe" &&
              gen.find("v15") != std::string_view::npos,
          "C1: staticDiskCacheSemanticGeneration bumped beyond P1-04 v14");

    const fs::path svFile = tmpRoot / "fifo_reset.sv";
    {
        std::ofstream ofs(svFile, std::ios::binary);
        ofs << "module fifo_reset #(parameter DEPTH = 4) (\n"
            << "    input clk, input rst, input [1:0] idx, input [7:0] din\n"
            << ");\n"
            << "    reg [7:0] mem [DEPTH-1:0];\n"
            << "    integer i;\n"
            << "    always @(posedge clk or posedge rst)\n"
            << "    if (rst) begin\n"
            << "        for (i = 0; i < DEPTH; i = i + 1) mem[i] <= 8'd0;\n"
            << "    end else mem[idx] <= din;\n"
            << "endmodule\n";
    }

    const fs::path cacheDir = tmpRoot / "static_cache";
    fs::create_directories(cacheDir);

    // Plant a synthetic legacy v14 cache entry containing a stale R-6-2 false positive
    const std::string stalePayload =
        "{\"schemaVersion\":5,\"violations\":[{\"ruleId\":\"R-6-2\",\"message\":\"stale_p1_04_false_positive\"}]}\n";
    const fs::path legacyEntry = cacheDir / "1122334455667788.json.cache";
    {
        std::ostringstream buf;
        buf << "FPGACACHE6\n"
            << "1122334455667788\n"
            << "0\ncomplete\n1\n0\n0\n"
            << stalePayload.size() << '\n'
            << hexU64(computePayloadChecksum64(stalePayload)) << '\n'
            << 0 << '\n'
            << stalePayload;
        std::ofstream ofs(legacyEntry, std::ios::binary);
        ofs << buf.str();
    }

    // Run CLI cold (cache miss -> commits v15) and hot (cache hit -> reuses v15), plus no-cache reference
    auto runCli = [&](bool useCache, const fs::path& outPath, std::string& stderrOut) -> int {
        std::vector<std::string> args = {
            "--standard", "GJB10157-2021",
            "--format", "json",
            "--fail-on", "none",
            "-o", fpga::core::pathToUtf8(outPath)
        };
        if (useCache) {
            args.push_back("--cache-dir");
            args.push_back(fpga::core::pathToUtf8(cacheDir));
        }
        args.push_back(fpga::core::pathToUtf8(svFile));
        std::vector<std::string_view> views;
        views.reserve(args.size());
        for (const auto& a : args) views.emplace_back(a);
        std::ostringstream outS, errS;
        const int rc = fpga::cli::run(views, outS, errS);
        stderrOut = errS.str();
        return rc;
    };

    const fs::path outNoCache = tmpRoot / "nocache.json";
    const fs::path outCold = tmpRoot / "cold.json";
    const fs::path outHot = tmpRoot / "hot.json";
    std::string errNo, errCold, errHot;
    const int rcNo = runCli(false, outNoCache, errNo);
    const int rcCold = runCli(true, outCold, errCold);
    const int rcHot = runCli(true, outHot, errHot);

    auto readAll = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        std::ostringstream ss; ss << ifs.rdbuf();
        return ss.str();
    };
    const std::string jNo = readAll(outNoCache);
    const std::string jCold = readAll(outCold);
    const std::string jHot = readAll(outHot);

    auto hasR62Violation = [](const std::string& jsonStr) -> bool {
        const std::size_t pos = jsonStr.find("\"violations\":[");
        if (pos == std::string::npos) return true;
        const std::size_t endPos = jsonStr.find("],\"waivedViolations\":", pos);
        const std::string slice = (endPos == std::string::npos) ? jsonStr.substr(pos)
                                                                : jsonStr.substr(pos, endPos - pos);
        return slice.find("R-6-2") != std::string::npos ||
               slice.find("GJB10157.7.1.2") != std::string::npos;
    };

    check(rcNo == 0 && rcCold == 0 && rcHot == 0, "C2: CLI no-cache / cold / hot all exit 0");
    check(errCold.find("event=miss") != std::string::npos && errCold.find("committed=1") != std::string::npos,
          "C3: cold run misses legacy cache and commits new v15 entry");
    check(errHot.find("event=hit") != std::string::npos && errHot.find("recomputed=0") != std::string::npos,
          "C4: hot run hits new v15 entry without recomputation");
    check(!hasR62Violation(jCold) && !hasR62Violation(jHot) && !hasR62Violation(jNo) && jCold == jHot,
          "C5: no-cache, cold, and hot outputs all report 0 R-6-2 violations and cold==hot byte-for-byte");
    check(fs::exists(legacyEntry), "C6: legacy v14 cache entry is preserved read-only and never deleted");
}

} // namespace

int main() {
    testPositiveCompleteLoopResets();
    testNegativeMustReportR62();
    testStaticDiskCacheInvalidationFromP104();

    if (gFailures == 0) {
        std::cout << "ALL M3C-P1-05 R-6-2 BOUNDED-LOOP RESET COVERAGE TESTS PASSED!\n";
    }
    return gFailures == 0 ? 0 : 1;
}
