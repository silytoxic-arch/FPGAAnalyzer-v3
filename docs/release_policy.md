# V3.3.0 本地构建与发布边界

本地构建不授权推送、打标签或发布。Windows 与 macOS 必须分别在同一提交上验证。版本 3.3.0，构建号 3.3.0.2，Windows PE 不应保留预发布标志。

## Apple Silicon 构建

1. 使用干净目录、CMake、Ninja、Rust、Python 3.10+、Xcode 工具和官方 Qt。通过 aqtinstall 3.3.0 执行 `aqt install-qt mac desktop 6.8.3 clang_64 -O "$PWD/qt" --archives qtbase qtsvg qttranslations qttools`。设置 QT_ROOT 指向 qt/6.8.3/macos。若当前 SDK 缺少 AGL，设置 MAC_COMPAT_SDK 指向含 AGL.tbd 的 MacOSX15.4.sdk，仅补充链接搜索目录。
2. 按 scripts/macos/runtime.lock 校验压缩包 SHA-256。将 YosysHQ/oss-cad-suite-build 的 2026-12-14 Darwin arm64 包解出到 FPGA_MAC_RUNTIME_ROOT 下的 deps/，保留 oss-cad-suite/libexec/yosys。不要复制该套件高系统版本的共享库。
3. 从 https://conda.anaconda.org/conda-forge/ 加锁文件中的 osx-arm64 路径取得五个包。将各 .conda 内 pkg 和 info 的 tar.zst 解出到同一根目录下 conda/包名/（tk、libffi、libzlib、readline、ncurses），保留 lib 和 info/licenses。脚本核对所有使用文件的相对路径和内容指纹。更换依赖必须重新验证来源、许可及实际最低系统要求。
4. 导出上述环境变量。运行 `bash scripts/build_macos.sh`，默认只产生 INTERNAL 临时签名验证包。MAC_BUILD_DIR 可指定独立构建目录，MAC_OUTPUT_DIR 必须是全新绝对路径。解压到含空格及中文的目录，验证 Cocoa、SVG、CLI 和 Yosys 合成。在真实 macOS 14 arm64 上重复运行，留存 sw_vers、架构、产物哈希、启动记录和合成结果。仅检查部署目标不能证明实机兼容。
5. 仅经授权后使用 --distribution，此操作会向 Apple 提交公证。MAC_SIGN_IDENTITY 为钥匙串中 Developer ID Application 的大写指纹，MAC_NOTARY_PROFILE 为预置 notarytool 钥匙串配置名。严禁在仓库保存凭据。嵌套代码须逐层签名并验证，公证 Accepted、应用票据装订及 Gatekeeper 检查完成后方可生成分发 ZIP。CLI 为独立可执行文件，在线验证其公证状态。失败目录及 submission.zip 禁止交付。最终 ZIP 需重新解压验签并在目标系统实测。打标签和正式发布另行审批。
