param(
    [Parameter(Mandatory = $true)]
    [string]$QtRoot,
    [string]$YosysSuiteDir = "",
    [switch]$SkipTests,
    [switch]$SkipInstaller
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$env:QT_ROOT = (Resolve-Path $QtRoot).Path
$qtBin = Join-Path $env:QT_ROOT "bin"
if (-not (Test-Path $qtBin)) {
    throw "未找到 Qt bin 目录：$qtBin"
}
$env:PATH = "$qtBin;$env:PATH"

function Invoke-Checked {
    param([string]$Command, [string[]]$Arguments)
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Command 执行失败，退出码：$LASTEXITCODE"
    }
}

$repoDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Push-Location $repoDir
try {
    Write-Host "[1/6] 配置 Visual Studio 2022 x64 工程..."
    Invoke-Checked "cmake" @("--preset", "windows-vs2022")

    Write-Host "[2/6] 编译 Release（CLI + GUI + 测试集）..."
    Invoke-Checked "cmake" @("--build", "--preset", "windows-release", "--parallel")

    if (-not $SkipTests) {
        Write-Host "[3/6] 运行全部 CTest 单元测试与 GUI 离屏冒烟测试..."
        if (-not $env:QT_QPA_PLATFORM) {
            $env:QT_QPA_PLATFORM = "offscreen"
        }
        if ($env:FPGA_TEST_YOSYS_PATH) {
            if (-not (Test-Path $env:FPGA_TEST_YOSYS_PATH)) {
                throw "FPGA_TEST_YOSYS_PATH 指向的 Yosys 不存在：$($env:FPGA_TEST_YOSYS_PATH)"
            }
            Write-Host "  已配置测试 Yosys：$($env:FPGA_TEST_YOSYS_PATH)"
        }
        Invoke-Checked "ctest" @("--preset", "windows-release", "--parallel", ([Environment]::ProcessorCount.ToString()), "--output-on-failure")
    } else {
        Write-Host "[3/6] 已跳过 CTest 测试（-SkipTests）"
    }

    Write-Host "[4/6] 安装并部署 Qt 运行时（windeployqt + 中文翻译 + qt.conf）..."
    $installDir = Join-Path $repoDir "build\windows-install"
    if (Test-Path $installDir) { Remove-Item -Recurse -Force $installDir }
    Invoke-Checked "cmake" @("--install", "build/windows-vs2022", "--config", "Release", "--prefix", $installDir)

    $cliExe = Join-Path $installDir "bin\fpga_analyzer_cli.exe"
    $versionOut = (& $cliExe --version).Trim()
    $version = ($versionOut -split "\s+")[-1]
    if ($LASTEXITCODE -ne 0 -or $version -ne "3.3.0") { throw "Unexpected CLI version: $version" }

    Write-Host "[5/6] 组装自包含发布目录并校验完整性（版本：$version）..."
    $releaseName = "FPGA-HDL-Static-Analyzer-$version-Windows-x64"
    $releaseRoot = Join-Path $repoDir "releases"
    $releaseDir = Join-Path $releaseRoot $releaseName
    if (Test-Path $releaseDir) { Remove-Item -Recurse -Force $releaseDir }
    New-Item -ItemType Directory -Force -Path $releaseDir | Out-Null

    Copy-Item -Recurse -Force (Join-Path $installDir "bin\*") $releaseDir
    Copy-Item -Force (Join-Path $repoDir "THIRD_PARTY_NOTICES.md") (Join-Path $releaseDir "THIRD_PARTY_NOTICES.md")
    Copy-Item -Force (Join-Path $repoDir "docs\release_policy.md") (Join-Path $releaseDir "发布说明.md")

    # M3-C-R10: Bundle self-contained Windows Yosys runtime when YosysSuiteDir (or env FPGA_BUNDLE_YOSYS_SUITE_DIR) is supplied
    if ([string]::IsNullOrWhiteSpace($YosysSuiteDir) -and $env:FPGA_BUNDLE_YOSYS_SUITE_DIR) {
        $YosysSuiteDir = $env:FPGA_BUNDLE_YOSYS_SUITE_DIR
    }
    if (-not [string]::IsNullOrWhiteSpace($YosysSuiteDir) -and (Test-Path $YosysSuiteDir)) {
        Write-Host "  嵌入随包 Windows Yosys 运行时：$YosysSuiteDir"
        $toolsDir = Join-Path $releaseDir "tools"
        New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
        $yLib = Join-Path $YosysSuiteDir "lib"
        $yBin = Join-Path $YosysSuiteDir "bin"
        $yShare = Join-Path $YosysSuiteDir "share\yosys"
        $yExeSrc = Join-Path $yLib "yosys.exe"
        if (-not (Test-Path $yExeSrc)) { $yExeSrc = Join-Path $yBin "yosys.exe" }
        if (-not (Test-Path $yExeSrc)) { throw "未在 $YosysSuiteDir 中找到 yosys.exe" }
        Copy-Item -Force $yExeSrc (Join-Path $toolsDir "yosys.exe")
        foreach ($dllDir in @($yLib, $yBin)) {
            if (Test-Path $dllDir) {
                Get-ChildItem -Path $dllDir -Filter "*.dll" -File -ErrorAction SilentlyContinue | ForEach-Object {
                    Copy-Item -Force $_.FullName (Join-Path $toolsDir $_.Name)
                }
            }
        }
        $tclSub = Get-ChildItem -Path $yLib -Directory -Filter "tcl*" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($tclSub) {
            Copy-Item -Recurse -Force $tclSub.FullName (Join-Path $toolsDir $tclSub.Name)
            $libDst = Join-Path $releaseDir "lib"
            New-Item -ItemType Directory -Force -Path $libDst | Out-Null
            Copy-Item -Recurse -Force $tclSub.FullName (Join-Path $libDst $tclSub.Name)
        }
        if (Test-Path $yShare) {
            $shareDst = Join-Path $releaseDir "share\yosys"
            New-Item -ItemType Directory -Force -Path (Split-Path $shareDst) | Out-Null
            Copy-Item -Recurse -Force $yShare $shareDst
        }
        $yVer = (& (Join-Path $toolsDir "yosys.exe") -V 2>&1) -join " "
        $ySha = (Get-FileHash -Algorithm SHA256 (Join-Path $toolsDir "yosys.exe")).Hash.ToLowerInvariant()
        @{
            tool = "yosys"
            source = "YosysHQ oss-cad-suite-windows-x64-20261214"
            version = $yVer
            license = "ISC"
            bundled_executable_rel = "tools/yosys.exe"
            bundled_executable_sha256 = $ySha
        } | ConvertTo-Json -Depth 4 | Set-Content -Encoding UTF8 (Join-Path $releaseDir "bundled_tools_manifest.json")
    }

    $readmeContent = @"
双击“fpga_analyzer.exe”启动 FPGA HDL Static Analyzer V3 桌面工作台。本包已自包含全部 Qt 6 运行库与中文界面翻译，无需单独安装 Qt。
选择 RTL 源文件或通过“文件 -> 导入 EDA 工程”导入 Vivado (.xpr) / Quartus (.qsf) / Libero (.prj) 工程，支持关联 XDC/SDC/UCF 时序约束。
Verilog 规则采用 GJB 10157-2021（110 条，R-X-X 错误 / A-X-X 建议）；VHDL 规则采用 GJB 9765-2020（112 条，含时序约束冲突与周期覆盖检查）。
V3 原生 EDA 四区停靠工作台能力：
  - 左侧工程停靠栏：支持“工程浏览器”与“设计层次（设计单元 / 实例 | 类型 | 源文件）”双视图切换；
  - 中央源码编辑器：支持编码切换、多种等宽字体样式、行号栏内联缺陷指示点与行底纹高亮；
  - 右侧设计视图停靠栏：内置“FSM 状态机矢量图（支持缩放/适配/导出 SVG 与 PNG）”、“时钟与复位拓扑”与“模块复杂度”三视图；
  - 底部结果停靠栏：集成“消息日志”、“规则违规（含详情检查器、勾选导出 Word 问题单与右键结构化豁免）”、“代码规模与 8 项软件度量”与“豁免清单”；
  - “规则树”支持按章节可视化启用/禁用规则、一键仅强制 R 类门禁及导出 .fpga-lint.conf；
  - “分析 -> 安全自动修复预览”提供 Unified Diff 预览与一键落盘；“与历史 JSON 报告对比”支持增量回归追踪。
命令行工具 fpga_analyzer_cli.exe 额外支持 --eda-project、--constraints、--waivers、--mandatory-only、--diff-base、--cache-dir、--compare-report、--fail-on-regression、--fix-dry-run / --fix-apply。
支持系统：Windows 10（1903 及以上）/ Windows 11 x64。
"@
    [System.IO.File]::WriteAllText((Join-Path $releaseDir "使用说明.txt"), $readmeContent, [System.Text.UTF8Encoding]::new($false))

    $pythonCmd = Get-Command python -ErrorAction SilentlyContinue
    if (-not $pythonCmd) { $pythonCmd = Get-Command python3 -ErrorAction SilentlyContinue }
    if ($pythonCmd) {
        $buildInfoJson = & $pythonCmd.Source (Join-Path $repoDir "scripts\verify_windows_bundle.py") $releaseDir --architecture x64
        if ($LASTEXITCODE -ne 0) {
            throw "Windows 发布包完整性校验失败！"
        }
        [System.IO.File]::WriteAllText((Join-Path $releaseDir "构建信息.json"), ($buildInfoJson -join "`n") + "`n", [System.Text.UTF8Encoding]::new($false))
    } else {
        Write-Warning "未检测到 Python，跳过 verify_windows_bundle.py 自动校验。"
    }

    Write-Host "[6/6] 生成便携 ZIP 包、SHA-256 校验文件及可选安装包..."
    $zipPath = Join-Path $releaseRoot "$releaseName.zip"
    if (Test-Path $zipPath) { Remove-Item -Force $zipPath }
    Compress-Archive -Path $releaseDir -DestinationPath $zipPath -CompressionLevel Optimal
    $zipHash = (Get-FileHash -Algorithm SHA256 $zipPath).Hash.ToLowerInvariant()
    [System.IO.File]::WriteAllText("$zipPath.sha256", "$zipHash  $releaseName.zip`n", [System.Text.UTF8Encoding]::new($false))

    if (-not $SkipInstaller) {
        $iscc = Get-Command iscc -ErrorAction SilentlyContinue
        if (-not $iscc) {
            $defaultIscc = "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe"
            if (Test-Path $defaultIscc) { $iscc = Get-Item $defaultIscc }
        }
        if ($iscc) {
            $isccPath = if ($iscc -is [System.Management.Automation.CommandInfo]) { $iscc.Source } else { $iscc.FullName }
            Invoke-Checked $isccPath @(
                "/DAppVersion=$version",
                "/DSourceDir=$releaseDir",
                "/DOutputDir=$releaseRoot",
                (Join-Path $repoDir "installer\fpga_analyzer.iss")
            )
            $setupExe = Join-Path $releaseRoot "FPGA-HDL-Static-Analyzer-$version-Windows-x64-Setup.exe"
            if (Test-Path $setupExe) {
                $setupHash = (Get-FileHash -Algorithm SHA256 $setupExe).Hash.ToLowerInvariant()
                [System.IO.File]::WriteAllText("$setupExe.sha256", "$setupHash  $(Split-Path -Leaf $setupExe)`n", [System.Text.UTF8Encoding]::new($false))
                Write-Host "Inno Setup 安装包已生成：$setupExe"
            }
        } else {
            Write-Host "未检测到 Inno Setup 6 (ISCC.exe)，已生成便携 ZIP 包。如需构建 .exe 安装包，请安装 Inno Setup 6 后重新运行。"
        }
    }

    Write-Host "Windows Release 构建、测试与打包已完成："
    Write-Host "  目录：$releaseDir"
    Write-Host "  ZIP ：$zipPath"
} finally {
    Pop-Location
}
