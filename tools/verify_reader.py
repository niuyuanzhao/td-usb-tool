#!/usr/bin/env python3
"""Device check of reader mode (v0.7): the whole TF card as the disk of a USB card reader, on an unlocked Mac.

  verify_reader.py [--ro] [--expect FILE]
  verify_reader.py --rw --dir tdongle/fm-test [--expect FILE]

--ro (the default) writes nothing to the card:
  1. Start: `status` (power-on image, LUN 0, answer record, tools setting, reader mode; a reader mode left on by an
     earlier run is ended first: the Mac ejects the card, else `reader off`), `hid` counters, the flight recorder's
     `trace live` counters.
  2. The Mac ejects the dongle's disks (verify_images.eject_all: a disk the computer holds is never switched), then
     `reader ro`; once the worker is done `reader` says mode=ro. `status`: reader mode=ro, LUN 0 type=reader rw=0,
     the only LUN, fm write=reader; `fm cd /` is refused with why=reader (the computer has the card).
  3. macOS: the disk of the card's size whose INQUIRY product is "TF card reader" (USB, external), the medium
     write-protected (WritableMedia false: the WP bit of MODE SENSE) and its volume mounted read-only (WritableVolume
     false, statvfs ST_RDONLY). Nothing is written to it.
  4. The seeded samples on it byte for byte (SHA-256) against their generators: tools/make_samples.py (td-sample.iso,
     the .json sidecars; not td-scratch.img, which the device tests write into), tools/pack_profile.py (the demo
     packages) and tools/make_seed.py (every answer-set and script file), with the read throughput. With --expect, the
     files a JSON {"/tdongle/<path>": "<sha256>"} names (verify_fm.py --keep --out writes one).
  5. `diskutil eject` of the reader disk; the dongle leaves reader mode by itself (`reader` mode=off within 30 s; an
     eject that leaves it on fails, and `reader off` then ends it), and presents what a power-on presents: LUN 0 the
     image of `boot next=` (the built-in disk when none), the power-on image, answer record and tools setting as at
     the start. `hid` nonzero=0; since step 1 no phase error, medium error, Mass Storage Reset or invalid CBW, every
     stall cleared (as verify_boot.py). With --expect or --rw: `fm cd /` and `fm`: the card the dongle mounts afresh
     is clean (write=ok, not dirty).
--rw --dir tdongle/fm-test (opt-in: the computer gets the whole card read-write) runs --ro first
(its root listing is the baseline), then `reader on`: the medium and volume writable; a few files written (and
F_FULLFSYNC'ed) into /tdongle/fm-test only, with the write throughput; what macOS added at the volume root and in
/tdongle (.fseventsd, .Spotlight-V100, ._* ...) is reported, never deleted; eject as in 5; then the dongle's own view:
`fm cd /fm-test`, `fm ls all` lists the files with their sizes and `fm sum` gives their SHA-256; /tdongle/fm-test is
removed with `fm rm` (what macOS put there with it).

Commands go through verify_fm.Session: `reader ro` (and `reader on` only with --rw, `reader off` only to end a reader
mode left on), reads, and with --rw card writes only inside /tdongle/fm-test (it sends only the clean-up's
`fm rm|abort` there). The port name, USB serial number,
chip MAC and the Mac's disk names never appear in the output.
"""
import argparse
import fcntl
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import unicodedata
from pathlib import Path

import make_samples
import make_seed
import verify_answers
from pack_profile import pack_profile
from verify_boot import ANOMALIES, COUNTERS, LIVE
import verify_fm
from verify_fm import (AREA, AREA_PATH, Link, Session, check, clean_area, first, head, local_seconds, need, pattern,
                       redact)
from verify_usb import pairs, plist

PRODUCT = 'TF card reader'  # the reader LUN's INQUIRY product (td_usb), macOS MediaName
DIR = 'tdongle/' + AREA     # the only place --rw writes, below the volume root
# Written by --rw into /tdongle/fm-test: ASCII, a space and Chinese, an emoji, and 4 MiB for the throughput.
RW_FILES = (('reader-ascii.txt', 40), ('reader 空格 中文.txt', 3000), ('reader-🙂.bin', 65536),
            ('reader-4m.bin', 4 << 20))


# ---- the Mac's side (the host tests replace these four) ----

def eject_all():
    verify_fm.eject()  # verify_images.eject_all, its output without the Mac's disk names


def reader_volume(size):
    """The card reader as macOS sees it: {'Whole', 'MediaName', 'BusProtocol', 'Internal', 'Size', 'WritableMedia',
    and, once mounted, 'MountPoint', 'WritableVolume', 'FilesystemType'}, or None. Only external disks of exactly the
    card's size are asked (`diskutil info` of a sleeping backup disk can outlast any timeout); a card with a partition
    table mounts from a partition."""
    rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    found = []
    for row in rows.get('AllDisksAndPartitions', []):
        if row.get('Size') != size:
            continue
        whole = row['DeviceIdentifier']
        info = plist('diskutil', 'info', '-plist', whole)
        if info.get('MediaName') != PRODUCT or info.get('BusProtocol') != 'USB' or info.get('Internal', True):
            continue
        out = {k: info.get(k) for k in ('MediaName', 'BusProtocol', 'Internal', 'Size', 'WritableMedia')}
        out['Whole'] = whole
        mounted = info if info.get('MountPoint') else None
        for part in [p for p in rows.get('AllDisks', []) if p.startswith(whole + 's')] if not mounted else []:
            sub = plist('diskutil', 'info', '-plist', part)
            if sub.get('MountPoint'):
                mounted = sub
                break
        if mounted:
            out.update({k: mounted.get(k) for k in ('MountPoint', 'WritableVolume', 'FilesystemType')})
        found.append(out)
    if len(found) > 1:
        raise RuntimeError('more than one card reader disk on this Mac; refusing disk operations')
    return found[0] if found else None


def eject_disk(info):
    """`diskutil eject` of the reader's whole disk; never forced. macOS sends START STOP UNIT with LoEj."""
    try:
        subprocess.run(['diskutil', 'eject', info['Whole']], check=True, capture_output=True, text=True, timeout=60)
    except subprocess.CalledProcessError as e:
        said = ' '.join((e.stderr or e.stdout or '').split())
        raise RuntimeError('macOS refused to eject the card reader disk: ' + redact(said)) from None
    except subprocess.TimeoutExpired:
        raise RuntimeError('diskutil eject of the card reader disk took more than 60 s') from None


def mounted_read_only(path):
    return bool(os.statvfs(path).f_flag & os.ST_RDONLY)


# ---- references and the volume ----

def seeded_references():
    """[(path below /tdongle, bytes)] of the seeded samples whose bytes the seed keeps exact: as tools/make_seed.py
    builds its targets (demo packages, card-image samples, answer sets, scripts), without KEEP_IF_PRESENT."""
    out = []
    with tempfile.TemporaryDirectory(prefix='td-reader-') as work:
        for name, size in (('demo-a', 65536), ('demo-b', 131072)):
            package = Path(work).resolve() / name  # pack_profile refuses a symlinked path (macOS /var)
            pack_profile(make_seed.ROOT / 'examples/profiles' / name, name, 'Demo ' + name[-1].upper(), package, size)
            for filename in ('config.img', 'profile.json'):
                out.append(('profiles/%s/%s' % (name, filename), (package / filename).read_bytes()))
    out += [('images/' + n, d) for n, d in make_samples.samples()]
    out += make_seed.tree_files()
    return [(rel, data) for rel, data in out if '0:/tdongle/' + rel not in make_seed.KEEP_IF_PRESENT]


def nfc(name):
    return unicodedata.normalize('NFC', name)


def find(root, rel):
    """The file at rel below root; a name is also found in another Unicode normalization (macOS may hand back NFD)."""
    p = Path(root)
    for part in rel.split('/'):
        q = p / part
        if not q.exists() and p.is_dir():
            match = [c for c in p.iterdir() if nfc(c.name) == nfc(part)]
            q = match[0] if len(match) == 1 else q
        if not q.exists():
            return None
        p = q
    return p if p.is_file() else None


def sha_of(path):
    h, n = hashlib.sha256(), 0
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
            n += len(block)
    return h.hexdigest(), n


def names(path):
    return {c.name for c in Path(path).iterdir()} if Path(path).is_dir() else set()


def load_expect(path):
    data = json.loads(Path(path).read_text(encoding='utf-8'))
    good = isinstance(data, dict) and all(isinstance(k, str) and k.startswith('/tdongle/') and isinstance(v, str) and
                                          re.fullmatch(r'[0-9a-f]{64}', v) for k, v in data.items())
    need(good and data, '--expect %s: {"/tdongle/<path>": "<sha256>"}' % Path(path).name, data)
    return data


# ---- the dongle's side ----

def counters(s):
    for line in s.send('trace', timeout=20):
        m = LIVE.match(line)
        if m:
            return dict(zip(COUNTERS, (int(v) for v in m.groups())))
    raise RuntimeError('no `trace live` counters in the reply')


def hid_nonzero(s):
    return pairs(first(s.send('hid'), 'hid counters ')).get('nonzero')


def wait_reader(s, mode, seconds):
    """(the `reader` pairs once mode is reached or None, the last `reader` line). The worker is polled too
    (`profile`): while USB re-enumerates the port may be away for a moment."""
    end, last = time.monotonic() + seconds, ''
    while time.monotonic() < end:
        s.poll('profile')
        line = first(s.poll('reader'), 'reader mode=')
        last = line or last
        if line and pairs(line).get('mode') == mode:
            return pairs(line), line
        time.sleep(.5)
    return None, last


def wait_volume(size, seconds=60):
    """The reader volume once macOS mounted it (a dirty volume is checked by fsck first: allow a minute)."""
    end, vol = time.monotonic() + seconds, None
    while time.monotonic() < end:
        vol = reader_volume(size)
        if vol and vol.get('MountPoint'):
            return vol
        time.sleep(.5)
    check('macOS mounted the card reader disk (product %r, %d bytes)' % (PRODUCT, size), False,
          'seen, not mounted' if vol else 'no such disk')


def enter(s, mode):
    """`reader ro` or `reader on` (mode rw) once the Mac holds no disk of the dongle's; the `status` after it."""
    word = 'ro' if mode == 'ro' else 'on'
    eject_all()
    lines = s.send('reader ' + word, timeout=25, disconnect=True)  # the re-enumeration may cut the reply off
    refused = [l for l in lines if l.startswith('error') or l.startswith('reader %s ESP_ERR' % word)]
    check('reader %s not refused' % word, not refused, lines)
    time.sleep(3)  # the old port goes before the new one is looked for
    got, last = wait_reader(s, mode, 30)
    check('reader mode=%s (result=%s)' % (mode, got and got.get('result')), got and got.get('result') == 'ESP_OK',
          last)
    s.wait_idle()
    st = s.state()
    lun = st['lun0']
    check('status: reader mode=%s, LUN 0 type=reader rw=%d, the only LUN, fm write=reader' % (mode, mode == 'rw'),
          st['reader'] == mode and lun.get('type') == 'reader' and lun.get('rw') == str(int(mode == 'rw')) and
          st['luns'].get('count') == '1' and st['fm'].get('write') == 'reader',
          {'reader': st['reader'], 'lun 0': lun, 'luns': st['luns'], 'fm': st['fm']})
    return st, int(lun.get('blocks', 0)) * int(lun.get('block', 0))


def leave(s):
    """The Mac ejects the reader disk; the dongle must leave reader mode by itself."""
    st = s.state()
    vol = reader_volume(int(st['lun0'].get('blocks', 0)) * int(st['lun0'].get('block', 0)))
    need(vol, 'the card reader disk on the Mac, to eject')
    eject_disk(vol)
    print('   the Mac ejected the card reader disk', flush=True)
    time.sleep(3)
    got, last = wait_reader(s, 'off', 30)
    check('the dongle left reader mode by itself after the eject (reader mode=off)',
          got and got.get('result') == 'ESP_OK',
          'the Mac ejected the card reader disk, but the dongle stayed in reader mode for 30 s (%s): the eject did '
          'not end it (START STOP UNIT with LoEj)' % (last or 'no reply') if not got else last)


def end_reader(s):
    """A reader mode still on (an earlier run, or a failed check): the Mac ejects the card if it has it, else (or if
    that does not end it) `reader off`, allowed once the computer holds nothing. Bounded."""
    st = s.state()
    if st['reader'] in (None, 'off'):
        return
    vol = reader_volume(int(st['lun0'].get('blocks', 0)) * int(st['lun0'].get('block', 0)))
    if vol:
        eject_disk(vol)
        time.sleep(3)
        if wait_reader(s, 'off', 20)[0]:
            print('   reader mode ended: the Mac ejected the card', flush=True)
            return
    s.send('reader off', timeout=25, disconnect=True)
    time.sleep(3)
    got, last = wait_reader(s, 'off', 30)
    need(got, 'reader off ends reader mode', last)
    print('   reader mode ended with `reader off`', flush=True)


# ---- the phases ----

def phase_ro(s, expect):
    print('2. Reader mode read-only', flush=True)
    st, size = enter(s, 'ro')
    r = head(s.send('fm cd /', timeout=25), 'cd')
    check('fm refused while the computer has the card: why=reader', r.get('why') == 'reader', r)
    vol = wait_volume(size)
    print('   %s volume, %d bytes' % (vol.get('FilesystemType'), size), flush=True)
    check('macOS sees %r: USB, external, the card\'s %d bytes' % (PRODUCT, size), vol.get('MediaName') == PRODUCT and
          vol.get('BusProtocol') == 'USB' and vol.get('Internal') is False and vol.get('Size') == size,
          {k: vol.get(k) for k in ('MediaName', 'BusProtocol', 'Internal', 'Size')})
    check('the medium is write-protected (WritableMedia false: MODE SENSE WP)', vol.get('WritableMedia') is False,
          vol.get('WritableMedia'))
    check('macOS mounted the volume read-only', vol.get('WritableVolume') is False and
          mounted_read_only(vol['MountPoint']), {'WritableVolume': vol.get('WritableVolume')})
    root = Path(vol['MountPoint'])
    print('3. Seeded samples', flush=True)
    refs = seeded_references()
    t0, total, missing, different = time.monotonic(), 0, [], []
    for rel, data in refs:
        path = find(root, 'tdongle/' + rel)
        if path is None:
            missing.append(rel)
            continue
        sha, n = sha_of(path)
        total += n
        if sha != hashlib.sha256(data).hexdigest():
            different.append(rel)
    seconds = time.monotonic() - t0
    check('%d seeded files byte for byte as their generators make them (%d bytes, read at %.0f KB/s)' % (
        len(refs), total, total / 1024 / max(seconds, 1e-6)), not missing and not different,
          {'missing': missing, 'different': different})
    for path, want in sorted((expect or {}).items()):
        f = find(root, path.lstrip('/'))
        have = sha_of(f)[0] if f else None
        check('%s on the reader volume, SHA-256 as uploaded' % path, have == want, have or 'missing')
    before = (names(root), names(root / 'tdongle'))
    print('4. Eject', flush=True)
    leave(s)
    return before


def write_file(path, data):
    """Write and flush through to the medium (fsync, then F_FULLFSYNC: the drive's cache too)."""
    with open(path, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
        try:
            fcntl.fcntl(f.fileno(), fcntl.F_FULLFSYNC)
        except (AttributeError, OSError):
            pass  # a file system that has no F_FULLFSYNC: fsync was the flush


def phase_rw(s, before):
    print('6. Reader mode read-write (writes only inside /tdongle/fm-test)', flush=True)
    st, size = enter(s, 'rw')
    vol = wait_volume(size)
    check('the medium and the volume are writable', vol.get('WritableMedia') is True and
          vol.get('WritableVolume') is True and not mounted_read_only(vol['MountPoint']),
          {k: vol.get(k) for k in ('WritableMedia', 'WritableVolume')})
    root = Path(vol['MountPoint'])
    base = root / 'tdongle'
    need(base.is_dir(), '/tdongle on the reader volume')
    area = base / AREA
    if area.exists():
        print('   /tdongle/fm-test was there already (an earlier run): removed with the rest at the end', flush=True)
    area.mkdir(exist_ok=True)
    written, total = {}, 0
    t0 = time.monotonic()
    for name, size_ in RW_FILES:
        data = pattern(size_, 'reader ' + name)
        write_file(area / name, data)
        written[name] = data
        total += size_
    seconds = time.monotonic() - t0
    rate = total / 1024 / max(seconds, 1e-6)
    check('%d files, %d bytes written into /tdongle/fm-test (%.0f KB/s, fsync and F_FULLFSYNC)' % (
        len(written), total, rate), all(sha_of(area / n)[0] == hashlib.sha256(d).hexdigest() for n, d in written.items()))
    added_root = sorted(names(root) - before[0])
    added_base = sorted(names(base) - before[1] - {AREA})
    extra = sorted(n for n in names(area) if n not in written)
    print('   macOS added at the volume root (reported, not deleted): ' + (', '.join(added_root) or 'nothing'), flush=True)
    print('   macOS added in /tdongle (reported, not deleted): ' + (', '.join(added_base) or 'nothing'), flush=True)
    print('   macOS added in /tdongle/fm-test (removed with it): ' + (', '.join(extra) or 'nothing'), flush=True)
    print('7. Eject', flush=True)
    leave(s)
    print("8. The dongle's view of what macOS wrote", flush=True)
    check('fm clock', head(s.send('fm clock %d' % local_seconds()), 'clock').get('err') == 'ESP_OK')
    s.cd(AREA_PATH)
    listed = {nfc(e['name']): e for e in s.ls(hidden=True)}
    for name, data in written.items():
        e = listed.get(nfc(name))
        check('fm ls: %s, %d bytes' % (name, len(data)), e and e['kind'] == 'f' and e['size'] == len(data), e)
        check('fm sum %s: the SHA-256 macOS wrote' % name, s.sum(e['name'], len(data)).get('sha256') ==
              hashlib.sha256(data).hexdigest())
    others = sorted(n for n in listed if n not in {nfc(k) for k in written})
    print('   the dongle also lists in /tdongle/fm-test: ' + (', '.join(others) or 'nothing'), flush=True)
    clean_area(s)
    print('   write throughput through reader mode: %.0f KB/s (%d bytes in %.1f s)' % (rate, total, seconds), flush=True)


def check_after(s, start, base, fm_check, step):
    print('%s. After reader mode' % step, flush=True)
    s.wait_idle()
    st = s.state()
    b = start['boot'].get('next')
    want = b if b not in (None, 'none', 'unknown') else 'builtin'
    check('the power-on presentation again: boot next=%s, LUN 0 %s' % (b, want),
          st['reader'] == 'off' and st['boot'].get('next') == b and st['active'] == want and
          st['lun0'].get('type') != 'reader',
          {'reader': st['reader'], 'boot': st['boot'], 'active': st['active'], 'lun 0': st['lun0']})
    check('the answer record (next=%s) and the tools setting (%s) as at the start' % (
        start['answer'].get('next'), start['tools'].get('setting')),
          st['answer'].get('next') == start['answer'].get('next') and
          st['tools'].get('setting') == start['tools'].get('setting'), {'answer': st['answer'], 'tools': st['tools']})
    check('HID silent: hid counters nonzero=0', hid_nonzero(s) == '0')
    now = counters(s)
    need(all(now[k] >= base[k] for k in ('cmds', 'phase', 'stalls', 'medium', 'msr', 'bad')),
         'the flight recorder kept its counters (no power loss)', (base, now))
    delta = {k: now[k] - base[k] for k in COUNTERS if k != 'max_ms'}
    print('   trace since the start: ' + ' '.join('%s=%d' % kv for kv in delta.items()) + ' max_ms=%d' % now['max_ms'],
          flush=True)
    check('no phase error, medium error, Mass Storage Reset or invalid CBW', not any(delta[k] for k in ANOMALIES),
          {k: delta[k] for k in ANOMALIES})
    check('every stall recovered by the host (clear halt)', delta['stalls'] == delta['clears'],
          'stalls=%d clears=%d' % (delta['stalls'], delta['clears']))
    if fm_check:
        s.want = None
        s.cd('/')
        state, lines = s.fm_state()
        check('the card the dongle mounts afresh is clean (fm write=ok, not dirty)', state.get('write') == 'ok', lines)


def run(args):
    s = Session(Link().ask, writes=args.rw, switches={'reader ro', 'reader off'} | ({'reader on'} if args.rw else set()))
    print('1. Start', flush=True)
    check('v0.7 console', 'pong td-usb-tool/0.7' in s.send('ping'))
    start = s.state()
    print('   power-on image %s, LUN 0 %s (%s), answer next=%s, tools setting=%s, reader mode=%s' % (
        start['boot'].get('next'), start['active'], start['lun0'].get('type'), start['answer'].get('next'),
        start['tools'].get('setting'), start['reader']), flush=True)
    if start['reader'] != 'off':
        print('   reader mode was on at the start (an earlier run?): ending it first', flush=True)
        end_reader(s)
        start = s.state()
    expect = load_expect(args.expect) if args.expect else None
    base = counters(s)
    check('HID silent at the start: hid counters nonzero=0', hid_nonzero(s) == '0')
    try:
        before = phase_ro(s, expect)
        if args.rw:
            phase_rw(s, before)
    finally:
        try:
            end_reader(s)
        except Exception as e:  # noqa: BLE001 - the first failure is the one to report
            print('NOTE could not end reader mode: %s' % e, flush=True)
    check_after(s, start, base, bool(args.rw or expect), 9 if args.rw else 5)
    print('worst heap seen: ' + (s.worst[1] if s.worst else '-'), flush=True)
    print('Reader mode checks passed; %d commands sent; %s' % (
        len(s.log), 'card writes only inside /tdongle/fm-test (removed again)' if args.rw else 'nothing written to the card'),
        flush=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument('--ro', action='store_true', help='read-only (the default): nothing is written to the card')
    mode.add_argument('--rw', action='store_true', help='also read-write, writing only into --dir (opt-in)')
    ap.add_argument('--dir', choices=[DIR], help='with --rw: the only folder written, tdongle/fm-test')
    ap.add_argument('--expect', type=Path, help='a JSON {"/tdongle/<path>": "<sha256>"} to find on the volume')
    args = ap.parse_args(argv)
    if args.rw != bool(args.dir):
        ap.error('--rw and --dir %s go together' % DIR)
    try:
        run(args)
    except Exception as e:  # noqa: BLE001 - the log must end saying what stopped the check
        print('STOPPED %s: %s' % (type(e).__name__, verify_answers.scrub(redact(str(e)))), flush=True)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
