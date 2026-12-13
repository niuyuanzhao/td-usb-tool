#!/usr/bin/env python3
"""tools/trace_decode.py reads the line format td_trace_format writes (tests/test_trace.c pins that format)."""
import io
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SAMPLE = """trace last saved_ms=73000 reasons=09 total=812 records=4 image=debian|13|cd1.iso
trace last cmds=800 failed=3 phase=1 stalls=2 medium=0 msr=1 clears=2 resets=1 bad=0 max_ms=5000
t 70000 cmd l0 28 lba=1234 n=32 hi=65536 di=65536 mv=65536 st=0 s=0/00/00 ms=75 f=i----
t 70100 cmd l0 28 lba=0 n=1 hi=256 di=2048 mv=0 st=2 s=0/00/00 ms=1 f=iS---
t 70200 cmd l0 28 lba=2000 n=32 hi=65536 di=65536 mv=8192 st=0 s=0/00/00 ms=5000 f=i---A
t 75200 msr d=259
t 75201 cmd l0 00 lba=0 n=0 hi=0 di=0 mv=0 st=1 s=6/28/00 ms=0 f=-----
"""

out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/trace_decode.py')], input=SAMPLE,
                     capture_output=True, text=True, check=True).stdout
lines = out.splitlines()
assert any('== last snapshot' in l and 'phase error, host reset recovery' in l for l in lines), out
assert any('READ(10)' in l and 'lba 1234 +32' in l and ' ok' in l and not l.startswith('!') for l in lines), out
assert any(l.startswith('!') and 'PHASE ERROR' in l and 'host asked less' in l for l in lines), out
assert any(l.startswith('!') and 'ABORTED by a reset' in l and '5000 ms' in l and 'moved=8192' in l for l in lines), out
assert any(l.startswith('!') and 'Mass Storage Reset' in l and '(+0 ms)' not in l for l in lines), out
assert any('TEST UNIT READY' in l and 'unit attention: medium may have changed' in l for l in lines), out
print('PASS trace decode: snapshot header, opcode names, length mismatch, phase error, abort, reset, sense text')
