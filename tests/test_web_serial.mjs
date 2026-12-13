// The computer page against a simulated dongle over a fake Web Serial port: web/control.html opens the port and
// runs web/control.js (the same page the phone gets over Bluetooth). Unlike Bluetooth, a mount or umount
// re-enumerates USB and takes the serial port with it; the page must reconnect by itself and find the port
// again. Host only: node >= 18, no packages, no USB.
import assert from 'node:assert/strict';
import { resolveObjectURL } from 'node:buffer';
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { El, installDom, makeDongle } from './web_sim.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const controlHtml = readFileSync(join(root, 'web/control.html'), 'utf8');
const controlJs = readFileSync(join(root, 'web/control.js'), 'utf8');
for (const src of [controlHtml, controlJs]) {
  assert.ok(!/innerHTML|outerHTML|insertAdjacentHTML|document\.write/.test(src), 'card text must never become HTML');
}
assert.ok(controlHtml.includes('0x303A'), 'the serial picker filters by the dongle vendor id');

// ---- minimal DOM; a <script src="control.js"> runs the control page with the global td the loader set ----
globalThis.window = globalThis;
const { ids, intervals, scanTimers, tickScan, page, settle, find, click } = installDom();
// The buttons usable now, but the emergency stop: it is never disabled by another action, only by a dropped link.
const enabled = () => document.body.all().filter(e => e.tagName === 'button' && !e.disabled && e.own !== '急停').map(e => e.own);
const baseCreate = document.createElement;
document.createElement = tag => {
  const e = baseCreate(tag);
  if (tag === 'script') {
    e.onerror = null;
    Object.defineProperty(e, 'src', { configurable: true, set(v) {
      if (v === 'control.js') setTimeout(() => { try { new Function('td', controlJs)(window.td); } catch (err) { if (e.onerror) e.onerror(err); } }, 0);
    } });
  }
  return e;
};
const dongle = makeDongle(null, 'usb');  // the computer page never asks for `page`; it is the page
const everySent = [];  // every command the computer page sent, from the first to the last
const handle = dongle.handle.bind(dongle);
dongle.handle = cmd => { everySent.push(cmd); return handle(cmd); };

// ---- fake Web Serial. open() makes fresh streams; re-enumeration makes the port vanish, then come back as a
// new object (a real browser hands out a new SerialPort after the device re-attaches). ----
let rxController = null, opens = 0, closes = 0, goneFor = 0, dropNow = false;
const duringDrop = [];  // the page while the port is away during a switch
const sent = [];  // every reply text the dongle sent
function toHost(text) {  // the reply arrives as many 7-byte reads, so lines must be reassembled
  sent.push(text);
  const bytes = new TextEncoder().encode(text);
  for (let at = 0; at < bytes.length && rxController; at += 7) rxController.enqueue(bytes.slice(at, at + 7));
}
function makePort() {
  return {
    getInfo() { return { usbVendorId: 0x303A, usbProductId: 0x4010 }; },
    async open({ baudRate }) {
      assert.equal(baudRate, 115200);
      assert.ok(this === ports[0], 'opened a port that is no longer there');
      opens++;
      let writeBuf = '';
      this.readable = new ReadableStream({ start(c) { rxController = c; }, cancel() { rxController = null; } });
      this.writable = new WritableStream({ write(chunk) {
        writeBuf += new TextDecoder().decode(chunk);  // the host writes "<cmd>\n"
        let i;
        while ((i = writeBuf.indexOf('\n')) >= 0) {
          const cmd = writeBuf.slice(0, i); writeBuf = writeBuf.slice(i + 1);
          const lines = dongle.handle(cmd);
          if (dropNow) { dropNow = false; reenumerate(); return; }  // USB went away before this reply left
          toHost(lines.map(l => l + '\r\n').join('') + dongle.doneLine(cmd) + '\r\n');  // the device ends lines with \r\n
        }
      } });
    },
    async close() { closes++; },
  };
}
let ports = [makePort()];
const unplug = () => { const c = rxController; rxController = null; c.close(); };
function reenumerate() { unplug(); goneFor = 2; ports = [makePort()]; }
dongle.onSwitch = () => { dropNow = true; };
Object.defineProperty(globalThis, 'navigator', { configurable: true, value: {
  serial: {
    async requestPort(opts) {
      assert.deepEqual(opts, { filters: [{ usbVendorId: 0x303A }] });
      return ports[0];
    },
    async getPorts() {
      if (goneFor) {  // the page is looking for the port while USB re-enumerates: record what it shows meanwhile
        goneFor--;
        duringDrop.push({ text: page(), enabled: enabled() });
        return [];
      }
      return ports;
    },
  },
} });

// ---- run the loader's script, then drive it as the computer would ----
ids.s = new El('p'); ids.b = new El('button');
document.body.append(ids.s, ids.b);
const script = controlHtml.match(/<script>([\s\S]*)<\/script>/)[1];
new Function(script)();

// Safari/Firefox have no Web Serial: the loader says which browser to use instead of failing silently.
const realNavigator = globalThis.navigator;
Object.defineProperty(globalThis, 'navigator', { configurable: true, value: {} });
ids.b.onclick(); await settle();
assert.match(ids.s.textContent, /Chrome 或 Edge/);
Object.defineProperty(globalThis, 'navigator', { configurable: true, value: realNavigator });

ids.b.onclick(); await settle();
assert.match(page(), /电脑现在看到的/, page());
assert.match(page(), /内置盘（示例）/);
assert.match(page(), /共 21 个 · 第 1 页/);
assert.match(page(), /Debian 13 CD 1 <b>x<\/b>/);  // card names stay literal text, reassembled from 7-byte reads
// A line the dongle sends on its own (an async event, or boot bytes) is dropped, not mistaken for a reply.
rxController.enqueue(new TextEncoder().encode('sd busy=0 result=ESP_OK\r\n'));
await settle();
assert.match(page(), /内置盘（示例）/);
console.log('PASS serial loader: opens the port, runs the real control page, reassembles replies, drops stray lines');

// Mount: the reply arrives, then USB re-enumerates while the page polls. The page must not show a dropped link;
// it finds the port again (a new object) and reports the result.
dongle.ejected = true;  // the computer ejected the built-in disk
dongle.holdAttach = true;  // the dongle stays in its attach phase until released below
const opensBefore = opens;
await click('Boot CD');
dongle.log = [];
await click('挂载'); await settle();
assert.ok(dongle.log.includes('mount boot.iso'), dongle.log.join(','));
assert.ok(opens > opensBefore, 'the page reopened the port after the re-enumeration');
assert.ok(dongle.publishing, 'the switch is still running');
// A 3-second poll tick that lands after the reconnect but before the switch ends must change nothing.
await intervals[0](); await settle();
assert.deepEqual(enabled(), [], 'no button is usable while a switch runs');
assert.match(page(), /正在切换/);
dongle.holdAttach = false; await settle();
assert.equal(dongle.active, 'boot.iso');
assert.match(page(), /已挂载 Boot CD/, page());
assert.match(page(), /光驱 · CD · 托盘关着/);
assert.doesNotMatch(page(), /连接断开了/);
// While the port was away the page kept saying it is switching, never "dropped", and offered no action.
assert.ok(duringDrop.length > 0, 'the page looked for the port while it was away');
for (const seen of duringDrop) {
  assert.match(seen.text, /正在切换/);
  assert.doesNotMatch(seen.text, /连接断开了/);
  assert.deepEqual(seen.enabled, [], 'no button is usable while a switch runs');
}
console.log('PASS serial mount: USB re-enumerates mid-poll, the page keeps "switching", reconnects to the new port and shows the result');

// Umount where the link drops before the command's own reply leaves: the page still learns the result.
dongle.ejected = true; dongle.immediate = true;
dongle.log = [];
await click('换回内置盘'); await settle();
assert.ok(dongle.log.includes('umount'), dongle.log.join(','));
assert.equal(dongle.active, 'builtin');
assert.match(page(), /已换回内置盘/, page());
assert.doesNotMatch(page(), /连接断开了/);
dongle.immediate = false;
console.log('PASS serial umount: the reply is lost with the link, the page reconnects and reads the result');

// A refusal needs no re-enumeration: the computer holds the disk, the link stays, the page asks for an eject.
dongle.ejected = false;
const opensHeld = opens;
await click('Locked disk'); await click('挂载');
assert.match(page(), /电脑还在使用当前的盘/);
assert.equal(opens, opensHeld);
await click('取消');

// A medium change: the card image disk takes another image and USB does not re-enumerate: the serial port stays open,
// the result comes on the same connection, and the tools disk stays the computer's, so only LUN 0 must be ejected.
// Leaving for the built-in disk re-enumerates and needs every disk ejected, the tools disk too.
{
  dongle.ejected = true;
  await click('Locked disk'); await click('挂载');  // the built-in disk to a card image: re-enumerates
  assert.equal(dongle.active, 'locked.img');
  let switches = 0;
  const onSwitch = dongle.onSwitch;
  dongle.onSwitch = () => { switches++; onSwitch(); };
  const opens0 = opens, closes0 = closes, seen0 = duringDrop.length;
  const linkKept = () => {
    assert.equal(opens, opens0, 'the port was not reopened');
    assert.equal(closes, closes0, 'the port was not closed');
    assert.equal(duringDrop.length, seen0, 'the page never looked for a vanished port');
    assert.equal(switches, 0, 'USB did not re-enumerate');
    assert.doesNotMatch(page(), /连接断开了/);
  };
  // Finder ejects the image disk alone: status says so per LUN, every disk is not ejected.
  dongle.hostEject(false);
  const st = handle('status');
  assert.ok(st.includes('status usb=1 suspended=0 cdc=1 media=1 ejected=0 sessions=1'), st.join(' | '));
  assert.ok(st.includes('lun 0 id=locked.img type=image blocks=128 block=512 rw=0 ejected=1'), st.join(' | '));
  assert.ok(st.includes('lun 1 id=tools type=tools blocks=256 block=512 rw=0 ejected=0'), st.join(' | '));
  await intervals[0](); await settle();
  assert.match(page(), /电脑推出了这个盘：可以直接换另一个磁盘镜像/);
  await click('pg00');
  assert.match(page(), /作为 U 盘出现：直接换盘，USB 不用重新连接/);
  assert.doesNotMatch(page(), /挂载前要先在电脑上推出/);
  dongle.log = [];
  await click('挂载');
  assert.ok(dongle.log.includes('mount pg00.img'), dongle.log.join(','));
  assert.equal(dongle.active, 'pg00.img');
  assert.equal(dongle.detail, 'pg00.img: mounted disk ro, medium changed');
  assert.match(page(), /已挂载 pg00/);
  assert.ok(dongle.tools.shown && !dongle.othersEjected && !dongle.publishing, 'the tools disk stays mounted');
  linkKept();
  // The computer mounted the new medium: the next image is refused with LUN 0 alone asked for, the tools disk may stay.
  await click('Locked disk');
  assert.match(page(), /电脑正在使用当前的盘：挂载前要先在电脑上推出它/);
  await click('挂载');
  assert.equal(dongle.active, 'pg00.img');
  assert.equal(dongle.detail, 'host has the disk mounted: eject it on the computer first');
  assert.match(page(), /电脑还在使用当前的盘[\s\S]*只推出这一个盘，工具盘可以留着/);
  assert.doesNotMatch(page(), /也要一起推出/);
  dongle.hostEject(false);
  await click('已推出，再试一次');
  assert.equal(dongle.active, 'locked.img');
  assert.match(page(), /已挂载 Locked disk/);
  linkKept();
  // Back to the built-in disk with only the image disk ejected: USB would re-enumerate, so every disk is asked for.
  dongle.hostEject(false);
  await click('换回内置盘');
  assert.equal(dongle.active, 'locked.img');
  assert.equal(dongle.detail, 'host has the disk mounted: eject every disk of the dongle on the computer first');
  assert.match(page(), /电脑还在使用当前的盘[\s\S]*工具盘也要一起推出/);
  assert.doesNotMatch(page(), /可以留着/);
  linkKept();
  dongle.hostEject(true);
  await click('已推出，再试一次');
  assert.equal(dongle.active, 'builtin');
  assert.equal(switches, 1);
  assert.ok(opens > opens0 && duringDrop.length > seen0, 'the umount re-enumerated USB and the page found the port again');
  assert.match(page(), /已换回内置盘/);
  assert.doesNotMatch(page(), /连接断开了/);
  dongle.onSwitch = onSwitch;
}
console.log('PASS serial medium change: image to image with only LUN 0 ejected keeps the port and the tools disk; ' +
  'held LUN 0 asks for it alone; a re-enumerating switch asks for every disk');

// An answer secret over the serial link: the reply completes (the page matched the cut #done echo; a missed end
// line would time out), and the secret is in no line of it, the #done line included.
const SECRET = 'serial-secret-test';
const sentBefore = sent.length;
const reply = await window.td.send('answer set kickstart-oemdrv root_password=' + SECRET);
assert.deepEqual(reply, ['answer set ESP_OK', 'answer detail=kickstart-oemdrv: root_password stored']);
const replyLines = sent.slice(sentBefore).join('').split('\r\n');
assert.ok(!replyLines.some(l => l.includes(SECRET)), 'the secret came back in a reply line');
assert.ok(replyLines.includes('#done answer set kickstart-oemdrv root_password=*'), replyLines.join(' | '));
assert.ok(!(await window.td.send('answer set kickstart-oemdrv')).some(l => l.includes(SECRET)));  // usage error, 'answer set *'
console.log('PASS serial answer secret: answer set completes, the secret is in no reply line, #done echoes k=*');

// The keyboard card on the computer: scripts (with dry-run and run confirmation) and the emergency stop only. No text
// box, keys, touchpad or clicks: the keys would land on this computer. Polling still sends only profile and status.
assert.match(page(), /键盘和鼠标（dongle 向它插着的电脑键入）/);
assert.match(page(), /电脑页面不提供实时键盘和触控板/);
const all = () => document.body.all();
assert.ok(!all().some(e => e.tagName === 'input' || e.className === 'pad' || e.className === 'row keys'), 'no live controls');
for (const label of ['键入', 'Enter', 'Ctrl-Alt-Del', '左键', '中键', '右键', '向上滚', '向下滚']) {
  assert.ok(!all().some(e => e.own === label), label);
}
dongle.log = [];
await intervals[0](); await settle();
assert.deepEqual(dongle.log, ['profile', 'status']);
dongle.log = [];
await click('选择脚本');
assert.deepEqual(dongle.log, ['scripts']);
// Dry-run a script before running.
const dryRow = all().find(e => e.className === 'srow' && e.children[0].own === 'hello.ds');
assert.ok(dryRow);
dongle.log = [];
dryRow.children[1].onclick(); await settle();
assert.deepEqual(dongle.log, ['hid dry hello.ds']);
assert.match(page(), /预演校验（hello\.ds）：通过 · 14 条报告 · 420 ms · hash 1a2b3c4d/);
// Running a script on the computer page opens a confirmation card first; cancelling sends nothing.
await click('hello.ds');
dongle.log = [];
await click('运行「hello.ds」');
assert.deepEqual(dongle.log, []);
assert.equal(dongle.hid.state, 'idle');
assert.match(page(), /确认运行脚本「hello\.ds」？/);
assert.match(page(), /当前这台电脑/);
await click('取消');
assert.equal(dongle.hid.state, 'idle');
await click('运行「hello.ds」');
await click('确认运行');
assert.equal(dongle.hid.state, 'running');  // the USB console may start a script after confirmation
assert.match(page(), /正在运行 hello.ds/);
dongle.log = [];
await intervals[0](); await settle();
assert.deepEqual(dongle.log, ['profile', 'status']);
assert.match(page(), /现在：正在运行脚本：hello.ds/);
dongle.log = [];
await click('急停');
assert.deepEqual(dongle.log, ['hid stop']);
assert.equal(dongle.hid.state, 'idle');
assert.match(page(), /已急停/);
assert.match(page(), /上次（hello.ds）：急停了/);
// The loader itself refuses a live command, whoever asks; the dongle never sees it (it would refuse it over USB too).
for (const cmd of ['hid key ENTER', 'hid type x', 'hid move 1 1', 'hid click left', 'hid wheel 1', 'hid  key ENTER']) {
  await assert.rejects(window.td.send(cmd), /电脑页面不发送实时键鼠输入/);
}
assert.deepEqual(handle('hid key ENTER'), ['hid key ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone']);
assert.ok(!everySent.some(c => /^hid +(key|type|move|click|wheel)( |$)/.test(c)), 'the computer page sent a live command');
console.log('PASS computer keyboard card: dry-run, run confirmation, stop, no live controls, loader refuses live input');

// USB diagnostics card (computer page only, on-demand; polling never sends ble/hid/trace/hidtest).
assert.match(page(), /USB 诊断（按需读取，不随状态轮询）/);
assert.match(page(), /内存（heap）：空闲 180000 B · 最大块 110000 B · 历史最低 140000 B/);
assert.match(page(), /飞行记录（trace）：总计 4 · 异常 1 · 已存 1 · 最慢 12 ms/);
assert.match(page(), /USB 统计（stats）：读 42 · 拒写 0 · 串口溢出 0/);
await click('读取诊断');
dongle.log = [];
await intervals[0](); await settle();
assert.deepEqual(dongle.log, ['profile', 'status']);
dongle.log = [];
await click('读取蓝牙与计数');
assert.deepEqual(dongle.log, ['ble', 'hid']);
assert.match(page(), /蓝牙：TDongle-sim · 广播 关 · 连接 是 · 绑定 是 · 已配对 1 台/);
assert.match(page(), /HID 计数：sent=0 nonzero=0 held=0 refused=0 dropped=0/);
dongle.log = [];
await click('门控自检');
assert.deepEqual(dongle.log, ['hidtest']);
assert.match(page(), /门控自检通过/);
dongle.log = [];
await click('读取飞行记录');
assert.deepEqual(dongle.log, ['trace']);
assert.match(page(), /t 250 cmd l0 28/);
await click('清空记录');
assert.match(page(), /清空飞行记录？/);
dongle.log = [];
await click('确认清空');
assert.equal(dongle.log[0], 'trace clear');
assert.match(page(), /飞行记录已清空/);
assert.match(page(), /飞行记录（trace）：总计 1 · 异常 0 · 已存 0 · 最慢 0 ms/);
await click('收起诊断');
dongle.log = [];
await intervals[0](); await settle();
assert.deepEqual(dongle.log, ['profile', 'status']);
console.log('PASS computer diagnostics card: status summaries, on-demand ble/hid/hidtest/trace/clear, polling stays profile+status');

// Bluetooth LE HID receiver card on the computer page (USB serial): full scan/pair/peers/connect/disconnect/forget
// and receiver on/dry/off/pause controls, no live HID commands sent, passkey never exposed, polling stays profile+status.
{
  const PASSKEY = '847291';
  const btRows = (addr, scan) => all().filter(e => e.className === 'bt-row' && e.children[1] &&
    e.children[1].textContent.startsWith(addr) && e.children.some(c => c.className === 'row compact') === !scan);
  const btRow = (addr, scan = false) => { const r = btRows(addr, scan); assert.equal(r.length, 1, addr); return r[0]; };
  const rowClick = async (row, label) => {
    const b = row.all().find(e => e.tagName === 'button' && e.own === label);
    assert.ok(b && !b.disabled, label);
    b.onclick(); await settle();
  };
  const poll = async () => { dongle.log = []; await intervals[0](); await settle(); assert.deepEqual(dongle.log, ['profile', 'status']); };

  assert.match(page(), /蓝牙键鼠接收器/);
  assert.match(page(), /开启接收器后，已绑定的蓝牙键鼠会直接输入到 dongle 插着的电脑/);  // computer-only warning
  await poll();
  dongle.log = [];
  await click('管理蓝牙键鼠');
  assert.deepEqual(dongle.log, ['bt peers', 'bt']);
  assert.match(page(), /已绑定设备（2\/6）/);
  await poll();

  // Scan & hostile name rendering, stopped cleanly on manual disconnect too.
  dongle.log = [];
  await click('扫描蓝牙键鼠');
  assert.deepEqual(dongle.log, ['bt scan', 'bt found']);
  assert.equal(scanTimers.length, 1);
  assert.ok(page().includes('<img src=x onerror=1>'));
  assert.equal(all().filter(e => e.tagName === 'img').length, 0);
  await poll();  // 3 s poll still only profile+status while scanning
  assert.ok(await tickScan());
  assert.equal(scanTimers.length, 0);
  assert.match(page(), /Travel Combo/);

  // Pair, verify pairing banner and zero passkey leak, then finish pairing.
  dongle.log = [];
  await rowClick(btRow('de:ad:be:ef:00:03', true), '配对并连接');
  assert.equal(dongle.log[0], 'bt pair de:ad:be:ef:00:03 rnd');
  assert.match(page(), /正在配对：若为蓝牙键盘，请在键盘上输入 dongle 屏幕显示的 6 位数字并按回车/);
  assert.ok(!page().includes(PASSKEY) && sent.every(t => !t.includes(PASSKEY)));
  dongle.btFinishPair();
  await poll();
  await click('刷新列表');
  assert.match(btRow('de:ad:be:ef:00:03').textContent, /就绪/);

  // Disconnect, connect, forget with confirmation.
  await rowClick(btRow('11:22:33:44:55:02'), '断开');
  await rowClick(btRow('aa:bb:cc:dd:ee:01'), '连接');
  assert.equal(dongle.bt.peers.find(p => p.addr === 'aa:bb:cc:dd:ee:01').state, 'ready');
  await rowClick(btRow('11:22:33:44:55:02'), '忘记');
  assert.match(page(), /忘记蓝牙设备「MX Anywhere」？/);
  await click('确认忘记');
  assert.equal(btRows('11:22:33:44:55:02', false).length, 0);

  // Receiver on -> hid state=receiver -> hid stop pauses -> dry disabled -> on resumes -> off.
  await click('开启接收器');
  assert.equal(dongle.bt.receiver, 'on');
  assert.match(page(), /现在：蓝牙接收器转发中/);
  await click('急停');
  assert.equal(dongle.bt.receiver, 'paused');
  assert.match(page(), /接收器：已急停暂停/);
  assert.ok(find('演练模式').disabled);
  await click('开启接收器');
  await click('演练模式');
  assert.equal(dongle.bt.receiver, 'dry');
  await click('关闭');
  assert.equal(dongle.bt.receiver, 'off');
  await click('收起扫描结果');
  await click('收起蓝牙键鼠');
  await poll();

  // Still zero live HID commands ever sent from the computer page.
  assert.ok(!everySent.some(c => /^hid +(key|type|move|click|wheel)( |$)/.test(c)));
  assert.ok(sent.every(t => !t.includes(PASSKEY)));
}
console.log('PASS computer bt receiver card: scan, pair, peers, connect/disconnect/forget, on/dry/off/pause, zero passkey/HTML/live-HID');

// Manual disconnect releases the serial port cleanly and allows reconnecting via "连接".
const closesBefore = closes, opensBeforeDisc = opens;
await click('断开串口');
assert.ok(closes > closesBefore, 'disconnect closed the serial port');
assert.match(page(), /串口已断开/);
assert.ok(find('Boot CD').disabled);
await click('连接');
assert.ok(opens > opensBeforeDisc, 'reconnect reopened the port');
assert.doesNotMatch(page(), /串口已断开/);
assert.match(page(), /内置盘（示例）/);
console.log('PASS serial manual disconnect: releases the port cleanly and reconnects on demand');

// The replies the pages read, as the firmware writes them (main/main.c): the HID fields left `stats`; `status` has
// the hid line, `hid` the counters too; info says hid=gated; ble has started/bonds/bonded; trace; hid dry; hidtest.
{
  const d = makeDongle(null, 'usb'), status = d.handle('status');
  assert.ok(status.some(l => /^stats reads=42 writes_rejected=0 rx_overflow=0( tx_dropped=0)?$/.test(l)));
  assert.ok(status.includes('hid state=idle script=- line=0 result=none detail=-'));
  assert.ok(status.includes('bt receiver=off scanning=0 pairing=0 peers=2 connected=1 ready=1'));
  assert.ok(!status.some(l => l.startsWith('hid counters')));
  assert.deepEqual(d.handle('bt'), [
    'bt receiver=off scanning=0 pairing=0 peers=2 connected=1 ready=1',
    'bt counters decoded=12 forwarded=5 dry=7 kbd_blocked=0 parse_fail=0',
  ]);
  assert.deepEqual(d.handle('bt scan'), ['bt scan ESP_OK']);
  assert.equal(d.handle('bt found')[0], 'bt found scanning=1 count=2');
  assert.equal(d.handle('bt peers')[0], 'bt peers count=2 max=6');
  assert.deepEqual(d.handle('bt pair 99:88:77:66:55:44'), ['bt pair ESP_ERR_INVALID_ARG detail=address type unknown: run bt scan first']);
  assert.deepEqual(d.handle('bt disconnect all'), ['bt disconnect ESP_OK']);
  assert.deepEqual(d.handle('bt connect 99:88:77:66:55:44'), ['bt connect ESP_ERR_NOT_FOUND detail=not a known HID peer']);
  assert.deepEqual(d.handle('bt forget 99:88:77:66:55:44'), ['bt forget ESP_ERR_NOT_FOUND detail=not a known HID peer']);
  assert.deepEqual(d.handle('bt receiver on'), ['bt receiver on ESP_OK']);
  assert.deepEqual(d.handle('hid stop')[0], 'hid stop ESP_OK');
  assert.deepEqual(d.handle('bt receiver dry'), ['bt receiver dry ESP_ERR_INVALID_STATE detail=receiver is paused; use on or off']);
  assert.deepEqual(d.handle('bt receiver off'), ['bt receiver off ESP_OK']);
  assert.deepEqual(d.handle('bt bogus'), ['error expected bt, bt scan|found|peers, bt pair <addr> [pub|rnd], bt connect|forget <addr>, bt disconnect <addr>|all, or bt receiver on|off|dry']);
  assert.deepEqual(d.handle('hid'), ['hid state=idle script=- line=0 result=none detail=-',
    'hid counters sent=0 nonzero=0 held=0 refused=0 dropped=0']);
  assert.deepEqual(d.handle('hid dry hello.ds'), ['hid dry reports=14 ms=420 hash=1a2b3c4d']);
  assert.deepEqual(d.handle('hid dry bad-word.ds'), ['hid dry ESP_ERR_INVALID_ARG line=3 result=refused detail=unknown word']);
  assert.match(d.handle('info')[1], / hid=gated$/);
  const ble = d.handle('ble');
  assert.match(ble[0], /^ble started=1 error=ESP_OK name=TDongle-sim persistent=1 bonds=1$/);
  assert.match(ble[1], / authenticated=1 bonded=1 pairing=0 /);
  assert.ok(d.handle('trace').some(l => l.startsWith('trace live now_ms=')));
  assert.deepEqual(d.handle('trace clear'), ['trace clear ESP_OK']);
  assert.deepEqual(d.handle('hidtest'), ['hidtest nonzero=ESP_ERR_INVALID_STATE empty=ESP_OK real_keys=0']);
  assert.deepEqual(d.handle('hid run hello.ds'), ['hid run ESP_OK', 'hid state=running script=hello.ds line=0 result=- detail=-']);
  assert.deepEqual(d.handle('hid run hello.ds'), ['hid run ESP_ERR_INVALID_STATE detail=HID output is running']);
  assert.deepEqual(d.handle('hidtest'), ['hidtest ESP_ERR_INVALID_STATE HID output is running']);
  assert.deepEqual(d.handle('hid stop'), ['hid stop ESP_OK', 'hid state=idle script=hello.ds line=0 result=command detail=-']);
  assert.deepEqual(d.handle('hid tpye x'), ['error expected hid, hid run|dry <name.ds>, hid stop, or hid key|type|move|click|wheel <args>']);
  const p = makeDongle(null, 'ble');
  assert.deepEqual(p.handle('info'), ['error USB only']);  // not a remote row of main/commands.def
  assert.deepEqual(p.handle('hid type a|b'), ['hid type ESP_OK']);
  assert.deepEqual(p.handle('hid type a b'), ['error expected hid type <text> (| for a space, %XX any byte)']);
  assert.deepEqual(p.handle('hid key CTRL q'), ['hid key ESP_OK']);
  assert.deepEqual(p.handle('hid key FOO'), ['hid key ESP_ERR_INVALID_ARG detail=unknown word']);
  assert.deepEqual(p.handle('hid move 40000 0'), ['error expected hid move <dx> <dy> [left+right+middle]']);
  assert.deepEqual(p.handle('hid run hello.ds'), ['hid run ESP_ERR_INVALID_STATE detail=HID output is live']);
  p.bonded = false;
  assert.deepEqual(p.handle('hid click left'), ['hid click ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone']);
  assert.deepEqual(p.handle('scripts after=.x.ds'), ['error expected nothing or after=<name.ds>']);
}
console.log('PASS fixture replies: stats, status hid line, hid counters, hid dry, info hid=gated, ble, trace, hidtest, run/stop/live forms');

// Reader mode over USB serial: entering re-enumerates USB like a mount; the computer's eject of the card makes the
// dongle leave reader mode, which re-enumerates again with no command running: an expected drop, not "dropped".
{
  const until = async (cond, what) => { for (let i = 0; i < 300 && !cond(); i++) await settle(); assert.ok(cond(), what + ': ' + page()); };
  const fileInput = () => all().find(e => e.tagName === 'input' && e.type === 'file');
  const pick = async file => { const i = fileInput(); assert.ok(i && !i.disabled); i.files = [file]; i.onchange(); await settle(); };
  const fmFile = path => dongle.fmBytes(dongle.fmNode(path));
  dongle.ejected = true;
  const seen0 = duringDrop.length, opens0 = opens;
  dongle.log = [];
  await click('只读进入');
  await until(() => dongle.reader === 'ro' && /已进入读卡器模式（只读）/.test(page()), 'reader ro');
  assert.equal(dongle.log[0], 'reader ro');
  assert.ok(opens > opens0 && duringDrop.length > seen0, 'USB re-enumerated and the page found the port again');
  for (const s of duringDrop.slice(seen0)) {
    assert.match(s.text, /正在切换/);
    assert.doesNotMatch(s.text, /连接断开了/);
    assert.deepEqual(s.enabled, []);
  }
  assert.match(page(), /TF 读卡器（整张卡）/);
  assert.match(page(), /TF 卡文件读卡器模式中/);
  const seen1 = duringDrop.length, opens1 = opens;
  dongle.readerEject();
  await intervals[0](); await settle();
  await until(() => /电脑推出了读卡器：已退出读卡器模式/.test(page()), 'auto-leave');
  assert.equal(dongle.reader, 'off');
  assert.ok(opens > opens1 && duringDrop.length > seen1, 'the auto-leave re-enumerated USB');
  for (const s of duringDrop.slice(seen1)) {
    assert.match(s.text, /读卡器模式可能已结束，正在重新连接/);
    assert.doesNotMatch(s.text, /连接断开了/);
  }
  assert.doesNotMatch(page(), /连接断开了/);
  await intervals[0](); await settle();
  find('Boot CD');
  console.log('PASS serial reader mode: enter re-enumerates like a mount, the computer\'s eject leaves it and the drop is expected');

  // Files over the serial link: upload and download, the reader-mode hint for big files on the computer page.
  await click('浏览文件');
  assert.match(page(), /大于 1 MB 的文件，用上面的读卡器模式/);
  assert.match(everySent.slice(-3).join(','), /^fm clock \d+,fm cd \/,fm ls$/);
  await click('my files/');
  const up = Uint8Array.from({ length: 9000 }, (_, i) => (i * 11 + 3) & 255);
  await pick(new File([up], 'serial up.bin'));
  await until(() => /已上传「serial up.bin」/.test(page()), 'serial upload');
  assert.deepEqual(fmFile('/my files/serial up.bin'), up);
  await click('serial up.bin');
  await click('下载');
  await until(() => /已下载「serial up.bin」/.test(page()), 'serial download');
  const save = all().find(e => e.tagName === 'a' && e.className === 'save');
  assert.deepEqual(new Uint8Array(await resolveObjectURL(save.href).arrayBuffer()), up);
  await click('收起文件');
  console.log('PASS serial files: upload and download through 7-byte reads, byte-exact both ways');
}

// The port goes away for another reason (unplugged): the page says the link dropped; reconnect reopens it.
unplug();
await settle();
assert.match(page(), /连接断开了/);
assert.ok(find('Boot CD').disabled);
await click('重新连接');
assert.doesNotMatch(page(), /连接断开了/);
assert.match(page(), /内置盘（示例）/);
console.log('PASS serial refusal keeps the link; an unplug shows the drop and reconnect reopens the port');
console.log('All computer page tests passed (Web Serial loader + control page; no USB)');
