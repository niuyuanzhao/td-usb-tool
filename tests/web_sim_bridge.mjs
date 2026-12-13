// Thin JSON-lines stdin/stdout bridge around tests/web_sim.mjs so real-browser tests (tests/test_browser.py) run
// against the single shared firmware simulator without duplicating protocol logic. Host only: node >= 18.
import { createHash } from 'node:crypto';
import { createInterface } from 'node:readline';
import { makeDongle } from './web_sim.mjs';

let dongle = null;
let switched = false;
// USB re-enumerated outside a command (the computer ejected the reader disk): the page's next command meets a port
// that is gone, so that `handle` reports switched without running it (the browser shim then drops the port).
let pendingSwitch = false;

function setPath(obj, key, val) {
  const parts = key.split('.');
  let cur = obj;
  for (let i = 0; i < parts.length - 1; i++) cur = cur[parts[i]];
  cur[parts[parts.length - 1]] = val;
}

const rl = createInterface({ input: process.stdin, crlfDelay: Infinity });
rl.on('line', line => {
  if (!line.trim()) return;
  let resp;
  try {
    const req = JSON.parse(line);
    switch (req.op) {
      case 'init':
        dongle = makeDongle(req.payload || null, req.source);
        switched = false;
        pendingSwitch = false;
        dongle.onSwitch = () => { switched = true; };
        resp = { ok: true };
        break;
      case 'handle': {
        if (pendingSwitch) {
          pendingSwitch = false;
          resp = { ok: true, lines: [], done: '', switched: true };
          break;
        }
        switched = false;
        const lines = dongle.handle(req.cmd);
        resp = { ok: true, lines, done: dongle.doneLine(req.cmd), switched };
        break;
      }
      case 'reader_eject':  // the computer ejected the reader disk: reader mode ends and USB re-enumerates
        switched = false;
        dongle.readerEject();
        pendingSwitch = switched && dongle.source === 'usb';
        resp = { ok: true, switched };
        break;
      case 'link_down':  // the link's session ended (a Bluetooth drop): cwd unset, the active upload ends
        dongle.fmLinkDown();
        resp = { ok: true };
        break;
      case 'fm_file': {  // a file on the simulated card: size, SHA-256 and contents (base64)
        const node = dongle.fmNode(req.path);
        if (!node || node.dir) { resp = { ok: true, missing: true }; break; }
        const bytes = dongle.fmBytes(node);
        resp = { ok: true, size: node.size, sha256: createHash('sha256').update(bytes).digest('hex'),
          b64: Buffer.from(bytes).toString('base64'), mtime: node.mtime, id: node.clust };
        break;
      }
      case 'fm_add':
        dongle.fmAddFile(req.path, Buffer.from(req.b64 || '', 'base64'));
        resp = { ok: true };
        break;
      case 'set':
        for (const [k, v] of Object.entries(req.fields || {})) setPath(dongle, k, v);
        resp = { ok: true };
        break;
      case 'get':
        resp = {
          ok: true,
          state: {
            active: dongle.active, host: dongle.host, ejected: dongle.ejected, publishing: dongle.publishing,
            lun: dongle.lun, bootNext: dongle.bootNext, tools: dongle.tools, answer: dongle.answer,
            hid: dongle.hid, log: dongle.log, typed: dongle.typed, answerValues: dongle.answerValues,
            trace: dongle.trace, reader: dongle.reader, fmCwd: dongle.fmCwd, fmClocks: dongle.fmClocks,
            fmPuts: dongle.fmPuts, fmGets: dongle.fmGets,
            upload: dongle.fmActive ? { h: dongle.fmActive.h, name: dongle.fmActive.name, have: dongle.fmActive.have,
              durable: dongle.fmActive.durable, size: dongle.fmActive.size } : null,
            uploads: dongle.fmUploads.map(u => ({ dir: u.dir, name: u.name, id8: u.id8, have: u.have, durable: u.durable,
              size: u.size, verified: u.verified })),
          },
        };
        break;
      case 'clear_log':
        dongle.log = [];
        resp = { ok: true };
        break;
      case 'clear_typed':
        dongle.typed = [];
        resp = { ok: true };
        break;
      case 'hid_end':
        dongle.hidEnd(req.why);
        resp = { ok: true };
        break;
      default:
        resp = { ok: false, error: 'unknown op: ' + req.op };
    }
  } catch (e) {
    resp = { ok: false, error: String(e && e.stack ? e.stack : e) };
  }
  process.stdout.write(JSON.stringify(resp) + '\n');
});
