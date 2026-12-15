#!/usr/bin/env python3
"""M3-B-R Windows Verification, Binary Hygiene, Real FFI Panic & Paired Benchmark Suite.

Runs inside the controlled non-release Windows CI job (ci/m3-a-win-verify) and covers:
1. Binary hygiene scan: verify formal Release fpga_analyzer_cli.exe and fpga_ffi.lib contain
   ZERO test-only FFI panic injection strings/hooks.
2. Real end-to-end Windows Rust FFI panic chain (via separate test-only --panic-cli, Rust ON):
   FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC=1 -> real Rust panic -> catch_unwind -> NULL ->
   C++ rust_graph_cycles_ffi_failed -> partial -> strict exit 3 -> post-panic recovery exit 0;
   plus real recursive cycle detection (R-12-5) on formal CLI (ON & OFF).
3. Windows post-fix verification of M3-B-R01 (include/ROM/multi-output/cache-hit write protection),
   M3-B-R02 (count_only/no_work/legacy/rule-scope --compare-report rejection under strict gate -> exit 3),
   M3-B-R03 (contradictory/malformed previous report -> exit 2, stderr only, empty stdout),
   and M3-B-R04 (legitimate repeated `-o result.json .` in project dir, cold + FPGACACHE5 + L2).
4. All 6 report formats (json, text, html, sarif, docx, csv) on normal + degraded outputs.
5. Paired alternating benchmarks against frozen M3-B CLI (2398ecc9006c43f09e79a14aadeb470be9e2e0a9)
   built on the SAME runner (warmup + >=5 pairs, auto-expand to 10 if >5% & >5ms or RSS >10%,
   independent cache dirs, separate Spy zero-spawn verification on D).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import pathlib
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import zipfile
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from run_m3a_platform_verify import evaluate_spy_log_file, generate_dataset, run_cli_once  # noqa: E402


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

    # Clean non-recursive function call graph (triggers find_graph_cycles FFI)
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

    # Real recursive function cycle (must trigger R-12-5 on formal CLI)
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

    # 1. Formal CLI real cycle detection (both ON & OFF)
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

    # 2. Formal CLI MUST ignore FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC=1!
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

    # 3. Test-only panic CLI real Rust panic -> catch_unwind -> C++ partial -> strict exit 3 -> recovery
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

        # Recovery without env var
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

    # Setup project with include + ROM
    proj = d / "proj"
    proj.mkdir(parents=True, exist_ok=True)
    defs_vh = proj / "defs.vh"
    defs_orig = "`define DATA_W 8\n"
    defs_vh.write_text(defs_orig, encoding="utf-8")
    defs_sha = sha256_file(defs_vh)

    rom_hex = proj / "rom.hex"
    rom_orig = "01\n02\n03\n04\n"
    rom_hex.write_text(rom_orig, encoding="utf-8")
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

    # R01a: -o defs.vh rejected (static + yosys)
    rc_inc, _, _, out_inc, err_inc = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(defs_vh), str(main_v),
    ], cwd=proj)
    # R01b: -o rom.hex rejected
    rc_rom, _, _, out_rom, err_rom = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(rom_hex), str(main_v),
    ], cwd=proj)
    # R01c: multi-output atomic precheck: -o ok.json --export-ruleset defs.vh -> NEITHER written!
    ok_json = d / "should_not_exist_multi.json"
    rc_multi, _, _, _, err_multi = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(ok_json), "--export-ruleset", str(defs_vh), str(main_v),
    ], cwd=proj)
    # R01d: Yosys L2 hit -> -o defs.vh still rejected!
    l2_dir = d / "l2_r01"
    rc_l2_seed, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        str(main_v),
    ], cwd=proj)
    rc_l2_col, _, _, _, err_l2_col = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        "-o", str(defs_vh), str(main_v),
    ], cwd=proj)
    # R01e: Hard link to defs.vh rejected on Windows NTFS!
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
        hl_ok = True  # skip only if FS disallows hardlinks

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

    # R04: Legitimate repeated `-o result.json .` inside project directory (cold + FPGACACHE5 + Yosys)
    out_in_proj = proj / "result.json"
    cache_r04 = d / "cache_r04"
    rc_r4_1, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_r04), "-o", "result.json", ".",
    ], cwd=proj)
    rc_r4_2, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_r04), "-o", "result.json", ".",
    ], cwd=proj)
    rc_r4_3, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        *(["--yosys-cache-dir", str(l2_dir)] if rust_mode == "ON" else ["--no-yosys-cache"]),
        "-o", "result.json", ".",
    ], cwd=proj)
    r04_ok = (
        rc_r4_1 == 0 and rc_r4_2 == 0 and rc_r4_3 == 0
        and out_in_proj.is_file()
        and json.loads(out_in_proj.read_text(encoding="utf-8")).get("analysisCompleteness", {}).get("complete") is True
        and sha256_file(main_v) == main_sha and sha256_file(defs_vh) == defs_sha
    )
    res["checks"]["M3_B_R04_repeated_in_project_output"] = {
        "passed": r04_ok,
        "rc_run1_cold": rc_r4_1,
        "rc_run2_cache_hit": rc_r4_2,
        "rc_run3_yosys": rc_r4_3,
    }
    if not r04_ok:
        res["all_passed"] = False

    # R02: --line-count previous report rejected under strict --compare-report (exit 3)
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

    # R03: Contradictory previous report rejected with exit 2, stderr non-empty, stdout empty!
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

    # 6 report formats check (normal + partial comparison)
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


def run_paired_benchmarks(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path,
    yosys_bin: pathlib.Path,
    spy_bin: pathlib.Path,
    rust_mode: str,
    base_rounds: int,
) -> dict[str, Any]:
    bench_work = work / "paired_bench"
    shutil.rmtree(bench_work, ignore_errors=True)
    bench_work.mkdir(parents=True, exist_ok=True)

    m_small = generate_dataset(bench_work, "small", 800, False)
    m_10k_sep = generate_dataset(bench_work, "10k_sep", 10000, False)
    m_10k_same = generate_dataset(bench_work, "10k_same", 10000, True)
    ds_small = pathlib.Path(m_small["root_dir"])
    ds_10k_sep = pathlib.Path(m_10k_sep["root_dir"])
    ds_10k_same = pathlib.Path(m_10k_same["root_dir"])

    def make_args(ds: pathlib.Path, scenario: str, cache_dir: pathlib.Path | None, yosys_exe: pathlib.Path | None = None) -> list[str]:
        base = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
        inc = ds / "include"
        if inc.is_dir():
            base += ["-I", str(inc)]
        if scenario == "A":
            pass
        else:
            base += ["--yosys", "--yosys-path", str(yosys_exe or yosys_bin)]
            if scenario == "B":
                base += ["--no-yosys-cache"]
            else:
                assert cache_dir is not None
                base += ["--yosys-cache-dir", str(cache_dir)]
        base.append(str(ds / "src"))
        return base

    def run_paired(name: str, ds: pathlib.Path, scenario: str) -> dict[str, Any]:
        old_cache = bench_work / f"cache_old_{name}"
        new_cache = bench_work / f"cache_new_{name}"
        shutil.rmtree(old_cache, ignore_errors=True)
        shutil.rmtree(new_cache, ignore_errors=True)

        # Warmup (and seed L2 for D)
        for cli_bin, cdir in ((old_cli, old_cache), (new_cli, new_cache)):
            run_cli_once(cli_bin, make_args(ds, scenario, cdir if scenario == "D" else None))

        old_samples: list[dict[str, Any]] = []
        new_samples: list[dict[str, Any]] = []

        def do_rounds(start_idx: int, count: int) -> None:
            for r in range(start_idx, start_idx + count):
                order = [("old", old_cli, old_cache), ("new", new_cli, new_cache)] if r % 2 == 0 else [("new", new_cli, new_cache), ("old", old_cli, old_cache)]
                for side, cli_bin, cdir in order:
                    rc, wall_ms, rss, out, _ = run_cli_once(cli_bin, make_args(ds, scenario, cdir if scenario == "D" else None))
                    doc = json.loads(out)
                    yb = doc.get("yosysBackend") or {}
                    yc = doc.get("yosysCache") or {}
                    rec = {
                        "round": r,
                        "rc": rc,
                        "wall_ms": round(wall_ms, 3),
                        "peak_rss_bytes": rss,
                        "yosys_state": yb.get("state"),
                        "process_spawned": yb.get("processSpawned"),
                        "cache_outcome": yc.get("outcome"),
                        "completeness": (doc.get("analysisCompleteness") or {}).get("status"),
                    }
                    if scenario == "D":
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
            "rounds": len(new_samples),
            "auto_expanded_to_10": expanded,
            "old_summary": old_sum,
            "new_summary": new_sum,
            "median_delta_ms": round(med_delta_ms, 3),
            "median_delta_pct": round(med_delta_pct, 2),
            "rss_delta_pct": round(rss_delta_pct, 2),
            "threshold_exceeded": ((med_delta_pct > 5.0 and med_delta_ms > 5.0) or rss_delta_pct > 10.0),
            "old_samples": old_samples,
            "new_samples": new_samples,
        }

    scenarios: dict[str, Any] = {}
    if rust_mode == "ON":
        for label, ds in [("small", ds_small), ("10k_sep", ds_10k_sep), ("10k_same", ds_10k_same)]:
            for sc in ("B", "D"):
                scenarios[f"ON_{label}_{sc}"] = run_paired(f"ON_{label}_{sc}", ds, sc)
    else:
        scenarios["OFF_small_B"] = run_paired("OFF_small_B", ds_small, "B")
        scenarios["OFF_10k_sep_A"] = run_paired("OFF_10k_sep_A", ds_10k_sep, "A")
        scenarios["OFF_10k_sep_B"] = run_paired("OFF_10k_sep_B", ds_10k_sep, "B")
        scenarios["OFF_10k_same_A"] = run_paired("OFF_10k_same_A", ds_10k_same, "A")

    # Also measure static FPGACACHE5 disk-cache hit & repeated in-project `-o result.json .` (new CLI)
    static_cache_old = bench_work / "fpgacache5_old"
    static_cache_new = bench_work / "fpgacache5_new"
    shutil.rmtree(static_cache_old, ignore_errors=True)
    shutil.rmtree(static_cache_new, ignore_errors=True)
    inc_sep = ds_10k_sep / "include"
    base_static_args = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "-I", str(inc_sep)]
    run_cli_once(old_cli, base_static_args + ["--cache-dir", str(static_cache_old), str(ds_10k_sep / "src")])
    run_cli_once(new_cli, base_static_args + ["--cache-dir", str(static_cache_new), str(ds_10k_sep / "src")])
    sc_old_s: list[dict[str, Any]] = []
    sc_new_s: list[dict[str, Any]] = []
    for r in range(base_rounds):
        order = [("old", old_cli, static_cache_old), ("new", new_cli, static_cache_new)] if r % 2 == 0 else [("new", new_cli, static_cache_new), ("old", old_cli, static_cache_old)]
        for side, cli_bin, cdir in order:
            rc, wms, rss, _, _ = run_cli_once(cli_bin, base_static_args + ["--cache-dir", str(cdir), str(ds_10k_sep / "src")])
            (sc_old_s if side == "old" else sc_new_s).append({"round": r, "rc": rc, "wall_ms": round(wms, 3), "peak_rss_bytes": rss})
    sc_old_sum = summarize_samples(sc_old_s)
    sc_new_sum = summarize_samples(sc_new_s)
    sc_d_ms = sc_new_sum["wall_ms_median"] - sc_old_sum["wall_ms_median"]
    sc_d_pct = (sc_d_ms / max(sc_old_sum["wall_ms_median"], 0.001)) * 100.0
    sc_r_pct = ((sc_new_sum["rss_bytes_median"] - sc_old_sum["rss_bytes_median"]) / max(sc_old_sum["rss_bytes_median"], 1)) * 100.0
    scenarios[f"{rust_mode}_10k_sep_static_disk_cache_hit"] = {
        "scenario": f"{rust_mode}_10k_sep_static_disk_cache_hit",
        "rounds": len(sc_new_s),
        "old_summary": sc_old_sum,
        "new_summary": sc_new_sum,
        "median_delta_ms": round(sc_d_ms, 3),
        "median_delta_pct": round(sc_d_pct, 2),
        "rss_delta_pct": round(sc_r_pct, 2),
        "threshold_exceeded": ((sc_d_pct > 5.0 and sc_d_ms > 5.0) or sc_r_pct > 10.0),
    }

    # In-project repeated `-o result.json .` on 10k_sep/src (note: frozen M3-B fails Run 2 due to R04, so old uses external path)
    ext_out_old = bench_work / "old_ext_result.json"
    inproj_out_new = ds_10k_sep / "src" / "result.json"
    if inproj_out_new.exists():
        inproj_out_new.unlink()
    run_cli_once(old_cli, base_static_args + ["-o", str(ext_out_old), "."], cwd=ds_10k_sep / "src")
    run_cli_once(new_cli, base_static_args + ["-o", "result.json", "."], cwd=ds_10k_sep / "src")
    ip_old_s: list[dict[str, Any]] = []
    ip_new_s: list[dict[str, Any]] = []
    for r in range(base_rounds):
        order = [("old", old_cli), ("new", new_cli)] if r % 2 == 0 else [("new", new_cli), ("old", old_cli)]
        for side, cli_bin in order:
            if side == "old":
                rc, wms, rss, _, _ = run_cli_once(cli_bin, base_static_args + ["-o", str(ext_out_old), "."], cwd=ds_10k_sep / "src")
            else:
                rc, wms, rss, _, _ = run_cli_once(cli_bin, base_static_args + ["-o", "result.json", "."], cwd=ds_10k_sep / "src")
            assert rc == 0, f"inproj_repeated_output failed on {side}: rc={rc}"
            (ip_old_s if side == "old" else ip_new_s).append({"round": r, "rc": rc, "wall_ms": round(wms, 3), "peak_rss_bytes": rss})
    if inproj_out_new.exists():
        inproj_out_new.unlink()
    ip_old_sum = summarize_samples(ip_old_s)
    ip_new_sum = summarize_samples(ip_new_s)
    ip_d_ms = ip_new_sum["wall_ms_median"] - ip_old_sum["wall_ms_median"]
    ip_d_pct = (ip_d_ms / max(ip_old_sum["wall_ms_median"], 0.001)) * 100.0
    ip_r_pct = ((ip_new_sum["rss_bytes_median"] - ip_old_sum["rss_bytes_median"]) / max(ip_old_sum["rss_bytes_median"], 1)) * 100.0
    scenarios[f"{rust_mode}_10k_sep_inproj_repeated_output"] = {
        "scenario": f"{rust_mode}_10k_sep_inproj_repeated_output",
        "rounds": len(ip_new_s),
        "old_summary": ip_old_sum,
        "new_summary": ip_new_sum,
        "median_delta_ms": round(ip_d_ms, 3),
        "median_delta_pct": round(ip_d_pct, 2),
        "rss_delta_pct": round(ip_r_pct, 2),
        "threshold_exceeded": ((ip_d_pct > 5.0 and ip_d_ms > 5.0) or ip_r_pct > 10.0),
    }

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
        rc_c, _, _, out_c, _ = run_cli_once(new_cli, make_args(ds_10k_sep, "D", spy_cache, yosys_exe=spy_bin), env=env_c)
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
            rc_d, _, _, out_d, _ = run_cli_once(new_cli, make_args(ds_10k_sep, "D", spy_cache, yosys_exe=spy_bin), env=env_d)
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

    return {
        "rust_mode": rust_mode,
        "base_rounds": base_rounds,
        "baseline_commit": "2398ecc9006c43f09e79a14aadeb470be9e2e0a9",
        "scenarios": scenarios,
        "spy_hot_d_verification": spy_results,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-cli", default="")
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
    work = pathlib.Path(args.work_dir) if args.work_dir else pathlib.Path(tempfile.mkdtemp(prefix="m3br_win_verify_"))
    work.mkdir(parents=True, exist_ok=True)
    owned_work = not bool(args.work_dir)

    new_cli = pathlib.Path(args.new_cli)
    old_cli = pathlib.Path(args.old_cli) if args.old_cli else None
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

        paired = None
        if old_cli and old_cli.is_file():
            paired = run_paired_benchmarks(work, new_cli, old_cli, yosys_bin, spy_bin, args.rust_mode, args.rounds)
            (out_dir / "windows_paired_benchmarks_m3br_vs_m3b.json").write_text(json.dumps(paired, indent=2), encoding="utf-8")

        summary = {
            "platform": platform.platform(),
            "rust_mode": args.rust_mode,
            "binary_hygiene_clean": hygiene["all_clean"],
            "r05_all_passed": r05["all_passed"],
            "r01_to_r04_all_passed": r01_04["all_passed"],
            "paired_bench_ran": paired is not None,
            "spy_zero_spawn_confirmed": (
                paired["spy_hot_d_verification"].get("all_zero_spawn_confirmed")
                if (paired and args.rust_mode == "ON")
                else None
            ),
        }
        (out_dir / "m3br_windows_verify_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
        print(json.dumps(summary, indent=2))

        ok = summary["binary_hygiene_clean"] and summary["r05_all_passed"] and summary["r01_to_r04_all_passed"]
        if args.rust_mode == "ON" and paired is not None:
            ok = ok and bool(summary["spy_zero_spawn_confirmed"])
        return 0 if ok else 1
    finally:
        if owned_work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
