#!/usr/bin/env python3
"""Static symbol audit of a firmware ELF per build variant: which card-write and FatFs-write code may be linked in.

Reads the ELF's symbol table with the toolchain's nm and nothing else: it builds nothing, opens no serial port and
touches no device or card. Each variant (tools/build.sh, tools/build_recovery.sh, tools/build_seed.sh) has one row of
RULES:

  required   names that must be defined (any binding): the write path the variant is meant to carry;
  forbidden  regexes no defined symbol (nm --defined-only) may match, local (lowercase type) and global alike;
  undefined  regexes no undefined reference (nm -u) may match: in a fully linked image only a weak reference can stay
             undefined, and the code that makes the call is linked in all the same.

A rule judges a symbol by its base name, GCC's clone suffixes stripped (CLONE), and a report names the full symbol, its
nm type letter and, when the ELF carries DWARF, its source line (nm -l). The private FatFs (components/td_store/fatfs)
links under td_ro_ / td_rw_ names (ffconf.h), so a stock unprefixed FatFs write name means stock IDF FatFs got linked,
or the private copy compiled one function without its prefix.

One exemption (ALLOWED). td_scsi's WRITE (6/10/12/16) command handler is a static function named disk_write
(components/td_scsi/td_scsi.c `static int disk_write(td_cmd_t *c)`, the s_disk_table entry for opcodes 0Ah, 2Ah, AAh,
8Ah). It moves no card data: it refuses a read-only disk with DATA PROTECT or plans the OUT transfer of a writable one,
whose data reaches the card only through td_sd_cardwrite (absent from the recovery build). Every variant links it,
since all disks run that one table. nm lists it as `t disk_write` at td_scsi.c:560 in all
three ELFs, and each link map (td_usb_tool.map) places .text.disk_write in libtd_scsi.a(td_scsi.c.obj); it is the only
symbol ending in disk_write in the recovery ELF. The recovery build's `disk_write$` rule exempts exactly that: base
name disk_write, nm type t (a local function; FatFs's disk_write is called from ff.c, another translation unit, so it
is always global), and, when nm -l gives a source line, a line in td_scsi/td_scsi.c. Anything else ending in
disk_write (td_rw_disk_write, td_ro_forbidden_disk_write, IDF's ff_disk_write, a global disk_write) still fails.

Usage:
  python3 tools/check_symbols.py --variant {normal,recovery,seed} [--nm PATH] ELF [ELF...]
  python3 tools/check_symbols.py --all [--nm PATH]   the three default build outputs (DEFAULT_ELFS), a missing one SKIP
  python3 tools/check_symbols.py --self-test         the rule engine on embedded nm listings: no ELF, no toolchain

nm: --nm, else $TD_NM, else the newest xtensa-esp32s3-elf-nm under the repo's .idf (NM_GLOB), else one on PATH.
Exit status: 0 when every checked ELF passes (a SKIP is not a failure), 1 on any FAIL, 2 on a usage error, no nm, or a
failed nm run.
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
from collections import namedtuple
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# The build outputs --all checks, per variant, below ROOT (the -B directory of each build script).
DEFAULT_ELFS = (
    ('normal', 'build.nosync/td_usb_tool.elf'),                     # tools/build.sh
    ('recovery', 'build.nosync/recovery-firmware/td_usb_tool.elf'),  # tools/build_recovery.sh
    ('seed', 'build.nosync/seed-firmware/td_usb_tool.elf'),          # tools/build_seed.sh
)
# The repo's .idf is a symlink to ../CardputerAdv/.idf; one directory per installed toolchain version below this.
NM_GLOB = '.idf/tools/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm'
NM_NAME = 'xtensa-esp32s3-elf-nm'

# --- The rules ------------------------------------------------------------------------------------------------------
# A forbidden pattern is (regex, what it catches), searched (re.search) in the base name of every symbol. The groups
# below only spell out RULES, the one table.
FORMAT = (                                                     # any prefix: stock, td_ro_, td_rw_, td_seed_
    (r'(^|_)f_mkfs$', 'FatFs formatter'),
    (r'(^|_)f_fdisk$', 'FatFs partitioner'),
    (r'(^|_)f_expand$', 'FatFs contiguous preallocation'),
)
ERASE = (
    (r'^sdmmc_erase', 'SD erase (sdmmc_erase_sectors and kin)'),
    (r'^sdmmc_full_erase$', 'SD whole-card erase'),
    (r'^sdmmc_(mmc_)?sanitize', 'MMC sanitize'),
    (r'^sdmmc_mmc_trim', 'MMC trim'),
)
# FatFs's own names for its write API. The private FatFs renames every function it links (ffconf.h), so one of these
# defined is stock IDF FatFs, or a private function compiled without its td_ro_/td_rw_ name.
STOCK = tuple((r'^f_%s$' % n, 'stock unprefixed FatFs write API')
              for n in ('write', 'unlink', 'rename', 'mkdir', 'sync', 'truncate', 'chmod', 'utime'))
SEED = (                                                       # the one-time provisioning code (-DTD_PROFILE_SEED=ON)
    (r'^td_store_seed$', 'seed function'),
    (r'^td_sd_seedwrite$', 'seed SD writer'),
    (r'^td_seed_', 'seed namespace (blobs, its FatFs names)'),
)
# The file manager's operations that change the card (main/profiles.c calls them); listing and stat stay allowed.
FM_WRITE = ((r'^td_fm_(mkdir|remove|rename|up_begin|up_put|up_commit|up_abort|settle)$', 'file-manager write op'),)
# The write path of the private FatFs (ffconf.h td_rw_ names) and its disk adapter.
RW_FATFS = ('td_rw_f_write', 'td_rw_f_sync', 'td_rw_f_rename', 'td_rw_f_unlink', 'td_rw_f_mkdir', 'td_rw_disk_write',
            'td_rw_f_hold', 'td_rw_f_rename_finish')
# The recovery build writes nothing: no td_rw_ code, no SD write, no FatFs or SD disk writer. It forbids everything
# the normal build forbids (SEED in full, so a td_seed_ FatFs name cannot slip in either) and more.
RECOVERY = (
    (r'^td_rw_', 'private FatFs write path'),
    (r'^sdmmc_write', 'SD write (sdmmc_write_sectors*)'),
    (r'^td_sd_cardwrite$', 'card writer'),
    (r'disk_write$', 'disk writer (td_scsi WRITE handler exempt, ALLOWED)'),
)
RULES = {
    'normal': dict(                                            # writable images and the file manager: td_rw_ only
        required=RW_FATFS + ('td_sd_cardwrite',),
        forbidden=FORMAT + ERASE + SEED + STOCK,
        undefined=FORMAT + ERASE + SEED + STOCK,
    ),
    'recovery': dict(                                          # reads the card through the private FatFs, nothing else
        required=('td_ro_f_read',),
        forbidden=RECOVERY + SEED + STOCK + FORMAT + ERASE + FM_WRITE,
        undefined=RECOVERY + SEED + STOCK + FORMAT + ERASE + FM_WRITE,
    ),
    'seed': dict(                                              # the runtime plus td_store_seed; still no format/erase
        required=('td_rw_f_write', 'td_rw_disk_write', 'td_store_seed'),
        forbidden=FORMAT + ERASE + STOCK,
        undefined=FORMAT + ERASE + STOCK,
    ),
}
# Exemptions from one forbidden pattern: (that pattern, base name, nm type, source file suffix, why). A defined symbol
# is exempt only with that base name and type letter and, when nm -l printed a source line, a line in that file.
# Undefined references are never exempt (a local symbol is never undefined).
ALLOWED = (
    (r'disk_write$', 'disk_write', 't', 'components/td_scsi/td_scsi.c', "td_scsi's local WRITE command handler"),
)

# GCC clone suffixes: IPA constant propagation, scalar replacement, partial inlining, hot/cold split, LTO privatising,
# local aliases; chained as GCC chains them (foo.part.0.isra.0). A clone carries its origin's code, so rules judge the
# name with them stripped: td_rw_f_mkfs.part.0 is a formatter, and td_rw_f_write.constprop.0 alone (the original
# dropped by --gc-sections because every caller uses the clone) still proves the write path is linked.
CLONE = re.compile(r'(\.(constprop|isra|part|cold|lto_priv|localalias)(\.\d+)?)+$')
# One nm line: an optional address, the type letter, the name; nm -l appends a tab and file:line.
LINE = re.compile(r'(?:[0-9A-Fa-f]+\s+)?([A-Za-z?\-])\s+(\S+)')

Symbol = namedtuple('Symbol', 'name type location')
# kind: 'missing' (a required name not defined), 'forbidden' (a defined symbol), 'undefined' (an undefined reference).
Finding = namedtuple('Finding', 'kind name type rule why location')


class ToolError(Exception):
    """No usable nm, an nm run that failed, or nm output this parser does not understand: exit 2, never a PASS."""


def base_name(name):
    return CLONE.sub('', name)


def parse_nm(text):
    """[Symbol] from nm output, one per line; blank lines skipped. Addresses are ignored; a line that is not
    `[address] type name[<tab>file:line]` is an error rather than skipped, so a format change cannot hide a symbol."""
    out = []
    for raw in text.splitlines():
        head, _, location = raw.partition('\t')
        if not head.strip():
            continue
        m = LINE.fullmatch(head.strip())
        if not m:
            raise ToolError('unparsed nm line: %r' % raw)
        out.append(Symbol(m.group(2), m.group(1), location.strip()))
    return out


def exempt(rule, sym):
    """True when sym, a defined symbol matching rule, is the one ALLOWED symbol for that rule. Returns the reason it
    is not, when its base name is the allowed one but its binding or source file is wrong (shown in the report)."""
    for pattern, name, kind, source, _ in ALLOWED:
        if pattern != rule or base_name(sym.name) != name:
            continue
        if sym.type != kind:
            return 'not exempt: nm type %s, the exempt handler is a local function (%s)' % (sym.type, kind)
        path = re.sub(r':\d+$', '', sym.location).replace('\\', '/')
        if sym.location and not path.endswith(source):
            return 'not exempt: defined outside %s' % source
        return True
    return False


def audit(variant, defined, undefined):
    """[Finding] for one ELF's symbols under RULES[variant]; empty means PASS. Every symbol is checked against every
    pattern, so one symbol breaking two rules is reported twice, once per rule."""
    rules = RULES[variant]
    findings = []
    names = {base_name(s.name) for s in defined}
    weak = {base_name(s.name) for s in undefined}
    for name in rules['required']:
        if name not in names:
            why = 'required; only an undefined reference' if name in weak else 'required'
            findings.append(Finding('missing', name, '', '', why, ''))
    for kind, symbols, patterns in (('forbidden', defined, rules['forbidden']),
                                    ('undefined', undefined, rules['undefined'])):
        for sym in symbols:
            base = base_name(sym.name)
            for rule, why in patterns:
                if not re.search(rule, base):
                    continue
                verdict = exempt(rule, sym) if kind == 'forbidden' else False
                if verdict is True:
                    continue
                findings.append(Finding(kind, sym.name, sym.type, rule, '%s; %s' % (why, verdict) if verdict else why,
                                        sym.location))
    return findings


def pattern_count(variant):
    """The distinct forbidden patterns checked for variant, defined and undefined together."""
    return len({rule for rule, _ in RULES[variant]['forbidden'] + RULES[variant]['undefined']})


def shown(path):
    """path relative to ROOT when below it (as the build scripts name their outputs), else as given."""
    try:
        return str(Path(path).resolve().relative_to(ROOT))
    except ValueError:
        return str(path)


def report(variant, elf, findings):
    """The PASS line, or the FAIL line and one indented line per finding."""
    if not findings:
        return ['PASS %s %s (%d required present, %d forbidden patterns checked)' %
                (variant, elf, len(RULES[variant]['required']), pattern_count(variant))]
    lines = ['FAIL %s %s:' % (variant, elf)]
    for f in findings:
        if f.kind == 'missing':
            lines.append('    missing %s (%s)' % (f.name, f.why))
            continue
        what = 'forbidden' if f.kind == 'forbidden' else 'forbidden undefined reference'
        path, line = re.fullmatch(r'(.*?)(:\d+)?', f.location).groups()
        where = ' at %s%s' % (shown(path), line or '') if f.location else ''
        lines.append('    %s %s (type %s) matches %s: %s%s' % (what, f.name, f.type, f.rule, f.why, where))
    return lines


def version_key(name):
    """Natural order of toolchain version directories (esp-13.2.0_20240530 < esp-14.2.0_20260121)."""
    return [(0, int(t)) if t.isdigit() else (1, t) for t in re.findall(r'\d+|\D+', name)]


def find_nm(explicit=None, env=os.environ, root=ROOT, which=shutil.which, globber=glob.glob):
    """The nm to run, in order: --nm, $TD_NM, the newest NM_GLOB match under root, NM_NAME on PATH. An explicit choice
    (--nm, TD_NM) that is no executable is an error, never quietly replaced by a later candidate."""
    for label, value in (('--nm', explicit), ('TD_NM', env.get('TD_NM'))):
        if value:
            found = which(value)
            if not found:
                raise ToolError('%s %s: not an executable' % (label, value))
            return found
    found = globber(str(root / NM_GLOB))
    if found:
        return max(found, key=lambda p: version_key(Path(p).parents[2].name))
    found = which(NM_NAME)
    if found:
        return found
    raise ToolError('no %s: pass --nm PATH or set TD_NM (looked in %s and on PATH)' % (NM_NAME, root / NM_GLOB))


def run_nm(nm, args, elf):
    r = subprocess.run([nm] + args + [str(elf)], capture_output=True, text=True)
    if r.returncode:
        raise ToolError('%s %s %s: exit %d: %s' % (nm, ' '.join(args), elf, r.returncode, r.stderr.strip()))
    return r.stdout


def check_elf(nm, variant, elf):
    """[Finding] for one ELF: defined symbols with source lines (nm --defined-only -l, DWARF when present), and the
    undefined references (nm -u) separately."""
    defined = parse_nm(run_nm(nm, ['--defined-only', '-l'], elf))
    if not defined:
        raise ToolError('%s: no defined symbols (stripped?): nothing to audit' % elf)
    return audit(variant, defined, parse_nm(run_nm(nm, ['-u'], elf)))


# --- Self-test ------------------------------------------------------------------------------------------------------
# Synthetic nm listings in nm's own format (defined: nm --defined-only -l; undefined: nm -u). COMMON is what every
# real image carries: the td_scsi handler (and a clone of it), the read-only FatFs, the BLE controller's f_hci_* names
# (an f_ prefix that must not look like FatFs), SD reads, a file-manager read op, the usual weak references.
COMMON = '''\
42015d84 t disk_write\t/src/components/td_scsi/td_scsi.c:578
42015e80 t disk_write.constprop.0\t/src/components/td_scsi/td_scsi.c:578
420224ec T td_ro_f_read\t/src/components/td_store/fatfs/ff.c:3906
420226b8 T td_ro_f_close
42010000 T f_hci_le_set_phy_cmd_handler
42010100 T sdmmc_read_sectors
42010200 T td_fm_list
3fc90000 b s_card
'''
COMMON_U = '''\
         U start_app
         w esp_system_include_coredump_init
'''
NORMAL = COMMON + '''\
42020000 T td_rw_f_write
42020100 T td_rw_f_sync
42020200 T td_rw_f_rename
42020300 t td_rw_f_unlink.constprop.0
42020400 T td_rw_f_mkdir
42020500 T td_rw_disk_write\t/src/components/td_store/td_store.c:1287
42020600 T td_rw_f_hold
42020700 T td_rw_f_rename_finish
42023dec T td_sd_cardwrite
4205ff44 T sdmmc_write_sectors
'''
SEED_OK = COMMON + '''\
42020000 T td_rw_f_write
42020300 T td_rw_f_unlink
42020500 T td_rw_disk_write
4201df54 T td_store_seed
42024458 T td_sd_seedwrite
3c0917ec d td_seed_blobs
42023dec T td_sd_cardwrite
'''
OLD_SEED = COMMON + '''\
42022d98 T f_unlink\t/src/components/td_store/fatfs/ff.c:5006
4201df20 T td_seed_disk_write
42022384 T td_seed_f_write
4201df54 T td_store_seed
42024458 T td_sd_seedwrite
'''


def drop(text, *names):
    """text without the lines naming any of names (exact symbol, location ignored)."""
    return ''.join(l + '\n' for l in text.splitlines() if l.split('\t')[0].split()[-1] not in names)


def F(kind, name, rule=''):
    return kind, name, rule


SELF_TESTS = (
    # (label, variant, defined listing, undefined listing, expected {(kind, name, rule)})
    ('normal passes; a lone clone satisfies a required name', 'normal', NORMAL, COMMON_U, set()),
    ('normal before the td_rw_ rename: the six td_rw_ names missing', 'normal',
     COMMON + '42023dec T td_sd_cardwrite\n', COMMON_U,
     {F('missing', n) for n in RW_FATFS}),
    ('normal: formatter clone, stock write, erase, seed code, weak partitioner', 'normal',
     drop(NORMAL, 'td_rw_f_rename', 'td_rw_f_sync') + '42030000 t td_rw_f_mkfs.part.0\n42030100 T f_write\n'
     '42030200 T sdmmc_erase_sectors\n3c0917ec d td_seed_blobs\n4201df54 T td_store_seed\n',
     COMMON_U + '         w f_fdisk\n         U td_rw_f_sync\n',
     {F('missing', 'td_rw_f_rename'), F('missing', 'td_rw_f_sync'),
      F('forbidden', 'td_rw_f_mkfs.part.0', r'(^|_)f_mkfs$'), F('forbidden', 'f_write', r'^f_write$'),
      F('forbidden', 'sdmmc_erase_sectors', r'^sdmmc_erase'), F('forbidden', 'td_seed_blobs', r'^td_seed_'),
      F('forbidden', 'td_store_seed', r'^td_store_seed$'), F('undefined', 'f_fdisk', r'(^|_)f_fdisk$')}),
    ('recovery passes: td_scsi handler and its clone exempt, file-manager reads allowed', 'recovery',
     COMMON, COMMON_U, set()),
    ('recovery: handler exempt by name and binding when the ELF has no DWARF', 'recovery',
     COMMON.replace('\t/src/components/td_scsi/td_scsi.c:578', ''), COMMON_U, set()),
    ('recovery: a global disk_write is a FatFs disk writer, never exempt', 'recovery',
     drop(COMMON, 'disk_write') + '42015d84 T disk_write\n', COMMON_U,
     {F('forbidden', 'disk_write', r'disk_write$')}),
    ('recovery: a local disk_write outside td_scsi is not exempt', 'recovery',
     drop(COMMON, 'disk_write') + '42015d84 t disk_write\t/src/components/td_store/td_store.c:1287\n', COMMON_U,
     {F('forbidden', 'disk_write', r'disk_write$')}),
    ('recovery: every write path', 'recovery',
     drop(COMMON, 'td_ro_f_read') + '42030000 T td_ro_forbidden_disk_write\n42030100 T ff_disk_write\n'
     '42030200 T td_rw_f_read\n42030300 T sdmmc_write_sectors_dma\n42030400 T td_sd_cardwrite\n'
     '42030500 T td_fm_mkdir\n42030600 t td_fm_up_commit.isra.0\n42030700 T td_fm_settle\n'
     '42030800 T td_seed_f_write\n42030900 T f_truncate\n',
     COMMON_U + '         U td_rw_disk_write\n',
     {F('missing', 'td_ro_f_read'),
      F('forbidden', 'td_ro_forbidden_disk_write', r'disk_write$'), F('forbidden', 'ff_disk_write', r'disk_write$'),
      F('forbidden', 'td_rw_f_read', r'^td_rw_'), F('forbidden', 'sdmmc_write_sectors_dma', r'^sdmmc_write'),
      F('forbidden', 'td_sd_cardwrite', r'^td_sd_cardwrite$'), F('forbidden', 'td_fm_mkdir', FM_WRITE[0][0]),
      F('forbidden', 'td_fm_up_commit.isra.0', FM_WRITE[0][0]), F('forbidden', 'td_fm_settle', FM_WRITE[0][0]),
      F('forbidden', 'td_seed_f_write', r'^td_seed_'), F('forbidden', 'f_truncate', r'^f_truncate$'),
      F('undefined', 'td_rw_disk_write', r'^td_rw_'), F('undefined', 'td_rw_disk_write', r'disk_write$')}),
    ('seed passes: td_rw_ path, seed code, card writer', 'seed', SEED_OK, COMMON_U, set()),
    ('seed before the td_rw_ rename: td_rw_ names missing, an unprefixed f_unlink', 'seed', OLD_SEED, COMMON_U,
     {F('missing', 'td_rw_f_write'), F('missing', 'td_rw_disk_write'), F('forbidden', 'f_unlink', r'^f_unlink$')}),
    ('seed: formatter, preallocation, erase, weak stock truncate, no seed function', 'seed',
     drop(SEED_OK, 'td_store_seed') + '42030000 T td_rw_f_mkfs\n42030100 T td_rw_f_expand\n'
     '42030200 T sdmmc_erase_sectors_dma\n', COMMON_U + '         w f_truncate\n',
     {F('missing', 'td_store_seed'), F('forbidden', 'td_rw_f_mkfs', r'(^|_)f_mkfs$'),
      F('forbidden', 'td_rw_f_expand', r'(^|_)f_expand$'), F('forbidden', 'sdmmc_erase_sectors_dma', r'^sdmmc_erase'),
      F('undefined', 'f_truncate', r'^f_truncate$')}),
)


def self_test():
    """Runs SELF_TESTS through parse_nm and audit, then the parser, report and nm discovery on fixed inputs. Prints
    one line per check; 0 when all hold."""
    failed = []

    def expect(label, good, detail=''):
        print('%s %s%s' % ('ok  ' if good else 'FAIL', label, '' if good else ': ' + detail))
        if not good:
            failed.append(label)

    for label, variant, defined, undefined, want in SELF_TESTS:
        got = {(f.kind, f.name, f.rule) for f in audit(variant, parse_nm(defined), parse_nm(undefined))}
        expect(label, got == want,
               'unexpected %s, not found %s' % (sorted(got - want), sorted(want - got)))
    syms = parse_nm('4200f474 t disk_write\t/a/b.c:1\n\n         U start_app\n3c000000 R a.b.0\n')
    expect('parse: address, type, name, location; blank skipped',
           syms == [Symbol('disk_write', 't', '/a/b.c:1'), Symbol('start_app', 'U', ''), Symbol('a.b.0', 'R', '')],
           repr(syms))
    try:
        parse_nm('nm: something unexpected\n')
        expect('parse: an unknown line is an error', False, 'accepted')
    except ToolError:
        expect('parse: an unknown line is an error', True)
    expect('clone suffixes stripped, chained',
           [base_name(n) for n in ('f.part.0.isra.0', 'g.cold', 'h.constprop.12', 's_buf.1', 'x.lto_priv.0')] ==
           ['f', 'g', 'h', 's_buf.1', 'x'])
    findings = audit('seed', parse_nm(OLD_SEED), [])
    lines = report('seed', 'x.elf', findings)
    expect('report: FAIL header, missing and forbidden lines with type, rule and source',
           lines[0] == 'FAIL seed x.elf:' and '    missing td_rw_f_write (required)' in lines and
           '    forbidden f_unlink (type T) matches ^f_unlink$: stock unprefixed FatFs write API at '
           '/src/components/td_store/fatfs/ff.c:5006' in lines, '\n'.join(lines))
    expect('report: PASS line', report('normal', 'x.elf', []) ==
           ['PASS normal x.elf (9 required present, %d forbidden patterns checked)' % pattern_count('normal')],
           repr(report('normal', 'x.elf', [])))
    nm_dirs = ['/r/.idf/tools/tools/xtensa-esp-elf/%s/xtensa-esp-elf/bin/%s' % (v, NM_NAME)
               for v in ('esp-14.2.0_20260121', 'esp-9.9.0_20990101', 'esp-14.10.0_20250101')]
    exe = {'/opt/nm', '/env/nm', '/usr/bin/' + NM_NAME}.__contains__
    which = lambda p: (p if exe(p) else '/usr/bin/' + NM_NAME if p == NM_NAME else None)
    expect('nm: --nm before TD_NM', find_nm('/opt/nm', {'TD_NM': '/env/nm'}, Path('/r'), which,
                                            lambda g: nm_dirs) == '/opt/nm')
    expect('nm: TD_NM before .idf', find_nm(None, {'TD_NM': '/env/nm'}, Path('/r'), which,
                                            lambda g: nm_dirs) == '/env/nm')
    expect('nm: newest .idf toolchain (natural version order)',
           find_nm(None, {}, Path('/r'), which, lambda g: nm_dirs) == nm_dirs[2])
    expect('nm: PATH last', find_nm(None, {}, Path('/r'), which, lambda g: []) == '/usr/bin/' + NM_NAME)
    for label, args in (('nm: a bad TD_NM is an error, not skipped', (None, {'TD_NM': '/nope'})),
                        ('nm: none found is an error', (None, {}))):
        try:
            find_nm(*args, root=Path('/r'), which=lambda p: None, globber=lambda g: [])
            expect(label, False, 'no error')
        except ToolError:
            expect(label, True)
    print('self-test: %s (%d checks failed)' % ('FAIL' if failed else 'PASS', len(failed)))
    return 1 if failed else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--variant', choices=sorted(RULES), help='the rules every ELF given is checked against')
    ap.add_argument('--all', action='store_true', help='check the default ELF of each variant; a missing one is SKIP')
    ap.add_argument('--self-test', action='store_true', help='run the rule engine on embedded nm listings and exit')
    ap.add_argument('--nm', help='nm to run (default: $TD_NM, the .idf toolchain, then PATH)')
    ap.add_argument('elfs', nargs='*', type=Path, metavar='ELF')
    a = ap.parse_args(argv)
    if a.self_test:
        if a.all or a.variant or a.elfs:
            ap.error('--self-test takes no --all, --variant or ELF')
        return self_test()
    if a.all:
        if a.variant or a.elfs:
            ap.error('--all takes no --variant or ELF')
        jobs = [(variant, ROOT / rel, rel) for variant, rel in DEFAULT_ELFS]
    else:
        if not a.variant or not a.elfs:
            ap.error('give --variant and at least one ELF, or --all, or --self-test')
        absent = [str(e) for e in a.elfs if not e.is_file()]
        if absent:
            ap.error('no such ELF: ' + ', '.join(absent))
        jobs = [(a.variant, elf, str(elf)) for elf in a.elfs]
    failed = False
    try:
        nm = find_nm(a.nm) if any(elf.is_file() for _, elf, _ in jobs) else None
        if nm:
            print('nm: %s' % nm, file=sys.stderr)
        for variant, elf, name in jobs:
            if not elf.is_file():
                print('SKIP %s %s (not built)' % (variant, name))
                continue
            findings = check_elf(nm, variant, elf)
            failed |= bool(findings)
            print('\n'.join(report(variant, name, findings)), flush=True)
    except ToolError as e:
        print('ERROR %s' % e, file=sys.stderr)
        return 2
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
