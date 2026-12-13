#!/usr/bin/env python3
"""Independent read-only consistency checker for FAT12/FAT16/FAT32/exFAT disk image FILES.

Written from the specifications, not from FatFs, so that a crash-consistency harness can judge what FatFs left
on a card image without trusting FatFs itself:
  * "Microsoft Extensible Firmware Initiative FAT32 File System Specification" (FAT: General Overview of On-Disk
    Format, version 1.03), cited below as [FAT] with its section names;
  * "exFAT file system specification" (Microsoft, docs.microsoft.com), cited as [exFAT] with its section names.

usage:
  python3 -I fatcheck.py IMAGE [--hash] [--list]     one JSON line; exit 0 clean, 1 problems, 2 usage/unreadable
  python3 -I fatcheck.py --serve [--hash] [--list]    one JSON line per stdin line (an absolute IMAGE path)

The image is opened read-only and never written. Only metadata (boot region, FATs, bitmap, up-case table,
directories) is read, plus file data with --hash. Every request gets its own small block cache.

Output (one line): fs fat12|fat16|fat32|exfat|null, layout sfd|mbr|gpt|null, volume_lba (512-byte LBA of the VBR),
cluster_bytes, clusters, dirty, hard_error, percent_in_use (exFAT, else null), fsinfo_free / fsinfo_next (FAT32,
else null), free_clusters (counted from the FAT / bitmap), fat_mismatch_sectors (FAT sector indexes that differ
between copies, [] if none), problems [{kind, detail}], counts {kind: n}, image (the path asked for), and with
--list/--hash files {path: {type f|d, size, clust, sha256 (files, --hash; null if the chain cannot hold the
size)}}. Errors: {"error": "...", "image": ...}. Problem kinds: see KINDS; at most MAX_LIST entries per kind are
listed, counts are complete. dirty / hard_error are flags, not problems.
"""
import hashlib
import json
import os
import struct
import sys
import zlib

LBA = 512                    # partition tables (MBR/GPT) of an image file are addressed in 512-byte LBAs
CACHE_BLOCK = 65536          # per-request metadata cache granule
MAX_LIST = 500               # problem entries kept per kind (counts always hold the full number)
KINDS = ('crosslink', 'lost', 'used-free', 'fat-mismatch', 'bad-chain', 'chain-size', 'dot-entry', 'orphan-lfn',
         'set-checksum', 'set-broken', 'orphan-secondary', 'name-hash', 'upcase', 'boot-checksum', 'backup-boot',
         'fsinfo', 'bpb')


class Unreadable(Exception):
    """The image file itself cannot be opened or read (exit 2 / {"error": ...})."""


class Problems:
    """Problem collector: a list of {"kind", "detail"} plus per-kind counts."""

    def __init__(self):
        self.items = []
        self.counts = {}

    def add(self, kind, detail):
        assert kind in KINDS, kind
        n = self.counts.get(kind, 0)
        self.counts[kind] = n + 1
        if n < MAX_LIST:
            self.items.append({'kind': kind, 'detail': detail})


class Image:
    """Read-only view of an image file with a per-request block cache.

    Reads past the end of the file return zeros (a truncated image is reported as `bpb` by the volume checks,
    which compare the volume extent with `size`)."""

    def __init__(self, path):
        try:
            self.f = open(path, 'rb')
            self.size = os.fstat(self.f.fileno()).st_size
        except OSError as e:
            name = path.decode('utf-8', 'replace') if isinstance(path, bytes) else path
            raise Unreadable(f'{name}: {e.strerror or e}') from None
        self.cache = {}

    def close(self):
        self.f.close()

    def raw(self, off, n):
        """Uncached read (FAT copies, file data): exactly n bytes, zero padded past EOF."""
        if n <= 0:
            return b''
        try:
            self.f.seek(off)
            b = self.f.read(n)
        except OSError as e:
            raise Unreadable(f'read at {off}: {e.strerror or e}') from None
        return b if len(b) == n else b + bytes(n - len(b))

    def read(self, off, n):
        """Cached read for small metadata (boot sectors, directory clusters, GPT)."""
        if n <= 0:
            return b''
        if n > CACHE_BLOCK:
            return self.raw(off, n)
        first, last = off // CACHE_BLOCK, (off + n - 1) // CACHE_BLOCK
        parts = []
        for blk in range(first, last + 1):
            b = self.cache.get(blk)
            if b is None:
                b = self.cache[blk] = self.raw(blk * CACHE_BLOCK, CACHE_BLOCK)
            parts.append(b)
        b = parts[0] if len(parts) == 1 else b''.join(parts)
        s = off - first * CACHE_BLOCK
        return b[s:s + n]


def u16(b, o):
    return b[o] | b[o + 1] << 8


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def u64(b, o):
    return struct.unpack_from('<Q', b, o)[0]


def is_vbr(s):
    """Like FatFs check_fs(): exFAT by its FileSystemName "EXFAT   " (a wrong JumpBoot is reported later as `bpb`),
    FAT32 by BS_FilSysType,
    FAT12/16 by a plausible BPB ([FAT] "Boot Sector and BPB"). Returns 'exfat', 'fat' or None."""
    if s[3:11] == b'EXFAT   ':
        return 'exfat'
    if s[0] not in (0xEB, 0xE9, 0xE8):
        return None
    sig = u16(s, 510) == 0xAA55
    if sig and s[82:90] == b'FAT32   ':
        return 'fat'
    w, c = u16(s, 11), s[13]
    if (w & (w - 1)) == 0 and 512 <= w <= 4096 and c and (c & (c - 1)) == 0 and u16(s, 14) and \
            1 <= s[16] <= 2 and u16(s, 17) and (u16(s, 19) >= 128 or u32(s, 32) >= 0x10000) and u16(s, 22):
        return 'fat'
    return None


def discover(img, P):
    """Volume discovery like FatFs find_volume(): a VBR at LBA 0 is a superfloppy; otherwise an MBR whose first
    entry with a nonzero type is used, and type 0xEE means a protective MBR whose GPT header (LBA 1) is read and
    the first entry with a nonzero type GUID is used. Returns (layout, volume_lba) or (layout, None)."""
    s0 = img.read(0, LBA)
    if is_vbr(s0):
        return 'sfd', 0
    if u16(s0, 510) != 0xAA55:
        P.add('bpb', 'LBA 0 is neither a FAT/exFAT boot sector nor an MBR (no 0x55AA signature)')
        return None, None
    for i in range(4):
        e = 446 + 16 * i
        if s0[e + 4]:
            break
    else:
        P.add('bpb', 'LBA 0 is not a usable FAT/exFAT boot sector and, read as an MBR, has no partition entry '
              'with a nonzero type')
        return 'mbr', None
    if s0[e + 4] != 0xEE:
        return 'mbr', u32(s0, e + 8)
    # UEFI 2.x "GPT Header": signature, revision, HeaderSize 92, HeaderCRC32 computed with its own field zeroed.
    h = bytearray(img.read(LBA, LBA))
    if h[0:8] != b'EFI PART':
        P.add('bpb', 'protective MBR (0xEE) but no "EFI PART" GPT header at LBA 1')
        return 'gpt', None
    hsize = u32(h, 12)
    crc = u32(h, 16)
    h[16:20] = bytes(4)
    if not 92 <= hsize <= LBA or zlib.crc32(bytes(h[:hsize])) != crc:
        P.add('bpb', 'GPT header CRC32 mismatch')
    first, count, esize = u64(h, 72), u32(h, 80), u32(h, 84)
    if esize < 128 or count == 0 or count * esize > 1 << 20:
        P.add('bpb', f'GPT partition array geometry impossible (count {count}, entry size {esize})')
        return 'gpt', None
    table = img.read(first * LBA, count * esize)
    if zlib.crc32(table) != u32(h, 88):
        P.add('bpb', 'GPT partition entry array CRC32 mismatch')
    for i in range(count):
        e = table[i * esize:(i + 1) * esize]
        if any(e[0:16]):
            return 'gpt', u64(e, 32)
    P.add('bpb', 'GPT has no partition entry with a nonzero type GUID')
    return 'gpt', None


class Volume:
    """What FAT and exFAT share: cluster ownership, FAT chain walking, cluster reads, the file list.

    Every object that owns clusters (file, directory, FAT32/exFAT root, exFAT bitmap and up-case table) gets an id;
    `owner[c]` records the first object that claimed cluster c. A second claim by another object is a cross-link
    ([FAT] "FAT Data Structure": a cluster belongs to exactly one chain); a repeat inside one chain is a loop."""

    def __init__(self, img, P, base, opts):
        self.img, self.P, self.base = img, P, base
        self.boff = (base or 0) * LBA                      # byte offset of the volume in the image file
        self.want_hash = opts.get('hash', False)
        self.files = {} if (opts.get('list') or self.want_hash) else None
        self.objects = ['']                         # object id -> path (0 = nobody)
        self.xlinks = {}                            # (oid_a, oid_b) -> [shared cluster count, first shared cluster]
        self.dirs_seen = set()                      # first clusters of directories already queued for parsing
        self.fat = None                             # decoded FAT: list indexed by cluster number
        self.owner = None
        self.out = {'fs': None, 'layout': None, 'volume_lba': base, 'cluster_bytes': None, 'clusters': None,
                    'dirty': False, 'hard_error': False, 'percent_in_use': None, 'fsinfo_free': None,
                    'fsinfo_next': None, 'free_clusters': None, 'fat_mismatch_sectors': []}

    # -- ownership ---------------------------------------------------------------------------------------------
    def new_object(self, path):
        self.objects.append(path)
        return len(self.objects) - 1

    def xlink(self, a, b, c):
        key = (a, b) if a < b else (b, a)
        x = self.xlinks.get(key)
        if x:
            x[0] += 1
        else:
            self.xlinks[key] = [1, c]

    def follow(self, oid, first):
        """Walk the FAT chain that starts at `first`, claiming every cluster for `oid`.

        Entry values follow [FAT] "FAT Data Structure" (0 free, BAD mark, >= EOC end of chain, anything else must be
        a cluster number in 2..CountofClusters+1) and [exFAT] "FatEntry[2] ... FatEntry[ClusterCount+1] Fields"
        (only 2..ClusterCount+1, 0xFFFFFFF7 bad and 0xFFFFFFFF end of chain are valid; 0 is not a link).
        Returns (clusters, complete); complete is False when the chain had to be cut."""
        P, fat, owner, maxc, path = self.P, self.fat, self.owner, self.maxc, self.objects[oid]
        out = []
        c = first
        foreign = None          # clusters walked that belong to another object: loop guard inside them
        while True:
            if not 2 <= c <= maxc:
                where = f' (link from cluster {out[-1]})' if out else ''
                P.add('bad-chain', f'{path}: cluster {c} out of range 2..{maxc}{where}')
                return out, False
            o = owner[c]
            if o == 0:
                owner[c] = oid
            elif o == oid:
                P.add('bad-chain', f'{path}: loop, cluster {c} occurs twice in its own chain')
                return out, False
            else:
                if foreign is None:
                    foreign = set()
                elif c in foreign:
                    P.add('bad-chain', f'{path}: loop through clusters of {self.objects[o]} at cluster {c}')
                    return out, False
                foreign.add(c)
                self.xlink(o, oid, c)
            out.append(c)
            v = fat[c]
            if v >= self.eoc:
                return out, True
            if v == 0:
                if self.exfat:
                    P.add('bad-chain', f'{path}: FAT entry of cluster {c} is 0 inside the chain')
                else:
                    P.add('used-free', f'{path}: chain runs into free FAT entry, cluster {c}')
                return out, False
            if v == self.bad:
                P.add('bad-chain', f'{path}: cluster {c} is marked bad (0x{v:X}) inside the chain')
                return out, False
            if not 2 <= v <= maxc:
                P.add('bad-chain', f'{path}: cluster {c} has reserved/out-of-range FAT value 0x{v:X}')
                return out, False
            c = v

    def contiguous(self, oid, first, n):
        """Claim n consecutive clusters (exFAT NoFatChain, [exFAT] "GeneralSecondaryFlags Field")."""
        P, owner, maxc, path = self.P, self.owner, self.maxc, self.objects[oid]
        if n and (first < 2 or first + n - 1 > maxc):
            P.add('bad-chain', f'{path}: contiguous clusters {first}..{first + n - 1} outside 2..{maxc}')
        out = []
        for c in range(max(first, 2), min(first + n, maxc + 1)):
            o = owner[c]
            if o == 0:
                owner[c] = oid
            else:
                self.xlink(o, oid, c)
            out.append(c)
        return out, len(out) == n

    def report_xlinks(self):
        for (a, b), (n, c) in self.xlinks.items():
            self.P.add('crosslink', f'{self.objects[a]} and {self.objects[b]} share {n} cluster(s), first {c}')

    def report_lost(self, lost):
        if lost:
            head = ', '.join(str(c) for c in lost[:8])
            self.P.add('lost', f'{len(lost)} cluster(s) allocated but referenced by nothing: {head}'
                       + (' ...' if len(lost) > 8 else ''))

    # -- data ----------------------------------------------------------------------------------------------------
    def coff(self, c):
        return self.heap + (c - 2) * self.cb

    @staticmethod
    def runs(clusters):
        """Coalesce a cluster list into (first, count) runs of consecutive clusters."""
        start = prev = None
        for c in clusters:
            if prev is not None and c == prev + 1:
                prev = c
                continue
            if start is not None:
                yield start, prev - start + 1
            start = prev = c
        if start is not None:
            yield start, prev - start + 1

    def read_clusters(self, clusters, limit):
        parts, left = [], limit
        for s, n in self.runs(clusters):
            if left <= 0:
                break
            k = min(n * self.cb, left)
            parts.append(self.img.read(self.coff(s), k))
            left -= k
        return b''.join(parts)

    def hash_clusters(self, clusters, size, valid):
        """SHA-256 of `size` bytes of the chain; bytes at or past `valid` read as zeros ([exFAT] Stream Extension
        "ValidDataLength Field"). None if the chain is too short to hold `size` bytes."""
        if len(clusters) * self.cb < size:
            return None
        h, pos = hashlib.sha256(), 0
        for s, n in self.runs(clusters):
            off, span = self.coff(s), min(n * self.cb, size - pos)
            while span > 0:
                k = min(span, 1 << 20)
                disk = max(0, min(k, valid - pos))
                if disk:
                    h.update(self.img.raw(off, disk))
                if k > disk:
                    h.update(bytes(k - disk))
                off, pos, span = off + k, pos + k, span - k
            if pos >= size:
                break
        return h.hexdigest()

    def after_end(self, shown, data, i, in_use):
        """Entries in use past the end-of-directory marker are invisible to FatFs (and to the walk); report them,
        their clusters then show up as `lost`."""
        late = [k for k in range(i + 1, len(data) // 32) if in_use(data[k * 32])]
        if late:
            self.P.add('bpb', f'{shown}: {len(late)} in-use entr{"y" if len(late) == 1 else "ies"} after the '
                       f'end-of-directory marker at entry {i} (first at entry {late[0]})')

    def record(self, path, kind, size, clust, sha=None):
        if self.files is None:
            return
        e = {'type': kind, 'size': size, 'clust': clust}
        if kind == 'f' and self.want_hash:
            e['sha256'] = sha
        self.files[path] = e


def sfn_checksum(name11):
    """[FAT] "FAT Long Directory Entries", ChkSum(): rotate right by one bit, add the next byte, over DIR_Name."""
    s = 0
    for ch in name11:
        s = (((s & 1) << 7) + (s >> 1) + ch) & 0xFF
    return s


def ascii_lower(s):
    return ''.join(ch.lower() if 'A' <= ch <= 'Z' else ch for ch in s)


def sfn_text(e):
    """8.3 name as shown: [FAT] "FAT Directory Structure" (DIR_Name[0] 0x05 stands for 0xE5), OEM code page 437 like the
    FatFs build, and the Windows NT DIR_NTRes lower-case flags 0x08 (base) / 0x10 (extension) FatFs honours."""
    base = bytearray(e[0:8])
    if base[0] == 0x05:
        base[0] = 0xE5
    b = bytes(base).rstrip(b' ').decode('cp437')
    x = bytes(e[8:11]).rstrip(b' ').decode('cp437')
    if e[12] & 0x08:
        b = ascii_lower(b)
    if e[12] & 0x10:
        x = ascii_lower(x)
    return b + ('.' + x if x else '')


LFN_SLOTS = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)   # 13 UTF-16 code units per long entry


class FatVolume(Volume):
    exfat = False

    def check(self):
        P, img = self.P, self.img
        b = img.read(self.boff, 512)
        bps = u16(b, 11)
        # [FAT] "Boot Sector and BPB": every field below is checked for what the rest of the walk relies on.
        if bps not in (512, 1024, 2048, 4096):
            P.add('bpb', f'BPB_BytsPerSec {bps} not 512/1024/2048/4096')
            return
        b = img.read(self.boff, bps)
        self.bps, spc, rsvd, nfats = bps, b[13], u16(b, 14), b[16]
        root_ents, tot16, media, fsz16, tot32 = u16(b, 17), u16(b, 19), b[21], u16(b, 22), u32(b, 32)
        if not spc or spc & (spc - 1) or spc > 128:
            P.add('bpb', f'BPB_SecPerClus {spc} not a power of two 1..128')
            return
        if not rsvd or not nfats:
            P.add('bpb', f'BPB_RsvdSecCnt {rsvd} / BPB_NumFATs {nfats} must be nonzero')
            return
        fatsz = fsz16 or u32(b, 36)
        tot = tot16 or tot32
        root_secs = (root_ents * 32 + bps - 1) // bps
        data_secs = tot - (rsvd + nfats * fatsz + root_secs)
        if not fatsz or not tot or data_secs < spc:
            P.add('bpb', f'no data region (TotSec {tot}, FATSz {fatsz}, RsvdSecCnt {rsvd}, NumFATs {nfats})')
            return
        # [FAT] "FAT Type Determination": the type is decided by the cluster count alone.
        n = data_secs // spc
        fs = 'fat12' if n < 4085 else 'fat16' if n < 65525 else 'fat32'
        self.cb, self.clusters, self.maxc = spc * bps, n, n + 1
        o = self.out
        o.update(fs=fs, cluster_bytes=self.cb, clusters=n)
        if u16(b, 510) != 0xAA55:
            P.add('bpb', 'boot sector signature 0x55AA missing at offset 510')
        if media != 0xF0 and media < 0xF8:
            P.add('bpb', f'BPB_Media 0x{media:02X} invalid')
        if self.boff + tot * bps > img.size:
            P.add('bpb', f'volume ({tot} sectors) extends past the end of the image')
        if n * self.cb > 4 * img.size + (1 << 20):
            # Guard against a corrupted geometry: per-cluster tables would be far larger than the image itself.
            P.add('bpb', f'{n} clusters of {self.cb} bytes cannot fit an image of {img.size} bytes')
            return
        bits = {'fat12': 12, 'fat16': 16, 'fat32': 32}[fs]
        if fatsz * bps * 8 // bits < n + 2:
            P.add('bpb', f'BPB_FATSz {fatsz} too small for {n} clusters')
            return
        if fs == 'fat32':
            if root_ents or tot16 or fsz16:
                P.add('bpb', 'FAT32 volume with nonzero BPB_RootEntCnt/BPB_TotSec16/BPB_FATSz16')
            if u16(b, 42):
                P.add('bpb', f'BPB_FSVer 0x{u16(b, 42):04X} is not 0:0')
        elif not root_ents or (root_ents * 32) % bps:
            P.add('bpb', f'BPB_RootEntCnt {root_ents} is zero or not a whole number of sectors')
        fat_off = self.boff + rsvd * bps
        root_off = fat_off + nfats * fatsz * bps
        self.heap = root_off + root_secs * bps
        self.load_fats(fat_off, fatsz * bps, nfats, fs, media)
        if fs == 'fat32':
            self.fsinfo(b, rsvd)
        self.walk(fs, root_off, root_ents, u32(b, 44))
        self.report_xlinks()
        fat, owner, bad = self.fat, self.owner, self.bad
        self.report_lost([c for c in range(2, n + 2) if fat[c] and not owner[c] and fat[c] != bad])
        o['free_clusters'] = fat[2:n + 2].count(0)
        if o['fsinfo_free'] is not None and o['fsinfo_free'] != 0xFFFFFFFF and o['fsinfo_free'] != o['free_clusters']:
            P.add('fsinfo', f'FSI_Free_Count {o["fsinfo_free"]} but {o["free_clusters"]} clusters are free')

    def load_fats(self, fat_off, fat_bytes, nfats, fs, media):
        """Read every FAT copy, compare them per sector, decode the first one (the one FatFs uses).

        [FAT] "FAT Data Structure": FAT[0] holds BPB_Media in its low byte with all other bits set; FAT[1] holds the
        EOC mark, and on FAT16/FAT32 its two high bits are ClnShutBitMask (clear = volume not cleanly dismounted)
        and HrdErrBitMask (clear = a disk I/O error was met). The high 4 bits of a FAT32 entry are reserved."""
        P, n = self.P, self.clusters
        raw = self.img.raw(fat_off, fat_bytes * nfats)
        first = raw[:fat_bytes]
        bad_secs = set()
        for i in range(1, nfats):
            copy = raw[i * fat_bytes:(i + 1) * fat_bytes]
            if copy != first:
                mv0, mv1, bps = memoryview(first), memoryview(copy), self.bps
                bad_secs.update(s for s in range(fat_bytes // bps) if mv0[s * bps:(s + 1) * bps] != mv1[s * bps:(s + 1) * bps])
        if bad_secs:
            secs = sorted(bad_secs)
            self.out['fat_mismatch_sectors'] = secs
            head = ', '.join(str(s) for s in secs[:16])
            P.add('fat-mismatch', f'{len(secs)} FAT sector(s) differ between copies: {head}'
                  + (' ...' if len(secs) > 16 else ''))
        if fs == 'fat12':
            # 12-bit entries packed two per three bytes: even entries take the low 12 bits of the 16-bit word at
            # N + N/2, odd entries the high 12 bits ([FAT] "FAT Data Structure", FAT12 offset calculation).
            fat = [0] * (n + 2)
            for c in range(n + 2):
                w = first[c + (c >> 1)] | first[c + (c >> 1) + 1] << 8
                fat[c] = w >> 4 if c & 1 else w & 0xFFF
            mask, self.bad, self.eoc = 0xFFF, 0xFF7, 0xFF8
            r1 = fat[1]
        elif fs == 'fat16':
            fat = list(struct.unpack_from(f'<{n + 2}H', first))
            mask, self.bad, self.eoc = 0xFFFF, 0xFFF7, 0xFFF8
            r1 = fat[1]
            self.out['dirty'], self.out['hard_error'] = not r1 & 0x8000, not r1 & 0x4000
        else:
            t = struct.unpack_from(f'<{n + 2}I', first)
            r1 = t[1]
            fat = [v & 0x0FFFFFFF for v in t]
            mask, self.bad, self.eoc = 0x0FFFFFFF, 0x0FFFFFF7, 0x0FFFFFF8
            self.out['dirty'], self.out['hard_error'] = not r1 & 0x08000000, not r1 & 0x04000000
        if fat[0] != (mask & ~0xFF) | media:
            P.add('bpb', f'FAT[0] 0x{fat[0]:X} does not carry BPB_Media 0x{media:02X} with all other bits set')
        self.fat = fat
        self.owner = [0] * (n + 2)

    def fsinfo(self, b, rsvd):
        """[FAT] "FAT32 FSInfo Sector Structure and Backup Boot Sector"."""
        P, img, bps = self.P, self.img, self.bps
        fsi, bk = u16(b, 48), u16(b, 50)
        if not 0 < fsi < rsvd:
            P.add('fsinfo', f'BPB_FSInfo {fsi} is not a sector of the reserved region')
            fs_sec = None
        else:
            fs_sec = img.read(self.boff + fsi * bps, bps)
            if u32(fs_sec, 0) != 0x41615252 or u32(fs_sec, 484) != 0x61417272 or u32(fs_sec, 508) != 0xAA550000:
                P.add('fsinfo', 'FSI_LeadSig/FSI_StrucSig/FSI_TrailSig wrong')
            else:
                # FSI_Free_Count is checked against the counted free clusters in check(), after the FAT walk.
                self.out['fsinfo_free'], self.out['fsinfo_next'] = u32(fs_sec, 488), u32(fs_sec, 492)
        if bk in (0, 0xFFFF):
            return      # BPB_BkBootSec 0: no backup boot record
        if bk + (fsi if fs_sec else 0) >= rsvd:
            P.add('bpb', f'BPB_BkBootSec {bk} outside the reserved region')
            return
        if img.read(self.boff + bk * bps, bps) != b:
            P.add('backup-boot', f'backup boot sector {bk} differs from sector 0')
        if fs_sec is not None:
            bfs = img.read(self.boff + (bk + fsi) * bps, bps)
            # FatFs, like Windows, refreshes only the main FSInfo, so FSI_Free_Count/FSI_Nxt_Free may differ.
            if bfs[:488] != fs_sec[:488] or bfs[496:] != fs_sec[496:]:
                P.add('backup-boot', f'backup FSInfo sector {bk + fsi} differs from FSInfo sector {fsi} '
                      'outside FSI_Free_Count/FSI_Nxt_Free')

    # -- directory walk ------------------------------------------------------------------------------------------
    def walk(self, fs, root_off, root_ents, root_clus):
        """Depth-first walk from the root ([FAT] "FAT Directory Structure"); an explicit stack, no recursion."""
        if fs == 'fat32':
            # FAT32 root: an ordinary cluster chain from BPB_RootClus.
            oid = self.new_object('/')
            if not 2 <= root_clus <= self.maxc:
                self.P.add('bpb', f'BPB_RootClus {root_clus} out of range')
                return
            clusters, _ = self.follow(oid, root_clus)
            self.dirs_seen.add(root_clus)
            stack = [('', self.read_clusters(clusters, len(clusters) * self.cb), root_clus, None, 0)]
        else:
            # FAT12/16 root: the fixed region of BPB_RootEntCnt entries right after the FATs.
            stack = [('', self.img.read(root_off, root_ents * 32), 0, None, 0)]
        while stack:
            path, data, own, parent, depth = stack.pop()
            self.parse_dir(path, data, own, parent, depth, stack)

    def parse_dir(self, path, data, own, parent, depth, stack):
        P, fat32 = self.P, self.out['fs'] == 'fat32'
        shown = path or '/'
        if parent is not None:
            # [FAT] "FAT Directory Structure": a subdirectory starts with "." (its own first cluster) and ".."
            # (the parent's first cluster, 0 when the parent is the root directory, also on FAT32).
            for i, name, want in ((0, b'.          ', own), (1, b'..         ', parent)):
                e = data[i * 32:i * 32 + 32]
                got = ((u16(e, 20) << 16 if fat32 else 0) | u16(e, 26)) if len(e) == 32 else None
                if len(e) < 32 or e[0:11] != name or not e[11] & 0x10 or got != want:
                    P.add('dot-entry', f'{shown}: entry {i} is not {name.strip().decode()!r} -> cluster {want}'
                          + (f' (found {bytes(e[0:11])!r} -> {got})' if len(e) == 32 else ''))
        lfn = None              # [order expected next, checksum, {ordinal: 26 bytes}, entry index] while assembling
        orphan = False          # inside an already reported broken LFN run
        for i in range(len(data) // 32):
            e = data[i * 32:i * 32 + 32]
            first, attr = e[0], e[11]
            if first == 0x00:   # [FAT] "FAT Directory Structure": 0x00 = free and no allocated entry follows
                self.after_end(shown, data, i, lambda t: t not in (0x00, 0xE5))
                break
            if first == 0xE5:   # free (deleted) entry
                if lfn:
                    P.add('orphan-lfn', f'{shown}: long-name entries at {lfn[3]} end in a deleted entry')
                lfn, orphan = None, False
                continue
            if attr & 0x3F == 0x0F:
                # [FAT] "FAT Long Directory Entries": LDIR_Ord counts down to 1, the physically first entry has
                # 0x40 set; every entry carries the SFN checksum; LDIR_FstClusLO must be 0.
                order, chk = first, e[13]
                if order & 0x40:
                    if lfn:
                        P.add('orphan-lfn', f'{shown}: long-name sequence at {lfn[3]} interrupted at entry {i}')
                    k = order & 0x3F
                    if 1 <= k <= 20 and not u16(e, 26):
                        lfn, orphan = [k - 1, chk, {k: e}, i], False
                    else:
                        P.add('orphan-lfn', f'{shown}: invalid first long-name entry {i} (LDIR_Ord 0x{order:02X})')
                        lfn, orphan = None, True
                elif lfn and order == lfn[0] and order and chk == lfn[1] and not u16(e, 26):
                    lfn[0] = order - 1
                    lfn[2][order] = e
                elif not orphan:
                    where = lfn[3] if lfn else i
                    P.add('orphan-lfn', f'{shown}: broken long-name sequence at entry {where} (entry {i})')
                    lfn, orphan = None, True
                else:
                    lfn = None
                continue
            # A short (8.3) entry, or the volume label.
            long_name = None
            if lfn:
                if lfn[0] != 0:
                    P.add('orphan-lfn', f'{shown}: incomplete long-name sequence at {lfn[3]} before entry {i}')
                elif sfn_checksum(e[0:11]) != lfn[1]:
                    P.add('orphan-lfn', f'{shown}: long-name checksum 0x{lfn[1]:02X} does not match short entry {i}')
                else:
                    units = b''.join(bytes(lfn[2][k][s:s + 2]) for k in sorted(lfn[2]) for s in LFN_SLOTS)
                    for j in range(0, len(units), 2):
                        if units[j] == 0 and units[j + 1] == 0:
                            units = units[:j]
                            break
                    long_name = units.decode('utf-16-le', 'replace')
            lfn, orphan = None, False
            if attr & 0x08:     # ATTR_VOLUME_ID: the label is not a file
                continue
            if e[0:11] in (b'.          ', b'..         '):
                continue
            name = long_name if long_name is not None else sfn_text(e)
            child = path + '/' + name
            clus = (u16(e, 20) << 16 if fat32 else 0) | u16(e, 26)
            size = u32(e, 28)
            oid = self.new_object(child)
            if attr & 0x10:
                if not clus:
                    P.add('bad-chain', f'{child}: directory with first cluster 0')
                    self.record(child, 'd', size, clus)
                    continue
                clusters, _ = self.follow(oid, clus)
                self.record(child, 'd', size, clus)
                if clus in self.dirs_seen or not clusters:
                    continue    # same directory named twice: parsing it again could loop through an ancestor
                self.dirs_seen.add(clus)
                if depth >= 64:
                    P.add('bad-chain', f'{child}: directory nesting deeper than 64 levels')
                    continue
                stack.append((child, self.read_clusters(clusters, len(clusters) * self.cb), clus,
                              0 if parent is None else own, depth + 1))
                continue
            sha = None
            if not clus:
                if size:
                    P.add('chain-size', f'{child}: {size} bytes but first cluster 0')
                clusters = []
            else:
                if not size:
                    P.add('chain-size', f'{child}: empty file with first cluster {clus}')
                clusters, complete = self.follow(oid, clus)
                need = (size + self.cb - 1) // self.cb
                if size and len(clusters) != need and complete:
                    P.add('chain-size', f'{child}: {len(clusters)} cluster(s) for {size} bytes (need {need})')
            if self.want_hash:
                sha = self.hash_clusters(clusters, size, size)
            self.record(child, 'f', size, clus, sha)
        if lfn:
            P.add('orphan-lfn', f'{shown}: long-name entries at {lfn[3]} at the end of the directory')


def boot_checksum(region, bps):
    """[exFAT] "Main and Backup Boot Checksum Sub-regions": 32-bit rotate-right-and-add over sectors 0..10,
    skipping VolumeFlags (bytes 106, 107) and PercentInUse (byte 112) of the boot sector."""
    s = 0
    for i, ch in enumerate(region[:11 * bps]):
        if i in (106, 107, 112):
            continue
        s = (((s >> 1) | ((s & 1) << 31)) + ch) & 0xFFFFFFFF
    return s


def table_checksum(data):
    """[exFAT] Up-case Table Directory Entry, "TableChecksum Field": the same 32-bit rotate-and-add over the whole up-case table."""
    s = 0
    for ch in data:
        s = (((s >> 1) | ((s & 1) << 31)) + ch) & 0xFFFFFFFF
    return s


def set_checksum(ents):
    """[exFAT] Generic Primary DirectoryEntry Template, "SetChecksum Field": 16-bit rotate-and-add over the whole entry set, skipping the field itself
    (bytes 2 and 3 of the primary entry)."""
    s = 0
    for i, ch in enumerate(ents):
        if i == 2 or i == 3:
            continue
        s = (((s >> 1) | ((s & 1) << 15)) + ch) & 0xFFFF
    return s


def name_hash(units, up):
    """[exFAT] Stream Extension Directory Entry, "NameHash Field": 16-bit rotate-and-add over the up-cased name, low byte then high byte of
    each UTF-16 code unit. Characters past the end of the up-case table map to themselves."""
    h, n = 0, len(up)
    for k in range(0, len(units), 2):
        c = units[k] | units[k + 1] << 8
        if c < n:
            c = up[c]
        h = (((h >> 1) | ((h & 1) << 15)) + (c & 0xFF)) & 0xFFFF
        h = (((h >> 1) | ((h & 1) << 15)) + (c >> 8)) & 0xFFFF
    return h


def upcase_expand(data):
    """[exFAT] "Up-case Table" (compressed form): a run of identity mappings may be compressed as 0xFFFF followed by the
    number of characters that map to themselves."""
    t = struct.unpack_from(f'<{len(data) // 2}H', data)
    up, i = [], 0
    while i < len(t):
        if t[i] == 0xFFFF and i + 1 < len(t):
            up.extend(range(len(up), len(up) + t[i + 1]))
            i += 2
        else:
            up.append(t[i])
            i += 1
    return up


class ExFatVolume(Volume):
    exfat = True

    def check(self):
        P, img, o = self.P, self.img, self.out
        b = img.read(self.boff, 512)
        # [exFAT] "Main and Backup Boot Sector Sub-regions" (Main Boot Sector structure).
        shift, cshift, nfats = b[108], b[109], b[110]
        if not 9 <= shift <= 12:
            P.add('bpb', f'BytesPerSectorShift {shift} not 9..12')
            return
        bps = self.bps = 1 << shift
        if shift + cshift > 25:
            P.add('bpb', f'SectorsPerClusterShift {cshift} makes clusters larger than 32 MiB')
            return
        vol_len, fat_off, fat_len, heap_off = u64(b, 72), u32(b, 80), u32(b, 84), u32(b, 88)
        ccount, root, rev, flags = u32(b, 92), u32(b, 96), u16(b, 104), u16(b, 106)
        self.cb, self.clusters, self.maxc = bps << cshift, ccount, ccount + 1
        o.update(fs='exfat', cluster_bytes=self.cb, clusters=ccount, dirty=bool(flags & 2),
                 hard_error=bool(flags & 4), percent_in_use=b[112])
        if b[0:3] != b'\xeb\x76\x90':
            P.add('bpb', 'JumpBoot is not EB 76 90')
        if any(b[11:64]):
            P.add('bpb', 'MustBeZero bytes 11..63 are not all zero')
        if u16(b, 510) != 0xAA55:
            P.add('bpb', 'BootSignature 0xAA55 missing')
        if rev >> 8 != 1:
            P.add('bpb', f'FileSystemRevision {rev >> 8}.{rev & 0xFF} is not 1.x')
        if nfats not in (1, 2):
            P.add('bpb', f'NumberOfFats {nfats} not 1 or 2')
            return
        if fat_off < 24 or heap_off < fat_off + fat_len * nfats or fat_len * bps < (ccount + 2) * 4 or \
                ccount > 0xFFFFFFF5 or ccount > (vol_len - heap_off) >> cshift or not ccount:
            P.add('bpb', f'impossible layout: FatOffset {fat_off} FatLength {fat_len} ClusterHeapOffset {heap_off} '
                  f'ClusterCount {ccount} VolumeLength {vol_len}')
            return
        if self.boff + vol_len * bps > img.size:
            P.add('bpb', f'volume ({vol_len} sectors) extends past the end of the image')
            if ccount * self.cb > 4 * img.size + (1 << 20):   # corrupted geometry: do not size tables from it
                return
        self.boot_region(img.read(self.boff, 24 * bps), bps)
        # The active FAT ([exFAT] VolumeFlags, "ActiveFat Field") is the one in use; a second FAT exists only for
        # TexFAT and is not a mirror, so there is no FAT-copy comparison on exFAT.
        active = flags & 1 if nfats == 2 else 0
        raw = img.raw(self.boff + (fat_off + active * fat_len) * bps, (ccount + 2) * 4)
        self.fat = list(struct.unpack_from(f'<{ccount + 2}I', raw))
        self.bad, self.eoc = 0xFFFFFFF7, 0xFFFFFFFF   # 0xFFFFFFF8..0xFFFFFFFE are invalid, not end of chain
        if self.fat[0] != 0xFFFFFFF8 or self.fat[1] != 0xFFFFFFFF:
            P.add('bpb', f'FatEntry[0]/[1] are 0x{self.fat[0]:08X}/0x{self.fat[1]:08X}, not F8FFFFFF/FFFFFFFF')
        self.owner = [0] * (ccount + 2)
        self.heap = self.boff + heap_off * bps
        self.bitmaps, self.upcase, self.hashes = {}, None, []
        if not 2 <= root <= self.maxc:
            P.add('bpb', f'FirstClusterOfRootDirectory {root} out of range')
            return
        self.walk(root)
        self.report_xlinks()
        self.check_names()
        self.check_bitmap(active)

    def boot_region(self, region, bps):
        """Boot checksum, extended boot signatures, and main-vs-backup boot region ([exFAT] "Volume Structure":
        boot sector, extended boot sectors, OEM parameters, boot checksum; main region sectors 0..11, backup 12..23)."""
        P = self.P
        s = boot_checksum(region, bps)
        if region[11 * bps:12 * bps] != struct.pack('<I', s) * (bps // 4):
            P.add('boot-checksum', f'sector 11 does not repeat the boot checksum 0x{s:08X} of sectors 0..10')
        for k in range(1, 9):
            # [exFAT] Main and Backup Extended Boot Sectors, "ExtendedBootSignature Field": 0xAA550000 in the last 4 bytes of sectors 1..8.
            if u32(region, (k + 1) * bps - 4) != 0xAA550000:
                P.add('bpb', f'extended boot sector {k} lacks the 0xAA550000 signature')
        main, backup = bytearray(region[:12 * bps]), bytearray(region[12 * bps:24 * bps])
        for i in (106, 107, 112):   # VolumeFlags and PercentInUse are excluded from the checksum and the copy
            main[i] = backup[i] = 0
        if main != backup:
            secs = [k for k in range(12) if main[k * bps:(k + 1) * bps] != backup[k * bps:(k + 1) * bps]]
            P.add('backup-boot', f'backup boot region differs from the main one in sector(s) {secs}')

    def walk(self, root):
        oid = self.new_object('/')
        clusters, _ = self.follow(oid, root)   # the root directory always uses the FAT ([exFAT] "FirstClusterOfRootDirectory Field")
        self.dirs_seen.add(root)
        stack = [('', self.read_clusters(clusters, len(clusters) * self.cb), 0)]
        while stack:
            path, data, depth = stack.pop()
            self.parse_dir(path, data, depth, stack)

    def parse_dir(self, path, data, depth, stack):
        """[exFAT] "Directory Structure" and "Generic DirectoryEntry Template": entry sets are a primary entry plus SecondaryCount secondary entries;
        EntryType bit 7 InUse, bit 6 TypeCategory (secondary), bit 5 TypeImportance (benign); 0x00 ends the
        directory; any other not-in-use entry is unused/deleted and skipped."""
        P, shown = self.P, path or '/'
        n = len(data) // 32
        i = 0
        while i < n:
            t = data[i * 32]
            if t == 0x00:
                # [exFAT] "EntryType Field": an end-of-directory marker; all later entries must be markers too.
                self.after_end(shown, data, i, lambda t: t & 0x80)
                break
            if not t & 0x80:
                i += 1
                continue
            if t & 0x40:
                j = i
                while j < n and data[j * 32] & 0xC0 == 0xC0:
                    j += 1
                P.add('orphan-secondary', f'{shown}: {j - i} in-use secondary entr{"y" if j - i == 1 else "ies"} '
                      f'(type 0x{t:02X}) at entry {i} outside any entry set')
                i = j
                continue
            if t == 0x85:
                i = self.file_set(path, data, i, n, depth, stack)
                continue
            if t in (0x81, 0x82, 0x83):
                if path:
                    P.add('bpb', f'{shown}: critical primary entry 0x{t:02X} outside the root directory')
                elif t == 0x81:
                    self.bitmap_entry(data[i * 32:i * 32 + 32])
                elif t == 0x82:
                    self.upcase_entry(data[i * 32:i * 32 + 32])
                i += 1          # allocation bitmap, up-case table and volume label have no secondaries
                continue
            sc, j = data[i * 32 + 1], i + 1
            while j <= i + sc and j < n and data[j * 32] & 0xC0 == 0xC0:
                j += 1
            if not t & 0x20:
                P.add('bpb', f'{shown}: unknown critical primary entry type 0x{t:02X} at entry {i}')
            i = j               # benign primary (volume GUID, TexFAT padding, vendor): skip its set

    def bitmap_entry(self, e):
        """[exFAT] "Allocation Bitmap Directory Entry": BitmapFlags bit 0 selects the first/second bitmap."""
        idx, fc, dl = e[1] & 1, u32(e, 20), u64(e, 24)
        if idx in self.bitmaps:
            self.P.add('bpb', f'second allocation bitmap entry with BitmapFlags {idx}')
            return
        oid = self.new_object(f'<allocation bitmap {idx}>')
        need = (self.clusters + 7) // 8
        if dl < need:
            self.P.add('bpb', f'allocation bitmap DataLength {dl} < {need}')
        clusters, complete = self.follow(oid, fc) if 2 <= fc <= self.maxc else ([], False)
        if not clusters:
            self.P.add('bad-chain', f'allocation bitmap first cluster {fc} out of range')
        elif complete and len(clusters) != (dl + self.cb - 1) // self.cb:
            self.P.add('chain-size', f'allocation bitmap: {len(clusters)} cluster(s) for DataLength {dl}')
        self.bitmaps[idx] = clusters

    def upcase_entry(self, e):
        """[exFAT] "Up-case Table Directory Entry"."""
        if self.upcase is not None:
            return
        fc, dl, want = u32(e, 20), u64(e, 24), u32(e, 4)
        oid = self.new_object('<up-case table>')
        clusters, complete = self.follow(oid, fc) if 2 <= fc <= self.maxc else ([], False)
        self.upcase = []
        if not clusters or not 2 <= dl <= 131072 or dl & 1:
            self.P.add('upcase', f'up-case table FirstCluster {fc} / DataLength {dl} invalid')
            return
        if complete and len(clusters) != (dl + self.cb - 1) // self.cb:
            self.P.add('chain-size', f'up-case table: {len(clusters)} cluster(s) for DataLength {dl}')
        data = self.read_clusters(clusters, dl)
        got = table_checksum(data)
        if got != want:
            self.P.add('upcase', f'up-case TableChecksum 0x{want:08X} but the table sums to 0x{got:08X}')
        self.upcase = upcase_expand(data)

    def file_set(self, path, data, i, n, depth, stack):
        """One File directory entry set ([exFAT] "File Directory Entry", "Stream Extension
        Directory Entry", "File Name Directory Entry"). Returns the index
        of the entry after the set (after the in-use secondaries actually present when the set is broken)."""
        P, shown = self.P, path or '/'
        o = i * 32
        sc, j = data[o + 1], i + 1
        while j <= i + sc and j < n and data[j * 32] & 0xC0 == 0xC0:
            j += 1
        got = j - i - 1
        why = None
        if not 2 <= sc <= 18:
            why = f'SecondaryCount {sc} not in 2..18'
        elif got < sc:
            why = f'SecondaryCount {sc} but only {got} in-use secondary entries follow'
        stream = data[o + 32:o + 64] if got >= 1 and data[o + 32] == 0xC0 else None
        names = 0
        while 1 + names < got and data[o + 64 + names * 32] == 0xC1:
            names += 1
        if stream is None:
            why = why or 'first secondary entry is not a Stream Extension (0xC0)'
        else:
            nl = stream[3]
            need = (nl + 14) // 15
            if not nl or names != need:
                why = why or f'NameLength {nl} needs {need} File Name entries, found {names}'
        for k in range(i + 2 + names, j):
            if not data[k * 32] & 0x20:   # 0xC0/0xC1 are the only critical secondaries defined
                why = why or f'unexpected critical secondary entry 0x{data[k * 32]:02X} at entry {k}'
        units = b''.join(bytes(data[o + 66 + k * 32:o + 96 + k * 32]) for k in range(names))
        if stream is not None:
            units = units[:2 * stream[3]]
        child = path + '/' + units.decode('utf-16-le', 'replace')
        if why:
            child = child.rstrip('\x00')
            P.add('set-broken', f'{shown}: entry set at entry {i} ({child}): {why}')
        elif set_checksum(data[o:o + 32 * (1 + sc)]) != u16(data, o + 2):
            P.add('set-checksum', f'{child}: SetChecksum 0x{u16(data, o + 2):04X} does not match the set '
                  f'(0x{set_checksum(data[o:o + 32 * (1 + sc)]):04X})')
        if stream is None:
            return j
        if not why:
            self.hashes.append((units, u16(stream, 4), child))   # a broken set's name is not trustworthy
        is_dir = u16(data, o + 4) & 0x10
        oid = self.new_object(child)
        clusters, complete = self.allocation(oid, child, stream, is_dir)
        vdl, dl = u64(stream, 8), u64(stream, 24)
        if vdl > dl:
            P.add('chain-size', f'{child}: ValidDataLength {vdl} > DataLength {dl}')
        if is_dir:
            self.record(child, 'd', dl, u32(stream, 20))
            if clusters and clusters[0] not in self.dirs_seen:
                self.dirs_seen.add(clusters[0])
                if depth >= 64:
                    P.add('bad-chain', f'{child}: directory nesting deeper than 64 levels')
                else:
                    stack.append((child, self.read_clusters(clusters, min(dl, len(clusters) * self.cb)), depth + 1))
        else:
            sha = self.hash_clusters(clusters, dl, vdl) if self.want_hash and complete else None
            self.record(child, 'f', dl, u32(stream, 20), sha)
        # Benign secondaries that own clusters (e.g. Vendor Allocation 0xE1), [exFAT] "Generic Secondary DirectoryEntry
        # Template" and "Vendor Allocation Directory Entry".
        for k in range(i + 2 + names, j):
            e = data[k * 32:k * 32 + 32]
            if e[1] & 1 and u64(e, 24):
                self.allocation(self.new_object(f'{child} <secondary 0x{e[0]:02X}>'), child, e, False)
        return j

    def allocation(self, oid, child, e, is_dir):
        """Claim the clusters of a stream/secondary entry: GeneralSecondaryFlags bit 0 AllocationPossible, bit 1
        NoFatChain (contiguous, FAT not used), FirstCluster at 20, DataLength at 24 ([exFAT] "GeneralSecondaryFlags Field",
        "Stream Extension Directory Entry")."""
        P, cb = self.P, self.cb
        flags, fc, dl = e[1], u32(e, 20), u64(e, 24)
        if not flags & 1:
            if fc or dl:
                P.add('chain-size', f'{child}: AllocationPossible clear but FirstCluster {fc} DataLength {dl}')
            elif is_dir:
                P.add('chain-size', f'{child}: directory without clusters')
            return [], True
        if not dl:
            if fc:
                P.add('chain-size', f'{child}: DataLength 0 but FirstCluster {fc}')
            if is_dir:
                P.add('chain-size', f'{child}: directory with DataLength 0')
            return [], True
        if not fc:
            P.add('chain-size', f'{child}: DataLength {dl} but FirstCluster 0')
            return [], False
        need = (dl + cb - 1) // cb
        if flags & 2:
            clusters, complete = self.contiguous(oid, fc, min(need, self.clusters + 1))
            if is_dir and dl % cb:
                P.add('chain-size', f'{child}: directory DataLength {dl} is not a whole number of clusters')
        else:
            clusters, complete = self.follow(oid, fc)
            if complete and (len(clusters) * cb != dl if is_dir else len(clusters) != need):
                P.add('chain-size', f'{child}: {len(clusters)} cluster(s) in the FAT chain for DataLength {dl}')
        return clusters, complete

    def check_names(self):
        if self.upcase is None:
            self.P.add('upcase', 'no up-case table directory entry (0x82) in the root directory')
            return
        if not self.upcase:
            return          # already reported as unusable
        for units, want, child in self.hashes:
            got = name_hash(units, self.upcase)
            if got != want:
                self.P.add('name-hash', f'{child}: NameHash 0x{want:04X}, computed 0x{got:04X}')

    def check_bitmap(self, active):
        """[exFAT] "Allocation Bitmap" (cluster heap structure): bit i of the bitmap stands for cluster i + 2, set = allocated."""
        P, o = self.P, self.out
        clusters = self.bitmaps.get(active)
        if clusters is None:
            P.add('bpb', f'no allocation bitmap directory entry (0x81) with BitmapFlags {active} in the root')
            return
        n = self.clusters
        bits = self.read_clusters(clusters, (n + 7) // 8)
        bits = bits + bytes((n + 7) // 8 - len(bits))
        o['free_clusters'] = n - bin(int.from_bytes(bits, 'little') & ((1 << n) - 1)).count('1')
        owner, fat, bad = self.owner, self.fat, self.bad
        unmarked, lost = {}, []
        for c in range(2, n + 2):
            k = c - 2
            used = bits[k >> 3] >> (k & 7) & 1
            w = owner[c]
            if w and not used:
                unmarked.setdefault(w, []).append(c)
            elif used and not w and fat[c] != bad:
                lost.append(c)
        for w, cs in unmarked.items():
            head = ', '.join(str(c) for c in cs[:8])
            P.add('used-free', f'{self.objects[w]}: {len(cs)} cluster(s) clear in the allocation bitmap: {head}'
                  + (' ...' if len(cs) > 8 else ''))
        self.report_lost(lost)


def check_image(path, opts):
    """Check one image file and return the result object (raises Unreadable if the file cannot be read)."""
    img = Image(path)
    try:
        P = Problems()
        layout, lba = discover(img, P)
        vol = None
        if lba is not None:
            s = img.read(lba * LBA, 512)
            if s[3:11] == b'EXFAT   ':         # exFAT is recognised by its FileSystemName ([exFAT] "FileSystemName Field")
                vol = ExFatVolume(img, P, lba, opts)
            elif is_vbr(s):
                vol = FatVolume(img, P, lba, opts)
            else:
                P.add('bpb', f'no FAT/exFAT boot sector at LBA {lba}')
        if vol is None:
            vol = Volume(img, P, lba, opts)
        else:
            vol.check()
        out = vol.out
        out['layout'] = layout
        out['problems'] = P.items
        out['counts'] = P.counts
        if vol.files is not None:
            out['files'] = vol.files
        return out
    finally:
        img.close()


def emit(obj):
    line = json.dumps(obj, ensure_ascii=False, separators=(',', ':'))
    sys.stdout.buffer.write(line.encode('utf-8', 'replace') + b'\n')
    sys.stdout.buffer.flush()


def main(argv):
    flags = {a for a in argv if a.startswith('--')}
    paths = [a for a in argv if not a.startswith('--')]
    serve = '--serve' in flags
    if flags - {'--hash', '--list', '--serve'} or (paths if serve else len(paths) != 1):
        sys.stderr.write(__doc__)
        return 2
    opts = {'hash': '--hash' in flags, 'list': '--list' in flags}
    if not serve:
        try:
            res = check_image(paths[0], opts)
        except Exception as e:          # Unreadable, or an internal error on a pathological image
            emit({'error': str(e) if isinstance(e, Unreadable) else f'{type(e).__name__}: {e}', 'image': paths[0]})
            return 2
        res['image'] = paths[0]
        emit(res)
        return 1 if res['problems'] else 0
    # Coprocess mode: one request line in, exactly one JSON line out, nothing else ever on stdout.
    stdin = sys.stdin.buffer
    while True:
        line = stdin.readline()
        if not line:
            return 0
        raw = line.rstrip(b'\r\n')
        name = raw.decode('utf-8', 'replace')
        try:
            res = check_image(raw, opts) if raw else {'error': 'empty request'}
        except Exception as e:
            res = {'error': str(e) if isinstance(e, Unreadable) else f'{type(e).__name__}: {e}'}
        res['image'] = name
        emit(res)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
