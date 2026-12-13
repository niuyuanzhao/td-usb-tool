# Read-only profile disk

Pure C component for ESP-IDF 5.5.5, with no FatFs, USB, allocator, or downloaded
component dependencies. This component only supplies an immutable disk image;
it does not install anything, read host configuration, or access a device.

## Disk format

`tools/gen_profile.py` uses only the Python standard library. Its
`build_image() -> bytes` function returns the same 65,536 bytes on every call.
The CLI can write a raw `.img` and/or a generated C array and header:

```sh
python3 tools/gen_profile.py --output build.nosync/profile-host/profile.img
```

The disk is a FAT12 superfloppy, not an MBR-partitioned or bootable disk:

- 128 sectors, 512 bytes per sector, one sector per cluster;
- one reserved sector, two identical one-sector FATs;
- 32 fixed root-directory entries (two sectors), data starts at LBA 5;
- volume label `TDPROFILE`, fixed volume ID `0x54445031`;
- fixed FAT dates (1980-01-01) and times (00:00:00), no host timestamps;
- exactly two read-only files: `README.TXT` and `PROFILE.JSON`;
- `PROFILE.JSON` uses a VFAT long-name entry and the 8.3 alias `PROFIL~1.JSO`,
  because the `.JSON` extension cannot be represented directly in 8.3 format;
- zero-filled unused bytes and clusters, no bootloader, scripts, or autorun.

`PROFILE.JSON` is only explanatory metadata. Its schema identifier is
`urn:tdprofile:explanatory:1`; `schema_version` and `profile_version` are integer
`1`, and the stable example `profile_id` is `example-readonly-v1`. It has
`execution.enabled: false`, empty `execution.actions` and
`safety.disk_operations` arrays, and explicit read-only/no-host-data/no-secrets
flags. It is not an installation answer file and authorizes no host changes.
No machine identifiers, credentials, target disks, or wipe settings are used.

## C API

Include `td_profile.h`:

```c
#define TD_PROFILE_SECTOR_SIZE 512
size_t td_profile_size(void);
int32_t td_profile_read(uint32_t lba, uint32_t offset, void *buf, uint32_t size);
const void *td_profile_data(void);
```

`td_profile_size()` returns 65,536. `td_profile_data()` returns a const view with
static lifetime; callers must never cast away const or mutate it.

`td_profile_read()` uses byte position `lba * 512 + offset`, with 64-bit range
arithmetic. The offset is always restricted to 0 through 511, including for
zero-length reads. Transfers may cross sector boundaries. It returns the byte
count or `-1` for an invalid offset, a nonempty read with a NULL buffer, an
out-of-bounds range, or a size that cannot fit in `int32_t`. Invalid requests
leave the output buffer untouched. Zero-length reads accept NULL and are valid
at any in-bounds position, including `(128, 0, NULL, 0)` exactly at disk end;
positions after that are invalid even with length zero. The caller must provide
a writable, non-overlapping buffer large enough for a successful read.

The image is compiled into a `const uint8_t` array, with no runtime initialization
or filesystem writes. Concurrent reads need no locks. The component CMake file
uses IDF's existing `PYTHON` interpreter or finds a host Python3 if necessary.
A `DEPENDS`-tracked custom command writes `profile_image.c`, `profile_image.h`,
and `profile.img` only into `CMAKE_CURRENT_BINARY_DIR` under the project's
`build.nosync` tree. The generated header is private. No path-derived linker
symbol names or `target_add_binary_data` assumptions are needed.

The transport using this component must separately report MSC write protection
and reject all write commands. FAT read-only file attributes alone are not a
write-protection mechanism. This component exposes no write API or USB code.

## Host tests

From the project root:

```sh
python3 -B tests/test_profile.py
```

The suite independently parses the BPB, both FATs, short/long directory names,
cluster chains and file contents, and pins the raw image SHA-256 digest. It
checks determinism across fresh generator processes with different hash seeds.
It compiles and runs the generated array plus the actual component with the
host `cc`, strict C99 warnings, and AddressSanitizer/UndefinedBehaviorSanitizer
when the compiler/runtime supports them. It exercises cross-sector and full-disk
reads, every sector and valid byte offset, exact-end zero reads, NULL buffers,
huge inputs, wraparound attempts and unchanged output on invalid reads. It also
checks CMake generation, incremental builds and generator dependencies using
a host-only component-registration shim, without configuring firmware.

Only the standard library, an existing C compiler and an existing CMake are
used; no packages are installed. Test images, generated sources, objects,
executables and CMake scratch files stay in `build.nosync/profile-host`.
Tests do not mount a filesystem, contact USB or serial devices, or write to any
real disk image other than the generated local test artifacts.
