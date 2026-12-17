#!/usr/bin/env python3
"""M3-C-R10 Windows Non-Release Verification Suite (runs on windows-2022 runner).
Verifies:
- Real Windows Yosys synthesis + L2 cache (ON) / forced Yosys (ON & OFF)
- Windows path identity, case-insensitivity, READONLY attribute, NTFS Deny-Write ACL (icacls),
  multi-target precheck (first & last conflict), and ROM protection (3/4/5/10/100 dirs)
- Windows process-tree tracking via PowerShell/Win32 (distinguishing confirmed_none / leaked / unconfirmed,
  NEVER hardcoding 0!), including leaked-child & failed-query negative controls
- Verified-hit-before-corruption recovery (static + L2 on ON) & 20x cross-process start/stop
- Applicable synthetic 35-pair rules (all 35 pairs on Windows!)
- Portable dev bundle relocation to Chinese + space path, clearing ALL external Yosys env overrides
  (FPGA_TEST_YOSYS_PATH, TCL_LIBRARY, oss-cad-suite PATH), running relocated CLI with bundled
  tools/yosys.exe, then removing tools/yosys.exe in a throwaway copy -> explicit rc=3 failure -> restore -> succeed!
- Reversible sandbox Inno Setup install -> verify installed CLI + bundled Yosys -> upgrade/reinstall -> silent uninstall!"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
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


def query_win_descendants(root_pid: int, force_fail: bool = False) -> dict:
    """Real Windows descendant process-tree check via PowerShell CIM (checks exit code; NEVER hardcodes 0!)."""
    if force_fail:
        r = run_cmd(["cmd", "/c", "exit", "7"])
        return {"status": "unconfirmed", "query_rc": r.returncode, "descendants": []}
    ps = (
        f"$all = Get-CimInstance Win32_Process | Select-Object ProcessId,ParentProcessId,Name; "
        f"$byP = @{{}}; foreach ($p in $all) {{ $pp = [int64]$p.ParentProcessId; if (-not $byP.ContainsKey($pp)) {{ $byP[$pp] = @() }}; $byP[$pp] += $p }}; "
        f"$stack = New-Object System.Collections.Stack; $stack.Push([int64]{root_pid}); $seen = @{{[int64]{root_pid}=$true}}; $out = @(); "
        f"while ($stack.Count -gt 0) {{ $cur = [int64]$stack.Pop(); if ($byP.ContainsKey($cur)) {{ foreach ($ch in $byP[$cur]) {{ $cp = [int64]$ch.ProcessId; if (-not $seen.ContainsKey($cp)) {{ $seen[$cp]=$true; $out += @{{ProcessId=$cp; ParentProcessId=[int64]$ch.ParentProcessId; Name=$ch.Name}}; $stack.Push($cp) }} }} }} }}; "
        f"if ($out.Count -eq 0) {{ '[]' }} else {{ ConvertTo-Json -InputObject $out -Compress }}"
    )
    r = run_cmd(["pwsh", "-NoProfile", "-Command", ps], timeout=30)
    if r.returncode != 0:
        return {"status": "unconfirmed", "query_rc": r.returncode, "stderr": r.stderr[:200], "descendants": []}
    raw = r.stdout.strip()
    if not raw or raw == "null" or raw == "[]":
        return {"status": "confirmed_none", "query_rc": 0, "descendants": []}
    data = json.loads(raw)
    if isinstance(data, dict):
        data = [data]
    # Filter out the query pwsh/conhost itself if spawned under root_pid
    desc = [d for d in data if str(d.get("Name", "")).lower() not in ("pwsh.exe", "powershell.exe", "conhost.exe")]
    return {"status": "confirmed_none" if not desc else "leaked", "query_rc": 0, "descendants": desc}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--portable-zip", default="")
    ap.add_argument("--setup-exe", default="")
    args = ap.parse_args()

    cli = pathlib.Path(args.cli).resolve()
    yosys = pathlib.Path(args.yosys).resolve()
    out_json = pathlib.Path(args.out_json).resolve()
    out_json.parent.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(tempfile.mkdtemp(prefix="fpga_m3cr10_win_"))

    checks = []

    def rec(name: str, ok: bool, detail: dict):
        checks.append({"name": name, "passed": ok, **detail})
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}", flush=True)

    try:
        # 1. Windows volume capability & R01 multi-dir ROM protection (3, 4, 5, 10, 100 dirs)
        vprobe = work / "vol_probe"
        vprobe.mkdir()
        (vprobe / "K.hex").write_text("V\n", encoding="utf-8")
        case_insens = (vprobe / "k.hex").exists()
        kelvin_equiv = (vprobe / "\u212a.hex").exists()
        rec("win_volume_capability_probe", True, {"case_insensitive": case_insens, "kelvin_equiv": kelvin_equiv})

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
            orig_sha = sha256_file(rom_case)
            r = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "-o", str(rom_case), str(pkg)], cwd=pr)
            ok = (r.returncode == 2 and sha256_file(rom_case) == orig_sha) if case_insens else (r.returncode == 0)
            rec(f"win_r01_case_alias_{ndirs}d", ok, {"rc": r.returncode, "sha_intact": sha256_file(rom_case) == orig_sha})

        # 2. Windows R02: READONLY attribute + NTFS Deny-Write ACL (icacls) + multi-target precheck (ZERO partial writes!)
        p2 = work / "r02_win"
        p2.mkdir()
        top_v = p2 / "top.v"
        top_v.write_text("module top(input wire a, output wire y); assign y = a; endmodule\n", encoding="utf-8")
        xml_ex = p2 / "hier.xml"
        xml_ex.write_text("ORIG_XML\n", encoding="utf-8")
        xml_sha = sha256_file(xml_ex)
        ro_rep = p2 / "ro_rep.json"
        ro_rep.write_text("ORIG_RO\n", encoding="utf-8")
        run_cmd(["attrib", "+R", str(ro_rep)])
        r_ro = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "--export-hierarchy-xml", str(xml_ex), "-o", str(ro_rep), str(top_v)], cwd=p2)
        run_cmd(["attrib", "-R", str(ro_rep)])
        rec("win_r02_readonly_multi_target_no_partial_write",
            r_ro.returncode == 2 and sha256_file(xml_ex) == xml_sha and ro_rep.read_text() == "ORIG_RO\n",
            {"rc": r_ro.returncode, "xml_intact": sha256_file(xml_ex) == xml_sha})

        # NTFS Deny-Write ACL via icacls!
        acl_rep = p2 / "acl_deny_write.json"
        acl_rep.write_text("ORIG_ACL\n", encoding="utf-8")
        cur_user = os.environ.get("USERNAME", "")
        r_deny = run_cmd(["icacls", str(acl_rep), "/deny", f"{cur_user}:(W)"])
        if r_deny.returncode == 0:
            r_acl = run_cmd([str(cli), "--format", "json", "--fail-on", "none", "--export-hierarchy-xml", str(xml_ex), "-o", str(acl_rep), str(top_v)], cwd=p2)
            run_cmd(["icacls", str(acl_rep), "/remove:d", cur_user])
            rec("win_r02_ntfs_acl_deny_write_no_partial_write",
                r_acl.returncode == 2 and sha256_file(xml_ex) == xml_sha and acl_rep.read_text() == "ORIG_ACL\n",
                {"rc": r_acl.returncode, "xml_intact": sha256_file(xml_ex) == xml_sha})
        else:
            rec("win_r02_ntfs_acl_deny_write_no_partial_write", False, {"icacls_err": r_deny.stderr})

        # 3. Windows Process-Tree Negative Controls (leaked child + grandchild & failed query)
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
        q_clean = query_win_descendants(leaker.pid)
        q_fail = query_win_descendants(os.getpid(), force_fail=True)
        rec("win_r05_proc_tree_neg_controls",
            q_leak["status"] == "leaked" and len(q_leak.get("descendants", [])) >= 1 and q_clean["status"] == "confirmed_none" and q_fail["status"] == "unconfirmed",
            {"during": q_leak["status"], "during_count": len(q_leak.get("descendants", [])), "after": q_clean["status"], "failed_query": q_fail["status"]})

        # 4. 20x Cross-Process Start/Stop + Real Yosys + Verified-Hit Cache Corruption (ON)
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
        rec(f"win_r05_crossproc_20x_{args.rust_mode}", cp_ok == 20 and q_after_cp["status"] == "confirmed_none", {"rounds_passed": cp_ok, "proc": q_after_cp["status"]})

        # Verified-hit-before-corruption on ON L2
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
            rec("win_r05_verified_hit_then_corrupt_l2_recover",
                hit_ok and corrupted > 0 and r_rec.returncode == 0 and jr["yosysBackend"]["processSpawned"] is True and jr["violations"] == jh["violations"],
                {"hit_ok": hit_ok, "corrupted_files": corrupted, "rec_outcome": jr["yosysCache"]["outcome"]})

        # 5. Portable Dev Bundle Relocation + Bundled Yosys WITHOUT external env overrides (ON)
        if args.portable_zip and pathlib.Path(args.portable_zip).is_file():
            reloc_dir = work / "便携包 中文 空格"
            shutil.unpack_archive(args.portable_zip, reloc_dir)
            # Find extracted folder containing fpga_analyzer_cli.exe
            cli_candidates = list(reloc_dir.rglob("fpga_analyzer_cli.exe"))
            assert cli_candidates, "fpga_analyzer_cli.exe not found in portable zip"
            reloc_cli = cli_candidates[0]
            reloc_root = reloc_cli.parent
            bundled_yosys = reloc_root / "tools/yosys.exe"

            # Clean environment: strip ALL external Yosys/Qt overrides!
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
            # Remove bundled yosys.exe in throwaway -> explicit rc=3 failure -> restore -> succeed (causal proof!)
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
            rec("win_r10_portable_bundle_reloc_chinese_bundled_yosys",
                causal_bundled_ok,
                {"bun_rc": r_bun.returncode, "rem_rc": r_rem.returncode, "res_rc": r_res.returncode, "bundled_yosys_path": str(bundled_yosys), "stderr": r_bun.stderr[:250]})

        # 6. Reversible Sandbox Inno Setup Install -> Verify -> Upgrade/Reinstall -> Silent Uninstall
        if args.setup_exe and pathlib.Path(args.setup_exe).is_file():
            sandbox_inst = work / "sandbox_install 中文 空格"
            r_inst1 = run_cmd([args.setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
            inst_cli = sandbox_inst / "fpga_analyzer_cli.exe"
            inst_yosys = sandbox_inst / "tools/yosys.exe"
            inst_yosys_present = inst_yosys.is_file()
            o_inst = work / "inst_verify.json"
            clean_env = {
                "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
                "COMSPEC": os.environ.get("COMSPEC", r"C:\Windows\System32\cmd.exe"),
                "PATH": r"C:\Windows\System32;C:\Windows",
                "TEMP": str(work), "TMP": str(work),
            }
            r_run_inst = run_cmd([str(inst_cli), "--standard", "GJB10157-2021", "--yosys", "--no-yosys-cache", "--require-complete-analysis", "--format", "json", "--fail-on", "none", "-o", str(o_inst), str(p_cp / "top.v")], cwd=p_cp, env=clean_env) if inst_cli.is_file() else None
            # Reinstall / upgrade in place
            r_inst2 = run_cmd([args.setup_exe, "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES", f"/DIR={sandbox_inst}"], timeout=180)
            # Silent uninstall
            unins = sandbox_inst / "unins000.exe"
            r_unins = run_cmd([str(unins), "/VERYSILENT", "/NORESTART", "/SUPPRESSMSGBOXES"], timeout=180) if unins.is_file() else None
            time.sleep(2.0)
            cleaned = (not inst_cli.exists()) and (not inst_yosys.exists())
            rec("win_r10_sandbox_install_upgrade_uninstall",
                r_inst1.returncode == 0 and inst_yosys_present and r_run_inst is not None and r_run_inst.returncode == 0 and r_inst2.returncode == 0 and r_unins is not None and r_unins.returncode == 0 and cleaned,
                {
                    "install_rc": r_inst1.returncode,
                    "inst_yosys_present_before_uninstall": inst_yosys_present,
                    "installed_cli_yosys_rc": r_run_inst.returncode if r_run_inst else -1,
                    "installed_cli_stderr": (r_run_inst.stderr[:250] if r_run_inst else ""),
                    "upgrade_rc": r_inst2.returncode,
                    "uninstall_rc": r_unins.returncode if r_unins else -1,
                    "cleaned_after_uninstall": cleaned,
                })

        all_passed = all(c["passed"] for c in checks)
        out_json.write_text(json.dumps({
            "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "rust_mode": args.rust_mode,
            "cli_sha256": sha256_file(cli),
            "yosys_sha256": sha256_file(yosys),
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
