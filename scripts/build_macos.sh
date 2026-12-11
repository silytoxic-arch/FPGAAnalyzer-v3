#!/bin/bash
# Local macOS release only. Never commits, pushes or contacts GitHub.
set -euo pipefail
[[ "$(uname -s)" == Darwin ]] || { echo 'This build script requires macOS.' >&2; exit 1; }
repo_dir="$(cd "$(dirname "$0")/.." && pwd)"
mac_arch="$(uname -m)"
mac_build_dir="$repo_dir/build/macos-${mac_arch}-release"
qt_prefix="${QT_ROOT:-}"
if [[ -z "$qt_prefix" ]]; then
  for qt_paths in /opt/homebrew/opt/qt/bin/qtpaths /usr/local/opt/qt/bin/qtpaths; do
    if [[ -x "$qt_paths" ]]; then qt_prefix="$("$qt_paths" --query QT_INSTALL_PREFIX)"; break; fi
  done
fi
[[ -n "$qt_prefix" ]] || { echo 'Set QT_ROOT to the installed Qt 6 prefix.' >&2; exit 1; }
cmake -S "$repo_dir" -B "$mac_build_dir" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$qt_prefix" \
  -DCMAKE_OSX_ARCHITECTURES="$mac_arch" -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
  -DFPGA_ANALYZER_BUILD_GUI=ON -DBUILD_TESTING=ON
cmake --build "$mac_build_dir" --parallel "${MAC_BUILD_JOBS:-6}"
ctest --test-dir "$mac_build_dir" --output-on-failure --parallel "${MAC_BUILD_JOBS:-6}"
mac_version="$("$mac_build_dir/fpga_analyzer_cli" --version | awk '{print $NF}')"
mac_release_name="FPGA-HDL-Static-Analyzer-${mac_version}-macOS-${mac_arch}"
mac_release_dir="$repo_dir/releases/$mac_release_name"
mkdir -p "$mac_release_dir"
ditto "$mac_build_dir/fpga_analyzer.app" "$mac_release_dir/FPGA HDL Static Analyzer.app"
yosys_bin="$(command -v yosys || true)"
if [[ -z "$yosys_bin" && -x /opt/homebrew/bin/yosys ]]; then yosys_bin="/opt/homebrew/bin/yosys"; fi
if [[ -n "$yosys_bin" ]]; then
  python3 "$repo_dir/scripts/bundle_macos_yosys.py" \
    "$mac_release_dir/FPGA HDL Static Analyzer.app" --yosys "$yosys_bin"
fi
cp "$mac_build_dir/fpga_analyzer_cli" "$mac_release_dir/fpga_analyzer_cli"
cp "$repo_dir/THIRD_PARTY_NOTICES.md" "$mac_release_dir/THIRD_PARTY_NOTICES.md"
cp "$repo_dir/docs/release_policy.md" "$mac_release_dir/发布说明.md"
python3 "$repo_dir/scripts/verify_macos_bundle.py"   "$mac_release_dir/FPGA HDL Static Analyzer.app" --architecture "$mac_arch"   --set-minimum-version > "$mac_release_dir/构建信息.json"
codesign --force --deep --sign - "$mac_release_dir/FPGA HDL Static Analyzer.app"
codesign --verify --deep --strict "$mac_release_dir/FPGA HDL Static Analyzer.app"
python3 "$repo_dir/scripts/verify_macos_bundle.py"   "$mac_release_dir/FPGA HDL Static Analyzer.app" --architecture "$mac_arch"
mac_minimum="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["minimumOS"])' "$mac_release_dir/构建信息.json")"
"$mac_release_dir/fpga_analyzer_cli" --version
cat > "$mac_release_dir/使用说明.txt" <<'INFO'
双击“FPGA HDL Static Analyzer.app”运行。应用已包含 Qt 运行库，不需要单独安装 Qt。
选择 RTL 源文件或通过“文件 -> 导入 EDA 工程”导入 Vivado (.xpr) / Quartus (.qsf) / Libero (.prj) 工程，支持关联 XDC/SDC/UCF 时序约束。
Verilog 规则采用 GJB 10157-2021（110 条，R-X-X 错误 / A-X-X 建议）；VHDL 规则采用 GJB 9765-2020（112 条，含时序约束冲突与周期覆盖检查）。
主要工作台能力：
  - 源码编辑器行号栏内联缺陷指示点与行底纹高亮；
  - “设计视图”提供状态机有向图（支持导出 SVG/PNG）、时钟复位拓扑及模块复杂度热力表（支持导出层次拓扑 SVG/XML）；
  - “规则树”支持按章节可视化启用/禁用规则、一键仅强制 R 类门禁及导出 .fpga-lint.conf；
  - 问题列表右键支持“添加结构化豁免”（自动写入 .fpga-waivers.json 并在 HTML/Word/JSON 报告中生成《豁免项及审批理由清单》）；
  - “分析 -> 安全自动修复预览”提供 Unified Diff 预览与一键落盘；“与历史 JSON 报告对比”支持增量回归追踪。
命令行工具 fpga_analyzer_cli 额外支持 --eda-project、--constraints、--waivers、--mandatory-only、--diff-base、--cache-dir、--compare-report、--fail-on-regression、--fix-dry-run / --fix-apply。
本包使用本地临时签名，未经过 Apple 开发者签名或公证；首次运行可能需要在系统安全设置中允许。
最低系统版本由实际打包的全部依赖决定，详见“构建信息.json”。
INFO
printf '\n本包实际最低系统：macOS %s；架构：%s。\n' "$mac_minimum" "$mac_arch" >> "$mac_release_dir/使用说明.txt"
mac_archive="$repo_dir/releases/$mac_release_name.zip"
ditto -c -k --sequesterRsrc --keepParent "$mac_release_dir" "$mac_archive"
shasum -a 256 "$mac_archive" > "$mac_archive.sha256"
printf 'App: %s\nArchive: %s\n' "$mac_release_dir/FPGA HDL Static Analyzer.app" "$mac_archive"
