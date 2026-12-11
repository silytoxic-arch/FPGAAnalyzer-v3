# 修改日志（CHANGELOG）

本文档记录 **FPGA HDL Static Analyzer V3** 独立演进分支的全部界面重构、图标设计与工程发布变更（与 `FPGAAnalyzer-v2` 仓库及目录完全隔离，互不覆盖）。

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

### 🧩 Windows/macOS 菜单与弹窗圆角边框全局精修、问题单导出提示框
- **全局消除菜单与弹层“R角+方角并存”重影**（[win32_window_theme.h](src/gui/win32_window_theme.h)、[studio_widgets.cpp](src/gui/studio_widgets.cpp)、[main_window.cpp](src/gui/main_window.cpp)、[main.cpp](src/gui/main.cpp)）：
  - 对顶部菜单栏 `文件`/`分析`/`视图`/`帮助`、子菜单 `外观`/`源码编码`/`代码字体`/`字号大小`、工具栏 `导出报告 ▾` 下拉菜单以及全局任意 `QMenu` / 透明圆角下拉框（含文本框内置右键菜单）安装 `GlobalPopupPolishGuard`，统一启用 `Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint`、`Qt::WA_TranslucentBackground` 与 `setAutoFillBackground(false)`；
  - 在 Windows 10/11 平台新增 `disableNativePopupSquareFrame`（对透明弹层 HWND 关闭 DWM 非客户区边框/直角投影与冲突圆角），并将 `QToolTip` 统一为无圆角直角样式，彻底避免全软件任一弹层出现外方内圆双边框。
- **新增原生 V3 问题单/报告导出结果提示框**（[main_window.cpp](src/gui/main_window.cpp) `showExportResultDialog`）：
  - 导出 Word 问题单（`.docx`）及 HTML/CSV/SARIF 报告无论成功或失败均弹出原生边框 V3 提示框（自动适配浅/深色标题栏，零方角+圆角冲突）；
  - 成功态展示绿色矢量对勾徽章、文件类型、导出条目数、文件大小、可复制保存路径，并提供一键「打开所在目录」与「打开文件」；失败态展示红色错误徽章、目标路径与具体失败原因（含 Word 文件占用提示）。

### ✅ 验证记录
- **macOS arm64 Release**：155 / 155 项 CTest 全部通过，33 项 Mach-O 二进制零外部非系统绝对路径依赖。
- **Windows x64 Release（GitHub Actions MSVC 2022 + Qt 6.8.3）**：Run [`#48688196386`](https://github.com/silytoxic-arch/FPGAAnalyzer-v3/actions/runs/48688196386) 一次性成功通过（6m13s，155 / 155 项 CTest 通过），SHA-256 校验通过：
  - `FPGA-HDL-Static-Analyzer-3.0.0-Windows-x64-Setup.exe`（15 MB）：`be1508193d97bf0568404abbf89ff573efe2f075f891566442c29b189a59cade`
  - `FPGA-HDL-Static-Analyzer-3.0.0-Windows-x64.zip`（21 MB）：`f3bf42653161c565f4adda60f200720167b59edc0d84c79f208ed074926dea78`
