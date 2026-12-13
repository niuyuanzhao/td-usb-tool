#!/usr/bin/env bash
# Host-only tests of td_hid: the unit tests, the report descriptor test and the trace tool, plain and with ASan/UBSan. The trace tool's last line
# for tests/sample.ds goes to the unit tests, which compare it with the recorded hash. Generated files stay under
# build.nosync.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="$root/build.nosync/hid-host"
mkdir -p "$out"
for mode in plain sanitized; do
    san=""
    [ "$mode" = plain ] || san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
    cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -I"$here/../include" \
       "$here/test_hid.c" "$here/../td_hid.c" -o "$out/hid-$mode"
    cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -I"$here/../include" \
       "$here/trace.c" "$here/../td_hid.c" -o "$out/trace-$mode"
    cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -I"$here/../include" \
       "$here/test_desc.c" "$here/../td_hid.c" -o "$out/desc-$mode"
    cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -I"$here/../include" \
       "$here/test_hogp.c" "$here/../td_hogp.c" "$here/../td_hid.c" -o "$out/hogp-$mode"
    "$out/desc-$mode"
    "$out/hogp-$mode"
    "$out/trace-$mode" "$here/sample.ds" > "$out/sample-$mode.trace"
    "$out/hid-$mode" "$here/sample.ds" "$(tail -n 1 "$out/sample-$mode.trace")"
done
cmp -s "$out/sample-plain.trace" "$out/sample-sanitized.trace" || { echo "FAIL td_hid: traces differ" >&2; exit 1; }
echo "PASS td_hid trace: $(tail -n 1 "$out/sample-plain.trace") for tests/sample.ds (plain and sanitized agree)"
