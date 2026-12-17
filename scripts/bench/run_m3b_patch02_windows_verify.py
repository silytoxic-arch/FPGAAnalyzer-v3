#!/usr/bin/env python3
"""M3-B-PATCH-02 Cross-Platform Verification & Paired Benchmark Suite (macOS & Windows).

Covers Section 五:
- Pre-fix P0 repro on frozen M3-B-CLOSE (300fe95)
- T01: External `src/main.v` across 3 nested layouts (absent / unrelated / other_rom) x rel/abs x strict/default
- T02: Normal 3-run updates across 6 spellings + multi-level relative dir (verifying business result changes)
- T03: Chinese + space mixed dir, relative -I, nested include, shadowing, $readmemh/$readmemb,
       parameterized ROM, same-name different-content cwd vs src, and real Yosys missing/restored/conflict
       in explicitly recorded working directories (never mixing cwds!)
- T04: Hardlink, symlink, symlink+`..`, Windows Junction (mklink /J), case-alias, same-name diff-dir,
       multi-target last-item conflict
- T05: Static disk cache cold/hot/rel-vs-abs/dep-edit/unrelated-nested-edit/diff-cwd/old-candidate-300fe95-cache,
       plus Rust ON real Yosys L2 cold/hot/ROM-edit
- T08: Paired interleaved benchmarks (single-dir vs multi-dir, external rel vs abs, repeated output,
       static hot cache hit; auto-expands to 10 rounds if median delta >5% & >5ms or RSS >10%)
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
IS_WIN = platform.system() == "Windows"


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


def make_outer_rom_project(proj: pathlib.Path, nested_mode: str) -> None:
    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "src/init.hex").write_text("01\n02\n", encoding="utf-8")
    (proj / "src/main.v").write_text(
        'module top(input wire a, output wire [7:0] q);\n'
        '  reg [7:0] ram [0:1];\n'
        '  initial $readmemh("init.hex", ram);\n'
        '  assign q = ram[a];\n'
        'endmodule\n',
        encoding="utf-8",
    )
    if nested_mode == "unrelated":
        (proj / "src/src").mkdir(parents=True, exist_ok=True)
        (proj / "src/src/main.v").write_text("module other; endmodule\n", encoding="utf-8")
    elif nested_mode == "other_rom":
        (proj / "src/src").mkdir(parents=True, exist_ok=True)
        (proj / "src/src/other.hex").write_text("FF\nEE\n", encoding="utf-8")
        (proj / "src/src/main.v").write_text(
            'module other(input wire a, output wire [7:0] q);\n'
            '  reg [7:0] mem [0:1];\n'
            '  initial $readmemh("other.hex", mem);\n'
            '  assign q = mem[a];\n'
            'endmodule\n',
            encoding="utf-8",
        )


def measure_cmd(cmd: list[str], cwd: pathlib.Path) -> tuple[int, float, float | None, str, str]:
    if platform.system() == "Darwin":
        t0 = time.perf_counter()
        r = subprocess.run(["/usr/bin/time", "-l", *cmd], cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        rss_kb = None
        for line in r.stderr.splitlines():
            if "maximum resident set size" in line:
                tok = line.strip().split()[0]
                if tok.isdigit():
                    rss_kb = round(int(tok) / 1024.0, 1)
                    break
        return r.returncode, wall_ms, rss_kb, r.stdout, r.stderr
    elif IS_WIN:
        import ctypes
        from ctypes import wintypes

        class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
            _fields_ = [
                ("cb", wintypes.DWORD),
                ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t),
            ]

        t0 = time.perf_counter()
        p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out_b, err_b = p.communicate()
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        rss_kb = None
        try:
            pmc = PROCESS_MEMORY_COUNTERS()
            pmc.cb = ctypes.sizeof(PROCESS_MEMORY_COUNTERS)
            if ctypes.windll.psapi.GetProcessMemoryInfo(int(p._handle), ctypes.byref(pmc), pmc.cb):
                rss_kb = round(pmc.PeakWorkingSetSize / 1024.0, 1)
        except Exception:
            rss_kb = None
        return p.returncode, wall_ms, rss_kb, out_b.decode("utf-8", errors="replace"), err_b.decode("utf-8", errors="replace")
    else:
        t0 = time.perf_counter()
        r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        return r.returncode, round((time.perf_counter() - t0) * 1000.0, 3), None, r.stdout, r.stderr


def run_prefix_repro(old_cli: pathlib.Path, work: pathlib.Path) -> dict:
    p_rel = work / "prefix_repro/rel"
    make_outer_rom_project(p_rel, "unrelated")
    sha_before = sha256_file(p_rel / "src/init.hex")
    r_rel = subprocess.run(
        [str(old_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--require-complete-analysis", "src/main.v", "-o", "src/init.hex"],
        cwd=p_rel, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    sha_after = sha256_file(p_rel / "src/init.hex")
    return {
        "old_cli": str(old_cli),
        "p0_relative_rc": r_rel.returncode,
        "p0_relative_overwrote_init_hex": sha_before != sha_after,
        "reproduced_p0_on_old_300fe95": (r_rel.returncode == 0 and sha_before != sha_after),
    }


def run_t01(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    cases = {}
    all_ok = True
    for layout in ("absent", "unrelated", "other_rom"):
        for use_abs in (False, True):
            for strict in (True, False):
                cid = f"{layout}_{'abs' if use_abs else 'rel'}_{'strict' if strict else 'default'}"
                proj = work / "t01" / cid
                make_outer_rom_project(proj, layout)
                before = snapshot_dir(proj)
                inp = str(proj / "src/main.v") if use_abs else "src/main.v"
                cmd = [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
                if strict:
                    cmd.append("--require-complete-analysis")
                cmd += [inp, "-o", "src/init.hex"]
                r = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
                after = snapshot_dir(proj)
                changed = [k for k in set(before) | set(after) if before.get(k) != after.get(k)]
                exact_col = ("拒绝覆盖受保护文件" in r.stderr)
                no_fake_err = ("dep_scan_source_read_failed" not in r.stderr)
                ok = (r.returncode == 2 and len(changed) == 0 and exact_col and no_fake_err)
                if not ok:
                    all_ok = False
                cases[cid] = {
                    "passed": ok, "rc": r.returncode, "cwd": str(proj), "cmd": cmd,
                    "exact_collision": exact_col, "no_fake_read_fail": no_fake_err,
                    "init_sha_before": before["src/init.hex"]["sha256"],
                    "init_sha_after": after["src/init.hex"]["sha256"],
                    "dir_changed": changed, "stderr": r.stderr.strip(),
                }
    return {"all_passed": all_ok, "passed_count": sum(1 for v in cases.values() if v["passed"]), "total": len(cases), "cases": cases}


def run_t02(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    cases = {}
    all_ok = True
    baseline_vcount = None
    for tag, spec in [
        ("src", "src"), ("dot_src", "./src"), ("src_main_v", "src/main.v"),
        ("dot_src_main_v", "./src/main.v"), ("abs_dir", "ABS_DIR"), ("abs_file", "ABS_FILE"),
    ]:
        proj = work / "t02" / tag
        make_outer_rom_project(proj, "absent")
        arg = str(proj / "src") if spec == "ABS_DIR" else (str(proj / "src/main.v") if spec == "ABS_FILE" else spec)
        cmd = [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", arg, "-o", "result.json"]
        r1 = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        j1 = json.loads((proj / "result.json").read_text(encoding="utf-8")) if (proj / "result.json").exists() else {}
        r2 = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        j2 = json.loads((proj / "result.json").read_text(encoding="utf-8")) if (proj / "result.json").exists() else {}
        # Modify HDL to introduce an explicit R-7-1 latch
        (proj / "src/main.v").write_text(
            'module top(input wire a, input wire en, output reg [7:0] q);\n'
            '  reg [7:0] ram [0:1];\n'
            '  initial $readmemh("init.hex", ram);\n'
            '  always @(*) begin\n'
            '    if (en) q = ram[a];\n'
            '  end\n'
            'endmodule\n',
            encoding="utf-8",
        )
        r3 = subprocess.run(cmd, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        j3 = json.loads((proj / "result.json").read_text(encoding="utf-8")) if (proj / "result.json").exists() else {}
        v1 = j1.get("summary", {}).get("violations", -1)
        v2 = j2.get("summary", {}).get("violations", -1)
        v3 = j3.get("summary", {}).get("violations", -1)
        rules1 = sorted([v.get("ruleId", "") for v in j1.get("violations", [])])
        rules2 = sorted([v.get("ruleId", "") for v in j2.get("violations", [])])
        rules3 = sorted([v.get("ruleId", "") for v in j3.get("violations", [])])
        if baseline_vcount is None:
            baseline_vcount = rules1
        ok = (
            r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0
            and (proj / "result.json").exists() and not (proj / "src/result.json").exists()
            and rules1 == rules2 == baseline_vcount
            and "R-7-1" not in rules1 and "R-7-1" in rules3
        )
        if not ok:
            all_ok = False
        cases[tag] = {
            "passed": ok, "rcs": [r1.returncode, r2.returncode, r3.returncode],
            "violations": [v1, v2, v3], "r71_added_on_run3": ("R-7-1" in rules3 and "R-7-1" not in rules1),
            "result_in_invocation_cwd": (proj / "result.json").exists() and not (proj / "src/result.json").exists(),
        }

    # Multi-level relative dir a/b/c
    pm = work / "t02/multilevel"
    (pm / "a/b/c").mkdir(parents=True, exist_ok=True)
    (pm / "a/b/c/init.hex").write_text("01\n02\n", encoding="utf-8")
    (pm / "a/b/c/main.v").write_text(
        'module top(input wire a, output wire [7:0] q);\n'
        '  reg [7:0] ram [0:1];\n'
        '  initial $readmemh("init.hex", ram);\n'
        '  assign q = ram[a];\n'
        'endmodule\n',
        encoding="utf-8",
    )
    m1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "a/b/c", "-o", "result.json"],
                        cwd=pm, capture_output=True, text=True, encoding="utf-8", errors="replace")
    m2 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "a/b/c", "-o", "result.json"],
                        cwd=pm, capture_output=True, text=True, encoding="utf-8", errors="replace")
    mblk = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "a/b/c/main.v", "-o", "a/b/c/init.hex"],
                          cwd=pm, capture_output=True, text=True, encoding="utf-8", errors="replace")
    mok = (m1.returncode == 0 and m2.returncode == 0 and mblk.returncode == 2 and (pm / "a/b/c/init.hex").read_text(encoding="utf-8") == "01\n02\n")
    if not mok:
        all_ok = False
    cases["multilevel_a_b_c"] = {"passed": mok, "rcs": [m1.returncode, m2.returncode, mblk.returncode]}
    return {"all_passed": all_ok, "cases": cases}


def run_t03(new_cli: pathlib.Path, yosys_exe: str, work: pathlib.Path) -> dict:
    proj = work / "t03 中文 空格 工程"
    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "inc").mkdir(parents=True, exist_ok=True)
    (proj / "ext_res").mkdir(parents=True, exist_ok=True)
    # Same-name DIFFERENT-content resource in cwd vs src/
    (proj / "init.hex").write_text("AA\nBB\n", encoding="utf-8")
    (proj / "src/init.hex").write_text("01\n02\n", encoding="utf-8")
    (proj / "src/bits.bin").write_text("10101010\n01010101\n", encoding="utf-8")
    # Same-name shadowing header: cwd/hdr.vh shadows inc/hdr.vh!
    (proj / "hdr.vh").write_text('`define SHADOW_SRC 1\n`include "inner.vh"\n', encoding="utf-8")
    (proj / "inc/hdr.vh").write_text('`define SHADOW_SRC 2\n', encoding="utf-8")
    (proj / "inc/inner.vh").write_text('`define ROM_FILE "init.hex"\n', encoding="utf-8")
    (proj / "src/sub.v").write_text(
        '`include "hdr.vh"\n'
        'module sub #(parameter F = "default.hex") (input wire a, output wire [7:0] q);\n'
        '  reg [7:0] m1 [0:1];\n'
        '  reg [7:0] m2 [0:1];\n'
        '  initial $readmemh(F, m1);\n'
        '  initial $readmemb("bits.bin", m2);\n'
        '  assign q = m1[a] ^ m2[a];\n'
        'endmodule\n',
        encoding="utf-8",
    )
    (proj / "src/top.v").write_text(
        '`include "hdr.vh"\n'
        'module top(input wire a, output wire [7:0] q);\n'
        '  sub #(.F(`ROM_FILE)) u(a, q);\n'
        'endmodule\n',
        encoding="utf-8",
    )

    prot_checks = {}
    all_ok = True
    for target in ("init.hex", "src/init.hex", "src/bits.bin", "hdr.vh", "inc/inner.vh"):
        before_sha = sha256_file(proj / target)
        r = subprocess.run(
            [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "-I", "inc", "src", "-o", target],
            cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        after_sha = sha256_file(proj / target)
        ok = (r.returncode == 2 and before_sha == after_sha)
        if not ok:
            all_ok = False
        prot_checks[target] = {"passed": ok, "rc": r.returncode, "sha_unchanged": before_sha == after_sha}

    # Safe update works twice
    s1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                         "-I", "inc", "src", "-o", "result.json"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
    s2 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                         "-I", "inc", "src", "-o", "result.json"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
    safe_ok = (s1.returncode == 0 and s2.returncode == 0)
    if not safe_ok:
        all_ok = False

    # Real Yosys 3-step control in exact P0 layout (`src/main.v` + `src/init.hex` + nested `src/src/main.v`)
    # at single fixed invocation cwd=`py`: proves `src/init.hex` IS a real Yosys runtime dependency!
    py = work / "t03_yosys_ctrl"
    make_outer_rom_project(py, "unrelated")
    # Step 1: cwd = py, delete src/init.hex -> real Yosys MUST fail!
    (py / "src/init.hex").unlink()
    rep_miss = work / "t03_yosys_miss.json"
    rm = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache", "--require-complete-analysis",
         "src/main.v", "-o", str(rep_miss)],
        cwd=py, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    jm = json.loads(rep_miss.read_text(encoding="utf-8")) if rep_miss.exists() else {}
    # Step 2: cwd = py, restore src/init.hex -> real Yosys MUST succeed!
    (py / "src/init.hex").write_text("01\n02\n", encoding="utf-8")
    rep_ok = work / "t03_yosys_ok.json"
    ro = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache", "--require-complete-analysis",
         "src/main.v", "-o", str(rep_ok)],
        cwd=py, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    jo = json.loads(rep_ok.read_text(encoding="utf-8")) if rep_ok.exists() else {}
    # Step 3: cwd = py, conflict `-o src/init.hex` -> refused rc=2, src/init.hex intact!
    rc2 = subprocess.run(
        [str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--yosys", "--yosys-path", yosys_exe, "--no-yosys-cache", "--require-complete-analysis",
         "src/main.v", "-o", "src/init.hex"],
        cwd=py, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    yosys_ok = (
        rm.returncode == 3 and jm.get("yosysBackend", {}).get("state") == "failed"
        and ro.returncode == 0 and jo.get("yosysBackend", {}).get("state") == "succeeded"
        and rc2.returncode == 2
        and (py / "src/init.hex").read_text(encoding="utf-8") == "01\n02\n"
    )
    if not yosys_ok:
        all_ok = False
    return {
        "all_passed": all_ok,
        "chinese_space_protections": prot_checks,
        "safe_twice_ok": safe_ok,
        "yosys_3step_same_cwd": {
            "passed": yosys_ok, "recorded_cwd": str(py),
            "missing_rc": rm.returncode, "missing_state": jm.get("yosysBackend", {}).get("state"),
            "restored_rc": ro.returncode, "restored_state": jo.get("yosysBackend", {}).get("state"),
            "conflict_src_init_rc": rc2.returncode,
        },
    }


def run_t04(new_cli: pathlib.Path, work: pathlib.Path) -> dict:
    proj = work / "t04_aliases"
    make_outer_rom_project(proj, "unrelated")
    (proj / "other_dir").mkdir(parents=True, exist_ok=True)
    (proj / "other_dir/init.hex").write_text("99\n88\n", encoding="utf-8")
    (proj / "src/deep").mkdir(parents=True, exist_ok=True)
    init_sha = sha256_file(proj / "src/init.hex")

    checks = {}
    all_ok = True

    # Hardlink
    hl = proj / "hard_init.hex"
    try:
        os.link(proj / "src/init.hex", hl)
        r = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "src/main.v", "-o", "hard_init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        ok = (r.returncode == 2 and sha256_file(proj / "src/init.hex") == init_sha)
        if not ok:
            all_ok = False
        checks["hardlink"] = {"created": True, "passed": ok, "rc": r.returncode}
    except OSError as e:
        checks["hardlink"] = {"created": False, "error": str(e)}

    # File symlink
    sl = proj / "sym_init.hex"
    try:
        os.symlink(proj / "src/init.hex", sl)
        r = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "src/main.v", "-o", "sym_init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        ok = (r.returncode == 2 and sha256_file(proj / "src/init.hex") == init_sha and sl.is_symlink())
        if not ok:
            all_ok = False
        checks["symlink"] = {"created": True, "passed": ok, "rc": r.returncode}
    except OSError as e:
        checks["symlink"] = {"created": False, "reason": str(e)}

    # Directory symlink / Windows Junction + `..`
    # - On Windows, Win32 collapses `..` lexically before NTFS reparse points, so a Junction
    #   `junc_src -> src` tested via `junc_src/init.hex` and `junc_src/deep/../init.hex` genuinely
    #   resolves to `src/init.hex` under Win32+NTFS semantics!
    # - On POSIX, kernel evaluates symlink before `..`, so BOTH `link_src/deep/../init.hex` AND
    #   `link_deep/../init.hex` (where `link_deep -> src/deep`) resolve to `src/init.hex`!
    junc = proj / "junc_src"
    junc_created = False
    junc_kind = "none"
    if IS_WIN:
        rj = subprocess.run(["cmd", "/c", "mklink", "/J", str(junc), str(proj / "src")],
                            capture_output=True, text=True, encoding="utf-8", errors="replace")
        junc_created = (rj.returncode == 0 and junc.exists())
        junc_kind = "windows_junction"
    else:
        try:
            os.symlink(proj / "src", junc, target_is_directory=True)
            junc_created = True
            junc_kind = "posix_dir_symlink"
        except OSError:
            junc_created = False
    if junc_created:
        r1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                             "src/main.v", "-o", "junc_src/init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        r2 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                             "src/main.v", "-o", "junc_src/deep/../init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        ok = (r1.returncode == 2 and r2.returncode == 2 and sha256_file(proj / "src/init.hex") == init_sha)
        if not ok:
            all_ok = False
        checks["dir_link_dotdot"] = {
            "created": True, "kind": junc_kind, "passed": ok,
            "direct_rc": r1.returncode, "dotdot_rc": r2.returncode,
        }
    else:
        checks["dir_link_dotdot"] = {"created": False, "kind": junc_kind}

    if not IS_WIN:
        pdeep = proj / "link_deep"
        try:
            os.symlink(proj / "src/deep", pdeep, target_is_directory=True)
            rd = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                 "src/main.v", "-o", "link_deep/../init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
            okd = (rd.returncode == 2 and sha256_file(proj / "src/init.hex") == init_sha)
            if not okd:
                all_ok = False
            checks["posix_link_deep_dotdot"] = {"created": True, "passed": okd, "rc": rd.returncode}
        except OSError as e:
            checks["posix_link_deep_dotdot"] = {"created": False, "error": str(e)}

    # Case-insensitive alias check (macOS APFS & Windows NTFS are typically case-insensitive)
    case_probe = proj / "SRC/INIT.HEX"
    is_case_insensitive = case_probe.exists() and os.path.samefile(case_probe, proj / "src/init.hex")
    if is_case_insensitive:
        r = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                            "src/main.v", "-o", "SRC/INIT.HEX"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
        ok = (r.returncode == 2 and sha256_file(proj / "src/init.hex") == init_sha)
        if not ok:
            all_ok = False
        checks["case_alias"] = {"fs_case_insensitive": True, "passed": ok, "rc": r.returncode}
    else:
        checks["case_alias"] = {"fs_case_insensitive": False}

    # Same basename in different unrelated dir -> NOT falsely merged!
    r_diff = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                             "src/main.v", "-o", "other_dir/init.hex"], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
    ok_diff = (r_diff.returncode == 0 and sha256_file(proj / "src/init.hex") == init_sha)
    if not ok_diff:
        all_ok = False
    checks["same_basename_unrelated_dir"] = {"passed": ok_diff, "rc": r_diff.returncode}

    # Multi-target last-item conflict
    r_mul = subprocess.run([
        str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none", "src/main.v",
        "-o", "m1.json", "--export-hierarchy-xml", "m2.xml", "--export-ruleset", "src/init.hex"
    ], cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
    ok_mul = (r_mul.returncode == 2 and not (proj / "m1.json").exists() and not (proj / "m2.xml").exists()
              and sha256_file(proj / "src/init.hex") == init_sha)
    if not ok_mul:
        all_ok = False
    checks["multi_target_last_conflict"] = {"passed": ok_mul, "rc": r_mul.returncode}

    if junc_created and junc.exists():
        try:
            if IS_WIN:
                os.rmdir(junc)
            else:
                junc.unlink()
        except OSError:
            pass
    return {"all_passed": all_ok, "checks": checks}


def run_t05(new_cli: pathlib.Path, old_cli: pathlib.Path | None, yosys_exe: str, rust_mode: str, work: pathlib.Path) -> dict:
    cdir = work / "t05/shared_cache"
    pA = work / "t05/projA"
    pB = work / "t05/projB"
    make_outer_rom_project(pA, "unrelated")
    make_outer_rom_project(pB, "unrelated")
    (pB / "src/init.hex").write_text("09\n0A\n", encoding="utf-8")

    # Old candidate (300fe95) seed into same cache dir first to verify isolation!
    old_cache_info = {"tested": old_cli is not None}
    old_ok = True
    if old_cli is not None:
        r_old = subprocess.run(
            [str(old_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
             "--cache-dir", str(cdir), "src/main.v", "-o", "old_seed.json"],
            cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        old_entries = {p.name: sha256_file(p) for p in sorted(cdir.iterdir()) if p.is_file()} if cdir.exists() else {}
        old_seed_txt = (pA / "old_seed.json").read_text(encoding="utf-8") if (pA / "old_seed.json").exists() else ""
        old_cache_info["old_entries_before"] = old_entries
    else:
        old_entries = {}
        old_seed_txt = ""

    # Cold build with NEW cli in pA -> must NOT hit old 300fe95 entry, must preserve old files!
    rA1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--cache-dir", str(cdir), "src/main.v", "-o", "a1.json"],
                         cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    a1_txt = (pA / "a1.json").read_text(encoding="utf-8")
    # Hot hit in new process in pA (byte-identical proves real disk cache hit!)
    rA2 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--cache-dir", str(cdir), "src/main.v", "-o", "a2.json"],
                         cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    a2_txt = (pA / "a2.json").read_text(encoding="utf-8")
    hot_hit = (rA1.returncode == 0 and rA2.returncode == 0 and a1_txt == a2_txt)
    if old_cli is not None:
        old_preserved = all((cdir / k).exists() and sha256_file(cdir / k) == v for k, v in old_entries.items())
        did_not_hit_old = (a1_txt != old_seed_txt)
        old_ok = (r_old.returncode == 0 and old_preserved and did_not_hit_old)
        old_cache_info.update({"passed": old_ok, "old_preserved": old_preserved, "isolated_from_old": did_not_hit_old})

    # Post-hit conflict still refused!
    rA_blk = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                             "--cache-dir", str(cdir), "src/main.v", "-o", "src/init.hex"],
                            cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    post_hit_blocked = (rA_blk.returncode == 2 and (pA / "src/init.hex").read_text(encoding="utf-8") == "01\n02\n")

    # Unrelated nested file change does NOT invalidate pA cache
    (pA / "src/src/main.v").write_text("module other_changed; endmodule\n", encoding="utf-8")
    rA3 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--cache-dir", str(cdir), "src/main.v", "-o", "a3.json"],
                         cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    unrelated_still_hits = (rA3.returncode == 0 and (pA / "a3.json").read_text(encoding="utf-8") == a1_txt)

    # Relative -> absolute switch succeeds safely (recomputes cleanly, no crash/conflict)
    rA_abs = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                             "--cache-dir", str(cdir), str(pA / "src/main.v"), "-o", "a_abs.json"],
                            cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    rel_to_abs_ok = (rA_abs.returncode == 0)

    # Different working dir pB with identical relative `src/main.v` MUST NOT cross-hit pA!
    cnt_before_b = len([p for p in cdir.iterdir() if p.is_file()])
    rB1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--cache-dir", str(cdir), "src/main.v", "-o", "b1.json"],
                         cwd=pB, capture_output=True, text=True, encoding="utf-8", errors="replace")
    cnt_after_b = len([p for p in cdir.iterdir() if p.is_file()])
    no_cross_cwd = (rB1.returncode == 0 and cnt_after_b == cnt_before_b + 1)

    # Edit actual dependency src/init.hex in pA -> MUST invalidate!
    (pA / "src/init.hex").write_text("DE\nAD\n", encoding="utf-8")
    rA4 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                          "--cache-dir", str(cdir), "src/main.v", "-o", "a4.json"],
                         cwd=pA, capture_output=True, text=True, encoding="utf-8", errors="replace")
    cnt_after_edit = len([p for p in cdir.iterdir() if p.is_file()])
    dep_edit_invalidated = (rA4.returncode == 0 and cnt_after_edit == cnt_after_b + 1)

    # Rust ON: Real Yosys L2 cold -> hot -> ROM edit invalidation
    l2_info = {"applicable": rust_mode == "ON"}
    l2_ok = True
    if rust_mode == "ON":
        pl2 = work / "t05/l2_proj"
        cl2 = work / "t05/l2_cache"
        make_outer_rom_project(pl2, "unrelated")
        (pl2 / "init.hex").write_text("01\n02\n", encoding="utf-8")
        o1, o2, o3 = work / "t05/l2_1.json", work / "t05/l2_2.json", work / "t05/l2_3.json"
        rl1 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                              "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(cl2),
                              "--require-complete-analysis", "src/main.v", "-o", str(o1)],
                             cwd=pl2, capture_output=True, text=True, encoding="utf-8", errors="replace")
        rl2 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                              "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(cl2),
                              "--require-complete-analysis", "src/main.v", "-o", str(o2)],
                             cwd=pl2, capture_output=True, text=True, encoding="utf-8", errors="replace")
        (pl2 / "init.hex").write_text("FE\nED\n", encoding="utf-8")
        rl3 = subprocess.run([str(new_cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                              "--yosys", "--yosys-path", yosys_exe, "--yosys-cache-dir", str(cl2),
                              "--require-complete-analysis", "src/main.v", "-o", str(o3)],
                             cwd=pl2, capture_output=True, text=True, encoding="utf-8", errors="replace")
        j1 = json.loads(o1.read_text(encoding="utf-8"))
        j2 = json.loads(o2.read_text(encoding="utf-8"))
        j3 = json.loads(o3.read_text(encoding="utf-8"))
        l2_ok = (
            rl1.returncode == 0 and j1.get("yosysCache", {}).get("outcome") == "miss_committed" and j1.get("yosysBackend", {}).get("processSpawned") is True
            and rl2.returncode == 0 and j2.get("yosysCache", {}).get("outcome") == "hit" and j2.get("yosysBackend", {}).get("processSpawned") is False
            and rl3.returncode == 0 and j3.get("yosysCache", {}).get("outcome") == "stale_resynthesized_committed" and j3.get("yosysBackend", {}).get("processSpawned") is True
        )
        l2_info.update({
            "passed": l2_ok,
            "cold_outcome": j1.get("yosysCache", {}).get("outcome"),
            "hot_outcome": j2.get("yosysCache", {}).get("outcome"),
            "hot_spawned": j2.get("yosysBackend", {}).get("processSpawned"),
            "after_rom_edit_outcome": j3.get("yosysCache", {}).get("outcome"),
        })

    all_ok = all([hot_hit, old_ok, post_hit_blocked, unrelated_still_hits, rel_to_abs_ok, no_cross_cwd, dep_edit_invalidated, l2_ok])
    return {
        "all_passed": all_ok,
        "hot_hit_byte_identical": hot_hit,
        "old_candidate_300fe95_cache": old_cache_info,
        "post_hit_conflict_blocked": post_hit_blocked,
        "unrelated_nested_ignored": unrelated_still_hits,
        "rel_to_abs_ok": rel_to_abs_ok,
        "no_cross_cwd_hit": no_cross_cwd,
        "dep_edit_invalidated": dep_edit_invalidated,
        "yosys_l2": l2_info,
    }


def make_multidir_bench_project(root: pathlib.Path, n_dirs: int, files_per_dir: int) -> None:
    for d in range(n_dirs):
        sd = root / f"pkg/d{d:02d}"
        sd.mkdir(parents=True, exist_ok=True)
        (sd / f"rom_{d:02d}.hex").write_text("01\n02\n", encoding="utf-8")
        for f in range(files_per_dir):
            mod = f"m_{d:02d}_{f:02d}"
            rm = f'  reg [7:0] r [0:1];\n  initial $readmemh("rom_{d:02d}.hex", r);\n  assign q = r[a];\n' if f == 0 else "  assign q = {8{a}};\n"
            (sd / f"{mod}.v").write_text(
                f"module {mod}(input wire a, output wire [7:0] q);\n{rm}endmodule\n", encoding="utf-8"
            )


def run_t08_bench(new_cli: pathlib.Path, cmp_cli: pathlib.Path | None, rust_mode: str, base_rounds: int, work: pathlib.Path) -> dict:
    # Build single-dir (1 dir x 20 files) and multi-dir (10 dirs x 2 files = 20 files, 10 ROMs!)
    p_single = work / "t08/single"
    p_multi = work / "t08/multi"
    make_multidir_bench_project(p_single, 1, 20)
    make_multidir_bench_project(p_multi, 10, 2)

    scenarios_def = [
        ("multidir_external_rel_repeat", p_multi, "pkg", False),
        ("multidir_external_abs_repeat", p_multi, str(p_multi / "pkg"), False),
        ("singledir_external_rel_repeat", p_single, "pkg", False),
    ]
    if rust_mode == "ON":
        scenarios_def.append(("multidir_static_hot_cache", p_multi, "pkg", True))

    results = {}
    for name, proj, inp_arg, use_cache in scenarios_def:
        # Compare new_cli vs cmp_cli (or if cmp_cli is None, self-baseline on abs vs rel / new only)
        c_old = work / f"t08/cache_old_{name}"
        c_new = work / f"t08/cache_new_{name}"
        # Note: PATCH-01 hits P1 on existing files with relative dir inputs; use PATCH-01's valid
        # succeeding path (abs input for cache scenario, fresh per-scenario output file otherwise)
        # so we NEVER compare against an error exit!
        def cli_input_for(tag: str) -> str:
            if tag == "old" and use_cache and not os.path.isabs(inp_arg):
                return str(proj / inp_arg)
            return inp_arg

        # Warmup (not counted)
        for tag, cli, cdir in ([("old", cmp_cli, c_old)] if cmp_cli else []) + [("new", new_cli, c_new)]:
            out_w = proj / f"warm_{name}_{tag}.json"
            cmd_w = [str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
            if use_cache:
                cmd_w += ["--cache-dir", str(cdir)]
            cmd_w += [cli_input_for(tag), "-o", str(out_w)]
            rw = subprocess.run(cmd_w, cwd=proj, capture_output=True, text=True, encoding="utf-8", errors="replace")
            assert rw.returncode == 0, f"T08 warmup {name} {tag} failed rc={rw.returncode}: {rw.stderr}"
            if out_w.exists():
                out_w.unlink()

        def run_rounds(n_rounds: int):
            old_ms, new_ms, old_rss, new_rss, samples = [], [], [], [], []
            for r_idx in range(n_rounds):
                order = (["old", "new"] if r_idx % 2 == 0 else ["new", "old"]) if cmp_cli else ["new"]
                row = {"round": r_idx, "order": order}
                for tag in order:
                    cli = cmp_cli if tag == "old" else new_cli
                    cdir = c_old if tag == "old" else c_new
                    out_file = (proj / f"old_{name}_r{r_idx}.json") if tag == "old" else (proj / f"result_{name}.json")
                    if tag == "old" and out_file.exists():
                        out_file.unlink()
                    cmd = [str(cli), "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none"]
                    if use_cache:
                        cmd += ["--cache-dir", str(cdir)]
                    cmd += [cli_input_for(tag), "-o", str(out_file)]
                    rc, wms, rkb, _, _ = measure_cmd(cmd, proj)
                    assert rc == 0, f"T08 {name} {tag} r={r_idx} failed rc={rc}"
                    row[f"{tag}_wall_ms"] = wms
                    row[f"{tag}_rss_kb"] = rkb
                    if tag == "old":
                        old_ms.append(wms)
                        if rkb is not None:
                            old_rss.append(rkb)
                    else:
                        new_ms.append(wms)
                        if rkb is not None:
                            new_rss.append(rkb)
                samples.append(row)
            return old_ms, new_ms, old_rss, new_rss, samples

        old_ms, new_ms, old_rss, new_rss, samples = run_rounds(base_rounds)
        expanded = False
        if old_ms:
            om, nm = statistics.median(old_ms), statistics.median(new_ms)
            dpct = ((nm - om) / om) * 100.0 if om > 0 else 0.0
            orss_m = statistics.median(old_rss) if old_rss else 0.0
            nrss_m = statistics.median(new_rss) if new_rss else 0.0
            rss_pct = ((nrss_m - orss_m) / orss_m) * 100.0 if orss_m > 0 else 0.0
            if (dpct > 5.0 and (nm - om) > 5.0) or rss_pct > 10.0:
                expanded = True
                old_ms, new_ms, old_rss, new_rss, samples = run_rounds(10)

        nm = round(statistics.median(new_ms), 3)
        nrss_m = round(statistics.median(new_rss), 1) if new_rss else None
        rec = {
            "rounds": len(samples),
            "auto_expanded_to_10": expanded,
            "new_median_ms": nm,
            "new_median_rss_kb": nrss_m,
            "samples": samples,
        }
        if old_ms:
            om = round(statistics.median(old_ms), 3)
            orss_m = round(statistics.median(old_rss), 1) if old_rss else None
            rec.update({
                "old_median_ms": om,
                "delta_ms": round(nm - om, 3),
                "delta_pct": round(((nm - om) / om) * 100.0, 2) if om > 0 else 0.0,
                "old_median_rss_kb": orss_m,
                "rss_delta_pct": round(((nrss_m - orss_m) / orss_m) * 100.0, 2) if (orss_m and nrss_m) else None,
            })
        results[name] = rec
    return results


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--new-cli", required=True)
    ap.add_argument("--old-300fe95-cli", default="")
    ap.add_argument("--cmp-perf-cli", default="")
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args()

    new_cli = pathlib.Path(args.new_cli).resolve()
    old_300 = pathlib.Path(args.old_300fe95_cli).resolve() if args.old_300fe95_cli else None
    cmp_cli = pathlib.Path(args.cmp_perf_cli).resolve() if args.cmp_perf_cli else old_300
    out_dir = pathlib.Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix=f"m3b_patch02_verify_{args.rust_mode}_") as tmp:
        work = pathlib.Path(tmp)
        pre = run_prefix_repro(old_300, work) if old_300 else {"tested": False}
        t01 = run_t01(new_cli, work)
        t02 = run_t02(new_cli, work)
        t03 = run_t03(new_cli, args.yosys, work)
        t04 = run_t04(new_cli, work)
        t05 = run_t05(new_cli, old_300, args.yosys, args.rust_mode, work)
        t08 = run_t08_bench(new_cli, cmp_cli, args.rust_mode, args.rounds, work)

    all_ok = all([t01["all_passed"], t02["all_passed"], t03["all_passed"], t04["all_passed"], t05["all_passed"]])
    if old_300 and not pre.get("reproduced_p0_on_old_300fe95"):
        all_ok = False

    report = {
        "platform": platform.platform(),
        "rust_mode": args.rust_mode,
        "new_cli": {"path": str(new_cli), "sha256": sha256_file(new_cli)},
        "old_300fe95_cli": {"path": str(old_300), "sha256": sha256_file(old_300)} if old_300 else None,
        "prefix_repro_on_300fe95": pre,
        "T01_nested_same_name_rom": t01,
        "T02_spellings_and_3run_updates": t02,
        "T03_chinese_rel_I_shadow_yosys": t03,
        "T04_aliases_junction_multitarget": t04,
        "T05_static_and_l2_cache": t05,
        "T08_paired_benchmarks": t08,
        "all_passed": all_ok,
    }
    (out_dir / f"m3b_patch02_verify_{args.rust_mode}.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    summary = {
        "rust_mode": args.rust_mode,
        "prefix_p0_repro": pre.get("reproduced_p0_on_old_300fe95"),
        "T01": f"{t01['passed_count']}/{t01['total']} (all={t01['all_passed']})",
        "T02": t02["all_passed"],
        "T03": t03["all_passed"],
        "T04": t04["all_passed"],
        "T05": t05["all_passed"],
        "T08": {k: {sk: sv for sk, sv in v.items() if sk != "samples"} for k, v in t08.items()},
        "all_passed": all_ok,
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
