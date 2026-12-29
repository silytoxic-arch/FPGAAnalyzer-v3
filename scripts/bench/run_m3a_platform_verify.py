#!/usr/bin/env python3
"""Cross-platform M3-A-R synthetic benchmark, strict Spy zero-spawn verifier, and artifact runner.

Upgrades for M3-A-R04 / M3-A-R06:
- Exact per-process peak RSS (macOS `wait4` `ru_maxrss`, Windows `GetProcessMemoryInfo`)
- Both raw & LF-normalized dataset SHA-256 hashes (proving LF/CRLF equivalence)
- Strict non-deleted pre-created Spy capture windows (`pos_C` positive control + 3 consecutive
  fresh-process hot hits `D1..D3`) with dedicated `FPGA_YOSYS_SPY_ERR_FILE`, strict JSONL schema
  validation, full CLI exit-code & state checks, and full-JSON exclude-only business equivalence
  against uncached `ref_B`. Missing log files are NEVER treated as zero spawns!
"""

from __future__ import annotations

import argparse
import ctypes
import gzip
import hashlib
import json
import os
import pathlib
import platform
import shutil
import statistics
import subprocess
import sys
import threading
import time
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
GEN_SCRIPT = SCRIPT_DIR / "gen_hdl_workload.py"
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from compare_full_json_business import (  # noqa: E402
    compare_reports,
    compute_dataset_lf_and_raw_hashes,
)


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _query_windows_peak_rss_bytes(handle_int: int) -> int:
    class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", ctypes.c_uint32),
            ("PageFaultCount", ctypes.c_uint32),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    pmc = PROCESS_MEMORY_COUNTERS()
    pmc.cb = ctypes.sizeof(pmc)
    try:
        psapi = ctypes.WinDLL("psapi")
        psapi.GetProcessMemoryInfo.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(PROCESS_MEMORY_COUNTERS),
            ctypes.c_uint32,
        ]
        psapi.GetProcessMemoryInfo.restype = ctypes.c_int
        ok = psapi.GetProcessMemoryInfo(ctypes.c_void_p(handle_int), ctypes.byref(pmc), pmc.cb)
        if ok:
            return int(pmc.PeakWorkingSetSize)
    except Exception:
        pass
    return 0


def run_cli_once(
    cli: pathlib.Path,
    args: list[str],
    env: dict[str, str] | None = None,
    cwd: pathlib.Path | None = None,
) -> tuple[int, float, int, str, str]:
    """Run CLI once and return `(exit_code, wall_ms, peak_rss_bytes, stdout, stderr)`."""
    t0 = time.perf_counter()
    if sys.platform == "win32":
        proc = subprocess.Popen(
            [str(cli)] + args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            cwd=str(cwd) if cwd else None,
        )
        out_b, err_b = proc.communicate(timeout=300)
        wall_ms = (time.perf_counter() - t0) * 1000.0
        peak_rss = _query_windows_peak_rss_bytes(int(proc._handle))  # type: ignore[attr-defined]
        return (
            int(proc.returncode),
            wall_ms,
            peak_rss,
            out_b.decode("utf-8", errors="replace"),
            err_b.decode("utf-8", errors="replace"),
        )

    proc = subprocess.Popen(
        [str(cli)] + args,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        cwd=str(cwd) if cwd else None,
    )
    out_chunks: list[bytes] = []
    err_chunks: list[bytes] = []

    def _drain(pipe: Any, dst: list[bytes]) -> None:
        if pipe is not None:
            dst.append(pipe.read())
            pipe.close()

    t_out = threading.Thread(target=_drain, args=(proc.stdout, out_chunks))
    t_err = threading.Thread(target=_drain, args=(proc.stderr, err_chunks))
    t_out.start()
    t_err.start()
    t_out.join(timeout=300)
    t_err.join(timeout=300)
    _, status, ru = os.wait4(proc.pid, 0)
    wall_ms = (time.perf_counter() - t0) * 1000.0
    rc = os.waitstatus_to_exitcode(status)
    proc.returncode = rc
    peak_rss = int(ru.ru_maxrss) if sys.platform == "darwin" else int(ru.ru_maxrss) * 1024
    return (
        int(rc),
        wall_ms,
        peak_rss,
        b"".join(out_chunks).decode("utf-8", errors="replace"),
        b"".join(err_chunks).decode("utf-8", errors="replace"),
    )


def extract_digest(raw_json: str) -> dict[str, Any]:
    data = json.loads(raw_json)
    summary = data.get("summary") or {}
    yb = data.get("yosysBackend") or {}
    yc = data.get("yosysCache") or {}
    qg = data.get("qualityGate") or {}
    std = data.get("standard") or {}
    viols = data.get("violations") or []
    return {
        "filesAnalyzed": summary.get("filesAnalyzed"),
        "designUnits": summary.get("designUnits"),
        "violationsCount": len(viols),
        "timingsMs": summary.get("timingsMs"),
        "yosysRequested": yb.get("requested"),
        "yosysExecuted": yb.get("executed"),
        "yosysState": yb.get("state"),
        "yosysProcessSpawned": yb.get("processSpawned"),
        "yosysNetlistSource": yb.get("netlistSource"),
        "yosysParseStatus": yb.get("parseStatus"),
        "yosysAnalysisStatus": yb.get("analysisStatus"),
        "cacheOutcome": yc.get("outcome"),
        "cacheReason": yc.get("reason"),
        "qualityGateGrade": qg.get("grade"),
        "mandatoryViolations": qg.get("mandatoryViolations"),
        "assessmentsCount": len(std.get("assessments") or []),
    }


def evaluate_spy_log_file(
    spy_log_path: pathlib.Path,
    spy_err_path: pathlib.Path,
) -> dict[str, Any]:
    """Strictly parse and validate a pre-created Spy capture window.

    NEVER treats a missing log file or unreadable error channel as zero spawns!
    """
    if not spy_log_path.is_file():
        return {
            "capture_confirmed": False,
            "classification": "CAPTURE_UNCONFIRMED_MISSING_LOG",
            "reason": f"spy log file does not exist: {spy_log_path}",
            "total_spawns": None,
            "category_counts": {},
            "events": [],
        }
    if not spy_err_path.is_file():
        return {
            "capture_confirmed": False,
            "classification": "CAPTURE_UNCONFIRMED_MISSING_ERR_CHANNEL",
            "reason": f"spy err channel file does not exist: {spy_err_path}",
            "total_spawns": None,
            "category_counts": {},
            "events": [],
        }
    err_text = spy_err_path.read_text(encoding="utf-8", errors="replace").strip()
    if err_text:
        return {
            "capture_confirmed": False,
            "classification": "CAPTURE_ERROR_CHANNEL_NONEMPTY",
            "reason": f"spy error channel reported: {err_text[:300]}",
            "total_spawns": None,
            "category_counts": {},
            "events": [],
        }

    raw_text = spy_log_path.read_text(encoding="utf-8", errors="replace")
    events: list[dict[str, Any]] = []
    category_counts: dict[str, int] = {"elaborate": 0, "version": 0, "probe": 0, "other": 0}
    required_keys = {"ts_ns", "pid", "category", "target", "rc", "argv"}

    for idx, line in enumerate(raw_text.splitlines(), start=1):
        stripped = line.strip()
        if not stripped:
            continue
        try:
            rec = json.loads(stripped)
        except Exception as exc:
            return {
                "capture_confirmed": False,
                "classification": "CORRUPT_SPY_LOG",
                "reason": f"invalid JSON at line {idx}: {exc}",
                "total_spawns": None,
                "category_counts": category_counts,
                "events": events,
            }
        if not isinstance(rec, dict) or not required_keys.issubset(rec.keys()):
            return {
                "capture_confirmed": False,
                "classification": "CORRUPT_SPY_LOG",
                "reason": f"missing required spy schema keys at line {idx}",
                "total_spawns": None,
                "category_counts": category_counts,
                "events": events,
            }
        cat = str(rec.get("category", "other"))
        category_counts[cat] = category_counts.get(cat, 0) + 1
        events.append(rec)

    return {
        "capture_confirmed": True,
        "classification": "ZERO_SPAWNS" if len(events) == 0 else "SPAWNS_RECORDED",
        "reason": "ok",
        "total_spawns": len(events),
        "category_counts": category_counts,
        "events": events,
    }


def evaluate_spy_hot_hit_round(
    *,
    positive_control_ok: bool,
    spy_eval: dict[str, Any],
    cli_exit_code: int,
    expected_exit_code: int,
    cli_digest: dict[str, Any],
    business_equivalent: bool,
) -> dict[str, Any]:
    """Strictly verify a single fresh-process Spy hot-hit round per M3-A-R04."""
    reasons: list[str] = []
    if not positive_control_ok:
        reasons.append("POSITIVE_CONTROL_FAILED")
    if not spy_eval.get("capture_confirmed"):
        reasons.append(str(spy_eval.get("classification", "CAPTURE_UNCONFIRMED")))
    elif spy_eval.get("total_spawns") != 0:
        reasons.append(f"UNEXPECTED_YOSYS_SPAWN(count={spy_eval.get('total_spawns')})")
    if cli_exit_code != expected_exit_code:
        reasons.append(f"EXIT_CODE_MISMATCH(actual={cli_exit_code},expected={expected_exit_code})")
    if cli_digest.get("yosysExecuted") is not True:
        reasons.append("YOSYS_NOT_EXECUTED")
    if cli_digest.get("cacheOutcome") != "hit":
        reasons.append(f"CACHE_OUTCOME_NOT_HIT({cli_digest.get('cacheOutcome')})")
    if cli_digest.get("yosysNetlistSource") != "l2_cache":
        reasons.append(f"NETLIST_SOURCE_NOT_L2_CACHE({cli_digest.get('yosysNetlistSource')})")
    if cli_digest.get("yosysProcessSpawned") is not False:
        reasons.append(f"CLI_REPORTED_PROCESS_SPAWNED({cli_digest.get('yosysProcessSpawned')})")
    if not business_equivalent:
        reasons.append("BUSINESS_OUTPUT_NOT_EQUIVALENT_TO_REF_B")

    return {
        "passed": len(reasons) == 0,
        "classification": "VERIFIED_ZERO_SPAWN_L2_HIT" if not reasons else reasons[0],
        "reasons": reasons,
        "capture_confirmed": spy_eval.get("capture_confirmed"),
        "total_spawns": spy_eval.get("total_spawns"),
        "category_counts": spy_eval.get("category_counts"),
        "cli_exit_code": cli_exit_code,
        "cache_outcome": cli_digest.get("cacheOutcome"),
        "netlist_source": cli_digest.get("yosysNetlistSource"),
        "process_spawned": cli_digest.get("yosysProcessSpawned"),
        "business_equivalent": business_equivalent,
    }


def generate_dataset(work_dir: pathlib.Path, name: str, lines: int, same_dir_headers: bool) -> dict[str, Any]:
    ds_dir = work_dir / f"dataset_{name}"
    if ds_dir.exists():
        shutil.rmtree(ds_dir)
    cmd = [
        sys.executable,
        str(GEN_SCRIPT),
        "--out-dir",
        str(ds_dir),
        "--lines",
        str(lines),
        "--lang",
        "verilog",
        "--layout",
        "many",
        "--seed",
        "20261211",
    ]
    if same_dir_headers:
        cmd.append("--same-dir-headers")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", check=True)
    manifest = json.loads(proc.stdout)
    manifest["root_dir"] = str(ds_dir)
    manifest["lf_and_raw"] = compute_dataset_lf_and_raw_hashes(ds_dir)
    return manifest


def stats_of(values: list[float], rss_bytes: list[int]) -> dict[str, Any]:
    if not values:
        return {}
    s = sorted(values)
    out: dict[str, Any] = {
        "n": len(s),
        "min_ms": round(s[0], 3),
        "median_ms": round(statistics.median(s), 3),
        "mean_ms": round(statistics.mean(s), 3),
        "max_ms": round(s[-1], 3),
    }
    valid_rss = sorted(r for r in rss_bytes if r > 0)
    if valid_rss:
        out["min_rss_mib"] = round(valid_rss[0] / (1024 * 1024), 2)
        out["median_rss_mib"] = round(statistics.median(valid_rss) / (1024 * 1024), 2)
        out["max_rss_mib"] = round(valid_rss[-1] / (1024 * 1024), 2)
    return out


def run_strict_spy_suite(
    *,
    cli: pathlib.Path,
    yosys: pathlib.Path,
    spy: pathlib.Path,
    src_dir: pathlib.Path,
    base_args: list[str],
    work_dir: pathlib.Path,
    spy_archive_dir: pathlib.Path,
    w_name: str,
) -> dict[str, Any]:
    """Run M3-A-R04 strict Spy protocol: 1x uncached B ref, 1x empty-cache positive control C,
    and 3 consecutive independent fresh-process hot hits D1..D3, archiving all raw artifacts.
    """
    w_spy_dir = spy_archive_dir / w_name
    w_spy_dir.mkdir(parents=True, exist_ok=True)

    # 1. Reference uncached B run (direct real Yosys, no cache)
    ref_b_args = base_args + ["--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", str(src_dir)]
    ref_rc, ref_wall, ref_rss, ref_out, ref_err = run_cli_once(cli, ref_b_args)
    ref_doc = json.loads(ref_out) if ref_rc == 0 else {}
    ref_dig = extract_digest(ref_out) if ref_rc == 0 else {}
    with gzip.open(w_spy_dir / "ref_B.json.gz", "wb") as gf:
        gf.write(ref_out.encode("utf-8"))
    ref_ok = (
        ref_rc == 0
        and ref_dig.get("yosysExecuted") is True
        and ref_dig.get("yosysNetlistSource") == "fresh_synthesis"
    )

    # 2. Positive control: empty cache through Spy with pre-created non-deleted log + err channel
    spy_cache = work_dir / f"cache_spy_strict_{w_name}"
    if spy_cache.exists():
        shutil.rmtree(spy_cache)

    pos_log = w_spy_dir / "pos_C_spy.jsonl"
    pos_err = w_spy_dir / "pos_C_spy.err"
    pos_log.write_bytes(b"")
    pos_err.write_bytes(b"")

    spy_base_env = os.environ.copy()
    spy_base_env["FPGA_YOSYS_SPY_TARGET"] = str(yosys)
    pos_env = spy_base_env.copy()
    pos_env["FPGA_YOSYS_SPY_LOG"] = str(pos_log)
    pos_env["FPGA_YOSYS_SPY_ERR_FILE"] = str(pos_err)

    spy_cli_args = base_args + [
        "--yosys",
        "--yosys-path",
        str(spy),
        "--yosys-cache-dir",
        str(spy_cache),
        str(src_dir),
    ]
    pos_rc, pos_wall, pos_rss, pos_out, pos_stderr = run_cli_once(cli, spy_cli_args, env=pos_env)
    with gzip.open(w_spy_dir / "pos_C.json.gz", "wb") as gf:
        gf.write(pos_out.encode("utf-8"))
    pos_doc = json.loads(pos_out) if pos_rc == 0 else {}
    pos_dig = extract_digest(pos_out) if pos_rc == 0 else {}
    pos_spy_eval = evaluate_spy_log_file(pos_log, pos_err)
    pos_biz = (
        compare_reports(ref_doc, pos_doc, exit_code_a=ref_rc, exit_code_b=pos_rc)
        if (ref_ok and pos_rc == 0)
        else {"equivalent": False, "diff_count": -1}
    )
    pos_ok = (
        ref_ok
        and pos_rc == ref_rc
        and pos_spy_eval["capture_confirmed"] is True
        and (pos_spy_eval["total_spawns"] or 0) >= 1
        and pos_spy_eval["category_counts"].get("elaborate", 0) >= 1
        and pos_dig.get("cacheOutcome") == "miss_committed"
        and pos_dig.get("yosysNetlistSource") == "fresh_synthesis"
        and pos_dig.get("yosysProcessSpawned") is True
        and pos_biz["equivalent"] is True
    )

    # 3. Three consecutive independent fresh-process hot hits D1, D2, D3
    hot_rounds: list[dict[str, Any]] = []
    for idx in range(1, 4):
        hot_log = w_spy_dir / f"hot_D{idx}_spy.jsonl"
        hot_err = w_spy_dir / f"hot_D{idx}_spy.err"
        # Pre-create 0-byte capture & error files; NEVER unlink after run!
        hot_log.write_bytes(b"")
        hot_err.write_bytes(b"")
        hot_env = spy_base_env.copy()
        hot_env["FPGA_YOSYS_SPY_LOG"] = str(hot_log)
        hot_env["FPGA_YOSYS_SPY_ERR_FILE"] = str(hot_err)

        h_rc, h_wall, h_rss, h_out, h_stderr = run_cli_once(cli, spy_cli_args, env=hot_env)
        with gzip.open(w_spy_dir / f"hot_D{idx}.json.gz", "wb") as gf:
            gf.write(h_out.encode("utf-8"))
        h_doc = json.loads(h_out) if h_rc == 0 else {}
        h_dig = extract_digest(h_out) if h_rc == 0 else {}
        h_spy_eval = evaluate_spy_log_file(hot_log, hot_err)
        h_biz = (
            compare_reports(ref_doc, h_doc, exit_code_a=ref_rc, exit_code_b=h_rc)
            if (ref_ok and h_rc == 0)
            else {"equivalent": False, "diff_count": -1}
        )
        verdict = evaluate_spy_hot_hit_round(
            positive_control_ok=pos_ok,
            spy_eval=h_spy_eval,
            cli_exit_code=h_rc,
            expected_exit_code=ref_rc,
            cli_digest=h_dig,
            business_equivalent=bool(h_biz["equivalent"]),
        )
        verdict.update(
            {
                "round": idx,
                "wall_ms": round(h_wall, 3),
                "peak_rss_bytes": h_rss,
                "spy_log_file": hot_log.name,
                "spy_err_file": hot_err.name,
                "report_file": f"hot_D{idx}.json.gz",
                "business_diff_count": h_biz.get("diff_count"),
            }
        )
        if h_stderr.strip():
            verdict["stderr_head"] = h_stderr[:300]
        hot_rounds.append(verdict)

    all_passed = ref_ok and pos_ok and all(r["passed"] for r in hot_rounds)
    return {
        "passed": all_passed,
        "workload": w_name,
        "ref_B": {
            "passed": ref_ok,
            "exit_code": ref_rc,
            "wall_ms": round(ref_wall, 3),
            "peak_rss_bytes": ref_rss,
            "cmd": [str(cli)] + ref_b_args,
            "report_file": "ref_B.json.gz",
            "stderr_head": ref_err[:300] if ref_err.strip() else "",
        },
        "positive_control_C": {
            "passed": pos_ok,
            "exit_code": pos_rc,
            "wall_ms": round(pos_wall, 3),
            "peak_rss_bytes": pos_rss,
            "cmd": [str(cli)] + spy_cli_args,
            "cache_outcome": pos_dig.get("cacheOutcome"),
            "netlist_source": pos_dig.get("yosysNetlistSource"),
            "process_spawned": pos_dig.get("yosysProcessSpawned"),
            "capture_confirmed": pos_spy_eval["capture_confirmed"],
            "classification": pos_spy_eval["classification"],
            "total_spawns": pos_spy_eval["total_spawns"],
            "category_counts": pos_spy_eval["category_counts"],
            "business_equivalent": bool(pos_biz["equivalent"]),
            "spy_log_file": pos_log.name,
            "spy_err_file": pos_err.name,
            "report_file": "pos_C.json.gz",
            "stderr_head": pos_stderr[:300] if pos_stderr.strip() else "",
        },
        "hot_hits_D": hot_rounds,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="M3-A-R cross-platform synthetic verification runner")
    ap.add_argument("--cli", required=True)
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--spy", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--work-dir", required=True)
    ap.add_argument("--platform-label", required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    args = ap.parse_args()

    cli = pathlib.Path(args.cli).resolve()
    yosys = pathlib.Path(args.yosys).resolve()
    spy = pathlib.Path(args.spy).resolve()
    out_dir = pathlib.Path(args.out_dir).resolve()
    work_dir = pathlib.Path(args.work_dir).resolve()
    reports_dir = out_dir / "reports"
    spy_archive_dir = out_dir / "spy"
    reports_dir.mkdir(parents=True, exist_ok=True)
    spy_archive_dir.mkdir(parents=True, exist_ok=True)
    work_dir.mkdir(parents=True, exist_ok=True)

    yosys_ver = subprocess.run(
        [str(yosys), "-V"], capture_output=True, text=True, encoding="utf-8", errors="replace"
    ).stdout.strip()
    cli_ver = subprocess.run(
        [str(cli), "--version"], capture_output=True, text=True, encoding="utf-8", errors="replace"
    ).stdout.strip()

    workloads_spec = [
        ("small", 800, False, ["B", "C", "D"] if args.rust_mode == "ON" else ["B"]),
        ("10k_sep", 10000, False, ["A", "B", "C", "D"] if args.rust_mode == "ON" else ["A", "B"]),
        ("10k_same", 10000, True, ["A", "B", "C", "D"] if args.rust_mode == "ON" else ["A", "B"]),
    ]

    runs_jsonl_path = out_dir / "platform_verify_runs.jsonl"
    all_records: list[dict[str, Any]] = []
    summary_workloads: dict[str, Any] = {}
    failures: list[str] = []

    for w_name, target_lines, same_dir, scenarios in workloads_spec:
        manifest = generate_dataset(work_dir, w_name, target_lines, same_dir)
        src_dir = pathlib.Path(manifest["src_dir"])
        inc_dir = pathlib.Path(manifest["include_dir"])
        w_summary: dict[str, Any] = {
            "dataset_sha256": manifest["dataset_sha256"],
            "dataset_lf_and_raw": manifest["lf_and_raw"],
            "hdl_file_count": manifest["hdl_file_count"],
            "actual_raw_lines": manifest["actual_raw_lines"],
            "same_dir_headers": same_dir,
            "scenarios": {},
            "spy_zero_spawn_d": None,
        }

        base_args = [
            "--standard",
            "GJB10157-2021",
            "--format",
            "json",
            "--fail-on",
            "none",
            "-I",
            str(inc_dir),
        ]

        hot_cache_dir = work_dir / f"cache_hot_{w_name}"
        if hot_cache_dir.exists():
            shutil.rmtree(hot_cache_dir)

        for scen in scenarios:
            walls: list[float] = []
            rss_list: list[int] = []
            saved_rep = False
            for r in range(3):
                if scen == "A":
                    cmd_args = base_args + [str(src_dir)]
                elif scen == "B":
                    cmd_args = base_args + ["--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", str(src_dir)]
                elif scen == "C":
                    cold_dir = work_dir / f"cache_cold_{w_name}_r{r}"
                    if cold_dir.exists():
                        shutil.rmtree(cold_dir)
                    cmd_args = base_args + [
                        "--yosys",
                        "--yosys-path",
                        str(yosys),
                        "--yosys-cache-dir",
                        str(cold_dir),
                        str(src_dir),
                    ]
                elif scen == "D":
                    if r == 0:
                        warm_args = base_args + [
                            "--yosys",
                            "--yosys-path",
                            str(yosys),
                            "--yosys-cache-dir",
                            str(hot_cache_dir),
                            str(src_dir),
                        ]
                        wrc, _, _, _, werr = run_cli_once(cli, warm_args)
                        if wrc != 0:
                            failures.append(f"{w_name} D warmup exit={wrc}: {werr[:200]}")
                    cmd_args = base_args + [
                        "--yosys",
                        "--yosys-path",
                        str(yosys),
                        "--yosys-cache-dir",
                        str(hot_cache_dir),
                        str(src_dir),
                    ]
                else:
                    raise ValueError(scen)

                rc, wall_ms, peak_rss, stdout, stderr = run_cli_once(cli, cmd_args)
                rec: dict[str, Any] = {
                    "workload": w_name,
                    "scenario": scen,
                    "round": r,
                    "exit_code": rc,
                    "wall_ms": round(wall_ms, 3),
                    "peak_rss_bytes": peak_rss,
                }
                if rc != 0:
                    rec["stderr_head"] = stderr[:400]
                    failures.append(f"{w_name}/{scen}/r{r} exit={rc}")
                else:
                    dig = extract_digest(stdout)
                    rec["digest"] = dig
                    walls.append(wall_ms)
                    rss_list.append(peak_rss)
                    if scen == "A":
                        if dig["yosysRequested"]:
                            failures.append(f"{w_name}/A/r{r} unexpected yosysRequested=True")
                    elif scen == "B":
                        if not dig["yosysExecuted"] or dig["yosysNetlistSource"] != "fresh_synthesis":
                            failures.append(f"{w_name}/B/r{r} bad yosys state: {dig}")
                    elif scen == "C":
                        if not dig["yosysExecuted"] or dig["cacheOutcome"] != "miss_committed":
                            failures.append(f"{w_name}/C/r{r} expected miss_committed, got {dig['cacheOutcome']}")
                    elif scen == "D":
                        if (
                            not dig["yosysExecuted"]
                            or dig["yosysNetlistSource"] != "l2_cache"
                            or dig["yosysProcessSpawned"] is not False
                            or dig["cacheOutcome"] != "hit"
                        ):
                            failures.append(f"{w_name}/D/r{r} expected verified L2 hit, got {dig}")
                    if not saved_rep:
                        rep_file = reports_dir / f"{w_name}_{scen}.json.gz"
                        with gzip.open(rep_file, "wb") as gf:
                            gf.write(stdout.encode("utf-8"))
                        rec["saved_report"] = rep_file.name
                        saved_rep = True
                all_records.append(rec)
            w_summary["scenarios"][scen] = stats_of(walls, rss_list)

        # M3-A-R04: Strict Spy verification (1x ref_B + 1x pos_C + 3x fresh-process D1..D3)
        if args.rust_mode == "ON" and "D" in scenarios:
            spy_res = run_strict_spy_suite(
                cli=cli,
                yosys=yosys,
                spy=spy,
                src_dir=src_dir,
                base_args=base_args,
                work_dir=work_dir,
                spy_archive_dir=spy_archive_dir,
                w_name=w_name,
            )
            w_summary["spy_zero_spawn_d"] = spy_res
            if not spy_res["passed"]:
                failures.append(f"{w_name}/spy_D failed: {spy_res}")

        if "B" in w_summary["scenarios"] and "D" in w_summary["scenarios"]:
            b_med = w_summary["scenarios"]["B"].get("median_ms", 0.0)
            d_med = w_summary["scenarios"]["D"].get("median_ms", 0.0)
            if d_med > 0:
                w_summary["speedup_B_over_D"] = round(b_med / d_med, 3)

        summary_workloads[w_name] = w_summary

    with runs_jsonl_path.open("w", encoding="utf-8") as jf:
        for rec in all_records:
            jf.write(json.dumps(rec, ensure_ascii=False) + "\n")

    final_summary = {
        "platform_label": args.platform_label,
        "rust_mode": args.rust_mode,
        "os": platform.platform(),
        "machine": platform.machine(),
        "python": platform.python_version(),
        "cli_version": cli_ver,
        "cli_sha256": sha256_file(cli),
        "yosys_version": yosys_ver,
        "yosys_sha256": sha256_file(yosys),
        "workloads": summary_workloads,
        "failures": failures,
        "all_passed": len(failures) == 0,
    }
    (out_dir / "platform_verify_summary.json").write_text(
        json.dumps(final_summary, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    print(json.dumps(final_summary, indent=2, ensure_ascii=False))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
