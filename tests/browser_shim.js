// Browser-side stand-ins for the two links, installed before the page's own scripts (tests/test_browser*.py). The page
// talks to the one firmware simulator (tests/web_sim.mjs, behind tests/web_sim_bridge.mjs) through window.__td_rpc,
// which the test exposes: Web Serial for the computer page, Web Bluetooth for the phone page.
// window.__TD_MODE selects the link ('serial' or 'ble'). window.__TD_REAL_TIMERS keeps the page's own 3 s poll timer;
// otherwise the poll is stored and the test runs it with window.__poll(), so every poll is deliberate.
(() => {
  'use strict';
  const enc = new TextEncoder(), dec = new TextDecoder();
  const sleep = ms => new Promise(ok => setTimeout(ok, ms));
  const rpc = cmd => window.__td_rpc(cmd);  // -> Promise<{lines, done, switched}>

  if (!window.__TD_REAL_TIMERS) {
    const realSetInterval = window.setInterval.bind(window);
    window.setInterval = (fn, ms, ...rest) => {
      if (ms !== 3000) return realSetInterval(fn, ms, ...rest);
      window.__pollFn = fn;
      return 0;
    };
    window.__poll = () => window.__pollFn();
  }

  // The enabled buttons, by label (the stop is never disabled by an action, so it is left out).
  const enabledButtons = () => [...document.querySelectorAll('button')]
    .filter(b => !b.disabled && b.firstChild && b.firstChild.textContent !== '急停')
    .map(b => b.firstChild.textContent);

  if (window.__TD_MODE === 'serial') {
    const VID = 0x303A;
    window.__serial = { opens: 0, closes: 0, stale: 0, replies: [], writes: [] };
    window.__duringDrop = [];  // what the page showed while the port was away: its text and enabled buttons
    let rx = null, goneFor = 0, ports = [];
    const emit = r => {  // 7-byte reads, as a serial link delivers them: lines must be reassembled by the page
      const text = r.lines.map(l => l + '\r\n').join('') + r.done + '\r\n';
      window.__serial.replies.push(text);
      const bytes = enc.encode(text);
      for (let at = 0; at < bytes.length && rx; at += 7) rx.enqueue(bytes.slice(at, at + 7));
    };
    window.__serialStray = line => { if (rx) rx.enqueue(enc.encode(line + '\r\n')); };
    const unplug = () => {  // the device is gone: the page's read fails, as in a real browser
      const c = rx;
      rx = null;
      if (c) c.error(new DOMException('The device has been lost.', 'NetworkError'));
    };
    window.__serialUnplug = unplug;
    window.__serialReady = () => { goneFor = 0; };
    const makePort = () => {
      const port = {
        getInfo: () => ({ usbVendorId: VID, usbProductId: 0x4010 }),
        open: async ({ baudRate }) => {
          if (baudRate !== 115200) throw new TypeError('baudRate');
          if (port !== ports[0]) window.__serial.stale++;  // a port that was replaced must not be used
          window.__serial.opens++;
          let buf = '';
          port.readable = new ReadableStream({ start(c) { rx = c; }, cancel() { rx = null; } });
          port.writable = new WritableStream({
            write: async chunk => {
              buf += dec.decode(chunk);
              let i;
              while ((i = buf.indexOf('\n')) >= 0) {
                const cmd = buf.slice(0, i);
                buf = buf.slice(i + 1);
                window.__serial.writes.push(cmd);
                const r = await rpc(cmd);
                if (r.switched) {  // USB re-enumerates: this reply never leaves, the port comes back as a new object
                  unplug();
                  goneFor = 2;
                  ports = [makePort()];
                  return;
                }
                emit(r);
              }
            },
          });
          rx.enqueue(enc.encode('sd busy=0 result=ESP_OK\r\n'));  // an event line the page must drop
        },
        close: async () => {  // Web Serial: the streams must be released before the port can close
          if ((port.readable && port.readable.locked) || (port.writable && port.writable.locked)) {
            throw new DOMException('The port is still locked.', 'InvalidStateError');
          }
          window.__serial.closes++;
          port.readable = null;
          port.writable = null;
        },
      };
      return port;
    };
    ports = [makePort()];
    Object.defineProperty(navigator, 'serial', { configurable: true, value: {
      requestPort: async opts => {
        if (!opts || !opts.filters || opts.filters[0].usbVendorId !== VID) throw new TypeError('filters');
        return ports[0];
      },
      getPorts: async () => {
        if (goneFor > 0) {
          goneFor--;
          window.__duringDrop.push({ text: document.body.innerText, enabled: enabledButtons() });
          return [];
        }
        return ports.slice();
      },
    } });
  }

  if (window.__TD_MODE === 'ble') {
    const S = '7d2a0001-5c3e-4f1b-9a0e-3b6f5d8c1e20', R = '7d2a0002-5c3e-4f1b-9a0e-3b6f5d8c1e20',
      T = '7d2a0003-5c3e-4f1b-9a0e-3b6f5d8c1e20';
    // writes: every text the page wrote, in order. held: null (replies go at once) or the replies waiting for release.
    window.__ble = { writes: [], replies: [], held: null, mtu: 20 };
    const listeners = [];
    let linkUp = false, onDisconnect = null;
    const deliver = r => {  // notifications of at most mtu bytes, as the phone's stack delivers them
      const text = r.lines.map(l => l + '\n').join('') + r.done + '\n';
      window.__ble.replies.push(text);
      const bytes = enc.encode(text);
      for (let at = 0; at < bytes.length; at += window.__ble.mtu) {
        const chunk = bytes.slice(at, at + window.__ble.mtu);
        for (const fn of listeners.slice()) fn({ target: { value: new DataView(chunk.buffer) } });
      }
    };
    const rxChar = {
      writeValueWithResponse: async data => {
        if (!linkUp) throw new DOMException('GATT Server is disconnected.', 'NetworkError');
        const cmd = dec.decode(data).replace(/\n$/, '');
        window.__ble.writes.push(cmd);
        const job = () => rpc(cmd).then(deliver);
        if (window.__ble.held) window.__ble.held.push(job);
        else await job();
      },
    };
    const txChar = {
      startNotifications: async () => txChar,
      addEventListener: (type, fn) => { if (type === 'characteristicvaluechanged') listeners.push(fn); },
      removeEventListener: (type, fn) => {
        const i = listeners.indexOf(fn);
        if (i >= 0) listeners.splice(i, 1);
      },
    };
    const service = { getCharacteristic: async uuid => ({ [R]: rxChar, [T]: txChar })[uuid] };
    const server = {
      getPrimaryService: async uuid => {
        if (uuid !== S) throw new DOMException('No such service.', 'NotFoundError');
        return service;
      },
    };
    const device = {
      name: 'TDongle-test',
      gatt: { connect: async () => { linkUp = true; return server; } },
      addEventListener: (type, fn) => { if (type === 'gattserverdisconnected') onDisconnect = fn; },
    };
    window.__bleDrop = () => {  // the link goes down, as the phone's stack reports it
      linkUp = false;
      if (onDisconnect) onDisconnect();
    };
    window.__holdReplies = () => { window.__ble.held = []; };
    window.__heldCount = () => (window.__ble.held ? window.__ble.held.length : 0);
    window.__releaseOne = async () => {  // delivers the oldest held reply; the page's next command is held in turn
      const job = window.__ble.held && window.__ble.held.shift();
      if (!job) return false;
      await job();
      await sleep(30);
      return true;
    };
    window.__releaseAll = async () => {
      while (window.__ble.held && window.__ble.held.length) {
        const job = window.__ble.held.shift();
        await job();
        await sleep(30);
      }
      window.__ble.held = null;
    };
    Object.defineProperty(navigator, 'bluetooth', { configurable: true, value: {
      requestDevice: async opts => {
        if (!opts || !opts.filters || opts.filters[0].services[0] !== S) throw new TypeError('filters');
        return device;
      },
    } });
  }
})();
