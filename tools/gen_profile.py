#!/usr/bin/env python3
"""Generate deterministic, read-only FAT12 images using only the standard library.

build_image() preserves the original 64 KiB explanatory volume byte for byte.
build_files_image(files, label='TDPROFILE', size=65536, volume_id=None) packs a
flat mapping of filenames to bytes. It does not interpret file contents. Its
default volume ID is derived from the sorted names, contents, label, and size.
Neither API reads the host, environment, clock, or input files.
"""

import argparse
from collections.abc import Mapping
import hashlib
import json
from pathlib import Path
import struct
import unicodedata


SECTOR_SIZE = 512
SECTOR_COUNT = 128
RESERVED_SECTORS = 1
FAT_COUNT = 2
SECTORS_PER_FAT = 1
ROOT_ENTRIES = 32
ROOT_SECTORS = ROOT_ENTRIES * 32 // SECTOR_SIZE
DATA_SECTOR = RESERVED_SECTORS + FAT_COUNT * SECTORS_PER_FAT + ROOT_SECTORS
VOLUME_LABEL = b"TDPROFILE  "
VOLUME_ID = 0x54445031
FAT_DATE = 0x0021  # 1980-01-01; all times are fixed at 00:00:00.


README_TEXT = (
    "TDPROFILE - read-only explanatory profile\r\n"
    "========================================\r\n"
    "\r\n"
    "This deterministic 64 KiB FAT12 volume is an example configuration\r\n"
    "document, not an installer, boot disk, answer file, or executable.\r\n"
    "Connecting or reading it does not authorize any action on a host.\r\n"
    "\r\n"
    "Files\r\n"
    "  README.TXT   This explanation.\r\n"
    "  PROFILE.JSON A versioned, non-executing example profile.\r\n"
    "\r\n"
    "The JSON schema identifier is urn:tdprofile:explanatory:1.\r\n"
    "schema_version and profile_version are both 1. The stable profile_id\r\n"
    "is example-readonly-v1. The identifier is an example, not a device ID.\r\n"
    "\r\n"
    "Safety\r\n"
    "  Execution is disabled and the actions list is empty.\r\n"
    "  There are no host-specific settings, credentials, or secrets.\r\n"
    "  There are no target disks, partition changes, or disk-wipe actions.\r\n"
    "  No autorun files, scripts, binaries, or installation answers exist.\r\n"
    "\r\n"
    "The component provides reads only. The USB MSC integration must also\r\n"
    "report write protection and reject write commands; file attributes\r\n"
    "alone cannot enforce transport-level write protection.\r\n"
    "\r\n"
    "Source reference: components/td_profile/README.md in this project.\r\n"
)


def _files():
    profile = {
        "$schema": "urn:tdprofile:explanatory:1",
        "description": (
            "An explanatory example only, not an installer answer file. "
            "Reading this profile does not authorize changes to a host."
        ),
        "execution": {"actions": [], "enabled": False},
        "profile_id": "example-readonly-v1",
        "profile_name": "Read-only explanatory example",
        "profile_version": 1,
        "safety": {
            "contains_host_data": False,
            "contains_secrets": False,
            "disk_operations": [],
            "read_only": True,
        },
        "schema_version": 1,
    }
    # PROFILE.JSON needs a VFAT long-name entry: JSON is not an 8.3 extension.
    return (
        ("README.TXT", b"README  TXT", README_TEXT.encode("ascii")),
        (
            "PROFILE.JSON",
            b"PROFIL~1JSO",
            (json.dumps(profile, indent=2, sort_keys=True, ensure_ascii=True) + "\n").encode("ascii"),
        ),
    )


def _set_fat12(fat, cluster, value):
    position = cluster + cluster // 2
    if cluster & 1:
        fat[position] = (fat[position] & 0x0F) | ((value & 0x0F) << 4)
        fat[position + 1] = (value >> 4) & 0xFF
    else:
        fat[position] = value & 0xFF
        fat[position + 1] = (fat[position + 1] & 0xF0) | ((value >> 8) & 0x0F)


def _directory_entry(short_name, attributes, cluster, size):
    if len(short_name) != 11:
        raise ValueError("A FAT short name must contain exactly 11 bytes")
    entry = bytearray(32)
    entry[:11] = short_name
    entry[11] = attributes
    for offset in (16, 18, 24):  # Creation, access, and modification dates.
        struct.pack_into("<H", entry, offset, FAT_DATE)
    struct.pack_into("<H", entry, 26, cluster)
    struct.pack_into("<I", entry, 28, size)
    return bytes(entry)


def _lfn_entries(name, short_name):
    short_display = short_name[:8].decode("ascii").rstrip()
    extension = short_name[8:].decode("ascii").rstrip()
    if extension:
        short_display += "." + extension
    if name == short_display:
        return []

    checksum = 0
    for byte in short_name:
        checksum = (((checksum & 1) << 7) | (checksum >> 1)) + byte
        checksum &= 0xFF

    encoded = name.encode("utf-16le")
    units = list(struct.unpack("<" + "H" * (len(encoded) // 2), encoded))
    if not units or len(units) > 255:
        raise ValueError("A FAT long name must contain 1 to 255 UTF-16 units")
    # Exact multiples of 13 fill their final slot without a terminator; do not
    # add a redundant, empty LFN slot. Other lengths use NULL then 0xFFFF padding.
    if len(units) % 13:
        units.append(0)
        units.extend([0xFFFF] * ((-len(units)) % 13))
    count = len(units) // 13
    entries = []
    for ordinal in range(count, 0, -1):
        entry = bytearray(32)
        entry[0] = ordinal | (0x40 if ordinal == count else 0)
        entry[11] = 0x0F
        entry[13] = checksum
        fragment = struct.pack("<13H", *units[(ordinal - 1) * 13 : ordinal * 13])
        entry[1:11] = fragment[:10]
        entry[14:26] = fragment[10:22]
        entry[28:32] = fragment[22:26]
        entries.append(bytes(entry))
    return entries


SUPPORTED_SIZES = (65536, 131072)
_SHORT_CHARS = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%'-_@~`!(){}^#&")
_INVALID_CHARS = frozenset('<>:"/\\|?*')
_RESERVED_NAMES = frozenset(
    ("CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$")
    + tuple(prefix + digit for prefix in ("COM", "LPT") for digit in "123456789¹²³")
)


def validate_filename(name):
    """Reject paths and names unsuitable for a flat, Windows-compatible VFAT root."""
    if not isinstance(name, str) or not name or name in (".", ".."):
        raise ValueError("A filename must be a nonempty flat name, not '.' or '..'")
    if name[-1] in " ." or any(
        char in _INVALID_CHARS or ord(char) in (0xFFFE, 0xFFFF)
        or unicodedata.category(char) in ("Cc", "Cf", "Cs")
        for char in name
    ):
        raise ValueError("Invalid Windows filename: %r" % name)
    if name.split(".", 1)[0].rstrip(" .").upper() in _RESERVED_NAMES:
        raise ValueError("Reserved Windows filename: %r" % name)
    if len(name.encode("utf-16le")) // 2 > 255:
        raise ValueError("A FAT long name must contain at most 255 UTF-16 units")


def _name_parts(name):
    base, dot, extension = name.rpartition(".")
    return (base, extension) if dot and base else (name, "")


def _short_candidate(name):
    base, extension = _name_parts(name.upper())
    if (1 <= len(base) <= 8 and len(extension) <= 3
            and all(char in _SHORT_CHARS for char in base + extension)):
        return (base.ljust(8) + extension.ljust(3)).encode("ascii")
    return None


def _file_records(files, volume_label):
    if not isinstance(files, Mapping):
        raise ValueError("files must be a mapping of flat filenames to bytes")
    names = []
    seen = set()
    seen_upper = set()
    for name, content in files.items():
        validate_filename(name)
        folded = name.casefold()
        uppercase = name.upper()
        if folded in seen or uppercase in seen_upper:
            raise ValueError("Duplicate case-insensitive filename: %r" % name)
        seen.add(folded)
        seen_upper.add(uppercase)
        if not isinstance(content, bytes):
            raise ValueError("File contents must be bytes: %r" % name)
        names.append(name)
    names.sort(key=lambda name: (name.casefold(), name))
    # Reserve every literal 8.3 spelling before generating aliases, including
    # names which sort after a long name that would otherwise steal their alias.
    candidates = {name: _short_candidate(name) for name in names}
    used = {volume_label}
    used.update(short for short in candidates.values() if short is not None)
    assigned = set()
    records = []
    for name in names:
        short = candidates[name]
        if short is None or short == volume_label or short in assigned:
            base, extension = _name_parts(name.upper())
            base = "".join(char for char in base if char in _SHORT_CHARS) or "FILE"
            extension = "".join(char for char in extension if char in _SHORT_CHARS)[:3]
            serial = 1
            while True:
                suffix = "~%d" % serial
                alias = base[:8 - len(suffix)] + suffix
                short = (alias.ljust(8) + extension.ljust(3)).encode("ascii")
                if short not in used:
                    break
                serial += 1
            used.add(short)
        assigned.add(short)
        records.append((name, short, files[name]))
    return records


def _volume_label(label):
    if (not isinstance(label, str) or not 1 <= len(label) <= 11
            or label != label.strip() or not label.isascii()
            or any(char not in _SHORT_CHARS and char != " " for char in label.upper())):
        raise ValueError("Volume label must be 1 to 11 valid ASCII FAT label characters")
    return label.upper().ljust(11).encode("ascii")


def build_files_image(files, label='TDPROFILE', size=65536, volume_id=None):
    """Return a deterministic 64/128 KiB FAT12 image of flat filename->bytes files.

    Names are validated, sorted, and assigned collision-free 8.3/VFAT entries.
    A content-derived volume ID is used unless an explicit uint32 is supplied.
    ValueError is raised before returning for invalid names, root overflow, or
    sector-rounded data overflow. File contents are never semantically filtered.
    """
    if type(size) is not int or size not in SUPPORTED_SIZES:
        raise ValueError("Image size must be 65536 or 131072 bytes")
    volume_label = _volume_label(label)
    records = _file_records(files, volume_label)
    _validate_capacity(records, size)
    if volume_id is None:
        digest = hashlib.sha256(b"TDPROFILE-FAT12-v1\0")
        digest.update(volume_label)
        digest.update(struct.pack("<I", size))
        for name, _, content in records:
            encoded = name.encode("utf-8")
            digest.update(struct.pack("<II", len(encoded), len(content)))
            digest.update(encoded)
            digest.update(content)
        volume_id = int.from_bytes(digest.digest()[:4], "little")
    if type(volume_id) is not int or not 0 <= volume_id <= 0xFFFFFFFF:
        raise ValueError("volume_id must be an unsigned 32-bit integer")
    return _build_files_image(records, volume_label, size, volume_id)


def _validate_capacity(records, size):
    entry_count = 1 + sum(1 + len(_lfn_entries(name, short)) for name, short, _ in records)
    if entry_count >= ROOT_ENTRIES:
        raise ValueError("The profile directory needs room for an end marker (32 entries)")
    clusters_needed = sum((len(content) + SECTOR_SIZE - 1) // SECTOR_SIZE
                          for _, _, content in records)
    if clusters_needed > size // SECTOR_SIZE - DATA_SECTOR:
        raise ValueError("The profile files exceed the FAT12 data area")


def _build_files_image(records, volume_label, size, volume_id):
    _validate_capacity(records, size)
    sector_count = size // SECTOR_SIZE
    image = bytearray(size)
    image[:3] = b"\xeb\x3c\x90"
    image[3:11] = b"TDPROFIL"
    struct.pack_into("<H", image, 11, SECTOR_SIZE)
    image[13] = 1  # One sector per cluster.
    struct.pack_into("<H", image, 14, RESERVED_SECTORS)
    image[16] = FAT_COUNT
    struct.pack_into("<HH", image, 17, ROOT_ENTRIES, sector_count)
    image[21] = 0xF8
    struct.pack_into("<HHH", image, 22, SECTORS_PER_FAT, 1, 1)
    # Hidden sectors and the 32-bit sector count remain zero.
    image[36] = 0x80
    image[38] = 0x29
    struct.pack_into("<I", image, 39, volume_id)
    image[43:54] = volume_label
    image[54:62] = b"FAT12   "
    # No bootloader or executable payload is included.
    image[510:512] = b"\x55\xaa"

    fat = bytearray(SECTOR_SIZE * SECTORS_PER_FAT)
    _set_fat12(fat, 0, 0xFF8)
    _set_fat12(fat, 1, 0xFFF)
    entries = [_directory_entry(volume_label, 0x08, 0, 0)]
    next_cluster = 2
    for name, short_name, content in records:
        clusters = (len(content) + SECTOR_SIZE - 1) // SECTOR_SIZE
        first_cluster = next_cluster if clusters else 0
        for index in range(clusters):
            cluster = next_cluster + index
            _set_fat12(fat, cluster, 0xFFF if index == clusters - 1 else cluster + 1)
            position = (DATA_SECTOR + cluster - 2) * SECTOR_SIZE
            fragment = content[index * SECTOR_SIZE : (index + 1) * SECTOR_SIZE]
            image[position : position + len(fragment)] = fragment
        next_cluster += clusters
        entries.extend(_lfn_entries(name, short_name))
        entries.append(_directory_entry(short_name, 0x01, first_cluster, len(content)))

    for copy in range(FAT_COUNT):
        position = (RESERVED_SECTORS + copy * SECTORS_PER_FAT) * SECTOR_SIZE
        image[position : position + len(fat)] = fat
    root_position = (RESERVED_SECTORS + FAT_COUNT * SECTORS_PER_FAT) * SECTOR_SIZE
    root = b"".join(entries)
    image[root_position : root_position + len(root)] = root
    return bytes(image)


def build_image():
    """Return the original 65536-byte built-in image, including its fixed ID/order."""
    return _build_files_image(_files(), VOLUME_LABEL, 65536, VOLUME_ID)


def _c_source(image):
    rows = [
        "/* Generated by tools/gen_profile.py; do not edit. */",
        '#include "profile_image.h"',
        "",
        "const uint8_t td_profile_image[] = {",
    ]
    for start in range(0, len(image), 16):
        rows.append("    " + ", ".join("0x%02x" % byte for byte in image[start : start + 16]) + ",")
    rows.extend(
        [
            "};",
            "",
            "const size_t td_profile_image_size = sizeof(td_profile_image);",
            "",
        ]
    )
    return "\n".join(rows)


def _c_header():
    return (
        "/* Generated by tools/gen_profile.py; do not edit. */\n"
        "#ifndef TD_PROFILE_IMAGE_H\n"
        "#define TD_PROFILE_IMAGE_H\n"
        "\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "\n"
        "extern const uint8_t td_profile_image[];\n"
        "extern const size_t td_profile_image_size;\n"
        "\n"
        "#endif\n"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="Write the raw FAT12 .img")
    parser.add_argument("--c-output", type=Path, help="Write generated profile_image.c")
    parser.add_argument("--header-output", type=Path, help="Write generated profile_image.h")
    args = parser.parse_args()
    if args.output is None and args.c_output is None and args.header_output is None:
        parser.error("at least one output path is required")
    if (args.c_output is None) != (args.header_output is None):
        parser.error("--c-output and --header-output must be used together")
    if args.c_output is not None:
        if args.c_output.name != "profile_image.c" or args.header_output.name != "profile_image.h":
            parser.error("C outputs must be named profile_image.c and profile_image.h")
    outputs = [path.resolve() for path in (args.output, args.c_output, args.header_output) if path]
    if len(set(outputs)) != len(outputs):
        parser.error("output paths must be distinct")

    image = build_image()
    for path in (args.output, args.c_output, args.header_output):
        if path is not None:
            path.parent.mkdir(parents=True, exist_ok=True)
    if args.output is not None:
        args.output.write_bytes(image)
    if args.c_output is not None:
        args.c_output.write_bytes(_c_source(image).encode("ascii"))
        args.header_output.write_bytes(_c_header().encode("ascii"))


if __name__ == "__main__":
    main()
