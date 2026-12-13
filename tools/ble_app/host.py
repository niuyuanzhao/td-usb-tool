#!/usr/bin/env python3
"""Run the Bluetooth test bundle, keeping macOS disk checks in its launching host.

The bundle has Bluetooth permission, but a diskutil query launched inside it can block opening the device.
This runner has the same disk access as the terminal/session that launched it. The bundle asks it to verify a
known demo disk, or to eject the dongle's own disk (a mounted disk is never switched), over a private local
socket; each runs in a disposable process with a 25-second deadline. It also reads the dongle over USB for the
bundle: the link state (`ble`) and, for verify_ble.py --heap, the fixed heap query (verify_usb.HEAP_QUERY) while
the bundle holds the Bluetooth link. No arbitrary commands, disk identifiers or paths are accepted over that socket.
"""
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[2]
TARGETS = ('demo-a', 'demo-b', 'builtin')
sys.path.insert(0, str(ROOT / 'tools'))


def check_disk(target):
    from verify_profiles import wait_disk, verify_files
    from verify_usb import check
    item = wait_disk()
    if target == 'builtin':
        from gen_profile import _files
        check('builtin disk is read-only', item.get('WritableMedia') is False and item.get('WritableVolume') is False)
        check('builtin capacity', item['Size'] == 65536)
        mount = Path(item['MountPoint'])
        files = _files()
        check('builtin filenames', {p.name for p in mount.iterdir()} == {name for name, _, _ in files})
        for name, _, data in files:
            check('builtin/' + name, (mount / name).read_bytes() == data)
    else:
        verify_files(item, target)


def eject_disk():
    """Eject the dongle's profile disk if macOS has it mounted (identified as in verify_profiles.disk), and every other
    disk of the dongle the Mac holds (tools, answer disk; verify_usb.eject_tools): the dongle switches only once the
    computer holds none of them."""
    from verify_profiles import disk
    from verify_usb import eject_tools
    item = disk()
    if item and item.get('MountPoint'):
        subprocess.run(['diskutil', 'eject', item['DeviceIdentifier']], check=True, capture_output=True, timeout=20)
        print('ejected ' + str(item.get('VolumeName')))
    else:
        print('nothing mounted')
    eject_tools()


class DiskCheck(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(30)
        try:
            request = json.loads(self.rfile.readline(1024))
            if request == {'ble': True}:
                # The dongle's own view of the Bluetooth link, read over USB (never the passkey).
                from verify_usb import ask
                reply = {'ok': True, 'lines': [l for l in ask('ble', timeout=5) if l.startswith('ble')]}
                self.wfile.write(json.dumps(reply).encode() + b'\n')
                return
            if request == {'heap': True}:
                # The heap measurement's fixed USB query, while the bundle holds the link (verify_ble.py --heap).
                from verify_usb import heap_lines
                self.wfile.write(json.dumps({'ok': True, 'lines': heap_lines()}).encode() + b'\n')
                return
            if request == {'eject': True}:
                args = ['--eject']
            else:
                target = request.get('profile')
                if target not in TARGETS:
                    raise ValueError('Unknown profile for disk verification')
                args = ['--check', target]
            result = subprocess.run([sys.executable, str(Path(__file__).resolve()), *args],
                                    text=True, capture_output=True, timeout=25)
            reply = json.loads(result.stdout)
        except Exception as exc:
            reply = {'ok': False, 'error': str(exc), 'lines': []}
        try:
            self.wfile.write(json.dumps(reply).encode() + b'\n')
        except OSError:
            pass  # the Bluetooth test timed out or disconnected


def ble_counters(lines):
    """Extract (rx_overflow, tx_dropped, line) from a `ble` reply."""
    from verify_usb import pairs
    line = next(l for l in lines if 'commands=' in l)
    p = pairs(line)
    return int(p['rx_overflow']), int(p['tx_dropped']), line


def check_no_new_drops(before, after_lines):
    """Assert zero rx_overflow and tx_dropped added during this run (not boot-wide cumulative counts)."""
    from verify_usb import check
    rx_after, tx_after, line = ble_counters(after_lines)
    if before is None:
        check('no Bluetooth overflow or drops', rx_after == 0 and tx_after == 0, line)
        return
    rx_before, tx_before, _ = before
    drx, dtx = rx_after - rx_before, tx_after - tx_before
    detail = f'delta rx_overflow={drx} tx_dropped={dtx} ({line})'
    check('no Bluetooth overflow or drops', drx == 0 and dtx == 0, detail)


def run(app, args):
    from verify_usb import ask
    try:
        before = ble_counters(ask('ble'))
    except Exception:
        before = None
    base = os.environ.get('CLAUDE_JOB_DIR')
    base = str(Path(base) / 'tmp') if base else str(ROOT / 'build.nosync')
    with tempfile.TemporaryDirectory(prefix='tdble-', dir=base) as work:
        path = str(Path(work) / 'host.sock')
        if len(os.fsencode(path)) >= 104:
            raise RuntimeError('Temporary directory is too long for a macOS local socket')
        work = Path(work)
        (work / 'tools').mkdir()
        (work / 'web').mkdir()
        (work / 'build.nosync').mkdir()
        for name in ('verify_ble.py', 'verify_usb.py', 'verify_profiles.py'):
            shutil.copyfile(ROOT / 'tools' / name, work / 'tools' / name)
        shutil.copyfile(ROOT / 'web/control.js', work / 'web/control.js')
        with socketserver.UnixStreamServer(path, DiskCheck) as server:
            os.chmod(path, 0o600)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                result = subprocess.run(['open', '-W', '-n', str(app), '--args', '--work-dir', str(work),
                                         '--host-socket', path, *args], timeout=660)
            finally:
                server.shutdown()
                thread.join(timeout=2)
        log = work / 'build.nosync/verify_ble.log'
        if not log.exists():
            raise RuntimeError('Test bundle did not create its log')
        text = log.read_text()
        (ROOT / 'build.nosync/verify_ble.log').write_text(text)
    print(text, end='', flush=True)
    last = text.splitlines()[-1] if text else ''
    code = int(last[5:]) if last.startswith('exit=') else 1
    if code or result.returncode:
        try:  # the dongle's side of a failure: connection, subscription and drop counters (never the passkey)
            print('\n'.join(line for line in ask('ble') if line.startswith('ble')), flush=True)
        except Exception as exc:
            print('dongle status unavailable: ' + str(exc), flush=True)
        return code or result.returncode
    check_no_new_drops(before, ask('ble'))
    return 0


if __name__ == '__main__':
    if sys.argv[1:] == ['--eject'] or (len(sys.argv) == 3 and sys.argv[1] == '--check'):
        output = io.StringIO()
        try:
            if sys.argv[1] == '--check' and sys.argv[2] not in TARGETS:
                raise ValueError('Unknown profile for disk verification')
            with contextlib.redirect_stdout(output):
                eject_disk() if sys.argv[1] == '--eject' else check_disk(sys.argv[2])
            reply = {'ok': True}
        except Exception as exc:
            reply = {'ok': False, 'error': str(exc)}
        reply['lines'] = output.getvalue().splitlines()
        print(json.dumps(reply), flush=True)
    else:
        sys.exit(run(Path(sys.argv[1]), sys.argv[2:]))
