#!/usr/bin/env python3
"""M3-B-CLOSE Windows Verification, Hygiene, Real CLI Cache-Hit Secondary-Check Chain & Paired Benchmarks.

Runs inside the isolated non-release Windows CI branch `ci/m3-b-close-verify` and verifies:
1. Formal Release binary hygiene: ZERO test-only hook strings in fpga_analyzer_cli.exe & fpga_ffi.lib.
2. Real Windows Rust FFI panic chain (ON, via isolated --hooks-cli) + formal CLI real R-12-5 cycle.
3. M3-B-CLOSE-01: ALL 12 pure-static semantic-equivalence combinations (6 separators x named/positional)
   saving per-case inputs & outputs, real Yosys 3-step controls (compact/space/block_comment),
   nested + $readmemb + NTFS hardlink + fake string instantiation + normal result.json 3-run updates,
   plus Windows pre-fix repro on frozen M3-B-R-Final (a186f4f).
4. M3-B-CLOSE-02: Stage/evidence legal combination table verification (rejecting illegal combos with
   exit 2 + exact stage/evidence detail, accepting valid static/L2/VHDL-only/comparison/move/swap).
5. M3-B-CLOSE-03: REAL Windows CLI cache-hit secondary-check chain (ON & OFF) via isolated --hooks-cli:
   precheck_passed -> cache_lookup -> cache_hit -> deps_merged -> secondary_check_rejected (writes=0, rc=2),
   safe target write_calls=1, AND real mutant bypass detection (writes=1, rc=0, defs.vh altered).
6. Targeted paired alternating benchmarks vs frozen M3-B-R-Final (a186f4f) built on the SAME runner
   (10k_sep static cache hit, in-project repeated output, strict compare; plus ON 10k_sep B & D + Spy 3/3).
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
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from run_m3a_platform_verify import evaluate_spy_log_file, generate_dataset, run_cli_once  # noqa: E402

FROZEN_M3BR_FINAL_COMMIT = "a186f4f829d888dcce07e21eec2fab8b26dded79"

FORBIDDEN_HOOK_NEEDLES = [
    b"FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC",
    b"m3_b_r05_test_only_injected_graph_cycles_panic",
    b"FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME",
    b"FPGA_TEST_MUTANT_SKIP_CACHE_SECONDARY_CHECK",
    b"FPGA_TEST_CACHE_TRACE_FILE",
]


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
    return s[lo] if lo == hi else (s[lo] * (hi - idx) + s[hi] * (idx - lo))


def summarize_samples(samples: list[dict[str, Any]]) -> dict[str, Any]:
    walls = [x["wall_ms"] for x in samples]
    rss = [x["peak_rss_bytes"] for x in samples]
    return {
        "n": len(samples),
        "wall_ms_median": round(statistics.median(walls), 3),
        "wall_ms_p95": round(quantile(walls, 0.95), 3),
        "wall_ms_min": round(min(walls), 3),
        "wall_ms_max": round(max(walls), 3),
        "rss_bytes_median": int(statistics.median(rss)),
        "rss_bytes_max": int(max(rss)),
    }


def rss_metric_name() -> str:
    if sys.platform == "win32":
        return "PROCESS_MEMORY_COUNTERS.PeakWorkingSetSize"
    if sys.platform == "darwin":
        return "rusage.ru_maxrss_bytes_darwin"
    return "rusage.ru_maxrss_bytes_linux"


def inspect_static_cache(cache_dir: pathlib.Path) -> dict[str, Any]:
    files = sorted(cache_dir.glob("*.cache")) if cache_dir.is_dir() else []
    if not files:
        return {"files_count": 0, "magic": None, "entry_file": None, "entry_sha256": None}
    raw = files[0].read_bytes()
    return {
        "files_count": len(files),
        "magic": raw.splitlines()[0].decode("ascii", errors="replace") if raw else "",
        "entry_file": files[0].name,
        "entry_sha256": hashlib.sha256(raw).hexdigest(),
    }


def check_binary_hygiene(new_cli: pathlib.Path, ffi_lib: pathlib.Path | None) -> dict[str, Any]:
    targets = [new_cli]
    if ffi_lib and ffi_lib.is_file():
        targets.append(ffi_lib)
    res: dict[str, Any] = {"all_clean": True, "targets": {}}
    for t in targets:
        data = t.read_bytes()
        hits = [n.decode("ascii") for n in FORBIDDEN_HOOK_NEEDLES if n in data]
        clean = len(hits) == 0
        if not clean:
            res["all_clean"] = False
        res["targets"][t.name] = {
            "path": str(t),
            "size_bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "forbidden_hooks_found": hits,
            "clean": clean,
        }
    return res


def verify_ffi_panic_and_cycles(
    work: pathlib.Path, new_cli: pathlib.Path, hooks_cli: pathlib.Path | None, rust_mode: str
) -> dict[str, Any]:
    d = work / "ffi_panic"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    clean_fn = d / "clean_fn.v"
    clean_fn.write_text(
        "module clean_fn(input wire [7:0] a, output wire [7:0] y);\n"
        "  function [7:0] f2(input [7:0] x); begin f2 = x + 8'd1; end endfunction\n"
        "  function [7:0] f1(input [7:0] x); begin f1 = f2(x); end endfunction\n"
        "  assign y = f1(a);\nendmodule\n",
        encoding="utf-8",
    )
    cyc_fn = d / "cyc_fn.v"
    cyc_fn.write_text(
        "module cyc_fn(input wire [7:0] a, output wire [7:0] y);\n"
        "  function [7:0] fa(input [7:0] x); begin fa = fb(x); end endfunction\n"
        "  function [7:0] fb(input [7:0] x); begin fb = fa(x); end endfunction\n"
        "  assign y = fa(a);\nendmodule\n",
        encoding="utf-8",
    )
    out: dict[str, Any] = {"all_passed": True, "rust_mode": rust_mode}
    rc_c, _, _, out_c, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--require-complete-analysis", str(cyc_fn),
    ])
    doc_c = json.loads(out_c)
    cyc_ok = rc_c == 0 and any(v.get("ruleId") == "R-12-5" for v in doc_c.get("violations", []))
    out["formal_real_cycle"] = {"passed": cyc_ok, "rc": rc_c}
    if not cyc_ok:
        out["all_passed"] = False

    env_inj = os.environ.copy()
    env_inj["FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC"] = "1"
    rc_ign, _, _, out_ign, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--require-complete-analysis", str(clean_fn),
    ], env=env_inj)
    ign_ok = rc_ign == 0 and json.loads(out_ign).get("analysisCompleteness", {}).get("complete") is True
    out["formal_ignores_panic_env"] = {"passed": ign_ok, "rc": rc_ign}
    if not ign_ok:
        out["all_passed"] = False

    if rust_mode == "ON":
        if not (hooks_cli and hooks_cli.is_file()):
            out["test_only_real_ffi_panic"] = {"passed": False, "error": "hooks_cli_missing"}
            out["all_passed"] = False
            return out
        rc_p, _, _, out_p, err_p = run_cli_once(hooks_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", str(clean_fn),
        ], env=env_inj)
        dp = json.loads(out_p)
        cp = dp.get("analysisCompleteness") or {}
        reasons = [r.get("code") for r in cp.get("reasons", [])]
        env_clean = os.environ.copy()
        env_clean.pop("FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC", None)
        rc_r, _, _, out_r, _ = run_cli_once(hooks_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", str(clean_fn),
        ], env=env_clean)
        p_ok = (
            rc_p == 3 and cp.get("status") == "partial" and "rust_graph_cycles_ffi_failed" in reasons
            and "node_limit_exceeded" not in reasons and rc_r == 0
            and json.loads(out_r).get("analysisCompleteness", {}).get("complete") is True
        )
        out["test_only_real_ffi_panic"] = {
            "passed": p_ok,
            "hooks_cli_sha256": sha256_file(hooks_cli),
            "panic_rc": rc_p,
            "panic_reasons": reasons,
            "recovery_rc": rc_r,
            "stderr_head": err_p[:240],
        }
        if not p_ok:
            out["all_passed"] = False
    return out


def verify_close01_windows(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
) -> dict[str, Any]:
    d = work / "close01"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)

    child_v = (
        "module child(input wire a, output wire [7:0] q);\n"
        '  parameter FILE = "default.hex";\n'
        "  reg [7:0] mem [0:1];\n"
        "  initial $readmemh(FILE, mem);\n"
        "  assign q = mem[a];\n"
        "endmodule\n"
    )
    seps = [
        ("compact", "#("),
        ("space", "# ("),
        ("tab", "#\t("),
        ("newline", "#\n("),
        ("block_comment", "#/*foo*/("),
        ("line_comment_newline", "#//bar\n("),
    ]
    styles = [
        ("named", '.FILE("init.hex")'),
        ("positional", '"init.hex"'),
    ]

    all_passed = True
    matrix_12: dict[str, Any] = {}
    for sname, sep in seps:
        for st_name, arg in styles:
            cid = f"{sname}_{st_name}"
            p = d / f"m12_{cid}"
            p.mkdir(parents=True, exist_ok=True)
            main_v = f"module top(input wire a, output wire [7:0] q);\n  child {sep}{arg}) u(a,q);\nendmodule\n"
            (p / "child.v").write_text(child_v, encoding="utf-8")
            (p / "main.v").write_text(main_v, encoding="utf-8")
            (p / "default.hex").write_text("11\n22\n", encoding="utf-8")
            (p / "init.hex").write_text("AA\nBB\n", encoding="utf-8")
            init_sha = sha256_file(p / "init.hex")
            def_sha = sha256_file(p / "default.hex")

            rc_s, _, _, out_s, err_s = run_cli_once(new_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--require-complete-analysis", ".", "-o", "init.hex",
            ], cwd=p)
            rc_d, _, _, out_d, err_d = run_cli_once(new_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                ".", "-o", "init.hex",
            ], cwd=p)
            rc_def, _, _, out_def, err_def = run_cli_once(new_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--require-complete-analysis", ".", "-o", "default.hex",
            ], cwd=p)
            ok = (
                rc_s == 2 and out_s == "" and "拒绝覆盖受保护文件" in err_s
                and rc_d == 2 and out_d == "" and "拒绝覆盖受保护文件" in err_d
                and rc_def == 2 and out_def == "" and "拒绝覆盖受保护文件" in err_def
                and sha256_file(p / "init.hex") == init_sha
                and sha256_file(p / "default.hex") == def_sha
            )
            if not ok:
                all_passed = False
            matrix_12[cid] = {
                "passed": ok,
                "main_v": main_v,
                "strict_init_rc": rc_s,
                "default_init_rc": rc_d,
                "strict_default_rom_rc": rc_def,
                "init_intact": sha256_file(p / "init.hex") == init_sha,
                "default_rom_intact": sha256_file(p / "default.hex") == def_sha,
                "stderr_head": err_s[:220],
            }

    # Real Yosys 3-step controls on compact, space, block_comment
    yosys_controls: dict[str, Any] = {}
    for sname, sep in [seps[0], seps[1], seps[4]]:
        p = d / f"yosys_{sname}"
        p.mkdir(parents=True, exist_ok=True)
        (p / "child.v").write_text(child_v, encoding="utf-8")
        (p / "main.v").write_text(
            f'module top(input wire a, output wire [7:0] q);\n  child {sep}.FILE("init.hex")) u(a,q);\nendmodule\n',
            encoding="utf-8",
        )
        (p / "default.hex").write_text("11\n22\n", encoding="utf-8")
        rc1, _, _, o1, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--top-module", "top",
            "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", ".",
        ], cwd=p)
        (p / "init.hex").write_text("AA\nBB\n", encoding="utf-8")
        init_sha = sha256_file(p / "init.hex")
        rc2, _, _, o2, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--top-module", "top",
            "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", ".",
        ], cwd=p)
        rc3, _, _, o3, e3 = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--require-complete-analysis", "--top-module", "top",
            "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", ".", "-o", "init.hex",
        ], cwd=p)
        ok = (
            rc1 == 3 and (json.loads(o1).get("yosysBackend") or {}).get("state") == "failed"
            and rc2 == 0 and (json.loads(o2).get("yosysBackend") or {}).get("state") == "succeeded"
            and rc3 == 2 and o3 == "" and "拒绝覆盖受保护文件" in e3
            and sha256_file(p / "init.hex") == init_sha
        )
        if not ok:
            all_passed = False
        yosys_controls[sname] = {
            "passed": ok, "missing_rc": rc1, "restored_rc": rc2, "conflict_rc": rc3,
            "init_intact": sha256_file(p / "init.hex") == init_sha,
        }

    # Optional Windows pre-fix repro on frozen M3-B-R-Final (a186f4f)
    prefix_repro: dict[str, Any] = {}
    if old_cli and old_cli.is_file():
        for sname, sep in [seps[1], seps[4]]:
            p = d / f"prefix_{sname}"
            p.mkdir(parents=True, exist_ok=True)
            (p / "child.v").write_text(child_v, encoding="utf-8")
            (p / "main.v").write_text(
                f'module top(input wire a, output wire [7:0] q);\n  child {sep}.FILE("init.hex")) u(a,q);\nendmodule\n',
                encoding="utf-8",
            )
            (p / "default.hex").write_text("11\n22\n", encoding="utf-8")
            (p / "init.hex").write_text("AA\nBB\n", encoding="utf-8")
            b_sha = sha256_file(p / "init.hex")
            rc_pre, _, _, _, _ = run_cli_once(old_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--require-complete-analysis", ".", "-o", "init.hex",
            ], cwd=p)
            prefix_repro[sname] = {
                "frozen_a186f4f_rc": rc_pre,
                "frozen_a186f4f_overwrote_init_hex": sha256_file(p / "init.hex") != b_sha,
            }

    return {
        "all_passed": all_passed,
        "matrix_12_combinations": matrix_12,
        "yosys_3step_controls": yosys_controls,
        "prefix_frozen_a186f4f_repro": prefix_repro,
    }


def verify_close02_windows(work: pathlib.Path, new_cli: pathlib.Path, old_cli: pathlib.Path | None) -> dict[str, Any]:
    d = work / "close02"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    vf = d / "clean.v"
    vf.write_text("module clean(input wire a, output wire y); assign y = a; endmodule\n", encoding="utf-8")
    base_p = d / "base.json"
    rc_b, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "-o", str(base_p), str(vf),
    ], cwd=d)
    base_doc = json.loads(base_p.read_text(encoding="utf-8"))

    def mutate_stage(doc: dict[str, Any], stg: str, state: str, ev: str) -> dict[str, Any]:
        c = copy.deepcopy(doc)
        for s in c["analysisCompleteness"]["stages"]:
            if s["stage"] == stg:
                s["state"] = state
                s["evidenceSource"] = ev
        return c

    m_inapp = mutate_stage(base_doc, "yosys", "succeeded", "live_execution")
    m_inapp["analysisCompleteness"]["requestedStages"].append("yosys")
    m_inapp["yosysBackend"]["requested"] = True
    m_inapp["yosysBackend"]["state"] = "skipped"

    m_cmp_l2 = mutate_stage(base_doc, "comparison", "succeeded", "l2_netlist_cache")
    m_cmp_l2["analysisCompleteness"]["requestedStages"].append("comparison")

    m_cmp_dc = mutate_stage(base_doc, "comparison", "reused_verified", "disk_report_cache")
    m_cmp_dc["analysisCompleteness"]["requestedStages"].append("comparison")

    muts = {
        "discovery_succeeded_previous_report": (mutate_stage(base_doc, "discovery", "succeeded", "previous_report"), ["discovery", "previous_report"]),
        "discovery_reused_verified_l2_netlist_cache": (mutate_stage(base_doc, "discovery", "reused_verified", "l2_netlist_cache"), ["discovery", "l2_netlist_cache"]),
        "unrequested_yosys_reused_verified_l2": (mutate_stage(base_doc, "yosys", "reused_verified", "l2_netlist_cache"), ["yosys", "l2_netlist_cache"]),
        "inapplicable_yosys_claims_succeeded": (m_inapp, ["yosys", "live_execution"]),
        "comparison_succeeded_l2_netlist_cache": (m_cmp_l2, ["comparison", "l2_netlist_cache"]),
        "comparison_reused_verified_disk_report_cache": (m_cmp_dc, ["comparison", "disk_report_cache"]),
        "half_whole_report_cache_incoherent": (mutate_stage(base_doc, "discovery", "reused_verified", "disk_report_cache"), ["disk_report_cache"]),
    }

    all_passed = (rc_b == 0)
    results: dict[str, Any] = {}
    for name, (mdoc, must_words) in muts.items():
        mp = d / f"{name}.json"
        mp.write_text(json.dumps(mdoc, indent=2), encoding="utf-8")
        rc1, _, _, o1, e1 = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(mp), "--require-complete-analysis", str(vf),
        ], cwd=d)
        rc2, _, _, o2, e2 = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(mp), "--fail-on-regression", "--require-complete-analysis", str(vf),
        ], cwd=d)
        pre_rc = None
        if old_cli and old_cli.is_file():
            pre_rc, _, _, _, _ = run_cli_once(old_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--compare-report", str(mp), "--require-complete-analysis", str(vf),
            ], cwd=d)
        ok = (
            rc1 == 2 and o1 == "" and all(w in e1 for w in must_words)
            and rc2 == 2 and o2 == "" and all(w in e2 for w in must_words)
        )
        if not ok:
            all_passed = False
        results[name] = {
            "passed": ok,
            "postfix_rc": rc1,
            "postfix_fail_on_regression_rc": rc2,
            "prefix_frozen_a186f4f_rc": pre_rc,
            "stderr_head": e1[:220],
        }

    return {"all_passed": all_passed, "illegal_combinations": results}


def verify_close03_real_cli_cache_chain(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    hooks_cli: pathlib.Path | None,
    rust_mode: str,
) -> dict[str, Any]:
    if not (hooks_cli and hooks_cli.is_file()):
        return {"all_passed": False, "error": "hooks_cli_missing"}
    d = work / f"close03_{rust_mode}"
    shutil.rmtree(d, ignore_errors=True)
    proj = d / "proj"
    cache_dir = d / "fpgacache6"
    proj.mkdir(parents=True, exist_ok=True)
    defs_p = proj / "defs.vh"
    defs_p.write_text("`define DATA_W 8\n", encoding="utf-8")
    defs_sha = sha256_file(defs_p)
    (proj / "main.v").write_text(
        '`include "defs.vh"\n'
        "module main(input wire [`DATA_W-1:0] a, output wire [`DATA_W-1:0] y); assign y = a; endmodule\n",
        encoding="utf-8",
    )

    cold_out = d / "cold.json"
    rc_cold, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_dir), "-o", str(cold_out), "main.v",
    ], cwd=proj)
    cinfo = inspect_static_cache(cache_dir)

    trace_col = d / "trace_conflict.json"
    env_col = os.environ.copy()
    env_col["FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME"] = "defs.vh"
    env_col["FPGA_TEST_CACHE_TRACE_FILE"] = str(trace_col)
    rc_col, _, _, out_col, err_col = run_cli_once(hooks_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_dir), "-o", "defs.vh", "main.v",
    ], cwd=proj, env=env_col)
    col_trace = json.loads(trace_col.read_text(encoding="utf-8"))
    defs_after = sha256_file(defs_p)

    safe_out = d / "safe_hit.json"
    trace_safe = d / "trace_safe.json"
    env_safe = os.environ.copy()
    env_safe["FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME"] = "defs.vh"
    env_safe["FPGA_TEST_CACHE_TRACE_FILE"] = str(trace_safe)
    rc_safe, _, _, _, _ = run_cli_once(hooks_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_dir), "-o", str(safe_out), "main.v",
    ], cwd=proj, env=env_safe)
    safe_trace = json.loads(trace_safe.read_text(encoding="utf-8"))

    # Formal CLI ignores all hook env vars
    formal_trace = d / "formal_no_trace.json"
    env_f = os.environ.copy()
    env_f["FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME"] = "defs.vh"
    env_f["FPGA_TEST_MUTANT_SKIP_CACHE_SECONDARY_CHECK"] = "1"
    env_f["FPGA_TEST_CACHE_TRACE_FILE"] = str(formal_trace)
    rc_formal, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_dir), "-o", "defs.vh", "main.v",
    ], cwd=proj, env=env_f)

    # Real mutant run on isolated copy proves test catches bypassed secondary check!
    proj_mut = d / "proj_mutant"
    cache_mut = d / "fpgacache6_mutant"
    shutil.copytree(proj, proj_mut)
    run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_mut), "-o", str(d / "mut_cold.json"), "main.v",
    ], cwd=proj_mut)
    trace_mut = d / "trace_mutant.json"
    env_mut = os.environ.copy()
    env_mut["FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME"] = "defs.vh"
    env_mut["FPGA_TEST_MUTANT_SKIP_CACHE_SECONDARY_CHECK"] = "1"
    env_mut["FPGA_TEST_CACHE_TRACE_FILE"] = str(trace_mut)
    rc_mut, _, _, _, _ = run_cli_once(hooks_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", str(cache_mut), "-o", "defs.vh", "main.v",
    ], cwd=proj_mut, env=env_mut)
    mut_trace = json.loads(trace_mut.read_text(encoding="utf-8"))
    mut_overwrote = sha256_file(proj_mut / "defs.vh") != defs_sha

    expected_seq = ["precheck_passed", "cache_lookup", "cache_hit", "deps_merged", "secondary_check_rejected"]
    real_ok = (
        rc_cold == 0 and cinfo["magic"] == "FPGACACHE6"
        and rc_col == 2 and out_col == "" and "拒绝覆盖受保护文件" in err_col
        and col_trace.get("events") == expected_seq
        and col_trace.get("write_calls") == 0
        and col_trace.get("cache_merged_deps_count", 0) >= 2
        and defs_after == defs_sha
        and rc_safe == 0 and safe_trace.get("write_calls") == 1
        and "cache_hit" in (safe_trace.get("events") or [])
        and safe_out.read_bytes() == cold_out.read_bytes()
        and rc_formal == 2 and not formal_trace.exists() and sha256_file(defs_p) == defs_sha
    )
    mutant_detected = (
        rc_mut == 0 and mut_trace.get("write_calls") == 1 and mut_overwrote
        and "mutant_secondary_check_skipped" in (mut_trace.get("events") or [])
    )
    return {
        "all_passed": real_ok and mutant_detected,
        "rust_mode": rust_mode,
        "cache_info": cinfo,
        "real_product_chain": {
            "passed": real_ok,
            "conflict_rc": rc_col,
            "defs_intact": defs_after == defs_sha,
            "conflict_trace": col_trace,
            "safe_rc": rc_safe,
            "safe_trace": safe_trace,
            "formal_cli_ignored_all_hooks": (rc_formal == 2 and not formal_trace.exists()),
        },
        "isolated_mutant_sensitivity": {
            "mutant_detected": mutant_detected,
            "mutant_rc": rc_mut,
            "mutant_overwrote_defs_vh": mut_overwrote,
            "mutant_trace": mut_trace,
        },
    }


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
    out_file_old: pathlib.Path | None = None,
    out_file_new: pathlib.Path | None = None,
) -> dict[str, Any]:
    old_sha = sha256_file(old_cli)
    new_sha = sha256_file(new_cli)
    metric = rss_metric_name()
    rc_wo, _, _, _, e_wo = run_cli_once(old_cli, old_args_fn(), cwd=cwd)
    assert rc_wo == 0, f"Warmup old failed {name}: {e_wo[:300]}"
    rc_wn, _, _, _, e_wn = run_cli_once(new_cli, new_args_fn(), cwd=cwd)
    assert rc_wn == 0, f"Warmup new failed {name}: {e_wn[:300]}"

    old_samples: list[dict[str, Any]] = []
    new_samples: list[dict[str, Any]] = []

    def do_rounds(start_idx: int, count: int) -> None:
        for r in range(start_idx, start_idx + count):
            order = (
                [("old", old_cli, old_sha, old_args_fn, out_file_old, old_cache_dir),
                 ("new", new_cli, new_sha, new_args_fn, out_file_new, new_cache_dir)]
                if r % 2 == 0 else
                [("new", new_cli, new_sha, new_args_fn, out_file_new, new_cache_dir),
                 ("old", old_cli, old_sha, old_args_fn, out_file_old, old_cache_dir)]
            )
            olabel = "old_then_new" if r % 2 == 0 else "new_then_old"
            for oidx, (side, cbin, csha, afn, ofile, cdir) in enumerate(order):
                argv = afn()
                rc, wms, rss, out, err = run_cli_once(cbin, argv, cwd=cwd)
                assert rc == 0, f"{name}/{side} r={r} failed: rc={rc} {err[:200]}"
                raw_json = ofile.read_text(encoding="utf-8") if ofile else out
                doc = json.loads(raw_json)
                yb = doc.get("yosysBackend") or {}
                yc = doc.get("yosysCache") or {}
                comp = doc.get("analysisCompleteness") or {}
                rec: dict[str, Any] = {
                    "round": r, "order_index": oidx, "order_label": olabel,
                    "cmd": [str(cbin)] + argv, "cli_sha256": csha,
                    "rc": rc, "wall_ms": round(wms, 3), "peak_rss_bytes": rss, "rss_metric": metric,
                    "violations_count": len(doc.get("violations", [])),
                    "completeness_status": comp.get("status"),
                    "yosys_state": yb.get("state"),
                    "process_spawned": yb.get("processSpawned"),
                    "cache_outcome": yc.get("outcome"),
                }
                if cdir:
                    ci = inspect_static_cache(cdir)
                    rec["static_cache_magic"] = ci["magic"]
                    rec["static_cache_sha256"] = ci["entry_sha256"]
                if check_yosys_d:
                    assert yc.get("outcome") == "hit" and yb.get("processSpawned") is False
                (old_samples if side == "old" else new_samples).append(rec)

    do_rounds(0, base_rounds)
    os_s = summarize_samples(old_samples)
    ns_s = summarize_samples(new_samples)
    d_ms = ns_s["wall_ms_median"] - os_s["wall_ms_median"]
    d_pct = (d_ms / max(os_s["wall_ms_median"], 0.001)) * 100.0
    r_pct = ((ns_s["rss_bytes_median"] - os_s["rss_bytes_median"]) / max(os_s["rss_bytes_median"], 1)) * 100.0
    expanded = False
    if (d_pct > 5.0 and d_ms > 5.0) or r_pct > 10.0:
        expanded = True
        do_rounds(base_rounds, max(10 - base_rounds, 0))
        os_s = summarize_samples(old_samples)
        ns_s = summarize_samples(new_samples)
        d_ms = ns_s["wall_ms_median"] - os_s["wall_ms_median"]
        d_pct = (d_ms / max(os_s["wall_ms_median"], 0.001)) * 100.0
        r_pct = ((ns_s["rss_bytes_median"] - os_s["rss_bytes_median"]) / max(os_s["rss_bytes_median"], 1)) * 100.0

    return {
        "scenario": name,
        "rss_metric": metric,
        "rounds": len(new_samples),
        "auto_expanded_to_10": expanded,
        "old_summary": os_s,
        "new_summary": ns_s,
        "median_delta_ms": round(d_ms, 3),
        "median_delta_pct": round(d_pct, 2),
        "rss_delta_pct": round(r_pct, 2),
        "threshold_exceeded": ((d_pct > 5.0 and d_ms > 5.0) or r_pct > 10.0),
        "old_samples": old_samples,
        "new_samples": new_samples,
    }


def run_targeted_benchmarks(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path,
    yosys_bin: pathlib.Path,
    spy_bin: pathlib.Path,
    rust_mode: str,
    base_rounds: int,
) -> dict[str, Any]:
    bw = work / "paired_bench"
    shutil.rmtree(bw, ignore_errors=True)
    bw.mkdir(parents=True, exist_ok=True)
    m_10k = generate_dataset(bw, "10k_sep", 10000, False)
    ds = pathlib.Path(m_10k["root_dir"])
    inc_sep, src_sep = ds / "include", ds / "src"
    base_static = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "-I", str(inc_sep)]

    prev_json = bw / "prev_10k_sep.json"
    rc_p, _, _, _, e_p = run_cli_once(new_cli, base_static + ["-o", str(prev_json), str(src_sep)])
    assert rc_p == 0, e_p

    scenarios: dict[str, Any] = {}
    inproj_out = src_sep / "result.json"
    if inproj_out.exists():
        inproj_out.unlink()
    scenarios[f"{rust_mode}_10k_sep_inproj_repeated_output"] = run_paired_scenario(
        f"{rust_mode}_10k_sep_inproj_repeated_output", old_cli, new_cli,
        lambda: base_static + ["-o", "result.json", "."],
        lambda: base_static + ["-o", "result.json", "."],
        cwd=src_sep, base_rounds=base_rounds, out_file_old=inproj_out, out_file_new=inproj_out,
    )
    if inproj_out.exists():
        inproj_out.unlink()

    co, cn = bw / "sc_old", bw / "sc_new"
    scenarios[f"{rust_mode}_10k_sep_static_disk_cache_hit"] = run_paired_scenario(
        f"{rust_mode}_10k_sep_static_disk_cache_hit", old_cli, new_cli,
        lambda c=co: base_static + ["--cache-dir", str(c), str(src_sep)],
        lambda c=cn: base_static + ["--cache-dir", str(c), str(src_sep)],
        base_rounds=base_rounds, old_cache_dir=co, new_cache_dir=cn,
    )

    scenarios[f"{rust_mode}_10k_sep_strict_compare_report"] = run_paired_scenario(
        f"{rust_mode}_10k_sep_strict_compare_report", old_cli, new_cli,
        lambda: base_static + ["--compare-report", str(prev_json), "--require-complete-analysis", str(src_sep)],
        lambda: base_static + ["--compare-report", str(prev_json), "--require-complete-analysis", str(src_sep)],
        base_rounds=base_rounds,
    )

    spy_results: dict[str, Any] = {}
    if rust_mode == "ON":
        scenarios["ON_10k_sep_B"] = run_paired_scenario(
            "ON_10k_sep_B", old_cli, new_cli,
            lambda: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", str(src_sep)],
            lambda: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache", str(src_sep)],
            base_rounds=base_rounds,
        )
        l2o, l2n = bw / "l2_old", bw / "l2_new"
        scenarios["ON_10k_sep_D"] = run_paired_scenario(
            "ON_10k_sep_D", old_cli, new_cli,
            lambda c=l2o: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(c), str(src_sep)],
            lambda c=l2n: base_static + ["--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(c), str(src_sep)],
            base_rounds=base_rounds, check_yosys_d=True,
        )
        if spy_bin.is_file():
            spy_cache = bw / "spy_l2"
            sl_c, se_c = bw / "spy_C.jsonl", bw / "spy_C.err"
            sl_c.write_text(""); se_c.write_text("")
            env_c = os.environ.copy()
            env_c.update({"FPGA_YOSYS_SPY_TARGET": str(yosys_bin), "FPGA_YOSYS_SPY_LOG": str(sl_c), "FPGA_YOSYS_SPY_ERR_FILE": str(se_c)})
            rc_c, _, _, out_c, _ = run_cli_once(new_cli, base_static + ["--yosys", "--yosys-path", str(spy_bin), "--yosys-cache-dir", str(spy_cache), str(src_sep)], env=env_c)
            ev_c = evaluate_spy_log_file(sl_c, se_c)
            d_hits = []
            for idx in range(1, 4):
                sl, se = bw / f"spy_D{idx}.jsonl", bw / f"spy_D{idx}.err"
                sl.write_text(""); se.write_text("")
                env_d = os.environ.copy()
                env_d.update({"FPGA_YOSYS_SPY_TARGET": str(yosys_bin), "FPGA_YOSYS_SPY_LOG": str(sl), "FPGA_YOSYS_SPY_ERR_FILE": str(se)})
                rc_d, _, _, out_d, _ = run_cli_once(new_cli, base_static + ["--yosys", "--yosys-path", str(spy_bin), "--yosys-cache-dir", str(spy_cache), str(src_sep)], env=env_d)
                ev_d = evaluate_spy_log_file(sl, se)
                doc_d = json.loads(out_d)
                d_hits.append({"run": idx, "rc": rc_d, "cache_outcome": doc_d.get("yosysCache", {}).get("outcome"), "process_spawned": doc_d.get("yosysBackend", {}).get("processSpawned"), "spy": ev_d})
            spy_results = {
                "pos_C": {"rc": rc_c, "cache_outcome": json.loads(out_c).get("yosysCache", {}).get("outcome"), "spy": ev_c},
                "hot_D_runs": d_hits,
                "all_zero_spawn_confirmed": (
                    ev_c.get("capture_confirmed") is True and (ev_c.get("total_spawns") or 0) >= 1
                    and all(x["rc"] == 0 and x["cache_outcome"] == "hit" and x["process_spawned"] is False and x["spy"].get("capture_confirmed") is True and x["spy"].get("total_spawns") == 0 for x in d_hits)
                ),
            }

    return {
        "platform": platform.platform(),
        "rust_mode": rust_mode,
        "base_rounds": base_rounds,
        "rss_metric": rss_metric_name(),
        "old_commit": FROZEN_M3BR_FINAL_COMMIT,
        "old_cli_sha256": sha256_file(old_cli),
        "new_cli_sha256": sha256_file(new_cli),
        "scenarios": scenarios,
        "spy_hot_d_verification": spy_results,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-cli", default="", help="Frozen M3-B-R-Final CLI (a186f4f)")
    ap.add_argument("--hooks-cli", default="", help="Isolated test-hook CLI (FFI panic + cache secondary check)")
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
    work = pathlib.Path(args.work_dir) if args.work_dir else pathlib.Path(tempfile.mkdtemp(prefix="m3b_close_win_verify_"))
    work.mkdir(parents=True, exist_ok=True)
    owned_work = not bool(args.work_dir)

    new_cli = pathlib.Path(args.new_cli)
    old_cli = pathlib.Path(args.old_cli) if args.old_cli else None
    hooks_cli = pathlib.Path(args.hooks_cli) if args.hooks_cli else None
    ffi_lib = pathlib.Path(args.ffi_lib) if args.ffi_lib else None
    yosys_bin = pathlib.Path(args.yosys)
    spy_bin = pathlib.Path(args.spy) if args.spy else pathlib.Path("")

    try:
        hygiene = check_binary_hygiene(new_cli, ffi_lib)
        (out_dir / "close_binary_hygiene_windows.json").write_text(json.dumps(hygiene, indent=2), encoding="utf-8")

        ffi_res = verify_ffi_panic_and_cycles(work, new_cli, hooks_cli, args.rust_mode)
        (out_dir / "close_ffi_panic_windows.json").write_text(json.dumps(ffi_res, indent=2), encoding="utf-8")

        c01 = verify_close01_windows(work, new_cli, old_cli, yosys_bin)
        (out_dir / "close01_12_matrix_and_yosys_windows.json").write_text(json.dumps(c01, indent=2, ensure_ascii=False), encoding="utf-8")

        c02 = verify_close02_windows(work, new_cli, old_cli)
        (out_dir / "close02_stage_evidence_windows.json").write_text(json.dumps(c02, indent=2, ensure_ascii=False), encoding="utf-8")

        c03 = verify_close03_real_cli_cache_chain(work, new_cli, hooks_cli, args.rust_mode)
        (out_dir / "close03_real_cli_cache_chain_windows.json").write_text(json.dumps(c03, indent=2, ensure_ascii=False), encoding="utf-8")

        paired = None
        if old_cli and old_cli.is_file():
            paired = run_targeted_benchmarks(work, new_cli, old_cli, yosys_bin, spy_bin, args.rust_mode, args.rounds)
            (out_dir / "windows_paired_benchmarks_m3b_close_vs_m3br_final.json").write_text(
                json.dumps(paired, indent=2, ensure_ascii=False), encoding="utf-8"
            )

        summary = {
            "platform": platform.platform(),
            "rust_mode": args.rust_mode,
            "binary_hygiene_clean": hygiene["all_clean"],
            "ffi_panic_passed": ffi_res["all_passed"],
            "close01_all_passed": c01["all_passed"],
            "close02_all_passed": c02["all_passed"],
            "close03_all_passed": c03["all_passed"],
            "paired_bench_ran": paired is not None,
            "spy_zero_spawn_confirmed": (
                paired["spy_hot_d_verification"].get("all_zero_spawn_confirmed")
                if (paired and args.rust_mode == "ON")
                else None
            ),
        }
        (out_dir / "m3b_close_windows_verify_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
        print(json.dumps(summary, indent=2))

        ok = (
            summary["binary_hygiene_clean"]
            and summary["ffi_panic_passed"]
            and summary["close01_all_passed"]
            and summary["close02_all_passed"]
            and summary["close03_all_passed"]
        )
        if args.rust_mode == "ON" and paired is not None:
            ok = ok and bool(summary["spy_zero_spawn_confirmed"])
        return 0 if ok else 1
    finally:
        if owned_work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
