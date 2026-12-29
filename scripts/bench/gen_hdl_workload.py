#!/usr/bin/env python3
"""Fixed-seed desensitized tiered HDL workload generator for FPGAAnalyzer M0-R+ benchmarks.

Frozen Generator Version: 1.1.0 (frozen default: bench_top_v does NOT pass SEED_OFFSET to clusters).
Also provides an explicit `--compat-mode legacy_v1_0_0_reconstruct` mode STRICTLY for
isolated historical fingerprint verification ("依据旧指纹重建"), never mixed with frozen v1.1.0.

Safety (M0-R03):
- NEVER deletes or overwrites an existing non-empty directory.
- Refuses protected roots (home, repository, m0_deliverables, real inputs, ancestors) and symlinks/junctions.
- Writes `.fpga_m0_sandbox_owner` marker and full `manifest.json` (version, script SHA-256, command, file list).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import random
import sys

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from path_safety import OWNER_MARKER_FILE, SandboxSafetyError, create_owned_sandbox_dir

FROZEN_GENERATOR_VERSION = "1.1.0"
LEGACY_RECONSTRUCT_VERSION = "1.0.0-reconstruct"


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def make_verilog_header(path: pathlib.Path, nested_name: str | None, idx: int) -> None:
    lines = [
        f"// Auto-generated desensitized header {idx}",
        f"`ifndef BENCH_HDR_{idx}_VH",
        f"`define BENCH_HDR_{idx}_VH",
    ]
    if nested_name:
        lines.append(f'`include "{nested_name}"')
    lines.extend([
        f"localparam integer BENCH_DATA_W_{idx} = 32;",
        f"localparam [63:0] BENCH_MASK_{idx} = 64'hA5A5_5A5A_{(idx * 17 + 3) & 0xFFFF:04X}_{(idx * 31 + 7) & 0xFFFF:04X};",
        "`endif",
    ])
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def make_verilog_leaf(mod_name: str, stmts: int, with_violations: bool, rng: random.Random,
                      include_hdr: str | None, wide_expr: bool) -> str:
    lines: list[str] = []
    if not with_violations:
        lines.extend([
            "// Company: Benchmark",
            "// Engineer: Generator",
            "// Module Name: " + mod_name,
            "// Description: Desensitized synthetic RTL leaf module",
        ])
    lines.extend([
        f"module {mod_name} #(",
        "    parameter integer WIDTH = 16,",
        f"    parameter integer SEED_OFFSET = {rng.randint(1, 255)}",
        ") (",
        "    input  wire             clk,",
        "    input  wire             rst_n,",
        "    input  wire             en,",
        "    input  wire [WIDTH-1:0] din,",
        "    output reg  [WIDTH-1:0] dout",
        ");",
    ])
    if include_hdr:
        lines.append(f'    `include "{include_hdr}"')
    lines.append("    reg [WIDTH-1:0] pipe_0;")
    lines.append("    reg [WIDTH-1:0] pipe_1;")
    lines.append("    reg [WIDTH-1:0] acc;")
    lines.append("    wire [WIDTH-1:0] comb_mix;")
    if wide_expr:
        lines.append("    localparam [127:0] WIDE_K0 = 128'h0123_4567_89AB_CDEF_FEDC_BA98_7654_3210;")
        lines.append("    localparam [127:0] WIDE_K1 = (WIDE_K0 ^ (128'd1 << 63)) + 128'd19;")
        lines.append("    assign comb_mix = din ^ pipe_0 ^ WIDE_K1[WIDTH-1:0];")
    else:
        lines.append("    assign comb_mix = din ^ pipe_0;")

    n_wires = max(2, stmts // 3)
    for k in range(n_wires):
        prev = "comb_mix" if k == 0 else f"stg_{k - 1}"
        mask = rng.randint(1, 65535)
        lines.append(f"    wire [WIDTH-1:0] stg_{k} = {prev} ^ ({prev} >> {(k % 3) + 1}) ^ {mask % 255};")
    last_wire = f"stg_{n_wires - 1}"

    lines.extend([
        "    always @(posedge clk or negedge rst_n) begin",
        "        if (!rst_n) begin",
        "            pipe_0 <= {WIDTH{1'b0}};",
        "            pipe_1 <= {WIDTH{1'b0}};",
        "            acc    <= {WIDTH{1'b0}};",
        "            dout   <= {WIDTH{1'b0}};",
        "        end else if (en) begin",
        f"            pipe_0 <= {last_wire};",
        "            pipe_1 <= pipe_0 ^ din;",
        "            acc    <= acc + pipe_1;",
        "            dout   <= acc ^ pipe_0;",
        "        end",
        "    end",
    ])
    if with_violations:
        lines.extend([
            "    reg [WIDTH-1:0] dbg_latch;",
            "    always @(*) begin",
            "        if (en) dbg_latch = pipe_0;",
            "    end",
        ])
    lines.append("endmodule")
    return "\n".join(lines) + "\n"


def make_verilog_cluster(cluster_name: str, child_names: list[str], with_violations: bool,
                         pass_seed_offset: bool = True) -> str:
    lines: list[str] = []
    if not with_violations:
        lines.extend([
            "// Company: Benchmark",
            "// Engineer: Generator",
            f"// Module Name: {cluster_name}",
            "// Description: Hierarchical cluster wrapper",
        ])
    lines.extend([
        f"module {cluster_name} #(",
        "    parameter integer WIDTH = 16",
        ") (",
        "    input  wire             clk,",
        "    input  wire             rst_n,",
        "    input  wire             en,",
        "    input  wire [WIDTH-1:0] din,",
        "    output wire [WIDTH-1:0] dout",
        ");",
    ])
    for i in range(len(child_names)):
        lines.append(f"    wire [WIDTH-1:0] w_{i};")
    for i, cname in enumerate(child_names):
        in_sig = "din" if i == 0 else f"w_{i - 1}"
        param_str = f"#(.WIDTH(WIDTH), .SEED_OFFSET({(i * 13 + 5) % 251 + 1}))" if pass_seed_offset else "#(.WIDTH(WIDTH))"
        lines.extend([
            f"    {cname} {param_str} u_{i} (",
            "        .clk(clk),",
            "        .rst_n(rst_n),",
            "        .en(en),",
            f"        .din({in_sig}),",
            f"        .dout(w_{i})",
            "    );",
        ])
    lines.append(f"    assign dout = w_{len(child_names) - 1};")
    lines.append("endmodule")
    return "\n".join(lines) + "\n"


def make_vhdl_leaf(ent_name: str, stmts: int, with_violations: bool, rng: random.Random) -> str:
    _ = rng
    lines = [
        "library ieee;",
        "use ieee.std_logic_1164.all;",
        "use ieee.numeric_std.all;",
        f"entity {ent_name} is",
        "    generic (WIDTH : positive := 16);",
        "    port (",
        "        clk   : in  std_logic;",
        "        rst_n : in  std_logic;",
        "        en    : in  std_logic;",
        "        din   : in  std_logic_vector(WIDTH-1 downto 0);",
        "        dout  : out std_logic_vector(WIDTH-1 downto 0)",
        "    );",
        f"end entity {ent_name};",
        f"architecture rtl of {ent_name} is",
        "    signal pipe_0 : std_logic_vector(WIDTH-1 downto 0) := (others => '0');",
        "    signal acc    : unsigned(WIDTH-1 downto 0) := (others => '0');",
    ]
    n_sigs = max(2, stmts // 3)
    for k in range(n_sigs):
        lines.append(f"    signal stg_{k} : std_logic_vector(WIDTH-1 downto 0);")
    lines.append("begin")
    for k in range(n_sigs):
        prev = "din" if k == 0 else f"stg_{k - 1}"
        lines.append(f"    stg_{k} <= {prev} xor pipe_0;")
    lines.extend([
        "    p_seq : process(clk, rst_n)",
        "    begin",
        "        if rst_n = '0' then",
        "            pipe_0 <= (others => '0');",
        "            acc    <= (others => '0');",
        "        elsif rising_edge(clk) then",
        "            if en = '1' then",
        f"                pipe_0 <= stg_{n_sigs - 1};",
        "                acc    <= acc + unsigned(pipe_0);",
        "            end if;",
        "        end if;",
        "    end process p_seq;",
        "    dout <= std_logic_vector(acc);",
    ])
    if with_violations:
        lines.extend([
            "    p_comb : process(en, pipe_0)",
            "        variable tmp : std_logic_vector(WIDTH-1 downto 0);",
            "    begin",
            "        if en = '1' then",
            "            tmp := pipe_0;",
            "        end if;",
            "    end process p_comb;",
        ])
    lines.append("end architecture rtl;")
    return "\n".join(lines) + "\n"


def make_vhdl_top(top_name: str, child_names: list[str]) -> str:
    lines = [
        "library ieee;",
        "use ieee.std_logic_1164.all;",
        f"entity {top_name} is",
        "    generic (WIDTH : positive := 16);",
        "    port (",
        "        clk   : in  std_logic;",
        "        rst_n : in  std_logic;",
        "        en    : in  std_logic;",
        "        din   : in  std_logic_vector(WIDTH-1 downto 0);",
        "        dout  : out std_logic_vector(WIDTH-1 downto 0)",
        "    );",
        f"end entity {top_name};",
        f"architecture rtl of {top_name} is",
    ]
    for i in range(len(child_names)):
        lines.append(f"    signal w_{i} : std_logic_vector(WIDTH-1 downto 0);")
    lines.append("begin")
    for i, cname in enumerate(child_names):
        in_sig = "din" if i == 0 else f"w_{i - 1}"
        lines.extend([
            f"    u_{i} : entity work.{cname}",
            "        generic map (WIDTH => WIDTH)",
            "        port map (",
            "            clk   => clk,",
            "            rst_n => rst_n,",
            "            en    => en,",
            f"            din   => {in_sig},",
            f"            dout  => w_{i}",
            "        );",
        ])
    lines.append(f"    dout <= w_{len(child_names) - 1};")
    lines.append("end architecture rtl;")
    return "\n".join(lines) + "\n"


def generate_workload(out_dir: pathlib.Path, target_lines: int, lang: str,
                      layout: str, with_violations: bool, seed: int,
                      compat_mode: str = "frozen_v1_1_0",
                      same_dir_headers: bool = False,
                      cli_command: list[str] | None = None) -> dict:
    # M0-R03: refuse existing non-empty directories, protected roots, and symlinks/junctions!
    owner_token = create_owned_sandbox_dir(out_dir)

    inc_dir = out_dir / "include"
    src_dir = out_dir / "src"
    inc_dir.mkdir()
    src_dir.mkdir()

    rng = random.Random(seed)
    make_verilog_header(inc_dir / "bench_base.vh", None, 0)
    make_verilog_header(inc_dir / "bench_common.vh", "bench_base.vh", 1)
    if same_dir_headers:
        make_verilog_header(src_dir / "bench_base.vh", None, 0)
        make_verilog_header(src_dir / "bench_common.vh", "bench_base.vh", 1)

    if layout == "few":
        leaves_per_file = 20
        stmts_per_leaf = 450
    else:
        leaves_per_file = 1
        stmts_per_leaf = 180

    v_target = target_lines if lang == "verilog" else (target_lines // 2 if lang == "mixed" else 0)
    vhdl_target = target_lines if lang == "vhdl" else (target_lines - v_target if lang == "mixed" else 0)

    total_modules = 0
    total_instances = 0
    hdl_files: list[pathlib.Path] = []
    pass_seed_on_top = (compat_mode == "legacy_v1_0_0_reconstruct")

    if v_target > 0:
        leaf_names: list[str] = []
        v_lines = 0
        leaf_idx = 0
        file_idx = 0
        while v_lines < int(v_target * 0.90):
            chunk_code: list[str] = []
            for _ in range(leaves_per_file):
                if v_lines >= int(v_target * 0.92):
                    break
                mname = f"leaf_v_{leaf_idx:05d}"
                use_hdr = "bench_common.vh" if (leaf_idx < 40 and leaf_idx % 4 == 0) else None
                code = make_verilog_leaf(mname, stmts_per_leaf, with_violations and (leaf_idx % 10 == 0),
                                         rng, use_hdr, wide_expr=(leaf_idx % 5 == 0))
                chunk_code.append(code)
                leaf_names.append(mname)
                v_lines += code.count("\n")
                leaf_idx += 1
                total_modules += 1
            fp = src_dir / f"v_unit_{file_idx:04d}.v"
            fp.write_text("\n".join(chunk_code), encoding="utf-8")
            hdl_files.append(fp)
            file_idx += 1

        cluster_names: list[str] = []
        for ci in range(0, len(leaf_names), 16):
            group = leaf_names[ci:ci + 16]
            cname = f"cluster_v_{len(cluster_names):04d}"
            ccode = make_verilog_cluster(cname, group, with_violations=False, pass_seed_offset=True)
            fp = src_dir / f"{cname}.v"
            fp.write_text(ccode, encoding="utf-8")
            hdl_files.append(fp)
            cluster_names.append(cname)
            total_modules += 1
            total_instances += len(group)
            v_lines += ccode.count("\n")

        top_code = make_verilog_cluster("bench_top_v", cluster_names, with_violations=False,
                                        pass_seed_offset=pass_seed_on_top)
        top_fp = src_dir / "bench_top_v.v"
        top_fp.write_text(top_code, encoding="utf-8")
        hdl_files.append(top_fp)
        total_modules += 1
        total_instances += len(cluster_names)

    if vhdl_target > 0:
        vhdl_leaves: list[str] = []
        h_lines = 0
        idx = 0
        file_idx = 0
        while h_lines < int(vhdl_target * 0.90):
            chunk_code = []
            for _ in range(leaves_per_file):
                if h_lines >= int(vhdl_target * 0.92):
                    break
                ename = f"leaf_vhdl_{idx:05d}"
                code = make_vhdl_leaf(ename, stmts_per_leaf, with_violations and (idx % 10 == 0), rng)
                chunk_code.append(code)
                vhdl_leaves.append(ename)
                h_lines += code.count("\n")
                idx += 1
                total_modules += 1
            fp = src_dir / f"vhdl_unit_{file_idx:04d}.vhd"
            fp.write_text("\n".join(chunk_code), encoding="utf-8")
            hdl_files.append(fp)
            file_idx += 1

        v_clusters: list[str] = []
        for ci in range(0, len(vhdl_leaves), 16):
            group = vhdl_leaves[ci:ci + 16]
            cname = f"cluster_vhdl_{len(v_clusters):04d}"
            ccode = make_vhdl_top(cname, group)
            fp = src_dir / f"{cname}.vhd"
            fp.write_text(ccode, encoding="utf-8")
            hdl_files.append(fp)
            v_clusters.append(cname)
            total_modules += 1
            total_instances += len(group)

        top_code = make_vhdl_top("bench_top_vhdl", v_clusters)
        top_fp = src_dir / "bench_top_vhdl.vhd"
        top_fp.write_text(top_code, encoding="utf-8")
        hdl_files.append(top_fp)
        total_modules += 1
        total_instances += len(v_clusters)

    # Compute exact deterministic dataset SHA-256 over generated HDL/header content
    # (explicitly excluding the per-run `.fpga_m0_sandbox_owner` marker and `manifest.json`
    # so two independent empty-dir runs produce bit-for-bit identical dataset_sha256!)
    h = hashlib.sha256()
    raw_lines = 0
    code_lines = 0
    content_files = sorted(
        p for p in out_dir.rglob("*")
        if p.is_file() and p.name not in (OWNER_MARKER_FILE, "manifest.json")
    )
    rel_file_list: list[str] = []
    for p in content_files:
        rel = p.relative_to(out_dir).as_posix()
        rel_file_list.append(rel)
        data = p.read_bytes()
        h.update(rel.encode("utf-8") + b"\0" + data + b"\0")
        for ln in data.decode("utf-8", errors="ignore").splitlines():
            raw_lines += 1
            s = ln.strip()
            if s and not s.startswith("//") and not s.startswith("--"):
                code_lines += 1

    manifest = {
        "generator_version": LEGACY_RECONSTRUCT_VERSION if pass_seed_on_top else FROZEN_GENERATOR_VERSION,
        "generator_mode": "legacy_v1_0_0_reconstruct (依据旧指纹重建)" if pass_seed_on_top else "frozen_v1_1_0",
        "script_sha256": sha256_file(pathlib.Path(__file__).resolve()),
        "seed": seed,
        "language": lang,
        "layout": layout,
        "violation_injection_mode": "injected_known_violations" if with_violations else "no_intentional_violation_injected",
        "with_violations": with_violations,
        "same_dir_headers": same_dir_headers,
        "target_lines": target_lines,
        "actual_raw_lines": raw_lines,
        "actual_effective_code_lines": code_lines,
        "hdl_file_count": len(hdl_files),
        "content_file_count": len(content_files),
        "reachable_modules": total_modules,
        "instances": total_instances,
        "include_dir": str(inc_dir),
        "src_dir": str(src_dir),
        "input_order": sorted(p.relative_to(out_dir).as_posix() for p in hdl_files),
        "file_list": rel_file_list,
        "dataset_sha256": h.hexdigest(),
        "owner_token": owner_token,
        "command": cli_command or [],
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    return manifest


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate fixed-seed desensitized HDL benchmark workloads (M0-R01/R03).")
    ap.add_argument("--out-dir", required=True, help="Fresh non-existing or empty output directory")
    ap.add_argument("--lines", type=int, default=10000, help="Target lines (10000, 100000, 500000, 1000000)")
    ap.add_argument("--lang", choices=["verilog", "vhdl", "mixed"], default="verilog")
    ap.add_argument("--layout", choices=["many", "few"], default="many")
    ap.add_argument("--clean", action="store_true",
                    help="Do not inject intentional latch/header violations (未主动注入指定违规对照)")
    ap.add_argument("--seed", type=int, default=20261211)
    ap.add_argument("--compat-mode", choices=["frozen_v1_1_0", "legacy_v1_0_0_reconstruct"],
                    default="frozen_v1_1_0",
                    help="Use 'legacy_v1_0_0_reconstruct' ONLY in throwaway dirs to verify historical M0 fingerprints")
    ap.add_argument("--same-dir-headers", action="store_true",
                    help="Also place headers inside src/ for independent same-dir-header Yosys control sample")
    args = ap.parse_args()

    try:
        manifest = generate_workload(
            pathlib.Path(args.out_dir),
            args.lines,
            args.lang,
            args.layout,
            with_violations=not args.clean,
            seed=args.seed,
            compat_mode=args.compat_mode,
            same_dir_headers=args.same_dir_headers,
            cli_command=sys.argv,
        )
    except SandboxSafetyError as exc:
        print(f"[SAFETY REJECTED] {exc}", file=sys.stderr)
        return 3

    print(json.dumps(manifest, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
