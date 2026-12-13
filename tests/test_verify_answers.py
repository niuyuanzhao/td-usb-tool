#!/usr/bin/env python3
"""Host-only checks for tools/verify_answers.py: ephemeral test secrets for the default synthetic set, refusal on any
other set, precedence of supplied values, secret scrubbing and leak detection, dry-run silence, and guaranteed NVS
cleanup in restore()/clear_values(). No serial port, Bluetooth or disk is touched."""
import io
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import answer_render  # noqa: E402
import verify_answers as va  # noqa: E402

DEFAULT_SET = va.DEFAULT_SET_DIR.resolve()
REAL_SET = (ROOT / 'examples' / 'answers' / 'debian-preseed').resolve()


def clean_env():
    """Environment without TD_ANSWER_VALUES or TD_ANSWER_VALUE_*."""
    return {k: v for k, v in os.environ.items()
            if k != va.ENV_FILE and not k.startswith(va.ENV_KEY)}


class EphemeralSecretsTests(unittest.TestCase):
    def setUp(self):
        self.s = answer_render.parse((DEFAULT_SET / 'answer.json').read_bytes())
        self.set_id = DEFAULT_SET.name
        va.SECRETS.clear()

    def tearDown(self):
        va.SECRETS.clear()

    def test_ephemeral_secrets_on_default_set(self):
        with patch.dict(os.environ, clean_env(), clear=True):
            vals1, probs1 = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                           ephemeral_secrets=True, set_dir=DEFAULT_SET)
            secrets1 = list(va.SECRETS)
            va.SECRETS.clear()
            vals2, probs2 = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                           ephemeral_secrets=True, set_dir=DEFAULT_SET)

        self.assertEqual(probs1, [])
        self.assertEqual(probs2, [])
        by_key = {v['key']: v for v in self.s['vars']}
        secret_keys = [v['key'] for v in self.s['vars'] if v['kind'] == 'secret' and v['default'] is None]
        self.assertEqual(secret_keys, ['root_password', 'user_password'])

        for key in secret_keys:
            val1, src1 = vals1[key]
            val2, src2 = vals2[key]
            self.assertEqual(src1, va.EPHEMERAL_SOURCE)
            self.assertEqual(src2, va.EPHEMERAL_SOURCE)
            self.assertNotEqual(val1, val2)
            # Fits answer_render / td_answer rules, exceeds SECRET_MIN, and fits COMMAND_MAX.
            answer_render.check_value(by_key[key], val1)
            self.assertGreaterEqual(len(val1.encode('utf-8')), va.SECRET_MIN)
            self.assertLessEqual(len(va.set_command(self.set_id, key, val1)), va.COMMAND_MAX)
            # Exercises percent-encoding (encoded form differs from raw).
            self.assertNotEqual(va.encode_value(val1), val1)
            # Every form is registered in SECRETS before returning.
            for form in va.forms(val1):
                self.assertIn(form, secrets1)

        # Distinct secrets generated for distinct keys in the same run.
        self.assertNotEqual(vals1['root_password'][0], vals1['user_password'][0])

        # Reference render succeeds cleanly with the generated values.
        _, files, dirs = answer_render.render(str(DEFAULT_SET), {k: v for k, (v, _) in vals1.items()})
        self.assertIn('preseed.cfg', files)
        self.assertIn('README.txt', files)
        self.assertEqual(dirs, set())
        self.assertNotIn(b'{{', files['preseed.cfg'])

    def test_ephemeral_secrets_refused_on_non_default_set(self):
        real_s = answer_render.parse((REAL_SET / 'answer.json').read_bytes())
        with patch.dict(os.environ, clean_env(), clear=True):
            vals, probs = va.load_values(real_s, REAL_SET.name, ['disk=vda'], None, va.ENV_FILE,
                                         ephemeral_secrets=True, set_dir=REAL_SET)
        self.assertTrue(any('--ephemeral-secrets' in p for p in probs), probs)
        self.assertNotIn('root_password', vals)
        self.assertNotIn('user_password', vals)
        self.assertEqual(va.SECRETS, [])

        # Also refused when set_dir is omitted (None) even if set_id happens to match.
        with patch.dict(os.environ, clean_env(), clear=True):
            vals_none, probs_none = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                                   ephemeral_secrets=True, set_dir=None)
        self.assertTrue(any('--ephemeral-secrets' in p for p in probs_none), probs_none)
        self.assertNotIn('root_password', vals_none)

    def test_supplied_values_file_and_env_win_over_ephemeral(self):
        with tempfile.NamedTemporaryFile('w', delete=False, encoding='utf-8') as tf:
            tf.write('root_password=fileRootPass!1\nuser_password=fileUserPass!2\n')
            vpath = tf.name
        try:
            env = clean_env()
            env['TD_ANSWER_VALUE_USER_PASSWORD'] = 'envUserPass!99'
            with patch.dict(os.environ, env, clear=True):
                vals, probs = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, vpath, '--values',
                                             ephemeral_secrets=True, set_dir=DEFAULT_SET)
        finally:
            os.unlink(vpath)
        self.assertEqual(probs, [])
        self.assertEqual(vals['root_password'], ('fileRootPass!1', 'the values file'))
        self.assertEqual(vals['user_password'], ('envUserPass!99', 'TD_ANSWER_VALUE_USER_PASSWORD'))
        self.assertEqual(vals['disk'], ('vda', 'the command line'))

        # Partial supply: supplied key wins, still-missing required secret gets ephemeral value.
        env_partial = clean_env()
        env_partial['TD_ANSWER_VALUE_ROOT_PASSWORD'] = 'envRootOnly!88'
        with patch.dict(os.environ, env_partial, clear=True):
            vals_p, probs_p = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                             ephemeral_secrets=True, set_dir=DEFAULT_SET)
        self.assertEqual(probs_p, [])
        self.assertEqual(vals_p['root_password'], ('envRootOnly!88', 'TD_ANSWER_VALUE_ROOT_PASSWORD'))
        self.assertEqual(vals_p['user_password'][1], va.EPHEMERAL_SOURCE)

    def test_without_ephemeral_missing_required_secrets_reported(self):
        with patch.dict(os.environ, clean_env(), clear=True):
            vals, probs = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                         ephemeral_secrets=False, set_dir=DEFAULT_SET)
        self.assertNotIn('root_password', vals)
        self.assertNotIn('user_password', vals)
        self.assertIn('root_password: required, no value given', probs)
        self.assertIn('user_password: required, no value given', probs)

    def test_scrub_and_leaks_catch_raw_and_encoded_ephemeral_forms(self):
        with patch.dict(os.environ, clean_env(), clear=True):
            vals, probs = va.load_values(self.s, self.set_id, va.DEFAULT_VALUES, None, va.ENV_FILE,
                                         ephemeral_secrets=True, set_dir=DEFAULT_SET)
        self.assertEqual(probs, [])
        raw = vals['root_password'][0]
        encoded = va.encode_value(raw)
        self.assertNotEqual(raw, encoded)
        self.assertTrue(va.leaks(['prefix ' + raw + ' suffix'], raw))
        self.assertTrue(va.leaks(['answer set s root_password=' + encoded], raw))
        self.assertFalse(va.leaks(['#done answer set debian-preseed-test root_password=*'], raw))

        scrubbed_raw = va.scrub('reply leaked ' + raw + ' here')
        scrubbed_enc = va.scrub('cmd leaked ' + encoded + ' here')
        self.assertNotIn(raw, scrubbed_raw)
        self.assertNotIn(encoded, scrubbed_enc)
        self.assertIn('<secret>', scrubbed_raw)
        self.assertIn('<secret>', scrubbed_enc)

    def test_dry_run_with_ephemeral_secrets_exits_zero_and_hides_secrets(self):
        # Prevent any serial import so dry-run cannot touch device helpers.
        code = (
            'import sys; sys.modules["serial"] = None; sys.path.insert(0, %r); '
            'sys.argv = ["verify_answers.py", "--ephemeral-secrets", "--dry-run"]; '
            'import verify_answers; rc = verify_answers.main(); '
            'sys.exit(rc)' % str(ROOT / 'tools')
        )
        run = subprocess.run([sys.executable, '-c', code], capture_output=True, text=True,
                             env=clean_env(), timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn('Dry run: nothing is sent to the dongle and no disk is touched.', run.stdout)
        self.assertIn('root_password (secret): (%s)' % va.EPHEMERAL_SOURCE, run.stdout)
        self.assertIn('user_password (secret): (%s)' % va.EPHEMERAL_SOURCE, run.stdout)
        self.assertIn('answer set debian-preseed-test root_password=<secret>', run.stdout)
        self.assertIn('answer set debian-preseed-test user_password=<secret>', run.stdout)
        # Ensure the actual generated value never appears in stdout even if we capture SECRETS in-process.
        buf = io.StringIO()
        va.SECRETS.clear()
        with patch.dict(os.environ, clean_env(), clear=True), \
                patch.object(sys, 'argv', ['verify_answers.py', '--ephemeral-secrets', '--dry-run']), \
                redirect_stdout(buf):
            rc = va.main()
        out = buf.getvalue()
        self.assertEqual(rc, 0, out)
        self.assertTrue(va.SECRETS)
        for form in va.SECRETS:
            self.assertNotIn(form, out)

    def test_dry_run_ephemeral_refused_on_real_set(self):
        buf = io.StringIO()
        with patch.dict(os.environ, clean_env(), clear=True), \
                patch.object(sys, 'argv', ['verify_answers.py', '--set-dir', str(REAL_SET),
                                           '--ephemeral-secrets', '--dry-run', 'disk=vda']), \
                redirect_stdout(buf):
            rc = va.main()
        self.assertEqual(rc, 1)
        self.assertIn('--ephemeral-secrets is allowed only for the default synthetic test set', buf.getvalue())

    def test_restore_clears_ephemeral_keys_and_checks_set_zero_even_on_failure(self):
        cleared = []
        show_called = []

        def fake_ask(cmd, timeout=25):
            if cmd.startswith('answer set '):
                cleared.append(cmd)
                return ['answer set ESP_OK', '#done ' + cmd[:cmd.index('=') + 1] + '*']
            if cmd.startswith('answer show '):
                show_called.append(cmd)
                return [
                    'answer set=debian-preseed-test label=DEBIAN vars=3 files=2',
                    'answer var=disk kind=text required=1 set=0 max=15',
                    'answer var=root_password kind=secret required=1 set=0 max=64',
                    'answer var=user_password kind=secret required=1 set=0 max=64',
                    '#done ' + cmd,
                ]
            raise AssertionError('unexpected command: ' + cmd)

        checks = []

        def fake_check(name, good, detail=''):
            checks.append((name, good, detail))
            if not good:
                raise RuntimeError('FAIL ' + name)

        def broken_state():
            raise RuntimeError('USB gone during restore')

        buf = io.StringIO()
        with patch.object(va, 'ask', fake_ask, create=True), \
                patch.object(va, 'wait_idle', lambda: None, create=True), \
                patch.object(va, 'pairs', lambda line: dict(w.split('=', 1) for w in line.split() if '=' in w),
                             create=True), \
                patch.object(va, 'check_text', fake_check, create=True), \
                patch.object(va, 'state', broken_state), \
                redirect_stdout(buf):
            with self.assertRaises(RuntimeError):
                va.restore({'answer': {'set': 'none', 'next': 'none'}, 'tools': {'setting': 'off'}},
                           self.set_id, ['disk', 'root_password', 'user_password'])

        self.assertEqual(cleared, [
            'answer set debian-preseed-test disk=',
            'answer set debian-preseed-test root_password=',
            'answer set debian-preseed-test user_password=',
        ])
        self.assertEqual(show_called, ['answer show debian-preseed-test'])
        self.assertIn(('no test value left in NVS (set=0)', True,
                       "{'disk': '0', 'root_password': '0', 'user_password': '0'}"), checks)


if __name__ == '__main__':
    res = unittest.main(verbosity=1, exit=False).result
    if not res.wasSuccessful():
        sys.exit(1)
    print('PASS verify_answers ephemeral secrets: default synthetic set generates distinct in-memory secrets, '
          'non-default sets refused, supplied values win, scrub/leaks cover raw and encoded forms, dry-run hides '
          'secrets, restore clears NVS with set=0 check')
