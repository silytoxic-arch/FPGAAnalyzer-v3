#!/usr/bin/env python3
"""M3-A-R06: Full-JSON Exclude-Only Business Equivalence Comparator.

Design principles:
1. Exclude-ONLY: retains the ENTIRE parsed CLI JSON document (including `configuration`,
   `cdcCrossings`, `fsmDiagrams`, `yosysBackend` business fields, `standard.assessments`,
   `qualityGate`, `violations` order + multiset + exact attributes, `waivedViolations`,
   `softwareMetrics`, `moduleMetrics`, `lineStatistics`, `design`, `errors`, `summary`
   business counters, `schemaVersion`), stripping ONLY the explicitly listed non-business
   telemetry/environment paths below.
2. Verified-root-only path normalization: replaces ONLY the confirmed host dataset root
   prefix (normalized to `/` separators) with `<DATASET_ROOT>`. Never strips directory
   hierarchy to basenames and never ignores path differences outside the verified root.
3. Exit code linking: compares real CLI exit codes when provided (never inferred).
"""

from __future__ import annotations

import argparse
from collections import Counter
import copy
import gzip
import hashlib
import json
import pathlib
import sys
from typing import Any

# Explicit, auditable exclude-only whitelist of non-business telemetry / cache-source fields.
# Every excluded path is separately verified by scenario state assertions, Spy, or tool fingerprints.
EXCLUDED_NON_BUSINESS_PATHS: list[dict[str, str]] = [
    {
        "path": "summary.timingsMs",
        "reason": "Wall-clock and per-phase execution timing telemetry",
    },
    {
        "path": "cacheStats",
        "reason": "Report-cache hit/miss operational telemetry",
    },
    {
        "path": "yosysCache",
        "reason": "L2 persistent cache hit/miss/timing/key telemetry (verified separately per scenario)",
    },
    {
        "path": "yosysBackend.netlistSource",
        "reason": "Intentional scenario source marker (fresh_synthesis vs l2_cache; verified separately)",
    },
    {
        "path": "yosysBackend.processSpawned",
        "reason": "Intentional scenario process-spawn telemetry (verified separately by Spy and state checks)",
    },
    {
        "path": "analysisCompleteness.stages[*].(reused_verified->succeeded, l2_netlist_cache->live_execution)",
        "reason": "Intentional cache-source marker for verified L2 hit vs live execution only (failed/partial/cancelled/unavailable states are NEVER normalized)",
    },
]


def load_json_maybe_gz(path: pathlib.Path) -> dict[str, Any]:
    raw = path.read_bytes()
    if path.suffix == ".gz":
        raw = gzip.decompress(raw)
    obj = json.loads(raw.decode("utf-8"))
    if not isinstance(obj, dict):
        raise ValueError(f"Expected JSON object in {path}, got {type(obj).__name__}")
    return obj


def _delete_dotted_path(doc: dict[str, Any], dotted: str) -> None:
    parts = dotted.split(".")
    cur: Any = doc
    for part in parts[:-1]:
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        else:
            return
    if isinstance(cur, dict):
        cur.pop(parts[-1], None)


def infer_verified_dataset_root(doc: dict[str, Any]) -> str | None:
    """Infer the exact host dataset root directory from `lineStatistics.files` or `design.units`.

    Returns the verified directory prefix ending just before `/src/...` or `/include/...`
    (with `/` separators), e.g., `/private/tmp/work/dataset_small` or `D:/a/_temp/work/dataset_small`.
    """
    candidates: list[str] = []
    ls = doc.get("lineStatistics")
    if isinstance(ls, dict) and isinstance(ls.get("files"), list):
        for ent in ls["files"]:
            if isinstance(ent, dict) and isinstance(ent.get("file"), str) and ent["file"]:
                candidates.append(ent["file"])
    if not candidates:
        des = doc.get("design")
        if isinstance(des, dict) and isinstance(des.get("units"), list):
            for u in des["units"]:
                if isinstance(u, dict) and isinstance(u.get("file"), str) and u["file"]:
                    candidates.append(u["file"])
    if not candidates:
        viols = doc.get("violations")
        if isinstance(viols, list):
            for v in viols:
                if isinstance(v, dict) and isinstance(v.get("file"), str) and v["file"]:
                    candidates.append(v["file"])
    if not candidates:
        return None

    # Normalize separators to '/' and look for a consistent `.../src/` or `.../include/` parent root
    roots: set[str] = set()
    for raw in candidates:
        norm = raw.replace("\\", "/")
        for marker in ("/src/", "/include/"):
            idx = norm.rfind(marker)
            if idx > 0:
                roots.add(norm[:idx])
                break
    if len(roots) == 1:
        return next(iter(roots))
    # Fallback: longest common directory prefix among all normalized file paths
    normed = [c.replace("\\", "/") for c in candidates]
    split_paths = [p.split("/")[:-1] for p in normed]
    if not split_paths:
        return None
    common: list[str] = []
    for parts in zip(*split_paths):
        if len(set(parts)) == 1:
            common.append(parts[0])
        else:
            break
    if len(common) >= 2:
        return "/".join(common)
    return None


def _normalize_string_paths(s: str, dataset_root: str | None) -> str:
    if not dataset_root or not s:
        return s
    root_fwd = dataset_root.replace("\\", "/").rstrip("/")
    root_back = root_fwd.replace("/", "\\")
    out = s
    # Replace exact verified root prefixes (both slash styles) and normalize separators ONLY
    # inside paths that begin with the verified root.
    if out.startswith(root_fwd + "/") or out == root_fwd:
        return "<DATASET_ROOT>" + out[len(root_fwd):].replace("\\", "/")
    if out.startswith(root_back + "\\") or out == root_back:
        return "<DATASET_ROOT>" + out[len(root_back):].replace("\\", "/")
    # Also handle embedded occurrences of the exact verified host root inside diagnostic messages
    if root_fwd in out:
        out = out.replace(root_fwd + "/", "<DATASET_ROOT>/").replace(root_fwd, "<DATASET_ROOT>")
    if root_back in out:
        out = out.replace(root_back + "\\", "<DATASET_ROOT>/").replace(root_back, "<DATASET_ROOT>")
    return out


def _normalize_value(val: Any, dataset_root: str | None) -> Any:
    if isinstance(val, str):
        return _normalize_string_paths(val, dataset_root)
    if isinstance(val, list):
        return [_normalize_value(x, dataset_root) for x in val]
    if isinstance(val, dict):
        return {k: _normalize_value(v, dataset_root) for k, v in val.items()}
    return val


def canonicalize_business_document(
    raw_doc: dict[str, Any],
    dataset_root: str | None = None,
) -> dict[str, Any]:
    """Return a deep copy of the FULL CLI JSON business document with ONLY
    `EXCLUDED_NON_BUSINESS_PATHS` removed and verified dataset-root paths normalized.
    """
    doc = copy.deepcopy(raw_doc)
    for item in EXCLUDED_NON_BUSINESS_PATHS:
        if "(*)" not in item["path"] and "[*]" not in item["path"]:
            _delete_dotted_path(doc, item["path"])
    # Normalize ONLY verified L2 cache reuse markers inside analysisCompleteness.stages[*];
    # NEVER normalize failed, partial, unavailable, timed_out, cancelled, or skipped states!
    ac = doc.get("analysisCompleteness")
    if isinstance(ac, dict) and isinstance(ac.get("stages"), list):
        for st in ac["stages"]:
            if isinstance(st, dict):
                if st.get("state") == "reused_verified":
                    st["state"] = "succeeded"
                if st.get("evidenceSource") == "l2_netlist_cache":
                    st["evidenceSource"] = "live_execution"
    root = dataset_root if dataset_root is not None else infer_verified_dataset_root(doc)
    return _normalize_value(doc, root)


def diff_json_values(a: Any, b: Any, path: str = "$", max_diffs: int = 50) -> list[dict[str, Any]]:
    diffs: list[dict[str, Any]] = []

    def _walk(x: Any, y: Any, p: str) -> None:
        if len(diffs) >= max_diffs:
            return
        if type(x) is not type(y):
            diffs.append({"path": p, "kind": "type_mismatch", "a_type": type(x).__name__, "b_type": type(y).__name__, "a": x, "b": y})
            return
        if isinstance(x, dict):
            keys_a = set(x.keys())
            keys_b = set(y.keys())
            for k in sorted(keys_a - keys_b):
                if len(diffs) < max_diffs:
                    diffs.append({"path": f"{p}.{k}", "kind": "missing_in_b", "a": x[k]})
            for k in sorted(keys_b - keys_a):
                if len(diffs) < max_diffs:
                    diffs.append({"path": f"{p}.{k}", "kind": "missing_in_a", "b": y[k]})
            for k in sorted(keys_a & keys_b):
                _walk(x[k], y[k], f"{p}.{k}")
            return
        if isinstance(x, list):
            if len(x) != len(y):
                diffs.append({"path": p, "kind": "list_length_mismatch", "len_a": len(x), "len_b": len(y)})
            for idx in range(min(len(x), len(y))):
                if len(diffs) >= max_diffs:
                    break
                _walk(x[idx], y[idx], f"{p}[{idx}]")
            return
        if x != y:
            diffs.append({"path": p, "kind": "value_mismatch", "a": x, "b": y})

    _walk(a, b, path)
    return diffs


def compare_reports(
    doc_a: dict[str, Any],
    doc_b: dict[str, Any],
    *,
    exit_code_a: int | None = None,
    exit_code_b: int | None = None,
    dataset_root_a: str | None = None,
    dataset_root_b: str | None = None,
    require_exit_codes: bool = False,
) -> dict[str, Any]:
    """Compare two full CLI JSON reports using exclude-only normalization + real exit codes."""
    root_a = dataset_root_a if dataset_root_a is not None else infer_verified_dataset_root(doc_a)
    root_b = dataset_root_b if dataset_root_b is not None else infer_verified_dataset_root(doc_b)
    norm_a = canonicalize_business_document(doc_a, root_a)
    norm_b = canonicalize_business_document(doc_b, root_b)

    diffs = diff_json_values(norm_a, norm_b)
    exit_code_status = "not_checked"
    if require_exit_codes and (exit_code_a is None or exit_code_b is None):
        exit_code_status = "missing_exit_code"
        diffs.append({
            "path": "$.exit_code",
            "kind": "missing_exit_code",
            "a": exit_code_a,
            "b": exit_code_b,
        })
    elif exit_code_a is not None or exit_code_b is not None:
        if exit_code_a != exit_code_b:
            exit_code_status = "mismatch"
            diffs.append({
                "path": "$.exit_code",
                "kind": "exit_code_mismatch",
                "a": exit_code_a,
                "b": exit_code_b,
            })
        else:
            exit_code_status = "matched"

    sha_a = hashlib.sha256(json.dumps(norm_a, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()
    sha_b = hashlib.sha256(json.dumps(norm_b, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()

    # Diagnostic breakdown (does NOT relax strict `equivalent`, which requires diff_count == 0!)
    non_v_a = {k: v for k, v in norm_a.items() if k != "violations"}
    non_v_b = {k: v for k, v in norm_b.items() if k != "violations"}
    non_v_diffs = diff_json_values(non_v_a, non_v_b, max_diffs=20)
    va_list = norm_a.get("violations") if isinstance(norm_a.get("violations"), list) else []
    vb_list = norm_b.get("violations") if isinstance(norm_b.get("violations"), list) else []
    va_bag = Counter(json.dumps(v, sort_keys=True, ensure_ascii=False) for v in va_list)
    vb_bag = Counter(json.dumps(v, sort_keys=True, ensure_ascii=False) for v in vb_list)
    violations_multiset_eq = (va_bag == vb_bag) and (len(va_list) == len(vb_list))

    return {
        "equivalent": len(diffs) == 0,
        "non_violation_equivalent": len(non_v_diffs) == 0,
        "violations_multiset_equivalent": violations_multiset_eq,
        "violations_order_only_diff": (len(diffs) > 0 and len(non_v_diffs) == 0 and violations_multiset_eq and exit_code_status in ("matched", "not_checked")),
        "diff_count": len(diffs),
        "diffs": diffs,
        "exit_code_a": exit_code_a,
        "exit_code_b": exit_code_b,
        "exit_code_status": exit_code_status,
        "verified_root_a": root_a,
        "verified_root_b": root_b,
        "canonical_business_sha256_a": sha_a,
        "canonical_business_sha256_b": sha_b,
        "retained_top_level_keys": sorted(set(norm_a.keys()) | set(norm_b.keys())),
        "excluded_paths": [e["path"] for e in EXCLUDED_NON_BUSINESS_PATHS],
    }


def compute_dataset_lf_and_raw_hashes(dataset_dir: pathlib.Path) -> dict[str, Any]:
    """Compute both raw bytes SHA-256 and LF-normalized SHA-256 across all files in a dataset."""
    h_raw = hashlib.sha256()
    h_lf = hashlib.sha256()
    crlf_files = 0
    lf_only_files = 0
    total_files = 0
    for p in sorted(dataset_dir.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(dataset_dir).as_posix()
        data = p.read_bytes()
        total_files += 1
        if b"\r\n" in data:
            crlf_files += 1
        else:
            lf_only_files += 1
        h_raw.update(rel.encode("utf-8") + b"\0" + data + b"\0")
        h_lf.update(rel.encode("utf-8") + b"\0" + data.replace(b"\r\n", b"\n") + b"\0")
    return {
        "total_files": total_files,
        "crlf_files": crlf_files,
        "lf_only_files": lf_only_files,
        "raw_sha256": h_raw.hexdigest(),
        "lf_normalized_sha256": h_lf.hexdigest(),
    }


def load_exit_codes_from_jsonl(jsonl_path: pathlib.Path) -> dict[tuple[str, str], int]:
    """Map `(workload, scenario)` -> real CLI exit_code of the saved representative report."""
    mapping: dict[tuple[str, str], int] = {}
    if not jsonl_path.is_file():
        return mapping
    for line in jsonl_path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line:
            continue
        rec = json.loads(line)
        key = (str(rec.get("workload", "")), str(rec.get("scenario", "")))
        if rec.get("saved_report") and "exit_code" in rec:
            mapping[key] = int(rec["exit_code"])
        elif key not in mapping and "exit_code" in rec:
            mapping[key] = int(rec["exit_code"])
    return mapping


def compare_four_way_batch(
    mac_on_dir: pathlib.Path,
    mac_off_dir: pathlib.Path,
    win_on_dir: pathlib.Path,
    win_off_dir: pathlib.Path,
) -> dict[str, Any]:
    """Recompute all 26 cross-platform, Rust-ON/OFF, and cache-scenario pairs with real exit codes."""
    dirs = {
        "mac_on": mac_on_dir,
        "mac_off": mac_off_dir,
        "win_on": win_on_dir,
        "win_off": win_off_dir,
    }
    exit_maps = {
        k: load_exit_codes_from_jsonl(d / "platform_verify_runs.jsonl")
        for k, d in dirs.items()
    }

    def _load(env_key: str, workload: str, scen: str) -> tuple[dict[str, Any], int | None, str]:
        p = dirs[env_key] / "reports" / f"{workload}_{scen}.json.gz"
        doc = load_json_maybe_gz(p)
        rc = exit_maps[env_key].get((workload, scen))
        return doc, rc, str(p)

    # Exact 26-pair matrix matching M3-A (plus full-JSON exclude-only + real exit code verification):
    # 1. Cross-platform Rust ON (11 pairs): small B/C/D, 10k_sep A/B/C/D, 10k_same A/B/C/D
    # 2. Cross-platform Rust OFF (5 pairs): small B, 10k_sep A/B, 10k_same A/B
    # 3. Within-platform Rust ON vs OFF (macOS 5 + Windows 5 = 10 pairs -> wait, plus B vs C/D = 12!)
    # Let's include ALL 38 pairs (all 26 cross-platform/Rust-ON-OFF + all 12 B-vs-C & B-vs-D cache pairs)!
    pair_specs: list[tuple[str, str, str, str, str, str, str]] = []
    # Group 1: macOS Rust ON vs Windows Rust ON (11 pairs)
    for w, scens in [("small", ["B", "C", "D"]), ("10k_sep", ["A", "B", "C", "D"]), ("10k_same", ["A", "B", "C", "D"])]:
        for s in scens:
            pair_specs.append((f"cross_os_rust_on/{w}/{s}", "mac_on", w, s, "win_on", w, s))
    # Group 2: macOS Rust OFF vs Windows Rust OFF (5 pairs)
    for w, scens in [("small", ["B"]), ("10k_sep", ["A", "B"]), ("10k_same", ["A", "B"])]:
        for s in scens:
            pair_specs.append((f"cross_os_rust_off/{w}/{s}", "mac_off", w, s, "win_off", w, s))
    # Group 3: macOS Rust ON vs macOS Rust OFF (5 pairs)
    for w, scens in [("small", ["B"]), ("10k_sep", ["A", "B"]), ("10k_same", ["A", "B"])]:
        for s in scens:
            pair_specs.append((f"macos_on_vs_off/{w}/{s}", "mac_on", w, s, "mac_off", w, s))
    # Group 4: Windows Rust ON vs Windows Rust OFF (5 pairs)
    for w, scens in [("small", ["B"]), ("10k_sep", ["A", "B"]), ("10k_same", ["A", "B"])]:
        for s in scens:
            pair_specs.append((f"windows_on_vs_off/{w}/{s}", "win_on", w, s, "win_off", w, s))
    # Group 5: Cache equivalence within each OS (B vs C and B vs D for small/10k_sep/10k_same = 12 pairs)
    for env_key, label in [("mac_on", "macos_cache"), ("win_on", "windows_cache")]:
        for w in ["small", "10k_sep", "10k_same"]:
            pair_specs.append((f"{label}/{w}/B_vs_C", env_key, w, "B", env_key, w, "C"))
            pair_specs.append((f"{label}/{w}/B_vs_D", env_key, w, "B", env_key, w, "D"))

    results: list[dict[str, Any]] = []
    failed_pairs: list[str] = []
    for name, ea, wa, sa, eb, wb, sb in pair_specs:
        doc_a, rc_a, path_a = _load(ea, wa, sa)
        doc_b, rc_b, path_b = _load(eb, wb, sb)
        cmp_res = compare_reports(
            doc_a,
            doc_b,
            exit_code_a=rc_a,
            exit_code_b=rc_b,
            require_exit_codes=True,
        )
        entry = {
            "pair": name,
            "a": f"{ea}:{wa}_{sa}",
            "b": f"{eb}:{wb}_{sb}",
            "equivalent": cmp_res["equivalent"],
            "non_violation_equivalent": cmp_res["non_violation_equivalent"],
            "violations_multiset_equivalent": cmp_res["violations_multiset_equivalent"],
            "violations_order_only_diff": cmp_res["violations_order_only_diff"],
            "diff_count": cmp_res["diff_count"],
            "exit_code_a": cmp_res["exit_code_a"],
            "exit_code_b": cmp_res["exit_code_b"],
            "exit_code_status": cmp_res["exit_code_status"],
            "canonical_business_sha256_a": cmp_res["canonical_business_sha256_a"],
            "canonical_business_sha256_b": cmp_res["canonical_business_sha256_b"],
            "retained_top_level_keys": cmp_res["retained_top_level_keys"],
            "diffs": cmp_res["diffs"][:10],
        }
        results.append(entry)
        if not cmp_res["equivalent"]:
            failed_pairs.append(name)

    return {
        "mode": "exclude_only_full_json",
        "excluded_non_business_paths": EXCLUDED_NON_BUSINESS_PATHS,
        "total_pairs": len(results),
        "core_26_pairs": sum(1 for r in results[:26] if r["equivalent"]),
        "cache_12_pairs": sum(1 for r in results[26:] if r["equivalent"]),
        "passed_pairs": sum(1 for r in results if r["equivalent"]),
        "failed_pairs": failed_pairs,
        "all_equivalent": len(failed_pairs) == 0,
        "pairs": results,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="M3-A-R06 Full-JSON Exclude-Only Business Diff")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pair = sub.add_parser("pair", help="Compare two CLI JSON(.gz) reports")
    p_pair.add_argument("--a", required=True)
    p_pair.add_argument("--b", required=True)
    p_pair.add_argument("--exit-a", type=int, default=None)
    p_pair.add_argument("--exit-b", type=int, default=None)
    p_pair.add_argument("--out", default=None)

    p_batch = sub.add_parser("batch", help="Compare 4-way macOS/Windows x Rust ON/OFF report directories")
    p_batch.add_argument("--mac-on", required=True)
    p_batch.add_argument("--mac-off", required=True)
    p_batch.add_argument("--win-on", required=True)
    p_batch.add_argument("--win-off", required=True)
    p_batch.add_argument("--out", required=True)

    args = ap.parse_args()
    if args.cmd == "pair":
        doc_a = load_json_maybe_gz(pathlib.Path(args.a))
        doc_b = load_json_maybe_gz(pathlib.Path(args.b))
        res = compare_reports(doc_a, doc_b, exit_code_a=args.exit_a, exit_code_b=args.exit_b)
        txt = json.dumps(res, indent=2, ensure_ascii=False)
        if args.out:
            pathlib.Path(args.out).write_text(txt, encoding="utf-8")
        print(txt)
        return 0 if res["equivalent"] else 1

    res = compare_four_way_batch(
        pathlib.Path(args.mac_on),
        pathlib.Path(args.mac_off),
        pathlib.Path(args.win_on),
        pathlib.Path(args.win_off),
    )
    out_p = pathlib.Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(res, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        json.dumps(
            {
                "total_pairs": res["total_pairs"],
                "core_26_pairs": res["core_26_pairs"],
                "cache_12_pairs": res["cache_12_pairs"],
                "passed_pairs": res["passed_pairs"],
                "failed_pairs": res["failed_pairs"],
                "all_equivalent": res["all_equivalent"],
            },
            indent=2,
            ensure_ascii=False,
        )
    )
    return 0 if res["all_equivalent"] else 1


if __name__ == "__main__":
    sys.exit(main())
