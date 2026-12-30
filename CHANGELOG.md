# 修改日志（CHANGELOG）

本文档记录 **FPGA HDL Static Analyzer V3** 独立演进分支的全部界面重构、图标设计、Rust 混合内核升级与工程发布变更（与 `FPGAAnalyzer-v2` 仓库及目录完全隔离，互不覆盖）。

---

## [3.3.0] - 2026-12-30

- 修正参数化实例路径、内部三态和复位条件等 RTL 规则的误报与漏报。
- 改进分析完整性检查、缓存及 GUI 取消任务时的进程管理。
- 修正 macOS 的 QtSvg 和 Yosys 运行库打包。Windows x64 验证覆盖全新安装、升级及卸载。
- M5 在 Rust ON 配置下通过 198 项 CTest 测试。详见 [Windows 构建记录](https://github.com/silytoxic-arch/FPGAAnalyzer-v3/actions/runs/52547694902)。

## [3.2.0] - 2026-12-11

### 🦀 Rust 分析内核深度升级（ABI v3：4 大独立 Crate 全链路贯通）
- **彻底清零全库手写 JSON 解析器（`crates/fpga_json::yosys`）**：
  - 将 [yosys_backend.cpp](src/analysis/yosys_backend.cpp) 的 `analyzeRtlilJson` 整体迁入 Rust，采用**零缓冲自定义 `serde::de::Visitor`** 直接从 JSON 字节流反序列化至类型化结构（彻底消除通用 DOM 树与 `#[serde(untagged)]` 中间缓冲，同步修复最后一处 `\uXXXX` 中文路径转义问题）。
  - 配合**非递归三色 DFS + 虚拟单元汇聚二部图**，杜绝超大型 SoC 网表的递归栈溢出风险。
  - **实测性能（23 文件 · 2.74 MB RTLIL JSON）**：
    - `yosysParseJson`：**10.67 ms（C++ 手写）→ 6.42 ms（Rust 零缓冲 Visitor，1.66× 提速）**；
    - `yosysNetlist`：**116.48 ms（V3.0.0）→ 8.39 ms（V3.2.0 Rust 非递归二部图，13.9× 提速）**；
    - 合并 `yosysParseJson + yosysNetlist`：**126.26 ms → 14.81 ms（8.5× 提速）**，1,921 项违规 100% 一致。
- **独立多位宽 5 态 HDL 位运算内核（`crates/fpga_bits`）**：
  - 覆盖 1..4096 位 5 态（`0 / 1 / X / Z / unknown`）乘法、除法、取模、移位、比较与归约运算，接入 [native_multiplicative_bits.h](src/analysis/native_multiplicative_bits.h)、[native_shift_bits.h](src/analysis/native_shift_bits.h)、[native_comparison_bits.h](src/analysis/native_comparison_bits.h) 与 [native_reduction_bits.h](src/analysis/native_reduction_bits.h)。
  - 128 位以内走原生 `u128` 硬件快路径，129..4096 位采用栈分配 64-bit limb（`[u64; 64]`）零堆分配字级运算；**实测乘法提速：64 位 `2.0×`、512 位 `30.1×`、4096 位 `211.0×`（4,395.6 µs → 20.8 µs）**。
- **通用非递归图算法基础库（`crates/fpga_engine::graph`）**：
  - 实现 `O(V + E)` 非递归 Tarjan 强连通分量（SCC）、Kahn 拓扑排序与 SCC 预剪枝环路提取，已接入 [function_recursion.h](src/analysis/function_recursion.h) 替换原有指数级递归回溯，并可直接作为未来独立 CDC 软件的共用 Rust 图分析底座。

### ✅ 验证记录
- Rust 单元测试：**18 / 18** 通过（`fpga_bits` 3 + `fpga_engine` 9 + `fpga_json` 5 + `fpga_ffi` 1），0 警告。
- macOS ARM64 Release：**157 / 157** 项 CTest 全部通过，33 项 Mach-O 二进制零外部非系统依赖。
- Windows x64 Release（GitHub Actions MSVC 2022 + Rust + Qt 6.8.3）：随 `release/3.2.0` 分支与 `v3.2.0` 标签自动构建并发布至 GitHub Releases。

---

## [3.1.0] - 2026-12-11

### 🦀 C++20 / Qt6 + Rust 混合分析内核（JSON 解析 + 文件级词法规则引擎全面落地）
- **Rust 静态库基础设施**：新增独立 Cargo 工作空间 [rust/Cargo.toml](rust/Cargo.toml)（含锁定依赖 [rust/Cargo.lock](rust/Cargo.lock)）：
  - `crates/fpga_json`：基于 `serde` + `serde_json` 的严格 RFC 8259 JSON 解析内核；
  - `crates/fpga_engine`：零拷贝 Rust HDL 文件级分析引擎（含 `source::LineIndex`、12 字节紧凑 `u32` 偏移 `lexer::Token`、零分配 `line_stats`、单遍 `file_rules` 及批量分析接口，可直接作为未来独立 CDC 软件的共用基础库）；
  - `crates/fpga_ffi`：`staticlib` + `#[repr(C)]` 纯 C ABI v2 接口（`fpga_rust_abi_version() == 2`、全入口 `catch_unwind` 防 panic 跨界、配套释放函数）与 C++ RAII 封装 [fpga_rust_ffi.h](src/rust_bridge/fpga_rust_ffi.h)。
- **CMake 无缝集成**：[CMakeLists.txt](CMakeLists.txt) 默认开启 `FPGA_ENABLE_RUST=ON`，自动拉起 `cargo build --release --locked` 静态链接 `fpga_ffi`（macOS `.app` 保持零外部非系统 dylib 依赖，Windows CI 同步支持 MSVC 静态链接），并注册 `rust_workspace_unit` 至 CTest。
- **JSON 与文件级词法规则引擎全面迁移**：
  - [report_diff.cpp](src/analysis/report_diff.cpp)：由 Rust `serde_json` 接管历史报告解析，彻底修复 `\uXXXX` Unicode 转义导致 `--compare-report --fail-on-regression` 误报回归的真实缺陷；
  - [ruleset_io.cpp](src/analysis/ruleset_io.cpp)：由 Rust `serde_json` 接管 JSON 规则集解析，兼容任意缩进/换行与 Unicode 转义；
  - [line_statistics.cpp](src/analysis/line_statistics.cpp)：代码总行/代码行/注释行/空行统计迁入 Rust `fpga_engine::count_source_lines`；
  - [standard_verilog_native_rules.cpp](src/analysis/standard_verilog_native_rules.cpp)：`GJB10157.5.1.4` 行宽检查与 `GJB10157.5.1.8` 注释率统计迁入 Rust 零分配单遍扫描；
  - [verilog_header_policy.h](src/analysis/verilog_header_policy.h) 与 [standard_evaluator.cpp](src/analysis/standard_evaluator.cpp)：文件头策略检查与保行注释剥离（`codeWithoutComments`）迁入 Rust `fpga_engine`。

### ⚡ 细粒度性能观测与高性价比 C++ 算法优化
- **全流程分阶段计时**：在 [analyzer.h](src/analysis/analyzer.h)、[yosys_backend.cpp](src/analysis/yosys_backend.cpp)、[standard_evaluator.cpp](src/analysis/standard_evaluator.cpp) 与 [report_writer.cpp](src/report/report_writer.cpp) 中新增 `standardRtlIrBuild`、`standardRtlIrRules` 及 Yosys 6 项细分计时（`yosysPrepare` / `yosysProcess` / `yosysReadJson` / `yosysParseJson` / `yosysNetlist` / `yosysCleanup` / `yosysJsonBytes` / `yosysCacheHit`）。
- **Yosys 网表组合环路图 12.1× 提速**：在 [yosys_backend.cpp](src/analysis/yosys_backend.cpp) 中以虚拟单元汇聚节点（二部图）替代宽位宽单元的 `O(O × I)` 笛卡尔位级边爆炸，真实 23 文件工程下 `yosysNetlist` 从 **116.48 ms → 9.65 ms**（整包冷分析总耗时 **419.18 ms → 310.06 ms**，-26.0%，检出 1,921 项问题 100% 一致）。
- **Yosys RTLIL 内容寻址内存缓存**：按 Yosys 可执行文件、宏/包含路径、顶层名、全部 Verilog 源码与递归头文件内容指纹缓存细化网表，规则调整或重复分析零进程启动开销，修改任意源码/嵌套头文件即时失效。
- **RTL IR 与并发优化**：
  - [rtl_ir.cpp](src/analysis/rtl_ir.cpp)：为参数化模块建立 `targetKey → InstSpecialization` 反向索引，消除 `O(参数化模块 × 总实例数)` 嵌套全表扫描；
  - [semantic_analyzer.cpp](src/parser/semantic_analyzer.cpp)：VHDL 实体泛型分析改用 `std::shared_ptr<const std::vector<HdlToken>>` 零拷贝共享视图；
  - [analysis_cache.cpp](src/analysis/analysis_cache.cpp)：内存缓存改存 `std::shared_ptr<const CachedFileAnalysis>`，将大对象拷贝移出互斥锁临界区。

### 🧩 Windows/macOS 弹窗圆角边框全局精修与问题单导出提示框
- **全局消除菜单与弹层“R角+方角并存”重影**（[win32_window_theme.h](src/gui/win32_window_theme.h)、[studio_widgets.cpp](src/gui/studio_widgets.cpp)、[main_window.cpp](src/gui/main_window.cpp)、[main.cpp](src/gui/main.cpp)）：
  - 对顶部菜单栏 `文件`/`分析`/`视图`/`帮助`、子菜单 `外观`/`源码编码`/`代码字体`/`字号大小`、工具栏 `导出报告 ▾` 下拉菜单以及全局任意 `QMenu` / 透明圆角下拉框（含文本框内置右键菜单）安装 `GlobalPopupPolishGuard`，统一启用 `Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint`、`Qt::WA_TranslucentBackground` 与 `setAutoFillBackground(false)`；
  - 在 Windows 10/11 平台新增 `disableNativePopupSquareFrame`（对透明弹层 HWND 关闭 DWM 非客户区边框/直角投影与冲突圆角），并将 `QToolTip` 统一为无圆角直角样式，彻底杜绝全软件任一弹层出现外方内圆双边框。
- **新增原生 V3 导出结果提示框**（[main_window.cpp](src/gui/main_window.cpp) `showExportResultDialog`）：
  - 导出 Word 问题单（`.docx`）及 HTML/CSV/SARIF 报告无论成功或失败均弹出原生边框 V3 提示框（自动适配浅/深色标题栏，零方角+圆角冲突）；
  - 成功态展示绿色矢量对勾徽章、文件类型、导出条目数、文件大小、可复制保存路径，并提供一键「打开所在目录」与「打开文件」；失败态展示红色警告徽章、目标路径与具体失败原因（含 Word 占用提示）。
- **分析引擎算法速赢**：优化 Yosys 网表组合环路图构建为虚拟单元节点二分图（消除宽位 `$pmux`/`$mux` 的 `O(O×I)` 笛卡尔边爆炸，`yosysNetlist` 耗时由 116.5 ms 降至 9.7 ms），新增 RTL IR 参数化实例反向索引、VHDL Token 零拷贝、增量缓存无锁复制与 Yosys 内容寻址内存缓存。

### 🎨 完整继承 V3.0.0（`release/3.0.0`）最新桌面界面改进
- 同步合并 `release/3.0.0` 分支（`7d8ed08`）全部桌面 UI 优化：消除 Windows 端菜单与下拉弹层圆角叠加方角问题、新增 V3 原生风格导出结果对话框（主按钮蓝色实心胶囊与默认焦点），并在 `3.1.0` 完整继承。

### 📦 版本分支化管理与 GitHub Releases 自动发布
- 仓库采用多版本分支管理：`main`（主干最新）、`release/3.0.0`（V3.0.0 稳定分支）、`release/3.1.0`（V3.1.0 稳定分支）。
- 升级 [.github/workflows/windows-build.yml](.github/workflows/windows-build.yml)：支持 `main` 与 `release/**` 分支构建，并在推送 `v*` 标签或手动指定 `release_tag` 时自动构建并发布安装包至 GitHub **Releases** 页面。

### ✅ 验证记录（macOS ARM64）
- 新增 [tests/v3_rust_kernel_tests.cpp](tests/v3_rust_kernel_tests.cpp) 与 Cargo 单元测试（总计 **157 / 157** 项 CTest）。
- Windows x64 构建待 macOS 版本稳定验收后推送触发。

---

## [3.0.0] - 2026-12-11

### 🎨 原生 EDA 四区停靠工作台重构（Figma 设计系统驱动）
- **Figma V3 设计体系**：新建独立 Figma 设计文件 `CC9gzu6AhXkaZ4jp5Qld55`（含 21 项 `EDA V3 Tokens` 颜色/圆角变量、5 组可复用 EDA 停靠组件及 5 套全量界面高保真设计稿）。
- **紧凑顶部工具栏**：精简为单行原生 EDA 工具栏（`打开源码` / `工程配置` / 蓝色实心 `运行` 按钮 / 标准下拉框 / `规则树` / `设计视图` / `自动修复` / `历史对比` / `导出报告`），采用亮灰银表面（`#F4F6F9`）与 `1px` 细分割线（`#D1D1D6`）。
- **四区停靠工作台布局**（[main_window.cpp](src/gui/main_window.cpp)、[studio_widgets.cpp](src/gui/studio_widgets.cpp)）：
  - **左侧停靠栏**：底部原生蓝胶囊切换 `工程浏览器`（`项目 | 详情` 两列树）与 `设计层次`。
  - **中央源码区**：集成文件标签栏、字符编码选择器、多种等宽字体选择器、查找与行号槽内联缺陷指示点。
  - **右侧停靠栏**：直接内嵌 `FSM 状态机矢量图`（含缩放 `+`/`-`/适应与 PNG/SVG 导出）、`时钟与复位`、`复杂度` 三标签，无需反复弹出独立窗口。
  - **底部停靠栏**：底部胶囊切换 `消息日志`、`规则违规`（左侧筛选/问题表 + 右侧问题详情检查器）、`代码规模与度量`（含 8 项核心软件度量信息表与明细导出）及 `豁免清单`。
- **弹窗统一视觉重构**（[v2_dialogs.cpp](src/gui/v2_dialogs.cpp)）：全面同步「分析配置」「规则树」「安全自动修复预览」「历史报告对比」「豁免管理」等全部对话框至 V3 原生浅色 EDA 风格（并保留完整深色主题切换能力）。

### 🌲 「设计层次」窗口风格精修
- 将 `设计层次`（`projectTree_`）重构为与 `工程浏览器` 和参考风格一致的 **3 列原生树形视图**：`设计单元 / 实例 | 类型 | 源文件`，全部列支持交互拖动宽度及横向滚动条。
- 移除旧版彩色菱形/方块/橙点节点图标，改用极简原生排版（顶层模块以 `#0A84FF` 蓝字加粗标识 `top`，区分 `module` / `entity` / `IP/黑盒` / `未解析` / `循环`）。
- 修复树视图失焦灰块以及左侧展开箭头槽（`QTreeWidget::branch:selected`）与文本区底色不一致问题，整行统一呈现通透 `#D6E9FF` 原生淡蓝高亮。
- 在 [tests/gui_smoke.cpp](tests/gui_smoke.cpp) 新增 `设计层次` 3 列表头与展开状态的自动化回归断言。

### 🖼️ V3 满界面原生苹果蓝旗舰图标（Figma）
- 摒弃旧版黑底图标及文字方块草图，在 Figma 专用图标页（节点 `15:216`）重新设计 **「原生苹果蓝满幅旗舰」** 图标：
  - `1024×1024` 100% 满幅铺底（四角零留白），呼应 V3 标志性 `#0A84FF` 原生蓝渐变；
  - 居中呈现通透磨砂芯片轮廓、纯白一体化 RTL 脉冲校验一笔画与翡翠绿校验通过光点。
- 全格式同步更新至 `assets/branding/`：
  - `hdl-analyzer-icon.svg`（纯矢量源稿）
  - `hdl-analyzer-icon-1024.png`（1024px 满幅母版）
  - `hdl-analyzer.icns`（macOS 全分辨率集）
  - `hdl-analyzer.ico`（Windows 16/24/32/48/64/128/256 多分辨率集）

### ⚙️ 继承自 V2.3.0 的核心引擎优化与 Windows 独立发布配置
- 完整继承 V2.3.0 的增量分析缓存修复（含嵌套头文件变更检测、CWD 同名头文件搜索优先级对齐、损坏缓存自愈、层次 XML 导出修复及 2× 分析性能提速）。
- **全局版本号单一事实源（统一从 `3.0.0` 起算）**：
  - 在 [CMakeLists.txt](CMakeLists.txt) 注入全局编译宏 `FPGA_ANALYZER_VERSION="${PROJECT_VERSION}"`，由 [application_info.cpp](src/core/application_info.cpp)、[main.cpp](src/gui/main.cpp)、[main_window.cpp](src/gui/main_window.cpp) 与 [v2_dialogs.cpp](src/gui/v2_dialogs.cpp) 统一引用，彻底消除多处硬编码版本漂移。
  - 全面同步 Windows 资源清单（[fpga_analyzer.rc](assets/windows/fpga_analyzer.rc)、[fpga_analyzer_cli.rc](assets/windows/fpga_analyzer_cli.rc)、[fpga_analyzer.manifest](assets/windows/fpga_analyzer.manifest)）、安装脚本（[fpga_analyzer.iss](installer/fpga_analyzer.iss)）及全部使用文档（[README.md](README.md)、[software_manual.md](docs/software_manual.md)、[windows_parity_checklist.md](docs/windows_parity_checklist.md)）为 `3.0.0` / `3.0.0.0`。
  - 为 Inno Setup 分配独立 V3 `AppId` 与默认安装目录 `FPGA HDL Static Analyzer V3`，确保在 Windows 上安装 V3 不会覆盖已有 V2 安装。
  - 清理 `scripts/package_windows.ps1` 生成说明中的遗留 CDC 描述，同步为 V3 四区停靠工作台说明。
  - 创建全新独立 GitHub 仓库 `silytoxic-arch/FPGAAnalyzer-v3` 并接入 GitHub Actions (`windows-2022` + Qt 6.8.3 MSVC 2022 x64) 自动构建、执行 155 项 CTest 回归并产出便携 `.zip` 与 `Setup.exe`。

### 🧩 Windows/macOS 弹窗圆角边框全局精修与问题单导出提示框
- **全局消除菜单与弹层“R角+方角并存”重影**（[win32_window_theme.h](src/gui/win32_window_theme.h)、[studio_widgets.cpp](src/gui/studio_widgets.cpp)、[main_window.cpp](src/gui/main_window.cpp)、[main.cpp](src/gui/main.cpp)）：
  - 对顶部菜单栏 `文件`/`分析`/`视图`/`帮助`、子菜单 `外观`/`源码编码`/`代码字体`/`字号大小`、工具栏 `导出报告 ▾` 下拉菜单以及全局任意 `QMenu` / 透明圆角下拉框（含文本框内置右键菜单）安装 `GlobalPopupPolishGuard`，统一启用 `Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint`、`Qt::WA_TranslucentBackground` 与 `setAutoFillBackground(false)`；
  - 在 Windows 10/11 平台新增 `disableNativePopupSquareFrame`（对透明弹层 HWND 关闭 DWM 非客户区边框/直角投影与冲突圆角），并将 `QToolTip` 统一为无圆角直角样式，彻底杜绝全软件任一弹层出现外方内圆双边框。
- **新增原生 V3 导出结果提示框**（[main_window.cpp](src/gui/main_window.cpp) `showExportResultDialog`）：
  - 导出 Word 问题单（`.docx`）及 HTML/CSV/SARIF 报告无论成功或失败均弹出原生边框 V3 提示框（自动适配浅/深色标题栏，零方角+圆角冲突）；
  - 成功态展示绿色矢量对勾徽章、文件类型、导出条目数、文件大小、可复制保存路径，并提供一键「打开所在目录」与「打开文件」；失败态展示红色警告徽章、目标路径与具体失败原因（含 Word 占用提示）。
- **分析引擎算法速赢**：优化 Yosys 网表组合环路图构建为虚拟单元节点二分图（消除宽位 `$pmux`/`$mux` 的 `O(O×I)` 笛卡尔边爆炸，`yosysNetlist` 耗时由 116.5 ms 降至 9.7 ms），新增 RTL IR 参数化实例反向索引、VHDL Token 零拷贝、增量缓存无锁复制与 Yosys 内容寻址内存缓存。

### ✅ 验证记录
- **macOS arm64 Release**：155 / 155 项 CTest 全部通过，33 项 Mach-O 二进制零外部非系统绝对路径依赖。
- **Windows x64 Release（GitHub Actions MSVC 2022 + Qt 6.8.3）**：Run [`#48688196386`](https://github.com/silytoxic-arch/FPGAAnalyzer-v3/actions/runs/48688196386) 一次性成功通过（6m13s，155 / 155 项 CTest 通过），SHA-256 校验通过：
  - `FPGA-HDL-Static-Analyzer-3.0.0-Windows-x64-Setup.exe`（15 MB）：`be1508193d97bf0568404abbf89ff573efe2f075f891566442c29b189a59cade`
  - `FPGA-HDL-Static-Analyzer-3.0.0-Windows-x64.zip`（21 MB）：`f3bf42653161c565f4adda60f200720167b59edc0d84c79f208ed074926dea78`
