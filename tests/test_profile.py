#!/usr/bin/env python3
"""Host-only FAT12, generator, C API, and CMake tests; no device access."""

import hashlib
import json
import os
from pathlib import Path
import runpy
import shlex
import shutil
import struct
import subprocess
import sys
import unittest


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build.nosync" / "profile-host"
GENERATOR = ROOT / "tools" / "gen_profile.py"
COMPONENT = ROOT / "components" / "td_profile"
IMAGE_SHA256 = "4527dbc0f5ade11be20311b92f0ce4889ec6099ff34a75a7c37698e6c41fe685"


def run(command, **kwargs):
    result = subprocess.run(
        [str(part) for part in command],
        cwd=BUILD,
        capture_output=True,
        text=True,
        **kwargs,
    )
    if result.returncode:
        raise AssertionError(
            "Command failed (%d): %s\n%s%s"
            % (result.returncode, shlex.join([str(part) for part in command]), result.stdout, result.stderr)
        )
    return result


def fat_entry(fat, cluster):
    position = cluster * 3 // 2
    word = int.from_bytes(fat[position : position + 2], "little")
    return (word >> 4 if cluster & 1 else word) & 0xFFF


def parse_directory(root):
    """Independent VFAT decoder; return short records with validated long names."""
    records = []
    pending = []
    for position in range(0, len(root), 32):
        entry = root[position : position + 32]
        if entry[0] == 0:
            if pending or any(root[position:]):
                raise ValueError("Unterminated LFN or nonzero unused root entries")
            return records
        if entry[0] == 0xE5:
            raise ValueError("Unexpected deleted directory entry")
        if entry[11] == 0x0F:
            pending.append(entry)
            continue
        short_name = entry[:11]
        base = short_name[:8].decode("ascii").rstrip()
        extension = short_name[8:].decode("ascii").rstrip()
        name = base + ("." + extension if extension else "")
        lfn_slots = len(pending)
        if pending:
            checksum = 0
            for byte in short_name:
                checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xFF
            units = []
            for index, slot in enumerate(pending):
                ordinal = len(pending) - index
                if slot[0] != (ordinal | (0x40 if index == 0 else 0)):
                    raise ValueError("Invalid LFN ordinal sequence")
                if slot[12] != 0 or slot[13] != checksum or slot[26:28] != b"\0\0":
                    raise ValueError("Invalid LFN checksum, type, or cluster")
            for slot in reversed(pending):
                units.extend(struct.unpack("<13H", slot[1:11] + slot[14:26] + slot[28:32]))
            terminator = units.index(0)
            if any(unit != 0xFFFF for unit in units[terminator + 1 :]):
                raise ValueError("Invalid LFN padding")
            name = struct.pack("<" + "H" * terminator, *units[:terminator]).decode("utf-16le")
            pending = []
        records.append(
            {
                "name": name,
                "short_name": short_name,
                "attributes": entry[11],
                "cluster": struct.unpack_from("<H", entry, 26)[0],
                "size": struct.unpack_from("<I", entry, 28)[0],
                "lfn_slots": lfn_slots,
                "raw": entry,
            }
        )
    raise ValueError("Missing root-directory end marker")


HARNESS = r'''#include "td_profile.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISK_SIZE 65536U

static uint8_t guarded[DISK_SIZE + 2U];
static uint8_t complete[DISK_SIZE];
static const uint8_t *disk;

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

static void check_read(uint32_t lba, uint32_t offset, uint32_t size, int null_buffer)
{
    uint64_t position = (uint64_t)lba * 512U + offset;
    int32_t expected = -1;
    int32_t actual;
    size_t check_size;
    size_t index;

    if (offset < 512U && size <= INT32_MAX && (!null_buffer || size == 0) &&
        position <= DISK_SIZE && (uint64_t)size <= DISK_SIZE - position) {
        expected = (int32_t)size;
    }
    check_size = expected >= 0 ? (size_t)size + 2U : sizeof(guarded);
    memset(guarded, 0xA5, check_size);
    actual = td_profile_read(lba, offset, null_buffer ? NULL : guarded + 1, size);
    if (actual != expected) {
        fprintf(stderr, "Read mismatch: lba=%lu offset=%lu size=%lu null=%d got=%ld expected=%ld\n",
                (unsigned long)lba, (unsigned long)offset, (unsigned long)size,
                null_buffer, (long)actual, (long)expected);
        exit(1);
    }
    if (expected < 0 || null_buffer || size == 0) {
        for (index = 0; index < check_size; ++index) {
            require(guarded[index] == 0xA5, "Rejected/empty read modified buffer");
        }
    } else {
        require(guarded[0] == 0xA5 && guarded[(size_t)size + 1U] == 0xA5,
                "Read overwrote buffer guards");
        require(memcmp(guarded + 1, disk + (size_t)position, size) == 0,
                "Read bytes differ from immutable disk");
    }
}

int main(int argc, char **argv)
{
    static const struct {
        uint32_t lba;
        uint32_t offset;
        uint32_t size;
    } cases[] = {
        {0, 0, 0}, {0, 0, 1}, {0, 0, DISK_SIZE}, {0, 0, DISK_SIZE + 1U},
        {0, 511, 1}, {0, 511, 2}, {0, 1, 512}, {1, 511, 1025},
        {127, 0, 512}, {127, 0, 513}, {127, 511, 1}, {127, 511, 2},
        {127, 511, 0}, {128, 0, 0}, {128, 0, 1}, {128, 1, 0},
        {129, 0, 0}, {0, 512, 0}, {0, 512, 1}, {0, 513, 0},
        {0, UINT32_MAX, 0}, {0, UINT32_MAX, 1},
        {UINT32_MAX, 0, 0}, {UINT32_MAX, 0, 1},
        {UINT32_MAX, 511, UINT32_MAX}, {UINT32_MAX, UINT32_MAX, UINT32_MAX},
        {0x00800000U, 0, 1}, {0x00800000U, 0, 0},
        {0x02000000U, 511, 1}, {0x80000000U, 0, 0},
        {0, 0, INT32_MAX}, {0, 0, 0x80000000U}, {0, 0, UINT32_MAX},
        {127, 511, UINT32_MAX}
    };
    uint32_t lba;
    uint32_t offset;
    uint32_t state = 0x54445031U;
    size_t index;
    FILE *output;

    require(argc == 2, "Expected a local output-image path");
    require(TD_PROFILE_SECTOR_SIZE == 512, "Sector-size API mismatch");
    require(td_profile_size() == DISK_SIZE, "Disk-size API mismatch");
    disk = (const uint8_t *)td_profile_data();
    require(disk != NULL, "Missing immutable disk");
    memcpy(complete, disk, sizeof(complete));

    for (index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        check_read(cases[index].lba, cases[index].offset, cases[index].size, 0);
        check_read(cases[index].lba, cases[index].offset, cases[index].size, 1);
    }
    for (lba = 0; lba < 128U; ++lba) {
        check_read(lba, 0, 512, 0);
        for (offset = 0; offset < 512U; ++offset) {
            check_read(lba, offset, 1, 0);
            check_read(lba, offset, 0, 1);
            check_read(lba, offset, (lba * 37U + offset * 13U) % 1025U, 0);
        }
    }
    for (index = 0; index < 2000; ++index) {
        state = state * 1664525U + 1013904223U;
        lba = state;
        state = state * 1664525U + 1013904223U;
        offset = state;
        state = state * 1664525U + 1013904223U;
        check_read(lba, offset, state, 0);
        check_read(lba % 131U, offset % 520U, state % 2048U, (state & 7U) == 0);
    }
    require(td_profile_data() == disk, "Const view changed between calls");
    require(memcmp(complete, disk, sizeof(complete)) == 0, "Read path mutated disk");
    require(td_profile_read(0, 0, complete, DISK_SIZE) == (int32_t)DISK_SIZE,
            "Full-disk read failed");
    output = fopen(argv[1], "wb");
    require(output != NULL, "Cannot create local test image");
    require(fwrite(complete, 1, sizeof(complete), output) == sizeof(complete),
            "Cannot write local test image");
    require(fclose(output) == 0, "Cannot close local test image");
    puts("td_profile C API: all host checks passed");
    return 0;
}
'''


class ProfileImageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        BUILD.mkdir(parents=True, exist_ok=True)
        cls.generator = runpy.run_path(str(GENERATOR))
        cls.image = cls.generator["build_image"]()
        cls.fat = cls.image[512:1024]
        cls.records = parse_directory(cls.image[3 * 512 : 5 * 512])

    def test_size_digest_and_reproducibility(self):
        self.assertIsInstance(self.image, bytes)
        self.assertEqual(len(self.image), 64 * 1024)
        self.assertEqual(hashlib.sha256(self.image).hexdigest(), IMAGE_SHA256)
        for _ in range(3):
            self.assertEqual(self.generator["build_image"](), self.image)

    def test_bpb_and_volume(self):
        bpb = self.image[:512]
        self.assertEqual(bpb[:3], b"\xeb\x3c\x90")
        self.assertEqual(bpb[3:11], b"TDPROFIL")
        self.assertEqual(struct.unpack_from("<HBHBHHBHHHII", bpb, 11),
                         (512, 1, 1, 2, 32, 128, 0xF8, 1, 1, 1, 0, 0))
        self.assertEqual(bpb[36:39], b"\x80\x00\x29")
        self.assertEqual(struct.unpack_from("<I", bpb, 39)[0], 0x54445031)
        self.assertEqual(bpb[43:54], b"TDPROFILE  ")
        self.assertEqual(bpb[54:62], b"FAT12   ")
        self.assertEqual(bpb[62:510], bytes(448))
        self.assertEqual(bpb[510:], b"\x55\xaa")
        self.assertLess(128 - 1 - 2 - 2, 4085)  # FAT12 cluster-count classification.
        label = [entry for entry in self.records if entry["attributes"] & 0x08]
        self.assertEqual(len(label), 1)
        self.assertEqual(label[0]["short_name"], bpb[43:54])
        self.assertEqual((label[0]["cluster"], label[0]["size"]), (0, 0))

    def test_directory_long_name_and_fixed_timestamps(self):
        self.assertEqual(len(self.records), 3)  # Volume label plus two files.
        files = [entry for entry in self.records if not entry["attributes"] & 0x08]
        self.assertEqual([entry["name"] for entry in files], ["README.TXT", "PROFILE.JSON"])
        self.assertEqual([entry["short_name"] for entry in files],
                         [b"README  TXT", b"PROFIL~1JSO"])
        self.assertEqual([entry["lfn_slots"] for entry in files], [0, 1])
        self.assertTrue(all(entry["attributes"] == 0x01 for entry in files))
        for entry in self.records:
            raw = entry["raw"]
            self.assertEqual(raw[12:16], bytes(4))
            self.assertEqual(raw[20:24], bytes(4))
            for offset in (16, 18, 24):
                self.assertEqual(struct.unpack_from("<H", raw, offset)[0], 0x21)
        # Ensure the independent long-name parser actually checks its checksum.
        damaged = bytearray(self.image[3 * 512 : 5 * 512])
        damaged[2 * 32 + 13] ^= 1
        with self.assertRaisesRegex(ValueError, "checksum"):
            parse_directory(damaged)

    def _read_files(self):
        result = {}
        all_clusters = set()
        for entry in self.records:
            if entry["attributes"] & 0x08:
                continue
            cluster = entry["cluster"]
            chain = []
            chunks = []
            while cluster < 0xFF8:
                self.assertGreaterEqual(cluster, 2)
                self.assertLess(cluster, 125)
                self.assertNotIn(cluster, all_clusters, "Loop or cross-linked file chain")
                all_clusters.add(cluster)
                chain.append(cluster)
                start = (5 + cluster - 2) * 512
                chunks.append(self.image[start : start + 512])
                cluster = fat_entry(self.fat, cluster)
            self.assertEqual(cluster, 0xFFF)
            self.assertEqual(len(chain), (entry["size"] + 511) // 512)
            content = b"".join(chunks)
            self.assertEqual(content[entry["size"] :], bytes(len(content) - entry["size"]))
            result[entry["name"]] = content[: entry["size"]]
        return result, all_clusters

    def test_fat_chains_and_unused_space(self):
        self.assertEqual(self.fat, self.image[1024:1536])
        self.assertEqual(fat_entry(self.fat, 0), 0xFF8)
        self.assertEqual(fat_entry(self.fat, 1), 0xFFF)
        _, used = self._read_files()
        self.assertEqual(used, {2, 3, 4, 5, 6})
        for cluster in range(2, 125):
            if cluster not in used:
                self.assertEqual(fat_entry(self.fat, cluster), 0)
                start = (5 + cluster - 2) * 512
                self.assertEqual(self.image[start : start + 512], bytes(512))
        # Entries beyond the last usable data cluster are also zero-filled.
        self.assertEqual(self.fat[188:], bytes(512 - 188))

    def test_explanatory_contents_only(self):
        files, _ = self._read_files()
        readme = files["README.TXT"].decode("ascii")
        self.assertTrue(readme.startswith("TDPROFILE - read-only explanatory profile\r\n"))
        self.assertNotIn("\n", readme.replace("\r\n", ""))
        for phrase in ("not an installer", "execution", "credentials", "disk-wipe",
                       "PROFILE.JSON", "components/td_profile/README.md"):
            self.assertIn(phrase.lower(), readme.lower())
        profile_bytes = files["PROFILE.JSON"]
        self.assertTrue(profile_bytes.endswith(b"\n"))
        self.assertNotIn(b"\r", profile_bytes)
        self.assertEqual(json.loads(profile_bytes), {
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
        })

    def test_cli_outputs_and_process_determinism(self):
        previous = None
        for index, seed in enumerate(("1", "987654")):
            directory = BUILD / ("cli-%d" % index)
            env = os.environ.copy()
            env.update(PYTHONHASHSEED=seed, TZ=("UTC0" if index == 0 else "EST5EDT"),
                       SOURCE_DATE_EPOCH=str(index), PYTHONDONTWRITEBYTECODE="1")
            run([sys.executable, "-B", GENERATOR, "--output", directory / "profile.img",
                 "--c-output", directory / "profile_image.c",
                 "--header-output", directory / "profile_image.h"], env=env)
            outputs = tuple((directory / name).read_bytes() for name in
                            ("profile.img", "profile_image.c", "profile_image.h"))
            self.assertEqual(outputs[0], self.image)
            self.assertTrue(outputs[1].startswith(b"/* Generated by tools/gen_profile.py;"))
            if previous is not None:
                self.assertEqual(outputs, previous)
            previous = outputs
        raw_output = BUILD / "raw-only.img"
        run([sys.executable, "-B", GENERATOR, "--output", raw_output])
        self.assertEqual(raw_output.read_bytes(), self.image)
        for arguments in ([], ["--c-output", BUILD / "unpaired.c"],
                          ["--header-output", BUILD / "unpaired.h"]):
            result = subprocess.run([str(sys.executable), "-B", str(GENERATOR),
                                     *map(str, arguments)], cwd=BUILD,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)


class ProfileHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        BUILD.mkdir(parents=True, exist_ok=True)
        cls.generated = BUILD / "generated"
        run([sys.executable, "-B", GENERATOR,
             "--output", cls.generated / "profile.img",
             "--c-output", cls.generated / "profile_image.c",
             "--header-output", cls.generated / "profile_image.h"])
        cls.harness = BUILD / "profile_host.c"
        cls.harness.write_text(HARNESS, encoding="ascii")
        cls.compiler = shlex.split(os.environ.get("CC", "cc"))
        if not cls.compiler or shutil.which(cls.compiler[0]) is None:
            raise AssertionError("An existing standard host C compiler is required")
        cls.flags = ["-std=c99", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O1"]
        cls.sanitizer_env = os.environ.copy()
        cls.sanitizer_env.update(ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                                 UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")

    def _compile_and_run(self, label, extra_flags):
        executable = BUILD / ("profile-host-" + label)
        run([*self.compiler, *self.flags, *extra_flags,
             "-I", COMPONENT / "include", "-I", self.generated,
             COMPONENT / "td_profile.c", self.generated / "profile_image.c",
             self.harness, "-o", executable])
        output = BUILD / (label + "-readback.img")
        result = run([executable, output], env=self.sanitizer_env)
        self.assertIn("all host checks passed", result.stdout)
        self.assertEqual(output.read_bytes(), (self.generated / "profile.img").read_bytes())
        self.assertEqual(hashlib.sha256(output.read_bytes()).hexdigest(), IMAGE_SHA256)

    def test_c99_api(self):
        self._compile_and_run("c99", [])

    def test_c99_api_with_sanitizers(self):
        probe = BUILD / "sanitizer_probe.c"
        probe.write_text("int main(void) { return 0; }\n", encoding="ascii")
        probe_executable = BUILD / "sanitizer-probe"
        sanitizer_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        try:
            run([*self.compiler, *self.flags, *sanitizer_flags, probe, "-o", probe_executable])
            run([probe_executable], env=self.sanitizer_env)
        except AssertionError as error:
            self.skipTest("Host sanitizer compiler/runtime unavailable: %s" % error)
        self._compile_and_run("sanitized", sanitizer_flags)

    def test_cmake_early_dependency_scan(self):
        if shutil.which("cmake") is None:
            self.fail("An existing CMake is required for component-generation tests")
        script = BUILD / "cmake-early-scan.cmake"
        script.write_text(
            "# Match IDF's script-mode early dependency-registration pass.\n"
            "macro(idf_component_register)\n"
            "  set(profile_registered TRUE)\n"
            "  return()\n"
            "endmacro()\n"
            'include("' + (COMPONENT / "CMakeLists.txt").as_posix() + '")\n'
            "if(NOT profile_registered)\n"
            '  message(FATAL_ERROR "Component registration was not reached")\n'
            "endif()\n",
            encoding="ascii",
        )
        # A custom command or find_package before registration would fail here.
        run(["cmake", "-P", script])

    def test_cmake_generation_and_incremental_dependencies(self):
        if shutil.which("cmake") is None:
            self.fail("An existing CMake is required for component-generation tests")
        fixture = BUILD / "cmake-fixture"
        fixture_component = fixture / "components" / "td_profile"
        shutil.copytree(COMPONENT, fixture_component, dirs_exist_ok=True)
        fixture_tools = fixture / "tools"
        fixture_tools.mkdir(parents=True, exist_ok=True)
        copied_generator = fixture_tools / "gen_profile.py"
        shutil.copyfile(GENERATOR, copied_generator)
        cmake_source = r'''cmake_minimum_required(VERSION 3.16)
project(td_profile_host C)

# Host-only shim for IDF registration, not an ESP-IDF replacement.
function(idf_component_register)
    cmake_parse_arguments(PROFILE "" "" "SRCS;INCLUDE_DIRS;PRIV_INCLUDE_DIRS;REQUIRES;PRIV_REQUIRES" ${ARGN})
    if(PROFILE_REQUIRES OR PROFILE_PRIV_REQUIRES OR PROFILE_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "td_profile must have no component dependencies")
    endif()
    add_library(profile_component STATIC ${PROFILE_SRCS})
    target_include_directories(profile_component PUBLIC ${PROFILE_INCLUDE_DIRS})
    target_include_directories(profile_component PRIVATE ${PROFILE_PRIV_INCLUDE_DIRS})
    set_target_properties(profile_component PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    target_compile_options(profile_component PRIVATE -Wall -Wextra -Werror -pedantic)
    set(COMPONENT_LIB profile_component PARENT_SCOPE)
endfunction()

add_subdirectory(components/td_profile)
add_executable(profile_host "@HARNESS@")
target_link_libraries(profile_host PRIVATE profile_component)
set_target_properties(profile_host PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
'''
        (fixture / "CMakeLists.txt").write_text(
            cmake_source.replace("@HARNESS@", self.harness.as_posix()), encoding="ascii")
        generator_flags = ["-G", "Ninja"] if shutil.which("ninja") else []
        for label, use_idf_python in (("idf-python", True), ("find-python", False)):
            with self.subTest(python=label):
                binary = BUILD / ("cmake-" + label)
                command = ["cmake", "-S", fixture, "-B", binary, *generator_flags]
                if use_idf_python:
                    command.append("-DPYTHON:FILEPATH=" + sys.executable)
                else:
                    command.append("-UPYTHON")
                run(command)
                run(["cmake", "--build", binary, "--parallel", "2"])
                outputs = [binary / "components" / "td_profile" / name for name in
                           ("profile_image.c", "profile_image.h", "profile.img")]
                self.assertEqual(outputs[2].read_bytes(), (self.generated / "profile.img").read_bytes())
                readback = binary / "readback.img"
                run([binary / "profile_host", readback])
                self.assertEqual(hashlib.sha256(readback.read_bytes()).hexdigest(), IMAGE_SHA256)
                before = [path.stat().st_mtime_ns for path in outputs]
                run(["cmake", "--build", binary, "--parallel", "2"])
                self.assertEqual([path.stat().st_mtime_ns for path in outputs], before,
                                 "A no-op build unexpectedly regenerated the disk")
                # Some Make implementations compare whole-second mtimes. Backdate
                # only fixture inputs/outputs instead of sleeping or future-dating.
                old_source = 946684800 * 1_000_000_000
                old_output = old_source + 10 * 1_000_000_000
                os.utime(copied_generator, ns=(old_source, old_source))
                for path in outputs:
                    os.utime(path, ns=(old_output, old_output))
                before = [path.stat().st_mtime_ns for path in outputs]
                run(["cmake", "--build", binary, "--parallel", "2"])
                self.assertEqual([path.stat().st_mtime_ns for path in outputs], before)
                # Change only the private fixture's generator, not project source.
                # The fixed-date disk must remain byte-identical after regeneration.
                with copied_generator.open("a", encoding="ascii") as stream:
                    stream.write("\n# Host-only generator dependency check.\n")
                run(["cmake", "--build", binary, "--parallel", "2"])
                self.assertTrue(all(path.stat().st_mtime_ns > old for path, old in zip(outputs, before)),
                                "The generator dependency did not rebuild all outputs")
                self.assertEqual(outputs[2].read_bytes(), (self.generated / "profile.img").read_bytes())
                # Missing generated headers must be restored before compiling the C API.
                outputs[1].unlink()
                run(["cmake", "--build", binary, "--parallel", "2"])
                self.assertTrue(outputs[1].is_file())
                run([binary / "profile_host", readback])
                self.assertEqual(hashlib.sha256(readback.read_bytes()).hexdigest(), IMAGE_SHA256)
        for name in ("profile_image.c", "profile_image.h", "profile.img"):
            self.assertFalse((fixture_component / name).exists(), "Generated file leaked into source")


if __name__ == "__main__":
    unittest.main(verbosity=2)
