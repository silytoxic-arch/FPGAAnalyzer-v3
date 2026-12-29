"""Make the Qt app relocatable for both upstream Qt and Homebrew layouts."""
from pathlib import Path
import subprocess
import sys

app = Path(sys.argv[1]) / "Contents"
def ensure_rpath(binary, desired, remove=()):
    metadata = subprocess.check_output(["otool", "-arch", sys.argv[2], "-l", binary], text=True)
    paths = {s.strip().split(" (offset")[0][5:] for s in metadata.splitlines()
             if s.strip().startswith("path ")}
    changes = []
    for p in remove:
        if p in paths:
            changes.extend(["-delete_rpath", p])
    if desired not in paths:
        changes.extend(["-add_rpath", desired])
    if changes:
        subprocess.run(["install_name_tool", *changes, binary], check=True)

ensure_rpath(app / "MacOS/fpga_analyzer", "@executable_path/../Frameworks")
for plugin in ("platforms/libqcocoa.dylib", "styles/libqmacstyle.dylib"):
    ensure_rpath(app / "PlugIns" / plugin, "@loader_path/../../Frameworks",
                 ("@loader_path/../../../../lib", "@loader_path/../../lib"))
