#!/usr/bin/env python3
"""Answer disk images end to end on the host: fixture sets under build.nosync/answer-host/sets are dumped by the C
synthesizer (test_answer --dump), read back by the independent FAT reader (tests/fat_image.py) and compared file by
file, byte by byte, with the Python reference renderer (tools/answer_render.py). macOS fsck_msdos -n checks every
image as a third party when it is present.

    test_answer.py BINARY [BINARY ...]   (the first binary dumps every image; the others must give the same bytes)
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import answer_render  # noqa: E402
import fat_image  # noqa: E402

OUT = os.path.join(ROOT, 'build.nosync', 'answer-host')
SETS = os.path.join(OUT, 'sets')
IMAGES = os.path.join(OUT, 'images')
FSCK = shutil.which('fsck_msdos') or ('/sbin/fsck_msdos' if os.path.exists('/sbin/fsck_msdos') else None)
SUMMARY = {'target': 'the first disk', 'destructive': 'erases the whole target disk'}
SPARSE = object()


def make_set(name, manifest, files):
    """files: {rel: bytes | None (a directory) | (SPARSE, size)}."""
    d = os.path.join(SETS, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    with open(os.path.join(d, 'answer.json'), 'w', encoding='utf-8') as f:
        f.write(manifest if isinstance(manifest, str) else json.dumps(manifest, ensure_ascii=False))
    for rel, data in files.items():
        p = os.path.join(d, *rel.split('/'))
        if data is None:
            os.makedirs(p, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as f:
            if isinstance(data, tuple):
                f.truncate(data[1])
            else:
                f.write(data)
    return d


def dump(binary, set_dir, img, values):
    r = subprocess.run([binary, '--dump', set_dir, img] + ['%s=%s' % kv for kv in values.items()],
                       capture_output=True, text=True)
    return r.returncode, (r.stdout + r.stderr).strip()


def manifest(label, files, vars_=None, name='Test set'):
    m = {'name': name, 'label': label, 'summary': SUMMARY, 'files': files}
    if vars_ is not None:
        m['vars'] = vars_
    return m


def check_image(name, img_path, label, files, dirs):
    with open(img_path, 'rb') as f:
        img = f.read()
    info = fat_image.read(img)
    assert info['label_boot'] == label and info['label_root'] == label, (name, info['label_boot'], info['label_root'])
    assert info['linear'], name + ': every file and directory is one contiguous run'
    assert set(info['files']) == set(files), (name, sorted(set(info['files']) ^ set(files)))
    for p, data in files.items():
        assert info['files'][p] == data, '%s: %s differs' % (name, p)
    assert info['dirs'] == dirs, (name, sorted(info['dirs'] ^ dirs))
    for p in files:
        assert info['attrs'][p] == 0x01, (name, p, info['attrs'][p])
    for p in dirs:
        assert info['attrs'][p] == 0x10, (name, p, info['attrs'][p])
    assert len(img) == info['total_sectors'] * 512 and len(img) >= 1 << 20
    # Zero after every file's end inside its last cluster, and in every cluster nobody uses.
    cs, base, used_end = info['cluster_size'], info['data_offset'], info['data_offset']
    for p, data in files.items():
        first = info['firsts'][p]
        if not data:
            continue
        start = base + (first - 2) * cs
        end = start + (len(data) + cs - 1) // cs * cs
        assert not any(img[start + len(data):end]), '%s: %s: bytes past the end are not zero' % (name, p)
        used_end = max(used_end, end)
    for p in dirs:
        used_end = max(used_end, base + (info['firsts'][p] - 2) * cs + cs)
    if len(img) <= 8 << 20:
        assert not any(img[used_end:]), name + ': free clusters are not zero'
    if FSCK:
        r = subprocess.run([FSCK, '-n', img_path], capture_output=True, text=True)
        assert r.returncode == 0, '%s: fsck_msdos: %s' % (name, r.stdout + r.stderr)
        assert 'CORRECT' not in r.stdout.upper() and 'FIX?' not in r.stdout.upper(), r.stdout
    return info


def run_case(binaries, name, set_dir, values=None, label=None):
    values = values or {}
    s, files, dirs = answer_render.render(set_dir, values)
    img = os.path.join(IMAGES, name + '.img')
    rc, text = dump(binaries[0], set_dir, img, values)
    assert rc == 0 and text.startswith('OK'), (name, rc, text)
    info = check_image(name, img, label or s['label'], files, dirs)
    with open(img, 'rb') as f:
        first = f.read()
    for b in binaries[1:]:
        again = img + '.again'
        rc2, text2 = dump(b, set_dir, again, values)
        assert rc2 == 0, (name, text2)
        with open(again, 'rb') as f:
            assert f.read() == first, name + ': not deterministic across builds'
        os.remove(again)
    return info, text


def refused_both(binary, name, set_dir, values, why):
    rc, text = dump(binary, set_dir, os.path.join(IMAGES, name + '.img'), values)
    assert rc == 1 and why in text, (name, rc, text)
    try:
        answer_render.render(set_dir, values)
    except answer_render.Refused as e:
        assert why in str(e), (name, str(e))
    else:
        raise AssertionError(name + ': the reference renderer accepted it')
    for v in values.values():
        assert len(v) < 4 or v not in text, name + ': a value leaked into the reason'


def main():
    binaries = sys.argv[1:]
    os.makedirs(IMAGES, exist_ok=True)
    report = []

    # Kickstart: OEMDRV, a template with a secret, a choice and CRLF line ends.
    ks = make_set('kickstart', manifest('OEMDRV', [{'path': 'ks.cfg', 'template': 'ks.cfg'}], [
        {'key': 'hostname', 'label': 'Host name', 'default': 'alma', 'max': 63, 'chars': 'a-z0-9-'},
        {'key': 'root_password', 'label': 'Root password', 'kind': 'secret', 'max': 64},
        {'key': 'fs', 'kind': 'choice', 'choices': ['xfs', 'ext4'], 'default': 'xfs'}],
        name='Kickstart (OEMDRV)'), {
        'ks.cfg': b'network --hostname={{hostname}}\r\nrootpw --plaintext {{root_password}}\r\n'
                  b'autopart --fstype={{fs}}\r\n%pre\r\necho "}} {not a key}"\r\n%end\r\n'})
    info, text = run_case(binaries, 'kickstart', ks, {'root_password': 'S3cret!#', 'fs': 'ext4', 'stale': 'x'})
    assert info['fat_type'] == 'FAT12' and info['shorts']['ks.cfg'] == 'KS.CFG'
    # BS_VolID must not depend on secret bytes: another same-length secret yields the exact same serial.
    info2, _ = run_case(binaries, 'kickstart-altpw', ks, {'root_password': 'OtherP@$', 'fs': 'ext4'})
    assert info2['serial'] == info['serial'] and info2['files']['ks.cfg'] != info['files']['ks.cfg']
    report.append('kickstart ' + text)
    refused_both(binaries[0], 'kickstart-novalue', ks, {}, 'variable root_password has no value')
    refused_both(binaries[0], 'kickstart-badvalue', ks, {'root_password': 'S3cret!#', 'hostname': 'Bad_Host'},
                 'hostname: character not allowed')

    # Ubuntu autoinstall: CIDATA, lower-case names with '-', an empty file.
    ub = make_set('ubuntu', manifest('CIDATA', [{'path': 'user-data', 'template': 'user-data'},
                                                 {'path': 'meta-data', 'template': 'meta-data'},
                                                 {'path': 'vendor-data', 'template': 'empty'}],
                                     [{'key': 'host', 'default': 'ubuntu'}]),
                  {'user-data': b'#cloud-config\nautoinstall:\n  identity:\n    hostname: {{host}}\n',
                   'meta-data': b'instance-id: {{host}}\n', 'empty': b''})
    info, text = run_case(binaries, 'ubuntu', ub)
    report.append('ubuntu (3 files) ' + text)
    assert info['shorts']['user-data'] == 'USER-D~1' and info['shorts']['meta-data'] == 'META-D~1'
    assert info['firsts']['vendor-data'] == 0 and info['files']['vendor-data'] == b''

    # Windows: mixed case, $WinpeDriver$, nested copies in name order, long names, colliding 8.3 bases.
    long64 = 'A64-character-long-file-name-for-the-answer-disk-checks-0123.txt'
    assert len(long64) == 64
    win_files = {
        'Autounattend.xml': b'<?xml version="1.0"?>\r\n<unattend><ComputerName>{{pc}}</ComputerName></unattend>\r\n',
        'drivers/net/e1000.inf': b'[Version]\r\n' * 50, 'drivers/net/e1000.sys': bytes(range(256)) * 9,
        'drivers/net/sub/deeper/x.cat': b'cat', 'drivers/net/Zeta.txt': b'z', 'drivers/net/alpha.txt': b'a',
        'drivers/net/empty': None, 'drivers/storage/vio.inf': b'vio',
        'notes/LongFileName1.txt': b'one', 'notes/LongFileName2.txt': b'two', 'notes/readme.txt': b'lower',
        'notes/README2.TXT': b'upper', 'notes/a.b.c.txt': b'dots', 'long.txt': b'long {{pc}}\n' * 300,
    }
    win = make_set('windows', manifest('WINANSWER', [
        {'path': 'Autounattend.xml', 'template': 'Autounattend.xml'},
        {'path': '$WinpeDriver$/net', 'copy': 'drivers/net'},
        {'path': '$WinpeDriver$/storage/vio.inf', 'copy': 'drivers/storage/vio.inf'},
        {'path': 'Notes & More/Docs', 'copy': 'notes'},
        {'path': 'My Dir/Nested Two/Three/Four/file name.txt', 'template': 'Autounattend.xml'},
        {'path': 'Notes & More/' + long64, 'template': 'long.txt'},  # output names may exceed the card's 47
        {'path': 'Notes & More/x+y,z.txt', 'template': 'long.txt'}],
        [{'key': 'pc', 'chars': 'A-Za-z0-9-', 'max': 15, 'default': 'WIN-PC'}]), win_files)
    info, text = run_case(binaries, 'windows', win)
    report.append('windows (%d files) %s' % (len(info['files']), text))
    sh = info['shorts']
    assert sh['Autounattend.xml'] == 'AUTOUN~1.XML' and sh['$WinpeDriver$'] == '$WINPE~1', sh
    assert sh['Notes & More/Docs/LongFileName1.txt'] == 'LONGFI~1.TXT'
    assert sh['Notes & More/Docs/LongFileName2.txt'] == 'LONGFI~2.TXT'
    assert sh['Notes & More/Docs/readme.txt'] == 'README.TXT' and sh['Notes & More/Docs/README2.TXT'] == 'README2.TXT'
    assert sh['Notes & More/Docs/a.b.c.txt'] == 'ABC~1.TXT' and sh['Notes & More/x+y,z.txt'] == 'X_Y_Z~1.TXT', sh
    assert sh['Notes & More/' + long64] == 'A64-CH~1.TXT', sh
    assert '$WinpeDriver$/net/empty' in info['dirs']
    net = [p.rsplit('/', 1)[1] for p in sh if p.rsplit('/', 1)[0] == '$WinpeDriver$/net']  # directory order
    assert net == ['Zeta.txt', 'alpha.txt', 'e1000.inf', 'e1000.sys', 'empty', 'sub'], net
    top = [p for p in sh if '/' not in p]  # manifest order, implicit parents where first needed
    assert top == ['Autounattend.xml', '$WinpeDriver$', 'Notes & More', 'My Dir'], top

    # A number variable: canonical decimal within [min, max], substituted as it is; the same refusals in both.
    num = make_set('number', manifest('NUMBER', [{'path': 'n.txt', 'template': 't'}], [
        {'key': 'n', 'label': 'A number', 'kind': 'number', 'min': 5, 'max': 99},
        {'key': 'm', 'kind': 'number', 'max': 999999999, 'default': 0}]), {'t': b'n={{n}} m={{m}}\n'})
    for value in ('5', '42', '99'):
        _, files, _ = answer_render.render(num, {'n': value})
        assert files['n.txt'] == ('n=%s m=0\n' % value).encode(), files
        run_case(binaries, 'number-' + value, num, {'n': value})
    run_case(binaries, 'number-max', num, {'n': '7', 'm': '999999999'})
    refused_both(binaries[0], 'number-none', num, {}, 'variable n has no value')
    for value, why in (('4', 'n: below 5'), ('0', 'n: below 5'), ('100', 'n: above 99'),
                       ('1234567890', 'n: above 99'), ('05', 'n: not a whole number'),
                       ('007', 'n: not a whole number'), ('-5', 'n: not a whole number'),
                       ('+5', 'n: not a whole number'), (' 5', 'n: not a whole number'),
                       ('5.0', 'n: not a whole number'), ('1e1', 'n: not a whole number'),
                       ('٥', 'n: not a whole number')):
        refused_both(binaries[0], 'number-bad', num, {'n': value}, why)
    refused_both(binaries[0], 'number-big', num, {'n': '7', 'm': '1000000000'}, 'm: above 999999999')
    refused_both(binaries[0], 'number-zeros', num, {'n': '7', 'm': '00'}, 'm: not a whole number')
    for var, why in (({'kind': 'number'}, 'vars[0].max: required for a number'),
                     ({'kind': 'number', 'max': -1}, 'vars[0].max: 0..999999999 for a number'),
                     ({'kind': 'number', 'max': 1000000000}, 'vars[0].max: 0..999999999 for a number'),
                     ({'kind': 'number', 'max': 9.5}, 'vars[0].max: 0..999999999 for a number'),
                     ({'kind': 'number', 'max': True}, 'vars[0].max: 0..999999999 for a number'),
                     ({'kind': 'number', 'max': '9'}, 'vars[0].max: 0..999999999 for a number'),
                     ({'kind': 'number', 'min': -1, 'max': 9}, 'vars[0].min: 0..999999999'),
                     ({'kind': 'number', 'min': '1', 'max': 9}, 'vars[0].min: 0..999999999'),
                     ({'kind': 'number', 'min': 10, 'max': 9}, 'vars[0].max: below min'),
                     ({'kind': 'number', 'max': 9, 'chars': '0-9'}, 'vars[0].chars: not for a number'),
                     ({'kind': 'number', 'max': 9, 'choices': ['1']}, 'vars[0].choices: only for a choice'),
                     ({'kind': 'number', 'max': 9, 'default': '5'}, 'vars[0].default: a whole number in 0..9'),
                     ({'kind': 'number', 'min': 2, 'max': 9, 'default': 1}, 'vars[0].default: a whole number in 2..9'),
                     ({'kind': 'number', 'max': 9, 'default': 2.5}, 'vars[0].default: a whole number in 0..9'),
                     ({'kind': 'number', 'max': 9, 'default': False}, 'vars[0].default: a whole number in 0..9'),
                     ({'max': 9, 'min': 1}, 'vars[0].min: only for a number'),
                     ({'kind': 'integer'}, 'vars[0].kind: text, secret, choice or number')):
        bad = make_set('bad-number', manifest('BAD', [{'path': 'a', 'template': 't'}], [dict(key='n', **var)]),
                       {'t': b'{{n}}'})
        refused_both(binaries[0], 'bad-number', bad, {'n': '1'}, why)

    # Collisions and limits refused by both renderers.
    bad = make_set('bad-key', manifest('BAD', [{'path': 'a', 'template': 't'}]), {'t': b'x {{nope}}'})
    refused_both(binaries[0], 'bad-key', bad, {}, 'template t: unknown key nope')
    bad = make_set('bad-brace', manifest('BAD', [{'path': 'a', 'template': 't'}]), {'t': b'ok\n{{ x}}'})
    refused_both(binaries[0], 'bad-brace', bad, {}, "bad or unclosed '{{' at byte 3")
    bad = make_set('bad-case', manifest('BAD', [{'path': 'KS.CFG', 'template': 't'},
                                                {'path': 'ks.cfg', 'template': 't'}]), {'t': b''})
    refused_both(binaries[0], 'bad-case', bad, {}, 'names differ only in case')
    bad = make_set('bad-copies', manifest('BAD', [{'path': 'd', 'copy': 'd'}]),
                   {'d/f%02d' % i: b'x' for i in range(65)})
    refused_both(binaries[0], 'bad-copies', bad, {}, 'more than 64 copied files')
    bad = make_set('bad-manifest', '{"name":"x","label":"x"}', {})
    refused_both(binaries[0], 'bad-manifest', bad, {}, 'label: 1..11')

    # FAT12/FAT16 across the fatgen103 p. 15 +/- 16 guard band around 4085 clusters (4069..4101 bumped to 4102).
    for need, want_clusters, fat in ((4068, 4068, 'FAT12'), (4069, 4102, 'FAT16'), (4084, 4102, 'FAT16'),
                                     (4085, 4102, 'FAT16'), (4101, 4102, 'FAT16'), (4102, 4102, 'FAT16')):
        d = make_set('boundary-%d' % need, manifest('EDGE', [{'path': 'blob.bin', 'copy': 'blob.bin'}]),
                     {'blob.bin': bytes((i * 7 + 3) & 0xFF for i in range(4096)) * (need // 8) +
                      b'\x5a' * (need % 8 * 512)})
        info, _ = run_case(binaries, 'boundary-%d' % need, d)
        assert info['clusters'] == want_clusters and info['fat_type'] == fat and info['cluster_size'] == 512, info

    # Escape filters in C synthesizer: {{key|xml}}, {{key|yaml}}, {{key|preseed}}, {{key|sh}}.
    esc = make_set('escape', manifest('ESCAPE', [{'path': 'esc.txt', 'template': 'esc.txt'}], [
        {'key': 'v', 'chars': ' -~', 'max': 64}]), {
        'esc.txt': b'xml={{v|xml}}\nyaml={{v|yaml}}\npreseed={{v|preseed}}\nsh={{v|sh}}\n'})
    esc_img = os.path.join(IMAGES, 'escape.img')
    rc, text = dump(binaries[0], esc, esc_img, {'v': 'a&<>"\'\\'})
    assert rc == 0 and text.startswith('OK'), (rc, text)
    want_esc = (b'xml=a&amp;&lt;&gt;&quot;&apos;\\\n'
                b'yaml=a&<>\\"\'\\\\\n'
                b'preseed=a&<>"\'\\\\\n'
                b"sh=a&<>\"'\\''\\\n")
    check_image('escape', esc_img, 'ESCAPE', {'esc.txt': want_esc}, set())

    # A large sparse copied file: FAT16 with 1 KiB clusters.
    d = make_set('large', manifest('LARGE', [{'path': 'disk/huge.raw', 'copy': 'huge.raw'},
                                            {'path': 'tail.txt', 'template': 't'}]),
                 {'huge.raw': (SPARSE, 40 << 20), 't': b'end\n'})
    with open(os.path.join(d, 'huge.raw'), 'r+b') as f:
        f.seek((40 << 20) - 3)
        f.write(b'EOF')
        f.seek(12345678)
        f.write(b'middle')
    info, _ = run_case(binaries, 'large', d)
    assert info['fat_type'] == 'FAT16' and info['cluster_size'] == 1024, info

    # The CLI writes the reference tree.
    with tempfile.TemporaryDirectory(dir=OUT) as t:
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'answer_render.py'), win, '--out', t], check=True)
        _, files, _ = answer_render.render(win)
        for p, data in files.items():
            with open(os.path.join(t, *p.split('/')), 'rb') as f:
                assert f.read() == data, p
        assert os.path.isdir(os.path.join(t, '$WinpeDriver$', 'net', 'empty'))

    # The reader agrees with the older FAT12 reader on the tools disk.
    import gen_tools
    tools = gen_tools.gen_profile.build_files_image(gen_tools.files(), label='TDTOOLS', size=gen_tools.SIZE)
    tinfo = fat_image.read(tools)
    assert tinfo['label_boot'] == 'TDTOOLS' and set(tinfo['files']) == {'control.html', 'control.js', 'README.TXT'}
    with open(os.path.join(ROOT, 'web', 'control.js'), 'rb') as f:
        assert tinfo['files']['control.js'] == f.read()

    print('PASS td_answer images: kickstart, ubuntu, windows (LFN, ~1/~2, ABC~1.TXT, nested copies), FAT12/16 guard '
          'band (4068 FAT12, 4069..4101->4102 FAT16), escape filters, BS_VolID secret independence, 40 MiB sparse copy '
          '(FAT16, 1 KiB clusters), number variables, refusals match the reference; fsck_msdos %s'
          % ('clean on every image' if FSCK else 'not available'))
    for line in report:
        print('heap: ' + line)


if __name__ == '__main__':
    main()
