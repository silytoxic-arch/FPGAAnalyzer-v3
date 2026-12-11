#!/usr/bin/env python3
"""Bundle Yosys and its non-system Mach-O dylibs self-contained inside the macOS .app."""
import argparse
import os
import shutil
import stat
import subprocess
from pathlib import Path


def otool_deps(binary: Path) -> list[str]:
    out = subprocess.check_output(["otool", "-L", str(binary)], text=True)
    own_ids = set(
        line.strip()
        for line in subprocess.check_output(["otool", "-D", str(binary)], text=True).splitlines()[1:]
    )
    deps: list[str] = []
    for line in out.splitlines()[1:]:
        dep = line.strip().split(" (", 1)[0]
        if not dep or dep in own_ids:
            continue
        if dep.startswith(("/System/Library/", "/usr/lib/")):
            continue
        deps.append(dep)
    return deps


def resolve_dep(dep: str, source_binary: Path) -> Path:
    if dep.startswith("@loader_path/"):
        cand = (source_binary.parent / dep[len("@loader_path/"):]).resolve()
        if cand.is_file():
            return cand
    if dep.startswith("@executable_path/"):
        cand = (source_binary.parent / dep[len("@executable_path/"):]).resolve()
        if cand.is_file():
            return cand
    if dep.startswith("@rpath/"):
        rel = dep[len("@rpath/"):]
        for root in (
            source_binary.parent,
            source_binary.parent.parent / "lib",
            Path("/opt/homebrew/lib"),
            Path("/usr/local/lib"),
        ):
            cand = (root / rel).resolve()
            if cand.is_file():
                return cand
    p = Path(dep)
    if p.is_file():
        return p.resolve()
    raise FileNotFoundError(f"Cannot resolve dylib dependency {dep} from {source_binary}")


def make_writable(path: Path) -> None:
    mode = path.stat().st_mode
    path.chmod(mode | stat.S_IWUSR)


def bundle_yosys(app_path: Path, yosys_bin: Path) -> None:
    tools_dir = app_path / "Contents" / "Resources" / "tools"
    lib_dir = tools_dir / "lib"
    if tools_dir.exists():
        shutil.rmtree(tools_dir)
    lib_dir.mkdir(parents=True, exist_ok=True)

    real_yosys = yosys_bin.resolve()
    dst_yosys = tools_dir / "yosys"
    shutil.copy2(real_yosys, dst_yosys)
    make_writable(dst_yosys)

    # BFS copy all non-system dylibs into tools/lib/
    copied: dict[str, tuple[Path, Path]] = {}  # basename -> (orig_resolved, dst_path)
    queue: list[tuple[Path, Path, bool]] = [(real_yosys, dst_yosys, True)]
    seen_targets: set[Path] = {dst_yosys}

    while queue:
        orig_bin, dst_bin, is_exe = queue.pop(0)
        for dep in otool_deps(dst_bin):
            resolved = resolve_dep(dep, orig_bin)
            base = resolved.name
            if base not in copied:
                dst_lib = lib_dir / base
                shutil.copy2(resolved, dst_lib)
                make_writable(dst_lib)
                subprocess.check_call(
                    ["install_name_tool", "-id", f"@loader_path/{base}", str(dst_lib)]
                )
                copied[base] = (resolved, dst_lib)
                if dst_lib not in seen_targets:
                    seen_targets.add(dst_lib)
                    queue.append((resolved, dst_lib, False))
            new_ref = f"@loader_path/lib/{base}" if is_exe else f"@loader_path/{base}"
            if dep != new_ref:
                subprocess.check_call(
                    ["install_name_tool", "-change", dep, new_ref, str(dst_bin)]
                )

    # Ad-hoc sign bundled dylibs and yosys binary
    for _, dst_lib in copied.values():
        subprocess.check_call(["codesign", "--force", "--sign", "-", str(dst_lib)])
    subprocess.check_call(["codesign", "--force", "--sign", "-", str(dst_yosys)])
    print(f"Bundled Yosys ({len(copied)} dylibs) into {dst_yosys}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("app", type=Path)
    parser.add_argument("--yosys", type=Path, required=True)
    args = parser.parse_args()
    bundle_yosys(args.app.resolve(), args.yosys)


if __name__ == "__main__":
    main()
