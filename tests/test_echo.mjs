// The #done echo rule across the JS side, on the shared cases of tests/echo_cases.tsv (the C test reads the same file):
// the simulated dongle (tests/web_sim.mjs) echoes as main/commands.c does from main/commands.def, and every client's
// acceptance function (web/loader.html, web/control.html) takes each echo for its command with the one generic rule.
// Host only: node >= 18, no packages.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { COMMANDS, doneEcho } from './web_sim.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
// The DATA echo cases (main/commands.c, COMMAND_ECHO_DATA): proposed for tests/echo_cases.tsv; checked here as well.
const DATA_CASES = [['fm put 3 4096 QUJDRA==', 'fm put 3 4096 *'], ['fm put 12 0 ' + 'A'.repeat(132), 'fm put 12 0 *'],
  ['fm put 3', 'fm put *'], ['fm put 3 4096 ', 'fm put 3 4096 *'], ['fm putx 1 2 QQ==', 'fm *'],
  ['fm', 'fm'], ['fm ls all after=my|files', 'fm ls all after=my|files'], ['fm get a.txt 0 4096', 'fm get a.txt 0 4096'],
  ['fm up my|file.iso 1048576 0123abcd replace', 'fm up my|file.iso 1048576 0123abcd replace'],
  ['fm commit 3 ' + 'ab'.repeat(32) + ' t=1765500000', 'fm commit 3 ' + 'ab'.repeat(32) + ' t=1765500000'],
  ['fm clock 1765500000', 'fm clock 1765500000'], ['reader', 'reader'], ['reader on', 'reader on'], ['reader ro', 'reader ro'],
  ['reader off', 'reader off'], ['reader bogus', 'reader *']];
const cases = readFileSync(join(root, 'tests/echo_cases.tsv'), 'utf8').split('\n')
  .filter(l => l && !l.startsWith('#')).map(l => l.split('\t'));
assert.ok(cases.length >= 50 && cases.every(c => c.length === 2), 'echo_cases.tsv: command<TAB>echo per line');

// The simulated dongle gives the firmware's echo for every case.
for (const [cmd, echo] of cases) assert.equal(doneEcho(cmd), echo, 'web_sim echo of ' + JSON.stringify(cmd));
assert.ok(COMMANDS.size > 30 && COMMANDS.get('answer').echo === 'TO_EQUALS', 'the table rows read from main/commands.def');
console.log('PASS web_sim echo: the table rule of main/commands.def gives every one of ' + cases.length + ' shared cases');

// Each client's acceptance function, taken from the page as shipped (the phone loader exactly as it goes into the
// Shortcut's data: URL), run over every case. None knows a command: the same rule for every one.
const clients = [['web/loader.html', /const done=([^\n]*?);\n/], ['web/control.html', /const done = ([^\n]*?);\n/]];
for (const [file, re] of clients) {
  const src = readFileSync(join(root, file), 'utf8'), m = src.match(re);
  assert.ok(m, file + ': acceptance function not found');
  assert.ok(!/answer|hid/.test(m[1]), file + ': the acceptance function names no command');
  const accept = new Function('return ' + m[1])();
  for (const [cmd, echo] of cases) assert.ok(accept(cmd, echo), file + ' refuses ' + JSON.stringify(echo) + ' for ' + JSON.stringify(cmd));
  // An end line that belongs to another command is not taken: the reply to the command sent is still awaited.
  for (const [cmd, echo] of [['profile', 'status'], ['profile', 'profiles'], ['profiles', 'profile'], ['status', 'ping'],
    ['answer set b k=v', 'answer set a k=*'], ['hid key ENTER', 'hid type *'], ['hid run b.ds', 'hid run a.ds'],
    ['hid stop', 'hid run *'], ['scripts after=x.ds', 'scripts']]) {
    assert.ok(!accept(cmd, echo), file + ' takes ' + JSON.stringify(echo) + ' for ' + JSON.stringify(cmd));
  }
  // What the simulated dongle answers is what the client takes, for every command the pages send.
  for (const cmd of ['hid type a|b%7C%25', 'hid key CTRL ALT DELETE', 'hid move 3 -4', 'hid click left', 'hid stop',
    'hid run hello.ds', 'scripts after=s07.ds', 'answer set s root_password=x', 'profile', 'status']) {
    assert.ok(accept(cmd, doneEcho(cmd)), file + ': ' + cmd);
  }
  // DATA echo (`fm put`): the text through its last space and '*', so the bulk data never travels back.
  for (const [cmd, echo] of DATA_CASES) {
    assert.equal(doneEcho(cmd), echo, 'web_sim echo of ' + JSON.stringify(cmd));
    assert.ok(accept(cmd, echo), file + ' refuses ' + JSON.stringify(echo) + ' for ' + JSON.stringify(cmd));
  }
  for (const [cmd, echo] of [['fm put 4 0 QUJD', 'fm put 3 0 *'], ['fm put 3 4096 QUJD', 'fm put 3 0 *'], ['fm get a 0 1', 'fm put *']]) {
    assert.ok(!accept(cmd, echo), file + ' takes ' + JSON.stringify(echo) + ' for ' + JSON.stringify(cmd));
  }
  console.log('PASS ' + file + ' acceptance: every shared case taken by the generic rule, other commands\' end lines refused, ' +
    DATA_CASES.length + ' DATA cases');
}

// The page's put lines: the base64 budget comes from the actual prefix, so every line fits 153 bytes whatever the
// handle and offset, and its #done line is the prefix itself.
for (const [h, off] of [[1, 0], [9, 4095], [123, 1048576], [4294967295, 2 ** 40 - 1]]) {
  const head = 'fm put ' + h + ' ' + off + ' ', n = Math.floor((153 - head.length) / 4) * 3;
  const cmd = head + Buffer.alloc(n, 0xa5).toString('base64');
  assert.ok(cmd.length <= 153 && cmd.length >= 150, cmd.length + ': ' + head);
  assert.equal(doneEcho(cmd), head + '*');
}
console.log('PASS fm put line budget: the base64 room from the actual prefix keeps every line within 153 bytes');

// The computer loader's live-input guard names exactly the hid subcommands main/commands.def runs with hid_live.
const def = readFileSync(join(root, 'main/commands.def'), 'utf8');
const live = [...def.matchAll(/^SUB\("hid", "(\w+)", \w+, (?:\w+, )?\w+, hid_live\)/gm)].map(m => m[1]).sort();  // perm column or not
const guard = readFileSync(join(root, 'web/control.html'), 'utf8').match(/const LIVE_INPUT = \/\^hid \+\(([\w|]+)\)/);
assert.ok(guard, 'web/control.html: LIVE_INPUT not found');
assert.deepEqual(guard[1].split('|').sort(), live, 'web/control.html refuses exactly the live commands');
console.log('PASS computer loader guard: refuses exactly the live commands of main/commands.def (' + live.join(', ') + ')');
