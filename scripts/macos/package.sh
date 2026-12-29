#!/bin/bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
build="$(cd "$1" && pwd)"
out="$2"
mode="${3:---internal}"
[[ $# -le 3 && "$out" == /* && "$(uname -m)" == arm64 ]] || exit 64
case "$mode" in
  --internal) identity=-; suffix=-INTERNAL ;;
  --distribution)
    identity="${MAC_SIGN_IDENTITY:?Developer ID Application fingerprint required}"
    profile="${MAC_NOTARY_PROFILE:?Keychain profile required}"
    [[ "$identity" =~ ^[A-F0-9]{40}$ ]] || exit 65
    security find-identity -v -p codesigning | grep -F "$identity \"Developer ID Application:" >/dev/null || exit 65
    xcrun notarytool history --keychain-profile "$profile" >/dev/null
    suffix="" ;;
  *) exit 64 ;;
esac
runtime="$(cd "${FPGA_MAC_RUNTIME_ROOT:?runtime directory required}" && pwd)"
version="$("$build/fpga_analyzer_cli" --version | awk '{print $NF}')"
[[ "$version" == 3.3.0 ]] || exit 66
mkdir "$out"
name="FPGA-HDL-Static-Analyzer-$version-macOS-arm64$suffix"
base="$out/$name"
app="$base/FPGA HDL Static Analyzer.app"
cli="$base/fpga_analyzer_cli"
mkdir "$base"
ditto "$build/fpga_analyzer.app" "$app"
cp "$build/fpga_analyzer_cli" "$cli"
cp "$repo/THIRD_PARTY_NOTICES.md" "$base/"
tools="$app/Contents/Resources/tools"
(cd "$runtime" && python3 "$here/runtime.py" "$app")
clang -Os -arch arm64 -mmacosx-version-min=14.0 "$here/yosys-launch.c" -o "$tools/yosys"
python3 "$repo/scripts/verify_macos_bundle.py" "$app" --architecture arm64 --set-minimum-version > "$base/构建信息.json"
python3 - "$base/构建信息.json" "$cli" "$app" <<'PY'
import json, plistlib, subprocess, sys, re
from pathlib import Path
if json.load(open(sys.argv[1]))["minimumOS"] != "14.0":
    sys.exit("unexpected deployment target")
info = plistlib.loads((Path(sys.argv[3])/'Contents/Info.plist').read_bytes())
if info['CFBundleShortVersionString'] != '3.3.0' or info['CFBundleVersion'] != '3.3.0.2':
    sys.exit("unexpected bundle version")
load = subprocess.check_output(['otool','-arch','arm64','-l',sys.argv[2]], text=True)
if re.findall(r'\bminos (\S+)', load) != ['14.0']:
    sys.exit("unexpected CLI deployment target")
PY
sign_code() {
  if [[ "$mode" == --internal ]]; then
    codesign -f -s - "$1"
  else
    codesign -f --options runtime --timestamp -s "$identity" "$1"
    info="$(codesign -dv --verbose=4 "$1" 2>&1)"
    grep -q '^Authority=Developer ID Application:' <<<"$info"
    grep -q '^Timestamp=' <<<"$info"
    grep -q '(runtime)' <<<"$info"
  fi
  codesign --verify --strict "$1"
}
for item in "$tools"/lib/*.dylib "$tools"/yosys{,-core} "$app"/Contents/Frameworks/*.framework "$app"/Contents/PlugIns/*/*.dylib "$cli" "$app"; do
  sign_code "$item"
done
codesign --verify --deep --strict "$app"
python3 "$repo/scripts/verify_macos_bundle.py" "$app" --architecture arm64
if [[ "$mode" == --distribution ]]; then
  ditto -c -k --keepParent "$base" "$out/submission.zip"
  xcrun notarytool submit "$out/submission.zip" --wait --keychain-profile "$profile" --output-format json > "$out/notary.json"
  python3 -c 'import sys,json;sys.exit(json.load(sys.stdin)["status"]!="Accepted")' < "$out/notary.json"
  xcrun stapler staple "$app"
  xcrun stapler validate "$app"
  codesign --verify --deep --strict "$app"
  spctl --assess --type execute -vv "$app"
  spctl --assess --type execute -vv "$cli"
else
  echo '仅限内部验证，临时签名，未经 Apple 公证。' > "$base/使用说明.txt"
fi
ditto -c -k --sequesterRsrc --keepParent "$base" "$base.zip"
shasum -a 256 "$base.zip" > "$base.zip.sha256"
