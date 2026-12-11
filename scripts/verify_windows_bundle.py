#!/usr/bin/env python3
"""Verify self-contained Windows release bundle completeness and emit build metadata JSON."""
import argparse
import json
import os
import platform
import subprocess
import sys
from pathlib import Path


REQUIRED_BINARIES = [
    "fpga_analyzer.exe",
    "fpga_analyzer_cli.exe",
    "qt.conf",
]

REQUIRED_QT_DLLS = [
    "Qt6Core.dll",
    "Qt6Gui.dll",
    "Qt6Widgets.dll",
    "Qt6Svg.dll",
]

REQUIRED_MSVC_DLLS = [
    "msvcp140.dll",
    "vcruntime140.dll",
    "vcruntime140_1.dll",
]

REQUIRED_PLUGINS = [
    "platforms/qwindows.dll",
]

REQUIRED_TRANSLATIONS = [
    "translations/qtbase_zh_CN.qm",
]


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Windows FPGAAnalyzer release directory.")
    parser.add_argument("bundle_dir", type=Path, help="Path to the Windows bin/release directory")
    parser.add_argument("--architecture", default="x64", help="Target architecture (default: x64)")
    parser.add_argument("--minimum-os", default="Windows 10 (1903+)", help="Minimum supported Windows version")
    args = parser.parse_args()

    root = args.bundle_dir.resolve()
    if not root.is_dir():
        print(f"ERROR: Bundle directory does not exist: {root}", file=sys.stderr)
        return 1

    missing = []
    present_files = []
    for rel in REQUIRED_BINARIES + REQUIRED_QT_DLLS + REQUIRED_MSVC_DLLS + REQUIRED_PLUGINS + REQUIRED_TRANSLATIONS:
        target = root / rel
        if not target.is_file():
            # Case-insensitive fallback on Windows/case-sensitive hosts for MSVC runtime DLLs.
            lower_rel = rel.lower()
            matched = any(p.name.lower() == lower_rel for p in root.iterdir() if p.is_file()) if "/" not in rel else False
            if matched:
                present_files.append(rel)
            else:
                missing.append(rel)
        else:
            present_files.append(rel)

    if missing:
        print("ERROR: Missing required Windows runtime files:", file=sys.stderr)
        for item in missing:
            print(f"  - {item}", file=sys.stderr)
        return 1

    version = "unknown"
    cli = root / "fpga_analyzer_cli.exe"
    if os.name == "nt":
        proc = subprocess.run([str(cli), "--version"], capture_output=True, text=True, encoding="utf-8", check=False)
        if proc.returncode != 0:
            print(f"ERROR: fpga_analyzer_cli.exe --version failed (rc={proc.returncode}): {proc.stderr}", file=sys.stderr)
            return 1
        tokens = proc.stdout.strip().split()
        if tokens:
            version = tokens[-1]

    dll_count = sum(1 for p in root.rglob("*.dll"))
    info = {
        "version": version,
        "platform": "Windows",
        "architecture": args.architecture,
        "minimumOS": args.minimum_os,
        "host": platform.platform(),
        "dllCount": dll_count,
        "verifiedFiles": present_files,
        "bundledChineseQtTranslation": (root / "translations/qtbase_zh_CN.qm").is_file(),
    }
    print(json.dumps(info, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
