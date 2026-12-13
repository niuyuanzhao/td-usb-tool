# Legacy profile packages (v0.2)

A legacy profile package is a small configuration disk with a manifest: a flat FAT12 image of exactly 64 or 128 KiB
and a `profile.json` that names it and pins its size and SHA-256. Packages live on the TF card under
`/tdongle/profiles/<id>/`. The normal firmware lists them among the card images as `profile:<id>` and presents one
read-only on LUN 0, streamed from the card after its manifest, size and SHA-256 have been checked; nothing is copied
into RAM. Card images ([usage](usage.md#card-images-v04)) need no packing and have no size limit; packages remain for
small, hash-pinned configuration disks.

## On-card layout

```
/tdongle/profiles/
  demo-a/
    profile.json
    config.img
  demo-b/
    profile.json
    config.img
```

The firmware only reads packages. The card's file system is changed only by the file manager and the seed, below
`/tdongle` (see [the card's files](usage.md#the-cards-files-v07) and
[the seed](usage.md#the-seed-one-time-provisioning)), and by the computer in reader mode. The recovery image is built
read-only (`FF_FS_READONLY=1`) and has no card write code at all; `tools/check_symbols.py` checks each variant.

## Manifest

Exact schema, no extra or duplicate fields:

```json
{
  "version": 1,
  "id": "demo-a",
  "name": "Demo A",
  "image": "config.img",
  "size": 65536,
  "sha256": "389d904f3005ea697ccf5f1db97bf09e9252ede90cb336ac6f804e8cbba92ebd"
}
```

IDs are 1..31 lowercase `[a-z0-9_-]` characters; `builtin` is reserved. Name is 1..63 printable ASCII characters.
Manifest maximum size is 2048 bytes. Image is a flat FAT12 disk of exactly 64 or 128 KiB, not a boot disk/ISO.
The directory name must equal its manifest ID. The catalog holds sixteen TF profiles plus the built-in fallback;
invalid/overflow counts and a reason are shown rather than silently accepted.

## Package creation

```sh
python3 tools/pack_profile.py examples/profiles/demo-a --id demo-a --name 'Demo A' \
  --output build.nosync/profile-packages/demo-a --size 65536
python3 tools/pack_profile.py examples/profiles/demo-b --id demo-b --name 'Demo B' \
  --output build.nosync/profile-packages/demo-b --size 131072
```

The packer accepts a flat directory of regular configuration files, generates deterministic FAT12/LFN names and
an image hash, and refuses conflicting output. It rejects symlinks, directory traversal, case duplicates, invalid
FAT names, root overflow and data capacity overflow. It does not inspect or censor file semantics: user-created
answer files are opaque bytes. The provided examples are inert explanatory data, not installation instructions.

Copy each complete package to its matching directory on the card: with a card reader, in reader mode
([usage](usage.md#reader-mode-v07)), or with the page's file manager. Do not modify a package while it is presented.
No formatting, automatic fsck/repair or partitioning belongs in this workflow. The seed image writes the two demo
packages built from `examples/profiles/` ([the seed](usage.md#the-seed-one-time-provisioning)).

## Selection and publishing

- **On the page**, packages appear in the image list as `profile:<id>` and mount like any read-only card image. The
  same works over CDC with `mount profile:<id>`.
- **Over CDC**, the legacy commands remain: `profiles`, `scan`, `select <id>`, `profile`, `activate [id=<id>]`,
  `inspect <id>`, `inspection`. `select` streams the card copy through SHA-256 and keeps nothing; wait for `busy=0`
  and `prepared=1` in `profile`, then `activate`. `id=` makes the activation refuse if another channel changed the
  selection in between. Selecting `builtin` prepares the built-in disk.
- **Publishing a package** checks it against its manifest again and mounts it streamed, read-only, as
  `profile:<id>`. The package is mapped before anything changes, so a failure leaves the current media as it was.
  Like any read-only image it becomes the power-on image ([usage](usage.md#the-power-on-image)). Publishing `builtin`
  presents the built-in disk and forgets the power-on image.
- **Switching follows the switching rule** ([usage](usage.md#card-images-v04)): a disk the computer has mounted
  (configured and not ejected) is never switched, and there is no override. A package replacing an image on the card
  image disk is a medium change on LUN 0 alone; anything else re-enumerates USB and needs every disk of the dongle
  ejected. With no host connected (a charger only), no eject is needed.
- **The recovery image** has no streaming: it publishes a package as a verified copy in RAM, attached after a USB
  detach. If the card changed or fails at that moment, the previous profile is read back from the card; if that fails
  too, the built-in disk is presented. Either way USB reconnects and `profile` reports what happened
  (`...; kept <id>` / `...; showing builtin`). USB never reads SD inside an MSC callback.
- Media stays transport-level read-only. Selecting/preparing is not the same as publishing.

## Offline tests

```sh
python3 tests/test_profile.py
python3 tests/test_pack_profile.py
python3 tests/test_runtime.py
./tools/test_host.sh
bash components/td_store/tests/run.sh
bash components/td_store/tests/run_seed.sh
./tools/build.sh
```

`test_host.sh` also runs the command-table and Bluetooth framing tests and `tests/test_web.mjs` (node): the loader
fetches the real gzip+base64 control page from a simulated dongle over a fake Web Bluetooth link at 20- and
182-byte notification sizes, then the page is driven by its buttons through mounted refusal (no force), eject retry,
load failure and reconnect.

The read-only tests exercise unpartitioned, MBR and GPT FAT32/exFAT fixtures in plain and sanitizer builds. The
seed tests create only regular test images under `build.nosync`, format those test files, create/read back the seeded
files, repeat without rewriting, and refuse conflicts before writing anything. They also plant a same-size zero-filled
`config.img`, which is replaced, and a zero-filled file of the wrong size, which is refused with no disk write. Their
formatter is test-only and does not enter any device firmware.

`tools/verify_profiles.py` is the hardware test on an unlocked macOS host (the batch's `profiles` step). It covers
three A/B switching cycles, file hashes, capacity, mounted refusal, eject, read-only write refusal and HID silence.
Keep test output/data under `build.nosync`; do not accumulate full-card snapshots for these small profiles.

## Inspection and the recovery image

The recovery image (`tools/build_recovery.sh`, flashed with `tools/flash.sh PORT --recovery`) has no radio, does not
touch the card at startup and links no card write code. It keeps CDC and the built-in disk available; only explicit
CDC commands (such as `inspect`, `scan` and `select`) read the card. To enter ROM download mode when nothing else answers: unplug, hold
BOOT, reinsert, release; the ROM port appears as `303A:1001`.

`inspect <id>`, then `profile` until it shows `busy=0`, then `inspection` reports only the two known filenames,
presence, lengths, per-file error and SHA-256, even if their manifests are incomplete or invalid; no contents are
printed and no write is attempted. `fs=3` denotes FAT32, `fs=4` exFAT. Inspection has host coverage for present,
missing and mismatched files, including a zero-write check on the seed fixture.

For a reproducible read-only report:

```sh
source ./env.sh
python tools/inspect_profiles.py demo-a demo-b \
  --expected build.nosync/profile-packages \
  --output build.nosync/recovery-inspection.json
```

This helper sends only `inspect <id>`, `profile`, and `inspection`, waits for completion, validates the returned
identity and complete per-file status, and optionally compares file lengths/hashes with host packages. It never
seeds, writes, deletes, repairs, publishes, resets, or reflashes anything. It refuses to overwrite an existing
report. Host-only tests cover missing/partial replies, mismatched identities, invalid IDs, failed inspection,
allowed-command restriction, and expected-size/hash comparisons without importing serial or contacting USB.

Do not run the seed automatically, repair the file system or overwrite partial files: inspect the card first.
