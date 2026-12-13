#!/usr/bin/env python3
"""Generate disposable FAT32/exFAT byte fixtures, never access any device."""
import hashlib
import json
import pathlib
import struct
import sys
import uuid
import zlib

SECTOR = 512


def u16(buf, off, value):
    struct.pack_into('<H', buf, off, value)


def u32(buf, off, value):
    struct.pack_into('<I', buf, off, value)


def u64(buf, off, value):
    struct.pack_into('<Q', buf, off, value)


class Node:
    def __init__(self, name, data=None, children=None):
        self.name = name
        self.data = data
        self.children = children
        self.clusters = []


def tree():
    nodes = []
    for i in reversed(range(18)):
        image = bytes(range(256)) * (256 if not i % 2 else 512)
        manifest = dict(version=1, id=f'p{i:02}', name=f'Profile {i}',
                        image='config.img', size=len(image),
                        sha256=hashlib.sha256(image).hexdigest())
        if i == 2:
            manifest['sha256'] = '0' * 64
        nodes.append(Node(f'p{i:02}', children=[
            Node('profile.json', json.dumps(manifest).encode()),
            Node('config.img', image)]))
    for name in ['builtin', 'badjson', 'badhash', 'badsize', 'badid']:
        image = bytes(65536)
        manifest = dict(version=1, id=name, name='Invalid', image='config.img',
                        size=len(image), sha256=hashlib.sha256(image).hexdigest())
        if name == 'badhash':
            manifest['sha256'] = 'A' * 64
        if name == 'badsize':
            manifest['size'] = 131072
        if name == 'badid':
            manifest['id'] = '../evil'
        data = (b'{"version":1,"version":1}' if name == 'badjson'
                else json.dumps(manifest).encode())
        nodes.append(Node(name, children=[Node('profile.json', data),
                                          Node('config.img', image)]))
    iso_data = bytes((k * 7 + 3) & 0xff for k in range(2048 * 4))
    rw_img = bytes((k * 13 + 9) & 0xff for k in range(512 * 12))
    ro_img = bytes((k * 5 + 1) & 0xff for k in range(512 * 8))
    images = [
        Node('boot.iso', iso_data),
        Node('boot.json', b'{"disc":"dvd"}'),
        Node('._boot.iso', b'appledouble'),
        Node('scratch.img', rw_img),
        Node('locked.img', ro_img),
        Node('locked.json', b'{"name":"Locked Disk","readonly":true,"disc":"cd"}'),
        Node('badalign.iso', b'x' * 1024),
        Node('my disc.iso', bytes(2048)),            # a space: ids are filenames
        Node('too-long-' * 5 + '.img', bytes(512)),  # 49 characters: listed as invalid
        # 43-char stem + ".img" = 47 chars (max valid id < TD_IMAGE_ID_MAX=48); sidecar must apply
        Node('z' + '0123456789' * 4 + 'ab.img', ro_img),
        Node('z' + '0123456789' * 4 + 'ab.json', b'{"name":"Long Stem RO","readonly":true}'),
    ]
    # More images than one listed page holds, written in reverse so the directory order is not the id order.
    images += [Node(f'pg{i:02}.img', bytes([i]) * 512) for i in reversed(range(40))]
    scripts = [
        Node('demo.ds', b'DELAY 50\nSTRING hello\n'),
        Node('.hidden.ds', b'ignored\n'),
        Node('bad name.ds', b'a space breaks the name rules\n'),
        Node('notes.txt', b'not a script\n'),                    # another suffix: td_store_list_files skips it
        Node('old.ds', children=[Node('x.ds', b'REM\n')]),      # a directory, whatever its name
    ]
    # An answer set: read_at ranges over a multi-cluster file, a nested directory, a hidden AppleDouble file.
    answers = [Node('demo', children=[
        Node('answer.json', b'{"name":"Demo"}'),
        Node('data.bin', bytes((k * 11 + 5) & 0xff for k in range(10000))),
        Node('._data.bin', b'appledouble'),
        Node('drivers', children=[Node('net', children=[Node('e1000.inf', b'[Version]\r\n')])]),
    ])]
    return Node('', children=[Node('tdongle', children=[
        Node('profiles', children=nodes),
        Node('images', children=images),
        Node('scripts', children=scripts),
        Node('answers', children=answers)])])


def checksum(data):
    value = 0
    for index, byte in enumerate(data):
        if index not in (2, 3):
            value = (((value & 1) << 15) | (value >> 1)) + byte
            value &= 0xffff
    return value


def ex_entry(node):
    name = node.name.encode('utf-16le')
    parts = (len(name) + 29) // 30
    entry = bytearray((2 + parts) * 32)
    entry[0] = 0x85
    entry[1] = 1 + parts
    u16(entry, 4, 0x10 if node.children is not None else 0x20)
    entry[32] = 0xc0
    entry[33] = 1
    entry[35] = len(name) // 2
    h = 0
    for byte in node.name.upper().encode('utf-16le'):
        h = ((((h & 1) << 15) | (h >> 1)) + byte) & 0xffff
    u16(entry, 36, h)
    size = len(node.clusters) * 512 if node.children is not None else len(node.data)
    u64(entry, 40, size)
    u32(entry, 52, node.clusters[0])
    u64(entry, 56, size)
    for i in range(parts):
        entry[(2 + i) * 32] = 0xc1
        chunk = name[i * 30:(i + 1) * 30]
        entry[(2 + i) * 32 + 2:(2 + i) * 32 + 2 + len(chunk)] = chunk
    u16(entry, 2, checksum(entry))
    return bytes(entry)


def lfn_parts(name):
    """LFN entries a FAT name needs: none for a lowercase 8.3 name (NT case flags), else 13 chars each."""
    stem, _, ext = name.rpartition('.') if '.' in name else (name, '', '')
    plain = (len(stem) <= 8 and len(ext) <= 3 and ' ' not in name and '.' not in stem
             and name == name.lower())
    return 0 if plain else (len(name) + 12) // 13


def fat_entry(node, taken):
    stem, _, ext = node.name.rpartition('.') if '.' in node.name else (node.name, '', '')
    parts = lfn_parts(node.name)
    if parts:  # a unique ~N short name; the long name carries the real one
        base = ''.join(c for c in stem.upper() if c not in ' .')[:6]
        n = 1
        while (base + f'~{n}').ljust(8) + ext.upper()[:3].ljust(3) in taken:
            n += 1
        short = (base + f'~{n}').ljust(8) + ext.upper()[:3].ljust(3)
    else:
        short = stem.upper().ljust(8) + ext.upper().ljust(3)
    taken.add(short)
    record = bytearray(32)
    record[:11] = short.encode()
    record[11] = 0x10 if node.children is not None else 0x20
    record[12] = 0 if parts else 0x18
    u16(record, 20, node.clusters[0] >> 16)
    u16(record, 26, node.clusters[0] & 0xffff)
    u32(record, 28, 0 if node.children is not None else len(node.data))
    if not parts:
        return bytes(record)
    cs = 0
    for byte in record[:11]:
        cs = (((cs & 1) << 7) + (cs >> 1) + byte) & 255
    units = list(struct.unpack(f'<{len(node.name)}H', node.name.encode('utf-16le')))
    if len(units) % 13:
        units.append(0)
    units += [0xffff] * (parts * 13 - len(units))
    out = bytearray()
    for seq in range(parts, 0, -1):  # stored last part first
        lfn = bytearray(32)
        lfn[0] = seq | (0x40 if seq == parts else 0)
        lfn[11] = 15
        lfn[13] = cs
        for i, off in enumerate([1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]):
            u16(lfn, off, units[(seq - 1) * 13 + i])
        out += lfn
    return bytes(out + record)


def fat_dir(children):
    taken = set()
    return b''.join(fat_entry(child, taken) for child in children)


def ex_dir(children):
    return b''.join(ex_entry(child) for child in children)


def make(path, exfat):
    root = tree()
    total, reserved, fat_sectors = (8192, 24, 64) if exfat else (70000, 32, 550)
    data_start = reserved + fat_sectors
    count = total - data_start
    image = bytearray(total * SECTOR)
    fat = bytearray(fat_sectors * SECTOR)
    next_cluster = 4 if exfat else 2
    encode = ex_dir if exfat else fat_dir

    def allocate(node):
        nonlocal next_cluster
        length = (sum((2 + (len(x.name) + 14) // 15) * 32 for x in node.children)
                  if exfat and node.children is not None else
                  sum((1 + lfn_parts(x.name)) * 32
                      for x in node.children) if node.children is not None else len(node.data))
        if node is root and exfat:
            length += 32
        length += 32 if node.children is not None else 0
        number = max(1, (length + SECTOR - 1) // SECTOR)
        node.clusters = list(range(next_cluster, next_cluster + number))
        next_cluster += number
        for a, b in zip(node.clusters, node.clusters[1:] + [0xffffffff if exfat else 0x0fffffff]):
            u32(fat, a * 4, b)
        if node.children is not None:
            for child in node.children:
                allocate(child)

    allocate(root)
    u32(fat, 0, 0xfffffff8)
    u32(fat, 4, 0xffffffff)
    if exfat:
        u32(fat, 8, 3)
        u32(fat, 12, 0xffffffff)

    def write(node):
        if node.children is None:
            data = node.data
        else:
            data = encode(node.children)
            if node is root and exfat:
                bitmap = bytearray(32)
                bitmap[0] = 0x81
                u32(bitmap, 20, 2)
                u64(bitmap, 24, (count + 7) // 8)
                data = bytes(bitmap) + data
            for child in node.children:
                write(child)
        start = (data_start + node.clusters[0] - 2) * SECTOR
        image[start:start+len(data)] = data

    write(root)
    image[reserved * SECTOR:(reserved + fat_sectors) * SECTOR] = fat
    boot = bytearray(512)
    boot[:3] = b'\xeb\x76\x90' if exfat else b'\xeb\x58\x90'
    boot[510:512] = b'\x55\xaa'
    if exfat:
        boot[3:11] = b'EXFAT   '
        u64(boot, 72, total)
        u32(boot, 80, reserved)
        u32(boot, 84, fat_sectors)
        u32(boot, 88, data_start)
        u32(boot, 92, count)
        u32(boot, 96, root.clusters[0])
        u16(boot, 104, 0x100)
        boot[108] = 9
        boot[110] = 1
        start = data_start * SECTOR
        for i in range(next_cluster - 2):
            image[start + i // 8] |= 1 << (i % 8)
    else:
        boot[3:11] = b'MSWIN4.1'
        u16(boot, 11, 512)
        boot[13] = 1
        u16(boot, 14, reserved)
        boot[16] = 1
        boot[21] = 0xf8
        u32(boot, 32, total)
        u32(boot, 36, fat_sectors)
        u32(boot, 44, root.clusters[0])
        boot[82:90] = b'FAT32   '
    image[:512] = boot
    path.write_bytes(image)


out = pathlib.Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
for fmt in ['fat32', 'exfat']:
    plain = out / f'{fmt}.img'
    make(plain, fmt == 'exfat')
    volume = plain.read_bytes()
    offset = 2048
    sectors = len(volume) // SECTOR
    for partition in ['mbr', 'gpt']:
        disk = bytearray((offset + sectors) * SECTOR)
        disk[offset * SECTOR:] = volume
        disk[510:512] = b'\x55\xaa'
        disk[446 + 4] = 0x0c if fmt == 'fat32' else 0x07
        u32(disk, 446 + 8, offset)
        u32(disk, 446 + 12, sectors)
        if partition == 'gpt':
            disk[446 + 4] = 0xee
            u32(disk, 446 + 8, 1)
            u32(disk, 446 + 12, offset + sectors - 1)
            entry = bytearray(128)
            entry[:16] = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7').bytes_le
            entry[16:32] = uuid.UUID('1271af60-34b1-46aa-b117-91ec17865842').bytes_le
            u64(entry, 32, offset)
            u64(entry, 40, offset + sectors - 1)
            disk[1024:1152] = entry
            header = bytearray(512)
            header[:8] = b'EFI PART'
            u32(header, 8, 0x10000)
            u32(header, 12, 92)
            u64(header, 24, 1)
            u64(header, 40, 34)
            u64(header, 48, offset + sectors - 1)
            u64(header, 72, 2)
            u32(header, 80, 1)
            u32(header, 84, 128)
            u32(header, 88, zlib.crc32(entry))
            u32(header, 16, zlib.crc32(header[:92]))
            disk[512:1024] = header
        (out / f'{fmt}-{partition}.img').write_bytes(disk)
