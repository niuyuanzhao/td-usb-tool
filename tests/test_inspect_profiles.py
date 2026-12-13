#!/usr/bin/env python3
"""Host-only tests of recovery inspection; simulated CDC replies, no serial imports or devices."""
import hashlib
from pathlib import Path
import sys
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
from inspect_profiles import compare_expected, inspect_profile, parse_inspection, valid_id


def reply(profile_id='demo-a', present=True):
    return [
        'inspection id=' + profile_id + ' fs=4 card_bytes=62883102720',
        'file name=profile.json present=1 bytes=201 result=ESP_OK',
        'sha256 name=profile.json value=' + 'a'*64,
        'file name=config.img present=' + ('1 bytes=65536 result=ESP_OK' if present else
                                          '0 bytes=0 result=ESP_ERR_NOT_FOUND'),
        'sha256 name=config.img value=' + ('b'*64 if present else ''),
        'inspection detail=', '#done inspection',
    ]


class InspectTests(unittest.TestCase):
    def test_parse_present_and_missing(self):
        result = parse_inspection(reply(), 'demo-a')
        self.assertEqual(result['filesystem'], 4)
        self.assertEqual(result['card_bytes'], 62883102720)
        self.assertEqual(result['files']['config.img']['size'], 65536)
        result = parse_inspection(reply(present=False), 'demo-a')
        self.assertFalse(result['files']['config.img']['present'])
        self.assertEqual(result['files']['config.img']['sha256'], '')
        self.assertEqual(result['files']['config.img']['result'], 'ESP_ERR_NOT_FOUND')

    def test_invalid_ids(self):
        for profile_id in ('../escape', 'demo/a', 'DEMO-A', 'builtin', '', 'a'*32, 'demo\nscan'):
            with self.assertRaises(ValueError):
                valid_id(profile_id)
            with self.assertRaises(ValueError):
                inspect_profile(lambda _: self.fail('must not access CDC'), profile_id)
        self.assertEqual(valid_id('demo-a_2'), 'demo-a_2')

    def test_reject_incomplete_duplicate_wrong_id(self):
        for lines in (reply()[:-3], reply('demo-b'), reply()+[reply()[0]],
                      reply()+[reply()[1]], reply()+[reply()[2]]):
            with self.assertRaises(RuntimeError):
                parse_inspection(lines, 'demo-a')

    def test_only_allowed_read_commands(self):
        requests = []
        states = iter([1, 0])
        def ask(cmd):
            requests.append(cmd)
            if cmd == 'inspect demo-a':
                return ['inspect ESP_OK', '#done inspect demo-a']
            if cmd == 'profile':
                return [f'profile active=builtin bytes=65536 selected=builtin prepared=1 busy={next(states)} result=ESP_OK']
            if cmd == 'inspection':
                return reply()
            self.fail('unexpected write/reset/publish command: '+cmd)
        result = inspect_profile(ask, 'demo-a', pause=lambda _: None)
        self.assertEqual(result['id'], 'demo-a')
        self.assertEqual(requests, ['inspect demo-a', 'profile', 'profile', 'inspection'])

    def test_failed_operation_stops_before_result(self):
        requests = []
        def ask(cmd):
            requests.append(cmd)
            if cmd == 'inspect demo-a':
                return ['inspect ESP_OK']
            return ['profile active=builtin bytes=65536 selected=builtin prepared=1 busy=0 result=ESP_FAIL']
        with self.assertRaises(RuntimeError):
            inspect_profile(ask, 'demo-a', pause=lambda _: None)
        self.assertEqual(requests, ['inspect demo-a', 'profile'])
        with self.assertRaises(RuntimeError):
            inspect_profile(lambda _: ['inspect ESP_ERR_INVALID_STATE'], 'demo-a')

    def test_expected_size_and_hash(self):
        class Package:
            def __truediv__(self, name):
                self.name = name
                return self
            def read_bytes(self):
                return self.name.encode('ascii')
        result = parse_inspection(reply(), 'demo-a')
        for name, entry in result['files'].items():
            data = name.encode('ascii')
            entry.update(size=len(data), sha256=hashlib.sha256(data).hexdigest())
        self.assertTrue(all(compare_expected(result, Package()).values()))
        result['files']['config.img']['sha256'] = '0'*64
        matches = compare_expected(result, Package())
        self.assertTrue(matches['profile.json'])
        self.assertFalse(matches['config.img'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
