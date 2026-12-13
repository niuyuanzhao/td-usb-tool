#!/usr/bin/env bash
# Host-only tests. Generated data stays under build.nosync; no block devices.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="$root/build.nosync/store-host"
idf="${IDF_PATH:-$root/.idf/esp-idf}"  # the ESP-IDF this shell activated, else the one tools/setup.sh linked
mkdir -p "$out"
python3 "$here/make_fixtures.py" "$out"
# The read-only store paths in both FatFs configurations: normal (read-write FatFs, writes only inside the file
# manager's window, never in these tests) and recovery (-DTD_RECOVERY_ONLY: read-only FatFs, no write code at all).
for config in normal recovery; do
    def=""
    [ "$config" = normal ] || def="-DTD_RECOVERY_ONLY"
    for mode in plain sanitized; do
        san=""
        [ "$mode" = plain ] || san="-fsanitize=address,undefined -fno-omit-frame-pointer"
        cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
           $def $san -I"$here/stubs" -I"$here/../include" \
           -I"$here/../../td_board/include" -I"$here/../fatfs" \
           -I"$idf/components/json/cJSON" \
           "$here/test_store.c" "$here/../td_store.c" "$here/../td_extents.c" "$here/stubs/sha256_host.c" \
           "$here/../fatfs/ff.c" "$here/../fatfs/ffunicode.c" \
           "$idf/components/json/cJSON/cJSON.c" -o "$out/store-$config-$mode"
        for fmt in fat32 exfat fat32-mbr exfat-mbr fat32-gpt exfat-gpt; do
            "$out/store-$config-$mode" "$out/$fmt.img"
        done
        cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
           $def $san -I"$here/stubs" -I"$here/../include" \
           -I"$here/../../td_board/include" -I"$here/../fatfs" \
           -I"$idf/components/json/cJSON" \
           "$here/test_borrow_reuse.c" "$here/../td_extents.c" "$here/stubs/sha256_host.c" \
           "$here/../fatfs/ff.c" "$here/../fatfs/ffunicode.c" \
           "$idf/components/json/cJSON/cJSON.c" -o "$out/borrow-reuse-$config-$mode"
        for fmt in fat32 exfat; do
            "$out/borrow-reuse-$config-$mode" "$out/$fmt.img"
        done
    done
done
# Symbol checks (macOS nm prefixes C symbols with '_'). Normal: the td_rw_ write API is there (the file manager's),
# and no formatter, partitioner, pre-allocation or erase path. Recovery: no FatFs or card write symbol at all.
syms() { nm "$1" | awk '{print $NF}' | sed 's/^_//'; }
normal="$(syms "$out/store-normal-plain")"
for need in td_rw_f_write td_rw_f_sync td_rw_f_rename td_rw_f_unlink td_rw_f_mkdir td_rw_disk_write td_rw_f_hold \
            td_rw_f_rename_finish; do
    if ! grep -qx "$need" <<<"$normal"; then
        printf 'normal config: missing %s\n' "$need" >&2
        exit 1
    fi
done
if grep -E '(^|_)f_(mkfs|fdisk|expand)$|^sdmmc_erase|^td_store_seed$|^td_sd_seedwrite$' <<<"$normal"; then
    printf '%s\n' 'normal config: unexpected formatter/erase/seed dependency' >&2
    exit 1
fi
recovery="$(syms "$out/store-recovery-plain")"
rw='(^|_)f_(write|sync|unlink|rename|mkdir|truncate|chmod|utime|mkfs|fdisk|expand|hold|rename_finish)$'
if grep -E "^td_rw_|disk_write|cardwrite|seedwrite|^sdmmc_write|^sdmmc_erase|$rw" <<<"$recovery"; then
    printf '%s\n' 'recovery config: unexpected write/erase dependency' >&2
    exit 1
fi
printf '%s\n' 'PASS store symbols: normal has the td_rw_ write API and no formatter/erase/seed;' \
    '  recovery has no write symbol'
