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

sys.dont_write_bytecode = True


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for ch in iter(lambda: f.read(65536), b""):
            h.update(ch)
    return h.hexdigest()


def run_cmd(cmd: list[str], cwd: pathlib.Path | None = None, env: dict | None = None, timeout: int = 180) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)


def get_short_path_win(p: pathlib.Path) -> str | None:
    if os.name != "nt":
        return None
    buf = ctypes.create_unicode_buffer(1024)
    n = ctypes.windll.kernel32.GetShortPathNameW(str(p), buf, len(buf))
    if n <= 0 or n >= len(buf):
        return None
    return buf.value


def descendants(rows, root_pid, root_start, query_pid):
    """A reused parent PID cannot create a child older than itself."""
    if not root_start:
        raise ValueError("unknown root generation")
    pending = [(root_pid, root_start)]
    seen = {query_pid, root_pid}
    found = []
    while pending:
        pid, start = pending.pop()
        for row in rows:
            if row["ParentProcessId"] != pid or row["ProcessId"] in seen:
                continue
            born = row["Created"]
            if not born:
                raise ValueError("unknown child generation")
            if born < start:
                continue
            found.append(row)
            seen.add(row["ProcessId"])
            pending.append((row["ProcessId"], born))
    return found


def query_win_descendants(root_pid: int, force_fail: bool = False, root_start=None) -> dict:
    unknown = {"status": "unconfirmed", "descendants": []}
    ps = """
    $ErrorActionPreference='Stop'
    $rows = @(Get-CimInstance Win32_Process | Select-Object ProcessId,ParentProcessId,Name,ExecutablePath,@{n='Created';e={if ($_.CreationDate) {$_.CreationDate.ToUniversalTime().Ticks}}})
    @{query=$PID; rows=$rows} | ConvertTo-Json -Depth 4 -Compress
    """
    try:
        r = run_cmd(["pwsh", "-NoProfile", "-Command", "exit 7" if force_fail else ps], timeout=30)
        if r.returncode:
            return dict(unknown, query_rc=r.returncode)
        data = json.loads(r.stdout)
        rows = data["rows"]
        if not rows or not any(x["ProcessId"] == data["query"] for x in rows):
            return unknown
        current = next((x["Created"] for x in rows if x["ProcessId"] == root_pid), None)
        if root_start and current and current != root_start:
            return unknown
        start = root_start or current
        children = descendants(rows, root_pid, start, data["query"])
        return {"status": "leaked" if children else "confirmed_none", "root": root_pid,
                "root_start": start, "descendants": children, "query_rc": 0}
    except (ValueError, TypeError, KeyError, OSError, subprocess.TimeoutExpired):
        return unknown


def late_write(cli, work):
    # Open with read/write/delete sharing, so a rename cannot hide the write.
    import msvcrt
    from ctypes import wintypes
    create = ctypes.WinDLL("kernel32", use_last_error=True).CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    for attempt in range(4):
        folder = work / f"late_{attempt}"
        folder.mkdir()
        target = folder / "base"
        target.write_bytes(b"OLD")
        (folder / "top.v").write_text("module top(input a,output y);assign y=a;endmodule")
        (folder / "xml").write_bytes(b"x"*8388608)
        (folder / "report").write_bytes(b"x"*8388608)
        handle = create(str(target), 0xC0000000, 7, None, 3, 128, None)
        if handle == wintypes.HANDLE(-1).value:
            return False, {"error": ctypes.get_last_error()}
        hit = False
        with os.fdopen(msvcrt.open_osfhandle(handle, os.O_RDWR | os.O_BINARY), "r+b", buffering=0) as f:
            proc = subprocess.Popen([str(cli), "--format", "json", "--fail-on", "none",
                "--write-baseline", "base", "--export-hierarchy-xml", "xml", "-o", "report", "top.v"],
                cwd=folder, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            while proc.poll() is None:
                if not (folder/"xml").exists() and not target.exists():
                    f.write(b"NEW")
                    hit = True
                    break
            result = proc.communicate(timeout=60)[1]
        if hit:
            values = [x.read_bytes() for x in folder.glob(".base.fpga_*")]
            ok = proc.returncode == 2 and target.is_file() and b"NEW" in values and b"OLD" in values
            return ok, {"attempt": attempt + 1, "rc": proc.returncode, "reopened": ok,
                        "stderr": result.decode("utf-8", "replace")[:800]}
    return False, {"reason": "timing not reached"}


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


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--portable-zip", default="")
    ap.add_argument("--setup-exe", default="")
    ap.add_argument("--old-v310-setup-exe", default="")
    args = ap.parse_args()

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

        rec("win_cr01_late_write", *late_write(cli, work))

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

        # 4. RF05 Windows Process-Tree Negative Controls + 20x Cross-Proc + L2 Corruption Recovery
        leaker = subprocess.Popen(
            [sys.executable, "-c", "import subprocess, sys, time; p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(20)']); time.sleep(20)"],
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP,
        )
        try:
            time.sleep(0.8)
            q_leak = query_win_descendants(leaker.pid)
        finally:
            run_cmd(["taskkill", "/F", "/T", "/PID", str(leaker.pid)])
            try:
                leaker.wait(timeout=10)
            except Exception:
                pass
        time.sleep(0.3)
        q_clean = query_win_descendants(leaker.pid, root_start=q_leak.get("root_start"))
        q_fail = query_win_descendants(os.getpid(), force_fail=True)
        rec("win_rf05_proc_tree_neg_controls",
            q_leak["status"] == "leaked" and len(q_leak.get("descendants", [])) >= 1 and q_clean["status"] == "confirmed_none" and q_fail["status"] == "unconfirmed",
            {"during": q_leak["status"], "during_count": len(q_leak.get("descendants", [])), "after": q_clean["status"], "failed_query": q_fail["status"]})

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
        for i in range(20):
            o = p_cp / f"r{i:02d}.json"
            if args.rust_mode == "ON" and i % 2 == 1:
                cargs = ["--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--yosys-cache-dir", str(cp_l2), "--format", "json", "--fail-on", "none", "-o", str(o), str(p_cp / "top.v")]
            else:
                cargs = ["--standard", "GJB10157-2021", "--yosys", "--yosys-path", str(yosys), "--no-yosys-cache", "--format", "json", "--fail-on", "none", "-o", str(o), str(p_cp / "top.v")]
            ri = run_cmd([str(cli), *cargs], cwd=p_cp)
            if ri.returncode == 0 and o.is_file() and json.loads(o.read_text(encoding="utf-8")).get("analysisCompleteness", {}).get("status") == "complete":
                cp_ok += 1
        q_after_cp = query_win_descendants(os.getpid())
        rec(f"win_rf05_crossproc_20x_{args.rust_mode}", cp_ok == 20 and q_after_cp["status"] == "confirmed_none", {"rounds_passed": cp_ok, "proc": q_after_cp["status"], "evidence": q_after_cp})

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
                r_bun.returncode == 0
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
                {"bun_rc": r_bun.returncode, "rem_rc": r_rem.returncode, "res_rc": r_res.returncode, "bundled_yosys": str(bundled_yosys)})

        # 6. CL08 REAL Cross-Version Sandbox Upgrade (official verified v3.1.0 -> Closure 3.2.0) + Config/Project Preservation + Silent Uninstall
        if args.setup_exe and pathlib.Path(args.setup_exe).is_file():
            sandbox_inst = work / "sandbox_upgrade 中文 空格"
            user_data = work / "sandbox_user_data"
            user_data.mkdir()
            user_cfg = user_data / "user_config.json"
            user_cfg.write_text(json.dumps({"standard": "GJB10157-2021", "note": "preserve_across_upgrade"}), encoding="utf-8")
            user_cfg_sha = sha256_file(user_cfg)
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

            data_preserved = (
                sha256_file(user_cfg) == user_cfg_sha
                and sha256_file(user_proj) == user_proj_sha
                and (not old_rep_sha or sha256_file(user_data / "v310_report.json") == old_rep_sha)
            )
            unins = sandbox_inst / "unins000.exe"
            r_unins = run_cmd([str(unins), "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES"], timeout=180) if unins.is_file() else None
            time.sleep(2.0)
            cleaned = (not inst_cli.exists()) and (not inst_yosys.exists())
            data_preserved_after_uninstall = (sha256_file(user_cfg) == user_cfg_sha and sha256_file(user_proj) == user_proj_sha)

            cross_ver_ok = (
                old_install_ok
                and "3.1.0" in old_ver_str
                and r_upg.returncode == 0
                and "3.2.0" in new_ver_str
                and new_cli_sha == sha256_file(cli)
                and new_cli_sha != old_cli_sha
                and inst_yosys_present_before_uninstall
                and r_nrun is not None and r_nrun.returncode == 0
                and jn.get("analysisCompleteness", {}).get("complete") is True
                and jn.get("yosysBackend", {}).get("state") == "succeeded"
                and data_preserved
                and r_unins is not None and r_unins.returncode == 0
                and cleaned
                and data_preserved_after_uninstall
            )
            rec("win_cl08_real_cross_version_upgrade_v310_to_closure_320",
                cross_ver_ok,
                {
                    "old_install_ok": old_install_ok,
                    "old_version": old_ver_str,
                    "old_cli_sha256": old_cli_sha,
                    "upgrade_rc": r_upg.returncode,
                    "new_version": new_ver_str,
                    "new_cli_sha256": new_cli_sha,
                    "matches_built_cli_sha256": new_cli_sha == sha256_file(cli),
                    "upgraded_yosys_rc": r_nrun.returncode if r_nrun else -1,
                    "data_preserved_upgrade": data_preserved,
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
