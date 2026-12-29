#!/usr/bin/env python3
"""M3-B Windows/Cross-Platform Verification & Paired Benchmark Suite.

Covers in a single controlled CI execution:
1. Host environment snapshot (OS, user/elevation, ACP/OEMCP code pages, 8.3 short paths, FS, binary SHA-256).
2. M3-B00 Chinese path attribution & cross-version L2 cache reuse (ASCII vs Chinese, B/C/D, Chinese include+ROM,
   NTFS literal U+FFFF probe, frozen M3-A-R -> M3-B L2 hit).
3. M3-B09 Same-basename identity & whole-project move (exact 2-round swap a/top.v <-> b/top.v, move proj_v1 -> proj_v2).
4. M3-B03/B04/B05/B11 CLI compatibility & --diff-base (frozen <-> M3-B JSON compatibility, 0-change no_work, git failure).
5. M3-B08 Paired alternating benchmarks (>=5 rounds) against frozen M3-A-R CLI built on the SAME runner,
   plus default vs --require-complete-analysis overhead and strict Spy zero-spawn verification on D.
"""
from __future__ import annotations

import argparse
import ctypes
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
import time
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
GEN_SCRIPT = SCRIPT_DIR / "gen_hdl_workload.py"
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from compare_full_json_business import compare_reports  # noqa: E402
from run_m3a_platform_verify import evaluate_spy_log_file, generate_dataset, run_cli_once  # noqa: E402


LATCH_VERILOG = (
    "module top(input wire en, input wire d, output reg q);\n"
    "  always @(*) begin\n"
    "    if (en) q = d;\n"
    "  end\n"
    "endmodule\n"
)

CLEAN_VERILOG = (
    "module top(input wire clk, input wire d, output reg q);\n"
    "  always @(posedge clk) begin\n"
    "    q <= d;\n"
    "  end\n"
    "endmodule\n"
)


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


def collect_host_environment(
    new_cli: pathlib.Path,
    old_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
    rust_mode: str,
) -> dict[str, Any]:
    env_info: dict[str, Any] = {
        "platform": platform.platform(),
        "machine": platform.machine(),
        "python_version": sys.version,
        "rust_mode": rust_mode,
        "new_cli": str(new_cli),
        "new_cli_sha256": sha256_file(new_cli) if new_cli.is_file() else None,
        "old_cli": str(old_cli) if old_cli else None,
        "old_cli_sha256": sha256_file(old_cli) if (old_cli and old_cli.is_file()) else None,
        "yosys_bin": str(yosys_bin),
        "yosys_sha256": sha256_file(yosys_bin) if yosys_bin.is_file() else None,
    }
    if sys.platform == "win32":
        try:
            k32 = ctypes.windll.kernel32
            env_info["win32_acp"] = int(k32.GetACP())
            env_info["win32_oemcp"] = int(k32.GetOEMCP())
        except Exception as exc:
            env_info["win32_cp_error"] = str(exc)
        try:
            p_who = subprocess.run(["whoami", "/user"], capture_output=True, text=True, timeout=10)
            env_info["whoami_user"] = p_who.stdout.strip()
        except Exception as exc:
            env_info["whoami_error"] = str(exc)
        try:
            # Probe 8.3 short path support on TEMP drive
            drive = pathlib.Path(tempfile.gettempdir()).drive or "C:"
            p_fs = subprocess.run(["fsutil", "fsinfo", "volumeinfo", drive + "\\"], capture_output=True, text=True, timeout=10)
            env_info["temp_drive"] = drive
            env_info["fsutil_volumeinfo"] = p_fs.stdout.strip()[:1000]
            probe_dir = pathlib.Path(tempfile.mkdtemp(prefix="m3b_long_shortpath_probe_"))
            try:
                buf = ctypes.create_unicode_buffer(1024)
                n = ctypes.windll.kernel32.GetShortPathNameW(str(probe_dir), buf, 1024)
                env_info["short_path_probe_orig"] = str(probe_dir)
                env_info["short_path_probe_83"] = buf.value if n > 0 else None
                env_info["short_path_enabled"] = bool(n > 0 and buf.value != str(probe_dir))
            finally:
                shutil.rmtree(probe_dir, ignore_errors=True)
        except Exception as exc:
            env_info["fs_probe_error"] = str(exc)
    return env_info


def verify_m3b00(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
    rust_mode: str,
) -> dict[str, Any]:
    # Use system TEMP (C: on Windows Server 2022 where 8.3 short paths are enabled) for Chinese path checks
    d = pathlib.Path(tempfile.mkdtemp(prefix="fpga_m3b00_")).resolve()
    try:
        return _verify_m3b00_impl(d, new_cli, old_cli, yosys_bin, rust_mode)
    finally:
        shutil.rmtree(d, ignore_errors=True)


def _verify_m3b00_impl(
    d: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path | None,
    yosys_bin: pathlib.Path,
    rust_mode: str,
) -> dict[str, Any]:
    res: dict[str, Any] = {"all_passed": True, "checks": {}}

    ascii_dir = d / "ascii_src"
    cn_dir = d / "中文源码目录"
    ascii_dir.mkdir(parents=True, exist_ok=True)
    cn_dir.mkdir(parents=True, exist_ok=True)
    (ascii_dir / "top.v").write_text(LATCH_VERILOG, encoding="utf-8")
    (cn_dir / "顶层模块.v").write_text(LATCH_VERILOG, encoding="utf-8")

    # 1. ASCII vs Chinese (uncached B)
    rc_a, _, _, out_a, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache",
        "--require-complete-analysis", str(ascii_dir / "top.v"),
    ])
    rc_c, _, _, out_c, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache",
        "--require-complete-analysis", str(cn_dir / "顶层模块.v"),
    ])
    doc_a = json.loads(out_a)
    doc_c = json.loads(out_c)
    r71_a = [v for v in doc_a.get("violations", []) if v.get("ruleId") == "R-7-1"]
    r71_c = [v for v in doc_c.get("violations", []) if v.get("ruleId") == "R-7-1"]
    has_mojibake = ("\uffff" in out_c) or ("\\uffff" in out_c.lower())
    ok_basic = (
        rc_a == 0 and rc_c == 0
        and len(r71_a) == 1 and len(r71_c) == 1
        and doc_a.get("qualityGate", {}).get("mandatoryViolations") == 1
        and doc_c.get("qualityGate", {}).get("mandatoryViolations") == 1
        and doc_a.get("analysisCompleteness", {}).get("complete") is True
        and doc_c.get("analysisCompleteness", {}).get("complete") is True
        and not has_mojibake
    )
    res["checks"]["ascii_vs_chinese_B"] = {
        "passed": ok_basic,
        "rc_ascii": rc_a,
        "rc_chinese": rc_c,
        "r71_ascii": len(r71_a),
        "r71_chinese": len(r71_c),
        "mandatory_ascii": doc_a.get("qualityGate", {}).get("mandatoryViolations"),
        "mandatory_chinese": doc_c.get("qualityGate", {}).get("mandatoryViolations"),
        "chinese_file_reported": r71_c[0].get("file") if r71_c else None,
        "has_mojibake": has_mojibake,
        "completeness_chinese": doc_c.get("analysisCompleteness", {}).get("status"),
    }
    if not ok_basic:
        res["all_passed"] = False

    # 2. Chinese B/C/D & cross-version L2 cache reuse (ON only)
    if rust_mode == "ON":
        l2_dir = d / "l2_cn"
        rc_c_cold, _, _, out_cold, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(l2_dir),
            "--require-complete-analysis", str(cn_dir / "顶层模块.v"),
        ])
        rc_d_hot, _, _, out_hot, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(l2_dir),
            "--require-complete-analysis", str(cn_dir / "顶层模块.v"),
        ])
        doc_cold = json.loads(out_cold)
        doc_hot = json.loads(out_hot)
        r71_hot = [v for v in doc_hot.get("violations", []) if v.get("ruleId") == "R-7-1"]
        ok_cd = (
            rc_c_cold == 0 and rc_d_hot == 0
            and doc_cold.get("yosysCache", {}).get("outcome") == "miss_committed"
            and doc_hot.get("yosysCache", {}).get("outcome") == "hit"
            and doc_hot.get("yosysBackend", {}).get("processSpawned") is False
            and len(r71_hot) == 1
            and doc_hot.get("analysisCompleteness", {}).get("complete") is True
            and ("\uffff" not in out_hot)
        )
        res["checks"]["chinese_C_and_D_l2"] = {
            "passed": ok_cd,
            "cold_outcome": doc_cold.get("yosysCache", {}).get("outcome"),
            "hot_outcome": doc_hot.get("yosysCache", {}).get("outcome"),
            "hot_spawned": doc_hot.get("yosysBackend", {}).get("processSpawned"),
            "hot_r71": len(r71_hot),
        }
        if not ok_cd:
            res["all_passed"] = False

        if old_cli and old_cli.is_file():
            l2_xv = d / "l2_cross_ver"
            rc_old, _, _, out_old, _ = run_cli_once(old_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(l2_xv),
                str(cn_dir / "顶层模块.v"),
            ])
            rc_new, _, _, out_new, _ = run_cli_once(new_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", str(yosys_bin), "--yosys-cache-dir", str(l2_xv),
                "--require-complete-analysis", str(cn_dir / "顶层模块.v"),
            ])
            doc_old = json.loads(out_old)
            doc_new = json.loads(out_new)
            r71_old = [v for v in doc_old.get("violations", []) if v.get("ruleId") == "R-7-1"]
            r71_new = [v for v in doc_new.get("violations", []) if v.get("ruleId") == "R-7-1"]
            ok_xv = (
                rc_old == 0 and rc_new == 0
                and doc_new.get("yosysCache", {}).get("outcome") == "hit"
                and doc_new.get("yosysBackend", {}).get("processSpawned") is False
                and len(r71_new) == 1
                and doc_new.get("analysisCompleteness", {}).get("complete") is True
                and ("\uffff" not in out_new)
            )
            res["checks"]["cross_version_l2_seed_old_hit_new"] = {
                "passed": ok_xv,
                "old_r71_repro": len(r71_old),
                "old_has_mojibake": ("\uffff" in out_old) or ("\\uffff" in out_old.lower()),
                "new_outcome": doc_new.get("yosysCache", {}).get("outcome"),
                "new_spawned": doc_new.get("yosysBackend", {}).get("processSpawned"),
                "new_r71": len(r71_new),
            }
            if not ok_xv:
                res["all_passed"] = False

    # 3a. ASCII ROM lifecycle (valid -> delete ROM -> strict fail exit 3, no bad cache)
    rom_dir_a = d / "ascii_rom_lifecycle"
    rom_dir_a.mkdir(parents=True, exist_ok=True)
    rom_file_a = rom_dir_a / "rom.hex"
    rom_file_a.write_text("01\n02\n03\n04\n", encoding="utf-8")
    rom_top_a = rom_dir_a / "top_rom_a.v"
    rom_top_a.write_text(
        "module top_rom_a(input wire clk, input wire [1:0] addr, output reg [7:0] dout);\n"
        "  reg [7:0] mem [0:3];\n"
        '  initial $readmemh("rom.hex", mem);\n'
        "  always @(posedge clk) dout <= mem[addr];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    rom_l2_a = d / "l2_rom_a"
    args_rom_a = [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin),
        "--require-complete-analysis", str(rom_top_a),
    ]
    if rust_mode == "ON":
        args_rom_a = args_rom_a[:-1] + ["--yosys-cache-dir", str(rom_l2_a), args_rom_a[-1]]
    else:
        args_rom_a = args_rom_a[:-1] + ["--no-yosys-cache", args_rom_a[-1]]
    rc_ra_ok, _, _, out_ra_ok, _ = run_cli_once(new_cli, args_rom_a, cwd=rom_dir_a)
    doc_ra_ok = json.loads(out_ra_ok)
    rom_file_a.unlink()
    rc_ra_fail, _, _, out_ra_fail, _ = run_cli_once(new_cli, args_rom_a, cwd=rom_dir_a)
    doc_ra_fail = json.loads(out_ra_fail)
    ok_rom_a = (
        rc_ra_ok == 0
        and doc_ra_ok.get("analysisCompleteness", {}).get("complete") is True
        and rc_ra_fail == 3
        and doc_ra_fail.get("analysisCompleteness", {}).get("complete") is False
        and doc_ra_fail.get("yosysBackend", {}).get("state") == "failed"
        and doc_ra_fail.get("yosysCache", {}).get("outcome") not in ("hit", "miss_committed")
    )
    res["checks"]["ascii_rom_lifecycle"] = {
        "passed": ok_rom_a,
        "valid_rc": rc_ra_ok,
        "valid_complete": doc_ra_ok.get("analysisCompleteness", {}).get("complete"),
        "missing_rom_rc": rc_ra_fail,
        "missing_rom_yosys_state": doc_ra_fail.get("yosysBackend", {}).get("state"),
        "missing_rom_cache_outcome": doc_ra_fail.get("yosysCache", {}).get("outcome"),
    }
    if not ok_rom_a:
        res["all_passed"] = False

    # 3b. Chinese include + Chinese $readmemh("镜像.hex") (supported -> verify lifecycle; unsupported MinGW CP1252 -> clean fail + zero bad cache)
    rom_dir = d / "中文ROM工程"
    inc_dir = rom_dir / "中文头文件"
    inc_dir.mkdir(parents=True, exist_ok=True)
    (inc_dir / "参数.vh").write_text("`define ROM_DEPTH 4\n", encoding="utf-8")
    rom_file = rom_dir / "镜像.hex"
    rom_file.write_text("01\n02\n03\n04\n", encoding="utf-8")
    rom_top = rom_dir / "顶层ROM.v"
    rom_top.write_text(
        '`include "参数.vh"\n'
        "module top_rom(input wire clk, input wire [1:0] addr, output reg [7:0] dout);\n"
        "  reg [7:0] mem [0:`ROM_DEPTH-1];\n"
        '  initial $readmemh("镜像.hex", mem);\n'
        "  always @(posedge clk) dout <= mem[addr];\n"
        "endmodule\n",
        encoding="utf-8",
    )
    rom_l2 = d / "l2_rom"
    args_rom = [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--yosys", "--yosys-path", str(yosys_bin), "-I", str(inc_dir),
        "--require-complete-analysis", str(rom_top),
    ]
    if rust_mode == "ON":
        args_rom = args_rom[:-1] + ["--yosys-cache-dir", str(rom_l2), args_rom[-1]]
    else:
        args_rom = args_rom[:-1] + ["--no-yosys-cache", args_rom[-1]]
    rc_rom_ok, _, _, out_rom_ok, _ = run_cli_once(new_cli, args_rom, cwd=rom_dir)
    doc_rom_ok = json.loads(out_rom_ok)
    if doc_rom_ok.get("yosysBackend", {}).get("state") == "succeeded":
        rom_file.unlink()
        rc_rom_fail, _, _, out_rom_fail, _ = run_cli_once(new_cli, args_rom, cwd=rom_dir)
        doc_rom_fail = json.loads(out_rom_fail)
        ok_rom = (
            rc_rom_ok == 0
            and doc_rom_ok.get("analysisCompleteness", {}).get("complete") is True
            and rc_rom_fail == 3
            and doc_rom_fail.get("analysisCompleteness", {}).get("complete") is False
            and doc_rom_fail.get("yosysBackend", {}).get("state") == "failed"
            and doc_rom_fail.get("yosysCache", {}).get("outcome") not in ("hit", "miss_committed")
        )
        verdict = "SUPPORTED_AND_VERIFIED" if ok_rom else "SUPPORTED_REGRESSION"
    else:
        # MinGW Yosys CP1252 backend cannot open non-ASCII $readmemh inside Verilog on English Windows:
        # must cleanly report failure, strict exit 3, partial/non-complete, and commit ZERO cache entries.
        entries_dir = rom_l2 / "fpga_analyzer_yosys_l2_v3" / "entries"
        cached_entries = sum(1 for p in entries_dir.iterdir() if p.name.endswith(".manifest.json")) if entries_dir.is_dir() else 0
        ok_rom = (
            rc_rom_ok == 3
            and doc_rom_ok.get("analysisCompleteness", {}).get("complete") is False
            and doc_rom_ok.get("yosysBackend", {}).get("state") == "failed"
            and doc_rom_ok.get("yosysCache", {}).get("outcome") not in ("hit", "miss_committed")
            and cached_entries == 0
        )
        rc_rom_fail = None
        doc_rom_fail = {}
        verdict = "BACKEND_UNSUPPORTED_CLEAN_FAIL_NO_BAD_CACHE" if ok_rom else "UNSUPPORTED_BAD_CACHE_BEHAVIOR"
    res["checks"]["chinese_include_and_rom"] = {
        "passed": ok_rom,
        "verdict": verdict,
        "initial_rc": rc_rom_ok,
        "initial_yosys_state": doc_rom_ok.get("yosysBackend", {}).get("state"),
        "initial_complete": doc_rom_ok.get("analysisCompleteness", {}).get("complete"),
        "initial_cache_outcome": doc_rom_ok.get("yosysCache", {}).get("outcome"),
        "missing_rom_rc": rc_rom_fail,
        "missing_rom_yosys_state": doc_rom_fail.get("yosysBackend", {}).get("state") if doc_rom_fail else None,
    }
    if not ok_rom:
        res["all_passed"] = False

    # 4. Probe whether FS allows literal U+FFFF filename alongside Chinese file (raw-vs-recovered conflict check)
    conflict_dir = d / "conflict_probe"
    conflict_dir.mkdir(parents=True, exist_ok=True)
    cn_single = conflict_dir / "中.v"
    cn_single.write_text(LATCH_VERILOG, encoding="utf-8")
    moj_single = conflict_dir / "\uffffFFE4\uffffFFB8\uffffFFAD.v"
    try:
        moj_single.write_text(LATCH_VERILOG, encoding="utf-8")
        allows_uffff = moj_single.is_file()
    except OSError as exc:
        allows_uffff = False
        res["checks"]["fs_literal_uffff_conflict_probe"] = {
            "fs_allows_literal_uffff": False,
            "error": str(exc),
            "passed": True,
        }
    else:
        if allows_uffff:
            # Check if Windows 8.3 short path gives Yosys an unambiguous ASCII path (zero mojibake emitted)
            short_ascii = False
            short_sample = None
            if sys.platform == "win32":
                try:
                    buf = ctypes.create_unicode_buffer(4096)
                    n = ctypes.windll.kernel32.GetShortPathNameW(str(cn_single), buf, 4096)
                    if n > 0 and buf.value != str(cn_single) and all(ord(c) < 128 for c in buf.value):
                        short_ascii = True
                        short_sample = buf.value
                except Exception:
                    pass
            rc_cf, _, _, out_cf, _ = run_cli_once(new_cli, [
                "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                "--yosys", "--yosys-path", str(yosys_bin), "--no-yosys-cache",
                "--require-complete-analysis", str(cn_single),
            ])
            doc_cf = json.loads(out_cf)
            r71_cf = [v for v in doc_cf.get("violations", []) if v.get("ruleId") == "R-7-1"]
            if short_ascii:
                # Yosys received pure ASCII 8.3 path (no \uFFFF emitted); NTFS FileIdInfo must map unambiguously to 中.v (never to sibling \uFFFF file!)
                reported_file = r71_cf[0].get("file", "") if r71_cf else ""
                ok_cf = (
                    rc_cf == 0
                    and doc_cf.get("analysisCompleteness", {}).get("complete") is True
                    and len(r71_cf) == 1
                    and reported_file.endswith("中.v")
                    and ("\uffff" not in reported_file)
                )
            else:
                # Without 8.3 short path, Yosys emits \uFFFFFFXX mojibake colliding with existing literal U+FFFF sibling -> must refuse silent attribution!
                ok_cf = (rc_cf == 3 and doc_cf.get("analysisCompleteness", {}).get("complete") is False)
            res["checks"]["fs_literal_uffff_conflict_probe"] = {
                "fs_allows_literal_uffff": True,
                "win_83_short_path_used": short_ascii,
                "win_83_short_path_sample": short_sample,
                "strict_rc": rc_cf,
                "completeness_status": doc_cf.get("analysisCompleteness", {}).get("status"),
                "r71_count": len(r71_cf),
                "reported_file": r71_cf[0].get("file") if r71_cf else None,
                "reasons": doc_cf.get("analysisCompleteness", {}).get("reasons"),
                "passed": ok_cf,
            }
            if not ok_cf:
                res["all_passed"] = False
        else:
            res["checks"]["fs_literal_uffff_conflict_probe"] = {
                "fs_allows_literal_uffff": False,
                "passed": True,
            }

    return res


def verify_m3b09_and_compat(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path | None,
) -> dict[str, Any]:
    d = work / "b09_compat"
    d.mkdir(parents=True, exist_ok=True)
    res: dict[str, Any] = {"all_passed": True, "checks": {}}

    # 1. Exact B09 2-round swap (a/top.v <-> b/top.v) using mandatory-only GJB10157-2021
    proj = d / "swap_proj"
    (proj / "a").mkdir(parents=True, exist_ok=True)
    (proj / "b").mkdir(parents=True, exist_ok=True)
    (proj / "a" / "top.v").write_text(LATCH_VERILOG, encoding="utf-8")
    (proj / "b" / "top.v").write_text(CLEAN_VERILOG, encoding="utf-8")
    prev_json = d / "prev_r1.json"
    rc1, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
        "--output", str(prev_json), str(proj),
    ])
    # Swap latch from a/top.v to b/top.v
    (proj / "a" / "top.v").write_text(CLEAN_VERILOG, encoding="utf-8")
    (proj / "b" / "top.v").write_text(LATCH_VERILOG, encoding="utf-8")
    rc2_def, _, _, out2_def, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
        "--compare-report", str(prev_json), "--fail-on-regression", str(proj),
    ])
    rc2_str, _, _, out2_str, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
        "--compare-report", str(prev_json), "--fail-on-regression",
        "--require-complete-analysis", str(proj),
    ])
    comp = json.loads(out2_def).get("comparison", {})
    added_r71 = [v for v in comp.get("added", []) if v.get("ruleId") == "R-7-1"]
    fixed_r71 = [v for v in comp.get("fixed", []) if v.get("ruleId") == "R-7-1"]
    ok_swap = (
        rc1 == 0 and rc2_def == 1 and rc2_str == 1
        and comp.get("addedCount", 0) >= 1
        and comp.get("fixedCount") == comp.get("addedCount")
        and comp.get("unchangedCount") == 0
        and len(added_r71) == 1 and "b/top.v" in str(added_r71[0].get("file", "")).replace("\\", "/")
        and len(fixed_r71) == 1 and "a/top.v" in str(fixed_r71[0].get("file", "")).replace("\\", "/")
    )
    res["checks"]["b09_same_basename_swap"] = {
        "passed": ok_swap,
        "rc1": rc1,
        "rc2_def": rc2_def,
        "rc2_strict": rc2_str,
        "addedCount": comp.get("addedCount"),
        "fixedCount": comp.get("fixedCount"),
        "unchangedCount": comp.get("unchangedCount"),
        "added_r71_file": added_r71[0].get("file") if added_r71 else None,
        "fixed_r71_file": fixed_r71[0].get("file") if fixed_r71 else None,
    }
    if not ok_swap:
        res["all_passed"] = False

    # 2. Whole-project move (proj -> proj_moved)
    proj_moved = d / "swap_proj_moved"
    shutil.copytree(proj, proj_moved)
    cur_json = d / "prev_r2.json"
    cur_json.write_text(out2_def, encoding="utf-8")
    rc_mv, _, _, out_mv, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--mandatory-only", "--format", "json", "--fail-on", "none",
        "--compare-report", str(cur_json), "--fail-on-regression",
        "--require-complete-analysis", str(proj_moved),
    ])
    comp_mv = json.loads(out_mv).get("comparison", {})
    ok_mv = (
        rc_mv == 0
        and comp_mv.get("addedCount") == 0
        and comp_mv.get("fixedCount") == 0
        and comp_mv.get("unchangedCount") == comp.get("addedCount")
    )
    res["checks"]["b09_whole_project_move"] = {
        "passed": ok_mv,
        "rc": rc_mv,
        "addedCount": comp_mv.get("addedCount"),
        "fixedCount": comp_mv.get("fixedCount"),
        "unchangedCount": comp_mv.get("unchangedCount"),
    }
    if not ok_mv:
        res["all_passed"] = False

    # 3. Cross-version JSON compatibility (frozen M3-A-R <-> M3-B)
    if old_cli and old_cli.is_file():
        old_rep = d / "frozen_old_report.json"
        rc_o1, _, _, _, _ = run_cli_once(old_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--output", str(old_rep), str(proj),
        ])
        rc_o_reads_new, _, _, out_o_new, _ = run_cli_once(old_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(cur_json), str(proj),
        ])
        rc_n_reads_old_def, _, _, out_n_old_def, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(old_rep), str(proj),
        ])
        rc_n_reads_old_str, _, _, out_n_old_str, _ = run_cli_once(new_cli, [
            "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
            "--compare-report", str(old_rep), "--require-complete-analysis", str(proj),
        ])
        doc_o_new = json.loads(out_o_new)
        doc_n_old = json.loads(out_n_old_str)
        ok_compat = (
            rc_o1 == 0
            and rc_o_reads_new == 0
            and not doc_o_new.get("errors")
            and rc_n_reads_old_def == 0
            and rc_n_reads_old_str == 3
            and doc_n_old.get("comparison", {}).get("previousCompletenessStatus") == "unknown"
        )
        res["checks"]["cross_version_json_compat"] = {
            "passed": ok_compat,
            "old_reads_new_rc": rc_o_reads_new,
            "old_reads_new_errors": doc_o_new.get("errors"),
            "new_reads_old_default_rc": rc_n_reads_old_def,
            "new_reads_old_strict_rc": rc_n_reads_old_str,
            "previousCompletenessStatus": doc_n_old.get("comparison", {}).get("previousCompletenessStatus"),
        }
        if not ok_compat:
            res["all_passed"] = False

    # 4. --diff-base (0-change structured no_work JSON + git failure exit 2)
    git_dir = d / "git_repo"
    git_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "init"], cwd=git_dir, capture_output=True, check=True)
    subprocess.run(["git", "config", "user.email", "ci@example.com"], cwd=git_dir, capture_output=True, check=True)
    subprocess.run(["git", "config", "user.name", "CI"], cwd=git_dir, capture_output=True, check=True)
    (git_dir / "top.v").write_text(CLEAN_VERILOG, encoding="utf-8")
    subprocess.run(["git", "add", "top.v"], cwd=git_dir, capture_output=True, check=True)
    subprocess.run(["git", "commit", "-m", "init"], cwd=git_dir, capture_output=True, check=True)
    rc_db0, _, _, out_db0, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--diff-base", "HEAD", "--require-complete-analysis", str(git_dir),
    ])
    doc_db0 = json.loads(out_db0)
    rc_dbf, _, _, _, _ = run_cli_once(new_cli, [
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--diff-base", "nonexistent_ref_xyz", str(git_dir),
    ])
    ok_db = (
        rc_db0 == 0
        and doc_db0.get("analysisCompleteness", {}).get("scope") == "no_work"
        and doc_db0.get("qualityGate", {}).get("eligibleForGate") is False
        and rc_dbf == 2
    )
    res["checks"]["diff_base_zero_and_git_fail"] = {
        "passed": ok_db,
        "zero_change_rc": rc_db0,
        "zero_change_scope": doc_db0.get("analysisCompleteness", {}).get("scope"),
        "zero_change_eligibleForGate": doc_db0.get("qualityGate", {}).get("eligibleForGate"),
        "git_fail_rc": rc_dbf,
    }
    if not ok_db:
        res["all_passed"] = False

    return res


def run_paired_benchmarks(
    work: pathlib.Path,
    new_cli: pathlib.Path,
    old_cli: pathlib.Path,
    yosys_bin: pathlib.Path,
    spy_bin: pathlib.Path,
    rust_mode: str,
    rounds: int,
) -> dict[str, Any]:
    bench_work = work / "paired_bench"
    bench_work.mkdir(parents=True, exist_ok=True)

    # Generate exact canonical synthetic workloads (matching M3-A-R seed 20261211)
    m_small = generate_dataset(bench_work, "small", 800, False)
    m_10k_sep = generate_dataset(bench_work, "10k_sep", 10000, False)
    m_10k_same = generate_dataset(bench_work, "10k_same", 10000, True)
    ds_small = pathlib.Path(m_small["root_dir"])
    ds_10k_sep = pathlib.Path(m_10k_sep["root_dir"])
    ds_10k_same = pathlib.Path(m_10k_same["root_dir"])

    def make_args(ds: pathlib.Path, scenario: str, cache_dir: pathlib.Path | None, strict: bool = False, yosys_exe: pathlib.Path | None = None) -> list[str]:
        a = ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
        inc = ds / "include"
        if inc.is_dir():
            a += ["-I", str(inc)]
        if scenario in ("B", "C", "D"):
            a += ["--yosys", "--yosys-path", str(yosys_exe or yosys_bin)]
            if scenario == "B":
                a.append("--no-yosys-cache")
            else:
                assert cache_dir is not None
                a += ["--yosys-cache-dir", str(cache_dir)]
        if strict:
            a.append("--require-complete-analysis")
        a.append(str(ds / "src"))
        return a

    def run_paired_scenario(name: str, ds: pathlib.Path, scenario: str, compare_strict_only: bool = False) -> dict[str, Any]:
        old_samples: list[dict[str, Any]] = []
        new_samples: list[dict[str, Any]] = []
        warm_old_dir = bench_work / f"warm_old_{name}"
        warm_new_dir = bench_work / f"warm_new_{name}"

        if scenario == "D":
            if not compare_strict_only:
                shutil.rmtree(warm_old_dir, ignore_errors=True)
                run_cli_once(old_cli, make_args(ds, "C", warm_old_dir))
            shutil.rmtree(warm_new_dir, ignore_errors=True)
            run_cli_once(new_cli, make_args(ds, "C", warm_new_dir))

        for r in range(rounds):
            order = [("old", "new") if (r % 2 == 0) else ("new", "old")]
            for side in order[0]:
                if compare_strict_only:
                    cli_bin = new_cli
                    is_strict = (side == "new")
                    cdir = warm_new_dir if scenario == "D" else None
                else:
                    cli_bin = old_cli if side == "old" else new_cli
                    is_strict = False
                    if scenario == "C":
                        cdir = bench_work / f"cold_{name}_{side}_{r}"
                        shutil.rmtree(cdir, ignore_errors=True)
                    elif scenario == "D":
                        cdir = warm_old_dir if side == "old" else warm_new_dir
                    else:
                        cdir = None

                rc, wall_ms, rss, out, _ = run_cli_once(cli_bin, make_args(ds, scenario, cdir, strict=is_strict))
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
                    assert yc.get("outcome") == "hit" and yb.get("processSpawned") is False, f"D miss in {name}/{side}: {rec}"
                elif scenario == "C":
                    assert yc.get("outcome") == "miss_committed", f"C not committed in {name}/{side}: {rec}"
                if side == "old":
                    old_samples.append(rec)
                else:
                    new_samples.append(rec)
                if scenario == "C" and cdir is not None:
                    shutil.rmtree(cdir, ignore_errors=True)

        old_sum = summarize_samples(old_samples)
        new_sum = summarize_samples(new_samples)
        med_delta_pct = round(((new_sum["wall_ms_median"] - old_sum["wall_ms_median"]) / max(old_sum["wall_ms_median"], 0.001)) * 100.0, 2)
        p95_delta_pct = round(((new_sum["wall_ms_p95"] - old_sum["wall_ms_p95"]) / max(old_sum["wall_ms_p95"], 0.001)) * 100.0, 2)
        rss_delta_pct = round(((new_sum["rss_bytes_median"] - old_sum["rss_bytes_median"]) / max(old_sum["rss_bytes_median"], 1)) * 100.0, 2)
        return {
            "scenario": name,
            "rounds": rounds,
            "old_summary": old_sum,
            "new_summary": new_sum,
            "median_delta_pct": med_delta_pct,
            "p95_delta_pct": p95_delta_pct,
            "rss_delta_pct": rss_delta_pct,
            "threshold_exceeded": (med_delta_pct > 5.0 or p95_delta_pct > 10.0 or rss_delta_pct > 5.0),
            "old_samples": old_samples,
            "new_samples": new_samples,
        }

    scenarios: dict[str, Any] = {}
    if rust_mode == "ON":
        for label, ds in [("small", ds_small), ("10k_sep", ds_10k_sep), ("10k_same", ds_10k_same)]:
            for sc in ("B", "C", "D"):
                scenarios[f"ON_{label}_{sc}"] = run_paired_scenario(f"ON_{label}_{sc}", ds, sc)
        scenarios["NEW_10k_sep_D_default_vs_strict"] = run_paired_scenario("NEW_10k_sep_D_default_vs_strict", ds_10k_sep, "D", compare_strict_only=True)
    else:
        scenarios["OFF_small_B"] = run_paired_scenario("OFF_small_B", ds_small, "B")
        scenarios["OFF_10k_sep_A"] = run_paired_scenario("OFF_10k_sep_A", ds_10k_sep, "A")
        scenarios["OFF_10k_sep_B"] = run_paired_scenario("OFF_10k_sep_B", ds_10k_sep, "B")
        scenarios["OFF_10k_same_A"] = run_paired_scenario("OFF_10k_same_A", ds_10k_same, "A")

    # Strict Spy verification on D (3 consecutive fresh processes, Rust ON only)
    spy_results: dict[str, Any] = {}
    if rust_mode == "ON" and spy_bin.is_file():
        spy_cache = bench_work / "spy_l2_10k_sep"
        shutil.rmtree(spy_cache, ignore_errors=True)
        # Positive control C
        spy_log_c = bench_work / "spy_pos_C.jsonl"
        spy_err_c = bench_work / "spy_pos_C.err"
        spy_log_c.write_text("", encoding="utf-8")
        spy_err_c.write_text("", encoding="utf-8")
        env_c = os.environ.copy()
        env_c["FPGA_YOSYS_SPY_TARGET"] = str(yosys_bin)
        env_c["FPGA_YOSYS_SPY_LOG"] = str(spy_log_c)
        env_c["FPGA_YOSYS_SPY_ERR_FILE"] = str(spy_err_c)
        rc_c, _, _, out_c, _ = run_cli_once(new_cli, make_args(ds_10k_sep, "C", spy_cache, strict=True, yosys_exe=spy_bin), env=env_c)
        ev_c = evaluate_spy_log_file(spy_log_c, spy_err_c)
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
            rc_d, _, _, out_d, _ = run_cli_once(new_cli, make_args(ds_10k_sep, "D", spy_cache, strict=True, yosys_exe=spy_bin), env=env_d)
            ev_d = evaluate_spy_log_file(sl, se)
            doc_d = json.loads(out_d)
            d_hits.append({
                "run": idx,
                "rc": rc_d,
                "cache_outcome": doc_d.get("yosysCache", {}).get("outcome"),
                "process_spawned": doc_d.get("yosysBackend", {}).get("processSpawned"),
                "completeness": doc_d.get("analysisCompleteness", {}).get("status"),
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
                and x["completeness"] == "complete"
                and x["spy"].get("capture_confirmed") is True
                and x["spy"].get("total_spawns") == 0
                for x in d_hits
            )
        )

    return {
        "rust_mode": rust_mode,
        "rounds": rounds,
        "scenarios": scenarios,
        "spy_hot_d_verification": spy_results,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-cli", default="")
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--spy", default="")
    ap.add_argument("--rust-mode", required=True, choices=["ON", "OFF"])
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--work-dir", default="")
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(args.work_dir) if args.work_dir else pathlib.Path(tempfile.mkdtemp(prefix="m3b_win_verify_"))
    work.mkdir(parents=True, exist_ok=True)
    owned_work = not bool(args.work_dir)

    new_cli = pathlib.Path(args.new_cli)
    old_cli = pathlib.Path(args.old_cli) if args.old_cli else None
    yosys_bin = pathlib.Path(args.yosys)
    spy_bin = pathlib.Path(args.spy) if args.spy else pathlib.Path("")

    try:
        host_env = collect_host_environment(new_cli, old_cli, yosys_bin, args.rust_mode)
        (out_dir / "windows_host_environment.json").write_text(json.dumps(host_env, indent=2, ensure_ascii=False), encoding="utf-8")

        b00_res = verify_m3b00(work, new_cli, old_cli, yosys_bin, args.rust_mode)
        (out_dir / "m3b00_windows_verify.json").write_text(json.dumps(b00_res, indent=2, ensure_ascii=False), encoding="utf-8")

        b09_res = verify_m3b09_and_compat(work, new_cli, old_cli)
        (out_dir / "m3b09_and_compat_windows_verify.json").write_text(json.dumps(b09_res, indent=2, ensure_ascii=False), encoding="utf-8")

        paired_res = None
        if old_cli and old_cli.is_file():
            paired_res = run_paired_benchmarks(work, new_cli, old_cli, yosys_bin, spy_bin, args.rust_mode, args.rounds)
            (out_dir / "windows_paired_benchmarks_m3b_vs_m3ar.json").write_text(
                json.dumps(paired_res, indent=2, ensure_ascii=False), encoding="utf-8"
            )

        summary = {
            "rust_mode": args.rust_mode,
            "b00_all_passed": b00_res["all_passed"],
            "b09_and_compat_all_passed": b09_res["all_passed"],
            "paired_bench_ran": paired_res is not None,
            "spy_zero_spawn_confirmed": (
                paired_res["spy_hot_d_verification"].get("all_zero_spawn_confirmed")
                if (paired_res and args.rust_mode == "ON")
                else None
            ),
        }
        (out_dir / "m3b_windows_verify_summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        print(json.dumps(summary, indent=2, ensure_ascii=False))

        ok = summary["b00_all_passed"] and summary["b09_and_compat_all_passed"]
        if args.rust_mode == "ON" and paired_res is not None:
            ok = ok and bool(summary["spy_zero_spawn_confirmed"])
        return 0 if ok else 1
    finally:
        if owned_work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
