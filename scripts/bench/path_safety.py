#!/usr/bin/env python3
"""Shared path-safety, sandbox ownership, and managed process-group cleanup for M0-R1+ tools.

Protects user home, repository root, read-only m0_deliverables and m0r_deliverables,
real dataset roots, and their ancestors from overwrite, symlink/junction/hardlink escape,
or unintended cleanup.
"""

from __future__ import annotations

import os
import pathlib
import shutil
import signal
import stat
import subprocess
import sys
import time
import uuid
from typing import Any

OWNER_MARKER_FILE = ".fpga_m0_sandbox_owner"


class SandboxSafetyError(RuntimeError):
    """Raised whenever a directory, file, or cleanup action violates M0-R1-01/02 guards."""


def is_symlink_or_junction(path: pathlib.Path) -> bool:
    if path.is_symlink():
        return True
    isj = getattr(os.path, "isjunction", None)
    if callable(isj) and isj(str(path)):
        return True
    if sys.platform == "win32":
        try:
            st = os.lstat(path)
            if getattr(st, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400):
                return True
        except OSError:
            pass
    return False


def default_protected_roots(extra_protected: list[pathlib.Path] | None = None) -> list[pathlib.Path]:
    roots: list[pathlib.Path] = []
    try:
        roots.append(pathlib.Path.home().resolve())
    except Exception:
        pass
    try:
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        roots.append(repo_root)
        v2 = repo_root.parent / "FPGAAnalyzer-v2"
        if v2.exists():
            roots.append(v2.resolve())
    except Exception:
        pass
    for env_key in ("FPGA_M0_PROTECTED_DIR", "FPGA_M0R_PROTECTED_DIR", "FPGA_M0R1_PROTECTED_DIR"):
        val = os.environ.get(env_key)
        if val:
            roots.append(pathlib.Path(val).resolve())
    brain_env = os.environ.get("FPGA_M0_BRAIN_ROOT")
    if brain_env:
        brain_root = pathlib.Path(brain_env)
        for sub in ("m0_deliverables", "m0r_deliverables", "m0r1_deliverables"):
            p = brain_root / sub
            if p.exists():
                roots.append(p.resolve())
    if extra_protected:
        for p in extra_protected:
            try:
                roots.append(p.resolve())
            except Exception:
                roots.append(p.absolute())
    return roots


def _is_same_or_ancestor(candidate: pathlib.Path, protected: pathlib.Path) -> bool:
    try:
        protected.relative_to(candidate)
        return True
    except ValueError:
        return False


def _is_same_or_inside(candidate: pathlib.Path, protected: pathlib.Path) -> bool:
    try:
        candidate.relative_to(protected)
        return True
    except ValueError:
        return False


def check_no_reparse_in_suffix(root: pathlib.Path, target: pathlib.Path) -> None:
    cur = root
    try:
        rel = target.relative_to(root)
    except ValueError as exc:
        raise SandboxSafetyError(f"Path '{target}' escapes sandbox root '{root}'") from exc
    for part in rel.parts:
        if part == "..":
            raise SandboxSafetyError(f"Path traversal '..' rejected in '{target}'")
        cur = cur / part
        if cur.exists() or cur.is_symlink():
            if is_symlink_or_junction(cur):
                raise SandboxSafetyError(f"Symlink/junction rejected inside sandbox: '{cur}'")


def assert_not_protected(target: pathlib.Path, extra_protected: list[pathlib.Path] | None = None,
                         allow_inside_home: bool = True) -> None:
    abs_target = target.absolute()
    if is_symlink_or_junction(abs_target):
        raise SandboxSafetyError(f"Target path is a symlink/junction: '{abs_target}'")
    resolved = abs_target.resolve()
    if resolved == resolved.parent:
        raise SandboxSafetyError(f"Filesystem root rejected: '{resolved}'")

    home = pathlib.Path.home().resolve()
    if _is_same_or_ancestor(resolved, home):
        raise SandboxSafetyError(f"Target '{resolved}' is home directory or an ancestor of home")

    for prot in default_protected_roots(extra_protected):
        if prot == home:
            continue
        if _is_same_or_ancestor(resolved, prot):
            raise SandboxSafetyError(f"Target '{resolved}' equals or is an ancestor of protected path '{prot}'")
        if _is_same_or_inside(resolved, prot):
            raise SandboxSafetyError(f"Target '{resolved}' lies inside protected path '{prot}'")
    if not allow_inside_home and _is_same_or_inside(resolved, home):
        raise SandboxSafetyError(f"Target '{resolved}' lies inside user home directory")


def create_owned_sandbox_dir(target_dir: pathlib.Path,
                             owner_token: str | None = None,
                             extra_protected: list[pathlib.Path] | None = None) -> str:
    """Create a fresh, empty output directory with ownership marker; refuse existing non-empty dirs."""
    if ".." in target_dir.parts:
        raise SandboxSafetyError(f"Refusing path containing '..': '{target_dir}'")
    if target_dir.exists() or target_dir.is_symlink():
        if is_symlink_or_junction(target_dir):
            raise SandboxSafetyError(f"Refusing symlink/junction output directory: '{target_dir}'")
        if not target_dir.is_dir():
            raise SandboxSafetyError(f"Output path exists and is not a directory: '{target_dir}'")
        if any(target_dir.iterdir()):
            raise SandboxSafetyError(f"Refusing to overwrite existing non-empty directory: '{target_dir}'")

    assert_not_protected(target_dir, extra_protected=extra_protected)
    target_dir.mkdir(parents=True, exist_ok=True)
    if is_symlink_or_junction(target_dir):
        raise SandboxSafetyError(f"Output directory became a symlink/junction: '{target_dir}'")
    token = owner_token or f"fpga-m0r1-{os.getpid()}-{uuid.uuid4().hex}"
    marker = target_dir / OWNER_MARKER_FILE
    # Atomic exclusive marker creation prevents overwriting an existing marker or following a symlink
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    if hasattr(os, "O_NOFOLLOW"):
        flags |= os.O_NOFOLLOW
    fd = os.open(str(marker), flags, 0o600)
    try:
        os.write(fd, (token + "\n").encode("utf-8"))
    finally:
        os.close(fd)
    return token


def write_fresh_report_file(target_file: pathlib.Path, content: str,
                            extra_protected: list[pathlib.Path] | None = None) -> pathlib.Path:
    """Atomically create a brand-new report file; REFUSE existing files, symlinks, and protected dirs."""
    if ".." in target_file.parts:
        raise SandboxSafetyError(f"Refusing path containing '..': '{target_file}'")
    if target_file.exists() or target_file.is_symlink():
        raise SandboxSafetyError(f"Refusing to overwrite existing report file or symlink: '{target_file}'")
    assert_not_protected(target_file, extra_protected=extra_protected)
    parent = target_file.parent
    if parent.exists() and is_symlink_or_junction(parent):
        raise SandboxSafetyError(f"Refusing symlink/junction parent directory: '{parent}'")
    parent.mkdir(parents=True, exist_ok=True)
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    if hasattr(os, "O_NOFOLLOW"):
        flags |= os.O_NOFOLLOW
    fd = os.open(str(target_file), flags, 0o644)
    try:
        os.write(fd, content.encode("utf-8"))
    finally:
        os.close(fd)
    return target_file.resolve()


def safe_cleanup_owned_dir(target_dir: pathlib.Path, expected_token: str,
                           extra_protected: list[pathlib.Path] | None = None) -> bool:
    """Remove a directory ONLY if non-protected, non-symlink, and owns `expected_token`; return True if confirmed gone."""
    if not target_dir.exists() and not target_dir.is_symlink():
        return True
    if is_symlink_or_junction(target_dir):
        raise SandboxSafetyError(f"Refusing to remove symlink/junction: '{target_dir}'")
    assert_not_protected(target_dir, extra_protected=extra_protected)
    marker = target_dir / OWNER_MARKER_FILE
    if not marker.is_file() or is_symlink_or_junction(marker):
        raise SandboxSafetyError(f"Refusing to clean unowned directory (missing marker): '{target_dir}'")
    if marker.read_text(encoding="utf-8").strip() != expected_token:
        raise SandboxSafetyError(f"Refusing to clean directory with mismatched owner token: '{target_dir}'")
    shutil.rmtree(target_dir)
    return not target_dir.exists()


def query_pgid_pids(pgid: int, *, runner: Any = None, timeout_sec: float = 5.0) -> dict[str, Any]:
    """Query live PIDs belonging to POSIX process group `pgid` WITHOUT fail-open behavior.

    Returns a structured dict distinguishing:
      - ok=True, pids=[...] : reliable query succeeded and output parsed cleanly
      - ok=False, pids=None : query failed (non-POSIX, non-zero rc, timeout, permission/OS error, or unparseable output)
    """
    if os.name != "posix":
        return {
            "ok": False, "pids": None, "returncode": None, "parse_ok": False,
            "error": "non_posix_pgid_query_unsupported", "parsed_rows": 0, "malformed_rows": 0,
        }
    run_fn = runner if runner is not None else subprocess.run
    try:
        p = run_fn(["ps", "-o", "pid=,pgid=", "-A"], capture_output=True, text=True, timeout=timeout_sec)
    except subprocess.TimeoutExpired as exc:
        return {
            "ok": False, "pids": None, "returncode": None, "parse_ok": False,
            "error": f"ps_timeout:{exc}", "parsed_rows": 0, "malformed_rows": 0,
        }
    except Exception as exc:
        return {
            "ok": False, "pids": None, "returncode": None, "parse_ok": False,
            "error": f"ps_exception:{type(exc).__name__}:{exc}", "parsed_rows": 0, "malformed_rows": 0,
        }

    rc = getattr(p, "returncode", None)
    stdout = getattr(p, "stdout", "")
    stderr = getattr(p, "stderr", "")
    if rc != 0:
        return {
            "ok": False, "pids": None, "returncode": rc, "parse_ok": False,
            "error": f"ps_nonzero_rc:{rc}:{(stderr or '').strip()[:120]}",
            "parsed_rows": 0, "malformed_rows": 0,
        }
    if not isinstance(stdout, str) or not stdout.strip():
        return {
            "ok": False, "pids": None, "returncode": rc, "parse_ok": False,
            "error": "ps_empty_stdout", "parsed_rows": 0, "malformed_rows": 0,
        }

    alive: list[int] = []
    parsed_rows = 0
    malformed_rows = 0
    for ln in stdout.splitlines():
        s = ln.strip()
        if not s:
            continue
        parts = s.split()
        if len(parts) != 2 or not (parts[0].isdigit() and parts[1].isdigit()):
            malformed_rows += 1
            continue
        parsed_rows += 1
        if int(parts[1]) == pgid:
            alive.append(int(parts[0]))

    if malformed_rows > 0 or parsed_rows == 0:
        return {
            "ok": False, "pids": None, "returncode": rc, "parse_ok": False,
            "error": f"ps_unparseable_output:parsed={parsed_rows}:malformed={malformed_rows}",
            "parsed_rows": parsed_rows, "malformed_rows": malformed_rows,
        }
    return {
        "ok": True, "pids": alive, "returncode": rc, "parse_ok": True,
        "error": None, "parsed_rows": parsed_rows, "malformed_rows": 0,
    }


def _list_pgid_pids(pgid: int) -> list[int] | None:
    """Compatibility wrapper returning live PIDs or None if query failed."""
    q = query_pgid_pids(pgid)
    return q["pids"] if q["ok"] else None


def terminate_process_group_verified(proc: subprocess.Popen, pgid: int | None,
                                     *, query_fn: Any = None) -> dict[str, Any]:
    """Terminate ONLY this run's process group and verify zero residual processes reliably.

    NEVER reports `cleanup_verified=True` when the process query fails, times out, returns
    unparseable output, or is unavailable (fail-closed R1-F07 semantics).
    """
    actions: list[str] = []
    qfn = query_fn if query_fn is not None else query_pgid_pids

    if os.name == "posix" and pgid is not None:
        try:
            os.killpg(pgid, signal.SIGTERM)
            actions.append(f"SIGTERM pgid={pgid}")
        except (ProcessLookupError, PermissionError) as exc:
            actions.append(f"SIGTERM pgid={pgid} note={exc}")

        deadline = time.monotonic() + 0.5
        while time.monotonic() < deadline:
            q_mid = qfn(pgid)
            if proc.poll() is not None and q_mid["ok"] and not [p for p in q_mid["pids"] if p != os.getpid()]:
                break
            time.sleep(0.05)

        q_rem = qfn(pgid)
        rem_pids = [p for p in (q_rem["pids"] or []) if p != os.getpid()] if q_rem["ok"] else None
        if rem_pids is None or len(rem_pids) > 0:
            try:
                os.killpg(pgid, signal.SIGKILL)
                actions.append(f"SIGKILL pgid={pgid}")
            except (ProcessLookupError, PermissionError) as exc:
                actions.append(f"SIGKILL pgid={pgid} note={exc}")
                for pid in (rem_pids or []):
                    if pid == os.getpid():
                        continue
                    try:
                        os.kill(pid, signal.SIGKILL)
                        actions.append(f"SIGKILL pid={pid}")
                    except (ProcessLookupError, PermissionError):
                        pass

        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                actions.append(f"proc.kill() pid={proc.pid}")
                proc.wait(timeout=2)
            except Exception as exc:
                actions.append(f"proc.kill() error={exc}")

        deadline2 = time.monotonic() + 1.0
        final_q = qfn(pgid)
        while time.monotonic() < deadline2 and final_q["ok"]:
            res_pids = [pid for pid in final_q["pids"] if pid != os.getpid()]
            if not res_pids:
                break
            for pid in res_pids:
                try:
                    os.kill(pid, signal.SIGKILL)
                    actions.append(f"SIGKILL retry pid={pid}")
                except (ProcessLookupError, PermissionError):
                    pass
            time.sleep(0.05)
            final_q = qfn(pgid)

        parent_rc = proc.poll()
        parent_exited = parent_rc is not None
        if not final_q["ok"]:
            cleanup_state = "query_unreliable"
            residual_pids = None
            cleanup_verified = False
        else:
            residual_pids = [pid for pid in final_q["pids"] if pid != os.getpid()]
            if residual_pids:
                cleanup_state = "residual_detected"
                cleanup_verified = False
            elif not parent_exited:
                cleanup_state = "parent_still_alive"
                cleanup_verified = False
            else:
                cleanup_state = "verified_zero_residual"
                cleanup_verified = True

        return {
            "parent_pid": proc.pid,
            "parent_exited": parent_exited,
            "parent_rc": parent_rc,
            "pgid": pgid,
            "actions": actions,
            "query_status": final_q,
            "residual_pids": residual_pids,
            "cleanup_state": cleanup_state,
            "cleanup_verified": cleanup_verified,
        }
    else:
        try:
            proc.kill()
            actions.append(f"proc.kill() pid={proc.pid} (non-POSIX: child tree unverified)")
        except Exception as exc:
            actions.append(f"proc.kill() error={exc}")
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            pass
        parent_rc = proc.poll()
        return {
            "parent_pid": proc.pid,
            "parent_exited": parent_rc is not None,
            "parent_rc": parent_rc,
            "pgid": None,
            "actions": actions,
            "query_status": {
                "ok": False, "pids": None, "returncode": None, "parse_ok": False,
                "error": "non_posix_child_tree_unverified", "parsed_rows": 0, "malformed_rows": 0,
            },
            "residual_pids": None,
            "cleanup_state": "query_unreliable",
            "cleanup_verified": False,
        }
