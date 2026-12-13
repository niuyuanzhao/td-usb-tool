#!/usr/bin/env python3
"""The answer-set samples (examples/answers/<set>) and their emulator test versions (tests/answers/<set>) are valid.

Every set is parsed with tools/answer_render.py's checks and rendered with its defaults plus test values for the
required variables (a secret: a fake value; a choice: its first choice; a number: its min; a text variable: its entry
in TEXT, e.g. the target disk as the installer names it); templates must render, copy sources exist, labels and sizes stay within the
limits, every file of the set is used and every file is plain ASCII. A test version must equal its sample except
for its name and the added serial-marker lines. When the C synthesizer's dump binary exists (components/td_answer/tests/run.sh builds
build.nosync/answer-host/answer-plain), every set is also dumped to an image, read back with tests/fat_image.py and
compared file by file with the reference rendering.
"""
import difflib
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import answer_render  # noqa: E402
import fat_image  # noqa: E402

SAMPLES = os.path.join(ROOT, 'examples', 'answers')
TESTS = os.path.join(ROOT, 'tests', 'answers')
DUMP = os.path.join(ROOT, 'build.nosync', 'answer-host', 'answer-plain')
FAKE = ['hunter2-test', 'hunter2test']  # secrets: never real ones
# Test values of required text variables, by key. Rendering only: nothing here is ever installed to.
TEXT = {
    'disk': 'vda',                                  # a device name as Anaconda, d-i and Subiquity take it (no /dev/)
    'password_hash': '$6$tdonglesalt$' + 'x' * 86,  # the form of a mkpasswd -m sha-512 hash, of no password
}


def sets(base):
    return sorted(os.path.join(base, n) for n in os.listdir(base)
                  if not n.startswith('.') and os.path.isdir(os.path.join(base, n)))


def test_values(s):
    """A value for every variable without a default: a secret gets the first fake value its rules accept, a choice its
    first choice, a number its min, a text variable its TEXT entry (which its rules must accept)."""
    values = {}
    for var in s['vars']:
        if var['default'] is not None:
            continue
        if var['kind'] == 'secret':
            candidates = FAKE
        elif var['kind'] == 'choice':
            candidates = var['choices']
        elif var['kind'] == 'number':
            candidates = [str(var['min'])]
        else:
            assert var['key'] in TEXT, '%s: required text variable without a test value in TEXT' % var['key']
            candidates = [TEXT[var['key']]]
        for candidate in candidates:
            try:
                answer_render.check_value(var, candidate)
            except answer_render.Refused:
                continue
            values[var['key']] = candidate
            break
        assert var['key'] in values, '%s: no test value fits' % var['key']
    return values


def source_files(set_dir):
    out = set()
    for top, dirs, names in os.walk(set_dir):
        dirs[:] = [d for d in dirs if not d.startswith('.')]
        for n in names:
            if not n.startswith('.'):
                out.add(os.path.relpath(os.path.join(top, n), set_dir).replace(os.sep, '/'))
    return out


def check_set(set_dir):
    name = os.path.relpath(set_dir, ROOT)
    with open(os.path.join(set_dir, 'answer.json'), 'rb') as f:
        raw = f.read()
    assert len(raw) <= answer_render.MANIFEST_MAX, name
    s = answer_render.parse(raw)
    assert answer_render.LABEL_RE.match(s['label']), name
    assert s['vars'] and len(s['files']) <= answer_render.FILES_MAX, name
    values = test_values(s)
    _, files, dirs = answer_render.render(set_dir, values)
    used = {'answer.json'}
    for f in s['files']:
        src = os.path.join(set_dir, *f['source'].split('/'))
        assert os.path.exists(src), '%s: %s missing' % (name, f['source'])
        if f['kind'] == 'template':
            assert os.path.getsize(src) <= answer_render.TEMPLATE_MAX, name
            used.add(f['source'])
        else:
            used |= {p for p in source_files(set_dir) if p == f['source'] or p.startswith(f['source'] + '/')}
    assert source_files(set_dir) == used, '%s: unused files %s' % (name, sorted(source_files(set_dir) - used))
    rendered = sum(len(files[f['path']]) for f in s['files'] if f['kind'] == 'template')
    assert rendered <= answer_render.RENDER_MAX and len(files) + len(dirs) <= answer_render.ENTRIES_MAX, name
    for p, data in files.items():
        assert b'{{' not in data, '%s: %s left a placeholder' % (name, p)
        assert all(b in (9, 10, 13) or 0x20 <= b < 0x7F for b in data), '%s: %s is not plain ASCII' % (name, p)
    # A required variable is really required: without its value the set is refused.
    for key in values:
        rest = {k: v for k, v in values.items() if k != key}
        try:
            answer_render.render(set_dir, rest)
            raise AssertionError('%s: rendered without %s' % (name, key))
        except answer_render.Refused:
            pass
    return s, values, files, dirs


def check_test_version(test_dir):
    """tests/answers/X-test equals examples/answers/X except its name and the marker lines it adds."""
    base = os.path.join(SAMPLES, os.path.basename(test_dir)[:-len('-test')])
    assert os.path.isdir(base), test_dir
    assert source_files(test_dir) == source_files(base), test_dir
    markers = 0
    for rel in sorted(source_files(base)):
        with open(os.path.join(base, rel)) as f:
            a = f.read()
        with open(os.path.join(test_dir, rel)) as f:
            b = f.read()
        if rel == 'answer.json':
            ja, jb = json.loads(a), json.loads(b)
            assert ja.pop('name') != jb.pop('name') and ja == jb, test_dir
            continue
        for line in difflib.ndiff(a.splitlines(), b.splitlines()):
            if line.startswith('- '):
                raise AssertionError('%s/%s: removes %r' % (test_dir, rel, line[2:]))
            if line.startswith('+ '):
                added = line[2:]
                assert (not added.strip() or added.startswith('#') or added in ('%pre', '%end') or
                        ('TDONGLE-' in added and '/dev/ttyS0' in added)), '%s/%s: adds %r' % (test_dir, rel, added)
                markers += 'TDONGLE-' in added
    assert markers == 1, test_dir


def check_dump(set_dir, s, values, files, dirs):
    with tempfile.TemporaryDirectory() as tmp:
        img = os.path.join(tmp, 'answer.img')
        r = subprocess.run([DUMP, '--dump', set_dir, img] + ['%s=%s' % kv for kv in values.items()],
                           capture_output=True, text=True)
        assert r.returncode == 0, '%s: dump refused: %s' % (set_dir, (r.stdout + r.stderr).strip())
        with open(img, 'rb') as f:
            info = fat_image.read(f.read())
    assert info['label_boot'] == s['label'] and info['label_root'] == s['label'], set_dir
    assert set(info['files']) == set(files), (set_dir, sorted(set(info['files']) ^ set(files)))
    for p, data in files.items():
        assert info['files'][p] == data, '%s: %s differs from the reference rendering' % (set_dir, p)
    assert info['dirs'] == dirs, (set_dir, sorted(info['dirs'] ^ dirs))


def dump_text(set_dir, values):
    """The C synthesizer's answer for values: (exit code, its output)."""
    with tempfile.TemporaryDirectory() as tmp:
        r = subprocess.run([DUMP, '--dump', set_dir, os.path.join(tmp, 'answer.img')] +
                           ['%s=%s' % kv for kv in values.items()], capture_output=True, text=True)
    return r.returncode, (r.stdout + r.stderr).strip()


def check_windows_disk_id(set_dir):
    """The Windows sample's DiskID is a number 0..99. 0 is written where the set uses it (twice); 100 (above the
    maximum) and 07 (a leading zero) are refused by the reference renderer and, when it is built, by the C
    synthesizer, with a reason that names the key and never the secret."""
    base = {'admin_password': FAKE[0]}
    _, files, _ = answer_render.render(set_dir, dict(base, disk_id='0'))
    xml = files['Autounattend.xml'].decode('ascii')
    assert '{{disk_id}}' not in xml and xml.count('<DiskID>0</DiskID>') == 2, 'disk_id=0 is not written twice'
    for value, why in (('100', 'disk_id: above 99'), ('07', 'disk_id: not a whole number')):
        try:
            answer_render.render(set_dir, dict(base, disk_id=value))
        except answer_render.Refused as e:
            assert why in str(e), (value, str(e))
        else:
            raise AssertionError('the reference renderer accepted disk_id=%s' % value)
        if os.access(DUMP, os.X_OK):
            rc, text = dump_text(set_dir, dict(base, disk_id=value))
            assert rc == 1 and why in text and FAKE[0] not in text, (value, rc, text)


def check_debian_backslash(set_dir):
    """Debian preseed passwords forbid '\\' (debconf treats trailing backslash as line continuation) while keeping
    the rest of printable ASCII (including '%' and '|')."""
    base = {'disk': 'vda', 'root_password': 'GoodPass!%|~1', 'user_password': 'UserPass!%|~2'}
    _, files, _ = answer_render.render(set_dir, base)
    assert b'GoodPass!%|~1' in files['preseed.cfg'] and b'UserPass!%|~2' in files['preseed.cfg']
    for key in ('root_password', 'user_password'):
        bad_val = 'bad\\pass'
        bad = dict(base, **{key: bad_val})
        try:
            answer_render.render(set_dir, bad)
        except answer_render.Refused as e:
            assert ('%s: character not allowed' % key) in str(e) and bad_val not in str(e), (set_dir, key, str(e))
        else:
            raise AssertionError('%s: reference renderer accepted backslash in %s' % (set_dir, key))
        if os.access(DUMP, os.X_OK):
            rc, text = dump_text(set_dir, bad)
            assert rc == 1 and ('%s: character not allowed' % key) in text and bad_val not in text, (set_dir, key, rc, text)


def main():
    samples, tests = sets(SAMPLES), sets(TESTS)
    assert len(samples) == 4 and len(tests) == 2, (samples, tests)
    checked = []
    for d in samples + tests:
        checked.append((d,) + check_set(d))
    for d in tests:
        assert d.endswith('-test'), d
        check_test_version(d)
    check_windows_disk_id(os.path.join(SAMPLES, 'windows-autounattend'))
    check_debian_backslash(os.path.join(SAMPLES, 'debian-preseed'))
    check_debian_backslash(os.path.join(TESTS, 'debian-preseed-test'))
    if os.access(DUMP, os.X_OK):
        for args in checked:
            check_dump(*args)
        dumped = 'dumped by the C synthesizer and read back equal'
    else:
        dumped = 'C dump skipped: %s not built (components/td_answer/tests/run.sh)' % os.path.relpath(DUMP, ROOT)
    print('PASS answer samples: %d sets parse and render, test versions match their samples; Windows DiskID 0 '
          'renders, 100 and 07 refused; Debian preseed rejects backslash; %s' % (len(checked), dumped))


if __name__ == '__main__':
    main()
