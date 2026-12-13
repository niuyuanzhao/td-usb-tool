# T-Dongle S3 hardware and how the firmware uses it

## The board

- ESP32-S3 (QFN56), 40 MHz crystal, Wi-Fi and Bluetooth LE; the firmware uses Bluetooth LE only.
- 16 MiB quad SPI flash. The standard board has no PSRAM and the build disables it; the Plus board is not supported.
- ST7735 160 x 80 display (landscape, no touch), one BOOT button, an APA102 RGB LED, a TF (microSD) slot on SDMMC.
- USB through the chip's internal full-speed PHY: while the application runs it is the composite device (CDC, mass
  storage, HID; `303A:4010`), in ROM download mode the USB Serial/JTAG (`303A:1001`). Both are never present at once.

| Function | GPIO / mode |
|---|---|
| USB D- / D+ | 19 / 20, internal PHY |
| BOOT | 0, active low; held while plugging in: ROM download mode; afterwards read by the application ([the button](usage.md#the-button)) |
| LCD MOSI / SCLK / CS | 3 / 5 / 4, SPI2 |
| LCD DC / RST / backlight | 2 / 1 / 38; backlight active low |
| LCD orientation | inverted BGR, landscape gap (1,26), mirror(false,true) |
| APA102 data / clock | 40 / 39, BGR wire order |
| SDMMC CLK / CMD | 12 / 16 |
| SDMMC D0 / D1 / D2 / D3 | 14 / 17 / 21 / 18 |
| Optional QWIIC/UART | TX43 / RX44; presence depends on the variant |

## Display, LED and button

The screen is a 32-column by 10-row text grid in Spleen 5x8; only one 320-byte scanline is buffered and rows are
drawn synchronously by the core-1 command/UI task. The status page shows the Bluetooth name and phone state, the disk
or disc the computer sees and whether it uses it, the TF catalog and the last result; while a phone pairs it shows
only the six-digit passkey, and while a BLE keyboard pairs, that keyboard's passkey. The button's pages and gestures
(key page, key check, showing the tools disk, the emergency stop during HID output) are one table,
`main/buttons.def`; see [the button](usage.md#the-button).

The APA102 runs at a low global brightness; its colours are status hints, not calibrated.

## Cores and tasks

- Core 0: the USB task alone (TinyUSB device stack, the project's Bulk-Only transport and SCSI target, the HID send
  path and the button's interrupt).
- Core 1: the media worker (it streams every image off the card, serves the answer disk, runs card jobs: scans,
  mounts, the file manager, reader mode), the command/UI task, and the NimBLE host and controller tasks.

The worker hands USB its data through a zero-copy buffer pool, so core 0 never waits on the card. The card has one
session owner at a time (`td_board`'s SD session).

## The TF card

Images are mapped once to card sectors and streamed; nothing large is copied into RAM. The firmware writes the card
only in three ways: a writable image's own existing sectors (`mount <id> rw`), the file manager under `/tdongle/`, and
reader mode, where the computer owns the whole card. FatFs writes happen only inside a file-manager or seed job; the
recovery build contains no card write code at all, and no build contains a formatter (`tools/check_symbols.py`). See
[usage](usage.md) for the rules.

## Flash, NVS and recovery

The partition table keeps the factory app slot and NVS (Bluetooth bonds, the power-on image, answer values, the tools
setting). NVS is never erased by the firmware: a failed initialisation is reported, not answered by erasing.

Before the first flash, read the complete 16 MiB factory image (`tools/backup.py`); it is kept under `backup/` with mode
0600, ignored by version control, and can contain NVS secrets, so never publish it. `tools/flash.sh` refuses to write
unless that backup verifies and the connected chip is the backed-up one; `tools/restore.sh` writes the factory image
back. No eFuse or security setting is ever changed.

ROM download mode: unplug, hold BOOT, plug in, release; or CDC `download` once the computer has ejected the disks.

## Sources

- https://github.com/Xinyuan-LilyGO/T-Dongle-S3/tree/03d51691e70271aeb988d0d1d930650595176736
- https://wiki.lilygo.cc/products/t-dongle-series/t-dongle-s3/
- https://docs.espressif.com/projects/esp-usb/en/latest/esp32s3/usb_device.html
