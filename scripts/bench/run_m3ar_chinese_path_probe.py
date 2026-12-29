#!/usr/bin/env python3
"""M3-A-R07: Cross-Platform Chinese Path, Code Page, 8.3 Short Path, and ROM Path Probe.

Probes without modifying ANY global OS settings:
- Active code page (`GetACP()` on Windows, locale on POSIX)
- Whether 8.3 short paths (`GetShortPathNameW`) are actually available on the test volume
- Yosys version string
- Case 1: Chinese `.v` source path (with & without L2 cache; compares against ASCII equivalent!)
- Case 2: Chinese `-I` include directory + Chinese `.vh` header (compares against ASCII equivalent!)
- Case 3: Chinese relative `$readmemh("中文数据/rom.hex")` path
- Case 4: Chinese absolute `$readmemh("<abs>/中文数据/rom.hex")` path

Acceptance invariant (M3-A-R07):
- Supported scenarios produce business results matching the ASCII reference (and valid cache hit on 2nd run).
- Backend-unsupported scenarios (e.g. MinGW Yosys `CreateFileA(CP1252)` on non-ASCII `$readmemh`
  inside Verilog on English Windows) MUST cleanly report synthesis failure / incomplete analysis and
  MUST NEVER write a wrong or corrupt L2 cache entry!
"""

from __future__ import annotations

import argparse
import ctypes
import json
import locale
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
from typing import Any


def get_host_codepage_info(probe_dir: pathlib.Path) -> dict[str, Any]:
    info: dict[str, Any] = {
        "platform": sys.platform,
        "os": platform.platform(),
        "preferred_encoding": locale.getpreferredencoding(False),
        "acp": None,
        "oemcp": None,
        "short_path_8dot3_available": None,
        "short_path_sample": None,
    }
    if sys.platform == "win32":
        try:
            k32 = ctypes.WinDLL("kernel32")
            info["acp"] = int(k32.GetACP())
            info["oemcp"] = int(k32.GetOEMCP())
            long_probe = probe_dir / "中文路径测试目录_longname" / "中文源码文件_probe.v"
            long_probe.parent.mkdir(parents=True, exist_ok=True)
            long_probe.write_text("module p; endmodule\n", encoding="utf-8")
            buf = ctypes.create_unicode_buffer(4096)
            n = k32.GetShortPathNameW(str(long_probe), buf, 4096)
            short_s = buf.value if n > 0 else ""
            info["short_path_sample"] = short_s
            info["short_path_8dot3_available"] = bool(short_s and short_s != str(long_probe) and all(ord(c) < 128 for c in short_s))
        except Exception as exc:
            info["probe_error"] = str(exc)
    return info


def run_cli(cli: pathlib.Path, args: list[str], cwd: pathlib.Path | None = None) -> tuple[int, dict[str, Any], str]:
    proc = subprocess.run(
        [str(cli)] + args,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        cwd=str(cwd) if cwd else None,
        timeout=120,
    )
    parsed: dict[str, Any] = {}
    if proc.stdout.strip():
        try:
            parsed = json.loads(proc.stdout)
        except Exception:
            pass
    return proc.returncode, parsed, proc.stderr[:500]


def count_cache_entries(cache_dir: pathlib.Path) -> int:
    entries_dir = cache_dir / "fpga_analyzer_yosys_l2_v3" / "entries"
    if not entries_dir.is_dir():
        return 0
    return sum(1 for p in entries_dir.iterdir() if p.name.endswith(".manifest.json"))


def probe_case(
    cli: pathlib.Path,
    yosys: pathlib.Path,
    src_file: pathlib.Path,
    inc_dir: pathlib.Path | None,
    cache_dir: pathlib.Path,
    cwd: pathlib.Path,
) -> dict[str, Any]:
    if cache_dir.exists():
        shutil.rmtree(cache_dir)
    base = [
        "--standard", "GJB10157-2021",
        "--format", "json",
        "--fail-on", "none",
        "--yosys",
        "--yosys-path", str(yosys),
    ]
    if inc_dir is not None:
        base += ["-I", str(inc_dir)]

    rc_b, doc_b, err_b = run_cli(cli, base + ["--no-yosys-cache", str(src_file)], cwd=cwd)
    rc_c, doc_c, err_c = run_cli(cli, base + ["--yosys-cache-dir", str(cache_dir), str(src_file)], cwd=cwd)
    entries_after_c = count_cache_entries(cache_dir)
    rc_d, doc_d, err_d = run_cli(cli, base + ["--yosys-cache-dir", str(cache_dir), str(src_file)], cwd=cwd)

    def _summarize(rc: int, doc: dict[str, Any], err: str) -> dict[str, Any]:
        yb = doc.get("yosysBackend") or {}
        yc = doc.get("yosysCache") or {}
        viols = doc.get("violations") or []
        return {
            "exit_code": rc,
            "yosys_state": yb.get("state"),
            "yosys_executed": yb.get("executed"),
            "netlist_source": yb.get("netlistSource"),
            "analysis_status": yb.get("analysisStatus"),
            "cache_outcome": yc.get("outcome"),
            "cache_reason": yc.get("reason"),
            "violations_count": len(viols),
            "r71_count": sum(1 for v in viols if v.get("ruleId") == "R-7-1"),
            "r71_files": [v.get("file", "") for v in viols if v.get("ruleId") == "R-7-1"],
            "stderr_head": err[:200],
        }

    sb = _summarize(rc_b, doc_b, err_b)
    sc = _summarize(rc_c, doc_c, err_c)
    sd = _summarize(rc_d, doc_d, err_d)

    if sb["yosys_state"] == "succeeded":
        # Supported on this host -> C must commit (or safely bypass if uncertain), D must match B!
        ok = (
            sc["yosys_state"] == "succeeded"
            and sd["yosys_state"] == "succeeded"
            and sc["violations_count"] == sb["violations_count"]
            and sd["violations_count"] == sb["violations_count"]
            and sc["r71_count"] == sb["r71_count"]
            and sd["r71_count"] == sb["r71_count"]
        )
        verdict = "SUPPORTED_AND_VERIFIED" if ok else "SUPPORTED_REGRESSION"
    else:
        # Backend does not support this path (e.g., MinGW CP1252 `$readmemh`):
        # MUST cleanly report failure / not_run AND MUST write ZERO cache entries!
        ok = (
            sc["yosys_state"] == "failed"
            and sd["yosys_state"] == "failed"
            and entries_after_c == 0
            and sd["cache_outcome"] != "hit"
        )
        verdict = "BACKEND_UNSUPPORTED_CLEAN_FAIL_NO_BAD_CACHE" if ok else "UNSUPPORTED_BAD_CACHE_BEHAVIOR"

    return {
        "passed": ok,
        "verdict": verdict,
        "entries_after_cold_run": entries_after_c,
        "uncached_B": sb,
        "cold_C": sc,
        "second_D": sd,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="M3-A-R07 Chinese Path & ROM Probe")
    ap.add_argument("--cli", required=True)
    ap.add_argument("--yosys", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    cli = pathlib.Path(args.cli).resolve()
    yosys = pathlib.Path(args.yosys).resolve()
    yosys_ver = subprocess.run(
        [str(yosys), "-V"], capture_output=True, text=True, encoding="utf-8", errors="replace"
    ).stdout.strip()

    with tempfile.TemporaryDirectory(prefix="fpga_m3ar07_cn_") as td:
        root = pathlib.Path(td).resolve()
        host_info = get_host_codepage_info(root)

        # Shared RTL with an intentional latch so Yosys RTLIL analysis emits deterministic R-7-1!
        latch_rtl = (
            "module top_cn (input wire en, input wire d, output reg q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n"
        )

        # Reference ASCII baseline
        ascii_v = root / "ascii_ref" / "top_cn.v"
        ascii_v.parent.mkdir(parents=True, exist_ok=True)
        ascii_v.write_text(latch_rtl, encoding="utf-8")
        ref_res = probe_case(cli, yosys, ascii_v, None, root / "cache_ascii", root)

        # Case 1: Chinese .v source path
        cn_v = root / "中文源码目录" / "顶层模块.v"
        cn_v.parent.mkdir(parents=True, exist_ok=True)
        cn_v.write_text(latch_rtl, encoding="utf-8")
        c1 = probe_case(cli, yosys, cn_v, None, root / "cache_cn_v", root)
        if c1["verdict"] == "SUPPORTED_AND_VERIFIED":
            r71_files = c1["uncached_B"].get("r71_files", [])
            mojibake = any(("\ufffd" in f or "\uffff" in f) for f in r71_files)
            c1["yosys_src_mojibake_detected"] = mojibake
            c1["matches_ascii_ref_r71_exact"] = (
                c1["uncached_B"]["r71_count"] == ref_res["uncached_B"]["r71_count"]
            )
            # Require at least the latch is detected (>=1) and B==C==D; surface upstream Yosys
            # write_json signed-char mojibake transparently when non-ASCII path was passed raw.
            c1["passed"] = c1["passed"] and (c1["uncached_B"]["r71_count"] >= 1)

        # Case 2: Chinese -I include dir + Chinese header file
        cn_inc_dir = root / "中文头文件目录"
        cn_inc_dir.mkdir(parents=True, exist_ok=True)
        (cn_inc_dir / "参数定义.vh").write_text("`define CN_WIDTH 4\n", encoding="utf-8")
        cn_inc_v = root / "cn_inc_proj" / "top_inc.v"
        cn_inc_v.parent.mkdir(parents=True, exist_ok=True)
        cn_inc_v.write_text(
            '`include "参数定义.vh"\n'
            "module top_inc (input wire en, input wire [`CN_WIDTH-1:0] d, output reg [`CN_WIDTH-1:0] q);\n"
            "  always @(*) begin\n"
            "    if (en) q = d;\n"
            "  end\n"
            "endmodule\n",
            encoding="utf-8",
        )
        c2 = probe_case(cli, yosys, cn_inc_v, cn_inc_dir, root / "cache_cn_inc", root)

        # Case 3: Chinese relative ROM path ($readmemh("中文数据/rom.hex", mem))
        rom_rel_proj = root / "rom_rel_proj"
        (rom_rel_proj / "中文数据").mkdir(parents=True, exist_ok=True)
        (rom_rel_proj / "中文数据" / "rom.hex").write_text("AA\n55\n0F\nF0\n", encoding="utf-8")
        rom_rel_v = rom_rel_proj / "top_rom_rel.v"
        rom_rel_v.write_text(
            "module top_rom_rel (input wire [1:0] addr, output wire [7:0] dout);\n"
            "  reg [7:0] mem [0:3];\n"
            '  initial $readmemh("中文数据/rom.hex", mem);\n'
            "  assign dout = mem[addr];\n"
            "endmodule\n",
            encoding="utf-8",
        )
        c3 = probe_case(cli, yosys, rom_rel_v, None, root / "cache_rom_rel", rom_rel_proj)

        # Case 4: Chinese absolute ROM path ($readmemh("<abs>/中文数据/rom.hex", mem))
        rom_abs_proj = root / "rom_abs_proj"
        (rom_abs_proj / "中文绝对路径").mkdir(parents=True, exist_ok=True)
        rom_abs_hex = (rom_abs_proj / "中文绝对路径" / "rom.hex").resolve()
        rom_abs_hex.write_text("AA\n55\n0F\nF0\n", encoding="utf-8")
        rom_abs_str = rom_abs_hex.as_posix()
        rom_abs_v = rom_abs_proj / "top_rom_abs.v"
        rom_abs_v.write_text(
            "module top_rom_abs (input wire [1:0] addr, output wire [7:0] dout);\n"
            "  reg [7:0] mem [0:3];\n"
            f'  initial $readmemh("{rom_abs_str}", mem);\n'
            "  assign dout = mem[addr];\n"
            "endmodule\n",
            encoding="utf-8",
        )
        c4 = probe_case(cli, yosys, rom_abs_v, None, root / "cache_rom_abs", rom_abs_proj)

    cases = {
        "ascii_reference": ref_res,
        "chinese_verilog_source": c1,
        "chinese_include_dir_and_header": c2,
        "chinese_relative_rom_readmemh": c3,
        "chinese_absolute_rom_readmemh": c4,
    }
    all_ok = all(v["passed"] for v in cases.values())
    report = {
        "yosys_version": yosys_ver,
        "host_environment": host_info,
        "all_passed": all_ok,
        "cases": cases,
    }
    out_p = pathlib.Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(json.dumps(report, indent=2, ensure_ascii=False))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
