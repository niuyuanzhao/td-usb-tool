#!/usr/bin/env python3
"""Seed the card's sample files from the seed firmware (tools/flash.sh PORT --seed), unattended on an unlocked Mac.

Ejects the dongle's disks on the Mac (verify_images.eject_all), sends `seed-samples` and waits for the real outcome:
the command only queues the job (main/main.c cmd_seed replies `seed ESP_OK` once profiles_seed has queued it, or a
refusal), and the job's result and detail appear in `profile` once the worker reports busy=0. Then `seed-report`
gives what the run did, printed whatever the result: each seeded file counted once as created, identical, kept
(the scratch disk the device tests write into), updated (a known previous version, tools/seed_previous, replaced)
or a zero remnant replaced, and one `seed-report updated=<path>` line per updated file. Passes when the job ended
ESP_OK, the counts add up to the files, every updated path has a previous version in the table, `answers` lists
every answer set of make_seed.TREES (examples/answers, tests/answers) as a directory, and `scripts` lists every HID
script sample (examples/scripts) with its size in bytes. The seed writes only under /tdongle/ and refuses, with
nothing written, any other file in place of one of its own (td_store_seed).
"""
from make_seed import PREVIOUS, TREES, card_files
from verify_usb import ask, check, pairs
from verify_images import eject_all, listing, result, wait_idle

COUNTS = ('created', 'identical', 'kept', 'updated', 'remnants')  # main/main.c cmd_seed_report

ROOTS = dict(TREES)  # card directory below /tdongle: its source roots, as tools/make_seed.py seeds them


def visible(root):
    return sorted((p for p in root.iterdir() if not p.name.startswith('.')), key=lambda p: p.name)


def check_answers():
    want = sorted(d.name for root in ROOTS['answers'] for d in visible(root) if d.is_dir())
    have = {p['id'] for p in listing('answers') if p.get('dir') == '1'}
    missing = [n for n in want if n not in have]
    check('every answer set on the card (%d)' % len(want), not missing, 'missing: ' + ', '.join(missing))


def check_scripts():
    want = {f.name: f.stat().st_size for root in ROOTS['scripts'] for f in visible(root) if f.is_file()}
    have = {p['id']: p.get('bytes') for p in listing('scripts')}
    wrong = ['%s (%s bytes, want %d)' % (n, have.get(n, 'missing'), size) for n, size in sorted(want.items())
             if have.get(n) != str(size)]
    check('every HID script sample on the card with its size (%d)' % len(want), not wrong, ', '.join(wrong))


def table_paths():
    """The card paths the table of previous versions holds versions for (tools/seed_previous, make_seed.PREVIOUS)."""
    return {'0:/tdongle/' + rel for snap in PREVIOUS.iterdir()
            if snap.is_dir() and not snap.name.startswith('.') for rel, _ in card_files(snap)}


def seed_report():
    """The last run's counts (main/main.c cmd_seed_report) and the paths it updated: (counts, updated paths)."""
    lines = ask('seed-report', timeout=25)
    head = next((l for l in lines if l.startswith('seed-report ran=')), '')
    counts = pairs(head)
    check('seed-report lists every count', all(k in counts for k in ('ran', 'files') + COUNTS), ' | '.join(lines))
    check('seed-report: the job is recorded', counts['ran'] == '1', head)
    return counts, [l[len('seed-report updated='):] for l in lines if l.startswith('seed-report updated=')]


def check_report(err, counts, updated):
    """Every updated file is one with a known previous version in the table, listed once each and counted. A run
    that ended ESP_OK also counts every file exactly once (a refused run counts nothing)."""
    check('seed-report: each updated file is listed (%s)' % counts['updated'], len(updated) == int(counts['updated']),
          ' | '.join(updated))
    strange = [p for p in updated if p not in table_paths()]
    check('every updated file has a previous version in the table', not strange, ', '.join(strange))
    if err == 'ESP_OK':
        total = sum(int(counts[k]) for k in COUNTS)
        check('seed-report: every file counted once (%s)' % counts['files'], total == int(counts['files']),
              ' '.join('%s=%s' % (k, counts[k]) for k in COUNTS))


def main():
    check('seed firmware console', 'pong td-usb-tool/0.7' in ask('ping'))
    eject_all()  # seed-samples runs only while the computer holds no disk of the dongle's
    lines = ask('seed-samples', timeout=25)
    check('seed-samples queued', 'seed ESP_OK' in lines, ' | '.join(lines))
    err, detail = result(wait_idle(300))  # about 15 s for a smaller set
    print('   ' + detail, flush=True)  # the job's counts: created, identical, kept, updated, remnants
    counts, updated = seed_report()
    print('   seed-report: ' + ' '.join('%s=%s' % (k, counts[k]) for k in ('files',) + COUNTS), flush=True)
    for path in updated:
        print('   updated ' + path, flush=True)
    check('seed job ended ESP_OK', err == 'ESP_OK', err + ': ' + detail)
    check_report(err, counts, updated)
    check_answers()
    check_scripts()
    print('Seeding done; the normal firmware replaces the seed firmware next', flush=True)


if __name__ == '__main__':
    main()
