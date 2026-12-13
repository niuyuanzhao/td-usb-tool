#!/usr/bin/env bash
# File manager + FatFs td: patch host tests on generated images (regular files under build.nosync, never a device):
# FAT12/FAT16/FAT32/exFAT, superfloppy + MBR + GPT. Each image is then checked by the independent checker
# (fatcheck.py: consistent, not dirty, no lost or cross-linked cluster).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="$root/build.nosync/fm-host"
idf="${IDF_PATH:-$root/.idf/esp-idf}"  # the ESP-IDF this shell activated, else the one tools/setup.sh linked
mkdir -p "$out/mkfs"
# The image maker alone gets FatFs's formatter, in a copy of the configuration (never in a device build).
for n in ff.c ff.h ffunicode.c diskio.h ffconf.h; do cp "$here/../fatfs/$n" "$out/mkfs/$n"; done
sed -i.bak 's/^#define FF_USE_MKFS 0 .*/#define FF_USE_MKFS 1/' "$out/mkfs/ffconf.h"
grep -q '^#define FF_USE_MKFS 1$' "$out/mkfs/ffconf.h"
cc -std=gnu11 -O1 -g -w -I"$out/mkfs" "$here/mkimg.c" "$out/mkfs/ff.c" "$out/mkfs/ffunicode.c" -o "$out/mkimg"
san="-fsanitize=address,undefined -fno-omit-frame-pointer"
cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations $san -fstack-usage \
   -I"$here/stubs" -I"$here/../include" -I"$here/.." -I"$here/../../td_board/include" -I"$here/../fatfs" \
   -I"$idf/components/json/cJSON" \
   "$here/test_fm.c" "$here/../td_fm.c" "$here/../td_store.c" "$here/../td_extents.c" "$here/stubs/sha256_host.c" \
   "$here/../fatfs/ff.c" "$here/../fatfs/ffunicode.c" "$idf/components/json/cJSON/cJSON.c" \
   -o "$out/test-fm"
mv -f ./*.su "$out/" 2>/dev/null || true
# ff.c's static td: patches the API cannot reach (find_bitmap's wrap), on the real ff.c included into the test
cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-deprecated-declarations $san \
   -I"$here/stubs" -I"$here/../include" -I"$here/../fatfs" "$here/test_ffpatch.c" "$here/../fatfs/ffunicode.c" \
   -o "$out/test-ffpatch"
"$out/test-ffpatch"
images=(fat12:sfd:4 fat16:sfd:32 fat16:mbr:32 fat32:sfd:64 fat32:mbr:64 fat32:gpt:64 exfat:sfd:64 exfat:mbr:64
        exfat:gpt:64)
for spec in "${images[@]}"; do
    IFS=: read -r fmt layout mib <<<"$spec"
    img="$out/$fmt-$layout.img"
    "$out/mkimg" "$img" "$fmt" "$layout" "$mib"
    "$out/test-fm" "$img" "$fmt"
    python3 -I "$here/fatcheck.py" "$img" > "$out/$fmt-$layout.check.json" || {
        cat "$out/$fmt-$layout.check.json" >&2; exit 1; }
    python3 -I - "$out/$fmt-$layout.check.json" "$fmt" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d['fs'] == sys.argv[2] and not d['problems'] and not d['dirty'], d
print(f"PASS fatcheck {sys.argv[2]} {d['layout']}: no problem, clean, {d['free_clusters']} free clusters")
PY
done
