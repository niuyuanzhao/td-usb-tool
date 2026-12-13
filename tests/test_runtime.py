#!/usr/bin/env python3
"""Compile the real FAT12 runtime validator/snapshot reader under ASan/UBSan."""
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT/'tools'))
from pack_profile import pack_profile

out = ROOT/'build.nosync/profile-host'
out.mkdir(parents=True, exist_ok=True)
gen = out/'runtime-generated'
subprocess.run([sys.executable, '-B', str(ROOT/'tools/gen_profile.py'), '--output', str(gen/'profile.img'),
                '--c-output', str(gen/'profile_image.c'), '--header-output', str(gen/'profile_image.h')], check=True)
packages = out/'runtime-packages'
for name, size in [('demo-a',65536),('demo-b',131072)]:
    pack_profile(ROOT/'examples/profiles'/name, name, 'Demo '+name[-1].upper(), packages/name, size)
exe = out/'runtime-test'
subprocess.run(['cc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-I'+str(ROOT/'components/td_profile/include'), '-I'+str(gen),
                str(ROOT/'tests/test_profile_runtime.c'), str(ROOT/'components/td_profile/td_profile.c'),
                str(gen/'profile_image.c'), '-o', str(exe)], check=True)
subprocess.run([str(exe), str(packages/'demo-a/config.img'), str(packages/'demo-b/config.img')], check=True)
