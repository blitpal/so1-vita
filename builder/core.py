"""Builds so1.vpk from a disc image: the work behind builder/app.py, without any window.

Not run by hand: use builder/app.py. It works only inside the packaged app (builder/package.py), which has next to
this file's folder:
  build.json       flags, file lists and checksums, taken from the Makefile
  src/             the recompiler, its lists, tools, and the runtime sources that need the generated code
  obj/             the other runtime sources, already compiled (nothing from the game)
The compiler is VitaSDK, which is not in the package: the first build downloads the release named in VITASDK below from
its official page on GitHub (105 MB) and keeps the files that are needed.
Reads the disc image and the art folder or zip. Writes <out>/so1.vpk and <out>/so1/, and works in
%LOCALAPPDATA%/so1-vita-builder (see work_base), where the compiled game is kept so that the next build is quick."""
import ctypes, hashlib, json, os, shutil, struct, subprocess, sys, tarfile, threading, time, urllib.request, zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed

HOME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO_SIZE = 1150746624
ISO_SHA256 = 'c5311f1c833818043ba3c2d7ca88f2cddabde5f64315ec0d868fc56054e5766a'     # CRC32 6229A106
BOOT_SHA256 = 'db28d7fc418155a083e4166965afd93b7bd4d99ce67948587c773323f0e79979'
# The release that the runtime was compiled with; package.py checks that. The address and the checksum change together.
VITASDK = dict(size=104727676, sha256='99c626dc6821cbc87eef3e5ce0a8447b813041e9948adae6d444b6d9b8851174',
    url='https://github.com/vitasdk/autobuilds/releases/download/sdk-snapshot-20260825.611.1/vitasdk-bootstrap-x86_64-w64-mingw32.tar.bz2')
SHEETS = 'icons', 'camp', 'system', 'flags', 'battle'       # as in tools/make_ui_art.py
CHUNK = 1 << 20
NO_WINDOW = 0x08000000 | 0x00004000     # CREATE_NO_WINDOW, BELOW_NORMAL_PRIORITY_CLASS


class BuildError(Exception):
    """Something the user can act on: the text is shown as it is."""


class Cancelled(Exception): pass


# ---- the disc image -----------------------------------------------------------------------------

class Iso:
    """Reads single files out of an ISO 9660 image."""
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.size = os.fstat(self.f.fileno()).st_size
        self.f.seek(16 * 2048); self.pvd = self.f.read(2048)
        if self.pvd[:6] != b'\x01CD001':
            self.f.seek(0); magic = self.f.read(4); self.f.close()
            if magic in (b'CISO', b'ZISO', b'JISO') or magic[:3] == b'DAX':
                raise BuildError('This is a compressed disc image. Unpack it to a plain .iso first.')
            raise BuildError('This file is not a disc image (.iso).')
        self.disc_id = self.pvd[883:893].decode('ascii', 'replace').strip()     # ULUS-10374

    def close(self): self.f.close()

    def _dir(self, lba, size):
        self.f.seek(lba * 2048); d = self.f.read(size); i = 0
        while i < len(d):
            n = d[i]
            if not n: i = (i // 2048 + 1) * 2048; continue      # records don't cross sectors
            name = d[i + 33:i + 33 + d[i + 32]].split(b';')[0].decode('latin-1')
            if name not in ('\0', '\1'):
                yield name, struct.unpack_from('<I', d, i + 2)[0], struct.unpack_from('<I', d, i + 10)[0], bool(d[i + 25] & 2)
            i += n

    def listdir(self, path):
        at = struct.unpack_from('<I', self.pvd, 158)[0], struct.unpack_from('<I', self.pvd, 166)[0]
        for part in path.split('/'):
            for name, lba, size, isdir in self._dir(*at):
                if isdir and name.upper() == part.upper(): at = lba, size; break
            else: raise BuildError('The disc image has no folder %s.' % path)
        return {name: (lba, size) for name, lba, size, isdir in self._dir(*at) if not isdir}

    def find(self, path):
        folder, name = path.rsplit('/', 1)
        for n, at in self.listdir(folder).items():
            if n.upper() == name.upper(): return at
        raise BuildError('The disc image has no file %s.' % path)

    def read(self, path):
        lba, size = self.find(path); self.f.seek(lba * 2048)
        return self.f.read(size)


# ---- the compiler -------------------------------------------------------------------------------

def file_sha256(p):
    with open(p, 'rb') as f: return hashlib.file_digest(f, 'sha256').hexdigest()


def fetch_toolchain(base, files, check_stop=lambda: None, progress=lambda f, t: None, log=print):
    """Downloads VitaSDK, unless it is there, and unpacks the named files. Returns their folder in base."""
    name, size = VITASDK['url'].rsplit('/', 1)[1], VITASDK['size']
    key = hashlib.sha256('\n'.join([VITASDK['sha256'], *sorted(files)]).encode()).hexdigest()[:12]
    dst, arc = os.path.join(base, 'toolchain-' + key), os.path.join(base, name)
    if os.path.exists(os.path.join(dst, 'done')): return dst
    if not (os.path.exists(arc) and os.path.getsize(arc) == size and file_sha256(arc) == VITASDK['sha256']):
        part, error = arc + '.part', None
        for attempt in range(4):        # goes on where the last try stopped
            check_stop()
            if attempt: log('Download interrupted (%s), trying again' % error); time.sleep(2 * attempt)
            have = os.path.getsize(part) if os.path.exists(part) else 0
            if have > size: os.remove(part); have = 0
            try:
                if have < size:
                    q = urllib.request.Request(VITASDK['url'], headers={'User-Agent': 'so1-vita-builder', **({'Range': 'bytes=%d-' % have} if have else {})})
                    with urllib.request.urlopen(q, timeout=30) as r, open(part, 'ab' if r.status == 206 else 'wb') as f:
                        n = f.tell()
                        while d := r.read(1 << 18):
                            check_stop(); f.write(d); n += len(d); progress(.8 * n / size, 'Downloading VitaSDK (%d of %d MB)' % (n // 10**6, size // 10**6))
                    if n < size: error = 'connection closed'; continue
            except OSError as e: error = e; continue        # URLError and time-outs too
            if file_sha256(part) == VITASDK['sha256']: os.replace(part, arc); break
            os.remove(part); error = 'the file was damaged'
        else:
            raise BuildError('VitaSDK, the compiler for the Vita, could not be downloaded:\n%s\n\nCheck the internet connection and try again. You can also download\n%s\nyourself and put it in\n%s' % (error, VITASDK['url'], base))
        log('VitaSDK: downloaded, correct (SHA-256 %s)' % VITASDK['sha256'])
    shutil.rmtree(dst, ignore_errors=True)
    want = set(files); n = 0
    with tarfile.open(arc, 'r|bz2') as z:
        for m in z:
            check_stop()
            rel = m.name.removeprefix('vitasdk/')
            if rel not in want: continue        # only these names are ever written
            p = os.path.join(dst, *rel.split('/')); os.makedirs(os.path.dirname(p), exist_ok=True)
            if m.islnk(): shutil.copyfile(os.path.join(dst, *m.linkname.removeprefix('vitasdk/').split('/')), p)
            else:
                with z.extractfile(m) as s, open(p, 'wb') as f: shutil.copyfileobj(s, f, CHUNK)
            want.remove(rel); n += 1; progress(.8 + .2 * n / len(files), 'Unpacking VitaSDK')
    if want: raise BuildError('VitaSDK lacks files that are needed: %s' % ', '.join(sorted(want)[:3]))
    open(os.path.join(dst, 'done'), 'w').close(); os.remove(arc)
    return dst


# ---- the build ----------------------------------------------------------------------------------

def work_base():
    """The compiler cannot handle every letter in a folder name, so it works, and is itself copied to, where there are
    only plain ones: ProgramData if the user's name has others."""
    for v in 'LOCALAPPDATA', 'ProgramData':
        p = os.environ.get(v)
        if p and p.isascii(): return os.path.join(p, 'so1-vita-builder')
    raise BuildError('Windows has no folder for temporary files with only plain letters in its name.')


def free_memory():
    b = ctypes.create_string_buffer(64); struct.pack_into('<I', b, 0, 64)
    return struct.unpack_from('<Q', b, 16)[0] if ctypes.windll.kernel32.GlobalMemoryStatusEx(b) else 2 << 30


class Builder:
    """progress(fraction, text) and log(text) are called from this and other threads."""
    WEIGHT = dict(check=8, recompile=30, icons=1, portraits=12, ui=1, files=10, compile=90, pack=6, toolchain=25)

    def __init__(self, iso, art, out, files=True, progress=None, log=None):
        self.iso_path, self.art, self.out, self.files = iso, art, out, files
        self.on_progress, self.on_log = progress or (lambda f, t: None), log or print
        self.lock, self.procs, self.stop = threading.RLock(), set(), threading.Event()
        self.part, self.text = {}, ''

    # -- reporting and stopping
    def log(self, t):
        with self.lock: self.on_log(t)

    def step(self, name, part, text=None):
        with self.lock:
            self.part[name] = part
            if text: self.text = text
            total = sum(w for n, w in self.WEIGHT.items() if n != 'files' or self.files)
            self.on_progress(min(1, sum(self.WEIGHT[n] * p for n, p in self.part.items()) / total), self.text)

    def cancel(self):
        self.stop.set()
        with self.lock:
            for p in self.procs:
                # the compiler driver has children of its own
                subprocess.run(['taskkill', '/F', '/T', '/PID', str(p.pid)], capture_output=True, creationflags=NO_WINDOW)

    def check_stop(self):
        if self.stop.is_set(): raise Cancelled()

    # -- helpers
    def run(self, cmd, what):
        tmp = os.path.join(self.work, 'tmp'); root = os.environ.get('SystemRoot', r'C:\Windows')
        env = {'SystemRoot': root, 'PATH': root + r'\System32', 'TMP': tmp, 'TEMP': tmp, 'PYTHONIOENCODING': 'utf-8', 'PYTHONDONTWRITEBYTECODE': '1'}
        with self.lock:
            self.check_stop()
            p = subprocess.Popen(cmd, cwd=self.work, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=NO_WINDOW)
            self.procs.add(p)
        text = p.communicate()[0].decode('utf-8', 'replace').strip()
        with self.lock: self.procs.discard(p)
        self.check_stop()
        if p.returncode:
            self.log(text)
            raise BuildError('%s failed.\n%s' % (what, '\n'.join(text.splitlines()[-4:]) or 'Exit code %d' % p.returncode))
        return text

    def python(self, *args): return self.run([os.path.join(os.path.dirname(sys.executable), 'python.exe'), *args], args[0])
    def tool(self, name): return os.path.join(self.toolchain, 'bin', name + '.exe')
    def w(self, *p): return os.path.join(self.work, *p)

    def fresh(self, *p):
        """An empty folder inside the work folder."""
        p = self.w(*p); shutil.rmtree(p, ignore_errors=True); os.makedirs(p, exist_ok=True)
        return p

    # -- steps
    def check(self):
        self.step('check', 0, 'Checking the disc image')
        iso = Iso(self.iso_path)
        try:
            if iso.disc_id != 'ULUS-10374':
                raise BuildError('This is another game or version (%s).\nThe USA version of Star Ocean: First Departure is needed (ULUS-10374).' % (iso.disc_id or 'no disc ID'))
            bad = 'This disc image is not an exact copy of the USA disc: it was changed, or not read completely.\nPlease make a new copy from your disc.'
            if iso.size != ISO_SIZE: raise BuildError(bad + '\n\nSize: %d bytes, expected %d.' % (iso.size, ISO_SIZE))
            h, n = hashlib.sha256(), 0
            iso.f.seek(0)
            while d := iso.f.read(CHUNK):
                self.check_stop(); h.update(d); n += len(d)
                if not n % (CHUNK * 16): self.step('check', n / iso.size)
            if h.hexdigest() != ISO_SHA256: raise BuildError(bad + '\n\nSHA-256: %s\nexpected: %s' % (h.hexdigest(), ISO_SHA256))
            boot = iso.read('PSP_GAME/SYSDIR/BOOT.BIN')
            assert hashlib.sha256(boot).hexdigest() == BOOT_SHA256
            self.log('Disc image: correct (SHA-256 %s)' % h.hexdigest())
            return boot, {n: iso.read('PSP_GAME/' + n) for n in ('ICON0.PNG', 'PIC1.PNG')}, iso.find('PSP_GAME/USRDIR/so1pack.bin')[0] * 2048
        finally: iso.close(); self.step('check', 1)

    def prepare(self):
        """The work folder, for this version of the app only; older ones are removed."""
        self.info = json.load(open(os.path.join(HOME, 'build.json'), encoding='utf-8'))
        base = work_base()
        os.makedirs(base, exist_ok=True)
        import msvcrt
        self.lockfile = open(os.path.join(base, 'lock'), 'w')
        try: msvcrt.locking(self.lockfile.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError: self.lockfile.close(); raise BuildError('Another build is still running.')
        for n in os.listdir(base):
            if n.startswith('work-') and n != 'work-' + self.info['id']: shutil.rmtree(os.path.join(base, n), ignore_errors=True)
        self.work = os.path.join(base, 'work-' + self.info['id'])
        shutil.copytree(os.path.join(HOME, 'src'), self.work, dirs_exist_ok=True)
        shutil.copytree(os.path.join(HOME, 'obj'), self.w('obj'), dirs_exist_ok=True)
        self.fresh('tmp')

    def space(self):
        def need(p, n, what):
            free = shutil.disk_usage(p).free
            if free < n: raise BuildError('Not enough free space for %s:\n%s\n%d MB needed, %d MB free.' % (what, p, n >> 20, free >> 20))
        need(self.work, 700 << 20, 'temporary files')
        need(self.out, (1200 if self.files else 100) << 20, 'the result')

    def find_art(self):
        """Copies the art that can be used into the work folder. Returns the sets of pictures among it."""
        shutil.rmtree(self.w('art'), ignore_errors=True)
        for s in self.info['sets'] + ['ui_2x']: shutil.rmtree(self.w('portraits', s), ignore_errors=True)
        for p in ('assets/psp', 'assets/psp_2x'): self.fresh(p)
        for p in ('assets/launchicon.png', 'portraits.bin', 'uiart.bin'):
            if os.path.exists(self.w(p)): os.remove(self.w(p))
        if not self.art: self.log('Art: none chosen, the game shows its own pictures'); return []
        art = self.art
        if os.path.isfile(art):
            if not zipfile.is_zipfile(art): raise BuildError('The art must be a folder or a .zip file.')
            art = self.w('art')
            with zipfile.ZipFile(self.art) as z:
                for m in z.infolist():
                    self.check_stop()
                    if m.filename.lower().endswith(('.png', 'portraits.bin', 'uiart.bin')): z.extract(m, art)
            if not os.path.isdir(art): raise BuildError('There are no pictures in this .zip file.')
        tops = [art] + [e.path for e in os.scandir(art) if e.is_dir()]
        roots = tops + [os.path.join(t, n) for t in tops for n in ('portraits', 'assets', os.path.join('assets', 'psp'))]
        def look(*rel): return next((p for p in (os.path.join(r, *rel) for r in roots) if os.path.exists(p)), None)
        def take(src, *dst):
            os.makedirs(os.path.dirname(self.w(*dst)), exist_ok=True); shutil.copyfile(src, self.w(*dst))

        sets, used = [], []
        for s in self.info['sets']:
            import csv
            with open(self.w('portraits', s + '_sources.csv'), newline='') as f: files = [r['file'] for r in csv.DictReader(f)]
            have = {f: look(*f.split('/')) for f in files}
            missing = [f for f, p in have.items() if not p]
            if len(missing) == len(files): continue
            if missing: self.log('Art: %s left out, %d of %d pictures are missing (first: %s)' % (s, len(missing), len(files), missing[0])); continue
            for f, p in have.items(): take(p, 'portraits', *f.split('/'))
            sets.append(s); used.append('%s (%d pictures)' % (s, len(files)))
        ui = look('ui_2x')
        if ui:
            names = [n + e for n in SHEETS for e in ('_original.png', '_2x.png')]
            missing = [n for n in names if not os.path.exists(os.path.join(ui, n))]
            if missing: self.log('Art: ui_2x left out, missing: ' + ', '.join(missing))
            else:
                for n in names: take(os.path.join(ui, n), 'portraits', 'ui_2x', n)
                os.makedirs(self.w('portraits', 'ui_2x', 'pictures')); pics = os.path.join(ui, 'pictures')
                for n in os.listdir(pics) if os.path.isdir(pics) else []:
                    if n.endswith('.png'): take(os.path.join(pics, n), 'portraits', 'ui_2x', 'pictures', n)
                used.append('ui_2x')
        for name, magic, made in ('portraits.bin', b'SOP4', bool(sets)), ('uiart.bin', b'SOU1', 'ui_2x' in used):
            p = None if made else look(name)
            if not p: continue
            with open(p, 'rb') as f: ok = f.read(4) == magic
            if ok: take(p, name); used.append(name)
            else: self.log('Art: %s left out, it has the wrong format' % name)
        for n in 'ICON0', 'PIC1', 'SAVEICON':
            p = look('psp_2x', n + '.png')
            if p: take(p, 'assets', 'psp_2x', n + '.png'); used.append('psp_2x/%s.png' % n)
        p = look('launchicon.png')
        if p: take(p, 'assets', 'launchicon.png'); used.append('launchicon.png')
        if not used:
            raise BuildError('No art was found in:\n%s\n\nIt must have folders named like the sets: %s, ui_2x.' % (self.art, ', '.join(self.info['sets'])))
        self.log('Art: ' + ', '.join(used))
        return sets

    def recompile(self, boot):
        self.step('recompile', 0)
        if not os.path.exists(self.w('gen', 'done')):
            self.fresh('gen'); self.fresh('o')
            with open(self.w('BOOT.BIN'), 'wb') as f: f.write(boot)
            self.log(self.python('recomp/recomp.py', 'BOOT.BIN', 'gen').splitlines()[-1])
            open(self.w('gen', 'done'), 'w').close()
        self.step('recompile', 1)

    def game_files(self, boot):
        """The files that go to ux0:data/so1/. One that is there with the right size is kept."""
        iso = Iso(self.iso_path)
        try:
            todo = {'so1pack.bin': iso.find('PSP_GAME/USRDIR/so1pack.bin')}
            todo.update(('movie/' + n.lower(), at) for n, at in iso.listdir('PSP_GAME/USRDIR/movie').items())
            total, n = sum(s for _, s in todo.values()), 0
            dst = os.path.join(self.out, 'so1'); os.makedirs(os.path.join(dst, 'movie'), exist_ok=True)
            with open(os.path.join(dst, 'BOOT.BIN'), 'wb') as f: f.write(boot)
            for name, (lba, size) in todo.items():
                p = os.path.join(dst, *name.split('/'))
                if os.path.exists(p) and os.path.getsize(p) == size: n += size; continue
                iso.f.seek(lba * 2048); left = size
                try:
                    with open(p + '.part', 'wb') as f:
                        while left:
                            self.check_stop()
                            d = iso.f.read(min(CHUNK, left))
                            f.write(d); left -= len(d); n += len(d)
                            if not n >> 20 & 15: self.step('files', n / total)
                    os.replace(p + '.part', p)
                finally:
                    if os.path.exists(p + '.part'): os.remove(p + '.part')
            self.log('Game files: %d MB in %s' % (total >> 20, dst))
        finally: iso.close(); self.step('files', 1)

    def get_toolchain(self):
        base = os.path.dirname(self.work)
        self.toolchain = fetch_toolchain(base, self.info['toolchain'], self.check_stop, lambda f, t: self.step('toolchain', f, t), self.log)
        for n in os.listdir(base):      # those of other versions of the app
            if n.startswith('toolchain-') and n != os.path.basename(self.toolchain): shutil.rmtree(os.path.join(base, n), ignore_errors=True)
        self.step('toolchain', 1, 'Translating the game to C')

    def compile(self):
        src = sorted('gen/' + n for n in os.listdir(self.w('gen')) if n.startswith('code_') and n.endswith('.c')) + ['gen/table.c'] + self.info['compile']
        def one(s):
            o = 'o/%s.o' % os.path.basename(s)
            if not os.path.exists(self.w(o)):
                self.run([self.tool('arm-vita-eabi-gcc'), *self.info['cflags'], '-c', s, '-o', o + '.tmp'], 'Compiling ' + s)
                os.replace(self.w(o + '.tmp'), self.w(o))
        jobs = max(1, min(os.cpu_count() or 2, len(src), free_memory() // (400 << 20)))
        self.step('compile', 0, 'Compiling the game')
        self.log('Compiling %d files, %d at a time' % (len(src), jobs))
        self.pool(jobs, [lambda s=s: one(s) for s in src], lambda n: self.step('compile', n / len(src), 'Compiling the game (%d of %d)' % (n, len(src))))

    def pool(self, jobs, work, done=lambda n: None):
        """Runs all; after a failure stops the others and raises the first error."""
        first = None
        with ThreadPoolExecutor(jobs) as ex:
            fs = [ex.submit(f) for f in work]
            for n, f in enumerate(as_completed(fs), 1):
                try: f.result(); done(n)
                except BaseException as e:
                    if first is None:
                        first = e
                        for g in fs: g.cancel()
                        self.cancel()
        if first is not None: raise first

    def pack(self):
        self.step('pack', 0, 'Packing the vpk')
        i = self.info
        # the order of `make vita`: generated code, then the runtime
        gen = sorted(n for n in os.listdir(self.w('gen')) if n.startswith('code_') and n.endswith('.c')) + ['table.c']
        objs = ['o/%s.o' % n for n in gen] + ['o/%s.o' % os.path.basename(s) if s in i['compile'] else 'obj/%s.o' % os.path.basename(s) for s in i['sources']]
        def link(extra):
            with open(self.w('link.rsp'), 'w') as f: f.write('\n'.join(objs + extra))
            self.run([self.tool('arm-vita-eabi-gcc'), *i['link'], '@link.rsp', '-o', 'so1.elf', *i['libs']], 'Linking')
        link([])
        pad = int(self.python('tools/vita_gap.py', 'so1.elf'))
        if pad:
            with open(self.w('pad.c'), 'w') as f: f.write('__attribute__((used)) const char so1_segment_pad[%d] = { 1 };\n' % pad)
            self.run([self.tool('arm-vita-eabi-gcc'), '-c', 'pad.c', '-o', 'pad.o'], 'Compiling the padding')
            link(['pad.o'])
        self.step('pack', .5)
        self.run([self.tool('vita-elf-create'), 'so1.elf', 'so1.velf'], 'vita-elf-create')
        self.run([self.tool('vita-make-fself'), *i['fself'], 'so1.velf', 'eboot.bin'], 'vita-make-fself')
        self.run([self.tool('vita-mksfoex'), *i['sfo'], i['title'], 'param.sfo'], 'vita-mksfoex')
        add = [(p, p[len('assets/'):]) for p in i['art']] + [('template.xml', i['layout'])]
        add += [(p, p) for p in ('portraits.bin', 'uiart.bin') if os.path.exists(self.w(p))]
        self.run([self.tool('vita-pack-vpk'), '-s', 'param.sfo', '-b', 'eboot.bin', *(a for s, d in add for a in ('-a', s + '=' + d)), 'so1.vpk'], 'vita-pack-vpk')
        with zipfile.ZipFile(self.w('so1.vpk')) as z:       # a last look before it replaces an older one
            want = {'eboot.bin', 'sce_sys/param.sfo'} | {d for s, d in add}
            if z.testzip() or want - set(z.namelist()): raise BuildError('The finished vpk is damaged. Please try again.')
        dst = os.path.join(self.out, 'so1.vpk')
        shutil.copyfile(self.w('so1.vpk'), dst + '.part'); os.replace(dst + '.part', dst)
        self.step('pack', 1)
        return dst

    def build(self):
        """Does everything; returns the path of the vpk. Raises BuildError or Cancelled."""
        t = time.time(); self.lockfile = None
        try:
            boot, pics, pack = self.check()
            os.makedirs(self.out, exist_ok=True)
            self.prepare(); self.space()
            sets = self.find_art()
            for n, d in pics.items():
                with open(self.w('assets', 'psp', n), 'wb') as f: f.write(d)
            self.step('check', 1, 'Translating the game to C' + (' and copying its files' if self.files else ''))
            def tool(name, *args): self.step(name, 0); self.python(*args); self.step(name, 1)
            work = [self.get_toolchain, lambda: self.recompile(boot), lambda: tool('icons', 'tools/make_art.py', os.path.abspath(self.iso_path), str(pack))]
            if sets: work.append(lambda: tool('portraits', 'tools/make_portraits.py', 'portraits.bin', ','.join(sets)))
            else: self.step('portraits', 1)
            if os.path.isdir(self.w('portraits', 'ui_2x')): work.append(lambda: tool('ui', 'tools/make_ui_art.py', 'uiart.bin'))
            else: self.step('ui', 1)
            if self.files: work.append(lambda: self.game_files(boot))
            self.pool(len(work), work)
            self.compile()
            vpk = self.pack()
            self.step('pack', 1, 'Done')
            self.log('Finished in %d s: %s' % (time.time() - t, vpk))
            return vpk
        except OSError as e:
            if self.stop.is_set(): raise Cancelled()
            raise BuildError('Windows reported a problem with a file:\n%s' % e)
        finally:
            if self.lockfile: self.lockfile.close()
