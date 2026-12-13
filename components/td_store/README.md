# TF card store: profile/image catalog and the page file manager

The component builds FatFs R0.15 w/patch2, revision 80286, from ESP-IDF v5.5.5. `ffunicode.c` and `diskio.h` are
unchanged; `ff.c` and `ff.h` keep their source notices and carry the patches listed below, each marked `td:` in the
source. `fatfs/ffconf.h` is project-specific: exFAT, UTF-8 long filenames, private `td_ro_` (read) and `td_rw_` (write)
symbols, no formatter, no pre-allocation, no trim, single volume, single storage task, no VFS.

`td_store_scan` enumerates `0:/tdongle/profiles`, parses bounded scalar JSON manifests, sorts IDs and reports
invalid/overflow entries. `td_store_verify` rechecks metadata, exact size and SHA-256 by streaming the package through a
small buffer (the normal firmware then streams the package from the card); `td_store_load` does the same checks while
loading a 64/128 KiB `config.img` into malloc RAM (the recovery image's RAM snapshot); the caller owns the snapshot only
on success. Image listing/mapping, answer-set and script reads are read-only too. The USB task never calls this
component. The `td_board` SD session enforces one owner.

## Card writes: who, when, where, how

- **Builds.** FatFs can write only in the normal and the seed build (`FF_FS_READONLY 0`). The recovery build
  (`-DTD_RECOVERY_ONLY=ON`; `CMakeLists.txt` passes it to this component as `main` and `td_board` get it) compiles FatFs
  read-only, maps `disk_write` to an undefined symbol, has no `disk_write`, no `td_rw_*` symbol and no card write call
  at all; `td_fm.c` has only its RAM-only helpers there. `tools/check_symbols.py` checks a firmware ELF per variant;
  `tests/run.sh` checks the host builds (normal: the `td_rw_` write API and no `f_mkfs`/`f_fdisk`/`f_expand`/
  `sdmmc_erase*`; recovery: no write symbol).
- **When.** Only inside the write window: between `td_fm_job_begin` and `td_fm_job_end` (one file-manager operation on
  the storage worker), or inside `td_store_seed`. Outside it `disk_status` reports `STA_PROTECT` (every FatFs write API
  fails with `FR_WRITE_PROTECTED` before touching anything) and `disk_write` refuses with `RES_WRPRT`. Nothing else can
  write the file system. A streamed writable image is written by `main/profiles.c` `sd_io` through `td_sd_cardwrite`
  inside its own extents, not through FatFs.
- **Where.** Only below `0:/tdongle`: `td_fm` takes paths relative to it (validated: no `..`, no empty component, names
  per the rules in `docs/usage.md`, "The card's files"), the seed's table is checked for the prefix. `/tdongle` itself and `images`, `answers`, `scripts`,
  `profiles` are never removed or moved (`firmware-dir`). Nothing is formatted, erased or trimmed.
- **How.** File contents are never overwritten in place: an upload goes to a temp `.<name>.<id8>.tdup` in the target's
  directory (f_sync every 4 KiB, the durable size is the resume point); `td_fm_up_commit` hashes the temp read back
  from the card (SHA-256, about 300 ms per call) and only on a match renames it `.tdok`, moves an existing target to
  `.<name>.<id8>.tdold` (replace only), renames `.tdok` into place (mtime from the client or the session clock) and
  unlinks `.tdold`. A mismatch removes the temp. The I/O goes through `td_store_set_io` (`main/profiles.c`'s retrying
  `sd_io`; default `td_sd_cardread`/`td_sd_cardwrite`).
- **Locks** (presented image, answer set): identity by first cluster along the path (any case, any Unicode form; an
  empty file by its directory and on-disk name through FatFs's own case-insensitive lookup). Refused: rm/mv/overwrite
  of a locked file, mv/rm of a directory holding a locked object, any create/write/rm/mv inside a subtree lock, a read
  of a `deny_read` lock. FatFs's open-object table (`FF_FS_LOCK 4`): an open file is `busy`.

## Recovery after a reset

- **Dirty marks** (standards, set before the first metadata change of a mount, cleared only by `td_fm_settle` once
  everything is on the card and no file is open for writing; never cleared when found set at mount):
  exFAT `VolumeFlags.VolumeDirty` (and `ClearToZero` cleared, exFAT spec 3.1.13), `PercentInUse` 0xFF at the first
  allocation change (3.1.16); FAT16/32 `FAT[1]` `ClnShutBitMask` cleared in both FATs (Microsoft FAT32 File System
  Specification), the active FAT first when marking dirty and last when marking clean, with a flush in between; FAT32
  `FSI_Free_Count` 0xFFFFFFFF ("unknown"). A card I/O error clears `HrdErrBitMask` / sets `MediaFailure`. VolumeFlags
  and PercentInUse are outside the exFAT boot checksum; the backup boot regions are never written. FAT12 has no mark.
- **Roll forward** (`td_fm_list`, `td_fm_up_begin`; unambiguous cases only): `.tdok` and target one object (the
  rename's window: two names, one first cluster) → the rename completed without freeing clusters (`f_rename_finish`);
  `.tdup`/`.tdok` one object → likewise; target and `.tdold` one object → the move aside completed; `.tdok` without a
  target → renamed into place; `.tdold` with a target → unlinked; `.tdold` alone → renamed back. Anything else stays
  and is listed (`u:<id8>:p|k`), and so does a group a lock covers (its directory inside a subtree lock or its target a
  locked object: `td_fm_list` and `td_fm_up_begin` take the worker's locks). `td_fm_up_abort` never places an upload
  and gives a `.tdold` back.
- **Moves** are journalled (`/tdongle/.tdongle.tdmv`: from, to, and for a case-only rename a temp name the move goes
  through) before FatFs's rename; the first job after a mount completes a move cut in its two-names window.

## ff.c / ff.h `td:` patches

1. The dirty marks above (`vol_mark`, `vol_settle`, `vol_ioerr`, `vol_pct`, `vol_fat1`, `vol_exflags`, `vol_fsinfo`;
   `FATFS.vfound/vmark/vhold/vpct/vioerr`); `sync_fs` writes `FSI_Free_Count` 0xFFFFFFFF; a failed mirror-FAT write is
   an error (stock FatFs ignored it).
2. `f_hold(path, on)`: 1 hold the marks (one hold per session), 0 release and settle, 2 record an I/O error before a
   mount is dropped.
3. `f_rename_finish(old, new)`: complete a rename a reset interrupted (both names, one object): the moved FAT
   directory's `..` is set, the old entry removed without freeing the chain.
4. `FILINFO.fclust`: the first cluster (lock identity, `fm stat` id).
5. `find_bitmap` and `f_expand` never join the cluster heap's end to its start (the same fix as the CardputerOS
   project's `cpos:` change; `tests/test_ffpatch.c` fails on the stock code).
6. exFAT entry sets never straddle a sector (one sector write; the end-of-directory entries skipped become unused
   entries first), so a reset cannot leave half a set that makes every lookup of the directory fail.
7. FAT `dir_remove` deletes the SFN entry before its LFN entries (a reset leaves orphan LFN entries, never a live short
   alias without its long name).

## Separate one-time provisioning build

An explicit CMake `-DTD_PROFILE_SEED=ON` in a separate generated directory (`tools/build_seed.sh`) enables only the
fixed seed function (`td_store_seed`; `docs/usage.md`, "The seed", describes it). It embeds the deterministic blobs of tools/make_seed.py,
each with its previous versions (tools/seed_previous). `seed_existing` classifies every existing target before
anything is created: current, kept, a previous version, a zero remnant, or a conflict. A conflict refuses the whole
run with nothing written (only missing directories are created, after a stat: any write-mode call would write the
dirty marks). Files are created with CREATE_NEW, and each one written is closed and read back byte for byte
(`seed_verify`). Only a previous version or a zero remnant is unlinked, and then replaced; nothing is formatted or
renamed. The run opens the write window for itself and settles at its end (the marks it wrote are cleared). It writes
through the shared `td_rw_` API and `td_sd_seedwrite`, which copies any chunk not already in internal DMA-capable RAM
into a bounce buffer first: SDMMC DMA cannot read the blobs straight from flash. This code must not be enabled in the normal firmware; it is not a
general card upload API. The seed runs only on the explicit CDC command `seed-samples`; do not run it automatically.

## Reproducible host tests

- `tests/run.sh`: six generated FAT32/exFAT layouts (SFD/MBR/GPT), normal and `-DTD_RECOVERY_ONLY` configurations,
  plain + ASan/UBSan, schema/hash/path/overflow and I/O cleanup, then the per-configuration symbol checks.
- `tests/run_seed.sh`: generated regular 64 MiB FAT32/exFAT files only: creation, byte readback, zero-write idempotence,
  profile reload, conflicting existing file detection with zero write calls, previous-version replacement, a file one
  byte off a previous version refused with nothing written, the kept scratch disk, and the volume clean after every run.
- `tests/run_fm.sh`: `td_fm` on FAT12, FAT16 (SFD/MBR), FAT32 and exFAT (SFD/MBR/GPT) images made by `tests/mkimg.c`
  (FatFs's formatter in a host-only copy of the configuration): window, marks, settle, checksum/backup region, found
  dirty, I/O errors, names, uploads (budgets, resume, full card, verified temp), paging, rename/remove, locks,
  roll-forward, journals, read/sum/df; then `tests/fatcheck.py` (an independent checker, no FatFs code) on each image.
  `tests/test_ffpatch.c` tests `find_bitmap`.
- `tests/run_crash.sh`: the crash-consistency harness `tests/crash_fm.c` (after the crash test of the CardputerOS
  project's `cp_file`): every sector write of 11 scenarios recorded on FAT16/FAT32/exFAT, every in-order cut point and
  random lost-write subsets replayed, rebooted in a fresh process (mount, roll-forward, resume, settle) and judged by
  `fatcheck.py`; macOS `fsck_msdos -n`/`fsck_exfat -n` cross-check final and mid-cut states (image attached with
  `hdiutil attach -nomount -readonly`, verified to be that image, detached).

Host hashing uses macOS CommonCrypto, and no real device or filesystem mount is accessed. Generated artifacts stay
under `build.nosync`. Public headers expose only project types; they do not leak private FatFs configuration.
