#!/bin/bash
# Local Apple Silicon build. Only --distribution may submit to Apple.
set -euo pipefail
[[ "$(uname -sm)" == "Darwin arm64" && $# -le 1 ]] || exit 64
repo="$(cd "$(dirname "$0")/.." && pwd)"
qt="${QT_ROOT:?Set QT_ROOT to the official macOS Qt 6.8.3 prefix}"
export PATH="$qt/bin:$PATH"
[[ "$("$qt/bin/qmake" -query QT_VERSION)" == 6.8.3 ]] || exit 65
build="${MAC_BUILD_DIR:-$repo/build/macos-arm64-release}"
out="${MAC_OUTPUT_DIR:-$repo/releases/local-$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$(dirname "$out")"
args=()
if [[ -n "${MAC_COMPAT_SDK:-}" ]]; then
  test -f "$MAC_COMPAT_SDK/System/Library/Frameworks/AGL.framework/AGL.tbd"
  args+=("-DCMAKE_EXE_LINKER_FLAGS=-Wl,-F,$MAC_COMPAT_SDK/System/Library/Frameworks")
fi
cmake -S "$repo" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$qt" -DQt6_DIR="$qt/lib/cmake/Qt6" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
  -DFPGA_ENABLE_RUST:BOOL=ON -DFPGA_ANALYZER_BUILD_GUI:BOOL=ON -DBUILD_TESTING:BOOL=ON \
  ${args[@]+"${args[@]}"}
cmake --build "$build" --parallel "${MAC_BUILD_JOBS:-5}"
ctest --test-dir "$build" --no-tests=error --output-on-failure --parallel 2
exec bash "$repo/scripts/macos/package.sh" "$build" "$out" "${1:---internal}"
