# T-Dongle USB Tool: user guide

This guide describes the firmware's behaviour and its command protocol, `td-usb-tool/0.7` (the reply to `ping`).
Section headings carry the version that introduced a feature:

| Version | Feature |
|---|---|
| v0.2 | Legacy profile packages on the TF card ([profiles.md](profiles.md)) |
| v0.3 | The Bluetooth LE control channel and the phone page ([phone control](#phone-control-bluetooth-le)) |
| v0.4 | Disk and disc images streamed from the TF card ([card images](#card-images-v04)) |
| v0.5 | The dongle's own Bulk-Only driver and SCSI target, and the emulated read-only DVD-ROM drive with a tray ([the optical drive](#the-optical-drive-v05)) |
| v0.6 | The keyboard and mouse: DuckyScript scripts, phone live input and the BLE keyboard/mouse receiver ([the keyboard and mouse](#the-keyboard-and-mouse-v06)) |
| v0.7 | The TF card without a card reader: [reader mode](#reader-mode-v07) and the page's file manager ([the card's files](#the-cards-files-v07)) |

The power-on image, the tools disk, the flight recorder and the answer disk are described below
([the power-on image](#the-power-on-image), [the tools disk](#the-tools-disk),
[the flight recorder](#the-flight-recorder), [the answer disk](#the-answer-disk)). The BOOT button has pages and
gestures ([the button](#the-button)); held while plugging in, it enters ROM download mode.

## Phone control (Bluetooth LE)

The phone needs a browser with Web Bluetooth; iPhone Safari has none. The page must be loaded before it can use
Bluetooth, and the dongle cannot send a first page over Bluetooth, so the phone keeps a fixed loader:

1. **Not available on iPhone yet.** Every iOS browser with Web Bluetooth (Bluefy, WebBLE 1.7.1) opens only
   https URLs: no data: URL, local file or offline copy. WebBLE's source has an “Open URL in WebBLE” Shortcuts
   action that its App Store release 1.7.1 does not include. With a release that has it, the loader becomes a
   Shortcut: a “Text” action holding the loader as one data: URL (written by
   `python3 tools/make_page.py --loader-url build.nosync/loader-data-url.txt`; regenerate it and re-create the
   Shortcut after any change to `web/loader.html`), then “Open URL in WebBLE”, added to the Home Screen; WebBLE's
   polyfill does not restrict origins. The loader is not hosted on a public https page, so until such a release,
   control is CDC, or a desktop browser: Chrome/Edge on macOS or Windows have Web Bluetooth (tested with Edge on
   macOS). Serve the loader locally, `python3 -m http.server 8765 --bind 127.0.0.1 --directory web`, and open
   `http://127.0.0.1:8765/loader.html` (localhost counts as a secure context).
2. Tap “连接” and pick `TDongle-xxxx`. The first time, iOS asks for a pairing code: type the six digits the dongle
   screen shows. Pairing is remembered in NVS: 8 bonds total, with at most 6 BLE HID receiver peers leaving at least
   2 bond slots reserved for phones (neither side can evict the other's bonds).
3. The loader asks the dongle for the control page (`page`), which arrives over Bluetooth, and runs it. See
   [the control page](#the-control-page) for what it does; the computer gets the same page over USB serial.

The phone stays on its own network: no Wi-Fi, server, or VPN is involved. Bluetooth carries only the text commands
below, from one phone at a time, over an encrypted link that required the on-screen passkey (LE Secure Connections,
MITM). If NVS cannot be opened it is never erased; the screen then says pairing is not saved.

The screen is a single status page: Bluetooth name and phone state, the disk the computer sees, whether the
computer uses it, the TF catalog, the last result, the power-on image, the tools disk, and on its last row what the
button does on the page shown, cycling every 2 s through each gesture of that page (see [the button](#the-button)).
While HID output runs, the tools-disk row shows the script and its line, `"HID: phone keyboard+mouse"`, or
`"HID: BLE receiver (<n>)"`, and the last row is the stop line in the warning colour. During phone pairing it shows
only the 6-digit code; during BLE keyboard pairing it shows `"Pair BLE keyboard"`, the peer name/address, the 6-digit
passkey, and `"then press Enter"`.

## Computer control (USB serial)

On the computer the dongle is plugged into, no Bluetooth is needed: open `web/control.html` in Chrome or Edge
(Web Serial; Safari and Firefox have none, and the page says so). Keep `control.js` in the same folder; the page
is opened as a local file, with no server or network. Click “连接” and pick the T-Dongle port (the list shows
only ports with the dongle's vendor id, 0x303A). It runs the same control page as the phone, over the USB serial
port (CDC), so it is not limited to the Bluetooth command subset — including full Bluetooth HID receiver management
(`bt`) and USB diagnostics without needing a phone or Web Bluetooth. Only one program can hold the port at a time:
close a serial monitor first. Click “断开串口” in the header to release the serial port cleanly without closing the
tab; clicking “连接” afterwards reopens the granted port (or opens the port chooser if needed). If the dongle restarts
or is unplugged the page says the link dropped; “重新连接” reopens the port Chrome already granted.

A switch to another device on LUN 0 (built-in disk, disk image, drive) re-enumerates USB, so the serial port the page
talks over disappears for a few seconds. The page expects that: it keeps saying it is switching, finds the port again
(the dongle has a USB serial number, so the browser's grant survives) and reports the result; it does not show a
dropped link. Another image for the card image disk, or another disc for the drive, is a medium change on LUN 0 alone
and leaves USB (and the serial port) connected (see the [switching rule](#card-images-v04)). Bluetooth is not
affected.

Bluetooth stays the way to control the dongle while the machine it is plugged into is booting or installing and
has no browser.

## The control page

One page for both links (`web/control.js`):

- **What the computer sees:** the built-in disk, a disk image (read-only or writable) or the drive with its disc
  (CD/DVD, tray open or closed, locked by the computer), whether the computer is using it, and the power-on image
  (a warning with `boot detail` when a power-on restore failed, and a button that makes the next power-on show the
  built-in disk instead).
- **TF card images:** `/tdongle/images` 16 at a time in id order, with next/previous page, kind (disc image,
  disk image read-only/writable, legacy package), size and the skipped files with the reason. Ids with spaces are
  sent with `|`; card names are shown as text, never HTML. “重新读取 TF 卡” reads the card again; the 3-second
  status poll never re-reads the card.
- **Mount:** tap an image and confirm. A writable `.img` offers “只读挂载” (default) and “可写挂载”, which says that
  the computer's writes change the file on the card. An `.iso` while the drive shows a disc, and an image while the
  card image disk shows one, is a medium change on LUN 0 alone, without re-enumeration. “换回内置盘” unmounts.
- **The drive:** “弹出光盘” opens the tray, or, while the computer holds the disc, only asks it to eject (macOS
  ignores that: eject on the Mac); “关上托盘” closes it.
- **Never switched while held:** a disk the computer has mounted is refused, and the page asks for an eject on
  the computer with “已推出，再试一次”: only the current disk or disc for a medium change, every disk (the tools disk and
  answer disk too, when shown) for a switch that re-enumerates USB. There is no force. A failed mount keeps the current
  disk and shows why.
- **Tools disk and answer disk:** toggle `tools on|off` (showing a pending warning until the host ejects when a disk is
  held); open `/tdongle/answers`, edit variables (`number` fields use text input with numeric keypad so invalid entries
  are validated cleanly instead of being silently cleared by the browser), and present or remove the answer disk.
- **The keyboard and mouse:** the sticky “急停” (stop) button sits at the top of the page, under the title, whenever
  the page has read the dongle's status. The keyboard card shows the HID state and how the last activation ended, lists
  `/tdongle/scripts` 16 at a time, offers a per-script pre-flight check (“预演校验”, `hid dry`) without sending any
  reports, and runs the selected script (with a confirmation step on the computer page warning that keys go to the
  computer running the browser). On the phone it also has live input: a text box typed by the dongle, common keys
  (Enter, Tab, Esc, Backspace, arrows, Win, Ctrl-Alt-Del), a touchpad, left/middle/right click, and scroll wheel up/down
  (`hid wheel 3` / `-3`). The computer page has no live input (see [the keyboard and mouse](#the-keyboard-and-mouse-v06)).
- **Bluetooth keyboard and mouse receiver:** available on both the computer page (over USB serial) and the phone page.
  Shows receiver state (`off`/`on`/`dry`/`paused`) and connected/ready counts, switches receiver mode (`on`, `dry`,
  `off`; `dry` disabled while paused), runs a 10 s active scan (`bt scan` + `bt found` polling), starts pairing (with
  a reminder that a keyboard's 6-digit passkey appears only on the dongle screen), and lists bonded peers (`bt peers`
  and `bt counters`) with connect, disconnect, forget (confirmed), and a warning when a keyboard/combo peer paired
  without passkey verification.
- **Reader mode (读卡器):** gives the computer the whole card as a USB card reader's disk, read-write (confirmed: the
  computer may change or even format the whole card) or read-only, and leaves it again; while it lasts the image,
  answer, script and file cards say “读卡器模式中”. When the computer ejects the card the dongle leaves reader mode by
  itself; on the computer page the serial port drops and comes back during that switch, which the page expects. See
  [reader mode](#reader-mode-v07).
- **TF 卡文件 (the card's files):** the folders below `/tdongle` 16 entries at a time, up, refresh, new folder, show
  hidden names, upload (a file chosen on the phone or computer), and for each entry download, rename or move, delete
  (confirmed, with an extra warning for the power-on image, the mounted image and the presented answer set) and a
  checksum. Uploads and downloads show bytes, percent, speed and time left, resume after a dropped link, and are
  checked end to end with SHA-256; the 3-second poll and the stop button keep working during a transfer. Unfinished
  uploads are listed with “续传” (choose the same file again) and “丢弃”. See [the card's files](#the-cards-files-v07).
- **USB diagnostics (computer page only, on demand):** shows the heap, flight-recorder and USB stats already carried by
  `status`, and expands on click to run `ble` + `hid` counters, read or clear `trace` (confirmed), and run `hidtest`
  when HID is idle. None of these run in the 3-second poll.

The legacy select/activate flow is not on the page (the commands remain for CDC and the tests); legacy packages are
in the image list as `profile:<id>` and mount streamed, read-only.

## The keyboard and mouse (v0.6)

The dongle is one USB HID interface with a keyboard (report ID 1, with the boot layout, so a BIOS can use it) and a
mouse (report ID 2, report protocol only). It sends a key or a movement only for an activation that a paired phone,
the USB console, or an explicitly enabled BLE HID receiver started. Otherwise it is silent.

### Safety model

- **Silent by default.** The output gate is closed at boot, after every stop, and at every USB mount and unmount.
  While it is closed the host receives nothing but all-released reports.
- **One activation at a time, for one thing.** Each activation opens the gate for one script run, one phone live
  session, or the BLE HID receiver, and only for the source that asked.
- **Three sources can activate:**
  - a bonded, encrypted, MITM-authenticated BLE session (the phone): script runs and live input;
  - the USB console (the computer page): script runs only;
  - bonded BLE keyboards and mice when `bt receiver on` is set: forwarded input, lazily opening the gate on the first
    non-zero report (see [Bluetooth keyboard and mouse receiver](#bluetooth-keyboard-and-mouse-receiver-mode-3)).
- **Live input comes only from the phone.** Live keyboard, touchpad and text input (`hid key|type|move|click|wheel`)
  is accepted only from a bonded, encrypted, authenticated BLE session. Over USB it is refused: the keys would land on
  the computer that runs the page.
- **Emergency stops.** A stop closes the gate and sends the all-released reports, keyboard first, then mouse. Stops
  other than `finished` and `timeout` also pause the BLE HID receiver (see the pause table below). The stop reasons are
  the `result` names of [the state line](#replies):
  - `command`: `hid stop`, from any channel, at any time;
  - `link`: the phone BLE link goes down while the phone holds the gate, or the last BLE HID device disconnects while
    the receiver holds the gate;
  - `usb`: USB unmount or re-enumeration, or the end of the CDC session that opened a USB-sourced run (a DTR drop or
    a new CDC session). This last rule is deliberate: a run started from the computer page ends with that page's
    session;
  - `timeout`: 5 s without a live command (phone live sessions only; the BLE receiver has no idle timeout);
  - `button`: a BOOT press of either length during output (open when it starts or when it is released); it never
    toggles the tools disk or changes the page (see
    [the button](#the-button));
  - `fault`: the engine could not queue a report it had to send.
  - A script that reaches its end (or a receiver leaving `on` via `bt receiver off|dry`) stops with `finished`, below.
- **Queue.** A finished script keeps the reports it has already queued, so its last keys reach the host, and then the
  releases follow. Every other stop drops the queue, then sends the releases.
- **Nothing is left held after a stop.** Every stop ends with the all-released reports. The counter `nonzero` in
  `hid counters` counts reports with a non-zero payload. On a device that never had an activation it stays 0, however
  often the disks are mounted, because the releases every mount sends are all zero.
- **The computer page never sends live input.** It has no live controls, and its send function refuses any
  `hid key|type|move|click|wheel` line before it reaches the port (`web/control.html`). The phone gets the same page
  over Bluetooth (`page`) with the live controls.
- **A dry run sends nothing.** `hid dry` replies only the summary.

### Scripts

- **Where and what.** `/tdongle/scripts/*.ds` on the TF card, read only. A name is 1 to 47 bytes of `A-Za-z0-9_.-`,
  with no leading dot, and ends in `.ds` with something before it. Hidden names and other kinds of file are neither
  listed nor counted. A `.ds` file whose name breaks the rule is counted as `invalid` and not listed. `scripts` lists
  16 at a time by name.
- **Size.** At most 8192 bytes. A longer script is refused (`script too long`).
- **Language.** The DuckyScript 1.0 subset described in the header of `components/td_hid/td_hid.c`: `REM`,
  `DELAY n` (0 to 60000 ms), `DEFAULT_DELAY n` (also `DEFAULTDELAY`), `STRING text`, `REPEAT n` (1 to 100), and key
  lines. Command and key names are upper case only (`enter` is refused). A key line is one press of its keys, then one
  release: at most six non-modifier keys, the names of [live input](#live-input-phone-only) and, after the first word,
  one ASCII character with its shift (`GUI r`, `CTRL ALT DELETE`). Characters are US-layout printable ASCII. Any other
  byte is refused (`character not typable`).
- **All or nothing.** The whole script is compiled before anything is sent. One unknown word, bad number, over-long
  line or limit overrun refuses the whole script and names its line. A program is at most 2048 operations.
- **Running.** `hid run <name.ds>` types it. `hid stop`, or the BOOT button, stops it. Each report holds the line for
  at least 10 ms (one poll period).
- **Dry run.** `hid dry <name.ds>` plays the script on an ideal clock and sends nothing. It replies the report count,
  the end time and an FNV-1a hash of the report bytes. The host trace tool `components/td_hid/tests/trace.c` prints the
  same hash, so a dry run can be checked on the host.

### Live input (phone only)

Each live command is one action. The first one opens a live session for the phone (state `live`). The session closes
with `hid stop`, with `timeout`, on the phone's disconnect (`link`), or with any other stop. Live input is refused
while a script runs. A number is decimal, with an optional `-` and 1 to 5 digits, and at most 32767 in magnitude.

| Command | Meaning |
|---|---|
| `hid key <KEYS>` | One key combination, pressed, then released: `hid key CTRL ALT DELETE`, `hid key GUI r`. The first word is a key or modifier name; after it, one ASCII character (with its shift) may follow. |
| `hid type <text>` | The text as a script's `STRING` types it. Written as an answer value: `\|` is a space, `%XX` is any byte except `%00`, and a bare space is a usage error. A byte that cannot be typed refuses the whole text. |
| `hid move <dx> <dy> [left+right+middle]` | One relative move, split into reports along a straight line (at most 127 per axis in each report). With buttons named, the move is one complete drag: the buttons are held through the move, and the command ends with one report that releases them. Without buttons, nothing is held. |
| `hid click left\|right\|middle` | The button pressed, then released (the release is an all-buttons-up report). |
| `hid wheel <n>` | The wheel turned `n` detents; positive is away from the user. Nothing is held afterwards. |

Key names are the table of `td_hid_names()` in `components/td_hid/td_hid.c`:
`ENTER ESC ESCAPE BACKSPACE TAB SPACE CAPSLOCK F1`–`F12 PRINTSCREEN INSERT HOME PAGEUP DELETE END PAGEDOWN RIGHT
RIGHTARROW LEFT LEFTARROW DOWN DOWNARROW UP UPARROW MENU APP`; modifiers `CTRL CONTROL SHIFT ALT GUI WINDOWS`.

A live reply is `hid <sub> <err>`, with a detail where one helps:

- `ESP_OK`: accepted and queued.
- `ESP_ERR_TIMEOUT detail=earlier input is still being sent`: four actions already wait. Send it again.
- `ESP_ERR_INVALID_STATE detail=a script is running, or the session is closing` (or `detail=HID output is receiver` while the BLE HID receiver holds the gate).
- `ESP_ERR_INVALID_ARG detail=<td_hid reason>`: a key, text or number was refused. The reason is only the name, such
  as `unknown word`, `character not typable` or `value out of range`; the text itself is never shown.
- `ESP_ERR_NO_MEM`: no memory for the action.
- `error expected <form>`: the arguments do not have the command's form (the form is named).
- Over USB, every live command: `hid <sub> ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone`.

Every live command leaves nothing held when it ends: a key combination is released, a click and a move with buttons
end with an all-buttons-up report, and a move without buttons or a wheel turn holds nothing.

### Bluetooth keyboard and mouse receiver (mode 3)

The dongle can act as a BLE HID (HOGP 1.0 / HIDS 1.0 / HID 1.11) central receiver alongside its phone peripheral link
on core 1 (`components/td_hid/td_hogp.c`, `components/td_ble/td_ble_hid.c`, `main/bt_cmd.c`). ESP32-S3 has Bluetooth
LE only; Bluetooth Classic keyboards and mice are not supported.

- **Connections and bond slots.** Up to **2 simultaneous BLE HID devices** (for example a keyboard and a mouse) can be
  connected at once beside 1 phone peripheral connection (`CONFIG_BT_NIMBLE_MAX_CONNECTIONS=3`). NimBLE holds up to
  **8 bonds** in NVS (`CONFIG_BT_NIMBLE_MAX_BONDS=8`): at most **6 BLE HID peers** are stored in the CRC-32 NVS peer
  table (`tdongle`/`bt_peers`), leaving at least **2 bond slots reserved for phones**. Eviction never drops a phone
  bond for a HID peer and never drops a HID peer for a phone bond; `bt forget` refuses addresses not in the HID peer
  table so it can never delete a phone bond.
- **Report Map parser, Boot fallback, mixer, and LEDs.** On connect the dongle discovers HIDS `0x1812`, reads Report
  Reference descriptors (`0x2908`) and the HID 1.11 Report Map (`0x2A4B`, up to 1024 bytes), and parses modifiers
  (`0xE0..0xE7`), 6KRO/NKRO key arrays, NKRO 1-bit key bitmaps, up to 8 mouse buttons (masked to USB left/right/middle),
  1..16-bit relative X/Y/wheel axes (12-bit and 16-bit axes are decoded and split into <=127-per-axis USB reports;
  tested with an emulated 12-bit mouse, not with a real BLE mouse), and 5-bit keyboard LED outputs
  (Num, Caps, Scroll, Compose, Kana). If the Report Map is missing or fails to
  parse, it falls back to HIDS Boot Protocol (`0x2A22`/`0x2A32` keyboard or `0x2A33` mouse). A 2-slot mixer merges
  keys and buttons across both connected devices and releases only a disconnecting slot's held keys/buttons without
  disturbing the other slot. Host USB keyboard LED changes (`SET_REPORT`) are polled every ~100 ms and written to all
  ready BLE keyboards with an LED output handle.
- **Security rules.**
  - **LE Secure Connections only** (`CONFIG_BT_NIMBLE_SM_LEGACY=n`, 128-bit keys). Legacy-only BLE keyboards are
    refused and disconnected (recorded internally as `pair refused: legacy pairing not supported`; no reply prints
    it, see below).
  - **Screen-only passkey.** Pairing a keyboard uses `DisplayOnly` IO capabilities: the dongle generates a random
    6-digit passkey and shows it ONLY on its own screen (`Pair BLE keyboard`, peer name/address, 6 digits,
    `then press Enter`). The passkey never appears in any command reply, status line, web page, or log.
  - **Just Works (unauthenticated) links.** The bonding policy does not test `authenticated`: an encrypted LE SC link
    of any device can bond, so a Just Works keyboard can bond as well as a mouse. The keyboard reports of every
    `!authenticated` link are dropped by `td_hogp_mixer_input()` and counted in `kbd_blocked` (also counted in `dry`
    mode). The rule "Just Works for mice only" is therefore enforced at input, not at bonding: a bonded keyboard with
    `auth=0` types nothing, and `bt peers` and the page flag it.
  - **No unsolicited pairing.** Unknown peripherals cannot initiate pairing or encryption; only an explicit `bt pair`
    or a known bonded HID peer is accepted.
  - **RPA reconnect.** Reconnecting bonded peers that advertise with Resolvable Private Addresses (RPAs) uses the
    controller resolving list and a host-side IRK fallback (`ah(irk, prand)` via NimBLE's SM AES-128) against offline
    bonded HID peers only (never phone bonds).
- **Receiver modes (`bt receiver on|off|dry`).**
  - `off` (default, persisted in NVS): no forwarding, no auto-reconnect scan.
  - `on` (persisted in NVS): forwards decoded input to USB and runs a background passive scan (480 ms interval / 30 ms
    window, 6.25% duty cycle) to auto-reconnect offline bonded HID peers whenever a slot is free.
  - `dry` (runtime-only, not persisted): connects/auto-reconnects and decodes reports (counting `decoded`, `dry`, and
    `kbd_blocked`) without opening the USB HID gate or emitting any USB report.
  - `paused` (runtime-only): entered when a pausing gate stop occurs while `on` or `dry` (see the table below); stops
    forwarding and auto-reconnect. `bt receiver dry` is refused while paused (`receiver is paused; use on or off`);
    only explicit `bt receiver on` or `bt receiver off` leaves `paused`. Leaving `on` releases any held keys/buttons
    before silencing output.
- **USB HID gate and pause table.** The receiver never opens the USB HID gate until the first non-zero decoded report
  arrives (all-zero release reports keep the gate closed). Once open (`TD_HID_SRC_RECEIVER`, `hid state=receiver`), it
  has no 5 s idle timeout and closes with `link` when the last BLE HID device disconnects, or `finished` when receiver
  mode leaves `on`. Reports arriving while a script or phone live session holds the gate are dropped without blocking
  NimBLE. When any stop closes the gate, `hid_stop_pauses_receiver()` (`main/hid_cmd.c`) decides whether the receiver
  is paused (`on`/`dry` -> `paused`; `off` stays `off`). A forwarding session that loses its last BLE HID device
  therefore stops with `link` and leaves the receiver `paused`: auto-reconnect then waits for `bt receiver on`. A
  disconnect while the gate is still closed (nothing forwarded yet) pauses nothing.

| Gate stop reason | Pauses BLE receiver? |
|---|---|
| `command` (`hid stop`), `button` (BOOT press), `usb`, `link`, `fault` (or unknown) | Yes (`on`/`dry` -> `paused`) |
| `finished` (script ended or `bt receiver off\|dry`), `timeout` (phone live idle), `none` | No |

- **Commands and replies** (available over both USB CDC and Bluetooth; omitted in recovery and no-BLE builds; every
  reply line <= 158 bytes with peer names sanitized and placed last; formats from `main/bt_cmd.c`). Only the
  validation happens before the reply: `ESP_OK` on `bt scan`, `bt pair`, `bt connect`, `bt disconnect`, `bt forget`
  and `bt receiver` means the request was queued for NimBLE's host task, not that it finished. The outcome shows in the
  state lines (`bt`, `bt peers`). A refusal NimBLE makes after queueing (for example a legacy-only keyboard, or no free
  HID slot found at connect time) is recorded internally but no reply or status line prints it: the user sees
  `pairing=0` and no new peer.
  - `bt`: `bt receiver=<off|on|dry|paused> scanning=<0|1> pairing=<0|1> peers=<n> connected=<n> ready=<n>` (this line
    also appears in `status`), then `bt counters decoded=<n> forwarded=<n> dry=<n> kbd_blocked=<n> parse_fail=<n>`.
  - `bt scan`: starts a 10 s active discovery scan (50 ms interval / 30 ms window, duplicates not filtered so scan
    responses supply names), cancelling any background auto-reconnect scan. Replies `bt scan ESP_OK` (or
    `bt scan <err> detail=<text>`).
  - `bt found`: `bt found scanning=<0|1> count=<n>`, then up to 16 `bt dev addr=<aa:bb:cc:dd:ee:ff> type=<pub|rnd|?>
    rssi=<dBm> kind=<kbd|mouse|combo|-> bonded=<0|1> name=<text>` lines (HID devices first, then descending RSSI).
  - `bt pair <addr> [pub|rnd]`: connects and pairs with `<addr>` (17-char hex). If `pub|rnd` is omitted, the address
    type is taken from the known HID peer table or the last scan cache (otherwise refused:
    `address type unknown: run bt scan first`). Replies `bt pair <err> [detail=…]`.
  - `bt connect <addr>`: reconnects a known, bonded HID peer (refuses unknown peers with
    `ESP_ERR_NOT_FOUND detail=not a known HID peer`). Replies `bt connect <err> [detail=…]`.
  - `bt disconnect <addr>|all`: disconnects the named connected peer (or cancels an in-flight pairing to it), or
    disconnects all connected peers and cancels any in-flight pairing (`all`), releasing held keys/buttons. Replies
    `bt disconnect <err> [detail=…]`.
  - `bt forget <addr>`: disconnects if online, removes the NimBLE bond and resolving-list entry, and removes the peer
    from the HID peer table (refuses unknown addresses with `ESP_ERR_NOT_FOUND detail=not a known HID peer`, never
    touching phone bonds). Replies `bt forget <err> [detail=…]`.
  - `bt peers`: `bt peers count=<n> max=6`, then one `bt peer addr=<aa:bb:cc:dd:ee:ff> type=<pub|rnd|?>
    state=<ready|discovering|securing|connecting|offline> kind=<kbd|mouse|combo|-> auth=<0|1> blocked=<n> name=<text>`
    per bonded HID peer (per-peer `blocked=` is always 0; the global count is `kbd_blocked=` in `bt counters`).
  - `bt receiver on|off|dry`: sets the receiver mode. Replies `bt receiver <mode> <err> [detail=…]`.

### Replies

Formats from `main/hid_cmd.c` and `main/main.c`.

- **State line**, after `hid run` and `hid stop`, and in `hid` and `status`:
  `hid state=<idle|running|live|receiver> script=<name|-> line=<n> result=<r> detail=<text|->`
  - `state`: `idle` (the gate is closed), `running` (a script), `live` (a phone live session), `receiver` (the BLE HID
    receiver).
  - `script`: the script running or run last; `-` before the first run and during a live session.
  - `line`: the script line reached last, or the line a refusal names.
  - `result`: `-` while an activation runs; `none` before the first one; then how it ended: `finished` (the script
    reached its end), `command`, `link`, `usb`, `timeout`, `button` or `fault`. A run that never started: `refused`
    (the compiler refused the script), `unreadable` (the card could not give it), `nomem`, or `busy` (the gate was held).
  - `detail`: free text, cut to fit the line. Live text never appears in it, and no word or byte of a script ever does.
    A refused script gives only its line number and the error name: `result=refused line=5 detail=unknown word`, or
    `line=0 detail=script too long`. To see the offending word, run the host trace tool locally
    (`components/td_hid/tests/trace.c`); the dongle never sends it.
- **Counters line**, after `hid` alone: `hid counters sent=<n> nonzero=<n> held=<n> refused=<n> dropped=<n>`. Reports
  handed to the host; of them, the ones with a non-zero payload; mouse reports withheld because the host uses boot
  protocol, which has no mouse; submits refused (a non-zero report while the gate is closed, or a full queue); and
  non-zero queued reports a stop discarded.
- **`hid run <name.ds>`**: `hid run <err>`, then the state line.
  - `ESP_OK`: running (the state line says `running`).
  - `ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console`: the channel may not start output (no
    state line follows).
  - `ESP_ERR_INVALID_STATE detail=HID output is <state>`: an activation holds the gate (no state line follows).
  - `ESP_ERR_INVALID_ARG`: the compiler refused the script, or it is longer than 8192 bytes (`result=refused`).
  - The read's error with `result=unreadable`: a missing script (`ESP_ERR_NOT_FOUND`), or a busy card
    (`ESP_ERR_INVALID_STATE`, detail `the card is busy with another job`).
  - `ESP_ERR_NO_MEM` (`result=nomem`).
  - `ESP_ERR_INVALID_STATE` with `result=busy`, when the gate was taken between the check and the start.
- **`hid dry <name.ds>`**: `hid dry reports=<n> ms=<ms> hash=<8 lowercase hex>`. A script that does not compile gives
  `hid dry <err> line=<n> result=refused detail=<reason>`, for example `line=5 result=refused detail=unknown word`, and
  one that cannot be read `hid dry <err> line=0 result=unreadable detail=<text>`.
- **`hid stop`**: `hid stop ESP_OK`, then the state line.
- A bad script name: `error expected hid run <name.ds>` (or `hid dry`).

### The echo rule

Every reply ends with `#done <echo>` in one line. The echo is the whole command, or a prefix followed by `*`, so that no
secret reaches a reply or a log:

- `answer` with an `=`: cut just after the first `=`, then `*`. `answer set <set> <key>=<value>` gives
  `answer set <set> <key>=*`.
- A subcommand whose words may be a secret gives its name and `*`: `answer set` with no `=` gives `answer set *`,
  `hid type` gives `hid type *`, and `hid key` gives `hid key *`.
- A line of data gives its words through the last space, then `*`: `fm put 3 4096 <base64>` gives `fm put 3 4096 *`
  (the data would only travel back again).
- A misspelled subcommand gives `<command> *`: `answer settings` gives `answer *`, and `hid tpye x` gives `hid *`.
- An unknown word followed by more words gives `<word> *`. A lone unknown word is echoed in full (`foo` gives `foo`).
- Any other command is echoed whole. A command longer than 153 bytes is refused; its `#done` carries its first 153
  bytes.

A client accepts a `#done` line when the echo equals the command it sent, or when the echo ends with `*` and the command
starts with the echo minus that `*`. No client knows per-command rules. The table is `main/commands.def`;
`tests/echo_cases.tsv` holds 97 shared cases (including the `bt`, `fm` and `reader` commands), read by the C host test
and by the JavaScript and Python clients' tests.

### The button

The BOOT button (GPIO0) is the dongle's only key. What it does depends on the page shown and on how long it is held.
Every binding is one row of `main/buttons.def`; the behaviour, the key page and the key check are all built from that
table (`main/buttons.c`).

**Gestures.** A press is classed when it is released: under 30 ms it is a bounce and ignored, 30 to 1499 ms is
**short**, 1500 ms or more is **long**. Holding the button while plugging in enters the ROM download mode.

| Page | Short press | Long press |
|---|---|---|
| Status (no HID output) | show the tools disk for this power-on | open the key page |
| Output (an HID activation holds the gate) | stop HID output | stop HID output |
| Key page | open the key check | back to the status page |
| Key check | nothing: shows the press | nothing: shows the press |

- **Output always wins.** While an activation holds the gate, the status page is shown. A press of either length stops
  the output (stop reason `button`) if output is open when the press starts (the interrupt, decided at the start) or
  when it is released (the main loop). Both follow the rule that any press during output is an emergency stop, on the
  conservative side. A press that stops output never toggles the tools disk and never changes the page: the
  interrupt marks the press it used as consumed, a flag decided when the press starts, and the main loop then skips it.
- **Key page**, opened by a long press on the status page: a title, the thresholds (`short 30-1499 ms, long 1500 ms+`),
  one line per binding (`<page> <gesture>: <text>`, the output rows included) and the idle line
  (`idle 10 s: back to status`).
- **Key check**, opened by a short press on the key page: it runs nothing. Each press shows `last: short|long, <ms> ms`
  and the row's text, which says what the status page would do (`would show tools disk (nothing done here)`). A long
  press does not leave it: the table has one action per page and gesture, and the check must run nothing. It leaves only
  after 10 s without a press.
- **Idle return.** The key page and the key check go back to the status page after 10 s without a press.
- **Status line.** The status page's last row cycles every 2 s through each gesture's text for the page shown
  (`BOOT short: show tools disk`, `BOOT long: open the key page`). While output runs it shows the stop line in the
  warning colour.

The button rules are host-tested (`tests/test_buttons.c`); the automated device checks do not press the button. To
check a dongle by hand, press the button through each row of the key page, using the key check where it applies; the
table above is the expected function of each row: status short shows the tools disk; status long opens the key page;
a short or long press during output stops it (no tools toggle, no page change); key page short opens the key check
and long goes back to status; the key check does nothing for either press and shows it, and returns to status after
10 s without a press (the key page too).

### Script samples

`examples/scripts/` holds two samples. The seed (`tools/flash.sh PORT --seed`, then `seed-samples`) writes them to
`/tdongle/scripts/` ([the seed](#the-seed-one-time-provisioning)). A file already there with the same bytes is left
alone; a different file of the same name that is not a known previous version of the sample stops the seed
(`conflict/refused`) and nothing is written. Their dry runs are recorded in `tests/test_script_samples.py`:

| Script | What it does | Dry run |
|---|---|---|
| `hello.ds` | Types one harmless line after 500 ms; no Enter, no shortcut. Open a text editor on the target first. | `reports=48 ms=980 hash=b643a85b` |
| `debian-preseed.ds` | Types the Debian installer's boot parameters for the answer disk in GRUB (`e`, three times DOWN, END, the parameters, F10), the steps that `examples/answers/debian-preseed/README.txt` gives a person. Its REM lines say what to prepare. The installation it starts erases the disk named by the answer set's `disk` variable. | `reports=132 ms=2320 hash=be9eb82b` |

### Device checks

- **Host tests:** `tools/test_host.sh` covers, among others, the HOGP Report Map parser and mixer (`td_hogp`), the BLE
  peer table and eviction (`td_ble_peers`), BLE security and RPA policy (`td_ble_hid_policy`), the `bt` command parser
  and formatter (`bt_cmd`), read-ahead and worker scheduling (`td_readahead`), the Bulk-Only transport and SCSI target
  (`td_bot`, `td_scsi`), `verify_bt_receiver.py` and `verify_answers.py --ephemeral-secrets` against simulated dongles,
  and the headless Edge tests (`tests/test_browser.py` on the unmodified `web/control.html`, `web/loader.html` and
  `web/control.js`). The emulator does not run NimBLE or the firmware's command parser and echo rule; the host tests
  cover those, and the device batch checks them over CDC.
- `tools/verify_hid.py` (the batch's `hid` step) is dry only. It refuses to send anything that could type, click or
  move. Its checks: silence at the start and the end (`state=idle`, `nonzero=0`, `info` says `hid=gated`); USB
  interface 3 is HID boot keyboard (3/1/1), and macOS lists the keyboard and the mouse; the report descriptor macOS read
  from the device (ioreg) equals `td_hid_report_descriptor()` byte for byte; `hidtest`; every sample listed by
  `scripts` with its size; `hid dry` of each sample equal to the host trace; the probe `hid move 0 0` refused over
  USB with `ESP_ERR_NOT_ALLOWED`; `hid stop` (its two releases reach the host, `nonzero` stays 0).
- `tools/verify_bt_receiver.py` (the batch's `bt-receiver` step) is dry only. Every command passes a strict `SAFE`
  whitelist: it never sends `bt receiver on`, `bt pair`, `bt disconnect`, or any non-zero `bt forget`/`bt connect`
  address, and redacts any MAC address or port path from output. It checks: `ping` and `ble` advertising, `status` vs
  `bt` status/counters agreement, HID silence (`nonzero=0`) at start and end, `bt peers` syntax (`max=6`), negative
  probes `bt forget 00:00:00:00:00:00` and `bt connect 00:00:00:00:00:00` returning `ESP_ERR_NOT_FOUND`, a full 10 s
  `bt scan` + `bt found` cycle while confirming phone `ble advertising=1` stays up, and (only when initial mode is
  `off`) a safe `bt receiver dry` -> `bt receiver off` round-trip restored in `finally`.
- `tools/verify_answers.py` accepts `--ephemeral-secrets` (for the default synthetic test set `debian-preseed-test`
  only): when `TD_ANSWER_VALUES` and `TD_ANSWER_VALUE_<KEY>` are unset, any required secret is generated ephemerally in
  memory for that run, registered for output scrubbing before anything is sent, and cleared from NVS at the end. If
  `TD_ANSWER_VALUES` or `TD_ANSWER_VALUE_<KEY>` is set, those values are used instead.
- `tools/mac_batch.sh [LOG_DIR]` is the unattended device batch on macOS. It flashes the dongle and writes the samples
  on the card, so it needs the factory backup (see [flash and restore](#flash-and-restore)), an unlocked Mac (run it
  under `caffeinate -dimsu`), Bluetooth on and a TF card in the dongle. It runs, in order: download, seed-flash, seed,
  download-again, flash, snapshot, images, profiles, ble, answers (`--ephemeral-secrets --reboot --ble-heap`), hid,
  bt-receiver, boot-tools, reader (`verify_reader.py --ro`, writes nothing) and fm. Because the batch passes
  `--ephemeral-secrets`, the answers step needs no external values file by default. The fm step writes on the card,
  only inside `/tdongle/fm-test`, and runs only with `TD_BATCH_FM_WRITE=1`; otherwise it is listed as skipped.
  `TD_BATCH_SKIP` names checking steps to leave out of a run, separated by spaces (for example `TD_BATCH_SKIP=ble`). A
  skipped step is listed as skipped, never as passed or failed. Never skip download, seed-flash, download-again or
  flash: the steps after them assume the firmware those put on the dongle. The script's header describes every step;
  the serial port's name and the chip's MAC are kept out of its logs.
- The emulator, `tools/sim_dongle/run.sh` on a Linux machine with KVM/QEMU and OVMF: `HID_PLAN` sends `run NAME`,
  `stop`, `status`, `shot`, or HOGP commands (`hogp_map`, `hogp_auth`, `hogp_rx`, `hogp_disc`, `hogp_arm`, `hogp_key`,
  `hogp_type`) on the simulator's operator channel at given times, and `HID_CHECK` passes `check_run.py`'s checks (`--hid-quiet`,
  `--hid-run N:END`, `--cmdline`, `--cmdline-cut`, `--hid-mouse`, `--hogp-emitted`, `--hogp-blocked`,
  `--hogp-blocked-max`, `--hogp-last-zero`). Their headers describe them.

## Host-visible functions

- CDC console at 115200 baud (baud value is nominal over USB).
- `TDPROFILE`: 64 KiB immutable FAT12 disk with `README.TXT` and `PROFILE.JSON`. It is explanatory metadata only,
  not a boot disk, answer file, or executable installer.
- One HID interface (boot subclass, keyboard protocol) carrying a keyboard (report ID 1, the boot layout, so a BIOS
  can use it) and a mouse (report ID 2, report protocol only). It is silent until activated (see
  [the keyboard and mouse](#the-keyboard-and-mouse-v06)); at boot and at every mount it sends only all-released
  reports. macOS may offer Keyboard Setup Assistant; no setup is needed.

Keep macOS unlocked during MSC tests: a locked host can automatically eject the disk. Its CDC port may remain.

## CDC commands

Each command is one newline-terminated ASCII line. Every reply ends with `#done <echo>` in one reply line: the
command whole, or, where it may carry a secret or anything at all, a prefix of it followed by `*` (see
[the echo rule](#the-echo-rule)). A command is at most 153 bytes (a longer one is refused), so that line always fits.
Replies and asynchronous SD results may interleave. All replies are bounded to one small line.

| Command | Result |
|---|---|
| `ping` | Versioned reply |
| `info` | Board/build info and profile size. Its `profile id=… hid=gated` line always says `gated`: a fixed word, not the gate's state (that is in `hid` and `status`) |
| `status` | USB/media state, counters and heap; `stats reads=<n> writes_rejected=<n> rx_overflow=<n> tx_dropped=<n>` (`tx_dropped`: reply lines the USB console never received); `reader mode=off\|rw\|ro`; `fm write=ok\|dirty\|reader\|off up=<h\|->`; the HID state line `hid state=…`; the BLE HID receiver line `bt receiver=…` (normal BLE builds) |
| `sd` | Request asynchronous read-only TF metadata probe; returns current snapshot |
| `sdstatus` | Last probe result, capacity and busy flag |
| `hidtest` | The HID gate's self-test, never types a key: with the gate closed, a report pressing `a` is refused and an empty one queued, `hidtest nonzero=ESP_ERR_INVALID_STATE empty=ESP_OK real_keys=0`. While output runs it does nothing: `hidtest ESP_ERR_INVALID_STATE HID output is running` |
| `scripts [after=<name.ds>]` | The scripts under `/tdongle/scripts`, read from the card each time, 16 at a time by name (see [the keyboard and mouse](#the-keyboard-and-mouse-v06)): `scripts result=<err> count=<n> total=<n> invalid=<n> more=0\|1`, then `scripts id=<name.ds> bytes=<n>` per script, `scripts next=<name.ds>` when more follow (pass it as `after=`), `scripts detail=<text>` on an error |
| `hid` | The HID state line `hid state=…` and the counters line `hid counters …` (formats [below](#replies)) |
| `hid run <name.ds>` | Compile the whole script, then open the gate for this channel and type it: `hid run <err>`, then the state line |
| `hid dry <name.ds>` | Compile and play the script on an ideal clock, sending nothing: `hid dry reports=<n> ms=<ms> hash=<8 hex>` |
| `hid stop` | Stop HID output, from any channel, at any time; the releases are sent even when nothing runs: `hid stop ESP_OK`, then the state line |
| `hid key\|type\|move\|click\|wheel …` | Live input, from a paired phone only (see [live input](#live-input-phone-only)); over USB `hid <sub> ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone` |
| `reinsert` | Only after host eject, present the unchanged built-in disk again via USB re-enumeration |
| `reboot [force]` | Refused while the host holds the disk unless `force`; never while a writable image is mounted; restarts the app |
| `download [force]` | Like `reboot`, but returns to ESP32-S3 ROM download mode. `force` is a maintenance restart with a read-only disk mounted; a locked Mac refuses every eject, so unlock it first (or hold BOOT while plugging in) |
| `profiles` / `scan` | Read-only TF profile catalog / rescan request (`scan` also refreshes `images`) |
| `images [after=<id>]` | Card images, 16 per page in id order, read from the card each time: `images result=<err> count=<n> total=<all> invalid=<n> more=0\|1`, then `image id=<file> type=disk\|cdrom bytes=<n> rw=<allowed> disc=auto\|cd\|dvd\|- name=<display name>` per image, `images next=<id>` when more follow (pass it as `after=`), `images detail=<text>` |
| `mount <id> [rw]` | Present one image on LUN 0, streamed off the card. `rw` only if the image allows it. An `.iso` while the drive shows a disc, or an `.img`/`profile:<id>` while the card image disk shows one: a medium change on LUN 0 alone (no re-enumeration; `<id>: mounted disk ro, medium changed` / `disc changed in the tray`), refused while the host holds LUN 0. Anything else re-enumerates USB and is refused while the host holds any disk ([switching rule](#card-images-v04)) |
| `umount` | End the image and present the built-in disk again (re-enumerates USB). Refused while the host holds any disk |
| `trace [live\|clear]` | The flight recorder (see [below](#the-flight-recorder)): saved snapshots `first`/`last`, then the newest 32 live records (`live`: all 128). `clear` forgets the snapshots and restarts the ring. `status` adds `trace total= anomalies= saved= reasons= max_ms= save=` |
| `tools [on\|off]` | The tools disk on LUN 1, or LUN 2 while the answer disk is presented (see [below](#the-tools-disk)): `tools setting=on\|off session=0\|1 shown=0\|1 pending=0\|1` (also in `status`). `off` hides it from the next computer (kept in NVS); a change applies at once if the computer holds no disk, otherwise by itself once it ejects them |
| `answers [after=<set>]` | The answer sets under `/tdongle/answers`, 16 at a time (see [the answer disk](#the-answer-disk)): `answers result=<err> count= total= invalid= more=0\|1`, then `answers id=<set> dir=0\|1` per entry, `answers next=<set>` when more follow, `answers detail=<text>` on an error |
| `answer show <set>` | The set's summary and variables; a secret shows only `set=1` or `set=0`, never its value |
| `answer set <set> <key>=<value>` | Stores one value in the dongle (see [the answer disk](#the-answer-disk)): a space written `\|`, any byte `%XX`; an empty value restores the default. Replies `answer set <err>` and `answer detail=`; its `#done` line ends `<key>=*`, never the value |
| `answer on <set>` / `answer off` | Present the set's answer disk, or remove it. Both wait while the computer holds a disk, then apply by themselves |
| `boot [clear]` | The power-on image: `boot next=<id\|none\|unknown> restored=<id\|none>`, `boot result=<this power-on> store=<NVS> nvs=<init>`, `boot detail=<text>` (also in `status`). `clear`: the next power-on presents the built-in disk; LUN 0 is left alone |
| `eject` | The drive's eject button: opens the tray, or, while the computer holds the disc, only asks it to eject (`ESP_ERR_INVALID_STATE`) |
| `close` | Close the drive's tray; a disc in it becomes ready for the computer |
| `scsi` | SCSI commands the computer sent since the LUNs were presented, by operation code (hex) |
| `select <id>` / `profile` | Prepare and verify a snapshot / inspect state |
| `activate [id=<id>]` | Publish the prepared package. A legacy package (`demo-a`, `demo-b`) is checked against its manifest and then streamed read-only from the card as `profile:<id>`, the same as a mount: no RAM copy. The built-in disk is attached after a detach. Refused while a host holds the disk (configured and not ejected): a disk the computer has mounted is never switched, there is no override. `id=` refuses if the selection changed meanwhile. A failed publish leaves the current media as it was. No host connected: allowed |
| `page` | The phone control page as gzip+base64 lines (Bluetooth loader) |
| `ble` | Bluetooth state: name, advertising/connection/encryption, bonds, counters, link history and reply drops by reason (never the passkey). The link line is `ble advertising= connected= subscribed= encrypted= authenticated=<0\|1> bonded=<0\|1> pairing=<0\|1> mtu=`; a phone counts as paired for HID only with `encrypted=1 authenticated=1 bonded=1` |
| `bt` | BLE HID receiver status line (`bt receiver=… scanning=… pairing=… peers=… connected=… ready=…`) and counters line (`bt counters decoded=… forwarded=… dry=… kbd_blocked=… parse_fail=…`) |
| `bt scan` / `bt found` | Start a 10 s active BLE HID discovery scan / list up to 16 discovered devices (`bt found` + `bt dev` lines) |
| `bt pair <addr> [pub\|rnd]` | Connect and pair a BLE HID keyboard or mouse (LE SC only; keyboard 6-digit passkey shown on screen only) |
| `bt connect <addr>` / `bt disconnect <addr>\|all` | Reconnect a known bonded HID peer / disconnect one or all connected HID peers (also cancels an in-flight pairing) |
| `bt forget <addr>` / `bt peers` | Remove a known HID peer and its bond (never touches phone bonds) / list up to 6 bonded HID peers (`bt peers` + `bt peer` lines) |
| `bt receiver on\|off\|dry` | Switch BLE HID receiver forwarding (`on`/`off` persisted in NVS; `dry` decodes without emitting USB HID; while `paused`, only `on` or `off` is accepted) |
| `inspect <id>` / `inspection` | Explicit read-only recovery inspection of the two package filenames, size and SHA-256 |
| `reader` / `reader on\|ro\|off` | [Reader mode](#reader-mode-v07): `reader mode=off\|rw\|ro result=<err> detail=<text>`; `on`/`ro`/`off` reply `reader <sub> <err>` once queued (the page then reads `profile`), or `reader <sub> ESP_ERR_INVALID_STATE detail=host has the disk mounted: eject every disk of the dongle on the computer first` |
| `fm` | The file manager's state: `fm state fs=<fat12\|fat16\|fat32\|exfat\|-> write=<ok\|dirty\|reader\|off> session=0\|1 up=<h\|-> have=<n> size=<n>`, then `fm cwd=<path\|->` (never touches the card) |
| `fm cd /<path>` | This link's current folder below `/tdongle`: `fm cd <err> [why=<key>]`, then `fm cwd=<path\|->` |
| `fm ls [all] [after=<name>]` | `fm ls <err> [why=] count= total= dirs= hidden= long= more=0\|1`, then `fm e <kind> <bytes> <yyyymmddhhmm> <name>` per entry (kind `f`, `d`, or `u:<id8>:p\|k` an unfinished upload), `fm ls next=<name>` when more follow |
| `fm stat <name>` | `fm stat <err> [why=] id=<8 hex>` (the first cluster), then its `fm e` line |
| `fm mkdir\|rm <name>`, `fm mv <name> <new>\|/<path>` | `fm <sub> <err> [why=<key>]` (`rm`: a file or an empty folder; `mv`: never over an existing name) |
| `fm up <name> <size> <id8> [replace]` | Start or resume an upload: `fm up <err> [why=] h=<n> have=<n> st=p\|k` |
| `fm put <h> <off> <base64>` | `fm put <err> [why=] have=<n>` (`why=offset` gives the right offset) |
| `fm commit <h> <sha256> [t=<seconds>]` | In steps: `fm commit <err> [why=] done=0\|1 hashed=<n> size=<n>`; done=1 once checked and renamed into place |
| `fm abort <name>` | `fm abort <err> removed=<n>`: deletes that name's unfinished uploads |
| `fm get <name> <off> <len>` | `fm d <base64>` lines (about a second's worth of at most 16384 bytes), then `fm get <err> [why=] off= n=<bytes sent> size= id=<8 hex> crc=<CRC-32>` |
| `fm sum <name>` | In steps: `fm sum <err> done=0 hashed= size=`, at the end `fm sum ESP_OK done=1 sha256=<64 hex> size= id=` |
| `fm df` / `fm close` / `fm clock <seconds>` | Free space in steps (`fm df <err> done= pct= free=<n\|-> total= fs=`) / settle the session now / the local time for file times |
| `help` | Command list; `*` marks commands also accepted over Bluetooth |

Who may run a command is a column of `main/commands.def`: every command runs from the USB console; over Bluetooth a
phone runs the rows marked for any link, and the rows that change the card (`fm mkdir|rm|mv|up|put|commit|abort`),
read a file's bytes (`fm get|sum`) or switch reader mode (`reader on|ro|off`) only once it has paired with this dongle
(`<command> <sub> ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console`). USB-only commands answer
`error USB only` over Bluetooth. The `why=` keys of the file manager and the page's texts for them are in
`tests/fm_reasons.tsv`. The recovery image has no `images`/`mount`/`umount`/`eject`/
`close`/`answers`/`answer`/`scripts`/`hid`/`bt`/`fm`/`reader` at all (and no card write code); its `boot` reports that it never restores an image. No-BLE
builds also omit `page`/`ble`/`bt`.

## Card images (v0.4)

Copy files into `/tdongle/images/` on the TF card (FAT32 or exFAT); there is no packing step:

- `*.iso` — a disc in the read-only DVD-ROM drive (size a multiple of 2048; see [the optical drive](#the-optical-drive-v05)).
- `*.img` — a disk (512-byte blocks), read-only unless mounted with `rw`.
- `<name>.json` beside an image (optional): `{"name": "Display name", "readonly": true, "disc": "cd"}`;
  `readonly` forbids `rw`; `disc` (`.iso` only, `cd` or `dvd`) chooses the medium instead of the image size.
- Hidden files (`.` prefix, including macOS `._` files) and other extensions are ignored. Legacy packages under
  `/tdongle/profiles/<id>/` appear as `profile:<id>` (always read-only).
- The id is the filename as it is, spaces and UTF-8 included, up to 47 bytes; a longer name is counted as
  invalid with its reason in `images detail=`, never shortened. Commands and replies are words, so an id writes
  each space as `|`, which FAT and exFAT never allow in a name: `mount Install|macOS.img`. The display name is
  shortened (at a character boundary) only when a line would exceed 159 bytes; the id never is.
- Any number of images: `images` lists 16 at a time and `images after=<last id>` the next 16. Paging goes by id,
  not position, so files added or removed in between neither repeat nor skip the others; `total` and `invalid`
  always count the whole card, and the screen shows `total`.

`mount` maps the file's clusters to card sectors once (read-only FatFs, `CREATE_LINKMAP`) and then serves the
host sector by sector: the image never enters RAM, so size is limited by the card, not by memory. A file in more
than 256 fragments is refused (copy it again onto a less fragmented card). Writing with `rw` changes only the
image's own existing sectors; the card's directory, FAT/bitmap and file size are never modified, and nothing
outside the file can be reached. Full-speed USB tops out at about 1 MiB/s, so this suits boot, network-install,
driver and tool disks rather than multi-gigabyte installer images.

**Switching rule.** A disk the computer has mounted (USB configured and not ejected) is never switched — not by
`activate`, `mount` or `umount`, and there is no `force`. Eject it on the computer first; the page asks for that. A
machine that never ejects (a BIOS, an installer) keeps its disk until it is unplugged.

What the computer has to eject depends on the switch, as with real devices. A host reads each LUN's device type and
INQUIRY product, and the number of LUNs, once when it enumerates the device, and keeps them.

- **A medium change on LUN 0 alone** (`td_usb_change`): LUN 0 stays the same device and takes another medium, the
  way a drive takes another disc or a card reader's slot another card. That is an `.iso` while the drive shows a disc
  (the tray), and an `.img` or legacy package while the card image disk shows one. Only LUN 0 has to be ejected; USB
  stays connected, the tools disk and answer disk stay mounted, and the computer gets UNIT ATTENTION *medium may have
  changed* (06/28/00), reads the new capacity and write protection and mounts the new medium by itself (macOS and Linux
  poll a removable disk with no medium for a new one). Refused with `host has the disk mounted: eject it on the
  computer first`.
- **Another device** (USB re-enumerates, every LUN goes and comes back): the built-in disk to or from an image, a disk
  image to or from the drive, showing or hiding the tools disk or the answer disk, reader mode, `reinsert`. Every disk
  has to be ejected; refused with `host has the disk mounted: eject every disk of the dongle on the computer first`.
  `tools` and `answer` changes wait instead and apply by themselves once every disk is ejected.

A disk the computer ejected stays ejected until a re-enumeration or until the dongle puts a medium in it: a medium
change on LUN 0 does not bring back a tools disk the computer ejected earlier.

### The power-on image

Set a dongle up on one computer, then plug it into another: a read-only image on LUN 0 is remembered in NVS and
presented again at the next power-on, before USB starts, so a PC's firmware finds it at once.

- Every change of LUN 0 updates the record: mounting a read-only image remembers it (also a disc changed in the
  tray); a writable image, `umount` or switching to the built-in disk forgets it. A writable image is never presented
  at power-on. A failed publish or mount leaves the record as it was.
- A restore that fails (no card, file renamed, the image no longer fits a disc or disk, no memory) shows the
  built-in disk and keeps the record, so the next power-on with the card in place works again. The reason stays
  in `boot detail=` and the screen's `Boot:` row warns; nothing ever restarts the dongle over it.
- `boot clear` forgets the record without touching what is presented now. Only this one NVS key is ever written
  or removed; NVS (Bluetooth bonds) is never erased. The recovery image ignores the record.
- A record is written only when it changes, so mounting the same image again costs no flash write.

### The tools disk

The dongle carries its own control page: LUN 1 (LUN 2 behind the answer disk) is a small read-only disk `TDTOOLS` with `control.html`,
`control.js` and `README.TXT` (built from `web/` by `tools/gen_tools.py` into the firmware and served from
flash; no heap, no card). Any computer with Chrome or Edge opens `control.html` from it and controls the dongle
over the same USB cable — set the dongle up on one computer, then hand it to another. The page is the firmware's
own, so the two never disagree.

- Shown by default, alongside whatever LUN 0 presents. `tools off` (or the page's “交给目标机前隐藏工具盘”) hides
  it from the next computer, so a picky firmware sees one disk only; the setting is kept in NVS.
- Hidden, it comes back for this power-on with a short press of the button (30 to 1499 ms) on the status page after
  plugging in (holding the button while plugging in still starts the ROM's download mode). `tools on` shows it again for good.
- Showing or hiding it re-enumerates USB, so it follows the switching rule: with a disk held by the computer the
  change waits (`pending=1`, screen: "Tools disk: eject disks to apply") and applies by itself once the computer
  has ejected them. Any media switch applies it too.
- While it is shown, the computer holds two disks: eject both before a switch (the page says so).
- The recovery image never presents it.

### The flight recorder

A PC's firmware loading an installer is a USB host nobody watches. The dongle records every mass-storage command
and transport event, so a failure there can be read afterwards on any computer (or over Bluetooth meanwhile):

- Each command: when, LUN, operation, block and count, what the host asked for (`hi`), what the device meant to
  move (`di`) and moved (`mv`), the CSW status, the sense of a failed command, how long it took, and whether
  bulk IN/OUT stalled, the card failed or a reset aborted it. Events: Mass Storage Reset, clear halt, bus reset,
  invalid CBW, start.
- The last 128 records live in RTC memory (kept across a restart, not across power loss; no heap). After a real
  anomaly — phase error, card error, invalid CBW, the host's reset recovery, or unit attention 28h — and once the
  transport has been quiet for 10 s (`TD_TRACE_SAVE_IDLE_MS`), the latest 64 are saved to NVS (`tdtrace`): `first`
  keeps the first anomaly since `trace clear`, `last` the latest, at most one save per 10 s (`TD_TRACE_SAVE_GAP_MS`).
  A normal UEFI-to-OS bus reset after commands (`HANDOFF`) is still recorded in the RTC ring and counted in
  `anomalies`, but does not trigger an NVS flash write on its own, so SPI flash writes never stall an active boot.
  Unplugging from the target after a real error loses nothing that went wrong.
- Read it with `trace` (CDC or Bluetooth) and make it readable with `tools/trace_decode.py` (operation names,
  sense spelled out, `!` on anything worth a look). The recovery image keeps the RTC ring only and writes nothing.

**Samples.** The seed image (`tools/flash.sh PORT --seed`, then CDC `seed-samples` after ejecting) also writes
`td-sample.iso` (ISO9660, `DATA.BIN` pattern + `SHA256.TXT`) and `td-scratch.img` (empty 8 MiB FAT16) with
`.json` names into `/tdongle/images/`, byte-identical every time (`tools/make_samples.py`); an existing different
file is refused, unless it is a known previous version ([the seed](#the-seed-one-time-provisioning)), and
`td-scratch.img` present with its size is kept whatever the tests wrote into it.
`tools/verify_images.py --iso td-sample.iso --rw-image td-scratch.img` exercises both: macOS mounts the sample as a
CD-ROM (data track `CD_ROM_Mode_1`, cd9660, every file byte-exact, raw frames checked by `tools/verify_cd_raw.py`),
and the writable image keeps its writes. Booting a physical PC from the drive has not been tested.

For the device tests, keep the Mac awake and unlocked, for example by prefixing a run with `caffeinate -dimsu`; it
changes no system setting.

`status` adds `luns count=<n> writes=<n> io_errors=<n> card_retries=<n> card_failures=<n>` and one line per presented
LUN: a disk `lun <i> id=… type=image|ram|tools|answers blocks=… block=512 rw=… ejected=…`, the drive
`lun <i> id=… type=cdrom blocks=… block=2048 rw=0 disc=cd|dvd|none tray=open|closed locked=0|1`. The screen shows
`CD:`/`DVD:`/`Disk:`, the tray and warns while an image is writable.

## The optical drive (v0.5)

The `.iso` LUN is a read-only DVD-ROM drive (SCSI type 0x05, INQUIRY `Virtual DVD-ROM`) with one disc in its
tray, emulated as a real drive would answer, not the smallest subset one host accepts:

- **Medium from the image.** Up to an 80-minute CD (359,849 blocks, about 703 MiB) it is a pressed **CD-ROM**:
  one Mode 1 data track, single finalized session. Larger, a **DVD-ROM**: single layer up to 4.7 GB, else dual
  layer (opposite track path) up to 8.5 GB; larger images are refused. A sidecar `"disc": "cd"` (up to 99
  minutes) or `"dvd"` overrides the choice.
- **Commands.** INQUIRY (+ VPD list), TEST UNIT READY, REQUEST SENSE (sense and UNIT ATTENTION per LUN), READ
  FORMAT CAPACITIES (0x23, also on SBC disks), READ CAPACITY, READ(10)/(12), SEEK, VERIFY, GET CONFIGURATION (profile
  list, core USB, morphing, removable tray, random readable, multi-read, CD read with C2, DVD read, power management,
  real-time streaming — current per disc), MODE SENSE/SELECT (6/10: error recovery, CD parameters, power condition,
  capabilities 2Ah), GET EVENT STATUS NOTIFICATION (operational, power, media), READ TOC formats 0, 1 and 2 (full TOC
  with A0/A1/A2), READ DISC/TRACK INFORMATION, READ HEADER, READ SUB-CHANNEL, **READ CD and READ CD MSF**: raw
  2352-byte ECMA-130 frames synthesized from the 2048 user bytes on core 1 (sync, BCD header, EDC, P/Q parity, C2 bits,
  raw P-W / formatted Q / R-W sub-channel), READ DVD STRUCTURE (physical format per layer, copyright, manufacturing,
  list; "incompatible medium" on a CD), REPORT KEY (region state: none enforced, no CSS), GET PERFORMANCE, SET CD
  SPEED, SET STREAMING, MECHANISM STATUS, PREVENT/ALLOW, START STOP UNIT (tray, power). A data-only drive: no CD audio.
- **Tray.** The computer's eject opens the tray (refused while it prevents removal). `mount <other.iso>` into
  the open tray then `close` happen without USB re-enumeration: the computer gets UNIT ATTENTION *medium may
  have changed* and a new-media event and reads the new disc. This is how multi-disc installs change discs. The
  dongle's `eject` opens the tray only when no computer holds the disc; otherwise it posts an eject-request
  event, as a drive whose tray the computer locked. macOS sends no command at all to a mounted drive (measured:
  none in 10 s idle), so it never sees that request — eject on the Mac. Linux polls media events and, through
  udev, ejects on request (not tested here).
- **Memory.** While the drive holds a disc, about 11 KiB of DMA-capable RAM for CD sector synthesis (including a
  single-sector `READ CD` boundary cache) is allocated and freed when LUN 0 changes to a disk. While any read-only
  streamed image is mounted on LUN 0, a 16 KiB DMA sequential read-ahead window is also allocated, provided the free
  internal heap would still hold at least 60 KiB after that allocation, and freed on unmount (writable images bypass it). Legacy packages stream off the card
  with no RAM copy.

A reset, activation or reinsert intentionally disconnects CDC (Bluetooth stays connected) before a final `#done` may arrive; reconnect by VID/PID,
not a hard-coded macOS port. Re-enumeration invalidates queued commands/replies from the previous USB session;
use a fresh `profile` query after reconnect instead of relying on an old ACK. Inspection reports only the two
explicit package filenames and their lengths/hashes, not their contents or unrelated card directories.

## The answer disk

An installer finds its answer file on a disk: a Kickstart `ks.cfg` on a volume labelled `OEMDRV`, a Debian
`preseed.cfg`, an Ubuntu `user-data` on `CIDATA`, a Windows `Autounattend.xml`. The dongle builds that disk from a
*set* on the card. The firmware knows no installer: every name, path and label comes from the set.

**On the card.** One directory per set, `/tdongle/answers/<set>/`, holding `answer.json` (at most 4 KiB) and the
template or copy files it names. Names follow the card's rules (letters, digits, `_ . -`; 1 to 47 characters; no
leading `.`). A bad name is counted as `invalid` and not listed. `answer.json` has:

- `name`, `label` (the FAT volume label, such as `OEMDRV`), an optional `image` (the card image the set is for),
  and `summary.target` and `summary.destructive`, which are shown before the set can be presented.
- `vars`: `{key, label, kind: text|secret|choice|number, default, choices, max, chars, min}`. A key is a letter, then
  letters, digits or `_` (24 at most). `chars` lists characters and ranges, such as `a-z0-9.-`; a `-` first or last is
  literal. Empty means printable ASCII except space. A choice variable takes one of its `choices`. A number variable
  takes a whole number from `min` (0 if absent) to `max` (required), written as plain digits with no sign or leading
  zero, and its `default`, if any, is a JSON integer; for the other kinds `max` is the longest value in bytes. A
  variable with no `default` is required.
- `files`: `{path, template}` renders a file; `{path, copy}` copies a directory of the set. A template substitutes
  `{{key}}` and nothing else. An unknown key, a required variable with no value, or an unclosed `{{` refuses the
  set and says why. A template is at most 16 KiB, and all rendered text together 32 KiB, held in RAM.

**Presented as** a superfloppy: FAT12 or FAT16 with no partition table, at least 1 MiB, fixed timestamps, so the
same inputs give the same bytes. It is read-only, and the card is only read while the computer reads the disk. It
is always LUN 1 while presented; the tools disk, when shown, comes after it as LUN 2, so that an installer that takes
the first removable disk finds the answers. The LUNs stay contiguous.

**Commands** are in the CDC table above (`answers`, `answer show|set|on|off`) and work over Bluetooth too. `status`
adds `answer set=<set|none> shown=0|1 lun=<n> pending=0|1 result=<err>`, `answer next=<set|none|unknown>
rendered=<RAM bytes> bytes=<disk bytes>` (`unknown`: the power-on record could not be read) and `answer detail=<text>`.

**Values** are stored in the dongle's NVS, one blob per set, in plain text, passwords included: anyone who can read
the dongle's flash can read them. A secret is never shown: not in `answer show`, on the page, on the screen, in the
logs, or on the card, and no value is echoed: the `#done` line of an answer command (first word `answer`) ends just
after its first `=` with `*` (`answer set <set> <key>=*`), or reads `answer set *` when a set command has no `=`. The
phone's loader accepts these lines by the general rule of [the echo rule](#the-echo-rule).

**Power-on.** The set last presented with `answer on` is remembered. The next power-on builds it after the
power-on image is restored and before USB starts, so the installer finds it when it boots. If the set cannot be
built, `answer detail=` says why and no answer disk is presented.

**Debian.** Debian's installer reads its preseed from the first whole-disk filesystem it mounts, without checking
labels. The answer disk comes first, so with the tools disk shown it is still the disk mounted, and the preseed is
found (checked in the emulator with the tools disk shown). The target disk is the `disk` variable (for example `sda`),
written as `/dev/<disk>` in the preseed.

**Samples** are in `examples/answers/`: Kickstart (`OEMDRV`), Debian preseed, Ubuntu autoinstall (`CIDATA`) and a
Windows `Autounattend.xml` with a `$WinpeDriver$` copy. Each chooses its target disk in its installer's documented
syntax, and the file header gives the reference. They are starting points to copy and edit. The emulator tests use the
two `tests/answers/` sets (the Kickstart file was checked with AlmaLinux 10.2's pykickstart for RHEL 10). The Ubuntu
and Windows samples have no end-to-end test.

## Reader mode (v0.7)

For the times there is no card reader at hand: the computer the dongle is plugged into gets the whole TF card as the
disk of a standard USB card reader and manages its files itself (Finder, Explorer, any file manager). Large files,
such as installer ISOs, go on the card this way: USB Full Speed moves about 0.85 MiB/s (measured reading; writing not
measured), against a few KB/s for the page's file manager.

- `reader on` (read-write) or `reader ro` (read-only), from the USB console or a paired phone, or the page's
  读卡器 card. It is a media switch like a mount: refused while the computer holds any of the dongle's disks (eject
  them there first; there is no force), and it re-enumerates USB.
- While it lasts, LUN 0 is the card and the only LUN: INQUIRY vendor `TDLOCAL`, product `TF card reader`, removable
  (SPC-4 RMB), 512-byte blocks, its capacity the card's. No answer disk and no tools disk meanwhile; their settings
  are kept and apply again afterwards. Read-only mode reports the medium write-protected (the WP bit of MODE SENSE,
  SBC-3) and refuses writes with DATA PROTECT / WRITE PROTECTED (27/00).
- The dongle keeps nothing of the card's file system while the computer owns the card. Every command that reads the
  card's files or switches LUN 0 (`images`, `mount`, `umount`, `activate`, `select`, `scan`, `answers`, `answer`,
  `scripts`, `hid run|dry`, `fm`, `inspect`) is refused: `reader mode: the computer has the card; eject it there
  first`. `hid stop`, live input, `bt`, `boot clear`, `trace`, `status` and `reader` keep working.
- It ends when the computer ejects the card: START STOP UNIT with LoEj (SBC-3), which macOS's eject sends (after
  allowing medium removal) and Linux's `eject` sends; or with `reader off` while the computer holds nothing. The
  dongle then presents what a power-on presents (the remembered image and answer set, the tools disk as set) and reads
  the card afresh. A remembered image the computer renamed or deleted gives the built-in disk with the reason, as a
  power-on with the card out does; nothing is forgotten.
- It is never remembered: a power-on never comes up in reader mode, and unplugging the dongle is a power-off. A
  Bluetooth disconnect changes nothing.
- On Linux eject with util-linux `eject` (or the file manager's eject), which allows medium removal first: `umount`
  alone leaves the disk held, udisks' "power off" stops the unit without an eject, and busybox `eject` sends the eject
  while Linux still prevents removal, so the reader refuses it as the standard says (05/53/02) though busybox reports
  success (seen in the emulator). Windows' "Safely Remove Hardware" may not send an eject at all; then the dongle
  stays in reader mode until it is unplugged.
- A write is on the card when the computer is told it is done: the card is idle before the command's status (CSW)
  goes out, so the write cache is reported off (Caching mode page WCE=0) and SYNCHRONIZE CACHE succeeds at once.
  FORMAT UNIT and UNMAP are not offered (ILLEGAL REQUEST, 20/00), as on common USB card readers; a computer formats
  the card with ordinary writes.
- Cards up to 2 TiB can be presented (READ CAPACITY counts blocks in 32 bits here); ESP-IDF 5.5.5 itself opens cards
  up to about 1 TiB.
- `reader` alone: `reader mode=off|rw|ro result=<err> detail=<text>`; `status` has `reader mode=` and LUN 0 shows
  `type=reader`. The screen says `Card reader rw` (or `ro`).

## The card's files (v0.7)

The page's "TF 卡文件" card, and the `fm` commands under it, manage the files below `/tdongle` over either link:
from the phone over Bluetooth too, with no computer at all. Nothing outside `/tdongle` is shown or changed (reader
mode is the way to the rest of the card).

- **What it does:** browse a folder 16 entries at a time by name (`fm ls`, `after=` the last name), move between
  folders (`fm cd /<path>`, per link), make a folder, rename or move (`fm mv`), delete a file or an empty folder
  (`fm rm`), upload, download, and a file's SHA-256 (`fm sum`).
- **Names:** written with `|` for a space, as image ids. At most 100 bytes (UTF-8, Chinese and emoji included).
  Refused for new names: `" * / : < > ? \ |`, control characters, `.` and `..`, a leading or trailing space, a
  trailing dot, and the Windows device names CON, PRN, AUX, NUL, COM1-COM9, LPT1-LPT9 (also with an extension), after
  Microsoft's "Naming Files, Paths, and Namespaces". Hidden names (a leading `.`) are listed with `all` and can be
  deleted or downloaded, never created. Longer names are counted (`long=`) and left to reader mode.
- **Locks:** what the dongle presents cannot be changed under the computer. The mounted image (a legacy package: its
  folder) cannot be deleted, renamed or replaced, nor read while it is mounted writable; nothing inside the presented
  answer set, or one waiting to be presented, is created, changed, deleted or moved; `/tdongle` and its `images`,
  `answers`, `scripts` and `profiles` folders cannot be deleted or renamed. Objects are compared by their first cluster,
  so another spelling of the same name is no way around a lock (`why=mounted`, `answer`, `firmware-dir`). Deleting or
  renaming the power-on image is allowed: the page warns, and the next power-on shows the built-in disk with the reason.
- **Upload:** the page hashes the file (SHA-256) and calls `fm up <name> <size> <id8>` (`id8`: the first 8 hex digits
  of that hash), which starts, or resumes, a hidden temporary file `.<name>.<id8>.tdup` in the same folder. `fm put`
  lines carry the bytes in base64, about 100 bytes each; every 4 KiB written for good is a resume point, so a dropped
  link or a restart continues from there. `fm commit` reads the whole file back from the card and compares its SHA-256;
  only an equal file is renamed into place. A replace goes through `.tdok` and `.tdold` names, so that a power cut at
  any point leaves the old file or the new one, never neither, and the next listing finishes or undoes the step. The
  file keeps its modification time (`t=`); new folders and renames take the time the page sends with `fm clock`.
- **Download:** `fm get` sends a piece at a time as base64 lines with its CRC-32; the page checks every piece, and
  before it saves the file compares `fm sum` (the SHA-256 the dongle computes from the card) with its own.
- **Speed:** about 1 KB/s up and 5-7 KB/s down over Bluetooth (estimates; the phone's loader limits a command to 153
  bytes); over USB serial about 12.6 KB/s up and 358 KB/s down (measured on macOS). On a computer, large files belong
  in reader mode; the computer page says so for files over 1 MB.
- **Who:** listing and folders from any link; changing anything, and reading a file's bytes (`fm get|sum`), only from
  the USB console or a paired phone. Every command takes at most about a second (hashing and counting free space go in
  steps), so `hid stop` never waits long.
- **The file system:** FatFs (FAT12/16/32 and exFAT) writes only inside a file-manager job; the card's file system has
  no other writer. While a session writes, the volume is marked dirty the way the specifications ask (exFAT
  VolumeDirty; FAT16/32 the clean-shutdown bit in FAT[1]; FAT32's FSInfo free count is written as unknown,
  0xFFFFFFFF, which a computer's check may offer to recompute), and about 3 s after the last command the session
  settles and clears its marks. A card that was already dirty (removed while a computer wrote) stays writable, as on
  Linux, but the dongle never clears that mark and the page warns: check the card on a computer (reader mode).
- **Status:** `status` has `fm write=ok|dirty|reader|off up=<h|->` (`off`: no session yet). The reasons a command
  gives (`why=<key>`) and the page's texts for them are in `tests/fm_reasons.tsv`.

## The seed (one-time provisioning)

`tools/flash.sh PORT --seed` flashes the seed firmware (`tools/build_seed.sh`, built with `TD_PROFILE_SEED=ON`). Its
CDC command `seed-samples` writes the fixed samples under `/tdongle/`: the two demo packages, the card-image samples,
every file of `examples/answers` and `tests/answers` (under `answers/`) and the HID scripts of `examples/scripts`
(under `scripts/`). `tools/make_seed.py` generates them; `tools/seed_samples.py` ejects the dongle's disks, runs the
command and checks the result (the batch's `seed` step). The command runs only while the computer holds no disk of the
dongle's.

Each seeded file gets one outcome. The outcomes of all files are decided before the first write, so a refused run
writes nothing at all:

| Card file | Outcome | Counted as |
|---|---|---|
| missing | created | `created` |
| the sample's bytes | left alone | `identical` |
| `td-scratch.img` present with its size (`KEEP_IF_PRESENT`; the device tests write into it) | left alone, whatever its bytes | `kept` |
| a known previous version of the sample, byte for byte | replaced with the sample, then read back | `updated`, path listed |
| only zero bytes, the sample's size (left by a write whose data never reached the card) | replaced, then read back | `remnants` |
| anything else: a file the user may have changed | the whole run refused: `conflict/refused: <path>` | nothing |

This is how dpkg treats a configuration file (Debian Policy Manual, section 10.7, Configuration files; deb-conffiles(5)):
an unmodified previous version is replaced, and a file the user changed is left alone and reported. The job's result
line gives the counts. `seed-report` (USB only, seed firmware) repeats them for the last run, then gives one
`seed-report updated=<path>` line for each updated file; `tools/seed_samples.py` prints both into the batch's `seed.log`.

A previous version is what an earlier seed wrote before the sample changed. The repo keeps its exact bytes in
`tools/seed_previous/<date of the change>/<path below /tdongle>`, one snapshot directory per change. The table holds
earlier versions of the Debian answer sets' `README.txt` and `answer.json`, for both card paths
(`answers/debian-preseed/` and `answers/debian-preseed-test/`). Before you change a sample that a seed may have written, copy its current
bytes into a new snapshot directory, `tools/seed_previous/<YYYY-MM-DD>/` (the date of the change); otherwise the next
seed refuses the card's old copy as a conflict and writes nothing. Never edit an existing snapshot. `make_seed.py`
stops the build on a version that equals the current sample, repeats another version of its path, is all zero bytes,
or belongs to no seeded file (`tests/test_make_seed.py`).

A run that fails while it writes a file (a full card, a card error, a failed readback) leaves that file incomplete or
unverified. The next run refuses it as a conflict, so remove it by hand before you seed again.

## Development

The requirements are in the README's "Building" section. From the project directory:

```sh
tools/setup.sh --idf <ESP-IDF directory> --tinyusb <tinyusb component directory>
tools/test_host.sh
tools/build.sh
```

`setup.sh` links ESP-IDF v5.5.5 as `.idf/esp-idf` and the TinyUSB component `espressif/tinyusb` 0.21.0~2 as
`.deps/espressif__tinyusb`, and checks the pinned TinyUSB component hash. With ESP-IDF already activated (its
`export.sh` sourced, `IDF_PATH` set), `env.sh` uses that ESP-IDF instead; TinyUSB still has to be linked with
`--tinyusb`. The host tests compile ESP-IDF's cJSON from `$IDF_PATH`, else from `.idf/esp-idf`. `tools/build_seed.sh` and `tools/build_recovery.sh` build the seed and recovery images. Generated images,
objects and host-test output stay under `build.nosync/`.

On macOS, with the normal firmware running and the built-in disk shown, `source ./env.sh` and then
`python tools/verify_usb.py --cycles 3` checks the CDC port, the read-only built-in disk and the gated HID interface;
it never sends a key.

### Bluetooth regression on macOS

`tools/make_ble_app.sh --cycles 3` (or `--probe N`: connect, subscribe and write at once, N times, no disk
changes, works while the Mac is locked; add `--page` to also fetch and byte-verify the full control page on every
connection; or `--link`: hold one bonded link and check over USB that the central accepted the 6.0 s supervision timeout
`tmo=600`, no disk changes) runs `tools/verify_ble.py` with a Python that has bleak and pyserial (`TD_BLE_PYTHON`); it
installs nothing. It builds `~/Library/Caches/tdongle-ble-test/TDongle BLE Test.app` (outside any iCloud-synced
folder: the file provider re-adds Finder metadata that codesign refuses) with a Bluetooth usage description and a
stable local code-signing identity. macOS must allow this app under Privacy & Security > Bluetooth. The Python test
itself runs from temporary work files, and the launching host verifies the USB files over a private local socket. This
keeps protected project/volume access out of the Bluetooth app. Results: `build.nosync/verify_ble.log`.

The runner bounds discovery including authorization (30 s), command writes/replies (60 s), each host disk check
(25 s), and the complete app run (10 minutes). Timeouts are failures, not successful regressions. If authorization is
`not determined`, unlock macOS and allow the named app; no automatic grant or TCC reset is performed.

## Flash and restore

After host eject, enter ROM download mode with CDC `download`, or hold BOOT while plugging in. A locked Mac
refuses every eject (loginwindow dissents), so unlock it first. `download force` restarts with a read-only disk
still mounted, never a writable one. The ROM port (`303A:1001`) differs from the application CDC port. Always specify
it explicitly; `PORT` below stands for it (for example `/dev/cu.usbmodemXXXX` on macOS).

Before the first flash, read a complete factory backup from download mode:

```sh
source ./env.sh
python tools/backup.py --port PORT
```

It reads all 16 MB of flash into `backup/`, checks it with SHA-256 and by reading sample blocks again, and records the
chip's identity. The tools below refuse to write without it. Then flash:

```sh
tools/flash.sh PORT
# The seed image (writes the samples under /tdongle once, see the seed):
tools/flash.sh PORT --seed
# No-radio, no-auto-SD-scan recovery image:
tools/flash.sh PORT --recovery
```

Flashing first verifies the original complete backup, original chip identity, ROM VID/PID and 16 MiB flash, then
builds the image. It writes only bootloader, partition table and the new application. It does not erase the full chip
or change eFuses.

The target is recognised by the chip, not by the port's name or by being the only board attached: before anything
talks to the port, its USB serial number must be the backed-up chip's MAC (the ROM's USB Serial/JTAG reports the MAC
as its serial number; the firmware's composite device does too), and `esptool flash_id` must then report the same MAC.
Other Espressif boards (an ESP32-S3 running its USB Serial/JTAG console shows the same `303A:1001`) may stay plugged
in; `tools/mac_batch.sh` and `tools/enter_download.py` find the dongle's port the same way (`tools/dongle_id.py`;
`python tools/dongle_id.py rom-port` prints the download port).

To restore the original image, after entering ROM and explicitly deciding to restore:

```sh
tools/restore.sh PORT
```

The restore script checks the same backup and target and writes all original bytes. A port that is refused belongs to
another chip: find the dongle's port instead of bypassing the target checks. `backup/` may contain secrets;
keep it private, never in a release package. Creating another backup refuses to overwrite the existing factory copy.

## Not implemented

Bluetooth Classic (ESP32-S3 hardware is Bluetooth LE only), CD audio, Blu-ray media, disk installation automation,
Wi-Fi, file management outside `/tdongle` from the page (reader mode gives the computer the whole card), network
credentials and firmware OTA.
