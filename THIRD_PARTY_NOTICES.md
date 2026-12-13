# Third-party notices

## ESP-IDF

Firmware is built with ESP-IDF 5.5.5, copyright Espressif Systems and contributors, principally Apache-2.0.
ESP-IDF is not part of this repository; `tools/setup.sh` links an existing ESP-IDF tree as `.idf/esp-idf`, and the
firmware contains only components linked from it. These include the NimBLE Bluetooth LE host (Apache-2.0) and cJSON
(MIT), which the host tests also compile from the ESP-IDF tree. The Wi-Fi, Bluetooth and PHY libraries are
distributed by Espressif in object form only. Retain the original notices of any ESP-IDF components distributed with
firmware.

Source: https://github.com/espressif/esp-idf
License: `LICENSE` in the ESP-IDF tree and individual component notices.

## TinyUSB

TinyUSB package `espressif/tinyusb` version `0.21.0~2`, MIT license.

Copyright (c) 2012-2026, hathach (tinyusb.org).

The package is not part of this repository; `tools/setup.sh` links it as `.deps/espressif__tinyusb` and verifies
the package component hash `16c8d774dab1f484d3e0c0f61105624d2424bbae864efd19818baf7b451b41e7`.
The full license is in the package's `LICENSE` file and must accompany redistributed TinyUSB code/binaries.

Source: https://github.com/hathach/tinyusb
Package: https://components.espressif.com/components/espressif/tinyusb/versions/0.21.0~2

## LILYGO ST7735 initialization table

The board display power/gamma table is adapted from the official T-Dongle S3 LCD example, revision
`03d51691e70271aeb988d0d1d930650595176736`.

Copyright (c) 2022 Xinyuan-LilyGO. MIT license, copied in `components/td_board/LICENSE.lilygo`.
The adapter around the table is a project-local synchronous ESP-IDF SPI implementation.

Source: https://github.com/Xinyuan-LilyGO/T-Dongle-S3/tree/03d51691e70271aeb988d0d1d930650595176736/examples/lcd

## Spleen font

Spleen 5x8, copyright (c) 2018-2026 Frederic Cambus, BSD-2-Clause.
The original license is retained at `components/td_board/fonts/LICENSE.spleen`.
The font structure adapter is local; the glyph bitmap remains from Spleen.

Source: https://github.com/fcambus/spleen

## FatFs (TF card file system)

`components/td_store/fatfs/ff.c`, `ff.h`, `ffunicode.c`, and `diskio.h` are FatFs R0.15 w/patch2
(revision 80286), from ESP-IDF v5.5.5 `components/fatfs/src`. `ffunicode.c` and `diskio.h`
are unchanged; `ff.c` and `ff.h` are modified, each change marked `td:` in the source and listed in
`components/td_store/README.md` (volume dirty flags per the FAT and exFAT specifications, a hold across an operation,
finishing an interrupted rename, the first cluster in FILINFO, a free-run search that never wraps the cluster heap,
exFAT entry sets kept within a sector, and the order of a FAT entry's removal).
Copyright (C) 2022 ChaN; the original redistribution notice and disclaimer remain in each file.
`ffconf.h` is project-local: the normal and seed builds can write (private `td_rw_*` symbols, only inside a
file-manager or seed job), the recovery build is read-only; no build contains a formatter. The offline test formatter
operates only on generated regular files.

Source: https://github.com/espressif/esp-idf/tree/v5.5.5/components/fatfs/src

## Local development USB identity

VID:PID `303A:4010` is used only for local prototype testing. It is not an assigned product identity for this
project and must be replaced with a legitimately allocated identity before any public hardware distribution.
Manufacturer/product strings identify this as a local tool, not an official LILYGO/Espressif product firmware.
