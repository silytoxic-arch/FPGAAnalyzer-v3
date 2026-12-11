#!/usr/bin/env python3
"""Inspect the actual shipped Mach-O dependencies; never infer support from Qt alone."""
import argparse
import json
import plistlib
import re
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument('app', type=Path)
parser.add_argument('--architecture', required=True)
parser.add_argument('--set-minimum-version', action='store_true')
args = parser.parse_args()
app = args.app.resolve()
info_path = app / 'Contents/Info.plist'
info = plistlib.loads(info_path.read_bytes())
if not (app/'Contents/MacOS'/info['CFBundleExecutable']).is_file():
    raise SystemExit('Missing application executable')
translation = app/'Contents/Resources/translations/qtbase_zh_CN.qm'
if not translation.is_file():
    raise SystemExit('Missing bundled Chinese Qt translation')
minimum = (0, 0)
binaries = 0
external = []
for path in app.rglob('*'):
    if not path.is_file() or path.is_symlink():
        continue
    kind = subprocess.check_output(['file', '-b', str(path)], text=True)
    if 'Mach-O' not in kind:
        continue
    if args.architecture not in kind:
        raise SystemExit(f'Wrong architecture: {path}: {kind}')
    binaries += 1
    commands = subprocess.check_output(['otool', '-l', str(path)], text=True)
    for value in re.findall(r'^\s*minos ([0-9.]+)', commands, re.M):
        version = tuple(map(int, value.split('.')))
        minimum = max(minimum, version)
    # otool -L includes LC_ID_DYLIB for a dylib. Its install identity is not
    # an external dependency loaded from that absolute path.
    own_ids = set(line.strip() for line in subprocess.check_output(
        ['otool', '-D', str(path)], text=True).splitlines()[1:])
    dependencies = subprocess.check_output(['otool', '-L', str(path)], text=True)
    for line in dependencies.splitlines()[1:]:
        name = line.strip().split(' (', 1)[0]
        if name in own_ids:
            continue
        if name.startswith('/') and not name.startswith(('/System/Library/', '/usr/lib/')):
            external.append([str(path.relative_to(app)), name])
if external:
    raise SystemExit(f'Unbundled non-system dependencies: {external}')
if not binaries or minimum == (0, 0):
    raise SystemExit('No verifiable Mach-O build versions found')
minimum_text = '.'.join(map(str, minimum))
if args.set_minimum_version:
    info['LSMinimumSystemVersion'] = minimum_text
    info_path.write_bytes(plistlib.dumps(info, sort_keys=False))
elif info.get('LSMinimumSystemVersion') != minimum_text:
    raise SystemExit('Bundle minimum OS does not match its shipped dependency floor')
print(json.dumps({'version': info['CFBundleShortVersionString'],
                  'architecture': args.architecture, 'minimumOS': minimum_text,
                  'machOBinariesChecked': binaries,
                  'nonSystemAbsoluteDependencies': external,
                  'bundledChineseQtTranslation': (app/'Contents/Resources/translations/qtbase_zh_CN.qm').is_file()},
                 ensure_ascii=False, indent=2))
