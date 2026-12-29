from pathlib import Path as P
import shutil,subprocess,sys,stat
app=P(sys.argv[1])
tools=app/'Contents/Resources/tools';lib=tools/'lib'
lib.mkdir(parents=True)
def run(*a):subprocess.run(a,check=True)
def out(*a):return subprocess.check_output(a,text=True)
# Keep only native code so inspection and signing cover the actual shipped architecture.
for d in ['Frameworks','PlugIns']:
 for p in (app/'Contents'/d).rglob('*'):
  if not p.is_file() or p.is_symlink():continue
  if 'universal' in out('file','-b',p):
   p.chmod(0o755);run('lipo',p,'-thin','arm64','-output',p)
   run('codesign','-f','-s','-',p)
parts={'libtcl8.6.dylib':'tk','libffi.8.dylib':'libffi','libz.1.3.2.dylib':'libzlib','libncurses.6.dylib':'ncurses','libtinfo.6.dylib':'ncurses','libreadline.8.3.dylib':'readline'}
import hashlib,json
files = [P('deps/oss-cad-suite/libexec/yosys')]
files.extend(P('conda')/pkg/'lib'/file for file,pkg in parts.items())
for directory in [P('conda/tk/lib/tcl8.6'), *(P('conda')/pkg/'info/licenses' for pkg in set(parts.values()))]:
    files.extend(p for p in directory.rglob('*') if p.is_file())
fingerprint = hashlib.sha256()
for p in sorted(files):
    if not p.resolve().is_relative_to(P.cwd()):
        sys.exit('runtime input outside dependency directory')
    fingerprint.update(str(p).encode()+b'\0'+hashlib.sha256(p.read_bytes()).digest())
if fingerprint.hexdigest() != 'bc898cda6389b505ca773a14a9a79ec23f11ac2fbd8f3d8d28a1c4065664f7be':
    sys.exit('runtime input mismatch')
for file,pkg in parts.items():
 src=P('conda')/pkg/'lib'/file
 shutil.copy2(src,lib/file)
shutil.copy2('deps/oss-cad-suite/libexec/yosys',tools/'yosys-core')
for p in [*lib.glob('*.dylib'),tools/'yosys-core']:
 p.chmod(0o755)
 ids=set(l.strip() for l in out('otool','-D',p).splitlines()[1:])
 opts=[]
 if p.parent==lib:opts+=['-id','@loader_path/'+p.name]
 for line in out('otool','-L',p).splitlines()[1:]:
  dep=line.strip().split(' (')[0]
  if dep in ids or dep.startswith(('/usr/lib/','/System/Library/')):continue
  key=P(dep).name
  if key=='libz.1.dylib':key='libz.1.3.2.dylib'
  if key not in parts:sys.exit("unknown dependency: "+key)
  opts+=['-change',dep,'@loader_path/'+('' if p.parent==lib else 'lib/')+key]
 run('install_name_tool',*opts,p)
 run('codesign','--force','--sign','-',p)
shutil.copytree('conda/tk/lib/tcl8.6',lib/'tcl8.6')
for pkg in set(parts.values()):
 src=P('conda')/pkg/'info/licenses'
 if src.exists():shutil.copytree(src,app.parent/'runtime-notices'/pkg)
# Set encoding inside the embedded Tcl interpreter only, before Yosys loads user projects.
with (lib/'tcl8.6/init.tcl').open('a',encoding='utf-8') as f:
 f.write('\n# FPGAAnalyzer passes UTF-8 source names and Tcl input on macOS.\nencoding system utf-8\n')
