#!/usr/bin/env python3
"""M3-A-R Negative-Control Self-Test Suite for Spy (R04), Matrix Gate (R05), and Full-JSON Diff (R06).

Verifies EVERY required rejection branch using isolated negative controls:
- R04 Spy (5 negative controls + 1 positive):
  1. Missing Spy log file -> MUST NOT pass as 0 spawns (`CAPTURE_UNCONFIRMED_MISSING_LOG`)
  2. Corrupt/truncated JSONL in Spy log -> MUST reject (`CORRUPT_SPY_LOG`)
  3. Non-empty Spy error channel (`CAPTURE_ERROR_CHANNEL_NONEMPTY`) / unconfirmed capture
  4. Positive control failed (`POSITIVE_CONTROL_FAILED`)
  5. Real resynth spawn during hot window (`UNEXPECTED_YOSYS_SPAWN` + `processSpawned=True`)
- R05 Matrix Gate (7 negative controls + 2 valid baselines):
  1. FAIL on a required case
  2. BLOCKED on a required case
  3. SKIP on a required case
  4. Missing required case ID
  5. Duplicate case ID
  6. Unapproved NOT_APPLICABLE on a required case
  7. Non-zero child exit code
- R06 Full-JSON Business Diff (7 negative controls + 1 valid cross-OS path normalization):
  1. Delete a single violation
  2. Flip qualityGate (`grade` / `mandatoryViolations`)
  3. Flip `standard.assessments` completeness / state
  4. Mutate `configuration` (e.g. `verilogKeywordPolicy`)
  5. Mutate synthetic non-empty `cdcCrossings`
  6. Mutate synthetic non-empty `fsmDiagrams`
  7. Mutate `yosysBackend` failure state (`state="failed"`, `analysisStatus="not_run"`)
  Plus exit-code mismatch rejection and sub-directory path preservation (never basename-only!).
"""

from __future__ import annotations

import argparse
import copy
import json
import pathlib
import sys
import tempfile
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_m3a_matrix_gate import ALL_CASE_IDS, evaluate_matrix_gate  # noqa: E402
from compare_full_json_business import compare_reports  # noqa: E402
from run_m3a_platform_verify import evaluate_spy_hot_hit_round, evaluate_spy_log_file  # noqa: E402


def make_synthetic_report(root_prefix: str, sep: str = "/") -> dict[str, Any]:
    def p(rel: str) -> str:
        return root_prefix + sep + rel.replace("/", sep)

    return {
        "schemaVersion": 5,
        "configuration": {
            "powerOnPolicy": {"technology": "unspecified", "acceptInitialBlocks": None},
            "severityOverrides": [],
            "verilogHeaderPolicy": {"origin": "product-template", "requirements": []},
            "verilogKeywordPolicy": {
                "origin": "documented-standard-default",
                "categories": [{"category": "verilog", "enabled": True}],
            },
        },
        "summary": {
            "filesAnalyzed": 2,
            "designUnits": 2,
            "violations": 2,
            "timingsMs": {"total": 42.5 if sep == "/" else 88.9},
        },
        "cacheStats": {"hits": 0 if sep == "/" else 1},
        "yosysCache": {"outcome": "disabled" if sep == "/" else "hit", "lookupMs": 0.1},
        "yosysBackend": {
            "requested": True,
            "executed": True,
            "state": "succeeded",
            "status": "ok",
            "netlistSource": "fresh_synthesis" if sep == "/" else "l2_cache",
            "processSpawned": True if sep == "/" else False,
            "parseStatus": "ok",
            "analysisStatus": "ok",
        },
        "qualityGate": {
            "grade": "B",
            "mandatoryPassRate": 95.0,
            "mandatoryViolations": 1,
            "advisoryViolations": 1,
        },
        "standard": {
            "assessments": [
                {"ruleId": "R-12-5", "state": "auto-passed", "incomplete": False},
                {"ruleId": "R-7-1", "state": "violated", "incomplete": False},
            ]
        },
        "violations": [
            {"ruleId": "R-7-1", "severity": "error", "file": p("src/dir_a/mod.v"), "line": 10, "column": 1, "message": "latch"},
            {"ruleId": "A-1-1", "severity": "suggestion", "file": p("src/dir_b/mod.v"), "line": 1, "column": 1, "message": "header"},
        ],
        "waivedViolations": [],
        "lineStatistics": {
            "total": {"total": 40, "code": 30, "comment": 8, "blank": 2},
            "files": [
                {"file": p("src/dir_a/mod.v"), "language": "Verilog", "lines": {"total": 20, "code": 15, "comment": 4, "blank": 1}},
                {"file": p("src/dir_b/mod.v"), "language": "Verilog", "lines": {"total": 20, "code": 15, "comment": 4, "blank": 1}},
            ],
        },
        "design": {
            "units": [{"name": "top", "kind": "module", "file": p("src/dir_a/mod.v"), "line": 1, "column": 1}]
        },
        "softwareMetrics": {"totalLines": 40, "effectiveLines": 30, "totalModules": 2},
        "moduleMetrics": [{"module": "top", "registers": 4}],
        "cdcCrossings": [],
        "fsmDiagrams": [],
        "errors": [],
    }


def run_spy_negative_controls(tmp: pathlib.Path) -> list[dict[str, Any]]:
    results: list[dict[str, Any]] = []
    good_digest = {
        "yosysExecuted": True,
        "cacheOutcome": "hit",
        "yosysNetlistSource": "l2_cache",
        "yosysProcessSpawned": False,
    }

    # Positive control: existing 0-byte log + 0-byte err + valid hot hit -> PASS
    log_ok = tmp / "ok.jsonl"
    err_ok = tmp / "ok.err"
    log_ok.write_bytes(b"")
    err_ok.write_bytes(b"")
    ev_ok = evaluate_spy_log_file(log_ok, err_ok)
    r_ok = evaluate_spy_hot_hit_round(
        positive_control_ok=True,
        spy_eval=ev_ok,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=good_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-POS-00_valid_zero_spawn_hit", "expected_pass": True, "actual_pass": r_ok["passed"], "classification": r_ok["classification"], "ok": r_ok["passed"] is True})

    # Neg 1: Missing log file -> MUST NOT be treated as 0 spawns!
    ev_missing = evaluate_spy_log_file(tmp / "nonexistent.jsonl", err_ok)
    r1 = evaluate_spy_hot_hit_round(
        positive_control_ok=True,
        spy_eval=ev_missing,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=good_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-NEG-01_missing_log", "expected_pass": False, "actual_pass": r1["passed"], "classification": r1["classification"], "ok": r1["passed"] is False and "MISSING_LOG" in r1["classification"]})

    # Neg 2: Corrupt JSONL line in spy log -> MUST reject!
    log_corrupt = tmp / "corrupt.jsonl"
    log_corrupt.write_text('{"ts_ns":123, BROKEN\n', encoding="utf-8")
    ev_corrupt = evaluate_spy_log_file(log_corrupt, err_ok)
    r2 = evaluate_spy_hot_hit_round(
        positive_control_ok=True,
        spy_eval=ev_corrupt,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=good_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-NEG-02_corrupt_jsonl", "expected_pass": False, "actual_pass": r2["passed"], "classification": r2["classification"], "ok": r2["passed"] is False and r2["classification"] == "CORRUPT_SPY_LOG"})

    # Neg 3: Unconfirmed capture / non-empty spy error channel -> MUST reject!
    err_nonempty = tmp / "nonempty.err"
    err_nonempty.write_text("LOG_WRITE_FAILED: permission denied\n", encoding="utf-8")
    ev_err = evaluate_spy_log_file(log_ok, err_nonempty)
    r3 = evaluate_spy_hot_hit_round(
        positive_control_ok=True,
        spy_eval=ev_err,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=good_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-NEG-03_error_channel_unconfirmed", "expected_pass": False, "actual_pass": r3["passed"], "classification": r3["classification"], "ok": r3["passed"] is False and "ERROR_CHANNEL" in r3["classification"]})

    # Neg 4: Positive control failed -> MUST reject even if hot log has 0 lines!
    r4 = evaluate_spy_hot_hit_round(
        positive_control_ok=False,
        spy_eval=ev_ok,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=good_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-NEG-04_positive_control_failed", "expected_pass": False, "actual_pass": r4["passed"], "classification": r4["classification"], "ok": r4["passed"] is False and r4["classification"] == "POSITIVE_CONTROL_FAILED"})

    # Neg 5: Actual resynth occurred during hot window (1 elaborate spawn recorded!) -> MUST reject!
    log_spawn = tmp / "resynth.jsonl"
    log_spawn.write_text(
        json.dumps({"ts_ns": 1, "pid": 99, "category": "elaborate", "target": "yosys", "rc": 0, "argv": ["-s", "x.ys"]}) + "\n",
        encoding="utf-8",
    )
    ev_spawn = evaluate_spy_log_file(log_spawn, err_ok)
    resynth_digest = {
        "yosysExecuted": True,
        "cacheOutcome": "miss_committed",
        "yosysNetlistSource": "fresh_synthesis",
        "yosysProcessSpawned": True,
    }
    r5 = evaluate_spy_hot_hit_round(
        positive_control_ok=True,
        spy_eval=ev_spawn,
        cli_exit_code=0,
        expected_exit_code=0,
        cli_digest=resynth_digest,
        business_equivalent=True,
    )
    results.append({"case": "SPY-NEG-05_hot_window_resynth", "expected_pass": False, "actual_pass": r5["passed"], "classification": r5["classification"], "ok": r5["passed"] is False and "UNEXPECTED_YOSYS_SPAWN" in r5["classification"]})

    return results


def run_matrix_gate_negative_controls() -> list[dict[str, Any]]:
    def valid_win_on() -> dict[str, Any]:
        return {
            "platform": "windows",
            "rust_mode": "ON",
            "exit_code": 0,
            "failures": 0,
            "total_cases": len(ALL_CASE_IDS),
            "cases": [{"id": cid, "status": "PASS", "detail": "ok"} for cid in ALL_CASE_IDS],
        }

    results: list[dict[str, Any]] = []

    # Valid baseline (Windows Rust ON: all 45 PASS)
    ok_res = evaluate_matrix_gate(valid_win_on(), expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-POS-00_valid_win_on", "expected_pass": True, "actual_pass": ok_res["passed"], "errors": ok_res["errors"], "ok": ok_res["passed"] is True})

    # Valid baseline (Windows Rust OFF: WFS/WLK approved NOT_APPLICABLE)
    win_off = valid_win_on()
    win_off["rust_mode"] = "OFF"
    for c in win_off["cases"]:
        if c["id"].startswith(("WFS-", "WLK-")):
            c["status"] = "NOT_APPLICABLE"
    ok_off = evaluate_matrix_gate(win_off, expected_platform="windows", expected_rust_mode="OFF", child_exit_code=0)
    results.append({"case": "GATE-POS-01_valid_win_off", "expected_pass": True, "actual_pass": ok_off["passed"], "errors": ok_off["errors"], "ok": ok_off["passed"] is True})

    # Neg 1: FAIL
    p1 = valid_win_on()
    p1["cases"][0]["status"] = "FAIL"
    r1 = evaluate_matrix_gate(p1, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-01_fail_status", "expected_pass": False, "actual_pass": r1["passed"], "errors": r1["errors"], "ok": r1["passed"] is False and any("disallowed_status_fail" in e for e in r1["errors"])})

    # Neg 2: BLOCKED
    p2 = valid_win_on()
    p2["cases"][14]["status"] = "BLOCKED"
    r2 = evaluate_matrix_gate(p2, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-02_blocked_status", "expected_pass": False, "actual_pass": r2["passed"], "errors": r2["errors"], "ok": r2["passed"] is False and any("disallowed_status_blocked" in e for e in r2["errors"])})

    # Neg 3: SKIP
    p3 = valid_win_on()
    p3["cases"][20]["status"] = "SKIP"
    r3 = evaluate_matrix_gate(p3, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-03_skip_status", "expected_pass": False, "actual_pass": r3["passed"], "errors": r3["errors"], "ok": r3["passed"] is False and any("disallowed_status_skip" in e for e in r3["errors"])})

    # Neg 4: Missing ID
    p4 = valid_win_on()
    p4["cases"].pop()
    r4 = evaluate_matrix_gate(p4, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-04_missing_id", "expected_pass": False, "actual_pass": r4["passed"], "errors": r4["errors"], "ok": r4["passed"] is False and any("missing_required_case" in e for e in r4["errors"])})

    # Neg 5: Duplicate ID
    p5 = valid_win_on()
    p5["cases"].append({"id": "WLK-04", "status": "PASS", "detail": "dup"})
    r5 = evaluate_matrix_gate(p5, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-05_duplicate_id", "expected_pass": False, "actual_pass": r5["passed"], "errors": r5["errors"], "ok": r5["passed"] is False and any("duplicate_case_id" in e for e in r5["errors"])})

    # Neg 6: Unapproved NOT_APPLICABLE on Windows Rust ON (e.g., WID-12)
    p6 = valid_win_on()
    for c in p6["cases"]:
        if c["id"] == "WID-12":
            c["status"] = "NOT_APPLICABLE"
    r6 = evaluate_matrix_gate(p6, expected_platform="windows", expected_rust_mode="ON", child_exit_code=0)
    results.append({"case": "GATE-NEG-06_unapproved_na", "expected_pass": False, "actual_pass": r6["passed"], "errors": r6["errors"], "ok": r6["passed"] is False and any("unapproved_not_applicable" in e for e in r6["errors"])})

    # Neg 7: Non-zero child exit code even when JSON looks clean
    p7 = valid_win_on()
    r7 = evaluate_matrix_gate(p7, expected_platform="windows", expected_rust_mode="ON", child_exit_code=1)
    results.append({"case": "GATE-NEG-07_nonzero_exit", "expected_pass": False, "actual_pass": r7["passed"], "errors": r7["errors"], "ok": r7["passed"] is False and any("child_exit_code_nonzero" in e for e in r7["errors"])})

    return results


def run_diff_negative_controls() -> list[dict[str, Any]]:
    results: list[dict[str, Any]] = []
    mac_doc = make_synthetic_report("/private/tmp/work/dataset_small", "/")
    win_doc = make_synthetic_report(r"D:\a\_temp\work\dataset_small", "\\")

    # Positive control: macOS vs Windows identical business with different host roots, slashes, and telemetry
    r_pos = compare_reports(mac_doc, win_doc, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-POS-00_cross_os_equivalent", "expected_eq": True, "actual_eq": r_pos["equivalent"], "diff_count": r_pos["diff_count"], "ok": r_pos["equivalent"] is True})

    # Neg 1: Delete one violation
    d1 = copy.deepcopy(win_doc)
    d1["violations"].pop()
    r1 = compare_reports(mac_doc, d1, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-01_delete_violation", "expected_eq": False, "actual_eq": r1["equivalent"], "diff_count": r1["diff_count"], "ok": r1["equivalent"] is False})

    # Neg 2: Flip qualityGate
    d2 = copy.deepcopy(win_doc)
    d2["qualityGate"]["grade"] = "A"
    r2 = compare_reports(mac_doc, d2, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-02_flip_quality_gate", "expected_eq": False, "actual_eq": r2["equivalent"], "diff_count": r2["diff_count"], "ok": r2["equivalent"] is False})

    # Neg 3: Flip standard.assessments rule completeness
    d3 = copy.deepcopy(win_doc)
    d3["standard"]["assessments"][0]["incomplete"] = True
    d3["standard"]["assessments"][0]["state"] = "manual-review-required"
    r3 = compare_reports(mac_doc, d3, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-03_flip_assessment", "expected_eq": False, "actual_eq": r3["equivalent"], "diff_count": r3["diff_count"], "ok": r3["equivalent"] is False})

    # Neg 4: Mutate configuration
    d4 = copy.deepcopy(win_doc)
    d4["configuration"]["verilogKeywordPolicy"]["categories"][0]["enabled"] = False
    r4 = compare_reports(mac_doc, d4, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-04_mutate_configuration", "expected_eq": False, "actual_eq": r4["equivalent"], "diff_count": r4["diff_count"], "ok": r4["equivalent"] is False})

    # Neg 5: Synthetic non-empty cdcCrossings difference
    d5_a = copy.deepcopy(mac_doc)
    d5_b = copy.deepcopy(win_doc)
    d5_a["cdcCrossings"] = [{"srcClk": "clk_a", "dstClk": "clk_b", "signal": "sig_x", "synced": False}]
    d5_b["cdcCrossings"] = [{"srcClk": "clk_a", "dstClk": "clk_b", "signal": "sig_x", "synced": True}]
    r5 = compare_reports(d5_a, d5_b, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-05_mutate_cdc_crossings", "expected_eq": False, "actual_eq": r5["equivalent"], "diff_count": r5["diff_count"], "ok": r5["equivalent"] is False})

    # Neg 6: Synthetic non-empty fsmDiagrams difference
    d6_a = copy.deepcopy(mac_doc)
    d6_b = copy.deepcopy(win_doc)
    d6_a["fsmDiagrams"] = [{"module": "top", "states": ["IDLE", "RUN"]}]
    d6_b["fsmDiagrams"] = [{"module": "top", "states": ["IDLE", "RUN", "ERR"]}]
    r6 = compare_reports(d6_a, d6_b, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-06_mutate_fsm_diagrams", "expected_eq": False, "actual_eq": r6["equivalent"], "diff_count": r6["diff_count"], "ok": r6["equivalent"] is False})

    # Neg 7: Mutate yosysBackend failure state
    d7 = copy.deepcopy(win_doc)
    d7["yosysBackend"]["state"] = "failed"
    d7["yosysBackend"]["analysisStatus"] = "not_run"
    r7 = compare_reports(mac_doc, d7, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-07_mutate_yosys_backend_failed", "expected_eq": False, "actual_eq": r7["equivalent"], "diff_count": r7["diff_count"], "ok": r7["equivalent"] is False})

    # Neg 8: Exit code mismatch (even when JSON bodies are identical)
    r8 = compare_reports(mac_doc, win_doc, exit_code_a=0, exit_code_b=1, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-08_exit_code_mismatch", "expected_eq": False, "actual_eq": r8["equivalent"], "diff_count": r8["diff_count"], "ok": r8["equivalent"] is False})

    # Neg 9: Sub-directory path difference with same basename MUST be caught (never basename-only!)
    d9 = copy.deepcopy(win_doc)
    d9["violations"][0]["file"] = r"D:\a\_temp\work\dataset_small\src\dir_b\mod.v"
    r9 = compare_reports(mac_doc, d9, exit_code_a=0, exit_code_b=0, require_exit_codes=True)
    results.append({"case": "DIFF-NEG-09_subdir_same_basename_diff", "expected_eq": False, "actual_eq": r9["equivalent"], "diff_count": r9["diff_count"], "ok": r9["equivalent"] is False})

    return results


def main() -> int:
    ap = argparse.ArgumentParser(description="M3-A-R Negative-Control Self-Test Suite")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="fpga_m3ar_negctrl_") as td:
        tmp = pathlib.Path(td)
        spy_res = run_spy_negative_controls(tmp)
        gate_res = run_matrix_gate_negative_controls()
        diff_res = run_diff_negative_controls()

    all_cases = spy_res + gate_res + diff_res
    failed = [c["case"] for c in all_cases if not c["ok"]]
    summary = {
        "total_cases": len(all_cases),
        "passed_cases": len(all_cases) - len(failed),
        "failed_cases": failed,
        "all_passed": len(failed) == 0,
        "spy_controls": spy_res,
        "matrix_gate_controls": gate_res,
        "business_diff_controls": diff_res,
    }
    txt = json.dumps(summary, indent=2, ensure_ascii=False)
    if args.out:
        out_p = pathlib.Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(txt, encoding="utf-8")
    print(txt)
    return 0 if summary["all_passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
