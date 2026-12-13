#!/usr/bin/env bash
# Link an existing ESP-IDF and the pinned TinyUSB component into the project; nothing is downloaded or installed.
#   tools/setup.sh --idf DIR --tinyusb DIR
# --idf: an ESP-IDF v5.5.5 tree (DIR/tools/idf.py), linked as .idf/esp-idf, or a bundle holding one as DIR/esp-idf
# (with its tools/, python/ and caches), linked as .idf. --tinyusb: the espressif/tinyusb 0.21.0~2 component as the
# ESP Component Registry delivers it (e.g. a project's managed_components/espressif__tinyusb), linked as
# .deps/espressif__tinyusb after its .component_hash is checked. Either option may be left out when that link exists.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
idf="" tiny=""
while [ "$#" -gt 0 ]; do
  case "$1" in
    --idf) idf="${2:?--idf needs a directory}"; shift 2 ;;
    --tinyusb) tiny="${2:?--tinyusb needs a directory}"; shift 2 ;;
    *) printf 'usage: tools/setup.sh [--idf DIR] [--tinyusb DIR]\n' >&2; exit 2 ;;
  esac
done
mkdir -p "$root/.deps" "$root/build.nosync" "$root/backup"
python3 - "$root" "$idf" "$tiny" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1]).resolve()
idf, tiny = (Path(a).expanduser().resolve() if a else None for a in sys.argv[2:])
TINYUSB_HASH = '16c8d774dab1f484d3e0c0f61105624d2424bbae864efd19818baf7b451b41e7'  # espressif/tinyusb 0.21.0~2


def link(at, target):
    if at.is_symlink():
        if at.resolve() != target.resolve():
            raise SystemExit(f'Refusing to replace the existing link {at}')
    elif at.exists():
        raise SystemExit(f'Refusing to replace the existing path {at}')
    else:
        at.parent.mkdir(parents=True, exist_ok=True)
        at.symlink_to(target, target_is_directory=True)


if idf:
    if (idf / 'tools/idf.py').is_file():
        link(root / '.idf/esp-idf', idf)
    elif (idf / 'esp-idf/tools/idf.py').is_file():
        link(root / '.idf', idf)
    else:
        raise SystemExit(f'No ESP-IDF in {idf} (tools/idf.py or esp-idf/tools/idf.py)')
if tiny:
    hash_file = tiny / '.component_hash'
    if not (tiny / 'CMakeLists.txt').is_file() or not hash_file.is_file():
        raise SystemExit(f'{tiny} is not a TinyUSB component from the registry (CMakeLists.txt, .component_hash)')
    if hash_file.read_text().strip() != TINYUSB_HASH:
        raise SystemExit('The TinyUSB component is not the pinned espressif/tinyusb 0.21.0~2 package')
    link(root / '.deps/espressif__tinyusb', tiny)
have_idf = (root / '.idf/esp-idf/tools/idf.py').is_file()
have_tiny = (root / '.deps/espressif__tinyusb/CMakeLists.txt').is_file()
print('ESP-IDF: %s; TinyUSB: %s' % ('linked' if have_idf else 'not linked (or activate ESP-IDF yourself)',
                                    'linked' if have_tiny else 'not linked: run with --tinyusb DIR'))
PY
