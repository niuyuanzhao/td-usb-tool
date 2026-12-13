#!/usr/bin/env python3
"""The tools disk image (tools/gen_tools.py): a 128 KiB FAT12 volume TDTOOLS holding exactly the control page files,
deterministic, read back here by walking its FAT12 root directory and cluster chains independently of the writer."""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import gen_tools  # noqa: E402


def read_fat12(img):
    bps, spc, reserved, fats, roots = struct.unpack_from('<HBHBH', img, 11)
    spf = struct.unpack_from('<H', img, 22)[0]
    root = (reserved + fats * spf) * bps
    data = root + roots * 32
    fat = img[reserved * bps:(reserved + spf) * bps]

    def nxt(c):
        v = struct.unpack_from('<H', fat, c * 3 // 2)[0]
        return v >> 4 if c & 1 else v & 0xFFF
    files, lfn = {}, []
    for i in range(roots):
        e = img[root + i * 32:root + i * 32 + 32]
        if e[0] == 0:
            break
        if e[0] == 0xE5:
            continue
        if e[11] == 0x0F:
            part = e[1:11] + e[14:26] + e[28:32]
            lfn.insert(0, part.decode('utf-16le').split('\x00')[0])
            continue
        if e[11] & 0x08:  # the volume label
            files['<label>'] = e[:11].decode('ascii').strip()
            lfn = []
            continue
        name = ''.join(lfn) or (e[:8].decode().strip() + '.' + e[8:11].decode().strip()).rstrip('.')
        lfn = []
        cluster, size, body = struct.unpack_from('<H', e, 26)[0], struct.unpack_from('<I', e, 28)[0], b''
        while 2 <= cluster < 0xFF8:
            at = data + (cluster - 2) * spc * bps
            body += img[at:at + spc * bps]
            cluster = nxt(cluster)
        files[name] = body[:size]
    return files


image = gen_tools.gen_profile.build_files_image(gen_tools.files(), label='TDTOOLS', size=gen_tools.SIZE)
assert len(image) == 131072 and image[510:512] == b'\x55\xaa'
files = read_fat12(image)
assert files.pop('<label>') == 'TDTOOLS'
assert set(files) == {'control.html', 'control.js', 'README.TXT'}, sorted(files)
for name in ('control.html', 'control.js'):
    with open(os.path.join(ROOT, 'web', name), 'rb') as f:
        assert files[name] == f.read(), name
assert b'Chrome' in files['README.TXT'] and b'\r\n' in files['README.TXT']
with tempfile.TemporaryDirectory() as d:  # the C output is deterministic and matches the image
    out = [os.path.join(d, n) for n in ('a.img', 'tools_image.c', 'tools_image.h')]
    subprocess.run([sys.executable, os.path.join(ROOT, 'tools/gen_tools.py'), '--output', out[0], '--c-output', out[1],
                    '--header-output', out[2]], check=True)
    with open(out[0], 'rb') as f:
        assert f.read() == image
    with open(out[1]) as f:
        c = f.read()
    assert c.count('0x') == len(image) and 'td_tools_image_size' in c
# The room left for the page: whole sectors of the data area (gen_profile's writer), so its growth is visible.
data_sectors = gen_tools.SIZE // gen_tools.gen_profile.SECTOR_SIZE - gen_tools.gen_profile.DATA_SECTOR
used = sum((len(v) + 511) // 512 for v in gen_tools.files().values())
assert used <= data_sectors, (used, data_sectors)
print('PASS tools image: TDTOOLS FAT12 128 KiB with control.html, control.js (byte-exact) and README.TXT, deterministic; '
      '%d of %d data sectors used, %d bytes left' % (used, data_sectors, (data_sectors - used) * 512))
