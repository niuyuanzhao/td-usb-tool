#!/usr/bin/env python3
"""Device regression over Bluetooth: the phone's protocol, driven from this Mac with bleak.

Run with a Python that has bleak and pyserial (e.g. ~/.local/bin/python3), macOS unlocked, the dongle bonded with
this Mac (first run: type the passkey from the dongle screen into the macOS dialog) and no other central connected.
No TF writes and no HID. tools/make_ble_app.sh keeps USB file checks in the launching host and Bluetooth in
its permission-bearing app. Discovery (including permission wait) has a 30-second deadline; each command and
host disk check is bounded too. --heap only measures the heap with the link held (verify_answers.py --ble-heap runs
it while the optical image and the answer disk are presented): the USB console is read through the host meanwhile.
--heap --samples N --interval S takes N readings S seconds apart over the one held link (tools/measure_ble_heap.py).
"""
import argparse
import asyncio
import base64
import gzip
import json
from pathlib import Path
import subprocess
import sys
import time

from bleak import BleakClient, BleakScanner

from verify_usb import ask, check, done_matches, eject_tools, heap_lines, heap_measurement, heap_summary, pairs
from verify_profiles import disk, wait_disk, verify_files

ROOT = Path(__file__).resolve().parent.parent
SERVICE = '7d2a0001-5c3e-4f1b-9a0e-3b6f5d8c1e20'
RX = '7d2a0002-5c3e-4f1b-9a0e-3b6f5d8c1e20'
TX = '7d2a0003-5c3e-4f1b-9a0e-3b6f5d8c1e20'


class Link:
    """Line protocol over the rx/tx characteristics, one command at a time (as web/loader.html)."""

    def __init__(self, client):
        self.client, self.buf, self.lines, self.done = client, '', [], None
        self.lock = asyncio.Lock()

    def on_notify(self, _sender, data):
        self.buf += data.decode('ascii', errors='replace')
        while '\n' in self.buf:
            line, self.buf = self.buf.split('\n', 1)
            if not self.done or self.done[1].done():
                continue
            if done_matches(self.done[0], line):
                self.done[1].set_result(self.lines)
            else:
                self.lines.append(line)

    async def send(self, cmd, timeout=60):
        async with self.lock:
            self.lines = []
            future = asyncio.get_running_loop().create_future()
            self.done = (cmd, future)
            try:
                async with asyncio.timeout(timeout):
                    await self.client.write_gatt_char(RX, (cmd + '\n').encode(), response=True)
                    return await future
            finally:
                self.done = None


async def state(link):
    status = await link.send('status')
    profile = await link.send('profile')
    s = pairs(next(l for l in status if l.startswith('status ')))
    a = pairs(next(l for l in status if l.startswith('active ')))
    p = pairs(next(l for l in profile if l.startswith('profile active=')))
    detail = next(l for l in profile if l.startswith('profile detail='))[len('profile detail='):]
    heap = next(l for l in status if l.startswith('heap '))
    return {'mounted': s['usb'] == '1' and s['ejected'] == '0', 'active': a['profile'], 'publishing': a['publishing'] == '1',
            'selected': p['selected'], 'prepared': p['prepared'] == '1', 'busy': p['busy'] == '1', 'result': p['result'],
            'detail': detail, 'heap': heap}


async def wait_for(link, done, what, seconds=30):
    end = time.monotonic() + seconds
    s = None
    while time.monotonic() < end:
        s = await state(link)
        if done(s):
            return s
        await asyncio.sleep(.3)
    last = '' if s is None else ' (last: active=%s publishing=%s busy=%s result=%s detail=%s)' % (
        s['active'], s['publishing'], s['busy'], s['result'], s['detail'])
    raise RuntimeError(what + ' timed out' + last)


def dongle_view_lines(lines):
    """Lines of the dongle's `ble` reply worth logging while connected (link state, drops, and TX/conn params)."""
    return [l for l in lines if 'connected=' in l or 'links' in l or 'drops' in l or l.startswith('ble tx ')]


async def dongle_view(path, label):
    """Print the dongle's own link state (over USB via the host), for diagnosing the Bluetooth side."""
    if not path:
        return []
    async with asyncio.timeout(10):
        reader, writer = await asyncio.open_unix_connection(path)
        try:
            writer.write(json.dumps({'ble': True}).encode() + b'\n')
            await writer.drain()
            result = json.loads(await reader.readline())
        finally:
            writer.close()
            await writer.wait_closed()
    kept = dongle_view_lines(result.get('lines', []))
    for line in kept:
        print(f'  [{label}] {line}', flush=True)
    return kept


async def ask_host(path, request, failure):
    # The bundle holds Bluetooth permission; the session that launched it already has disk access. Keep disk
    # queries and ejects there, and never block CoreBluetooth's asyncio loop with synchronous disk operations.
    async with asyncio.timeout(35):
        reader, writer = await asyncio.open_unix_connection(path)
        try:
            writer.write(json.dumps(request).encode() + b'\n')
            await writer.drain()
            result = json.loads(await reader.readline())
            for line in result.get('lines', []):
                print(line, flush=True)
            if not result.get('ok'):
                raise RuntimeError(result.get('error', failure))
            return result.get('lines', [])
        finally:
            writer.close()
            await writer.wait_closed()


async def verify_on_host(path, target):
    await ask_host(path, {'profile': target}, 'Host disk check failed')


def eject_local():
    item = disk()
    if item and item.get('MountPoint'):
        subprocess.run(['diskutil', 'eject', item['DeviceIdentifier']], check=True, capture_output=True, timeout=20)
    eject_tools()


async def switch(link, target, host_socket):
    check('select ' + target, (await link.send('select ' + target)) == ['select ESP_OK'])
    s = await wait_for(link, lambda s: not s['busy'], 'verify ' + target)
    check('verified ' + target, s['prepared'] and s['selected'] == target and s['result'] == 'ESP_OK', s['detail'])
    if s['mounted']:
        # A disk the computer holds is never switched, and there is no override.
        check('mounted: activate refused', (await link.send('activate id=' + target)) == ['activate ESP_ERR_INVALID_STATE'])
        check('mounted: force does not exist', (await link.send('activate force id=' + target)) == ['activate ESP_ERR_INVALID_ARG'])
        check('mounted: disk unchanged', (await state(link))['active'] == s['active'])
        print('Ejecting the disk on the host', flush=True)
        if host_socket:
            await ask_host(host_socket, {'eject': True}, 'Host eject failed')
        else:
            await asyncio.to_thread(eject_local)
        await wait_for(link, lambda s: not s['mounted'], 'host eject seen by the dongle')
    other = 'demo-a' if target != 'demo-a' else 'demo-b'
    check('stale id refused', (await link.send('activate id=' + other)) == ['activate ESP_ERR_INVALID_STATE'])
    check('activate ' + target, (await link.send('activate id=' + target)) == ['activate ESP_OK'])
    want = target if target == 'builtin' else 'profile:' + target  # legacy packages stream from the card (v0.6)
    # state() reads `status` and `profile` in two requests, so one snapshot can mix the moment before the switch
    # with the moment after (seen once in a batch): wait until the target itself is active as well.
    s = await wait_for(link, lambda s: s['active'] == want and not s['publishing'] and not s['busy'],
                       'publish ' + target)
    check('published ' + target, s['active'] == want and s['result'] == 'ESP_OK',
          '%s (active=%s, want %s; result=%s)' % (s['detail'], s['active'], want, s['result']))
    print('Checking USB files on the host: ' + target, flush=True)
    if host_socket:
        await verify_on_host(host_socket, target)
    else:
        await asyncio.to_thread(verify_local, target)
    print('   ', s['heap'], flush=True)


def verify_local(target):
    item = wait_disk()
    if target != 'builtin':
        verify_files(item, target)


async def find_dongle(seconds):
    async with asyncio.timeout(seconds + 10):
        return await BleakScanner.find_device_by_filter(
            lambda d, adv: SERVICE in [u.lower() for u in adv.service_uuids], service_uuids=[SERVICE], timeout=seconds)


async def probe(rounds, host_socket, page=False):
    """The phone loader's timing, repeated: connect, subscribe, write at once, expect the reply. No disk changes.
    page=True also fetches the control page on every connection (the 192-line burst, which once failed)
    and checks it byte for byte; each round's page time is printed."""
    ok = pages_ok = 0
    for n in range(1, rounds + 1):
        device = await find_dongle(20)
        check(f'round {n}: dongle advertising', device is not None)
        async with BleakClient(device, timeout=30) as client:
            link = Link(client)
            await client.start_notify(TX, link.on_notify)
            try:
                good = (await link.send('ping', timeout=10)) == ['pong td-usb-tool/0.7']
            except TimeoutError:
                good = False
            ok += good
            print(f'round {n}: {"reply" if good else "NO REPLY"}', flush=True)
            if good and page:
                started = time.monotonic()
                try:
                    lines = await link.send('page', timeout=60)
                except TimeoutError:
                    lines = []
                problem = page_problem(lines)
                pages_ok += problem is None
                print(f'round {n}: page {"ok" if problem is None else "BAD (" + problem + ")"} '
                      f'in {time.monotonic() - started:.1f} s', flush=True)
            await dongle_view(host_socket, f'round {n}')
            if good and not page and host_socket:
                # Hold briefly so any peripheral Connection Parameter Update (e.g. supervision timeout) settles.
                await asyncio.sleep(2)
                await dongle_view(host_socket, f'round {n} +2s')
        await asyncio.sleep(1)
    check(f'replies in all {rounds} rounds', ok == rounds, f'{ok}/{rounds}')
    if page:
        check(f'control page complete and byte-exact in all {rounds} rounds', pages_ok == rounds,
              f'{pages_ok}/{rounds}')



def page_problem(lines):
    """Why a `page` reply is not the complete control page (web/control.js, gzip, base64), or None when it is.
    The same rule as web/loader.html: the header's counts, then the bytes."""
    if not lines or not lines[0].startswith('page '):
        return 'no page header'
    head = pairs(lines[0])
    b64 = ''.join(l[2:] for l in lines if l.startswith('p '))
    if len(b64) != int(head.get('b64', -1)):
        return f'b64 {len(b64)} of {head.get("b64")}'
    try:
        gz = base64.b64decode(b64, validate=True)
    except ValueError:
        return 'base64 invalid'
    if len(gz) != int(head.get('gzip', -1)):
        return f'gzip {len(gz)} of {head.get("gzip")}'
    try:
        body = gzip.decompress(gz)
    except (OSError, EOFError):
        return 'gzip invalid'
    if body != (ROOT / 'web/control.js').read_bytes():
        return 'not web/control.js'
    return None


async def heap(host_socket, samples=1, interval=0.0):
    """The heap with the link held: connect, subscribe, ping, then read the heap over USB (through the host, which has
    the USB console; tools/ble_app/host.py) while connected, then disconnect. No disk change, no HID input.
    samples > 1 (tools/measure_ble_heap.py): that many readings, interval seconds apart, the link checked with a ping
    after each; one `sample` line per reading and one `measurement:` line over all of them (verify_usb.heap_summary)."""
    device = await find_dongle(20)
    check('dongle advertising (no other central connected)', device is not None)
    readings = []
    start = time.monotonic()
    async with BleakClient(device, timeout=30) as client:
        link = Link(client)
        await client.start_notify(TX, link.on_notify)
        check('ping over the held link', (await link.send('ping', timeout=20)) == ['pong td-usb-tool/0.7'])
        for n in range(samples):
            if n:
                await asyncio.sleep(interval)
            if host_socket:
                lines = await ask_host(host_socket, {'heap': True}, 'Host heap query failed')
            else:
                lines = await asyncio.to_thread(heap_lines)
            check('link still up after the USB query', (await link.send('ping', timeout=20)) == ['pong td-usb-tool/0.7'])
            readings.append(heap_measurement(lines))
            if samples > 1:
                print('sample %d/%d at %.0f s: %s' % (n + 1, samples, time.monotonic() - start, readings[-1][1]),
                      flush=True)
    for f, _ in readings:
        check('measured with Bluetooth connected, encrypted, authenticated and bonded',
              all(f['ble'].get(k) == '1' for k in ('connected', 'encrypted', 'authenticated', 'bonded')), str(f['ble']))
        check('measured with HID idle, nothing sent', f['hid'].get('state') == 'idle' and
              f['counters'].get('nonzero') == '0', str({'hid': f['hid'], 'counters': f['counters']}))
    if samples == 1:
        print('measurement: ' + readings[0][1], flush=True)
    else:
        print('measurement: ' + heap_summary(readings, round(interval * (samples - 1))), flush=True)


async def link_params(host_socket, wait=20):
    """The held link's connection parameters, read from the dongle's `ble tx ... itvl= lat= tmo=` line (main/main.c
    cmd_ble) over USB through the host: connect, subscribe, ping, then poll for up to `wait` s until the central has
    accepted the 6.0 s supervision timeout (tmo=600, in 10 ms units). Read only: no disk change, no HID input."""
    if not host_socket:
        raise RuntimeError('--link needs the host app: run it through tools/make_ble_app.sh')
    device = await find_dongle(20)
    check('dongle advertising (no other central connected)', device is not None)
    async with BleakClient(device, timeout=30) as client:
        link = Link(client)
        await client.start_notify(TX, link.on_notify)
        check('ping over the held link', (await link.send('ping', timeout=20)) == ['pong td-usb-tool/0.7'])
        start = time.monotonic()
        while True:
            lines = await ask_host(host_socket, {'ble': True}, 'Host BLE query failed')
            tx = next((l for l in lines if l.startswith('ble tx ')), '')
            held = next((l for l in lines if l.startswith('ble advertising=')), '')
            params = pairs(tx)
            print(f'link at {time.monotonic() - start:.0f} s: {tx or "no ble tx line"}', flush=True)
            if params.get('tmo') == '600' or time.monotonic() - start >= wait:
                break
            await asyncio.sleep(3)
        check('measured on a held, bonded and encrypted link',
              all(pairs(held).get(k) == '1' for k in ('connected', 'encrypted', 'authenticated', 'bonded')), held)
        check('ping after the parameter check', (await link.send('ping', timeout=20)) == ['pong td-usb-tool/0.7'])
    check('central accepted the 6.0 s supervision timeout (tmo=600)', params.get('tmo') == '600',
          'itvl=%s lat=%s tmo=%s' % (params.get('itvl'), params.get('lat'), params.get('tmo')))
    print('measurement: link itvl=%s lat=%s tmo=%s (itvl in 1.25 ms, tmo in 10 ms)'
          % (params.get('itvl'), params.get('lat'), params.get('tmo')), flush=True)


async def main(cycles, host_socket=None, rounds=0, heap_only=False, samples=1, interval=0.0, page=False, link_only=False):
    discovery_deadline = 30
    if sys.platform == 'darwin':
        from CoreBluetooth import CBManager
        authorization = int(CBManager.authorization())
        names = {0: 'not determined', 1: 'restricted', 2: 'denied', 3: 'allowed'}
        print('macOS Bluetooth authorization: ' + names.get(authorization, str(authorization)), flush=True)
        if authorization in (1, 2):
            raise RuntimeError('Allow TDongle BLE Test under System Settings > Privacy & Security > Bluetooth')
        if authorization == 0:
            # A rebuilt binary does not match a grant recorded for an earlier code signature; macOS asks again
            # when the scanner starts. Give a person time to answer, still bounded.
            discovery_deadline = 120
            print('Waiting up to 120s: allow "TDongle BLE Test" in the macOS Bluetooth prompt', flush=True)
    if rounds:
        await probe(rounds, host_socket, page)
        return
    if heap_only:
        await heap(host_socket, samples, interval)
        return
    if link_only:
        await link_params(host_socket)
        return
    print('scanning for the T-Dongle service...', flush=True)
    try:
        async with asyncio.timeout(discovery_deadline):
            device = await BleakScanner.find_device_by_filter(
                lambda d, adv: SERVICE in [u.lower() for u in adv.service_uuids],
                service_uuids=[SERVICE], timeout=20)
    except TimeoutError as exc:
        raise RuntimeError(f'Bluetooth discovery did not finish within {discovery_deadline}s '
                           '(including macOS authorization)') from exc
    check('dongle advertising (no other central connected)', device is not None)
    async with BleakClient(device, timeout=30) as client:
        print('connected; mtu', client.mtu_size, flush=True)
        link = Link(client)
        await client.start_notify(TX, link.on_notify)
        print('notifications on', flush=True)
        try:
            reply = await link.send('ping', timeout=20)
        except TimeoutError:
            await dongle_view(host_socket, 'ping timed out')
            raise
        check('ping v0.7', reply == ['pong td-usb-tool/0.7'])
        check('USB-only command refused over Bluetooth', (await link.send('info')) == ['error USB only'])
        page = await link.send('page')
        head = pairs(page[0])
        b64 = ''.join(l[2:] for l in page if l.startswith('p '))
        check('page complete', len(b64) == int(head['b64']) and len(base64.b64decode(b64)) == int(head['gzip']))
        check('page is web/control.js', gzip.decompress(base64.b64decode(b64)) == (ROOT / 'web/control.js').read_bytes())
        await dongle_view(host_socket, 'connected')
        for cycle in range(cycles):
            print(f'Cycle {cycle + 1}/{cycles}', flush=True)
            for target in ('demo-b', 'demo-a', 'builtin'):
                await switch(link, target, host_socket)
    print('PASS Bluetooth protocol, page, guards and', cycles, 'eject-then-switch cycles; no TF writes or HID input')


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--cycles', type=int, default=3)
    ap.add_argument('--probe', type=int, default=0, metavar='N',
                    help='only repeat connect/subscribe/ping N times (no disk changes)')
    ap.add_argument('--page', action='store_true',
                    help='with --probe: also fetch the control page on every connection and check it byte for byte')
    ap.add_argument('--heap', action='store_true',
                    help='only measure the heap with the link held (read over USB); no disk changes')
    ap.add_argument('--samples', type=int, default=1, help='with --heap: readings while the link is held (1..20)')
    ap.add_argument('--interval', type=float, default=10.0, help='with --heap: seconds between readings (0..60)')
    ap.add_argument('--link', action='store_true',
                    help='only read the held link\'s supervision timeout and interval (the dongle\'s `ble tx` line, over '
                         'USB through the host) and check tmo=600; no disk changes, no HID input')
    ap.add_argument('--host-socket', type=Path, help=argparse.SUPPRESS)
    args = ap.parse_args()
    if not 1 <= args.cycles <= 10 or not 0 <= args.probe <= 20:
        ap.error('cycles must be 1..10 and probe 0..20')
    if args.page and not args.probe:
        ap.error('--page needs --probe N')
    if args.link and (args.heap or args.probe):
        ap.error('--link is its own measurement: use it alone')
    if not 1 <= args.samples <= 20 or not 0 <= args.interval <= 60:
        ap.error('samples must be 1..20 and interval 0..60')  # bounded inside the launcher's 600 s deadline
    try:
        asyncio.run(main(args.cycles, args.host_socket, args.probe, args.heap, args.samples, args.interval, args.page,
                         link_only=args.link))
    except Exception as exc:  # the log must say what failed, whatever bleak or CoreBluetooth raised
        print(f'FAIL {type(exc).__name__}: {exc}', flush=True)
        sys.exit(1)
