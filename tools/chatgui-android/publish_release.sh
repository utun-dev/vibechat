#!/bin/bash
# Публикует уже собранный подписанный APK через FTP с TLS.
set -euo pipefail
cd "$(dirname "$0")"

if (( $# )); then
    echo "Usage: $0 (create the release APK first with ./build_release.sh noinstall)" >&2
    exit 1
fi

release_dir="app/build/outputs/apk/release"
apk="$release_dir/app-release.apk"
if [[ ! -s "$apk" ]]; then
    echo "ERROR: Release APK not found: $apk; run ./build_release.sh noinstall first." >&2
    exit 1
fi

# Версия относится к готовому APK, даже если build.gradle.kts уже изменился.
version=$(python3 - "$release_dir/output-metadata.json" <<'PY'
import json
from pathlib import Path
import re
import sys

try:
    metadata = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
    output, = metadata["elements"]
    version = output["versionName"]
    if (metadata["variantName"] != "release" or output["outputFile"] != "app-release.apk"
            or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]*", version)):
        raise ValueError
except (OSError, ValueError, KeyError, TypeError):
    sys.exit("ERROR: invalid release APK metadata; run ./build_release.sh noinstall first.")
print(version)
PY
)

# Даём готовому APK имя выпуска для раздачи через split_file.py.
staging=$(mktemp -d "$release_dir/.publish.XXXXXXXX")
trap 'rm -rf -- "$staging"' EXIT
release_apk="$staging/vibe_${version}.apk"
ln -- "$apk" "$release_apk"
bash ../../html/publish_download.sh "$release_apk" 'Скачать APK' --keep-parts --ftp
