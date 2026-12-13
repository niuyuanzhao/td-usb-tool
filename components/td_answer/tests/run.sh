#!/usr/bin/env bash
# Host-only tests of td_answer: unit tests (plain and ASan/UBSan), then images dumped by the C code, read back by an
# independent FAT reader and compared with the Python reference renderer. Generated data stays under build.nosync.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="$root/build.nosync/answer-host"
idf="${IDF_PATH:-$root/.idf/esp-idf}"  # the ESP-IDF this shell activated, else the one tools/setup.sh linked
mkdir -p "$out"
for mode in plain sanitized; do
    san=""
    [ "$mode" = plain ] || san="-fsanitize=address,undefined -fno-omit-frame-pointer"
    cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations $san \
       -I"$root/components/td_store/tests/stubs" -I"$here/../include" -I"$idf/components/json/cJSON" \
       "$here/test_answer.c" "$here/../td_answer.c" "$idf/components/json/cJSON/cJSON.c" -o "$out/answer-$mode"
    mkdir -p "$out/scratch-$mode"
    "$out/answer-$mode" "$out/scratch-$mode"
done
python3 "$here/test_answer.py" "$out/answer-plain" "$out/answer-sanitized"
