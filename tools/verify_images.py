#!/usr/bin/env python3
"""Device regression for streamed card images (v0.4). Needs the demo packages on the card and an unlocked Mac.

By default nothing is written to the TF card and no real HID input is sent. It streams the legacy demo packages
straight off the card (`mount profile:<id>`), checks every file byte for byte, read-only enforcement, that `rw`
cannot make a profile writable, the host-mounted gate, a missing image (previous media kept), and `umount`
back to the built-in disk. A switch to the same device on LUN 0 (another image for the card image disk, another disc
for the drive) is a medium change on LUN 0 alone: the Mac ejects only that disk, the tools disk it also has mounted
stays mounted, USB is not enumerated again, and macOS mounts the new medium by itself; a switch that re-enumerates
while the tools disk is still mounted is refused naming every disk. Optional, named explicitly:
  --iso <id>       also mount that .iso as a CD-ROM and read every file on it;
  --rw-image <id>  opt-in write test inside that one image file: write a file, remount read-only, read it back,
                   then remove it again. Nothing outside that image's own sectors can be reached.
"""
import argparse
import errno
import hashlib
import os
import subprocess
import time
from pathlib import Path

from verify_usb import PRODUCTS, ask, check_hid_gate, dongle_disk_rows, pairs, plist  # noqa: F401 (pairs: for importers)
from verify_usb import check as check_text
from verify_profiles import verify_files


def check(name, good, detail=''):
    """verify_usb.check prints detail as text; reply lists and parsed status dicts are shown as such."""
    check_text(name, good, detail if isinstance(detail, str) else repr(detail))


def media(product):
    """The dongle's whole-media disk for product. A CD is split by macOS's CD partition scheme into its tracks
    and the volume mounts on the data track, so MountPoint/FilesystemType come from a mounted partition then
    (Volume names that partition); WritableMedia stays the whole medium's."""
    rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    found = []
    for row in dongle_disk_rows(rows):
        info = plist('diskutil', 'info', '-plist', row['DeviceIdentifier'])
        if info.get('MediaName') == product and info.get('BusProtocol') == 'USB' and not info.get('Internal', True):
            whole = row['DeviceIdentifier']
            info['Volume'] = whole
            if not info.get('MountPoint'):
                # CD track partitions are listed in AllDisks (disk5s0), not in the row's Partitions.
                for part in [p for p in rows.get('AllDisks', []) if p.startswith(whole + 's')]:
                    sub = plist('diskutil', 'info', '-plist', part)
                    if sub.get('MountPoint'):
                        info.update(MountPoint=sub.get('MountPoint'), FilesystemType=sub.get('FilesystemType'),
                                    VolumeName=sub.get('VolumeName'), Volume=part, Content=sub.get('Content'))
                        break
            found.append(info)
    if len(found) > 1:
        raise RuntimeError('Ambiguous media ' + product + '; refusing disk operations')
    return found[0] if found else None


def wait_media(product, seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        item = media(product)
        if item and item.get('MountPoint'):
            return item
        time.sleep(.3)
    raise RuntimeError(product + ' did not mount; keep macOS unlocked')


EJECT_SECONDS = 30  # the firmware reports ejected=1 only once every LUN is ejected; a disc (CD tracks) is the slowest


def dongle_inventory():
    """What macOS lists among the disks small enough to be the dongle's, for a failure message: identifier, MediaName,
    bus, the Internal flag and the mount point (media() matches on the first three; no serial number is shown)."""
    rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    seen = []
    for row in dongle_disk_rows(rows):
        info = plist('diskutil', 'info', '-plist', row['DeviceIdentifier'])
        seen.append('%s %r bus=%s internal=%s mount=%s' % (row['DeviceIdentifier'], info.get('MediaName'),
                    info.get('BusProtocol'), info.get('Internal'), info.get('MountPoint') or '-'))
    return seen


def eject_all():
    """Eject the dongle's media (only this dongle's product names), mounted or not: a disc macOS could not
    mount still counts as held by the host until it is ejected. After a switch the dongle attaches again and macOS
    lists its disks one by one, so every pass lists them anew and ejects what it finds, until the dongle reports
    every LUN ejected (ejected=1) or EJECT_SECONDS pass."""
    end = time.monotonic() + EJECT_SECONDS
    while True:
        for product in PRODUCTS:
            item = media(product)
            if item:
                try:
                    subprocess.run(['diskutil', 'eject', item['DeviceIdentifier']], check=True, capture_output=True,
                                   text=True, timeout=30)
                except subprocess.CalledProcessError as e:
                    # diskutil names the process that dissented (loginwindow while the screen is locked, a Finder
                    # window, Spotlight): say who, never force (docs/usage.md, no switch while the host holds a disk).
                    said = ' '.join((e.stderr or e.stdout or '').split())
                    raise RuntimeError('diskutil eject %s (%s) refused: %s' % (item['DeviceIdentifier'], product,
                                                                              said)) from None
                time.sleep(.3)
        lines = ask('status')
        if any('ejected=1' in line for line in lines) or time.monotonic() >= end:
            break
        time.sleep(1)
    good = any('ejected=1' in line for line in lines)
    detail = [line for line in lines if line.startswith(('status ', 'lun '))]
    if not good:
        detail.append('macOS lists: ' + ('; '.join(dongle_inventory()) or 'no small external disk'))
    check('host eject visible', good, detail)


def wait_idle(seconds=30):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        lines = ask('profile')
        if any(' busy=0 ' in line + ' ' for line in lines if line.startswith('profile active=')):
            return lines
        time.sleep(.3)
    raise RuntimeError('worker still busy after %ds' % seconds)


def listing(command, pages=256, ask=ask):
    """Every entry of a paged card listing, `answers` or `scripts` (16 per page, main/main.c): the pairs of each
    `<command> id=` line, in order. Each page must say result=ESP_OK; the next page starts after the name its
    `<command> next=` line gives, and a page with more=0 is the last. ask: the sender (verify_hid passes its guarded
    one)."""
    entries, after = [], ''
    for _ in range(pages):
        lines = ask(command + (' after=' + after if after else ''), timeout=25)
        head = pairs(next((l for l in lines if l.startswith(command + ' result=')), ''))
        if head.get('result') != 'ESP_OK':
            check(command + ' listed', False, [l for l in lines if not l.startswith('#done ')])
        entries += [pairs(l) for l in lines if l.startswith(command + ' id=')]
        after = next((l[len(command + ' next='):] for l in lines if l.startswith(command + ' next=')), '')
        if head.get('more') != '1' or not after:
            return entries
    raise RuntimeError('%s: more than %d pages' % (command, pages))


def lun0():
    status = ask('status')
    line = next((l for l in status if l.startswith('lun 0 ')), '')
    heap = next((l for l in status if l.startswith('heap ')), '')
    return pairs(line), heap


def result(lines):
    head = pairs(next(l for l in lines if l.startswith('profile active=')))
    detail = next((l for l in lines if l.startswith('profile detail=')), 'profile detail=')[len('profile detail='):]
    return head.get('result', ''), detail


def mount(target, rw=False):
    """Queue a mount and return the worker's (result, detail). A switch disconnects CDC before the reply can
    arrive, so an empty reply is normal; only an immediate refusal comes back as `mount ESP_ERR_...`."""
    words = 'mount ' + target + (' rw' if rw else '')
    lines = ask(words, disconnect=True)
    refused = next((l for l in lines if l.startswith('mount ') and l != 'mount ESP_OK'), None)
    if refused:
        return refused[len('mount '):], 'refused at once'
    return result(wait_idle())


def stream_profile(name, rw=False):
    eject_all()
    err, detail = mount('profile:' + name, rw=rw)
    check('mounted profile:' + name, err == 'ESP_OK' and 'mounted disk ro' in detail, detail)
    item = wait_media('Card image disk')
    l, heap = lun0()
    check('lun 0 streams profile:' + name, l.get('id') == 'profile:' + name and l.get('type') == 'image' and
          l.get('rw') == '0', l)
    print('  ', heap, flush=True)
    verify_files(item, name)  # capacity, every byte, read-only media, write refused (EROFS)
    return item


def read_tree(root):
    digests = {}
    for path in sorted(Path(root).rglob('*')):
        if path.is_file():
            digests[str(path.relative_to(root))] = hashlib.sha256(path.read_bytes()).hexdigest()
    return digests


CD80_BLOCKS = 359849  # an 80-minute CD; larger optical images become DVD-ROMs (td_disc.h)


def check_iso(image):
    eject_all()
    listed = next((pairs(l) for l in ask('images') if l.startswith('image id=' + image + ' ')), {})
    medium = 'cd-rom' if int(listed.get('bytes', '0')) // 2048 <= CD80_BLOCKS else 'dvd-rom'
    err, detail = mount(image)
    check('mounted ' + image + ' as ' + medium, err == 'ESP_OK' and 'mounted %s ro' % medium in detail, detail)
    l, heap = lun0()
    check('lun 0 is the optical drive', l.get('type') == 'cdrom' and l.get('block') == '2048' and l.get('rw') == '0', l)
    print('  ', heap, flush=True)
    item = wait_media('Virtual DVD-ROM', 30)  # a disc the computer cannot read is a fault of the emulated drive
    print('   %s on %s: %s %s (%s)' % (medium, item.get('Volume'), item.get('FilesystemType'), item.get('VolumeName'),
                                     item.get('Content')), flush=True)
    check('disc mounted as ISO9660', item.get('FilesystemType') == 'cd9660', item.get('FilesystemType'))
    check('disc read-only', item.get('WritableMedia') is False)
    files = read_tree(item['MountPoint'])
    check('CD has files', bool(files), files)
    for name, digest in files.items():
        print('   %s %s' % (digest, name), flush=True)
    if image == 'td-sample.iso':  # the provisioned sample: every file must match its generator byte for byte
        import make_samples
        want = {n: hashlib.sha256(d).hexdigest() for n, d in make_samples.cd_files().items()}
        check('sample CD matches tools/make_samples.py', {n.upper(): d for n, d in files.items()} == want, files)
    try:
        with (Path(item['MountPoint']) / 'TD_WRITE_TEST.TXT').open('xb') as out:
            out.write(b'x')
    except OSError as e:
        check('CD write refused', e.errno in (errno.EROFS, errno.EPERM, errno.EACCES))
    else:
        raise RuntimeError('Unexpected writable CD-ROM')
    check_tray(image, files)
    eject_all()


def drive_state():
    status = ask('status')
    return (pairs(next((l for l in status if l.startswith('lun 0 ')), '')),
            pairs(next((l for l in status if l.startswith('status ')), '')))


def tools_disk():
    """The tools disk as macOS has it mounted (its files and their hashes), or None when the dongle does not show it."""
    if not any(l.startswith('lun ') and ' id=tools ' in l + ' ' for l in ask('status')):
        return None
    item = wait_media('T-Dongle tools')
    return {'MountPoint': item['MountPoint'], 'files': read_tree(item['MountPoint'])}


def check_tools_kept(before, what):
    """A medium change on LUN 0 leaves the tools disk mounted where it was, every file readable as before."""
    if before is None:
        return
    item = media('T-Dongle tools') or {}
    check('tools disk still mounted after ' + what, item.get('MountPoint') == before['MountPoint'] and
          read_tree(item['MountPoint']) == before['files'], item.get('MountPoint'))


def wait_lun0_ejected(seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        lun = drive_state()[0]
        if lun.get('ejected') == '1' or lun.get('tray') == 'open':
            return lun
        time.sleep(.3)
    raise RuntimeError('the dongle did not see LUN 0 ejected')


def check_medium_change():
    """Another image for the card image disk is a medium change on LUN 0 alone. Refused naming LUN 0 alone while the Mac
    holds it; after the Mac ejects that one disk (the tools disk stays mounted), a switch to another device is refused
    naming every disk, and the image switch goes ahead without USB re-enumeration; macOS mounts the new image by itself
    and the tools disk is untouched."""
    eject_all()
    lines = ask('reinsert', disconnect=True)  # one re-enumeration: macOS mounts every disk again
    check('reinsert not refused', not any(l.startswith('reinsert ESP_ERR') for l in lines), lines)
    item = wait_media('Card image disk')
    tools = tools_disk()
    sessions = drive_state()[1].get('sessions')
    current = lun0()[0].get('id')
    other = 'profile:demo-b' if current != 'profile:demo-b' else 'profile:demo-a'
    err, detail = mount(other)
    check('LUN 0 mounted: refused, naming LUN 0 alone', err == 'ESP_ERR_INVALID_STATE' and
          'eject it on the computer first' in detail and 'every disk' not in detail, detail)
    subprocess.run(['diskutil', 'eject', item['DeviceIdentifier']], check=True, capture_output=True, timeout=30)
    lun = wait_lun0_ejected()
    whole = next(l for l in ask('status') if l.startswith('status '))
    check('the Mac ejected LUN 0 alone (the tools disk still mounted)', lun.get('ejected') == '1' and
          (tools is None or ' ejected=0 ' in whole + ' '), (lun, whole))
    if tools:
        lines = ask('umount', disconnect=True)
        err, detail = result(wait_idle())
        check('umount (another device) with the tools disk mounted: refused, naming every disk',
              err == 'ESP_ERR_INVALID_STATE' and 'eject every disk' in detail, detail)
    err, detail = mount(other)
    check('medium change: ' + other + ' into the card image disk', err == 'ESP_OK' and 'medium changed' in detail, detail)
    status = drive_state()[1]
    check('no USB re-enumeration for the medium change', status.get('sessions') == sessions, status)
    new = wait_media('Card image disk', 30)
    check('macOS mounted the new image by itself', lun0()[0].get('id') == other)
    verify_files(new, other[len('profile:'):])
    check_tools_kept(tools, 'the medium change')


def check_tray(image, files):
    """The drive's tray: a disc the computer holds is never taken (the dongle's eject only asks); after the
    computer ejects it the tray is open, a disc goes in and the tray closes, all without USB re-enumeration,
    and the computer mounts the new disc by itself; the tools disk it also has mounted stays mounted."""
    tools = tools_disk()
    lun, status = drive_state()
    sessions = status.get('sessions')
    check('tray closed and locked while mounted', lun.get('tray') == 'closed' and lun.get('locked') == '1', lun)
    reply = [l for l in ask('eject') if l.startswith('eject ')]
    check('dongle eject only asks while the computer holds the disc',
          reply and reply[0].startswith('eject ESP_ERR_INVALID_STATE') and drive_state()[0].get('tray') == 'closed',
          reply)
    item = media('Virtual DVD-ROM')
    subprocess.run(['diskutil', 'eject', item['DeviceIdentifier']], check=True, capture_output=True, timeout=30)
    time.sleep(.5)
    lun, status = drive_state()
    check('computer eject opens the tray, USB stays connected',
          lun.get('tray') == 'open' and lun.get('locked') == '0' and status.get('sessions') == sessions, (lun, status))
    err, detail = mount(image)
    check('disc changed in the open tray', err == 'ESP_OK' and 'disc changed in the tray' in detail, detail)
    lun, status = drive_state()
    check('tray closed, no re-enumeration', lun.get('tray') == 'closed' and status.get('sessions') == sessions,
          (lun, status))
    item = wait_media('Virtual DVD-ROM', 30)
    check('computer mounted the new disc by itself', read_tree(item['MountPoint']) == files)
    check_tools_kept(tools, 'the disc change')


def check_rw(image):
    probe = os.urandom(65536)
    eject_all()
    err, detail = mount(image, rw=True)
    check('mounted ' + image + ' rw', err == 'ESP_OK' and 'mounted disk rw' in detail, detail)
    item = wait_media('Card image disk')
    check('writable media', item.get('WritableMedia') is True, item.get('WritableMedia'))
    target = Path(item['MountPoint']) / 'TDPROBE.BIN'
    with target.open('xb') as out:
        out.write(probe)
        out.flush()
        os.fsync(out.fileno())
    eject_all()  # macOS flushes the volume before it lets go
    err, detail = mount(image)
    check('remounted ' + image + ' read-only', err == 'ESP_OK' and 'mounted disk ro' in detail, detail)
    item = wait_media('Card image disk')
    back = (Path(item['MountPoint']) / 'TDPROBE.BIN').read_bytes()
    check('write survived remount', back == probe, hashlib.sha256(back).hexdigest())
    eject_all()
    mount(image, rw=True)
    item = wait_media('Card image disk')
    (Path(item['MountPoint']) / 'TDPROBE.BIN').unlink()
    eject_all()
    print('   probe file removed again', flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cycles', type=int, default=3)
    ap.add_argument('--iso', help='also check this .iso image id')
    ap.add_argument('--rw-image', help='opt-in write test inside this .img (writes to the card)')
    args = ap.parse_args()
    check('v0.7 console', any(line == 'pong td-usb-tool/0.7' for line in ask('ping')))
    ask('scan')
    wait_idle()
    images = ask('images')
    check('profile packages listed as images', any(l.startswith('image id=profile:demo-a ') for l in images) and
          any(l.startswith('image id=profile:demo-b ') for l in images), images)
    for cycle in range(args.cycles):
        print('Cycle %d/%d' % (cycle + 1, args.cycles), flush=True)
        for name in ('demo-a', 'demo-b'):
            stream_profile(name)

    print('Medium change on LUN 0 alone', flush=True)
    check_medium_change()

    print('Guards', flush=True)
    stream_profile('demo-a', rw=True)  # rw requested, but a profile image never becomes writable
    before = media('Card image disk')
    err, detail = mount('profile:demo-b')  # host still has the disk mounted: never switched
    check('mounted gate refuses', err == 'ESP_ERR_INVALID_STATE' and 'eject it on the computer' in detail, detail)
    check('disk unchanged under gate', lun0()[0].get('id') == 'profile:demo-a' and
          (media('Card image disk') or {}).get('MountPoint') == before.get('MountPoint'))
    eject_all()
    err, detail = mount('missing.img')
    check('missing image refused', err == 'ESP_ERR_NOT_FOUND', detail)
    check('previous media kept', lun0()[0].get('id') == 'profile:demo-a')
    lines = ask('reinsert', disconnect=True)  # reinsert re-enumerates: the reply is usually cut off
    check('reinsert not refused', not any(l.startswith('reinsert ESP_ERR') for l in lines), lines)
    wait_media('Card image disk')
    check('same image back after reinsert', lun0()[0].get('id') == 'profile:demo-a')

    if args.iso:
        print('CD-ROM ' + args.iso, flush=True)
        check_iso(args.iso)
    if args.rw_image:
        print('Writable image ' + args.rw_image, flush=True)
        check_rw(args.rw_image)

    print('Back to built-in', flush=True)
    eject_all()
    lines = ask('umount', disconnect=True)
    check('umount not refused', not any(l.startswith('umount ESP_ERR') for l in lines), lines)
    err, detail = result(wait_idle())
    check('built-in published', err == 'ESP_OK', detail)
    item = wait_media('Readonly profile')
    check('built-in disk', item.get('Size') == 65536 and lun0()[0].get('id') == 'builtin', item.get('Size'))
    check_hid_gate()
    status = ask('status')
    print('Final:', next(l for l in status if l.startswith('luns ')), '|',
          next(l for l in status if l.startswith('heap ')), flush=True)
    print('PASS streamed card images%s%s; %s' % (
        ' + CD-ROM' if args.iso else '', ' + writable image' if args.rw_image else '',
        'TF written only inside ' + args.rw_image if args.rw_image else 'no TF writes'))


if __name__ == '__main__':
    main()
