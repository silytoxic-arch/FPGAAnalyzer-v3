#!/usr/bin/env python3
"""M5-PREP Native Window, DPI/Scaling, Export Content, and Close/Restart Verification Harness.

Strictly separates 4 non-interchangeable categories:
  1. real_candidate_app_native_session:
       Launches the REAL built candidate GUI executable (fpga_analyzer / fpga_analyzer.exe)
       with FPGA_ANALYZER_SETTINGS_DIR=<disposable_dir> so user preferences/registry are NEVER touched.
       Explicitly reports real OS desktop input capability (macOS external OS input requires forbidden
       Accessibility permission -> UNVERIFIED; Windows checks SessionId, WinSta0, WSF_VISIBLE, Default,
       and real SendInput -> service/non-interactive session NEVER counts as interactive pass).
  2. test_driver_qt_synthetic_events_on_native_qpa (real_native_system_dpi):
       In-process Qt synthetic events (QCoreApplication::sendEvent) on real native cocoa/windows QPA
       with NO QT_SCALE_FACTOR override. Explicitly labeled as in-process Qt synthetic events, NEVER
       masqueraded as external OS desktop input to the candidate binary.
  3. qt_forced_scaling:
       Native QPA + QT_SCALE_FACTOR=1.5 — NEVER substitutes for real system DPI.
  4. offscreen:
       QT_QPA_PLATFORM=offscreen — NEVER substitutes for native window.

Also runs a pre-window isolation guard negative control (--test-guard-refusal) proving that if
settings resolution points outside the disposable directory, the driver refuses with rc=4 BEFORE
creating MainWindow. Never screenshots the user's desktop, never operates other apps, never
modifies user system settings or requests extra OS permissions.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile

sys.dont_write_bytecode = True


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for ch in iter(lambda: f.read(65536), b""):
            h.update(ch)
    return h.hexdigest()


def is_pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        k32.OpenProcess.restype = wintypes.HANDLE
        k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        k32.GetExitCodeProcess.restype = wintypes.BOOL
        k32.CloseHandle.argtypes = [wintypes.HANDLE]
        k32.CloseHandle.restype = wintypes.BOOL
        h = k32.OpenProcess(0x1000, False, pid)
        if not h:
            return False
        try:
            ec = wintypes.DWORD(0)
            return bool(k32.GetExitCodeProcess(h, ctypes.byref(ec)) and int(ec.value) == 259)
        finally:
            k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def verify_exports(export_dir: pathlib.Path, expected_rule_ids: set[str]) -> dict:
    """Independently verify exported DOCX, HTML, SARIF, and CSV files by content, schema, and SHA-256."""
    results = {}

    docx_p = export_dir / "m5_gui_checked.docx"
    docx_ok = False
    docx_info: dict = {"exists": docx_p.is_file()}
    if docx_p.is_file():
        raw = docx_p.read_bytes()
        docx_info["size_bytes"] = len(raw)
        docx_info["sha256"] = hashlib.sha256(raw).hexdigest()
        docx_info["pk_zip_magic"] = raw.startswith(b"PK\x03\x04")
        try:
            with zipfile.ZipFile(docx_p, "r") as zf:
                names = zf.namelist()
                doc_xml = zf.read("word/document.xml").decode("utf-8", errors="replace") if "word/document.xml" in names else ""
                found_ids = sorted(set(re.findall(r"[RA]-[0-9]+-[0-9]+", doc_xml)))
                docx_info["has_document_xml"] = "word/document.xml" in names
                docx_info["found_rule_ids"] = found_ids
                docx_ok = bool(docx_info["pk_zip_magic"] and docx_info["has_document_xml"] and expected_rule_ids.issubset(set(found_ids)))
        except Exception as exc:
            docx_info["error"] = str(exc)
    docx_info["passed"] = docx_ok
    results["docx"] = docx_info

    html_p = export_dir / "m5_gui_report.html"
    html_ok = False
    html_info: dict = {"exists": html_p.is_file()}
    if html_p.is_file():
        txt = html_p.read_text(encoding="utf-8", errors="replace")
        found_ids = sorted(set(re.findall(r"[RA]-[0-9]+-[0-9]+", txt)))
        html_info["size_bytes"] = html_p.stat().st_size
        html_info["sha256"] = sha256_file(html_p)
        html_info["has_html_tags"] = ("<html" in txt.lower() and "</html>" in txt.lower())
        html_info["found_rule_ids"] = found_ids
        html_ok = bool(html_info["has_html_tags"] and expected_rule_ids.issubset(set(found_ids)))
    html_info["passed"] = html_ok
    results["html"] = html_info

    sarif_p = export_dir / "m5_gui_report.sarif"
    sarif_ok = False
    sarif_info: dict = {"exists": sarif_p.is_file()}
    if sarif_p.is_file():
        sarif_info["size_bytes"] = sarif_p.stat().st_size
        sarif_info["sha256"] = sha256_file(sarif_p)
        try:
            obj = json.loads(sarif_p.read_text(encoding="utf-8"))
            runs = obj.get("runs", []) if isinstance(obj, dict) else []
            res_list = runs[0].get("results", []) if runs and isinstance(runs[0], dict) else []
            sarif_ids = sorted(set(str(r.get("ruleId", "")) for r in res_list if isinstance(r, dict)))
            sarif_info["sarif_version"] = obj.get("version")
            sarif_info["results_count"] = len(res_list)
            sarif_info["found_rule_ids"] = sarif_ids
            matched = all(any(sid == eid or sid.endswith("." + eid) for sid in sarif_ids) for eid in expected_rule_ids)
            sarif_ok = bool(obj.get("version") == "2.1.0" and len(res_list) > 0 and matched)
        except Exception as exc:
            sarif_info["error"] = str(exc)
    sarif_info["passed"] = sarif_ok
    results["sarif"] = sarif_info

    csv_p = export_dir / "m5_gui_stats.csv"
    csv_ok = False
    csv_info: dict = {"exists": csv_p.is_file()}
    if csv_p.is_file():
        txt = csv_p.read_text(encoding="utf-8-sig", errors="replace")
        lines = [ln for ln in txt.splitlines() if ln.strip()]
        csv_info["size_bytes"] = csv_p.stat().st_size
        csv_info["sha256"] = sha256_file(csv_p)
        csv_info["line_count"] = len(lines)
        csv_info["contains_demo_v"] = ("demo.v" in txt)
        csv_info["contains_write_ctrl_v"] = ("write_ctrl.v" in txt)
        csv_ok = bool(len(lines) >= 3 and csv_info["contains_demo_v"] and csv_info["contains_write_ctrl_v"])
    csv_info["passed"] = csv_ok
    results["csv"] = csv_info

    results["all_exports_verified"] = all(results[k]["passed"] for k in ("docx", "html", "sarif", "csv"))
    return results


def macos_pref_snapshot() -> dict | None:
    if sys.platform != "darwin":
        return None
    p = pathlib.Path.home() / "Library/Preferences/com.fpgaanalyzer.FPGAHDLStaticAnalyzer.plist"
    if not p.exists():
        return {"exists": False}
    st = p.stat()
    return {"exists": True, "size": st.st_size, "mtime_ns": st.st_mtime_ns, "sha256": sha256_file(p)}


def macos_session_snapshot() -> dict | None:
    if sys.platform != "darwin":
        return None
    p = subprocess.run(["launchctl", "managername"], capture_output=True, text=True, timeout=5)
    return {
        "uid": os.getuid(),
        "launchctl_managername": p.stdout.strip(),
        "is_aqua_desktop_session": (p.stdout.strip() == "Aqua"),
    }


def run_pre_window_guard_negative_control(driver: pathlib.Path, proj_dir: pathlib.Path, work_root: pathlib.Path) -> dict:
    """Negative control: without isolation override, driver MUST refuse with rc=4 BEFORE creating MainWindow."""
    gdir = work_root / "guard_refusal_neg_control"
    cfg_dir = gdir / "disposable_cfg"
    exp_dir = gdir / "exports"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    exp_dir.mkdir(parents=True, exist_ok=True)
    out_j = gdir / "refusal.json"

    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env.pop("FPGA_ANALYZER_SETTINGS_DIR", None)
    p = subprocess.run(
        [str(driver), "--phase", "session1", "--regime", "offscreen",
         "--project-dir", str(proj_dir), "--config-dir", str(cfg_dir),
         "--export-dir", str(exp_dir), "--out-json", str(out_j), "--test-guard-refusal"],
        env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
    )
    data = json.loads(out_j.read_text(encoding="utf-8")) if out_j.is_file() else {}
    passed = (
        p.returncode == 4
        and data.get("refused_before_window_creation") is True
        and data.get("pre_window_isolation_guard_passed") is False
    )
    return {
        "control": "neg_pre_window_guard_refuses_non_isolated_settings",
        "rc": p.returncode,
        "passed": passed,
        "detail": data,
        "stderr": p.stderr.strip()[:240],
    }


def run_real_candidate_app_check(candidate_gui: pathlib.Path, proj_dir: pathlib.Path, work_root: pathlib.Path, native_qpa: str) -> dict:
    """Launch the REAL candidate GUI binary (fpga_analyzer / fpga_analyzer.exe) with strictly isolated
    FPGA_ANALYZER_SETTINGS_DIR on native QPA; verify isolated .ini creation, native alive state, clean exit,
    and honestly report real OS external desktop input status without faking or requesting permissions."""
    cdir = work_root / "real_candidate_app"
    cfg_dir = cdir / "isolated_settings"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    expected_ini = cfg_dir / "FPGAHDLStaticAnalyzer.ini"

    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = native_qpa
    env["FPGA_ANALYZER_SETTINGS_DIR"] = str(cfg_dir)
    env.pop("QT_SCALE_FACTOR", None)

    proc = subprocess.Popen(
        [str(candidate_gui), str(proj_dir)],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
    )
    cand_pid = proc.pid
    alive_after_2s = False
    ini_created = False
    t0 = time.monotonic()
    while time.monotonic() - t0 < 4.0:
        if expected_ini.is_file() and expected_ini.stat().st_size > 0:
            ini_created = True
        if time.monotonic() - t0 >= 2.2:
            alive_after_2s = (proc.poll() is None)
            if ini_created:
                break
        time.sleep(0.15)
    premature_rc = proc.poll()
    if premature_rc is None:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
    time.sleep(0.3)
    exited_cleanly = not is_pid_alive(cand_pid)
    ini_sha = sha256_file(expected_ini) if expected_ini.is_file() else ""

    if sys.platform == "darwin":
        ext_input_status = "unverified_requires_macos_accessibility_permission_forbidden_by_policy"
    elif os.name == "nt":
        ext_input_status = "see_win32_session_probe_service_session_cannot_claim_interactive_pass"
    else:
        ext_input_status = "unverified"

    return {
        "candidate_binary_name": candidate_gui.name,
        "candidate_binary_sha256": sha256_file(candidate_gui),
        "requested_qpa": native_qpa,
        "pid": cand_pid,
        "alive_after_2s": alive_after_2s,
        "premature_rc": premature_rc,
        "isolated_settings_ini_created": ini_created,
        "isolated_settings_ini_path": str(expected_ini),
        "isolated_settings_ini_sha256": ini_sha,
        "exited_cleanly_no_lingering_pid": exited_cleanly,
        "launch_and_isolation_passed": bool(alive_after_2s and ini_created and exited_cleanly),
        "real_os_external_desktop_input_status": ext_input_status,
    }


def run_regime(
    driver: pathlib.Path,
    regime: str,
    qpa: str,
    scale_factor: str | None,
    proj_dir: pathlib.Path,
    work_root: pathlib.Path,
    expected_rule_ids: set[str],
    run_restart: bool,
) -> dict:
    rdir = work_root / regime
    cfg_dir = rdir / "isolated_config"
    exp_dir = rdir / "exports"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    exp_dir.mkdir(parents=True, exist_ok=True)

    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = qpa
    env["FPGA_ANALYZER_SETTINGS_DIR"] = str(cfg_dir)
    if scale_factor is not None:
        env["QT_SCALE_FACTOR"] = scale_factor
    else:
        env.pop("QT_SCALE_FACTOR", None)
    env.pop("QT_SCREEN_SCALE_FACTORS", None)
    env["PYTHONUTF8"] = "1"

    s1_json = rdir / "session1.json"
    t0 = time.monotonic()
    p1 = subprocess.run(
        [str(driver), "--phase", "session1", "--regime", regime,
         "--project-dir", str(proj_dir), "--config-dir", str(cfg_dir),
         "--export-dir", str(exp_dir), "--out-json", str(s1_json)],
        env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
    )
    s1_wall_ms = round((time.monotonic() - t0) * 1000.0, 2)
    s1_data = json.loads(s1_json.read_text(encoding="utf-8")) if s1_json.is_file() else {}
    s1_pid = int(s1_data.get("pid", 0)) if isinstance(s1_data, dict) else 0
    time.sleep(0.3)
    s1_exited_cleanly = (not is_pid_alive(s1_pid)) if s1_pid > 0 else True
    exports_check = verify_exports(exp_dir, expected_rule_ids)

    restart_block = None
    if run_restart:
        s2_json = rdir / "restart.json"
        t1 = time.monotonic()
        p2 = subprocess.run(
            [str(driver), "--phase", "restart", "--regime", regime,
             "--project-dir", str(proj_dir), "--config-dir", str(cfg_dir),
             "--export-dir", str(exp_dir), "--out-json", str(s2_json)],
            env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
        )
        s2_wall_ms = round((time.monotonic() - t1) * 1000.0, 2)
        s2_data = json.loads(s2_json.read_text(encoding="utf-8")) if s2_json.is_file() else {}
        s2_pid = int(s2_data.get("pid", 0)) if isinstance(s2_data, dict) else 0
        time.sleep(0.3)
        s2_exited_cleanly = (not is_pid_alive(s2_pid)) if s2_pid > 0 else True
        restart_block = {
            "rc": p2.returncode,
            "wall_ms": s2_wall_ms,
            "stdout": p2.stdout.strip()[:400],
            "stderr": p2.stderr.strip()[:400],
            "pid_distinct_from_session1": (s2_pid > 0 and s2_pid != s1_pid),
            "exited_cleanly_no_lingering_pid": s2_exited_cleanly,
            "report": s2_data,
        }

    base_ok = (
        p1.returncode == 0
        and s1_data.get("pre_window_isolation_guard_passed") is True
        and s1_data.get("all_actions_passed") is True
        and s1_exited_cleanly
        and exports_check["all_exports_verified"]
        and (not run_restart or (
            restart_block is not None
            and restart_block["rc"] == 0
            and restart_block["report"].get("pre_window_isolation_guard_passed") is True
            and restart_block["report"].get("all_actions_passed") is True
            and restart_block["pid_distinct_from_session1"]
            and restart_block["exited_cleanly_no_lingering_pid"]
        ))
    )

    if regime == "real_native_system_dpi":
        if sys.platform == "darwin":
            ms = macos_session_snapshot() or {}
            qpa_ok = (s1_data.get("qpa_platform_name") == "cocoa")
            exposed_ok = (s1_data.get("window_identity", {}).get("is_exposed") is True)
            driver_status = (
                "passed_test_driver_qt_synthetic_events_on_native_cocoa_aqua"
                if (base_ok and ms.get("is_aqua_desktop_session") and qpa_ok and exposed_ok)
                else "failed_test_driver_native_cocoa"
            )
            os_input_status = "unverified_external_os_input_requires_macos_accessibility_permission"
        elif os.name == "nt":
            wp = s1_data.get("win32_session_probe", {}) or {}
            driver_status = (
                "passed_test_driver_qt_synthetic_events_on_native_windows_qpa"
                if (base_ok and s1_data.get("qpa_platform_name") == "windows")
                else "failed_test_driver_native_windows_qpa"
            )
            os_input_status = (
                "verified_windows_interactive_desktop_sendinput"
                if (wp.get("session_supports_real_desktop_input") is True and base_ok)
                else "unverified_windows_service_or_noninteractive_session"
            )
        else:
            driver_status = "passed" if base_ok else "failed"
            os_input_status = "unverified"
    elif regime == "qt_forced_scaling":
        driver_status = "passed_qt_forced_scaling_not_real_system_dpi" if base_ok else "failed_qt_forced_scaling"
        os_input_status = "not_applicable_qt_forced_scaling"
    else:
        driver_status = "passed_offscreen_not_native_window" if base_ok else "failed_offscreen"
        os_input_status = "not_applicable_offscreen"

    return {
        "regime": regime,
        "event_source_classification": "test_driver_qt_synthetic_events_NOT_external_os_input",
        "requested_qpa": qpa,
        "requested_qt_scale_factor": scale_factor,
        "workflow_passed": base_ok,
        "test_driver_status": driver_status,
        "real_os_desktop_input_status": os_input_status,
        "session1": {
            "rc": p1.returncode,
            "wall_ms": s1_wall_ms,
            "stdout": p1.stdout.strip()[:400],
            "stderr": p1.stderr.strip()[:400],
            "exited_cleanly_no_lingering_pid": s1_exited_cleanly,
            "report": s1_data,
        },
        "exports_verification": exports_check,
        "restart": restart_block,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--driver", required=True, help="Path to fpga_gui_m5_native_verify executable")
    ap.add_argument("--candidate-gui", default="", help="Optional path to real candidate fpga_analyzer GUI executable")
    ap.add_argument("--rust-mode", choices=["ON", "OFF"], required=True)
    ap.add_argument("--out-json", required=True)
    args = ap.parse_args()

    driver = pathlib.Path(args.driver).resolve()
    if not driver.is_file():
        raise SystemExit(f"Missing fpga_gui_m5_native_verify binary: {driver}")
    cand_gui = pathlib.Path(args.candidate_gui).resolve() if args.candidate_gui else None

    pref_before = macos_pref_snapshot()
    work = pathlib.Path(tempfile.mkdtemp(prefix="fpga_m5_gui_"))
    try:
        proj = work / "synth_rtl_project"
        proj.mkdir(parents=True)
        (proj / "demo.v").write_text(
            "module demo(input wire clk, input wire a, output reg q);\n"
            "  always @(posedge clk) begin\n"
            "    case (a)\n"
            "      1'b0: q <= 1'b0;\n"
            "      1'b0: q <= 1'b1;\n"
            "    endcase\n"
            "  end\n"
            "  initial q = 1'b0;\n"
            "endmodule\n",
            encoding="utf-8",
        )
        (proj / "write_ctrl.v").write_text(
            "module write_ctrl(input wire d, output wire y);\n"
            "  wire unused_sig;\n"
            "  assign y = d;\n"
            "endmodule\n",
            encoding="utf-8",
        )
        expected_ids = {"A-11-1"}
        native_qpa = "cocoa" if sys.platform == "darwin" else ("windows" if os.name == "nt" else "xcb")

        guard_neg = run_pre_window_guard_negative_control(driver, proj, work)
        r_native = run_regime(driver, "real_native_system_dpi", native_qpa, None, proj, work, expected_ids, run_restart=True)
        r_scaled = run_regime(driver, "qt_forced_scaling", native_qpa, "1.5", proj, work, expected_ids, run_restart=False)
        r_offscr = run_regime(driver, "offscreen", "offscreen", None, proj, work, expected_ids, run_restart=True)

        cand_app_res = None
        if cand_gui is not None and cand_gui.is_file():
            cand_app_res = run_real_candidate_app_check(cand_gui, proj, work, native_qpa)

        pref_after = macos_pref_snapshot()
        user_prefs_untouched = (pref_before == pref_after)

        all_ok = (
            guard_neg["passed"]
            and r_native["workflow_passed"]
            and r_scaled["workflow_passed"]
            and r_offscr["workflow_passed"]
            and (cand_app_res is None or cand_app_res["launch_and_isolation_passed"])
            and user_prefs_untouched
        )
        if sys.platform == "darwin":
            gate_ok = all_ok and r_native["test_driver_status"] == "passed_test_driver_qt_synthetic_events_on_native_cocoa_aqua"
        else:
            gate_ok = all_ok

        out = {
            "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "platform": sys.platform,
            "rust_mode": args.rust_mode,
            "driver_name": driver.name,
            "driver_sha256": sha256_file(driver),
            "macos_session": macos_session_snapshot(),
            "user_system_prefs_untouched": user_prefs_untouched,
            "user_system_prefs_before": pref_before,
            "user_system_prefs_after": pref_after,
            "strict_separation_policy": (
                "Strictly separates: (1) pre-window isolation guard negative control, "
                "(2) test_driver_qt_synthetic_events_on_native_qpa, "
                "(3) real_candidate_app_native_session_and_os_input, "
                "(4) qt_forced_scaling, and (5) offscreen. None may substitute for another."
            ),
            "pre_window_isolation_guard_negative_control": guard_neg,
            "real_candidate_app_native_session": cand_app_res,
            "test_driver_regimes": {
                "real_native_system_dpi": r_native,
                "qt_forced_scaling": r_scaled,
                "offscreen": r_offscr,
            },
            "all_workflows_passed": all_ok,
            "gate_passed": gate_ok,
        }
        out_p = pathlib.Path(args.out_json).resolve()
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(out, indent=2, ensure_ascii=False), encoding="utf-8")
        print(json.dumps({
            "platform": sys.platform,
            "rust_mode": args.rust_mode,
            "user_system_prefs_untouched": user_prefs_untouched,
            "prefs_sha256_before": (pref_before or {}).get("sha256"),
            "prefs_sha256_after": (pref_after or {}).get("sha256"),
            "guard_refusal_neg_control_passed": guard_neg["passed"],
            "real_candidate_app": {
                "launch_and_isolation_passed": cand_app_res["launch_and_isolation_passed"],
                "real_os_external_desktop_input_status": cand_app_res["real_os_external_desktop_input_status"],
            } if cand_app_res else None,
            "test_driver_real_native_dpi": {
                "workflow_passed": r_native["workflow_passed"],
                "test_driver_status": r_native["test_driver_status"],
                "real_os_desktop_input_status": r_native["real_os_desktop_input_status"],
                "qpa": r_native["session1"]["report"].get("qpa_platform_name"),
                "win_dpr": r_native["session1"]["report"].get("window_identity", {}).get("window_device_pixel_ratio"),
                "isolated_settings_file": r_native["session1"]["report"].get("isolated_settings_file"),
                "win32_probe": r_native["session1"]["report"].get("win32_session_probe"),
            },
            "test_driver_qt_forced_scaling": {
                "workflow_passed": r_scaled["workflow_passed"],
                "win_dpr": r_scaled["session1"]["report"].get("window_identity", {}).get("window_device_pixel_ratio"),
            },
            "test_driver_offscreen": {
                "workflow_passed": r_offscr["workflow_passed"],
            },
            "gate_passed": gate_ok,
        }, indent=2, ensure_ascii=False))
        return 0 if gate_ok else 1
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
