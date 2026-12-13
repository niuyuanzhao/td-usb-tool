#!/usr/bin/env python3
"""Pack a flat configuration directory into a no-clobber host-only profile package.

The output contains config.img and profile.json. Manifest v1 fields are version
(integer 1), id (1..31 lowercase [a-z0-9_-], except builtin), name (1..63 printable
ASCII), image (config.img), sha256 (64 lowercase hex), and size (65536 or 131072).
Contents are opaque bytes: no answer-file, filename-purpose, or semantic filter.
Only the explicitly supplied output directory is written; no device is accessed.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat

from gen_profile import DATA_SECTOR, SECTOR_SIZE, SUPPORTED_SIZES, build_files_image


def _plain_path(path):
    """Keep lexical paths and reject symlink components instead of following them."""
    path = Path(os.path.abspath(os.fspath(path)))
    for component in (*reversed(path.parents), path):
        try:
            mode = component.lstat().st_mode
        except FileNotFoundError:
            continue
        if stat.S_ISLNK(mode):
            raise ValueError("Symlink paths are not supported: %s" % component)
    return path


def _metadata(profile_id, name, size):
    if (not isinstance(profile_id, str)
            or re.fullmatch(r"[a-z0-9_-]{1,31}", profile_id) is None
            or profile_id == "builtin"):
        raise ValueError("id must be 1..31 lowercase [a-z0-9_-] characters, not builtin")
    if (not isinstance(name, str) or not 1 <= len(name) <= 63
            or any(not 0x20 <= ord(char) <= 0x7E for char in name)):
        raise ValueError("name must be 1..63 printable ASCII characters")
    if type(size) is not int or size not in SUPPORTED_SIZES:
        raise ValueError("size must be 65536 or 131072 bytes")


def _read_files(source, size):
    if not source.is_dir():
        raise ValueError("source must be a flat directory of regular files")
    paths = sorted(source.iterdir(), key=lambda path: (path.name.casefold(), path.name))
    capacity = size - DATA_SECTOR * SECTOR_SIZE
    clusters = 0
    for path in paths:
        info = path.lstat()
        if not stat.S_ISREG(info.st_mode):
            raise ValueError("Only regular files are allowed (no symlinks/directories): %s" % path)
        clusters += (info.st_size + SECTOR_SIZE - 1) // SECTOR_SIZE
    if clusters * SECTOR_SIZE > capacity:
        raise ValueError("The profile files exceed the FAT12 data area")
    # Validate all names, case duplicates, aliases, and LFN/root capacity before
    # reading any contents or creating output. Real contents are checked again.
    build_files_image({path.name: b"" for path in paths}, size=size)
    files = {}
    for path in paths:
        flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
        descriptor = os.open(path, flags)
        with os.fdopen(descriptor, "rb") as stream:
            if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
                raise ValueError("Source changed to a non-regular file: %s" % path)
            content = stream.read(capacity + 1)
        if len(content) > capacity:
            raise ValueError("The profile files exceed the FAT12 data area")
        files[path.name] = content
    return files


def _matches(output, contents):
    if not output.is_dir() or output.is_symlink():
        return False
    if {path.name for path in output.iterdir()} != set(contents):
        return False
    for name, data in contents.items():
        path = output / name
        if not stat.S_ISREG(path.lstat().st_mode) or path.read_bytes() != data:
            return False
    return True


def pack_profile(source, profile_id, name, output, size=65536):
    """Create a validated package; return True if created, False if identical.

    All input validation and image construction precede output creation. An
    existing directory is accepted only if both files match exactly, with no
    extras or symlinks. Other existing outputs are never modified. Failed writes
    roll back files created by this call; no incomplete new package is retained.
    """
    _metadata(profile_id, name, size)
    source = _plain_path(source)
    output = _plain_path(output)
    if source == output or source in output.parents or output in source.parents:
        raise ValueError("source and output must not overlap")
    files = _read_files(source, size)
    image = build_files_image(files, size=size)
    manifest = {
        "version": 1,
        "id": profile_id,
        "name": name,
        "image": "config.img",
        "sha256": hashlib.sha256(image).hexdigest(),
        "size": size,
    }
    contents = {
        "config.img": image,
        "profile.json": (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("ascii"),
    }
    if output.exists():
        if _matches(output, contents):
            return False
        raise FileExistsError("Refusing to replace conflicting output: %s" % output)
    output.parent.mkdir(parents=True, exist_ok=True)
    # Exclusive directory creation is the no-clobber boundary, including races.
    output.mkdir()
    created = []
    try:
        for filename, data in contents.items():
            path = output / filename
            with path.open("xb") as stream:
                created.append(path)
                stream.write(data)
    except BaseException:
        for path in reversed(created):
            path.unlink()
        output.rmdir()
        raise
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Flat directory of configuration files")
    parser.add_argument("--id", required=True, dest="profile_id")
    parser.add_argument("--name", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--size", type=int, choices=SUPPORTED_SIZES, default=65536)
    args = parser.parse_args()
    try:
        changed = pack_profile(args.source, args.profile_id, args.name, args.output, args.size)
    except (ValueError, OSError) as error:
        parser.exit(2, "pack_profile: %s\n" % error)
    print("%s: %s" % ("Created" if changed else "Unchanged", args.output))


if __name__ == "__main__":
    main()
