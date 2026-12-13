#!/usr/bin/env bash
# Offline seed tests use only regular files under build.nosync. Never pass a block device.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
idf="${IDF_PATH:-$root/.idf/esp-idf}"  # the ESP-IDF this shell activated, else the one tools/setup.sh linked
out="$root/build.nosync/seed-host"
mkdir -p "$out/fatfs"
python3 "$root/tools/make_seed.py" --output "$out/seed_blobs.h"
python3 - "$here/../fatfs" "$out/fatfs" <<'PYGEN'
from pathlib import Path
import shutil,sys
src,dst=map(Path,sys.argv[1:])
for n in ['ff.c','ff.h','ffunicode.c','diskio.h','ffconf.h']:shutil.copyfile(src/n,dst/n)
p=dst/'ffconf.h';p.write_text(p.read_text().replace('#define FF_USE_MKFS 0','#define FF_USE_MKFS 1'))
PYGEN
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
  -DTD_PROFILE_SEED=1 -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$here/stubs" -I"$here/../include" -I"$here/../../td_board/include" \
  -I"$out/fatfs" -I"$out" -I"$idf/components/json/cJSON" \
  "$here/test_seed.c" "$here/../td_extents.c" "$here/stubs/sha256_host.c" "$out/fatfs/ff.c" "$out/fatfs/ffunicode.c" \
  "$idf/components/json/cJSON/cJSON.c" -o "$out/test-seed"
"$out/test-seed" "$out/seed-fat32.img" fat32 "$root/examples/answers" "$root/tests/answers"
"$out/test-seed" "$out/seed-exfat.img" exfat "$root/examples/answers" "$root/tests/answers"
