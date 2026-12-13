#!/usr/bin/env python3
"""The simulated dongle and Mac behind tests/test_verify_fm.py and tests/test_verify_reader.py; host only.

The dongle is the shared firmware simulator tests/web_sim.mjs, driven through tests/web_sim_bridge.mjs as
tests/test_browser.py drives it, set up like a seeded card: td-sample.iso in the image list and in /tdongle/images, and
the synthetic answer set debian-preseed-test (its manifest from tests/answers) presentable and present as a folder in
/tdongle/answers. The Mac is FakeMac: its eject sets the simulator's `ejected`; the reader volume is a temporary
directory; ejecting it ends reader mode through the bridge (or, to test that failure, does not), after copying what
"macOS" wrote into /tdongle/fm-test onto the simulated card, plus an AppleDouble file and a .fseventsd at the root as
macOS adds them. A fake clock lets every wait pass at once. No serial port, no diskutil, no disk, nothing typed.
"""
import base64
import contextlib
import io
import json
import subprocess
import sys
import time
import types
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
BRIDGE = ROOT / 'tests' / 'web_sim_bridge.mjs'
sys.path.insert(0, str(ROOT / 'tools'))
with patch.dict(sys.modules, {'serial': types.SimpleNamespace(SerialException=OSError, Serial=None),
                              'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import make_samples  # noqa: E402
    import verify_fm  # noqa: E402
    import verify_reader  # noqa: E402

SET = verify_fm.SET
ISO = verify_fm.ISO
ISO_BYTES = dict(make_samples.samples())[ISO]
SMALL_UPLOADS = (('empty.bin', 0, ''), ('one.txt', 1, ''), ('with space.txt', 99, ''),
                 ('中文 文件.bin', 50 * 1024, 'resume'), ('emoji 🙂.bin', 3000, ''))
SMALL_RW = (('reader-ascii.txt', 40), ('reader 空格 中文.txt', 300), ('reader-🙂.bin', 6000))


# Replies of main/main.c to commands the page never sends, so web_sim.mjs has no row for them.
LOCAL = {'ping': ['pong td-usb-tool/0.7']}


def sim_set(manifest, files):
    """An answer.json (tests/answers) as web_sim's answer sets describe one."""
    out = []
    for v in manifest['vars']:
        x = {'key': v['key'], 'kind': v.get('kind', 'text'), 'label': v['label'], 'max': v['max'],
             'chars': v.get('chars', ''), 'choices': v.get('choices', [])}
        if 'min' in v:
            x['min'] = v['min']
        if 'default' in v:
            x['def'] = str(v['default'])
        out.append(x)
    return {'name': manifest['name'], 'label': manifest['label'], 'image': manifest.get('image', ''), 'files': files,
            'target': manifest['summary']['target'], 'destructive': manifest['summary']['destructive'], 'vars': out}


class Sim:
    """One web_sim.mjs dongle; ask() and hold() stand for verify_fm.Link's. replies: (command, its lines, or None when
    the port was away and the command never ran), every command the check sent, in order. hooks: callables (sim, cmd)
    run before each command; one that returns True is done and removed."""

    def __init__(self):
        self.proc = subprocess.Popen(['node', str(BRIDGE)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, bufsize=1, encoding='utf-8')
        self.call(op='init', source='usb', payload=None)
        self.hooks, self.replies = [], []
        self.seed()

    def call(self, **req):
        self.proc.stdin.write(json.dumps(req) + '\n')
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError('web_sim_bridge exited: ' + self.proc.stderr.read())
        resp = json.loads(line)
        if not resp.get('ok'):
            raise RuntimeError('web_sim_bridge: %s' % resp.get('error'))
        return resp

    def close(self):
        if self.proc.poll() is None:
            self.proc.stdin.close()
            self.proc.wait(timeout=5)
        self.proc.stdout.close()
        self.proc.stderr.close()

    def set(self, **fields):
        self.call(op='set', fields=fields)

    def state(self):
        return self.call(op='get')['state']

    def fm_add(self, path, data):
        self.call(op='fm_add', path=path, b64=base64.b64encode(data).decode('ascii'))

    def fm_file(self, path):
        r = self.call(op='fm_file', path=path)
        return None if r.get('missing') else base64.b64decode(r['b64'])

    def quiet(self, cmd):
        """A command of the test's own (set-up, inspection): not one of the check's replies."""
        return self.call(op='handle', cmd=cmd)['lines']

    def seed(self):
        self.set(images=[{'id': ISO, 'cdrom': True, 'bytes': len(ISO_BYTES), 'rw': False, 'disc': 'auto',
                          'name': 'T-Dongle sample CD'},
                         {'id': 'td-scratch.img', 'cdrom': False, 'bytes': 8 << 20, 'rw': True, 'disc': '-',
                          'name': 'T-Dongle scratch disk'}], invalid=0)
        self.fm_add('/images/' + ISO, ISO_BYTES)
        folder = ROOT / 'tests' / 'answers' / SET
        files = sorted(p for p in folder.iterdir() if p.is_file())
        self.set(**{'answerSets.' + SET: sim_set(json.loads((folder / 'answer.json').read_text()), len(files))})
        self.quiet('fm cd /answers')
        self.quiet('fm mkdir ' + SET)
        for p in files:
            self.fm_add('/answers/%s/%s' % (SET, p.name), p.read_bytes())
        self.set(fmCwd=None, fmMounted=False)
        self.call(op='clear_log')

    # ---- verify_fm.Link's interface ----

    def ask(self, cmd, timeout=8, disconnect=False):
        for hook in list(self.hooks):
            if hook(self, cmd):
                self.hooks.remove(hook)
        if cmd in LOCAL:  # a command web_sim.mjs (the page's simulator) does not have
            self.replies.append((cmd, LOCAL[cmd]))
            return LOCAL[cmd] + ['#done ' + cmd]
        r = self.call(op='handle', cmd=cmd)
        if r['switched'] and not r['done']:  # USB re-enumerated outside a command: the port was away
            self.replies.append((cmd, None))
            if disconnect:
                return []
            raise RuntimeError('the USB console went away (simulated re-enumeration)')
        self.replies.append((cmd, r['lines']))
        return r['lines'] + [r['done']]

    def hold(self):
        return contextlib.nullcontext()

    def sent(self):
        return [c for c, _ in self.replies]


class FakeMac:
    """macOS for the checks: eject, and the reader disk as the directory root."""

    def __init__(self, sim, root=None):
        self.sim, self.root = sim, Path(root) if root else None
        self.gone = False         # macOS ejected the reader disk: it stays away until reader mode ends
        self.stay = False         # the dongle ignores the eject (stays in reader mode)
        self.writable_ro = False  # macOS mounts the read-only reader read-write (a write protection not honoured)
        self.events = []

    def eject_all(self):
        self.events.append('eject all')
        self.sim.set(ejected=True)

    def reader_volume(self, size):
        mode = self.sim.state()['reader']
        if mode == 'off':
            self.gone = False
            return None
        if self.gone:
            return None
        rw = mode == 'rw'
        if rw:
            (self.root / '.fseventsd').mkdir(exist_ok=True)
        return {'Whole': 'disk7', 'MediaName': 'TF card reader', 'BusProtocol': 'USB', 'Internal': False, 'Size': size,
                'WritableMedia': rw, 'MountPoint': str(self.root), 'WritableVolume': rw or self.writable_ro,
                'FilesystemType': 'exfat'}

    def mounted_read_only(self, path):
        return self.sim.state()['reader'] == 'ro' and not self.writable_ro

    def eject_disk(self, info):
        self.events.append('eject reader')
        if self.sim.state()['reader'] == 'rw':
            self.copy_area()
        if self.stay:  # the disk is gone from the Mac, the dongle stays in reader mode
            self.gone = True
            self.sim.set(ejected=True)
        else:          # reader mode ends: the next reader mode is a new disk
            self.sim.call(op='reader_eject')

    def copy_area(self):
        """What macOS wrote into /tdongle/fm-test reaches the simulated card (with an AppleDouble file of its own)."""
        area = self.root / 'tdongle' / 'fm-test'
        if not area.is_dir():
            return
        files = sorted(p for p in area.iterdir() if p.is_file())
        if files:
            (area / ('._' + files[0].name)).write_bytes(b'\x00\x05\x16\x07' + bytes(4092))
        self.sim.set(reader='off')  # the simulator's own file commands, as the card's state after the computer wrote
        try:
            if self.sim.quiet('fm cd /fm-test')[0].startswith('fm cd ESP_ERR'):
                self.sim.quiet('fm cd /')
                self.sim.quiet('fm mkdir fm-test')
            for p in sorted(area.iterdir()):
                if p.is_file():
                    self.sim.fm_add('/fm-test/' + p.name, p.read_bytes())
        finally:
            self.sim.set(reader='rw', fmCwd=None, fmMounted=False)

    def card(self, refs):
        """The reader volume as the seeded card: every seeded file under tdongle/."""
        for rel, data in refs:
            path = self.root / 'tdongle' / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)


class Clock:
    """A fake time module: monotonic advances only by sleep; wall time is real."""

    def __init__(self):
        self.now = 0.0

    def sleep(self, seconds):
        self.now += seconds

    def module(self):
        return types.SimpleNamespace(monotonic=lambda: self.now, sleep=self.sleep, time=time.time,
                                     localtime=time.localtime)


def run_fm(sim, mac, argv, uploads=None):
    """verify_fm.main(argv) against sim and mac: (exit code, output)."""
    out, clock = io.StringIO(), Clock()
    with patch.object(verify_fm, 'Link', lambda: sim), patch.object(verify_fm, 'eject', mac.eject_all), \
            patch.object(verify_fm, 'time', clock.module()), \
            patch.object(verify_fm, 'UPLOADS', uploads or verify_fm.UPLOADS), contextlib.redirect_stdout(out):
        code = verify_fm.main(argv)
    return code, out.getvalue()


def run_reader(sim, mac, argv, rw_files=None):
    """verify_reader.main(argv) against sim and mac: (exit code, output)."""
    out, clock = io.StringIO(), Clock()
    t = clock.module()
    with patch.object(verify_reader, 'Link', lambda: sim), patch.object(verify_reader, 'eject_all', mac.eject_all), \
            patch.object(verify_reader, 'reader_volume', mac.reader_volume), \
            patch.object(verify_reader, 'eject_disk', mac.eject_disk), \
            patch.object(verify_reader, 'mounted_read_only', mac.mounted_read_only), \
            patch.object(verify_reader, 'time', t), patch.object(verify_fm, 'time', t), \
            patch.object(verify_reader, 'RW_FILES', rw_files or verify_reader.RW_FILES), contextlib.redirect_stdout(out):
        code = verify_reader.main(argv)
    return code, out.getvalue()


def writes_outside(replies, area='/fm-test'):
    """Every card write the check sent that took effect outside area, following the link's directory as the dongle
    confirmed it (`fm cwd=`): [(command, directory, reply)]. A write the dongle met with why=no-cwd did nothing; one
    sent while the port was away never ran. put/commit count as outside unless their handle came from an `fm up` in
    the area that the dongle accepted."""
    inside = lambda p: p is not None and (p == area or p.startswith(area + '/'))  # noqa: E731
    cwd, handles, out = None, set(), []
    for cmd, lines in replies:
        if lines is None:
            continue
        w = cmd.split(' ')
        here = lambda word: None if cwd is None else ('' if cwd == '/' else cwd) + '/' + word.replace('|', ' ')  # noqa: E731
        if w[0] == 'fm' and len(w) > 2 and not any(' why=no-cwd' in l for l in lines):
            if w[1] in ('mkdir', 'rm', 'abort', 'up', 'mv'):
                targets = [here(w[2])]
                if w[1] == 'mv':
                    dst = w[3].replace('|', ' ')
                    targets.append(dst if dst.startswith('/') else here(w[3]))
                if not all(inside(t) for t in targets):
                    out.append((cmd, cwd, lines))
                elif w[1] == 'up':
                    h = verify_fm.head(lines, 'up')
                    if h.get('err') == 'ESP_OK':
                        handles.add(h['h'])
            elif w[1] in ('put', 'commit') and w[2] not in handles:
                out.append((cmd, cwd, lines))
        for line in lines:
            if line.startswith('fm cwd='):
                cwd = None if line == 'fm cwd=-' else line[len('fm cwd='):].replace('|', ' ')
            elif ' why=no-cwd' in line:
                cwd = None
    return out


# Commands no check may ever send (typing, NVS, flashing, switching what it does not own).
NEVER = ('hid run', 'hid key', 'hid type', 'hid move', 'hid click', 'hid wheel', 'trace clear', 'tools', 'download',
         'reboot', 'seed-samples', 'activate', 'select', 'reinsert', 'bt ')
