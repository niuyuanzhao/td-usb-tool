#!/usr/bin/env python3
"""Reference renderer of an installer answer set (/tdongle/answers/<set>/ on the card), independent of the firmware.

Applies the same manifest checks and template rules as components/td_answer and returns {output path: bytes} plus
the output directories, so a test can compare what the dongle's answer disk holds with what it should hold.

    tools/answer_render.py SET_DIR [key=value ...] --out DIR   writes the rendered tree into DIR

A refused set prints the reason and exits 1. Values are never printed (a value may be a secret).
"""
import argparse
import json
import os
import re
import sys

MANIFEST_MAX = 4096
TEMPLATE_MAX = 16384
RENDER_MAX = 32768
VARS_MAX = 16
CHOICES_MAX = 8
CHOICE_MAX = 24
FILES_MAX = 32
ENTRIES_MAX = 128
VALUE_MAX = 128
PATH_MAX = 191
DEPTH_MAX = 4
COPY_FILES_MAX = 64
OUT_NAME_MAX = 64
JSON_DEPTH_MAX = 4
SRC_NAME_MAX = 47

KEY_RE = re.compile(r'[A-Za-z][A-Za-z0-9_]{0,23}\Z')
LABEL_RE = re.compile(r'[A-Z0-9_-]{1,11}\Z')
SRC_RE = re.compile(r'[A-Za-z0-9_.-]{1,47}\Z')
NUMBER_RE = re.compile(r'(?:0|[1-9][0-9]*)\Z')
NUMBER_MAX = 999999999
RESERVED = {'CON', 'PRN', 'AUX', 'NUL'} | {p + d for p in ('COM', 'LPT') for d in '123456789'}


class Refused(ValueError):
    pass


def refuse(why):
    raise Refused(why)


def text_ok(s, lo, hi):
    if not isinstance(s, str):
        return False
    try:
        raw = s.encode('utf-8')
    except UnicodeEncodeError:  # a lone surrogate from a \\uD800 escape
        return False
    return lo <= len(raw) <= hi and not any(ord(c) < 0x20 or ord(c) == 0x7F for c in s)


def chars_set(spec):
    if spec == '':
        return set(range(0x21, 0x7F))
    if any(not 0x20 <= ord(c) <= 0x7E for c in spec):
        return None
    out, i = set(), 0
    while i < len(spec):
        lo = hi = ord(spec[i])
        if i + 2 < len(spec) and spec[i + 1] == '-':
            hi = ord(spec[i + 2])
            if lo >= hi:
                return None
            i += 3
        else:
            i += 1
        out.update(range(lo, hi + 1))
    return out


def check_value(var, value):
    if not isinstance(value, str) or value == '':
        refuse('%s: empty' % var['key'])
    if var['kind'] == 'number':  # canonical decimal: digits only, no leading zero but "0" itself
        if not NUMBER_RE.match(value):
            refuse('%s: not a whole number' % var['key'])
        if len(value) > 9 or int(value) > var['max']:
            refuse('%s: above %d' % (var['key'], var['max']))
        if int(value) < var['min']:
            refuse('%s: below %d' % (var['key'], var['min']))
        return
    raw = value.encode('utf-8', 'surrogatepass')
    if len(raw) > var['max']:
        refuse('%s: longer than %d bytes' % (var['key'], var['max']))
    if any(b < 0x20 or b == 0x7F for b in raw):
        refuse('%s: control character' % var['key'])
    if var['kind'] == 'choice':
        if value not in var['choices']:
            refuse('%s: not one of the choices' % var['key'])
        return
    allowed = chars_set(var['chars'])
    if any(b not in allowed for b in raw):
        refuse('%s: character not allowed' % var['key'])


def is_int(x, lo, hi):
    if isinstance(x, bool) or not isinstance(x, (int, float)):
        return False
    return lo <= x <= hi and float(x).is_integer()


def fields(obj, names, where):
    if not isinstance(obj, dict):
        refuse('%s: not an object' % where)
    for k in obj:
        if k not in names:
            refuse('%s: unknown or repeated key %s' % (where, k))
    return obj


def out_component_ok(c):
    if not 1 <= len(c) <= OUT_NAME_MAX or c[0] == ' ' or c[-1] in ' .':
        return False
    if any(not 0x20 <= ord(ch) <= 0x7E or ch in '"*/:<>?\\|' for ch in c):
        return False
    return c.split('.', 1)[0].rstrip(' ').upper() not in RESERVED


def path_ok(p, output):
    if not p:
        return 'empty'
    if len(p.encode('utf-8', 'surrogatepass')) > PATH_MAX:
        return 'too long'
    parts = p.split('/')
    for n, c in enumerate(parts):
        if c == '':
            return 'empty component'
        if c in ('.', '..'):
            return "'%s' not allowed" % c
        if not (out_component_ok(c) if output else (SRC_RE.match(c) and c[0] != '.')):
            return 'bad component'
        if n + 1 > DEPTH_MAX + 1:
            return 'too deep'
    return None


def no_dup_pairs(pairs):
    seen = {}
    for k, v in pairs:
        if k in seen:
            refuse('manifest: unknown or repeated key %s' % k)
        seen[k] = v
    return seen


def parse(raw):
    """The manifest bytes -> a set dict, or Refused."""
    if len(raw) > MANIFEST_MAX:
        refuse('manifest: over %d bytes' % MANIFEST_MAX)
    try:
        text = raw.decode('utf-8')
        if '\x00' in text:
            refuse('manifest: NUL')
        root = json.loads(text, object_pairs_hook=no_dup_pairs)
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError):
        refuse('manifest: not valid JSON')
    def walk(x, depth):
        if isinstance(x, (dict, list)):
            if depth + 1 > JSON_DEPTH_MAX:
                refuse('manifest: nested too deep')
            for k in x:
                walk(x[k] if isinstance(x, dict) else k, depth + 1)
                if isinstance(x, dict):
                    walk(k, depth)
        elif isinstance(x, str) and '\x00' in x:
            refuse('manifest: \\u0000 not allowed')
    walk(root, 0)
    fields(root, ('name', 'label', 'image', 'summary', 'vars', 'files'), 'manifest')
    s = {'vars': [], 'files': []}
    if not text_ok(root.get('name'), 1, 47):
        refuse('name: 1..47 bytes')
    s['name'] = root['name']
    if not isinstance(root.get('label'), str) or not LABEL_RE.match(root['label']):
        refuse('label: 1..11 of A-Z 0-9 _ -')
    s['label'] = root['label']
    s['image'] = ''
    if 'image' in root:
        if not text_ok(root['image'], 1, 47) or '/' in root['image']:
            refuse("image: 1..47 bytes, no '/'")
        s['image'] = root['image']
    summary = root.get('summary')
    if not isinstance(summary, dict):
        refuse('summary: required object')
    fields(summary, ('target', 'destructive'), 'summary')
    if not text_ok(summary.get('target'), 1, 95):
        refuse('summary.target: 1..95 bytes')
    if not text_ok(summary.get('destructive'), 1, 159):
        refuse('summary.destructive: 1..159 bytes')
    s['target'], s['destructive'] = summary['target'], summary['destructive']
    if 'vars' in root:
        if not isinstance(root['vars'], list):
            refuse('vars: not an array')
        for i, v in enumerate(root['vars']):
            if i >= VARS_MAX:
                refuse('vars: at most 16')
            s['vars'].append(parse_var(v, i, s['vars']))
    if not isinstance(root.get('files'), list):
        refuse('files: required array')
    for i, f in enumerate(root['files']):
        if i >= FILES_MAX:
            refuse('files: at most 32')
        w = 'files[%d]' % i
        fields(f, ('path', 'template', 'copy'), w)
        if not isinstance(f.get('path'), str):
            refuse(w + '.path: required string')
        why = path_ok(f['path'], True)
        if why:
            refuse('%s.path: %s' % (w, why))
        if ('template' in f) == ('copy' in f):
            refuse(w + ': exactly one of template and copy')
        kind = 'template' if 'template' in f else 'copy'
        if not isinstance(f[kind], str):
            refuse('%s.%s: not a string' % (w, kind))
        why = path_ok(f[kind], False)
        if why:
            refuse('%s.%s: %s' % (w, kind, why))
        s['files'].append({'path': f['path'], 'kind': kind, 'source': f[kind]})
    if not s['files']:
        refuse('files: at least one')
    return s


def parse_var(v, i, earlier):
    w = 'vars[%d]' % i
    fields(v, ('key', 'label', 'default', 'kind', 'choices', 'max', 'chars', 'min'), w)
    if not isinstance(v.get('key'), str) or not KEY_RE.match(v['key']):
        refuse(w + '.key: [A-Za-z][A-Za-z0-9_]{0,23}')
    if any(e['key'] == v['key'] for e in earlier):
        refuse('%s.key: %s repeated' % (w, v['key']))
    var = {'key': v['key'], 'label': v['key'], 'kind': 'text', 'max': 64, 'chars': '', 'choices': [],
           'default': None}
    if 'label' in v:
        if not text_ok(v['label'], 1, 47):
            refuse(w + '.label: 1..47')
        var['label'] = v['label']
    if 'kind' in v:
        if v['kind'] not in ('text', 'secret', 'choice', 'number'):
            refuse(w + '.kind: text, secret, choice or number')
        var['kind'] = v['kind']
    if var['kind'] == 'number':
        return parse_number(v, w, var)
    if 'min' in v:
        refuse(w + '.min: only for a number')
    if 'max' in v:
        if not is_int(v['max'], 1, VALUE_MAX):
            refuse(w + '.max: 1..128')
        var['max'] = int(v['max'])
    if 'chars' in v:
        if var['kind'] == 'choice':
            refuse(w + '.chars: not for a choice')
        c = v['chars']
        if not isinstance(c, str) or not 1 <= len(c) <= 95 or chars_set(c) is None:
            refuse(w + '.chars: 1..95 printable ASCII, X-Y ranges with X<Y')
        var['chars'] = c
    if var['kind'] == 'choice':
        if not isinstance(v.get('choices'), list):
            refuse(w + '.choices: required for a choice')
        for k, c in enumerate(v['choices']):
            if k >= CHOICES_MAX:
                refuse(w + '.choices: at most 8')
            if not text_ok(c, 1, CHOICE_MAX) or len(c.encode('utf-8')) > var['max']:
                refuse('%s.choices[%d]: 1..24 bytes, within max' % (w, k))
            var['choices'].append(c)
        if not var['choices']:
            refuse(w + '.choices: at least one')
    elif 'choices' in v:
        refuse(w + '.choices: only for a choice')
    if 'default' in v:
        if not isinstance(v['default'], str):
            refuse(w + '.default: not a string')
        try:
            check_value(var, v['default'])
        except Refused as e:
            refuse('%s.default: %s' % (w, e))
        var['default'] = v['default']
    return var


def parse_number(v, w, var):
    """A number variable: "max" (required) and "min" (default 0) are its numeric bounds; var['max'] and var['min']
    hold them, var['default'] the default in canonical decimal."""
    lo = 0
    if 'min' in v:
        if not is_int(v['min'], 0, NUMBER_MAX):
            refuse(w + '.min: 0..999999999')
        lo = int(v['min'])
    if 'max' not in v:
        refuse(w + '.max: required for a number')
    if not is_int(v['max'], 0, NUMBER_MAX):
        refuse(w + '.max: 0..999999999 for a number')
    hi = int(v['max'])
    if hi < lo:
        refuse(w + '.max: below min')
    if 'chars' in v:
        refuse(w + '.chars: not for a number')
    if 'choices' in v:
        refuse(w + '.choices: only for a choice')
    var.update(min=lo, max=hi)
    if 'default' in v:
        if not is_int(v['default'], lo, hi):
            refuse('%s.default: a whole number in %d..%d' % (w, lo, hi))
        var['default'] = str(int(v['default']))
    return var


def render_template(name, t, values):
    """Template bytes -> rendered bytes: only {{key}}; anything else after "{{" is refused."""
    out, i = bytearray(), 0
    while i < len(t):
        if t[i:i + 2] != b'{{':
            out.append(t[i])
            i += 1
            continue
        m = re.match(rb'([A-Za-z][A-Za-z0-9_]{0,23})\}\}', t[i + 2:i + 2 + 26])
        if not m:
            refuse("template %s: bad or unclosed '{{' at byte %d" % (name, i))
        key = m.group(1).decode('ascii')
        if key not in values:
            refuse('template %s: unknown key %s' % (name, key))
        out += values[key].encode('utf-8')
        i += 2 + len(m.group(0))
    return bytes(out)


def render(set_dir, given=None):
    """Render one answer set directory. Returns (set, files {path: bytes}, dirs {path}) or raises Refused."""
    given = given or {}
    with open(os.path.join(set_dir, 'answer.json'), 'rb') as f:
        s = parse(f.read())
    values = {}
    for var in s['vars']:
        value = given.get(var['key'], var['default'])
        if value is None:
            refuse('variable %s has no value' % var['key'])
        check_value(var, value)
        values[var['key']] = value
    tree = {}  # upper-cased path -> (exact path, 'dir' | 'file')
    files, order, copied = {}, [], [0]

    def add(path, kind):
        parts = path.split('/')
        for n in range(1, len(parts) + 1):
            sub = '/'.join(parts[:n])
            k = 'dir' if n < len(parts) else kind
            have = tree.get(sub.upper())
            if have:
                if have[0] != sub:
                    refuse('%s: names differ only in case' % path)
                if k == 'dir' and have[1] == 'dir':
                    continue
                if k == 'dir' or have[1] == 'dir':
                    refuse('%s: both a file and a directory' % path)
                refuse('%s: written twice' % path)
            if len(tree) >= ENTRIES_MAX:
                refuse('more than 128 files and directories')
            tree[sub.upper()] = (sub, k)
            order.append(sub)

    def src_path(rel):
        return os.path.join(set_dir, *rel.split('/'))

    def copy_file(rel, out):
        copied[0] += 1
        if copied[0] > COPY_FILES_MAX:
            refuse('more than 64 copied files')
        with open(src_path(rel), 'rb') as f:
            files[out] = f.read()

    def copy_dir(rel, out):
        names = [n for n in os.listdir(src_path(rel)) if not n.startswith('.')]
        for n in names:
            if not SRC_RE.match(n):
                refuse("%s: a name breaks the card's rules" % rel)
        if len(names) > ENTRIES_MAX:
            refuse('more than 128 files and directories')
        for n in sorted(names):
            r, o = rel + '/' + n, out + '/' + n
            is_dir = os.path.isdir(src_path(r))
            if len(r) > PATH_MAX or len(o) > PATH_MAX:
                refuse('%s: path too long' % r)
            limit = DEPTH_MAX + (0 if is_dir else 1)
            if len(r.split('/')) > limit or len(o.split('/')) > limit:
                refuse('%s: too deep' % r)
            if not out_component_ok(n):
                refuse('%s: name not allowed on the disk' % r)
            add(o, 'dir' if is_dir else 'file')
            copy_dir(r, o) if is_dir else copy_file(r, o)

    templates = []
    for i, f in enumerate(s['files']):
        p = src_path(f['source'])
        if f['kind'] == 'template':
            add(f['path'], 'file')
            templates.append((i, f))
            continue
        if not os.path.exists(p):
            refuse('files[%d].copy: %s not found' % (i, f['source']))
        if os.path.isdir(p):
            if len(f['source'].split('/')) > DEPTH_MAX or len(f['path'].split('/')) > DEPTH_MAX:
                refuse('files[%d]: directory too deep' % i)
            add(f['path'], 'dir')
            copy_dir(f['source'], f['path'])
        else:
            add(f['path'], 'file')
            copy_file(f['source'], f['path'])
    total = 0
    for i, f in templates:
        p = src_path(f['source'])
        if not os.path.exists(p):
            refuse('files[%d].template: %s not found' % (i, f['source']))
        if os.path.isdir(p):
            refuse('files[%d].template: %s is a directory' % (i, f['source']))
        if os.path.getsize(p) > TEMPLATE_MAX:
            refuse('template %s: over 16384 bytes' % f['source'])
        with open(p, 'rb') as fh:
            files[f['path']] = render_template(f['source'], fh.read(), values)
        total += len(files[f['path']])
        if total > RENDER_MAX:
            refuse('rendered text over %d bytes' % RENDER_MAX)
    dirs = {tree[k][0] for k in tree if tree[k][1] == 'dir'}
    return s, files, dirs


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('set_dir')
    ap.add_argument('values', nargs='*', metavar='key=value')
    ap.add_argument('--out', required=True)
    args = ap.parse_args()
    given = {}
    for kv in args.values:
        if '=' not in kv:
            ap.error('expected key=value')
        k, v = kv.split('=', 1)
        given.setdefault(k, v)
    try:
        _, files, dirs = render(args.set_dir, given)
    except Refused as e:
        print('refused: %s' % e, file=sys.stderr)
        return 1
    for d in sorted(dirs):
        os.makedirs(os.path.join(args.out, *d.split('/')), exist_ok=True)
    for p, data in files.items():
        full = os.path.join(args.out, *p.split('/'))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, 'wb') as f:
            f.write(data)
    return 0


if __name__ == '__main__':
    sys.exit(main())
