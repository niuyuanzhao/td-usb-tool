#!/usr/bin/env bash
# Crash-consistency harness for the file manager (tests/crash_fm.c): every in-order cut point of each scenario
# (model a, must pass) plus DROPS random lost-write subsets per cut (model b, reported), judged by fatcheck.py.
# Images are regular files under build.nosync; never a device. Then, if macOS can attach an image without root and
# without mounting it (hdiutil attach -nomount -readonly), /sbin/fsck_msdos -n or /sbin/fsck_exfat -n judges each
# scenario's final state (must be OK) and one mid-cut state after the reboot's cleanup, cross-checking fatcheck.py.
#   run_crash.sh [DROPS]        (default 2; TD_CRASH_FSCK=0 skips the fsck cross-check)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="$root/build.nosync/crash-host"
drops="${1:-2}"
mkdir -p "$out/mkfs"
idf="${IDF_PATH:-$root/.idf/esp-idf}"  # the ESP-IDF this shell activated, else the one tools/setup.sh linked
for n in ff.c ff.h ffunicode.c diskio.h ffconf.h; do cp "$here/../fatfs/$n" "$out/mkfs/$n"; done
sed -i.bak 's/^#define FF_USE_MKFS 0 .*/#define FF_USE_MKFS 1/' "$out/mkfs/ffconf.h"
grep -q '^#define FF_USE_MKFS 1$' "$out/mkfs/ffconf.h"
cc -std=gnu11 -O1 -g -w -I"$out/mkfs" "$here/mkimg.c" "$out/mkfs/ff.c" "$out/mkfs/ffunicode.c" -o "$out/mkimg"
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations -Wno-unused-function \
   -fsanitize=address,undefined -fno-omit-frame-pointer \
   -I"$here/stubs" -I"$here/../include" -I"$here/.." -I"$here/../../td_board/include" -I"$here/../fatfs" \
   -I"$idf/components/json/cJSON" "$here/crash_fm.c" "$here/../td_fm.c" "$here/../td_extents.c" \
   "$here/stubs/sha256_host.c" "$here/../fatfs/ff.c" "$here/../fatfs/ffunicode.c" "$idf/components/json/cJSON/cJSON.c" \
   -o "$out/crash_fm"
export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1}" UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1}"
scenarios=(new replace-same replace-larger replace-smaller rm-file rm-dir mkdir mv-within mv-dir-across mv-case-only
           resume-after-cut)
rm -f "$out"/*.img "$out"/*.work "$out"/*.log
: > "$out/results.txt"
status=0
for spec in fat16:sfd:32 fat32:sfd:64 exfat:sfd:64 exfat:gpt:64; do
    IFS=: read -r fmt layout mib <<<"$spec"
    base="$out/$fmt-$layout.img"
    "$out/mkimg" "$base" "$fmt" "$layout" "$mib"
    "$out/crash_fm" prep "$base" "$fmt"
    seed=1
    for s in "${scenarios[@]}"; do
        if ! "$out/crash_fm" run "$base" "$fmt" "$s" "$drops" "$seed" "$here/fatcheck.py" >> "$out/results.txt"; then
            status=1
        fi
        seed=$((seed + 1))
    done
done
grep -v '^JSON' "$out/results.txt" | grep 'model a' || true
python3 -I - "$out/results.txt" <<'PY'
import json, sys
rows = [json.loads(l[5:]) for l in open(sys.argv[1]) if l.startswith('JSON ')]
tot = {'a': {}, 'b': {}}
for r in rows:
    for m in 'ab':
        for k, v in r[m].items():
            tot[m][k] = tot[m].get(k, 0) + v
writes = sum(r['writes'] for r in rows)
a, b = tot['a'], tot['b']
print(f"crash harness: {len(rows)} scenario runs, {writes} recorded sector writes")
print(f"  model a (in-order cuts): {a['states']} states; reboot failed {a['reboot_fail']}, content neither old nor new "
      f"{a['content']}, severe structure problems {a['severe']}, inconsistent while clean {a['inconsistent_clean']}, "
      f"final state not clean {a['final_bad']}; dirty-marked states {a['dirty_states']} (lost clusters in "
      f"{a['lost']}, FATs differing in {a['fat_mismatch']}, orphan entries in {a['orphans']}: all while dirty)")
print(f"  model b (lost writes within a flush epoch): {b['states']} states; reboot failed {b['reboot_fail']}, "
      f"content {b['content']}, severe {b['severe']}, inconsistent while clean {b['inconsistent_clean']} "
      "(reported only)")
bad = a['reboot_fail'] + a['content'] + a['severe'] + a['inconsistent_clean'] + a['final_bad']
print('PASS crash model a' if bad == 0 and rows else 'FAIL crash model a')
sys.exit(1 if bad or not rows else 0)
PY
[ "$status" = 0 ] || exit 1
if [ "${TD_CRASH_FSCK:-1}" = 0 ]; then
    printf '%s\n' 'SKIP fsck cross-check (TD_CRASH_FSCK=0)'
    exit 0
fi
# The kept states: <base>.<scenario>.work.final.img (no cut) and .work.cut.img (the middle cut, after cleanup).
python3 -I - "$out" "$here/fatcheck.py" <<'PY'
import glob, json, os, plistlib, re, subprocess, sys
out, fatcheck = sys.argv[1], sys.argv[2]
root = os.path.join(os.path.realpath(out), '')

def attach(img):
    r = subprocess.run(['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nomount', '-readonly',
                        '-noautofsck', '-noverify', '-noautoopen', '-plist', img], capture_output=True, timeout=60)
    if r.returncode:
        return None, r.stderr.decode(errors='replace').strip()
    ents = plistlib.loads(r.stdout)['system-entities']
    disks = sorted({e['dev-entry'] for e in ents if 'dev-entry' in e}, key=len)
    whole = disks[0]
    info = plistlib.loads(subprocess.run(['hdiutil', 'info', '-plist'], capture_output=True, timeout=60).stdout)
    for im in info.get('images', []):  # the device must be the one backed by exactly this image file
        if os.path.realpath(im.get('image-path', '')) == os.path.realpath(img) and \
                any(e.get('dev-entry') == whole for e in im.get('system-entities', [])):
            return whole, ''
    subprocess.run(['hdiutil', 'detach', whole], capture_output=True, timeout=60)
    return None, 'attached device does not match the image'

def fsck(img, fs, part):
    real = os.path.realpath(img)
    assert real.startswith(root) and os.path.isfile(real), 'only synthetic images under build.nosync'
    whole, err = attach(real)
    if not whole:
        return None, err
    try:
        dev = whole.replace('/dev/disk', '/dev/rdisk') + (f's{part}' if part else '')
        tool = '/sbin/fsck_exfat' if fs == 'exfat' else '/sbin/fsck_msdos'
        r = subprocess.run([tool, '-n', dev], capture_output=True, timeout=600)
        text = (r.stdout + r.stderr).decode(errors='replace')
        # fsck_msdos returns 0 even after warnings: judge its text too. Not findings: its summary line ("Warning: N
        # files, ... free") and the FSInfo free count 0xFFFFFFFF, which the FAT spec defines as "unknown" (FSInfo
        # Sector Structure: FSI_Free_Count) and the file manager writes on purpose; fsck_msdos offers to fill it in.
        judged = re.sub(r'Warning: Free space in FSInfo block is unset \(should be \d+\)\s*Fix\?\s*: no', '', text)
        judged = re.sub(r'Warning: \d+ files?, \d+ KiB free \(\d+ clusters?\)', '', judged)
        # fsck_exfat asks this when VolumeDirty is set and the structure is fine: the dirty mark, not a finding
        judged = re.sub(r'Mark volume clean\? NO', '', judged)
        judged = re.sub(r'MARK FILE SYSTEM CLEAN\?\s*: no', '', judged)  # fsck_msdos: the same for ClnShutBit clear
        judged = re.sub(r'Warning:\s*\*+ FILE SYSTEM IS LEFT MARKED AS DIRTY \*+', '', judged)
        clean = r.returncode == 0 and not re.search(r'(?i)warning|fix\?|correct\?|corrupt|error|dirty|not cleanly',
                                                    judged)
        return clean, ' | '.join(l.strip() for l in text.splitlines() if l.strip())[:300]
    finally:
        subprocess.run(['hdiutil', 'detach', whole], capture_output=True, timeout=60)

ok = agree = runs = 0
bad = []
for img in sorted(glob.glob(os.path.join(out, '*.work.final.img')) + glob.glob(os.path.join(out, '*.work.cut.img'))):
    name = os.path.basename(img)
    fs = name.split('-')[0]
    part = 1 if '-gpt' in name else 0
    d = json.loads(subprocess.run([sys.executable, '-I', fatcheck, img], capture_output=True).stdout)
    fat_clean = not d['problems']  # the structure; the dirty mark is judged by the harness itself
    res, text = fsck(img, fs, part)
    if res is None:
        print(f'SKIP fsck cross-check: hdiutil attach failed without root/mounting: {text}')
        sys.exit(0)
    runs += 1
    final = name.endswith('.final.img')
    if final and not res:
        bad.append(f'{name}: fsck not clean on a final state: {text}')
    if res == fat_clean:
        agree += 1
    else:
        print(f'  disagree {name}: fatcheck {"clean" if fat_clean else "problems"}, '
              f'fsck {"OK" if res else "NOT OK"}: {text}')
    os.unlink(img)
print(f'fsck cross-check: {runs} images (final + mid-cut states), '
      f'fsck agrees with fatcheck on the structure of {agree}')
for b in bad:
    print('  ' + b)
print('PASS fsck cross-check' if not bad else 'FAIL fsck cross-check')
sys.exit(1 if bad else 0)
PY
