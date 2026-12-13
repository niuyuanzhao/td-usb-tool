#!/usr/bin/env python3
"""Host-only generic FAT12/package tests; all scratch files stay in build.nosync."""

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build.nosync" / "pack-host"
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "tools"))
from gen_profile import build_files_image, build_image  # noqa: E402
import pack_profile as packer  # noqa: E402
from test_profile import IMAGE_SHA256, fat_entry, parse_directory  # noqa: E402


def decode_directory(root):
    """Decode both NULL-terminated and exactly-filled legal VFAT slot sequences."""
    records = []
    pending = []
    for position in range(0, len(root), 32):
        entry = root[position:position + 32]
        if entry[0] == 0:
            if pending or any(root[position:]):
                raise ValueError("Unterminated LFN or nonzero unused root entries")
            return records
        if entry[11] == 0x0F:
            pending.append(entry)
            continue
        # Reuse the unchanged legacy parser for each short record and validate
        # the generic LFN sequence here (the legacy decoder requires NULL).
        record = parse_directory(entry + bytes(32))[0]
        if pending:
            checksum = 0
            for byte in entry[:11]:
                checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xFF
            for index, slot in enumerate(pending):
                ordinal = len(pending) - index
                if (slot[0] != (ordinal | (0x40 if not index else 0)) or slot[12] != 0
                        or slot[13] != checksum or slot[26:28] != bytes(2)):
                    raise ValueError("Invalid LFN sequence/checksum/type/cluster")
            units = []
            for slot in reversed(pending):
                units.extend(struct.unpack("<13H", slot[1:11] + slot[14:26] + slot[28:32]))
            if 0 in units:
                end = units.index(0)
                if any(unit != 0xFFFF for unit in units[end + 1:]):
                    raise ValueError("Invalid LFN padding")
                units = units[:end]
            if not 1 <= len(units) <= 255 or 0xFFFF in units:
                raise ValueError("Invalid LFN length or filler")
            record["name"] = struct.pack("<%dH" % len(units), *units).decode("utf-16le")
            record["lfn_slots"] = len(pending)
            pending = []
        records.append(record)
    raise ValueError("Missing root-directory end marker")


def decode_image(test, image):
    """Check BPB, both FATs, VFAT slots, chains, padding, and exact file bytes."""
    test.assertIn(len(image), (65536, 131072))
    test.assertEqual(image[510:512], b"\x55\xaa")
    sector_size, cluster_size, reserved, fat_count, root_count, sectors = struct.unpack_from(
        "<HBHBHH", image, 11)
    test.assertEqual((sector_size, cluster_size, reserved, fat_count, root_count),
                     (512, 1, 1, 2, 32))
    test.assertEqual(sectors * sector_size, len(image))
    fat_sectors = struct.unpack_from("<H", image, 22)[0]
    test.assertEqual(fat_sectors, 1)
    root_sector = reserved + fat_count * fat_sectors
    data_sector = root_sector + (root_count * 32 + 511) // 512
    test.assertLess(sectors - data_sector, 4085)
    fat = image[reserved * 512:(reserved + fat_sectors) * 512]
    test.assertEqual(fat, image[(reserved + fat_sectors) * 512:root_sector * 512])
    test.assertEqual(fat_entry(fat, 0), 0xFF8)
    test.assertEqual(fat_entry(fat, 1), 0xFFF)
    records = decode_directory(image[root_sector * 512:data_sector * 512])
    labels = [record for record in records if record["attributes"] & 0x08]
    test.assertEqual(len(labels), 1)
    test.assertEqual(labels[0]["short_name"], image[43:54])
    files = {}
    used = set()
    for record in records:
        if record["attributes"] & 0x08:
            continue
        test.assertEqual(record["attributes"], 0x01)
        chunks = []
        cluster = record["cluster"]
        expected_clusters = (record["size"] + 511) // 512
        if not expected_clusters:
            test.assertEqual(cluster, 0)
        for _ in range(expected_clusters):
            test.assertGreaterEqual(cluster, 2)
            test.assertLess(cluster, sectors - data_sector + 2)
            test.assertNotIn(cluster, used, "Loop or cross-linked cluster")
            used.add(cluster)
            start = (data_sector + cluster - 2) * 512
            chunks.append(image[start:start + 512])
            cluster = fat_entry(fat, cluster)
        if expected_clusters:
            test.assertEqual(cluster, 0xFFF)
        content = b"".join(chunks)
        test.assertEqual(content[record["size"]:], bytes(len(content) - record["size"]))
        files[record["name"]] = content[:record["size"]]
    for cluster in range(2, sectors - data_sector + 2):
        if cluster not in used:
            test.assertEqual(fat_entry(fat, cluster), 0)
            start = (data_sector + cluster - 2) * 512
            test.assertEqual(image[start:start + 512], bytes(512))
    return files, [record for record in records if not record["attributes"] & 0x08]


class FilesImageTests(unittest.TestCase):
    def test_original_builtin_digest_unchanged(self):
        self.assertEqual(hashlib.sha256(build_image()).hexdigest(), IMAGE_SHA256)

    def test_83_lfn_unicode_empty_and_opaque_contents(self):
        files = {
            "README.TXT": b"Configuration only\r\n",
            "PROFILE.JSON": b'{"enabled":false}\n',
            "Autounattend.xml": b"<example>opaque bytes, not interpreted</example>\n",
            "IMAGE": b"Not a volume-label entry",
            "empty.cfg": b"",
            "配置😀.json": bytes(range(256)) * 3,
            "thirteenchars": b"13 UTF-16 units exactly fill one LFN slot",
        }
        for size in (65536, 131072):
            with self.subTest(size=size):
                image = build_files_image(files, size=size)
                actual, records = decode_image(self, image)
                self.assertEqual(actual, files)
                for name, content in files.items():
                    self.assertEqual(hashlib.sha256(actual[name]).digest(),
                                     hashlib.sha256(content).digest())
                by_name = {record["name"]: record for record in records}
                self.assertEqual(len(records), len(files))
                self.assertEqual(by_name["README.TXT"]["lfn_slots"], 0)
                self.assertEqual(by_name["PROFILE.JSON"]["short_name"], b"PROFIL~1JSO")
                self.assertEqual(by_name["PROFILE.JSON"]["lfn_slots"], 1)
                self.assertGreater(by_name["Autounattend.xml"]["lfn_slots"], 0)
                self.assertEqual(by_name["empty.cfg"]["cluster"], 0)
                self.assertEqual(by_name["thirteenchars"]["lfn_slots"], 1)

    def test_deterministic_alias_collisions_and_literal_reservations(self):
        names = ["long configuration a.json", "long configuration b.json", "LONGCO~1.JSO",
                 "profile.json", "PROFILE.JSO", "PROFIL~1.JSO", "tdprofile", "中.json", "文.json"]
        files = {name: name.encode("utf-8") for name in names}
        image = build_files_image(files)
        self.assertEqual(image, build_files_image(dict(reversed(list(files.items())))))
        actual, records = decode_image(self, image)
        self.assertEqual(actual, files)
        aliases = [record["short_name"] for record in records]
        self.assertEqual(len(aliases), len(set(aliases)))
        self.assertNotIn(image[43:54], aliases)
        by_name = {record["name"]: record for record in records}
        self.assertEqual(by_name["LONGCO~1.JSO"]["short_name"], b"LONGCO~1JSO")
        self.assertEqual(by_name["PROFIL~1.JSO"]["short_name"], b"PROFIL~1JSO")
        self.assertNotEqual(by_name["profile.json"]["short_name"], b"PROFIL~1JSO")
        # Fifteen one-slot LFNs fit exactly; shared prefixes exercise ~10 and
        # beyond without running into the 32-slot root-directory limit first.
        colliding = {"ABCDEF%02d.JSON" % index: b"" for index in range(15)}
        _, records = decode_image(self, build_files_image(colliding))
        aliases = [record["short_name"] for record in records]
        self.assertEqual(len(aliases), len(set(aliases)))
        self.assertIn(b"ABCDE~10JSO", aliases)

    def test_content_based_volume_id_label_and_explicit_override(self):
        files = {"A.TXT": b"a", "B.TXT": b"b"}
        image = build_files_image(files)
        self.assertEqual(image, build_files_image(dict(reversed(list(files.items())))))
        original_id = image[39:43]
        variants = [({**files, "A.TXT": b"c"}, {}),
                    ({"C.TXT": b"a", "B.TXT": b"b"}, {}),
                    (files, {"label": "OTHER"}), (files, {"size": 131072})]
        for changed, kwargs in variants:
            with self.subTest(kwargs=kwargs, files=changed):
                self.assertNotEqual(build_files_image(changed, **kwargs)[39:43], original_id)
        explicit = build_files_image(files, label="example", volume_id=0x12345678)
        self.assertEqual(explicit[39:43], b"\x78\x56\x34\x12")
        self.assertEqual(explicit[43:54], b"EXAMPLE    ")
        decode_image(self, explicit)
        for label in ("", "a" * 12, "bad/name", "BAD:VOL", "bad\n", " spaced", "é", b"LABEL"):
            with self.subTest(label=label), self.assertRaises(ValueError):
                build_files_image(files, label=label)
        for volume_id in (-1, 2**32, True, "1"):
            with self.subTest(volume_id=volume_id), self.assertRaises(ValueError):
                build_files_image(files, volume_id=volume_id)

    def test_invalid_names_duplicate_case_and_types(self):
        bad = ["", ".", "..", "../outside", "sub/file.txt", "sub\\file.txt", "/absolute",
               "C:drive.txt", "bad<name", "bad>name", 'bad"name', "bad|name", "bad?name",
               "bad*name", "trailing.", "trailing ", "nul", "NUL.txt", "CON", "con .txt",
               "AUX.cfg", "PRN", "COM1.log", "LPT9", "COM¹.txt", "CONIN$", "CONOUT$",
               "a\x00b", "a\nb", "a\x1fb", "a\x7fb", "a\x85b", "a‮b", "a\ud800b",
               "a￾b", "a￿b",
               "a" * 256, "😀" * 128, 3, b"A.TXT"]
        for name in bad:
            with self.subTest(name=repr(name)), self.assertRaises(ValueError):
                build_files_image({name: b"x"})
        for files in ({"A.TXT": b"a", "a.txt": b"b"}, {"Straße": b"a", "STRASSE": b"b"},
                      {"ı.txt": b"a", "I.TXT": b"b"}, {"A.TXT": "text"},
                      {"A.TXT": bytearray(b"x")}, [("A.TXT", b"x")]):
            with self.subTest(files=repr(files)), self.assertRaises(ValueError):
                build_files_image(files)
        # Maximum VFAT length, internal spaces, and several dots remain legal.
        files = {"a" * 255: b"x", "two words.v1.json": b"x"}
        self.assertEqual(decode_image(self, build_files_image(files))[0], files)

    def test_data_capacity_rounded_per_file_and_image_sizes(self):
        for size in (65536, 131072):
            capacity = size - 5 * 512
            image = build_files_image({"FULL.BIN": b"x" * capacity}, size=size)
            self.assertEqual(decode_image(self, image)[0]["FULL.BIN"], b"x" * capacity)
            for files in ({"FULL.BIN": b"x" * (capacity + 1)},
                          {"A": b"x" * (capacity - 1), "B": b"b"}):
                with self.subTest(size=size), self.assertRaisesRegex(ValueError, "data area"):
                    build_files_image(files, size=size)
        for size in (0, 32768, 65537, 262144, True, "65536", 65536.0):
            with self.subTest(size=size), self.assertRaises(ValueError):
                build_files_image({}, size=size)
        self.assertEqual(decode_image(self, build_files_image({}))[0], {})

    def test_root_capacity_counts_label_lfn_and_end_marker(self):
        files = {"F%02d.TXT" % index: b"" for index in range(30)}
        self.assertEqual(len(decode_image(self, build_files_image(files))[0]), 30)
        with self.assertRaisesRegex(ValueError, "32 entries"):
            build_files_image({**files, "F30.TXT": b""})
        files = {"F%02d.TXT" % index: b"" for index in range(28)}
        files["PROFILE.JSON"] = b""  # One LFN slot plus one short entry.
        self.assertEqual(len(decode_image(self, build_files_image(files))[0]), 29)
        with self.assertRaisesRegex(ValueError, "32 entries"):
            build_files_image({**files, "EXTRA": b""})


class PackageTests(unittest.TestCase):
    def setUp(self):
        BUILD.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="case-", dir=BUILD)
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name)
        self.source = self.work / "source"
        self.source.mkdir()
        (self.source / "README.TXT").write_bytes(b"Inert configuration\n")
        (self.source / "PROFILE.JSON").write_bytes(b'{"enabled":false}\n')
        self.output = self.work / "output"

    def pack(self, **kwargs):
        arguments = dict(source=self.source, profile_id="test-1", name="Test package",
                         output=self.output)
        arguments.update(kwargs)
        return packer.pack_profile(**arguments)

    def cli(self, *arguments, success=True, env=None):
        result = subprocess.run([sys.executable, "-B", str(ROOT / "tools" / "pack_profile.py"),
                                 *map(str, arguments)], cwd=ROOT, capture_output=True, text=True,
                                env=env)
        self.assertEqual(result.returncode, 0 if success else 2, result.stdout + result.stderr)
        return result

    def cli_args(self):
        return [self.source, "--id", "test-1", "--name", "Test package", "--output", self.output]

    def snapshot(self):
        return {path.name: (path.read_bytes(), path.stat().st_mtime_ns)
                for path in self.output.iterdir()}

    def test_manifest_exact_schema_file_hashes_and_no_extra_output(self):
        self.assertTrue(self.pack())
        self.assertEqual({path.name for path in self.output.iterdir()}, {"config.img", "profile.json"})
        image = (self.output / "config.img").read_bytes()
        manifest = json.loads((self.output / "profile.json").read_bytes())
        self.assertEqual(manifest, {
            "version": 1, "id": "test-1", "name": "Test package", "image": "config.img",
            "sha256": hashlib.sha256(image).hexdigest(), "size": 65536,
        })
        self.assertRegex(manifest["sha256"], r"^[0-9a-f]{64}$")
        files = decode_image(self, image)[0]
        self.assertEqual(files, {path.name: path.read_bytes() for path in self.source.iterdir()})
        self.assertEqual(set(self.work.iterdir()), {self.source, self.output})

    def test_idempotent_unchanged_and_conflicting_output_never_clobbered(self):
        self.pack()
        before = self.snapshot()
        self.assertFalse(self.pack())
        self.assertEqual(before, self.snapshot())
        with self.assertRaises(FileExistsError):
            self.pack(name="Changed name")
        self.assertEqual(before, self.snapshot())
        (self.source / "README.TXT").write_bytes(b"Changed")
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(before, self.snapshot())
        extra = self.output / "KEEP.TXT"
        extra.write_bytes(b"keep")
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(extra.read_bytes(), b"keep")

    def test_empty_partial_and_file_output_conflicts(self):
        self.output.mkdir()
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(list(self.output.iterdir()), [])
        sentinel = self.output / "config.img"
        sentinel.write_bytes(b"keep")
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(sentinel.read_bytes(), b"keep")
        sentinel.unlink()
        self.output.rmdir()
        self.output.write_bytes(b"ordinary file")
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(self.output.read_bytes(), b"ordinary file")

    def test_validation_is_all_or_nothing(self):
        invalid = [dict(profile_id=value) for value in
                   ("", "builtin", "UPPER", "../escape", "x" * 32, "a.b", "a b")]
        invalid += [dict(name=value) for value in ("", "x" * 64, "bad\n", "é", "bad\x7f")]
        invalid += [dict(size=1), dict(size=True), dict(source=self.work / "missing")]
        nested_output = self.work / "not-created" / "package"
        for kwargs in invalid:
            with self.subTest(kwargs=kwargs), self.assertRaises((ValueError, OSError)):
                self.pack(output=nested_output, **kwargs)
            self.assertFalse(nested_output.parent.exists())
        (self.source / "too-large.bin").write_bytes(bytes(65536))
        with self.assertRaisesRegex(ValueError, "data area"):
            self.pack()
        self.assertFalse(self.output.exists())
        (self.source / "too-large.bin").unlink()
        (self.source / "nested").mkdir()
        with self.assertRaises(ValueError):
            self.pack()
        self.assertFalse(self.output.exists())
        (self.source / "nested").rmdir()
        (self.source / "bad:name").write_bytes(b"x")
        with self.assertRaises(ValueError):
            self.pack()
        self.assertFalse(self.output.exists())

    def test_rollback_if_second_output_write_fails(self):
        original_open = Path.open

        def injected_open(path, *args, **kwargs):
            if path == self.output / "profile.json" and args == ("xb",):
                raise OSError("Injected second-file failure")
            return original_open(path, *args, **kwargs)

        with mock.patch.object(Path, "open", injected_open):
            with self.assertRaisesRegex(OSError, "Injected"):
                self.pack()
        self.assertFalse(self.output.exists())
        self.assertEqual(set(self.work.iterdir()), {self.source})

    def test_symlink_source_files_output_and_ancestors_refused(self):
        target = self.work / "outside.txt"
        target.write_bytes(b"do not follow")
        link = self.source / "LINK.TXT"
        link.symlink_to(target)
        with self.assertRaises(ValueError):
            self.pack()
        self.assertFalse(self.output.exists())
        link.unlink()
        source_link = self.work / "source-link"
        source_link.symlink_to(self.source, target_is_directory=True)
        with self.assertRaises(ValueError):
            self.pack(source=source_link)
        output_link = self.work / "output-link"
        output_link.symlink_to(self.work / "missing", target_is_directory=True)
        with self.assertRaises(ValueError):
            self.pack(output=output_link)
        with self.assertRaises(ValueError):
            self.pack(output=source_link / "new")
        self.assertFalse((self.source / "new").exists())
        self.pack()
        (self.output / "config.img").unlink()
        (self.output / "config.img").symlink_to(target)
        with self.assertRaises(FileExistsError):
            self.pack()
        self.assertEqual(target.read_bytes(), b"do not follow")

    def test_source_output_overlap_refused(self):
        for output in (self.source, self.source / "generated", self.work):
            with self.subTest(output=output), self.assertRaises(ValueError):
                self.pack(output=output)
        self.assertFalse((self.source / "generated").exists())

    def test_cli_default_128k_determinism_and_errors(self):
        result = self.cli(*self.cli_args())
        self.assertIn("Created", result.stdout)
        before = self.snapshot()
        self.assertIn("Unchanged", self.cli(*self.cli_args()).stdout)
        self.assertEqual(before, self.snapshot())
        output128 = self.work / "output128"
        self.cli(*self.cli_args()[:-1], output128, "--size", 131072)
        image = (output128 / "config.img").read_bytes()
        self.assertEqual(len(image), 131072)
        self.assertEqual(json.loads((output128 / "profile.json").read_bytes())["size"], 131072)
        self.assertEqual(decode_image(self, image)[0], decode_image(
            self, (self.output / "config.img").read_bytes())[0])
        for index, seed in enumerate(("1", "987654")):
            env = os.environ.copy()
            env.update(PYTHONHASHSEED=seed, TZ="UTC0" if not index else "EST5EDT",
                       SOURCE_DATE_EPOCH=str(index))
            output = self.work / ("deterministic-%d" % index)
            self.cli(*self.cli_args()[:-1], output, env=env)
            self.assertEqual({path.name: path.read_bytes() for path in output.iterdir()},
                             {name: value[0] for name, value in before.items()})
        self.cli(*self.cli_args(), "--size", 1, success=False)
        self.cli(*self.cli_args(), "--id", "builtin", success=False)
        self.assertEqual(before, self.snapshot())

    def test_examples_only_two_inert_files_and_cli_packages(self):
        images = []
        for example, size in (("demo-a", 65536), ("demo-b", 131072)):
            source = ROOT / "examples" / "profiles" / example
            self.assertEqual({path.name for path in source.iterdir()}, {"README.TXT", "PROFILE.JSON"})
            profile = json.loads((source / "PROFILE.JSON").read_bytes())
            self.assertEqual(profile["execution"], {"actions": [], "enabled": False})
            self.assertFalse(profile["safety"]["contains_host_data"])
            self.assertFalse(profile["safety"]["contains_secrets"])
            output = self.work / example
            self.cli(source, "--id", example, "--name", "Demo " + example[-1].upper(),
                     "--output", output, "--size", size)
            image = (output / "config.img").read_bytes()
            self.assertEqual(len(image), size)
            self.assertEqual(decode_image(self, image)[0],
                             {path.name: path.read_bytes() for path in source.iterdir()})
            images.append(image)
        self.assertNotEqual(images[0][39:43], images[1][39:43])


if __name__ == "__main__":
    unittest.main(verbosity=2)
