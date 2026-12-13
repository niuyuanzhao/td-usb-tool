#!/usr/bin/env python3
"""An independent FAT12/16 reader for the host tests: read(img) checks a volume image strictly and returns its tree.

Grown from read_fat12 in tests/test_tools_image.py (subdirectories, FAT16, long names with checksums, strict layout
checks) and shares no code with any writer. It checks the boot sector and BPB, takes the FAT type from the cluster
count (Microsoft's rule), requires both FAT copies to be equal, follows every chain (no loops, no cross-links, no
lost clusters), walks the root and every subdirectory ("." and ".." included), assembles VFAT long names (ordinals,
checksum against the short name) and reports labels from the boot sector and the root entry.

    tests/fat_image.py IMAGE   prints the tree
"""
import struct
import sys

SHORT_OK = set(b'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%\'-_@~`!(){}^#& ')


class FatError(ValueError):
    pass


def check(cond, what):
    if not cond:
        raise FatError(what)


def short_display(raw):
    base = raw[:8]
    if base[0] == 0x05:
        base = b'\xe5' + base[1:]
    base, ext = base.decode('latin-1').rstrip(' '), raw[8:11].decode('latin-1').rstrip(' ')
    return base + '.' + ext if ext else base


def lfn_checksum(raw):
    s = 0
    for b in raw:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def read(img):
    img = bytes(img)
    check(len(img) >= 512, 'shorter than a sector')
    check(img[510:512] == b'\x55\xaa', 'no 0x55AA signature')
    check(img[0] == 0xE9 or (img[0] == 0xEB and img[2] == 0x90), 'no jump instruction')
    bps, spc, reserved, nfats, root_entries, total16, media, spf = struct.unpack_from('<HBHBHHBH', img, 11)
    total32 = struct.unpack_from('<I', img, 32)[0]
    check(bps in (512, 1024, 2048, 4096), 'bytes per sector %d' % bps)
    check(spc in (1, 2, 4, 8, 16, 32, 64, 128), 'sectors per cluster %d' % spc)
    check(reserved >= 1 and nfats >= 1 and spf >= 1, 'reserved/FAT count/FAT size')
    check(root_entries and root_entries * 32 % bps == 0, 'root entries %d' % root_entries)
    check((total16 == 0) != (total32 == 0), 'exactly one of the total sector fields')
    check(total16 == 0 or total16 < 65536, 'total16')
    check(total32 == 0 or total32 >= 65536, 'total32 used for a count that fits 16 bits')
    check(media == 0xF0 or media >= 0xF8, 'media byte %#x' % media)
    total = total16 or total32
    check(len(img) >= total * bps, 'image shorter than the volume (%d < %d)' % (len(img), total * bps))
    root_sectors = root_entries * 32 // bps
    fat_at = reserved * bps
    root_at = (reserved + nfats * spf) * bps
    data_sector = reserved + nfats * spf + root_sectors
    check(total > data_sector, 'no data area')
    clusters = (total - data_sector) // spc
    check(clusters < 65525, 'FAT32 (%d clusters) is not read here' % clusters)
    fat_type = 'FAT12' if clusters < 4085 else 'FAT16'
    bits = 12 if fat_type == 'FAT12' else 16
    check(spf * bps * 8 >= (clusters + 2) * bits, 'FAT too small for %d clusters' % clusters)
    fat = img[fat_at:fat_at + spf * bps]
    for k in range(1, nfats):
        check(img[fat_at + k * spf * bps:fat_at + (k + 1) * spf * bps] == fat, 'FAT copy %d differs' % k)
    cluster_size = spc * bps
    data_at = data_sector * bps
    info = {'fat_type': fat_type, 'clusters': clusters, 'cluster_size': cluster_size, 'total_sectors': total,
            'fat_sectors': spf, 'root_entries': root_entries, 'oem': img[3:11], 'files': {}, 'dirs': set(),
            'shorts': {}, 'attrs': {}, 'firsts': {}, 'label_boot': None, 'label_root': None, 'serial': None,
            'linear': True, 'data_offset': data_at}
    if img[38] == 0x29:
        info['serial'] = struct.unpack_from('<I', img, 39)[0]
        info['label_boot'] = img[43:54].decode('ascii').rstrip(' ')
        check(img[54:62] == fat_type.encode().ljust(8), 'file system type %r for %s' % (img[54:62], fat_type))

    def entry(c):
        check(2 <= c < clusters + 2 or c < 2, 'cluster %d outside the FAT' % c)
        if bits == 12:
            v = struct.unpack_from('<H', fat, c * 3 // 2)[0]
            return v >> 4 if c & 1 else v & 0xFFF
        return struct.unpack_from('<H', fat, c * 2)[0]

    eoc = 0xFF8 if bits == 12 else 0xFFF8
    check(entry(0) & 0xFF == media and entry(0) >> 8 == (0xF if bits == 12 else 0xFF), 'FAT entry 0')
    check(entry(1) >= eoc, 'FAT entry 1')
    owner = {}

    def chain(first, who):
        out, c = [], first
        while True:
            check(2 <= c < clusters + 2, '%s: cluster %d out of range' % (who, c))
            check(c not in owner, '%s: cluster %d also used by %s' % (who, c, owner.get(c)))
            owner[c] = who
            out.append(c)
            nxt = entry(c)
            check(nxt not in (0, eoc - 1), '%s: free or bad cluster in chain' % who)  # 0xFF7/0xFFF7: bad
            if nxt >= eoc:
                break
            c = nxt
        if out != list(range(out[0], out[0] + len(out))):
            info['linear'] = False
        return out

    def body(clist):
        return b''.join(img[data_at + (c - 2) * cluster_size:data_at + (c - 1) * cluster_size] for c in clist)

    def walk(raw, path, self_cluster, parent_cluster):
        names_ci, shorts, lfn, lfn_sum, expect = set(), set(), [], None, 0
        entries = [raw[i:i + 32] for i in range(0, len(raw), 32)]
        for i, e in enumerate(entries):
            if e[0] == 0:
                check(not lfn, '%s: long name without its short entry' % path)
                break
            if e[0] == 0xE5:
                check(not lfn, '%s: deleted entry inside a long name' % path)
                continue
            attr = e[11]
            if attr & 0x3F == 0x0F:
                seq = e[0]
                if seq & 0x40:
                    check(not lfn, '%s: long name restarted' % path)
                    expect, lfn_sum = seq & 0x1F, e[13]
                    check(1 <= expect <= 20, '%s: long name ordinal %d' % (path, expect))
                else:
                    check(lfn and seq == expect, '%s: long name ordinal out of order' % path)
                check(e[13] == lfn_sum and e[12] == 0 and e[26:28] == b'\0\0', '%s: long name slot fields' % path)
                lfn.insert(0, e[1:11] + e[14:26] + e[28:32])
                expect -= 1
                continue
            short = e[:11]
            if attr & 0x08:
                check(path == '' and info['label_root'] is None and not lfn, 'label entry outside the root')
                info['label_root'] = short.decode('ascii').rstrip(' ')
                continue
            if short in (b'.          ', b'..         '):
                check(path != '' and attr & 0x10 and not lfn, '%s: dot entry' % path)
                c = struct.unpack_from('<H', e, 26)[0]
                if short[1] == 0x20:
                    check(i == 0 and c == self_cluster, '%s: "." entry' % path)
                else:
                    check(i == 1 and c == parent_cluster, '%s: ".." entry' % path)
                continue
            check(all(b in SHORT_OK for b in short) and short[0] != 0x20, '%s: short name %r' % (path, short))
            check(short not in shorts, '%s: short name %r twice' % (path, short))
            shorts.add(short)
            disp = short_display(short)
            if lfn:
                check(expect == 0 and lfn_checksum(short) == lfn_sum, '%s/%s: long name checksum' % (path, disp))
                units = struct.unpack('<%dH' % (len(lfn) * 13), b''.join(lfn))
                n = units.index(0) if 0 in units else len(units)
                check(all(u == 0xFFFF for u in units[n + 1:]), '%s: long name padding' % path)
                name = struct.pack('<%dH' % n, *units[:n]).decode('utf-16le')
                lfn = []
            else:
                name = disp
            check(name.upper() not in names_ci, '%s: %s twice' % (path, name))
            names_ci.add(name.upper())
            full = path + '/' + name if path else name
            first = struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            info['shorts'][full], info['attrs'][full], info['firsts'][full] = disp, attr, first
            if attr & 0x10:
                check(size == 0 and first >= 2, '%s: directory size/cluster' % full)
                info['dirs'].add(full)
                walk(body(chain(first, full)), full, first, self_cluster)
            else:
                check(attr & 0x18 == 0, '%s: attributes %#x' % (full, attr))
                if size == 0:
                    check(first == 0, '%s: empty file with a cluster' % full)
                    info['files'][full] = b''
                    continue
                clist = chain(first, full)
                check(len(clist) == (size + cluster_size - 1) // cluster_size,
                      '%s: %d clusters for %d bytes' % (full, len(clist), size))
                info['files'][full] = body(clist)[:size]
        check(not lfn, '%s: long name at the end of the directory' % path)

    walk(img[root_at:root_at + root_sectors * bps], '', 0, 0)
    for c in range(2, clusters + 2):
        check(entry(c) == 0 or c in owner, 'cluster %d allocated but not used (lost)' % c)
    return info


def main():
    with open(sys.argv[1], 'rb') as f:
        info = read(f.read())
    print('%s, %d clusters of %d bytes, label %r/%r' % (info['fat_type'], info['clusters'], info['cluster_size'],
                                                      info['label_boot'], info['label_root']))
    for d in sorted(info['dirs']):
        print('%-60s <dir>' % d)
    for p in sorted(info['files']):
        print('%-60s %d (%s)' % (p, len(info['files'][p]), info['shorts'][p]))


if __name__ == '__main__':
    main()
