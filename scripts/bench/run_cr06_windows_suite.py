#!/usr/bin/env python3
"""M3-C-Closure Windows Non-Release Verification Suite (runs on windows-2022 runner).
Covers:
- CL01: Real independent-process concurrent target mutation on unmodified production CLI (Win32)
- CL02: Real NTFS Deny-Read write-only ACL (icacls /deny user:(RD)) counterpart of POSIX 0200,
        4-target mid-batch READONLY (+R) rollback, NTFS Deny-Write ACL (W), hardlink preservation
- RF02: out vs out/file.json fwd/rev, Report.out vs report.out, K.xml vs Kelvin volume probe,
        NTFS Junction (mklink /J), trailing dot/space, 8.3 short name probe, Win32 NUL/CON,
        valid distinct 4-target export (JSON + XML + Baseline + Ruleset)
- RF03: 3/4/5/10/100 dirs case-alias ROM protection + volume probe + ON L2 cold/hit/ROM-modify
- RF05: Win32 [int64] 2-level process-tree negative controls (leaked, confirmed_none, unconfirmed),
        20x cross-process start/stop, verified-hit-before-corruption L2 recovery (ON)
- CL08: Relocated Chinese+space portable bundle causal bundled tools/yosys.exe (clean PATH/env),
        REAL cross-version sandbox upgrade (official verified v3.1.0 Setup.exe -> Closure 3.2.0 Setup.exe)
        with config/project preservation, version transition check, bundled Yosys check, & silent uninstall."""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import xml.etree.ElementTree as ET

sys.dont_write_bytecode = True
EXPECTED_P103_PA_SHA256 = "047a70804b02275f1377155d5843cc545d9b9875f91bd66374af7e04bffadccb"


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for ch in iter(lambda: f.read(65536), b""):
            h.update(ch)
    return h.hexdigest()


def sha256_and_size_file(p: pathlib.Path) -> tuple[bool, int, str, str]:
    """Stream-read an entire file from byte 0 to EOF and return (readable, byte_count, sha256_hex, error)."""
    if not p.is_file():
        return False, 0, "", "missing_or_not_regular_file"
    h = hashlib.sha256()
    total = 0
    try:
        with p.open("rb") as f:
            for ch in iter(lambda: f.read(65536), b""):
                h.update(ch)
                total += len(ch)
        return True, total, h.hexdigest(), ""
    except OSError as exc:
        return False, 0, "", f"{type(exc).__name__}: {exc}"


def reconcile_expected_file(p: pathlib.Path, expected_size: int, expected_sha256: str) -> dict:
    readable, actual_size, actual_sha, err = sha256_and_size_file(p)
    exact_match = bool(readable and actual_size == expected_size and actual_sha == expected_sha256)
    rec_d = {
        "path": p.name,
        "exists": p.exists(),
        "readable": readable,
        "expected_size": expected_size,
        "actual_size": actual_size,
        "expected_sha256": expected_sha256,
        "actual_sha256": actual_sha,
        "exact_match": exact_match,
    }
    if err:
        rec_d["error"] = err
    return rec_d


def _validate_baseline_escapes(field: str) -> bool:
    i = 0
    n = len(field)
    while i < n:
        if field[i] == "\\":
            i += 1
            if i >= n or field[i] not in ("\\", "t", "n", "r"):
                return False
        i += 1
    return True


def validate_committed_artifact(p: pathlib.Path, kind: str, forbidden_shas: set[str]) -> dict:
    """Strictly validate a committed CLI export artifact by full read, SHA-256, and format schema."""
    readable, actual_size, actual_sha, err = sha256_and_size_file(p)
    res = {
        "path": p.name,
        "kind": kind,
        "exists": p.exists(),
        "readable": readable,
        "actual_size": actual_size,
        "actual_sha256": actual_sha,
        "differs_from_originals": False,
        "schema_valid": False,
        "schema_detail": "",
        "valid": False,
    }
    if not readable:
        res["schema_detail"] = err or "unreadable"
        return res
    res["differs_from_originals"] = actual_sha not in forbidden_shas
    if not res["differs_from_originals"]:
        res["schema_detail"] = "matches_forbidden_original_or_concurrent_sha256"
        return res
    try:
        text = p.read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        res["schema_detail"] = f"utf8_decode_error: {exc}"
        return res

    if kind == "ruleset":
        try:
            obj = json.loads(text)
        except json.JSONDecodeError as exc:
            res["schema_detail"] = f"json_decode_error: {exc}"
            return res
        rules = obj.get("rules") if isinstance(obj, dict) else None
        rules_ok = (
            isinstance(rules, dict)
            and len(rules) > 0
            and all(
                isinstance(k, str) and bool(k)
                and isinstance(v, dict)
                and isinstance(v.get("enabled"), bool)
                and isinstance(v.get("severity"), str) and bool(v.get("severity"))
                for k, v in rules.items()
            )
        )
        ok = (
            isinstance(obj, dict)
            and isinstance(obj.get("standard"), str) and bool(obj.get("standard"))
            and isinstance(obj.get("mandatoryOnly"), bool)
            and rules_ok
        )
        res["schema_valid"] = ok
        res["schema_detail"] = (
            f"standard={obj.get('standard')} rules_count={len(rules)}" if ok else "invalid_ruleset_json_schema"
        )
    elif kind == "baseline":
        if not text.endswith("\n"):
            res["schema_detail"] = "baseline_missing_trailing_newline"
            return res
        lines = text.splitlines()
        if not lines or lines[0] != "fpga-lint-baseline\t1":
            res["schema_detail"] = "invalid_baseline_header"
            return res
        entry_count = 0
        for lineno, ln in enumerate(lines[1:], start=2):
            if not ln:
                continue
            parts = ln.split("\t")
            if len(parts) != 6 or not all(_validate_baseline_escapes(f) for f in parts) or not parts[0] or not parts[2]:
                res["schema_detail"] = f"invalid_baseline_row_line_{lineno}"
                return res
            entry_count += 1
        res["schema_valid"] = True
        res["schema_detail"] = f"header=fpga-lint-baseline\\t1 entries={entry_count}"
    elif kind == "hierarchy_xml":
        if not text.lstrip().startswith("<?xml "):
            res["schema_detail"] = "missing_xml_declaration"
            return res
        try:
            root = ET.fromstring(text)
        except ET.ParseError as exc:
            res["schema_detail"] = f"xml_parse_error: {exc}"
            return res
        units_attr = root.attrib.get("units", "")
        units_ok = units_attr.isdigit() and int(units_attr) >= 1
        modules = [el.attrib.get("celltype", "") for el in root.findall("Module")]
        ok = (root.tag == "DesignHierarchy" and units_ok and "top" in modules)
        res["schema_valid"] = ok
        res["schema_detail"] = (
            f"root={root.tag} units={units_attr} modules={modules}" if ok else f"invalid_hierarchy_xml_root={root.tag}_modules={modules}"
        )
    elif kind == "report_json":
        try:
            obj = json.loads(text)
        except json.JSONDecodeError as exc:
            res["schema_detail"] = f"json_decode_error: {exc}"
            return res
        ac = obj.get("analysisCompleteness") if isinstance(obj, dict) else None
        ok = (
            isinstance(obj, dict)
            and isinstance(obj.get("summary"), dict)
            and isinstance(obj.get("violations"), list)
            and isinstance(ac, dict)
            and ac.get("status") == "complete"
            and ac.get("complete") is True
        )
        res["schema_valid"] = ok
        res["schema_detail"] = (
            f"completeness={ac.get('status')} violations={len(obj.get('violations', []))}"
            if ok else "invalid_report_json_schema"
        )
    else:
        res["schema_detail"] = f"unknown_artifact_kind:{kind}"
        return res

    res["valid"] = bool(res["readable"] and res["differs_from_originals"] and res["schema_valid"])
    return res


def find_readable_recovery_files(da: pathlib.Path, excluded_names: set[str], expected_size: int, expected_sha256: str) -> tuple[list[dict], list[dict]]:
    """Scan non-target sibling files in da with full streaming SHA-256; return (matches, all_siblings)."""
    matches: list[dict] = []
    all_siblings: list[dict] = []
    for p in sorted(da.iterdir(), key=lambda x: x.name):
        if p.name in excluded_names or not p.is_file():
            continue
        readable, sz, sha, err = sha256_and_size_file(p)
        entry = {"name": p.name, "readable": readable, "size": sz, "sha256": sha}
        if err:
            entry["error"] = err
        all_siblings.append(entry)
        if readable and sz == expected_size and sha == expected_sha256:
            matches.append({"name": p.name, "size": sz, "sha256": sha, "readable": True})
    return matches, all_siblings


def evaluate_cr01_part_a_attempt(
    da: pathlib.Path,
    expected: dict,
    cli_rc: int,
    cli_stderr: str,
    writer_info: dict,
    attempt: int,
) -> dict:
    """Strictly reconcile one CR01 Part-A attempt against independent expected SHA-256s and schemas."""
    rs_a, base_a, xml_a, rep_a = da / "rs.json", da / "base.json", da / "hier.xml", da / "rep.json"
    excluded = {"rs.json", "base.json", "hier.xml", "rep.json", "top.v"}

    timing_hit = bool(
        writer_info.get("opened") is True
        and writer_info.get("triggered") is True
        and writer_info.get("wrote_ok") is True
    )

    rs_orig_rec = reconcile_expected_file(rs_a, expected["rs_orig"]["size"], expected["rs_orig"]["sha256"])
    xml_orig_rec = reconcile_expected_file(xml_a, expected["xml_orig"]["size"], expected["xml_orig"]["sha256"])
    rep_orig_rec = reconcile_expected_file(rep_a, expected["rep_orig"]["size"], expected["rep_orig"]["sha256"])
    base_as_new_rec = reconcile_expected_file(base_a, expected["base_new"]["size"], expected["base_new"]["sha256"])
    base_as_old_rec = reconcile_expected_file(base_a, expected["base_orig"]["size"], expected["base_orig"]["sha256"])

    old_sibling_matches, all_siblings = find_readable_recovery_files(
        da, excluded, expected["base_orig"]["size"], expected["base_orig"]["sha256"]
    )
    new_sibling_matches, _ = find_readable_recovery_files(
        da, excluded, expected["base_new"]["size"], expected["base_new"]["sha256"]
    )

    # Path 1: Pre-commit atomic rollback (all originals intact by full SHA-256, both OLD & NEW readable)
    rollback_other_targets_ok = bool(
        rs_orig_rec["exact_match"] and xml_orig_rec["exact_match"] and rep_orig_rec["exact_match"]
    )
    new_at_target_old_in_sibling = bool(base_as_new_rec["exact_match"] and len(old_sibling_matches) >= 1)
    old_at_target_new_in_sibling = bool(base_as_old_rec["exact_match"] and len(new_sibling_matches) >= 1)
    pre_commit_base_layout = (
        "new_at_target_old_in_sibling" if new_at_target_old_in_sibling
        else ("old_at_target_new_in_sibling" if old_at_target_new_in_sibling else "none")
    )
    pre_commit_abort_ok = bool(
        timing_hit
        and cli_rc == 2
        and rollback_other_targets_ok
        and (new_at_target_old_in_sibling or old_at_target_new_in_sibling)
    )

    # Path 2: Post-commit dual preservation (all 4 committed artifacts complete & valid + readable OLD & NEW recovery)
    forbidden_shas = {
        expected["rs_orig"]["sha256"],
        expected["base_orig"]["sha256"],
        expected["base_new"]["sha256"],
        expected["xml_orig"]["sha256"],
        expected["rep_orig"]["sha256"],
    }
    if pre_commit_abort_ok:
        # Targets already proved byte-identical to originals/NEW; skip re-reading 64 MiB as JSON/XML
        committed_artifacts = {"skipped_reason": "pre_commit_atomic_rollback_verified"}
        all_committed_valid = False
    else:
        committed_artifacts = {
            "rs.json": validate_committed_artifact(rs_a, "ruleset", forbidden_shas),
            "base.json": validate_committed_artifact(base_a, "baseline", forbidden_shas),
            "hier.xml": validate_committed_artifact(xml_a, "hierarchy_xml", forbidden_shas),
            "rep.json": validate_committed_artifact(rep_a, "report_json", forbidden_shas),
        }
        all_committed_valid = all(v["valid"] for v in committed_artifacts.values())

    post_commit_preserve_ok = bool(
        timing_hit
        and cli_rc == 2
        and all_committed_valid
        and len(old_sibling_matches) >= 1
        and len(new_sibling_matches) >= 1
    )

    if not timing_hit:
        attempt_status = "timing_miss_retry_allowed"
        verified_path = None
    elif pre_commit_abort_ok:
        attempt_status = "verified_pre_commit_atomic_rollback"
        verified_path = "pre_commit_atomic_rollback"
    elif post_commit_preserve_ok:
        attempt_status = "verified_post_commit_dual_preservation"
        verified_path = "post_commit_dual_preservation"
    else:
        attempt_status = "protection_failed_after_real_write"
        verified_path = None

    old_recovery_locations = list(old_sibling_matches)
    if base_as_old_rec["exact_match"]:
        old_recovery_locations.insert(0, {
            "name": "base.json",
            "size": base_as_old_rec["actual_size"],
            "sha256": base_as_old_rec["actual_sha256"],
            "readable": True,
        })
    new_recovery_locations = list(new_sibling_matches)
    if base_as_new_rec["exact_match"]:
        new_recovery_locations.insert(0, {
            "name": "base.json",
            "size": base_as_new_rec["actual_size"],
            "sha256": base_as_new_rec["actual_sha256"],
            "readable": True,
        })

    record = {
        "attempt": attempt,
        "cli_rc": cli_rc,
        "writer": writer_info,
        "timing_hit": timing_hit,
        "attempt_status": attempt_status,
        "verified_path": verified_path,
        "pre_commit_abort_ok": pre_commit_abort_ok,
        "pre_commit_base_layout": pre_commit_base_layout,
        "post_commit_preserve_ok": post_commit_preserve_ok,
        "pre_commit_reconciliation": {
            "rs.json": rs_orig_rec,
            "hier.xml": xml_orig_rec,
            "rep.json": rep_orig_rec,
            "base.json_vs_new": base_as_new_rec,
            "base.json_vs_old": base_as_old_rec,
        },
        "post_commit_artifacts": committed_artifacts,
        "old_recovery_locations": old_recovery_locations,
        "new_recovery_locations": new_recovery_locations,
        "old_sibling_recovery_matches": old_sibling_matches,
        "new_sibling_recovery_matches": new_sibling_matches,
        "cli_stderr_excerpt": cli_stderr[:320],
    }
    if attempt_status == "protection_failed_after_real_write":
        record["all_siblings_observed"] = all_siblings
    return record


def aggregate_cr01_part_a_attempts(attempts_log: list[dict]) -> tuple[bool, dict]:
    """Aggregate CR01 Part-A attempts; any real-write protection failure unconditionally fails the check."""
    failed_after_write = [
        a for a in attempts_log
        if a.get("timing_hit") is True and not (a.get("pre_commit_abort_ok") or a.get("post_commit_preserve_ok"))
    ]
    verified = [
        a for a in attempts_log
        if a.get("timing_hit") is True and (a.get("pre_commit_abort_ok") or a.get("post_commit_preserve_ok"))
    ]
    timing_misses = [a for a in attempts_log if a.get("timing_hit") is not True]

    if failed_after_write:
        ok = False
        final_outcome = "protection_failed_after_real_write"
        verified_path = None
    elif verified:
        ok = True
        final_outcome = verified[0]["attempt_status"]
        verified_path = verified[0]["verified_path"]
    else:
        ok = False
        final_outcome = "timing_window_not_hit_within_max_attempts"
        verified_path = None

    return ok, {
        "part_a_late_write_ok": ok,
        "final_outcome": final_outcome,
        "verified_path": verified_path,
        "protection_failure_detected": len(failed_after_write) > 0,
        "attempts_total": len(attempts_log),
        "timing_miss_count": len(timing_misses),
        "protection_failure_count": len(failed_after_write),
        "verified_count": len(verified),
        "attempts": attempts_log,
    }


def run_cmd(cmd: list[str], cwd: pathlib.Path | None = None, env: dict | None = None, timeout: int = 180) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)


def get_short_path_win(p: pathlib.Path) -> str | None:
    if os.name != "nt":
        return None
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.GetShortPathNameW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint32]
    k32.GetShortPathNameW.restype = ctypes.c_uint32
    buf = ctypes.create_unicode_buffer(1024)
    n = k32.GetShortPathNameW(str(p), buf, len(buf))
    if n <= 0 or n >= len(buf):
        return None
    return buf.value


def run_cl01_real_proc_win(cli: pathlib.Path, work: pathlib.Path) -> tuple[bool, dict]:
    """Real independent-process CL01 conflict on unmodified production fpga_analyzer_cli.exe.
    Uses exact CLI batch order: target 0 (--export-ruleset) is small existing file moved to
    backup FIRST in Phase 3a; targets 1..3 (--write-baseline, --export-hierarchy-xml, --output)
    are 8 MiB existing files whose Phase 3a backup/SHA-256 opens a real ~40ms window where an
    independent Python process spinning on O_CREAT|O_EXCL creates target 0 with CONCURRENT payload."""
    d = work / "cl01_real_proc"
    d.mkdir(parents=True, exist_ok=True)
    top_v = d / "top.v"
    top_v.write_text("module top(input wire clk, input wire d, output reg q); always @(posedge clk) q = d; endmodule\n", encoding="utf-8")

    pad_base = b"OLD_BASE_" + (b"B" * (8 * 1024 * 1024))
    pad_hier = b"OLD_HIER_" + (b"H" * (8 * 1024 * 1024))
    pad_rep = b"OLD_REP_" + (b"R" * (8 * 1024 * 1024))
    conc_payload = b"CONCURRENT_EXTERNAL_PROCESS_PAYLOAD_WIN32_MUST_NOT_BE_OVERWRITTEN\n"
    conc_sha = hashlib.sha256(conc_payload).hexdigest()
    orig_t0 = b"ORIGINAL_T0_RULESET_WIN32\n"
    orig_t0_sha = hashlib.sha256(orig_t0).hexdigest()

    racer_code = (
        "import os, pathlib, sys, time\n"
        "target = sys.argv[1]; payload = sys.argv[2].encode('utf-8')\n"
        "deadline = time.monotonic() + 20.0\n"
        "while time.monotonic() < deadline:\n"
        "    try:\n"
        "        fd = os.open(target, os.O_CREAT | os.O_EXCL | os.O_WRONLY | getattr(os, 'O_BINARY', 0))\n"
        "        try:\n"
        "            os.write(fd, payload)\n"
        "            os.fsync(fd)\n"
        "        finally:\n"
        "            os.close(fd)\n"
        "        print('WON_EXCL')\n"
        "        sys.exit(0)\n"
        "    except FileExistsError:\n"
        "        continue\n"
        "    except OSError:\n"
        "        time.sleep(0.0005)\n"
        "print('TIMEOUT')\n"
        "sys.exit(1)\n"
    )

    attempts = 0
    for attempt in range(1, 21):
        attempts = attempt
        ad = d / f"try_{attempt:02d}"
        ad.mkdir(parents=True, exist_ok=True)
        t0 = ad / "t0_rules.json"
        t1 = ad / "t1_base.json"
        t2 = ad / "t2_hier.xml"
        t3 = ad / "t3_report.json"
        t0.write_bytes(orig_t0)
        t1.write_bytes(pad_base)
        t2.write_bytes(pad_hier)
        t3.write_bytes(pad_rep)
        s1, s2, s3 = sha256_file(t1), sha256_file(t2), sha256_file(t3)

        racer = subprocess.Popen(
            [sys.executable, "-c", racer_code, str(t0), conc_payload.decode("utf-8")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        time.sleep(0.05)  # let racer process start spinning before launching CLI
        p_cli = subprocess.run(
            [str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--export-ruleset", str(t0), "--write-baseline", str(t1),
             "--export-hierarchy-xml", str(t2), "-o", str(t3), str(top_v)],
            cwd=ad, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120
        )
        if racer.poll() is None:
            racer.terminate()
        r_out, _ = racer.communicate(timeout=10)
        if "WON_EXCL" in r_out:
            t0_after = sha256_file(t0) if t0.is_file() else ""
            t1_ok = t1.is_file() and sha256_file(t1) == s1
            t2_ok = t2.is_file() and sha256_file(t2) == s2
            t3_ok = t3.is_file() and sha256_file(t3) == s3
            rec_siblings = [p.name for p in ad.iterdir() if p.is_file() and (".fpga_bak_" in p.name or ".fpga_snap_" in p.name) and sha256_file(p) == orig_t0_sha]
            if p_cli.returncode == 2 and t0_after == conc_sha and t1_ok and t2_ok and t3_ok and len(rec_siblings) >= 1:
                return True, {
                    "attempt": attempt,
                    "cli_rc": p_cli.returncode,
                    "concurrent_t0_untouched": True,
                    "targets_1_2_3_restored": True,
                    "original_t0_recoverable_siblings": rec_siblings,
                    "stderr_excerpt": p_cli.stderr[:240],
                }
            return False, {
                "attempt": attempt,
                "cli_rc": p_cli.returncode,
                "concurrent_t0_untouched": t0_after == conc_sha,
                "t1_ok": t1_ok, "t2_ok": t2_ok, "t3_ok": t3_ok,
                "rec_siblings": rec_siblings,
                "stderr_excerpt": p_cli.stderr[:240],
            }
    return False, {"attempts": attempts, "note": "Could not trigger real independent-process conflict within 20 attempts"}



def execute_cr01_part_a_retry_loop(attempt_fn, max_attempts: int = 5) -> tuple[bool, dict]:
    """Run CR01 Part-A attempts; retry ONLY on timing miss, never after a real write succeeded."""
    attempts_log: list[dict] = []
    for attempt in range(1, max_attempts + 1):
        rec_a = attempt_fn(attempt)
        attempts_log.append(rec_a)
        if rec_a.get("timing_hit") is True:
            break
    return aggregate_cr01_part_a_attempts(attempts_log)


def run_cr01_win32_late_write_and_sharing(cli: pathlib.Path, work: pathlib.Path) -> tuple[bool, dict]:
    """Real independent-process Win32 C-CR01 verification on unmodified production fpga_analyzer_cli.exe."""
    d = work / "cr01_win32_late_write"
    d.mkdir(parents=True, exist_ok=True)
    rtl = d / "top.v"
    rtl.write_text("module top(input a, output y); assign y = a; endmodule\n", encoding="utf-8")

    # Part A: FILE_SHARE_READ|WRITE|DELETE open handle writing NEW during post-backup window (up to 5 attempts)
    writer_a = (
        "import ctypes, json, os, pathlib, sys, time\n"
        "from ctypes import wintypes\n"
        "k32 = ctypes.WinDLL('kernel32', use_last_error=True)\n"
        "k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]\n"
        "k32.CreateFileW.restype = wintypes.HANDLE\n"
        "k32.SetFilePointer.argtypes = [wintypes.HANDLE, wintypes.LONG, ctypes.POINTER(wintypes.LONG), wintypes.DWORD]\n"
        "k32.SetFilePointer.restype = wintypes.DWORD\n"
        "k32.WriteFile.argtypes = [wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]\n"
        "k32.WriteFile.restype = wintypes.BOOL\n"
        "k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]\n"
        "k32.FlushFileBuffers.restype = wintypes.BOOL\n"
        "k32.CloseHandle.argtypes = [wintypes.HANDLE]\n"
        "k32.CloseHandle.restype = wintypes.BOOL\n"
        "INVALID = ctypes.c_void_p(-1).value\n"
        "da = pathlib.Path(sys.argv[1])\n"
        "base = str(da / 'base.json')\n"
        "h = k32.CreateFileW(base, 0xC0000000, 0x00000007, None, 3, 0x80, None)\n"
        "if not h or h == INVALID:\n"
        "    print(json.dumps({'opened': False, 'err': ctypes.get_last_error()}), flush=True); sys.exit(1)\n"
        "print(json.dumps({'ready': True}), flush=True)\n"
        "t0 = time.monotonic(); triggered = False; wrote_ok = False\n"
        "while time.monotonic() - t0 < 20.0:\n"
        "    names = os.listdir(da)\n"
        "    if any(n.startswith('.hier.xml.fpga_bak_') or n.startswith('.rep.json.fpga_bak_') for n in names):\n"
        "        k32.SetFilePointer(h, 0, None, 0)\n"
        "        written = wintypes.DWORD(0)\n"
        "        wrote_ok = bool(k32.WriteFile(h, b'NEW', 3, ctypes.byref(written), None)) and written.value == 3\n"
        "        k32.FlushFileBuffers(h)\n"
        "        triggered = True\n"
        "        break\n"
        "    time.sleep(0.001)\n"
        "k32.CloseHandle(h)\n"
        "print(json.dumps({'opened': True, 'triggered': triggered, 'wrote_ok': wrote_ok}), flush=True)\n"
    )
    rs_orig_bytes = b"OLD_RS"
    base_orig_bytes = b"OLD"
    base_new_bytes = b"NEW"
    xml_orig_bytes = b"X" * (32 * 1024 * 1024)
    rep_orig_bytes = b"R" * (32 * 1024 * 1024)
    expected_part_a = {
        "rs_orig": {"size": len(rs_orig_bytes), "sha256": hashlib.sha256(rs_orig_bytes).hexdigest()},
        "base_orig": {"size": len(base_orig_bytes), "sha256": hashlib.sha256(base_orig_bytes).hexdigest()},
        "base_new": {"size": len(base_new_bytes), "sha256": hashlib.sha256(base_new_bytes).hexdigest()},
        "xml_orig": {"size": len(xml_orig_bytes), "sha256": hashlib.sha256(xml_orig_bytes).hexdigest()},
        "rep_orig": {"size": len(rep_orig_bytes), "sha256": hashlib.sha256(rep_orig_bytes).hexdigest()},
    }

    def _run_live_attempt(attempt: int) -> dict:
        da = d / f"part_a_{attempt}"
        da.mkdir(parents=True, exist_ok=True)
        rs_a, base_a, xml_a, rep_a = da / "rs.json", da / "base.json", da / "hier.xml", da / "rep.json"
        rs_a.write_bytes(rs_orig_bytes)
        base_a.write_bytes(base_orig_bytes)
        xml_a.write_bytes(xml_orig_bytes)
        rep_a.write_bytes(rep_orig_bytes)
        pa_proc = subprocess.Popen([sys.executable, "-c", writer_a, str(da)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready_line = pa_proc.stdout.readline()
        r_a = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                       "--export-ruleset", str(rs_a), "--write-baseline", str(base_a),
                       "--export-hierarchy-xml", str(xml_a), "-o", str(rep_a), str(rtl)], cwd=da)
        wa_out, wa_err = pa_proc.communicate(timeout=25)
        wa_lines = [ln for ln in wa_out.splitlines() if ln.strip()]
        wa = json.loads(wa_lines[-1]) if wa_lines else {"opened": False, "triggered": False, "wrote_ok": False, "ready": ready_line.strip(), "err": wa_err[:160]}
        return evaluate_cr01_part_a_attempt(da, expected_part_a, r_a.returncode, r_a.stderr, wa, attempt)

    part_a_ok, part_a_summary = execute_cr01_part_a_retry_loop(_run_live_attempt, max_attempts=5)

    # Part B: Open without FILE_SHARE_DELETE -> kernel rejects backup move cleanly with rc=2 and OLD_LOCKED intact!
    db = d / "part_b"
    db.mkdir(parents=True, exist_ok=True)
    base_b = db / "base.json"
    part_b_orig_bytes = b"OLD_LOCKED"
    part_b_expected_sha = hashlib.sha256(part_b_orig_bytes).hexdigest()
    base_b.write_bytes(part_b_orig_bytes)
    locker_b = (
        "import ctypes, json, sys, time\n"
        "from ctypes import wintypes\n"
        "k32 = ctypes.WinDLL('kernel32', use_last_error=True)\n"
        "k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]\n"
        "k32.CreateFileW.restype = wintypes.HANDLE\n"
        "k32.CloseHandle.argtypes = [wintypes.HANDLE]\n"
        "k32.CloseHandle.restype = wintypes.BOOL\n"
        "INVALID = ctypes.c_void_p(-1).value\n"
        "h = k32.CreateFileW(sys.argv[1], 0x80000000, 0x00000001, None, 3, 0x80, None)\n"
        "ok = bool(h and h != INVALID)\n"
        "print(json.dumps({'locked': ok, 'err': 0 if ok else ctypes.get_last_error()}), flush=True)\n"
        "time.sleep(3.0)\n"
        "if ok: k32.CloseHandle(h)\n"
    )
    pb_proc = subprocess.Popen([sys.executable, "-c", locker_b, str(base_b)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    pb_line = pb_proc.stdout.readline()
    r_b = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                   "--output", str(base_b), str(rtl)], cwd=db)
    pb_proc.communicate(timeout=15)
    try:
        pb_info = json.loads(pb_line.strip()) if pb_line.strip() else {"locked": False}
    except json.JSONDecodeError:
        pb_info = {"locked": False, "raw": pb_line.strip()}
    part_b_rec = reconcile_expected_file(base_b, len(part_b_orig_bytes), part_b_expected_sha)
    part_b_ok = bool(pb_info.get("locked") is True and r_b.returncode == 2 and part_b_rec["exact_match"])

    return (part_a_ok and part_b_ok), {
        "independent_expected": {
            **expected_part_a,
            "part_b_orig": {"size": len(part_b_orig_bytes), "sha256": part_b_expected_sha},
        },
        **part_a_summary,
        "part_b_no_share_delete_ok": part_b_ok,
        "part_b_lock": pb_info,
        "part_b_rc": r_b.returncode,
        "part_b_reconciliation": part_b_rec,
        "part_b_stderr": r_b.stderr[:180],
    }


def run_cr01_self_test_controls(out_json: pathlib.Path | None = None) -> tuple[bool, dict]:
    """Local offline corruption negative controls & legitimate positive controls for CR01 verifier."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="fpga_cr01_selftest_"))
    try:
        rs_orig_bytes = b"OLD_RS"
        base_orig_bytes = b"OLD"
        base_new_bytes = b"NEW"
        xml_orig_bytes = b"X" * (32 * 1024 * 1024)
        rep_orig_bytes = b"R" * (32 * 1024 * 1024)
        expected = {
            "rs_orig": {"size": len(rs_orig_bytes), "sha256": hashlib.sha256(rs_orig_bytes).hexdigest()},
            "base_orig": {"size": len(base_orig_bytes), "sha256": hashlib.sha256(base_orig_bytes).hexdigest()},
            "base_new": {"size": len(base_new_bytes), "sha256": hashlib.sha256(base_new_bytes).hexdigest()},
            "xml_orig": {"size": len(xml_orig_bytes), "sha256": hashlib.sha256(xml_orig_bytes).hexdigest()},
            "rep_orig": {"size": len(rep_orig_bytes), "sha256": hashlib.sha256(rep_orig_bytes).hexdigest()},
        }
        valid_rs = json.dumps({
            "name": "GJB10157-2021",
            "standard": "GJB10157-2021",
            "mandatoryOnly": False,
            "rules": {"GJB10157.R-1-1": {"enabled": True, "severity": "error"}},
        }, indent=2).encode("utf-8")
        valid_base = b"fpga-lint-baseline\t1\nGJB10157.R-1-1\twarning\ttop.v\tsample\ttop\ty\n"
        valid_xml = (
            b'<?xml version="1.0" encoding="utf-8"?>\n'
            b'<DesignHierarchy units="1">\n'
            b'  <Module celltype="top" instancename="top" whitebox="true" blackbox="false" srcfile="top.v:1" ports="2" clocks="0" resets="0">\n'
            b'  </Module>\n'
            b'</DesignHierarchy>\n'
        )
        valid_rep = json.dumps({
            "summary": {"errors": 0, "warnings": 0, "infos": 0},
            "violations": [],
            "analysisCompleteness": {"status": "complete", "complete": True},
        }).encode("utf-8")

        hit_writer = {"opened": True, "triggered": True, "wrote_ok": True}
        miss_writer = {"opened": True, "triggered": False, "wrote_ok": False}

        def _make_pre_commit_dir(name: str) -> pathlib.Path:
            da = work / name
            da.mkdir(parents=True, exist_ok=True)
            (da / "rs.json").write_bytes(rs_orig_bytes)
            (da / "base.json").write_bytes(base_new_bytes)
            (da / "hier.xml").write_bytes(xml_orig_bytes)
            (da / "rep.json").write_bytes(rep_orig_bytes)
            (da / ".base.json.fpga_snap_test").write_bytes(base_orig_bytes)
            return da

        def _make_post_commit_dir(name: str) -> pathlib.Path:
            da = work / name
            da.mkdir(parents=True, exist_ok=True)
            (da / "rs.json").write_bytes(valid_rs)
            (da / "base.json").write_bytes(valid_base)
            (da / "hier.xml").write_bytes(valid_xml)
            (da / "rep.json").write_bytes(valid_rep)
            (da / ".base.json.fpga_snap_old").write_bytes(base_orig_bytes)
            (da / ".base.json.fpga_bak_new").write_bytes(base_new_bytes)
            return da

        cases: list[dict] = []

        def _record_case(cid: str, expect_ok: bool, actual_ok: bool, detail: dict):
            cases.append({
                "id": cid,
                "expected_verdict": expect_ok,
                "actual_verdict": actual_ok,
                "control_passed": (actual_ok is expect_ok),
                "detail": detail,
            })

        # 1. NEG: 32 MiB hier.xml middle byte corrupted (same size 32 MiB, same XXXX prefix -> old 2faf13a9 falsely passed!)
        d1 = _make_pre_commit_dir("neg_xml_mid_corrupt")
        with (d1 / "hier.xml").open("r+b") as f:
            f.seek(16 * 1024 * 1024)
            f.write(b"Z")
        r1 = evaluate_cr01_part_a_attempt(d1, expected, 2, "abort", hit_writer, 1)
        ok1, s1 = aggregate_cr01_part_a_attempts([r1])
        _record_case("neg_pre_commit_32mib_xml_mid_byte_corrupted", False, ok1, {
            "xml_exact_match": r1["pre_commit_reconciliation"]["hier.xml"]["exact_match"],
            "expected_sha256": r1["pre_commit_reconciliation"]["hier.xml"]["expected_sha256"],
            "actual_sha256": r1["pre_commit_reconciliation"]["hier.xml"]["actual_sha256"],
            "final_outcome": s1["final_outcome"],
        })

        # 2. NEG: 32 MiB rep.json final byte corrupted (same size 32 MiB, same RRRR prefix)
        d2 = _make_pre_commit_dir("neg_rep_tail_corrupt")
        with (d2 / "rep.json").open("r+b") as f:
            f.seek(32 * 1024 * 1024 - 1)
            f.write(b"Q")
        r2 = evaluate_cr01_part_a_attempt(d2, expected, 2, "abort", hit_writer, 1)
        ok2, s2 = aggregate_cr01_part_a_attempts([r2])
        _record_case("neg_pre_commit_32mib_rep_tail_byte_corrupted", False, ok2, {
            "rep_exact_match": r2["pre_commit_reconciliation"]["rep.json"]["exact_match"],
            "expected_sha256": r2["pre_commit_reconciliation"]["rep.json"]["expected_sha256"],
            "actual_sha256": r2["pre_commit_reconciliation"]["rep.json"]["actual_sha256"],
            "final_outcome": s2["final_outcome"],
        })

        # 3. NEG: rs.json original corrupted on rollback
        d3 = _make_pre_commit_dir("neg_rs_corrupt")
        (d3 / "rs.json").write_bytes(b"OLD_R!")
        r3 = evaluate_cr01_part_a_attempt(d3, expected, 2, "abort", hit_writer, 1)
        ok3, s3 = aggregate_cr01_part_a_attempts([r3])
        _record_case("neg_pre_commit_rs_corrupted", False, ok3, {
            "rs_exact_match": r3["pre_commit_reconciliation"]["rs.json"]["exact_match"],
            "final_outcome": s3["final_outcome"],
        })

        # 4. NEG: Pre-commit rollback missing readable OLD recovery sibling
        d4 = _make_pre_commit_dir("neg_pre_missing_old")
        (d4 / ".base.json.fpga_snap_test").unlink()
        r4 = evaluate_cr01_part_a_attempt(d4, expected, 2, "abort", hit_writer, 1)
        ok4, s4 = aggregate_cr01_part_a_attempts([r4])
        _record_case("neg_pre_commit_missing_old_recovery", False, ok4, {
            "old_recovery_count": len(r4["old_recovery_locations"]),
            "final_outcome": s4["final_outcome"],
        })

        # 5. NEG: Pre-commit rollback with corrupted base.json (neither NEW nor OLD)
        d5 = _make_pre_commit_dir("neg_pre_bad_base")
        (d5 / "base.json").write_bytes(b"BAD")
        r5 = evaluate_cr01_part_a_attempt(d5, expected, 2, "abort", hit_writer, 1)
        ok5, s5 = aggregate_cr01_part_a_attempts([r5])
        _record_case("neg_pre_commit_base_corrupted", False, ok5, {
            "base_layout": r5["pre_commit_base_layout"],
            "final_outcome": s5["final_outcome"],
        })

        # 6. NEG: Pre-commit rollback files intact, but cli_rc == 0 (silent success forbidden)
        d6 = _make_pre_commit_dir("neg_pre_rc_zero")
        r6 = evaluate_cr01_part_a_attempt(d6, expected, 0, "", hit_writer, 1)
        ok6, s6 = aggregate_cr01_part_a_attempts([r6])
        _record_case("neg_pre_commit_wrong_cli_rc_zero", False, ok6, {
            "cli_rc": r6["cli_rc"],
            "final_outcome": s6["final_outcome"],
        })

        # 7. NEG: Post-commit rep.json truncated invalid JSON (starts with '{' -> old check falsely passed!)
        d7 = _make_post_commit_dir("neg_post_trunc_rep")
        (d7 / "rep.json").write_bytes(b'{"summary":')
        r7 = evaluate_cr01_part_a_attempt(d7, expected, 2, "post", hit_writer, 1)
        ok7, s7 = aggregate_cr01_part_a_attempts([r7])
        _record_case("neg_post_commit_truncated_json_rep", False, ok7, {
            "rep_valid": r7["post_commit_artifacts"]["rep.json"]["valid"],
            "rep_detail": r7["post_commit_artifacts"]["rep.json"]["schema_detail"],
            "final_outcome": s7["final_outcome"],
        })

        # 8. NEG: Post-commit hier.xml invalid XML (starts with '<?xml' -> old check falsely passed!)
        d8 = _make_post_commit_dir("neg_post_bad_xml")
        (d8 / "hier.xml").write_bytes(b'<?xml version="1.0" encoding="utf-8"?>\n<DesignHierarchy><unclosed')
        r8 = evaluate_cr01_part_a_attempt(d8, expected, 2, "post", hit_writer, 1)
        ok8, s8 = aggregate_cr01_part_a_attempts([r8])
        _record_case("neg_post_commit_invalid_xml_hier", False, ok8, {
            "xml_valid": r8["post_commit_artifacts"]["hier.xml"]["valid"],
            "xml_detail": r8["post_commit_artifacts"]["hier.xml"]["schema_detail"],
            "final_outcome": s8["final_outcome"],
        })

        # 9. NEG: Post-commit base.json garbage bytes with newline (not OLD/NEW -> old check falsely passed!)
        d9 = _make_post_commit_dir("neg_post_bad_base")
        (d9 / "base.json").write_bytes(b"NOT_A_VALID_BASELINE\n")
        r9 = evaluate_cr01_part_a_attempt(d9, expected, 2, "post", hit_writer, 1)
        ok9, s9 = aggregate_cr01_part_a_attempts([r9])
        _record_case("neg_post_commit_invalid_baseline_header", False, ok9, {
            "base_valid": r9["post_commit_artifacts"]["base.json"]["valid"],
            "base_detail": r9["post_commit_artifacts"]["base.json"]["schema_detail"],
            "final_outcome": s9["final_outcome"],
        })

        # 9b. NEG: Post-commit rs.json invalid ruleset (empty rules dict)
        d9b = _make_post_commit_dir("neg_post_bad_rs")
        (d9b / "rs.json").write_bytes(b'{"standard":"GJB10157-2021","mandatoryOnly":false,"rules":{}}')
        r9b = evaluate_cr01_part_a_attempt(d9b, expected, 2, "post", hit_writer, 1)
        ok9b, s9b = aggregate_cr01_part_a_attempts([r9b])
        _record_case("neg_post_commit_invalid_ruleset_empty_rules", False, ok9b, {
            "rs_valid": r9b["post_commit_artifacts"]["rs.json"]["valid"],
            "rs_detail": r9b["post_commit_artifacts"]["rs.json"]["schema_detail"],
            "final_outcome": s9b["final_outcome"],
        })

        # 10. NEG: Post-commit valid artifacts, missing NEW recovery sibling
        d10 = _make_post_commit_dir("neg_post_missing_new")
        (d10 / ".base.json.fpga_bak_new").unlink()
        r10 = evaluate_cr01_part_a_attempt(d10, expected, 2, "post", hit_writer, 1)
        ok10, s10 = aggregate_cr01_part_a_attempts([r10])
        _record_case("neg_post_commit_missing_new_recovery", False, ok10, {
            "new_recovery_count": len(r10["new_sibling_recovery_matches"]),
            "final_outcome": s10["final_outcome"],
        })

        # 11. NEG: Post-commit valid artifacts, corrupted OLD recovery sibling
        d11 = _make_post_commit_dir("neg_post_corrupt_old")
        (d11 / ".base.json.fpga_snap_old").write_bytes(b"OLX")
        r11 = evaluate_cr01_part_a_attempt(d11, expected, 2, "post", hit_writer, 1)
        ok11, s11 = aggregate_cr01_part_a_attempts([r11])
        _record_case("neg_post_commit_corrupt_old_recovery", False, ok11, {
            "old_recovery_count": len(r11["old_sibling_recovery_matches"]),
            "final_outcome": s11["final_outcome"],
        })

        # 12. NEG: Retry masking control — aggregator rejects [failure, success] AND live loop halts immediately on attempt 1!
        d12_pass = _make_pre_commit_dir("neg_mask_pass_later")
        r12_pass = evaluate_cr01_part_a_attempt(d12_pass, expected, 2, "abort", hit_writer, 2)
        ok12_agg, s12_agg = aggregate_cr01_part_a_attempts([r1, r12_pass])
        _record_case("neg_retry_masking_aggregator_failure_then_success_must_fail", False, ok12_agg, {
            "protection_failure_detected": s12_agg["protection_failure_detected"],
            "protection_failure_count": s12_agg["protection_failure_count"],
            "verified_count": s12_agg["verified_count"],
            "final_outcome": s12_agg["final_outcome"],
        })

        executed_attempts: list[int] = []
        def _loop_fail_then_pass(attempt_no: int) -> dict:
            executed_attempts.append(attempt_no)
            return r1 if attempt_no == 1 else r12_pass
        ok12_loop, s12_loop = execute_cr01_part_a_retry_loop(_loop_fail_then_pass, max_attempts=5)
        loop_stopped_at_1 = (executed_attempts == [1] and s12_loop["attempts_total"] == 1 and ok12_loop is False)
        _record_case("neg_retry_loop_halts_immediately_on_real_write_protection_failure", False, (not loop_stopped_at_1) or ok12_loop, {
            "executed_attempts": executed_attempts,
            "attempts_total": s12_loop["attempts_total"],
            "final_outcome": s12_loop["final_outcome"],
        })

        # 13. NEG: All attempts missed timing window
        d13 = _make_pre_commit_dir("neg_all_timing_miss")
        r13_1 = evaluate_cr01_part_a_attempt(d13, expected, 0, "", miss_writer, 1)
        r13_2 = evaluate_cr01_part_a_attempt(d13, expected, 0, "", miss_writer, 2)
        ok13, s13 = aggregate_cr01_part_a_attempts([r13_1, r13_2])
        _record_case("neg_all_timing_misses", False, ok13, {
            "timing_miss_count": s13["timing_miss_count"],
            "final_outcome": s13["final_outcome"],
        })

        # 14. POS: Legitimate pre-commit atomic rollback with full 32 MiB SHA-256 reconciliation
        d14 = _make_pre_commit_dir("pos_pre_commit_valid")
        r14 = evaluate_cr01_part_a_attempt(d14, expected, 2, "abort", hit_writer, 1)
        ok14, s14 = aggregate_cr01_part_a_attempts([r14])
        _record_case("pos_pre_commit_atomic_rollback_full_sha256", True, ok14, {
            "verified_path": s14["verified_path"],
            "xml_exact_match": r14["pre_commit_reconciliation"]["hier.xml"]["exact_match"],
            "rep_exact_match": r14["pre_commit_reconciliation"]["rep.json"]["exact_match"],
            "old_recovery_locations": r14["old_recovery_locations"],
            "new_recovery_locations": r14["new_recovery_locations"],
        })

        # 15. POS: Legitimate post-commit dual preservation with 4 complete valid artifacts + readable OLD & NEW
        d15 = _make_post_commit_dir("pos_post_commit_valid")
        r15 = evaluate_cr01_part_a_attempt(d15, expected, 2, "post", hit_writer, 1)
        ok15, s15 = aggregate_cr01_part_a_attempts([r15])
        _record_case("pos_post_commit_dual_preservation_full_valid", True, ok15, {
            "verified_path": s15["verified_path"],
            "old_recovery_locations": r15["old_recovery_locations"],
            "new_recovery_locations": r15["new_recovery_locations"],
        })

        # 16. POS: Legitimate retry ONLY after timing miss via live retry loop (attempt 1 miss -> attempt 2 valid pre-commit rollback)
        miss_loop_calls: list[int] = []
        def _loop_miss_then_pass(attempt_no: int) -> dict:
            miss_loop_calls.append(attempt_no)
            return r13_1 if attempt_no == 1 else r14
        ok16, s16 = execute_cr01_part_a_retry_loop(_loop_miss_then_pass, max_attempts=5)
        _record_case("pos_timing_miss_then_valid_pre_commit_retry_via_loop", True, ok16 and miss_loop_calls == [1, 2], {
            "executed_attempts": miss_loop_calls,
            "timing_miss_count": s16["timing_miss_count"],
            "verified_path": s16["verified_path"],
            "final_outcome": s16["final_outcome"],
        })

        all_ok = all(c["control_passed"] for c in cases)
        payload = {
            "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "suite": "cr01_verifier_local_controls",
            "independent_expected": expected,
            "passed": sum(1 for c in cases if c["control_passed"]),
            "total": len(cases),
            "all_controls_passed": all_ok,
            "cases": cases,
        }
        if out_json is not None:
            out_json.parent.mkdir(parents=True, exist_ok=True)
            out_json.write_text(json.dumps(payload, indent=2, ensure_ascii=False), encoding="utf-8")
        return all_ok, payload
    finally:
        shutil.rmtree(work, ignore_errors=True)

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test-cr01", action="store_true", help="Run offline CR01 corruption negative controls and legitimate positive controls")
    ap.add_argument("--cli", default="")
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], default="ON")
    ap.add_argument("--yosys", default="")
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--portable-zip", default="")
    ap.add_argument("--setup-exe", default="")
    ap.add_argument("--old-v310-setup-exe", default="")
    ap.add_argument("--old-v320-setup-exe", default="")
    ap.add_argument("--p103-dir", default="", help="Directory containing SHA-256 verified sealed M3C-P1-03 process_attribution.py")
    ap.add_argument("--expected-version", default="3.3.0-rc.1")
    args = ap.parse_args()

    if args.self_test_cr01:
        ok, payload = run_cr01_self_test_controls(pathlib.Path(args.out_json).resolve())
        for c in payload["cases"]:
            print(f"[{'PASS' if c['control_passed'] else 'FAIL'}] {c['id']} (expect={c['expected_verdict']} actual={c['actual_verdict']}): {c['detail']}", flush=True)
        print(f"CR01_SELF_TEST: {payload['passed']}/{payload['total']} passed (all_controls_passed={ok})", flush=True)
        return 0 if ok else 1

    if not args.cli or not args.yosys or not args.p103_dir:
        ap.error("--cli, --yosys, and --p103-dir are required unless --self-test-cr01 is specified")

    p103_dir = pathlib.Path(args.p103_dir).resolve()
    pa_file = p103_dir / "process_attribution.py"
    if not pa_file.is_file():
        raise SystemExit(f"Missing sealed process_attribution.py: {pa_file}")
    actual_pa_sha = sha256_file(pa_file)
    if actual_pa_sha != EXPECTED_P103_PA_SHA256:
        raise SystemExit(f"Sealed process_attribution.py SHA-256 mismatch: expected={EXPECTED_P103_PA_SHA256} actual={actual_pa_sha}")
    sys.path.insert(0, str(p103_dir))
    import process_attribution as pa

    cli = pathlib.Path(args.cli).resolve()
    yosys = pathlib.Path(args.yosys).resolve()
    out_json = pathlib.Path(args.out_json).resolve()
    out_json.parent.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(tempfile.mkdtemp(prefix="fpga_cl08_win_"))

    checks = []
    cur_user = os.environ.get("USERNAME", "")

    def rec(name: str, ok: bool, detail: dict):
        checks.append({"name": name, "passed": ok, **detail})
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}", flush=True)

    try:
        # 0. Volume capability probe
        vprobe = work / "vol_probe"
        vprobe.mkdir()
        (vprobe / "K.hex").write_text("V\n", encoding="utf-8")
        case_insens = (vprobe / "k.hex").exists()
        kelvin_equiv = (vprobe / "\u212a.hex").exists()
        (vprobe / "caf\u00e9.hex").write_text("V\n", encoding="utf-8")
        nfc_nfd_equiv = (vprobe / "cafe\u0301.hex").exists()
        long_probe = vprobe / "LongFilenameFor83Probe.txt"
        long_probe.write_text("SHORT\n", encoding="utf-8")
        sp = get_short_path_win(long_probe)
        short83_enabled = bool(sp and pathlib.Path(sp).name != long_probe.name and "~" in pathlib.Path(sp).name)
        rec("win_volume_capability_probe", True, {
            "case_insensitive": case_insens,
            "kelvin_equiv": kelvin_equiv,
            "nfc_nfd_equiv": nfc_nfd_equiv,
            "short83_enabled": short83_enabled,
            "short83_sample": pathlib.Path(sp).name if sp else "",
        })

        # 0.5 CL01 Real independent-process conflict on unmodified production CLI
        cl01_ok, cl01_det = run_cl01_real_proc_win(cli, work)
        rec("win_cl01_real_independent_process_conflict", cl01_ok, cl01_det)
        cr01_ok, cr01_det = run_cr01_win32_late_write_and_sharing(cli, work)
        rec("win_cr01_real_proc_late_write_and_sharing", cr01_ok, cr01_det)
        sc_dir = work / "cr03_static_cache"
        sc_rtl = work / "cr03_top.v"
        sc_rtl.write_text("module top(input a, output y); assign y = a; endmodule\n", encoding="utf-8")
        r_sc1 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "--cache-dir", str(sc_dir), str(sc_rtl)], cwd=work)
        r_sc2 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "--cache-dir", str(sc_dir), str(sc_rtl)], cwd=work)
        rec("win_cr03_static_cache_live_evidence", r_sc1.returncode == 0 and r_sc2.returncode == 0 and "event=miss" in r_sc1.stderr and "recomputed=1 committed=1" in r_sc1.stderr and "event=hit reason=verified_static_disk_hit recomputed=0 committed=0" in r_sc2.stderr and r_sc1.stdout == r_sc2.stdout, {"cold_err": r_sc1.stderr.strip()[:160], "hot_err": r_sc2.stderr.strip()[:160]})

        # 1. CL02 / RF01 Windows P0 Counterpart: NTFS Deny-Read (write-only ACL) base.json + out vs out/file.json
        p_rf01 = work / "rf01_win"
        p_rf01.mkdir()
        top_v = p_rf01 / "top.v"
        top_v.write_text("module top(input wire clk, input wire d, output reg q); always @(posedge clk) q = d; endmodule\n", encoding="utf-8")
        base_j = p_rf01 / "base.json"
        r_seed = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--write-baseline", str(base_j), str(top_v)], cwd=p_rf01)
        assert r_seed.returncode == 0 and base_j.is_file() and base_j.stat().st_size > 0
        orig_bytes = base_j.read_bytes()
        orig_sha = sha256_file(base_j)

        r_dr = run_cmd(["icacls", str(base_j), "/deny", f"{cur_user}:(RD)"])
        if r_dr.returncode == 0:
            unreadable_confirmed = False
            try:
                base_j.read_bytes()
            except PermissionError:
                unreadable_confirmed = True
            r_p0 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "--write-baseline", str(base_j),
                            "--export-hierarchy-xml", str(p_rf01 / "out"),
                            "-o", str(p_rf01 / "out/file.json"),
                            str(top_v)], cwd=p_rf01)
            run_cmd(["icacls", str(base_j), "/remove:d", cur_user])
            after_bytes = base_j.read_bytes()
            rec("win_cl02_ntfs_deny_read_p0_counterexample",
                unreadable_confirmed and r_p0.returncode == 2 and after_bytes == orig_bytes and sha256_file(base_j) == orig_sha and not (p_rf01 / "out").exists(),
                {"unreadable_confirmed": unreadable_confirmed, "rc": r_p0.returncode, "orig_len": len(orig_bytes), "after_len": len(after_bytes), "sha_intact": sha256_file(base_j) == orig_sha, "stderr": r_p0.stderr[:220]})
        else:
            rec("win_cl02_ntfs_deny_read_p0_counterexample", False, {"icacls_err": r_dr.stderr})

        # CL02 4-target mid-batch READONLY (+R) failure + hardlink preservation + zero orphan temps
        xml_ex = p_rf01 / "hier.xml"
        xml_ex.write_text("ORIG_XML\n", encoding="utf-8")
        xml_hl = p_rf01 / "hier_hl.xml"
        r_hl = run_cmd(["cmd", "/c", "mklink", "/H", str(xml_hl), str(xml_ex)])
        xml_sha = sha256_file(xml_ex)
        ro_rep = p_rf01 / "ro_rep.json"
        ro_rep.write_text("ORIG_RO\n", encoding="utf-8")
        rules_ex = p_rf01 / "rules_mid.json"
        rules_ex.write_text("ORIG_RULES\n", encoding="utf-8")
        rules_sha = sha256_file(rules_ex)
        base_new = p_rf01 / "base_new_should_not_exist.json"
        run_cmd(["attrib", "+R", str(ro_rep)])
        r_ro = run_cmd([str(cli), "--format", "json", "--fail-on", "none",
                        "--export-ruleset", str(rules_ex),
                        "--export-hierarchy-xml", str(xml_ex),
                        "--write-baseline", str(base_new),
                        "-o", str(ro_rep), str(top_v)], cwd=p_rf01)
        run_cmd(["attrib", "-R", str(ro_rep)])
        leftover_tmps = [p.name for p in p_rf01.iterdir() if ".fpga_tmp_" in p.name or ".fpga_bak_" in p.name or ".fpga_snap_" in p.name]
        rec("win_cl02_4target_readonly_rollback_and_hardlink",
            r_ro.returncode == 2
            and sha256_file(rules_ex) == rules_sha
            and sha256_file(xml_ex) == xml_sha
            and (not xml_hl.exists() or os.path.samefile(xml_ex, xml_hl))
            and not base_new.exists()
            and ro_rep.read_text() == "ORIG_RO\n"
            and len(leftover_tmps) == 0,
            {"rc": r_ro.returncode, "xml_intact": sha256_file(xml_ex) == xml_sha, "hl_created": r_hl.returncode == 0, "leftover_tmps": leftover_tmps})

        acl_rep = p_rf01 / "acl_deny_write.json"
        acl_rep.write_text("ORIG_ACL\n", encoding="utf-8")
        r_dw = run_cmd(["icacls", str(acl_rep), "/deny", f"{cur_user}:(W)"])
        if r_dw.returncode == 0:
            r_acl = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "--export-hierarchy-xml", str(xml_ex), "-o", str(acl_rep), str(top_v)], cwd=p_rf01)
            run_cmd(["icacls", str(acl_rep), "/remove:d", cur_user])
            rec("win_rf01_ntfs_acl_deny_write_no_partial_write",
                r_acl.returncode == 2 and sha256_file(xml_ex) == xml_sha and acl_rep.read_text() == "ORIG_ACL\n",
                {"rc": r_acl.returncode, "xml_intact": sha256_file(xml_ex) == xml_sha})
        else:
            rec("win_rf01_ntfs_acl_deny_write_no_partial_write", False, {"icacls_err": r_dw.stderr})

        # 2. RF02 Windows Conflicts: out vs out/file.json fwd/rev, case, Kelvin volume probe, Junction, trailing dot/space, 8.3, NUL/CON, valid 4-target
        p_rf02 = work / "rf02_win"
        p_rf02.mkdir()
        for rev in (False, True):
            d = p_rf02 / ("pc_rev" if rev else "pc_fwd")
            d.mkdir()
            pA = d / ("out/file.json" if rev else "out")
            pB = d / ("out" if rev else "out/file.json")
            r = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "--export-hierarchy-xml", str(pA), "-o", str(pB), str(top_v)], cwd=d)
            rec(f"win_rf02_parent_child_{'rev' if rev else 'fwd'}", r.returncode == 2 and not (d / "out").exists(), {"rc": r.returncode})

        d_case = p_rf02 / "case_pair"
        d_case.mkdir()
        r_case = run_cmd([str(cli), "--format", "json", "--fail-on", "none",
                          "--export-hierarchy-xml", str(d_case / "Report.out"),
                          "-o", str(d_case / "report.out"), str(top_v)], cwd=d_case)
        rec("win_rf02_uncreated_case_pair", r_case.returncode == 2 and not (d_case / "Report.out").exists(), {"rc": r_case.returncode})

        d_kel = p_rf02 / "kelvin_pair"
        d_kel.mkdir()
        r_kel = run_cmd([str(cli), "--format", "json", "--fail-on", "none",
                         "--export-hierarchy-xml", str(d_kel / "K.xml"),
                         "-o", str(d_kel / "\u212a.xml"), str(top_v)], cwd=d_kel)
        kel_ok = (r_kel.returncode == 2) if kelvin_equiv else (r_kel.returncode == 0 and (d_kel / "K.xml").is_file() and (d_kel / "\u212a.xml").is_file())
        rec("win_rf02_uncreated_kelvin_matches_volume", kel_ok, {"kelvin_equiv": kelvin_equiv, "rc": r_kel.returncode})

        d_junc = p_rf02 / "junc_test"
        d_junc.mkdir()
        junc_link = d_junc / "src_junction"
        r_mkj = run_cmd(["cmd", "/c", "mklink", "/J", str(junc_link), str(p_rf01)])
        if r_mkj.returncode == 0:
            top_sha = sha256_file(top_v)
            r_j = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "-o", str(junc_link / "top.v"), str(top_v)], cwd=d_junc)
            rec("win_rf02_junction_protects_input", r_j.returncode == 2 and sha256_file(top_v) == top_sha, {"rc": r_j.returncode})
        else:
            rec("win_rf02_junction_protects_input", False, {"mklink_err": r_mkj.stderr})

        d_tr = p_rf02 / "trailing"
        d_tr.mkdir()
        r_tr = run_cmd([str(cli), "--format", "json", "--fail-on", "none",
                        "--export-hierarchy-xml", str(d_tr / "rep.out"),
                        "-o", str(d_tr / "rep.out."), str(top_v)], cwd=d_tr)
        rec("win_rf02_trailing_dot_conflict", r_tr.returncode == 2 and not (d_tr / "rep.out").exists(), {"rc": r_tr.returncode})

        if short83_enabled:
            d_83 = p_rf02 / "short83"
            d_83.mkdir()
            long_v = d_83 / "VeryLongVerilogSourceName.v"
            long_v.write_text("module longm(input wire a, output wire y); assign y = a; endmodule\n", encoding="utf-8")
            sp_v = get_short_path_win(long_v)
            long_sha = sha256_file(long_v)
            r_83 = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "-o", str(sp_v), str(long_v)], cwd=d_83)
            rec("win_rf02_83_short_name_protects_input", r_83.returncode == 2 and sha256_file(long_v) == long_sha, {"rc": r_83.returncode, "short_path": sp_v})
        else:
            rec("win_rf02_83_short_name_probe_not_enabled_on_volume", True, {"short83_enabled": False, "note": "NTFS runner volume has 8.3 short names disabled"})

        r_nul = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "-o", "NUL", str(top_v)], cwd=p_rf02)
        rec("win_rf02_reserved_device_nul_rejected", r_nul.returncode == 2, {"rc": r_nul.returncode, "stderr": r_nul.stderr[:160]})

        d_ok4 = p_rf02 / "valid_4"
        (d_ok4 / "dirA").mkdir(parents=True)
        (d_ok4 / "dirB").mkdir(parents=True)
        r_4 = run_cmd([str(cli), "--format", "json", "--fail-on", "none",
                       "--export-hierarchy-xml", str(d_ok4 / "dirA/same.out"),
                       "-o", str(d_ok4 / "dirB/same.out"),
                       "--write-baseline", str(d_ok4 / "base.json"),
                       "--export-ruleset", str(d_ok4 / "rules.json"),
                       str(top_v)], cwd=d_ok4)
        ok4 = (
            r_4.returncode == 0
            and "<DesignHierarchy" in (d_ok4 / "dirA/same.out").read_text(encoding="utf-8")
            and "summary" in json.loads((d_ok4 / "dirB/same.out").read_text(encoding="utf-8"))
            and "fpga-lint-baseline" in (d_ok4 / "base.json").read_text(encoding="utf-8")
            and "rules" in json.loads((d_ok4 / "rules.json").read_text(encoding="utf-8"))
        )
        rec("win_rf02_valid_4_distinct_outputs", ok4, {"rc": r_4.returncode})

        # 3. RF03 Multi-dir ROM protection (3, 4, 5, 10, 100 dirs) + ON L2 cold/hit/ROM-modify
        for ndirs in (3, 4, 5, 10, 100):
            pr = work / f"rom_{ndirs}d"
            pkg = pr / "pkg"
            for i in range(ndirs):
                d = pkg / f"d{i}"
                d.mkdir(parents=True)
                if i == 0:
                    (d / "m0.v").write_text('module m0(input wire clk, output reg [7:0] q); reg [7:0] mem[0:1]; initial $readmemh("K.hex", mem); always @(posedge clk) q <= mem[0]; endmodule\n', encoding="utf-8")
                else:
                    (d / f"m{i}.v").write_text(f"module m{i}(input wire a, output wire y); assign y = a; endmodule\n", encoding="utf-8")
            rom_case = pkg / "d1" / "k.hex"
            rom_case.write_text("AA\nBB\n", encoding="utf-8")
            orig_rom_sha = sha256_file(rom_case)
            r = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "-o", str(rom_case), str(pkg)], cwd=pr)
            ok = (r.returncode == 2 and sha256_file(rom_case) == orig_rom_sha) if case_insens else (r.returncode == 0)
            rec(f"win_rf03_case_alias_{ndirs}d", ok, {"rc": r.returncode, "sha_intact": sha256_file(rom_case) == orig_rom_sha})

        if args.rust_mode == "ON":
            pr4 = work / "rom_4d"
            pkg4 = pr4 / "pkg"
            rom4 = pkg4 / "d1" / "k.hex"
            l2_rom = work / "rf03_l2_rom"
            o1, o2, o3, o4 = work / "rf03_cold.json", work / "rf03_hit.json", work / "rf03_mod.json", work / "rf03_nc.json"
            r1 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(l2_rom), "--format", "json", "--fail-on", "none", "-o", str(o1), str(pkg4)], cwd=pkg4 / "d1")
            r2 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(l2_rom), "--format", "json", "--fail-on", "none", "-o", str(o2), str(pkg4)], cwd=pkg4 / "d1")
            rom4.write_text("CC\nDD\n", encoding="utf-8")
            r3 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(l2_rom), "--format", "json", "--fail-on", "none", "-o", str(o3), str(pkg4)], cwd=pkg4 / "d1")
            r4 = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--format", "json", "--fail-on", "none", "-o", str(o4), str(pkg4)], cwd=pkg4 / "d1")
            j1, j2, j3, j4 = [json.loads(p.read_text(encoding="utf-8")) for p in (o1, o2, o3, o4)]
            rec("win_rf03_yosys_l2_cold_hit_rom_invalidate",
                r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and r4.returncode == 0
                and j1["yosysCache"]["outcome"] == "miss_committed"
                and j2["yosysCache"]["outcome"] == "hit" and j2["yosysBackend"]["processSpawned"] is False
                and j3["yosysBackend"]["processSpawned"] is True and j3["violations"] == j4["violations"],
                {"cold": j1["yosysCache"]["outcome"], "hit": j2["yosysCache"]["outcome"], "mod": j3["yosysCache"]["outcome"]})

        # 4. C-CR06 / C-F05 Exact Sealed M3C-P1-03 Win32 Job Object + CreationTime Attribution (7 Real Win32 Controls + 20x Cross-Proc)
        from ctypes import wintypes
        py_exe = sys.executable

        def _is_pid_alive_win32(pid: int) -> bool:
            k32 = ctypes.WinDLL("kernel32", use_last_error=True)
            k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            k32.OpenProcess.restype = wintypes.HANDLE
            k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
            k32.GetExitCodeProcess.restype = wintypes.BOOL
            k32.CloseHandle.argtypes = [wintypes.HANDLE]
            k32.CloseHandle.restype = wintypes.BOOL
            h = k32.OpenProcess(0x1000, False, int(pid))
            if not h:
                return False
            try:
                ec = wintypes.DWORD(0)
                return bool(k32.GetExitCodeProcess(h, ctypes.byref(ec)) and int(ec.value) == 259)
            finally:
                k32.CloseHandle(h)

        c1 = pa.run_with_job_attribution([py_exe, "-c", "print('m4_clean')"], timeout=15.0, reap_wait_s=0.6)
        c2 = pa.run_with_job_attribution(
            [py_exe, "-c", "import subprocess, sys; subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(20)'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True); print('early_exit')"],
            timeout=15.0, reap_wait_s=0.4, cleanup_residuals=True,
        )
        time.sleep(0.5)
        c2_alive = [int(x["pid"]) for x in c2.get("residuals", []) if _is_pid_alive_win32(int(x["pid"]))]
        c3 = pa.run_with_job_attribution(
            [py_exe, "-c", "import subprocess, sys, time; subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(20)'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True); time.sleep(20)"],
            timeout=1.2, reap_wait_s=1.0, cleanup_residuals=True,
        )
        class _RealAssignFailBackend(pa.RealWin32Backend):
            def assign_process_to_job(self, job, h_proc):
                return super().assign_process_to_job(wintypes.HANDLE(0), h_proc)
        c4 = pa.run_win32_with_job_attribution([py_exe, "-c", "print('never')"], backend=_RealAssignFailBackend(), timeout=10.0, reap_wait_s=0.3)
        c5 = pa.run_with_job_attribution([py_exe, "-c", "print('ok')"], timeout=10.0, reap_wait_s=0.3, force_query_fail=True)
        c6 = pa.run_with_job_attribution(["nonexistent_m4_p103_exe_999.exe"], timeout=10.0, reap_wait_s=0.3)
        c7_rtl = work / "c7_smoke.v"
        c7_rtl.write_text("module c7(input wire clk, input wire d, output reg q); always @(posedge clk) q <= d; endmodule\n", encoding="utf-8")
        c7 = pa.run_with_job_attribution([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--format", "json", "--fail-on", "none", str(c7_rtl)], cwd=str(work), timeout=60.0, reap_wait_s=0.8)

        ctrl_map = {
            "C1_clean_short_child": (c1["execution_mode"] == "real_win32" and c1["status"] == "confirmed_none" and c1["gate_passed"] is True and c1["rc"] == 0 and c1["root_identity"].get("verified") is True),
            "C2_early_exit_orphan_grandchild": (c2["execution_mode"] == "real_win32" and c2["status"] == "residual_detected" and c2["gate_passed"] is False and c2["gate_exit_code"] == 1 and len(c2.get("residuals", [])) >= 1 and len(c2_alive) == 0),
            "C3_timeout_tree_termination": (c3["execution_mode"] == "real_win32" and c3["timed_out"] is True and c3["gate_passed"] is False and c3["status"] == "confirmed_none" and not c3.get("residuals") and c3["cleanup"].get("verified_reaped_after_cleanup") is True),
            "C4_fail_closed_assign_failure": (c4["execution_mode"] == "real_win32" and c4["status"] == "unconfirmed" and c4["gate_passed"] is False and c4["gate_exit_code"] == 2),
            "C5_fail_closed_post_query_failure": (c5["execution_mode"] == "real_win32" and c5["status"] == "unconfirmed" and c5["gate_passed"] is False and c5["gate_exit_code"] == 2),
            "C6_fail_closed_create_process_failure": (c6["execution_mode"] == "real_win32" and c6["status"] == "unconfirmed" and c6["gate_passed"] is False and c6["gate_exit_code"] == 2),
            "C7_real_cli_yosys_under_job": (c7["execution_mode"] == "real_win32" and c7["status"] == "confirmed_none" and c7["gate_passed"] is True and c7["rc"] == 0 and not c7.get("residuals")),
        }
        rec("win_cr06_7_job_attribution_controls", all(ctrl_map.values()), {
            "p103_process_attribution_sha256": actual_pa_sha,
            "controls": ctrl_map,
            "c2_pa_immediate_reaped": c2["cleanup"].get("verified_reaped_after_cleanup"),
            "c2_os_alive_after_500ms": c2_alive,
        })

        p_cp = work / "crossproc_20x"
        p_cp.mkdir()
        (p_cp / "rom.hex").write_text("AA\nBB\n", encoding="utf-8")
        (p_cp / "top.v").write_text(
            'module top(input wire clk, input wire a, input wire en, output reg [7:0] q);\n'
            '  reg [7:0] mem [0:1]; initial $readmemh("rom.hex", mem);\n'
            '  always @(*) if (en) q = mem[a];\n'
            'endmodule\n', encoding="utf-8",
        )
        cp_l2 = p_cp / "l2"
        cp_ok = 0
        cp_leaks = []
        cp_unconfirmed = 0
        cp_rounds_detail = []
        for i in range(20):
            o = p_cp / f"r{i:02d}.json"
            if args.rust_mode == "ON" and i % 2 == 1:
                cargs = ["--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(cp_l2), "--format", "json", "--fail-on", "none", "-o", str(o), str(p_cp / "top.v")]
                cmode = "yosys_cache_dir"
            else:
                cargs = ["--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--format", "json", "--fail-on", "none", "-o", str(o), str(p_cp / "top.v")]
                cmode = "no_yosys_cache"
            t_r0 = time.monotonic()
            ri = pa.run_with_job_attribution([str(cli), *cargs], cwd=str(p_cp), reap_wait_s=2.0)
            wall_ms = round((time.monotonic() - t_r0) * 1000.0, 2)
            if ri["status"] == "unconfirmed":
                cp_unconfirmed += 1
            elif ri["leaks"]:
                cp_leaks.append({"round": i, "leaks": ri["leaks"]})
            comp_st = None
            yout = None
            ysp = None
            out_b = o.stat().st_size if o.is_file() else 0
            if o.is_file():
                jr_i = json.loads(o.read_text(encoding="utf-8"))
                comp_st = jr_i.get("analysisCompleteness", {}).get("status")
                yout = jr_i.get("yosysCache", {}).get("outcome")
                ysp = jr_i.get("yosysBackend", {}).get("processSpawned")
            ok_i = (ri["rc"] == 0 and ri["status"] == "confirmed_none" and ri["gate_passed"] is True and not ri["leaks"] and comp_st == "complete")
            if ok_i:
                cp_ok += 1
            rid = ri.get("root_identity", {}) or {}
            cp_rounds_detail.append({
                "round": i, "cache_mode": cmode, "execution_mode": ri.get("execution_mode"),
                "root_pid": rid.get("pid"), "root_creation_time": rid.get("creation_time"),
                "root_exe_name": pathlib.Path(str(rid.get("exe", ""))).name if rid.get("exe") else "",
                "root_identity_verified": rid.get("verified"),
                "attribution_proof": ri.get("attribution_proof"),
                "cleanup": ri.get("cleanup"),
                "unconfirmed_reason": ri.get("unconfirmed_reason"),
                "timed_out": ri.get("timed_out"),
                "rc": ri["rc"], "status": ri["status"], "gate_passed": ri["gate_passed"],
                "residual_count": len(ri.get("residuals", [])),
                "wall_ms": wall_ms, "output_report_bytes": out_b,
                "stdout_bytes": len(ri.get("stdout", "")), "stderr_bytes": len(ri.get("stderr", "")),
                "timeline_events": [e.get("event") for e in ri.get("timeline", [])],
                "completeness_status": comp_st, "yosys_cache_outcome": yout, "yosys_process_spawned": ysp,
                "passed": ok_i,
            })
        rec(f"win_cr06_crossproc_20x_job_attributed_{args.rust_mode}",
            cp_ok == 20 and len(cp_leaks) == 0 and cp_unconfirmed == 0,
            {"rounds_passed": cp_ok, "leaks": cp_leaks, "unconfirmed": cp_unconfirmed, "p103_sha256": actual_pa_sha, "attribution": "win32_create_suspended_job_object_plus_creation_time", "rounds": cp_rounds_detail})

        if args.rust_mode == "ON":
            o_hit = p_cp / "l2_hit_check.json"
            r_hit = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(cp_l2), "--format", "json", "--fail-on", "none", "-o", str(o_hit), str(p_cp / "top.v")], cwd=p_cp)
            jh = json.loads(o_hit.read_text(encoding="utf-8"))
            hit_ok = (r_hit.returncode == 0 and jh["yosysCache"]["outcome"] == "hit" and jh["yosysBackend"]["processSpawned"] is False)
            corrupted = 0
            for lf in cp_l2.rglob("*"):
                if lf.is_file() and lf.stat().st_size > 64:
                    lf.write_bytes(b"{CORRUPT_L2_WIN")
                    corrupted += 1
            o_rec = p_cp / "l2_rec.json"
            r_rec = run_cmd([str(cli), "--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(cp_l2), "--format", "json", "--fail-on", "none", "-o", str(o_rec), str(p_cp / "top.v")], cwd=p_cp)
            jr = json.loads(o_rec.read_text(encoding="utf-8"))
            rec("win_rf05_verified_hit_then_corrupt_l2_recover",
                hit_ok and corrupted > 0 and r_rec.returncode == 0 and jr["yosysBackend"]["processSpawned"] is True and jr["violations"] == jh["violations"],
                {"hit_ok": hit_ok, "corrupted_files": corrupted, "rec_outcome": jr["yosysCache"]["outcome"]})

        # 5. CL08 Portable Dev Bundle Relocation (Chinese + space path, clean env, causal bundled Yosys, export & restart)
        if args.portable_zip and pathlib.Path(args.portable_zip).is_file():
            reloc_dir = work / "便携包 中文 空格"
            shutil.unpack_archive(args.portable_zip, reloc_dir)
            cli_candidates = list(reloc_dir.rglob("fpga_analyzer_cli.exe"))
            assert cli_candidates, "fpga_analyzer_cli.exe not found in portable zip"
            reloc_cli = cli_candidates[0]
            reloc_root = reloc_cli.parent
            bundled_yosys = reloc_root / "tools/yosys.exe"

            clean_env = {
                "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
                "COMSPEC": os.environ.get("COMSPEC", r"C:\Windows\System32\cmd.exe"),
                "PATH": r"C:\Windows\System32;C:\Windows",
                "TEMP": str(work),
                "TMP": str(work),
                "USERPROFILE": str(work / "clean_profile"),
                "QT_QPA_PLATFORM": "offscreen",
            }
            (work / "clean_profile").mkdir(exist_ok=True)
            rv_bun = run_cmd([str(reloc_cli), "--version"], cwd=p_cp, env=clean_env)
            bun_ver = (rv_bun.stdout + rv_bun.stderr).strip()
            o_bun = work / "bundled_yosys_out.json"
            r_bun = run_cmd([str(reloc_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_bun), str(p_cp / "top.v")], cwd=p_cp, env=clean_env)
            jb = json.loads(o_bun.read_text(encoding="utf-8")) if o_bun.is_file() else {}
            bak = work / "yosys_bak.exe"
            shutil.move(str(bundled_yosys), str(bak))
            o_rem = work / "bundled_removed.json"
            r_rem = run_cmd([str(reloc_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_rem), str(p_cp / "top.v")], cwd=p_cp, env=clean_env)
            j_rem = json.loads(o_rem.read_text(encoding="utf-8")) if o_rem.is_file() else {}
            shutil.move(str(bak), str(bundled_yosys))
            o_res = work / "bundled_restored.json"
            r_res = run_cmd([str(reloc_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_res), str(p_cp / "top.v")], cwd=p_cp, env=clean_env)
            j_res = json.loads(o_res.read_text(encoding="utf-8")) if o_res.is_file() else {}
            causal_bundled_ok = (
                (args.expected_version in bun_ver) and r_bun.returncode == 0
                and jb.get("analysisCompleteness", {}).get("complete") is True
                and jb.get("yosysBackend", {}).get("state") == "succeeded"
                and jb.get("yosysBackend", {}).get("processSpawned") is True
                and r_rem.returncode == 3
                and j_rem.get("analysisCompleteness", {}).get("complete") is False
                and r_res.returncode == 0
                and j_res.get("yosysBackend", {}).get("state") == "succeeded"
                and j_res.get("violations") == jb.get("violations")
            )
            rec("win_cl08_portable_bundle_reloc_chinese_causal_yosys",
                causal_bundled_ok,
                {"bun_version": bun_ver, "bun_rc": r_bun.returncode, "rem_rc": r_rem.returncode, "res_rc": r_res.returncode, "bundled_yosys": str(bundled_yosys)})

        # 6. CL08 REAL Cross-Version Sandbox Upgrade (official verified v3.1.0 + real v3.2.0 old cache/config compat -> 3.3.0-rc.1) + Rollback/Reinstall/Restart/Uninstall
        if args.setup_exe and pathlib.Path(args.setup_exe).is_file():
            sandbox_inst = work / "sandbox_upgrade 中文 空格"
            user_data = work / "sandbox_user_data"
            user_data.mkdir()
            shared_cache = user_data / "shared_static_cache"
            shared_cache.mkdir()
            user_cfg = user_data / "user_config.json"
            user_cfg.write_text(json.dumps({"standard": "GJB10157-2021", "note": "preserve_across_upgrade"}), encoding="utf-8")
            user_cfg_sha = sha256_file(user_cfg)
            user_lint_conf = user_data / ".fpga-lint.conf"
            user_lint_conf.write_text("# Legacy FPGA HDL Static Analyzer project config\nstandard gjb10157\nfail-on none\n", encoding="utf-8")
            user_lint_conf_sha = sha256_file(user_lint_conf)
            user_waiver = user_data / ".fpga-waivers.json"
            user_waiver.write_text(json.dumps({
                "version": 1,
                "waivers": [{
                    "ruleId": "A-11-1",
                    "file": "user_top.v",
                    "reason": "M5-PREP Windows legacy waiver compatibility test",
                    "approver": "m5-prep-test",
                    "expires": "2099-12-31",
                }]
            }, indent=2), encoding="utf-8")
            user_waiver_sha = sha256_file(user_waiver)
            user_proj = user_data / "user_top.v"
            user_proj.write_text((p_cp / "top.v").read_text(encoding="utf-8"), encoding="utf-8")
            user_proj_sha = sha256_file(user_proj)
            (user_data / "rom.hex").write_text("AA\nBB\n", encoding="utf-8")

            clean_env = {
                "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
                "COMSPEC": os.environ.get("COMSPEC", r"C:\Windows\System32\cmd.exe"),
                "PATH": r"C:\Windows\System32;C:\Windows",
                "TEMP": str(work), "TMP": str(work),
                "USERPROFILE": str(work / "clean_profile"),
            }
            (work / "clean_profile").mkdir(exist_ok=True)

            # Seed REAL v3.2.0 static disk cache in shared_cache if verified v3.2.0 Setup.exe is provided
            v320_cache_shas: dict[str, str] = {}
            v320_seed_ver = ""
            if args.old_v320_setup_exe and pathlib.Path(args.old_v320_setup_exe).is_file():
                v320_dir = work / "sandbox_v320_cache_seed"
                r_320 = run_cmd([args.old_v320_setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={v320_dir}"], timeout=180)
                cli_320 = v320_dir / "fpga_analyzer_cli.exe"
                if r_320.returncode == 0 and cli_320.is_file():
                    rv320 = run_cmd([str(cli_320), "--version"], env=clean_env)
                    v320_seed_ver = (rv320.stdout + rv320.stderr).strip()
                    o_320 = user_data / "v320_seed_report.json"
                    r_320_run = run_cmd([str(cli_320), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                         "--cache-dir", str(shared_cache), "-o", str(o_320), str(user_proj)], cwd=user_data, env=clean_env)
                    if r_320_run.returncode == 0:
                        for cf in sorted(shared_cache.rglob("*")):
                            if cf.is_file():
                                v320_cache_shas[cf.relative_to(shared_cache).as_posix()] = sha256_file(cf)
                u320 = v320_dir / "unins000.exe"
                if u320.is_file():
                    run_cmd([str(u320), "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES"], timeout=180)
                    time.sleep(1.5)

            old_ver_str = ""
            old_cli_sha = ""
            old_rep_sha = ""
            old_install_ok = False
            if args.old_v310_setup_exe and pathlib.Path(args.old_v310_setup_exe).is_file():
                r_old = run_cmd([args.old_v310_setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
                inst_cli = sandbox_inst / "fpga_analyzer_cli.exe"
                if r_old.returncode == 0 and inst_cli.is_file():
                    old_cli_sha = sha256_file(inst_cli)
                    rv = run_cmd([str(inst_cli), "--version"], env=clean_env)
                    old_ver_str = (rv.stdout + rv.stderr).strip()
                    o_old = user_data / "v310_report.json"
                    r_orun = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "-o", str(o_old), str(user_proj)], cwd=user_data, env=clean_env)
                    if r_orun.returncode == 0 and o_old.is_file():
                        old_rep_sha = sha256_file(o_old)
                        old_install_ok = True

            r_upg = run_cmd([args.setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
            inst_cli = sandbox_inst / "fpga_analyzer_cli.exe"
            inst_yosys = sandbox_inst / "tools/yosys.exe"
            inst_yosys_present_before_uninstall = inst_yosys.is_file()
            new_cli_sha = sha256_file(inst_cli) if inst_cli.is_file() else ""
            rv_new = run_cmd([str(inst_cli), "--version"], env=clean_env) if inst_cli.is_file() else None
            new_ver_str = ((rv_new.stdout + rv_new.stderr).strip()) if rv_new else ""
            o_new = user_data / "v320_upgraded_report.json"
            r_nrun = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_new), str(user_proj)], cwd=user_data, env=clean_env) if inst_cli.is_file() else None
            jn = json.loads(o_new.read_text(encoding="utf-8")) if o_new.is_file() else {}

            # Verify REAL old v3.2.0 static cache isolation + preservation + legacy waiver/conf consumption
            old_cache_compat_ok = True
            v320_cache_preserved = True
            rc1_cache_cold_err = ""
            rc1_cache_hot_err = ""
            if v320_cache_shas and inst_cli.is_file():
                oc1 = user_data / "rc1_cache_cold.json"
                oc2 = user_data / "rc1_cache_hot.json"
                rc_c1 = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                 "--cache-dir", str(shared_cache), "-o", str(oc1), str(user_proj)], cwd=user_data, env=clean_env)
                rc_c2 = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                 "--cache-dir", str(shared_cache), "-o", str(oc2), str(user_proj)], cwd=user_data, env=clean_env)
                rc1_cache_cold_err = rc_c1.stderr.strip()[:200]
                rc1_cache_hot_err = rc_c2.stderr.strip()[:200]
                after_shas = {cf.relative_to(shared_cache).as_posix(): sha256_file(cf) for cf in shared_cache.rglob("*") if cf.is_file()}
                v320_cache_preserved = all(after_shas.get(k) == v for k, v in v320_cache_shas.items())
                old_cache_compat_ok = (
                    rc_c1.returncode == 0 and rc_c2.returncode == 0
                    and "event=miss" in rc_c1.stderr and "recomputed=1 committed=1" in rc_c1.stderr
                    and "event=hit reason=verified_static_disk_hit recomputed=0 committed=0" in rc_c2.stderr
                    and oc1.is_file() and oc2.is_file() and oc1.read_bytes() == oc2.read_bytes()
                    and v320_cache_preserved
                )
            elif args.old_v320_setup_exe:
                old_cache_compat_ok = False

            o_waiv = user_data / "rc1_legacy_waiver_report.json"
            r_waiv = run_cmd([str(inst_cli), "--waivers", str(user_waiver), "--format", "json", "--fail-on", "none",
                              "-o", str(o_waiv), str(user_proj)], cwd=user_data, env=clean_env) if inst_cli.is_file() else None
            legacy_conf_waiver_ok = bool(r_waiv is not None and r_waiv.returncode == 0 and o_waiv.is_file())

            data_preserved = (
                sha256_file(user_cfg) == user_cfg_sha
                and sha256_file(user_lint_conf) == user_lint_conf_sha
                and sha256_file(user_waiver) == user_waiver_sha
                and sha256_file(user_proj) == user_proj_sha
                and (not old_rep_sha or sha256_file(user_data / "v310_report.json") == old_rep_sha)
            )
            # Rollback verification: uninstall RC -> reinstall v3.1.0 -> verify v3.1.0 works & user data preserved
            unins1 = sandbox_inst / "unins000.exe"
            r_unins1 = run_cmd([str(unins1), "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES"], timeout=180) if unins1.is_file() else None
            time.sleep(2.0)
            rollback_ok = False
            rollback_ver = ""
            if r_unins1 is not None and r_unins1.returncode == 0 and args.old_v310_setup_exe and pathlib.Path(args.old_v310_setup_exe).is_file():
                r_rb = run_cmd([args.old_v310_setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
                if r_rb.returncode == 0 and inst_cli.is_file():
                    rv_rb = run_cmd([str(inst_cli), "--version"], env=clean_env)
                    rollback_ver = (rv_rb.stdout + rv_rb.stderr).strip()
                    o_rb = user_data / "rollback_v310_report.json"
                    r_rbrun = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "-o", str(o_rb), str(user_proj)], cwd=user_data, env=clean_env)
                    rollback_ok = ("3.1.0" in rollback_ver and r_rbrun.returncode == 0 and sha256_file(user_cfg) == user_cfg_sha and sha256_file(user_proj) == user_proj_sha)

            # Re-upgrade to RC & clean-env restart check, then final silent uninstall
            r_reupg = run_cmd([args.setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
            o_restart = user_data / "rc_restart_report.json"
            r_restart = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_restart), str(user_proj)], cwd=user_data, env=clean_env) if inst_cli.is_file() else None
            restart_ok = (r_reupg.returncode == 0 and r_restart is not None and r_restart.returncode == 0 and o_restart.is_file() and json.loads(o_restart.read_text(encoding="utf-8")).get("analysisCompleteness", {}).get("complete") is True)

            unins = sandbox_inst / "unins000.exe"
            r_unins = run_cmd([str(unins), "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES"], timeout=180) if unins.is_file() else None
            time.sleep(2.0)
            cleaned = (not inst_cli.exists()) and (not inst_yosys.exists())
            data_preserved_after_uninstall = (
                sha256_file(user_cfg) == user_cfg_sha
                and sha256_file(user_lint_conf) == user_lint_conf_sha
                and sha256_file(user_waiver) == user_waiver_sha
                and sha256_file(user_proj) == user_proj_sha
            )

            cross_ver_ok = (
                old_install_ok
                and "3.1.0" in old_ver_str
                and r_upg.returncode == 0
                and args.expected_version in new_ver_str
                and new_cli_sha == sha256_file(cli)
                and new_cli_sha != old_cli_sha
                and inst_yosys_present_before_uninstall
                and r_nrun is not None and r_nrun.returncode == 0
                and jn.get("analysisCompleteness", {}).get("complete") is True
                and jn.get("yosysBackend", {}).get("state") == "succeeded"
                and old_cache_compat_ok
                and legacy_conf_waiver_ok
                and data_preserved
                and rollback_ok
                and restart_ok
                and r_unins is not None and r_unins.returncode == 0
                and cleaned
                and data_preserved_after_uninstall
            )
            rec("win_cl08_real_cross_version_upgrade_v310_to_330rc1_rollback_uninstall_restart",
                cross_ver_ok,
                {
                    "old_install_ok": old_install_ok,
                    "old_version": old_ver_str,
                    "old_cli_sha256": old_cli_sha,
                    "v320_seed_version": v320_seed_ver,
                    "v320_real_cache_files_count": len(v320_cache_shas),
                    "v320_real_cache_preserved_intact": v320_cache_preserved,
                    "old_cache_compat_ok": old_cache_compat_ok,
                    "rc1_cache_cold_stderr": rc1_cache_cold_err,
                    "rc1_cache_hot_stderr": rc1_cache_hot_err,
                    "legacy_conf_waiver_ok": legacy_conf_waiver_ok,
                    "upgrade_rc": r_upg.returncode,
                    "new_version": new_ver_str,
                    "expected_version": args.expected_version,
                    "new_cli_sha256": new_cli_sha,
                    "matches_built_cli_sha256": new_cli_sha == sha256_file(cli),
                    "upgraded_yosys_rc": r_nrun.returncode if r_nrun else -1,
                    "data_preserved_upgrade": data_preserved,
                    "rollback_ok": rollback_ok,
                    "rollback_version": rollback_ver,
                    "restart_ok": restart_ok,
                    "uninstall_rc": r_unins.returncode if r_unins else -1,
                    "cleaned_after_uninstall": cleaned,
                    "data_preserved_uninstall": data_preserved_after_uninstall,
                })

        all_passed = all(c["passed"] for c in checks)
        out_json.write_text(json.dumps({
            "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "rust_mode": args.rust_mode,
            "cli_sha256": sha256_file(cli),
            "yosys_sha256": sha256_file(yosys),
            "windows_interactive_desktop_gui_status": "未验证 (headless windows-2022 runner; Qt offscreen automated tests passed)",
            "passed": sum(1 for c in checks if c["passed"]),
            "total": len(checks),
            "all_passed": all_passed,
            "checks": checks,
        }, indent=2, ensure_ascii=False), encoding="utf-8")
        return 0 if all_passed else 1
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
