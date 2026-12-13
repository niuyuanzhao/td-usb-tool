// Shared by the web page tests: a minimal DOM and a simulated dongle that answers as main/main.c does.
// Each test brings its own link (fake Web Bluetooth, fake Web Serial). Host only: node >= 18, no packages.
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { crc32 } from 'node:zlib';

export class El {
  constructor(tag) { this.tagName = tag; this.children = []; this.own = ''; this.className = ''; this.disabled = false; this.onclick = null; }
  get textContent() { return this.own + this.children.map(c => c.textContent).join(''); }
  set textContent(v) { this.own = String(v); this.children = []; }
  append(...n) { this.children.push(...n); }
  replaceChildren(...n) { this.own = ''; this.children = n; }
  all() { return [this, ...this.children.flatMap(c => c.all())]; }
}

// Installs document, setInterval and a setTimeout that shortens only the page's own waits: the 300 ms poll wait and the
// 100 ms wait before a live command the full queue refused goes again.
export function installDom() {
  const ids = {};
  globalThis.document = {
    head: new El('head'), body: new El('body'),
    createElement: tag => new El(tag),
    getElementById: id => ids[id],
  };
  const intervals = [];
  globalThis.setInterval = fn => { intervals.push(fn); return intervals.length; };
  const realSetTimeout = globalThis.setTimeout, realClearTimeout = globalThis.clearTimeout;
  const scanTimers = [];
  let nextTimer = 100000;
  globalThis.setTimeout = (fn, ms, ...rest) => {
    if (ms === 1500) {
      const id = nextTimer++;
      scanTimers.push({ id, fn: () => fn(...rest) });
      return id;
    }
    return realSetTimeout(fn, ms === 300 || ms === 100 ? 1 : ms, ...rest);
  };
  globalThis.clearTimeout = id => {
    const i = scanTimers.findIndex(t => t.id === id);
    if (i >= 0) scanTimers.splice(i, 1);
    else realClearTimeout(id);
  };
  const page = () => document.body.textContent;
  const settle = async () => { for (let i = 0; i < 400; i++) await new Promise(r => setTimeout(r, 0)); };
  const tickScan = async () => {
    const t = scanTimers.shift();
    if (!t) return false;
    t.fn();
    await settle();
    return true;
  };
  const find = label => {
    const hits = document.body.all().filter(e => e.tagName === 'button' && e.own === label);
    assert.equal(hits.length, 1, 'button ' + label + ' in: ' + page());
    return hits[0];
  };
  const click = async label => {
    const b = find(label);
    assert.ok(!b.disabled, label + ' disabled');
    b.onclick();
    await settle();
  };
  return { ids, intervals, scanTimers, tickScan, page, settle, find, click };
}

// Image ids travel with each space written as '|' (main/commands.c).
const wire = id => id.replace(/ /g, '|');
// The refusals while the computer holds a disk (main/profiles.h): HELD when a medium change needs LUN 0 let go of,
// HELD_ALL when the switch re-enumerates USB and needs every disk let go of.
const HELD = 'host has the disk mounted: eject it on the computer first';
const HELD_ALL = 'host has the disk mounted: eject every disk of the dongle on the computer first';
const LINE_MAX = 153;  // COMMAND_LINE_MAX (main/commands.h)

// The command table, read from main/commands.def as main.c and commands.c include it: every COMMAND and SUB row,
// whatever its build condition (a row the host build leaves out echoes the same: in full). The permission column:
// CMD_PERM_USB (USB console only), CMD_PERM_LINK (any link) or CMD_PERM_BONDED (USB, or a bonded phone); the older
// table's `remote` true/false reads as LINK/USB, and its SUB rows without the column as LINK.
const DEF = readFileSync(new URL('../main/commands.def', import.meta.url), 'utf8');
const PERM = { true: 'LINK', false: 'USB', CMD_PERM_USB: 'USB', CMD_PERM_LINK: 'LINK', CMD_PERM_BONDED: 'BONDED' };
export const COMMANDS = new Map([...DEF.matchAll(/^COMMAND\("([^"]+)", \w+, (\w+), \w+, COMMAND_ECHO_(\w+), (true|false)\)/gm)]
  .map(m => [m[1], { perm: PERM[m[2]], remote: PERM[m[2]] !== 'USB', echo: m[3], subs: m[4] === 'true' }]));
export const SUBS = new Map([...DEF.matchAll(/^SUB\("([^"]+)", "([^"]+)", \w+, (?:(CMD_PERM_\w+), )?COMMAND_ECHO_(\w+), \w+\)/gm)]
  .map(m => [m[1] + ' ' + m[2], { perm: m[3] ? PERM[m[3]] : 'LINK', echo: m[4] }]));
assert.ok(COMMANDS.get('answer') && COMMANDS.get('hid') && SUBS.get('hid type'), 'main/commands.def read');
assert.ok([...COMMANDS.values(), ...SUBS.values()].every(r => r.perm), 'every row has a known permission');
// The v1.2 rows (spec §3), until main/commands.def has them: the file manager and reader mode.
const ROWS_V12 = { fm: [['cd', 'LINK'], ['ls', 'LINK'], ['stat', 'LINK'], ['mkdir', 'BONDED'], ['rm', 'BONDED'],
  ['mv', 'BONDED'], ['up', 'BONDED'], ['put', 'BONDED', 'DATA'], ['commit', 'BONDED'], ['abort', 'BONDED'],
  ['get', 'BONDED'], ['sum', 'BONDED'], ['df', 'LINK'], ['close', 'LINK'], ['clock', 'LINK']],
  reader: [['on', 'BONDED'], ['ro', 'BONDED'], ['off', 'BONDED']] };
for (const [name, subs] of Object.entries(ROWS_V12)) {
  if (COMMANDS.has(name)) continue;
  COMMANDS.set(name, { perm: 'LINK', remote: true, echo: 'FULL', subs: true });
  for (const [sub, perm, echo] of subs) SUBS.set(name + ' ' + sub, { perm, echo: echo || 'FULL' });
}

// The end line of a reply: '#done <echo>', as main/commands.c command_done_echo makes it from the table. By the first
// word: not a command: the text whole if it is one word, else '<word> *'; TO_EQUALS with an '=': cut just after the
// first '=' with '*' ('<name> *' past 153 bytes); a command with subcommands: no next word, the text whole; a next
// word that is no subcommand of it, '<name> *'; else the subcommand's mode. FULL: the text whole (153 bytes at most);
// WORDS: '<name> [<sub>] *'; DATA: the text through its last space after the row's name (and subcommand), then '*'
// ('fm put 3 4096 *'), as WORDS when there is none or it would pass 153 bytes.
export function doneEcho(text) {
  const len = text.includes(' ') ? text.indexOf(' ') : text.length, name = text.slice(0, len), c = COMMANDS.get(name);
  if (!c) return len === text.length ? text.slice(0, LINE_MAX) : text.slice(0, Math.min(len, LINE_MAX - 2)) + ' *';
  const eq = c.echo === 'TO_EQUALS' ? text.indexOf('=') : -1;
  if (eq >= 0) return eq + 2 <= LINE_MAX ? text.slice(0, eq + 1) + '*' : name + ' *';
  let how = c.echo === 'TO_EQUALS' ? 'FULL' : c.echo, sub = '', after = len;
  if (c.subs) {
    const rest = text.slice(len), lead = rest.length - rest.replace(/^ +/, '').length, word = rest.slice(lead).split(' ')[0];
    if (word && !SUBS.has(name + ' ' + word)) return name + ' *';
    if (word) { sub = word; how = SUBS.get(name + ' ' + word).echo; after = len + lead + word.length; }
  }
  if (how === 'DATA') {
    const last = text.lastIndexOf(' ');
    if (last >= 0 && last >= after && last + 2 <= LINE_MAX) return text.slice(0, last + 1) + '*';
    how = 'WORDS';
  }
  if (how === 'WORDS') return name + (sub ? ' ' + sub : '') + ' *';
  return text.slice(0, LINE_MAX);
}

// The DuckyScript key and modifier names, read from td_hid's table (components/td_hid/td_hid.c, s_names): the only
// list of them; the page's key buttons are checked against it.
const HID_SRC = readFileSync(new URL('../components/td_hid/td_hid.c', import.meta.url), 'utf8');
export const HID_NAMES = new Set([...HID_SRC.slice(HID_SRC.indexOf('s_names[] = {'), HID_SRC.indexOf('};', HID_SRC.indexOf('s_names[] = {')))
  .matchAll(/\{"([A-Z0-9]+)", /g)].map(m => m[1]));
assert.ok(HID_NAMES.has('ENTER') && HID_NAMES.has('GUI') && HID_NAMES.has('F12'), 'td_hid key names read');
// The characters td_hid types (td_hid.c, s_ascii): one CH() row each.
export const HID_ASCII = new Set([...HID_SRC.slice(HID_SRC.indexOf('s_ascii['), HID_SRC.indexOf('s_names[]'))
  .matchAll(/CH\('(\\?.)'/g)].map(m => m[1].length === 2 ? m[1][1] : m[1]));
// A script name (hid_script_name_ok): 1-47 bytes of [A-Za-z0-9_.-], not starting with '.', ending in ".ds".
const scriptNameOk = n => /^[A-Za-z0-9_-][A-Za-z0-9_.-]{0,46}$/.test(n) && n.length > 3 && n.endsWith('.ds');
// The live commands' forms (main/hid_cmd.c, s_live).
const LIVE_USAGE = { key: 'hid key <keys>', type: 'hid type <text> (| for a space, %XX any byte)',
  move: 'hid move <dx> <dy> [left+right+middle]', click: 'hid click left|right|middle', wheel: 'hid wheel <n>' };
const hidNumber = s => /^-?[0-9]{1,5}$/.test(s) && Math.abs(+s) <= 32767;  // hid_cmd_number
const hidButtons = s => { const b = s.split('+'); return b.every(x => ['left', 'right', 'middle'].includes(x)) && new Set(b).size === b.length; };

// The card: 5 named images, 15 plain ones and a legacy package = 21, so the page needs two pages of 16.
function cardImages() {
  const list = [
    { id: 'boot.iso', cdrom: true, bytes: 309248, rw: false, disc: 'auto', name: 'Boot CD' },
    { id: 'debian 13 cd1.iso', cdrom: true, bytes: 681574400, rw: false, disc: 'cd', name: 'Debian 13 CD 1 <b>x</b>' },
    { id: 'debian 13 cd2.iso', cdrom: true, bytes: 681574400, rw: false, disc: 'cd', name: 'Debian 13 CD 2' },
    { id: 'locked.img', cdrom: false, bytes: 4194304, rw: false, disc: '-', name: 'Locked disk' },
    { id: 'scratch.img', cdrom: false, bytes: 8388608, rw: true, disc: '-', name: 'Scratch disk' },
    { id: 'profile:demo-a', cdrom: false, bytes: 65536, rw: false, disc: '-', name: 'Demo A' },
  ];
  for (let i = 0; i < 15; i++) {
    const id = 'pg' + String(i).padStart(2, '0') + '.img';
    list.push({ id, cdrom: false, bytes: 512 * (i + 1), rw: false, disc: '-', name: 'pg' + String(i).padStart(2, '0') });
  }
  return list.sort((x, y) => (x.id < y.id ? -1 : x.id > y.id ? 1 : 0));  // strcmp order, as the dongle lists
}

// ---- the answer disk (main/answer_store.c, components/td_answer, main/profiles.c), on bytes as the C side ----
const ENC = new TextEncoder(), DEC = new TextDecoder();
const REPLY_MAX = 159;  // bytes in one reply line
// answer_text_decode: '|' is a space, %XX any byte but 00 (either case), anything else itself; null when malformed.
export function answerDecode(text) {
  const b = ENC.encode(text), out = [];
  for (let i = 0; i < b.length; i++) {
    if (b[i] === 0x7C) { out.push(0x20); continue; }
    if (b[i] !== 0x25) { out.push(b[i]); continue; }
    const h = String.fromCharCode(b[i + 1] || 0, b[i + 2] || 0);
    if (!/^[0-9A-Fa-f]{2}$/.test(h) || h === '00') return null;
    out.push(parseInt(h, 16)); i += 2;
  }
  return Uint8Array.from(out);
}
// answer_text_encode: ' ' as '|'; '%', '|' and control bytes as %XX; every other byte (UTF-8 too) as itself.
function answerEncode(text) {
  return [...ENC.encode(text)].flatMap(c => c === 0x20 ? [0x7C] : c === 0x25 || c === 0x7C || c < 0x20 || c === 0x7F
    ? [...ENC.encode('%' + c.toString(16).toUpperCase().padStart(2, '0'))] : [c]);
}
// field(): "<head>=<text>", then "<head>+=<more>", each line at most 159 bytes, never splitting an escape or a character.
function field(head, text) {
  const enc = answerEncode(text), lines = [];
  let at = 0, first = true;
  do {
    const h = ENC.encode(head + (first ? '=' : '+=')), room = REPLY_MAX - h.length;
    let take = 0;
    while (at + take < enc.length) {
      const c = enc[at + take], t = c === 0x25 ? 3 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
      if (take + t > room) break;
      take += t;
    }
    lines.push(DEC.decode(Uint8Array.from([...h, ...enc.slice(at, at + take)])));
    if (!take) break;
    at += take; first = false;
  } while (at < enc.length);
  return lines;
}
// td_answer_check_value for a number: canonical decimal (digits, no leading zero but "0"), at most 9 digits, in range.
function checkNumber(x, s) {
  if (!/^[0-9]+$/.test(s) || (s[0] === '0' && s.length > 1)) return x.key + ': not a whole number';
  if (s.length > 9) return x.key + ': above ' + x.max;
  if (+s < x.min) return x.key + ': below ' + x.min;
  if (+s > x.max) return x.key + ': above ' + x.max;
  return '';
}
// td_answer_check_value: length, control bytes, one of the choices, or the chars spec (X-Y ranges; empty: 0x21..0x7E).
function checkValue(x, b) {
  if (x.kind === 'number') return checkNumber(x, DEC.decode(b));
  if (b.length > x.max) return x.key + ': longer than ' + x.max + ' bytes';
  const ctl = b.findIndex(c => c < 0x20 || c === 0x7F);
  if (ctl >= 0) return x.key + ': control character at byte ' + ctl;
  if (x.kind === 'choice') return x.choices.includes(DEC.decode(b)) ? '' : x.key + ': not one of the choices';
  const ok = new Set(), s = x.chars || '';
  if (!s) for (let c = 0x21; c <= 0x7E; c++) ok.add(c);
  for (let i = 0; i < s.length;) {
    const lo = s.charCodeAt(i), range = i + 2 < s.length && s[i + 1] === '-', hi = range ? s.charCodeAt(i + 2) : lo;
    i += range ? 3 : 1;
    for (let c = lo; c <= hi; c++) ok.add(c);
  }
  const bad = [...b].findIndex(c => c > 0x7F || !ok.has(c));
  return bad >= 0 ? x.key + ': character not allowed at byte ' + bad : '';
}
// The sets under /tdongle/answers as answer.json says (decoded); `broken` is a manifest td_answer_parse refuses.
function cardAnswers() {
  return {
    'kickstart-oemdrv': { name: 'Kickstart <b>x</b> 自动安装', label: 'OEMDRV', image: 'AlmaLinux-9-boot.iso', files: 1,
      target: 'the first disk of the target machine (/dev/sda)',
      destructive: 'Everything on /dev/sda: the installer wipes 100% of the partition table | all partitions | all data; there is no undo and no question asked again',
      vars: [
        { key: 'hostname', kind: 'text', label: 'Host name', def: 'alma-test', max: 63, chars: 'a-z0-9.-', choices: [] },
        { key: 'root_password', kind: 'secret', label: 'Root password', max: 64, chars: '', choices: [] },
        { key: 'fs', kind: 'choice', label: 'File system', def: 'xfs', max: 24, chars: '', choices: ['xfs', 'ext4', 'zfs 100% 实验|x'] },
        { key: 'notes', kind: 'text', label: 'Notes', def: 'none', max: 128, chars: ' -~', choices: [] },
      ] },
    'debian-preseed': { name: 'Debian preseed', label: 'PRESEED', image: '', files: 1, target: 'the only disk',
      destructive: 'the whole disk', vars: [{ key: 'user', kind: 'text', label: 'User', def: 'debian', max: 32, chars: 'a-z0-9', choices: [] }] },
    // Like examples/answers/windows-autounattend: disk_id a number without a default (required). logon_count, a number
    // with a default and min 1, is not in the sample: it gives the page a reachable "below min".
    'windows-autounattend': { name: 'Windows autounattend', label: 'UNATTEND', image: '', files: 2,
      target: 'The disk whose DiskID is disk_id, as Windows Setup numbers disks (0 = first disk)',
      destructive: 'WIPES the disk with that DiskID (WillWipeDisk), then creates GPT partitions EFI, MSR and Windows.',
      vars: [
        { key: 'disk_id', kind: 'number', label: 'Disk to wipe: DiskID (0 = first disk)', min: 0, max: 99, chars: '', choices: [] },
        { key: 'logon_count', kind: 'number', label: 'Automatic logons', def: '1', min: 1, max: 9, chars: '', choices: [] },
        { key: 'computer_name', kind: 'text', label: 'Computer name', def: 'TDONGLE-PC', max: 15, chars: 'A-Za-z0-9-', choices: [] },
      ] },
    'broken-set': { broken: 'summary: required object' },
  };
}

// The scripts under /tdongle/scripts: 17 valid names, so the list needs two pages of 16.
function cardScripts() {
  const list = [{ name: 'hello.ds', bytes: 120 }, { name: 'debian-boot.ds', bytes: 410 }, { name: 'bad-word.ds', bytes: 30 }];
  for (let i = 0; i < 14; i++) list.push({ name: 's' + String(i).padStart(2, '0') + '.ds', bytes: 10 + i });
  return list.sort((x, y) => (x.name < y.name ? -1 : x.name > y.name ? 1 : 0));
}

// BLE HID central receiver helpers matching components/td_ble/td_ble_peers.c and main/bt_cmd.c.
const BT_GENERAL_USAGE = 'bt, bt scan|found|peers, bt pair <addr> [pub|rnd], bt connect|forget <addr>, ' +
  'bt disconnect <addr>|all, or bt receiver on|off|dry';
const BT_LINE_MAX = 158;
const BT_PEERS_MAX = 6;
const BT_SLOTS_MAX = 2;
const BT_ADDR_RE = /^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$/;
const BT_RX_TRANS = {
  off:    { off: true, on: true, dry: true,  paused: false },
  on:     { off: true, on: true, dry: true,  paused: true  },
  dry:    { off: true, on: true, dry: true,  paused: true  },
  paused: { off: true, on: true, dry: false, paused: true  },
};
function cleanBtName(raw) {
  let out = '';
  for (const ch of String(raw || '')) {
    if (out.length >= 23) break;
    const c = ch.charCodeAt(0);
    if (c === 0) break;
    if (c === 13 || c === 10) continue;
    const mapped = (c >= 0x20 && c <= 0x7e) ? ch : '?';
    if (!out.length && mapped === ' ') continue;
    out += mapped;
  }
  return out.replace(/ +$/, '');
}
function btCap(line) { return line.length > BT_LINE_MAX ? line.slice(0, BT_LINE_MAX) : line; }
function btInitState() {
  return {
    started: true,
    receiver: 'off',
    scanning: false,
    scanPolls: 0,
    pairing: false,
    pairingAddr: '',
    passkey: '847291',  // screen-only; NEVER formatted into any reply line
    counters: { decoded: 12, forwarded: 5, dry: 7, kbd_blocked: 0, parse_fail: 0 },
    peers: [
      { addr: 'aa:bb:cc:dd:ee:01', type: 'rnd', state: 'offline', kind: 'kbd', auth: true, blocked: 0, name: 'HHKB Hybrid' },
      { addr: '11:22:33:44:55:02', type: 'pub', state: 'ready', kind: 'mouse', auth: false, blocked: 0, name: 'MX Anywhere' },
    ],
    scan: [
      { addr: 'aa:bb:cc:dd:ee:01', type: 'rnd', rssi: -52, kind: 'kbd', name: 'HHKB Hybrid' },
      { addr: 'de:ad:be:ef:00:03', type: 'rnd', rssi: -61, kind: 'kbd', name: '<img src=x onerror=1>' },
      { addr: 'ca:fe:ba:be:00:04', type: 'pub', rssi: -74, kind: 'combo', name: 'Travel Combo' },
    ],
  };
}

// ---- the file manager (spec §2, §3; main/main.c cmd_fm on components/td_store td_fm) and reader mode ----
// A name or path on the wire writes each space as '|' (FAT and exFAT forbid '|', so it is one-to-one).
const fmEnc = s => s.replace(/ /g, '|'), fmDec = w => w.replace(/\|/g, ' ');
const bytesOf = s => ENC.encode(s).length;
const byName = (x, y) => Buffer.compare(Buffer.from(x, 'utf8'), Buffer.from(y, 'utf8'));  // byte order, as strcmp
const same = (x, y) => x.toLowerCase() === y.toLowerCase();  // FAT's case-insensitive lookup (ASCII is enough here)
const FM_NAME_MAX = 100, FM_CWD_MAX = 147, FM_PAGE = 16, FM_GET_MAX = 16384, FM_D_BYTES = 114;
const FM_RESERVED = /^(con|prn|aux|nul|com[1-9]|lpt[1-9])(\.|$)/i;  // Windows device names, with any extension too
// td_fm_name_ok: '' when fine, else the why key: long (over 100 bytes), name (invalid), hidden (a leading '.' where
// one may not be created or renamed to).
export function fmNameWhy(name, allowHidden) {
  if (bytesOf(name) > FM_NAME_MAX) return 'long';
  if (!name || name === '.' || name === '..' || /["*/:<>?\\|\x00-\x1f\x7f]/.test(name) || name[0] === ' ' ||
    name.endsWith(' ') || name.endsWith('.') || FM_RESERVED.test(name)) return 'name';
  return name[0] === '.' && !allowHidden ? 'hidden' : '';
}
// The ESP error a why key comes with (main/main.c fm_err).
const FM_ERR = { 'not-found': 'ESP_ERR_NOT_FOUND', nocard: 'ESP_ERR_NOT_FOUND', name: 'ESP_ERR_INVALID_ARG',
  long: 'ESP_ERR_INVALID_ARG', hidden: 'ESP_ERR_INVALID_ARG', path: 'ESP_ERR_INVALID_ARG', offset: 'ESP_ERR_INVALID_ARG',
  handle: 'ESP_ERR_INVALID_ARG', size: 'ESP_ERR_INVALID_ARG', full: 'ESP_ERR_NO_MEM', mismatch: 'ESP_ERR_INVALID_CRC',
  io: 'ESP_FAIL' };
const fmErr = why => FM_ERR[why] || 'ESP_ERR_INVALID_STATE';
const FM_USAGE = { cd: 'fm cd <path>', ls: 'fm ls [all] [after=<name>]', stat: 'fm stat <name>', mkdir: 'fm mkdir <name>',
  rm: 'fm rm <name>', mv: 'fm mv <name> <name|path>', up: 'fm up <name> <size> <id8> [replace]',
  put: 'fm put <h> <off> <base64>', commit: 'fm commit <h> <sha256> [t=<seconds>]', abort: 'fm abort <name>',
  get: 'fm get <name> <off> <len>', sum: 'fm sum <name>', df: 'fm df', close: 'fm close', clock: 'fm clock <seconds>' };
const FM_FIRMWARE_DIRS = ['/images', '/answers', '/scripts', '/profiles'];
const decimal = s => /^(0|[1-9][0-9]{0,15})$/.test(s || '') && +s <= Number.MAX_SAFE_INTEGER;
const B64 = /^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/;  // RFC 4648, padded
const hex8 = n => (n >>> 0).toString(16).padStart(8, '0');
// FAT time from local seconds (seconds since 1970-01-01 in local time, read with the UTC getters).
const fmStamp = secs => { const d = new Date(secs * 1000), p = (v, n = 2) => String(v).padStart(n, '0');
  return p(d.getUTCFullYear(), 4) + p(d.getUTCMonth() + 1) + p(d.getUTCDate()) + p(d.getUTCHours()) + p(d.getUTCMinutes()); };
const FM_NO_CLOCK = '202601010000';  // FatFs get_fattime without a session clock: 2026-01-01 00:00
const nameSeed = name => [...name].reduce((s, c) => (s + c.charCodeAt(0)) & 255, 0);
// The card's /tdongle: images (sizes as the image list, contents generated), answer sets, scripts, a legacy package,
// and a few files and folders of the user's own: a hidden file, a spaced and a Chinese name, a folder that pages
// (20 files), an empty one, one holding only a hidden file, and a name over 100 bytes (counted, never listed).
function cardTree(images, answers, answerFiles, scripts) {
  let clust = 2;
  const T = '202611201030';
  const file = (name, size, data) => ({ name, size, data: data || null, seed: nameSeed(name), mtime: T, clust: size ? clust++ : 0 });
  const text = (name, s) => { const d = ENC.encode(s); return file(name, d.length, d); };
  const dir = (name, kids) => ({ name, dir: true, kids, mtime: T, clust: clust++ });
  const padded = (s, n) => { const d = new Uint8Array(n).fill(0x0A); d.set(ENC.encode(s).slice(0, n)); return d; };
  const root = dir('', [
    dir('images', images.filter(e => !e.id.startsWith('profile:')).map(e => file(e.id, e.bytes))),
    dir('answers', [...Object.keys(answers).map(id => dir(id, [text('answer.json',
      JSON.stringify({ name: answers[id].name || id, label: answers[id].label || '', vars: [] }).padEnd(200))])),
    ...answerFiles.map(n => text(n, 'Answer sets are folders here.\n'))]),
    dir('scripts', scripts.map(s => file(s.name, s.bytes, padded('REM x\n', s.bytes)))),
    dir('profiles', [file('demo-a.tdp', 65536)]),
    text('notes.txt', 'hello from the card\n'), file('中文 说明.txt', 300), text('.hidden', 'hidden file\n'),
    dir('my files', ['a.txt', 'b.txt', 'c.txt'].map(n => text(n, 'file ' + n + '\n'))),
    dir('docs', Array.from({ length: 20 }, (_, i) => file('doc' + String(i).padStart(2, '0') + '.txt', 100 + i))),
    dir('empty', []), dir('onlyhidden', [text('.keep', '')]), file('L'.repeat(120) + '.txt', 42),
  ]);
  return { root, clust };
}

// payload: the gzip+base64 control page for the `page` command (Bluetooth only); null when not needed.
// source: the channel the page talks over, 'ble' (a phone; bonded unless the test says otherwise) or 'usb' (the
// computer page): Bluetooth runs only the table's remote rows, live HID input is taken only from a bonded phone.
// onSwitch: called when a mount/umount (or reader mode on/off) re-enumerates USB (the serial test drops its port there);
// `publishing` then stays set until a later poll, or until the test clears holdAttach. A medium change on LUN 0 (another
// disc into the drive, another image into the card image disk) does not re-enumerate.
// What the computer let go of (Finder ejects one disk at a time): lun0Ejected (LUN 0; the drive's open tray counts too)
// and othersEjected (the answer disk and the tools disk). `ejected` is status's: every disk presented let go of; setting
// it sets both. hostEject(all): the computer ejects LUN 0 (a disc: the tray opens), and with all every other disk too.
// Permissions (main.c run_command, commands.c command_perm_ok): USB runs every row; Bluetooth runs LINK rows, and
// BONDED rows only while `bonded` (a phone that paired with the dongle); a USB row over Bluetooth is `error USB only`.
export function makeDongle(payload, source) {
  assert.ok(source === 'ble' || source === 'usb', 'makeDongle: source ble or usb');
  const card = cardTree(cardImages(), cardAnswers(), ['README.txt'], cardScripts());
  return {
    source, bonded: true,
    // The file manager: the /tdongle tree, this link's cwd (decoded, null: unset), the session clock (local seconds, 0:
    // none) and every `fm clock` the page sent, the uploads' temp files (kept across link drops) and the active one.
    fmRoot: card.root, fmClust: card.clust, fmCwd: null, fmClock: 0, fmClocks: [], fmUploads: [], fmActive: null,
    fmNextHandle: 1, fmPage: FM_PAGE, fmStep: 32768, fmGetMax: FM_GET_MAX, fmFs: 'exfat', fmWrite: 'ok',
    fmFree: 30 * 2 ** 30, fmTotal: 32 * 2 ** 30, fmFull: false, fmNoCard: false, fmPuts: 0, fmGets: 0,
    fmSumState: null, fmDfPct: 0, fmCorrupt: 0, fmMounted: false, fmBusy: false,  // fmCorrupt: the next n `fm get` replies carry a damaged first byte
    // Reader mode (profiles.c JOB_READER_ON/OFF): off, rw or ro; the bare `reader` line's last result.
    reader: 'off', readerResult: 'ESP_OK', readerDetail: 'reader: off',
    // HID (main/hid_runner.c): the status line's fields, td_usb_hid's counters, the scripts on the card.
    hid: { state: 'idle', script: '', line: 0, result: 'none', detail: '' }, hidSent: 0,
    scripts: cardScripts(), scriptsInvalid: 1, scriptRefuse: { 'bad-word.ds': { line: 3, detail: 'unknown word' } },
    scriptDry: { 'hello.ds': { reports: 14, ms: 420, hash: '1a2b3c4d' }, 'debian-boot.ds': { reports: 32, ms: 960, hash: 'deadbeef' } },
    liveFull: 0,   // the next n live commands find the dongle's queue full (ESP_ERR_TIMEOUT)
    typed: [],     // what live commands did, decoded: ['text', '...'] | ['key', ...] | ['move', dx, dy] | ['click', b]
    host: true, lun0Ejected: false, othersEjected: false, active: 'builtin', publishing: false,
    lun: { type: 'ram', disc: 'none', tray: 'closed', locked: false, rw: false },
    lun0Free() { return this.lun0Ejected || (this.reader === 'off' && this.lun.type === 'cdrom' && this.lun.tray === 'open'); },
    othersShown() { return this.reader === 'off' && (!!this.answer.shown || this.tools.shown); },  // a LUN not shown counts as ejected
    get ejected() { return this.lun0Free() && (this.othersEjected || !this.othersShown()); },
    set ejected(v) { this.lun0Ejected = this.othersEjected = !!v; },
    hostEject(all) {
      this.lun0Ejected = true;
      if (this.reader === 'off' && this.lun.type === 'cdrom') this.lun.tray = 'open';
      if (all) this.othersEjected = true;
    },
    images: cardImages(), invalid: 1, invalidDetail: 'notes.txt: Skipped unsupported file',
    busy: 0, job: null, immediate: false, holdAttach: false, result: 'ESP_OK', detail: '', failMount: null,
    bootNext: '', bootRestored: '', bootResult: 'ESP_ERR_NOT_FOUND', bootDetail: 'no power-on image: the built-in disk',
    tools: { on: true, shown: true, pending: false },
    trace: { total: 4, anomalies: 1, saved: 1, reasons: '01', max_ms: 12,
      records: ['t 100 start d=1', 't 250 cmd l0 28 lba=0 n=8 hi=4096 di=4096 mv=4096 st=0 s=0/00/00 ms=12 f=i----'] },
    stats: { reads: 42, writes_rejected: 0, rx_overflow: 0 },
    heap: { free: 180000, largest: 110000, min: 140000 },
    bleName: 'TDongle-sim', bleBonds: 1,
    bt: btInitState(),
    answerSets: cardAnswers(), answerFiles: ['README.txt'], answerInvalid: 1, answerValues: {},
    answer: { shown: '', want: '', next: '', pending: false, result: 'ESP_ERR_NOT_FOUND', detail: 'no answer disk at power-on' },
    log: [], dropPageLine: false, onSwitch: null,
    handle(cmd) {
      this.log.push(cmd);
      // run_command answers "#done <command>" in one reply line: a longer command never sees its end.
      assert.ok(ENC.encode('#done ' + cmd).length <= REPLY_MAX, 'command too long for its #done line: ' + cmd.length + ' bytes');
      const [name, ...args] = cmd.split(' ');
      const row = COMMANDS.get(name);
      if (row && this.source === 'ble') {  // main.c run_command: the row's permission, then the subcommand's
        const sub = row.subs && args.length ? SUBS.get(name + ' ' + args[0]) : null;
        if (row.perm === 'USB' || (sub && sub.perm === 'USB')) return ['error USB only'];
        if (!this.bonded && (row.perm === 'BONDED' || (sub && sub.perm === 'BONDED'))) {
          return [name + (sub && row.perm !== 'BONDED' ? ' ' + args[0] : '') +
            ' ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console'];
        }
      }
      switch (name) {
        case 'page': {
          assert.ok(payload, 'page requested without a payload');
          const lines = ['page gzip=' + payload.gzip_bytes + ' b64=' + payload.b64.length];
          for (let at = 0; at < payload.b64.length; at += 150) lines.push('p ' + payload.b64.slice(at, at + 150));
          if (this.dropPageLine) lines.splice(2, 1);
          return lines;
        }
        case 'status': {
          const L = this.lun, id = wire(this.active), R = this.reader !== 'off';
          const lun = R ? 'lun 0 id=card-reader type=reader blocks=' + this.fmTotal / 512 + ' block=512 rw=' + +(this.reader === 'rw') +
              ' ejected=' + +this.lun0Free()
            : L.type === 'cdrom'
            ? 'lun 0 id=' + id + ' type=cdrom blocks=151 block=2048 rw=0 disc=' + L.disc + ' tray=' + L.tray + ' locked=' + +L.locked
            : 'lun 0 id=' + id + ' type=' + L.type + ' blocks=128 block=512 rw=' + +L.rw + ' ejected=' + +this.lun0Free();
          const T = this.tools, A = this.answer, alun = A.shown ? 1 : -1;  // the answer disk is LUN 1, the tools disk after it
          const shownA = !R && !!A.shown, shownT = !R && T.shown;  // reader mode presents the card alone
          return ['status usb=' + +this.host + ' suspended=0 cdc=1 media=1 ejected=' + +this.ejected + ' sessions=1',
            'stats reads=' + this.stats.reads + ' writes_rejected=' + this.stats.writes_rejected + ' rx_overflow=' + this.stats.rx_overflow +
              ' tx_dropped=0',
            'active profile=' + id + ' bytes=65536 publishing=' + +this.publishing,
            'luns count=' + (1 + shownT + shownA) + ' writes=0 io_errors=0 card_retries=0 card_failures=0', lun,
            ...(shownA ? ['lun ' + alun + ' id=' + A.shown + ' type=answers blocks=2048 block=512 rw=0 ejected=' + +this.othersEjected] : []),
            ...(shownT ? ['lun ' + (A.shown ? 2 : 1) + ' id=tools type=tools blocks=256 block=512 rw=0 ejected=' + +this.othersEjected] : []),
            'boot next=' + (this.bootNext ? wire(this.bootNext) : 'none') + ' restored=' + (this.bootRestored ? wire(this.bootRestored) : 'none'),
            'boot result=' + this.bootResult + ' store=ESP_OK nvs=ESP_OK', 'boot detail=' + this.bootDetail,
            'tools setting=' + (T.on ? 'on' : 'off') + ' session=0 shown=' + +T.shown + ' pending=' + +T.pending,
            'answer set=' + (A.shown || 'none') + ' shown=' + +!!A.shown + ' lun=' + alun + ' pending=' + +A.pending + ' result=' + A.result,
            'answer next=' + (A.next || 'none') + ' rendered=' + (A.shown ? 1200 : 0) + ' bytes=' + (A.shown ? 1048576 : 0),
            'answer detail=' + A.detail, this.hidLine(),
            ...(this.bt ? [this.btStatusLine()] : []),
            'trace total=' + this.trace.total + ' anomalies=' + this.trace.anomalies + ' saved=' + this.trace.saved +
              ' reasons=' + this.trace.reasons + ' max_ms=' + this.trace.max_ms + ' save=ESP_OK',
            'reader mode=' + this.reader, 'fm write=' + this.fmWriteState() + ' up=' + (this.fmActive ? this.fmActive.h : '-'),
            'heap free=' + this.heap.free + ' largest=' + this.heap.largest + ' min=' + this.heap.min];
        }
        case 'profile':  // the card worker advances while the page polls; pending settings wait while reader mode is on
          if (this.busy && !--this.busy) this.finish();
          else if (this.reader === 'off' && this.tools.pending && (!this.host || this.ejected)) { this.job = { kind: 'tools' }; this.finish(); }
          else if (this.reader === 'off' && this.answer.pending && (!this.host || this.ejected)) this.answerApply();  // the worker applies it
          else if (this.publishing && !this.holdAttach) this.publishing = false;  // USB attached again
          return ['profile active=' + wire(this.active) + ' bytes=65536 selected=builtin prepared=1 busy=' + +!!this.busy +
            ' result=' + this.result, 'profile detail=' + this.detail];
        case 'images': {
          let after = '';
          if (args.length) {
            if (args.length !== 1 || !args[0].startsWith('after=') || args[0].length === 6) return ['error expected nothing or after=<image-id>'];
            after = args[0].slice(6).replace(/\|/g, ' ');
          }
          if (this.busy || this.reader !== 'off') return ['images ESP_ERR_INVALID_STATE'];
          const later = this.images.filter(e => e.id > after), page = later.slice(0, 16), more = later.length > 16;
          return ['images result=ESP_OK count=' + page.length + ' total=' + this.images.length + ' invalid=' + this.invalid + ' more=' + +more,
            ...page.map(e => 'image id=' + wire(e.id) + ' type=' + (e.cdrom ? 'cdrom' : 'disk') + ' bytes=' + e.bytes +
              ' rw=' + +e.rw + ' disc=' + e.disc + ' name=' + e.name),
            ...(more ? ['images next=' + wire(page[15].id)] : []),
            'images detail=' + (this.invalid ? this.invalidDetail : this.images.length + ' images, 0 invalid')];
        }
        case 'mount': {
          const m = cmd.match(/^mount (\S+)( rw)?$/);  // like command_mount_args: <id> or <id> rw, no force
          if (!m) return ['mount ESP_ERR_INVALID_ARG'];
          return this.start('mount', { kind: 'mount', id: m[1].replace(/\|/g, ' '), rw: !!m[2] });
        }
        case 'umount': return this.start('umount', { kind: 'umount' });
        case 'boot':  // like main.c cmd_boot: `boot clear` is a card job
          if (args[0] !== 'clear') return ['error expected nothing or clear'];
          return this.start('boot clear', { kind: 'bootclear' });
        case 'tools': {  // like profiles_tools: the setting, applied at once unless the computer holds a disk
          if (args[0] !== 'on' && args[0] !== 'off') return ['error expected nothing, on or off'];
          if (this.reader !== 'off') return ['tools ' + args[0] + ' ESP_ERR_INVALID_STATE', 'tools detail=reader mode is on'];
          this.tools.on = args[0] === 'on';
          const r = this.start('tools', { kind: 'tools' });
          return ['tools ' + args[0] + ' ESP_OK', ...r.filter(l => !l.startsWith('tools'))];
        }
        case 'eject': {  // td_usb_tray(OPEN): opens, or only asks the computer while it holds the disc
          if (this.lun.type !== 'cdrom') return ['eject ESP_ERR_NOT_SUPPORTED'];
          if (this.host && !this.lun0Free()) return ['eject ESP_ERR_INVALID_STATE asked the computer to eject the disc'];
          this.lun.tray = 'open'; this.lun0Ejected = true;
          return ['eject ESP_OK tray open'];
        }
        case 'close': {
          if (this.lun.type !== 'cdrom') return ['close ESP_ERR_NOT_SUPPORTED'];
          this.lun.tray = 'closed'; this.lun0Ejected = !this.host;  // the computer reads the disc again
          return ['close ESP_OK'];
        }
        case 'answers': {  // like cmd_answers: sets are directories, files are listed as dir=0, bad names counted
          let after = '';
          if (args.length) {
            if (args.length !== 1 || !args[0].startsWith('after=') || args[0].length === 6) return ['error expected nothing or after=<set>'];
            after = args[0].slice(6);
          }
          if (this.busy || this.reader !== 'off') return ['answers ESP_ERR_INVALID_STATE'];
          if (this.answerListError) return ['answers result=' + this.answerListError[0] + ' count=0 total=0 invalid=0 more=0',
            'answers detail=' + this.answerListError[1]];  // the reason as text, like `answer detail=`
          const all = [...Object.keys(this.answerSets).map(id => ({ id, dir: 1 })), ...this.answerFiles.map(id => ({ id, dir: 0 }))]
            .sort((x, y) => (x.id < y.id ? -1 : x.id > y.id ? 1 : 0));
          const later = all.filter(e => e.id > after), page = later.slice(0, 16), more = later.length > 16;
          return ['answers result=ESP_OK count=' + page.length + ' total=' + all.length + ' invalid=' + this.answerInvalid + ' more=' + +more,
            ...page.map(e => 'answers id=' + e.id + ' dir=' + e.dir), ...(more ? ['answers next=' + page[15].id] : [])];
        }
        case 'answer': {  // like cmd_answer
          const [sub, set, pair, ...more] = cmd.slice(7).split(/ +/), usage = ['error expected show <set>, set <set> <key>=<value>, on <set> or off'];
          if (sub === 'off' && set === undefined) return this.answerStart('off', '');
          if (!['show', 'on', 'set'].includes(sub) || !set) return usage;
          if (this.busy) return ['answer ' + sub + ' ESP_ERR_INVALID_STATE'];
          if (sub === 'on' && pair === undefined) return this.answerStart('on', set);
          if (sub === 'show' && pair === undefined) return this.answerShow(set);
          if (sub !== 'set' || pair === undefined || more.length) return usage;
          const eq = pair.indexOf('='), value = eq > 0 ? answerDecode(pair.slice(eq + 1)) : null;
          if (!value || value.length > 128 || ENC.encode(pair).length >= 160) return ['error expected <key>=<value>, the value at most 128 bytes'];
          return this.answerSet(set, pair.slice(0, eq), value);
        }
        case 'info':  // cmd_info
          return ['info board=T-Dongle-S3 cpu=ESP32-S3 cores=2 flash=16MiB psram=disabled idf=v5.5.1',
            'profile id=' + wire(this.active) + ' bytes=65536 readonly=' + +!this.lun.rw + ' hid=gated'];
        case 'ble':  // cmd_ble (main/main.c:774-791): the phone's link
          return [
            'ble started=1 error=ESP_OK name=' + this.bleName + ' persistent=1 bonds=' + this.bleBonds,
            'ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=' + +this.bonded + ' pairing=0 mtu=185',
            'ble commands=12 rx_overflow=0 tx_dropped=0',
            'ble links connects=1 disconnects=0 last_disconnect=0 enc_changes=1 last_enc=0',
            'ble subscribe_events=1 last_reason=1 last_cur=1 drops stale=0 link=0 unsubscribed=0',
            'ble tx waits=0 max_wait=0 giveups=0 timeouts=0 errors=0 last_rc=0 itvl=24 lat=0 tmo=72',
          ];
        case 'trace': {  // cmd_trace (main/main.c:227-232; main/trace_store.c:106-177)
          if (args.length === 1 && args[0] === 'clear') {
            this.trace = { total: 1, anomalies: 0, saved: 0, reasons: '00', max_ms: 0, records: ['t 0 start d=0'] };
            return ['trace clear ESP_OK'];
          }
          if (args.length && !(args.length === 1 && args[0] === 'live')) return ['error expected nothing, live or clear'];
          const tr = this.trace;
          return [
            'trace first none (ESP_ERR_NVS_NOT_FOUND)',
            'trace last none (ESP_ERR_NVS_NOT_FOUND)',
            'trace live now_ms=500 reasons=' + tr.reasons + ' total=' + tr.total + ' anomalies=' + tr.anomalies +
              ' saved=' + tr.saved + ' save=ESP_OK',
            'trace live cmds=' + tr.records.length + ' failed=0 phase=0 stalls=0 medium=0 msr=0 clears=0 resets=0 bad=0 max_ms=' + tr.max_ms,
            ...tr.records,
          ];
        }
        case 'hidtest':  // cmd_hidtest: never while the gate is open
          if (this.hid.state !== 'idle') return ['hidtest ESP_ERR_INVALID_STATE HID output is running'];
          return ['hidtest nonzero=ESP_ERR_INVALID_STATE empty=ESP_OK real_keys=0'];
        case 'scripts': {  // cmd_scripts: the *.ds files, 16 at a time by name
          if (args.length && (args.length !== 1 || !args[0].startsWith('after=') || !scriptNameOk(args[0].slice(6)))) {
            return ['error expected nothing or after=<name.ds>'];
          }
          if (this.busy || this.reader !== 'off') return ['scripts ESP_ERR_INVALID_STATE'];
          const after = args.length ? args[0].slice(6) : '', later = this.scripts.filter(s => s.name > after);
          const page = later.slice(0, 16), more = later.length > 16;
          return ['scripts result=ESP_OK count=' + page.length + ' total=' + this.scripts.length + ' invalid=' +
            this.scriptsInvalid + ' more=' + +more, ...page.map(s => 'scripts id=' + s.name + ' bytes=' + s.bytes),
            ...(more ? ['scripts next=' + page[15].name] : [])];
        }
        case 'hid': return this.hidCommand(args);
        case 'fm': return this.fmCommand(args);
        case 'reader': return this.readerCommand(args);
        case 'bt': return this.btCommand(cmd.length > 2 ? cmd.slice(3) : '');
        default: return ['error unknown command'];
      }
    },
    // ---- HID (main/main.c cmd_hid, hid_run, hid_stop, hid_live; main/hid_runner.c) ----
    hidLine() {  // hid_status_line
      const h = this.hid;
      return 'hid state=' + h.state + ' script=' + (h.script || '-') + ' line=' + h.line + ' result=' + h.result +
        ' detail=' + (h.detail || '-');
    },
    trusted() { return this.source === 'ble' && this.bonded; },  // phone_trusted
    hidEnd(why) {  // the activation ends (finish): a script's end, the live session's 5 s, a stop
      if (this.hid.state !== 'idle') Object.assign(this.hid, { state: 'idle', result: why });
    },
    hidCommand(args) {
      const [sub, ...rest] = args, arg = rest.join(' ');
      if (!sub) {
        return [this.hidLine(), 'hid counters sent=' + this.hidSent + ' nonzero=' + this.typed.length + ' held=0 refused=0 dropped=0'];
      }
      if (sub === 'stop') {
        if (arg) return ['error expected hid, hid run|dry <name.ds>, hid stop, or hid key|type|move|click|wheel <args>'];
        this.hidEnd('command');
        if (this.bt && (this.bt.receiver === 'on' || this.bt.receiver === 'dry')) this.bt.receiver = 'paused';
        return ['hid stop ESP_OK', this.hidLine()];
      }
      if (sub === 'dry') {  // hid_dry (main/main.c:670-690): compile + ideal-clock dry run, never echoes script text
        if (!scriptNameOk(arg)) return ['error expected hid dry <name.ds>'];
        if (this.reader !== 'off') return ['hid dry ESP_ERR_INVALID_STATE line=0 result=unreadable detail=reader mode is on'];
        const s = this.scripts.find(x => x.name === arg), refuse = this.scriptRefuse[arg];
        if (!s) return ['hid dry ESP_ERR_NOT_FOUND line=0 result=unreadable detail=' + arg + ': not found'];
        if (refuse) return ['hid dry ESP_ERR_INVALID_ARG line=' + refuse.line + ' result=refused detail=' + refuse.detail];
        const info = this.scriptDry[arg] || { reports: 4, ms: 80, hash: '0000cafe' };
        return ['hid dry reports=' + info.reports + ' ms=' + info.ms + ' hash=' + info.hash];
      }
      if (sub === 'run') {
        if (!scriptNameOk(arg)) return ['error expected hid run <name.ds>'];
        if (this.source !== 'usb' && !this.trusted()) return ['hid run ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console'];
        if (this.hid.state !== 'idle') return ['hid run ESP_ERR_INVALID_STATE detail=HID output is ' + this.hid.state];
        if (this.reader !== 'off') {  // the card is the computer's: the script cannot be read
          Object.assign(this.hid, { script: arg, line: 0, result: 'unreadable', detail: 'reader mode is on' });
          return ['hid run ESP_ERR_INVALID_STATE', this.hidLine()];
        }
        const s = this.scripts.find(x => x.name === arg), refuse = this.scriptRefuse[arg];
        if (!s) {
          Object.assign(this.hid, { script: arg, line: 0, result: 'unreadable', detail: arg + ': not found' });
          return ['hid run ESP_ERR_NOT_FOUND', this.hidLine()];
        }
        if (refuse) {
          Object.assign(this.hid, { script: arg, line: refuse.line, result: 'refused', detail: refuse.detail });
          return ['hid run ESP_ERR_INVALID_ARG', this.hidLine()];
        }
        this.hid = { state: 'running', script: arg, line: 0, result: '-', detail: '' };
        return ['hid run ESP_OK', this.hidLine()];
      }
      if (!LIVE_USAGE[sub]) return ['error expected hid, hid run|dry <name.ds>, hid stop, or hid key|type|move|click|wheel <args>'];
      if (!this.trusted()) return ['hid ' + sub + ' ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone'];
      const usage = ['error expected ' + LIVE_USAGE[sub]];
      let action = null;
      if (sub === 'type') {
        const b = !rest.length || rest.length > 1 ? null : answerDecode(arg);
        if (!b) return usage;
        if (b.some(c => c < 0x20 || c > 0x7E)) return ['hid type ESP_ERR_INVALID_ARG detail=character not typable'];
        action = ['text', DEC.decode(b)];
      } else if (sub === 'key') {
        if (!rest.length || rest.some(w => !w)) return usage;
        const bad = rest.findIndex((w, i) => !HID_NAMES.has(w) && (i === 0 || w.length !== 1 || !HID_ASCII.has(w)));
        if (bad >= 0) return ['hid key ESP_ERR_INVALID_ARG detail=unknown word'];
        action = ['key', ...rest];
      } else if (sub === 'move') {
        if (rest.length < 2 || rest.length > 3 || !hidNumber(rest[0]) || !hidNumber(rest[1]) || (rest[2] !== undefined && !hidButtons(rest[2]))) return usage;
        action = ['move', +rest[0], +rest[1], ...rest.slice(2)];
      } else if (sub === 'click') {
        if (!['left', 'right', 'middle'].includes(arg)) return usage;
        action = ['click', arg];
      } else {
        if (!hidNumber(arg)) return usage;
        action = ['wheel', +arg];
      }
      if (this.hid.state === 'receiver') return ['hid ' + sub + ' ESP_ERR_INVALID_STATE detail=HID output is receiver'];
      if (this.hid.state === 'running') return ['hid ' + sub + ' ESP_ERR_INVALID_STATE detail=a script is running, or the session is closing'];
      if (this.liveFull) { this.liveFull--; return ['hid ' + sub + ' ESP_ERR_TIMEOUT detail=earlier input is still being sent']; }
      if (this.hid.state === 'idle') this.hid = { state: 'live', script: '', line: 0, result: '-', detail: '' };
      this.typed.push(action);
      this.hidSent++;
      return ['hid ' + sub + ' ESP_OK'];
    },
    // ---- BLE HID central receiver (main/bt_cmd.c & components/td_ble/td_ble_hid_policy.c) ----
    btCounts() {
      const b = this.bt;
      let connected = 0, ready = 0;
      for (const p of b.peers) {
        if (p.state === 'ready' || p.state === 'discovering' || p.state === 'securing') connected++;
        if (p.state === 'ready') ready++;
      }
      return { connected, ready };
    },
    btStatusLine() {
      const b = this.bt, { connected, ready } = this.btCounts();
      return btCap('bt receiver=' + b.receiver + ' scanning=' + +b.scanning + ' pairing=' + +b.pairing +
        ' peers=' + b.peers.length + ' connected=' + connected + ' ready=' + ready);
    },
    btCountersLine() {
      const k = this.bt.counters;
      return btCap('bt counters decoded=' + k.decoded + ' forwarded=' + k.forwarded + ' dry=' + k.dry +
        ' kbd_blocked=' + k.kbd_blocked + ' parse_fail=' + k.parse_fail);
    },
    btPeerState(p) {
      if (p.state === 'ready' || p.state === 'discovering' || p.state === 'securing') return p.state;
      if (this.bt.pairing && this.bt.pairingAddr === p.addr) return 'connecting';
      return 'offline';
    },
    btFinishPair() {
      const b = this.bt;
      if (!b.pairing) return;
      const p = b.peers.find(x => x.addr === b.pairingAddr);
      if (p) p.state = 'ready';
      b.pairing = false;
      b.pairingAddr = '';
    },
    btCommand(arg) {
      const b = this.bt;
      if (!arg) return [this.btStatusLine(), this.btCountersLine()];
      const sp = arg.indexOf(' '), sub = sp < 0 ? arg : arg.slice(0, sp), rest = sp < 0 ? '' : arg.slice(sp + 1);
      const hasTrailing = sp >= 0 && !rest;
      const words = rest ? rest.split(' ') : [];
      const badSpace = hasTrailing || words.some(w => !w);
      switch (sub) {
        case 'scan': {
          if (sp >= 0) return ['error expected bt scan'];
          if (!b.started) return ['bt scan ESP_ERR_INVALID_STATE detail=BLE not started'];
          if (b.pairing) return ['bt scan ESP_ERR_INVALID_STATE detail=pairing in progress'];
          b.scanning = true;
          b.scanPolls = 2;
          return ['bt scan ESP_OK'];
        }
        case 'found': {
          if (sp >= 0) return ['error expected bt found'];
          if (b.scanning && b.scanPolls > 0) {
            b.scanPolls--;
            if (b.scanPolls === 0) b.scanning = false;
          }
          const visible = b.scanning ? b.scan.slice(0, Math.min(2, b.scan.length)) : b.scan;
          const out = [btCap('bt found scanning=' + +b.scanning + ' count=' + visible.length)];
          for (const d of visible) {
            const bonded = b.peers.some(p => p.addr === d.addr && p.type === d.type) ? 1 : 0;
            out.push(btCap('bt dev addr=' + d.addr + ' type=' + d.type + ' rssi=' + d.rssi +
              ' kind=' + d.kind + ' bonded=' + bonded + ' name=' + cleanBtName(d.name)));
          }
          return out;
        }
        case 'pair': {
          if (badSpace || (words.length !== 1 && words.length !== 2) || !BT_ADDR_RE.test(words[0])) {
            return ['error expected bt pair <addr> [pub|rnd]'];
          }
          if (words.length === 2 && words[1] !== 'pub' && words[1] !== 'rnd') {
            return ['error expected bt pair <addr> [pub|rnd]'];
          }
          const addr = words[0].toLowerCase();
          const known = b.peers.find(p => p.addr === addr);
          const scanned = b.scan.find(d => d.addr === addr);
          const type = words[1] || (known && known.type) || (scanned && scanned.type) || '';
          if (!type) return ['bt pair ESP_ERR_INVALID_ARG detail=address type unknown: run bt scan first'];
          if (!b.started) return ['bt pair ESP_ERR_INVALID_STATE detail=BLE not started'];
          if (!known && b.peers.length >= BT_PEERS_MAX) return ['bt pair ESP_ERR_NO_MEM detail=HID peer table full'];
          if (b.pairing) return ['bt pair ESP_ERR_INVALID_STATE detail=pairing in progress'];
          if (this.btCounts().connected >= BT_SLOTS_MAX) return ['bt pair ESP_ERR_INVALID_STATE detail=no free HID slot'];
          b.scanning = false;
          b.scanPolls = 0;
          b.pairing = true;
          b.pairingAddr = addr;
          if (!known) {
            const kind = scanned ? scanned.kind : '-';
            b.peers.push({
              addr, type, state: 'connecting', kind, auth: kind !== 'mouse', blocked: 0,
              name: scanned ? cleanBtName(scanned.name) : '',
            });
          } else {
            known.type = type;
            known.state = 'connecting';
          }
          return ['bt pair ESP_OK'];
        }
        case 'connect': {
          if (badSpace || words.length !== 1 || !BT_ADDR_RE.test(words[0])) return ['error expected bt connect <addr>'];
          const addr = words[0].toLowerCase();
          if (!b.started) return ['bt connect ESP_ERR_INVALID_STATE detail=BLE not started'];
          const p = b.peers.find(x => x.addr === addr);
          if (!p) return ['bt connect ESP_ERR_NOT_FOUND detail=not a known HID peer'];
          if (p.state === 'ready' || p.state === 'discovering' || p.state === 'securing') {
            return ['bt connect ESP_ERR_INVALID_STATE detail=peer already connected'];
          }
          if (b.pairing) return ['bt connect ESP_ERR_INVALID_STATE detail=pairing in progress'];
          if (this.btCounts().connected >= BT_SLOTS_MAX) return ['bt connect ESP_ERR_INVALID_STATE detail=no free HID slot'];
          p.state = 'ready';
          if (b.receiver === 'on' && this.hid.state === 'idle') {
            this.hid = { state: 'receiver', script: '', line: 0, result: '-', detail: '' };
          }
          return ['bt connect ESP_OK'];
        }
        case 'disconnect': {
          if (badSpace || words.length !== 1) return ['error expected bt disconnect <addr>|all'];
          if (words[0] !== 'all' && !BT_ADDR_RE.test(words[0])) return ['error expected bt disconnect <addr>|all'];
          if (!b.started) return ['bt disconnect ESP_ERR_INVALID_STATE detail=BLE not started'];
          if (words[0] === 'all') {
            for (const p of b.peers) p.state = 'offline';
            b.pairing = false;
            b.pairingAddr = '';
          } else {
            const addr = words[0].toLowerCase();
            const p = b.peers.find(x => x.addr === addr);
            const online = p && (p.state === 'ready' || p.state === 'discovering' || p.state === 'securing');
            if (online) {
              p.state = 'offline';
            } else if (b.pairing && b.pairingAddr === addr) {
              b.pairing = false;
              b.pairingAddr = '';
              if (p && p.state === 'connecting') p.state = 'offline';
            } else {
              return ['bt disconnect ESP_ERR_NOT_FOUND detail=peer not connected'];
            }
          }
          if (this.btCounts().connected === 0 && this.hid.state === 'receiver') {
            this.hidEnd('link');
            if (b.receiver === 'on' || b.receiver === 'dry') b.receiver = 'paused';
          }
          return ['bt disconnect ESP_OK'];
        }
        case 'forget': {
          if (badSpace || words.length !== 1 || !BT_ADDR_RE.test(words[0])) return ['error expected bt forget <addr>'];
          const addr = words[0].toLowerCase();
          if (!b.started) return ['bt forget ESP_ERR_INVALID_STATE detail=BLE not started'];
          const idx = b.peers.findIndex(x => x.addr === addr);
          if (idx < 0) return ['bt forget ESP_ERR_NOT_FOUND detail=not a known HID peer'];
          b.peers.splice(idx, 1);
          if (b.pairing && b.pairingAddr === addr) { b.pairing = false; b.pairingAddr = ''; }
          if (this.btCounts().connected === 0 && this.hid.state === 'receiver') {
            this.hidEnd('link');
            if (b.receiver === 'on' || b.receiver === 'dry') b.receiver = 'paused';
          }
          return ['bt forget ESP_OK'];
        }
        case 'peers': {
          if (sp >= 0) return ['error expected bt peers'];
          const out = [btCap('bt peers count=' + b.peers.length + ' max=' + BT_PEERS_MAX)];
          for (const p of b.peers) {
            out.push(btCap('bt peer addr=' + p.addr + ' type=' + p.type + ' state=' + this.btPeerState(p) +
              ' kind=' + p.kind + ' auth=' + +p.auth + ' blocked=' + p.blocked + ' name=' + cleanBtName(p.name)));
          }
          return out;
        }
        case 'receiver': {
          if (badSpace || words.length !== 1 || !['on', 'off', 'dry'].includes(words[0])) {
            return ['error expected bt receiver on|off|dry'];
          }
          const req = words[0];
          if (!b.started) return ['bt receiver ' + req + ' ESP_ERR_INVALID_STATE detail=BLE not started'];
          if (!BT_RX_TRANS[b.receiver][req]) {
            const detail = b.receiver === 'paused' && req === 'dry' ? 'receiver is paused; use on or off' : 'invalid state';
            return ['bt receiver ' + req + ' ESP_ERR_INVALID_STATE detail=' + detail];
          }
          b.receiver = req;
          if (req === 'on' && this.hid.state === 'idle' && this.btCounts().ready > 0) {
            this.hid = { state: 'receiver', script: '', line: 0, result: '-', detail: '' };
          } else if (req !== 'on' && this.hid.state === 'receiver') {
            this.hidEnd('finished');
          }
          return ['bt receiver ' + req + ' ESP_OK'];
        }
        default:
          return ['error expected ' + BT_GENERAL_USAGE];
      }
    },
    // ---- reader mode (profiles.c JOB_READER_ON/OFF; td_usb serves the whole card as one removable disk) ----
    switchUsb() {  // detach + attach: USB re-enumerates, and the USB serial link's session ends with it
      if (this.onSwitch) { this.onSwitch(); this.publishing = true; }
      if (this.source === 'usb') this.fmLinkDown();
      this.lun.tray = 'closed';  // a reconnect is a power-on for the computer: every tray closed (td_usb.c)
    },
    readerLine() { return 'reader mode=' + this.reader + ' result=' + this.readerResult + ' detail=' + this.readerDetail; },
    readerCommand(args) {  // cmd_reader: the state, or a job queued like mount (the page polls profile/status)
      if (!args.length) return [this.readerLine()];
      const want = { on: 'rw', ro: 'ro', off: 'off' }[args[0]];
      if (!want || args.length > 1) return ['error expected reader, or reader on|ro|off'];
      if (this.host && !this.ejected) return ['reader ' + args[0] + ' ESP_ERR_INVALID_STATE detail=' + HELD_ALL];  // refused at once
      return this.start('reader ' + args[0], { kind: 'reader', want });
    },
    readerFinish(want) {  // reader_job: never while the computer holds a disk; leaving restores what was presented
      const done = (result, detail) => { this.result = this.readerResult = result; this.detail = this.readerDetail = detail; };
      if (want === this.reader) return done('ESP_OK', want === 'off' ? 'reader: off' : 'reader: already ' + want);
      if (this.host && !this.ejected) return done('ESP_ERR_INVALID_STATE', HELD_ALL);
      this.switchUsb();
      this.reader = want;
      this.fmMounted = false;  // td_fm_forget: the card is given away, the next fm job mounts it again
      this.ejected = !this.host;  // a computer mounts what it is given
      if (want === 'off' && this.tools.pending) { this.tools.shown = this.tools.on; this.tools.pending = false; }
      return done('ESP_OK', want === 'rw' ? 'reader: whole card shown read-write'
        : want === 'ro' ? 'reader: whole card shown read-only' : 'reader: left, images shown again');
    },
    readerEject() {  // the computer ejected the reader disk (START STOP UNIT LoEj): reader mode ends by itself
      if (this.reader === 'off') return;
      this.switchUsb();
      this.reader = 'off';
      this.ejected = !this.host;
      if (this.tools.pending) { this.tools.shown = this.tools.on; this.tools.pending = false; }
      this.result = this.readerResult = 'ESP_OK';
      this.detail = this.readerDetail = 'reader: left after the computer ejected the card';
    },
    // ---- the file manager (main.c cmd_fm on td_fm; spec §3), on the in-memory /tdongle ----
    // write: reader (the card is the computer's), nocard, off (no fm job has mounted the volume yet), else ok or dirty.
    fmWriteState() { return this.reader !== 'off' ? 'reader' : this.fmNoCard ? 'nocard' : !this.fmMounted ? 'off' : this.fmWrite; },
    fmCwdLine() { return 'fm cwd=' + (this.fmCwd === null ? '-' : fmEnc(this.fmCwd)); },
    fmStateLines() {
      const u = this.fmActive;
      return ['fm state fs=' + (this.fmNoCard ? '-' : this.fmFs) + ' write=' + this.fmWriteState() + ' session=' +
        +(this.fmCwd !== null) + ' up=' + (u ? u.h : '-') + ' have=' + (u ? u.have : 0) + ' size=' + (u ? u.size : 0), this.fmCwdLine()];
    },
    fmLinkDown() {  // this link's session ended: its cwd is unset; the active upload ends at its durable size (resume point)
      this.fmCwd = null;
      const u = this.fmActive;
      if (u) { if (!u.verified) u.have = u.durable; u.hash = null; u.hashed = 0; this.fmActive = null; }
      this.fmSumState = null;
    },
    fmNow() { return this.fmClock ? fmStamp(this.fmClock) : FM_NO_CLOCK; },
    fmJoin(dir, name) { return (dir === '/' ? '' : dir) + '/' + name; },
    fmParent(path) { const i = path.lastIndexOf('/'); return i <= 0 ? '/' : path.slice(0, i); },
    fmBase(path) { return path.slice(path.lastIndexOf('/') + 1); },
    fmCanon(path) {  // the path with the card's own spelling of each name (FAT finds names case-insensitively), or null
      let n = this.fmRoot, out = '';
      for (const part of path.split('/').filter(Boolean)) {
        n = n && n.dir ? n.kids.find(k => same(k.name, part)) : null;
        if (!n) return null;
        out += '/' + n.name;
      }
      return out || '/';
    },
    fmNode(path) {  // the node at an absolute decoded path ('/docs/doc01.txt'), or null
      let n = this.fmRoot;
      for (const part of path.split('/').filter(Boolean)) if (!(n = n && n.dir ? n.kids.find(k => same(k.name, part)) : null)) return null;
      return n;
    },
    fmBytes(node, off = 0, len = node.size - off) {  // a file's bytes; generated ones are a function of the offset
      if (node.data) return node.data.slice(off, off + len);
      const out = new Uint8Array(len);
      for (let i = 0; i < len; i++) out[i] = ((off + i) * 31 + (node.seed || 0)) & 255;
      return out;
    },
    fmAddFile(path, bytes) {  // a test puts a file on the card (replacing one of that name): new contents, new first cluster
      const parent = this.fmNode(this.fmParent(path)), name = this.fmBase(path);
      assert.ok(parent && parent.dir && name, 'fmAddFile: no folder for ' + path);
      const old = parent.kids.findIndex(k => same(k.name, name));
      if (old >= 0) parent.kids.splice(old, 1);
      const data = Uint8Array.from(bytes);
      parent.kids.push({ name, size: data.length, data, mtime: this.fmNow(), clust: data.length ? this.fmClust++ : 0 });
    },
    fmEntry(n) { return 'fm e ' + (n.dir ? 'd' : 'f') + ' ' + (n.dir ? 0 : n.size) + ' ' + n.mtime + ' ' + fmEnc(n.name); },
    fmFirmwareDir(path) { return path === '/' || FM_FIRMWARE_DIRS.some(d => same(d, path)); },
    fmLocks() {  // what the worker presents (td_fm_locks_t): the mounted image, the answer set shown or pending
      const L = [], a = this.active;
      if (a && a !== 'builtin') {
        L.push({ path: a.startsWith('profile:') ? '/profiles/' + a.slice(8) + '.tdp' : '/images/' + a, subtree: false,
          why: 'mounted', denyRead: !!this.lun.rw });
      }
      for (const set of [this.answer.shown, this.answer.pending ? this.answer.want : '']) {
        if (set) L.push({ path: '/answers/' + set, subtree: true, why: 'answer', denyRead: false });
      }
      return L;
    },
    // how: 'change' (rm/mv of path: the object, or a folder holding a locked one), 'create' (a new or replaced object at
    // path), 'read' (get/sum of a writable mounted image). Anything inside a presented answer set is never changed.
    fmLockWhy(path, how) {
      const p = path.toLowerCase();
      for (const l of this.fmLocks()) {
        const q = l.path.toLowerCase();
        if (how === 'read') { if (l.denyRead && q === p) return l.why; continue; }
        if (l.subtree && q !== p && p.startsWith(q + '/')) return l.why;
        if (q === p || (how === 'change' && q.startsWith(p === '/' ? '/' : p + '/'))) return l.why;
      }
      return '';
    },
    fmName(word, allowHidden) {  // a name in the cwd: {why} or {name, path, node}
      if (this.fmCwd === null) return { why: 'no-cwd' };
      const name = fmDec(word), why = fmNameWhy(name, allowHidden);
      if (why) return { why };
      const path = this.fmJoin(this.fmCwd, name);
      return { name, path, node: this.fmNode(path) };
    },
    fmDropUpload(u) {
      this.fmUploads = this.fmUploads.filter(x => x !== u);
      if (this.fmActive === u) this.fmActive = null;
    },
    fmCommand(args) {
      const [sub, ...a] = args;
      if (sub === undefined) return this.fmStateLines();
      if (!FM_USAGE[sub]) return ['error expected fm, or fm ' + Object.keys(FM_USAGE).join('|') + ' <args>'];
      // An error reply: '<err> why=<key>', then what the row always carries (ls its counts, get its end fields).
      const getTail = node => ' off=' + (decimal(a[1]) ? +a[1] : 0) + ' n=0 size=' + (node ? node.size : 0) + ' id=' +
        hex8(node ? node.clust : 0) + ' crc=00000000';
      const no = (why, more) => ['fm ' + sub + ' ' + fmErr(why) + ' why=' + why +
        (more !== undefined ? more : sub === 'get' ? getTail(null) : '')];
      const usage = ['error expected ' + FM_USAGE[sub]], LS0 = ' count=0 total=0 dirs=0 hidden=0 long=0 more=0';
      if (a.some(w => !w)) return usage;
      if (sub !== 'clock') {  // the card is the computer's, there is none, or the worker cannot take the command
        const why = this.reader !== 'off' ? (sub === 'close' ? '' : 'reader') : this.busy || this.fmBusy ? 'busy'
          : this.fmNoCard && sub !== 'close' ? 'nocard' : '';
        if (why) return sub === 'ls' ? no(why, LS0) : sub === 'cd' ? [...no(why), this.fmCwdLine()] : no(why);
        if (sub !== 'close') this.fmMounted = true;  // the job mounts the volume (td_fm_job_begin)
      }
      const cwd = this.fmCwd;
      switch (sub) {
        case 'cd': {
          if (a.length !== 1) return usage;
          const p = fmDec(a[0]), fail = why => [...no(why), this.fmCwdLine()];
          if (p[0] !== '/' || bytesOf(a[0]) > FM_CWD_MAX) return fail('path');
          const parts = p.split('/').filter(Boolean);
          if (parts.some(x => x === '.' || x === '..')) return fail('path');
          let n = this.fmRoot, canon = '';
          for (const part of parts) {
            if (!(n = n.kids.find(k => k.dir && same(k.name, part)))) return fail('not-found');
            canon += '/' + n.name;
          }
          this.fmCwd = canon || '/';
          return ['fm cd ESP_OK', this.fmCwdLine()];
        }
        case 'ls': {
          let all = false, after = null;
          for (const w of a) {
            if (w === 'all' && !all) all = true;
            else if (w.startsWith('after=') && w.length > 6 && after === null) after = fmDec(w.slice(6));
            else return usage;
          }
          if (cwd === null) return no('no-cwd', LS0);
          const d = this.fmNode(cwd);
          if (!d || !d.dir) return no('not-found', LS0);
          const hidden = d.kids.filter(k => k.name[0] === '.').length, long = d.kids.filter(k => bytesOf(k.name) > FM_NAME_MAX).length;
          const list = d.kids.filter(k => bytesOf(k.name) <= FM_NAME_MAX && (all || k.name[0] !== '.'))
            .map(k => ({ name: k.name, kind: k.dir ? 'd' : 'f', size: k.dir ? 0 : k.size, mtime: k.mtime, rank: 0 }))
            .concat(this.fmUploads.filter(u => same(u.dir, cwd)).map(u => ({ name: u.name, rank: 1,
              kind: 'u:' + u.id8 + ':' + (u.verified ? 'k' : 'p'), size: u.durable, mtime: u.mtime })))
            .sort((x, y) => byName(x.name, y.name) || x.rank - y.rank || (x.kind < y.kind ? -1 : x.kind > y.kind ? 1 : 0));
          const later = after === null ? list : list.filter(e => byName(e.name, after) > 0);
          const page = later.slice(0, this.fmPage), more = later.length > page.length;
          return ['fm ls ESP_OK count=' + page.length + ' total=' + list.length + ' dirs=' + list.filter(e => e.kind === 'd').length +
              ' hidden=' + hidden + ' long=' + long + ' more=' + +more,
            ...page.map(e => 'fm e ' + e.kind + ' ' + e.size + ' ' + e.mtime + ' ' + fmEnc(e.name)),
            ...(more ? ['fm ls next=' + fmEnc(page[page.length - 1].name)] : [])];
        }
        case 'stat': {
          if (a.length !== 1) return usage;
          const t = this.fmName(a[0], true);
          if (t.why) return no(t.why);
          if (!t.node) return no('not-found');
          return ['fm stat ESP_OK id=' + hex8(t.node.clust), this.fmEntry(t.node)];
        }
        case 'mkdir': {
          if (a.length !== 1) return usage;
          const t = this.fmName(a[0], false);
          if (t.why) return no(t.why);
          const parent = this.fmNode(cwd), lock = this.fmLockWhy(t.path, 'create');
          if (!parent) return no('not-found');
          if (lock) return no(lock);
          if (t.node) return no('exists');
          if (this.fmFull) return no('full');
          parent.kids.push({ name: t.name, dir: true, kids: [], mtime: this.fmNow(), clust: this.fmClust++ });
          return ['fm mkdir ESP_OK'];
        }
        case 'rm': {
          if (a.length !== 1) return usage;
          const t = this.fmName(a[0], true);
          if (t.why) return no(t.why);
          if (!t.node) return no('not-found');
          if (this.fmFirmwareDir(t.path)) return no('firmware-dir');
          const lock = this.fmLockWhy(t.path, 'change');
          if (lock) return no(lock);
          if (t.node.dir) {  // a folder only when empty; temp files are hidden entries too
            const visible = t.node.kids.filter(k => k.name[0] !== '.').length;
            const hidden = t.node.kids.length - visible + this.fmUploads.filter(u => same(u.dir, this.fmCanon(t.path) || '')).length;
            if (visible) return no('not-empty');
            if (hidden) return no('not-empty', ' hidden=' + hidden);
          }
          const parent = this.fmNode(cwd);
          parent.kids.splice(parent.kids.indexOf(t.node), 1);
          return ['fm rm ESP_OK'];
        }
        case 'mv': {
          if (a.length !== 2) return usage;
          const t = this.fmName(a[0], true);
          if (t.why) return no(t.why);
          if (!t.node) return no('not-found');
          const dst = fmDec(a[1]);
          let dir = cwd, name = dst;
          if (dst[0] === '/') {  // an absolute path: the object's new full path
            const parts = dst.split('/');
            name = parts.pop(); dir = parts.join('/') || '/';
            if (parts.slice(1).some(x => !x || x === '.' || x === '..') || bytesOf(a[1]) > FM_CWD_MAX + 1 + FM_NAME_MAX) return no('path');
          }
          const why = fmNameWhy(name, false);
          if (why) return no(why);
          const into = this.fmNode(dir), intoPath = this.fmCanon(dir);
          if (!into || !into.dir) return no('not-found');
          if (this.fmFirmwareDir(t.path)) return no('firmware-dir');
          const lock = this.fmLockWhy(t.path, 'change') || this.fmLockWhy(this.fmJoin(intoPath, name), 'create');
          if (lock) return no(lock);
          const src = this.fmCanon(t.path).toLowerCase(), to = intoPath.toLowerCase();
          if (t.node.dir && (to === src || to.startsWith(src + '/'))) return no('into-itself');
          const clash = into.kids.find(k => same(k.name, name));
          if (clash && clash !== t.node) return no('exists');  // a case-only rename finds itself
          const from = this.fmNode(cwd);
          from.kids.splice(from.kids.indexOf(t.node), 1);
          t.node.name = name;
          into.kids.push(t.node);
          return ['fm mv ESP_OK'];
        }
        case 'up': {
          if (a.length < 3 || a.length > 4 || (a.length === 4 && a[3] !== 'replace') || !decimal(a[1]) || !/^[0-9a-f]{8}$/.test(a[2])) return usage;
          const t = this.fmName(a[0], false);
          if (t.why) return no(t.why);
          const size = +a[1], id8 = a[2], replace = a.length === 4, act = this.fmActive;
          if (!this.fmNode(cwd)) return no('not-found');
          const lock = this.fmLockWhy(t.path, 'create');
          if (lock) return no(lock);
          if (act && !(same(act.dir, cwd) && same(act.name, t.name))) return no('busy', ' detail=' + fmEnc(act.name));
          if (t.node && (t.node.dir || !replace)) return no('exists');
          if (this.fmFull || size > this.fmFree) return no('full');
          let u = this.fmUploads.find(x => same(x.dir, cwd) && same(x.name, t.name) && x.id8 === id8);
          if (u && u.size !== size) { this.fmDropUpload(u); u = null; }
          if (!u) {  // a new temp file .<name>.<id8>.tdup
            u = { dir: cwd, name: t.name, id8, size, data: new Uint8Array(Math.min(size, 65536)), have: 0, durable: 0,
              verified: false, sha: '', mtime: this.fmNow(), hash: null, hashed: 0 };
            this.fmUploads.push(u);
          } else if (!u.verified) {
            u.have = u.durable;  // resumed where the card has it for sure
          }
          Object.assign(u, { replace, h: this.fmNextHandle++, hash: null, hashed: 0 });
          this.fmActive = u;
          return ['fm up ESP_OK h=' + u.h + ' have=' + u.have + ' st=' + (u.verified ? 'k' : 'p')];
        }
        case 'put': {
          if (a.length !== 3 || !decimal(a[0]) || !decimal(a[1]) || a[2].length % 4 || !B64.test(a[2])) return usage;
          const u = this.fmActive;
          if (!u || u.h !== +a[0]) return no('handle');
          if (+a[1] !== u.have) return no('offset', ' have=' + u.have);
          const b = Buffer.from(a[2], 'base64');
          if (u.have + b.length > u.size) return no('size');
          if (this.fmFull) return no('full');
          if (u.data.length < u.have + b.length) {
            const d = new Uint8Array(Math.min(u.size, Math.max(u.data.length * 2, u.have + b.length)));
            d.set(u.data.subarray(0, u.have));
            u.data = d;
          }
          u.data.set(b, u.have);
          u.have += b.length;
          u.durable = u.have === u.size ? u.have : Math.floor(u.have / 4096) * 4096;  // f_sync every 4 KiB
          this.fmPuts++;
          return ['fm put ESP_OK have=' + u.have];
        }
        case 'commit': {
          if (a.length < 2 || a.length > 3 || !decimal(a[0]) || !/^[0-9a-fA-F]{64}$/.test(a[1]) ||
            (a.length === 3 && !/^t=(0|[1-9][0-9]{0,15})$/.test(a[2]))) return usage;
          const u = this.fmActive, want = a[1].toLowerCase();
          if (!u || u.h !== +a[0]) return no('handle');
          if (u.have !== u.size) return no('size');
          const tail = ' done=1 hashed=' + u.size + ' size=' + u.size;
          if (!u.verified) {  // the temp file read back from the card, a step per command
            if (!u.hash) { u.hash = createHash('sha256'); u.hashed = 0; }
            const n = Math.min(this.fmStep, u.size - u.hashed);
            u.hash.update(u.data.subarray(u.hashed, u.hashed + n));
            u.hashed += n;
            if (u.hashed < u.size) return ['fm commit ESP_OK done=0 hashed=' + u.hashed + ' size=' + u.size];
            u.sha = u.hash.digest('hex');
            u.hash = null;
            if (u.sha !== want) { this.fmDropUpload(u); return no('mismatch', tail); }
            u.verified = true;  // .tdup -> .tdok
          } else if (u.sha !== want) {
            this.fmDropUpload(u);
            return no('mismatch', tail);
          }
          const path = this.fmJoin(u.dir, u.name), lock = this.fmLockWhy(path, 'create'), parent = this.fmNode(u.dir);
          if (lock) return no(lock);
          if (!parent) return no('not-found');
          const old = parent.kids.find(k => same(k.name, u.name));
          if (old && (old.dir || !u.replace)) return no('exists');
          if (old) parent.kids.splice(parent.kids.indexOf(old), 1);
          const secs = a.length === 3 ? +a[2].slice(2) : 0;
          parent.kids.push({ name: u.name, size: u.size, data: u.data.slice(0, u.size), mtime: secs ? fmStamp(secs) : this.fmNow(),
            clust: u.size ? this.fmClust++ : 0 });
          this.fmDropUpload(u);
          return ['fm commit ESP_OK' + tail];
        }
        case 'abort': {
          if (a.length !== 1) return usage;
          if (cwd === null) return no('no-cwd');
          const name = fmDec(a[0]), why = fmNameWhy(name, false);
          if (why) return no(why);
          const gone = this.fmUploads.filter(u => same(u.dir, cwd) && same(u.name, name));
          for (const u of gone) this.fmDropUpload(u);
          return ['fm abort ESP_OK removed=' + gone.length];
        }
        case 'get': {
          if (a.length !== 3 || !decimal(a[1]) || !decimal(a[2])) return usage;
          const t = this.fmName(a[0], true), off = +a[1], len = +a[2];
          if (t.why) return no(t.why);
          const file = t.node && !t.node.dir ? t.node : null;
          if (len < 1 || len > FM_GET_MAX) return no('size', getTail(file));
          if (!file) return no('not-found');
          const lock = this.fmLockWhy(t.path, 'read');
          if (lock) return no(lock, getTail(t.node));
          if (off > t.node.size) return no('offset', getTail(t.node));
          const n = Math.min(len, t.node.size - off, this.fmGetMax), b = this.fmBytes(t.node, off, n), crc = hex8(crc32(b));
          this.fmGets++;
          if (this.fmCorrupt > 0 && n) { this.fmCorrupt--; b[0] ^= 0xFF; }  // a test: bytes damaged on the way
          const out = [];
          for (let at = 0; at < n; at += FM_D_BYTES) out.push('fm d ' + Buffer.from(b.subarray(at, at + FM_D_BYTES)).toString('base64'));
          out.push('fm get ESP_OK off=' + off + ' n=' + n + ' size=' + t.node.size + ' id=' + hex8(t.node.clust) + ' crc=' + crc);
          return out;
        }
        case 'sum': {
          if (a.length !== 1) return usage;
          const t = this.fmName(a[0], true);
          if (t.why) return no(t.why);
          if (!t.node || t.node.dir) return no('not-found');
          const lock = this.fmLockWhy(t.path, 'read');
          if (lock) return no(lock);
          let s = this.fmSumState;
          if (!s || s.node !== t.node) s = this.fmSumState = { node: t.node, hash: createHash('sha256'), hashed: 0 };  // another name restarts
          const n = Math.min(this.fmStep, t.node.size - s.hashed);
          s.hash.update(this.fmBytes(t.node, s.hashed, n));
          s.hashed += n;
          if (s.hashed < t.node.size) return ['fm sum ESP_OK done=0 hashed=' + s.hashed + ' size=' + t.node.size];
          this.fmSumState = null;
          return ['fm sum ESP_OK done=1 sha256=' + s.hash.digest('hex') + ' size=' + t.node.size + ' id=' + hex8(t.node.clust)];
        }
        case 'df': {  // exFAT keeps its free count in the bitmap's size; FAT32's is counted, a step per command
          if (a.length) return usage;
          const tail = ' total=' + this.fmTotal + ' fs=' + this.fmFs;
          if (this.fmFs === 'fat32' && this.fmDfPct < 100) {
            this.fmDfPct += 50;
            if (this.fmDfPct < 100) return ['fm df ESP_OK done=0 pct=' + this.fmDfPct + ' free=-' + tail];
          }
          return ['fm df ESP_OK done=1 pct=100 free=' + this.fmFree + tail];
        }
        case 'close':  // settle: the upload ends (its file closed with every byte, kept for resume), the volume clean again
          if (a.length) return usage;
          if (this.fmActive) { this.fmActive.durable = this.fmActive.have; this.fmActive.hash = null; this.fmActive = null; }
          return ['fm close ESP_OK'];
        case 'clock':
          if (a.length !== 1 || !decimal(a[0])) return usage;
          this.fmClock = +a[0];
          this.fmClocks.push(+a[0]);
          return ['fm clock ESP_OK'];
      }
      return usage;
    },
    doneLine(cmd) { return '#done ' + doneEcho(cmd); },  // the end line of a reply to cmd, with the echo rule
    answerShow(id) {  // answer_show_lines; a secret's default and value are never written
      const s = this.answerSets[id];
      if (!s) return ['answer show ESP_ERR_NOT_FOUND', 'answer detail=' + id + ': no answer set here (answer.json)'];
      if (s.broken) return ['answer show ESP_ERR_INVALID_ARG', 'answer detail=' + id + '/answer.json: ' + s.broken];
      const v = this.answerValues[id] || {};
      const out = ['answer set=' + id + ' label=' + s.label + ' vars=' + s.vars.length + ' files=' + s.files,
        ...field('answer name', s.name), ...field('answer image', s.image), ...field('answer target', s.target),
        ...field('answer destructive', s.destructive)];
      for (const x of s.vars) {
        const h = 'answer var=' + x.key, secret = x.kind === 'secret', stored = v[x.key];
        const bounds = x.kind === 'number' ? ' min=' + x.min + ' max=' + x.max : ' max=' + x.max;  // no byte limit for a number
        out.push(h + ' kind=' + x.kind + ' required=' + +(x.def === undefined) + ' set=' + +(stored !== undefined) + bounds,
          ...field(h + ' label', x.label));
        if (x.chars) out.push(...field(h + ' chars', x.chars));
        if (x.def !== undefined && !secret) out.push(...field(h + ' default', x.def));
        if (stored !== undefined && !secret) out.push(...field(h + ' value', stored));
        for (const c of x.choices) out.push(...field(h + ' choice', c));
      }
      for (const l of out) assert.ok(ENC.encode(l).length <= REPLY_MAX, l);
      return out;
    },
    answerSet(id, key, b) {  // answer_set_job: checked against the manifest; an empty value removes it; never in detail
      const s = this.answerSets[id], r = (res, d) => ['answer set ' + res, 'answer detail=' + d];
      if (!s) return r('ESP_ERR_NOT_FOUND', id + ': no answer set here (answer.json)');
      if (s.broken) return r('ESP_ERR_INVALID_ARG', id + '/answer.json: ' + s.broken);
      const x = s.vars.find(y => y.key === key);
      if (!x) return r('ESP_ERR_NOT_FOUND', id + ': no variable ' + key);
      const why = b.length ? checkValue(x, b) : '';
      if (why) return r('ESP_ERR_INVALID_ARG', why);  // profiles.c writes the reason, which begins with the key
      const v = this.answerValues[id] = this.answerValues[id] || {};
      if (b.length) v[key] = DEC.decode(b); else delete v[key];
      return r('ESP_OK', id + ': ' + key + (b.length ? ' stored' : ' back to its default'));
    },
    answerStart(word, id) {  // profiles_answer_on/off, then answer_job_reply once the job is done
      if (this.busy) return ['answer ' + word + ' ESP_ERR_INVALID_STATE'];
      if (this.reader !== 'off') return ['answer ' + word + ' ESP_ERR_INVALID_STATE', 'answer detail=reader mode is on'];
      this.answer.want = id; this.answer.pending = true;
      this.answerApply();
      return ['answer ' + word + ' ' + this.answer.result, 'answer detail=' + this.answer.detail];
    },
    answerApply() {  // answer_apply_job: build first; wait while the computer holds a disk; else re-enumerate
      const A = this.answer, id = A.want, s = id && this.answerSets[id];
      const missing = s && !s.broken && s.vars.find(x => x.def === undefined && !(this.answerValues[id] || {})[x.key]);
      const why = !id ? '' : !s ? id + ': no answer set here (answer.json)' : s.broken ? id + '/answer.json: ' + s.broken
        : missing ? id + ': variable ' + missing.key + ' has no value' : '';
      if (why) { A.want = A.shown; A.pending = false; A.result = s ? 'ESP_ERR_INVALID_ARG' : 'ESP_ERR_NOT_FOUND'; A.detail = why; return; }
      A.result = 'ESP_OK';
      if (this.host && !this.ejected) {
        A.pending = true;
        A.detail = id ? id + ': shown after the computer ejects its disks' : 'answer disk: removed after the computer ejects its disks';
        return;
      }
      this.switchUsb();  // detach + attach: USB re-enumerates
      A.shown = id; A.next = id; A.pending = false;
      A.detail = id ? id + ': shown, 1048576 bytes' : 'answer disk removed';
      this.ejected = !this.host;  // a computer mounts what it is given
    },
    start(word, job) {  // like profiles_mount/umount: refused at once only while the worker is busy
      if (this.busy) return [word + ' ESP_ERR_INVALID_STATE'];
      this.job = job; this.result = 'ESP_OK';
      this.detail = job.kind === 'mount' ? job.id + ': mounting' : job.kind === 'reader' ? 'reader: switching' : 'unmounting';
      this.busy = 2;
      if (this.immediate) { this.busy = 0; this.finish(); }
      return [word + ' ESP_OK'];
    },
    finish() {  // mount_job / umount_job / boot_clear_job / tools_job
      const j = this.job; this.job = null;
      if (j.kind === 'bootclear') { this.bootNext = ''; this.result = 'ESP_OK'; this.detail = 'boot: power-on shows the built-in disk'; return; }
      if (j.kind === 'reader') { this.readerFinish(j.want); return; }
      if (this.reader !== 'off') { this.result = 'ESP_ERR_INVALID_STATE'; this.detail = 'reader mode is on'; return; }
      if (j.kind === 'tools') {
        const T = this.tools;
        if (T.shown === T.on) { T.pending = false; }
        else if (this.host && !this.ejected) { T.pending = true; }
        else { this.switchUsb(); T.shown = T.on; T.pending = false; }
        this.result = 'ESP_OK'; this.detail = 'tools disk ' + (T.on ? 'shown' : 'hidden') + (T.pending ? ' after the computer ejects its disks' : '');
        return;
      }
      const target = j.kind === 'mount' ? this.images.find(e => e.id === j.id) : null;
      if (j.kind === 'mount' && !target) { this.result = 'ESP_ERR_NOT_FOUND'; this.detail = j.id + ': not found'; return; }
      // switch_refusal / td_usb_can_change: the same device on LUN 0 (the drive and an .iso, the card image disk and any
      // other image) is a medium change: USB stays, the other disks stay the computer's, only LUN 0 must be let go of.
      // Anything else re-enumerates USB and needs every disk let go of.
      const swap = !!target && this.lun.type === (target.cdrom ? 'cdrom' : 'image');
      if (this.host && !(swap ? this.lun0Free() : this.ejected)) {
        this.result = 'ESP_ERR_INVALID_STATE'; this.detail = swap ? HELD : HELD_ALL; return;
      }
      if (this.failMount) { this.result = 'ESP_ERR_INVALID_SIZE'; this.detail = this.failMount; return; }
      if (!swap) this.switchUsb();  // detach + attach: USB re-enumerates
      if (j.kind === 'umount') {
        this.active = 'builtin'; this.lun = { type: 'ram', disc: 'none', tray: 'closed', locked: false, rw: false };
        this.detail = 'builtin: published';
      } else {
        const medium = target.cdrom ? (target.disc === 'dvd' ? 'dvd-rom' : 'cd-rom') : 'disk';
        this.active = target.id;
        this.lun = target.cdrom ? { type: 'cdrom', disc: target.disc === 'dvd' ? 'dvd' : 'cd', tray: 'closed', locked: false, rw: false }
          : { type: 'image', disc: 'none', tray: 'closed', locked: false, rw: j.rw && target.rw };
        const how = j.rw && target.rw ? ' rw' : ' ro';
        this.detail = !swap ? target.id + ': mounted ' + medium + how : target.cdrom
          ? target.id + ': mounted ' + medium + ' ro, disc changed in the tray' : target.id + ': mounted disk' + how + ', medium changed';
      }
      this.bootNext = j.kind === 'mount' && !this.lun.rw ? target.id : '';  // remember_presented
      if (!swap && this.tools.pending) { this.tools.shown = this.tools.on; this.tools.pending = false; }  // every attach applies it
      if (swap) this.lun0Ejected = !this.host;  // a computer mounts the new medium; the other disks are as they were
      else this.ejected = !this.host;  // a computer mounts what it is given
      this.result = 'ESP_OK';
    },
  };
}
