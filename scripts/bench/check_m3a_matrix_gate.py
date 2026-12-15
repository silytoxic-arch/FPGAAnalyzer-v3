#!/usr/bin/env python3
"""M3-A-R05: Strict Cross-Platform Required-Matrix CI Gate.

Validates the machine-readable JSON output of `fpga_m3_a_cross_platform_tests --json-out <file>`
against predefined per-(platform, rust_mode) required case IDs and approved NOT_APPLICABLE whitelists.

Rejects (returns non-zero) on ANY of:
- Non-zero child test executable exit code
- Any FAIL, BLOCKED, SKIP, or unknown status on a required case
- Missing required case ID
- Duplicate case ID
- Unapproved NOT_APPLICABLE on a required case
- Platform / rust_mode mismatch between expected and recorded JSON
- Malformed or missing JSON file
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys
from typing import Any

JSON_IDS = [f"JSON-{i:02d}" for i in range(1, 11)]
WID_IDS = [f"WID-{i:02d}" for i in range(1, 13)]
WFS_IDS = [f"WFS-{i:02d}" for i in range(1, 14)]
WLK_IDS = [f"WLK-{i:02d}" for i in range(1, 11)]
ALL_CASE_IDS = JSON_IDS + WID_IDS + WFS_IDS + WLK_IDS

# Approved platform/mode-specific NOT_APPLICABLE whitelists.
# Every ID NOT in this whitelist MUST execute and return status == "PASS".
APPROVED_NOT_APPLICABLE: dict[tuple[str, str], set[str]] = {
    # Windows Rust ON: ALL 45 cases MUST PASS! (Zero NOT_APPLICABLE allowed on Windows Rust ON!)
    ("windows", "ON"): set(),
    # Windows Rust OFF: JSON-01..10 & WID-01..12 MUST PASS; WFS-01..13 & WLK-01..10 are Rust L2 cache cases.
    ("windows", "OFF"): set(WFS_IDS) | set(WLK_IDS),
    # macOS Rust ON: Windows-only NTFS Junction (WID-07, WID-08), 8.3 short path (WID-12),
    # UNC path (WFS-12), Windows NTFS DACL check (WFS-13) are approved NOT_APPLICABLE.
    # (WID-01 passes on case-insensitive APFS; if run on case-sensitive APFS it is documented.)
    ("macos", "ON"): {"WID-07", "WID-08", "WID-12", "WFS-12", "WFS-13"},
    # macOS Rust OFF: Windows-only WID + Rust L2 cache WFS/WLK.
    ("macos", "OFF"): {"WID-07", "WID-08", "WID-12"} | set(WFS_IDS) | set(WLK_IDS),
}


def evaluate_matrix_gate(
    payload: dict[str, Any],
    *,
    expected_platform: str,
    expected_rust_mode: str,
    child_exit_code: int,
) -> dict[str, Any]:
    errors: list[str] = []

    if child_exit_code != 0:
        errors.append(f"child_exit_code_nonzero: {child_exit_code}")

    key = (expected_platform, expected_rust_mode)
    if key not in APPROVED_NOT_APPLICABLE:
        errors.append(f"unsupported_gate_profile: {key}")
        return {"passed": False, "errors": errors}

    approved_na = APPROVED_NOT_APPLICABLE[key]
    required_pass = set(ALL_CASE_IDS) - approved_na

    if payload.get("platform") != expected_platform:
        errors.append(
            f"platform_mismatch: expected={expected_platform} actual={payload.get('platform')}"
        )
    if payload.get("rust_mode") != expected_rust_mode:
        errors.append(
            f"rust_mode_mismatch: expected={expected_rust_mode} actual={payload.get('rust_mode')}"
        )
    if payload.get("exit_code") != 0:
        errors.append(f"json_exit_code_nonzero: {payload.get('exit_code')}")

    cases = payload.get("cases")
    if not isinstance(cases, list):
        errors.append("missing_or_invalid_cases_list")
        return {"passed": False, "errors": errors}

    seen: dict[str, str] = {}
    duplicates: list[str] = []
    status_counts: dict[str, int] = {}

    for item in cases:
        if not isinstance(item, dict):
            errors.append("malformed_case_entry")
            continue
        cid = str(item.get("id", ""))
        st = str(item.get("status", ""))
        if not cid:
            errors.append("empty_case_id")
            continue
        if cid in seen:
            duplicates.append(cid)
            errors.append(f"duplicate_case_id: {cid}")
            continue
        seen[cid] = st
        status_counts[st] = status_counts.get(st, 0) + 1

    # Check every expected ID
    missing: list[str] = []
    for cid in ALL_CASE_IDS:
        if cid not in seen:
            missing.append(cid)
            errors.append(f"missing_required_case: {cid}")
            continue
        st = seen[cid]
        if st == "PASS":
            continue
        if st == "NOT_APPLICABLE":
            if cid not in approved_na:
                errors.append(f"unapproved_not_applicable: {cid}")
            continue
        if st in ("FAIL", "BLOCKED", "SKIP"):
            errors.append(f"disallowed_status_{st.lower()}: {cid}")
        else:
            errors.append(f"unknown_status_{st}: {cid}")

    # Check unexpected extra IDs
    extras = sorted(set(seen.keys()) - set(ALL_CASE_IDS))
    for ex in extras:
        errors.append(f"unexpected_unknown_case_id: {ex}")

    passed_ids = sorted(cid for cid, st in seen.items() if st == "PASS")
    na_ids = sorted(cid for cid, st in seen.items() if st == "NOT_APPLICABLE")

    return {
        "passed": len(errors) == 0,
        "expected_platform": expected_platform,
        "expected_rust_mode": expected_rust_mode,
        "child_exit_code": child_exit_code,
        "total_expected": len(ALL_CASE_IDS),
        "required_pass_count": len(required_pass),
        "actual_pass_count": len(passed_ids),
        "actual_not_applicable_count": len(na_ids),
        "approved_not_applicable": sorted(approved_na),
        "actual_not_applicable": na_ids,
        "status_counts": status_counts,
        "missing_ids": missing,
        "duplicate_ids": duplicates,
        "errors": errors,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="M3-A-R05 Required Matrix Gate")
    ap.add_argument("--json-in", required=True)
    ap.add_argument("--platform", choices=["windows", "macos"], required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--child-exit-code", type=int, required=True)
    ap.add_argument("--report-out", default=None)
    args = ap.parse_args()

    in_path = pathlib.Path(args.json_in)
    if not in_path.is_file():
        res = {
            "passed": False,
            "errors": [f"json_output_missing: {in_path}"],
            "child_exit_code": args.child_exit_code,
        }
    else:
        try:
            payload = json.loads(in_path.read_text(encoding="utf-8"))
            res = evaluate_matrix_gate(
                payload,
                expected_platform=args.platform,
                expected_rust_mode=args.rust_mode,
                child_exit_code=args.child_exit_code,
            )
        except Exception as exc:
            res = {
                "passed": False,
                "errors": [f"json_parse_error: {exc}"],
                "child_exit_code": args.child_exit_code,
            }

    out_txt = json.dumps(res, indent=2, ensure_ascii=False)
    if args.report_out:
        rp = pathlib.Path(args.report_out)
        rp.parent.mkdir(parents=True, exist_ok=True)
        rp.write_text(out_txt, encoding="utf-8")
    print(out_txt)
    return 0 if res.get("passed") else 1


if __name__ == "__main__":
    sys.exit(main())
