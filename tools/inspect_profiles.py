#!/usr/bin/env python3
"""Read-only recovery inspection of explicit TF profile IDs; never seeds, modifies, or publishes media."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import time

ROOT = Path(__file__).resolve().parent.parent
FILES = ('profile.json', 'config.img')


def valid_id(value):
    if re.fullmatch(r'[a-z0-9_-]{1,31}', value) is None or value == 'builtin':
        raise ValueError('Invalid TF profile ID: ' + value)
    return value


def parse_inspection(lines, profile_id):
    result = {'id': profile_id, 'files': {}}
    for line in lines:
        head = re.fullmatch(r'inspection id=([a-z0-9_-]+) fs=(\d+) card_bytes=(\d+)', line)
        file = re.fullmatch(r'file name=(profile\.json|config\.img) present=([01]) bytes=(\d+) result=(\S+)', line)
        digest = re.fullmatch(r'sha256 name=(profile\.json|config\.img) value=([a-f0-9]{64}|)', line)
        if head:
            if 'filesystem' in result or head[1] != profile_id:
                raise RuntimeError('Wrong/duplicate inspection identity')
            result.update(filesystem=int(head[2]), card_bytes=int(head[3]))
        elif file:
            if file[1] in result['files']:
                raise RuntimeError('Duplicate file status')
            result['files'][file[1]] = {'present': file[2] == '1', 'size': int(file[3]), 'result': file[4]}
        elif digest:
            entry = result['files'].get(digest[1])
            if entry is None or 'sha256' in entry:
                raise RuntimeError('Missing/duplicate file status for digest')
            entry['sha256'] = digest[2]
        elif line.startswith('inspection detail='):
            result['detail'] = line[len('inspection detail='):]
    if ('filesystem' not in result or set(result['files']) != set(FILES) or
            any('sha256' not in item for item in result['files'].values())):
        raise RuntimeError('Incomplete inspection reply')
    return result


def inspect_profile(ask, profile_id, timeout=15, pause=time.sleep):
    valid_id(profile_id)
    command = 'inspect ' + profile_id
    lines = ask(command)
    if 'inspect ESP_OK' not in lines:
        raise RuntimeError('Inspection not accepted: ' + str(lines))
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        lines = ask('profile')
        state = next((line for line in lines if line.startswith('profile active=')), '')
        if ' busy=0 ' in state:
            status = re.search(r' result=(\S+)$', state)
            if not status or status[1] != 'ESP_OK':
                raise RuntimeError('Inspection failed: ' + str(lines))
            return parse_inspection(ask('inspection'), profile_id)
        if ' busy=1 ' not in state:
            raise RuntimeError('Missing operation state: ' + str(lines))
        pause(.2)
    raise RuntimeError('Inspection still busy; no reset, flash or write attempted')


def compare_expected(report, package):
    comparisons = {}
    for name in FILES:
        data = (package / name).read_bytes()
        entry = report['files'][name]
        comparisons[name] = (entry['present'] and entry['result'] == 'ESP_OK' and
                             entry['size'] == len(data) and entry['sha256'] == hashlib.sha256(data).hexdigest())
    return comparisons


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('ids', nargs='*', default=['demo-a', 'demo-b'])
    ap.add_argument('--expected', type=Path, help='Host package parent; optional size/hash comparison')
    ap.add_argument('--output', type=Path, help='New local JSON report; never overwrites an existing file')
    args = ap.parse_args()
    for profile_id in args.ids:
        valid_id(profile_id)
    if args.output and args.output.exists():
        ap.error('Report already exists; refusing overwrite')
    from verify_usb import ask
    reports = []
    for profile_id in args.ids:
        report = inspect_profile(ask, profile_id)
        if args.expected:
            report['matches_expected'] = compare_expected(report, args.expected / profile_id)
        reports.append(report)
        print(json.dumps(report, indent=2), flush=True)
    if args.output:
        with args.output.open('x') as out:
            json.dump(reports, out, indent=2)
            out.write('\n')
    print('Inspection only. No provisioning, card writes, deletion, repair, format, or publication performed.')


if __name__ == '__main__':
    main()
