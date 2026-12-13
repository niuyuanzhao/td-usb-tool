#!/usr/bin/env python3
"""Real-browser tests for web/control.html + web/control.js and web/loader.html inside headless Microsoft Edge.

Runs the unmodified shipped files (control.html via file://, loader.html via the real data: URL from
tools/make_page.py with real gzip + base64 payload decompressed by browser DecompressionStream) against the
single shared firmware simulator (tests/web_sim.mjs, driven through tests/web_sim_bridge.mjs).
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from playwright.sync_api import sync_playwright

ROOT = Path(__file__).resolve().parent.parent
SHIM_JS = (ROOT / 'tests/browser_shim.js').read_text(encoding='utf-8')
BRIDGE_MJS = ROOT / 'tests/web_sim_bridge.mjs'


class DongleBridge:
    """Line-oriented JSON RPC client talking to one tests/web_sim.mjs instance."""

    def __init__(self, source, payload=None):
        self.proc = subprocess.Popen(
            ['node', str(BRIDGE_MJS)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self._call({'op': 'init', 'source': source, 'payload': payload})

    def _call(self, req):
        assert self.proc.stdin and self.proc.stdout
        self.proc.stdin.write(json.dumps(req) + '\n')
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            err = self.proc.stderr.read() if self.proc.stderr else ''
            raise RuntimeError(f'web_sim_bridge exited unexpectedly: {err}')
        resp = json.loads(line)
        if not resp.get('ok'):
            raise RuntimeError(f'web_sim_bridge error: {resp.get("error")}')
        return resp

    def handle(self, cmd):
        r = self._call({'op': 'handle', 'cmd': cmd})
        return {'lines': r['lines'], 'done': r['done'], 'switched': r['switched']}

    def set(self, **fields):
        self._call({'op': 'set', 'fields': fields})

    def state(self):
        return self._call({'op': 'get'})['state']

    def clear_log(self):
        self._call({'op': 'clear_log'})

    def clear_typed(self):
        self._call({'op': 'clear_typed'})

    def fm_file(self, path):
        return self._call({'op': 'fm_file', 'path': path})

    def close(self):
        if self.proc.poll() is None:
            try:
                self.proc.stdin.close()
            except OSError:
                pass
            self.proc.wait(timeout=5)


def make_page_artifacts():
    with tempfile.TemporaryDirectory(prefix='td-browser-') as d:
        json_path = Path(d) / 'page.json'
        url_path = Path(d) / 'loader.url'
        subprocess.run(
            [sys.executable, str(ROOT / 'tools/make_page.py'), '--json', str(json_path), '--loader-url', str(url_path)],
            check=True,
        )
        return json.loads(json_path.read_text(encoding='utf-8')), url_path.read_text(encoding='utf-8').strip()


def attach_error_collectors(page):
    console_msgs = []
    page_errors = []
    page.on('console', lambda m: console_msgs.append((m.type, m.text)))
    page.on('pageerror', lambda e: page_errors.append(str(e)))
    return console_msgs, page_errors


def assert_no_browser_errors(console_msgs, page_errors, context):
    # Kinds and counts only: a console line may carry what the page was given, so its text is never printed.
    bad_console = [m[0] for m in console_msgs if m[0] in ('error', 'warning')]
    assert not bad_console, f'{context}: browser console errors/warnings: {len(bad_console)}'
    assert not page_errors, f'{context}: uncaught page errors: {len(page_errors)}'


def assert_no_overflow_and_sticky_stop(page, width, height, label):
    page.set_viewport_size({'width': width, 'height': height})
    page.wait_for_timeout(50)
    metrics = page.evaluate("""() => {
      const sw = document.documentElement.scrollWidth;
      const cw = document.documentElement.clientWidth;
      const stop = document.querySelector('.stop');
      const stopRect = stop ? stop.getBoundingClientRect() : null;
      const stopStyle = stop ? getComputedStyle(stop) : null;
      return {
        sw, cw,
        pos: stopStyle ? stopStyle.position : '',
        top: stopRect ? stopRect.top : -1,
        height: stopRect ? stopRect.height : 0,
      };
    }""")
    assert metrics['sw'] <= metrics['cw'], f'{label} ({width}x{height}) horizontal overflow: scrollWidth={metrics["sw"]} > clientWidth={metrics["cw"]}'
    assert metrics['pos'] == 'sticky', f'{label}: .stop position is {metrics["pos"]}, expected sticky'
    assert metrics['height'] > 0 and metrics['top'] >= 0, f'{label}: .stop not visible at top: {metrics}'
    # Scroll down and verify the sticky stop button stays pinned at top of viewport.
    page.evaluate('() => window.scrollTo(0, document.body.scrollHeight)')
    page.wait_for_timeout(30)
    scrolled = page.evaluate("""() => {
      const r = document.querySelector('.stop').getBoundingClientRect();
      return { y: window.scrollY, top: r.top, bottom: r.bottom };
    }""")
    assert scrolled['top'] >= -1 and scrolled['top'] <= 4, f'{label}: sticky stop drifted after scroll: {scrolled}'
    page.evaluate('() => window.scrollTo(0, 0)')


def click_button(page, exact_label):
    """Click the unique button whose direct text (ignoring .sub child) equals exact_label."""
    found = page.evaluate("""label => {
      const hits = [...document.querySelectorAll('button')].filter(b => {
        const own = [...b.childNodes].filter(n => n.nodeType === 3).map(n => n.textContent).join('');
        return own === label;
      });
      if (hits.length !== 1) return { ok: false, count: hits.length };
      if (hits[0].disabled) return { ok: false, disabled: true };
      hits[0].click();
      return { ok: true };
    }""", exact_label)
    assert found.get('ok'), f'button {exact_label!r}: {found}'


def wait_for_text(page, needle, timeout=10000):
    page.wait_for_function('n => document.body.innerText.includes(n)', arg=needle, timeout=timeout)


def assert_secret_absent(page, secret, console_msgs, replies, where):
    leaked = page.evaluate("""s => {
      if (document.body.innerText.includes(s)) return 'innerText';
      if (document.documentElement.innerHTML.includes(s)) return 'innerHTML';
      for (const el of document.querySelectorAll('input,textarea,select')) {
        if (typeof el.value === 'string' && el.value.includes(s)) return 'input.value';
      }
      for (const el of document.querySelectorAll('*')) {
        for (const a of el.attributes) {
          if (a.value.includes(s)) return 'attr:' + a.name;
        }
      }
      return '';
    }""", secret)
    assert not leaked, f'{where}: secret leaked in {leaked}'
    assert not any(secret in m[1] for m in console_msgs), f'{where}: secret leaked in console'
    assert not any(secret in r for r in replies), f'{where}: secret leaked in replies'


def click_bt_row_button(page, addr, label, scan=False):
    """Click a button inside the unique .bt-row matching addr in peers (scan=False) or scan results (scan=True)."""
    found = page.evaluate("""([addr, label, scan]) => {
      const rows = [...document.querySelectorAll('.bt-row')].filter(r => {
        const sub = r.children[1] ? r.children[1].textContent : '';
        const isPeer = !!r.querySelector('.row.compact');
        return sub.startsWith(addr) && isPeer === !scan;
      });
      if (rows.length !== 1) return { ok: false, rows: rows.length };
      const btn = [...rows[0].querySelectorAll('button')].find(b => b.textContent === label);
      if (!btn) return { ok: false, missing: true };
      if (btn.disabled) return { ok: false, disabled: true };
      btn.click();
      return { ok: true };
    }""", [addr, label, scan])
    assert found.get('ok'), f'bt row {addr!r} button {label!r} (scan={scan}): {found}'


def exercise_bt_receiver(page, sim, console_msgs, page_errors, reply_expr, is_computer):
    """Drive the Bluetooth LE HID receiver card end-to-end in real Edge (used for both USB and BLE pages)."""
    PASSKEY = '847291'
    wait_for_text(page, '蓝牙键鼠接收器')
    wait_for_text(page, '接收器：关闭')
    if is_computer:
        wait_for_text(page, '开启接收器后，已绑定的蓝牙键鼠会直接输入到 dongle 插着的电脑')

    # Background poll remains strictly profile + status.
    sim.clear_log()
    page.evaluate('() => window.__poll()')
    assert sim.state()['log'] == ['profile', 'status']

    # Open peers list: sends bt peers + bt, shows counters and peers.
    sim.clear_log()
    click_button(page, '管理蓝牙键鼠')
    wait_for_text(page, '已绑定设备（2/6）')
    wait_for_text(page, '免码（仅鼠标）')
    assert sim.state()['log'] == ['bt peers', 'bt']

    # Scan: sends bt scan + bt found, polls bt found via real 1.5 s timer until scanning=0, renders hostile name safely.
    sim.clear_log()
    click_button(page, '扫描蓝牙键鼠')
    wait_for_text(page, '扫描发现的设备（扫描中…）')
    wait_for_text(page, '<img src=x onerror=1>')
    assert page.evaluate('() => document.querySelectorAll("img").length') == 0, 'HTML injection: <img> created in DOM'
    wait_for_text(page, '扫描发现的设备（已结束）', timeout=6000)
    wait_for_text(page, 'Travel Combo')
    assert sim.state()['log'] == ['bt scan', 'bt found', 'bt found']

    # Viewport overflow check with both peer list and scan results expanded.
    if is_computer:
        assert_no_overflow_and_sticky_stop(page, 1280, 800, 'computer desktop, bt receiver open')
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'computer narrow, bt receiver open')
        page.set_viewport_size({'width': 1280, 'height': 800})
    else:
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'phone, bt receiver open')

    # Pair hostile-named keyboard: pairing prompt appears, zero passkey leak, zero <img> elements.
    sim.clear_log()
    click_bt_row_button(page, 'de:ad:be:ef:00:03', '配对并连接', scan=True)
    wait_for_text(page, '正在配对：若为蓝牙键盘，请在键盘上输入 dongle 屏幕显示的 6 位数字并按回车')
    assert sim.state()['log'][0] == 'bt pair de:ad:be:ef:00:03 rnd'
    assert page.evaluate('() => document.querySelectorAll("img").length') == 0, 'HTML injection after pair'
    replies = page.evaluate(reply_expr)
    assert_secret_absent(page, PASSKEY, console_msgs, replies, 'bt pair passkey')

    # Complete pairing (simulated by clearing pairing flag and marking ready via disconnect/pair finish -> status poll).
    sim.set(**{'bt.pairing': False, 'bt.pairingAddr': ''})
    page.evaluate('() => window.__poll()')
    click_button(page, '刷新列表')
    wait_for_text(page, '已绑定设备（3/6）')

    # Disconnect online mouse, connect offline keyboard, forget mouse via confirmation card.
    click_bt_row_button(page, '11:22:33:44:55:02', '断开')
    wait_for_text(page, '已断开 MX Anywhere')
    click_bt_row_button(page, 'aa:bb:cc:dd:ee:01', '连接')
    wait_for_text(page, '正在连接 HHKB Hybrid')
    click_bt_row_button(page, '11:22:33:44:55:02', '忘记')
    wait_for_text(page, '忘记蓝牙设备「MX Anywhere」？')
    click_button(page, '确认忘记')
    wait_for_text(page, '已忘记 MX Anywhere')

    # Receiver modes: on -> hid state=receiver -> hid stop pauses & disables dry -> on -> dry -> off.
    click_button(page, '开启接收器')
    wait_for_text(page, '接收器：开启')
    wait_for_text(page, '现在：蓝牙接收器转发中')
    click_button(page, '急停')
    wait_for_text(page, '接收器：已急停暂停')
    dry_disabled = page.evaluate("""() => {
      const b = [...document.querySelectorAll('button')].find(x => x.textContent === '演练模式');
      return !!b && b.disabled;
    }""")
    assert dry_disabled, '演练模式 should be disabled while receiver is paused'
    click_button(page, '开启接收器')
    wait_for_text(page, '接收器：开启')
    click_button(page, '演练模式')
    wait_for_text(page, '接收器：演练（只解码不输出）')
    click_button(page, '关闭')
    wait_for_text(page, '接收器：关闭')

    click_button(page, '收起扫描结果')
    click_button(page, '收起蓝牙键鼠')
    sim.clear_log()
    page.evaluate('() => window.__poll()')
    assert sim.state()['log'] == ['profile', 'status']
    assert page.evaluate('() => document.querySelectorAll("img").length') == 0
    assert_secret_absent(page, PASSKEY, console_msgs, page.evaluate(reply_expr), 'bt end passkey')
    assert_no_browser_errors(console_msgs, page_errors, 'bt receiver ' + ('computer' if is_computer else 'phone'))


def test_computer_page(browser):
    sim = DongleBridge('usb')
    try:
        ctx = browser.new_context(viewport={'width': 1280, 'height': 800})
        page = ctx.new_page()
        console_msgs, page_errors = attach_error_collectors(page)
        page.expose_function('__td_rpc', lambda cmd: sim.handle(cmd))
        page.add_init_script("window.__TD_MODE = 'serial';")
        page.add_init_script(SHIM_JS)

        url = (ROOT / 'web/control.html').resolve().as_uri()
        page.goto(url, wait_until='load')
        wait_for_text(page, '点“连接”')

        # Connect: loads real <script src="control.js"> from file:// and renders status + images.
        page.locator('#b').click()
        wait_for_text(page, '电脑现在看到的')
        wait_for_text(page, 'Boot CD')
        assert_no_browser_errors(console_msgs, page_errors, 'computer load')

        # Stray async serial line is dropped without corrupting state.
        page.evaluate("() => window.__serialStray('sd busy=0 result=ESP_OK')")
        sim.clear_log()
        page.evaluate('() => window.__poll()')
        assert sim.state()['log'] == ['profile', 'status'], 'unexpected poll commands'

        # Viewport checks: desktop (1280x800) and narrow (390x844).
        assert_no_overflow_and_sticky_stop(page, 1280, 800, 'computer desktop')
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'computer narrow')
        page.set_viewport_size({'width': 1280, 'height': 800})
        print('PASS browser computer load: file:// control.html+control.js, zero errors, no overflow at 1280x800 & 390x844, sticky stop')

        # Boot restore failure warning on status card.
        sim.set(bootNext='boot.iso', bootRestored='', bootResult='ESP_FAIL', bootDetail='boot.iso: card read error; built-in disk, kept')
        page.evaluate('() => window.__poll()')
        wait_for_text(page, '本次开机未恢复：boot.iso: card read error; built-in disk, kept')
        sim.set(bootNext='', bootRestored='', bootResult='ESP_ERR_NOT_FOUND', bootDetail='no power-on image: the built-in disk')
        page.evaluate('() => window.__poll()')

        # Mount with confirmation card + USB re-enumeration reconnect + eject/close tray + boot clear.
        sim.set(ejected=True)
        opens_before = page.evaluate('() => window.__serial.opens')
        click_button(page, 'Boot CD')
        wait_for_text(page, '挂载「Boot CD」？')
        click_button(page, '挂载')
        wait_for_text(page, '已挂载 Boot CD')
        assert page.evaluate('() => window.__serial.opens') > opens_before, 'mount did not reconnect serial port'
        assert page.evaluate('() => window.__serial.stale') == 0, 'reopened a stale port after re-enumeration'
        assert sim.state()['active'] == 'boot.iso'
        wait_for_text(page, '开机时出现：Boot CD')
        during = page.evaluate('() => window.__duringDrop')
        assert len(during) > 0 and all('正在切换' in d['text'] and '连接断开了' not in d['text'] and d['enabled'] == [] for d in during)

        # Tray open/close (host=False lets eject open tray directly).
        sim.set(host=False)
        click_button(page, '弹出光盘')
        wait_for_text(page, '托盘开了')
        click_button(page, '关上托盘')
        wait_for_text(page, '托盘关上了')
        sim.set(host=True, ejected=False)

        # Boot clear.
        click_button(page, '改为开机出内置盘')
        wait_for_text(page, '下次开机出内置盘')
        assert sim.state()['bootNext'] == ''

        # Tools off while disk held -> pending message (must NOT claim "已设为隐藏").
        click_button(page, '交给目标机前隐藏工具盘')
        wait_for_text(page, '已记录，电脑推出所有盘后生效')
        assert '工具盘已设为隐藏' not in page.evaluate('() => document.body.innerText')
        # Once the host ejects, the firmware auto-applies pending tools off by re-enumerating USB;
        # the serial link drops and clicking "重新连接" reconnects and shows the hidden state.
        sim.set(ejected=True)
        page.evaluate('() => window.__poll()')
        wait_for_text(page, '连接断开了')
        page.evaluate('() => window.__serialReady()')
        click_button(page, '重新连接')
        wait_for_text(page, '工具盘现在隐藏着')
        sim.set(ejected=True)
        click_button(page, '显示工具盘')
        wait_for_text(page, '工具盘已设为显示')
        print('PASS browser computer mount/tray/boot/tools: reconnect across USB drop, tray open/close, boot warning & clear, tools pending message')

        # Answer disk flow: real <input type="text" inputMode="numeric"> rejects 1e1 and -1 (NOT "是空的"),
        # accepts valid number, saves password without leaking secret, presents & removes answer disk.
        click_button(page, '选择应答集')
        wait_for_text(page, 'windows-autounattend')
        click_button(page, 'windows-autounattend')
        wait_for_text(page, '允许的值：0 到 99 之间的整数')

        disk_attrs = page.evaluate("""() => {
          const row = [...document.querySelectorAll('.var')].find(r => r.firstChild.textContent.includes('（disk_id）'));
          const inp = row.querySelector('input');
          return { type: inp.type, inputMode: inp.inputMode };
        }""")
        assert disk_attrs == {'type': 'text', 'inputMode': 'numeric'}, f'unexpected disk_id input: {disk_attrs}'

        def set_var_and_save(key, value):
            page.evaluate("""([k, v]) => {
              const row = [...document.querySelectorAll('.var')].find(r => r.firstChild.textContent.includes('（' + k + '）'));
              const inp = row.querySelector('input');
              inp.focus();
              inp.value = v;
              const btn = [...row.querySelectorAll('button')].find(b => b.textContent === '保存');
              btn.click();
            }""", [key, value])

        sim.clear_log()
        for bad in ('1e1', '-1', '07', '1.5'):
            set_var_and_save('disk_id', bad)
            wait_for_text(page, '不是整数：只能写 0-9')
            assert '是空的' not in page.evaluate('() => document.body.innerText'), f'browser cleared {bad!r} to empty'
        assert sim.state()['log'] == [], 'invalid numeric inputs were sent'
        set_var_and_save('disk_id', '100')  # a well-formed number above the maximum: the range message
        wait_for_text(page, '大于最大值 99。')
        assert sim.state()['log'] == [], 'an out-of-range value was sent'

        set_var_and_save('disk_id', '2')
        wait_for_text(page, '已设为：2')
        assert sim.state()['answerValues']['windows-autounattend']['disk_id'] == '2'

        # Secret password in kickstart-oemdrv: must never appear in DOM, value attributes, console, or replies.
        SECRET = 'Edge-Browser-Secret-99!'
        click_button(page, 'kickstart-oemdrv')
        wait_for_text(page, 'Root password')
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'computer narrow, answer card open')
        page.set_viewport_size({'width': 1280, 'height': 800})
        replies_before = page.evaluate('() => window.__serial.replies.length')
        set_var_and_save('root_password', SECRET)
        wait_for_text(page, '已保存「Root password」')
        wait_for_text(page, '已设置（不显示）')
        assert sim.state()['answerValues']['kickstart-oemdrv']['root_password'] == SECRET
        new_replies = page.evaluate('n => window.__serial.replies.slice(n)', replies_before)
        assert any('#done answer set kickstart-oemdrv root_password=*' in r for r in new_replies), \
            'the secret set has no end line'
        assert_secret_absent(page, SECRET, console_msgs, new_replies, 'browser computer answer secret')

        # Present and remove answer disk.
        sim.set(ejected=True)
        click_button(page, '呈现这个应答盘')
        wait_for_text(page, '应答盘已出现：kickstart-oemdrv（LUN 1）')
        sim.set(ejected=True)
        click_button(page, '移除应答盘')
        wait_for_text(page, '应答盘已移除')
        click_button(page, '收起应答集')
        print('PASS browser computer answer disk: text/numeric rejects 1e1 & -1 with format error, secret never leaks, present & remove work')

        # Scripts flow: dry-run, run confirmation warning, confirm run, sticky stop.
        click_button(page, '选择脚本')
        wait_for_text(page, 'hello.ds')
        page.evaluate("""() => {
          const row = [...document.querySelectorAll('.srow')].find(r => r.children[0].firstChild.textContent === 'hello.ds');
          row.children[1].click();
        }""")
        wait_for_text(page, '预演校验（hello.ds）：通过 · 14 条报告 · 420 ms · hash 1a2b3c4d')

        click_button(page, 'hello.ds')
        sim.clear_log()
        click_button(page, '运行「hello.ds」')
        wait_for_text(page, '确认运行脚本「hello.ds」？')
        assert sim.state()['log'] == [], 'hid run sent before confirmation'
        click_button(page, '确认运行')
        wait_for_text(page, '正在运行 hello.ds')
        assert sim.state()['hid']['state'] == 'running'
        click_button(page, '急停')
        wait_for_text(page, '已急停')
        assert 'hid stop' in sim.state()['log'], 'stop was not sent'
        assert sim.state()['hid']['state'] == 'idle'
        click_button(page, '收起脚本')
        print('PASS browser computer scripts: dry-run shows reports+hash, run requires confirmation, sticky stop halts script')

        # Diagnostics card: polling sends ONLY profile + status; on-demand buttons fetch ble+hid and trace.
        sim.clear_log()
        page.evaluate('() => window.__poll()')
        assert sim.state()['log'] == ['profile', 'status']
        click_button(page, '读取诊断')
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'computer narrow, diagnostics open')
        page.set_viewport_size({'width': 1280, 'height': 800})
        sim.clear_log()
        page.evaluate('() => window.__poll()')
        assert sim.state()['log'] == ['profile', 'status']
        sim.clear_log()
        click_button(page, '读取蓝牙与计数')
        wait_for_text(page, '蓝牙：TDongle-sim')
        wait_for_text(page, 'HID 计数：sent=0')
        assert sim.state()['log'] == ['ble', 'hid']
        sim.clear_log()
        click_button(page, '读取飞行记录')
        wait_for_text(page, 't 250 cmd l0 28')
        assert sim.state()['log'] == ['trace']
        sim.clear_log()
        click_button(page, '门控自检')
        wait_for_text(page, '门控自检通过')
        assert sim.state()['log'] == ['hidtest']
        click_button(page, '收起诊断')
        print('PASS browser computer diagnostics: polling strictly profile+status, on-demand ble+hid, trace, hidtest')

        # Files: a real <input type=file> upload (set_input_files) and a real download (expect_download), each checked
        # by SHA-256 against Python's hashlib; the file card fits a narrow window.
        click_button(page, '浏览文件')
        wait_for_text(page, 'my files/')
        click_button(page, 'my files/')
        wait_for_text(page, '/my files')
        data = bytes((i * 7 + (i >> 8)) & 255 for i in range(20000))
        want = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory(prefix='td-up-') as d:
            path = Path(d) / 'edge up.bin'
            path.write_bytes(data)
            page.locator('input[type=file]').set_input_files(str(path))
            wait_for_text(page, '已上传「edge up.bin」', timeout=60000)
        stored = sim.fm_file('/my files/edge up.bin')
        assert stored.get('size') == len(data) and stored.get('sha256') == want, 'the dongle stored other bytes'
        click_button(page, 'edge up.bin')
        click_button(page, '下载')
        wait_for_text(page, '已下载「edge up.bin」', timeout=60000)
        with page.expect_download() as info:
            page.locator('a.save').click()
        download = info.value
        assert download.suggested_filename == 'edge up.bin', download.suggested_filename
        assert hashlib.sha256(Path(download.path()).read_bytes()).hexdigest() == want, 'the download differs'
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'computer narrow, files open')
        page.set_viewport_size({'width': 1280, 'height': 800})
        click_button(page, '收起文件')
        assert_no_browser_errors(console_msgs, page_errors, 'computer files')
        print('PASS browser computer files: set_input_files upload and expect_download, SHA-256 equal to hashlib both ways')

        # Bluetooth LE HID receiver card on the computer page (USB serial).
        exercise_bt_receiver(page, sim, console_msgs, page_errors, '() => window.__serial.replies', True)
        print('PASS browser computer bt receiver: scan/pair/peers/connect/disconnect/forget/on/dry/off/pause, 0 <img>, 0 passkey, 0 overflow')

        # No live keyboard/touchpad controls; td.send('hid type x') rejected without touching serial.
        has_live = page.evaluate("""() => ({
          pad: !!document.querySelector('.pad'),
          keys: !!document.querySelector('.keys'),
          inputs: document.querySelectorAll('input').length,
        })""")
        assert has_live == {'pad': False, 'keys': False, 'inputs': 0}, f'unexpected live controls: {has_live}'
        writes_before = page.evaluate('() => window.__serial.writes.length')
        rej = page.evaluate("""async () => {
          try { await window.td.send('hid type x'); return 'SENT'; }
          catch (e) { return e.message; }
        }""")
        assert '电脑页面不发送实时键鼠输入' in rej, f'unexpected rejection: {rej}'
        assert page.evaluate('() => window.__serial.writes.length') == writes_before, 'hid type touched serial'
        print('PASS browser computer guard: no live controls in DOM, td.send("hid type x") refused without serial write')

        # Manual disconnect closes port cleanly and allows reconnecting.
        closes_before = page.evaluate('() => window.__serial.closes')
        opens_before = page.evaluate('() => window.__serial.opens')
        click_button(page, '断开串口')
        wait_for_text(page, '串口已断开')
        assert page.evaluate('() => window.__serial.closes') > closes_before, 'disconnect did not close port cleanly'
        click_button(page, '连接')
        wait_for_text(page, '电脑现在看到的')
        assert page.evaluate('() => window.__serial.opens') > opens_before, 'reconnect did not reopen port'
        assert_no_browser_errors(console_msgs, page_errors, 'computer end')
        ctx.close()
        print('PASS browser computer disconnect: clean port close and reconnect')
    finally:
        sim.close()


def test_real_timer_polls(browser):
    """The page's own 3 s timer (no test shim) polls only profile and status."""
    sim = DongleBridge('usb')
    try:
        ctx = browser.new_context(viewport={'width': 1280, 'height': 800})
        page = ctx.new_page()
        console_msgs, page_errors = attach_error_collectors(page)
        page.expose_function('__td_rpc', lambda cmd: sim.handle(cmd))
        page.add_init_script("window.__TD_MODE = 'serial'; window.__TD_REAL_TIMERS = true;")
        page.add_init_script(SHIM_JS)
        page.goto((ROOT / 'web/control.html').resolve().as_uri(), wait_until='load')
        page.locator('#b').click()
        wait_for_text(page, '电脑现在看到的')
        sim.clear_log()
        page.wait_for_timeout(6500)
        log = sim.state()['log']
        assert len(log) >= 4 and log[:2] == ['profile', 'status'] and set(log) == {'profile', 'status'}, log
        assert_no_browser_errors(console_msgs, page_errors, 'real timer')
        ctx.close()
        print(f'PASS browser real 3 s timer: {len(log) // 2} polls in 6.5 s, only profile and status')
    finally:
        sim.close()


def test_phone_page(browser, payload, loader_url):
    sim = DongleBridge('ble', payload=payload)
    try:
        ctx = browser.new_context(viewport={'width': 390, 'height': 844})
        page = ctx.new_page()
        console_msgs, page_errors = attach_error_collectors(page)
        page.expose_function('__td_rpc', lambda cmd: sim.handle(cmd))
        page.add_init_script("window.__TD_MODE = 'ble';")
        page.add_init_script(SHIM_JS)

        # Load REAL web/loader.html as the exact data: URL produced by tools/make_page.py --loader-url.
        assert loader_url.startswith('data:text/html;base64,')
        page.goto(loader_url, wait_until='load')
        wait_for_text(page, '点“连接”')
        page.locator('#b').click()
        wait_for_text(page, '电脑现在看到的')
        wait_for_text(page, '实时键入（只限已配对的手机）')
        assert_no_browser_errors(console_msgs, page_errors, 'phone load')

        # Phone viewport (390x844): no horizontal overflow, sticky stop button visible.
        assert_no_overflow_and_sticky_stop(page, 390, 844, 'phone')
        print('PASS browser phone load: data: URL loader.html + real gzip DecompressionStream, zero errors, 390x844 no overflow')

        # Live typing (`pw 100%|x`): secret never appears in DOM/console/replies, input cleared after send.
        TYPED = 'pw 100%|x'
        # The wire form: a space as |, % and | as %XX (main/hid_cmd.c, answer_text_decode).
        TYPED_WIRE = ''.join('|' if c == ' ' else '%25' if c == '%' else '%7C' if c == '|' else c for c in TYPED)
        DRAFT = 'keep-draft'
        replies_before = page.evaluate('() => window.__ble.replies.length')
        sim.clear_log()
        sim.clear_typed()
        box = page.locator('input[placeholder="要键入的文字（英文）"]')
        box.fill(TYPED)
        click_button(page, '键入')
        wait_for_text(page, '已键入 9 个字符')
        assert box.input_value() == '', 'typeBox was not cleared after send'
        assert sim.state()['log'] == ['hid type ' + TYPED_WIRE], 'live typing sent unexpected commands'
        assert sim.state()['typed'] == [['text', TYPED]], 'the dongle took other text'
        new_replies = page.evaluate('n => window.__ble.replies.slice(n)', replies_before)
        assert any('#done hid type *' in r for r in new_replies), 'typing has no end line'
        assert_secret_absent(page, TYPED, console_msgs, new_replies, 'browser phone live typing')
        print('PASS browser phone live typing: pw 100%|x sent encoded, #done cut, secret absent from DOM/console/replies, box cleared')

        # Focus on text input pauses re-render during poll so mobile keyboard is not dismissed.
        box.focus()
        box.fill(DRAFT)
        sim.clear_log()
        page.evaluate("""async () => {
          const inp = document.querySelector('input[placeholder="要键入的文字（英文）"]');
          window.__sameInpBefore = inp;
          await window.__poll();
        }""")
        kept = page.evaluate("""() => {
          const inp = document.querySelector('input[placeholder="要键入的文字（英文）"]');
          return { same: inp === window.__sameInpBefore, focused: document.activeElement === inp, val: inp.value };
        }""")
        assert kept == {'same': True, 'focused': True, 'val': DRAFT}, 'poll broke input focus'
        assert sim.state()['log'] == ['profile', 'status']
        box.fill('')
        page.evaluate('() => document.activeElement && document.activeElement.blur()')
        print('PASS browser phone focus guard: poll keeps active input mounted and focused')

        # Real pointer drag on the touchpad (trusted mouse input from the browser): one hid move in flight, the next
        # carries everything dragged meanwhile, and the total delta arrives exactly (2 counts per CSS pixel).
        sim.clear_log()
        sim.clear_typed()
        pad = page.locator('.pad')
        pad.scroll_into_view_if_needed()
        box = pad.bounding_box()
        cx, cy = int(box['x'] + box['width'] / 2), int(box['y'] + box['height'] / 2)
        assert page.evaluate('([x, y]) => document.elementFromPoint(x, y) === document.querySelector(".pad")', [cx, cy]), \
            'touchpad is not under the pointer'
        path = [(0, 0), (3, 4), (10, -4), (20, -14), (25, -9)]  # pixels from the press point
        page.evaluate('() => window.__holdReplies()')
        page.mouse.move(cx, cy)
        page.mouse.down()
        page.mouse.move(cx + path[1][0], cy + path[1][1])
        page.wait_for_function('() => window.__heldCount() === 1')
        first = (2 * (path[1][0] - path[0][0]), 2 * (path[1][1] - path[0][1]))
        assert page.evaluate('() => window.__ble.writes.slice(-1)[0]') == 'hid move %d %d' % first
        page.mouse.move(cx + path[2][0], cy + path[2][1])  # queued while the first move is in flight
        page.mouse.move(cx + path[3][0], cy + path[3][1])  # merged with the one before
        page.wait_for_timeout(30)
        assert page.evaluate('() => window.__heldCount()') == 1, 'a second move went out while one was in flight'
        page.evaluate('() => window.__releaseOne()')
        page.wait_for_function('() => window.__heldCount() === 1')
        merged = (2 * (path[3][0] - path[1][0]), 2 * (path[3][1] - path[1][1]))
        assert page.evaluate('() => window.__ble.writes.slice(-1)[0]') == 'hid move %d %d' % merged, merged
        page.mouse.move(cx + path[4][0], cy + path[4][1])
        page.mouse.up()
        page.evaluate('() => window.__releaseAll()')
        page.wait_for_function('() => window.__ble.held === null')
        page.wait_for_timeout(50)
        moves = [t for t in sim.state()['typed'] if t[0] == 'move']
        last = (2 * (path[4][0] - path[3][0]), 2 * (path[4][1] - path[3][1]))
        assert moves == [['move', first[0], first[1]], ['move', merged[0], merged[1]], ['move', last[0], last[1]]], moves
        assert (sum(m[1] for m in moves), sum(m[2] for m in moves)) == \
            (2 * (path[4][0] - path[0][0]), 2 * (path[4][1] - path[0][1])), 'lost drag delta'
        print('PASS browser phone touchpad: real pointer drag coalesces moves with one in flight, zero delta lost')

        # Wheel and click buttons (left, middle, right, wheel up/down).
        sim.clear_log()
        sim.clear_typed()
        for label, expected in [
            ('左键', 'hid click left'),
            ('中键', 'hid click middle'),
            ('右键', 'hid click right'),
            ('向上滚', 'hid wheel 3'),
            ('向下滚', 'hid wheel -3'),
        ]:
            click_button(page, label)
            wait_for_text(page, '已发送 ' + label)
            assert sim.state()['log'][-1] == expected
        assert sim.state()['typed'] == [
            ['click', 'left'], ['click', 'middle'], ['click', 'right'], ['wheel', 3], ['wheel', -3],
        ]
        print('PASS browser phone clicks & wheel: left/middle/right clicks and wheel up/down delivered in order')

        # End the live HID session (simulating the 5 s live idle timeout) so the gate is idle before receiver forwarding.
        sim._call({'op': 'hid_end', 'why': 'timeout'})
        page.evaluate('() => window.__poll()')
        wait_for_text(page, '现在：空闲')

        # Bluetooth LE HID receiver card on the phone page (BLE).
        exercise_bt_receiver(page, sim, console_msgs, page_errors, '() => window.__ble.replies', False)
        print('PASS browser phone bt receiver: scan/pair/peers/connect/disconnect/forget/on/dry/off/pause, 0 <img>, 0 passkey, 0 overflow')

        assert_no_browser_errors(console_msgs, page_errors, 'phone end')
        ctx.close()
    finally:
        sim.close()


def main():
    payload, loader_url = make_page_artifacts()
    with sync_playwright() as p:
        browser = p.chromium.launch(channel='msedge', headless=True)
        try:
            test_real_timer_polls(browser)
            test_computer_page(browser)
            test_phone_page(browser, payload, loader_url)
        finally:
            browser.close()
    print('All real-browser tests passed (Microsoft Edge headless; control.html + loader.html + control.js)')


if __name__ == '__main__':
    main()
