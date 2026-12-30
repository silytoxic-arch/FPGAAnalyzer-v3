# FPGA HDL Static Analyzer (v3.3.0)

面向 FPGA RTL 工程的工业级跨平台静态编码规范、设计风险与软件度量分析工具，原生支持 **macOS (Apple Silicon)** 与 **Windows 10 / 11 (x64)**，覆盖 **Verilog / SystemVerilog** 与 **VHDL**。

[下载 v3.3.0](https://github.com/silytoxic-arch/FPGAAnalyzer-v3/releases/tag/v3.3.0) · [更新记录](CHANGELOG.md)

Windows 安装器和便携包未签名。macOS 仅提供临时签名的内部验证包，未经 Apple 公证，Gatekeeper 评估未通过。尚未完成 macOS 14 实机验证。

> 详细使用手册、架构原理、度量口径与全参数参考请阅读：[**软件详细说明与使用手册 (`docs/software_manual.md`)**](docs/software_manual.md)

---

## 核心检查依据与规则体系

- **GJB 10157-2021**：《军用可编程逻辑器件软件 Verilog 语言编程安全子集》
  - 完整覆盖 **110 条**标准规则（强制准则 `R-X-X` 与建议准则 `A-X-X`），涵盖基本书写版面、声明命名、层次化结构、时钟与复位、触发器/锁存器/三态缓冲器、位宽与运算符、赋值与分支循环语句、状态机结构与编码、异步逻辑/CDC 与综合属性。
- **GJB 9765-2020**：《军用可编程逻辑器件软件编程语言安全子集—VHDL 语言篇》
  - 完整覆盖 **112 条**标准规则，涵盖时钟复位同步与极性、跨时钟域同步、状态机安全属性、并发锁存器、时序约束冲突与周期覆盖检查。
- **注释代码精准隔离**：内置词法级注释代码识别与剥离，确保 `//`、`/* ... */`、VHDL `--` 及 VHDL-2008 `/* ... */` 注释掉的 RTL 代码不参与编码规则判定。

---

## 核心特性

1. **细化 RTL IR + 内置 Yosys RTLIL 综合细化校验**
   - 递归下降常量求值（`parameter` / `localparam` / `generic` / `` `include `` 宏 / `$clog2` / `**`）、参数化位宽推导、组合逻辑可达图、跨时钟域（CDC/RDC）与两级同步器链路分析、多进程 FSM 转移图与汉明距离检查。
   - 支持内置 Yosys RTLIL 综合细化校验，对锁存器、细化位宽、组合环路、多驱动提供网表级二次印证。
2. **8 项工程级软件度量统计**
   - 自动汇总并支持导出（GUI「代码规模」页 + HTML / CSV / JSON 报告）：
     1. 代码总行数（有效行 + 注释行 + 空行）
     2. 代码有效行数
     3. 注释率（%）
     4. 总模块数
     5. 规模大于 1000 行的模块数及明细清单
     6. 最大模块的代码行数（除顶层文件外）
     7. 时钟域清单（自动去重汇总）
     8. IP 核清单（自动识别商用原语/IP 与自研 IP 名称、类型、版本号及例化次数）
3. **跨平台原生中文桌面工作台（Qt 6，macOS & Windows 1:1 像素一致）**
   - **源码编辑器**：行号栏内联缺陷指示点、行底纹高亮、单遍词法高亮（准确区分 `//***` 与 `/* ... */`）、现代 RTL 查找与行号跳转。
   - **设计层次树与可视化视图**：文件/模块设计层次树、FSM 状态转移有向图（支持缩放/平移/上下与左右分栏/导出 SVG & PNG）、时钟与复位拓扑、模块复杂度热力表（支持导出白盒/黑盒层次拓扑 XML/SVG）。
   - **规则树与门禁治理**：按章节可视化勾选启用/禁用规则、独立调整严重等级、一键仅强制 R 类门禁、支持 `.fpga-lint.conf` / TOML / JSON / XML 规则集导入导出。
   - **豁免、自动修复与增量回归**：右键添加结构化豁免（自动落盘 `.fpga-waivers.json` 并在报告中生成《豁免项及审批理由清单》）；安全自动修复 Unified Diff 预览与一键应用；支持与历史 JSON 报告进行增量回归对比。
   - **EDA 工程与约束导入**：支持 Vivado (`.xpr`)、Quartus (`.qsf`)、Libero (`.prj`) 工程导入及 XDC / SDC / UCF 时序约束关联。
4. **高性能多线程与多形态报告**
   - $O(N)$ 线性预索引 + 多线程并行解析 + 文件级增量分析缓存，输出 100% 确定性；
   - 支持导出 **HTML（交互筛选）**、**JSON**、**SARIF 2.1.0**、**CSV**、**Text**、**Word (`.docx` 带源码快照)** 与 **Hierarchy XML**。

---

## 快速构建与运行

### macOS (arm64)

脚本使用官方 Qt 6.8.3 和 Rust。请先按[构建说明](docs/release_policy.md)配置 `QT_ROOT` 和 `FPGA_MAC_RUNTIME_ROOT`。默认生成临时签名的内部验证包。

```sh
MAC_BUILD_JOBS=8 ./scripts/build_macos.sh
```

### Windows 10 / 11 (x64)
```powershell
# 一键编译 MSVC 2022 Release、执行 CTest 回归、部署 Qt 6 + MSVC 运行库并生成便携 ZIP 与 Setup.exe 安装包
.\scripts\package_windows.ps1 -QtRoot "C:\Qt\6.8.3\msvc2022_64"
```
> 本仓库已配置 GitHub Actions（[`.github/workflows/windows-build.yml`](.github/workflows/windows-build.yml)），每次推送至 `main` 会自动在 `windows-2022` 云端完成编译、自动化测试、运行库完整性校验并产出 `Setup.exe` 与自包含便携 `.zip`（内置 Qt 6 与 MSVC 运行库，兼容 Windows 10 1903+ / Windows 11）。

### 命令行工具示例（macOS / Windows 通用）
```sh
fpga_analyzer_cli --version
fpga_analyzer_cli --list-standards
fpga_analyzer_cli --standard gjb10157 --format html --output report.html ./rtl
fpga_analyzer_cli --standard gjb9765 --format json --output report.json ./rtl
fpga_analyzer_cli --standard gjb10157 --mandatory-only --compare-report prev.json --fail-on-regression ./rtl
```

---

## 详细文档导航

| 文档 | 说明 |
| :--- | :--- |
| [**`CHANGELOG.md`**](CHANGELOG.md) | **V3.3.0 / V3.2.0 / V3.1.0 / V3.0.0 版本演进与修改日志** |
| [**`docs/software_manual.md`**](docs/software_manual.md) | **软件详细说明与完整使用手册（v3.3.0 总览）** |
| [`docs/architecture.md`](docs/architecture.md) | 核心分析引擎与模块架构说明 |
| [`docs/gjb_rule_matrix.md`](docs/gjb_rule_matrix.md) | GJB 10157-2021 / GJB 9765-2020 规则实现矩阵 |
| [`docs/rules.md`](docs/rules.md) | 全量规则编号、说明与判定边界 |
| [`docs/product_rule_policy.md`](docs/product_rule_policy.md) | 产品规则策略、公开编号与严重等级映射 |
| [`docs/gui.md`](docs/gui.md) / [`docs/ui_design.md`](docs/ui_design.md) | 桌面工作台交互设计与界面规范 |
| [`docs/configuration.md`](docs/configuration.md) / [`docs/file_lists.md`](docs/file_lists.md) | `.fpga-lint.conf` 配置文件与 `.f` 文件列表规范 |
| [`docs/baseline.md`](docs/baseline.md) | 历史问题基线（Baseline）与增量门禁说明 |
| [`docs/line_statistics.md`](docs/line_statistics.md) | 代码行统计与软件度量口径 |
| [`docs/reports.md`](docs/reports.md) / [`docs/report_schema.md`](docs/report_schema.md) | HTML/JSON/SARIF/CSV/Word 报告格式与 Schema |
| [`docs/windows_build.md`](docs/windows_build.md) | Windows 10/11 编译、部署与安装包构建指南 |
| [`docs/windows_parity_checklist.md`](docs/windows_parity_checklist.md) | macOS 与 Windows 1:1 功能/界面一致性验收清单 |
| [`docs/validation.md`](docs/validation.md) | 精度验证与回归测试方法 |
| [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) | 开源第三方组件许可声明（Qt 6、Yosys 预处理器） |

---

## 目录结构

- `src/core/`、`src/parser/`、`src/analysis/`、`src/database/`、`src/project/`、`src/report/`：纯 C++20 核心分析库 `fpga_core`（无 Qt 依赖）
- `src/cli/`：跨平台命令行工具 `fpga_analyzer_cli`
- `src/gui/`：Qt 6 中文桌面工作台 `fpga_analyzer`（含跨平台统一控件与主题系统）
- `tests/`：单元、精度、压力与 GUI 离屏冒烟测试集
- `assets/`：应用图标（`.icns` / `.ico`）、Windows 清单与资源脚本
- `installer/`：Windows Inno Setup 6 安装包脚本
- `scripts/`：macOS / Windows 构建打包与自包含完整性校验脚本
- `docs/`：完整技术文档与用户手册
