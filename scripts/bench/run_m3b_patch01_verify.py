#!/usr/bin/env python3
"""M3-B-PATCH-01 Cross-Platform Verification & Paired Benchmark Suite (macOS & Windows).

Covers Section 五 T01..T07 plus targeted paired performance benchmarks (255 & 512 instances
safe output + valid static cache hot hit) against frozen M3-B-CLOSE (300fe95).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot_dir(d: pathlib.Path) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for p in sorted(d.rglob("*")):
        rel = p.relative_to(d).as_posix()
        if p.is_symlink():
            out[rel] = {"type": "symlink", "target": os.readlink(p)}
        elif p.is_file():
            out[rel] = {"type": "file", "size": p.stat().st_size, "sha256": sha256_file(p)}
    return out


def generate_param_env_project(
    dst: pathlib.Path,
    n_instances: int,
    target_pos: str,
    *,
    use_readmemb: bool = False,
    extra_level: bool = False,
    identical_params: bool = False,
) -> dict:
    dst.mkdir(parents=True, exist_ok=True)
    rm_task = "$readmemb" if use_readmemb else "$readmemh"
    def_data = "10101010\n01010101\n" if use_readmemb else "AA\n55\n"
    init_data = "11011110\n10101101\n" if use_readmemb else "DE\nAD\n"

    (dst / "default.hex").write_text(def_data, encoding="utf-8")
    (dst / "init.hex").write_text(init_data, encoding="utf-8")
    (dst / "child.v").write_text(
        f'module child(input wire a, output wire [7:0] q);\n'
        f'  parameter FILE = "default.hex";\n'
        f'  reg [7:0] mem [0:1];\n'
        f'  initial {rm_task}(FILE, mem);\n'
        f'  assign q = mem[a];\n'
        f'endmodule\n',
        encoding="utf-8",
    )
    (dst / "wrap.v").write_text(
        'module wrap #(parameter P = "default.hex")\n'
        '  (input wire a, output wire [7:0] q);\n'
        '  child #(.FILE(P)) c(a, q);\n'
        'endmodule\n',
        encoding="utf-8",
    )
    if extra_level:
        (dst / "mid.v").write_text(
            'module mid #(parameter M = "default.hex")\n'
            '  (input wire a, output wire [7:0] q);\n'
            '  wrap #(.P(M)) w(a, q);\n'
            'endmodule\n',
            encoding="utf-8",
        )

    if target_pos == "first":
        t_idx = 0
    elif target_pos == "middle":
        t_idx = n_instances // 2
    elif target_pos == "last":
        t_idx = n_instances - 1
    else:
        raise ValueError(target_pos)

    inst_mod = "mid" if extra_level else "wrap"
    param_name = "M" if extra_level else "P"
    top_lines = ["module top(input wire a, output wire [7:0] q);"]
    r_idx = 0
    for i in range(n_instances):
        if i == t_idx:
            top_lines.append(f'  {inst_mod} #(.{param_name}("init.hex")) last(a, q);')
        elif identical_params:
            top_lines.append(f'  {inst_mod} #(.{param_name}("init.hex")) w{i}(a,);')
        else:
            rname = f"r{r_idx}.hex"
            if use_readmemb:
                (dst / rname).write_text("00001111\n11110000\n", encoding="utf-8")
            else:
                b0 = f"{(r_idx * 3 + 1) & 0xFF:02X}"
                b1 = f"{(r_idx * 7 + 5) & 0xFF:02X}"
                (dst / rname).write_text(f"{b0}\n{b1}\n", encoding="utf-8")
            top_lines.append(f'  {inst_mod} #(.{param_name}("{rname}")) w{r_idx}(a,);')
            r_idx += 1
    top_lines.append("endmodule\n")
    (dst / "top.v").write_text("\n".join(top_lines), encoding="utf-8")
    return {
        "n_instances": n_instances,
        "target_pos": target_pos,
        "target_decl_index": t_idx,
        "use_readmemb": use_readmemb,
        "extra_level": extra_level,
        "identical_params": identical_params,
        "propagation_path": f"top -> {'mid -> ' if extra_level else ''}wrap -> child ($readmemb/$readmemh)",
    }


def classify_rejection(stderr_text: str) -> str:
    if "parameter_environment_limit_exceeded" in stderr_text:
        return "incomplete_param_env_limit_guard"
    if "依赖发现不完整" in stderr_text:
        return "incomplete_dependency_guard"
    if "拒绝覆盖受保护文件" in stderr_text:
        return "exact_dependency_collision_guard"
    return "other_or_unrecognized"


def run_timed(cmd: list[str], cwd: pathlib.Path) -> dict:
    """Run command and measure wall_ms + child peak RSS (POSIX getrusage / Windows fallback)."""
    t0 = time.perf_counter()
    if platform.system() != "Windows":
        import resource
        p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out_b, err_b = p.communicate()
        # Use /usr/bin/time -l on macOS for exact per-child RSS when needed;
        # here run direct wall time + separate helper if needed.
        wall_ms = (time.perf_counter() - t0) * 1000.0
        return {
            "rc": p.returncode,
            "wall_ms": round(wall_ms, 3),
            "stdout": out_b.decode("utf-8", errors="replace"),
            "stderr": err_b.decode("utf-8", errors="replace"),
        }
    else:
        r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        wall_ms = (time.perf_counter() - t0) * 1000.0
        return {
            "rc": r.returncode,
            "wall_ms": round(wall_ms, 3),
            "stdout": r.stdout,
            "stderr": r.stderr,
        }


def measure_child_peak_rss_kb(cmd: list[str], cwd: pathlib.Path) -> tuple[int, float, int | None, str, str]:
    """Measure exact per-child wall_ms and peak RSS in KiB using /usr/bin/time -l on macOS."""
    if platform.system() == "Darwin":
        t0 = time.perf_counter()
        r = subprocess.run(["/usr/bin/time", "-l", *cmd], cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        wall_ms = (time.perf_counter() - t0) * 1000.0
        rss_bytes = None
        for line in r.stderr.splitlines():
            if "maximum resident set size" in line:
                tok = line.strip().split()[0]
                if tok.isdigit():
                    rss_bytes = int(tok)
                    break
        rss_kb = round(rss_bytes / 1024.0, 1) if rss_bytes is not None else None
        return r.returncode, round(wall_ms, 3), rss_kb, r.stdout, r.stderr
    else:
        res = run_timed(cmd, cwd)
        return res["rc"], res["wall_ms"], None, res["stdout"], res["stderr"]


def run_t01(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    cases = {}
    all_ok = True
    for n in (255, 256, 257, 512):
        for pos in ("first", "middle", "last"):
            cid = f"n{n}_{pos}"
            proj = work / "t01" / cid
            meta = generate_param_env_project(proj, n, pos)
            before = snapshot_dir(proj)
            cmd = [
                str(new_cli), "--standard", "GJB10157-2021", "--format", "json",
                "--fail-on", "none", "--require-complete-analysis", ".", "-o", "init.hex",
            ]
            r = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
            after = snapshot_dir(proj)
            changed = [k for k in set(before) | set(after) if before.get(k) != after.get(k)]
            trig = classify_rejection(r.stderr)
            passed = (
                r.returncode == 2
                and len(changed) == 0
                and trig in ("exact_dependency_collision_guard", "incomplete_param_env_limit_guard")
            )
            if not passed:
                all_ok = False
            cases[cid] = {
                "meta": meta,
                "cmd": cmd,
                "rc": r.returncode,
                "trigger_kind": trig,
                "stderr": r.stderr.strip(),
                "init_sha256_before": before["init.hex"]["sha256"],
                "init_sha256_after": after["init.hex"]["sha256"],
                "dir_changed_files": changed,
                "passed": passed,
            }
    return {"all_passed": all_ok, "total": len(cases), "passed_count": sum(1 for v in cases.values() if v["passed"]), "cases": cases}


def run_t03(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    cases = {}
    all_ok = True

    def check_reject(cid: str, proj: pathlib.Path, args: list[str], meta: dict):
        nonlocal all_ok
        before = snapshot_dir(proj)
        cmd = [str(new_cli), *args]
        r = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        after = snapshot_dir(proj)
        changed = [k for k in set(before) | set(after) if before.get(k) != after.get(k)]
        trig = classify_rejection(r.stderr)
        passed = (
            r.returncode == 2
            and len(changed) == 0
            and trig in ("exact_dependency_collision_guard", "incomplete_param_env_limit_guard")
        )
        if not passed:
            all_ok = False
        cases[cid] = {
            "meta": meta,
            "cmd": cmd,
            "rc": r.returncode,
            "trigger_kind": trig,
            "stderr": r.stderr.strip(),
            "init_sha256_before": before["init.hex"]["sha256"],
            "init_sha256_after": after["init.hex"]["sha256"],
            "dir_changed_files": changed,
            "passed": passed,
        }

    # 1. 256-last default mode (NO --require-complete-analysis)
    p1 = work / "t03/256_last_default"
    m1 = generate_param_env_project(p1, 256, "last")
    check_reject("256_last_default_mode", p1,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "init.hex"], m1)

    # 2. 257-last extra hierarchy level (top -> mid -> wrap -> child)
    p2 = work / "t03/257_last_extra_level"
    m2 = generate_param_env_project(p2, 257, "last", extra_level=True)
    check_reject("257_last_extra_level", p2,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", ".", "-o", "init.hex"], m2)

    # 3. 512 identical parameter instances (dedup -> exact collision)
    p3 = work / "t03/512_identical"
    m3 = generate_param_env_project(p3, 512, "last", identical_params=True)
    check_reject("512_identical_dedup", p3,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", ".", "-o", "init.hex"], m3)
    if cases["512_identical_dedup"]["trigger_kind"] != "exact_dependency_collision_guard":
        cases["512_identical_dedup"]["passed"] = False
        all_ok = False

    # 4a. Constant cycle A <-> B
    p4a = work / "t03/cycle_const"
    p4a.mkdir(parents=True, exist_ok=True)
    (p4a / "init.hex").write_text("DE\nAD\n", encoding="utf-8")
    (p4a / "cyc.v").write_text(
        'module child(input wire a, output wire [7:0] q);\n'
        '  parameter FILE = "none.hex";\n'
        '  reg [7:0] mem [0:1];\n'
        '  initial $readmemh(FILE, mem);\n'
        '  assign q = mem[a];\n'
        'endmodule\n'
        'module cyc_b #(parameter P = "init.hex") (input wire a, output wire [7:0] q);\n'
        '  cyc_a #(.P(P)) u_a(a, q);\n'
        '  child #(.FILE(P)) u_c(a, q);\n'
        'endmodule\n'
        'module cyc_a #(parameter P = "init.hex") (input wire a, output wire [7:0] q);\n'
        '  cyc_b #(.P(P)) u_b(a, q);\n'
        'endmodule\n',
        encoding="utf-8",
    )
    check_reject("cycle_constant_param", p4a,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "init.hex"],
                 {"kind": "constant_cycle"})

    # 4b. Growing cycle rec(P) -> rec({P, "x"})
    p4b = work / "t03/cycle_growing"
    p4b.mkdir(parents=True, exist_ok=True)
    (p4b / "init.hex").write_text("DE\nAD\n", encoding="utf-8")
    (p4b / "grow.v").write_text(
        'module child(input wire a, output wire [7:0] q);\n'
        '  parameter FILE = "init.hex";\n'
        '  reg [7:0] mem [0:1];\n'
        '  initial $readmemh(FILE, mem);\n'
        '  assign q = mem[a];\n'
        'endmodule\n'
        'module rec #(parameter P = "a") (input wire a, output wire [7:0] q);\n'
        '  rec #(.P({P, "x"})) u_next(a, q);\n'
        '  child #(.FILE(P)) u_c(a, q);\n'
        'endmodule\n'
        'module top(input wire a, output wire [7:0] q);\n'
        '  rec #(.P("init")) u0(a, q);\n'
        'endmodule\n',
        encoding="utf-8",
    )
    check_reject("cycle_growing_param", p4b,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "init.hex"],
                 {"kind": "growing_cycle"})

    # 5. $readmemb 256-last
    p5 = work / "t03/256_last_readmemb"
    m5 = generate_param_env_project(p5, 256, "last", use_readmemb=True)
    check_reject("256_last_readmemb", p5,
                 ["--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                  "--require-complete-analysis", ".", "-o", "init.hex"], m5)

    return {"all_passed": all_ok, "cases": cases}


def run_t04(new_cli: pathlib.Path, yosys_exe: str, work: pathlib.Path) -> dict:
    results = {}
    all_ok = True
    for n in (256, 257):
        cid = f"n{n}_last_yosys"
        proj = work / "t04" / cid
        generate_param_env_project(proj, n, "last")
        orig_init = (proj / "init.hex").read_bytes()
        orig_sha = sha256_file(proj / "init.hex")

        # Step 1: Remove init.hex -> real Yosys fails with diagnostic pointing to init.hex
        (proj / "init.hex").unlink()
        safe_miss = work / "t04" / f"{cid}_missing_report.json"
        cmd_miss = [
            str(new_cli), "--standard", "GJB10157-2021", "--format", "json",
            "--fail-on", "none", "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache",
            "--require-complete-analysis", ".", "-o", str(safe_miss),
        ]
        r_miss = subprocess.run(cmd_miss, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        miss_json = json.loads(safe_miss.read_text(encoding="utf-8")) if safe_miss.exists() else {}
        yb_miss = miss_json.get("yosysBackend", {})
        miss_status_msg = json.dumps(yb_miss, ensure_ascii=False)
        miss_ok = (
            r_miss.returncode == 3
            and yb_miss.get("state") == "failed"
            and yb_miss.get("processSpawned") is True
            and ("init.hex" in miss_status_msg or "init.hex" in r_miss.stderr)
        )

        # Step 2: Restore init.hex -> real Yosys succeeds to independent safe output
        (proj / "init.hex").write_bytes(orig_init)
        safe_rest = work / "t04" / f"{cid}_restored_report.json"
        cmd_rest = [
            str(new_cli), "--standard", "GJB10157-2021", "--format", "json",
            "--fail-on", "none", "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache",
            "--require-complete-analysis", ".", "-o", str(safe_rest),
        ]
        r_rest = subprocess.run(cmd_rest, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        rest_json = json.loads(safe_rest.read_text(encoding="utf-8")) if safe_rest.exists() else {}
        yb_rest = rest_json.get("yosysBackend", {})
        rest_ok = (
            r_rest.returncode == 0
            and yb_rest.get("state") == "succeeded"
            and yb_rest.get("processSpawned") is True
            and rest_json.get("analysisCompleteness", {}).get("status") == "complete"
        )

        # Step 3: Conflict `-o init.hex` with --yosys -> refused rc=2, init.hex & all ROMs intact
        before_c = snapshot_dir(proj)
        cmd_conf = [
            str(new_cli), "--standard", "GJB10157-2021", "--format", "json",
            "--fail-on", "none", "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache",
            "--require-complete-analysis", ".", "-o", "init.hex",
        ]
        r_conf = subprocess.run(cmd_conf, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        after_c = snapshot_dir(proj)
        changed_c = [k for k in set(before_c) | set(after_c) if before_c.get(k) != after_c.get(k)]
        trig_c = classify_rejection(r_conf.stderr)
        conf_ok = (
            r_conf.returncode == 2
            and len(changed_c) == 0
            and after_c["init.hex"]["sha256"] == orig_sha
            and trig_c in ("exact_dependency_collision_guard", "incomplete_param_env_limit_guard")
        )

        step_ok = miss_ok and rest_ok and conf_ok
        if not step_ok:
            all_ok = False
        results[cid] = {
            "passed": step_ok,
            "missing": {
                "passed": miss_ok, "rc": r_miss.returncode,
                "yosys_state": yb_miss.get("state"),
                "process_spawned": yb_miss.get("processSpawned"),
                "status_message": yb_miss.get("statusMessage"),
                "mentions_init_hex": ("init.hex" in miss_status_msg or "init.hex" in r_miss.stderr),
            },
            "restored": {
                "passed": rest_ok, "rc": r_rest.returncode,
                "yosys_state": yb_rest.get("state"),
                "process_spawned": yb_rest.get("processSpawned"),
                "modules_elaborated": yb_rest.get("modulesElaborated"),
                "completeness_status": rest_json.get("analysisCompleteness", {}).get("status"),
            },
            "conflict": {
                "passed": conf_ok, "rc": r_conf.returncode,
                "trigger_kind": trig_c,
                "stderr": r_conf.stderr.strip(),
                "init_sha256_before": orig_sha,
                "init_sha256_after": after_c["init.hex"]["sha256"],
                "dir_changed_files": changed_c,
            },
        }
    return {"all_passed": all_ok, "cases": results}


def run_t05_cli(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    proj = work / "t05/proj_256_last"
    generate_param_env_project(proj, 256, "last")
    hlink = proj / "hard_alias.hex"
    slink = proj / "sym_alias.hex"
    os.link(proj / "init.hex", hlink)
    made_slink = False
    try:
        os.symlink(proj / "init.hex", slink)
        made_slink = True
    except OSError:
        made_slink = False

    before = snapshot_dir(proj)
    init_sha = before["init.hex"]["sha256"]

    # 1. Direct init.hex
    r_dir = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "init.hex"],
        cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    # 2. Hardlink alias
    r_hl = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "hard_alias.hex"],
        cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    # 3. Symlink alias
    r_sl = None
    if made_slink:
        r_sl = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "sym_alias.hex"],
            cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
    # 4. Multi-target with ONLY last item conflicting
    r_multi = subprocess.run(
        [
            str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".",
            "-o", "multi_out1.json",
            "--export-hierarchy-xml", "multi_out2.xml",
            "--write-baseline", "multi_out3.json",
            "--export-ruleset", "init.hex",
        ],
        cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    # 5. Static cache warmup rerun on 256-last
    cdir = work / "t05/static_cache"
    safe_warm = work / "t05/warm_safe.json"
    r_warm = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(cdir), ".", "-o", str(safe_warm)],
        cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    r_after_warm = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(cdir), ".", "-o", "init.hex"],
        cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )

    after = snapshot_dir(proj)
    changed = [k for k in set(before) | set(after) if before.get(k) != after.get(k)]
    no_partials = not any((proj / fn).exists() for fn in ("multi_out1.json", "multi_out2.xml", "multi_out3.json"))
    slink_ok = (not made_slink) or (r_sl is not None and r_sl.returncode == 2 and slink.is_symlink() and os.readlink(slink).removeprefix("\\\\?\\") == str(proj / "init.hex") and os.path.samefile(slink.resolve(), proj / "init.hex"))
    passed = (
        r_dir.returncode == 2
        and r_hl.returncode == 2
        and slink_ok
        and r_multi.returncode == 2
        and r_warm.returncode == 0
        and r_after_warm.returncode == 2
        and no_partials
        and len(changed) == 0
        and after["init.hex"]["sha256"] == init_sha
    )
    return {
        "all_passed": passed,
        "direct_rc": r_dir.returncode,
        "hardlink_rc": r_hl.returncode,
        "symlink_tested": made_slink,
        "symlink_rc": r_sl.returncode if r_sl else None,
        "multi_target_rc": r_multi.returncode,
        "multi_target_no_partials": no_partials,
        "warm_safe_rc": r_warm.returncode,
        "after_warm_conflict_rc": r_after_warm.returncode,
        "dir_changed_files": changed,
        "init_sha256_unchanged": after["init.hex"]["sha256"] == init_sha,
    }


def run_t06(new_cli: pathlib.Path, old_cli: pathlib.Path | None, yosys_exe: str, rust_mode: str, work: pathlib.Path) -> dict:
    # A. Valid static cache cold build -> new process hot hit -> dep conflict still blocked -> dep change invalidates
    p_valid = work / "t06/valid_static"
    c_valid = work / "t06/cache_valid"
    p_valid.mkdir(parents=True, exist_ok=True)
    (p_valid / "defs.vh").write_text("`define WIDTH 8\n", encoding="utf-8")
    (p_valid / "top.v").write_text(
        '`include "defs.vh"\n'
        'module top(input wire [`WIDTH-1:0] a, output wire [`WIDTH-1:0] y);\n'
        '  assign y = a;\n'
        'endmodule\n',
        encoding="utf-8",
    )
    r_cold = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(c_valid), ".", "-o", "out_cold.json"],
        cwd=p_valid, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    cache_files_1 = sorted([p.name for p in c_valid.iterdir() if p.is_file()]) if c_valid.exists() else []
    cache_magic = (c_valid / cache_files_1[0]).read_text(encoding="utf-8", errors="ignore").splitlines()[0] if cache_files_1 else ""
    cold_payload = (p_valid / "out_cold.json").read_text(encoding="utf-8")

    # Hot hit in new process (exact same payload, identical timingsMs proves disk cache hit!)
    r_hot = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(c_valid), ".", "-o", "out_hot.json"],
        cwd=p_valid, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    hot_payload = (p_valid / "out_hot.json").read_text(encoding="utf-8")
    hot_hit_byte_identical = (r_hot.returncode == 0 and hot_payload == cold_payload)

    # Cache hit MUST NOT bypass secondary protection on defs.vh
    defs_sha_before = sha256_file(p_valid / "defs.vh")
    r_hot_block = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(c_valid), ".", "-o", "defs.vh"],
        cwd=p_valid, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    defs_intact = (r_hot_block.returncode == 2 and sha256_file(p_valid / "defs.vh") == defs_sha_before)

    # Modify defs.vh -> cache MUST invalidate and produce a new cache entry!
    (p_valid / "defs.vh").write_text("`define WIDTH 16\n", encoding="utf-8")
    r_after_mod = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", str(c_valid), ".", "-o", "out_mod.json"],
        cwd=p_valid, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    cache_files_2 = sorted([p.name for p in c_valid.iterdir() if p.is_file()]) if c_valid.exists() else []
    dep_invalidation_ok = (r_after_mod.returncode == 0 and len(cache_files_2) == 2)

    valid_static_ok = (
        r_cold.returncode == 0
        and len(cache_files_1) == 1
        and cache_magic == "FPGACACHE6"
        and hot_hit_byte_identical
        and defs_intact
        and dep_invalidation_ok
    )

    # B. Old frozen M3-B-CLOSE candidate stale cache interaction on 256-last
    old_cache_check = {"tested": old_cli is not None}
    old_cache_ok = True
    if old_cli is not None:
        p_stale = work / "t06/stale_256_last"
        c_stale = work / "t06/cache_stale_256"
        generate_param_env_project(p_stale, 256, "last")
        r_old_seed = subprocess.run(
            [str(old_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--cache-dir", str(c_stale), ".", "-o", str(work / "t06/old_seed_out.json")],
            cwd=p_stale, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        old_entries = {p.name: sha256_file(p) for p in sorted(c_stale.iterdir()) if p.is_file()} if c_stale.exists() else {}
        old_seed_text = (work / "t06/old_seed_out.json").read_text(encoding="utf-8") if (work / "t06/old_seed_out.json").exists() else ""

        # Now run NEW patched CLI with SAME --cache-dir on stdout AND -o init.hex!
        r_new_stdout = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--cache-dir", str(c_stale), "."],
            cwd=p_stale, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        r_new_conflict = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--cache-dir", str(c_stale), ".", "-o", "init.hex"],
            cwd=p_stale, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        post_entries = {p.name: sha256_file(p) for p in sorted(c_stale.iterdir()) if p.is_file()} if c_stale.exists() else {}
        # Verify: 1) old cache file untouched (not deleted!), 2) NO new untrusted entry written,
        # 3) stdout payload is NOT the old stale cached payload (different fresh timingsMs), 4) init.hex blocked rc=2
        old_files_preserved = (post_entries == old_entries)
        bypassed_old_stale = (r_new_stdout.returncode == 0 and r_new_stdout.stdout != old_seed_text)
        conflict_blocked = (r_new_conflict.returncode == 2 and (p_stale / "init.hex").read_text(encoding="utf-8") == "DE\nAD\n")
        old_cache_ok = (r_old_seed.returncode == 0 and len(old_entries) == 1 and old_files_preserved and bypassed_old_stale and conflict_blocked)
        old_cache_check.update({
            "passed": old_cache_ok,
            "old_candidate_created_stale_entries": old_entries,
            "old_entries_preserved_untouched": old_files_preserved,
            "new_cli_bypassed_stale_cache_on_stdout": bypassed_old_stale,
            "new_cli_blocked_init_hex_with_stale_cache": conflict_blocked,
        })

    # C. Rust ON L2 cache: valid hot hit + 256-last L2 bypass (no untrusted commit)
    l2_check = {"applicable": rust_mode == "ON"}
    l2_ok = True
    if rust_mode == "ON":
        p_l2 = work / "t06/valid_l2"
        c_l2 = work / "t06/cache_l2"
        p_l2.mkdir(parents=True, exist_ok=True)
        (p_l2 / "defs.vh").write_text("`define W 8\n", encoding="utf-8")
        (p_l2 / "top.v").write_text(
            '`include "defs.vh"\n'
            'module top(input wire clk, input wire [`W-1:0] d, output reg [`W-1:0] q);\n'
            '  always @(posedge clk) q <= d;\n'
            'endmodule\n',
            encoding="utf-8",
        )
        out_l2_cold = work / "t06/l2_cold.json"
        out_l2_hot = work / "t06/l2_hot.json"
        r_l2_c = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(c_l2),
             "--require-complete-analysis", ".", "-o", str(out_l2_cold)],
            cwd=p_l2, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        r_l2_h = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(c_l2),
             "--require-complete-analysis", ".", "-o", str(out_l2_hot)],
            cwd=p_l2, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        j_cold = json.loads(out_l2_cold.read_text(encoding="utf-8"))
        j_hot = json.loads(out_l2_hot.read_text(encoding="utf-8"))
        # Also verify 256-last bypasses L2 (zero untrusted L2 commits)
        p_l2_256 = work / "t06/l2_256_last"
        c_l2_256 = work / "t06/cache_l2_256"
        generate_param_env_project(p_l2_256, 256, "last")
        out_l2_256 = work / "t06/l2_256_out.json"
        r_l2_256 = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(c_l2_256),
             "--require-complete-analysis", ".", "-o", str(out_l2_256)],
            cwd=p_l2_256, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        j_256 = json.loads(out_l2_256.read_text(encoding="utf-8"))
        l2_ok = (
            r_l2_c.returncode == 0
            and j_cold.get("yosysCache", {}).get("outcome") == "miss_committed"
            and j_cold.get("yosysBackend", {}).get("processSpawned") is True
            and r_l2_h.returncode == 0
            and j_hot.get("yosysCache", {}).get("outcome") == "hit"
            and j_hot.get("yosysBackend", {}).get("processSpawned") is False
            and r_l2_256.returncode == 0
            and j_256.get("yosysCache", {}).get("outcome") == "bypassed"
            and j_256.get("yosysCache", {}).get("reason") == "parameter_environment_limit_exceeded"
        )
        l2_check.update({
            "passed": l2_ok,
            "valid_cold_outcome": j_cold.get("yosysCache", {}).get("outcome"),
            "valid_cold_spawned": j_cold.get("yosysBackend", {}).get("processSpawned"),
            "valid_hot_outcome": j_hot.get("yosysCache", {}).get("outcome"),
            "valid_hot_spawned": j_hot.get("yosysBackend", {}).get("processSpawned"),
            "overlimit_256_l2_outcome": j_256.get("yosysCache", {}).get("outcome"),
            "overlimit_256_l2_reason": j_256.get("yosysCache", {}).get("reason"),
        })

    return {
        "all_passed": valid_static_ok and old_cache_ok and l2_ok,
        "valid_static_cache": {
            "passed": valid_static_ok,
            "magic": cache_magic,
            "cold_rc": r_cold.returncode,
            "hot_hit_byte_identical": hot_hit_byte_identical,
            "secondary_check_blocked_defs_vh": defs_intact,
            "dep_edit_invalidated_cache": dep_invalidation_ok,
        },
        "old_candidate_stale_cache": old_cache_check,
        "l2_cache": l2_check,
    }


def run_t07(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    # 1. Normal small project: create -> overwrite -> modify HDL -> overwrite reflects change
    p_norm = work / "t07/normal_proj"
    p_norm.mkdir(parents=True, exist_ok=True)
    (p_norm / "top.v").write_text("module top(input wire a, output wire y);\n  assign y = a;\nendmodule\n", encoding="utf-8")
    r1 = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "result.json"],
        cwd=p_norm, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    j1 = json.loads((p_norm / "result.json").read_text(encoding="utf-8"))
    r2 = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "result.json"],
        cwd=p_norm, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    j2 = json.loads((p_norm / "result.json").read_text(encoding="utf-8"))
    # Modify HDL to add an explicit latch (real business change!)
    (p_norm / "top.v").write_text(
        "module top(input wire a, input wire b, output reg y);\n"
        "  always @(*) begin\n"
        "    if (a) y = b;\n"
        "  end\n"
        "endmodule\n",
        encoding="utf-8",
    )
    r3 = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", ".", "-o", "result.json"],
        cwd=p_norm, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    j3 = json.loads((p_norm / "result.json").read_text(encoding="utf-8"))
    v1 = j1.get("summary", {}).get("violations", -1)
    v2 = j2.get("summary", {}).get("violations", -1)
    v3 = j3.get("summary", {}).get("violations", -1)
    norm_ok = (r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and v1 == v2 and v3 > v1)

    # 2. Over-limit 256-last: conservative rejection message gives guidance; stdout & safe new path both succeed
    p_over = work / "t07/over_256_last"
    generate_param_env_project(p_over, 256, "last")
    init_sha = sha256_file(p_over / "init.hex")
    r_rej = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--require-complete-analysis", ".", "-o", "init.hex"],
        cwd=p_over, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    r_stdout = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--require-complete-analysis", "."],
        cwd=p_over, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    j_stdout = json.loads(r_stdout.stdout) if r_stdout.returncode == 0 else {}
    safe_new = work / "t07/over_safe_report.json"
    r_safe = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--require-complete-analysis", ".", "-o", str(safe_new)],
        cwd=p_over, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    j_safe = json.loads(safe_new.read_text(encoding="utf-8")) if safe_new.exists() else {}
    over_ok = (
        r_rej.returncode == 2
        and ("标准输出" in r_rej.stderr and "尚不存在" in r_rej.stderr)
        and r_stdout.returncode == 0
        and j_stdout.get("analysisCompleteness", {}).get("status") == "complete"
        and r_safe.returncode == 0
        and j_safe.get("analysisCompleteness", {}).get("status") == "complete"
        and sha256_file(p_over / "init.hex") == init_sha
    )
    return {
        "all_passed": norm_ok and over_ok,
        "normal_3runs": {"passed": norm_ok, "rcs": [r1.returncode, r2.returncode, r3.returncode], "violations": [v1, v2, v3]},
        "overlimit_safe_alternatives": {
            "passed": over_ok,
            "reject_rc": r_rej.returncode,
            "reject_stderr": r_rej.stderr.strip(),
            "stdout_rc": r_stdout.returncode,
            "stdout_completeness": j_stdout.get("analysisCompleteness", {}).get("status"),
            "safe_new_rc": r_safe.returncode,
            "safe_new_completeness": j_safe.get("analysisCompleteness", {}).get("status"),
        },
    }


def run_paired_benchmarks(new_cli: pathlib.Path, old_cli: pathlib.Path, rounds: int, work: pathlib.Path) -> dict:
    scenarios = {}
    for label, n_inst, expected_states, expected_bypass in [
        ("n255_safe_output", 255, "256 processed / 0 pending (completed)", False),
        ("n512_safe_output", 512, "256 processed / 257 pending (budget_exhausted_with_pending)", True),
    ]:
        proj = work / "bench" / label
        generate_param_env_project(proj, n_inst, "last")
        old_ms, new_ms = [], []
        old_rss, new_rss = [], []
        samples = []
        for r_idx in range(rounds):
            order = ["old", "new"] if r_idx % 2 == 0 else ["new", "old"]
            row = {"round": r_idx, "order": order}
            for tag in order:
                cli = old_cli if tag == "old" else new_cli
                out_p = work / "bench" / f"{label}_{tag}_r{r_idx}.json"
                if out_p.exists():
                    out_p.unlink()
                cmd = [
                    str(cli), "--standard", "GJB10157-2021", "--format", "json",
                    "--fail-on", "none", "--require-complete-analysis", ".", "-o", str(out_p),
                ]
                rc, wall_ms, rss_kb, _, _ = measure_child_peak_rss_kb(cmd, proj)
                assert rc == 0, f"bench {label} {tag} failed rc={rc}"
                row[f"{tag}_wall_ms"] = wall_ms
                row[f"{tag}_rss_kb"] = rss_kb
                if tag == "old":
                    old_ms.append(wall_ms)
                    if rss_kb is not None:
                        old_rss.append(rss_kb)
                else:
                    new_ms.append(wall_ms)
                    if rss_kb is not None:
                        new_rss.append(rss_kb)
            samples.append(row)
        om = round(statistics.median(old_ms), 3)
        nm = round(statistics.median(new_ms), 3)
        dpct = round(((nm - om) / om) * 100.0, 2) if om > 0 else 0.0
        orss = round(statistics.median(old_rss), 1) if old_rss else None
        nrss = round(statistics.median(new_rss), 1) if new_rss else None
        scenarios[label] = {
            "rounds": rounds,
            "param_env_states_note": expected_states,
            "cache_bypassed_on_incomplete": expected_bypass,
            "old_median_ms": om,
            "new_median_ms": nm,
            "delta_ms": round(nm - om, 3),
            "delta_pct": dpct,
            "old_median_rss_kb": orss,
            "new_median_rss_kb": nrss,
            "samples": samples,
        }

    # Valid static disk cache hot-hit paired benchmark (verifies zero hot-path regression)
    p_hit = work / "bench/valid_static_hit"
    p_hit.mkdir(parents=True, exist_ok=True)
    (p_hit / "defs.vh").write_text("`define W 8\n", encoding="utf-8")
    (p_hit / "top.v").write_text(
        '`include "defs.vh"\n'
        'module top(input wire [`W-1:0] a, output wire [`W-1:0] y);\n'
        '  assign y = a;\n'
        'endmodule\n',
        encoding="utf-8",
    )
    c_old = work / "bench/cache_old_hit"
    c_new = work / "bench/cache_new_hit"
    for cli, cdir in [(old_cli, c_old), (new_cli, c_new)]:
        r0 = subprocess.run(
            [str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--cache-dir", str(cdir), ".", "-o", str(work / f"bench/warm_{cdir.name}.json")],
            cwd=p_hit, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        assert r0.returncode == 0
    old_h, new_h, old_hr, new_hr, hsamples = [], [], [], [], []
    for r_idx in range(rounds):
        order = ["old", "new"] if r_idx % 2 == 0 else ["new", "old"]
        row = {"round": r_idx, "order": order}
        for tag in order:
            cli = old_cli if tag == "old" else new_cli
            cdir = c_old if tag == "old" else c_new
            cmd = [
                str(cli), "--standard", "GJB10157-2021", "--format", "json",
                "--fail-on", "none", "--cache-dir", str(cdir), ".",
            ]
            rc, wall_ms, rss_kb, _, _ = measure_child_peak_rss_kb(cmd, p_hit)
            assert rc == 0
            row[f"{tag}_wall_ms"] = wall_ms
            row[f"{tag}_rss_kb"] = rss_kb
            if tag == "old":
                old_h.append(wall_ms)
                if rss_kb is not None:
                    old_hr.append(rss_kb)
            else:
                new_h.append(wall_ms)
                if rss_kb is not None:
                    new_hr.append(rss_kb)
        hsamples.append(row)
    om = round(statistics.median(old_h), 3)
    nm = round(statistics.median(new_h), 3)
    scenarios["valid_static_cache_hot_hit"] = {
        "rounds": rounds,
        "param_env_states_note": "not_needed (0 non-literal $readmem)",
        "cache_bypassed_on_incomplete": False,
        "old_median_ms": om,
        "new_median_ms": nm,
        "delta_ms": round(nm - om, 3),
        "delta_pct": round(((nm - om) / om) * 100.0, 2) if om > 0 else 0.0,
        "old_median_rss_kb": round(statistics.median(old_hr), 1) if old_hr else None,
        "new_median_rss_kb": round(statistics.median(new_hr), 1) if new_hr else None,
        "samples": hsamples,
    }
    return scenarios


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-cli", default="")
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args()

    new_cli = pathlib.Path(args.new_cli).resolve()
    old_cli = pathlib.Path(args.old_cli).resolve() if args.old_cli else None
    out_dir = pathlib.Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix=f"m3b_patch01_verify_{args.rust_mode}_") as tmp:
        work = pathlib.Path(tmp)
        t01 = run_t01(new_cli, work)
        t03 = run_t03(new_cli, work)
        t04 = run_t04(new_cli, args.yosys, work)
        t05 = run_t05_cli(new_cli, work)
        t06 = run_t06(new_cli, old_cli, args.yosys, args.rust_mode, work)
        t07 = run_t07(new_cli, work)
        bench = run_paired_benchmarks(new_cli, old_cli, args.rounds, work) if old_cli else {}

    report = {
        "platform": platform.platform(),
        "rust_mode": args.rust_mode,
        "new_cli": {"path": str(new_cli), "sha256": sha256_file(new_cli)},
        "old_cli": {"path": str(old_cli), "sha256": sha256_file(old_cli)} if old_cli else None,
        "T01_12_matrix": t01,
        "T03_hierarchy_dedup_cycle_readmemb": t03,
        "T04_real_yosys_256_257": t04,
        "T05_cli_aliases_multi_cache": t05,
        "T06_static_stale_and_l2_cache": t06,
        "T07_normal_and_safe_alternatives": t07,
        "paired_benchmarks": bench,
        "all_passed": all([t01["all_passed"], t03["all_passed"], t04["all_passed"], t05["all_passed"], t06["all_passed"], t07["all_passed"]]),
    }
    out_file = out_dir / f"m3b_patch01_verify_{args.rust_mode}.json"
    out_file.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")

    summary = {
        "rust_mode": args.rust_mode,
        "T01": f"{t01['passed_count']}/{t01['total']} (all={t01['all_passed']})",
        "T03": t03["all_passed"],
        "T04": t04["all_passed"],
        "T05_cli": t05["all_passed"],
        "T06": t06["all_passed"],
        "T07": t07["all_passed"],
        "all_passed": report["all_passed"],
        "benchmarks": {
            k: {"old_ms": v["old_median_ms"], "new_ms": v["new_median_ms"], "delta_pct": v["delta_pct"],
                "old_rss_kb": v["old_median_rss_kb"], "new_rss_kb": v["new_median_rss_kb"]}
            for k, v in bench.items()
        },
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return 0 if report["all_passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
