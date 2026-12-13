#!/usr/bin/env python3
"""The file manager's why= keys: the C table (components/td_store/td_fm.c, td_fm_why_key) and tests/fm_reasons.tsv (the
texts the control page shows, checked against web/control.js by the node tests) name exactly the same keys. The only
key the C table lacks is dirty-volume, which is a state the page reports, never a refusal. Host only."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def c_keys():
    src = (ROOT / 'components/td_store/td_fm.c').read_text(encoding='utf-8')
    enum = (ROOT / 'components/td_store/include/td_fm.h').read_text(encoding='utf-8')
    names = re.findall(r'TD_FM_WHY_([A-Z_]+)', enum[enum.index('typedef enum { TD_FM_WHY_NONE'):enum.index('} td_fm_why_t;')])
    rows = dict(re.findall(r'\[TD_FM_WHY_([A-Z_]+)\]\s*=\s*\{"([a-z-]+)"', src))
    whys = [n for n in names if n not in ('NONE', 'COUNT')]
    missing = [n for n in whys if n not in rows]
    assert not missing, 'td_fm.c: no key for ' + ', '.join(missing)
    keys = [rows[n] for n in whys]
    assert len(set(keys)) == len(keys), 'td_fm.c: a key used twice'
    return set(keys)


def tsv_keys():
    keys = {}
    for line in (ROOT / 'tests/fm_reasons.tsv').read_text(encoding='utf-8').splitlines():
        if not line or line.startswith('#'):
            continue
        key, text = line.split('\t')
        assert key not in keys and text.strip(), 'fm_reasons.tsv: ' + line
        keys[key] = text
    return set(keys)


def main():
    c, tsv = c_keys(), tsv_keys()
    assert tsv - c == {'dirty-volume'}, 'only in fm_reasons.tsv: %s' % sorted(tsv - c - {'dirty-volume'})
    assert not c - tsv, 'no page text for: %s' % sorted(c - tsv)
    print('PASS fm why keys: td_fm.c table (%d keys) and tests/fm_reasons.tsv agree, plus the dirty-volume state' % len(c))
    return 0


if __name__ == '__main__':
    sys.exit(main())
