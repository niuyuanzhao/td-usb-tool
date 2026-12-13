// T-Dongle control page, the same for every link. A loader runs it with `td`:
//   td.send(cmd) -> Promise<reply lines>, td.reconnect(), td.onclose, td.name.
// web/loader.html gets it from the dongle over Bluetooth (phone); web/control.html opens the USB serial port
// (computer). Same text commands as USB CDC. All card-provided text goes through textContent, never HTML.
// A mount or umount re-enumerates USB, which takes the USB serial link with it for a few seconds: while one
// runs, a dropped link is expected and the page reconnects by itself (Bluetooth is not affected).
// The answer disk card reads the card's answer sets only when opened or a set is selected; polling never does.
// The keyboard card does the same with the scripts; its live input is offered only on the phone (td.live).
// The file card works on /tdongle through the `fm` commands; a transfer has its own state, so the poll and the stop
// go on while it runs. Reader mode gives the whole card to the computer as a card reader (re-enumerates like a mount).
'use strict';
const css = `
*{box-sizing:border-box}
body{margin:0;background:#f4f4f6;color:#111;font:17px -apple-system,system-ui,sans-serif}
.app{max-width:560px;margin:0 auto;padding:16px}
.head{display:flex;align-items:center;justify-content:space-between;gap:8px;margin:4px 0 12px}
h1{font-size:22px;margin:0;min-width:0;overflow-wrap:anywhere}
.head button{width:auto;flex:0 0 auto;margin:0;padding:8px 12px;font-size:15px;text-align:center}
.card{background:#fff;border-radius:12px;padding:14px 16px;margin:0 0 12px;box-shadow:0 1px 2px #0002;overflow-wrap:anywhere}
input,select{font:inherit;color:inherit;background:#fff;width:100%;box-sizing:border-box;padding:10px;margin:4px 0;border:1px solid #bbb;border-radius:8px}
.var{border-top:1px solid #eee;margin-top:10px;padding-top:6px}
.row{display:flex;flex-wrap:wrap;gap:0 8px}.row button{flex:1 1 120px;width:auto}
.row.compact button{flex:1 1 80px}
.srow{display:flex;gap:6px;align-items:stretch}.srow button.item{flex:1 1 auto;min-width:0}.srow button.dry{flex:0 0 auto;width:auto;text-align:center;white-space:nowrap}
.label{color:#666;font-size:14px}
.big{font-size:21px;font-weight:600;margin:2px 0;overflow-wrap:anywhere}
.warn{color:#9a5b00}.err{color:#b00020}.ok{color:#11733a}
button{font:inherit;color:#111;cursor:pointer;border:0;border-radius:10px;padding:12px 14px;margin:6px 0;width:100%;text-align:left;background:#e9e9ee;overflow-wrap:anywhere}
button.item.on{background:#dff3e6}
button.primary{background:#0a64d8;color:#fff;text-align:center}
button.danger{background:#c8102e;color:#fff;text-align:center}
button.plain{text-align:center}
button.plain.on{background:#dff3e6;font-weight:600}
button:disabled{opacity:.5;cursor:default}
.bt-row{border-top:1px solid #eee;margin-top:8px;padding-top:8px}
.bt-pair{background:#fff7e6;border:1px solid #f0c36d;border-radius:8px;padding:10px;margin:8px 0;color:#7a4700;font-weight:600}
.sub{color:#666;font-size:14px}
.stop{position:sticky;top:0;z-index:1;background:#f4f4f6;padding:4px 0 8px}
button.halt{background:#c8102e;color:#fff;text-align:center;font-size:24px;font-weight:700;padding:18px 14px;margin:0}
button.halt .sub{color:#fff}
.keys button{flex:1 1 72px;text-align:center}
.pad{height:200px;margin:6px 0;border-radius:12px;background:#e9e9ee;touch-action:none;user-select:none;-webkit-user-select:none}
a.save{display:block;margin:6px 0;padding:12px 14px;border-radius:10px;background:#0a64d8;color:#fff;text-align:center;text-decoration:none}
.trace{font:13px/1.4 ui-monospace,SFMono-Regular,Menlo,monospace;background:#f4f4f6;color:#111;border-radius:8px;padding:10px;margin:8px 0 0;overflow-x:auto;max-height:260px;white-space:pre}
`;
const style = document.createElement('style');
style.textContent = css;
document.head.append(style);

const el = (tag, cls, text) => {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
};
const button = (text, cls, action, sub) => {
  const b = el('button', cls, text);
  if (sub) { b.append(el('div', 'sub', sub)); }
  b.disabled = busy || !connected || !!xfer;  // a transfer leaves only the stop and its own cancel usable
  b.onclick = action;
  return b;
};
const root = el('div', 'app');
document.body.replaceChildren(root);

let state = null;          // what LUN 0 presents, and the last card job
let imgs = null;           // the page of card images on screen
let cursors = [''];        // the `after=` id of every page opened so far; the last one is on screen
let connected = true;
let manualClosed = false;  // user clicked disconnect on the computer page
let busy = false;          // an action runs; no polling, no new actions
let switching = false;     // a mount/umount runs: a dropped link is expected, not an error
let note = { text: '', cls: '' };
let readError = '';
let lastPollSig = '';
let ask = null;            // {kind:'confirm', entry} | {kind:'held', cmd, target, done, all} | {kind:'run', name} | {kind:'trace_clear'} | ...
// The card each question is shown under (render); the rest go under what the computer sees.
const ASK_AT = { run: 'hid', trace_clear: 'diag', bt_forget: 'bt', reader_rw: 'reader', fm_rm: 'fm', fm_over: 'fm' };

const pairs = line => {
  const out = {};
  for (const m of line.matchAll(/(\w+)=(\S*)/g)) { out[m[1]] = m[2]; }
  return out;
};
const first = (lines, prefix) => lines.find(l => l.startsWith(prefix)) || '';
const rest = (lines, prefix) => first(lines, prefix).slice(prefix.length);
const sleep = ms => new Promise(ok => setTimeout(ok, ms));
// Image ids are filenames; command lines are words, so an id is written with each space as '|' (FAT and exFAT
// never allow '|' in a name, so this is one-to-one).
const fromWire = w => (w || '').replace(/\|/g, ' ');

async function readState() {
  // The job first: a status read after it already shows what a finished job presented.
  const job = await td.send('profile');
  const status = await td.send('status');
  const s = pairs(first(status, 'status ')), a = pairs(first(status, 'active ')), l = pairs(first(status, 'lun 0 '));
  const p = pairs(first(job, 'profile active=')), b = pairs(first(status, 'boot next=')), br = pairs(first(status, 'boot result='));
  const t = pairs(first(status, 'tools ')), n = pairs(first(status, 'answer set=')), nx = pairs(first(status, 'answer next='));
  const st = pairs(first(status, 'stats ')), tr = pairs(first(status, 'trace ')), hp = pairs(first(status, 'heap '));
  const rd = pairs(first(status, 'reader mode=')), fw = pairs(first(status, 'fm write=')), was = state && state.reader;
  state = {
    host: s.usb === '1', ejected: s.ejected === '1', active: fromWire(a.profile), publishing: a.publishing === '1',
    lun: { type: l.type || 'ram', disc: l.disc || 'none', tray: l.tray || 'closed', locked: l.locked === '1', rw: l.rw === '1',
      ejected: l.ejected === '1' },  // LUN 0's; `ejected` above: every disk's
    busy: p.busy === '1', result: p.result, detail: rest(job, 'profile detail='),
    // The image presented at power-on (remembered in the dongle), and the tools disk this page may come from.
    boot: b.next === undefined ? null : { next: b.next === 'none' || b.next === 'unknown' ? '' : fromWire(b.next),
      restored: !b.restored || b.restored === 'none' ? '' : fromWire(b.restored), result: br.result || '',
      unknown: b.next === 'unknown', detail: rest(status, 'boot detail=') },
    tools: t.setting === undefined ? null : { on: t.setting === 'on', shown: t.shown === '1', pending: t.pending === '1' },
    // The answer disk: the set presented and its LUN, a change waiting for the computer's eject, the next power-on.
    answer: n.set === undefined ? null : { set: n.set === 'none' ? '' : n.set, shown: n.shown === '1', lun: n.lun,
      pending: n.pending === '1', result: n.result, next: nx.next === 'none' ? '' : nx.next || '',
      detail: rest(status, 'answer detail=') },
    // The keyboard and mouse: a script running, live input, or how the last activation ended.
    hid: parseHid(first(status, 'hid state=')),
    // Bluetooth LE HID receiver summary (absent on older or recovery firmware).
    bt: parseBtStatus(first(status, 'bt receiver=')),
    // Diagnostics already included in `status` (shown on the computer page without extra polling).
    diag: {
      stats: st.reads === undefined ? null : { reads: +st.reads || 0, writes_rejected: +st.writes_rejected || 0, rx_overflow: +st.rx_overflow || 0 },
      trace: tr.total === undefined ? null : { total: +tr.total || 0, anomalies: +tr.anomalies || 0, saved: +tr.saved || 0,
        max_ms: +tr.max_ms || 0, reasons: tr.reasons || '00', save: tr.save || '' },
      heap: hp.free === undefined ? null : { free: +hp.free || 0, largest: +hp.largest || 0, min: +hp.min || 0 },
    },
    // Reader mode (off, rw, ro) and whether the file manager may write; null on firmware without them.
    reader: rd.mode || null, fmw: fw.write === undefined ? null : { write: fw.write, up: fw.up },
  };
  // Back from reader mode: the computer may have changed anything on the card, so every list is read again.
  if (was && was !== 'off' && state.reader === 'off') { imgs = null; ans = null; kb = null; fm = null; }
  return state;
}

// One page of /tdongle/images, read fresh from the card (the dongle lists 16 at a time, in id order).
async function loadImages(after) {
  const r = await td.send(after ? 'images after=' + after : 'images');
  const head = first(r, 'images result=');
  if (!head) throw new Error(first(r, 'images ESP_ERR_INVALID_STATE') ? 'dongle 正在读卡，稍后再试' : r.join(' ') || '没有回应');
  const h = pairs(head);
  const entries = r.filter(l => l.startsWith('image ')).map(l => {
    const m = l.match(/^image id=(\S+) type=(\S+) bytes=(\d+) rw=(\d) disc=(\S+) name=(.*)$/);
    return m ? { wire: m[1], id: fromWire(m[1]), cdrom: m[2] === 'cdrom', bytes: +m[3], rw: m[4] === '1', disc: m[5],
      name: m[6] || fromWire(m[1]) } : null;
  }).filter(Boolean);
  imgs = { result: h.result, total: +h.total || 0, invalid: +h.invalid || 0, more: h.more === '1',
    next: rest(r, 'images next='), detail: rest(r, 'images detail='), entries };
  return imgs;
}

const hostHolds = () => state.host && !state.ejected;
const readerOn = () => !!state.reader && state.reader !== 'off';
const trayOpen = () => state.lun.type === 'cdrom' && state.lun.tray === 'open';
// The ejected card image disk takes another image (a medium change), as the open tray a disc.
const diskOut = () => state.lun.type === 'image' && state.lun.ejected;
const nameOf = id => ((imgs && imgs.entries.find(e => e.id === id)) || { name: id }).name;

const pollSig = () => JSON.stringify([connected, manualClosed, state, imgs, readError, note]);

async function refresh() {
  if (busy || !connected || (typeof document !== 'undefined' && document.hidden)) return;
  const was = state && state.reader;
  try {
    await readState();
    if (was && was !== 'off' && state.reader === 'off') setNote('电脑推出了读卡器：已退出读卡器模式', 'ok');
    if (!imgs && !readerOn()) await loadImages(cursors[cursors.length - 1]);
    readError = '';
  } catch (e) {
    if (connected && !switching) readError = '读取失败：' + e.message;  // a drop says so by itself
  }
  if (!editing() && pollSig() !== lastPollSig) render();
}
// A render re-attaches the answer inputs and the text box, which would close the phone keyboard, and the touchpad,
// which would end a drag: polls wait while one has focus or a drag runs.
const editing = () => (!!ans && Object.values(ans.inputs).includes(document.activeElement)) ||
  (!!typeBox && document.activeElement === typeBox) || !!pad.down || (!!fm && document.activeElement === fm.input);
function setNote(text, cls) { note = { text, cls: cls || '' }; }

async function showPage(list, again) {
  busy = true; render();
  try {
    await loadImages(list[list.length - 1]);
    cursors = list;
    readError = '';
    if (again) setNote('TF 卡读取完成：' + imgs.total + ' 个镜像' + (imgs.invalid ? '，' + imgs.invalid + ' 个文件没有列出' : ''), 'ok');
  } catch (e) {
    setNote('读取 TF 卡失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

// Wait for the card job to finish. Over USB serial the link drops while USB re-enumerates and comes back a few
// seconds later; reconnect and keep asking until the job is done.
async function settleSwitch() {
  const end = Date.now() + 40000;
  for (;;) {
    try {
      if (!connected) { await td.reconnect(); connected = true; }
      const s = await readState();
      if (!s.busy && !s.publishing) return s;
    } catch (e) {
      // the link is away for the moment; try again
    }
    if (Date.now() > end) throw new Error('切换超时');
    await sleep(300);
  }
}

// main/profiles.h: the refusal while the computer holds a disk; 'every disk' when the switch re-enumerates USB, else
// it is a medium change on LUN 0 (a disc into the drive, an image into the card image disk) and LUN 0 alone must go.
const HELD = 'host has the disk mounted';
// mount/umount and reader on|ro|off. The dongle never switches a disk the computer still has mounted: it refuses, and
// the page asks for an eject on the computer. There is no way to force it. target: the image id, or a test of the state.
async function runSwitch(cmd, target, done) {
  busy = true; switching = true; ask = null;
  setNote('正在切换…'); render();
  const held = why => { ask = { kind: 'held', cmd, target, done, all: why.includes('every disk') }; setNote(''); };
  try {
    let r = null;
    try { r = await td.send(cmd); } catch (e) { if (connected) throw e; }  // dropped: USB took the link along
    const word = cmd.split(' ')[0], line = r ? r.join(' ') : '';
    if (r && !r.includes(word + ' ESP_OK') && !r.includes(cmd + ' ESP_OK')) {  // refused at once (busy, bad id, unpaired)
      if (line.includes(' detail=' + HELD)) return held(line);  // reader
      throw new Error(line.includes(' detail=') ? line.slice(line.indexOf(' detail=') + 8) : line);
    }
    const s = await settleSwitch();
    if (typeof target === 'function' ? target(s) : s.active === target) setNote(done, 'ok');
    else if (s.detail.startsWith(HELD)) held(s.detail);  // not hostHolds(): other disks may be held
    else throw new Error(s.detail || s.result);
  } catch (e) {
    setNote('没有切换：' + e.message, 'err');
  } finally {
    switching = false; busy = false;
    render();
  }
}
const mountImage = (entry, rw) => runSwitch('mount ' + entry.wire + (rw ? ' rw' : ''), entry.id,
  '已挂载 ' + entry.name + (rw ? '（可写）' : ''));

// `boot clear`, `tools on|off` and `answer on|off`: settings kept in the dongle. A change may re-enumerate USB
// (the serial link with it), but only once the computer holds no disk. done() gives the note: text or [text, cls].
async function setting(cmd, done) {
  busy = true; switching = true; render();
  try {
    let r = null;
    try { r = await td.send(cmd); } catch (e) { if (connected) throw e; }
    const word = cmd.split(' ')[0];
    if (r && r.some(l => / ESP_ERR_/.test(l) && l.startsWith(word + ' '))) throw new Error(rest(r, word + ' detail=') || r.join(' '));
    await settleSwitch();
    const [text, cls] = [].concat(done());
    setNote(text, cls || 'ok');
  } catch (e) {
    setNote('没有改：' + e.message, 'err');
  } finally {
    switching = false; busy = false;
    render();
  }
}

// The drive's tray. Neither re-enumerates USB.
async function tray(cmd) {
  busy = true; render();
  try {
    const r = await td.send(cmd);
    const head = first(r, cmd + ' ');
    if (head.startsWith(cmd + ' ESP_OK')) {
      setNote(cmd === 'eject' ? '托盘开了：可以换一张光盘，或者关上托盘。' : '托盘关上了，电脑会读这张光盘。', 'ok');
    } else if (cmd === 'eject' && head.startsWith('eject ESP_ERR_INVALID_STATE')) {
      setNote('电脑正在用这张光盘，已经请电脑弹出它。macOS 不理会这个请求：请在电脑上推出。', 'warn');
    } else {
      throw new Error(head || r.join(' '));
    }
    await readState();
  } catch (e) {
    setNote((cmd === 'eject' ? '没有弹出：' : '没有关上：') + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

function sizeText(bytes) {
  const [unit, n] = [['GB', 2 ** 30], ['MB', 2 ** 20], ['KB', 1024]].find(([, n]) => bytes >= n) || ['B', 1];
  const v = bytes / n;
  return (v >= 10 || unit === 'B' ? Math.round(v) : Math.round(v * 10) / 10) + ' ' + unit;
}
function kindOf(entry) {
  if (entry.id.startsWith('profile:')) return '旧版配置包 · 只读';
  if (entry.cdrom) return '光盘镜像' + (entry.disc === 'cd' ? ' · 作为 CD' : entry.disc === 'dvd' ? ' · 作为 DVD' : '');
  return '磁盘镜像 · ' + (entry.rw ? '可写' : '只读');
}
function presenting() {
  const L = state.lun;
  if (L.type === 'cdrom') {
    return '光驱 · ' + (L.disc === 'cd' ? 'CD' : L.disc === 'dvd' ? 'DVD' : '没有光盘') + ' · 托盘' +
      (L.tray === 'open' ? '开着' : '关着') + (L.locked ? ' · 电脑锁住了托盘' : '');
  }
  return state.active === 'builtin' ? 'U 盘 · 内置，只读' : 'U 盘 · ' + (L.rw ? '可写' : '只读');
}
function hostText() {
  if (!state.host) return ['没有接电脑（只是供电），可以直接切换。', ''];
  if (trayOpen()) return ['托盘开着：可以直接换盘。', ''];
  if (state.ejected) return ['电脑已经推出这个盘，可以直接切换。', ''];
  if (diskOut()) return ['电脑推出了这个盘：可以直接换另一个磁盘镜像。', ''];
  return ['电脑正在使用。要切换，先在电脑上推出它。', 'warn'];
}

function nowCard() {
  const c = el('div', 'card');
  const builtin = state.active === 'builtin', [text, cls] = hostText();
  c.append(el('div', 'label', '电脑现在看到的'));
  if (readerOn()) {  // the whole card instead of every disk; leaving shows them again
    c.append(el('div', 'big', 'TF 读卡器（整张卡）'), el('div', 'sub', state.reader === 'rw' ? '可读写' : '只读'),
      el('div', cls, state.publishing ? '正在切换…' : text));
    return c;
  }
  c.append(el('div', 'big', builtin ? '内置盘（示例）' : nameOf(state.active)));
  c.append(el('div', 'sub', presenting()));
  c.append(el('div', cls, state.publishing ? '正在切换…' : text));
  if (state.boot) {
    const next = state.boot.next;
    const bootFailed = next && (
      (state.boot.result && state.boot.result !== 'ESP_OK' && state.boot.result !== 'ESP_ERR_NOT_FOUND' && state.boot.result !== 'ESP_ERR_NOT_SUPPORTED') ||
      (state.boot.restored !== next && /built-in disk, kept|took too long|unreadable|refused/i.test(state.boot.detail))
    );
    c.append(el('div', state.boot.unknown ? 'sub warn' : 'sub', state.boot.unknown ? '开机时出现：读不出设置（' + state.boot.detail + '）'
      : '开机时出现：' + (next ? nameOf(next) : '内置盘')));
    if (bootFailed) c.append(el('div', 'sub warn', '本次开机未恢复：' + (state.boot.detail || state.boot.result)));
    if (next) c.append(button('改为开机出内置盘', 'plain', () => setting('boot clear', () => '下次开机出内置盘')));
  }
  if (state.lun.type === 'cdrom') {
    if (trayOpen()) c.append(button('关上托盘', 'plain', () => tray('close')));
    else c.append(button('弹出光盘', 'plain', () => tray('eject')));
  }
  if (!builtin) c.append(button('换回内置盘', 'plain', () => runSwitch('umount', 'builtin', '已换回内置盘')));
  return c;
}

function askCard() {
  const c = el('div', 'card');
  if (ask.kind === 'confirm') {
    const entry = ask.entry;
    const swap = entry.cdrom ? trayOpen() : diskOut();
    c.append(el('div', 'big', '挂载「' + entry.name + '」？'));
    c.append(el('div', '', entry.cdrom ? (swap ? '放进开着的托盘：直接换盘，USB 不用重新连接。' : '作为光驱里的光盘出现（只读）。')
      : '作为 U 盘出现' + (swap ? '：直接换盘，USB 不用重新连接。' : '。')));
    // The same device on LUN 0 takes the image as a medium change (LUN 0 alone ejected); another device re-enumerates USB.
    const same = entry.cdrom ? state.lun.type === 'cdrom' : state.lun.type === 'image';
    if (hostHolds() && !swap) c.append(el('div', 'warn', same ? '电脑正在使用当前的盘：挂载前要先在电脑上推出它。'
      : '这次要重新连接 USB：挂载前要先在电脑上推出 dongle 的所有盘。'));
    if (!entry.cdrom && entry.rw) {
      c.append(button('只读挂载', 'primary', () => mountImage(entry, false)));
      c.append(button('可写挂载', 'plain', () => mountImage(entry, true), '电脑写进去的内容会直接改 TF 卡上的这个文件'));
    } else {
      c.append(button('挂载', 'primary', () => mountImage(entry, false)));
    }
  } else if (ask.kind === 'run') {
    const name = ask.name;
    c.append(el('div', 'big warn', '确认运行脚本「' + name + '」？'));
    c.append(el('div', 'warn', '按键会直接输入到当前这台电脑（打开这个网页的电脑），请先确认输入焦点；运行中随时可点最上面的“急停”。'));
    c.append(button('确认运行', 'danger', () => runScript(name)));
  } else if (ask.kind === 'reader_rw') {
    c.append(el('div', 'big warn', '让电脑读写整张 TF 卡？'));
    c.append(el('div', 'warn', '电脑可以读写甚至格式化整张卡：格式化会删掉 dongle 的镜像、应答集和脚本。'));
    c.append(button('确认进入（读写）', 'danger', () => readerSwitch('rw')));
  } else if (ask.kind === 'fm_rm') {
    const e = ask.entry, w = fmWarn(e);
    c.append(el('div', 'big warn', '删除「' + e.name + '」？'));
    c.append(el('div', '', e.kind === 'd' ? '只能删除空文件夹。' : '删除后无法恢复。'));
    if (w) c.append(el('div', 'warn', w));
    c.append(button('确认删除', 'danger', () => fmDo('fm rm ' + toWire(e.name), 'rm', '已删除「' + e.name + '」')));
  } else if (ask.kind === 'fm_over') {  // asked in the middle of an upload: its buttons stay usable
    const a = ask, w = fmWarn(a.entry), reply = yes => { ask = null; a.ok(yes); render(); };
    c.append(el('div', 'big warn', '覆盖「' + a.entry.name + '」？'));
    c.append(el('div', '', '卡上已经有这个文件。新文件传完并校验一致后才替换它；中途取消不影响原文件。'));
    if (w) c.append(el('div', 'warn', w));
    const yes = button('确认覆盖', 'danger', () => reply(true)), no = button('取消', 'plain', () => reply(false));
    yes.disabled = no.disabled = !connected;
    c.append(yes, no);
    return c;
  } else if (ask.kind === 'trace_clear') {
    c.append(el('div', 'big warn', '清空飞行记录？'));
    c.append(el('div', '', '会清除 dongle 保存的异常快照和实时记录，清空后无法恢复。'));
    c.append(button('确认清空', 'danger', clearTrace));
  } else if (ask.kind === 'bt_forget') {
    c.append(el('div', 'big warn', '忘记蓝牙设备「' + ask.name + '」？'));
    c.append(el('div', '', '会断开并删除 ' + ask.addr + ' 的绑定信息，以后需要重新配对。'));
    c.append(button('确认忘记', 'danger', () => btForget(ask.addr, ask.name)));
  } else {
    const held = ask;
    const extra = [state.tools && state.tools.shown ? '工具盘' : '', state.answer && state.answer.shown ? '应答盘' : ''].filter(Boolean).join('和');
    c.append(el('div', 'big warn', '电脑还在使用当前的盘'));
    c.append(el('div', '', '在电脑上推出（弹出）它后，点“已推出，再试一次”。' +
      (!extra ? '' : held.all ? extra + '也要一起推出。' : '只推出这一个盘，' + extra + '可以留着。')));
    c.append(button('已推出，再试一次', 'primary', () => runSwitch(held.cmd, held.target, held.done)));
    c.append(el('div', 'sub', '电脑挂着的盘不会被换掉：那样等于硬拔 U 盘，电脑上还没写完的数据可能丢失。'));
  }
  c.append(button('取消', 'plain', () => { ask = null; render(); }));
  return c;
}

function toolsDone(wantOn) {
  if (state.tools && state.tools.pending) return ['已记录，电脑推出所有盘后生效', 'warn'];
  return wantOn ? '工具盘已设为显示' : '工具盘已设为隐藏（目标机只看到镜像）';
}

function toolsCard() {
  const t = state.tools, c = el('div', 'card');
  c.append(el('div', 'label', '工具盘（电脑上能打开这个控制页的盘）'));
  c.append(el('div', '', t.shown ? '电脑现在能看到工具盘。' : '工具盘现在隐藏着。'));
  if (t.pending) c.append(el('div', 'warn', '电脑推出它正在用的盘以后生效。'));
  if (t.on) {
    c.append(button('交给目标机前隐藏工具盘', 'plain', () => setting('tools off', () => toolsDone(false)),
      '隐藏后，插上再按一下 dongle 的按钮就能临时显示'));
  } else {
    c.append(button('显示工具盘', 'plain', () => setting('tools on', () => toolsDone(true))));
  }
  return c;
}

function listCard() {
  const list = el('div', 'card');
  list.append(el('div', 'label', 'TF 卡上的镜像'));
  for (const entry of imgs.entries) {
    const on = entry.id === state.active;
    const b = button(entry.name, 'item' + (on ? ' on' : ''), () => { ask = { kind: 'confirm', entry }; setNote(''); render(); },
      kindOf(entry) + ' · ' + sizeText(entry.bytes) + (on ? ' · 正在使用' : ''));
    if (on) b.disabled = true;
    list.append(b);
  }
  if (!imgs.entries.length) {
    list.append(el('div', 'sub', imgs.total ? '这一页没有了。' : '卡上 /tdongle/images/ 里还没有 .iso 或 .img。'));
  }
  const paged = cursors.length > 1 || imgs.more;
  list.append(el('div', 'sub', '共 ' + imgs.total + ' 个' + (paged ? ' · 第 ' + cursors.length + ' 页' : '')));
  if (imgs.invalid) list.append(el('div', 'sub warn', imgs.invalid + ' 个文件没有列出（' + imgs.detail + '）'));
  if (cursors.length > 1) list.append(button('上一页', 'plain', () => showPage(cursors.slice(0, -1))));
  if (imgs.more) list.append(button('下一页', 'plain', () => showPage([...cursors, imgs.next])));
  list.append(button('重新读取 TF 卡', 'plain', () => showPage([''], true)));
  return list;
}

// ---- the answer disk: a set from /tdongle/answers on its own LUN; its variables are stored in the dongle ----
let ans = null;  // the open card: {cursors, sets, files, total, invalid, more, next, sel, view, error, inputs}; null: closed
const LINE = 153;  // bytes of a command line: 159, less the "#done " that echoes it within one reply line
const utf8 = new TextEncoder();
// Free text in answer replies: '|' is a space, %XX a byte, anything else itself (main/answer_store.c).
const fromText = t => new TextDecoder().decode(Uint8Array.from((t.match(/%[0-9a-f]{2}|[^]/giu) || []).flatMap(c =>
  c === '|' ? [32] : c.length === 3 ? [parseInt(c.slice(1), 16)] : [...utf8.encode(c)])));
// A value for `answer set`: a space as '|'; '%', '|' and every byte outside 0x21..0x7E (UTF-8 too) as %XX.
const toText = v => [...utf8.encode(v)].map(b => b === 32 ? '|' : b < 33 || b > 126 || b === 37 || b === 124
  ? '%' + b.toString(16).toUpperCase().padStart(2, '0') : String.fromCharCode(b)).join('');
const TEXT = ['name', 'image', 'target', 'destructive', 'label', 'chars', 'default', 'value', 'choice'];

// `answer show <set>`: the summary line, then text fields and variables; a "+=" line continues the text before it.
function parseSet(r) {
  const h = pairs(first(r, 'answer set='));
  if (!h.set) throw new Error(rest(r, 'answer detail=') || r.join(' ') || '没有回应');
  const set = { id: h.set, label: h.label, files: +h.files || 0, vars: [] };
  for (const l of r) {
    const m = l.match(/^answer (?:var=(\w+) )?(\w+)(\+?)=(\S*)$/);
    if (/^answer var=\w+ kind=/.test(l)) {
      const p = pairs(l);
      set.vars.push({ key: p.var, kind: p.kind, required: p.required === '1', stored: p.set === '1', max: +p.max || 0,
        min: +p.min || 0, choice: [] });
    } else if (m && TEXT.includes(m[2])) {
      const [, key, f, more, t] = m, o = key ? set.vars.find(v => v.key === key) : set;
      if (!o) continue;
      if (f !== 'choice') o[f] = (more && o[f] || '') + t;
      else if (more && o.choice.length) o.choice[o.choice.length - 1] += t;
      else o.choice.push(t);
    }
  }
  for (const o of [set, ...set.vars]) for (const f of TEXT) if (typeof o[f] === 'string') o[f] = fromText(o[f]);
  for (const v of set.vars) v.choice = v.choice.map(fromText);
  return set;
}

// One page of sets, read fresh (16 at a time, by name). Files there are no sets (dir=0); bad names are only counted.
async function answerPage(cursors, fresh) {
  busy = true; render();
  try {
    const after = cursors[cursors.length - 1], r = await td.send(after ? 'answers after=' + after : 'answers');
    const h = pairs(first(r, 'answers result='));
    if (h.result !== 'ESP_OK') {
      throw new Error(h.result ? h.result + (rest(r, 'answers detail=') ? '：' + rest(r, 'answers detail=') : '')
        : first(r, 'answers ESP_ERR_INVALID_STATE') ? 'dongle 正在忙，稍后再试' : r.join(' ') || '没有回应');
    }
    const items = r.filter(l => l.startsWith('answers id=')).map(pairs), sets = items.filter(p => p.dir === '1').map(p => p.id);
    ans = Object.assign(ans && !fresh ? ans : { sel: '', view: null, error: '', inputs: {} }, { cursors, sets,
      files: items.length - sets.length, total: +h.total || 0, invalid: +h.invalid || 0, more: h.more === '1',
      next: rest(r, 'answers next=') });
  } catch (e) {
    setNote('读取应答集失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function loadSet(id) {
  try { ans.view = parseSet(await td.send('answer show ' + id)); ans.error = ''; } catch (e) { ans.view = null; ans.error = e.message; }
}
async function showSet(id) {
  Object.assign(ans, { sel: id, view: null, error: '', inputs: {} });
  busy = true; setNote(''); render();
  await loadSet(id);
  busy = false;
  render();
}

// A number variable's value, checked as the dongle checks it (td_answer_check_value): canonical decimal, at most 9
// digits, within [min, max]. '' when it is fine, else the reason; the reason never repeats the value.
function numberWhy(x, name, value) {
  if (!/^[0-9]+$/.test(value) || (value[0] === '0' && value.length > 1)) {
    return name + '不是整数：只能写 0-9，不能有正负号、空格或前导 0。';
  }
  if (value.length > 9 || +value > x.max) return name + '大于最大值 ' + x.max + '。';
  if (+value < x.min) return name + '小于最小值 ' + x.min + '。';
  return '';
}

// One variable. The value is checked here only for what the line can carry; the dongle checks the rest. It is never
// written into any text, and a secret's input is emptied once stored.
async function saveVar(x, clear) {
  const inp = ans.inputs[x.key], value = clear ? '' : inp.value, name = '「' + (x.label || x.key) + '」';
  const head = 'answer set ' + ans.view.id + ' ' + x.key + '=', enc = toText(value);
  const why = !clear && !value ? name + '是空的，没有保存。'
    : x.kind === 'number' ? (clear ? '' : numberWhy(x, name, value))  // a number has no byte limit: its bounds apply
    : x.max && utf8.encode(value).length > x.max ? name + '最长 ' + x.max + ' 字节。'
    : head.length + enc.length > LINE ? name + '编码后 ' + enc.length + ' 字节，一行命令里最多放 ' + (LINE - head.length) +
      ' 字节（空格算 1；%、| 和非英文字符每字节算 3）。' : '';
  if (why) { setNote(why, 'err'); render(); return; }
  busy = true; render();
  try {
    const r = await td.send(head + enc);
    if (!first(r, 'answer set ').startsWith('answer set ESP_OK')) throw new Error(rest(r, 'answer detail=') || r.join(' ') || '没有回应');
    if (x.kind === 'secret') inp.value = '';
    delete ans.inputs[x.key];
    setNote((clear ? '已清除' : '已保存') + name, 'ok');
    await loadSet(ans.view.id);
  } catch (e) {
    setNote('没有保存' + name + '：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
function answerDone() {
  const a = state.answer;
  if (a.pending) return [a.detail + '（电脑推出它的盘以后自动生效）', 'warn'];
  if (a.result !== 'ESP_OK') return ['没有改：' + a.detail, 'err'];
  return [a.shown ? '应答盘已出现：' + a.set + '（LUN ' + a.lun + '）' : '应答盘已移除', 'ok'];
}

// The inputs live across renders (a poll must not drop what is being typed); a secret's input starts empty.
function varRow(x) {
  const row = el('div', 'var'), secret = x.kind === 'secret', has = x.value !== undefined, def = x.default !== undefined;
  const missing = x.required && !x.stored;
  row.append(el('div', 'label', (x.label || x.key) + '（' + x.key + '）'));
  row.append(el('div', missing ? 'sub warn' : 'sub', (secret ? (x.stored ? '已设置（不显示）' : '未设置')
    : has ? '已设为：' + x.value : def ? '默认值：' + x.default : '未设置') + (missing ? ' · 必填' : '')));
  if (x.chars) row.append(el('div', 'sub', '允许的字符：' + x.chars));
  if (x.kind === 'number') row.append(el('div', 'sub', '允许的值：' + x.min + ' 到 ' + x.max + ' 之间的整数'));
  let inp = ans.inputs[x.key];
  if (!inp) {
    inp = ans.inputs[x.key] = el(x.kind === 'choice' ? 'select' : 'input');
    if (x.kind === 'choice') {
      for (const c of x.choice) { const o = el('option', '', c); o.value = c; inp.append(o); }
    } else if (x.kind === 'number') {  // text + numeric keypad: real browsers clear invalid text on type=number before numberWhy() sees it
      inp.type = 'text';
      inp.inputMode = 'numeric';
      inp.pattern = '[0-9]*';
      inp.autocomplete = 'off';
      inp.autocapitalize = 'off';
      inp.spellcheck = false;
    } else {
      inp.type = secret ? 'password' : 'text';
      if (x.max) inp.maxLength = x.max;
      if (x.chars) inp.title = x.chars;
      inp.autocomplete = secret ? 'new-password' : 'off';
      inp.autocapitalize = 'off';
      inp.spellcheck = false;
    }
    inp.value = secret ? '' : has ? x.value : def ? x.default : '';
  }
  inp.disabled = busy || !connected;
  const b = el('div', 'row');
  b.append(button('保存', 'plain', () => saveVar(x, false)));
  if (x.stored) b.append(button(def && !secret ? '恢复默认值' : '清除', 'plain', () => saveVar(x, true)));
  row.append(inp, b);
  return row;
}

function answerCard() {
  const a = state.answer, c = el('div', 'card');
  c.append(el('div', 'label', '应答盘（安装器自动读取的配置盘）'));
  c.append(el('div', '', a.shown ? '电脑现在能看到应答盘：' + a.set + '（LUN ' + a.lun + '）' : '现在没有应答盘。'));
  if (a.pending) c.append(el('div', 'warn', '等电脑推出它的盘以后自动生效。'));
  c.append(el('div', 'sub', '下次开机：' + (a.next === 'unknown' ? '读不出设置' : a.next || '没有应答盘')));
  if (a.detail) c.append(el('div', 'sub', '最近：' + a.detail + (a.result === 'ESP_OK' ? '' : '（' + a.result + '）')));
  if (a.set || a.pending) c.append(button('移除应答盘', 'plain', () => setting('answer off', answerDone)));
  if (!ans) { c.append(button('选择应答集', 'plain', () => answerPage([''], true))); return c; }
  for (const id of ans.sets) {
    c.append(button(id, 'item' + (id === ans.sel ? ' on' : ''), () => showSet(id), id === a.set ? '正在呈现' : undefined));
  }
  if (!ans.sets.length) c.append(el('div', 'sub', ans.total ? '这一页没有应答集。' : '卡上 /tdongle/answers/ 里还没有应答集。'));
  if (ans.files) c.append(el('div', 'sub', ans.files + ' 个文件不是应答集（应答集是目录）'));
  if (ans.invalid) c.append(el('div', 'sub warn', ans.invalid + ' 个名字不合规，没有列出'));
  if (ans.cursors.length > 1) c.append(button('上一页应答集', 'plain', () => answerPage(ans.cursors.slice(0, -1))));
  if (ans.more) c.append(button('下一页应答集', 'plain', () => answerPage([...ans.cursors, ans.next])));
  c.append(button('刷新应答集', 'plain', () => answerPage([''], true)));
  if (ans.sel) {
    const v = ans.view;
    if (!v) {
      c.append(el('div', ans.error ? 'err' : 'sub', ans.error ? '读不出 ' + ans.sel + '：' + ans.error : '正在读取 ' + ans.sel + '…'));
    } else {  // the summary first: present is offered only below it
      c.append(el('div', 'big', v.name || v.id), el('div', 'sub', v.id + ' · 卷标 ' + v.label + ' · ' + v.files + ' 个文件'),
        el('div', '', '目标磁盘：' + v.target), el('div', 'warn', '会被擦除：' + v.destructive),
        el('div', '', '配套镜像：' + (v.image && v.image !== '-' ? v.image : '没有指定')));
      for (const x of v.vars) c.append(varRow(x));
    }
    const on = button('呈现这个应答盘', 'primary', () => setting('answer on ' + v.id, answerDone),
      v ? '目标机会看到卷标为 ' + v.label + ' 的只读盘，下次开机也会出现；dongle 上什么都不擦除' : undefined);
    if (!v) on.disabled = true;
    c.append(on);
  }
  c.append(button('收起应答集', 'plain', () => { ans = null; render(); }));
  return c;
}

// ---- reader mode: the whole TF card as a standard USB card reader (removable disk), entered from here ----
const READER_CMD = { rw: 'reader on', ro: 'reader ro', off: 'reader off' };
const readerSwitch = mode => runSwitch(READER_CMD[mode], s => s.reader === mode,
  mode === 'off' ? '已退出读卡器模式' : '已进入读卡器模式（' + (mode === 'rw' ? '读写' : '只读') + '）：电脑上推出读卡器就会退出');
// The serial link dropped in reader mode: the computer's eject made the dongle leave it (USB re-enumerates).
async function readerLeft() {
  busy = true; switching = true; setNote('读卡器模式可能已结束，正在重新连接…'); render();
  try {
    const s = await settleSwitch();
    setNote(s.reader === 'off' ? '电脑推出了读卡器：已退出读卡器模式' : '已重新连接', 'ok');
  } catch (e) {
    setNote('');
  } finally {
    switching = false; busy = false;
    render();
  }
}
function readerCard() {
  const c = el('div', 'card'), m = state.reader;
  c.append(el('div', 'label', 'TF 读卡器模式（电脑直接读写整张卡）'));
  if (m === 'off') {
    c.append(el('div', 'sub', '期间镜像、应答盘和工具盘都不出现；在电脑上推出读卡器后自动退出。'));
    const row = el('div', 'row');
    row.append(button('只读进入', 'plain', () => readerSwitch('ro')),
      button('读写进入', 'plain', () => { ask = { kind: 'reader_rw' }; setNote(''); render(); }));
    c.append(row);
  } else {
    c.append(el('div', 'warn', '现在：整张卡' + (m === 'rw' ? '可读写' : '只读') + '地交给了电脑'));
    c.append(button('退出读卡器模式', 'primary', () => readerSwitch('off'), '电脑还在用它时，先在电脑上推出'));
  }
  return c;
}

// ---- the TF card's files under /tdongle (`fm` commands; names and paths travel with each space as '|') ----
// The reasons the dongle gives (why=<key>), one table: tests/fm_reasons.tsv holds the same keys and texts.
const FM_WHY = {
  mounted: '这个文件正被当作磁盘挂载，请先换盘或卸载',
  answer: '这是正在使用的应答集，请先关掉应答盘',
  busy: '正在忙（另一个上传或文件正被使用），请稍后再试',
  'firmware-dir': '这是 dongle 自己用的文件夹，不能删除或改名',
  exists: '已有同名的文件或文件夹',
  'not-found': '找不到这个文件或文件夹',
  'not-empty': '文件夹不是空的',
  'into-itself': '不能把文件夹移到它自己里面',
  name: '名字不合法',
  long: '名字太长（超过 100 字节），请在读卡器模式下处理',
  hidden: '不能新建以 . 开头的隐藏名字',
  path: '路径不对',
  'no-cwd': '连接重新建立过，请重新进入文件夹',
  full: '卡已经满了',
  offset: '续传位置对不上，已重新对齐',
  handle: '这次上传已经结束或失效，请重新开始',
  size: '大小对不上',
  mismatch: '校验不一致，这次上传已丢弃',
  reader: '读卡器模式中，卡现在归电脑使用',
  nocard: '没有插卡，或者卡读不出来',
  io: '读写卡时出错',
  'dirty-volume': '这张卡上次没有正常卸载，建议在电脑上用读卡器模式检查',
};
// fm write=: ok, or off (nothing mounted yet: the first command mounts it) can write; the others say why not.
const FM_WRITE = { dirty: FM_WHY['dirty-volume'], reader: FM_WHY.reader, nocard: FM_WHY.nocard };
const toWire = s => s.replace(/ /g, '|');
const localSecs = ms => Math.floor(ms / 1000) - new Date(ms).getTimezoneOffset() * 60;  // the dongle keeps local time
const fmOk = (r, sub) => first(r, 'fm ' + sub + ' ').startsWith('fm ' + sub + ' ESP_OK');
// The reason of a refused fm reply, in words: the why key, else the dongle's detail, else the line.
function fmWhy(r, sub) {
  const head = first(r, 'fm ' + sub + ' ') || first(r, 'error ') || r.join(' '), p = pairs(head);
  if (p.why) return (FM_WHY[p.why] || p.why) + (p.hidden ? '（里面有 ' + p.hidden + ' 个隐藏项）' : '') + (p.detail ? '：' + fromWire(p.detail) : '');
  return head.includes(' detail=') ? head.slice(head.indexOf(' detail=') + 8) : head || '没有回应';
}
const refuse = (r, sub) => Object.assign(new Error(fmWhy(r, sub)), { fm: true });  // the dongle said no: no retry
// A name the page creates, checked as td_fm_name_ok does: '' when fine, else the why key.
function nameWhy(n) {
  const b = utf8.encode(n).length;
  if (b > 100) return 'long';
  if (!b || n === '.' || n === '..' || /["*/:<>?\\|\x00-\x1f\x7f]|^ | $|\.$/.test(n) ||
    /^(con|prn|aux|nul|com[1-9]|lpt[1-9])(\..*)?$/i.test(n)) return 'name';
  return n[0] === '.' ? 'hidden' : '';
}
let fm = null;    // the open card: {cwd, cursors, list, all, sel, op, resume, save, input, file}; null: closed
let xfer = null;  // a transfer: {kind, name, size, done, base, t0, phase, stop}; null: none
let fmClock = false, fmAt = false;  // this link got `fm clock`; the dongle's directory on this link is fm.cwd
let lastTick = 0;

// Every fm command: once per link the clock first, then the directory (kept per link by the dongle); no-cwd sets it again.
async function fmSend(cmd, again) {
  if (!fmClock) { await td.send('fm clock ' + localSecs(Date.now())); fmClock = true; fmAt = false; }
  const cd = cmd.startsWith('fm cd ');
  if (!fmAt && !cd) {
    const r = await td.send('fm cd ' + toWire(fm.cwd));
    if (!fmOk(r, 'cd')) throw refuse(r, 'cd');
    fmAt = true;
  }
  const r = await td.send(cmd);
  if (cd && fmOk(r, 'cd')) fmAt = true;
  if (!again && r.some(l => / why=no-cwd/.test(l))) { fmAt = false; return fmSend(cmd, true); }
  return r;
}
const fmJoin = name => (fm.cwd === '/' ? '' : fm.cwd) + '/' + name;
const fmTime = t => /^\d{12}$/.test(t) ? t.slice(0, 4) + '-' + t.slice(4, 6) + '-' + t.slice(6, 8) + ' ' + t.slice(8, 10) + ':' + t.slice(10) : '';
// `fm e <kind> <size> <yyyymmddhhmm> <enc-name>`; kind f, d, or u:<id8>:<p|k> (an upload of that name).
function fmEntry(l) {
  const m = l.match(/^fm e (f|d|u:([0-9a-f]{8}):([pk])) (\d+) (\S+) (\S+)$/);
  return m ? { kind: m[1][0], id8: m[2] || '', ok: m[3] === 'k', size: +m[4], time: m[5], name: fromWire(m[6]) } : null;
}

async function fmPage(list, again) {
  busy = true; render();
  try {
    const after = list[list.length - 1], r = await fmSend('fm ls' + (fm.all ? ' all' : '') + (after ? ' after=' + after : ''));
    if (!fmOk(r, 'ls')) throw refuse(r, 'ls');
    const h = pairs(first(r, 'fm ls '));
    fm.list = { total: +h.total || 0, dirs: +h.dirs || 0, hidden: +h.hidden || 0, long: +h.long || 0, more: h.more === '1',
      next: rest(r, 'fm ls next='), entries: r.map(fmEntry).filter(Boolean) };
    fm.cursors = list;
    if (again) setNote('');
  } catch (e) {
    setNote('读取文件失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function fmOpen() {
  const input = el('input'), file = el('input');
  input.autocomplete = 'off'; input.autocapitalize = 'off'; input.spellcheck = false; input.placeholder = '名字';
  file.type = 'file';
  file.onchange = () => { const f = file.files && file.files[0]; file.value = ''; if (f) upload(f, fm.resume); };
  fm = { cwd: '/', cursors: [''], list: null, all: false, sel: null, op: '', resume: null, save: null, input, file };
  await fmPage(['']);
}
async function fmCd(path) {
  busy = true; render();
  try {
    const r = await fmSend('fm cd ' + toWire(path));
    if (!fmOk(r, 'cd')) throw refuse(r, 'cd');
    Object.assign(fm, { cwd: path, sel: null, op: '', resume: null });
  } catch (e) {
    setNote('没有进入 ' + path + '：' + e.message, 'err');
  }
  busy = false;
  await fmPage(['']);
}
// mkdir, mv, rm, abort: one command, then the page is read again.
async function fmDo(cmd, sub, done) {
  busy = true; ask = null; render();
  try {
    const r = await fmSend(cmd);
    if (!fmOk(r, sub)) throw refuse(r, sub);
    Object.assign(fm, { sel: null, op: '', resume: null });
    setNote(done, 'ok');
  } catch (e) {
    setNote('没有完成：' + e.message, 'err');
  }
  busy = false;
  await fmPage(fm.cursors);
}
// The new name typed for mkdir or mv; mv also takes a full path (/dir/name) to move.
function fmNamed() {
  const v = fm.input.value, why = nameWhy(v.startsWith('/') && fm.op === 'mv' ? v.slice(v.lastIndexOf('/') + 1) : v);
  if (why) { setNote(FM_WHY[why], 'err'); render(); return; }
  if (fm.op === 'mkdir') fmDo('fm mkdir ' + toWire(v), 'mkdir', '已新建文件夹「' + v + '」');
  else fmDo('fm mv ' + toWire(fm.sel.name) + ' ' + toWire(v), 'mv', '「' + fm.sel.name + '」已改为「' + v + '」');
}
// What a change to this entry also touches: the power-on image, the presented answer set, the mounted image.
function fmWarn(e) {
  const d = fm.cwd, b = state.boot, a = state.answer;
  if (d === '/images' && b && b.next === e.name) return '这是开机时出现的镜像：删掉或改名后，下次开机出内置盘。';
  if (a && a.set && (d === '/answers' ? e.name === a.set : (d + '/').startsWith('/answers/' + a.set + '/'))) {
    return '这是正在呈现的应答集，dongle 不会改它。';
  }
  return d === '/images' && e.name === state.active ? '这是正在挂载的镜像，dongle 不会改它。' : '';
}

// ---- transfers: SHA-256 and CRC-32 in plain JS (a page from a data: URL is no secure context: no crypto.subtle) ----
const SHA_K = [], SHA_H = [];
for (let n = 2; SHA_K.length < 64; n++) {  // the fractions of the roots of the first primes (FIPS 180-4, 4.2.2, 5.3.3)
  let prime = true;
  for (let d = 2; d * d <= n; d++) if (n % d === 0) prime = false;
  if (!prime) continue;
  if (SHA_H.length < 8) SHA_H.push(Math.sqrt(n) % 1 * 2 ** 32 | 0);
  SHA_K.push(Math.cbrt(n) % 1 * 2 ** 32 | 0);
}
function sha256() {
  const h = SHA_H.slice(), w = new Int32Array(64), buf = new Uint8Array(64);
  let fill = 0, total = 0;
  const ror = (x, n) => x >>> n | x << 32 - n;
  const block = () => {
    for (let i = 0; i < 16; i++) w[i] = buf[4 * i] << 24 | buf[4 * i + 1] << 16 | buf[4 * i + 2] << 8 | buf[4 * i + 3];
    for (let i = 16; i < 64; i++) {
      const a = w[i - 15], b = w[i - 2];
      w[i] = (ror(a, 7) ^ ror(a, 18) ^ a >>> 3) + w[i - 16] + (ror(b, 17) ^ ror(b, 19) ^ b >>> 10) + w[i - 7] | 0;
    }
    let [a, b, c, d, e, f, g, k] = h;
    for (let i = 0; i < 64; i++) {
      const t1 = k + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + (e & f ^ ~e & g) + SHA_K[i] + w[i] | 0;
      const t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + (a & b ^ a & c ^ b & c) | 0;
      k = g; g = f; f = e; e = d + t1 | 0; d = c; c = b; b = a; a = t1 + t2 | 0;
    }
    [a, b, c, d, e, f, g, k].forEach((v, i) => { h[i] = h[i] + v | 0; });
  };
  const put = d => { for (let i = 0; i < d.length; i++) { buf[fill++] = d[i]; if (fill === 64) { block(); fill = 0; } } };
  return {
    update(d) { total += d.length; put(d); },
    hex() {
      const hi = Math.floor(total / 2 ** 29), lo = total * 8 >>> 0;
      put([0x80]);
      while (fill !== 56) put([0]);
      put([hi >>> 24, hi >>> 16, hi >>> 8, hi, lo >>> 24, lo >>> 16, lo >>> 8, lo].map(v => v & 255));
      return h.map(v => (v >>> 0).toString(16).padStart(8, '0')).join('');
    },
  };
}
const CRC_T = Array.from({ length: 256 }, (_, n) => { for (let k = 0; k < 8; k++) n = n & 1 ? 0xEDB88320 ^ n >>> 1 : n >>> 1; return n; });
const crc32 = d => { let c = -1; for (const b of d) c = CRC_T[(c ^ b) & 255] ^ c >>> 8; return ((c ^ -1) >>> 0).toString(16).padStart(8, '0'); };
const toB64 = d => btoa(String.fromCharCode(...d));  // at most 114 bytes at a time
const fromB64 = s => Uint8Array.from(atob(s), c => c.charCodeAt(0));
const STOP = Object.assign(new Error('已取消'), { fm: true });
const readPart = async (file, at, n) => new Uint8Array(await file.slice(at, at + n).arrayBuffer());

// Progress: bytes, %, speed and time left, rendered at most 4 times a second.
function tick(now) {
  if (!now && Date.now() - lastTick < 250) return;
  lastTick = Date.now();
  if (!editing()) render();
}
function phase(text, done, size) {
  if (xfer.stop) throw STOP;
  Object.assign(xfer, { phase: text, done, base: done, size, t0: Date.now() });
  tick(true);
}
function xferText() {
  const x = xfer, t = (Date.now() - x.t0) / 1000, rate = (x.done - x.base) / Math.max(t, 0.001);
  const left = rate > 0 ? Math.round((x.size - x.done) / rate) : 0;
  return x.phase + '「' + x.name + '」' + (x.size ? '：' + sizeText(x.done) + ' / ' + sizeText(x.size) + ' · ' +
    Math.floor(x.done * 100 / x.size) + '%' : '') + (t > 1 && rate > 0 ? ' · ' + (rate / 1024).toFixed(1) + ' KB/s · 还要约 ' +
    (left >= 60 ? Math.floor(left / 60) + ' 分 ' : '') + left % 60 + ' 秒' : '');
}
// After a drop or a lost or damaged reply: reconnect if needed; the next fm command sets the directory again.
async function relink() {
  xfer.phase = '连接断开，正在重新连接'; tick(true);
  const end = Date.now() + 30000;
  for (;;) {
    if (xfer.stop) throw STOP;
    try {
      if (!connected) { await td.reconnect(); connected = true; }
      fmAt = false;
      return;
    } catch (e) {
      if (Date.now() > end) throw new Error('连接断开了');
      await sleep(300);
    }
  }
}
// A command the dongle runs in steps of about 300 ms (commit, sum): sent again until done=1; the last reply's fields.
async function steps(cmd, sub) {
  for (;;) {
    if (xfer.stop) throw STOP;
    const r = await fmSend(cmd), p = pairs(first(r, 'fm ' + sub + ' '));
    if (p.why === 'handle') throw new Error(FM_WHY.handle);  // the upload ended with a link: up again
    if (!fmOk(r, sub)) throw refuse(r, sub);
    if (p.done === '1') return p;
    xfer.done = +p.hashed; tick();
  }
}
// One transfer at a time. A failure that is not the dongle's refusal reconnects and runs body again (5 times in a row
// at most; progress resets the count).
async function transfer(kind, name, size, body, done) {
  xfer = { kind, name, size, done: 0, base: 0, t0: Date.now(), phase: '', stop: false, tries: 0 };
  setNote(''); render();
  try {
    for (;;) {
      try { await body(); break; } catch (e) {
        if (e.fm || ++xfer.tries > 5) throw e;
        await relink();
      }
    }
    setNote(done(), 'ok');
  } catch (e) {
    const kept = xfer.kept ? '：已传的部分留在卡上，以后选同一个文件可以继续' : '';
    setNote(e === STOP ? '已取消' + kept : '没有完成：' + e.message + kept, e === STOP ? 'warn' : 'err');
    if (xfer.kept && connected) await td.send('fm close').catch(() => {});  // the dongle settles the card now
  } finally {
    xfer = null;
    render();
  }
}

// Upload: hash the file, ask before replacing, `fm up` (resumes the temp file of the same name and hash), `fm put` in
// lines of at most 153 bytes from offset have, then `fm commit` until the dongle has hashed its copy and put it in place.
async function upload(file, resume) {
  const name = resume ? resume.name : file.name, why = nameWhy(name);
  if (why) { setNote('不能上传「' + name + '」：' + FM_WHY[why], 'err'); render(); return; }
  fm.resume = null;
  let sha = '', replace = false, h = 0, have = 0;
  await transfer('up', name, file.size, async () => {
    if (!sha) {
      const s = sha256();
      phase('正在计算校验和', 0, file.size);
      for (let at = 0; at < file.size; at += 1 << 20) {
        if (xfer.stop) throw STOP;
        s.update(await readPart(file, at, 1 << 20));
        xfer.done = Math.min(file.size, at + (1 << 20)); tick();
      }
      sha = s.hex();
      if (resume && (resume.id8 !== sha.slice(0, 8) || file.size < resume.size)) throw Object.assign(new Error('选的不是原来那个文件（校验和或大小对不上）'), { fm: true });
      const r = await fmSend('fm stat ' + toWire(name)), e = fmEntry(first(r, 'fm e '));
      if (e && e.kind === 'd') throw Object.assign(new Error(FM_WHY.exists), { fm: true });
      if (e && !(replace = await new Promise(ok => { ask = { kind: 'fm_over', entry: e, ok }; render(); }))) throw STOP;
    }
    let r = await fmSend('fm up ' + toWire(name) + ' ' + file.size + ' ' + sha.slice(0, 8) + (replace ? ' replace' : ''));
    if (!fmOk(r, 'up')) throw refuse(r, 'up');
    const u = pairs(first(r, 'fm up '));
    h = +u.h; have = +u.have; xfer.kept = true;
    phase('正在上传', have, file.size);
    let buf = new Uint8Array(0), bufAt = 0;
    while (have < file.size) {
      if (xfer.stop) throw STOP;
      const head = 'fm put ' + h + ' ' + have + ' ', n = Math.min(Math.floor((LINE - head.length) / 4) * 3, file.size - have);
      if (have < bufAt || have + n > bufAt + buf.length) { bufAt = have; buf = await readPart(file, have, 1 << 16); }
      r = await td.send(head + toB64(buf.subarray(have - bufAt, have - bufAt + n)));
      const p = pairs(first(r, 'fm put '));
      if (!fmOk(r, 'put') && p.why !== 'offset') {
        if (p.why === 'handle' || p.why === 'no-cwd') throw new Error(FM_WHY[p.why]);  // gone with a link: up again
        throw refuse(r, 'put');
      }
      have = +p.have; xfer.done = have; xfer.tries = 0; tick();
    }
    phase('正在核对卡上的数据', 0, file.size);
    await steps('fm commit ' + h + ' ' + sha + ' t=' + localSecs(file.lastModified), 'commit');
  }, () => '已上传「' + name + '」（' + sizeText(file.size) + '，卡上的 SHA-256 一致）');
  if (fm) await fmPage(fm.cursors);
}

// Download: `fm get` sized to about 0.8 s a command, each chunk checked by its CRC-32 and the file by its identity and
// size, then the dongle's SHA-256 of its copy against the page's; the file is offered as a Blob to save.
async function download(e) {
  const parts = [], s = sha256(), wire = toWire(e.name);
  let off = 0, len = 2048, id = '', size = e.size, mine = '';
  await transfer('down', e.name, size, async () => {
    phase('正在下载', off, size);
    while (!id || off < size) {
      if (xfer.stop) throw STOP;
      const t = Date.now(), r = await fmSend('fm get ' + wire + ' ' + off + ' ' + len), p = pairs(first(r, 'fm get '));
      if (!fmOk(r, 'get')) throw refuse(r, 'get');
      const d = r.filter(l => l.startsWith('fm d ')).map(l => fromB64(l.slice(5))), n = d.reduce((a, x) => a + x.length, 0);
      const data = new Uint8Array(n);
      d.reduce((at, x) => { data.set(x, at); return at + x.length; }, 0);
      if (+p.off !== off || n !== +p.n || crc32(data) !== p.crc) throw new Error('数据没有收全');  // asked again
      if (id && (p.id !== id || +p.size !== size)) throw Object.assign(new Error('文件在下载时被改了'), { fm: true });
      if (!n && off < +p.size) throw new Error('dongle 没有送出数据');
      id = p.id; size = xfer.size = +p.size;
      parts.push(data); s.update(data); off += n;
      xfer.done = off; xfer.tries = 0;
      len = Math.max(456, Math.min(16384, Math.floor(n * 800 / Math.max(Date.now() - t, 1))));
      tick();
    }
    mine = mine || s.hex();
    phase('正在核对卡上的校验和', 0, size);
    const p = await steps('fm sum ' + wire, 'sum');
    if (p.sha256 !== mine || p.id !== id || +p.size !== size) throw Object.assign(new Error('校验和不一致，请重新下载'), { fm: true });
    if (!fm) return;
    if (fm.save) URL.revokeObjectURL(fm.save.url);
    fm.save = { name: e.name, size, url: URL.createObjectURL(new Blob(parts)) };
  }, () => '已下载「' + e.name + '」，SHA-256 和卡上一致：点“保存”存到本机');
}

// The dongle's SHA-256 of a file, hashed on the card in steps.
function fmSum(e) {
  let sha = '';
  return transfer('sum', e.name, e.size, async () => {
    phase('正在计算 SHA-256', 0, e.size);
    sha = (await steps('fm sum ' + toWire(e.name), 'sum')).sha256;
  }, () => '「' + e.name + '」的 SHA-256：' + sha);
}

function fileCard() {
  const c = el('div', 'card'), w = state.fmw.write, canWrite = w === 'ok' || w === 'off' || w === 'dirty';
  c.append(el('div', 'label', 'TF 卡文件（/tdongle）'));
  if (FM_WRITE[w]) c.append(el('div', 'sub warn', FM_WRITE[w]));
  if (xfer) {
    const b = button('取消传输', 'plain', () => { xfer.stop = true; xfer.phase = '正在取消'; render(); });
    b.disabled = xfer.stop;
    c.append(el('div', 'warn', xferText()), b);
  }
  if (!fm) { c.append(button('浏览文件', 'plain', fmOpen)); return c; }
  if (fm.save) {
    const a = el('a', 'save', '保存「' + fm.save.name + '」（' + sizeText(fm.save.size) + '）');
    a.href = fm.save.url; a.download = fm.save.name;
    c.append(a);
  }
  const crumbs = el('div', 'row compact'), segs = fm.cwd.split('/').filter(Boolean);
  crumbs.append(button('tdongle', 'plain', () => fmCd('/')));
  segs.forEach((s, i) => crumbs.append(button('/' + s, 'plain', () => fmCd('/' + segs.slice(0, i + 1).join('/')))));
  c.append(crumbs);
  const L = fm.list;
  if (L) {
    for (const e of L.entries) {
      const on = fm.sel && fm.sel.name === e.name && fm.sel.kind === e.kind, row = el('div', 'srow');
      const pick = () => { Object.assign(fm, { sel: e, op: '' }); setNote(''); render(); };
      const sub = e.kind === 'u' ? '没传完的上传 · 已传 ' + sizeText(e.size) + (e.ok ? ' · 已校验，等待改名' : '')
        : (e.kind === 'd' ? '文件夹' : sizeText(e.size)) + (fmTime(e.time) ? ' · ' + fmTime(e.time) : '') +
          (fm.cwd === '/images' && e.name === state.active ? ' · 正在挂载' : '');
      row.append(button(e.name + (e.kind === 'd' ? '/' : e.kind === 'u' ? '（没传完）' : ''), 'item' + (on ? ' on' : ''),
        e.kind === 'd' ? () => fmCd(fmJoin(e.name)) : pick, sub));
      if (e.kind === 'd') row.append(button('…', 'dry', pick));
      c.append(row);
      if (on) c.append(fmActions(e, canWrite));
    }
    if (!L.entries.length) c.append(el('div', 'sub', L.total ? '这一页没有了。' : '这个文件夹是空的。'));
    const paged = fm.cursors.length > 1 || L.more;
    c.append(el('div', 'sub', '共 ' + L.total + ' 项（' + L.dirs + ' 个文件夹）' + (paged ? ' · 第 ' + fm.cursors.length + ' 页' : '') +
      (L.hidden && !fm.all ? ' · 另有 ' + L.hidden + ' 个隐藏项' : '')));
    if (L.long) c.append(el('div', 'sub warn', L.long + ' 个名字超过 100 字节，这里不能操作它们'));
    const nav = el('div', 'row compact');
    if (fm.cursors.length > 1) nav.append(button('上一页文件', 'plain', () => fmPage(fm.cursors.slice(0, -1))));
    if (L.more) nav.append(button('下一页文件', 'plain', () => fmPage([...fm.cursors, L.next])));
    if (L.hidden || fm.all) nav.append(button(fm.all ? '不显示隐藏项' : '显示隐藏项', 'plain', () => { fm.all = !fm.all; fmPage(['']); }));
    c.append(nav);
  }
  const tools = el('div', 'row compact');
  if (fm.cwd !== '/') tools.append(button('上一级', 'plain', () => fmCd(fm.cwd.slice(0, fm.cwd.lastIndexOf('/')) || '/')));
  tools.append(button('刷新文件', 'plain', () => fmPage(fm.cursors, true)));
  if (canWrite) tools.append(button('新建文件夹', 'plain', () => { Object.assign(fm, { op: 'mkdir', sel: null }); fm.input.value = ''; render(); }));
  c.append(tools);
  if (fm.op === 'mkdir') c.append(fmNameRow('确定新建'));
  if (canWrite) {
    c.append(el('div', 'label', fm.resume ? '选原来那个文件，继续上传「' + fm.resume.name + '」' : '上传文件到这个文件夹'));
    fm.file.disabled = busy || !connected || !!xfer;
    c.append(fm.file);
    if (!LIVE) c.append(el('div', 'sub', '串口每秒只能传几十 KB：大于 1 MB 的文件，用上面的读卡器模式在电脑上直接拷贝更快。'));
  }
  c.append(button('收起文件', 'plain', () => { if (fm.save) URL.revokeObjectURL(fm.save.url); fm = null; render(); }));
  return c;
}
// The text box for a new folder's name or a new name, with its confirm and cancel.
function fmNameRow(label) {
  const row = el('div', 'var');
  fm.input.disabled = busy || !connected || !!xfer;
  const b = el('div', 'row compact');
  b.append(button(label, 'primary', fmNamed), button('不改了', 'plain', () => { fm.op = ''; render(); }));
  row.append(fm.input, b);
  return row;
}
// The actions of the selected entry: a file, a folder, or an upload that did not finish.
function fmActions(e, canWrite) {
  const box = el('div', 'var'), row = el('div', 'row compact'), w = fmWarn(e);
  if (e.kind === 'u') {
    if (canWrite) {
      row.append(button('继续上传', 'plain', () => { fm.resume = e; setNote('在下面选原来那个文件（' + e.name + '）'); render(); }),
        button('放弃上传', 'plain', () => fmDo('fm abort ' + toWire(e.name), 'abort', '已放弃「' + e.name + '」没传完的部分')));
    }
  } else {
    if (e.kind === 'f') row.append(button('下载', 'plain', () => download(e)), button('校验', 'plain', () => fmSum(e)));
    if (canWrite) {
      row.append(button('改名', 'plain', () => { fm.op = 'mv'; fm.input.value = e.name; render(); }),
        button('删除', 'plain', () => { ask = { kind: 'fm_rm', entry: e }; setNote(''); render(); }));
    }
  }
  box.append(row);
  if (w) box.append(el('div', 'sub warn', w));
  if (fm.op === 'mv') box.append(el('div', 'sub', '新名字（或完整路径，例如 /images/' + e.name + '）'), fmNameRow('确定改名'));
  return box;
}

// ---- the keyboard and mouse: scripts from /tdongle/scripts, the emergency stop, and on the phone live input ----
// A script runs only from a paired phone or the USB console; live input (typed text, keys, the touchpad, clicks) only
// from a paired phone: from a computer the keys would land on that computer itself. The computer page
// (web/control.html) sets td.live = false and gets no live controls; the phone loader does not set it, so live input
// is on there. The script list is read only when the card is opened; polling never does. Typed text is in no
// note, log or attribute: the box is emptied once its text is handed on, and the dongle echoes only "hid type *".
const LIVE = td.live !== false;
const HID_STATE = { idle: '空闲', running: '正在运行脚本', live: '手机实时输入中', receiver: '蓝牙接收器转发中' };
// How the last activation ended, or why a script never started (main/hid_cmd.h, the status line's result).
const HID_RESULT = { finished: '运行完了', command: '急停了', link: '连接断开，停了', usb: 'USB 断开，停了',
  timeout: '实时输入 5 秒没有动作，结束了', button: '按了 dongle 的按钮，停了', fault: '出错，停了',
  refused: '脚本被拒绝', unreadable: '读不出脚本', nomem: '内存不够', busy: '键鼠正被占用' };
// The common keys, as DuckyScript names from td_hid's key table (components/td_hid/td_hid.c, td_hid_names); the page
// tests check every name against that table.
const KEYS = [['Enter', 'ENTER'], ['Tab', 'TAB'], ['Esc', 'ESC'], ['Backspace', 'BACKSPACE'], ['←', 'LEFT'], ['↑', 'UP'],
  ['↓', 'DOWN'], ['→', 'RIGHT'], ['Win', 'GUI'], ['Ctrl-Alt-Del', 'CTRL ALT DELETE']];
const TYPE_HEAD = 'hid type ';
const LIVE_RETRY = 100;      // ms before a command the full queue refused goes again
const LIVE_PATIENCE = 10000; // ms of a full queue before giving up
const PAD_GAIN = 2;          // mouse counts per CSS pixel dragged
const MOVE_MAX = 32767;      // largest |dx|, |dy| of one `hid move` (TD_HID_MOVE_MAX)
let kb = null;  // the open script list: {cursors, items, total, invalid, more, next, sel, dry}; null: closed
let liveGen = 0;  // counts stops and dropped links: live input given before one is not sent
let liveChain = Promise.resolve();  // live input, one command at a time, in the order it was given
const kbNote = el('div', 'sub');  // live results, updated in place: a drag or the open phone keyboard stays undisturbed
const typeBox = LIVE ? el('input') : null;
const pad = { el: LIVE ? el('div', 'pad') : null, down: null, dx: 0, dy: 0, flying: false };
let diag = { open: false, ble: null, hidCounters: null, traceLines: null, hidtest: null };

// `hid state=<s> script=<name|-> line=<n> result=<r> detail=<text|->` (main/hid_cmd.h); null when absent.
function parseHid(line) {
  const m = line.match(/^hid state=(\S+) script=(\S+) line=(\d+) result=(\S+) detail=(.*)$/);
  return m ? { state: m[1], script: m[2] === '-' ? '' : m[2], line: +m[3], result: m[4], detail: m[5] === '-' ? '' : m[5] }
    : null;
}
// How it ended: the result in words, then the line a refusal names and the detail.
const endText = h => (HID_RESULT[h.result] || h.result) +
  (h.detail ? ' · ' + (h.result === 'refused' && h.line ? '第 ' + h.line + ' 行：' : '') + h.detail : '');
function liveSay(text, cls) { kbNote.textContent = text; kbNote.className = 'sub' + (cls ? ' ' + cls : ''); }

// One page of scripts, read fresh (16 at a time, by name); bad names are only counted.
async function scriptPage(cursors) {
  busy = true; render();
  try {
    const after = cursors[cursors.length - 1], r = await td.send(after ? 'scripts after=' + after : 'scripts');
    const h = pairs(first(r, 'scripts result='));
    if (h.result !== 'ESP_OK') {
      throw new Error(h.result ? h.result + (rest(r, 'scripts detail=') ? '：' + rest(r, 'scripts detail=') : '')
        : first(r, 'scripts ESP_ERR_INVALID_STATE') ? 'dongle 正在忙，稍后再试' : r.join(' ') || '没有回应');
    }
    kb = { cursors, sel: kb ? kb.sel : '', dry: kb ? kb.dry : null, total: +h.total || 0, invalid: +h.invalid || 0,
      more: h.more === '1', next: rest(r, 'scripts next='), items: r.filter(l => l.startsWith('scripts id=')).map(pairs)
        .map(p => ({ name: p.id, bytes: +p.bytes || 0 })) };
  } catch (e) {
    setNote('读取脚本失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

// `hid dry <name.ds>`: compile and simulate on the dongle without emitting reports; never echoes script content.
async function dryScript(name) {
  busy = true; setNote(''); render();
  try {
    const r = await td.send('hid dry ' + name), head = first(r, 'hid dry ');
    const okMatch = head.match(/^hid dry reports=(\d+) ms=(\d+) hash=([0-9a-fA-F]+)$/);
    if (okMatch) {
      if (kb) kb.dry = { name, ok: true, reports: +okMatch[1], ms: +okMatch[2], hash: okMatch[3] };
      setNote('预演校验通过（' + name + '）：' + okMatch[1] + ' 条报告，' + okMatch[2] + ' ms，校验和 ' + okMatch[3], 'ok');
    } else {
      const m = head.match(/^hid dry (\S+) line=(\d+) result=(\S+) detail=(.*)$/);
      if (m) {
        const reason = (HID_RESULT[m[3]] || m[3]) + (+m[2] ? ' · 第 ' + m[2] + ' 行' : '') + (m[4] && m[4] !== '-' ? '：' + m[4] : '');
        if (kb) kb.dry = { name, ok: false, reason };
        setNote('预演校验未通过（' + name + '）：' + reason, 'err');
      } else {
        throw new Error(head || r.join(' ') || '没有回应');
      }
    }
  } catch (e) {
    if (kb) kb.dry = { name, ok: false, reason: e.message };
    setNote('预演校验失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

// `hid run <name.ds>`: the dongle compiles the whole script first; a refusal names the line.
async function runScript(name) {
  busy = true; ask = null; setNote(''); render();
  try {
    const r = await td.send('hid run ' + name), head = first(r, 'hid run '), h = parseHid(first(r, 'hid state='));
    if (h) state.hid = h;
    if (head !== 'hid run ESP_OK') {
      throw new Error(head.includes(' detail=') ? head.slice(head.indexOf(' detail=') + 8)
        : h && h.result !== '-' ? endText(h) : head || r.join(' ') || '没有回应');
    }
    setNote('正在运行 ' + name + '：要停就点最上面的“急停”', 'ok');
  } catch (e) {
    setNote('没有运行：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

// The emergency stop: from any page, at any time, also while another action runs (it is never disabled by one). Live
// input not yet sent is dropped; the dongle stops its output and releases every key.
async function stopHid() {
  liveGen++;
  pad.dx = 0; pad.dy = 0;
  try {
    const r = await td.send('hid stop'), h = parseHid(first(r, 'hid state='));
    if (!r.includes('hid stop ESP_OK')) throw new Error(r.join(' ') || '没有回应');
    if (h && state) state.hid = h;
    if (state && state.bt && (state.bt.receiver === 'on' || state.bt.receiver === 'dry')) state.bt.receiver = 'paused';
    setNote('已急停：键鼠输出停了，所有键都已松开', 'ok');
  } catch (e) {
    setNote('急停没有送到：' + e.message, 'err');
  }
  render();
}

// One live command, one round trip: 'ok', or 'full' while the dongle still sends earlier input (the command goes
// again a little later, never dropped). Anything else is thrown with the dongle's reason, which never repeats the input.
async function liveOnce(cmd) {
  const sub = cmd.split(' ')[1], r = await td.send(cmd), head = first(r, 'hid ' + sub + ' ');
  if (head === 'hid ' + sub + ' ESP_OK') return 'ok';
  if (head.startsWith('hid ' + sub + ' ESP_ERR_TIMEOUT')) return 'full';
  throw new Error(head ? head.slice(sub.length + 5) : r.join(' ') || '没有回应');
}
// job(gen) runs after the live input given before it, unless a stop came in between; its error goes to the card.
function queueLive(job, what) {
  const gen = liveGen;
  liveChain = liveChain.then(() => (gen === liveGen ? job(gen) : undefined))
    .catch(e => { if (gen === liveGen) liveSay(what + '没有送到：' + e.message, 'err'); });
  return liveChain;
}
// A command sent again while the dongle's queue is full; false when a stop came meanwhile.
async function liveSend(cmd, gen) {
  const end = Date.now() + LIVE_PATIENCE;
  while ((await liveOnce(cmd)) === 'full') {
    if (gen !== liveGen) return false;
    if (Date.now() > end) throw new Error('dongle 一直在发送之前的输入');
    await sleep(LIVE_RETRY);
  }
  return true;
}

// Typed text as `hid type` lines: each space as '|', '%' and '|' as %XX (toText, the answer value encoding), cut into
// lines of at most LINE bytes, never inside an escape.
function typeLines(text) {
  const room = LINE - TYPE_HEAD.length, out = [];
  let cur = '';
  for (const t of toText(text).match(/%[0-9A-F]{2}|[^]/g) || []) {
    if (cur.length + t.length > room) { out.push(TYPE_HEAD + cur); cur = ''; }
    cur += t;
  }
  if (cur) out.push(TYPE_HEAD + cur);
  return out;
}
// The box's text, typed by the dongle. td_hid types printable ASCII on a US layout only: anything else is refused here
// before a single line goes out, so text is never typed in part for that reason.
function sendText() {
  const text = typeBox.value;
  if (!text) { liveSay('没有要键入的文字。', 'err'); return; }
  if (!/^[\x20-\x7e]+$/.test(text)) {
    liveSay('只能键入美式键盘能打出的英文字符（不能有中文、换行或制表符），什么都没有发送。', 'err');
    return;
  }
  const lines = typeLines(text), n = text.length;
  typeBox.value = '';
  liveSay('正在键入…');
  queueLive(async gen => {
    for (let i = 0; i < lines.length; i++) {
      if (gen !== liveGen) return;  // stopped between two lines: the rest is not typed
      try {
        if (!(await liveSend(lines[i], gen))) return;
      } catch (e) {
        throw new Error((i ? '前 ' + i + ' 段已键入，' : '') + e.message);
      }
    }
    liveSay('已键入 ' + n + ' 个字符', 'ok');
  }, '文字');
}
function liveTap(label, cmd) {
  queueLive(async gen => { if (await liveSend(cmd, gen)) liveSay('已发送 ' + label, 'ok'); }, label);
}

// The touchpad: a drag adds up in pad.dx/dy; one `hid move` is in flight at a time and the next carries everything
// added since, so a slow link merges moves instead of queueing them. A full queue puts the move back to merge again.
const whole = v => Math.max(-MOVE_MAX, Math.min(MOVE_MAX, Math.trunc(v)));
function padSend() {
  if (pad.flying) return;
  pad.flying = true;
  queueLive(async gen => {
    const end = Date.now() + LIVE_PATIENCE;
    try {
      for (let dx = whole(pad.dx), dy = whole(pad.dy); (dx || dy) && gen === liveGen; dx = whole(pad.dx), dy = whole(pad.dy)) {
        pad.dx -= dx; pad.dy -= dy;
        if ((await liveOnce('hid move ' + dx + ' ' + dy)) === 'ok' || gen !== liveGen) continue;
        if (Date.now() > end) throw new Error('dongle 一直在发送之前的输入');
        pad.dx += dx; pad.dy += dy;
        await sleep(LIVE_RETRY);
      }
    } catch (e) {
      pad.dx = 0; pad.dy = 0;
      throw e;
    }
  }, '移动').finally(() => {
    pad.flying = false;
    if (whole(pad.dx) || whole(pad.dy)) padSend();
  });
}
if (pad.el) {
  pad.el.onpointerdown = e => {
    e.preventDefault();
    pad.down = { id: e.pointerId, x: e.clientX, y: e.clientY };
    try { if (pad.el.setPointerCapture) pad.el.setPointerCapture(e.pointerId); } catch (err) {}
  };
  pad.el.onpointermove = e => {
    const d = pad.down;
    if (!d || e.pointerId !== d.id) return;
    e.preventDefault();
    pad.dx += (e.clientX - d.x) * PAD_GAIN;
    pad.dy += (e.clientY - d.y) * PAD_GAIN;
    d.x = e.clientX; d.y = e.clientY;
    padSend();
  };
  pad.el.onpointerup = pad.el.onpointercancel = e => { if (pad.down && e.pointerId === pad.down.id) pad.down = null; };
  pad.el.onlostpointercapture = () => { pad.down = null; };  // a drag that ended off the pad still ends: renders resume
}
if (typeBox) {
  typeBox.type = 'text';
  typeBox.autocomplete = 'off';
  typeBox.autocapitalize = 'off';
  typeBox.spellcheck = false;
  typeBox.placeholder = '要键入的文字（英文）';
}

// At the top of every page that has a status, so the stop is never more than a tap away; disabled only while the
// connection is down.
function stopCard() {
  const c = el('div', 'stop');
  const b = button('急停', 'halt', stopHid, '停止键鼠输出（脚本、实时输入或蓝牙接收器），松开所有键');
  b.disabled = !connected;
  c.append(b);
  return c;
}

function hidCard() {
  const h = state.hid, c = el('div', 'card');
  c.append(el('div', 'label', '键盘和鼠标（dongle 向它插着的电脑键入）'));
  c.append(el('div', '', '现在：' + (HID_STATE[h.state] || h.state) +
    (h.state === 'running' ? '：' + h.script + (h.line ? '（第 ' + h.line + ' 行）' : '') : '')));
  if (h.result !== '-' && h.result !== 'none') c.append(el('div', 'sub', '上次' + (h.script ? '（' + h.script + '）' : '') + '：' + endText(h)));
  if (readerOn()) {
    c.append(el('div', 'sub warn', '脚本：读卡器模式中'));
  } else if (!kb) {
    c.append(button('选择脚本', 'plain', () => scriptPage([''])));
  } else {
    for (const s of kb.items) {
      const row = el('div', 'srow');
      row.append(
        button(s.name, 'item' + (s.name === kb.sel ? ' on' : ''), () => { kb.sel = s.name; setNote(''); render(); },
          sizeText(s.bytes)),
        button('预演校验', 'dry', () => { kb.sel = s.name; dryScript(s.name); })
      );
      c.append(row);
    }
    if (!kb.items.length) c.append(el('div', 'sub', kb.total ? '这一页没有脚本。' : '卡上 /tdongle/scripts/ 里还没有 .ds 脚本。'));
    const paged = kb.cursors.length > 1 || kb.more;
    c.append(el('div', 'sub', '共 ' + kb.total + ' 个脚本' + (paged ? ' · 第 ' + kb.cursors.length + ' 页' : '')));
    if (kb.invalid) c.append(el('div', 'sub warn', kb.invalid + ' 个文件名不合规，没有列出'));
    if (kb.dry) {
      c.append(el('div', kb.dry.ok ? 'sub ok' : 'sub err', kb.dry.ok
        ? '预演校验（' + kb.dry.name + '）：通过 · ' + kb.dry.reports + ' 条报告 · ' + kb.dry.ms + ' ms · hash ' + kb.dry.hash
        : '预演校验（' + kb.dry.name + '）：未通过 · ' + kb.dry.reason));
    }
    if (kb.cursors.length > 1) c.append(button('上一页脚本', 'plain', () => scriptPage(kb.cursors.slice(0, -1))));
    if (kb.more) c.append(button('下一页脚本', 'plain', () => scriptPage([...kb.cursors, kb.next])));
    c.append(button('刷新脚本', 'plain', () => scriptPage([''])));
    if (kb.sel) {
      const startRun = () => {
        if (LIVE) runScript(kb.sel);
        else { ask = { kind: 'run', name: kb.sel }; setNote(''); render(); }
      };
      c.append(button('运行「' + kb.sel + '」', 'primary', startRun,
        LIVE ? 'dongle 会把它键入到插着的电脑；随时可以点最上面的“急停”'
          : '按键会直接输入到当前这台电脑，点击后需再次确认；随时可以点最上面的“急停”'));
    }
    c.append(button('收起脚本', 'plain', () => { kb = null; render(); }));
  }
  if (!LIVE) {
    c.append(el('div', 'sub', '电脑页面不提供实时键盘和触控板：按键会打到这台电脑自己。实时输入请用已配对的手机。'));
    return c;
  }
  c.append(el('div', 'label', '实时键入（只限已配对的手机）'));
  typeBox.disabled = !connected;
  c.append(typeBox, button('键入', 'plain', sendText, '空格、% 和 | 都照原样键入'));
  const keys = el('div', 'row keys');
  for (const [label, names] of KEYS) keys.append(button(label, 'plain', () => liveTap(label, 'hid key ' + names)));
  c.append(keys, el('div', 'label', '触控板：拖动来移动鼠标'), pad.el);
  const clicks = el('div', 'row compact');
  clicks.append(
    button('左键', 'plain', () => liveTap('左键', 'hid click left')),
    button('中键', 'plain', () => liveTap('中键', 'hid click middle')),
    button('右键', 'plain', () => liveTap('右键', 'hid click right'))
  );
  const wheel = el('div', 'row compact');
  wheel.append(
    button('向上滚', 'plain', () => liveTap('向上滚', 'hid wheel 3')),
    button('向下滚', 'plain', () => liveTap('向下滚', 'hid wheel -3'))
  );
  c.append(clicks, wheel, kbNote);
  return c;
}

// ---- Bluetooth LE HID receiver (both computer USB and phone BLE pages; peers/found fetched on demand) ----
const BT_RX_STATE = { off: '关闭', on: '开启', dry: '演练（只解码不输出）', paused: '已急停暂停' };
const BT_KIND = { kbd: '键盘', mouse: '鼠标', combo: '键鼠', '-': '未知类型' };
const BT_PEER_STATE = { ready: '就绪', discovering: '发现中', securing: '加密中', connecting: '连接中', offline: '离线' };
const BT_SCAN_POLL_MS = 1500;
const BT_SCAN_MAX_MS = 12000;
let bt = { open: false, peers: null, counters: null, scan: null, scanTimer: null, scanStopAt: 0 };

function parseBtStatus(line) {
  if (!line) return null;
  const p = pairs(line);
  if (p.receiver === undefined) return null;
  return {
    receiver: p.receiver, scanning: p.scanning === '1', pairing: p.pairing === '1',
    peers: +p.peers || 0, connected: +p.connected || 0, ready: +p.ready || 0,
  };
}
function parseBtCounters(line) {
  if (!line) return null;
  const p = pairs(line);
  if (p.decoded === undefined) return null;
  return {
    decoded: +p.decoded || 0, forwarded: +p.forwarded || 0, dry: +p.dry || 0,
    kbd_blocked: +p.kbd_blocked || 0, parse_fail: +p.parse_fail || 0,
  };
}
function parseBtPeers(lines) {
  const head = first(lines, 'bt peers ');
  if (!head) throw new Error(lines.join(' ') || '没有回应');
  const h = pairs(head);
  const items = lines.filter(l => l.startsWith('bt peer ')).map(l => {
    const m = l.match(/^bt peer addr=(\S+) type=(\S+) state=(\S+) kind=(\S+) auth=(\d) blocked=(\d+) name=(.*)$/);
    return m ? { addr: m[1], type: m[2], state: m[3], kind: m[4], auth: m[5] === '1', blocked: +m[6], name: m[7] } : null;
  }).filter(Boolean);
  return { max: +h.max || 6, items };
}
function parseBtFound(lines) {
  const head = first(lines, 'bt found ');
  if (!head) throw new Error(lines.join(' ') || '没有回应');
  const h = pairs(head);
  const items = lines.filter(l => l.startsWith('bt dev ')).map(l => {
    const m = l.match(/^bt dev addr=(\S+) type=(\S+) rssi=(-?\d+) kind=(\S+) bonded=(\d) name=(.*)$/);
    return m ? { addr: m[1], type: m[2], rssi: +m[3], kind: m[4], bonded: m[5] === '1', name: m[6] } : null;
  }).filter(Boolean);
  return { scanning: h.scanning === '1', items };
}
function btReplyErr(r, prefix) {
  const line = first(r, prefix + ' ');
  if (line === prefix + ' ESP_OK') return '';
  if (line.includes(' detail=')) return line.slice(line.indexOf(' detail=') + 8);
  return line || r.join(' ') || '没有回应';
}
function btStopScanPoll() {
  if (bt.scanTimer) { clearTimeout(bt.scanTimer); bt.scanTimer = null; }
}
function btScheduleScanPoll() {
  btStopScanPoll();
  if (!connected || !bt.scan || !bt.scan.scanning || Date.now() >= bt.scanStopAt) return;
  bt.scanTimer = setTimeout(btPollFound, BT_SCAN_POLL_MS);
}
async function btPollFound() {
  bt.scanTimer = null;
  if (!connected || !bt.scan) return;
  if (Date.now() >= bt.scanStopAt) {
    bt.scan.scanning = false;
    if (!editing()) render();
    return;
  }
  if (busy) { btScheduleScanPoll(); return; }
  try {
    const f = parseBtFound(await td.send('bt found'));
    bt.scan = f;
    if (state && state.bt) state.bt.scanning = f.scanning;
    if (f.scanning && Date.now() >= bt.scanStopAt) bt.scan.scanning = false;
    if (!editing()) render();
    if (bt.scan.scanning && connected) btScheduleScanPoll();
  } catch (e) {
    btStopScanPoll();
  }
}
async function btRefreshPeersOnly() {
  const pr = await td.send('bt peers');
  const st = await td.send('bt');
  bt.peers = parseBtPeers(pr);
  bt.counters = parseBtCounters(first(st, 'bt counters '));
  const bs = parseBtStatus(first(st, 'bt receiver='));
  if (bs && state) state.bt = bs;
}
async function btLoadPeers() {
  busy = true; setNote(''); render();
  try {
    await btRefreshPeersOnly();
    bt.open = true;
    setNote('已刷新蓝牙键鼠列表（' + bt.peers.items.length + '/' + bt.peers.max + ' 台）', 'ok');
  } catch (e) {
    setNote('读取蓝牙键鼠列表失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function btScan() {
  btStopScanPoll();
  busy = true; setNote(''); render();
  try {
    const r = await td.send('bt scan');
    const err = btReplyErr(r, 'bt scan');
    if (err) throw new Error(err);
    const f = parseBtFound(await td.send('bt found'));
    bt.scan = f;
    if (state && state.bt) state.bt.scanning = f.scanning;
    bt.scanStopAt = Date.now() + BT_SCAN_MAX_MS;
    setNote(f.scanning ? '正在扫描附近蓝牙键鼠（约 10 秒）…' : '扫描已结束，发现 ' + f.items.length + ' 台设备', 'ok');
    if (f.scanning) btScheduleScanPoll();
  } catch (e) {
    setNote('扫描蓝牙键鼠失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function btPair(dev) {
  btStopScanPoll();
  busy = true; setNote(''); render();
  try {
    const cmd = 'bt pair ' + dev.addr + (dev.type === 'pub' || dev.type === 'rnd' ? ' ' + dev.type : '');
    const r = await td.send(cmd);
    const err = btReplyErr(r, 'bt pair');
    if (err) throw new Error(err);
    if (bt.scan) bt.scan.scanning = false;
    await readState();
    if (bt.open) await btRefreshPeersOnly();
    setNote('已发起配对（' + (dev.name || dev.addr) + '）：若为蓝牙键盘，请在键盘上输入 dongle 屏幕显示的 6 位数字并按回车', 'ok');
  } catch (e) {
    setNote('发起配对失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function btPeerOp(sub, addr, label, okMsg) {
  busy = true; ask = null; setNote(''); render();
  try {
    const r = await td.send('bt ' + sub + ' ' + addr);
    const err = btReplyErr(r, 'bt ' + sub);
    if (err) throw new Error(err);
    await readState();
    if (bt.open) await btRefreshPeersOnly();
    setNote(okMsg + (label || addr), 'ok');
  } catch (e) {
    setNote('操作失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}
async function btForget(addr, name) { return btPeerOp('forget', addr, name, '已忘记 '); }
async function btSetReceiver(mode) {
  busy = true; setNote(''); render();
  try {
    const r = await td.send('bt receiver ' + mode);
    const err = btReplyErr(r, 'bt receiver ' + mode);
    if (err) throw new Error(err);
    await readState();
    if (bt.open) await btRefreshPeersOnly();
    setNote('蓝牙接收器已设为：' + (BT_RX_STATE[mode] || mode), 'ok');
  } catch (e) {
    setNote('切换接收器模式失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

function btCard() {
  const b = state.bt, c = el('div', 'card');
  c.append(el('div', 'label', '蓝牙键鼠接收器（独立蓝牙键盘/鼠标转发）'));
  const stCls = b.receiver === 'paused' ? 'warn' : b.receiver === 'on' ? 'ok' : '';
  c.append(el('div', stCls, '接收器：' + (BT_RX_STATE[b.receiver] || b.receiver)));
  c.append(el('div', 'sub', '已绑定 ' + b.peers + ' 台，已连接 ' + b.connected + ' 台（就绪 ' + b.ready + ' 台）' +
    (b.scanning ? ' · 正在扫描' : '')));
  if (b.pairing) {
    c.append(el('div', 'bt-pair', '正在配对：若为蓝牙键盘，请在键盘上输入 dongle 屏幕显示的 6 位数字并按回车'));
  }
  const modes = el('div', 'row compact');
  const onBtn = button('开启接收器', b.receiver === 'on' ? 'primary' : 'plain', () => btSetReceiver('on'));
  const dryBtn = button('演练模式', b.receiver === 'dry' ? 'plain on' : 'plain', () => btSetReceiver('dry'));
  if (b.receiver === 'paused') dryBtn.disabled = true;
  const offBtn = button('关闭', b.receiver === 'off' ? 'plain on' : 'plain', () => btSetReceiver('off'));
  modes.append(onBtn, dryBtn, offBtn);
  c.append(modes);
  if (b.receiver === 'paused') {
    c.append(el('div', 'sub warn', '已急停暂停：点“开启接收器”恢复转发，或点“关闭”停用（暂停期间不可进入演练模式）。'));
  }
  if (!LIVE) {
    c.append(el('div', 'sub', '提示：开启接收器后，已绑定的蓝牙键鼠会直接输入到 dongle 插着的电脑；随时可点顶部“急停”或按 dongle 按钮暂停。'));
  }
  const actions = el('div', 'row');
  actions.append(
    button(bt.open ? '刷新列表' : '管理蓝牙键鼠', 'plain', btLoadPeers),
    button('扫描蓝牙键鼠', 'plain', btScan)
  );
  c.append(actions);
  if (bt.open && bt.peers) {
    c.append(el('div', 'label', '已绑定设备（' + bt.peers.items.length + '/' + bt.peers.max + '）'));
    if (bt.counters) {
      const k = bt.counters;
      c.append(el('div', k.kbd_blocked ? 'sub warn' : 'sub',
        '计数：解码 ' + k.decoded + ' · 转发 ' + k.forwarded + ' · 演练 ' + k.dry +
        ' · 拦截键盘 ' + k.kbd_blocked + ' · 解析失败 ' + k.parse_fail));
    }
    if (!bt.peers.items.length) {
      c.append(el('div', 'sub', '还没有绑定蓝牙键鼠。点“扫描蓝牙键鼠”发现并配对设备。'));
    }
    for (const p of bt.peers.items) {
      const row = el('div', 'bt-row');
      row.append(el('div', '', p.name || p.addr));
      row.append(el('div', 'sub', p.addr + ' · ' + (BT_KIND[p.kind] || p.kind) + ' · ' +
        (BT_PEER_STATE[p.state] || p.state) + ' · ' + (p.auth ? '已验码' : '免码（仅鼠标）')));
      const unauthKbd = !p.auth && (p.kind === 'kbd' || p.kind === 'combo');
      if (unauthKbd || p.blocked > 0) {
        const parts = [];
        if (unauthKbd) parts.push('未验码配对：键盘输入会被拦截，请忘记后重新验码配对');
        if (p.blocked > 0) parts.push('已拦截 ' + p.blocked + ' 次按键');
        row.append(el('div', 'sub warn', parts.join(' · ')));
      }
      const btns = el('div', 'row compact');
      if (p.state === 'offline') {
        btns.append(button('连接', 'plain', () => btPeerOp('connect', p.addr, p.name, '正在连接 ')));
      } else {
        btns.append(button('断开', 'plain', () => btPeerOp('disconnect', p.addr, p.name, '已断开 ')));
      }
      btns.append(button('忘记', 'plain', () => {
        ask = { kind: 'bt_forget', addr: p.addr, name: p.name || p.addr };
        setNote('');
        render();
      }));
      row.append(btns);
      c.append(row);
    }
    c.append(button('收起蓝牙键鼠', 'plain', () => { bt.open = false; render(); }));
  }
  if (bt.scan) {
    c.append(el('div', 'label', '扫描发现的设备' + (bt.scan.scanning ? '（扫描中…）' : '（已结束）')));
    if (!bt.scan.items.length) {
      c.append(el('div', 'sub', bt.scan.scanning ? '正在搜索附近的蓝牙键鼠…' : '没有发现附近的蓝牙键鼠，请确认设备处于配对模式后重试。'));
    }
    for (const d of bt.scan.items) {
      const row = el('div', 'bt-row');
      row.append(el('div', '', d.name || '（未命名设备）'));
      row.append(el('div', 'sub', d.addr + ' (' + d.type + ') · ' + d.rssi + ' dBm · ' +
        (BT_KIND[d.kind] || d.kind) + (d.bonded ? ' · 已绑定' : '')));
      row.append(button('配对并连接', 'plain', () => btPair(d)));
      c.append(row);
    }
    c.append(button('收起扫描结果', 'plain', () => { btStopScanPoll(); bt.scan = null; render(); }));
  }
  return c;
}

// ---- USB diagnostics (computer page only, on-demand; never polled in the 3s loop) ----
async function readBleHidDiag() {
  busy = true; setNote(''); render();
  try {
    const b = await td.send('ble');
    const h = await td.send('hid');
    const b1 = pairs(first(b, 'ble started=')), b2 = pairs(first(b, 'ble advertising='));
    diag.ble = b1.name !== undefined || b2.advertising !== undefined
      ? { name: b1.name || '', started: b1.started === '1', bonds: b1.bonds !== undefined ? +b1.bonds : null,
          advertising: b2.advertising === '1', connected: b2.connected === '1', bonded: b2.bonded === '1',
          authenticated: b2.authenticated === '1', raw: b }
      : { error: b.join(' ') || '没有回应' };
    const c = pairs(first(h, 'hid counters '));
    diag.hidCounters = c.sent !== undefined
      ? { sent: +c.sent || 0, nonzero: +c.nonzero || 0, held: +c.held || 0, refused: +c.refused || 0, dropped: +c.dropped || 0 }
      : null;
    const hs = parseHid(first(h, 'hid state='));
    if (hs && state) state.hid = hs;
    setNote('已读取蓝牙与键鼠计数', 'ok');
  } catch (e) {
    setNote('读取蓝牙与计数失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

async function readTraceDiag() {
  busy = true; setNote(''); render();
  try {
    diag.traceLines = await td.send('trace');
    setNote('已读取飞行记录（' + diag.traceLines.length + ' 行）', 'ok');
  } catch (e) {
    setNote('读取飞行记录失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

async function clearTrace() {
  busy = true; ask = null; setNote(''); render();
  try {
    const r = await td.send('trace clear');
    if (!first(r, 'trace clear ').startsWith('trace clear ESP_OK')) throw new Error(r.join(' ') || '没有回应');
    diag.traceLines = null;
    await readState();
    setNote('飞行记录已清空', 'ok');
  } catch (e) {
    setNote('清空飞行记录失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

async function runHidTest() {
  busy = true; setNote(''); render();
  try {
    const r = await td.send('hidtest');
    const line = first(r, 'hidtest ') || r.join(' ') || '没有回应';
    const p = pairs(line);
    const ok = p.nonzero === 'ESP_ERR_INVALID_STATE' && p.empty === 'ESP_OK' && p.real_keys === '0';
    diag.hidtest = { ok, text: line };
    setNote(ok ? '门控自检通过：未开闸按键被拒绝，空报告通过，real_keys=0' : '门控自检：' + line, ok ? 'ok' : 'warn');
  } catch (e) {
    diag.hidtest = { ok: false, text: e.message };
    setNote('门控自检失败：' + e.message, 'err');
  } finally {
    busy = false;
    render();
  }
}

function diagCard() {
  const c = el('div', 'card');
  c.append(el('div', 'label', 'USB 诊断（按需读取，不随状态轮询）'));
  const d = state.diag || {};
  if (d.heap) c.append(el('div', 'sub', '内存（heap）：空闲 ' + d.heap.free + ' B · 最大块 ' + d.heap.largest + ' B · 历史最低 ' + d.heap.min + ' B'));
  if (d.trace) c.append(el('div', 'sub', '飞行记录（trace）：总计 ' + d.trace.total + ' · 异常 ' + d.trace.anomalies + ' · 已存 ' + d.trace.saved + ' · 最慢 ' + d.trace.max_ms + ' ms'));
  if (d.stats) c.append(el('div', 'sub', 'USB 统计（stats）：读 ' + d.stats.reads + ' · 拒写 ' + d.stats.writes_rejected + ' · 串口溢出 ' + d.stats.rx_overflow));
  if (!diag.open) {
    c.append(button('读取诊断', 'plain', () => { diag.open = true; render(); }));
    return c;
  }
  const btns = el('div', 'row');
  btns.append(
    button('读取蓝牙与计数', 'plain', readBleHidDiag),
    button('读取飞行记录', 'plain', readTraceDiag)
  );
  c.append(btns);
  const hidIdle = !state.hid || state.hid.state === 'idle';
  const testBtn = button('门控自检', 'plain', runHidTest, hidIdle ? '仅在键鼠空闲时校验门控拒绝非空报告' : '键鼠正在输出，空闲后才能自检');
  if (!hidIdle) testBtn.disabled = true;
  c.append(testBtn);
  if (diag.ble) {
    if (diag.ble.error) {
      c.append(el('div', 'sub warn', '蓝牙：' + diag.ble.error));
    } else {
      c.append(el('div', 'sub', '蓝牙：' + (diag.ble.name || 'TDongle') +
        ' · 广播 ' + (diag.ble.advertising ? '开' : '关') +
        ' · 连接 ' + (diag.ble.connected ? '是' : '否') +
        ' · 绑定 ' + (diag.ble.bonded ? '是' : '否') +
        (diag.ble.bonds !== null ? ' · 已配对 ' + diag.ble.bonds + ' 台' : '')));
    }
  }
  if (diag.hidCounters) {
    const hc = diag.hidCounters;
    c.append(el('div', 'sub', 'HID 计数：sent=' + hc.sent + ' nonzero=' + hc.nonzero + ' held=' + hc.held + ' refused=' + hc.refused + ' dropped=' + hc.dropped));
  }
  if (diag.hidtest) {
    c.append(el('div', diag.hidtest.ok ? 'sub ok' : 'sub warn', '门控自检：' + diag.hidtest.text));
  }
  if (diag.traceLines) {
    c.append(el('div', 'label', '飞行记录（' + diag.traceLines.length + ' 行，可全选复制）'));
    c.append(el('pre', 'trace', diag.traceLines.join('\n')));
    c.append(button('清空记录', 'plain', () => { ask = { kind: 'trace_clear' }; setNote(''); render(); }));
  }
  c.append(button('收起诊断', 'plain', () => { diag.open = false; render(); }));
  return c;
}

async function disconnectLink() {
  if (!td.disconnect) return;
  btStopScanPoll();
  manualClosed = true;
  busy = true; ask = null; setNote(''); render();
  try {
    await td.disconnect();
  } catch (e) {
    setNote('断开失败：' + e.message, 'err');
  } finally {
    connected = false;
    busy = false;
    render();
  }
}

function render() {
  const head = el('div', 'head');
  head.append(el('h1', '', 'T-Dongle' + (td.name ? '  ' + td.name : '')));
  if (!LIVE && td.disconnect && connected) {
    head.append(button('断开串口', 'plain', disconnectLink));
  }
  const parts = [head];
  if (!connected && !switching && !xfer) {  // a transfer reconnects by itself and says so on its card
    const c = el('div', 'card');
    c.append(el('div', manualClosed ? 'big' : 'big err', manualClosed ? '串口已断开' : '连接断开了'));
    const b = el('button', 'primary', manualClosed ? '连接' : '重新连接');
    b.onclick = () => reconnect(manualClosed);
    c.append(b);
    parts.push(c);
  }
  if (state) parts.push(stopCard());  // always: the stop is never hidden by a status it cannot read
  if (state) {
    // A question goes under the card it is about.
    const at = (where, card) => { parts.push(card); if (ask && (ASK_AT[ask.kind] || 'now') === where) parts.push(askCard()); };
    const rd = readerOn(), off = label => { const c = el('div', 'card'); c.append(el('div', 'label', label), el('div', 'sub warn', '读卡器模式中')); return c; };
    at('now', nowCard());
    if (state.reader) at('reader', readerCard());
    parts.push(rd ? off('TF 卡上的镜像') : imgs ? listCard() : el('div', 'card', '正在读取 TF 卡…'));
    if (state.tools) parts.push(toolsCard());
    if (state.answer) parts.push(rd ? off('应答盘') : answerCard());
    if (state.fmw) at('fm', rd ? off('TF 卡文件') : fileCard());
    if (state.hid) at('hid', hidCard());
    if (state.bt) at('bt', btCard());
    if (!LIVE) at('diag', diagCard());
  } else if (connected) {
    parts.push(el('div', 'card', '正在读取状态…'));
  }
  if (readError) parts.push(el('div', 'card err', readError));
  if (note.text) parts.push(el('div', 'card ' + note.cls, note.text));
  root.replaceChildren(...parts);
  lastPollSig = pollSig();
}

async function reconnect(pick) {
  setNote('正在重新连接…'); render();
  try {
    await td.reconnect(!!pick);
    connected = true;
    manualClosed = false;
    setNote('');
    await refresh();
  } catch (e) {
    setNote('重新连接失败：' + e.message, 'err');
    render();
  }
}

td.onclose = () => {
  connected = false;
  fmClock = fmAt = false;  // the dongle forgets the file manager's directory with the link
  btStopScanPoll();
  liveGen++;  // live input given before the drop is not sent after a reconnect
  pad.down = null; pad.dx = 0; pad.dy = 0;
  if (switching) return;  // expected: the switch reconnects by itself
  if (xfer) { render(); return; }  // the transfer reconnects and goes on from what the dongle has
  // In reader mode the computer's eject of the card makes the dongle leave it, which re-enumerates USB: on the serial
  // link that drop is expected too.
  if (!LIVE && state && readerOn()) { readerLeft(); return; }
  busy = false; ask = null;
  render();
};
if (typeof document !== 'undefined' && document.addEventListener) {
  document.addEventListener('visibilitychange', () => { if (!document.hidden && connected) refresh(); });
}
render();
refresh();
setInterval(refresh, 3000);
