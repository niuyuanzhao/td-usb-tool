# ESP-IDF activation for this project: `source env.sh`. Either ESP-IDF linked at .idf (tools/setup.sh --idf DIR: an
# ESP-IDF tree, or a bundle that keeps esp-idf/, tools/, python/ and caches together), or an ESP-IDF this shell has
# already activated (its export.sh sourced: IDF_PATH set, idf.py on PATH).
if [ -n "${BASH_SOURCE[0]:-}" ]; then
    _td_env_file="${BASH_SOURCE[0]}"
elif [ -n "${ZSH_VERSION:-}" ]; then
    _td_env_file="${(%):-%x}"
else
    _td_env_file="$0"
fi
TD_ROOT="$(cd "$(dirname "$_td_env_file")" && pwd)"
unset _td_env_file
export TD_ROOT
export PYTHONDONTWRITEBYTECODE=1
if [ -f "$TD_ROOT/.idf/esp-idf/tools/idf.py" ]; then
    export IDF_PATH="$(cd "$TD_ROOT/.idf/esp-idf" && pwd -P)"
    # A bundle also carries its tools, caches and Python; a bare ESP-IDF tree uses ESP-IDF's defaults (~/.espressif).
    if [ -d "$TD_ROOT/.idf/tools" ]; then
        export IDF_TOOLS_PATH="$TD_ROOT/.idf/tools"
        export IDF_COMPONENT_CACHE_PATH="$TD_ROOT/.idf/cache/components"
        export PIP_CACHE_DIR="$TD_ROOT/.idf/cache/pip"
    fi
    for _td_py in "$TD_ROOT"/.idf/python/*/bin; do
        [ -d "$_td_py" ] && export PATH="$_td_py:$PATH"
    done
    unset _td_py
    . "$IDF_PATH/export.sh" > /dev/null
elif [ -z "${IDF_PATH:-}" ] || ! command -v idf.py > /dev/null 2>&1; then
    echo "ESP-IDF not found: link it with tools/setup.sh --idf DIR, or source ESP-IDF's export.sh first" >&2
    return 1 2>/dev/null || exit 1
fi
# Serial targets are always explicit in flash/backup tools; never select the first port here.
