#!/usr/bin/env python3
"""Generate fixed provisioning blobs for a separate one-time seed build: the two demo packages, the v0.4
card-image samples (tools/make_samples.py) and every file of the card trees in TREES: the answer sets, the samples
and their device-test versions (examples/answers/<set>/ and tests/answers/<set>/ to /tdongle/answers/<set>/), and
the HID script samples (examples/scripts/*.ds to /tdongle/scripts/). A name directly under a card directory in two
of its roots is refused. Every target lies under /tdongle/. A blob stores only up to its last nonzero byte; the
rest of the file is zeros, written and compared as such (the scratch disk is 8 MiB, almost all empty), so the
seed image stays small.

Each blob also carries its previous versions: the exact bytes an earlier seed may have written there before the
sample changed. The seed replaces a card file that equals one of them byte for byte (unmodified since that seed)
and refuses any other different file, as dpkg treats a conffile (Debian Policy Manual 10.7; deb-conffiles(5)).
They come from tools/seed_previous (PREVIOUS):

    tools/seed_previous/<snapshot>/<path below /tdongle>

One snapshot directory per change of seeded samples, named for the date the change was made (YYYY-MM-DD); it holds
the files that change replaced, as an earlier seed wrote them, each at its card path below /tdongle (for example
2026-11-11/answers/debian-preseed/README.txt). Add one when a seeded sample changes: copy the old bytes in, never
edit them. A path may have versions in several snapshots. The build stops when a file maps to no seeded path,
equals that path's current content or another of its previous versions, or is all zero (that is a zero remnant,
which the seed replaces anyway)."""
from pathlib import Path
import argparse
import re
from pack_profile import pack_profile
import make_samples
ROOT = Path(__file__).resolve().parent.parent
# The card trees: (directory below /tdongle, its source roots). Every file under each root goes there, root by root.
TREES = (
    ('answers', (ROOT / 'examples/answers', ROOT / 'tests/answers')),  # answer sets: the samples, the device tests'
    ('scripts', (ROOT / 'examples/scripts',)),                         # HID scripts (DuckyScript 1.0 subset)
)
PREVIOUS = ROOT / 'tools/seed_previous'              # the previous versions (see above)
CARD_NAME = re.compile(r'[A-Za-z0-9_.-]{1,47}\Z')  # one path component on the card (td_store valid_segment)
# Created when missing, left exactly as it is when present with its size: the writable scratch disk, which the
# device tests write into (verify_images.py --rw-image), so it no longer matches the sample after any test run.
KEEP_IF_PRESENT = {'0:/tdongle/images/td-scratch.img'}
CARD_REL_MAX = 191                                   # TD_STORE_REL_MAX: a path below /tdongle, bytes
# A path the seed may update is named whole in one `seed-report updated=<path>` line (main/main.c): at most
# COMMAND_REPLY_MAX (main/commands.h, 159) bytes in all.
REPORT_PATH_MAX = 159 - len('seed-report updated=')


def card_files(directory, rel=''):
    """[(path below directory, prefixed with rel, bytes)] for every file under directory, in name order. Hidden
    names (Finder's .DS_Store and ._ files) are skipped, as the card's own listing skips them; any other name must
    follow the card's rule, so a bad one stops the build instead of being left out silently."""
    out = []
    for entry in sorted(directory.iterdir(), key=lambda p: p.name):
        if entry.name.startswith('.'):
            continue
        assert CARD_NAME.match(entry.name), 'name breaks the card rule: %s' % entry
        sub = rel + '/' + entry.name if rel else entry.name
        if entry.is_dir():
            out += card_files(entry, sub)
        else:
            assert entry.is_file() and len(sub) <= CARD_REL_MAX, entry
            out.append((sub, entry.read_bytes()))
    return out


def tree_files(trees=TREES):
    """[(path below /tdongle, bytes)] for every file under each tree's roots, tree by tree, root by root, in name
    order (card_files). A name directly under a card directory in two of its roots would be one card entry written
    twice: refused. A tree with no file stops the build too (a missing samples directory would otherwise seed
    nothing)."""
    out = []
    for card_dir, roots in trees:
        owner = {}
        for root in roots:
            for entry in root.iterdir():
                if not entry.name.startswith('.'):
                    assert entry.name not in owner, '%s/%s in %s and %s' % (card_dir, entry.name, owner[entry.name],
                                                                         root)
                    owner[entry.name] = root
        before = len(out)
        for root in roots:
            out += card_files(root, card_dir)
        assert len(out) > before, 'no files for /tdongle/%s under %s' % (card_dir, ', '.join(str(r) for r in roots))
    return out


def previous_versions(targets, root=PREVIOUS):
    """{card path: [bytes, ...]} from the table of previous versions (see above), snapshot by snapshot in name
    order, checked against targets, the [(card path, current bytes)] this seed writes."""
    current = dict(targets)
    out = {}
    assert root.is_dir(), 'no table of previous versions: %s' % root
    for snapshot in sorted(root.iterdir(), key=lambda p: p.name):
        if snapshot.name.startswith('.'):
            continue
        assert snapshot.is_dir(), 'not a snapshot directory: %s' % snapshot
        for rel, data in card_files(snapshot):
            path, where = '0:/tdongle/' + rel, snapshot / rel
            assert path in current, '%s: no seeded file %s' % (where, path)
            assert len(path) <= REPORT_PATH_MAX, '%s: %s is too long for a seed-report line' % (where, path)
            assert any(data), '%s: all zero bytes' % where
            assert data != current[path], '%s: equals the current content of %s' % (where, path)
            assert data not in out.get(path, []), '%s: the same bytes as another previous version of %s' % (where,
                                                                                                         path)
            out.setdefault(path, []).append(data)
    return out


def stored_length(data):
    end = len(data)
    while end and not data[end - 1]:
        end -= 1
    return end


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--output', required=True, type=Path)
    ap.add_argument('--previous', type=Path, default=PREVIOUS, help='the table of previous versions')
    args = ap.parse_args()
    work = args.output.parent / 'seed-packages'
    lines = ['/* Generated fixed provisioning blobs (tools/make_seed.py): bytes past `stored` are zero. */',
             '#include <stddef.h>', '#include <stdint.h>',
             '/* One content of a seeded file: size bytes; only the first `stored` are here, the rest are zero. */',
             'typedef struct { const uint8_t *data; size_t size; size_t stored; } td_seed_content_t;',
             '/* current: what the seed writes. keep: a file the device tests write into; present with its size, it is',
             ' * left as it is. previous: what an earlier seed may have written (tools/seed_previous); a file equal to',
             ' * one of them byte for byte is replaced with current. */',
             'typedef struct { const char *path; td_seed_content_t current; uint8_t keep; uint8_t previous_count; '
             'const td_seed_content_t *previous; } td_seed_blob_t;']
    targets = []
    for name, size in [('demo-a', 65536), ('demo-b', 131072)]:
        package = work / name
        pack_profile(ROOT / 'examples/profiles' / name, name, 'Demo ' + name[-1].upper(), package, size)
        for filename in ['config.img', 'profile.json']:
            targets.append(('0:/tdongle/profiles/' + name + '/' + filename, (package / filename).read_bytes()))
    items = make_samples.samples()
    make_samples.check_samples(items)
    for filename, data in items:
        targets.append(('0:/tdongle/images/' + filename, data))
    for rel, data in tree_files():
        targets.append(('0:/tdongle/' + rel, data))
    assert len({path for path, _ in targets}) == len(targets), 'a card path seeded twice'
    previous = previous_versions(targets, args.previous)
    lines += ['#define SEED_PREVIOUS_MAX %d    /* the most previous versions of one file */' %
              max([len(v) for v in previous.values()] + [0]),
              '#define SEED_PREVIOUS_BLOBS %d  /* files with previous versions */' % len(previous)]
    arrays = {}  # bytes: the array holding them; equal contents (a sample and its test copy) share one

    def content(data):
        """A td_seed_content_t initializer for data, its array emitted first if new."""
        stored = stored_length(data)
        if data not in arrays:
            arrays[data] = 'seed_%d' % len(arrays)
            lines.append('static const uint8_t %s[] = {' % arrays[data])
            for off in range(0, stored, 24):
                lines.append(','.join('0x%02x' % v for v in data[off:min(off + 24, stored)]) + ',')
            lines.append('};')
        return '{%s,%d,%d}' % (arrays[data], len(data), stored)

    blobs = []
    for path, data in targets:
        assert path.startswith('0:/tdongle/') and any(data), path
        now = content(data)
        versions = previous.get(path, [])
        listed = 'NULL'
        if versions:
            listed = 'seed_previous_%d' % len(blobs)
            lines.append('static const td_seed_content_t %s[] = {%s};' % (listed, ','.join(content(v) for v in versions)))
        blobs.append((path, now, len(versions), listed))
    lines.append('static const td_seed_blob_t td_seed_blobs[] = {')
    assert KEEP_IF_PRESENT <= {path for path, _, _, _ in blobs}, 'a kept path is not seeded'
    for path, content, count, listed in blobs:
        lines.append('{"%s",%s,%d,%d,%s},' % (path, content, path in KEEP_IF_PRESENT, count, listed))
    lines.append('};')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text('\n'.join(lines) + '\n')


if __name__ == '__main__':
    main()
