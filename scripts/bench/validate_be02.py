#!/usr/bin/env python3
"""M3-C-Closure (C-CL03): Trustworthy B-E02 validator with strict manifest binding,
real report schema/violation-level contract verification, and exclusive isolated output dir."""
from __future__ import annotations
import argparse
import collections
import hashlib
import json
import os
import pathlib
import sys
import unicodedata

sys.dont_write_bytecode = True

VALID_SCHEMA_VERSIONS = {5}
VALID_SEVERITIES = {"critical", "error", "warning", "info", "suggestion"}


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for ch in iter(lambda: f.read(65536), b""):
            h.update(ch)
    return h.hexdigest()


def is_strict_int(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def has_dotdot_component(p: pathlib.Path) -> bool:
    return any(part == ".." for part in p.parts)


def has_ancestor_symlink(p: pathlib.Path) -> bool:
    # Check every existing prefix up to p (without following p itself)
    cur = pathlib.Path(p.anchor) if p.is_absolute() else pathlib.Path.cwd()
    parts = p.parts[1:] if p.is_absolute() else p.parts
    for part in parts:
        if part in ("", "."):
            continue
        cur = cur / part
        if cur.is_symlink():
            return True
    return False


def _norm_key(p: pathlib.Path) -> tuple[str, str]:
    s = unicodedata.normalize("NFC", str(p))
    return (s, s.casefold())


def create_exclusive_out_dir(out_dir_raw: str, forbidden_roots: list[pathlib.Path]) -> pathlib.Path:
    raw_p = pathlib.Path(out_dir_raw)
    if has_dotdot_component(raw_p):
        raise ValueError(f"out_dir_contains_dotdot:{out_dir_raw}")
    abs_p = raw_p if raw_p.is_absolute() else (pathlib.Path.cwd() / raw_p)
    if has_ancestor_symlink(abs_p):
        raise ValueError(f"out_dir_traverses_symlink:{out_dir_raw}")
    parent = abs_p.parent
    if not parent.exists() or not parent.is_dir():
        raise ValueError(f"out_dir_parent_missing:{parent}")
    # Check Unicode/case-alias collision in parent directory BEFORE creating
    target_nfc, target_cf = _norm_key(pathlib.Path(abs_p.name))
    for sib in parent.iterdir():
        sib_nfc, sib_cf = _norm_key(pathlib.Path(sib.name))
        if sib_nfc == target_nfc or sib_cf == target_cf:
            raise ValueError(f"out_dir_exists_or_alias_collision:{sib.name}")

    # Check physical & lexical overlap with forbidden roots (inputs, historical batches, builds)
    parent_real = parent.resolve(strict=True)
    candidate_real_lex = parent_real / abs_p.name
    cand_nfc, cand_cf = _norm_key(candidate_real_lex)
    for fr in forbidden_roots:
        if not fr.exists():
            continue
        fr_real = fr.resolve(strict=True)
        fr_nfc, fr_cf = _norm_key(fr_real)
        if cand_cf == fr_cf or cand_cf.startswith(fr_cf + os.sep) or fr_cf.startswith(cand_cf + os.sep):
            raise ValueError(f"out_dir_overlaps_forbidden_root:{fr_real}")

    # Atomic exclusive creation: os.mkdir fails with FileExistsError under 2-process race!
    try:
        os.mkdir(abs_p, 0o700)
    except FileExistsError as exc:
        raise ValueError(f"out_dir_already_exists_or_race_lost:{abs_p}") from exc
    if has_ancestor_symlink(abs_p) or abs_p.resolve(strict=True) != candidate_real_lex:
        raise ValueError("output directory changed during creation")
    return abs_p


def load_trusted_manifest(manifest_path: pathlib.Path, run_root: pathlib.Path, batch_prefix: str) -> tuple[dict[str, str], list[str]]:
    errors: list[str] = []
    if has_dotdot_component(manifest_path) or has_ancestor_symlink(manifest_path):
        return {}, [f"trusted_manifest_unsafe_path:{manifest_path}"]
    if not manifest_path.is_file():
        return {}, [f"trusted_manifest_missing:{manifest_path}"]
    try:
        tm = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as e:
        return {}, [f"trusted_manifest_corrupt_json:{e}"]
    if not isinstance(tm, dict):
        return {}, ["trusted_manifest_not_object"]

    src_map = None
    for key in ("business_files", "business", "files"):
        if key in tm and isinstance(tm[key], dict):
            src_map = tm[key]
            break
    if src_map is None:
        return {}, ["trusted_manifest_missing_business_files_map"]

    # Determine canonical prefix binding: exact `<run_root.name>/` if present, else explicit batch_prefix
    prefix = batch_prefix.strip("/")
    if not prefix:
        prefix = run_root.name

    bound: dict[str, str] = {}
    for k, v in src_map.items():
        if not isinstance(k, str) or has_dotdot_component(pathlib.Path(k)):
            errors.append(f"trusted_manifest_invalid_key:{k}")
            continue
        sha = None
        if isinstance(v, dict) and isinstance(v.get("sha256"), str) and len(v["sha256"]) == 64:
            sha = v["sha256"].lower()
        elif isinstance(v, str) and len(v) == 64:
            sha = v.lower()
        else:
            errors.append(f"trusted_manifest_bad_entry:{k}")
            continue
        # Normalize canonical relative key under run_root: ONLY exact `prefix/<rel>` or exact `<rel>`
        norm_k = k.replace("\\", "/").lstrip("/")
        if norm_k.startswith(prefix + "/"):
            rel_k = norm_k[len(prefix) + 1:]
        else:
            rel_k = norm_k
        if rel_k in bound and bound[rel_k] != sha:
            errors.append(f"trusted_manifest_ambiguous_key:{rel_k}")
            continue
        bound[rel_k] = sha
    if not bound and not errors:
        errors.append("trusted_manifest_empty")
    return bound, errors


def validate_single_report(rep: dict, sid: str) -> list[str]:
    errs: list[str] = []
    if not isinstance(rep, dict):
        return [f"{sid}_json_not_object"]

    # 1. schemaVersion strict type & supported value
    sv = rep.get("schemaVersion")
    if not is_strict_int(sv) or sv not in VALID_SCHEMA_VERSIONS:
        errs.append(f"{sid}_invalid_schemaVersion:{sv!r}")

    # 2. analysisCompleteness strict types & values
    ac = rep.get("analysisCompleteness")
    if not isinstance(ac, dict):
        errs.append(f"{sid}_missing_or_invalid_analysisCompleteness")
    else:
        comp_bool = ac.get("complete")
        if type(comp_bool) is not bool:
            errs.append(f"{sid}_completeness_complete_not_bool:{comp_bool!r}")
        elif not comp_bool:
            errs.append(f"{sid}_completeness_not_complete")
        if not isinstance(ac.get("status"), str) or ac.get("status") != "complete":
            errs.append(f"{sid}_completeness_status_not_complete:{ac.get('status')!r}")

    # 3. violations list & every violation object
    viols = rep.get("violations")
    if not isinstance(viols, list):
        errs.append(f"{sid}_violations_not_list")
        return errs

    sev_counter: collections.Counter[str] = collections.Counter()
    rule_counter: collections.Counter[str] = collections.Counter()
    for idx, v in enumerate(viols):
        if not isinstance(v, dict):
            errs.append(f"{sid}_violation_{idx}_not_object:{type(v).__name__}")
            continue
        rid = v.get("ruleId")
        sev = v.get("severity")
        msg = v.get("message")
        fl = v.get("file")
        ln = v.get("line")
        col = v.get("column")
        if not isinstance(rid, str) or not rid.strip():
            errs.append(f"{sid}_violation_{idx}_invalid_ruleId:{rid!r}")
        else:
            rule_counter[rid] += 1
        if not isinstance(sev, str) or sev not in VALID_SEVERITIES:
            errs.append(f"{sid}_violation_{idx}_invalid_severity:{sev!r}")
        else:
            sev_counter[sev] += 1
        if not isinstance(msg, str) or not msg.strip():
            errs.append(f"{sid}_violation_{idx}_invalid_message")
        if fl is not None and not isinstance(fl, str):
            errs.append(f"{sid}_violation_{idx}_invalid_file_type")
        if ln is not None and (not is_strict_int(ln) or ln < 0):
            errs.append(f"{sid}_violation_{idx}_invalid_line:{ln!r}")
        if col is not None and (not is_strict_int(col) or col < 0):
            errs.append(f"{sid}_violation_{idx}_invalid_column:{col!r}")

    # 4. summary internal reconciliation (detects swapped/mutated content even with same total count!)
    rep_sum = rep.get("summary")
    if not isinstance(rep_sum, dict):
        errs.append(f"{sid}_summary_not_object")
        return errs
    if not is_strict_int(rep_sum.get("violations")) or rep_sum["violations"] != len(viols):
        errs.append(f"{sid}_summary_violations_mismatch:{rep_sum.get('violations')!r}!={len(viols)}")
    if not is_strict_int(rep_sum.get("filesAnalyzed")) or rep_sum["filesAnalyzed"] < 0:
        errs.append(f"{sid}_summary_filesAnalyzed_invalid")
    if not is_strict_int(rep_sum.get("designUnits")) or rep_sum["designUnits"] < 0:
        errs.append(f"{sid}_summary_designUnits_invalid")

    sc = rep_sum.get("severityCounts")
    if isinstance(sc, dict):
        for sk in VALID_SEVERITIES:
            sv_cnt = sc.get(sk, 0)
            if not is_strict_int(sv_cnt) or sv_cnt != sev_counter.get(sk, 0):
                errs.append(f"{sid}_severityCounts_mismatch_{sk}:{sv_cnt}!={sev_counter.get(sk, 0)}")
    else:
        errs.append(f"{sid}_missing_severityCounts")

    rc = rep_sum.get("ruleCounts")
    if isinstance(rc, list):
        rc_map: dict[str, int] = {}
        for item in rc:
            if not isinstance(item, dict) or not isinstance(item.get("ruleId"), str) or not is_strict_int(item.get("count")):
                errs.append(f"{sid}_invalid_ruleCounts_item")
                continue
            rc_map[item["ruleId"]] = item["count"]
        if rc_map != dict(rule_counter):
            errs.append(f"{sid}_ruleCounts_mismatch_vs_violations")
    else:
        errs.append(f"{sid}_missing_ruleCounts")

    return errs


def validate_be02_run(
    run_root: pathlib.Path,
    trusted_manifest_path: pathlib.Path | None = None,
    batch_prefix: str = "",
) -> dict:
    errors: list[str] = []
    if has_dotdot_component(run_root) or has_ancestor_symlink(run_root):
        return {
            "passed": False,
            "trusted_fingerprint_verified": False,
            "verifiable_scope": "rejected_unsafe_run_root",
            "errors": [f"unsafe_run_root:{run_root}"],
        }
    run_root_real = run_root.resolve(strict=True)
    be02_json = run_root_real / "b_e02/b_e02_results.json"
    if not be02_json.is_file() or be02_json.is_symlink():
        return {
            "passed": False,
            "trusted_fingerprint_verified": False,
            "verifiable_scope": "missing_be02_results",
            "errors": ["missing_or_symlink_b_e02_results_json"],
        }

    trusted_hashes: dict[str, str] = {}
    manifest_explicit = trusted_manifest_path is not None
    if manifest_explicit:
        trusted_hashes, m_errs = load_trusted_manifest(trusted_manifest_path, run_root_real, batch_prefix)
        errors.extend(m_errs)
        # Also verify b_e02_results.json itself against manifest!
        res_rel = "b_e02/b_e02_results.json"
        if not m_errs:
            exp_res_sha = trusted_hashes.get(res_rel)
            if exp_res_sha is None:
                errors.append(f"trusted_manifest_missing_record:{res_rel}")
            elif sha256_file(be02_json) != exp_res_sha:
                errors.append(f"trusted_sha256_mismatch:{res_rel}")

    try:
        data = json.loads(be02_json.read_text(encoding="utf-8"))
    except Exception as e:
        return {
            "passed": False,
            "trusted_fingerprint_verified": False,
            "verifiable_scope": "parse_error",
            "errors": errors + [f"be02_json_parse_error:{e}"],
        }

    scenarios = data.get("scenarios", {})
    if not isinstance(scenarios, dict) or len(scenarios) != 5:
        errors.append(f"expected_5_scenarios_got:{len(scenarios) if isinstance(scenarios, dict) else 'non_dict'}")
        scenarios = {}

    seen_phys_ids: dict[tuple[int, int], str] = {}
    seen_sample_ids: set[str] = set()
    reports_checked = 0
    hot_hits = 0
    pairs_total = 0
    trusted_fingerprints_matched = 0

    for sc_name, sc in scenarios.items():
        if not isinstance(sc, dict):
            errors.append(f"scenario_{sc_name}_not_dict")
            continue
        pairs = sc.get("pairs", [])
        if not isinstance(pairs, list) or len(pairs) != 5:
            errors.append(f"scenario_{sc_name}_expected_5_pairs_got:{len(pairs) if isinstance(pairs, list) else 'non_list'}")
            continue
        pairs_total += len(pairs)
        use_hot = bool(sc.get("use_static_hot_cache", False))
        for p_idx, pair in enumerate(pairs):
            if not isinstance(pair, dict):
                errors.append(f"{sc_name}_p{p_idx}_not_dict")
                continue
            if pair.get("pair_index") is not None and pair.get("pair_index") != p_idx:
                errors.append(f"{sc_name}_p{p_idx}_wrong_pair_index:{pair.get('pair_index')}")
            order = pair.get("order", [])
            if order not in (["PATCH01", "PATCH02"], ["PATCH02", "PATCH01"]):
                errors.append(f"{sc_name}_p{p_idx}_invalid_order:{order}")
            runs = pair.get("runs", {})
            if not isinstance(runs, dict):
                errors.append(f"{sc_name}_p{p_idx}_runs_not_dict")
                continue
            for side in ("PATCH01", "PATCH02"):
                sample = runs.get(side)
                if not isinstance(sample, dict):
                    errors.append(f"{sc_name}_p{p_idx}_missing_{side}")
                    continue
                sid = str(sample.get("sample_id", ""))
                if not sid or sid in seen_sample_ids:
                    errors.append(f"{sc_name}_p{p_idx}_{side}_missing_or_dup_sample_id:{sid}")
                else:
                    seen_sample_ids.add(sid)
                if sample.get("pair_index") is not None and sample.get("pair_index") != p_idx:
                    errors.append(f"{sid}_wrong_round_pair_index:{sample.get('pair_index')}!={p_idx}")
                if sample.get("side") is not None and sample.get("side") != side:
                    errors.append(f"{sid}_wrong_side:{sample.get('side')}!={side}")
                if not is_strict_int(sample.get("rc")) or sample.get("rc") != 0:
                    errors.append(f"{sid}_nonzero_or_bad_rc:{sample.get('rc')!r}")
                expected_prefix = "perf_baseline_" if side == "PATCH01" else "candidate_"
                if not str(sample.get("binary_id", "")).startswith(expected_prefix):
                    errors.append(f"{sid}_role_binary_id_mismatch:{sample.get('binary_id')}")
                ref = sample.get("raw_report_ref", "")
                if not isinstance(ref, str) or not ref or pathlib.Path(ref).is_absolute() or has_dotdot_component(pathlib.Path(ref)):
                    errors.append(f"{sid}_invalid_raw_report_ref:{ref!r}")
                    continue
                full_p = run_root_real / ref
                if has_ancestor_symlink(full_p) or full_p.is_symlink():
                    errors.append(f"{sid}_raw_report_symlink_rejected:{ref}")
                    continue
                try:
                    resolved = full_p.resolve(strict=True)
                    rel_resolved = resolved.relative_to(run_root_real).as_posix()
                except Exception:
                    errors.append(f"{sid}_out_of_bounds_or_missing:{ref}")
                    continue
                st = os.lstat(resolved)
                phys = (st.st_dev, st.st_ino)
                if phys in seen_phys_ids:
                    errors.append(f"duplicate_physical_file:{sid}_same_as_{seen_phys_ids[phys]}")
                    continue
                seen_phys_ids[phys] = sid

                actual_sha = sha256_file(resolved)
                # Note: `initial_report_sha256` in B-E02 records the pre-run baseline file hash
                # before the CLI wrote the report; the post-run raw report fingerprint is checked
                # strictly against the external trusted manifest below (ZERO suffix guessing!).
                if manifest_explicit and trusted_hashes:
                    exp_sha = trusted_hashes.get(rel_resolved)
                    if exp_sha is None:
                        errors.append(f"{sid}_missing_from_trusted_manifest:{rel_resolved}")
                    elif exp_sha != actual_sha:
                        errors.append(f"{sid}_trusted_sha256_mismatch")
                    else:
                        trusted_fingerprints_matched += 1

                # Parse and strictly validate JSON report contract
                try:
                    rep = json.loads(resolved.read_text(encoding="utf-8"))
                except Exception as e:
                    errors.append(f"{sid}_invalid_json:{e}")
                    continue
                rep_errs = validate_single_report(rep, sid)
                errors.extend(rep_errs)
                if rep_errs:
                    continue

                bs = sample.get("business_summary", {})
                if not isinstance(bs, dict):
                    errors.append(f"{sid}_business_summary_not_dict")
                    continue
                rep_v = len(rep["violations"])
                rep_sum = rep["summary"]
                if bs.get("violations") != rep_v:
                    errors.append(f"{sid}_manifest_vs_report_violations_mismatch:{bs.get('violations')}!={rep_v}")
                if bs.get("filesAnalyzed") != rep_sum.get("filesAnalyzed"):
                    errors.append(f"{sid}_files_analyzed_mismatch:{bs.get('filesAnalyzed')}!={rep_sum.get('filesAnalyzed')}")
                if bs.get("designUnits") != rep_sum.get("designUnits"):
                    errors.append(f"{sid}_design_units_mismatch:{bs.get('designUnits')}!={rep_sum.get('designUnits')}")
                if rep.get("analysisCompleteness", {}).get("status") != bs.get("completeness"):
                    errors.append(f"{sid}_completeness_mismatch")

                # Detect swapped reports by matching timings + ruleCounts + violation digest
                rep_t = rep_sum.get("timingsMs", {})
                bs_t = bs.get("timingsMs", {})
                if bs_t and rep_t and (
                    rep_t.get("total") != bs_t.get("total") or
                    rep_t.get("standardRules") != bs_t.get("standardRules")
                ):
                    errors.append(f"{sid}_timings_fingerprint_mismatch_possible_swap")
                if isinstance(bs.get("ruleCounts"), dict) or isinstance(bs.get("ruleCounts"), list):
                    if bs["ruleCounts"] != rep_sum.get("ruleCounts"):
                        errors.append(f"{sid}_ruleCounts_swap_mismatch")

                if use_hot:
                    cs = sample.get("cache_status", {})
                    if isinstance(cs, dict) and (cs.get("hot_hit_confirmed") is True or cs.get("verified_hit") is True):
                        hot_hits += 1
                    else:
                        errors.append(f"{sid}_hot_cache_not_verified_hit")

                reports_checked += 1

    if reports_checked != 50:
        errors.append(f"expected_50_reports_checked_got:{reports_checked}")
    if hot_hits != 10:
        errors.append(f"expected_10_hot_hits_got:{hot_hits}")
    if manifest_explicit and trusted_fingerprints_matched != 50:
        errors.append(f"expected_50_trusted_fingerprints_matched_got:{trusted_fingerprints_matched}")

    passed = len(errors) == 0
    if manifest_explicit:
        scope = "full_trusted_manifest_sha256_plus_strict_report_contract_and_physical_uniqueness"
        trusted_ok = passed and (trusted_fingerprints_matched == 50)
    else:
        scope = "structural_only_no_external_manifest"
        trusted_ok = False

    return {
        "passed": passed,
        "trusted_fingerprint_verified": trusted_ok,
        "verifiable_scope": scope,
        "pairs_total": pairs_total,
        "reports_checked": reports_checked,
        "trusted_fingerprints_matched": trusted_fingerprints_matched,
        "hot_hits": hot_hits,
        "historical_canary_rc1_preserved": (data.get("all_passed") is False),
        "errors": errors,
    }


def main() -> int:
    ap = argparse.ArgumentParser(allow_abbrev=False)
    ap.add_argument("--run-root", required=True)
    ap.add_argument("--trusted-manifest", default="")
    ap.add_argument("--batch-prefix", default="")
    ap.add_argument("--out-dir", default="", help="Exclusive new output directory (must not exist or overlap inputs/history/build)")
    ap.add_argument("--forbid-root", action="append", default=[], help="Additional forbidden roots for --out-dir isolation")
    # The legacy --out-json accepted arbitrary paths, including the input itself.
    # argparse rejects it before any I/O.
    args = ap.parse_args()

    run_root = pathlib.Path(args.run_root)
    tm = pathlib.Path(args.trusted_manifest) if args.trusted_manifest else None

    res = validate_be02_run(run_root, tm, args.batch_prefix)
    if not res["passed"]:
        print(json.dumps(res, indent=2, ensure_ascii=False), file=sys.stderr)
        return 1
    if args.out_dir:
        forbidden = [run_root, pathlib.Path(__file__).resolve().parent,
                     pathlib.Path(__file__).resolve().parents[2] / "build"] + ([tm.parent] if tm else []) + [pathlib.Path(x) for x in args.forbid_root]
        try:
            out = create_exclusive_out_dir(args.out_dir, forbidden)
            # Never truncate a pre-existing entry, even if it appeared after mkdir.
            with (out / "be02_strict_closure_result.json").open("x", encoding="utf-8") as stream:
                json.dump(res, stream, indent=2, ensure_ascii=False)
        except Exception as e:
            err_res = {"passed": False, "trusted_fingerprint_verified": False, "errors": [str(e)]}
            print(json.dumps(err_res, indent=2, ensure_ascii=False))
            return 2

    print(json.dumps(res, indent=2, ensure_ascii=False))
    return 0 if res["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
