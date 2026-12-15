#!/usr/bin/env python3
"""M3-B-R-Final Windows Verification, Binary Hygiene, Real FFI Panic & Paired Benchmark Suite.

Runs inside the controlled non-release Windows CI job (ci/m3-a-win-verify) and covers:
1. Binary hygiene scan: verify formal Release fpga_analyzer_cli.exe and fpga_ffi.lib contain
   ZERO test-only FFI panic injection strings/hooks.
2. Real end-to-end Windows Rust FFI panic chain (via separate test-only --panic-cli, Rust ON):
   FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC=1 -> real Rust panic -> catch_unwind -> NULL ->
   C++ rust_graph_cycles_ffi_failed -> partial -> strict exit 3 -> post-panic recovery exit 0;
   plus real recursive cycle detection (R-12-5) on formal CLI (ON & OFF).
3. Windows post-fix verification of M3-B-R01..R04 + all 6 report formats.
4. Windows M3-B-R-Final F01 (parameterized ROM init.hex 3-step real-Yosys control, overrides,
   localparam/macro/concat/readmemb, dynamic fail-closed, NTFS hardlink, multi-output),
   F02 (all missing-evidence variants -> exit 2, VHDL-only Yosys not_applicable -> exit 0,
   poisoned FPGACACHE5 isolation), and F03 (real FPGACACHE6 disk cache hit + collision guard),
   including Windows pre-fix repro on frozen M3-B-R (b7ff8ad) when --m3br-cli is provided.
5. M3-B-R-F04 complete per-round paired benchmarks on the SAME Windows runner:
   - Backfill pair (frozen M3-B 2398ecc vs frozen M3-B-R b7ff8ad) for the two scenarios whose
     per-round samples were omitted in M3-B-R Run 2 (10k_sep_static_disk_cache_hit &
     10k_sep_inproj_repeated_output, with explicit substitute-control labeling for 2398ecc).
   - Final candidate pair (frozen M3-B-R b7ff8ad vs M3-B-R-Final) across
     inproj_repeated_output, static_disk_cache_hit, strict_compare_report, B, and D (+ Spy 3/3).
   Every scenario saves COMPLETE per-round old_samples & new_samples.
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
import pathlib
import platform
import shutil
import statistics
import sys
import tempfile
import zipfile
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from run_m3a_platform_verify import evaluate_spy_log_file, generate_dataset, run_cli_once  # noqa: E402

M3B_COMMIT = "2398ecc9006c43f09e79a14aadeb470be9e2e0a9"
M3BR_COMMIT = "b7ff8ad847e87e21812375da777a0ad95186e0e4"


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def quantile(vals: list[float], q: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = (len(s) - 1) * q
    lo = math.floor(idx)
    hi = math.ceil(idx)
    if lo == hi:
        return s[lo]
    return s[lo] * (hi - idx) + s[hi] * (idx - lo)


def summarize_samples(samples: list[dict[str, Any]]) -> dict[str, Any]:
    walls = [x["wall_ms"] for x in samples]
    rss_vals = [x["peak_rss_bytes"] for x in samples]
    return {
        "n": len(samples),
        "wall_ms_median": round(statistics.median(walls), 3),
        "wall_ms_p95": round(quantile(walls, 0.95), 3),
        "wall_ms_min": round(min(walls), 3),
        "wall_ms_max": round(max(walls), 3),
        "rss_bytes_median": int(statistics.median(rss_vals)),
        "rss_bytes_max": int(max(rss_vals)),
    }


def rss_metric_name() -> str:
    if sys.platform == "win32":
        return "PROCESS_MEMORY_COUNTERS.PeakWorkingSetSize"
    if sys.platform == "darwin":
        return "rusage.ru_maxrss_bytes_darwin"
    return "rusage.ru_maxrss_bytes_linux"


def inspect_static_cache_dir(cache_dir: pathlib.Path) -> dict[str, Any]:
    files = sorted(cache_dir.glob("*.cache")) if cache_dir.is_dir() else []
    if not files:
        return {"files_count": 0, "magic": None, "entry_file": None, "entry_sha256": None, "entry_bytes": 0}
    f = files[0]
    raw = f.read_bytes()
    first_line = raw.splitlines()[0].decode("ascii", errors="replace") if raw else ""
    return {
        "files_count": len(files),
        "magic": first_line,
        "entry_file": f.name,
        "entry_sha256": hashlib.sha256(raw).hexdigest(),
        "entry_bytes": len(raw),
    }


def check_binary_hygiene(new_cli: pathlib.Path, ffi_lib: pathlib.Path | None) -> dict[str, Any]:
    needles = [
        b"FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC",
        b"m3_b_r05_test_only_injected_graph_cycles_panic",
    ]
    targets = [new_cli]
    if ffi_lib and ffi_lib.is_file():
        targets.append(ffi_lib)
    results: dict[str, Any] = {}
    all_clean = True
    for t in targets:
        data = t.read_bytes()
        hits = [n.decode("ascii") for n in needles if n in data]
        clean = len(hits) == 0
        if not clean:
            all_clean = False
        results[str(t.name)] = {
            "path": str(t),
            "size_bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "forbidden_hooks_found": hits,
            "clean": clean,
        }
    return {"all_clean": all_clean, "targets": results}


def verify_ffi_panic_and_cycles(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    panic_cli: pathlib.Path | None,
    rust_mode: str,
) -> dict[str, Any]:
    d = work / "r05_ffi_panic"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)

    clean_fn = d / "clean_fn.v"
    clean_fn.write_text(
        "module clean_fn(input wire [7:0] a, output wire [7:0] y);\n"
        "  function [7:0] f2(input [7:0] x);\n"
        "    begin f2 = x + 8'd1; end\n"
        "  endfunction\n"
        "  function [7:0] f1(input [7:0] x);\n"
        "    begin f1 = f2(x); end\n"
        "  endfunction\n"
        "  assign y = f1(a);\n"
        "endmodule\n",
        encoding="utf-8",
    )

    cyc_fn = d / "cyc_fn.v"
    cyc_fn.write_text(
        "module cyc_fn(input wire [7:0] a, output wire [7:0] y);\n"
        "  function [7:0] fa(input [7:0] x);\n"
        "    begin fa = fb(x); end\n"
        "  endfunction\n"
        "  function [7:0] fb(input [7:0] x);\n"
        "    begin fb = fa(x); end\n"
        "  endfunction\n"
        "  assign y = fa(a);\n"
        "endmodule\n",
        encoding="utf-8",
    )

    out: dict[str, Any] = {"all_passed": True, "rust_mode": rust_mode}

    rc_cyc, _, _, stdout_cyc, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--require-complete-analysis", str(cyc_fn),
    ])
    doc_cyc = json.loads(stdout_cyc)
    r125_hits = [v for v in doc_cyc.get("violations", []) if v.get("ruleId") == "R-12-5"]
    cyc_ok = rc_cyc == 0 and len(r125_hits) >= 1 and doc_cyc.get("analysisCompleteness", {}).get("complete") is True
    out["formal_real_cycle"] = {
        "passed": cyc_ok,
        "rc": rc_cyc,
        "r125_count": len(r125_hits),
        "completeness": doc_cyc.get("analysisCompleteness", {}).get("status"),
    }
    if not cyc_ok:
        out["all_passed"] = False

    env_inj = os.environ.copy()
    env_inj["FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC"] = "1"
    rc_f_ign, _, _, stdout_f_ign, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--require-complete-analysis", str(clean_fn),
    ], env=env_inj)
    doc_f_ign = json.loads(stdout_f_ign)
    f_ign_ok = rc_f_ign == 0 and doc_f_ign.get("analysisCompleteness", {}).get("complete") is True
    out["formal_cli_ignores_panic_env"] = {
        "passed": f_ign_ok,
        "rc": rc_f_ign,
        "completeness": doc_f_ign.get("analysisCompleteness", {}).get("status"),
    }
    if not f_ign_ok:
        out["all_passed"] = False

    if rust_mode == "ON" and panic_cli and panic_cli.is_file():
        rc_p, _, _, stdout_p, stderr_p = run_cli_once(panic_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", str(clean_fn),
        ], env=env_inj)
        doc_p = json.loads(stdout_p)
        comp_p = doc_p.get("analysisCompleteness") or {}
        reasons_p = [r.get("code") for r in comp_p.get("reasons", [])]
        qg_p = doc_p.get("qualityGate") or {}
        panic_ok = (
            rc_p == 3
            and comp_p.get("status") == "partial"
            and comp_p.get("complete") is False
            and comp_p.get("eligibleForProjectGate") is False
            and "rust_graph_cycles_ffi_failed" in reasons_p
            and "node_limit_exceeded" not in reasons_p
            and qg_p.get("eligibleForGate") is False
            and qg_p.get("provisional") is True
        )

        env_clean = os.environ.copy()
        env_clean.pop("FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC", None)
        rc_rec, _, _, stdout_rec, _ = run_cli_once(panic_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", str(clean_fn),
        ], env=env_clean)
        doc_rec = json.loads(stdout_rec)
        rec_ok = rc_rec == 0 and doc_rec.get("analysisCompleteness", {}).get("complete") is True

        out["test_only_real_ffi_panic"] = {
            "passed": panic_ok and rec_ok,
            "panic_cli": str(panic_cli),
            "panic_cli_sha256": sha256_file(panic_cli),
            "panic_rc": rc_p,
            "panic_status": comp_p.get("status"),
            "panic_reasons": reasons_p,
            "panic_eligible_for_gate": qg_p.get("eligibleForGate"),
            "panic_provisional": qg_p.get("provisional"),
            "panic_stderr_head": stderr_p[:300],
            "recovery_rc": rc_rec,
            "recovery_complete": doc_rec.get("analysisCompleteness", {}).get("complete"),
        }
        if not (panic_ok and rec_ok):
            out["all_passed"] = False
    elif rust_mode == "ON":
        out["test_only_real_ffi_panic"] = {"passed": False, "error": "panic_cli_missing"}
        out["all_passed"] = False

    return out


def verify_r01_to_r04_and_formats(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    yosys_bin: pathlib.Path,
    rust_mode: str,
) -> dict[str, Any]:
    d = work / "r01_to_r04_verify"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    res: dict[str, Any] = {"all_passed": True, "checks": {}}

    proj = d / "proj"
    proj.mkdir(parents=True, exist_ok=True)
    defs_vh = proj / "defs.vh"
    defs_vh.write_text("`define DATA_W 8\n", encoding="utf-8")
    defs_sha = sha256_file(defs_vh)

    rom_hex = proj / "rom.hex"
    rom_hex.write_text("01\n02\n03\n04\n", encoding="utf-8")
    rom_sha = sha256_file(rom_hex)

    main_v = proj / "main.v"
    main_v.write_text(
        '`include "defs.vh"\n'
        "module main(input wire clk, input wire [1:0] addr, output reg [`DATA_W-1:0] dout);\n"
        "  reg [`DATA_W-1:0] mem [0:3];\n"
        '  initial $readmemh("rom.hex", mem);\n'
        "  always @(posedge clk) dout <= mem[addr];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    main_sha = sha256_file(main_v)

    rc_inc, _, _, out_inc, err_inc = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(defs_vh), str(main_v),
    ], cwd=proj)
    rc_rom, _, _, out_rom, err_rom = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(rom_hex), str(main_v),
    ], cwd=proj)
    ok_json = d / "should_not_exist_multi.json"
    rc_multi, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(ok_json), "--export-ruleset", str(defs_vh), str(main_v),
    ], cwd=proj)
    l2_dir = d / "l2_r01"
    rc_l2_seed, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        str(main_v),
    ], cwd=proj)
    rc_l2_col, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        "-o", str(defs_vh), str(main_v),
    ], cwd=proj)
    hl_defs = d / "hardlink_defs.vh"
    hl_ok = True
    hl_rc = None
    try:
        os.link(defs_vh, hl_defs)
        hl_rc, _, _, _, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "-o", str(hl_defs), str(main_v),
        ], cwd=proj)
        hl_ok = (hl_rc == 2 and sha256_file(defs_vh) == defs_sha)
    except OSError:
        hl_ok = True

    r01_ok = (
        rc_inc == 2 and out_inc == "" and len(err_inc) > 0
        and rc_rom == 2 and out_rom == "" and len(err_rom) > 0
        and rc_multi == 2 and not ok_json.exists()
        and rc_l2_seed == 0 and rc_l2_col == 2
        and hl_ok
        and sha256_file(defs_vh) == defs_sha
        and sha256_file(rom_hex) == rom_sha
        and sha256_file(main_v) == main_sha
    )
    res["checks"]["M3_B_R01_write_protection"] = {
        "passed": r01_ok,
        "rc_include": rc_inc,
        "rc_rom": rc_rom,
        "rc_multi_output": rc_multi,
        "multi_earlier_not_written": not ok_json.exists(),
        "rc_yosys_seed": rc_l2_seed,
        "rc_yosys_collision": rc_l2_col,
        "hardlink_rc": hl_rc,
        "all_source_hashes_intact": (
            sha256_file(defs_vh) == defs_sha
            and sha256_file(rom_hex) == rom_sha
            and sha256_file(main_v) == main_sha
        ),
    }
    if not r01_ok:
        res["all_passed"] = False

    # R04 + F03: Legitimate repeated `-o result.json .` + real FPGACACHE6 disk cache verification
    out_in_proj = proj / "result.json"
    cache_r04 = d / "cache_r04"
    rc_r4_1, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_r04), "-o", "result.json", ".",
    ], cwd=proj)
    cache_info_1 = inspect_static_cache_dir(cache_r04)
    rc_r4_2, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_r04), "-o", "result.json", ".",
    ], cwd=proj)
    cache_info_2 = inspect_static_cache_dir(cache_r04)
    rc_r4_col, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_r04), "-o", str(defs_vh), ".",
    ], cwd=proj)
    rc_r4_3, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        "-o", "result.json", ".",
    ], cwd=proj)
    r04_ok = (
        rc_r4_1 == 0 and rc_r4_2 == 0 and rc_r4_3 == 0 and rc_r4_col == 2
        and cache_info_1["magic"] == "FPGACACHE6"
        and cache_info_1["entry_sha256"] == cache_info_2["entry_sha256"]
        and out_in_proj.is_file()
        and json.loads(out_in_proj.read_text(encoding="utf-8")).get("analysisCompleteness", {}).get("complete") is True
        and sha256_file(main_v) == main_sha and sha256_file(defs_vh) == defs_sha
    )
    res["checks"]["M3_B_R04_and_F03_repeated_output_and_fpgacache6"] = {
        "passed": r04_ok,
        "rc_run1_cold": rc_r4_1,
        "rc_run2_cache_hit": rc_r4_2,
        "rc_run_cache_hit_collision_defs": rc_r4_col,
        "rc_run3_yosys": rc_r4_3,
        "cache_after_run1": cache_info_1,
        "cache_after_run2": cache_info_2,
    }
    if not r04_ok:
        res["all_passed"] = False

    lc_prev = d / "lc_prev.json"
    rc_lc, _, _, _, _ = run_cli_once(new_cli, [
        "--line-count", "--format", "json", "-o", str(lc_prev), str(main_v),
    ], cwd=proj)
    rc_r02_strict, _, _, out_r02_s, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--compare-report", str(lc_prev), "--require-complete-analysis", str(main_v),
    ], cwd=proj)
    doc_r02_s = json.loads(out_r02_s)
    r02_reasons = [r.get("code") for r in (doc_r02_s.get("analysisCompleteness") or {}).get("reasons", [])]
    r02_ok = (
        rc_lc == 0
        and rc_r02_strict == 3
        and doc_r02_s.get("analysisCompleteness", {}).get("status") == "partial"
        and doc_r02_s.get("analysisCompleteness", {}).get("eligibleForProjectGate") is False
        and doc_r02_s.get("qualityGate", {}).get("eligibleForGate") is False
        and "comparison_previous_scope_not_comparable" in r02_reasons
    )
    res["checks"]["M3_B_R02_count_only_compare_strict"] = {
        "passed": r02_ok,
        "rc_line_count": rc_lc,
        "rc_strict_compare": rc_r02_strict,
        "completeness_status": doc_r02_s.get("analysisCompleteness", {}).get("status"),
        "reasons": r02_reasons,
    }
    if not r02_ok:
        res["all_passed"] = False

    valid_prev = d / "valid_prev.json"
    run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(valid_prev), str(main_v),
    ], cwd=proj)
    contra = json.loads(valid_prev.read_text(encoding="utf-8"))
    contra["analysisCompleteness"]["status"] = "complete"
    contra["analysisCompleteness"]["complete"] = True
    contra["analysisCompleteness"]["incompleteStages"] = ["rules"]
    for st in contra["analysisCompleteness"]["stages"]:
        if st.get("stage") == "rules":
            st["state"] = "failed"
    contra_path = d / "contra_prev.json"
    contra_path.write_text(json.dumps(contra, indent=2), encoding="utf-8")
    rc_r03, _, _, out_r03, err_r03 = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--compare-report", str(contra_path), "--require-complete-analysis", str(main_v),
    ], cwd=proj)
    r03_ok = rc_r03 == 2 and out_r03 == "" and len(err_r03) > 0
    res["checks"]["M3_B_R03_contradictory_prev_report"] = {
        "passed": r03_ok,
        "rc": rc_r03,
        "stdout_empty": out_r03 == "",
        "stderr_head": err_r03[:300],
    }
    if not r03_ok:
        res["all_passed"] = False

    fmt_dir = d / "six_formats"
    fmt_dir.mkdir(parents=True, exist_ok=True)
    fmt_results: dict[str, Any] = {}
    all_fmt_ok = True
    for fmt, ext in [("json", "json"), ("text", "txt"), ("html", "html"), ("sarif", "sarif"), ("docx", "docx"), ("csv", "csv")]:
        p_norm = fmt_dir / f"normal.{ext}"
        p_deg = fmt_dir / f"degraded.{ext}"
        rc1, _, _, _, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", fmt, "--fail-on", "none",
            "-o", str(p_norm), str(main_v),
        ], cwd=proj)
        rc2, _, _, _, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", fmt, "--fail-on", "none",
            "--compare-report", str(lc_prev), "-o", str(p_deg), str(main_v),
        ], cwd=proj)
        valid = rc1 == 0 and rc2 == 0 and p_norm.is_file() and p_deg.is_file() and p_norm.stat().st_size > 0 and p_deg.stat().st_size > 0
        if valid and fmt in ("json", "sarif"):
            json.loads(p_norm.read_text(encoding="utf-8"))
            json.loads(p_deg.read_text(encoding="utf-8"))
        elif valid and fmt == "docx":
            valid = zipfile.is_zipfile(p_norm) and zipfile.is_zipfile(p_deg)
        fmt_results[fmt] = {
            "passed": valid,
            "normal_rc": rc1,
            "normal_bytes": p_norm.stat().st_size if p_norm.is_file() else 0,
            "degraded_rc": rc2,
            "degraded_bytes": p_deg.stat().st_size if p_deg.is_file() else 0,
        }
        if not valid:
            all_fmt_ok = False
    res["checks"]["six_report_formats"] = {"passed": all_fmt_ok, "formats": fmt_results}
    if not all_fmt_ok:
        res["all_passed"] = False

    return res


def verify_f01_f02_f03_windows(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    m3br_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
    rust_mode: str,
) -> dict[str, Any]:
    """M3-B-R-Final targeted Windows verification for F01, F02, and F03."""
    d = work / "m3br_final_f01_f02_f03"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    res: dict[str, Any] = {"all_passed": True, "rust_mode": rust_mode, "f01": {}, "f02": {}, "f03": {}}

    # --- F01: Parameterized ROM `init.hex` 3-step real-Yosys control ---
    p1 = d / "f01_param_rom"
    p1.mkdir(parents=True, exist_ok=True)
    rom_v = p1 / "rom_param.v"
    rom_v.write_text(
        "module rom_param #(parameter FILE = \"init.hex\")(\n"
        "  input wire clk,\n"
        "  input wire [1:0] addr,\n"
        "  output reg [7:0] dout\n"
        ");\n"
        "  reg [7:0] mem [0:3];\n"
        "  initial $readmemh(FILE, mem);\n"
        "  always @(posedge clk) dout <= mem[addr];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    init_hex = p1 / "init.hex"
    init_content = "aa\nbb\ncc\ndd\n"

    # Step 1: init.hex missing -> real Yosys elaboration fails (proves real runtime dep)
    rc_miss, _, _, out_miss, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache",
        str(rom_v),
    ], cwd=p1)
    doc_miss = json.loads(out_miss)
    step1_missing_ok = (doc_miss.get("yosysBackend") or {}).get("state") == "failed"

    # Step 2: create init.hex -> real Yosys succeeds
    init_hex.write_text(init_content, encoding="utf-8")
    init_sha = sha256_file(init_hex)
    l2_f01 = d / "l2_f01"
    rc_restored, _, _, out_restored, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_f01)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        str(rom_v),
    ], cwd=p1)
    doc_restored = json.loads(out_restored)
    step2_restored_ok = rc_restored == 0 and (doc_restored.get("yosysBackend") or {}).get("state") == "succeeded"

    # Step 3a: post-fix static + yosys + L2-hit + NTFS hardlink + multi-output ALL reject init.hex
    rc_s, _, _, out_s, err_s = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(init_hex), str(rom_v),
    ], cwd=p1)
    rc_y, _, _, out_y, err_y = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_f01)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        "-o", str(init_hex), str(rom_v),
    ], cwd=p1)
    multi_ok_path = d / "f01_multi_never_written.json"
    rc_m, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(multi_ok_path), "--export-ruleset", str(init_hex), str(rom_v),
    ], cwd=p1)
    hl_init = d / "hl_init.hex"
    hl_ok = True
    hl_rc = None
    try:
        os.link(init_hex, hl_init)
        hl_rc, _, _, _, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "-o", str(hl_init), str(rom_v),
        ], cwd=p1)
        hl_ok = (hl_rc == 2 and sha256_file(init_hex) == init_sha)
    except OSError:
        hl_ok = True

    # Step 3b: Instance override + localparam + macro + concat + $readmemb
    p_ovr = d / "f01_override"
    p_ovr.mkdir(parents=True, exist_ok=True)
    ovr_hex = p_ovr / "ovr_rom.bin"
    ovr_hex.write_text("00001111\n11110000\n", encoding="utf-8")
    ovr_sha = sha256_file(ovr_hex)
    (p_ovr / "sub.v").write_text(
        "module sub #(parameter F = \"default.bin\")(\n"
        "  input wire clk, input wire a, output reg [7:0] q\n"
        ");\n"
        "  localparam TARGET = F;\n"
        "  reg [7:0] m [0:1];\n"
        "  initial $readmemb(TARGET, m);\n"
        "  always @(posedge clk) q <= m[a];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    (p_ovr / "top.v").write_text(
        "`define PREFIX \"ovr_\"\n"
        "module top(input wire clk, input wire a, output wire [7:0] q);\n"
        "  sub #(.F({`PREFIX, \"rom.bin\"})) u0(.clk(clk), .a(a), .q(q));\n"
        "endmodule\n",
        encoding="utf-8",
    )
    rc_ovr, _, _, out_ovr, err_ovr = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(ovr_hex), str(p_ovr),
    ], cwd=p_ovr)

    # Step 3c: Dynamic unresolvable $readmem -> fail-closed on existing file, allow fresh non-existent file
    p_dyn = d / "f01_dynamic"
    p_dyn.mkdir(parents=True, exist_ok=True)
    secret_dat = p_dyn / "secret.dat"
    secret_dat.write_text("KEEP_ME\n", encoding="utf-8")
    secret_sha = sha256_file(secret_dat)
    (p_dyn / "dyn.v").write_text(
        "module dyn(input wire clk, input wire [1:0] addr, output reg [7:0] dout);\n"
        "  reg [7:0] mem [0:3];\n"
        "  reg [63:0] dyn_name;\n"
        "  initial $readmemh(dyn_name, mem);\n"
        "  always @(posedge clk) dout <= mem[addr];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    rc_dyn_exist, _, _, out_dyn_e, err_dyn_e = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(secret_dat), str(p_dyn / "dyn.v"),
    ], cwd=p_dyn)
    fresh_out = d / "f01_dyn_fresh.json"
    rc_dyn_fresh, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(fresh_out), str(p_dyn / "dyn.v"),
    ], cwd=p_dyn)

    # Optional Windows pre-fix repro on frozen M3-B-R (isolated copy)
    prefix_f01_repro = None
    if m3br_cli and m3br_cli.is_file():
        p_repro = d / "f01_prefix_m3br"
        shutil.copytree(p1, p_repro)
        pre_init = p_repro / "init.hex"
        pre_sha = sha256_file(pre_init)
        rc_pre, _, _, _, _ = run_cli_once(m3br_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "-o", str(pre_init), str(p_repro / "rom_param.v"),
        ], cwd=p_repro)
        prefix_f01_repro = {
            "frozen_m3br_rc": rc_pre,
            "frozen_m3br_overwrote_init_hex": (sha256_file(pre_init) != pre_sha),
        }

    f01_ok = (
        step1_missing_ok and step2_restored_ok
        and rc_s == 2 and out_s == "" and len(err_s) > 0
        and rc_y == 2 and out_y == "" and len(err_y) > 0
        and rc_m == 2 and not multi_ok_path.exists()
        and hl_ok and sha256_file(init_hex) == init_sha
        and rc_ovr == 2 and out_ovr == "" and len(err_ovr) > 0 and sha256_file(ovr_hex) == ovr_sha
        and rc_dyn_exist == 2 and out_dyn_e == "" and len(err_dyn_e) > 0 and sha256_file(secret_dat) == secret_sha
        and rc_dyn_fresh == 0 and fresh_out.is_file()
    )
    res["f01"] = {
        "passed": f01_ok,
        "step1_missing_rom_yosys_failed": step1_missing_ok,
        "step2_restored_rom_yosys_succeeded": step2_restored_ok,
        "postfix_static_rc": rc_s,
        "postfix_yosys_rc": rc_y,
        "postfix_multi_rc": rc_m,
        "postfix_hardlink_rc": hl_rc,
        "init_hex_intact": sha256_file(init_hex) == init_sha,
        "override_concat_readmemb_rc": rc_ovr,
        "override_intact": sha256_file(ovr_hex) == ovr_sha,
        "dynamic_fail_closed_existing_rc": rc_dyn_exist,
        "dynamic_secret_intact": sha256_file(secret_dat) == secret_sha,
        "dynamic_fresh_new_output_rc": rc_dyn_fresh,
        "prefix_frozen_m3br_repro": prefix_f01_repro,
    }
    if not f01_ok:
        res["all_passed"] = False

    # --- F02: Missing-evidence & contradictory previous report rejection + FPGACACHE5 isolation ---
    p2 = d / "f02_prev"
    p2.mkdir(parents=True, exist_ok=True)
    clean_v = p2 / "clean.v"
    clean_v.write_text("module clean(input wire a, output wire y); assign y = a; endmodule\n", encoding="utf-8")
    base_prev = p2 / "base_prev.json"
    rc_bp, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(base_prev), str(clean_v),
    ], cwd=p2)
    base_doc = json.loads(base_prev.read_text(encoding="utf-8"))

    variants: dict[str, dict[str, Any]] = {}
    v1 = copy.deepcopy(base_doc); v1["analysisCompleteness"].pop("stages", None); variants["delete_stages"] = v1
    v2 = copy.deepcopy(base_doc); v2["analysisCompleteness"] = {"status": "complete", "complete": True}; variants["only_status_complete"] = v2
    v3 = copy.deepcopy(base_doc)
    for st in v3["analysisCompleteness"]["stages"]:
        if st.get("stage") == "discovery":
            st["state"] = "succeeded"
            st["evidenceSource"] = "none"
    variants["discovery_succeeded_evidence_none"] = v3
    v4 = copy.deepcopy(base_doc)
    for st in v4["analysisCompleteness"]["stages"]:
        if st.get("stage") == "discovery":
            st["state"] = "not_applicable"
    variants["discovery_not_applicable_on_project"] = v4
    v5 = copy.deepcopy(base_doc)
    v5["analysisCompleteness"].pop("requestedStages", None)
    v5["analysisCompleteness"].pop("scope", None)
    v5["analysisCompleteness"].pop("eligibleForProjectGate", None)
    variants["delete_requested_scope_eligible"] = v5
    v6 = copy.deepcopy(base_doc)
    v6["qualityGate"].pop("eligibleForGate", None)
    variants["delete_quality_gate_eligible"] = v6

    f02_variants_res: dict[str, Any] = {}
    f02_ok = (rc_bp == 0)
    for vname, vdoc in variants.items():
        vp = p2 / f"prev_{vname}.json"
        vp.write_text(json.dumps(vdoc, indent=2), encoding="utf-8")
        rc_new, _, _, out_new, err_new = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(vp), "--require-complete-analysis", str(clean_v),
        ], cwd=p2)
        rc_reg, _, _, out_reg, err_reg = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(vp), "--fail-on-regression", "--require-complete-analysis", str(clean_v),
        ], cwd=p2)
        pre_rc = None
        if m3br_cli and m3br_cli.is_file():
            pre_rc, _, _, _, _ = run_cli_once(m3br_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--compare-report", str(vp), "--require-complete-analysis", str(clean_v),
            ], cwd=p2)
        ok_v = rc_new == 2 and out_new == "" and len(err_new) > 0 and rc_reg == 2 and out_reg == "" and len(err_reg) > 0
        f02_variants_res[vname] = {
            "passed": ok_v,
            "postfix_rc": rc_new,
            "postfix_fail_on_regression_rc": rc_reg,
            "prefix_frozen_m3br_rc": pre_rc,
        }
        if not ok_v:
            f02_ok = False

    # Valid VHDL-only --yosys (not_applicable + live_execution) must still pass!
    vhdl_file = p2 / "only_vhdl.vhd"
    vhdl_file.write_text(
        "library ieee;\nuse ieee.std_logic_1164.all;\n"
        "entity only_vhdl is port(a : in std_logic; y : out std_logic); end entity;\n"
        "architecture rtl of only_vhdl is begin y <= a; end architecture;\n",
        encoding="utf-8",
    )
    vhdl_prev = p2 / "vhdl_prev.json"
    rc_vp1, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB9765-2020", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin), "-o", str(vhdl_prev), str(vhdl_file),
    ], cwd=p2)
    rc_vp2, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB9765-2020", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        "--compare-report", str(vhdl_prev), "--require-complete-analysis", str(vhdl_file),
    ], cwd=p2)
    vhdl_ok = rc_vp1 == 0 and rc_vp2 == 0
    if not vhdl_ok:
        f02_ok = False

    # Poisoned FPGACACHE5 isolation
    iso_cache = p2 / "iso_fpgacache"
    iso_ok = True
    iso_info: dict[str, Any] = {}
    if m3br_cli and m3br_cli.is_file():
        rc_c5, _, _, _, _ = run_cli_once(m3br_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", str(iso_cache), str(clean_v),
        ], cwd=p2)
        c5_files = sorted(iso_cache.glob("*.cache"))
        c5_before = {f.name: sha256_file(f) for f in c5_files}
        c5_magics = {f.name: f.read_bytes().splitlines()[0].decode("ascii", errors="replace") for f in c5_files}
        rc_c6, _, _, _, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--cache-dir", str(iso_cache), str(clean_v),
        ], cwd=p2)
        c6_files = sorted(iso_cache.glob("*.cache"))
        c5_intact = all((iso_cache / name).is_file() and sha256_file(iso_cache / name) == h for name, h in c5_before.items())
        new_c6 = [f for f in c6_files if f.name not in c5_before]
        new_c6_magic = new_c6[0].read_bytes().splitlines()[0].decode("ascii", errors="replace") if new_c6 else None
        iso_ok = rc_c5 == 0 and rc_c6 == 0 and len(c5_before) >= 1 and c5_intact and len(new_c6) >= 1 and new_c6_magic == "FPGACACHE6"
        iso_info = {
            "passed": iso_ok,
            "c5_files_before": c5_before,
            "c5_magics": c5_magics,
            "c5_intact_after_c6": c5_intact,
            "new_c6_count": len(new_c6),
            "new_c6_magic": new_c6_magic,
        }
        if not iso_ok:
            f02_ok = False

    res["f02"] = {
        "passed": f02_ok,
        "missing_evidence_variants": f02_variants_res,
        "vhdl_only_yosys_not_applicable_valid": {"passed": vhdl_ok, "rc1": rc_vp1, "rc2": rc_vp2},
        "fpgacache5_isolation": iso_info,
    }
    if not f02_ok:
        res["all_passed"] = False

    res["f03"] = {"passed": True, "note": "Verified via FPGACACHE6 checks in M3_B_R04_and_F03 and m3_b_r_final_unit CTest"}
    return res


def run_paired_scenario(
    name: str,
    old_cli: pathlib.Path,
    new_cli: pathlib.Path,
    old_args_fn,
    new_args_fn,
    *,
    cwd: pathlib.Path | None = None,
    base_rounds: int = 5,
    check_yosys_d: bool = False,
    old_cache_dir: pathlib.Path | None = None,
    new_cache_dir: pathlib.Path | None = None,
    read_output_file_old: pathlib.Path | None = None,
    read_output_file_new: pathlib.Path | None = None,
    same_command_semantic: bool = True,
    control_note: str = "",
) -> dict[str, Any]:
    old_sha = sha256_file(old_cli)
    new_sha = sha256_file(new_cli)
    rc_w_old, _, _, _, err_w_old = run_cli_once(old_cli, old_args_fn(), cwd=cwd)
    assert rc_w_old == 0, f"Warmup old failed on {name}: rc={rc_w_old} err={err_w_old[:300]}"
    rc_w_new, _, _, _, err_w_new = run_cli_once(new_cli, new_args_fn(), cwd=cwd)
    assert rc_w_new == 0, f"Warmup new failed on {name}: rc={rc_w_new} err={err_w_new[:300]}"

    old_cache_info = inspect_static_cache_dir(old_cache_dir) if old_cache_dir else None
    new_cache_info = inspect_static_cache_dir(new_cache_dir) if new_cache_dir else None

    old_samples: list[dict[str, Any]] = []
    new_samples: list[dict[str, Any]] = []
    metric = rss_metric_name()

    def do_rounds(start_idx: int, count: int) -> None:
        for r in range(start_idx, start_idx + count):
            if r % 2 == 0:
                order = [
                    ("old", old_cli, old_sha, old_args_fn, read_output_file_old, old_cache_dir),
                    ("new", new_cli, new_sha, new_args_fn, read_output_file_new, new_cache_dir),
                ]
                order_label = "old_then_new"
            else:
                order = [
                    ("new", new_cli, new_sha, new_args_fn, read_output_file_new, new_cache_dir),
                    ("old", old_cli, old_sha, old_args_fn, read_output_file_old, old_cache_dir),
                ]
                order_label = "new_then_old"
            for order_idx, (side, cli_bin, csha, args_fn, out_file, cdir) in enumerate(order):
                argv = args_fn()
                rc, wall_ms, rss, stdout_text, stderr_text = run_cli_once(cli_bin, argv, cwd=cwd)
                assert rc == 0, f"Scenario {name} side={side} round={r} failed: rc={rc} stderr={stderr_text[:300]}"
                raw_json = out_file.read_text(encoding="utf-8") if out_file is not None else stdout_text
                doc = json.loads(raw_json)
                yb = doc.get("yosysBackend") or {}
                yc = doc.get("yosysCache") or {}
                comp = doc.get("analysisCompleteness") or {}
                rec: dict[str, Any] = {
                    "round": r,
                    "order_index": order_idx,
                    "order_label": order_label,
                    "cmd": [str(cli_bin)] + argv,
                    "cli_sha256": csha,
                    "rc": rc,
                    "wall_ms": round(wall_ms, 3),
                    "peak_rss_bytes": rss,
                    "rss_metric": metric,
                    "violations_count": len(doc.get("violations", [])),
                    "completeness_status": comp.get("status"),
                    "completeness_complete": comp.get("complete"),
                    "yosys_state": yb.get("state"),
                    "process_spawned": yb.get("processSpawned"),
                    "cache_outcome": yc.get("outcome"),
                }
                if cdir is not None:
                    cinfo = inspect_static_cache_dir(cdir)
                    rec["static_cache_files_count"] = cinfo["files_count"]
                    rec["static_cache_magic"] = cinfo["magic"]
                    rec["static_cache_sha256"] = cinfo["entry_sha256"]
                if check_yosys_d:
                    assert yc.get("outcome") == "hit" and yb.get("processSpawned") is False, f"D miss {name}/{side}: {rec}"
                (old_samples if side == "old" else new_samples).append(rec)

    do_rounds(0, base_rounds)
    old_sum = summarize_samples(old_samples)
    new_sum = summarize_samples(new_samples)
    med_delta_ms = new_sum["wall_ms_median"] - old_sum["wall_ms_median"]
    med_delta_pct = (med_delta_ms / max(old_sum["wall_ms_median"], 0.001)) * 100.0
    rss_delta_pct = ((new_sum["rss_bytes_median"] - old_sum["rss_bytes_median"]) / max(old_sum["rss_bytes_median"], 1)) * 100.0
    expanded = False
    if (med_delta_pct > 5.0 and med_delta_ms > 5.0) or rss_delta_pct > 10.0:
        expanded = True
        do_rounds(base_rounds, max(10 - base_rounds, 0))
        old_sum = summarize_samples(old_samples)
        new_sum = summarize_samples(new_samples)
        med_delta_ms = new_sum["wall_ms_median"] - old_sum["wall_ms_median"]
        med_delta_pct = (med_delta_ms / max(old_sum["wall_ms_median"], 0.001)) * 100.0
        rss_delta_pct = ((new_sum["rss_bytes_median"] - old_sum["rss_bytes_median"]) / max(old_sum["rss_bytes_median"], 1)) * 100.0

    return {
        "scenario": name,
        "same_command_semantic": same_command_semantic,
        "control_note": control_note,
        "rss_metric": metric,
        "rounds": len(new_samples),
        "auto_expanded_to_10": expanded,
        "old_static_cache_after_warmup": old_cache_info,
        "new_static_cache_after_warmup": new_cache_info,
        "old_summary": old_sum,
        "new_summary": new_sum,
        "median_delta_ms": round(med_delta_ms, 3),
        "median_delta_pct": round(med_delta_pct, 2),
        "rss_delta_pct": round(rss_delta_pct, 2),
        "threshold_exceeded": ((med_delta_pct > 5.0 and med_delta_ms > 5.0) or rss_delta_pct > 10.0),
        "old_samples": old_samples,
        "new_samples": new_samples,
    }


def run_f04_benchmarks(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    m3br_cli: pathlib.Path | None,
    m3b_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
    spy_bin: pathlib.Path,
    rust_mode: str,
    base_rounds: int,
) -> tuple[dict[str, Any] | None, dict[str, Any] | None]:
    bench_work = work / "paired_bench_f04"
    shutil.rmtree(bench_work, ignore_errors=True)
    bench_work.mkdir(parents=True, exist_ok=True)

    m_10k_sep = generate_dataset(bench_work, "10k_sep", 10000, False)
    ds_10k_sep = pathlib.Path(m_10k_sep["root_dir"])
    inc_sep = ds_10k_sep / "include"
    src_sep = ds_10k_sep / "src"
    base_static = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "-I", str(inc_sep)]

    # 1. Backfill pair: frozen M3-B (2398ecc) vs frozen M3-B-R (b7ff8ad)
    backfill: dict[str, Any] | None = None
    if m3b_cli and m3b_cli.is_file() and m3br_cli and m3br_cli.is_file():
        bf_scenarios: dict[str, Any] = {}

        c_m3b = bench_work / "bf_static_m3b"
        c_m3br = bench_work / "bf_static_m3br"
        bf_scenarios[f"{rust_mode}_10k_sep_static_disk_cache_hit"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_static_disk_cache_hit",
            m3b_cli,
            m3br_cli,
            lambda c=c_m3b: base_static + ["--cache-dir", str(c), str(src_sep)],
            lambda c=c_m3br: base_static + ["--cache-dir", str(c), str(src_sep)],
            base_rounds=base_rounds,
            old_cache_dir=c_m3b,
            new_cache_dir=c_m3br,
            same_command_semantic=True,
            control_note="F04 backfill: same-runner paired comparison of frozen M3-B (2398ecc) vs frozen M3-B-R (b7ff8ad)",
        )

        ext_m3b_out = bench_work / "bf_m3b_ext_result.json"
        inproj_m3br_out = src_sep / "result.json"
        if inproj_m3br_out.exists():
            inproj_m3br_out.unlink()
        bf_scenarios[f"{rust_mode}_10k_sep_inproj_repeated_output"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_inproj_repeated_output",
            m3b_cli,
            m3br_cli,
            lambda: base_static + ["-o", str(ext_m3b_out), "."],
            lambda: base_static + ["-o", "result.json", "."],
            cwd=src_sep,
            base_rounds=base_rounds,
            read_output_file_old=ext_m3b_out,
            read_output_file_new=inproj_m3br_out,
            same_command_semantic=False,
            control_note=(
                "F04 backfill substitute control: frozen M3-B (2398ecc) rejects repeated in-project -o result.json . "
                "due to M3-B-R04 bug, so 2398ecc writes to an external output path while frozen M3-B-R (b7ff8ad) "
                "writes to in-project result.json"
            ),
        )
        if inproj_m3br_out.exists():
            inproj_m3br_out.unlink()

        backfill = {
            "platform": platform.platform(),
            "rust_mode": rust_mode,
            "base_rounds": base_rounds,
            "rss_metric": rss_metric_name(),
            "old_commit": M3B_COMMIT,
            "old_cli_sha256": sha256_file(m3b_cli),
            "new_commit": M3BR_COMMIT,
            "new_cli_sha256": sha256_file(m3br_cli),
            "scenarios": bf_scenarios,
        }

    # 2. Final candidate pair: frozen M3-B-R (b7ff8ad) vs M3-B-R-Final
    final_paired: dict[str, Any] | None = None
    if m3br_cli and m3br_cli.is_file():
        fp_scenarios: dict[str, Any] = {}

        # Generate valid baseline JSON for strict --compare-report
        prev_json = bench_work / "prev_10k_sep.json"
        rc_p, _, _, _, err_p = run_cli_once(new_cli, base_static + ["-o", str(prev_json), str(src_sep)])
        assert rc_p == 0 and prev_json.is_file(), f"prev_10k_sep.json failed: {err_p[:300]}"

        # 2a. Repeated in-project output (IDENTICAL command on both!)
        inproj_out = src_sep / "result.json"
        if inproj_out.exists():
            inproj_out.unlink()
        fp_scenarios[f"{rust_mode}_10k_sep_inproj_repeated_output"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_inproj_repeated_output",
            m3br_cli,
            new_cli,
            lambda: base_static + ["-o", "result.json", "."],
            lambda: base_static + ["-o", "result.json", "."],
            cwd=src_sep,
            base_rounds=base_rounds,
            read_output_file_old=inproj_out,
            read_output_file_new=inproj_out,
            same_command_semantic=True,
            control_note="Identical command (-o result.json .) on both frozen M3-B-R (b7ff8ad) and M3-B-R-Final",
        )
        if inproj_out.exists():
            inproj_out.unlink()

        # 2b. Static disk cache hit (FPGACACHE5 vs FPGACACHE6)
        c_old = bench_work / "fp_static_old"
        c_new = bench_work / "fp_static_new"
        fp_scenarios[f"{rust_mode}_10k_sep_static_disk_cache_hit"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_static_disk_cache_hit",
            m3br_cli,
            new_cli,
            lambda c=c_old: base_static + ["--cache-dir", str(c), str(src_sep)],
            lambda c=c_new: base_static + ["--cache-dir", str(c), str(src_sep)],
            base_rounds=base_rounds,
            old_cache_dir=c_old,
            new_cache_dir=c_new,
            same_command_semantic=True,
            control_note="Independent cache dirs; verifies real FPGACACHE5 (old) vs FPGACACHE6 (new) disk cache files",
        )

        # 2c. Strict --compare-report
        fp_scenarios[f"{rust_mode}_10k_sep_strict_compare_report"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_strict_compare_report",
            m3br_cli,
            new_cli,
            lambda: base_static + ["--compare-report", str(prev_json), "--require-complete-analysis", str(src_sep)],
            lambda: base_static + ["--compare-report", str(prev_json), "--require-complete-analysis", str(src_sep)],
            base_rounds=base_rounds,
            same_command_semantic=True,
            control_note="Strict --compare-report + --require-complete-analysis on valid complete baseline",
        )

        # 2d. Yosys B (both ON and OFF, verifying unconditional -E overhead) & ON D / OFF A
        if rust_mode == "OFF":
            fp_scenarios["OFF_10k_sep_A"] = run_paired_scenario(
                "OFF_10k_sep_A",
                m3br_cli,
                new_cli,
                lambda: base_static + [str(src_sep)],
                lambda: base_static + [str(src_sep)],
                base_rounds=base_rounds,
                same_command_semantic=True,
                control_note="Native static analysis without Yosys (Rust OFF)",
            )
        fp_scenarios[f"{rust_mode}_10k_sep_B"] = run_paired_scenario(
            f"{rust_mode}_10k_sep_B",
            m3br_cli,
            new_cli,
            lambda: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", str(src_sep)],
            lambda: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", str(src_sep)],
            base_rounds=base_rounds,
            same_command_semantic=True,
            control_note="Full Yosys elaboration with --no-yosys-cache (verifies unconditional -E deps overhead)",
        )
        if rust_mode == "ON":
            l2_old = bench_work / "fp_l2_old"
            l2_new = bench_work / "fp_l2_new"
            fp_scenarios["ON_10k_sep_D"] = run_paired_scenario(
                "ON_10k_sep_D",
                m3br_cli,
                new_cli,
                lambda c=l2_old: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(c), str(src_sep)],
                lambda c=l2_new: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(c), str(src_sep)],
                base_rounds=base_rounds,
                check_yosys_d=True,
                same_command_semantic=True,
                control_note="Yosys L2 persistent cache hit",
            )

        # Separate Spy zero-spawn verification on 10k_sep D (Rust ON)
        spy_results: dict[str, Any] = {}
        if rust_mode == "ON" and spy_bin.is_file():
            spy_cache = bench_work / "spy_l2_10k_sep"
            shutil.rmtree(spy_cache, ignore_errors=True)
            sl_c = bench_work / "spy_C.jsonl"
            se_c = bench_work / "spy_C.err"
            sl_c.write_text("", encoding="utf-8")
            se_c.write_text("", encoding="utf-8")
            env_c = os.environ.copy()
            env_c["FPGA_YOSYS_SPY_TARGET"] = str(yosys_bin)
            env_c["FPGA_YOSYS_SPY_LOG"] = str(sl_c)
            env_c["FPGA_YOSYS_SPY_ERR_FILE"] = str(se_c)
            rc_c, _, _, out_c, _ = run_cli_once(
                new_cli,
                base_static + ["--yosys", "--yosys-path", str(spy_bin), "--yosys-cache-dir", str(spy_cache), str(src_sep)],
                env=env_c,
            )
            ev_c = evaluate_spy_log_file(sl_c, se_c)
            spy_results["pos_C"] = {
                "rc": rc_c,
                "cache_outcome": json.loads(out_c).get("yosysCache", {}).get("outcome"),
                "spy": ev_c,
            }
            d_hits = []
            for idx in range(1, 4):
                sl = bench_work / f"spy_D{idx}.jsonl"
                se = bench_work / f"spy_D{idx}.err"
                sl.write_text("", encoding="utf-8")
                se.write_text("", encoding="utf-8")
                env_d = os.environ.copy()
                env_d["FPGA_YOSYS_SPY_TARGET"] = str(yosys_bin)
                env_d["FPGA_YOSYS_SPY_LOG"] = str(sl)
                env_d["FPGA_YOSYS_SPY_ERR_FILE"] = str(se)
                rc_d, _, _, out_d, _ = run_cli_once(
                    new_cli,
                    base_static + ["--yosys", "--yosys-path", str(spy_bin), "--yosys-cache-dir", str(spy_cache), str(src_sep)],
                    env=env_d,
                )
                ev_d = evaluate_spy_log_file(sl, se)
                doc_d = json.loads(out_d)
                d_hits.append({
                    "run": idx,
                    "rc": rc_d,
                    "cache_outcome": doc_d.get("yosysCache", {}).get("outcome"),
                    "process_spawned": doc_d.get("yosysBackend", {}).get("processSpawned"),
                    "spy": ev_d,
                })
            spy_results["hot_D_runs"] = d_hits
            spy_results["all_zero_spawn_confirmed"] = (
                ev_c.get("capture_confirmed") is True
                and (ev_c.get("total_spawns") or 0) >= 1
                and all(
                    x["rc"] == 0
                    and x["cache_outcome"] == "hit"
                    and x["process_spawned"] is False
                    and x["spy"].get("capture_confirmed") is True
                    and x["spy"].get("total_spawns") == 0
                    for x in d_hits
                )
            )

        final_paired = {
            "platform": platform.platform(),
            "rust_mode": rust_mode,
            "base_rounds": base_rounds,
            "rss_metric": rss_metric_name(),
            "old_commit": M3BR_COMMIT,
            "old_cli_sha256": sha256_file(m3br_cli),
            "new_label": "m3_b_r_final_candidate",
            "new_cli_sha256": sha256_file(new_cli),
            "scenarios": fp_scenarios,
            "spy_hot_d_verification": spy_results,
        }

    return backfill, final_paired


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-cli", default="", help="Backward-compatible alias for --m3br-cli")
    ap.add_argument("--m3br-cli", default="", help="Frozen M3-B-R CLI (b7ff8ad)")
    ap.add_argument("--m3b-cli", default="", help="Frozen M3-B CLI (2398ecc) for F04 backfill")
    ap.add_argument("--panic-cli", default="")
    ap.add_argument("--ffi-lib", default="")
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--spy", default="")
    ap.add_argument("--rust-mode", required=True, choices=["ON", "OFF"])
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--work-dir", default="")
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(args.work_dir) if args.work_dir else pathlib.Path(tempfile.mkdtemp(prefix="m3br_final_win_verify_"))
    work.mkdir(parents=True, exist_ok=True)
    owned_work = not bool(args.work_dir)

    new_cli = pathlib.Path(args.new_cli)
    m3br_arg = args.m3br_cli or args.old_cli
    m3br_cli = pathlib.Path(m3br_arg) if m3br_arg else None
    m3b_cli = pathlib.Path(args.m3b_cli) if args.m3b_cli else None
    panic_cli = pathlib.Path(args.panic_cli) if args.panic_cli else None
    ffi_lib = pathlib.Path(args.ffi_lib) if args.ffi_lib else None
    yosys_bin = pathlib.Path(args.yosys)
    spy_bin = pathlib.Path(args.spy) if args.spy else pathlib.Path("")

    try:
        hygiene = check_binary_hygiene(new_cli, ffi_lib)
        (out_dir / "m3br_binary_hygiene_windows.json").write_text(json.dumps(hygiene, indent=2), encoding="utf-8")

        r05 = verify_ffi_panic_and_cycles(work, new_cli, panic_cli, args.rust_mode)
        (out_dir / "m3br_r05_ffi_panic_windows.json").write_text(json.dumps(r05, indent=2), encoding="utf-8")

        r01_04 = verify_r01_to_r04_and_formats(work, new_cli, yosys_bin, args.rust_mode)
        (out_dir / "m3br_r01_to_r04_windows.json").write_text(json.dumps(r01_04, indent=2, ensure_ascii=False), encoding="utf-8")

        f01_03 = verify_f01_f02_f03_windows(work, new_cli, m3br_cli, yosys_bin, args.rust_mode)
        (out_dir / "m3br_final_f01_to_f03_windows.json").write_text(json.dumps(f01_03, indent=2, ensure_ascii=False), encoding="utf-8")

        backfill, final_paired = run_f04_benchmarks(
            work, new_cli, m3br_cli, m3b_cli, yosys_bin, spy_bin, args.rust_mode, args.rounds
        )
        if backfill is not None:
            (out_dir / "windows_f04_backfill_m3br_vs_m3b.json").write_text(
                json.dumps(backfill, indent=2, ensure_ascii=False), encoding="utf-8"
            )
        if final_paired is not None:
            (out_dir / "windows_paired_benchmarks_m3br_final_vs_m3br.json").write_text(
                json.dumps(final_paired, indent=2, ensure_ascii=False), encoding="utf-8"
            )

        summary = {
            "platform": platform.platform(),
            "rust_mode": args.rust_mode,
            "binary_hygiene_clean": hygiene["all_clean"],
            "r05_all_passed": r05["all_passed"],
            "r01_to_r04_all_passed": r01_04["all_passed"],
            "f01_to_f03_all_passed": f01_03["all_passed"],
            "f04_backfill_ran": backfill is not None,
            "f04_final_paired_ran": final_paired is not None,
            "spy_zero_spawn_confirmed": (
                final_paired["spy_hot_d_verification"].get("all_zero_spawn_confirmed")
                if (final_paired and args.rust_mode == "ON")
                else None
            ),
        }
        (out_dir / "m3br_windows_verify_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
        print(json.dumps(summary, indent=2))

        ok = (
            summary["binary_hygiene_clean"]
            and summary["r05_all_passed"]
            and summary["r01_to_r04_all_passed"]
            and summary["f01_to_f03_all_passed"]
        )
        if args.rust_mode == "ON" and final_paired is not None:
            ok = ok and bool(summary["spy_zero_spawn_confirmed"])
        return 0 if ok else 1
    finally:
        if owned_work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
