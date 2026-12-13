#!/usr/bin/env python3
"""Device check of the card's file manager (v0.7, the `fm` commands) over the USB console of an unlocked Mac.

It writes on the TF card only inside /tdongle/fm-test, which it creates and removes again. Every command goes through
Session.send(), whose guard refuses, before anything reaches the port, every command that is not this check's: no
`hid run|key|type`, nothing that erases NVS, no `mount ... rw`, and a card write (`fm mkdir|rm|mv|up|put|commit|abort`)
only for a path inside /tdongle/fm-test (resolved against the directory the dongle last confirmed) or an upload handle
that an `fm up` there returned. The two refusal probes are the only exceptions, each sent only while `status` shows the
lock it probes in place, and each harmless even if the lock it probes were broken: `fm up td-sample.iso <size> 00000000
replace` in /images while LUN 0 presents that image (an accepted one would only start a hidden temporary file, which
`fm abort td-sample.iso` removes again, and is reported as a failure; the image itself is never touched), and `fm mkdir
fm-test-probe` inside the presented answer set (undone with `fm rm fm-test-probe` should the dongle ever accept it, and
reported as a failure). The port name, the USB serial number and the chip's MAC never appear in the output.

  verify_fm.py --write fm-test [--keep --out DIR] [--ephemeral-secrets]
  verify_fm.py --clean fm-test

--write, in order:
  1. Start: `status` (power-on image, LUN 0, answer disk, tools, reader mode off, heap) and `fm` (no upload active);
     `fm clock <local seconds>`; `fm cd /`; `fm` says write=ok (a card found dirty stops the check before any
     write); a /tdongle/fm-test left by an earlier run is emptied and removed; `fm mkdir fm-test`; `fm cd /fm-test`.
  2. Uploads as the page makes them (web/control.js upload): SHA-256, `fm stat` (not there yet), `fm up <name> <size>
     <id8>`, `fm put <h> <have> <base64>` lines of at most 153 bytes from offset have (resynchronised on why=offset),
     `fm commit <h> <sha256> t=<local seconds>` until done=1, then `fm stat` (size, the time from t=). Names ASCII,
     with a space, Chinese and an emoji; sizes 0 (the protocol allows it: no `fm put`, the commit hashes nothing),
     1 and 99 bytes, 100 KiB, 1 MiB. The 100 KiB upload is cut after 40 KiB (a forced resume): `fm close`, `fm` (no
     upload active), `fm ls all` (its entry u:<id8>:p), `fm up` again resumes at have (> 0, at most what was sent,
     equal to the listed size), and the rest follows.
  3. Replace: `fm up` of an existing name without `replace` gives why=exists; with it the new bytes take the name. A
     commit with a wrong SHA-256 gives why=mismatch and leaves nothing; `fm abort` removes a partial upload.
  4. `fm mv`: a rename in place and a move into a subfolder keep the file's id (first cluster); refusals into-itself,
     exists, hidden and not-empty.
  5. Download of every file: `fm get` sized for about 0.8 s a command as the page does, each piece's offset, length,
     CRC-32, id and size checked, then `fm sum` (the dongle's SHA-256 of its copy) equals ours.
  6. Locks, each skipped (and said so) when it cannot be set up and put back exactly as found:
     mounted: td-sample.iso mounted read-only (the Mac ejects the dongle's disks first); `fm up td-sample.iso <size>
     00000000 replace` (a replace of it) gives why=mounted and the file keeps its id. answer: the test set debian-preseed-test presented (`answer on`, the Mac
     ejects first); it needs its required values: those stored in the dongle, or with --ephemeral-secrets the ones
     tools/verify_answers.py makes (disk=vda, secrets random, never printed, cleared again at the end); `fm mkdir
     fm-test-probe` inside it gives why=answer and nothing is created. LUN 0, the power-on image (`boot next=`) and
     the answer disk are put back as found; the tools setting is never touched.
  7. The end: /tdongle/fm-test emptied and removed (with --keep it stays, for verify_reader.py --expect, and a later
     --clean removes it); `fm` write=ok; `fm close`; `fm` write=ok or off (off: settled, and nothing presented holds
     the card) with no upload. Then the throughput (KB/s up and down over the USB console, 1 KB = 1024 bytes as on
     the page) and the worst `heap` line `status` gave during the run.
--out DIR (only with --keep): DIR/fm-uploaded.json, {"/tdongle/fm-test/<path>": "<sha256>"} of every file left there.
--clean: step 7 alone (/tdongle/fm-test emptied and removed, the session settled).
"""
import argparse
import base64
import calendar
import contextlib
import datetime
import hashlib
import io
import json
import os
import re
import sys
import time
import zlib
from pathlib import Path

import serial

import answer_render
import make_samples
import verify_answers
import verify_images
from verify_usb import check as check_text, done_matches, pairs, wait_port

AREA = 'fm-test'                 # the one folder this check writes in: /tdongle/fm-test
AREA_PATH = '/' + AREA
CARD_ROOT = '/tdongle'           # `fm` paths are below it ("/" is /tdongle itself)
LINE = 153                       # COMMAND_LINE_MAX (main/commands.h): a command line, bytes
PUT_MAX = 120                    # PROFILES_FM_PUT_MAX (main/profiles.h): bytes one `fm put` carries at most
GET_MAX = 16384                  # FM_GET_MAX (main/fm_cmd.h)
FM_TIMEOUT = 25                  # s: the worker takes a request within 5 s and runs it within 15 s (main/main.c)
ISO = 'td-sample.iso'            # the seeded read-only sample image (tools/make_samples.py)
SET = 'debian-preseed-test'      # the seeded synthetic answer set (tests/answers)
PROBE = 'fm-test-probe'          # the folder name the answer-lock probe asks for
OUT_NAME = 'fm-uploaded.json'
# (name, size, how): the uploads of step 2. 'resume': cut after RESUME_AT bytes, `fm close`, resumed.
UPLOADS = (('empty.bin', 0, ''), ('one.txt', 1, ''), ('with space.txt', 99, ''),
           ('中文 文件.bin', 100 * 1024, 'resume'), ('emoji 🙂.bin', 1024 * 1024, ''))
RESUME_AT = 40 * 1024
REPLACE = ('with space.txt', 150)          # step 3: replaced by new bytes of another size
RENAME = ('one.txt', 'one renamed.txt')    # step 4: renamed in place, then moved into SUB
SUB = 'sub'


def check(name, good, detail=''):
    """verify_usb.check (PASS, or FAIL and stop); any test secret blanked out of the detail."""
    check_text(name, bool(good), verify_answers.scrub(detail if isinstance(detail, str) else repr(detail)))


def need(good, name, detail=''):
    """A step that must work for the checks after it: silent when it does, a FAIL line when it does not."""
    if not good:
        check(name, False, detail)


def skip(name, reason):
    print('SKIP %s: %s' % (name, reason), flush=True)


# ---- the wire (spec §2): a space as '|', every other byte as it is (UTF-8) ----

def wire(name):
    if '|' in name:
        raise ValueError('a name with | cannot be written on the wire')
    return name.replace(' ', '|')


def unwire(word):
    return word.replace('|', ' ')


def join(cwd, name):
    """The absolute path (below /tdongle) of name in the directory cwd."""
    return ('' if cwd == '/' else cwd) + '/' + name


def in_area(path, itself=False):
    """path lies inside /tdongle/fm-test (itself: or is that folder). Components are compared byte for byte; '.'
    and '..' and empty components never pass (the dongle refuses them too)."""
    parts = path.split('/')
    if parts[0] != '' or any(p in ('', '.', '..') for p in parts[1:]):
        return False
    return path.startswith(AREA_PATH + '/') or (itself and path == AREA_PATH)


def local_seconds(t=None):
    """Seconds since 1970-01-01 in local time, as the page sends them (`fm clock`, `t=`)."""
    return calendar.timegm(time.localtime(time.time() if t is None else t))


def fat_minute(local):
    """The `fm e` time field (yyyymmddhhmm) of a file stamped with local seconds (FAT keeps local time)."""
    return datetime.datetime.fromtimestamp(local, datetime.timezone.utc).strftime('%Y%m%d%H%M')


def shown(cmd):
    """A command as the logs and messages show it: an answer value and a data line's base64 are cut as the echo rule
    cuts them (docs/usage.md, the echo rule)."""
    if cmd.startswith('answer set ') and '=' in cmd:
        return cmd[:cmd.index('=') + 1] + '*'
    if cmd.startswith('fm put '):
        return cmd[:cmd.rindex(' ') + 1] + '*'
    return cmd


def head(lines, sub):
    """The result line of `fm <sub>` as {'err': 'ESP_...', key: value, ...}; {} when the reply has none."""
    prefix = 'fm %s ' % sub
    for line in lines:
        words = line[len(prefix):].split(' ') if line.startswith(prefix) else []
        if words and words[0].startswith('ESP_'):
            out = pairs(' '.join(words[1:]))
            out['err'] = words[0]
            return out
    return {}


ENTRY = re.compile(r'fm e (f|d|u:([0-9a-f]{8}):([pk])) (\d+) (\d{12}) (\S+)')


def entry(line):
    """A listing line `fm e <kind> <size> <yyyymmddhhmm> <name>` as a dict, or None."""
    m = ENTRY.fullmatch(line)
    if not m:
        return None
    return {'kind': m.group(1)[0], 'id8': m.group(2) or '', 'verified': m.group(3) == 'k', 'size': int(m.group(4)),
            'time': m.group(5), 'name': unwire(m.group(6))}


def first(lines, prefix):
    return next((l for l in lines if l.startswith(prefix)), '')


# ---- the USB console ----

class Link:
    """The USB console: a command, then its reply lines up to `#done` (verify_usb.done_matches), decoded as UTF-8 (the
    card's names are UTF-8). Outside hold() every command opens and closes the port as verify_usb.ask does, so the
    other checks' helpers (verify_images.eject_all) can use it in between; inside hold() it stays open for the
    thousands of lines of a transfer. The port's name never appears in a message."""

    def __init__(self):
        self.port = None
        self.holding = False

    @contextlib.contextmanager
    def hold(self):
        self.holding = True
        try:
            yield
        finally:
            self.holding = False
            self._drop()

    def _drop(self):
        if self.port is not None:
            with contextlib.suppress(OSError, serial.SerialException):
                self.port.close()
            self.port = None

    def ask(self, cmd, timeout=8, disconnect=False):
        lines = []
        try:
            port = self.port or serial.Serial(wait_port(20), 115200, timeout=.05)
        except (OSError, serial.SerialException) as e:
            if disconnect:
                return lines
            raise RuntimeError('the USB console could not be opened (%s)' % type(e).__name__) from None
        if self.holding:
            self.port = port
        try:
            port.reset_input_buffer()
            port.write((cmd + '\n').encode('utf-8'))
            port.flush()
            buf, end = b'', time.monotonic() + timeout
            while time.monotonic() < end:
                buf += port.read(port.in_waiting or 1)
                while b'\n' in buf:
                    raw, buf = buf.split(b'\n', 1)
                    lines.append(raw.decode('utf-8', 'replace').rstrip('\r'))
                    if done_matches(cmd, lines[-1]):
                        return lines
        except (OSError, serial.SerialException):  # the port went away: USB re-enumerates
            self._drop()
            if disconnect:
                return lines
            raise RuntimeError('the USB console went away during ' + shown(cmd)) from None
        finally:
            if not self.holding:
                with contextlib.suppress(OSError, serial.SerialException):
                    port.close()
        if disconnect:
            return lines
        raise RuntimeError('No completed reply for %s: %r' % (shown(cmd), lines[-4:]))


DISK = re.compile(r'(/dev/)?\br?disk\d+(s\d+)*\b')


def redact(text):
    """text without the Mac's disk names (diskNsM, /dev/rdiskN)."""
    return DISK.sub('<disk>', text)


def eject():
    """The Mac ejects every disk of the dongle's (verify_images.eject_all): a disk the computer holds is never
    switched, and nothing is forced. Its lines, and a refusal's message, come out without the Mac's disk names."""
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            verify_images.eject_all()
    except RuntimeError as e:
        raise RuntimeError(redact(str(e))) from None
    finally:
        print(redact(out.getvalue()), end='', flush=True)


# ---- the guard and the session ----

# Commands that change nothing on the card, in NVS or on USB.
READS = tuple(re.compile(p) for p in (
    r'ping', r'status', r'profile', r'reader', r'hid', r'trace', r'fm', r'fm close', r'fm df', r'fm clock \d{1,12}',
    r'fm cd /\S{0,146}', r'fm ls( all)?( after=\S+)?', r'fm stat \S+', r'fm get \S+ \d{1,20} \d{1,5}', r'fm sum \S+',
    r'images( after=\S+)?', r'answers( after=\S+)?', r'answer show ' + re.escape(SET),
))
SWITCHES = ('mount', 'umount', 'answer on', 'answer off', 'reader on', 'reader ro', 'reader off')


class Session:
    """Every command of a check goes through send(): first the guard (refusal()), then the link. It follows what the
    dongle says: the link's directory (`fm cwd=`), the upload handles started inside /tdongle/fm-test, whether LUN 0
    presents td-sample.iso and whether the test answer set is presented (from `status`), and the worst heap line.

    writes: card writes inside /tdongle/fm-test (and the two probes) may go.
    switches: 'present' (mount/umount/boot clear/answer on|off|set for the locks and their restore), and the reader
    commands allowed, as 'reader ro' | 'reader on' | 'reader off'."""

    def __init__(self, ask, hold=None, writes=False, switches=()):
        self.ask = ask
        self.hold = hold or contextlib.nullcontext  # the link kept open for a transfer (Link.hold)
        self.writes = writes
        self.switches = set(switches)
        self.cwd = None             # the directory the dongle last confirmed for this link, None when unset
        self.want = None            # the directory the check works in: set again after a new session (why=no-cwd)
        self.handles = set()        # upload handles from an `fm up` inside the area
        self.iso_mounted = False    # the last `status`: LUN 0 is td-sample.iso
        self.answer_shown = False   # the last `status`: the test answer set is presented
        self.undo_ok = False        # the answer probe was accepted (the lock failed): its undo may go, once
        self.undo_iso = False       # the mount probe was accepted (the lock failed): its abort may go, once
        self.restore_images = set()  # the image found on LUN 0 at the start, which the restore may mount again
        self.restore_sets = set()   # the answer set presented at the start, which the restore may present again
        self.keys = set()           # answer keys this check stores (and clears) for the test set
        self.log = []               # every command sent, as shown()
        self.worst = None           # (free, the heap line) with the least free heap seen

    def refusal(self, cmd):
        """None when cmd may go, else why not."""
        if any(p.fullmatch(cmd) for p in READS):
            return None
        m = re.fullmatch(r'reader (on|ro|off)', cmd)
        if m:
            return None if cmd in self.switches else 'this check does not switch reader mode that way'
        if 'present' in self.switches:
            if cmd in ('umount', 'answer off', 'boot clear'):
                return None
            m = re.fullmatch(r'mount (\S+)', cmd)  # never ` rw`: the regex takes one word only
            if m and (m.group(1) == ISO or m.group(1) in self.restore_images):
                return None
            m = re.fullmatch(r'answer on (\S+)', cmd)
            if m and (m.group(1) == SET or m.group(1) in self.restore_sets):
                return None
            m = re.fullmatch(r'answer set %s ([A-Za-z][A-Za-z0-9_]{0,23})=\S*' % re.escape(SET), cmd)
            if m and m.group(1) in self.keys:
                return None
        if self.writes:
            here = lambda word, itself=False: self.cwd is not None and in_area(join(self.cwd, unwire(word)), itself)  # noqa: E731
            m = re.fullmatch(r'fm (mkdir|rm|abort) (\S+)', cmd)
            if m:
                sub, name = m.groups()
                if here(name, itself=self.cwd == '/'):
                    return None
                if sub == 'abort' and self.cwd == '/images' and name == ISO and self.undo_iso:
                    return None  # the mount probe's undo, only after the dongle wrongly accepted it
                if sub == 'mkdir' and self.cwd == '/answers/' + SET and name == PROBE and self.answer_shown:
                    return None  # the answer probe: refused by the dongle while the set is presented
                if sub == 'rm' and self.cwd == '/answers/' + SET and name == PROBE and self.undo_ok:
                    return None  # the probe's undo, only after the dongle wrongly accepted it
            m = re.fullmatch(r'fm mv (\S+) (\S+)', cmd)
            if m and here(m.group(1)):
                dst = unwire(m.group(2))
                if in_area(dst if dst.startswith('/') else join(self.cwd, dst)):
                    return None
            m = re.fullmatch(r'fm up (\S+) \d{1,20} [0-9a-f]{8}( replace)?', cmd)
            if m and here(m.group(1)):
                return None
            if (m and m.group(1) == ISO and m.group(2) and self.cwd == '/images' and self.iso_mounted and
                    cmd.endswith(' 00000000 replace')):
                return None  # the mount probe: a replace of the image, refused while LUN 0 presents it
            m = re.fullmatch(r'fm put (\d{1,10}) \d{1,20} [A-Za-z0-9+/]+={0,2}', cmd) or \
                re.fullmatch(r'fm commit (\d{1,10}) [0-9a-f]{64}( t=\d{1,12})?', cmd)
            if m and int(m.group(1)) in self.handles:
                return None
        return 'not one of the commands this check may send'

    def send(self, cmd, timeout=8, disconnect=False):
        """The reply lines of cmd without its `#done`; a refused command never reaches the port."""
        why = self.refusal(cmd)
        if why:
            raise RuntimeError('refused to send %r: %s' % (shown(cmd), why))
        if cmd.startswith(SWITCHES):  # what LUN 0 and the answer disk present is known again from the next `status`
            self.iso_mounted = self.answer_shown = False
        self.log.append(shown(cmd))
        lines = [l for l in self.ask(cmd, timeout=timeout, disconnect=disconnect) if not l.startswith('#done ')]
        self.observe(cmd, lines)
        return lines

    def observe(self, cmd, lines):
        for line in lines:
            if line.startswith('fm cwd='):
                word = line[len('fm cwd='):]
                self.cwd = None if word == '-' else unwire(word)
            elif ' why=no-cwd' in line:
                self.cwd = None
            elif line.startswith('heap free='):
                free = int(pairs(line).get('free', '0'))
                if self.worst is None or free < self.worst[0]:
                    self.worst = (free, line)
            elif line.startswith('lun 0 '):
                lun = pairs(line)
                self.iso_mounted = lun.get('id') == ISO and lun.get('type') == 'cdrom'
            elif line.startswith('answer set=') and ' shown=' in line:
                a = pairs(line)
                self.answer_shown = a.get('set') == SET and a.get('shown') == '1'
        u = head(lines, 'up') if cmd.startswith('fm up ') else {}
        if u.get('err') == 'ESP_OK' and u.get('h', '').isdigit():
            self.handles.add(int(u['h']))

    # ---- status and the worker ----

    def state(self):
        """The `status` lines this check reads."""
        lines = self.send('status', timeout=10)
        boot = pairs(first(lines, 'boot next='))
        boot.update(pairs(first(lines, 'boot result=')))
        boot['detail'] = first(lines, 'boot detail=')[len('boot detail='):]
        answer = pairs(first(lines, 'answer set='))
        answer.update(pairs(first(lines, 'answer next=')))
        return {'lines': lines, 'boot': boot, 'active': pairs(first(lines, 'active ')).get('profile'),
                'lun0': pairs(first(lines, 'lun 0 ')), 'luns': pairs(first(lines, 'luns ')), 'answer': answer,
                'tools': pairs(first(lines, 'tools setting=')), 'reader': pairs(first(lines, 'reader mode=')).get('mode'),
                'fm': pairs(first(lines, 'fm write=')), 'heap': first(lines, 'heap ')}

    def poll(self, cmd):
        """A command while USB may be re-enumerating: [] when the port is gone for the moment."""
        try:
            return self.send(cmd, timeout=8)
        except RuntimeError as e:
            if str(e).startswith('refused to send'):
                raise
            return []

    def wait_idle(self, seconds=45):
        """(result, detail) of the worker's last job once `profile` says busy=0."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            lines = self.poll('profile')
            line = first(lines, 'profile active=')
            if line and ' busy=0 ' in line + ' ':
                return pairs(line).get('result'), first(lines, 'profile detail=')[len('profile detail='):]
            time.sleep(.5)
        raise RuntimeError("the dongle's worker still busy after %d s" % seconds)

    def fm_state(self):
        lines = self.send('fm')
        return pairs(first(lines, 'fm state ')), lines

    # ---- fm commands ----

    def fm(self, cmd, timeout=FM_TIMEOUT):
        """An fm command in the check's directory; after a new session (why=no-cwd) the directory is set again and the
        command sent once more, as the page does."""
        lines = self.send(cmd, timeout=timeout)
        if self.want is not None and any(' why=no-cwd' in l for l in lines):
            self.cd(self.want)
            lines = self.send(cmd, timeout=timeout)
        return lines

    def cd(self, path):
        lines = self.send('fm cd ' + wire(path), timeout=FM_TIMEOUT)
        need(head(lines, 'cd').get('err') == 'ESP_OK' and self.cwd == path, 'fm cd ' + path, lines)
        self.want = path

    def ls(self, hidden=True, pages=64):
        """Every entry of the directory (16 a page, `after=` the last name)."""
        entries, after = [], None
        for _ in range(pages):
            lines = self.fm('fm ls' + (' all' if hidden else '') + (' after=' + wire(after) if after else ''))
            h = head(lines, 'ls')
            need(h.get('err') == 'ESP_OK', 'fm ls in %s' % self.cwd, lines)
            entries += [e for e in map(entry, lines) if e]
            nxt = first(lines, 'fm ls next=')[len('fm ls next='):]
            if h.get('more') != '1' or not nxt:
                return entries
            after = unwire(nxt)
        raise RuntimeError('fm ls in %s: more than %d pages' % (self.cwd, pages))

    def stat(self, name):
        lines = self.fm('fm stat ' + wire(name))
        return head(lines, 'stat'), next((e for e in map(entry, lines) if e), None)

    def sum(self, name, size):
        """The dongle's SHA-256 of a file, in steps of about 300 ms: the last reply's fields."""
        last, end = -1, time.monotonic() + 60 + size / 20000
        for _ in range(size // 512 + 100):
            h = head(self.fm('fm sum ' + wire(name)), 'sum')
            need(h.get('err') == 'ESP_OK', 'fm sum ' + name, h)
            if h.get('done') == '1':
                return h
            hashed = int(h.get('hashed', '-1'))
            need(last < hashed <= size and time.monotonic() < end, 'fm sum %s goes on (hashed %d of %d)' % (name, hashed, size), h)
            last = hashed
        raise RuntimeError('fm sum %s: no end' % name)


# ---- transfers (web/control.js upload and download) ----

def put_from(s, handle, data, have, stop=None):
    """`fm put` lines from offset have until stop (or the end): each line at most 153 bytes, its base64 budget from the
    actual prefix; why=offset resynchronises to the have the dongle gives."""
    size, end = len(data), len(data) if stop is None else min(stop, len(data))
    for _ in range(4 * (size // 64 + 16)):
        if have >= end:
            return have
        prefix = 'fm put %d %d ' % (handle, have)
        n = min((LINE - len(prefix)) // 4 * 3, PUT_MAX, size - have)
        lines = s.send(prefix + base64.b64encode(data[have:have + n]).decode('ascii'), timeout=FM_TIMEOUT)
        p = head(lines, 'put')
        if p.get('err') != 'ESP_OK' and p.get('why') != 'offset':
            check('fm put at offset %d' % have, False, lines)
        new = int(p.get('have', '-1'))
        need(0 <= new <= size, 'fm put at offset %d: have within the file' % have, lines)
        have = new
    raise RuntimeError('fm put: no progress')


def commit(s, handle, sha, size, t):
    """`fm commit` until done=1 (the dongle hashes its copy read back from the card, about 300 ms a command)."""
    last = -1
    for _ in range(size // 512 + 100):
        c = head(s.send('fm commit %d %s t=%d' % (handle, sha, t), timeout=FM_TIMEOUT), 'commit')
        need(c.get('err') == 'ESP_OK', 'fm commit', c)
        if c.get('done') == '1':
            need(c.get('hashed') == c.get('size') == str(size), 'fm commit hashed the whole file', c)
            return
        hashed = int(c.get('hashed', '-1'))
        need(last < hashed < size, 'fm commit goes on (hashed %d of %d)' % (hashed, size), c)
        last = hashed
    raise RuntimeError('fm commit: no end')


def upload(s, name, data, replace=False, cut=None):
    """One upload as the page makes it; cut: stop after that many bytes, `fm close`, resume. Returns its numbers."""
    sha = hashlib.sha256(data).hexdigest()
    size, t = len(data), local_seconds() - 3600  # an hour ago: the time comes from t=, not from `fm clock`
    if not replace:
        h, _ = s.stat(name)
        need(h.get('why') == 'not-found', 'fm stat %s: not there yet' % name, h)
    cmd = 'fm up %s %d %s%s' % (wire(name), size, sha[:8], ' replace' if replace else '')
    u = head(s.fm(cmd), 'up')
    need(u.get('err') == 'ESP_OK' and u.get('have') == '0' and u.get('st') == 'p', cmd, u)
    handle, resumed = int(u['h']), None
    t0 = time.monotonic()
    have = put_from(s, handle, data, 0, stop=cut)
    put_s = time.monotonic() - t0
    if cut is not None:
        sent = have
        check('fm close mid-upload (%d of %d bytes sent)' % (sent, size),
              head(s.send('fm close', timeout=FM_TIMEOUT), 'close').get('err') == 'ESP_OK')
        state, lines = s.fm_state()
        check('fm close ended the upload (fm state up=-)', state.get('up') == '-', lines)
        temp = [e for e in s.ls() if e['kind'] == 'u' and e['name'] == name and e['id8'] == sha[:8]]
        check('fm ls all lists the partial upload u:%s:p, %s bytes kept' % (sha[:8], temp[0]['size'] if temp else '?'),
              len(temp) == 1 and not temp[0]['verified'] and 0 < temp[0]['size'] <= sent, temp)
        u = head(s.fm('fm up %s %d %s' % (wire(name), size, sha[:8])), 'up')
        have = int(u.get('have', '-1'))
        check('fm up again resumes at have=%d (sent %d, listed %d)' % (have, sent, temp[0]['size']),
              u.get('err') == 'ESP_OK' and u.get('st') == 'p' and 0 < have <= sent and have == temp[0]['size'], u)
        handle, resumed = int(u['h']), (sent, have)
        t0 = time.monotonic()
        have = put_from(s, handle, data, have)
        put_s += time.monotonic() - t0
    need(have == size, '%s: every byte sent' % name, have)
    t1 = time.monotonic()
    commit(s, handle, sha, size, t)
    commit_s = time.monotonic() - t1
    h, e = s.stat(name)
    check('%s: %d bytes uploaded (put %.1f s, commit %.1f s), time from t=' % (name, size, put_s, commit_s),
          h.get('err') == 'ESP_OK' and e and e['kind'] == 'f' and e['size'] == size and e['time'] == fat_minute(t),
          {'stat': h, 'entry': e, 'want time': fat_minute(t)})
    return {'sha': sha, 'id': h.get('id'), 'put_s': put_s, 'resumed': resumed}


def download(s, name, size):
    """(bytes, seconds, id) of a file: `fm get` sized for about 0.8 s a command (456 to 16384 bytes), each piece's
    offset, length and CRC-32 checked, the file's id and size the same throughout."""
    parts, off, length, ident, total, spent = [], 0, 2048, None, size, 0.0
    end = time.monotonic() + 120 + size / 2000
    for _ in range(size // 100 + 10):
        t = time.monotonic()
        lines = s.fm('fm get %s %d %d' % (wire(name), off, length))
        dt = time.monotonic() - t
        spent += dt
        g = head(lines, 'get')
        need(g.get('err') == 'ESP_OK', 'fm get %s at %d' % (name, off), g)
        data = b''.join(base64.b64decode(l[5:], validate=True) for l in lines if l.startswith('fm d '))
        need(g.get('off') == str(off) and g.get('n') == str(len(data)) and g.get('crc') == '%08x' % zlib.crc32(data),
             'fm get %s at %d: offset, length and CRC-32 of the piece' % (name, off),
             {k: g.get(k) for k in ('off', 'n', 'crc')} | {'received': len(data), 'crc32': '%08x' % zlib.crc32(data)})
        need(ident is None or (g.get('id') == ident and int(g.get('size', -1)) == total),
             'fm get %s: id and size the same throughout' % name, g)
        ident, total = g.get('id'), int(g.get('size', -1))
        need(data or off >= total, 'fm get %s at %d: the dongle sent bytes' % (name, off), g)
        parts.append(data)
        off += len(data)
        length = max(456, min(GET_MAX, int(len(data) * 800 / max(dt * 1000, 1))))
        if off >= total:
            return b''.join(parts), spent, ident
        need(time.monotonic() < end, 'fm get %s in time' % name, off)
    raise RuntimeError('fm get %s: no end' % name)


def pattern(size, seed):
    return make_samples.pattern(size, seed=b'fm-test ' + seed.encode('utf-8'))


# ---- the area ----

def empty_dir(s, path, depth=0):
    """Remove everything below path (inside the area only: the guard sees to that), unfinished uploads included."""
    need(depth <= 8, '%s nests more than 8 folders' % path)
    s.cd(path)
    for _ in range(64):
        entries = s.ls(hidden=True)
        if not entries:
            return
        for e in entries:
            if e['kind'] == 'd':
                empty_dir(s, join(path, e['name']), depth + 1)
                s.cd(path)
            sub = 'abort' if e['kind'] == 'u' else 'rm'
            r = head(s.fm('fm %s %s' % (sub, wire(e['name']))), sub)
            need(r.get('err') == 'ESP_OK', 'fm %s %s in %s' % (sub, e['name'], path), r)
    raise RuntimeError('%s does not get empty' % path)


def clean_area(s):
    """/tdongle/fm-test emptied and removed; False when it was not there."""
    s.want = None
    s.cd('/')
    h, e = s.stat(AREA)
    if h.get('why') == 'not-found':
        return False
    need(h.get('err') == 'ESP_OK' and e and e['kind'] == 'd', '/tdongle/fm-test is a folder', (h, e))
    empty_dir(s, AREA_PATH)
    s.cd('/')
    check('fm rm fm-test: /tdongle/fm-test removed', head(s.fm('fm rm ' + AREA), 'rm').get('err') == 'ESP_OK' and
          s.stat(AREA)[0].get('why') == 'not-found')
    return True


def settle(s):
    """`fm` write=ok, `fm close`, then write=ok or off and no upload."""
    state, lines = s.fm_state()
    check('fm write=ok (not dirty) before the session settles', state.get('write') == 'ok', lines)
    check('fm close', head(s.send('fm close', timeout=FM_TIMEOUT), 'close').get('err') == 'ESP_OK')
    state, lines = s.fm_state()
    check('settled: fm write=%s (ok, or off once nothing presented holds the card), no upload' % state.get('write'),
          state.get('write') in ('ok', 'off') and state.get('up') == '-', lines)


# ---- switches and the locks ----

def switch(s, cmd):
    """A switch that re-enumerates USB: the session settles, the Mac ejects the dongle's disks (a disk the computer
    holds is never switched), then the command; its reply is often cut off, so the outcome comes from the worker."""
    s.send('fm close', timeout=FM_TIMEOUT)
    eject()
    lines = s.send(cmd, timeout=25, disconnect=True)
    words = cmd.split(' ')
    tag = ' '.join(words[:2]) if words[0] == 'answer' else words[0]
    refused = [l for l in lines if l.startswith('error') or l.startswith(tag + ' ESP_ERR')]
    check(cmd + ' not refused', not refused, lines)
    time.sleep(3)  # the old port goes before the new one is looked for
    return s.wait_idle()


def wait_answer(s, want, seconds=45):
    end, st = time.monotonic() + seconds, None
    while time.monotonic() < end:
        try:
            st = s.state()
        except RuntimeError:  # the port is away while USB re-enumerates
            st = None
        if st and st['answer'].get('pending') == '0' and st['answer'].get('set') == want:
            return st
        time.sleep(.5)
    check('answer disk %s applied' % want, False, st and st['answer'])


def restore_lun0(s, start):
    """LUN 0 and the power-on record as at the start (the start was checked to be restorable)."""
    a, b = start['active'], start['boot'].get('next')
    if s.state()['active'] != a:
        result, detail = switch(s, 'umount' if a == 'builtin' else 'mount ' + a)
        need(result == 'ESP_OK', 'LUN 0 back to ' + a, detail)
    if s.state()['boot'].get('next') != b and b == 'none':
        need('boot clear ESP_OK' in s.send('boot clear', timeout=10), 'boot clear')
        s.wait_idle()
    st = s.state()
    check('LUN 0 (%s) and the power-on image (boot next=%s) as found' % (a, b),
          st['active'] == a and st['boot'].get('next') == b, {'active': st['active'], 'boot': st['boot']})


def lock_mounted(s, start):
    print('6a. Lock: the mounted image', flush=True)
    if ISO not in image_ids(s):
        return skip('mounted-image lock', ISO + ' is not on the card (seed it first)')
    a, b, lun = start['active'], start['boot'].get('next'), start['lun0']
    already = a == ISO and lun.get('type') == 'cdrom'
    if not already and (lun.get('rw') == '1' or b not in ('none', a)):
        return skip('mounted-image lock', 'LUN 0 (%s, rw=%s) and the power-on image (%s) could not be put back exactly'
                    % (a, lun.get('rw'), b))
    try:
        if not already:
            result, detail = switch(s, 'mount ' + ISO)
            need(result == 'ESP_OK', 'mount ' + ISO, detail)
        st = s.state()
        check('LUN 0 presents %s read-only' % ISO, s.iso_mounted and st['lun0'].get('rw') == '0', st['lun0'])
        s.cd('/images')
        before, _ = s.stat(ISO)
        need(before.get('err') == 'ESP_OK', 'fm stat ' + ISO, before)
        # A one-byte replace: the lock decides before any byte could be sent (the probe never sends one).
        r = head(s.fm('fm up %s 1 00000000 replace' % ISO), 'up')
        if r.get('err') == 'ESP_OK':  # the lock failed: only a temporary file was started; take it away again
            s.undo_iso = True
            try:
                head(s.fm('fm abort ' + ISO), 'abort')
            finally:
                s.undo_iso = False
        after, _ = s.stat(ISO)
        check('a replace of %s refused while it is mounted: why=mounted' % ISO,
              r.get('err') not in (None, 'ESP_OK') and r.get('why') == 'mounted', r)
        check('%s still there with its id %s' % (ISO, before.get('id')),
              after.get('err') == 'ESP_OK' and after.get('id') == before.get('id'),
              after if after.get('err') == 'ESP_OK' else 'GONE: run the seed again (tools/seed_samples.py) %r' % after)
    finally:
        s.want = None
        if not already:
            restore_lun0(s, start)


def image_ids(s, pages=64):
    """The ids of every card image (`images`, 16 a page; its lines are `image id=`)."""
    s.wait_idle()
    ids, after = [], ''
    for _ in range(pages):
        lines = s.send('images' + (' after=' + after if after else ''), timeout=25)
        h = pairs(first(lines, 'images result='))
        need(h.get('result') == 'ESP_OK', 'images listed', lines)
        ids += [pairs(l).get('id') for l in lines if l.startswith('image id=')]
        after = first(lines, 'images next=')[len('images next='):]
        if h.get('more') != '1' or not after:
            return ids
    raise RuntimeError('images: more than %d pages' % pages)


def answer_vars(s):
    """{key: its header pairs (kind, required, set, ...)} from `answer show` of the test set (main/answer_store.h:
    `answer var=<key> kind=... required=0|1 set=0|1 ...`; a secret's value is never in it)."""
    lines = s.send('answer show ' + SET, timeout=25)
    out = {l[len('answer var='):].split(' ', 1)[0]: pairs(l) for l in lines
           if l.startswith('answer var=') and ' kind=' in l}
    need(out, 'answer show ' + SET, lines)
    return out


def missing_values(s):
    """The test set's required variables with no value stored."""
    variables = answer_vars(s)
    return [k for k, v in variables.items() if v.get('required') == '1' and v.get('set') != '1']


def store_values(s, missing):
    """The missing required values of the test set, as verify_answers.py --ephemeral-secrets makes them (disk=vda;
    secrets random, registered for scrubbing before anything is sent, never printed); the keys stored."""
    local = answer_render.parse((verify_answers.DEFAULT_SET_DIR / 'answer.json').read_bytes())
    path = os.environ.get(verify_answers.ENV_FILE)
    values, problems = verify_answers.load_values(local, SET, verify_answers.DEFAULT_VALUES, path,
                                                  verify_answers.ENV_FILE, ephemeral_secrets=True,
                                                  set_dir=verify_answers.DEFAULT_SET_DIR)
    need(not problems and set(missing) <= set(values), 'test values for ' + SET, problems)
    stored = []
    for key in missing:
        value, source = values[key]
        s.keys.add(key)
        stored.append(key)  # cleared at the end even if the reply is lost
        lines = s.send(verify_answers.set_command(SET, key, value), timeout=25)
        check('%s stored (%s)' % (key, source), 'answer set ESP_OK' in lines,
              [l for l in lines if l.startswith(('answer set ', 'answer detail=', 'error'))])
    return stored


def clear_values(s, stored):
    for key in stored:
        lines = s.send('answer set %s %s=' % (SET, key), timeout=25)
        check(key + ' cleared again', 'answer set ESP_OK' in lines, lines)
    if stored:
        variables = answer_vars(s)
        check('no test value left in NVS (set=0)', all(variables.get(k, {}).get('set') == '0' for k in stored),
              {k: variables.get(k, {}).get('set') for k in stored})


def lock_answer(s, start, ephemeral):
    print('6b. Lock: the presented answer set', flush=True)
    if not any(p.get('id') == SET and p.get('dir') == '1' for p in verify_images.listing('answers', ask=s.send)):
        return skip('answer-set lock', '/tdongle/answers/%s is not on the card (seed it first)' % SET)
    a = start['answer']
    already = a.get('set') == SET and a.get('shown') == '1'
    if not already and (a.get('pending') != '0' or a.get('next') != a.get('set')):
        return skip('answer-set lock', 'the answer disk (set=%s next=%s pending=%s) could not be put back exactly' % (
            a.get('set'), a.get('next'), a.get('pending')))
    stored = []
    try:
        if not already:
            missing = missing_values(s)
            if missing and not ephemeral:
                return skip('answer-set lock', 'required values of %s not stored in the dongle (%s); --ephemeral-secrets '
                            'stores test values for this run and clears them' % (SET, ', '.join(missing)))
            stored = store_values(s, missing)
            switch(s, 'answer on ' + SET)
            wait_answer(s, SET)
        st = s.state()
        check('the answer set %s is presented' % SET, s.answer_shown, st['answer'])
        s.cd('/answers/' + SET)
        lines = s.fm('fm mkdir ' + PROBE)
        r = head(lines, 'mkdir')
        if r.get('err') == 'ESP_OK':  # the lock failed: take the folder away again, then fail
            s.undo_ok = True
            undo = s.fm('fm rm ' + PROBE)
            s.undo_ok = False
            check('fm mkdir inside the presented answer set refused (it was accepted; undone: %s)' %
                  head(undo, 'rm').get('err'), False, lines)
        check('fm mkdir %s inside the presented answer set refused: why=answer' % PROBE,
              r.get('err') and r.get('why') == 'answer', r)
        check('nothing created inside the answer set', s.stat(PROBE)[0].get('why') == 'not-found')
    finally:
        s.want = None
        try:
            if not already and s.state()['answer'].get('set') != a.get('set'):
                switch(s, 'answer off' if a.get('set') == 'none' else 'answer on ' + a.get('set'))
                st = wait_answer(s, a.get('set'))
                check('answer disk as found (set=%s next=%s)' % (a.get('set'), a.get('next')),
                      st['answer'].get('next') == a.get('next'), st['answer'])
        finally:
            clear_values(s, stored)


# ---- the check ----

def start_state(s):
    check('v0.7 console', 'pong td-usb-tool/0.7' in s.send('ping'))
    st = s.state()
    print('   power-on image %s, LUN 0 %s (%s), answer set=%s next=%s, tools setting=%s; %s' % (
        st['boot'].get('next'), st['active'], st['lun0'].get('type'), st['answer'].get('set'),
        st['answer'].get('next'), st['tools'].get('setting'), st['heap']), flush=True)
    check('reader mode off', st['reader'] == 'off', st['reader'])
    state, lines = s.fm_state()
    check('no upload under way', state.get('up') == '-', lines)
    if st['active'] and st['active'] != 'builtin':
        s.restore_images.add(st['active'])
    if st['answer'].get('set') not in (None, 'none'):
        s.restore_sets.add(st['answer']['set'])
    return st


def open_area(s):
    check('fm clock', head(s.send('fm clock %d' % local_seconds()), 'clock').get('err') == 'ESP_OK')
    s.cd('/')
    state, lines = s.fm_state()
    check('the card is clean (fm write=ok, fs=%s): writing may start' % state.get('fs'), state.get('write') == 'ok', lines)
    if clean_area(s):
        print('   /tdongle/fm-test was left by an earlier run: emptied and removed', flush=True)
    r = head(s.fm('fm mkdir ' + AREA), 'mkdir')
    h, e = s.stat(AREA)
    check('fm mkdir fm-test: /tdongle/fm-test is a new folder', r.get('err') == 'ESP_OK' and e and e['kind'] == 'd', (r, e))
    s.cd(AREA_PATH)
    check('/tdongle/fm-test is empty', s.ls() == [])


def transfers(s, files, numbers):
    """Steps 2-5: uploads (a forced resume among them), replace, mismatch, abort, rename and move, downloads."""
    print('2. Uploads', flush=True)
    for name, size, how in UPLOADS:
        data = pattern(size, name)
        r = upload(s, name, data, cut=RESUME_AT if how == 'resume' else None)
        files[join(AREA_PATH, name)] = data
        numbers['up'][0] += size
        numbers['up'][1] += r['put_s']
    s.state()
    entries = {e['name']: e for e in s.ls()}
    check('fm ls all: the %d files, no unfinished upload' % len(UPLOADS),
          sorted(entries) == sorted(n for n, _, _ in UPLOADS) and all(e['kind'] == 'f' for e in entries.values()),
          sorted(entries.items()))

    print('3. Replace, mismatch, abort', flush=True)
    name, size = REPLACE
    data = pattern(size, 'replaced ' + name)
    r = head(s.fm('fm up %s %d %s' % (wire(name), size, hashlib.sha256(data).hexdigest()[:8])), 'up')
    check('fm up of an existing name without replace: why=exists', r.get('why') == 'exists', r)
    upload(s, name, data, replace=True)
    files[join(AREA_PATH, name)] = data
    bad = pattern(10, 'mismatch')
    u = head(s.fm('fm up mismatch.bin 10 ' + hashlib.sha256(bad).hexdigest()[:8]), 'up')
    need(u.get('err') == 'ESP_OK', 'fm up mismatch.bin', u)
    put_from(s, int(u['h']), bad, 0)
    c = head(s.send('fm commit %s %s' % (u['h'], hashlib.sha256(b'other').hexdigest()), timeout=FM_TIMEOUT), 'commit')
    check('fm commit with another SHA-256: why=mismatch', c.get('why') == 'mismatch', c)
    check('nothing left of mismatch.bin', not [e for e in s.ls() if e['name'] == 'mismatch.bin'])
    part = pattern(10240, 'abort')
    u = head(s.fm('fm up abort.bin 10240 ' + hashlib.sha256(part).hexdigest()[:8]), 'up')
    need(u.get('err') == 'ESP_OK', 'fm up abort.bin', u)
    put_from(s, int(u['h']), part, 0, stop=5000)
    r = head(s.fm('fm abort abort.bin'), 'abort')
    state, _ = s.fm_state()
    check('fm abort removed the partial upload (removed=1, no upload)', r.get('err') == 'ESP_OK' and
          r.get('removed') == '1' and state.get('up') == '-' and not [e for e in s.ls() if e['name'] == 'abort.bin'],
          (r, state))

    print('4. Rename and move', flush=True)
    old, new = RENAME
    ident = s.stat(old)[0].get('id')
    r = head(s.fm('fm mv %s %s' % (wire(old), wire(new))), 'mv')
    check('fm mv %s -> %s, id %s kept' % (old, new, ident), r.get('err') == 'ESP_OK' and
          s.stat(old)[0].get('why') == 'not-found' and s.stat(new)[0].get('id') == ident, r)
    check('fm mkdir ' + SUB, head(s.fm('fm mkdir ' + SUB), 'mkdir').get('err') == 'ESP_OK')
    moved = join(join(AREA_PATH, SUB), new)
    r = head(s.fm('fm mv %s %s' % (wire(new), wire(moved))), 'mv')
    check('fm mv into %s' % moved, r.get('err') == 'ESP_OK' and s.stat(new)[0].get('why') == 'not-found', r)
    files[moved] = files.pop(join(AREA_PATH, old))
    for cmd, why in (('fm mv %s %s' % (SUB, wire(join(join(AREA_PATH, SUB), 'inner'))), 'into-itself'),
                     ('fm mv empty.bin ' + wire(REPLACE[0]), 'exists'), ('fm mkdir .hidden-test', 'hidden'),
                     ('fm rm ' + SUB, 'not-empty')):
        r = head(s.fm(cmd), cmd.split(' ')[1])
        check('%s refused: why=%s' % (cmd, why), r.get('err') not in (None, 'ESP_OK') and r.get('why') == why, r)
    s.cd(join(AREA_PATH, SUB))
    check('%s keeps its id %s after the move' % (new, ident), s.stat(new)[0].get('id') == ident)

    print('5. Downloads', flush=True)
    for path, data in sorted(files.items()):
        folder, name = path.rsplit('/', 1)
        s.cd(folder)
        got, seconds, gid = download(s, name, len(data))
        numbers['down'][0] += len(data)
        numbers['down'][1] += seconds
        sha = hashlib.sha256(data).hexdigest()
        h = s.sum(name, len(data))
        check('%s: %d bytes back byte for byte (%.1f s), fm sum equals' % (path, len(data), seconds),
              got == data and h.get('sha256') == sha and h.get('id') == gid and h.get('size') == str(len(data)),
              {'received': len(got), 'sum': h})
    s.state()


def run_write(s, args):
    print('1. Start', flush=True)
    start = start_state(s)
    open_area(s)
    files = {}                     # path below /tdongle -> bytes, every file left in the area
    numbers = {'up': [0, 0.0], 'down': [0, 0.0]}
    with s.hold():  # no switch in steps 2-5: the port stays open for the transfers
        transfers(s, files, numbers)
    print('6. Locks', flush=True)
    lock_mounted(s, start)
    lock_answer(s, start, args.ephemeral_secrets)
    s.cd(AREA_PATH)
    check('the area unchanged by the switches', sorted(e['name'] for e in s.ls()) ==
          sorted([p.rsplit('/', 1)[1] for p in files if p.count('/') == 2] + [SUB]))

    print('7. End', flush=True)
    if args.keep:
        out = {CARD_ROOT + p: hashlib.sha256(d).hexdigest() for p, d in sorted(files.items())}
        if args.out:
            args.out.mkdir(parents=True, exist_ok=True)
            (args.out / OUT_NAME).write_text(json.dumps(out, ensure_ascii=False, indent=1, sort_keys=True) + '\n',
                                             encoding='utf-8')
            print('   %d files kept in /tdongle/fm-test for verify_reader.py --expect: %s' % (len(out), OUT_NAME),
                  flush=True)
        s.want = None
        s.cd('/')
    else:
        clean_area(s)
    settle(s)
    st = s.state()
    check('power-on image, LUN 0, answer disk and tools setting as found', st['boot'].get('next') ==
          start['boot'].get('next') and st['active'] == start['active'] and st['answer'].get('set') ==
          start['answer'].get('set') and st['answer'].get('next') == start['answer'].get('next') and
          st['tools'].get('setting') == start['tools'].get('setting'),
          {'boot next': st['boot'].get('next'), 'active': st['active'], 'answer': st['answer'], 'tools': st['tools']})
    rate = lambda b, t: b / 1024 / max(t, 1e-6)  # noqa: E731
    print('throughput over the USB console: up %.1f KB/s (%d bytes in %.1f s of fm put), down %.1f KB/s (%d bytes in '
          '%.1f s of fm get)' % (rate(*numbers['up']), numbers['up'][0], numbers['up'][1], rate(*numbers['down']),
                                 numbers['down'][0], numbers['down'][1]), flush=True)
    print('worst heap seen: ' + (s.worst[1] if s.worst else '-'), flush=True)
    print('File manager checks passed; %d commands sent; card writes only inside /tdongle/fm-test%s' % (
        len(s.log), ' (kept for verify_reader.py; --clean removes it)' if args.keep else ' (removed again)'), flush=True)


def run_clean(s):
    check('v0.7 console', 'pong td-usb-tool/0.7' in s.send('ping'))
    check('reader mode off', s.state()['reader'] == 'off')
    check('fm clock', head(s.send('fm clock %d' % local_seconds()), 'clock').get('err') == 'ESP_OK')
    print('   /tdongle/fm-test ' + ('removed' if clean_area(s) else 'was not there'), flush=True)
    settle(s)
    print('worst heap seen: ' + (s.worst[1] if s.worst else '-'), flush=True)
    print('Clean-up passed; %d commands sent; card writes only inside /tdongle/fm-test' % len(s.log), flush=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument('--write', choices=[AREA], help='the folder below /tdongle this check writes in (only fm-test)')
    mode.add_argument('--clean', choices=[AREA], help='only remove /tdongle/fm-test (after --keep)')
    ap.add_argument('--keep', action='store_true', help='leave the uploaded files in /tdongle/fm-test (for verify_reader)')
    ap.add_argument('--out', type=Path, help='with --keep: write DIR/%s, the files left and their SHA-256' % OUT_NAME)
    ap.add_argument('--ephemeral-secrets', action='store_true',
                    help='for the answer-set lock: store missing required test values for this run, cleared at the end')
    args = ap.parse_args(argv)
    if args.out and not args.keep:
        ap.error('--out needs --keep: the files it lists must stay for verify_reader.py --expect')
    if args.clean and (args.keep or args.out or args.ephemeral_secrets):
        ap.error('--clean takes no other option')
    link = Link()
    s = Session(link.ask, hold=link.hold, writes=True, switches={'present'})
    try:
        run_clean(s) if args.clean else run_write(s, args)
    except Exception as e:  # noqa: BLE001 - the log must end saying what stopped the check
        print('STOPPED %s: %s' % (type(e).__name__, redact(verify_answers.scrub(str(e)))), flush=True)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
