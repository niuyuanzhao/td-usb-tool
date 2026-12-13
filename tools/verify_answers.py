#!/usr/bin/env python3
"""Device regression for the answer disk (stage 2), unattended on an unlocked Mac. Nothing is written to the TF card
and no HID input is sent; the only thing stored in the dongle is the test set's values in NVS, cleared again at the
end.

Needs the set tests/answers/debian-preseed-test on the card as /tdongle/answers/debian-preseed-test (the seed image
writes it, tools/make_seed.py), td-sample.iso in /tdongle/images (seeded too), and the values of its secret variables: a file
of KEY=VALUE lines (the format of tools/sim_dongle's ANSWER_VALUES) named by --values or by the environment variable
TD_ANSWER_VALUES, and/or one environment variable per key, TD_ANSWER_VALUE_<KEY> (TD_ANSWER_VALUE_ROOT_PASSWORD).
With --ephemeral-secrets (accepted for the default synthetic test set only), any required secret not supplied by
--values or the environment is generated ephemerally in memory for this run, registered for leak scrubbing before
anything runs, and cleared from NVS at the end. Secrets go to the dongle only: never printed, never on a command line,
never written to a file. Use test secrets of at least 8 bytes that occur nowhere in `answer show`, so the leak checks
mean something. Non-secret values are arguments (default for the default set: disk=vda, which is never a real disk on
the target).

  verify_answers.py [--set-dir DIR] [--values FILE] [--ephemeral-secrets] [--reboot] [--ble-heap] [--dry-run] [key=value ...]

--dry-run prints the planned steps (and which values were found, never what they are) and touches nothing.

Checks, in order:
  1. Start: `status` (its answer and tools lines are kept for step 7); `answers` lists the set; `answer show` matches
     the local answer.json; no secret occurs in it. Stops before changing anything if an answer change is pending,
     the power-on record differs from what is presented (step 7 could not put it back), or the test set itself is
     presented now (its values would be overwritten and cleared).
  2. `answer set <set> <key>=<value>` for every value, percent-encoded (a space as '|', '%', '|', control and
     non-ASCII bytes as %XX): each reply is `answer set ESP_OK` and a secret is in no line of it, `#done` included
     (it echoes `answer set <set> <key>=*`: the command up to its first '=', then '*'). Then
     `answer show`: set=1 for each, a non-secret value shown as given, a secret's value nowhere (nor in `status`).
  3. `answer on <set>`: status shows the set presented and remembered on LUN 1 (answer disk first; the tools disk,
     when shown, follows on LUN 2); the
     disk "T-Dongle answers" mounts on the Mac as a FAT superfloppy labelled as the set says, its size agrees with
     status (at least 1 MiB), every file equals tools/answer_render.py's render with the same values byte for byte,
     nothing else is on it, and it is read-only (media and volume, a write attempt fails).
  3b. The heap measurement while the answer disk is presented: the optical drive on LUN 0 with td-sample.iso, HID
     idle, and Bluetooth: with --ble-heap (the batch) connected, encrypted and bonded, the link held by
     tools/make_ble_app.sh --heap while the heap is read over USB; without it advertising, no connection attempted.
     One `measurement:` line, which says which; LUN 0 is then the built-in disk.
  4. `tools on`: the answer disk is still LUN 1, the tools disk LUN 2 of 3, and the disk still byte-exact;
     `tools off`: the answer disk is LUN 1 of 2, the same set, still mounted and byte-exact.
  5. `answer off`: status shows shown=0 and next=none, no LUN serves it, the tools disk (when shown) is LUN 1, the
     Mac no longer sees the answer disk.
  6. With --reboot only (the batch passes it: its boot-tools step reboots the dongle anyway): `answer on`, eject,
     `reboot`: the set is presented at power-on (`answer detail=<set>: shown at power-on`) and byte-exact, so the
     values survived in NVS; `answer off`, `reboot`: `answer next=none`, `answer detail=no answer disk at power-on`,
     no answer LUN. Without --reboot, do this by hand after step 5, then run step 7 by rerunning nothing: eject on
     the Mac, `answer on <set>`, eject, `reboot`, check `status` and the disk as above; `answer off`, eject,
     `reboot`, check `status`; finally clear each value with `answer set <set> <key>=`.
  7. Always, also after a failure: the set presented at the start (or none) and the tools setting come back, then
     every value this run stored is cleared with an empty `answer set`, and `answer show` reports set=0 for each.
     A tools disk shown only for the power-on session (the button) comes back hidden.
"""
import argparse
import errno
import os
import secrets
import subprocess
import sys
import time
from pathlib import Path

import answer_render

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SET_DIR = ROOT / 'tests' / 'answers' / 'debian-preseed-test'
DEFAULT_VALUES = ['disk=vda']  # for the default set: never a real disk on the target
PRODUCT = 'T-Dongle answers'   # the answer LUN's INQUIRY product (components/td_usb/td_usb.c), macOS MediaName
COMMAND_MAX = 153              # COMMAND_LINE_MAX, main/commands.h
SECRET_MIN = 8                 # bytes; a shorter secret could occur in the replies by chance
ENV_FILE = 'TD_ANSWER_VALUES'
ENV_KEY = 'TD_ANSWER_VALUE_'
EPHEMERAL_SOURCE = 'ephemeral test value, cleared at end'

SECRETS = []  # every form of every secret value, for scrub(); filled before anything is sent


# ---- offline: values, encoding, the reference render ----

def generate_ephemeral_secret(var):
    """Generate one per-run test secret in memory that fits var's rules, exceeds SECRET_MIN, and includes an encoded
    character ('%' or '|') when allowed so answer_text_encode/decode and forms() are exercised."""
    allowed = answer_render.chars_set(var['chars'])
    suffix = ''
    for ch in ('%', '|'):
        if ord(ch) in allowed:
            suffix = ch
            break
    # token_urlsafe(12) produces 16 base64url chars ([A-Za-z0-9_-]); filter to var['chars'] if narrower.
    pool = [chr(b) for b in sorted(allowed) if chr(b).isalnum() or chr(b) in '-_']
    if not pool:
        pool = [chr(b) for b in sorted(allowed)]
    need = min(max(SECRET_MIN, 16), var['max'] - len(suffix))
    body = secrets.token_urlsafe(12)[:need]
    if any(ord(c) not in allowed for c in body):
        body = ''.join(secrets.choice(pool) for _ in range(need))
    return body + suffix


def encode_value(value):
    """A value as `answer set` takes it (answer_text_decode): ' ' as '|'; '%', '|', control and non-ASCII bytes as
    %XX, so the command stays ASCII (its `#done` line echoes it only up to the '=', main/commands.def)."""
    out = []
    for b in value.encode('utf-8'):
        if b == 0x20:
            out.append('|')
        elif b in (0x25, 0x7C) or b < 0x20 or b >= 0x7F:
            out.append('%%%02X' % b)
        else:
            out.append(chr(b))
    return ''.join(out)


def forms(value):
    """How a value could appear in a reply: as is, with spaces as '|', or escaped (answer_text_encode)."""
    return {value, value.replace(' ', '|'), encode_value(value)}


def leaks(lines, value):
    return any(f in line for f in forms(value) for line in lines)


def scrub(text):
    for f in sorted(SECRETS, key=len, reverse=True):
        text = text.replace(f, '<secret>')
    return text


def set_command(set_id, key, value):
    return 'answer set %s %s=%s' % (set_id, key, encode_value(value))


def load_values(s, set_id, cli, path, path_source, ephemeral_secrets=False, set_dir=None):
    """{key: (value, source)} for the set s (answer_render.parse form), and the problems that stop a device run.
    Sources, later ones winning: the values file, TD_ANSWER_VALUE_<KEY>, the command line (non-secret only); with
    ephemeral_secrets (default synthetic test set only), any still-missing required secret gets a per-run random
    value registered in SECRETS before returning."""
    by_key = {v['key']: v for v in s['vars']}
    out, problems = {}, []

    def take(key, value, source):
        if key not in by_key:
            problems.append('%s (%s): the set has no such variable' % (key, source))
        else:
            out[key] = (value, source)

    if path:
        try:
            text = Path(path).read_bytes().decode('utf-8')
        except OSError as e:
            problems.append('the values file (%s) cannot be read: %s' % (path_source, e.strerror or type(e).__name__))
            text = ''
        except UnicodeDecodeError:
            problems.append('the values file (%s) is not UTF-8' % path_source)
            text = ''
        for n, line in enumerate(text.split('\n'), 1):
            line = line.rstrip('\r')
            if not line:
                continue
            if '=' not in line or line.startswith('='):
                problems.append('values file line %d: not KEY=VALUE' % n)
                continue
            key, value = line.split('=', 1)
            take(key, value, 'the values file')
    for var in s['vars']:
        name = ENV_KEY + var['key'].upper()
        if name in os.environ:
            take(var['key'], os.environ[name], name)
    for kv in cli:
        key, eq, value = kv.partition('=')
        if not eq or not key:
            problems.append('%r: expected key=value' % kv)
        elif by_key.get(key, {}).get('kind') == 'secret':
            problems.append('%s: a secret is never taken from the command line (every local process can read it)' % key)
        else:
            take(key, value, 'the command line')
    if ephemeral_secrets:
        target = Path(set_dir).resolve() if set_dir is not None else None
        if target != DEFAULT_SET_DIR.resolve():
            problems.append('--ephemeral-secrets is allowed only for the default synthetic test set (%s)' %
                            os.path.relpath(str(DEFAULT_SET_DIR), str(ROOT)))
        else:
            for var in s['vars']:
                if var['kind'] == 'secret' and var['default'] is None and var['key'] not in out:
                    val = generate_ephemeral_secret(var)
                    SECRETS.extend(forms(val))
                    take(var['key'], val, EPHEMERAL_SOURCE)
    for var in s['vars']:
        if var['default'] is None and var['key'] not in out:
            problems.append('%s: required, no value given' % var['key'])
    for key, (value, _) in out.items():
        var = by_key[key]
        if var['kind'] == 'secret':
            for f in forms(value):
                if f not in SECRETS:
                    SECRETS.append(f)
        try:
            answer_render.check_value(var, value)  # its reasons name the key, never the value
        except answer_render.Refused as e:
            problems.append(str(e))
            continue
        if var['kind'] == 'secret' and len(value.encode('utf-8')) < SECRET_MIN:
            problems.append('%s: a test secret needs at least %d bytes, so the leak checks mean something' %
                            (key, SECRET_MIN))
        length = len(set_command(set_id, key, value))
        if length > COMMAND_MAX:
            problems.append('%s: the command would be %d bytes, more than %d' % (key, length, COMMAND_MAX))
    return out, problems


def lossy(text):
    """Text as verify_usb.ask hands a reply over (decoded as ASCII, other bytes replaced)."""
    return None if text is None else text.encode('utf-8').decode('ascii', 'replace')


def plan(set_id, label, reboot, ble):
    return [
        '1. status: keep the answer and tools lines; `answers` lists %s; `answer show` matches answer.json' % set_id,
        '2. answer set %s <key>=<value> for each value; answer show: set=1, no secret visible' % set_id,
        '3. eject on the Mac; answer on %s; wait for "%s" mounted as %s; compare every file with the reference '
        'render; write attempt must fail' % (set_id, PRODUCT, label),
        '3b. heap measurement: td-sample.iso on LUN 0 beside the answer disk, HID idle, Bluetooth %s; one '
        '`measurement:` line; LUN 0 back to the built-in disk' % ('connected (make_ble_app.sh --heap)' if ble else
                                                                   'advertising'),
        '4. tools on: answer disk on LUN 1, tools disk on LUN 2; tools off: answer disk on LUN 1 of 2, same set, '
        'still mounts and byte-exact',
        '5. eject; answer off: the disk disappears, status shown=0, the tools disk (when shown) on LUN 1',
        ('6. answer on, eject, reboot: presented at power-on, byte-exact; answer off, eject, reboot: none'
         if reboot else '6. reboot persistence: not run (no --reboot); manual steps in the docstring'),
        '7. always: answer disk and tools setting as at step 1; answer set %s <key>= for each key stored; '
        'answer show: set=0' % set_id,
    ]


# ---- device: helpers from the other regressions, imported only for a device run ----

def load_device_helpers():
    global ask, eject_all, listing, media, mount, result, wait_media, wait_idle, pairs, check_text, tools_switch
    global heap_lines, heap_measurement_text
    global reboot
    from verify_usb import ask, check as check_text, heap_lines, heap_measurement as heap_measurement_text  # noqa: F401
    from verify_images import eject_all, listing, media, mount, result, wait_media, wait_idle, pairs  # noqa: F401
    from verify_boot import tools_switch, reboot  # noqa: F401


def check(name, good, detail=''):
    """verify_usb.check, with every secret blanked out of the detail."""
    check_text(name, good, scrub(detail if isinstance(detail, str) else repr(detail)))


def ask_secret(cmd, shown):
    """ask() for a command carrying a secret: its own timeout message repeats the command and the reply."""
    try:
        return ask(cmd, timeout=25)
    except Exception:  # noqa: BLE001 - whatever failed, the message must not carry the command
        raise RuntimeError('No completed reply for ' + shown) from None


def state():
    """The status lines this check reads: answer (set, shown, lun, pending, result, next, rendered, bytes, detail),
    tools, the presented LUNs and their count."""
    lines = ask('status')
    first = lambda prefix: next((l for l in lines if l.startswith(prefix)), '')  # noqa: E731
    answer = pairs(first('answer set='))
    answer.update(pairs(first('answer next=')))
    answer['detail'] = first('answer detail=')[len('answer detail='):]
    luns = {}
    for line in lines:
        words = line.split()
        if len(words) > 1 and words[0] == 'lun' and words[1].isdigit():
            luns[int(words[1])] = pairs(line)
    return {'answer': answer, 'tools': pairs(first('tools setting=')), 'luns': luns,
            'count': pairs(first('luns ')).get('count'), 'lines': lines}


def wait_answer(want, seconds=45):
    """Poll status until the answer job is applied: nothing pending and `answer set=` is want ('none' for off)."""
    end = time.monotonic() + seconds
    last = {}
    while time.monotonic() < end:
        try:
            s = state()
        except (OSError, RuntimeError):  # the port goes away while USB re-enumerates
            time.sleep(.5)
            continue
        last = s['answer']
        if last.get('pending') == '0' and last.get('set') == want:
            return s
        time.sleep(.5)
    check('answer disk ' + ('removed' if want == 'none' else want) + ' applied', False, last)


def answer_switch(words, want):
    """`answer on <set>` or `answer off` with no disk held: it re-enumerates USB, which cuts the reply off, so only
    an immediate refusal comes back; the outcome is read from status."""
    eject_all()
    lines = ask(words, timeout=25, disconnect=True)
    head = words.split()[0] + ' ' + words.split()[1] + ' '
    refused = [l for l in lines if (l.startswith(head) and l != head + 'ESP_OK') or l.startswith('error')]
    check(words + ' not refused', not refused, refused + [l for l in lines if l.startswith('answer detail=')])
    time.sleep(3)  # the old port must be gone before the new one is looked for
    return wait_answer(want)


def present(set_id):
    s = answer_switch('answer on ' + set_id, set_id)
    a = s['answer']
    check('answer disk ' + set_id + ' presented and remembered', a.get('shown') == '1' and
          a.get('result') == 'ESP_OK' and a.get('next') == set_id and ': shown, ' in a['detail'], a)
    return s


def remove():
    s = answer_switch('answer off', 'none')
    a = s['answer']
    check('answer off: status shown=0, nothing remembered', a.get('shown') == '0' and a.get('lun') == '-1' and
          a.get('next') == 'none' and a.get('result') == 'ESP_OK', a)
    check('no LUN serves the answer disk', not any(l.get('type') == 'answers' for l in s['luns'].values()), s['luns'])
    check_layout(s, None, tools_shown(s))
    end = time.monotonic() + 15
    while media(PRODUCT) and time.monotonic() < end:
        time.sleep(.5)
    check('the Mac no longer sees the answer disk', media(PRODUCT) is None)
    return s


def check_layout(s, set_id, tools):
    """The LUN order, answer disk first: LUN 0, then the answer disk set_id on LUN 1 while it is presented (None: it
    is not), then the tools disk while it is shown (tools) on the next LUN; no gap, nothing after them."""
    count = 1 + bool(set_id) + bool(tools)
    if set_id:
        lun = s['luns'].get(1, {})
        check('answer disk on LUN 1', s['answer'].get('lun') == '1' and lun.get('type') == 'answers' and
              lun.get('id') == set_id and lun.get('rw') == '0' and lun.get('block') == '512',
              {'answer lun': s['answer'].get('lun'), 'lun 1': lun})
    if tools:
        n = count - 1
        check('tools disk on LUN %d' % n, s['luns'].get(n, {}).get('type') == 'tools', s['luns'].get(n))
    check('%d LUNs, contiguous' % count, s['count'] == str(count) and sorted(s['luns']) == list(range(count)),
          {'count': s['count'], 'luns': sorted(s['luns'])})


def tools_shown(s):
    return s['tools'].get('shown') == '1'


def disk_tree(root, want_files, want_dirs):
    """{path: bytes} and {directory} on the mounted volume, '/'-separated. A hidden name the render does not have
    (macOS metadata) is left out."""
    files, dirs = {}, set()
    for top, subdirs, names in os.walk(root):
        rel = Path(top).relative_to(root).as_posix()
        prefix = '' if rel == '.' else rel + '/'
        kept = []
        for d in sorted(subdirs):
            if d.startswith('.') and prefix + d not in want_dirs:
                continue
            kept.append(d)
            dirs.add(prefix + d)
        subdirs[:] = kept
        for n in sorted(names):
            if n.startswith('.') and prefix + n not in want_files:
                continue
            files[prefix + n] = (Path(top) / n).read_bytes()
    return files, dirs


def compare(have, want):
    """Sizes and the first differing byte; never content (a rendered file may hold a secret)."""
    if have == want:
        return '%d bytes' % len(have)
    at = next((i for i in range(min(len(have), len(want))) if have[i] != want[i]), min(len(have), len(want)))
    return '%d bytes, want %d, first difference at byte %d' % (len(have), len(want), at)


def check_disk(s, label, files, dirs, write_test=False):
    item = wait_media(PRODUCT, 30)  # a disk the Mac cannot mount is a fault of the emulated disk
    print('   answer disk on %s: %s %s (%s, %s)' % (item.get('Volume'), item.get('FilesystemType'),
                                                 item.get('VolumeName'), item.get('Content'),
                                                 item.get('FilesystemName')), flush=True)
    check('answer disk label ' + label, item.get('VolumeName') == label, item.get('VolumeName'))
    check('FAT superfloppy: the volume is the whole disk', item.get('FilesystemType') == 'msdos' and
          item.get('Volume') == item.get('DeviceIdentifier'),
          {k: item.get(k) for k in ('FilesystemType', 'Volume', 'DeviceIdentifier', 'Content')})
    size = int(s['answer'].get('bytes') or 0)
    lun = s['luns'].get(int(s['answer'].get('lun') or -1), {})
    check('size: status, LUN and Mac agree, at least 1 MiB', size >= 1 << 20 and size % 512 == 0 and
          int(lun.get('blocks') or 0) * 512 == size and item.get('Size') == size,
          {'status bytes': size, 'lun blocks': lun.get('blocks'), 'Mac size': item.get('Size')})
    check('read-only media and volume', item.get('WritableMedia') is False and item.get('WritableVolume') is False,
          {k: item.get(k) for k in ('WritableMedia', 'WritableVolume')})
    root = Path(item['MountPoint'])
    have, have_dirs = disk_tree(root, files, dirs)
    check('exactly the rendered files and directories', sorted(have) == sorted(files) and have_dirs == set(dirs),
          {'files': sorted(have), 'dirs': sorted(have_dirs)})
    for path in sorted(files):
        check(path + ' byte-exact with the reference render', have[path] == files[path], compare(have[path], files[path]))
    if write_test:
        try:
            with (root / 'TD_WRITE_TEST.TXT').open('xb') as out:
                out.write(b'write-protection test\n')
        except OSError as e:
            check('answer disk refuses writes', e.errno in (errno.EROFS, errno.EACCES, errno.EPERM),
                  errno.errorcode.get(e.errno, str(e.errno)))
        else:
            raise RuntimeError('FAIL: the answer disk is writable')


# ---- `answers` and `answer show` ----

def find_set(set_id):
    """The set's `answers id=` line as pairs (verify_images.listing pages through them); None when the card has no
    such entry."""
    return next((p for p in listing('answers') if p.get('id') == set_id), None)


def show(set_id):
    lines = [l for l in ask('answer show ' + set_id, timeout=25) if not l.startswith('#done ')]
    check('answer show ' + set_id, any(l.startswith('answer set=' + set_id + ' label=') for l in lines), lines)
    return lines


def decode_text(text):
    """answer_text_decode: '|' is a space, %XX any byte."""
    out, i = bytearray(), 0
    while i < len(text):
        if text[i] == '|':
            out.append(0x20)
            i += 1
        elif text[i] == '%' and i + 2 < len(text) and all(c in '0123456789abcdefABCDEF' for c in text[i + 1:i + 3]):
            out.append(int(text[i + 1:i + 3], 16))
            i += 3
        else:
            out += text[i].encode('utf-8')
            i += 1
    return out.decode('utf-8', 'replace')


def parse_show(lines):
    """`answer show` (main/answer_store.h): the header pairs, the set's text fields, and per variable its header
    pairs plus label/chars/default/value and the list of choices. A field goes on in the next line with '+='."""
    head, fields, variables = {}, {}, {}

    def put(target, name, more, text):
        if name == 'choice':
            choices = target.setdefault('choice', [])
            if more and choices:
                choices[-1] += text
            else:
                choices.append(text)
        elif more:
            target[name] = target.get(name, '') + text
        else:
            target[name] = text

    def split(tail):
        at = tail.find('=')
        if at <= 0:
            return None
        more = tail[at - 1] == '+'
        return tail[:at - 1] if more else tail[:at], more, tail[at + 1:]

    for line in lines:
        if line.startswith('answer set=') and ' label=' in line:
            head = pairs(line)
        elif line.startswith('answer var='):
            key, _, tail = line[len('answer var='):].partition(' ')
            var = variables.setdefault(key, {'choice': []})
            if tail.startswith('kind='):
                var.update(pairs(tail))
            elif split(tail):
                put(var, *split(tail))
        elif line.startswith('answer ') and split(line[len('answer '):]):
            put(fields, *split(line[len('answer '):]))
    decoded = {k: decode_text(v) for k, v in fields.items()}
    for var in variables.values():
        for k in ('label', 'chars', 'default', 'value'):
            if k in var:
                var[k] = decode_text(var[k])
        var['choice'] = [decode_text(c) for c in var['choice']]
    return head, decoded, variables


def manifest_differences(lines, s):
    """Fields where the card's set (as `answer show` gives it) differs from the local answer.json."""
    head, fields, variables = parse_show(lines)
    diffs = []

    def same(what, have, want):
        if have != want:
            diffs.append(what)

    same('label', head.get('label'), s['label'])
    same('vars', head.get('vars'), str(len(s['vars'])))
    same('files', head.get('files'), str(len(s['files'])))
    for name in ('name', 'image', 'target', 'destructive'):
        same(name, fields.get(name), lossy(s[name]))
    same('variable keys', list(variables), [v['key'] for v in s['vars']])
    for v in s['vars']:
        got, k, secret = variables.get(v['key'], {}), v['key'], v['kind'] == 'secret'
        same(k + ' kind', got.get('kind'), v['kind'])
        same(k + ' required', got.get('required'), '1' if v['default'] is None else '0')
        same(k + ' max', got.get('max'), str(v['max']))
        same(k + ' label', got.get('label'), lossy(v['label']))
        same(k + ' chars', got.get('chars'), lossy(v['chars']) if v['chars'] else None)
        same(k + ' default', got.get('default'), lossy(v['default']) if v['default'] is not None and not secret else None)
        same(k + ' choices', got.get('choice', []), [lossy(c) for c in v['choices']])
        if secret:
            same(k + ' value hidden', got.get('value'), None)
    return diffs


# ---- the steps ----

def start_state(set_id, s, values):
    print('1. Start state', flush=True)
    st = state()
    a, t = st['answer'], st['tools']
    print('   answer set=%s next=%s pending=%s lun=%s; tools setting=%s shown=%s session=%s' % (
        a.get('set'), a.get('next'), a.get('pending'), a.get('lun'), t.get('setting'), t.get('shown'),
        t.get('session')), flush=True)
    check('start state read', 'set' in a and 'next' in a and t.get('setting') in ('on', 'off'), {'answer': a, 'tools': t})
    check('no answer change pending', a.get('pending') == '0', a)
    check('the power-on record is what is presented (so it can be put back)', a.get('next') == a.get('set'), a)
    check('the test set is not presented now (its values would be overwritten)', a.get('set') != set_id, a)
    listed = find_set(set_id)
    check('test set on the card: /tdongle/answers/' + set_id, bool(listed) and listed.get('dir') == '1', listed)
    lines = show(set_id)
    diffs = manifest_differences(lines, s)
    check('the card\'s set matches the local answer.json', not diffs, 'differs in: ' + ', '.join(diffs))
    variables = parse_show(lines)[2]
    before = [k for k, v in variables.items() if v.get('set') == '1']
    print('   values stored before this run: %s (those this run sets are replaced, then cleared)' %
          (', '.join(before) or 'none'), flush=True)
    # A value stored for a key this run leaves alone stays, and the disk is rendered with it: a visible one goes into
    # the reference render; a secret cannot, so the run stops before changing anything.
    kept = {k: variables[k].get('value', '') for k in before if k not in values}
    hidden = [k for k in kept if kind(s, k) == 'secret']
    check('no secret stored for a key this run does not set', not hidden, hidden)
    secrets = [value for key, (value, _) in values.items() if kind(s, key) == 'secret']
    check('test secrets occur nowhere in `answer show` before they are stored',
          not any(leaks(lines, v) for v in secrets), '%d lines' % len(lines))
    return {'answer': a, 'tools': t, 'kept': kept}


def kind(s, key):
    return next(v['kind'] for v in s['vars'] if v['key'] == key)


def store_values(set_id, s, values, stored):
    print('2. Values', flush=True)
    order = [v['key'] for v in s['vars'] if v['key'] in values]
    for key in order:
        value, source = values[key]
        secret = kind(s, key) == 'secret'
        cmd = set_command(set_id, key, value)
        wait_idle()
        stored.append(key)  # cleared at the end even if the reply is lost
        if secret:
            lines = ask_secret(cmd, 'answer set %s %s=<secret>' % (set_id, key))
        else:
            lines = ask(cmd, timeout=25)
        body = [l for l in lines if not l.startswith('#done ')]
        result = [l for l in body if l.startswith('answer set ') or l.startswith('error')]
        detail = [l for l in body if l.startswith('answer detail=')]
        how = '(%s)' % source if source == EPHEMERAL_SOURCE else '(from %s)' % source
        check('%s stored %s' % (key, how), result == ['answer set ESP_OK'], result + detail)
        # ask() accepts any echo by the clients' rule (verify_usb.done_matches); an answer value must be cut at its '='.
        check(key + ': #done echoes the command up to its \'=\' only',
              lines[-1:] == ['#done ' + cmd[:cmd.index('=') + 1] + '*'])
        if secret:
            check(key + ' in no reply line, #done included', not leaks(lines, value), '%d lines' % len(lines))
    lines = show(set_id)
    variables = parse_show(lines)[2]
    for key in order:
        got = variables.get(key, {})
        if kind(s, key) == 'secret':
            check(key + ': set=1, value hidden', got.get('set') == '1' and 'value' not in got and 'default' not in got,
                  {'set': got.get('set'), 'value line': 'value' in got, 'default line': 'default' in got})
        else:
            check(key + ': set=1, value shown as given', got.get('set') == '1' and
                  got.get('value') == lossy(values[key][0]), {'set': got.get('set'), 'value': got.get('value')})
    secrets = [values[k][0] for k in order if kind(s, k) == 'secret']
    check('no secret value in `answer show`', not any(leaks(lines, v) for v in secrets), '%d lines' % len(lines))
    st = state()['lines']
    check('no secret value in `status`', not any(leaks(st, v) for v in secrets), '%d lines' % len(st))


def umount_builtin():
    """Back to the built-in disk on LUN 0; the computer ejects what it holds first (a held disk is never switched)."""
    eject_all()
    lines = ask('umount', disconnect=True)  # the re-enumeration cuts the reply off
    check('umount not refused', not any(l.startswith('umount ESP_ERR') for l in lines), lines)
    time.sleep(3)  # the old port must be gone before the new one is looked for
    err, detail = result(wait_idle())
    check('built-in disk presented again', err == 'ESP_OK' and state()['luns'].get(0, {}).get('id') == 'builtin',
          detail)


def presented(set_id, when):
    """The plan's measurement condition: the optical drive on LUN 0 and the answer disk set_id presented beside it."""
    s = state()
    check('answer disk %s still presented beside the drive (%s)' % (set_id, when), s['answer'].get('set') == set_id and
          s['answer'].get('shown') == '1' and s['luns'].get(0, {}).get('type') == 'cdrom',
          {'answer': s['answer'], 'lun 0': s['luns'].get(0)})


def heap_measurement(set_id, ble):
    """Heap with the plan's things on at once: the optical drive presenting td-sample.iso on LUN 0, the answer disk
    presented beside it, HID idle, and Bluetooth. With ble (--ble-heap, the batch): connected, encrypted and bonded,
    held by tools/make_ble_app.sh --heap (verify_ble.py), which reads the heap over USB while the link is up and
    prints the `measurement:` line. Without: advertising, no connection attempted, read here. Either way the line
    says which. The ISO is taken out again, so LUN 0 is the built-in disk as before."""
    print('Heap measurement', flush=True)
    try:
        eject_all()
        err, detail = mount('td-sample.iso')
        check('mounted td-sample.iso beside the answer disk', err == 'ESP_OK' and 'mounted cd-rom ro' in detail, detail)
        wait_media('Virtual DVD-ROM', 30)
        presented(set_id, 'before')
        if ble:
            # The Bluetooth bundle and its host (tools/ble_app) hold the link; the launcher's own deadline is 600 s.
            run = subprocess.run(['bash', str(ROOT / 'tools' / 'make_ble_app.sh'), '--heap'], capture_output=True,
                                 text=True, timeout=700)
            out = (run.stdout + run.stderr).splitlines()
            for line in out:
                print(scrub(line), flush=True)
            check('heap measured with the Bluetooth link held (make_ble_app.sh --heap)', run.returncode == 0 and
                  any(l.startswith('measurement: ') for l in out), 'exit %d' % run.returncode)
        else:
            f, text = heap_measurement_text(heap_lines())
            check('measured with HID idle, nothing sent', f['hid'].get('state') == 'idle' and
                  f['counters'].get('nonzero') == '0', {'hid': f['hid'], 'counters': f['counters']})
            print('measurement: %s; Bluetooth not connected (no connection attempted; --ble-heap holds one)' % text,
                  flush=True)
        presented(set_id, 'after')
    finally:
        umount_builtin()


def answer_on(set_id, label, files, dirs, ble):
    print('3. Answer disk on', flush=True)
    s = present(set_id)
    check_layout(s, set_id, tools_shown(s))
    check_disk(s, label, files, dirs, write_test=True)
    heap_measurement(set_id, ble)


def lun_moves(set_id, label, files, dirs):
    print('4. LUNs with and without the tools disk', flush=True)
    tools_switch(True)
    s = state()
    check('tools disk shown', s['tools'].get('shown') == '1', s['tools'])
    check('the same set presented', s['answer'].get('set') == set_id and s['answer'].get('shown') == '1', s['answer'])
    check_layout(s, set_id, True)
    check_disk(s, label, files, dirs)
    tools_switch(False)
    s = state()
    check('tools disk hidden', s['tools'].get('shown') == '0', s['tools'])
    check('still the same set after tools off', s['answer'].get('set') == set_id and s['answer'].get('shown') == '1',
          s['answer'])
    check_layout(s, set_id, False)
    check_disk(s, label, files, dirs)


def reboot_persistence(set_id, label, files, dirs):
    print('6. Reboot persistence', flush=True)
    present(set_id)
    reboot()  # verify_boot: eject on the Mac, `reboot`, wait for the port and the worker
    s = state()
    a = s['answer']
    check('presented again at power-on', a.get('set') == set_id and a.get('shown') == '1' and
          a.get('result') == 'ESP_OK' and a.get('next') == set_id and a['detail'].endswith(': shown at power-on'), a)
    check_layout(s, set_id, tools_shown(s))
    check_disk(s, label, files, dirs)  # the values came back from NVS
    remove()
    reboot()
    s = state()
    a = s['answer']
    check('no answer disk at power-on', a.get('set') == 'none' and a.get('shown') == '0' and a.get('next') == 'none' and
          a['detail'] == 'no answer disk at power-on', a)
    check('no LUN serves the answer disk after the reboot',
          not any(l.get('type') == 'answers' for l in s['luns'].values()), s['luns'])


def restore(start, set_id, stored):
    """Step 7: the answer disk and the tools setting as found, then no test value left in NVS (even if putting the
    state back failed)."""
    try:
        print('7. Restore', flush=True)
        want = start['answer'].get('set')
        if want != 'none':
            present(want)
        elif state()['answer'].get('set') != 'none':
            remove()
        tools_switch(start['tools'].get('setting') == 'on')
        s = state()
        check('answer disk, power-on record and tools setting as at the start', s['answer'].get('set') == want and
              s['answer'].get('next') == start['answer'].get('next') and
              s['tools'].get('setting') == start['tools'].get('setting'), {'answer': s['answer'], 'tools': s['tools']})
    finally:
        clear_values(set_id, stored)


def clear_values(set_id, stored):
    keys = list(dict.fromkeys(stored))
    if not keys:
        return
    print('   clearing the values this run stored: ' + ', '.join(keys), flush=True)
    results = {}
    for key in keys:  # every key is tried before any check can stop the run
        try:
            wait_idle()
            lines = ask('answer set %s %s=' % (set_id, key), timeout=25)
            results[key] = [l for l in lines if l.startswith('answer set ') or l.startswith('answer detail=') or
                            l.startswith('error')]
        except (OSError, RuntimeError) as e:
            results[key] = [str(e)]
    for key in keys:
        check(key + ' cleared', 'answer set ESP_OK' in results[key], results[key])
    variables = parse_show(show(set_id))[2]
    check('no test value left in NVS (set=0)', all(variables.get(k, {}).get('set') == '0' for k in keys),
          {k: variables.get(k, {}).get('set') for k in keys})


def run_device(args, set_dir, s, values, files, dirs):
    set_id = set_dir.name
    load_device_helpers()
    check('v0.7 console', 'pong td-usb-tool/0.7' in ask('ping'))
    wait_idle()
    start = start_state(set_id, s, values)  # stops here, before any change, if the dongle is not in a state to test
    if start['kept']:
        given = {k: v for k, (v, _) in values.items()}
        given.update(start['kept'])
        _, files, dirs = answer_render.render(str(set_dir), given)
    stored = []
    try:
        store_values(set_id, s, values, stored)
        answer_on(set_id, s['label'], files, dirs, args.ble_heap)
        lun_moves(set_id, s['label'], files, dirs)
        print('5. Answer disk off', flush=True)
        remove()
        if args.reboot:
            reboot_persistence(set_id, s['label'], files, dirs)
        else:
            print('6. Reboot persistence: not run (no --reboot); manual steps in the docstring', flush=True)
    finally:
        restore(start, set_id, stored)
    heap = next((l for l in ask('status') if l.startswith('heap ')), '')
    print('  ', heap, flush=True)
    print('All answer disk checks passed%s; no TF writes' % (' (with reboot persistence)' if args.reboot else ''),
          flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('values', nargs='*', metavar='key=value',
                    help='non-secret values (default for the default set: disk=vda)')
    ap.add_argument('--set-dir', type=Path, default=DEFAULT_SET_DIR, help='the local copy of the set on the card')
    ap.add_argument('--values', dest='values_file', help='KEY=VALUE lines (default: the file %s names)' % ENV_FILE)
    ap.add_argument('--ephemeral-secrets', action='store_true',
                    help='generate in-memory test secrets for missing required secrets (default test set only; '
                         'cleared from NVS at end)')
    ap.add_argument('--reboot', action='store_true', help='also check that the set survives a reboot (step 6)')
    ap.add_argument('--ble-heap', action='store_true',
                    help='measure the heap (step 3b) with the Bluetooth link held by tools/make_ble_app.sh --heap')
    ap.add_argument('--dry-run', action='store_true', help='print the planned steps; touch nothing')
    args = ap.parse_args()

    set_dir = args.set_dir.resolve()
    set_id = set_dir.name
    try:
        s = answer_render.parse((set_dir / 'answer.json').read_bytes())
    except (OSError, answer_render.Refused) as e:
        print('FAIL local set %s: %s' % (set_dir, e), flush=True)
        return 1
    cli = args.values or (DEFAULT_VALUES if set_dir == DEFAULT_SET_DIR.resolve() else [])
    path, path_source = (args.values_file, '--values') if args.values_file else (os.environ.get(ENV_FILE), ENV_FILE)
    values, problems = load_values(s, set_id, cli, path, path_source,
                                   ephemeral_secrets=args.ephemeral_secrets, set_dir=set_dir)
    for key, (value, _) in values.items():
        if kind(s, key) == 'secret':
            for f in forms(value):
                if f not in SECRETS:
                    SECRETS.append(f)
    files, dirs = {}, set()
    if not problems:
        try:
            _, files, dirs = answer_render.render(str(set_dir), {k: v for k, (v, _) in values.items()})
        except (OSError, answer_render.Refused) as e:
            problems.append('reference render refused: %s' % scrub(str(e)))

    if args.dry_run:
        print('Dry run: nothing is sent to the dongle and no disk is touched.')
        print('Set %s (%s): label %s, %d variables, %d files' % (set_id, os.path.relpath(str(set_dir), str(ROOT)),
                                                               s['label'], len(s['vars']), len(s['files'])))
        print('Values (never printed):')
        for v in s['vars']:
            if v['key'] in values:
                src = values[v['key']][1]
                where = '(' + src + ')' if src == EPHEMERAL_SOURCE else 'from ' + src
            else:
                where = 'missing' if v['default'] is None else 'default of the set, not stored'
            print('  %s (%s): %s' % (v['key'], v['kind'], where))
        if files:
            print('Reference render: ' + ', '.join('%s %d bytes' % (p, len(d)) for p, d in sorted(files.items())) +
                  (('; directories ' + ', '.join(sorted(dirs))) if dirs else ''))
            print('Commands (secrets hidden):')
            for v in s['vars']:
                if v['key'] in values:
                    n = len(set_command(set_id, v['key'], values[v['key']][0]))
                    text = (set_command(set_id, v['key'], values[v['key']][0]) if v['kind'] != 'secret' else
                            'answer set %s %s=<secret>' % (set_id, v['key']))
                    print('  %s  (%d of %d bytes)' % (text, n, COMMAND_MAX))
        print('Planned steps:')
        for line in plan(set_id, s['label'], args.reboot, args.ble_heap):
            print('  ' + line)
        if problems:
            print('A device run would stop here, before sending anything:')
            for p in problems:
                print('  ' + p)
            return 1
        return 0

    if problems:
        for p in problems:
            print('FAIL ' + p, flush=True)
        print('Nothing was sent to the dongle.', flush=True)
        return 1
    run_device(args, set_dir, s, values, files, dirs)
    return 0


if __name__ == '__main__':
    sys.exit(main())
