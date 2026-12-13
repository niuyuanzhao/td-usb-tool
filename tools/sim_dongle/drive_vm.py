#!/usr/bin/env python3
"""Drive one emulated boot through QEMU's monitor: press Enter at the boot menu (several times, early on, so the
default entry starts whatever the menu's timeout), take a screenshot now and then (PNG), quit at the end: --settle
seconds after the simulator logged the OS taking the device over (--watch), or after --seconds at most.

--grub-append TEXT types boot parameters instead, as a person at the target would: at --grub-at seconds (the
menu has no timeout) it moves --grub-entry entries down the menu, opens that entry in GRUB's editor ('e'), goes
--grub-line lines down to the kernel line (GRUB 2.12 shows `setparams '<title>'` and an empty line before the
entry's body, so Debian's `linux` line is 3 down), appends TEXT at its end and boots it (F10); no Enter is
pressed. --serial FILE --marker TEXT ends the run 5 s after TEXT appears there.

--hid-control SOCK --hid AT:COMMAND (repeatable) types with the software dongle's own keyboard instead: at AT seconds
it sends COMMAND (`run FILE`, `stop`, `status`, `hogp_map ...`, `hogp_auth ...`, `hogp_rx ...`, `hogp_disc ...`,
`hogp_arm`, or the harness helpers `hogp_key SLOT RID KEYNAME` / `hogp_type SLOT RID TEXT` which send press+release
8-byte GATT 0x2A4D keyboard payloads over `hogp_rx` paced by HID poll periods) on the simulator's operator channel,
and logs each reply to hid-control.log in --screens; `shot` takes a screenshot. No QEMU key is pressed unless
--grub-append or --grub-up is also passed."""
import argparse
import os
import socket
import struct
import time
import zlib

# QEMU sendkey names for the printable ASCII characters that are not a letter or a digit (US layout).
KEYS = {' ': 'spc', '-': 'minus', '=': 'equal', '/': 'slash', '.': 'dot', ',': 'comma', ';': 'semicolon',
        "'": 'apostrophe', '\\': 'backslash', '[': 'bracket_left', ']': 'bracket_right', '`': 'grave_accent',
        ':': 'shift-semicolon', '_': 'shift-minus', '+': 'shift-equal', '?': 'shift-slash', '>': 'shift-dot',
        '<': 'shift-comma', '"': 'shift-apostrophe', '|': 'shift-backslash', '{': 'shift-bracket_left',
        '}': 'shift-bracket_right', '~': 'shift-grave_accent', '!': 'shift-1', '@': 'shift-2', '#': 'shift-3',
        '$': 'shift-4', '%': 'shift-5', '^': 'shift-6', '&': 'shift-7', '*': 'shift-8', '(': 'shift-9',
        ')': 'shift-0'}

# HID Usage Page 0x07 keyboard table (US layout, matching components/td_hid/td_hid.c) for hogp_key / hogp_type helpers.
HID_SHIFT = 0x02
HID_ASCII = {
    ' ': (0x2C, 0), '!': (0x1E, HID_SHIFT), '"': (0x34, HID_SHIFT), '#': (0x20, HID_SHIFT), '$': (0x21, HID_SHIFT),
    '%': (0x22, HID_SHIFT), '&': (0x24, HID_SHIFT), "'": (0x34, 0), '(': (0x26, HID_SHIFT), ')': (0x27, HID_SHIFT),
    '*': (0x25, HID_SHIFT), '+': (0x2E, HID_SHIFT), ',': (0x36, 0), '-': (0x2D, 0), '.': (0x37, 0), '/': (0x38, 0),
    '0': (0x27, 0), '1': (0x1E, 0), '2': (0x1F, 0), '3': (0x20, 0), '4': (0x21, 0), '5': (0x22, 0), '6': (0x23, 0),
    '7': (0x24, 0), '8': (0x25, 0), '9': (0x26, 0), ':': (0x33, HID_SHIFT), ';': (0x33, 0), '<': (0x36, HID_SHIFT),
    '=': (0x2E, 0), '>': (0x37, HID_SHIFT), '?': (0x38, HID_SHIFT), '@': (0x1F, HID_SHIFT), '[': (0x2F, 0),
    '\\': (0x31, 0), ']': (0x30, 0), '^': (0x23, HID_SHIFT), '_': (0x2D, HID_SHIFT), '`': (0x35, 0),
    '{': (0x2F, HID_SHIFT), '|': (0x31, HID_SHIFT), '}': (0x30, HID_SHIFT), '~': (0x35, HID_SHIFT),
}
for _i in range(26):
    HID_ASCII[chr(ord('a') + _i)] = (0x04 + _i, 0)
    HID_ASCII[chr(ord('A') + _i)] = (0x04 + _i, HID_SHIFT)

HID_KEYS = {
    'ENTER': 0x28, 'ESC': 0x29, 'BACKSPACE': 0x2A, 'TAB': 0x2B, 'SPACE': 0x2C,
    'F1': 0x3A, 'F2': 0x3B, 'F3': 0x3C, 'F4': 0x3D, 'F5': 0x3E, 'F6': 0x3F,
    'F7': 0x40, 'F8': 0x41, 'F9': 0x42, 'F10': 0x43, 'F11': 0x44, 'F12': 0x45,
    'INSERT': 0x49, 'HOME': 0x4A, 'PAGEUP': 0x4B, 'DELETE': 0x4C, 'END': 0x4D, 'PAGEDOWN': 0x4E,
    'RIGHT': 0x4F, 'LEFT': 0x50, 'DOWN': 0x51, 'UP': 0x52,
}


def hogp_kbd_payload(mods, usage):
    """Standard 8-byte GATT 0x2A4D keyboard input payload (no Report ID prefix)."""
    return '%02x00%02x0000000000' % (mods & 0xFF, usage & 0xFF)


def keys_for(text):
    """sendkey names that type text on a US keyboard."""
    out = []
    for ch in text:
        if ('a' <= ch <= 'z') or ('0' <= ch <= '9'):
            out.append(ch)
        elif 'A' <= ch <= 'Z':
            out.append('shift-' + ch.lower())
        elif ch in KEYS:
            out.append(KEYS[ch])
        else:
            raise ValueError('cannot type %r' % ch)
    return out


def png(ppm_path, png_path):
    """Convert QEMU's binary PPM screendump to PNG without any image library."""
    with open(ppm_path, 'rb') as f:
        data = f.read()
    parts, pos = [], 0
    while len(parts) < 4:  # magic, width, height, maxval (comments are not written by QEMU)
        while data[pos:pos + 1].isspace():
            pos += 1
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        parts.append(data[pos:end])
        pos = end
    pos += 1
    w, h = int(parts[1]), int(parts[2])
    rows = b''.join(b'\x00' + data[pos + y * w * 3:pos + (y + 1) * w * 3] for y in range(h))

    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body) & 0xffffffff)
    with open(png_path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(rows, 6)) + chunk(b'IEND', b''))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--monitor', required=True)
    ap.add_argument('--seconds', type=float, default=240)
    ap.add_argument('--screens', required=True)
    ap.add_argument('--watch', help="the simulator's log; a 'handoff:' line ends the run --settle s later")
    ap.add_argument('--settle', type=float, default=25)
    ap.add_argument('--grub-append', help='boot parameters typed into the default GRUB entry')
    ap.add_argument('--grub-at', type=float, default=20)
    ap.add_argument('--grub-entry', type=int, default=0, help='menu entries below the default one')
    ap.add_argument('--grub-up', type=int, default=0,
                    help='without --grub-append: boot the entry this many above the default one, unedited (e.g. '
                         'AlmaLinux, whose default entry checks the whole medium first)')
    ap.add_argument('--grub-line', type=int, default=3, help="lines from the editor's first line to the kernel line")
    ap.add_argument('--serial', help="the guest's serial log")
    ap.add_argument('--marker', help='ends the run 5 s after this text appears in --serial')
    ap.add_argument('--hid-control', help="the simulator's operator channel (sim_dongle --hid-control)")
    ap.add_argument('--hid', action='append', default=[], metavar='AT:COMMAND',
                    help='send COMMAND on --hid-control at AT seconds (repeatable; AT may be "+SEC" for seconds after '
                         'handoff; `shot` takes a screenshot; `hogp_key`/`hogp_type` send GATT 0x2A4D keyboard frames)')
    args = ap.parse_args()
    typed = keys_for(args.grub_append) if args.grub_append else None
    picking = args.grub_up > 0 and typed is None
    plan = []
    after_handoff = []
    for i, h in enumerate(args.hid):
        at_s, command = h.split(':', 1)
        if at_s.startswith('+'):
            after_handoff.append((float(at_s[1:]), i, command))
        else:
            plan.append((float(at_s), i, command))
    plan.sort()
    after_handoff.sort()
    hid_log = open(os.path.join(args.screens, 'hid-control.log'), 'a') if (plan or after_handoff) else None

    def hid(command):
        """One command on the operator channel and its reply line."""
        try:
            with socket.socket(socket.AF_UNIX) as c:
                c.settimeout(5)
                c.connect(args.hid_control)
                c.sendall(command.encode() + b'\n')
                reply = b''
                while not reply.endswith(b'\n'):
                    part = c.recv(4096)
                    if not part:
                        break
                    reply += part
        except OSError as e:
            reply = ('no reply: %s\n' % e).encode()
        text = reply.decode(errors='replace')
        hid_log.write('%.1f %s -> %s' % (time.monotonic() - start, command, text))
        hid_log.flush()
        return text

    def hogp_press_release(slot, rid, mods, usage, pace=0.025):
        """Send one press + one release GATT 0x2A4D keyboard payload via hogp_rx, pacing above the 10 ms HID interval."""
        hid('hogp_rx %s %s %s' % (slot, rid, hogp_kbd_payload(mods, usage)))
        time.sleep(pace)
        hid('hogp_rx %s %s 0000000000000000' % (slot, rid))
        time.sleep(pace)

    def hid_exec(command):
        """Execute one --hid entry: raw sim_dongle command, `shot`, or a `hogp_key` / `hogp_type` helper."""
        if command == 'shot':
            shot('hid-%03d' % int(time.monotonic() - start))
        elif command.startswith('hogp_key '):
            parts = command.split()
            slot, rid, name = parts[1], parts[2], parts[3].upper()
            count = int(parts[4]) if len(parts) > 4 else 1
            if name in HID_KEYS:
                mods, usage = 0, HID_KEYS[name]
            elif len(parts[3]) == 1 and parts[3] in HID_ASCII:
                usage, mods = HID_ASCII[parts[3]]
            else:
                raise ValueError('unknown hogp_key %r' % name)
            for _ in range(count):
                hogp_press_release(slot, rid, mods, usage)
        elif command.startswith('hogp_type '):
            _, slot, rid, text = command.split(' ', 3)
            for ch in text:
                if ch not in HID_ASCII:
                    raise ValueError('cannot hogp_type %r' % ch)
                usage, mods = HID_ASCII[ch]
                hogp_press_release(slot, rid, mods, usage)
        else:
            hid(command)
    s = None
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX)
            s.connect(args.monitor)
            break
        except OSError:
            time.sleep(0.1)
    s.settimeout(1)

    def cmd(text):
        s.sendall(text.encode() + b'\n')
        try:
            s.recv(65536)
        except socket.timeout:
            pass
    def shot(name):
        ppm = os.path.join(args.screens, 'screen-%s.ppm' % name)
        cmd('screendump ' + ppm)
        time.sleep(0.3)
        if os.path.exists(ppm):
            png(ppm, ppm[:-4] + '.png')
            os.remove(ppm)
    start = time.monotonic()
    enters = [] if typed or picking or plan else [8 + 4 * k for k in range(14)]  # 8 s .. 60 s
    shots = list(range(20, int(args.seconds), 20))
    stop_at = args.seconds
    handoff_t = None
    marked = False
    while time.monotonic() - start < stop_at:
        t = time.monotonic() - start
        if args.watch and handoff_t is None and os.path.exists(args.watch):
            with open(args.watch, errors='replace') as f:
                if 'handoff:' in f.read():
                    handoff_t = t
                    for off, idx, command in after_handoff:
                        plan.append((handoff_t + off, idx, command))
                    plan.sort()
                    after_handoff.clear()
                    stop_at = min(args.seconds, t + args.settle)
                    shots = [x for x in shots if x < stop_at] + [int(stop_at) - 2]
        if args.marker and args.serial and not marked and os.path.exists(args.serial):
            with open(args.serial, 'rb') as f:
                if args.marker.encode() in f.read():
                    marked = True
                    stop_at = min(stop_at, t + 5)
                    shots = [x for x in shots if x < stop_at] + [int(stop_at) - 1]
        if typed is not None and t >= args.grub_at:
            for _ in range(args.grub_entry):
                cmd('sendkey down')
                time.sleep(0.2)
            shot('grub-menu')
            cmd('sendkey e')
            time.sleep(1.0)
            for k in ['down'] * args.grub_line + ['end'] + typed:
                cmd('sendkey ' + k)
                time.sleep(0.05)
            time.sleep(0.5)
            shot('grub-edit')
            cmd('sendkey f10')
            typed = None
        if picking and t >= args.grub_at:
            for _ in range(args.grub_up):
                cmd('sendkey up')
                time.sleep(0.2)
            shot('grub-menu')
            cmd('sendkey ret')
            picking = False
        while plan and t >= plan[0][0]:
            command = plan.pop(0)[2]
            hid_exec(command)
            t = time.monotonic() - start
        if enters and t >= enters[0]:
            enters.pop(0)
            cmd('sendkey ret')
        if shots and t >= shots[0]:
            shot('%03d' % shots.pop(0))
        time.sleep(0.2)
    cmd('quit')


if __name__ == '__main__':
    main()
