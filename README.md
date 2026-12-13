# td-usb-tool

td-usb-tool is ESP-IDF firmware for the standard LILYGO T-Dongle S3 (ESP32-S3) that turns the dongle into a USB
multi-tool for setting up computers. Disk images (`.img`) and installer discs (`.iso`) are streamed sector by sector
from the TF card, never copied into RAM; an `.iso` is a disc in an emulated read-only DVD-ROM drive with a tray.
Another image or another disc is a medium change on LUN 0 alone, as in a card reader or an optical drive, so the
computer keeps the dongle's other disks mounted. An answer disk built from a template set on the card (Kickstart,
Debian preseed, Ubuntu autoinstall, Windows `Autounattend.xml`) supports unattended installs, and a small built-in
tools disk carries the control page. The page runs in Chrome or Edge over Web Serial on the computer the dongle is
plugged into, or over Web Bluetooth from a phone or another computer, and manages images, the drive's tray, answer
sets, keyboard scripts and the card's files. The USB keyboard and mouse stay silent until explicitly activated:
scripts in a DuckyScript subset, live input from a paired phone, or a receiver that forwards paired Bluetooth LE
keyboards and mice. Reader mode gives the computer the whole TF card as a standard USB card reader's disk, a file
manager changes files below `/tdongle/` without one, and a flight recorder keeps the last mass-storage commands so a
failed boot on an unattended machine can be read afterwards.

## Features

- **Card images** ([usage](docs/usage.md#card-images-v04)): any number of `.img` and `.iso` files in
  `/tdongle/images/` on a FAT32 or exFAT card, listed 16 at a time; disk images read-only or, on request, writable
  (only the image's own sectors change). No packing step and no size limit beyond the card.
- **Optical drive** ([usage](docs/usage.md#the-optical-drive-v05)): the dongle's own Bulk-Only transport and SCSI
  target; CD-ROM or DVD-ROM media with the read-only MMC command set, raw CD frames (READ CD) synthesized on demand, and
  a tray for disc changes without USB re-enumeration.
- **Power-on image** ([usage](docs/usage.md#the-power-on-image)): the last read-only image is presented again at the
  next power-on, before USB starts, so a PC's firmware finds it at once.
- **Answer disk** ([usage](docs/usage.md#the-answer-disk)): a FAT superfloppy rendered from a set of templates and
  variables; secrets are never shown or echoed.
- **Tools disk** ([usage](docs/usage.md#the-tools-disk)): `TDTOOLS`, a read-only disk in the firmware with the control
  page, so any computer with Chrome or Edge can control the dongle over the same cable.
- **Control page** ([usage](docs/usage.md#the-control-page)): over USB serial (Web Serial) or Bluetooth LE (Web
  Bluetooth, LE Secure Connections with a passkey shown on the dongle's screen).
- **Keyboard and mouse** ([usage](docs/usage.md#the-keyboard-and-mouse-v06)): one HID interface with a boot keyboard
  and a mouse; DuckyScript 1.0 subset scripts from `/tdongle/scripts/`, phone live input, and a BLE HID (HOGP)
  receiver for up to two Bluetooth LE keyboards or mice.
- **Reader mode** ([usage](docs/usage.md#reader-mode-v07)): the whole card as a USB card reader's disk, read-write or
  read-only, until the computer ejects it.
- **File manager** ([usage](docs/usage.md#the-cards-files-v07)): browse, upload (resumable, checked with SHA-256 before
  it takes effect), download, rename and delete below `/tdongle/`, over Bluetooth or USB serial.
- **Flight recorder** ([usage](docs/usage.md#the-flight-recorder)): every mass-storage command and transport event in
  RTC memory, anomalies saved to NVS, decoded by `tools/trace_decode.py`.
- **Legacy profile packages** ([profiles](docs/profiles.md)): small manifest-checked FAT12 configuration disks.

## Hardware

The firmware targets the standard T-Dongle S3, not the Plus model. The official standard-model configuration:

- ESP32-S3, 16 MB Quad-SPI flash, 512 KB SRAM, no PSRAM
- USB Type-A dongle form factor; 4.8--5.5 V USB input; powered by the connected USB host
- 0.96-inch ST7735 display, 160 x 80 pixels, SPI
- TF card through SDMMC (four-bit)
- BOOT button on GPIO0
- APA102 RGB: data GPIO40, clock GPIO39
- SDMMC: D0 GPIO14, D1 GPIO17, D2 GPIO21, D3 GPIO18, CLK GPIO12, CMD GPIO16
- documented QWIIC/UART option: TX GPIO43, RX GPIO44; connector presence depends on the board version.
  Using these pins for I2C requires external pull-ups, per the official guide
- LCD from the official example: MOSI GPIO3, SCLK GPIO5, CS GPIO4, DC GPIO2, RST GPIO1,
  backlight GPIO38, active-low backlight; display gap is (1, 26) in landscape

The Plus model is different: it adds 8 MB OPI PSRAM and has extra microphone, IR and security hardware. There is no
built-in keyboard, IMU, audio codec/speaker, or battery subsystem documented for the standard board. The radio is
2.4 GHz Wi-Fi and Bluetooth LE, not 5 GHz Wi-Fi or Bluetooth Classic; this firmware uses Bluetooth LE only.

The ESP32-S3 USB-OTG peripheral is USB 1.1 Full Speed (12 Mbit/s), so images move at about 1 MiB/s: the dongle
suits boot, network-install, driver, tool and answer disks rather than multi-gigabyte installer images. The internal
USB PHY is shared with USB Serial/JTAG: while the application runs, the dongle is the composite device `303A:4010`
(CDC, mass storage, HID); in ROM download mode it is the ESP32-S3 USB Serial/JTAG port `303A:1001`.

Sources: [LILYGO T-Dongle S3 documentation](https://wiki.lilygo.cc/products/t-dongle-series/t-dongle-s3/),
[repository](https://github.com/Xinyuan-LilyGO/T-Dongle-S3) (hardware facts checked at revision
[`03d51691e70271aeb988d0d1d930650595176736`](https://github.com/Xinyuan-LilyGO/T-Dongle-S3/tree/03d51691e70271aeb988d0d1d930650595176736);
its PlatformIO default selects the Plus board),
[ESP USB device stack for ESP32-S3](https://docs.espressif.com/projects/esp-usb/en/latest/esp32s3/usb_device.html).

## Safety model

- **Nothing is switched under the computer.** A disk the computer has mounted is never switched, and there is no
  force option. A medium change needs only LUN 0 ejected; anything that re-enumerates USB (built-in disk, disk image to
  drive, tools or answer disk shown or hidden, reader mode) needs every disk of the dongle ejected. A machine that never
  ejects keeps its disk until it is unplugged.
- **The keyboard and mouse are silent by default.** The output gate is closed at boot, after every stop and at every
  USB mount and unmount. One activation opens it for one script run, one phone live session, or the enabled BLE
  receiver. Live input is accepted only from a bonded, authenticated phone, never over USB. `hid stop`, the BOOT button,
  a dropped link, a USB change or 5 s of live-input silence stops output and releases every key.
- **Card writes stay below `/tdongle/`.** The firmware writes the card's file system only inside a file-manager or
  seed job, only below `/tdongle/`, through a temporary file that is read back and compared by SHA-256 before a rename.
  A writable image changes only its own existing sectors. No firmware image contains a formatter, and the recovery
  image has no card write code at all. In reader mode the computer owns the card and the dongle keeps none of its file
  system mounted.
- **Secrets stay out of replies.** Answer-set secrets are never shown on the page, the screen or in logs, and no
  command reply echoes a value. They are stored in plain text in the dongle's NVS. A BLE keyboard's pairing passkey
  appears only on the dongle's screen.
- **Flashing keeps a way back.** `tools/flash.sh` refuses to write until a complete factory backup exists and the
  attached chip is the backed-up one; it writes only the bootloader, the partition table and the application, never
  eFuses. `tools/restore.sh` puts the factory image back.

## Documentation

- [docs/usage.md](docs/usage.md): the user guide and the complete command reference (CDC and Bluetooth), the control
  page, card images, the optical drive, the keyboard and mouse, the answer disk, reader mode, the file manager, the
  seed, device checks, flash and restore.
- [docs/profiles.md](docs/profiles.md): legacy profile packages (manifest, packing, selection, inspection).
- [docs/hardware.md](docs/hardware.md): the board, its pins, and how the firmware uses the cores, the card and flash.
- [components/td_store/README.md](components/td_store/README.md): the TF card store, the file manager's write rules,
  recovery after a reset, and the FatFs patches.
- [components/td_profile/README.md](components/td_profile/README.md): the built-in read-only `TDPROFILE` disk.
- [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md): third-party components and their licenses.

## Building

### Requirements

- ESP-IDF v5.5.5 with the ESP32-S3 tools installed.
- The TinyUSB component `espressif/tinyusb` 0.21.0~2 from the
  [ESP Component Registry](https://components.espressif.com/components/espressif/tinyusb/versions/0.21.0~2), for
  example obtained with the IDF component manager into a project's `managed_components/`.
- For the host tests: a C compiler, Python 3, Node.js, and Playwright for Python with Microsoft Edge (the browser
  test, run with the Python in `TD_PYTHON` when it is set). The store tests use macOS CommonCrypto, and the power-cut
  harness cross-checks with `hdiutil`, `fsck_msdos` and `fsck_exfat` (`TD_CRASH_FSCK=0` skips that cross-check).
- For the device tools: Python 3 with pyserial, and bleak for the Bluetooth check. The scripts that run them take that
  Python from `TD_PYTHON` (`TD_BLE_PYTHON` for `tools/make_ble_app.sh`).

### Setup

```sh
tools/setup.sh --idf <ESP-IDF directory> --tinyusb <tinyusb component directory>
```

This links them as `.idf/esp-idf` and `.deps/espressif__tinyusb` and checks the pinned TinyUSB component hash; it
downloads nothing and refuses to replace an existing link that points elsewhere. Alternatively, with ESP-IDF already
activated (its `export.sh` sourced, `IDF_PATH` set), `env.sh` uses that ESP-IDF; TinyUSB still has to be linked with
`--tinyusb`.

### Build

| Script | Image | Output |
|---|---|---|
| `tools/build.sh` | the normal firmware | `build.nosync/` |
| `tools/build_seed.sh` | the seed image: the normal firmware plus the CDC command `seed-samples`, which writes the sample files under `/tdongle/` once ([the seed](docs/usage.md#the-seed-one-time-provisioning)) | `build.nosync/seed-firmware/` |
| `tools/build_recovery.sh` | the recovery image: no radio, no card access at startup, no card write code, only the built-in disk | `build.nosync/recovery-firmware/` |

Each script activates the environment through `env.sh`; generated files stay under `build.nosync/`.

## Flashing

`PORT` is the ESP32-S3 ROM download port (`303A:1001`), for example `/dev/cu.usbmodemXXXX` on macOS. To enter
download mode, eject the dongle's disks on the computer and send the CDC command `download`, or hold BOOT while
plugging the dongle in. A locked Mac refuses every eject, so unlock it first.

1. **Back up the factory flash once**, before the first flash:

   ```sh
   source ./env.sh
   python tools/backup.py --port PORT
   ```

   It reads the complete 16 MB flash into `backup/` and verifies it. The backup stays local, may contain secrets
   (NVS), and must never be published. It refuses to overwrite an existing backup.

2. **Flash:**

   ```sh
   tools/flash.sh PORT              # the normal firmware
   tools/flash.sh PORT --seed       # the seed image
   tools/flash.sh PORT --recovery   # the recovery image
   ```

   Before anything is written, `flash.sh` verifies the backup and the chip's identity: the port's USB serial number
   must be the backed-up chip's MAC, `esptool flash_id` must report the same chip, and the flash must be 16 MB. It then
   builds the image and writes only the bootloader, the partition table and the application. Other Espressif boards may
   stay plugged in; after a backup, `python tools/dongle_id.py rom-port` prints the dongle's download port.

3. **Restore** the factory image when needed (from download mode):

   ```sh
   tools/restore.sh PORT
   ```

   It checks the same backup and target and writes all original bytes.

See [Flash and restore](docs/usage.md#flash-and-restore) for details.

## Tests

- `tools/test_host.sh`: the host tests, no device needed. C suites under AddressSanitizer/UndefinedBehaviorSanitizer
  (the SCSI target and Bulk-Only transport, CD frames, the HID engine and gate, the HOGP parser and mixer, BLE peer
  policy, the command table and echo rule, answer-disk rendering), FatFs and the file manager on generated FAT12/16/32
  and exFAT images with an independent checker and a power-cut harness, the Python tools against simulated dongles, the
  control page in Node.js and in headless Microsoft Edge. Some suites compile sources from the ESP-IDF tree at
  `.idf/esp-idf` (cJSON, for example), so link ESP-IDF with `tools/setup.sh --idf` first.
- `tools/mac_batch.sh [LOG_DIR]`: the unattended device batch on macOS. It **flashes the dongle** (the seed image, then
  the normal firmware), writes the samples under `/tdongle/` and runs every device check; no keyboard or mouse input
  reaches the Mac. It needs the factory backup, an unlocked Mac (run it under `caffeinate -dimsu`), Bluetooth on and a
  TF card in the dongle. `TD_BATCH_SKIP` names checking steps to leave out; the file-manager step writes on the card
  (only inside `/tdongle/fm-test`) only with `TD_BATCH_FM_WRITE=1`. The script's header lists every step.
- `tools/sim_dongle/`: a software model of the dongle built from the firmware's own SCSI, Bulk-Only, answer-disk, HID
  and card-map sources, attached to a QEMU/KVM guest with OVMF through usb-redir, on a Linux machine with KVM/QEMU. It
  boots installer ISOs, reads the answer disk, types scripts into the emulated target, and exercises reader mode and
  medium changes under Linux. The headers of `tools/sim_dongle/run.sh` and `build.sh` describe it.

## Status and limitations

- **Verified on the device with macOS:** streamed disk and disc images (read-only and writable), the CD-ROM sample
  with raw CD frames, medium changes on LUN 0 (image disk and tray), legacy packages, the power-on image and the tools
  disk, the answer disk, Bluetooth control from desktop Edge (Web Bluetooth), the HID interface (descriptor, gate and
  silence; checks are dry and never type into the Mac), the BLE receiver's scan in dry mode, reader mode (read-only),
  and the file manager over USB serial.
- **Verified in the Linux emulator** (QEMU/KVM with OVMF): UEFI boot of a Debian installer ISO from the drive, the
  answer disk read by Debian's installer, scripts typed into the target, emulated BLE keyboards and mice forwarded by
  the receiver, reader mode read-write with eject, and medium changes.
- **Not verified:** Windows hosts; booting a physical PC from the dongle; pairing a real Bluetooth LE keyboard or
  mouse; the iPhone path (iOS browsers with Web Bluetooth open only https pages, and WebBLE's App Store release 1.7.1
  lacks the Shortcuts action the loader needs, see [phone control](docs/usage.md#phone-control-bluetooth-le)); the
  BOOT button pages on the device (they are host-tested; the device batch does not press the button); write speed in
  reader mode.
- **Not implemented:** Bluetooth Classic, CD audio, Blu-ray media, Wi-Fi, firmware OTA, file management outside
  `/tdongle/` from the page (reader mode gives the computer the whole card).
- **USB identity:** VID:PID `303A:4010` is a local development identity used only for prototype testing. It is not an
  assigned product identity for this project and must be replaced with a legitimately allocated identity before any
  public hardware distribution. The firmware is not an official LILYGO or Espressif product.

## License

Copyright (C) 2026 Yuanzhao Niu

td-usb-tool is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later
version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See [LICENSE](LICENSE) for the full text.

This covers the code written for td-usb-tool. The third-party components keep their own licenses, listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Additional permission under GNU GPL version 3 section 7

If you modify this Program, or any covered work, by linking or combining it with the precompiled libraries that
Espressif Systems distributes only in object form (the Wi-Fi, Bluetooth and PHY libraries of ESP-IDF), or with
modified versions of those libraries, containing parts covered by the terms of the Apache License 2.0 or the Espressif
Modified MIT License, the licensors of this Program grant you additional permission to convey the resulting work.
Corresponding Source for a non-source form of such a combination need not include the source code of those
libraries; it must still include the source code of the covered work.

This permission is given for the code written for td-usb-tool only; it does not change the license of any
third-party component.
