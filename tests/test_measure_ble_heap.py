#!/usr/bin/env python3
"""Host-only checks for tools/measure_ble_heap.py: no secret is ever needed, the dry run touches nothing, and the
restore step puts the user's power-on image, answer disk and tools setting back from any point of a run. No serial
port, Bluetooth or disk is used: the dongle is a small fake state."""
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import answer_render  # noqa: E402
import measure_ble_heap as m  # noqa: E402


class Values(unittest.TestCase):
    def test_placeholders_only_and_no_secret(self):
        s = answer_render.parse((m.SET_DIR / 'answer.json').read_bytes())
        self.assertEqual(m.required_values(s), {'disk': 'vda', 'password_hash': 'measurement.only'})
        self.assertFalse(any(v['kind'] == 'secret' for v in s['vars'] if v['default'] is None))

    def test_a_set_needing_a_secret_is_refused(self):
        s = answer_render.parse((ROOT / 'examples/answers/debian-preseed/answer.json').read_bytes())
        with self.assertRaisesRegex(SystemExit, 'secret'):
            m.required_values(s)

    def test_dry_run_touches_nothing(self):
        # serial and bleak are made unimportable: a dry run must not load the device helpers.
        code = ('import sys; sys.modules["serial"] = None; sys.modules["bleak"] = None; sys.path.insert(0, %r); '
                'sys.argv = ["measure_ble_heap.py", "--firmware", "measure", "--dry-run"]; '
                'import measure_ble_heap; sys.exit(measure_ble_heap.main())' % str(ROOT / 'tools'))
        run = subprocess.run([sys.executable, '-c', code], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn('nothing is sent to the dongle', run.stdout)


class Dongle:
    """The status fields restore() reads, and the switches it may make."""

    def __init__(self, boot_next, lun0, answer, tools):
        self.boot_next, self.lun0, self.answer, self.tools = boot_next, lun0, answer, tools
        self.calls = []

    # verify_answers
    def state(self):
        return {'answer': {'set': self.answer, 'next': self.answer, 'pending': '0', 'shown': str(int(self.answer != 'none'))},
                'tools': {'setting': self.tools, 'pending': '0'}, 'luns': {}, 'lines': ['hid state=idle']}

    def remove(self):
        self.calls.append('answer off')
        self.answer = 'none'

    def present(self, set_id):
        self.calls.append('answer on ' + set_id)
        self.answer = set_id

    def umount_builtin(self):
        self.calls.append('umount')
        self.lun0, self.boot_next = 'builtin', 'none'

    def clear_values(self, set_id, stored):
        self.calls.append('clear ' + ','.join(stored))

    # verify_boot
    def tools_switch(self, on):
        self.calls.append('tools ' + ('on' if on else 'off'))
        self.tools = 'on' if on else 'off'

    def boot_state(self):
        return {'boot': {'next': self.boot_next}, 'lun0': {'id': self.lun0}}

    # verify_images
    def eject_all(self):
        pass

    def mount(self, image):
        self.calls.append('mount ' + image)
        self.lun0 = self.boot_next = image
        return 'ESP_OK', 'mounted cd-rom ro'


def check(name, good, detail=''):
    if not good:
        raise RuntimeError(name + ': ' + detail)


class Restore(unittest.TestCase):
    def run_restore(self, start, now, stored):
        d = Dongle(*now)
        va = type('va', (), {'state': d.state, 'remove': d.remove, 'present': d.present,
                             'umount_builtin': d.umount_builtin, 'clear_values': d.clear_values})
        vb = type('vb', (), {'tools_switch': d.tools_switch, 'state': d.boot_state})
        vi = type('vi', (), {'eject_all': d.eject_all, 'mount': d.mount})
        m.va, m.vb, m.vi, m.check, m.pairs = va, vb, vi, check, lambda line: {}
        boot_next, lun0, answer, tools = start
        m.restore({'boot_next': boot_next, 'lun0': lun0, 'answer': {'set': answer, 'next': answer},
                   'tools': {'setting': tools}}, stored)
        self.assertEqual((d.boot_next, d.lun0, d.answer, d.tools), start)
        return d.calls

    def test_after_a_full_run_from_the_built_in_disk(self):
        calls = self.run_restore(('none', 'builtin', 'none', 'off'),
                                 (m.ISO, m.ISO, m.SET_DIR.name, 'on'), ['disk', 'password_hash'])
        self.assertEqual(calls, ['answer off', 'tools off', 'umount', 'clear disk,password_hash'])

    def test_the_owners_image_and_set_come_back(self):
        calls = self.run_restore(('owner.iso', 'owner.iso', 'debian-preseed', 'on'),
                                 (m.ISO, m.ISO, m.SET_DIR.name, 'on'), [])
        self.assertEqual(calls, ['answer on debian-preseed', 'tools on', 'mount owner.iso', 'clear '])

    def test_nothing_switched_when_the_run_stopped_before_any_change(self):
        start = ('none', 'builtin', 'none', 'on')
        self.assertEqual(self.run_restore(start, start, []), ['tools on', 'clear '])

    def test_values_cleared_even_when_putting_back_fails(self):
        d = Dongle(m.ISO, m.ISO, m.SET_DIR.name, 'on')

        def broken(set_id):
            raise RuntimeError('USB gone')
        va = type('va', (), {'state': d.state, 'remove': d.remove, 'present': broken,
                             'umount_builtin': d.umount_builtin, 'clear_values': d.clear_values})
        m.va, m.vb, m.vi, m.check = va, type('vb', (), {'tools_switch': d.tools_switch, 'state': d.boot_state}), None, check
        with self.assertRaises(RuntimeError):
            m.restore({'boot_next': 'none', 'lun0': 'builtin', 'answer': {'set': 'other', 'next': 'other'},
                       'tools': {'setting': 'on'}}, ['disk'])
        self.assertEqual(d.calls[-1], 'clear disk')


if __name__ == '__main__':
    unittest.main(verbosity=2)
