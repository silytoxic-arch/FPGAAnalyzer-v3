# Windows 版本构建与打包指南

Windows 版本与 macOS 原版共享 100% 同一套 C++20 核心引擎与 Qt 6 桌面界面，使用 Visual Studio 2022、CMake 3.24+ 和 Qt 6.2+（推荐 6.8.3）原生构建，零第三方 `iconv` 外部依赖。发布包包含：

- 中文原生桌面端 `fpga_analyzer.exe`（内嵌多分辨率图标、DPI 感知 + UTF-8 清单、Qt `Fusion` 风格与 Win32 DWM 深/浅色标题栏同步）
- 命令行工具 `fpga_analyzer_cli.exe`（原生 UTF-8 控制台与宽字符命令行参数支持）
- `windeployqt` 收集的 Qt 6 DLL、平台插件、`qt.conf` 及简体中文翻译文件 `translations/qtbase_zh_CN.qm`
- 便携免安装 ZIP 包 + 可选 Inno Setup 6 `.exe` 安装程序 + SHA-256 校验文件

## 环境要求

- Windows 10（1903 及以上）或 Windows 11 x64
- Visual Studio 2022（安装“使用 C++ 的桌面开发”工作负载）
- CMake 3.24 或更高版本
- Qt 6 x64 MSVC 2022（需勾选 `Qt SVG` 模块），例如 `C:\Qt\6.8.3\msvc2022_64`
- 可选：Python 3（用于运行完整包结构校验与 DOCX 编码回归测试）
- 可选：Inno Setup 6（若已安装，打包脚本会自动同步生成 `.exe` 安装程序）

## 一键编译、测试与打包

在项目根目录的 PowerShell 中执行：

```powershell
.\scripts\package_windows.ps1 -QtRoot C:\Qt\6.8.3\msvc2022_64
```

脚本会依次执行：
1. `cmake --preset windows-vs2022` 配置 Visual Studio 2022 x64 工程；
2. `cmake --build --preset windows-release --parallel` 编译 CLI、GUI 及全部测试集；
3. `ctest --preset windows-release` 运行全部单元测试、CLI 集成测试与 GUI 离屏冒烟测试；
4. `cmake --install` 部署 `fpga_analyzer.exe`、`fpga_analyzer_cli.exe`、Qt 6 DLL/插件、`qt.conf` 与 `qtbase_zh_CN.qm`；
5. 调用 `scripts/verify_windows_bundle.py` 校验运行时依赖完整性并写入 `构建信息.json`；
6. 生成便携 ZIP 包、`.sha256` 校验文件，以及（若已安装 Inno Setup 6）`Setup.exe` 安装程序。

主要输出位置：
- `releases\FPGA-HDL-Static-Analyzer-<版本>-Windows-x64\fpga_analyzer.exe`
- `releases\FPGA-HDL-Static-Analyzer-<版本>-Windows-x64\fpga_analyzer_cli.exe`
- `releases\FPGA-HDL-Static-Analyzer-<版本>-Windows-x64.zip`（含 `.sha256`）
- `releases\FPGA-HDL-Static-Analyzer-<版本>-Windows-x64-Setup.exe`（含 `.sha256`，需安装 Inno Setup 6）

## GitHub Actions 云端自动构建

仓库内置 [.github/workflows/windows-build.yml](../.github/workflows/windows-build.yml)，会在 GitHub 托管的 `windows-2022` Runner 上自动安装 Qt 6.8.3 + MSVC 2022 + Inno Setup 6，执行 `package_windows.ps1` 并上传便携 ZIP 与安装程序工件。

## 干净主机验收建议

正式发布前，请在未安装 Qt SDK 的干净 Windows 10/11 主机上：
1. 解压便携 ZIP 或运行 `Setup.exe` 安装后双击 `fpga_analyzer.exe`；
2. 逐项核对《macOS 与 Windows 1:1 一致性验收清单》（浅色/深色切换含标题栏、中文路径 RTL 打开与跳转、CDC/FSM 矢量图与导出、Word/HTML/SARIF/CSV 导出、CLI 中文输出与 `--diff-base`）。
