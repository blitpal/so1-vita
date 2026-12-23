"""Packs the builder app for Windows: the .zip file that goes into a GitHub release.

Usage:   python builder/package.py [--msys2 DIR]
  --msys2 DIR   where MSYS2 is, with make, the mingw64 GCC and VitaSDK in it; default C:/msys64
Run it on Windows from any shell, after `make vita`, with a Python from python.org that has Pillow (it goes into the
package, so use a current one).

VitaSDK is not in the package: the app downloads the release named in builder/core.py. That must be the one installed here,
so this script downloads it too (105 MB, once) and compares. After installing another VitaSDK, change it there.

Reads the committed sources (git ls-files), the Makefile's settings (make buildinfo), VitaSDK and that Python. gen/ and
build/vita/ are used only to find out which headers and libraries the compiler needs.
Writes build/builder/SO1-Vita-Builder-<version>-windows.zip and the same as a folder, to try it.

Nothing made from the game may go in: only files that git knows, objects that do not include gen/, and Python's
own files are copied, and the finished folder is checked for the rest."""
import argparse, hashlib, json, os, re, shlex, shutil, subprocess, sys, zipfile
sys.dont_write_bytecode = True
import core
from concurrent.futures import ThreadPoolExecutor
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'build', 'builder')


def run(cmd, **k):
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, encoding='utf-8', errors='replace', **k)
    if p.returncode: sys.exit('%s\n%s%s' % (cmd, p.stdout, p.stderr))
    return p.stdout


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True); shutil.copyfile(src, dst)


def deps(text): return [d.replace('\\ ', ' ').replace('\\', '/') for d in re.split(r'(?<!\\)\s+', text.replace('\\\n', ' ').split(': ', 1)[1].strip())]


def main():
    a = argparse.ArgumentParser(); a.add_argument('--msys2', default='C:/msys64'); a = a.parse_args()
    if os.name != 'nt': sys.exit('This makes the Windows package and runs only on Windows.')
    import PIL
    if not os.path.exists('%s/bin/arm-vita-eabi-gcc.exe' % (sdk := a.msys2 + '/opt/vitasdk')): sys.exit('No VitaSDK in ' + sdk)
    mingw = a.msys2 + '/mingw64/bin/'
    menv = dict(os.environ, MSYSTEM='MINGW64', CHERE_INVOKING='1', PATH=os.path.normpath(mingw) + os.pathsep + os.environ['PATH'])
    text = run([a.msys2 + '/usr/bin/bash.exe', '-lc', 'make -s buildinfo'], env=menv)
    raw = dict(l.split('=', 1) for l in text.splitlines() if re.match(r'[a-z]+=', l))
    lists = {k: shlex.split(raw[k]) for k in ('cflags', 'cxxflags', 'sources', 'libs', 'fself', 'sfo', 'art', 'sets')}
    if raw['commit'].endswith('-dirty'): print('Warning: there are changes that are not committed; the log on the Vita will say "dirty".')

    tag = 'v' + raw['version']       # with the commit when it is not the tagged one
    label = tag if raw['commit'] == tag else '%s (%s)' % (tag, raw['commit'])
    name = 'SO1-Vita-Builder-' + raw['version']
    top = os.path.join(OUT, name); shutil.rmtree(top, ignore_errors=True)
    t = lambda *p: os.path.join(top, *p)
    # -- our sources, as far as they are needed there
    gcc, env = sdk + '/bin/arm-vita-eabi-gcc.exe', dict(os.environ)
    os.makedirs(t('obj'))
    def compile_one(s):
        flags = lists['cxxflags'] if s.endswith('.cpp') else lists['cflags']
        cc = gcc.replace('gcc.exe', 'g++.exe') if s.endswith('.cpp') else gcc
        d = deps(run([cc, *flags, '-M', s], env=env))
        if any(x.startswith('gen/') for x in d): return s, d
        run([cc, *flags, '-c', s, '-o', t('obj', os.path.basename(s) + '.o')], env=env)
        return s, None
    with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) - 2)) as ex: res = list(ex.map(compile_one, lists['sources']))
    later = [s for s, d in res if d]        # these include gen/: compiled on the user's computer
    assert set(later) == {'runtime/hle.c', 'runtime/hooks.c'}, later
    assert len({os.path.basename(s) for s in lists['sources']}) == len(lists['sources'])
    tracked = run(['git', 'ls-files', '-z']).split('\0')
    sources = [f for f in tracked if re.fullmatch(r'recomp/[^/]+\.(py|txt)|runtime/[^/]+\.h|tools/(make_art|make_portraits|make_ui_art|vita_gap)\.py|portraits/[^/]+\.csv|assets/sce_sys/livearea/contents/version_box\.png', f)]
    for f in sources + later: copy(os.path.join(ROOT, f), t('src', f))
    copy(os.path.join(ROOT, 'build/vita/template.xml'), t('src/template.xml'))
    for f in 'app.py', 'core.py': copy(os.path.join(ROOT, 'builder', f), t('app', f))

    # -- the compiler: a list of what the app needs of it: the programs (some are hard links to another), the headers these
    # sources use, the libraries the linker opens
    need = {'bin/%s.exe' % n for n in ('arm-vita-eabi-gcc', 'arm-vita-eabi-gcc-' + run([gcc, '-dumpversion']).strip(), 'vita-elf-create', 'vita-make-fself', 'vita-mksfoex', 'vita-pack-vpk')}
    lib = os.path.dirname(run([gcc, '-print-libgcc-file-name']).strip())
    lib = os.path.relpath(lib, sdk).replace('\\', '/')
    need |= {lib + '/cc1.exe', lib + '/collect2.exe', 'arm-vita-eabi/bin/as.exe', 'arm-vita-eabi/bin/ld.exe', 'arm-vita-eabi/bin/ld.bfd.exe'}
    for s in later + ['gen/code_00.c', 'gen/table.c']:
        need |= {os.path.relpath(d, sdk).replace('\\', '/') for d in deps(run([gcc, *lists['cflags'], '-M', s])) if os.path.isabs(d)}
    link = ['-Wl,-q', '-fno-use-linker-plugin']    # the plugin is only for LTO and the app does not have it
    libs = [l for l in lists['libs'] if l != '-lm'] + ['-lstdc++', '-lm']      # as g++ orders them
    objs = ['build/vita/gen/' + n for n in sorted(os.listdir(os.path.join(ROOT, 'build/vita/gen'))) if n.endswith('.o') and n != 'table.o'] + ['build/vita/gen/table.o'] + ['build/vita/%s.o' % os.path.splitext(s)[0] for s in lists['sources']]
    trace = run([gcc, *link, *objs, '-o', os.path.join(OUT, 'trace.elf'), *libs, '-Wl,--trace']); os.remove(os.path.join(OUT, 'trace.elf'))
    sdk_abs = os.path.abspath(sdk)
    for l in trace.splitlines():
        p = os.path.abspath(re.sub(r'^\((.*?)\).*$', r'\1', l.strip()))
        if p.lower().startswith((sdk_abs + os.sep).lower()) and os.path.isfile(p): need.add(os.path.relpath(p, sdk_abs).replace('\\', '/'))
    need, tc = sorted(need), core.fetch_toolchain(OUT, need)
    for f in need:
        if core.file_sha256(sdk + '/' + f) != core.file_sha256(os.path.join(tc, f)): sys.exit('The VitaSDK here is not the one in builder/core.py: %s differs' % f)

    # -- Python with tkinter and Pillow; the ._pth file keeps it apart from any other Python on the computer
    py, ver = sys.base_prefix, 'python%d%d' % sys.version_info[:2]
    for f in 'python.exe', 'pythonw.exe', 'python3.dll', ver + '.dll', 'vcruntime140.dll', 'vcruntime140_1.dll', 'LICENSE.txt': copy(os.path.join(py, f), t('python', f))
    skip = shutil.ignore_patterns('__pycache__', 'test', 'tests', 'idlelib', 'ensurepip', 'site-packages', 'turtledemo', 'pydoc_data', 'venv', '_pyrepl', 'nmake', '*.lib', '*.ico', '*.cat', '_test*', '_ctypes_test*', '*sqlite3*')
    for d in 'Lib', 'DLLs', 'tcl': shutil.copytree(os.path.join(py, d), t('python', d), ignore=skip)
    pil = os.path.dirname(PIL.__file__)
    shutil.copytree(pil, t('python/Lib/site-packages/PIL'), ignore=shutil.ignore_patterns('__pycache__', '_avif*', '_webp*', '*.pyi'))
    info = os.path.join(os.path.dirname(pil), 'pillow-%s.dist-info' % PIL.__version__)
    shutil.copytree(info, t('python/Lib/site-packages', os.path.basename(info)))
    with open(t('python', ver + '._pth'), 'w') as f: f.write('Lib\nDLLs\nLib\\site-packages\n')

    # -- the launcher and its icon, drawn here: a card with an arrow into it
    from PIL import Image, ImageDraw
    im = Image.new('RGBA', (512, 512)); d = ImageDraw.Draw(im)
    d.rounded_rectangle((24, 24, 488, 488), 96, fill=(28, 44, 92, 255))
    d.rounded_rectangle((120, 300, 392, 400), 24, outline=(255, 255, 255, 255), width=28)
    d.rectangle((150, 280, 362, 330), fill=(28, 44, 92, 255))
    d.rectangle((236, 100, 276, 250), fill=(120, 200, 255, 255)); d.polygon(((176, 230), (336, 230), (256, 336)), fill=(120, 200, 255, 255))
    im.resize((64, 64), Image.Resampling.LANCZOS).save(t('app/icon.png'))
    ico, rc, res_o = (os.path.join(OUT, n) for n in ('icon.ico', 'icon.rc', 'icon.o'))
    im.save(ico, sizes=[(n, n) for n in (16, 24, 32, 48, 64, 128, 256)])
    with open(rc, 'w') as f: f.write('1 ICON "icon.ico"\n')
    run([mingw + 'windres.exe', '-I', 'build/builder', 'build/builder/icon.rc', 'build/builder/icon.o'], env=menv)
    run([mingw + 'gcc.exe', '-O2', '-s', '-municode', '-mwindows', '-static', 'builder/launcher.c', 'build/builder/icon.o', '-o', t('SO1 Vita Builder.exe')], env=menv)
    for p in ico, rc, res_o: os.remove(p)

    # -- licences and what the app has to know
    for f in 'LICENSE', 'THIRD_PARTY.md': copy(os.path.join(ROOT, f), t('licences', f))
    for f in tracked:
        if re.match(r'third_party/.*/COPYING', f): copy(os.path.join(ROOT, f), t('licences', f.split('/')[1] + '-' + os.path.basename(f)))
    # Tcl/Tk's own are in python/tcl, Pillow's in its .dist-info; the page has those of OpenSSL, libffi and the like
    copy(os.path.join(py, 'Doc/html/license.html'), t('licences/python-and-its-libraries.html'))
    lic = a.msys2 + '/mingw64/share/licenses/'
    copy(lic + 'crt/COPYING.MinGW-w64-runtime.txt', t('licences/launcher-mingw-w64-runtime.txt'))
    copy(lic + 'gcc-libs/COPYING.RUNTIME', t('licences/launcher-and-obj-gcc-runtime-exception.txt'))
    with open(t('README.txt'), 'w', encoding='utf-8', newline='\r\n') as f:
        f.write('SO1 Vita Builder %s\n\n1. Unpack the whole .zip file to a folder.\n2. Start "SO1 Vita Builder.exe" and choose your disc image of Star Ocean: First Departure (USA, ULUS-10374).\n'
                '3. Optional: choose a folder or .zip with larger art.\n4. Press Build. It takes a few minutes and shows what to copy to the Vita.\n\n'
                'The first build downloads the compiler, VitaSDK, from its official page on GitHub (105 MB, https://github.com/vitasdk).\n'
                'The app contains nothing from the game. What it makes contains the game: keep it to yourself.\n'
                'Temporary files: %%LOCALAPPDATA%%\\so1-vita-builder (safe to delete).\nMore: https://github.com/blitpal/so1-vita\n' % raw['version'])
    h = hashlib.sha256((raw['cflags'] + core.VITASDK['sha256']).encode())
    for d, _, fs in sorted((d, _, sorted(fs)) for x in ('src', 'obj') for d, _, fs in os.walk(t(x))):
        for n in fs:
            h.update(os.path.relpath(os.path.join(d, n), top).encode()); h.update(open(os.path.join(d, n), 'rb').read())
    data = {'id': h.hexdigest()[:12], 'version': raw['version'], 'label': label, 'toolchain': need, 'compile': later, 'link': link, 'title': raw['title'], 'layout': raw['layout']}
    data.update({k: lists[k] for k in ('cflags', 'sources', 'fself', 'sfo', 'art', 'sets')}, libs=libs)
    with open(t('build.json'), 'w', encoding='utf-8') as f: json.dump(data, f, indent=1)

    # -- nothing from the game
    files = [os.path.relpath(os.path.join(d, n), top).replace('\\', '/') for d, _, fs in os.walk(top) for n in fs if not n.endswith('.pyc')]     # an editor may run the new Python meanwhile
    for f in files:
        if re.search(r'\.(bin|iso|vpk|pmf|velf|elf|self|sfo)$|(^|/)(gen|code_\d+)\b', f, re.I): sys.exit('This must not be in the package: ' + f)
        if f.lower().endswith('.png') and f not in ('app/icon.png', 'src/assets/sce_sys/livearea/contents/version_box.png') and not f.startswith('python/'): sys.exit('A picture that must not be in the package: ' + f)
        if f.startswith('obj/') and (m := re.search(r'^[0-9a-f]+ [TtDdRr] (orig_)?f_[0-9A-F]{8}$', run([sdk + '/bin/arm-vita-eabi-nm.exe', t(f)]), re.M)): sys.exit('%s has a function of the game: %s' % (f, m[0]))
    zp = top + '-windows.zip'
    with zipfile.ZipFile(zp, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for f in files: z.write(t(f), name + '/' + f)
    print('%d files, %d MB; zip %.1f MB\n%s\nSHA-256 %s' % (len(files), sum(os.path.getsize(t(f)) for f in files) >> 20, os.path.getsize(zp) / 1e6, zp, hashlib.sha256(open(zp, 'rb').read()).hexdigest()))


main()
