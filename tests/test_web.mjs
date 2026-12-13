// Phone pages against a simulated dongle: web/loader.html fetches web/control.js over a fake Web Bluetooth
// link (the real gzip+base64 payload from tools/make_page.py), then the page is driven by its buttons.
// Host only: node >= 18, no packages, no Bluetooth.
import assert from 'node:assert/strict';
import { resolveObjectURL } from 'node:buffer';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { El, HID_ASCII, HID_NAMES, answerDecode, doneEcho, installDom, makeDongle } from './web_sim.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const S = '7d2a0001-5c3e-4f1b-9a0e-3b6f5d8c1e20', R = '7d2a0002-5c3e-4f1b-9a0e-3b6f5d8c1e20',
  T = '7d2a0003-5c3e-4f1b-9a0e-3b6f5d8c1e20';
const out = join(mkdtempSync(join(process.env.CLAUDE_JOB_DIR ? join(process.env.CLAUDE_JOB_DIR, 'tmp') : tmpdir(), 'td-web-')), 'page.json');
execFileSync('python3', [join(root, 'tools/make_page.py'), '--json', out]);
const payload = JSON.parse(readFileSync(out, 'utf8'));
const loaderHtml = readFileSync(join(root, 'web/loader.html'), 'utf8');
const controlJs = readFileSync(join(root, 'web/control.js'), 'utf8');

// The C side keeps the same UUIDs (components/td_ble/td_ble.c builds them from these bytes).
const cSource = readFileSync(join(root, 'components/td_ble/td_ble.c'), 'utf8');
assert.ok(cSource.includes('7d2a0001-5c3e-4f1b-9a0e-3b6f5d8c1e20'));
assert.ok(cSource.includes('0x20, 0x1e, 0x8c, 0x5d, 0x6f, 0x3b, 0x0e, 0x9a') && cSource.includes('0x1b, 0x4f, 0x3e, 0x5c, (n), 0x00, 0x2a, 0x7d'));
for (const src of [loaderHtml, controlJs]) {
  assert.ok(!/innerHTML|outerHTML|insertAdjacentHTML|document\.write/.test(src), 'card text must never become HTML');
}
assert.ok(!/console\./.test(controlJs), 'the page logs nothing (an answer value must never reach a log)');
// Phone width: form fields fill the card without overflowing it, and button rows wrap.
assert.ok(/input,select\{[^}]*width:100%[^}]*box-sizing:border-box/.test(controlJs) && controlJs.includes('.row{display:flex;flex-wrap:wrap'));

// ---- minimal DOM and simulated dongle (tests/web_sim.mjs, shared with the serial test) ----
const { ids, intervals, scanTimers, tickScan, page, settle, find, click } = installDom();
const dongle = makeDongle(payload, 'ble');

// ---- fake Web Bluetooth ----
let linkUp = false, piece = 20, disconnectHandler = null;
let held = null;  // an array: replies wait there until release() (a command still in flight); null: sent at once
// onCmd(cmd, lines): null, other reply lines, or 'drop' (the link goes down before the reply leaves)
let onCmd = null;
const tx = {
  uuid: T, listeners: [], sent: [],  // sent: every text the dongle sent, as the page received it
  addEventListener(type, fn) { assert.equal(type, 'characteristicvaluechanged'); this.listeners.push(fn); },
  removeEventListener(type, fn) { this.listeners = this.listeners.filter(f => f !== fn); },
  async startNotifications() {},
  emit(text) {
    this.sent.push(text);
    const bytes = new TextEncoder().encode(text);
    for (let at = 0; at < bytes.length; at += piece) {
      const chunk = bytes.slice(at, at + piece);
      for (const fn of this.listeners) fn({ target: { value: new DataView(chunk.buffer) } });
    }
  },
};
const rx = {
  uuid: R,
  async writeValueWithResponse(data) {
    if (!linkUp) throw new Error('GATT disconnected');
    const cmd = new TextDecoder().decode(data);
    assert.ok(cmd.endsWith('\n') && !cmd.slice(0, -1).includes('\n'));
    let lines = dongle.handle(cmd.slice(0, -1));
    const what = onCmd && onCmd(cmd.slice(0, -1), lines);
    if (what === 'drop') { linkUp = false; dongle.fmLinkDown(); setTimeout(() => disconnectHandler(), 0); return; }
    if (what) lines = what;
    const reply = () => tx.emit(lines.map(l => l + '\n').join('') + dongle.doneLine(cmd.slice(0, -1)) + '\n');
    if (held) held.push(reply); else setTimeout(reply, 0);
  },
};
const service = { getCharacteristic: async uuid => ({ [R]: rx, [T]: tx })[uuid] };
const device = {
  name: 'TDongle-test',
  gatt: { connect: async () => { linkUp = true; return { getPrimaryService: async uuid => { assert.equal(uuid, S); return service; } }; } },
  addEventListener(type, fn) { assert.equal(type, 'gattserverdisconnected'); disconnectHandler = fn; },
};
Object.defineProperty(globalThis, 'navigator', { configurable: true, value: {
  bluetooth: { requestDevice: async opts => { assert.deepEqual(opts, { filters: [{ services: [S] }] }); return device; } },
} });

// ---- run the loader's script as the phone would ----
ids.s = new El('p'); ids.b = new El('button');
document.body.append(ids.s, ids.b);
const script = loaderHtml.match(/<script>([\s\S]*)<\/script>/)[1];
new Function(script)();

// A page with a missing line is refused before anything runs.
dongle.dropPageLine = true;
ids.b.onclick(); await settle();
assert.match(ids.s.textContent, /没有收全/);
dongle.dropPageLine = false;

for (const size of [20, 182]) {  // default and iOS-negotiated notification sizes
  piece = size;
  document.body.replaceChildren(ids.s, ids.b);
  ids.b.onclick(); await settle();
  assert.match(page(), /电脑现在看到的/, page());
}
assert.equal(intervals.length, 2);  // one poller per page load in this test
assert.match(page(), /内置盘（示例）/);
assert.match(page(), /电脑正在使用。要切换，先在电脑上推出它。/);
assert.match(page(), /共 21 个 · 第 1 页/);
assert.match(page(), /Debian 13 CD 1 <b>x<\/b>/);  // card names stay literal text
assert.match(page(), /1 个文件没有列出（notes.txt: Skipped unsupported file）/);
assert.doesNotMatch(page(), /Scratch disk/);  // on the second page
console.log('PASS loader: refuses an incomplete page, fetches and runs the real control page at 20 and 182 byte pieces');

// The card list pages by id: 16 per page, the next page starts after the last id shown.
dongle.log = [];
await click('下一页');
assert.ok(dongle.log.includes('images after=pg11.img'), dongle.log.join(','));
assert.match(page(), /Scratch disk/);
assert.match(page(), /第 2 页/);
assert.match(page(), /旧版配置包 · 只读/);
assert.doesNotMatch(page(), /Boot CD/);
assert.ok(!document.body.all().some(e => e.own === '下一页'));
await click('上一页');
assert.match(page(), /Boot CD/);
assert.match(page(), /第 1 页/);
console.log('PASS image list: 16 per page in id order, next/previous by id cursor, skipped files counted with the reason');

// An ISO whose filename has spaces, while the computer holds the built-in disk: refused, eject asked, no force.
await click('Debian 13 CD 1 <b>x</b>');
assert.match(page(), /挂载「Debian 13 CD 1 <b>x<\/b>」？/);
assert.match(page(), /作为光驱里的光盘出现（只读）/);
assert.match(page(), /这次要重新连接 USB：挂载前要先在电脑上推出 dongle 的所有盘/);  // the built-in disk to the drive
dongle.log = [];
await click('挂载');
assert.ok(dongle.log.includes('mount debian|13|cd1.iso'), dongle.log.join(','));
assert.match(page(), /电脑还在使用当前的盘/);
assert.doesNotMatch(page(), /强制|force/);
assert.equal(dongle.active, 'builtin');
dongle.ejected = true;  // ejected on the computer
await click('已推出，再试一次');
assert.equal(dongle.active, 'debian 13 cd1.iso');
assert.match(page(), /已挂载 Debian 13 CD 1 <b>x<\/b>/);
assert.match(page(), /光驱 · CD · 托盘关着/);
console.log('PASS mount: a spaced id is sent with |, a held disk is refused with an eject request and no force');

// The drive: the dongle's eject only asks a computer that holds the disc; with the tray open the next CD goes in.
await click('弹出光盘');
assert.match(page(), /macOS 不理会这个请求/);
assert.equal(dongle.lun.tray, 'closed');
dongle.ejected = true; dongle.lun.tray = 'open';  // the computer ejected the disc: the tray opened
await intervals[1](); await settle();  // the page's own poller
assert.match(page(), /托盘开着：可以直接换盘/);
assert.match(page(), /光驱 · CD · 托盘开着/);
await click('Debian 13 CD 2');
assert.match(page(), /放进开着的托盘：直接换盘/);
assert.doesNotMatch(page(), /挂载前要先在电脑上推出/);
await click('挂载');
assert.equal(dongle.active, 'debian 13 cd2.iso');
assert.match(dongle.detail, /disc changed in the tray/);
assert.match(page(), /已挂载 Debian 13 CD 2/);
dongle.host = false;  // only powered: the eject button opens the tray itself
await click('弹出光盘');
assert.equal(dongle.lun.tray, 'open');
assert.match(page(), /托盘开了/);
await click('关上托盘');
assert.equal(dongle.lun.tray, 'closed');
assert.match(page(), /托盘关上了/);
console.log('PASS drive: eject asks a computer that holds the disc, a CD into the open tray, open and close the tray');

// A writable image offers both modes; read-only images and ISOs only one.
dongle.host = true; dongle.ejected = true;
await click('下一页');
await click('Scratch disk');
assert.match(page(), /作为 U 盘出现/);
find('只读挂载');
dongle.log = [];
await click('可写挂载');
assert.ok(dongle.log.includes('mount scratch.img rw'), dongle.log.join(','));
assert.equal(dongle.active, 'scratch.img');
assert.ok(dongle.lun.rw);
assert.match(page(), /已挂载 Scratch disk（可写）/);
assert.match(page(), /U 盘 · 可写/);
await click('上一页');
dongle.ejected = true;  // the computer ejected the scratch disk
await click('Locked disk');
assert.ok(!document.body.all().some(e => e.own === '可写挂载'));
await click('取消');
assert.doesNotMatch(page(), /挂载「/);
// A mount the dongle cannot do keeps the current disk and says why.
dongle.failMount = 'locked.img: more than 256 fragments';
await click('Locked disk'); await click('挂载');
assert.equal(dongle.active, 'scratch.img');
assert.match(page(), /没有切换：locked.img: more than 256 fragments/);
dongle.failMount = null;
dongle.log = [];
await click('换回内置盘');
assert.ok(dongle.log.includes('umount'), dongle.log.join(','));
assert.equal(dongle.active, 'builtin');
assert.match(page(), /已换回内置盘/);
assert.match(page(), /内置盘（示例）/);
console.log('PASS writable and read-only images, a failed mount keeps the disk and says why, back to the built-in disk');


// What power-on presents: a read-only mount is remembered; the page shows it and can switch power-on back.
// When power-on restore failed (boot result != ESP_OK / ESP_ERR_NOT_FOUND), the status card shows the warning with detail.
assert.match(page(), /开机时出现：内置盘/);
dongle.bootNext = 'boot.iso';
dongle.bootRestored = '';
dongle.bootResult = 'ESP_ERR_NOT_FOUND';
dongle.bootDetail = 'boot.iso: card not present; built-in disk, kept';
await intervals[1](); await settle();
assert.match(page(), /本次开机未恢复：boot\.iso: card not present; built-in disk, kept/);
dongle.bootResult = 'ESP_FAIL';
dongle.bootDetail = 'boot.iso: read error';
await intervals[1](); await settle();
assert.match(page(), /本次开机未恢复：boot\.iso: read error/);
dongle.bootNext = '';
dongle.bootResult = 'ESP_ERR_NOT_FOUND';
dongle.bootDetail = 'no power-on image: the built-in disk';
await intervals[1](); await settle();
assert.doesNotMatch(page(), /本次开机未恢复/);
dongle.ejected = true;
await click('Boot CD'); await click('挂载');
assert.equal(dongle.bootNext, 'boot.iso');
assert.match(page(), /开机时出现：Boot CD/);
dongle.log = [];
await click('改为开机出内置盘');
assert.ok(dongle.log.includes('boot clear'), dongle.log.join(','));
assert.equal(dongle.bootNext, '');
assert.match(page(), /下次开机出内置盘/);
assert.match(page(), /开机时出现：内置盘/);
assert.equal(dongle.active, 'boot.iso');  // what the computer sees now is left alone
console.log('PASS power-on image: shown after a read-only mount, restore failure warning shown, cleared with one tap');

// The tools disk: hiding it while the computer holds a disk waits for the eject, then applies by itself.
assert.match(page(), /电脑现在能看到工具盘/);
dongle.ejected = false;
dongle.log = [];
await click('交给目标机前隐藏工具盘');
assert.ok(dongle.log.includes('tools off'), dongle.log.join(','));
assert.ok(dongle.tools.pending && dongle.tools.shown);
assert.match(page(), /已记录，电脑推出所有盘后生效/);
assert.doesNotMatch(page(), /工具盘已设为隐藏/);
assert.match(page(), /电脑推出它正在用的盘以后生效/);
await click('Locked disk'); await click('挂载');  // held: the eject request names the tools disk too
assert.match(page(), /工具盘也要一起推出/);
await click('取消');
dongle.ejected = true;  // the computer ejected both
await intervals[1](); await settle();
assert.ok(!dongle.tools.shown && !dongle.tools.pending);
assert.match(page(), /工具盘现在隐藏着/);
find('显示工具盘');
await click('显示工具盘');
assert.ok(dongle.tools.on && dongle.tools.shown);
assert.match(page(), /工具盘已设为显示/);
console.log('PASS tools disk: hide waits for the eject with pending message and applies by itself, eject request names it, show again');

// ---- the answer disk card ----
// The page's poller: every call must send exactly `profile` and `status`, whatever the card shows.
const poll = async () => { dongle.log = []; await intervals[1](); await settle(); assert.deepEqual(dongle.log, ['profile', 'status']); };
const varRow = key => {
  const rows = document.body.all().filter(e => e.className === 'var' && e.children[0].textContent.endsWith('（' + key + '）'));
  assert.equal(rows.length, 1, 'variable ' + key + ' in: ' + page());
  return rows[0];
};
const inputOf = key => varRow(key).all().find(e => e.tagName === 'input' || e.tagName === 'select');
const clickIn = async (key, label) => {
  const b = varRow(key).all().find(e => e.tagName === 'button' && e.own === label);
  assert.ok(b && !b.disabled, label + ' for ' + key);
  b.onclick(); await settle();
};
assert.match(page(), /应答盘（安装器自动读取的配置盘）/);
assert.match(page(), /现在没有应答盘。/);
assert.match(page(), /下次开机：没有应答盘/);
assert.match(page(), /最近：no answer disk at power-on（ESP_ERR_NOT_FOUND）/);
await poll();  // the closed card reads nothing
// A listing the dongle cannot read: its reason from `answers detail=`, and the card stays closed.
dongle.answerListError = ['ESP_FAIL', 'answers: card read failed'];
await click('选择应答集');
assert.match(page(), /读取应答集失败：ESP_FAIL：answers: card read failed/);
dongle.answerListError = null;
dongle.log = [];
await click('选择应答集');
assert.deepEqual(dongle.log, ['answers']);
find('broken-set'); find('debian-preseed'); find('kickstart-oemdrv');
assert.ok(!document.body.all().some(e => e.own === 'README.txt'), 'a file is no set');
assert.match(page(), /1 个文件不是应答集/);
assert.match(page(), /1 个名字不合规，没有列出/);
assert.ok(!document.body.all().some(e => e.own === '呈现这个应答盘'), 'nothing to present before a set is selected');
await poll();
// A set the dongle cannot read: the reason, and present stays disabled.
dongle.log = [];
await click('broken-set');
assert.deepEqual(dongle.log, ['answer show broken-set']);
assert.match(page(), /读不出 broken-set：broken-set\/answer.json: summary: required object/);
assert.ok(find('呈现这个应答盘').disabled);
// The set: its summary (one text spans two reply lines), then the form, and only then present.
dongle.log = [];
await click('kickstart-oemdrv');
assert.deepEqual(dongle.log, ['answer show kickstart-oemdrv']);
const ks = dongle.answerSets['kickstart-oemdrv'];
assert.ok(dongle.answerShow('kickstart-oemdrv').some(l => l.startsWith('answer destructive+=')));
assert.ok(page().includes('Kickstart <b>x</b> 自动安装'));  // literal text, never HTML
assert.ok(page().includes('目标磁盘：' + ks.target));
assert.ok(page().includes('会被擦除：' + ks.destructive));
assert.ok(page().includes('配套镜像：AlmaLinux-9-boot.iso'));
assert.ok(page().indexOf('会被擦除：') < page().indexOf('呈现这个应答盘'), 'the summary is above present');
assert.ok(!find('呈现这个应答盘').disabled);
assert.equal(inputOf('hostname').value, 'alma-test');
assert.equal(inputOf('hostname').maxLength, 63);
assert.equal(inputOf('hostname').title, 'a-z0-9.-');
assert.match(varRow('hostname').textContent, /默认值：alma-test/);
assert.equal(inputOf('root_password').type, 'password');
assert.equal(inputOf('root_password').value, '');
assert.match(varRow('root_password').textContent, /未设置 · 必填/);
assert.equal(inputOf('fs').tagName, 'select');
assert.deepEqual(inputOf('fs').children.map(o => o.value), ks.vars[2].choices);
assert.equal(inputOf('fs').value, 'xfs');
// What is being typed survives a poll; the dongle checks the value and says why, never repeating it.
inputOf('hostname').value = 'web 01';
await poll();
assert.equal(inputOf('hostname').value, 'web 01');
dongle.log = [];
await clickIn('hostname', '保存');
assert.deepEqual(dongle.log, ['answer set kickstart-oemdrv hostname=web|01']);
assert.match(page(), /没有保存「Host name」：.*character not allowed at byte 3/);
assert.ok(!page().includes('web 01') && !page().includes('web|01'));
inputOf('hostname').value = 'web-01';
dongle.log = [];
await clickIn('hostname', '保存');
assert.deepEqual(dongle.log, ['answer set kickstart-oemdrv hostname=web-01', 'answer show kickstart-oemdrv']);
assert.equal(dongle.answerValues['kickstart-oemdrv'].hostname, 'web-01');
assert.match(varRow('hostname').textContent, /已设为：web-01/);
assert.match(page(), /已保存「Host name」/);
// A required variable without a value: the dongle refuses to present the set and names it.
dongle.log = [];
await click('呈现这个应答盘');
assert.equal(dongle.log[0], 'answer on kickstart-oemdrv');
assert.match(page(), /没有改：kickstart-oemdrv: variable root_password has no value/);
assert.equal(dongle.answer.shown, '');
console.log('PASS answer card: list on open, a refused set keeps present disabled, summary before present, values checked by the dongle');

// The secret: stored, then shown only as "set"; it is in no text, no attribute, no log, and its input is empty.
const SECRET = 'hunter2-test';
const pw = inputOf('root_password');
pw.value = SECRET;
const logged = [], consoleWas = {};
for (const k of ['log', 'info', 'warn', 'error', 'debug']) { consoleWas[k] = console[k]; console[k] = (...a) => logged.push(a.join(' ')); }
dongle.log = [];
const sentBefore = tx.sent.length;
await clickIn('root_password', '保存');
Object.assign(console, consoleWas);
// The dongle's replies: the secret is in no line, the #done line included, and answer set still completes
// (the loader matched the cut echo; a missed end line would leave the page waiting for its 60-second timeout).
const replyLines = tx.sent.slice(sentBefore).join('').split('\n');
assert.ok(!replyLines.some(l => l.includes(SECRET)), 'the secret came back in a reply line');
assert.ok(replyLines.includes('#done answer set kickstart-oemdrv root_password=*'), replyLines.join(' | '));
assert.equal(doneEcho('answer set kickstart-oemdrv'), 'answer set *');
assert.equal(doneEcho('answer set s k=a=b'), 'answer set s k=*');
assert.equal(doneEcho('answer show s'), 'answer show s');
assert.deepEqual(dongle.log, ['answer set kickstart-oemdrv root_password=' + SECRET, 'answer show kickstart-oemdrv']);
assert.equal(dongle.answerValues['kickstart-oemdrv'].root_password, SECRET);
assert.equal(pw.value, '', 'the input that held the secret is emptied');
assert.equal(inputOf('root_password').value, '');
assert.match(varRow('root_password').textContent, /已设置（不显示）/);
assert.match(page(), /已保存「Root password」/);
const holdsSecret = () => page().includes(SECRET) ||
  document.body.all().some(e => Object.values(e).some(v => typeof v === 'string' && v.includes(SECRET)));
assert.ok(!holdsSecret(), 'the secret is in the page');
assert.ok(!logged.some(l => l.includes(SECRET)), 'the secret was logged');
await poll();
assert.ok(!holdsSecret());
console.log('PASS answer secret: stored, in no reply line (#done echoes k=*), shown only as set, in no text, attribute or log, input emptied');

// Encoding: a space, '%', '|' and UTF-8 reach the dongle as answer_text_decode reads them, and come back intact.
assert.equal(new TextDecoder().decode(answerDecode('a%7cb|%25%E5%AE%9E')), 'a|b %实');
assert.equal(answerDecode('%00'), null); assert.equal(answerDecode('%4'), null);
const fancy = 'zfs 100% 实验|x';
inputOf('fs').value = fancy;
dongle.log = [];
await clickIn('fs', '保存');
assert.equal(dongle.log[0], 'answer set kickstart-oemdrv fs=zfs|100%25|%E5%AE%9E%E9%AA%8C%7Cx');
assert.equal(dongle.answerValues['kickstart-oemdrv'].fs, fancy);
assert.ok(page().includes('已设为：' + fancy), page());
assert.equal(inputOf('fs').value, fancy);
const showAsIs = dongle.answerShow;  // escapes in replies are read in either case
dongle.answerShow = function (id) { return showAsIs.call(this, id).map(l => l.replace(/%[0-9A-F]{2}/g, m => m.toLowerCase())); };
await click('kickstart-oemdrv');
dongle.answerShow = showAsIs;
assert.ok(page().includes('已设为：' + fancy) && page().includes('会被擦除：' + ks.destructive));
// A value too long for one command line is refused on the page with the limit; the longest that fits is sent.
inputOf('notes').value = '%'.repeat(60);
dongle.log = [];
await clickIn('notes', '保存');
assert.deepEqual(dongle.log, []);
assert.match(page(), /「Notes」编码后 180 字节，一行命令里最多放 119 字节/);
inputOf('notes').value = '%'.repeat(39) + 'ab';
await clickIn('notes', '保存');
assert.equal(dongle.log[0].length, 153);
assert.equal(dongle.answerValues['kickstart-oemdrv'].notes, '%'.repeat(39) + 'ab');
dongle.log = [];
await clickIn('notes', '恢复默认值');  // an empty value: the default applies again
assert.equal(dongle.log[0], 'answer set kickstart-oemdrv notes=');
assert.ok(!('notes' in dongle.answerValues['kickstart-oemdrv']));
assert.match(varRow('notes').textContent, /默认值：none/);
console.log('PASS answer encoding: | %25 %7C %XX on the line, decoded back either case, line limit shown, empty restores the default');

// Present while the computer holds its disks: it waits, says so, and is applied by itself after the eject.
dongle.ejected = false;
dongle.log = [];
await click('呈现这个应答盘');
assert.equal(dongle.log[0], 'answer on kickstart-oemdrv');
assert.ok(dongle.answer.pending && !dongle.answer.shown);
assert.match(page(), /kickstart-oemdrv: shown after the computer ejects its disks（电脑推出它的盘以后自动生效）/);
assert.match(page(), /等电脑推出它的盘以后自动生效。/);
assert.match(page(), /现在没有应答盘。/);
dongle.ejected = true;  // ejected on the computer
await poll();
assert.equal(dongle.answer.shown, 'kickstart-oemdrv');
assert.match(page(), /电脑现在能看到应答盘：kickstart-oemdrv（LUN 1）/);  // answer disk first, the tools disk after it
assert.match(page(), /下次开机：kickstart-oemdrv/);
assert.doesNotMatch(page(), /等电脑推出它的盘以后自动生效。/);
assert.match(find('kickstart-oemdrv').textContent, /正在呈现/);
dongle.tools.on = false; dongle.tools.shown = false;  // tools disk hidden: the answer disk stays LUN 1
await poll();
assert.match(page(), /电脑现在能看到应答盘：kickstart-oemdrv（LUN 1）/);
dongle.tools.on = true; dongle.tools.shown = true;
// Off, and present again with nothing held: both at once.
dongle.ejected = true;
dongle.log = [];
await click('移除应答盘');
assert.equal(dongle.log[0], 'answer off');
assert.match(page(), /应答盘已移除/);
assert.match(page(), /现在没有应答盘。/);
assert.match(page(), /下次开机：没有应答盘/);
dongle.ejected = true;
await click('呈现这个应答盘');
assert.match(page(), /应答盘已出现：kickstart-oemdrv（LUN 1）/);
// When both tools disk and answer disk are shown, a held-mount refusal mentions both.
dongle.ejected = false;
await click('Locked disk'); await click('挂载');
assert.match(page(), /工具盘和应答盘也要一起推出/);
await click('取消');
await poll();
await click('收起应答集');
assert.ok(!document.body.all().some(e => e.own === 'kickstart-oemdrv'));
await poll();
console.log('PASS answer present/off: waits for the eject and applies by itself, LUN 1 with or without the tools disk, polling only profile+status');

// ---- a number variable (examples/answers/windows-autounattend: disk_id) ----
// A number input with its bounds. A value the page can see is wrong is refused there with its reason and nothing is
// sent; a value that gets through is checked by the dongle, which gives the same reason; a valid value is sent as a
// plain number.
await click('选择应答集');
await click('windows-autounattend');
const disk = inputOf('disk_id');
assert.equal(disk.type, 'text');
assert.equal(disk.inputMode, 'numeric');
assert.equal(disk.pattern, '[0-9]*');
assert.match(varRow('disk_id').textContent, /允许的值：0 到 99 之间的整数/);
assert.match(varRow('disk_id').textContent, /未设置 · 必填/);
const DISK = '「Disk to wipe: DiskID (0 = first disk)」';
dongle.log = [];
for (const [value, why] of [['100', '大于最大值 99。'], ['1234567890', '大于最大值 99。'], ['07', '不是整数：'],
  ['-1', '不是整数：'], ['1.5', '不是整数：'], ['1e1', '不是整数：'], ['', '是空的，没有保存。']]) {
  disk.value = value;
  await clickIn('disk_id', '保存');
  assert.ok(page().includes(DISK + why), JSON.stringify(value) + ': ' + page());
}
assert.deepEqual(dongle.log, []);  // refused on the page: nothing was sent
assert.equal(disk.value, '');  // the input keeps what was typed (here: emptied by the last case)
assert.deepEqual(dongle.handle('answer set windows-autounattend disk_id=100'),
  ['answer set ESP_ERR_INVALID_ARG', 'answer detail=disk_id: above 99']);
assert.deepEqual(dongle.handle('answer set windows-autounattend disk_id=07'),
  ['answer set ESP_ERR_INVALID_ARG', 'answer detail=disk_id: not a whole number']);
assert.equal(dongle.answerValues['windows-autounattend'], undefined);  // nothing stored by refused values
// Valid values: 0 and 99 are the bounds; each goes out as a plain number and is shown back.
for (const value of ['0', '99']) {
  inputOf('disk_id').value = value;
  dongle.log = [];
  await clickIn('disk_id', '保存');
  assert.deepEqual(dongle.log, ['answer set windows-autounattend disk_id=' + value, 'answer show windows-autounattend']);
  assert.equal(dongle.answerValues['windows-autounattend'].disk_id, value);
  assert.ok(varRow('disk_id').textContent.includes('已设为：' + value));
}
assert.ok(page().includes('已保存' + DISK));
assert.doesNotMatch(varRow('disk_id').textContent, /必填/);
// Clearing removes the value, so the variable is required again.
dongle.log = [];
await clickIn('disk_id', '清除');
assert.deepEqual(dongle.log, ['answer set windows-autounattend disk_id=', 'answer show windows-autounattend']);
assert.equal(dongle.answerValues['windows-autounattend'].disk_id, undefined);
assert.match(varRow('disk_id').textContent, /未设置 · 必填/);
inputOf('disk_id').value = '1';
dongle.log = [];
await clickIn('disk_id', '保存');
assert.equal(dongle.log[0], 'answer set windows-autounattend disk_id=1');  // the value the page sends
assert.equal(dongle.answerValues['windows-autounattend'].disk_id, '1');
// The lower bound of a number with a default: logon_count is 1..9 and defaults to 1.
assert.match(varRow('logon_count').textContent, /默认值：1/);
assert.match(varRow('logon_count').textContent, /允许的值：1 到 9 之间的整数/);
const logon = inputOf('logon_count');
assert.equal(logon.type, 'text');
assert.equal(logon.inputMode, 'numeric');
logon.value = '0';
dongle.log = [];
await clickIn('logon_count', '保存');
assert.deepEqual(dongle.log, []);
assert.ok(page().includes('「Automatic logons」小于最小值 1。'), page());
assert.deepEqual(dongle.handle('answer set windows-autounattend logon_count=0'),
  ['answer set ESP_ERR_INVALID_ARG', 'answer detail=logon_count: below 1']);
// What the dongle shows of the set: numeric bounds on the kind line, no chars line, digits for default and value.
const shown = dongle.answerShow('windows-autounattend');
assert.ok(shown.includes('answer var=disk_id kind=number required=1 set=1 min=0 max=99'));
assert.ok(shown.includes('answer var=disk_id value=1'));
assert.ok(shown.includes('answer var=logon_count kind=number required=0 set=0 min=1 max=9'));
assert.ok(shown.includes('answer var=logon_count default=1'));
assert.ok(!shown.some(l => /^answer var=(disk_id|logon_count) chars=/.test(l)));
await poll();  // polling with a number card open: still only profile and status
await click('收起应答集');
console.log('PASS answer number: a number input with its bounds; out-of-range or non-canonical values refused on the page with ' +
  'the reason and not sent; the dongle refuses the same; valid values sent as plain numbers; clearing makes it required');

// ---- the keyboard card (phone): scripts, the emergency stop, live input ----
const kids = () => document.body.children[0].children;  // the page's cards, in order
const stopAt = kids().findIndex(e => e.className === 'stop'), nowAt = kids().findIndex(e => e.textContent.includes('电脑现在看到的'));
assert.ok(stopAt >= 0 && stopAt < nowAt, 'the stop comes before every card');
assert.ok(!find('急停').disabled);
assert.match(page(), /键盘和鼠标（dongle 向它插着的电脑键入）/);
assert.match(page(), /现在：空闲/);
assert.doesNotMatch(page(), /上次/);  // result=none: nothing ended yet
await poll();  // the closed card reads nothing
dongle.log = [];
await click('选择脚本');
assert.deepEqual(dongle.log, ['scripts']);
assert.match(page(), /共 17 个脚本 · 第 1 页/);
assert.match(page(), /1 个文件名不合规，没有列出/);
find('bad-word.ds'); find('s12.ds');
assert.ok(!document.body.all().some(e => e.own === 's13.ds'));
await poll();  // an open list is not read again by polling
dongle.log = [];
await click('下一页脚本');
assert.deepEqual(dongle.log, ['scripts after=s12.ds']);
find('s13.ds');
await click('上一页脚本');
assert.ok(!document.body.all().some(e => e.own === '运行「hello.ds」'), 'nothing runs before a script is selected');
// Dry-run next to each script: runs `hid dry <name.ds>` and displays reports/ms/hash or refusal line/detail.
const dryButtonFor = name => {
  const row = document.body.all().find(e => e.className === 'srow' && e.children[0].own === name);
  assert.ok(row, 'script row for ' + name);
  return row.children[1];
};
dongle.log = [];
dryButtonFor('hello.ds').onclick(); await settle();
assert.deepEqual(dongle.log, ['hid dry hello.ds']);
assert.match(page(), /预演校验（hello\.ds）：通过 · 14 条报告 · 420 ms · hash 1a2b3c4d/);
dongle.log = [];
dryButtonFor('bad-word.ds').onclick(); await settle();
assert.deepEqual(dongle.log, ['hid dry bad-word.ds']);
assert.match(page(), /预演校验（bad-word\.ds）：未通过 · 脚本被拒绝 · 第 3 行：unknown word/);
await click('hello.ds');
dongle.log = [];
await click('运行「hello.ds」');
assert.deepEqual(dongle.log, ['hid run hello.ds']);
assert.equal(dongle.hid.state, 'running');
assert.match(page(), /正在运行 hello.ds/);
assert.match(page(), /现在：正在运行脚本：hello.ds/);
await click('运行「hello.ds」');  // one activation at a time
assert.match(page(), /没有运行：HID output is running/);
// The stop, while a card read is in progress too: never disabled by another action.
const release = async () => { while (held.length) { held.shift()(); await settle(); } };  // replies, one at a time
held = [];
find('刷新脚本').onclick(); await settle();
assert.ok(find('刷新脚本').disabled && !find('急停').disabled, 'the stop stays usable while an action runs');
find('急停').onclick(); await settle();
await release();
held = null;
assert.equal(dongle.log.slice(-2).join(','), 'scripts,hid stop');
assert.equal(dongle.hid.state, 'idle');
assert.equal(dongle.hid.result, 'command');
assert.match(page(), /已急停/);
assert.match(page(), /现在：空闲/);
assert.match(page(), /上次（hello.ds）：急停了/);
// A script the dongle's compiler refuses: the line and the reason; nothing runs.
await click('bad-word.ds');
await click('运行「bad-word.ds」');
assert.equal(dongle.hid.state, 'idle');
assert.match(page(), /没有运行：脚本被拒绝 · 第 3 行：unknown word/);
assert.match(page(), /上次（bad-word.ds）：脚本被拒绝/);
// A phone that is not bonded: refused by the dongle, said on the page.
dongle.bonded = false;
await click('hello.ds');
await click('运行「hello.ds」');
assert.match(page(), /没有运行：only from a paired phone or the USB console/);
dongle.bonded = true;
await click('收起脚本');
await poll();
console.log('PASS keyboard card: stop on top and usable during another action, scripts listed on open and paged, run, ' +
  'one at a time, stop, a refused script names its line, an unpaired phone is refused, polling only profile+status');

// Typed text: encoded as an answer value, in lines of at most 153 bytes; it is in no reply, note, attribute or log, and
// the box is emptied. The page's printable range is td_hid's character table.
assert.deepEqual([...HID_ASCII].sort(), Array.from({ length: 0x5F }, (_, i) => String.fromCharCode(0x20 + i)).sort(),
  'td_hid types exactly printable ASCII, the range the page allows');
const box = () => document.body.all().find(e => e.tagName === 'input' && e.placeholder === '要键入的文字（英文）');
const typed = () => dongle.typed.filter(t => t[0] === 'text').map(t => t[1]).join('');
// The card's own result line, its last element on the phone.
const kbLine = () => { const c = kids().find(e => e.textContent.includes('键盘和鼠标（')); return c.children[c.children.length - 1]; };
const TYPED = 'pw 100%|x Secret';
box().value = TYPED;
const logged2 = [], consoleWas2 = {};
for (const k of ['log', 'info', 'warn', 'error', 'debug']) { consoleWas2[k] = console[k]; console[k] = (...a) => logged2.push(a.join(' ')); }
dongle.log = []; dongle.typed = [];
const sentBefore2 = tx.sent.length;
await click('键入');
Object.assign(console, consoleWas2);
assert.deepEqual(dongle.log, ['hid type pw|100%25%7Cx|Secret']);
assert.equal(typed(), TYPED);
assert.equal(box().value, '', 'the box is emptied once sent');
assert.match(kbLine().textContent, /已键入 16 个字符/);
const replies2 = tx.sent.slice(sentBefore2).join('').split('\n');
assert.ok(replies2.includes('#done hid type *'), replies2.join(' | '));
for (const s of [TYPED, 'pw|100%25%7Cx|Secret', 'Secret']) {
  assert.ok(!replies2.some(l => l.includes(s)), 'typed text in a reply line');
  assert.ok(!page().includes(s) && !document.body.all().some(e => Object.values(e).some(v => typeof v === 'string' && v.includes(s))),
    'typed text in the page');
  assert.ok(!logged2.some(l => l.includes(s)), 'typed text logged');
}
// Lines: 144 bytes after "hid type " fit one 153-byte line; an escape is never split; the whole text arrives.
for (const [text, lens] of [['a'.repeat(144), [153]], ['a'.repeat(145), [153, 10]], ['%'.repeat(48), [153]],
  ['%'.repeat(49), [153, 12]], ['a' + '%'.repeat(48), [151, 12]], [' |'.repeat(50), [153, 65]]]) {
  box().value = text;
  dongle.log = []; dongle.typed = [];
  await click('键入');
  assert.ok(dongle.log.every(l => l.startsWith('hid type ') && answerDecode(l.slice(9))), dongle.log.join(','));
  assert.deepEqual(dongle.log.map(l => l.length), lens, JSON.stringify(text));
  assert.ok(dongle.log.every(l => l.length <= 153));
  assert.equal(typed(), text);
}
// Not typable (td_hid types printable ASCII only): refused before anything is sent; the reason never repeats the text.
for (const text of ['café', 'a\nb', 'a\tb']) {
  box().value = text;
  dongle.log = [];
  await click('键入');
  assert.deepEqual(dongle.log, []);
  assert.match(kbLine().textContent, /只能键入美式键盘能打出的英文字符/);
  assert.ok(!page().includes(text));
}
box().value = '';
// The common keys: each one `hid key <names>`, every name from td_hid's key table; Ctrl-Alt-Del in one command.
const keyRow = document.body.all().find(e => e.className === 'row keys');
dongle.log = []; dongle.typed = [];
for (const b of keyRow.children) { b.onclick(); await settle(); }
assert.ok(dongle.log.length >= 10 && dongle.log.every(l => /^hid key [A-Z0-9 ]+$/.test(l)), dongle.log.join(','));
for (const l of dongle.log) for (const w of l.slice(8).split(' ')) assert.ok(HID_NAMES.has(w), w + ' is not in td_hid_names()');
for (const k of ['ENTER', 'TAB', 'ESC', 'BACKSPACE', 'LEFT', 'UP', 'DOWN', 'RIGHT', 'GUI', 'CTRL ALT DELETE']) {
  assert.ok(dongle.log.includes('hid key ' + k), k);
}
assert.equal(dongle.typed.length, dongle.log.length, 'the dongle took every key');
dongle.log = [];
await click('左键'); await click('中键'); await click('右键');
await click('向上滚'); await click('向下滚');
assert.deepEqual(dongle.log, ['hid click left', 'hid click middle', 'hid click right', 'hid wheel 3', 'hid wheel -3']);
assert.ok(!document.body.all().some(e => e.own === '读取诊断'), 'USB diagnostics card is computer-only');
// A full queue: the same key again a little later, never dropped.
dongle.liveFull = 2; dongle.log = []; dongle.typed = [];
find('Enter').onclick(); await settle();
assert.deepEqual(dongle.log, ['hid key ENTER', 'hid key ENTER', 'hid key ENTER']);
assert.deepEqual(dongle.typed, [['key', 'ENTER']]);
assert.match(kbLine().textContent, /已发送 Enter/);
console.log('PASS live typing: | %25 %7C encoding, 153-byte lines never splitting an escape, text in no reply/page/log and ' +
  'the box emptied, untypable text refused unsent, key names from td_hid, clicks, a full queue retried not dropped');

// The touchpad: one move in flight; the next carries everything dragged meanwhile; a full queue merges it back.
const padEl = document.body.all().find(e => e.className === 'pad');
const ev = (x, y) => ({ pointerId: 7, clientX: x, clientY: y, preventDefault() {} });
const moves = () => dongle.log.filter(l => l.startsWith('hid move '));
dongle.log = []; dongle.typed = []; held = [];
padEl.onpointerdown(ev(100, 100));
padEl.onpointermove(ev(103, 104)); await settle();
assert.deepEqual(moves(), ['hid move 6 8']);  // two counts per pixel
padEl.onpointermove(ev(110, 100)); await settle();
padEl.onpointermove(ev(120, 90)); await settle();
assert.deepEqual(moves(), ['hid move 6 8'], 'one move in flight at a time');
dongle.liveFull = 1;  // the next move finds the dongle's queue full
held.shift()(); await settle();
assert.deepEqual(moves(), ['hid move 6 8', 'hid move 34 -28']);  // the two drags merged into the next move
padEl.onpointermove(ev(125, 90)); await settle();  // dragged while that move waits for its reply
held.shift()(); await settle();  // full: the move is put back and merged with the drag meanwhile
assert.deepEqual(moves(), ['hid move 6 8', 'hid move 34 -28', 'hid move 44 -28']);
padEl.onpointermove(ev(125, 95)); await settle();
await release();
held = null;
padEl.onpointerup(ev(125, 95));
assert.deepEqual(moves(), ['hid move 6 8', 'hid move 34 -28', 'hid move 44 -28', 'hid move 0 10']);
const sum = dongle.typed.filter(t => t[0] === 'move').reduce((s, t) => [s[0] + t[1], s[1] + t[2]], [0, 0]);
assert.deepEqual(sum, [50, -10], 'every pixel dragged arrived once: 2 x (125-100, 95-100)');
console.log('PASS touchpad: one hid move in flight, the next carries the merged delta, a full queue merges it back, nothing lost');

// The stop during typing: lines not yet sent are dropped; the stop goes next.
box().value = 'x'.repeat(400);
dongle.log = []; held = [];
find('键入').onclick(); await settle();
assert.equal(dongle.log.length, 1);
find('急停').onclick(); await settle();
await release();
held = null;
assert.deepEqual(dongle.log.map(l => l.slice(0, 9)), ['hid type ', 'hid stop']);
assert.match(page(), /已急停/);
console.log('PASS stop while typing: the stop goes right after the line in flight, the rest is not typed');

// Bluetooth drops: the page says so, buttons are disabled, reconnect resumes.
linkUp = false; disconnectHandler(); await settle();
assert.match(page(), /连接断开了/);
assert.ok(find('Boot CD').disabled);
await click('重新连接');
assert.doesNotMatch(page(), /连接断开了/);
dongle.log = [];
await intervals[1](); await settle();  // the page's own poller
assert.deepEqual(dongle.log, ['profile', 'status']);  // the job first; polling never re-reads the card
assert.equal(tx.listeners.length, 1, 'reconnect must not duplicate the notification listener');
console.log('PASS disconnect: page shows it, disables actions, reconnects with a single listener');

// ---- the Bluetooth LE HID receiver card on the phone (bt commands over the same link; main/bt_cmd.c) ----
const PASSKEY = '847291';  // the pairing passkey: shown on the dongle's screen only, never in a reply or the page
const btRows = (addr, scan) => document.body.all().filter(e => e.className === 'bt-row' && e.children[1] &&
  e.children[1].textContent.startsWith(addr) && e.children.some(c => c.className === 'row compact') === !scan);
const btRow = (addr, scan = false) => { const r = btRows(addr, scan); assert.equal(r.length, 1, addr + ' row in: ' + page()); return r[0]; };
const rowClick = async (row, label) => {
  const b = row.all().find(e => e.tagName === 'button' && e.own === label);
  assert.ok(b && !b.disabled, label + ' in row ' + row.children[0].own);
  b.onclick(); await settle();
};

// The card, with the receiver state from `status`; the peer list is read only when asked for.
assert.match(page(), /蓝牙键鼠接收器/);
assert.match(page(), /接收器：关闭/);
assert.match(page(), /已绑定 2 台，已连接 1 台（就绪 1 台）/);
dongle.log = [];
await click('管理蓝牙键鼠');
assert.deepEqual(dongle.log, ['bt peers', 'bt']);
assert.match(page(), /已绑定设备（2\/6）/);
assert.match(page(), /计数：解码 12 · 转发 5 · 演练 7 · 拦截键盘 0 · 解析失败 0/);
assert.match(page(), /免码（仅鼠标）/);
await poll();
console.log('PASS bt card (phone): receiver state from status, peers and counters read on request only, poll stays profile+status');

// Scan: 'bt scan' then 'bt found'; the scan's own timer polls 'bt found' until the scan ends, the 3 s poll never does.
dongle.log = [];
await click('扫描蓝牙键鼠');
assert.deepEqual(dongle.log, ['bt scan', 'bt found']);
assert.match(page(), /扫描发现的设备（扫描中…）/);
assert.equal(scanTimers.length, 1, 'one scan poll timer while scanning');
await poll();
assert.ok(await tickScan(), 'the scan timer fired');
assert.deepEqual(dongle.log.slice(-1), ['bt found']);
assert.match(page(), /扫描发现的设备（已结束）/);
assert.match(page(), /Travel Combo/);
assert.equal(scanTimers.length, 0, 'no scan poll after the scan ended');
await poll();
// A hostile device name is text: no element is made from it.
assert.ok(page().includes('<img src=x onerror=1>'));
assert.equal(document.body.all().filter(e => e.tagName === 'img').length, 0, 'an img element was made');
console.log('PASS bt scan (phone): bt scan then bt found, found polled only during the scan, hostile name shown as text');

// Pair the unknown keyboard: the pairing prompt, the passkey nowhere, the peer list after the refresh.
dongle.log = [];
await rowClick(btRow('de:ad:be:ef:00:03', true), '配对并连接');
assert.equal(dongle.log[0], 'bt pair de:ad:be:ef:00:03 rnd');
assert.match(page(), /正在配对：若为蓝牙键盘，请在键盘上输入 dongle 屏幕显示的 6 位数字并按回车/);
assert.ok(!page().includes(PASSKEY) && tx.sent.every(t => !t.includes(PASSKEY)), 'the passkey reached the page or a reply');
dongle.btFinishPair();
await poll();
assert.doesNotMatch(page(), /正在配对/);
await click('刷新列表');
assert.match(btRow('de:ad:be:ef:00:03').textContent, /就绪/);
dongle.bt.peers.find(p => p.addr === 'de:ad:be:ef:00:03').auth = false;  // an unauthenticated keyboard is warned about
await click('刷新列表');
assert.match(page(), /未验码配对：键盘输入会被拦截/);
dongle.bt.peers.find(p => p.addr === 'de:ad:be:ef:00:03').auth = true;
await click('刷新列表');
console.log('PASS bt pair (phone): pairing prompt while pairing, passkey in no page or reply, peer ready after, unauthenticated keyboard warned');

// Two HID slots are full: a connect is refused with the dongle's reason.
dongle.log = [];
await rowClick(btRow('aa:bb:cc:dd:ee:01'), '连接');
assert.equal(dongle.log[0], 'bt connect aa:bb:cc:dd:ee:01');
assert.match(page(), /操作失败：no free HID slot/);
await rowClick(btRow('11:22:33:44:55:02'), '断开');
assert.equal(dongle.bt.peers.find(p => p.addr === '11:22:33:44:55:02').state, 'offline');
await rowClick(btRow('aa:bb:cc:dd:ee:01'), '连接');
assert.equal(dongle.bt.peers.find(p => p.addr === 'aa:bb:cc:dd:ee:01').state, 'ready');
console.log('PASS bt connect/disconnect (phone): a full slot refused with its reason, disconnect frees it, connect then works');

// Receiver: on (the reports open the gate as the receiver), dry (decode only), off; hid stop pauses it.
await click('开启接收器');
assert.equal(dongle.bt.receiver, 'on');
assert.match(page(), /接收器：开启/);
assert.match(page(), /现在：蓝牙接收器转发中/);
await click('演练模式');
assert.equal(dongle.bt.receiver, 'dry');
assert.match(page(), /接收器：演练（只解码不输出）/);
assert.equal(dongle.hid.state, 'idle');
await click('关闭');
assert.equal(dongle.bt.receiver, 'off');
await click('开启接收器');
await click('急停');
assert.equal(dongle.bt.receiver, 'paused');
assert.match(page(), /接收器：已急停暂停/);
assert.ok(find('演练模式').disabled, 'dry is offered while paused');
assert.equal(dongle.handle('bt receiver dry')[0], 'bt receiver dry ESP_ERR_INVALID_STATE detail=receiver is paused; use on or off');
await click('开启接收器');
assert.equal(dongle.bt.receiver, 'on');
console.log('PASS bt receiver (phone): on, dry, off; hid stop pauses; dry refused while paused; on clears the pause');

// Forget: asked first, then 'bt forget', and the row is gone.
await rowClick(btRow('11:22:33:44:55:02'), '忘记');
assert.match(page(), /忘记蓝牙设备「MX Anywhere」？/);
dongle.log = [];
await click('确认忘记');
assert.equal(dongle.log[0], 'bt forget 11:22:33:44:55:02');
assert.equal(btRows('11:22:33:44:55:02', false).length, 0);
assert.match(page(), /已忘记 MX Anywhere/);
assert.ok(tx.sent.every(t => !t.includes(PASSKEY)), 'the passkey reached a reply');

// Older firmware with no bt line: no card, and the rest of the page works.
const savedBt = dongle.bt;
dongle.bt = null;
await poll();
assert.doesNotMatch(page(), /蓝牙键鼠接收器/);
dongle.bt = savedBt;
await poll();
assert.match(page(), /蓝牙键鼠接收器/);
console.log('PASS bt forget and older firmware (phone): forget asks first, a status without the bt line shows no card');

// ---- the TF card's files (fm commands) and reader mode on the phone ----
const fmInput = () => document.body.all().find(e => e.tagName === 'input' && e.placeholder === '名字');
const fileInput = () => document.body.all().find(e => e.tagName === 'input' && e.type === 'file');
const fmRow = label => {
  const r = document.body.all().filter(e => e.className === 'srow' && e.children[0].own === label);
  assert.equal(r.length, 1, label + ' in: ' + page());
  return r[0];
};
const until = async (cond, what) => { for (let i = 0; i < 300 && !cond(); i++) await settle(); assert.ok(cond(), what + ': ' + page()); };
const localSecs = ms => Math.floor(ms / 1000) - new Date(ms).getTimezoneOffset() * 60;
const stamp = ms => { const d = new Date(ms), p = n => String(n).padStart(2, '0'); return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + p(d.getHours()) + p(d.getMinutes()); };
const sha = b => createHash('sha256').update(b).digest('hex');
const fmFile = path => dongle.fmNode(path) && dongle.fmBytes(dongle.fmNode(path));
const pick = async file => { const i = fileInput(); assert.ok(i && !i.disabled, 'file input'); i.files = [file]; i.onchange(); await settle(); };
const FM_REASONS = Object.fromEntries(readFileSync(join(root, 'tests/fm_reasons.tsv'), 'utf8').split('\n')
  .filter(l => l && !l.startsWith('#')).map(l => l.split('\t')));
const pageWhy = new Function('return ' + controlJs.match(/const FM_WHY = (\{[\s\S]*?\n\});/)[1])();
assert.deepEqual(pageWhy, FM_REASONS, 'the page\'s why texts are tests/fm_reasons.tsv (the C table\'s keys)');
assert.match(page(), /TF 卡文件（\/tdongle）/);
await poll();  // the closed card reads nothing
dongle.log = [];
await click('浏览文件');
assert.equal(dongle.log.length, 3, dongle.log.join(','));
const clock = +dongle.log[0].match(/^fm clock (\d+)$/)[1];
assert.ok(Math.abs(clock - localSecs(Date.now())) < 5, 'fm clock sends local seconds');
assert.deepEqual(dongle.log.slice(1), ['fm cd /', 'fm ls']);
for (const label of ['docs/', 'my files/', 'images/', 'notes.txt', '中文 说明.txt']) find(label);
assert.ok(!document.body.all().some(e => e.own === '.hidden'), 'hidden only with all');
assert.match(page(), /另有 1 个隐藏项/);
assert.match(page(), /1 个名字超过 100 字节，这里不能操作它们/);
dongle.log = [];
await click('显示隐藏项');
assert.deepEqual(dongle.log, ['fm ls all']);
find('.hidden');
await click('不显示隐藏项');
await poll();  // an open file card is not polled
console.log('PASS fm browse: fm clock (local seconds) once, cd, ls; hidden entries only on request, long names counted');

dongle.log = [];
await click('docs/');
assert.deepEqual(dongle.log, ['fm cd /docs', 'fm ls']);
find('doc00.txt'); find('doc15.txt'); find('/docs');
assert.ok(!document.body.all().some(e => e.own === 'doc16.txt'));
assert.match(page(), /共 20 项（0 个文件夹） · 第 1 页/);
dongle.log = [];
await click('下一页文件');
assert.deepEqual(dongle.log, ['fm ls after=doc15.txt']);
find('doc19.txt');
await click('上一页文件');
find('doc00.txt');
dongle.log = [];
await click('上一级');
assert.deepEqual(dongle.log, ['fm cd /', 'fm ls']);
dongle.log = [];
await click('my files/');
assert.deepEqual(dongle.log, ['fm cd /my|files', 'fm ls']);
find('/my files');
console.log('PASS fm cd and paging: 16 per page by name cursor, breadcrumb, up, a spaced folder sent with |');

await click('新建文件夹');
dongle.log = [];
for (const [name, why] of [['a:b', 'name'], ['.x', 'hidden'], ['x'.repeat(101), 'long'], ['nul.txt', 'name'], ['b ', 'name']]) {
  fmInput().value = name;
  await click('确定新建');
  assert.ok(page().includes(FM_REASONS[why]), name + ': ' + page());
}
assert.deepEqual(dongle.log, [], 'names the dongle refuses are not sent');
fmInput().value = 'new dir';
await click('确定新建');
assert.deepEqual(dongle.log, ['fm mkdir new|dir', 'fm ls']);
assert.match(page(), /已新建文件夹「new dir」/);
find('new dir/');
await click('新建文件夹');
fmInput().value = 'new dir';
await click('确定新建');
assert.ok(page().includes('没有完成：' + FM_REASONS.exists));
await click('不改了');
console.log('PASS fm mkdir: names checked as td_fm_name_ok before sending, created with |, an existing name refused with its reason');

// Upload: hash, stat, up, put lines from the actual prefix, a link drop mid-way, resume from the dongle's durable size.
const upBytes = Uint8Array.from({ length: 40000 }, (_, i) => (i * 7 + (i >> 8)) & 255);
const upFile = new File([upBytes], 'up load.bin', { lastModified: Date.UTC(2026, 0, 2, 3, 4, 5) });
let puts = 0;
onCmd = cmd => (cmd.startsWith('fm put ') && ++puts === 120 ? 'drop' : null);
dongle.log = []; dongle.fmClocks.length = 0;
await pick(upFile);
await until(() => /已上传「up load.bin」/.test(page()), 'upload done');
onCmd = null;
assert.deepEqual(fmFile('/my files/up load.bin'), upBytes);
const ups = dongle.log.filter(l => l.startsWith('fm up '));
assert.deepEqual(ups, Array(2).fill('fm up up|load.bin 40000 ' + sha(upBytes).slice(0, 8)));
assert.equal(dongle.log[0], 'fm stat up|load.bin');
assert.equal(dongle.fmClocks.length, 1, 'fm clock again on the new link only');
const putLines = dongle.log.filter(l => l.startsWith('fm put '));
assert.ok(putLines.every(l => l.length <= 153) && putLines.slice(0, -1).every(l => l.length >= 150), 'put lines fill 153 bytes');
const offs = putLines.map(l => +l.split(' ')[3]), back = offs.findIndex((o, i) => i && o < offs[i - 1]);
assert.ok(back > 0 && offs[back] % 4096 === 0 && offs[back] < offs[back - 1], 'resumed from a durable 4 KiB step: ' + offs.slice(back - 2, back + 2));
assert.ok(dongle.log.filter(l => l.startsWith('fm commit ')).length >= 2, 'commit hashed in steps');
assert.ok(dongle.log.some(l => l.startsWith('fm commit ') && l.endsWith(' t=' + localSecs(upFile.lastModified))));
assert.equal(dongle.fmNode('/my files/up load.bin').mtime, stamp(upFile.lastModified), 'the file keeps its local mtime');
assert.match(fmRow('up load.bin').textContent, /39 KB/);
console.log('PASS fm upload: SHA-256 id8, put lines of at most 153 bytes, a drop mid-way reconnects and resumes at the ' +
  'durable 4 KiB step, commit in steps with t= local seconds, file byte-exact');

// A transfer has its own state: the stop and the 3 s poll keep working between chunks; other actions wait.
const f2 = new File([upBytes.slice(0, 6000)], 'second.bin', { lastModified: Date.UTC(2026, 1, 3) });
const releaseOne = async () => { held.shift()(); await settle(); };
dongle.log = []; held = [];
await pick(f2);
while (dongle.log.filter(l => l.startsWith('fm put ')).length < 2) await releaseOne();
assert.match(page(), /正在上传「second.bin」/);
assert.ok(!find('急停').disabled && !find('取消传输').disabled, 'the stop and cancel stay usable');
assert.ok(find('刷新文件').disabled && find('Boot CD').disabled && fileInput().disabled, 'other actions wait for the transfer');
find('急停').onclick(); intervals[1](); await settle();
await release(); held = null;
await until(() => /已上传「second.bin」/.test(page()), 'second upload');
const at = name => dongle.log.indexOf(name), lastPut = dongle.log.map(l => l.startsWith('fm put ')).lastIndexOf(true);
assert.ok(at('hid stop') > dongle.log.findIndex(l => l.startsWith('fm put ')) && at('hid stop') < lastPut, dongle.log.join(','));
assert.ok(at('profile') > at('hid stop') && at('status') < lastPut, 'the poll went on between chunks: ' + dongle.log.join(','));
assert.equal(dongle.hid.state, 'idle');
assert.deepEqual(fmFile('/my files/second.bin'), upBytes.slice(0, 6000));
console.log('PASS fm transfer state: hid stop and the profile+status poll go out between put chunks, other actions disabled');

// Download: fm get sized by time, each chunk's CRC-32 checked (a damaged one asked again), a drop resumed at the
// offset reached, then fm sum against the page's own SHA-256; offered as a Blob.
const big = Uint8Array.from({ length: 30000 }, (_, i) => (i * 13 + (i >> 9)) & 255);
dongle.fmAddFile('/my files/big.bin', big);
dongle.fmGetMax = 2500;  // the dongle stops early (its 1 s budget)
await click('刷新文件');
await click('big.bin');
let gets = 0;
onCmd = (cmd, lines) => {
  if (!cmd.startsWith('fm get ')) return null;
  if (++gets === 3) return 'drop';
  if (gets === 5) return lines.map((l, i) => (i === 0 ? 'fm d ' + (l[5] === 'A' ? 'B' : 'A') + l.slice(6) : l));
  return null;
};
dongle.log = [];
await click('下载');
await until(() => /已下载「big.bin」/.test(page()), 'download');
onCmd = null;
dongle.fmGetMax = 16384;
const getOffs = dongle.log.filter(l => l.startsWith('fm get ')).map(l => l.split(' ').slice(3).map(Number));
assert.ok(getOffs.every(([, len]) => len >= 1 && len <= 16384));
assert.equal(getOffs[3][0], getOffs[2][0], 'the dropped chunk asked again');
assert.equal(getOffs[5][0], getOffs[4][0], 'the damaged chunk asked again');
assert.ok(dongle.log.some(l => l === 'fm sum big.bin'));
const save = document.body.all().find(e => e.tagName === 'a' && e.className === 'save');
assert.equal(save.download, 'big.bin');
assert.deepEqual(new Uint8Array(await resolveObjectURL(save.href).arrayBuffer()), big);
console.log('PASS fm download: adaptive fm get, CRC-32 per chunk (damaged chunk re-asked), drop resumed at the offset, ' +
  'fm sum equals the page SHA-256, Blob byte-exact');

await click('big.bin');
await click('校验');
await until(() => page().includes('「big.bin」的 SHA-256：' + sha(big)), 'sum');
await click('big.bin');
await click('改名');
assert.equal(fmInput().value, 'big.bin');
fmInput().value = 'big 2.bin';
dongle.log = [];
await click('确定改名');
assert.deepEqual(dongle.log, ['fm mv big.bin big|2.bin', 'fm ls']);
await click('big 2.bin');
await click('删除');
assert.match(page(), /删除「big 2.bin」？/);
assert.equal(dongle.fmNode('/my files/big 2.bin').size, 30000, 'nothing removed before the confirmation');
dongle.log = [];
await click('确认删除');
assert.deepEqual(dongle.log, ['fm rm big|2.bin', 'fm ls']);
assert.equal(dongle.fmNode('/my files/big 2.bin'), null);
assert.match(page(), /已删除「big 2.bin」/);
console.log('PASS fm checksum, rename and delete: SHA-256 from the dongle, rename with |, delete only after the confirmation');

// What the dongle protects, said in words: the mounted image, the power-on image (a warning), the presented answer set,
// its own folders, a folder that holds hidden entries.
dongle.bootNext = 'pg00.img';
await poll();
await click('tdongle');
await click('images/');
await click('pg00.img');
assert.match(page(), /这是开机时出现的镜像/);
await click('删除');
assert.match(page(), /删除「pg00.img」？[\s\S]*这是开机时出现的镜像/);
await click('取消');
assert.match(fmRow('boot.iso').textContent, /正在挂载/);
await click('boot.iso'); await click('删除'); await click('确认删除');
assert.ok(page().includes('没有完成：' + FM_REASONS.mounted));
await click('tdongle');
await rowClick(fmRow('images/'), '…');
await click('删除'); await click('确认删除');
assert.ok(page().includes('没有完成：' + FM_REASONS['firmware-dir']));
await rowClick(fmRow('onlyhidden/'), '…');
await click('删除'); await click('确认删除');
assert.ok(page().includes('没有完成：' + FM_REASONS['not-empty'] + '（里面有 1 个隐藏项）'), page());
assert.equal(dongle.answer.shown, 'kickstart-oemdrv');
await click('answers/');
await rowClick(fmRow('kickstart-oemdrv/'), '…');
assert.match(page(), /这是正在呈现的应答集/);
await click('删除'); await click('确认删除');
assert.ok(page().includes('没有完成：' + FM_REASONS.answer));
console.log('PASS fm locks: mounted image, power-on image warning, firmware folders, hidden entries, the presented answer set');

// An upload cancelled half-way stays on the card: listed as an upload of its name; resumed with the same file only
// (a different file is refused before anything is sent), or discarded.
await click('tdongle');
await click('my files/');
const part = Uint8Array.from({ length: 20000 }, (_, i) => (i * 3 + 1) & 255);
const partFile = new File([part], 'part.bin', { lastModified: Date.UTC(2026, 2, 4) });
dongle.log = []; held = [];
await pick(partFile);
while (dongle.log.filter(l => l.startsWith('fm put ')).length < 50) await releaseOne();
await click('取消传输');
await release(); held = null;
await until(() => /已取消：已传的部分留在卡上/.test(page()), 'cancel');
assert.equal(dongle.log[dongle.log.length - 2], 'fm close');
assert.match(fmRow('part.bin（没传完）').textContent, /没传完的上传 · 已传 \d/);
await click('part.bin（没传完）');
await click('继续上传');
dongle.log = [];
await pick(new File([part.slice(1)], 'other.bin'));
await until(() => /选的不是原来那个文件/.test(page()), 'wrong file');
assert.deepEqual(dongle.log, ['fm ls'], 'nothing sent for a different file (the list is read again)');
await click('part.bin（没传完）');
await click('继续上传');
await pick(new File([part], 'renamed-on-disk.bin', { lastModified: Date.UTC(2026, 2, 4) }));
await until(() => /已上传「part.bin」/.test(page()), 'resumed upload');
assert.match(dongle.log.find(l => l.startsWith('fm up ')), /^fm up part\.bin 20000 [0-9a-f]{8}$/);
assert.ok(+dongle.log.find(l => l.startsWith('fm put ')).split(' ')[3] >= 4096, 'resumed from the temp file');
assert.deepEqual(fmFile('/my files/part.bin'), part);
// Replacing an existing file asks first; the dongle replaces it only after the commit.
dongle.log = [];
await pick(new File([part.slice(0, 500)], 'part.bin'));
await until(() => /覆盖「part.bin」？/.test(page()), 'overwrite question');
await click('取消');
await until(() => !document.body.all().some(e => e.own === '取消传输'), 'declined');
assert.deepEqual(fmFile('/my files/part.bin'), part);
assert.ok(!dongle.log.some(l => l.startsWith('fm up ')));
await pick(new File([part.slice(0, 500)], 'part.bin'));
await until(() => /覆盖「part.bin」？/.test(page()), 'overwrite question');
await click('确认覆盖');
await until(() => /已上传「part.bin」/.test(page()), 'replaced');
assert.ok(dongle.log.some(l => /^fm up part\.bin 500 [0-9a-f]{8} replace$/.test(l)));
assert.deepEqual(fmFile('/my files/part.bin'), part.slice(0, 500));
// Discard: fm abort.
dongle.log = []; held = [];
await pick(new File([part], 'gone.bin'));
while (dongle.log.filter(l => l.startsWith('fm put ')).length < 45) await releaseOne();
await click('取消传输');
await release(); held = null;
await until(() => /已取消/.test(page()), 'cancel 2');
await click('gone.bin（没传完）');
dongle.log = [];
await click('放弃上传');
assert.deepEqual(dongle.log, ['fm abort gone.bin', 'fm ls']);
assert.ok(!document.body.all().some(e => e.own === 'gone.bin（没传完）'));
console.log('PASS fm uploads left half-way: listed, resumed only with the same file from the durable size, replace asked first, discarded');

// Reader mode: refused to a phone that has not paired (so are fm writes; reading still works), refused while the
// computer holds a disk (eject asked), entered with the confirmation, cards disabled, left by the computer's eject.
dongle.bonded = false;
dongle.log = [];
await click('只读进入');
assert.deepEqual(dongle.log.slice(0, 1), ['reader ro']);
assert.match(page(), /没有切换：only from a paired phone or the USB console/);
assert.equal(dongle.reader, 'off');
await click('新建文件夹');
fmInput().value = 'x';
await click('确定新建');
assert.match(page(), /没有完成：only from a paired phone or the USB console/);
find('part.bin');  // the listing (a LINK command) still works
dongle.bonded = true;
dongle.ejected = false;
await click('只读进入');
assert.match(page(), /电脑还在使用当前的盘/);
assert.match(page(), /工具盘和应答盘也要一起推出/);  // reader mode re-enumerates USB: every disk is asked for
await click('取消');
dongle.ejected = true;
await click('读写进入');
assert.match(page(), /让电脑读写整张 TF 卡？[\s\S]*电脑可以读写甚至格式化整张卡/);
dongle.log = [];
await click('确认进入（读写）');
assert.equal(dongle.log[0], 'reader on');
assert.equal(dongle.reader, 'rw');
assert.match(page(), /已进入读卡器模式（读写）/);
assert.match(page(), /TF 读卡器（整张卡）/);
assert.match(page(), /TF 卡上的镜像读卡器模式中/);
assert.match(page(), /TF 卡文件读卡器模式中/);
assert.match(page(), /脚本：读卡器模式中/);
assert.ok(!document.body.all().some(e => e.own === 'Boot CD' || e.own === '选择应答集' || e.own === '浏览文件'));
await poll();
dongle.readerEject();  // the computer ejected the card: the dongle leaves reader mode by itself
dongle.log = [];
await intervals[1](); await settle();
assert.deepEqual(dongle.log, ['profile', 'status', 'images']);  // the lists are read again after reader mode
assert.equal(dongle.reader, 'off');
assert.match(page(), /电脑推出了读卡器：已退出读卡器模式/);
find('Boot CD'); find('浏览文件');
dongle.ejected = true;
await click('只读进入');
assert.equal(dongle.reader, 'ro');
await click('退出读卡器模式');  // the computer holds the card reader: refused, eject asked
assert.equal(dongle.reader, 'ro');
assert.match(page(), /电脑还在使用当前的盘/);
await click('取消');
dongle.host = false;  // only powered: leaving needs no eject
await click('退出读卡器模式');
assert.equal(dongle.reader, 'off');
assert.match(page(), /已退出读卡器模式/);
dongle.host = true;
console.log('PASS reader mode (phone): unpaired refused (fm writes too), held disk asks for an eject, rw confirmed, ' +
  'cards disabled, the computer\'s eject leaves it and the lists are read again, ro, leave refused while held');

// A medium change: the drive takes another disc, the card image disk another image, and USB does not re-enumerate:
// the computer keeps the answer disk and the tools disk, so only LUN 0 must be ejected (a disc: its tray opens with it).
// Any other switch re-enumerates USB and needs every disk ejected, and the page names them.
{
  let switches = 0;
  const switchUsb = dongle.switchUsb;
  dongle.switchUsb = function () { switches++; return switchUsb.call(this); };
  dongle.ejected = false;  // the computer mounted every disk again
  assert.equal(dongle.active, 'boot.iso');
  assert.ok(dongle.answer.shown && dongle.tools.shown);
  // An .iso into the drive with only the disc ejected: the tray change, nothing else asked for.
  dongle.hostEject(false);
  await intervals[1](); await settle();  // the first poll after reader mode also reads the image list again
  assert.match(page(), /托盘开着：可以直接换盘/);
  await click('Debian 13 CD 1 <b>x</b>');
  assert.match(page(), /放进开着的托盘：直接换盘/);
  assert.doesNotMatch(page(), /挂载前要先在电脑上推出/);
  await click('挂载');
  assert.equal(dongle.active, 'debian 13 cd1.iso');
  assert.equal(dongle.detail, 'debian 13 cd1.iso: mounted cd-rom ro, disc changed in the tray');
  assert.match(page(), /已挂载 Debian 13 CD 1/);
  assert.doesNotMatch(page(), /电脑还在使用|也要一起推出/);
  // A disc to a disk image re-enumerates USB: with only the disc ejected, every disk is asked for by name.
  dongle.hostEject(false);
  await click('Locked disk'); await click('挂载');
  assert.equal(dongle.active, 'debian 13 cd1.iso');
  assert.equal(dongle.detail, 'host has the disk mounted: eject every disk of the dongle on the computer first');
  assert.match(page(), /电脑还在使用当前的盘[\s\S]*工具盘和应答盘也要一起推出/);
  assert.doesNotMatch(page(), /可以留着/);
  assert.equal(switches, 0);
  dongle.hostEject(true);
  await click('已推出，再试一次');
  assert.equal(dongle.active, 'locked.img');
  assert.equal(switches, 1);
  // Image to image while the computer holds the image disk: only it is asked for, the other disks may stay.
  await click('pg00'); await click('挂载');
  assert.equal(dongle.active, 'locked.img');
  assert.equal(dongle.detail, 'host has the disk mounted: eject it on the computer first');
  assert.match(page(), /电脑还在使用当前的盘[\s\S]*只推出这一个盘，工具盘和应答盘可以留着/);
  assert.doesNotMatch(page(), /也要一起推出/);
  dongle.hostEject(false);
  await click('已推出，再试一次');
  assert.equal(dongle.active, 'pg00.img');
  assert.equal(dongle.detail, 'pg00.img: mounted disk ro, medium changed');
  assert.match(page(), /已挂载 pg00/);
  // Ejected alone, the image disk says so and takes the next image without asking for anything else.
  dongle.hostEject(false);
  await poll();
  assert.match(page(), /电脑推出了这个盘：可以直接换另一个磁盘镜像/);
  await click('Locked disk');
  assert.match(page(), /作为 U 盘出现：直接换盘，USB 不用重新连接/);
  assert.doesNotMatch(page(), /挂载前要先在电脑上推出/);
  await click('挂载');
  assert.equal(dongle.active, 'locked.img');
  assert.equal(dongle.detail, 'locked.img: mounted disk ro, medium changed');
  assert.equal(switches, 1, 'a medium change never re-enumerates USB');
  assert.ok(dongle.answer.shown && dongle.tools.shown && !dongle.othersEjected, 'the other disks stay mounted');
  dongle.switchUsb = switchUsb;
}
console.log('PASS medium change (phone): a disc into the open tray and an image into the ejected image disk need only ' +
  'LUN 0 ejected and keep the other disks; a switch that re-enumerates asks for every disk by name');

console.log('All web page tests passed (loader + control page; no Bluetooth)');
