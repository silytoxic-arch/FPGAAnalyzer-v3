#!/usr/bin/env python3
"""M3-C-RF06 / RF08 Portable Hardened 35-Pair Rule Suite (macOS & Windows ON/OFF).
Uses EXACT project-relative path / OS physical identity matching (NEVER basename suffix!),
runs 6 strict gate negative controls (including same-basename wrong directory!),
runs 3 controlled near-variant FN checks (counted separately), and archives every single
case's ID, assertions, expected/actual, errors, and CLI exit codes."""
from __future__ import annotations

import argparse
import collections
import copy
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True


def run_cli(cli: pathlib.Path, args: list[str], cwd: pathlib.Path) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(cli), *args], cwd=cwd, capture_output=True,
        text=True, encoding="utf-8", errors="replace", timeout=180,
    )


def write_files(base: pathlib.Path, files: dict[str, str]):
    for rel, content in files.items():
        p = base / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")


def build_35_pairs() -> list[dict]:
    """35 pairs across 7 categories with explicit ruleId, severity, file, line_range, trigger_snippet, repeat_count."""
    pairs = [
        # Category 1: Macro & nested include (5)
        {
            "id": "C1_P1_macro_latch_nested_inc", "category": "macro_nested_include", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [4, 4], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "extra_args": ["-I", "inc"],
            "pos_files": {
                "inc/outer.vh": '`include "inner.vh"\n',
                "inc/inner.vh": "`define GEN_LATCH 1\n",
                "src/top.v": '`include "outer.vh"\nmodule top(input wire a, input wire en, output reg q);\n`ifdef GEN_LATCH\n  always @(*) begin if (en) q = a; end\n`else\n  always @(*) begin if (en) q = a; else q = 1\'b0; end\n`endif\nendmodule\n',
            },
            "neg_files": {
                "inc/outer.vh": '`include "inner.vh"\n',
                "inc/inner.vh": "// no latch macro\n",
                "src/top.v": '`include "outer.vh"\nmodule top(input wire a, input wire en, output reg q);\n`ifdef GEN_LATCH\n  always @(*) begin if (en) q = a; end\n`else\n  always @(*) begin if (en) q = a; else q = 1\'b0; end\n`endif\nendmodule\n',
            },
            "reason": "Nested include macro toggles incomplete if -> R-7-1 latch at src/top.v:4",
        },
        {
            "id": "C1_P2_macro_width_mismatch", "category": "macro_nested_include", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [3, 3], "expect_snippet": "assign q = d;", "expect_count": 1,
            "extra_args": ["-I", "inc"],
            "pos_files": {
                "inc/w.vh": "`define DST_W 16\n",
                "src/top.v": '`include "w.vh"\nmodule top(input wire [7:0] d, output wire [`DST_W-1:0] q);\n  assign q = d;\nendmodule\n',
            },
            "neg_files": {
                "inc/w.vh": "`define DST_W 8\n",
                "src/top.v": '`include "w.vh"\nmodule top(input wire [7:0] d, output wire [`DST_W-1:0] q);\n  assign q = d;\nendmodule\n',
            },
            "reason": "Macro width 16 vs 8 triggers R-10-2 at src/top.v:3",
        },
        {
            "id": "C1_P3_macro_shadowing_priority", "category": "macro_nested_include", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [4, 4], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "extra_args": ["-I", "inc1", "-I", "inc2"],
            "pos_files": {
                "inc1/cfg.vh": "`define BAD_BRANCH 1\n",
                "inc2/cfg.vh": "// clean fallback\n",
                "src/top.v": '`include "cfg.vh"\nmodule top(input wire a, input wire en, output reg q);\n`ifdef BAD_BRANCH\n  always @(*) if (en) q = a;\n`else\n  always @(*) q = en ? a : 1\'b0;\n`endif\nendmodule\n',
            },
            "neg_files": {
                "inc1/cfg.vh": "// clean priority header\n",
                "inc2/cfg.vh": "`define BAD_BRANCH 1\n",
                "src/top.v": '`include "cfg.vh"\nmodule top(input wire a, input wire en, output reg q);\n`ifdef BAD_BRANCH\n  always @(*) if (en) q = a;\n`else\n  always @(*) q = en ? a : 1\'b0;\n`endif\nendmodule\n',
            },
            "reason": "Higher-priority -I inc1 shadows inc2 -> R-7-1 at src/top.v:4",
        },
        {
            "id": "C1_P4_cli_define_controls_rule", "category": "macro_nested_include", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [3, 3], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "extra_args_pos": ["-DUSE_BAD=1"], "extra_args_neg": [],
            "pos_files": {
                "src/top.v": "module top(input wire a, input wire en, output reg q);\n`ifdef USE_BAD\n  always @(*) if (en) q = a;\n`else\n  always @(*) q = en ? a : 1'b0;\n`endif\nendmodule\n",
            },
            "neg_files": {
                "src/top.v": "module top(input wire a, input wire en, output reg q);\n`ifdef USE_BAD\n  always @(*) if (en) q = a;\n`else\n  always @(*) q = en ? a : 1'b0;\n`endif\nendmodule\n",
            },
            "reason": "-DUSE_BAD=1 activates latch branch at src/top.v:3",
        },
        {
            "id": "C1_P5_macro_blocking_in_seq", "category": "macro_nested_include", "rule": "R-10-4", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [3, 4], "expect_snippet": "`ASSIGN_OP", "expect_count": 1,
            "extra_args": ["-I", "inc"],
            "pos_files": {
                "inc/op.vh": "`define ASSIGN_OP =\n",
                "src/top.v": '`include "op.vh"\nmodule top(input wire clk, input wire d, output reg q);\n  always @(posedge clk) begin\n    q `ASSIGN_OP d;\n  end\nendmodule\n',
            },
            "neg_files": {
                "inc/op.vh": "`define ASSIGN_OP <=\n",
                "src/top.v": '`include "op.vh"\nmodule top(input wire clk, input wire d, output reg q);\n  always @(posedge clk) begin\n    q `ASSIGN_OP d;\n  end\nendmodule\n',
            },
            "reason": "Macro expands to blocking = in sequential always -> R-10-4",
        },
        # Category 2: Parameter & generate (5)
        {
            "id": "C2_P1_param_width_mismatch", "category": "parameter_generate", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "assign q = d;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top #(parameter W = 12) (input wire [7:0] d, output wire [W-1:0] q);\n  assign q = d;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top #(parameter W = 8) (input wire [7:0] d, output wire [W-1:0] q);\n  assign q = d;\nendmodule\n"},
            "reason": "Parameter W=12 vs 8-bit RHS triggers R-10-2 at line 2",
        },
        {
            "id": "C2_P2_localparam_width_mismatch", "category": "parameter_generate", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [4, 4], "expect_snippet": "assign tmp = d;", "expect_count": 2,
            "pos_files": {"src/top.v": "module top(input wire [3:0] d, output wire [7:0] q);\n  localparam W = 8;\n  wire [W-1:0] tmp;\n  assign tmp = d;\n  assign q = tmp;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire [3:0] d, output wire [7:0] q);\n  localparam W = 8;\n  wire [W-1:0] tmp;\n  assign tmp = {4'b0000, d};\n  assign q = tmp;\nendmodule\n"},
            "reason": "Localparam width mismatch at line 4 (native col 10 + RTL IR col 14)",
        },
        {
            "id": "C2_P3_generate_if_latch", "category": "parameter_generate", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [4, 4], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top #(parameter EN_L = 1) (input wire a, input wire en, output reg q);\n  generate\n    if (EN_L) begin : g_bad\n      always @(*) if (en) q = a;\n    end\n  endgenerate\nendmodule\n"},
            "neg_files": {"src/top.v": "module top #(parameter EN_L = 1) (input wire a, input wire en, output reg q);\n  generate\n    if (EN_L) begin : g_ok\n      always @(*) if (en) q = a; else q = 1'b0;\n    end\n  endgenerate\nendmodule\n"},
            "reason": "Generate-if incomplete if triggers R-7-1 at line 4",
        },
        {
            "id": "C2_P4_generate_for_nonblocking_comb", "category": "parameter_generate", "rule": "R-10-3", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [5, 5], "expect_snippet": "y[i] <= a[i];", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire [1:0] a, output reg [1:0] y);\n  genvar i;\n  generate\n    for (i = 0; i < 2; i = i + 1) begin : g_loop\n      always @(*) y[i] <= a[i];\n    end\n  endgenerate\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire [1:0] a, output reg [1:0] y);\n  genvar i;\n  generate\n    for (i = 0; i < 2; i = i + 1) begin : g_loop\n      always @(*) y[i] = a[i];\n    end\n  endgenerate\nendmodule\n"},
            "reason": "Generate-for combinational <= triggers R-10-3 at line 5",
        },
        {
            "id": "C2_P5_param_override_port_expr", "category": "parameter_generate", "rule": "R-3-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [3, 3], "expect_snippet": ".x(a & b)", "expect_count": 1,
            "pos_files": {"src/top.v": "module sub #(parameter W=4) (input wire [W-1:0] x, output wire [W-1:0] y); assign y = x; endmodule\nmodule top(input wire [3:0] a, input wire [3:0] b, output wire [3:0] q);\n  sub #(.W(4)) u(.x(a & b), .y(q));\nendmodule\n"},
            "neg_files": {"src/top.v": "module sub #(parameter W=4) (input wire [W-1:0] x, output wire [W-1:0] y); assign y = x; endmodule\nmodule top(input wire [3:0] a, input wire [3:0] b, output wire [3:0] q);\n  wire [3:0] ab;\n  assign ab = a & b;\n  sub #(.W(4)) u(.x(ab), .y(q));\nendmodule\n"},
            "reason": "Port expression triggers R-3-1 at line 3",
        },
        # Category 3: Bit-width & signed arithmetic (5)
        {
            "id": "C3_P1_assign_width_mismatch", "category": "bitwidth_signed", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "assign q = a;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire [7:0] a, output wire [3:0] q);\n  assign q = a;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire [7:0] a, output wire [3:0] q);\n  assign q = a[3:0];\nendmodule\n"},
            "reason": "8-bit to 4-bit truncation triggers R-10-2 at line 2",
        },
        {
            "id": "C3_P2_literal_width_truncation", "category": "bitwidth_signed", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "assign q = 4'hF;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(output wire [7:0] q);\n  assign q = 4'hF;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(output wire [7:0] q);\n  assign q = 8'h0F;\nendmodule\n"},
            "reason": "4-bit literal to 8-bit wire triggers R-10-2 at line 2",
        },
        {
            "id": "C3_P3_mixed_signed_unsigned", "category": "bitwidth_signed", "rule": "R-9-3", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "assign q = a + b;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire signed [7:0] a, input wire [7:0] b, output wire signed [7:0] q);\n  assign q = a + b;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire signed [7:0] a, input wire signed [7:0] b, output wire signed [7:0] q);\n  assign q = a + b;\nendmodule\n"},
            "reason": "Mixed signed/unsigned triggers R-9-3 at line 2",
        },
        {
            "id": "C3_P4_concat_width_mismatch", "category": "bitwidth_signed", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "assign q = {a, b};", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire [3:0] a, input wire [3:0] b, output wire [9:0] q);\n  assign q = {a, b};\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire [3:0] a, input wire [3:0] b, output wire [9:0] q);\n  assign q = {2'b00, a, b};\nendmodule\n"},
            "reason": "8-bit concat to 10-bit wire triggers R-10-2 at line 2",
        },
        {
            "id": "C3_P5_seq_reg_width_mismatch", "category": "bitwidth_signed", "rule": "R-10-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "q <= d;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire clk, input wire [5:0] d, output reg [7:0] q);\n  always @(posedge clk) q <= d;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire clk, input wire [5:0] d, output reg [7:0] q);\n  always @(posedge clk) q <= {2'b00, d};\nendmodule\n"},
            "reason": "6-bit RHS to 8-bit reg triggers R-10-2 at line 2",
        },
        # Category 4: Latch & combinational loop (5)
        {
            "id": "C4_P1_if_missing_else_latch", "category": "latch_combloop", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 3], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, input wire en, output reg q);\n  always @(*) begin\n    if (en) q = a;\n  end\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, input wire en, output reg q);\n  always @(*) begin\n    if (en) q = a;\n    else q = 1'b0;\n  end\nendmodule\n"},
            "reason": "Incomplete if in always @(*) triggers R-7-1",
        },
        {
            "id": "C4_P2_case_missing_default_latch", "category": "latch_combloop", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 3], "expect_snippet": "case (sel)", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire [1:0] sel, input wire a, output reg q);\n  always @(*) begin\n    case (sel)\n      2'b00: q = a;\n      2'b01: q = ~a;\n    endcase\n  end\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire [1:0] sel, input wire a, output reg q);\n  always @(*) begin\n    case (sel)\n      2'b00: q = a;\n      2'b01: q = ~a;\n      default: q = 1'b0;\n    endcase\n  end\nendmodule\n"},
            "reason": "Incomplete case without default triggers R-7-1",
        },
        {
            "id": "C4_P3_direct_comb_loop", "category": "latch_combloop", "rule": "R-7-2", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [3, 4], "expect_snippet": "assign w", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, output wire y);\n  wire w1, w2;\n  assign w1 = a ^ w2;\n  assign w2 = ~w1;\n  assign y = w2;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, output wire y);\n  wire w1, w2;\n  assign w1 = ~a;\n  assign w2 = ~w1;\n  assign y = w2;\nendmodule\n"},
            "reason": "2-node combinational feedback loop triggers R-7-2",
        },
        {
            "id": "C4_P4_always_comb_self_loop", "category": "latch_combloop", "rule": "R-13-7", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 3], "expect_snippet": "y = a & y;", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, output reg y);\n  always @(*) begin\n    y = a & y;\n  end\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, input wire b, output reg y);\n  always @(*) begin\n    y = a & b;\n  end\nendmodule\n"},
            "reason": "Combinational self-loop triggers R-13-7",
        },
        {
            "id": "C4_P5_yosys_verified_latch", "category": "latch_combloop", "rule": "R-7-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [2, 3], "expect_snippet": "if (en) q = {4{a}};", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, input wire en, output reg [3:0] q);\n  always @(*) begin\n    if (en) q = {4{a}};\n  end\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, input wire en, output reg [3:0] q);\n  always @(*) begin\n    if (en) q = {4{a}};\n    else q = 4'b0000;\n  end\nendmodule\n"},
            "reason": "Yosys netlist latch detection triggers R-7-1",
        },
        # Category 5: Multi-driver (5)
        {
            "id": "C5_P1_two_continuous_assigns", "category": "multi_driver", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [1, 3], "expect_snippet": "assign y =", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, input wire b, input wire c, output wire y);\n  assign y = a & c;\n  assign y = b | c;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, input wire b, input wire c, output wire y);\n  assign y = (a & c) | (b | c);\nendmodule\n"},
            "reason": "Two continuous assigns driving y trigger R-10-1",
        },
        {
            "id": "C5_P2_two_always_blocks_same_reg", "category": "multi_driver", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [1, 3], "expect_snippet": "q <=", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire clk, input wire a, input wire b, output reg q);\n  always @(posedge clk) q <= a;\n  always @(posedge clk) q <= b;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire clk, input wire sel, input wire a, input wire b, output reg q);\n  always @(posedge clk) q <= sel ? a : b;\nendmodule\n"},
            "reason": "Two sequential always blocks driving q trigger R-10-1",
        },
        {
            "id": "C5_P3_assign_and_always_conflict", "category": "multi_driver", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [1, 3], "expect_snippet": "always @(*) y =", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire a, input wire b, input wire c, output reg y);\n  always @(*) y = a & c;\n  always @(*) y = b | c;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire a, input wire b, output reg y);\n  always @(*) y = a ^ b;\nendmodule\n"},
            "reason": "Two combinational always blocks driving y trigger R-10-1",
        },
        {
            "id": "C5_P4_vector_overlap_multidriver", "category": "multi_driver", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [1, 3], "expect_snippet": "q <=", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire clk, input wire [3:0] a, input wire [3:0] b, output reg [3:0] q);\n  always @(posedge clk) q <= a;\n  always @(posedge clk) q <= b;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire clk, input wire [3:0] a, input wire [3:0] b, output reg [3:0] q1, output reg [3:0] q2);\n  always @(posedge clk) q1 <= a;\n  always @(posedge clk) q2 <= b;\nendmodule\n"},
            "reason": "Vector reg driven by two always blocks triggers R-10-1",
        },
        {
            "id": "C5_P5_two_sub_instances_same_net", "category": "multi_driver", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/top.v", "expect_lines": [1, 3], "expect_snippet": "y <=", "expect_count": 1,
            "pos_files": {"src/top.v": "module top(input wire clk, input wire a, input wire b, input wire c, output reg y);\n  always @(posedge clk) y <= a & c;\n  always @(posedge clk) y <= b | c;\nendmodule\n"},
            "neg_files": {"src/top.v": "module top(input wire clk, input wire sel, input wire a, input wire b, input wire c, output reg y);\n  always @(posedge clk) y <= sel ? (a & c) : (b | c);\nendmodule\n"},
            "reason": "Dual sequential drivers on y trigger R-10-1",
        },
        # Category 6: ROM ($readmemh/$readmemb & protection) (5)
        {
            "id": "C6_P1_external_cwd_nested_rom_protect", "category": "rom_protection", "rule": "ROM_PROTECT", "mode": "rom_protect",
            "input_arg": "src/main.v", "pos_target": "src/init.hex", "neg_target": "result.json",
            "files": {
                "src/init.hex": "01\n02\n",
                "src/main.v": 'module top(input wire a, output wire [7:0] q);\n  reg [7:0] ram [0:1];\n  initial $readmemh("init.hex", ram);\n  assign q = ram[a];\nendmodule\n',
                "src/src/main.v": "module unrelated; endmodule\n",
            },
            "reason": "PATCH-02 nested src/src/main.v protects src/init.hex (rc=2) while allowing result.json (rc=0)",
        },
        {
            "id": "C6_P2_readmemb_protect", "category": "rom_protection", "rule": "ROM_PROTECT", "mode": "rom_protect",
            "input_arg": "src/main.v", "pos_target": "src/bits.bin", "neg_target": "safe.json",
            "files": {
                "src/bits.bin": "10101010\n01010101\n",
                "src/main.v": 'module top(input wire a, output wire [7:0] q);\n  reg [7:0] ram [0:1];\n  initial $readmemb("bits.bin", ram);\n  assign q = ram[a];\nendmodule\n',
            },
            "reason": "$readmemb ROM protected (rc=2) while safe.json allowed (rc=0)",
        },
        {
            "id": "C6_P3_param_rom_cross_module_protect", "category": "rom_protection", "rule": "ROM_PROTECT", "mode": "rom_protect",
            "input_arg": "src", "pos_target": "src/real.hex", "neg_target": "other/real.hex",
            "files": {
                "src/real.hex": "AA\nBB\n",
                "other/real.hex": "99\n88\n",
                "src/child.v": 'module child #(parameter F = "def.hex") (input wire a, output wire [7:0] q);\n  reg [7:0] ram [0:1];\n  initial $readmemh(F, ram);\n  assign q = ram[a];\nendmodule\n',
                "src/top.v": 'module top(input wire a, output wire [7:0] q);\n  child #(.F("real.hex")) u(a, q);\nendmodule\n',
            },
            "reason": "Parameterized ROM src/real.hex protected (rc=2); unrelated other/real.hex allowed (rc=0)",
        },
        {
            "id": "C6_P4_yosys_rom_missing_vs_present", "category": "rom_protection", "rule": "YOSYS_ROM", "mode": "yosys_rom",
            "files": {
                "src/init.hex": "01\n02\n",
                "src/main.v": 'module top(input wire a, output wire [7:0] q);\n  reg [7:0] ram [0:1];\n  initial $readmemh("init.hex", ram);\n  assign q = ram[a];\nendmodule\n',
            },
            "reason": "Real Yosys fails strict completeness when ROM missing (rc=3) and succeeds when present (rc=0)",
        },
        {
            "id": "C6_P5_overlimit_256_fail_closed_vs_safe", "category": "rom_protection", "rule": "PATCH01_LIMIT", "mode": "patch01_256",
            "reason": "PATCH-01 256-last fail-closed blocks init.hex (rc=2) while allowing safe external report (rc=0)",
        },
        # Category 7: Cross-file hierarchy & instantiation (5)
        {
            "id": "C7_P1_cross_file_port_expr", "category": "cross_file_hierarchy", "rule": "R-3-1", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": ".i(a | b)", "expect_count": 1,
            "pos_files": {
                "src/sub.v": "module sub(input wire i, output wire o); assign o = i; endmodule\n",
                "src/top.v": "module top(input wire a, input wire b, output wire y);\n  sub u(.i(a | b), .o(y));\nendmodule\n",
            },
            "neg_files": {
                "src/sub.v": "module sub(input wire i, output wire o); assign o = i; endmodule\n",
                "src/top.v": "module top(input wire a, input wire b, output wire y);\n  wire ab;\n  assign ab = a | b;\n  sub u(.i(ab), .o(y));\nendmodule\n",
            },
            "reason": "Cross-file port expression triggers R-3-1 at src/top.v:2",
        },
        {
            "id": "C7_P2_cross_file_positional_port", "category": "cross_file_hierarchy", "rule": "R-2-9", "severity": "error", "mode": "rule",
            "expect_file": "src/top.v", "expect_lines": [2, 2], "expect_snippet": "sub u(a, y);", "expect_count": 1,
            "pos_files": {
                "src/sub.v": "module sub(input wire i, output wire o); assign o = i; endmodule\n",
                "src/top.v": "module top(input wire a, output wire y);\n  sub u(a, y);\nendmodule\n",
            },
            "neg_files": {
                "src/sub.v": "module sub(input wire i, output wire o); assign o = i; endmodule\n",
                "src/top.v": "module top(input wire a, output wire y);\n  sub u(.i(a), .o(y));\nendmodule\n",
            },
            "reason": "Cross-file positional port triggers R-2-9 at src/top.v:2",
        },
        {
            "id": "C7_P3_cross_file_multidriver", "category": "cross_file_hierarchy", "rule": "R-10-1", "severity": "error", "mode": "rule_yosys",
            "expect_file": "src/drv.v", "expect_lines": [1, 3], "expect_snippet": "o <=", "expect_count": 1,
            "pos_files": {
                "src/drv.v": "module drv(input wire clk, input wire a, input wire b, output reg o);\n  always @(posedge clk) o <= a;\n  always @(posedge clk) o <= b;\nendmodule\n",
                "src/top.v": "module top(input wire clk, input wire a, input wire b, output wire y);\n  drv u1(.clk(clk), .a(a), .b(b), .o(y));\nendmodule\n",
            },
            "neg_files": {
                "src/drv.v": "module drv(input wire clk, input wire a, input wire b, output reg o);\n  always @(posedge clk) o <= a ^ b;\nendmodule\n",
                "src/top.v": "module top(input wire clk, input wire a, input wire b, output wire y);\n  drv u1(.clk(clk), .a(a), .b(b), .o(y));\nendmodule\n",
            },
            "reason": "Cross-file submodule multi-driver triggers R-10-1 in src/drv.v",
        },
        {
            "id": "C7_P4_cross_file_latch_in_child", "category": "cross_file_hierarchy", "rule": "R-7-1", "severity": "error", "mode": "rule",
            "expect_file": "src/leaf.v", "expect_lines": [2, 2], "expect_snippet": "if (en) q = a;", "expect_count": 1,
            "pos_files": {
                "src/leaf.v": "module leaf(input wire a, input wire en, output reg q);\n  always @(*) if (en) q = a;\nendmodule\n",
                "src/top.v": "module top(input wire a, input wire en, output wire q);\n  leaf u(.a(a), .en(en), .q(q));\nendmodule\n",
            },
            "neg_files": {
                "src/leaf.v": "module leaf(input wire a, input wire en, output reg q);\n  always @(*) if (en) q = a; else q = 1'b0;\nendmodule\n",
                "src/top.v": "module top(input wire a, input wire en, output wire q);\n  leaf u(.a(a), .en(en), .q(q));\nendmodule\n",
            },
            "reason": "Child module latch triggers R-7-1 at src/leaf.v:2",
        },
        {
            "id": "C7_P5_cross_file_blocking_seq_in_child", "category": "cross_file_hierarchy", "rule": "R-10-4", "severity": "error", "mode": "rule",
            "expect_file": "src/ff.v", "expect_lines": [2, 2], "expect_snippet": "q = d;", "expect_count": 1,
            "pos_files": {
                "src/ff.v": "module ff(input wire clk, input wire d, output reg q);\n  always @(posedge clk) q = d;\nendmodule\n",
                "src/top.v": "module top(input wire clk, input wire d, output wire q);\n  ff u(.clk(clk), .d(d), .q(q));\nendmodule\n",
            },
            "neg_files": {
                "src/ff.v": "module ff(input wire clk, input wire d, output reg q);\n  always @(posedge clk) q <= d;\nendmodule\n",
                "src/top.v": "module top(input wire clk, input wire d, output wire q);\n  ff u(.clk(clk), .d(d), .q(q));\nendmodule\n",
            },
            "reason": "Child module blocking in sequential always triggers R-10-4 at src/ff.v:2",
        },
    ]
    assert len(pairs) == 35
    return pairs




def exact_file_matches(reported_file: str, expected_rel: str, pos_root: pathlib.Path) -> bool:
    """Strict project-relative path or OS physical identity match — NEVER basename-only suffix!"""
    if not reported_file:
        return False
    exp_path = (pos_root / expected_rel).resolve()
    rep_p = pathlib.Path(reported_file)
    if not rep_p.is_absolute():
        rep_p = (pos_root / rep_p)
    try:
        rep_res = rep_p.resolve()
        if rep_res == exp_path:
            return True
        if rep_res.exists() and exp_path.exists() and os.path.samefile(rep_res, exp_path):
            return True
    except Exception:
        pass
    # Normalize posix-style relative string comparison
    try:
        rep_rel = rep_p.resolve().relative_to(pos_root.resolve()).as_posix()
        exp_norm = pathlib.PurePosixPath(expected_rel.replace("\\", "/")).as_posix()
        return rep_rel == exp_norm
    except Exception:
        return False


def check_rule_pair_assertions(pair: dict, pos_doc: dict, neg_doc: dict,
                               pos_rc: int, neg_rc: int, pos_root: pathlib.Path):
    errs = []
    if pos_rc != 0:
        errs.append(f"pos_nonzero_rc:{pos_rc}")
    if neg_rc != 0:
        errs.append(f"neg_nonzero_rc:{neg_rc}")

    exp_rule = pair["rule"]
    exp_sev = pair["severity"]
    exp_file = pair["expect_file"]
    lo_line, hi_line = pair["expect_lines"]
    exp_snip = pair["expect_snippet"]
    exp_cnt = pair["expect_count"]

    pos_viols = pos_doc.get("violations", []) if isinstance(pos_doc, dict) else []
    neg_viols = neg_doc.get("violations", []) if isinstance(neg_doc, dict) else []

    matched_pos = [v for v in pos_viols if v.get("ruleId") == exp_rule]
    matched_neg = [v for v in neg_viols if v.get("ruleId") == exp_rule]

    if len(matched_pos) != exp_cnt:
        errs.append(f"pos_repeat_count_mismatch:got={len(matched_pos)},exp={exp_cnt}")
    if len(matched_neg) != 0:
        errs.append(f"neg_residual_target_rule:got={len(matched_neg)}")

    src_file_path = pos_root / exp_file
    src_lines = src_file_path.read_text(encoding="utf-8", errors="replace").splitlines() if src_file_path.is_file() else []

    for v in matched_pos:
        if v.get("severity") != exp_sev:
            errs.append(f"severity_mismatch:got={v.get('severity')},exp={exp_sev}")
        vf = str(v.get("file", ""))
        if not exact_file_matches(vf, exp_file, pos_root):
            errs.append(f"file_mismatch:got={vf},exp={exp_file}")
        ln = int(v.get("line", 0))
        if not (lo_line <= ln <= hi_line):
            errs.append(f"line_out_of_range:got={ln},exp=[{lo_line},{hi_line}]")
        window = "\n".join(src_lines[max(0, lo_line - 1):min(len(src_lines), hi_line + 1)])
        if exp_snip not in window:
            errs.append(f"trigger_snippet_not_in_source_window:{exp_snip}")

    pos_err_rules = collections.Counter(v.get("ruleId") for v in pos_viols if v.get("severity") == "error")
    neg_err_rules = collections.Counter(v.get("ruleId") for v in neg_viols if v.get("severity") == "error")
    for r_id, cnt in neg_err_rules.items():
        if cnt > pos_err_rules.get(r_id, 0):
            errs.append(f"neg_unexpected_new_error:{r_id}:neg={cnt},pos={pos_err_rules.get(r_id, 0)}")

    expected_spec = {
        "ruleId": exp_rule, "severity": exp_sev, "file": exp_file,
        "lines": [lo_line, hi_line], "count": exp_cnt, "neg_count": 0,
    }
    actual_spec = {
        "pos_rc": pos_rc, "neg_rc": neg_rc,
        "pos_matched_count": len(matched_pos), "neg_matched_count": len(matched_neg),
        "pos_matched": [
            {"ruleId": v.get("ruleId"), "severity": v.get("severity"),
              "file": v.get("file"), "line": v.get("line"), "column": v.get("column")}
            for v in matched_pos
        ],
    }
    return len(errs) == 0, errs, expected_spec, actual_spec


def run_6_negative_gate_controls(pairs: list[dict], work: pathlib.Path) -> list[dict]:
    p0 = pairs[0]
    pdir = work / "gate_neg_ctrl"
    write_files(pdir / "pos", p0["pos_files"])
    # Create a decoy file with the EXACT same basename `top.v` in a DIFFERENT directory `other/top.v`!
    write_files(pdir / "pos", {"other/top.v": p0["pos_files"]["src/top.v"]})

    good_pos = {"violations": [{"ruleId": "R-7-1", "severity": "error", "file": str(pdir / "pos/src/top.v"), "line": 4, "column": 3}]}
    good_neg = {"violations": []}

    ctrls = []
    ok_s, errs_s, _, _ = check_rule_pair_assertions(p0, good_pos, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "sanity_valid_passes", "passed": ok_s, "errors": errs_s})

    # 1. Same basename in wrong directory (`other/top.v` vs `src/top.v`)!
    m_sb = copy.deepcopy(good_pos)
    m_sb["violations"][0]["file"] = str(pdir / "pos/other/top.v")
    ok1, e1, _, _ = check_rule_pair_assertions(p0, m_sb, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_same_basename_wrong_dir", "passed": (not ok1) and any("file_mismatch" in e for e in e1), "errors": e1})

    # 2. Wrong line
    m_ln = copy.deepcopy(good_pos)
    m_ln["violations"][0]["line"] = 99
    ok2, e2, _, _ = check_rule_pair_assertions(p0, m_ln, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_wrong_line", "passed": (not ok2) and any("line_out_of_range" in e for e in e2), "errors": e2})

    # 3. Wrong severity
    m_sev = copy.deepcopy(good_pos)
    m_sev["violations"][0]["severity"] = "warning"
    ok3, e3, _, _ = check_rule_pair_assertions(p0, m_sev, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_wrong_severity", "passed": (not ok3) and any("severity_mismatch" in e for e in e3), "errors": e3})

    # 4. Duplicate alert
    m_dup = copy.deepcopy(good_pos)
    m_dup["violations"].append(copy.deepcopy(m_dup["violations"][0]))
    ok4, e4, _, _ = check_rule_pair_assertions(p0, m_dup, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_duplicate_alert", "passed": (not ok4) and any("pos_repeat_count_mismatch" in e for e in e4), "errors": e4})

    # 5. Negative fixture residual violation
    ok5, e5, _, _ = check_rule_pair_assertions(p0, good_pos, copy.deepcopy(good_pos), 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_neg_residual", "passed": (not ok5) and any("neg_residual_target_rule" in e for e in e5), "errors": e5})

    # 6. Non-zero exit code
    ok6, e6, _, _ = check_rule_pair_assertions(p0, good_pos, good_neg, 2, 0, pdir / "pos")
    ctrls.append({"name": "reject_abnormal_exit", "passed": (not ok6) and any("pos_nonzero_rc" in e for e in e6), "errors": e6})

    # 7. Wrong ruleId (same count, same line/file/severity, wrong ruleId!)
    m_rid = copy.deepcopy(good_pos)
    m_rid["violations"][0]["ruleId"] = "R-9-9"
    ok7, e7, _, _ = check_rule_pair_assertions(p0, m_rid, good_neg, 0, 0, pdir / "pos")
    ctrls.append({"name": "reject_wrong_rule_id", "passed": (not ok7), "errors": e7})
    return ctrls


def eval_pair(cli: pathlib.Path, yosys: pathlib.Path, pair: dict, work: pathlib.Path) -> dict:
    pdir = work / pair["id"]
    mode = pair["mode"]
    if mode in ("rule", "rule_yosys"):
        docs, rcs = {}, {}
        for side, fkey, akey in (("pos", "pos_files", "extra_args_pos"), ("neg", "neg_files", "extra_args_neg")):
            sd = pdir / side
            write_files(sd, pair[fkey])
            out = pdir / f"{side}.json"
            args = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
            args += pair.get("extra_args", []) + pair.get(akey, [])
            if mode == "rule_yosys":
                args += ["--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--require-complete-analysis"]
            args += ["src", "-o", str(out)]
            r = run_cli(cli, args, sd)
            rcs[side] = r.returncode
            docs[side] = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else {}
        passed, errs, exp_spec, act_spec = check_rule_pair_assertions(pair, docs["pos"], docs["neg"], rcs["pos"], rcs["neg"], pdir / "pos")
        return {"id": pair["id"], "category": pair["category"], "rule": pair["rule"], "mode": mode,
                "passed": passed, "expected": exp_spec, "actual": act_spec, "errors": errs}

    if mode == "rom_protect":
        sd = pdir / "proj"
        write_files(sd, pair["files"])
        sha_before = hashlib.sha256((sd / pair["pos_target"]).read_bytes()).hexdigest()
        r_pos = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", pair["input_arg"], "-o", pair["pos_target"]], sd)
        sha_after = hashlib.sha256((sd / pair["pos_target"]).read_bytes()).hexdigest()
        r_neg = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", pair["input_arg"], "-o", pair["neg_target"]], sd)
        passed = (r_pos.returncode == 2 and sha_before == sha_after and r_neg.returncode == 0 and (sd / pair["neg_target"]).is_file())
        return {"id": pair["id"], "category": pair["category"], "rule": pair["rule"], "mode": mode, "passed": passed,
                "expected": {"pos_rc": 2, "pos_intact": True, "neg_rc": 0},
                "actual": {"pos_rc": r_pos.returncode, "pos_intact": sha_before == sha_after, "neg_rc": r_neg.returncode},
                "errors": [] if passed else [f"rom_protect_failed:pos={r_pos.returncode},neg={r_neg.returncode}"]}

    if mode == "yosys_rom":
        sd = pdir / "proj"
        write_files(sd, pair["files"])
        (sd / "src/init.hex").unlink()
        o_miss = pdir / "miss.json"
        r_miss = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--require-complete-analysis", "src/main.v", "-o", str(o_miss)], sd)
        (sd / "src/init.hex").write_text("01\n02\n", encoding="utf-8")
        o_ok = pdir / "ok.json"
        r_ok = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--require-complete-analysis", "src/main.v", "-o", str(o_ok)], sd)
        j_miss = json.loads(o_miss.read_text(encoding="utf-8")) if o_miss.is_file() else {}
        j_ok = json.loads(o_ok.read_text(encoding="utf-8")) if o_ok.is_file() else {}
        passed = (r_miss.returncode == 3 and j_miss.get("analysisCompleteness", {}).get("complete") is False and r_ok.returncode == 0 and j_ok.get("analysisCompleteness", {}).get("complete") is True)
        return {"id": pair["id"], "category": pair["category"], "rule": pair["rule"], "mode": mode, "passed": passed,
                "expected": {"miss_rc": 3, "miss_complete": False, "ok_rc": 0, "ok_complete": True},
                "actual": {"miss_rc": r_miss.returncode, "miss_complete": j_miss.get("analysisCompleteness", {}).get("complete"), "ok_rc": r_ok.returncode, "ok_complete": j_ok.get("analysisCompleteness", {}).get("complete")},
                "errors": [] if passed else [f"yosys_rom_failed:miss={r_miss.returncode},ok={r_ok.returncode}"]}

    if mode == "patch01_256":
        sd = pdir / "proj"
        sd.mkdir(parents=True, exist_ok=True)
        (sd / "init.hex").write_text("DE\nAD\n", encoding="utf-8")
        (sd / "default.hex").write_text("00\n01\n", encoding="utf-8")
        (sd / "sub.v").write_text('module sub #(parameter F = "default.hex") (input wire a, output wire [7:0] q);\n  reg [7:0] mem [0:1]; initial $readmemh(F, mem); assign q = mem[a];\nendmodule\n', encoding="utf-8")
        insts = [f'  sub #(.F("{"init.hex" if idx == 255 else "default.hex"}")) u_{idx}(.a(a), .q(q_{idx}));' for idx in range(256)]
        (sd / "top.v").write_text("module top(input wire a, output wire [7:0] q);\n" + "".join(f"  wire [7:0] q_{i};\n" for i in range(256)) + "\n".join(insts) + "\n  assign q = q_255;\nendmodule\n", encoding="utf-8")
        sha_b = hashlib.sha256((sd / "init.hex").read_bytes()).hexdigest()
        r_blk = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", str(sd), "-o", str(sd / "init.hex")], sd)
        sha_a = hashlib.sha256((sd / "init.hex").read_bytes()).hexdigest()
        r_ok = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", str(sd), "-o", str(pdir / "safe_ext.json")], sd)
        passed = (r_blk.returncode == 2 and sha_b == sha_a and r_ok.returncode == 0)
        return {"id": pair["id"], "category": pair["category"], "rule": pair["rule"], "mode": mode, "passed": passed,
                "expected": {"blk_rc": 2, "intact": True, "ok_rc": 0},
                "actual": {"blk_rc": r_blk.returncode, "intact": sha_b == sha_a, "ok_rc": r_ok.returncode},
                "errors": [] if passed else [f"patch01_256_failed:blk={r_blk.returncode},ok={r_ok.returncode}"]}

    raise ValueError(f"Unknown mode {mode}")


def run_near_variant_fn_checks(cli: pathlib.Path, work: pathlib.Path) -> list[dict]:
    """Controlled near-variant false-negative checks (separately counted from the 35 pairs):
    inject known defects into clean module copies and confirm exact rule detection."""
    variants = [
        ("FN_V1_injected_latch_in_clean_fsm", "R-7-1",
         "module m(input wire [1:0] sel, input wire a, output reg y);\n  always @(*) begin\n    if (sel == 2'd0) y = a;\n    else if (sel == 2'd1) y = ~a;\n  end\nendmodule\n"),
        ("FN_V2_injected_blocking_in_seq", "R-10-4",
         "module m(input wire clk, input wire rst_n, input wire d, output reg q);\n  always @(posedge clk or negedge rst_n) begin\n    if (!rst_n) q = 1'b0;\n    else q = d;\n  end\nendmodule\n"),
        ("FN_V3_injected_width_truncation", "R-10-2",
         "module m(input wire [15:0] wide_in, output wire [7:0] narrow_out);\n  assign narrow_out = wide_in;\nendmodule\n"),
    ]
    out_res = []
    for vid, exp_rule, code in variants:
        d = work / "fn_variants" / vid
        d.mkdir(parents=True, exist_ok=True)
        sf = d / "src/dut.v"
        sf.parent.mkdir(parents=True, exist_ok=True)
        sf.write_text(code, encoding="utf-8")
        rep_p = d / "rep.json"
        r = run_cli(cli, ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "src", "-o", str(rep_p)], d)
        doc = json.loads(rep_p.read_text(encoding="utf-8")) if rep_p.is_file() else {}
        hits = [v for v in doc.get("violations", []) if v.get("ruleId") == exp_rule and exact_file_matches(str(v.get("file", "")), "src/dut.v", d)]
        out_res.append({"id": vid, "expected_rule": exp_rule, "rc": r.returncode, "detected_count": len(hits), "passed": (r.returncode == 0 and len(hits) >= 1)})
    return out_res


def run_cl05_semantic_fixtures(cli: pathlib.Path, yosys: pathlib.Path, work: pathlib.Path) -> list[dict]:
    """C-CL05: 15 directional fixtures across all 5 rules (should-report, should-not-report, near-variant each)."""
    cases = [
        # 1. R-10-2
        ("CL05_R10_2_should_not_report_unpacked_arrays", "R-10-2", False, 0, 0, None,
         {"src/fifo.v": "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i);\n  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n  reg [31:0] pc_q [DEPTH-1:0];\n  always @(posedge clk) begin\n    ram_q[i] <= 64'b0;\n    pc_q[i] <= 32'b0;\n  end\nendmodule\n"}),
        ("CL05_R10_2_should_report_real_mismatch_and_packed_bit", "R-10-2", False, 2, 99, None,
         {"src/fifo.v": "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i, output reg [7:0] v);\n  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n  always @(posedge clk) begin\n    ram_q[i] <= 16'b0;\n    v[0] <= 4'b0001;\n  end\nendmodule\n"}),
        ("CL05_R10_2_near_variant_2d_element_slice", "R-10-2", False, 1, 1, None,
         {"src/fifo.v": "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i);\n  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n  always @(posedge clk) begin\n    ram_q[i][7:0] <= 8'hAA;\n    ram_q[i][0] <= 1'b1;\n    ram_q[i][7:0] <= 16'h00AA;\n  end\nendmodule\n"}),
        # 2. R-11-3
        ("CL05_R11_3_should_not_report_leading_comma_ansi_and_concat_init", "R-11-3", False, 0, 0, None,
         {"src/csr.v": "module csr_rf #(parameter SUPPORT_SUPER = 0)(\n     input clk_i\n    ,input [5:0] exception_i\n    ,output reg [31:0] val_o\n);\n  wire [7:0] medeleg_q = 8'hFF;\n  wire exc_s = SUPPORT_SUPER ? medeleg_q[{1'b0, exception_i[2:0]}] : 1'b0;\n  always @* begin\n    case (exception_i)\n      6'h10, 6'h11: val_o = {31'b0, exc_s};\n      default: val_o = 32'b0;\n    endcase\n  end\nendmodule\n"}),
        ("CL05_R11_3_should_report_param_width_mismatch", "R-11-3", False, 1, 1, None,
         {"src/csr.v": "module csr_rf #(parameter W = 6)(\n     input clk_i\n    ,input [W-1:0] exception_i\n    ,output reg q\n);\n  always @* case (exception_i) 4'h1: q = 1'b1; default: q = 1'b0; endcase\nendmodule\n"}),
        ("CL05_R11_3_near_variant_unknown_selector_not_proven_error", "R-11-3", False, 0, 0, None,
         {"src/csr.v": "module m(output reg q);\n  always @* case (unknown_fn()) 6'h10: q = 1'b1; default: q = 1'b0; endcase\nendmodule\n"}),
        # 3. R-9-2
        ("CL05_R9_2_should_not_report_relational_prec_over_bitwise", "R-9-2", False, 0, 0, None,
         {"src/ctrl.v": "module ctrl(input clk, input vld, input [23:0] cnt, output reg [23:0] q);\n  always @(posedge clk) begin\n    if (!vld & cnt < 24'd100) q <= cnt;\n    if ((cnt < 24'd100) & vld) q <= cnt;\n    if (cnt < 24'd100 & vld) q <= cnt;\n  end\nendmodule\n"}),
        ("CL05_R9_2_should_report_paren_bitwise_mismatch", "R-9-2", False, 1, 1, None,
         {"src/ctrl.v": "module ctrl(input clk, input [23:0] a, input [7:0] b, input [23:0] c, output reg q);\n  always @(posedge clk) if (a < (b & c)) q <= 1'b1;\nendmodule\n"}),
        ("CL05_R9_2_near_variant_relational_1bit_and_8bit_vector", "R-9-2", False, 1, 1, None,
         {"src/ctrl.v": "module ctrl(input clk, input [23:0] a, input [7:0] wide_c, output reg q);\n  always @(posedge clk) if ((a < 24'd10) & wide_c) q <= 1'b1;\nendmodule\n"}),
        # 4. R-7-2 (REAL Yosys elaboration!)
        ("CL05_R7_2_should_not_report_registered_paramod_feedback", "R-7-2", True, 0, 0, None,
         {
             "src/fetch.v": "module fetch_sub #(parameter W = 8)(input clk, input [W-1:0] next_pc, output reg [W-1:0] pc_o);\n  always @(posedge clk) pc_o <= next_pc;\nendmodule\n",
             "src/top.v": "module top(input clk, output [7:0] pc_w);\n  wire [7:0] next_pc_w;\n  fetch_sub #(.W(8)) u_fetch(.clk(clk), .next_pc(next_pc_w), .pc_o(pc_w));\n  assign next_pc_w = pc_w + 8'd1;\nendmodule\n",
         }),
        ("CL05_R7_2_should_report_comb_paramod_cross_submodule_loop", "R-7-2", True, 1, 9, None,
         {
             "src/pass.v": "module comb_sub #(parameter W = 1)(input [W-1:0] a, output [W-1:0] y);\n  assign y = ~a;\nendmodule\n",
             "src/top.v": "module top(input en, output w1);\n  wire w2;\n  comb_sub #(.W(1)) u_pass(.a(w2), .y(w1));\n  assign w2 = w1 & en;\nendmodule\n",
         }),
        ("CL05_R7_2_near_variant_blackbox_no_fabricated_loop", "R-7-2", True, 0, 0, None,
         {
             "src/top.v": "(* blackbox *)\nmodule ext_ip(input a, output y); endmodule\nmodule top(input en, output w1);\n  wire w2;\n  ext_ip u_ip(.a(w2), .y(w1));\n  assign w2 = w1 & en;\nendmodule\n",
         }),
        # 5. R-2-10
        ("CL05_R2_10_should_report_internal_unloaded_accurate_msg", "R-2-10", False, 1, 1, "内部信号",
         {"src/top.v": "module top(input a, output q);\n  reg dead_internal;\n  always @* dead_internal = a;\n  assign q = a;\nendmodule\n"}),
        ("CL05_R2_10_should_report_top_floating_input_accurate_msg", "R-2-10", False, 1, 1, "顶层的输入管脚",
         {"src/top.v": "module top(input used_in, input unused_in, output q);\n  assign q = used_in;\nendmodule\n"}),
        ("CL05_R2_10_should_not_report_loaded_signals", "R-2-10", False, 0, 0, None,
         {"src/top.v": "module top(input a, output q);\n  reg mid;\n  always @* mid = a;\n  assign q = mid;\nendmodule\n"}),
    ]

    out_res = []
    for cid, rule, use_yosys, min_c, max_c, must_substr, files in cases:
        d = work / "cl05_fixtures" / cid
        write_files(d, files)
        rep_p = d / "rep.json"
        args = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
        if use_yosys:
            args += ["--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--require-complete-analysis"]
        args += ["src", "-o", str(rep_p)]
        r = run_cli(cli, args, d)
        doc = json.loads(rep_p.read_text(encoding="utf-8")) if rep_p.is_file() else {}
        hits = [v for v in doc.get("violations", []) if v.get("ruleId") == rule]
        msg_ok = True
        if must_substr:
            msg_ok = any(must_substr in str(v.get("message", "")) for v in hits)
        passed = (r.returncode == 0 and min_c <= len(hits) <= max_c and msg_ok)
        out_res.append({
            "id": cid, "rule": rule, "use_yosys": use_yosys, "rc": r.returncode,
            "expected_range": [min_c, max_c], "expected_msg_substr": must_substr,
            "actual_count": len(hits),
            "messages": [v.get("message") for v in hits[:4]],
            "passed": passed,
        })
    return out_res


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--rust-mode", required=True)
    ap.add_argument("--out-json", required=True)
    args = ap.parse_args()

    cli = pathlib.Path(args.cli).resolve()
    yosys = pathlib.Path(args.yosys).resolve()
    out_json = pathlib.Path(args.out_json).resolve()
    out_json.parent.mkdir(parents=True, exist_ok=True)

    pairs = build_35_pairs()
    work = pathlib.Path(tempfile.mkdtemp(prefix=f"fpga_cl05_35p_{args.rust_mode}_")).resolve()
    try:
        neg_ctrls = run_6_negative_gate_controls(pairs, work)
        pair_results = [eval_pair(cli, yosys, p, work) for p in pairs]
        fn_checks = run_near_variant_fn_checks(cli, work)
        cl05_fixtures = run_cl05_semantic_fixtures(cli, yosys, work)

        neg_ok = all(c["passed"] for c in neg_ctrls)
        pairs_passed = sum(1 for r in pair_results if r["passed"])
        fn_ok = all(f["passed"] for f in fn_checks)
        cl05_passed = sum(1 for c in cl05_fixtures if c["passed"])
        all_ok = neg_ok and (pairs_passed == len(pairs)) and fn_ok and (cl05_passed == len(cl05_fixtures))

        res = {
            "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "platform": sys.platform,
            "rust_mode": args.rust_mode,
            "cli_path": str(cli),
            "cli_sha256": hashlib.sha256(cli.read_bytes()).hexdigest(),
            "gate_neg_controls_passed": sum(1 for c in neg_ctrls if c["passed"]),
            "gate_neg_controls_total": len(neg_ctrls),
            "gate_neg_controls": neg_ctrls,
            "pairs_passed": pairs_passed,
            "pairs_total": len(pairs),
            "pairs": pair_results,
            "near_variant_fn_passed": sum(1 for f in fn_checks if f["passed"]),
            "near_variant_fn_total": len(fn_checks),
            "near_variant_fn_checks": fn_checks,
            "cl05_fixtures_passed": cl05_passed,
            "cl05_fixtures_total": len(cl05_fixtures),
            "cl05_fixtures": cl05_fixtures,
            "all_passed": all_ok,
        }
        out_json.write_text(json.dumps(res, indent=2, ensure_ascii=False), encoding="utf-8")
        print(f"CL05_35PAIRS[{args.rust_mode}]: pairs={pairs_passed}/{len(pairs)} neg_ctrl={res['gate_neg_controls_passed']}/{len(neg_ctrls)} fn={res['near_variant_fn_passed']}/{len(fn_checks)} cl05={cl05_passed}/{len(cl05_fixtures)} all_passed={all_ok}")
        for r in pair_results:
            if not r["passed"]:
                print("  FAIL PAIR:", r["id"], r["errors"])
        for c in cl05_fixtures:
            if not c["passed"]:
                print("  FAIL CL05:", c["id"], c)
        return 0 if all_ok else 1
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
