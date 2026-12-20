#!/bin/sh
# Сборка Git Review из любого рабочего каталога. Для двух систем передайте --target both.
set -eu
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -x "$HOME/.local/bin/utun-build" ]; then
    exec "$HOME/.local/bin/utun-build" python3 "$script_dir/build.py" "$@"
fi
exec python3 "$script_dir/build.py" "$@"
