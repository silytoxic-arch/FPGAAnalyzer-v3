# FPGA HDL Static Analyzer v3.3.0 软件详细说明与使用手册

本文档全面介绍 **FPGA HDL Static Analyzer v3.3.0** 的设计目标、系统架构、规则体系、8 项软件度量指标、桌面工作台操作方法、命令行参数、配置文件格式、多形态报告以及 macOS / Windows 双端部署说明。

---

## 一、软件概述与系统架构

**FPGA HDL Static Analyzer** 是一款面向航空航天、军工及高可靠工业 FPGA 开发的静态代码分析与质量度量软件，原生支持 **Verilog / SystemVerilog** 与 **VHDL**，可在 **macOS (arm64)** 与 **Windows 10/11 (x64)** 上提供 100% 一致的界面、规则引擎与报告输出。

### 分层架构
1. **核心层 (`fpga_core`，纯 C++20，零 GUI 依赖)**
   - **词法与预处理 (`src/parser/`)**：支持 Verilog/SV 宏展开与 `` `include `` 路径追溯（集成 Yosys 预处理器前端）、VHDL 词法与 VHDL-2008 `/* ... */` 块注释支持、语法括号平衡检查。
   - **注释代码识别与隔离 (`src/analysis/comment_filter.h`)**：区分有效代码行、空行、文档注释行与注释掉的 RTL 代码行，确保 `//`、`/* ... */`、`--` 内的注释代码不参与编码规则判定。
   - **RTL 中间表示与数据流 (`src/analysis/rtl_ir.cpp`, `semantic_analyzer.cpp`, `timing_analyzer.cpp`)**：提取设计单元层次、端口/参数、时钟与复位属性、敏感列表、组合/时序进程、跨时钟域（CDC/RDC）信号与有限状态机（FSM）转移图。
   - **规范规则引擎 (`src/analysis/standard_evaluator.cpp`, `standard_verilog_*.cpp`, `standard_vhdl_*.cpp`)**：完整实现 GJB 10157-2021 与 GJB 9765-2020 双标准规则集，支持常量表达式求值、参数化位宽推导、`localparam` 与 `(* ... *)` 属性修饰信号识别。
   - **内置 Yosys RTLIL 细化校验 (`src/analysis/yosys_backend.cpp`)**：可选调用内置/环境 Yosys 将 Verilog 综合为 RTLIL JSON，二次核验锁存器、细化位宽、组合环路与多驱动。
   - **软件度量引擎 (`src/analysis/software_metrics.cpp`, `line_statistics.cpp`)**：计算全工程代码规模与 8 项核心软件度量指标。
   - **工程与报告层 (`src/project/`, `src/report/`)**：支持 EDA 工程导入（Vivado/Quartus/Libero）、时序约束解析（XDC/SDC/UCF）、`.fpga-lint.conf`、基线、结构化豁免、安全自动修复及多格式报告导出。
2. **命令行层 (`fpga_analyzer_cli`)**
   - 适合 CI/CD 流水线、夜间回归与批量脚本自动化，支持 UTF-8 路径、退出码门禁（`--fail-on` / `--fail-on-regression`）与静默批处理。
3. **桌面工作台层 (`fpga_analyzer`，Qt 6 Widgets)**
   - 采用统一圆角卡片控件与自绘下拉组件（`RuleSetComboBox` / `StudioComboBox`），在 macOS 与 Windows 上保持像素级一致的浅色/深色主题体验。

---

## 二、编码规范与规则体系

| 标准代号 | 标准名称 | 适用语言 | 规则总数 | 分类说明 |
| :--- | :--- | :--- | :---: | :--- |
| `GJB10157-2021` | 《军用可编程逻辑器件软件 Verilog 语言编程安全子集》 | Verilog / SystemVerilog | 110 条 | 强制准则 `R-X-X`（错误）+ 建议准则 `A-X-X`（建议） |
| `GJB9765-2020` | 《军用可编程逻辑器件软件编程语言安全子集—VHDL 语言篇》 | VHDL | 112 条 | 强制准则（错误）+ 建议准则（警告/建议） |

### 覆盖的主要检查维度
- **版面与注释规范**：文件头版权/作者/功能/修改记录、行宽限制、对齐与缩进、代码注释率（≥ 20%）。
- **命名与声明规范**：命名字符集、首字符、连续下划线、电源/地保留名、大小写唯一性、命名长度、端口声明顺序与同行多声明检查。
- **时钟、复位与同步设计**：多时钟单进程、混合上下沿、异步复位同步/异步混用、复位极性冲突、内部生成复位未缓冲（含 VHDL `BUFG` 校验）、跨时钟域（CDC）两级同步器识别。
- **表达式、位宽与可综合性**：赋值位宽匹配、`case` 选择器与分支项位宽匹配（支持 `` `include `` 宏、`localparam`、`(* attr *)` 修饰信号）、阻塞/非阻塞赋值混用、锁存器推断、三态缓冲器、`initial`/不可综合类型检测。
- **状态机（FSM）专项检查**：死循环状态、不可达状态、未初始化状态、`default` 分支复位完整性、状态数上限（≤ 40）、安全综合属性（`fsm_safe_state` / `fsm_encoding="safe"`）。
- **详细规则清单**：见 [`docs/rules.md`](rules.md) 与 [`docs/gjb_rule_matrix.md`](gjb_rule_matrix.md)。

---

## 三、8 项工程软件度量指标说明

软件在分析完成后会自动汇总以下 **8 项软件度量指标**，可在桌面端左侧导航 **「代码规模」** 页面查看，并同步导出至 **HTML / CSV / JSON** 报告：

| 序号 | 度量指标 | 统计口径与说明 |
| :---: | :--- | :--- |
| 1 | **代码总行数** | 全工程所有已分析 RTL 文件的物理总行数 = 有效代码行 + 单独注释行 + 空行 |
| 2 | **代码有效行数** | 去除纯注释行与空行后的有效 HDL 代码行数 |
| 3 | **注释率** | `注释行数 / 代码总行数 × 100%`（保留一位小数） |
| 4 | **总模块数** | 工程中解析出的全部 Verilog `module` 与 VHDL `entity` 设计单元总数 |
| 5 | **规模 > 1000 行的模块数** | 统计代码行数超过 1000 行的模块数量，并列出具体模块名称、所属文件与行数明细 |
| 6 | **最大模块代码行数（除顶层文件外）** | 自动排除顶层例化文件后，统计其余子模块中行数最大的模块名称、文件与行数 |
| 7 | **时钟域** | 自动提取全工程所有时序逻辑与时钟事件信号（不区分大小写去重并保留原始命名） |
| 8 | **IP 核清单** | 自动识别 **商用 IP/原语**（Xilinx/AMD、Intel/Altera、Lattice、Gowin、Pango、Microchip 等原语与核封装）及 **自研 IP / 黑盒 IP**，汇总名称、类型（商用/自研）、版本号、来源及例化次数 |

---

## 四、桌面工作台功能指南

### 1. 主界面布局
- **左侧导航栏**：切换「源码与问题」和「代码规模」视图；下方展示工程**设计层次树**（支持按目录/模块展开并一键定位源码）。
- **顶部工具栏**：切换规则集（GJB 10157-2021 / GJB 9765-2020）、「打开 RTL 源码」（支持多选）、「运行分析」、「分析配置」、「设计视图」、「规则树」。
- **核心指标卡片**：实时展示源文件数/设计单元数、实例数、警告/错误数、建议/提示数。
- **源码预览区**：多标签页切换文件、单遍词法语法高亮、行号栏缺陷指示点与行底纹高亮；支持 `Cmd+F` / `Ctrl+F` 打开现代 RTL 查找栏（支持区分大小写、整词匹配、正则、上下跳转与行号定位）。
- **问题列表与检查器**：按「全部 / 错误 / 建议」筛选与关键词过滤；支持批量勾选并导出《问题描述》；右侧「问题检查器」展示详细判定依据、规范条款与修改建议。

### 2. 分析配置（`Cmd+,` / `Ctrl+,`）
- 配置顶层模块、包含目录（`-I`）、预定义宏（`-D`）、外部黑盒 IP（`--blackbox`）、禁用规则编号（`--disable`）、时序约束文件（`.xdc/.sdc/.ucf`）、结构化豁免清单路径（`.fpga-waivers.json`）；
- 配置 **FSM 优化目标**（未指定/面积优先/速度优先）、**FPGA 器件类型**（未指定/SRAM/非 SRAM）、**上电 initial 策略**（未指定/接受/忽略）；
- 开关建议/提示显示、仅强制 R 类门禁、文件级增量缓存、内置 RTLIL 综合细化校验；支持一键导出为 `.fpga-lint.conf`。

### 3. 设计可视化与状态机分析（「设计视图」）
- **FSM 状态转移图**：下拉选择任意状态机，提供矢量 SVG 渲染、放大/缩小/100%、上下与左右分栏切换、转移条件显示开关、状态转移条件与汉明距离（$\Delta H$）明细表，以及导出 **SVG / PNG**。
- **时钟与复位拓扑**：查看全工程时钟域、复位极性/模式与跨时钟域交互矩阵。
- **复杂度与层次**：查看各模块代码量、实例数与复杂度热力指标，支持导出层次拓扑 SVG 与白盒/黑盒 **Hierarchy XML**。

### 4. 规则树、豁免、自动修复与回归对比
- **规则树**：按规范章节展开规则树，支持勾选启停、独立覆盖严重等级、一键切换「仅强制 R 类」，并支持导入/导出 TOML / JSON / XML 规则集配置。
- **结构化豁免**：在问题列表右键选择「添加结构化豁免」，填写审批理由、责任人与有效期，自动写入 `.fpga-waivers.json`，并在导出的 HTML / Word / JSON 报告中单独附带《豁免项及审批理由清单》。
- **安全自动修复**：通过菜单「分析 → 安全自动修复预览」查看针对文件头注释、行尾空格、缩进等安全项的 Unified Diff，确认后一键落盘并自动复扫。
- **历史报告对比**：通过菜单「分析 → 与历史 JSON 报告对比」，按指纹精准识别新增、已修复与存量问题。

### 5. macOS 与 Windows 快捷键对照表
| 功能 | macOS | Windows |
| :--- | :--- | :--- |
| 打开 RTL 源码 | `⌘ O` | `Ctrl+O` |
| 运行分析 | `⌘ R` | `Ctrl+R` |
| 源码内查找 | `⌘ F` | `Ctrl+F` |
| 跳转到指定行 | `⌘ L` | `Ctrl+L` |
| 分析配置 | `⌘ ,` | `Ctrl+,` |
| 导出报告 / 退出 | 菜单栏标准快捷键 | `Alt` 菜单 / `Alt+F4` |

---

## 五、命令行工具（`fpga_analyzer_cli`）参数参考

```sh
fpga_analyzer_cli [选项] <文件或目录...>
```

常用选项：
- `--standard <gjb10157|gjb9765>`：指定检查标准。
- `--format <text|json|html|sarif|csv|docx|xml>`：指定报告输出格式。
- `--output <path>`：输出报告文件路径。
- `--eda-project <file>`：导入 Vivado (`.xpr`) / Quartus (`.qsf`) / Libero (`.prj`) 工程。
- `--constraints <file>`：关联 XDC / SDC / UCF 时序约束（可多次指定）。
- `-I <dir>` / `-D <MACRO[=VAL]>`：指定包含目录与预定义宏。
- `--blackbox <name>`：声明外部黑盒 IP。
- `--config <file>` / `--file-list <file>`：加载 `.fpga-lint.conf` 或 `.f` 文件列表。
- `--waivers <file>`：加载 `.fpga-waivers.json` 结构化豁免清单。
- `--baseline <file>` / `--write-baseline <file>`：基线过滤或生成基线。
- `--mandatory-only`：仅执行强制要求（R 类）门禁检查。
- `--compare-report <prev.json>` / `--fail-on-regression`：与历史报告对比并在出现新增回归问题时返回非零退出码。
- `--fix-dry-run` / `--fix-apply`：安全自动修复预览或直接应用。
- `--cache-dir <dir>`：指定增量分析缓存目录。
- `--fail-on <none|info|suggestion|warning|error|critical>`：配置 CI 门禁失败阈值。

---

## 六、多格式报告导出

- **HTML 报告**：单文件离线可打开，内置浅色现代化排版、8 项软件度量汇总表、规则筛选与豁免清单。
- **JSON 报告（Schema v5）**：结构化输出完整问题、设计层次、`lineStatistics` 与 `softwareMetrics`（8 项度量指标），适合二次集成与历史对比。
- **CSV 报告**：包含问题明细、文件行数统计与 8 项软件度量指标汇总，可直接用 Excel 打开。
- **SARIF 2.1.0**：无缝接入 GitHub Code Scanning、GitLab 与主流 IDE。
- **Word (`.docx`)**：面向正式评审归档，支持勾选导出问题并附带源码上下文快照与豁免清单。
- **Hierarchy XML**：导出模块白盒/黑盒层次结构，便于外部工具链消费。

---

## 七、双平台构建、打包与排障

### macOS (Apple Silicon)
- 构建需要 Apple Silicon、Xcode 命令行工具、CMake 3.24+、Ninja、Rust、Python 3.10+ 和官方 Qt 6.8.3。按[本地构建说明](release_policy.md)配置环境和依赖。
- 执行 `bash scripts/build_macos.sh`，默认输出到 `releases/local-时间戳/`。名称包含 `INTERNAL` 的 ZIP 仅用于内部验证，未经 Apple 公证。
- 部署目标为 macOS 14.0，实测系统为 macOS 26.6.2。macOS 14 实机兼容性待验证。

### Windows 10 / 11 (x64)
- 环境要求：Windows 10（1903 及以上）或 Windows 11 x64；编译需 Visual Studio 2022（MSVC v143）、CMake 3.24+、Qt 6.8+（msvc2022_64），可选 Inno Setup 6。
- 构建命令：`.\scripts\package_windows.ps1 -QtRoot "C:\Qt\6.8.3\msvc2022_64"`。
- 自包含运行库：发布包已随包内置全部 Qt 6 DLL、中文翻译 `qtbase_zh_CN.qm` 以及 MSVC 运行库（`msvcp140.dll`、`vcruntime140.dll`、`vcruntime140_1.dll`、`concrt140.dll`、`ucrtbase.dll`），并启用 `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`，无需目标机预先安装 Qt 或最新 VC++ 运行库。
- **Windows 崩溃诊断**：若极端环境下发生未捕获异常，程序会自动将异常码与地址写入 `%LOCALAPPDATA%\FPGAAnalyzer\crash.log`，便于快速排查。
