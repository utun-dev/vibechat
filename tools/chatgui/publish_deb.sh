#!/usr/bin/env bash
# Загружает готовый Release DEB через FTP с TLS, используя локальный ftp.txt.
set -euo pipefail
cd "$(dirname "$0")"

if (( $# )); then
    echo "Usage: $0 (create the package first with ./package_deb.sh)" >&2
    exit 1
fi
if [[ ! -s build/chatgui_version.txt ]]; then
    echo "ERROR: shared Release build metadata is missing; run ./package_deb.sh first" >&2
    exit 1
fi
read -r version < build/chatgui_version.txt
architecture=$(dpkg --print-architecture)
deb="build/installer/vibechat_${version}_${architecture}.deb"
if [[ ! -s "$deb" ]]; then
    echo "ERROR: DEB package not found: $deb; run ./package_deb.sh first" >&2
    exit 1
fi
if [[ $(dpkg-deb -f "$deb" Package) != vibechat || $(dpkg-deb -f "$deb" Version) != "$version" ||
      $(dpkg-deb -f "$deb" Architecture) != "$architecture" ]]; then
    echo "ERROR: invalid VibeChat DEB metadata: $deb" >&2
    exit 1
fi
exec bash ../../html/publish_download.sh "$deb" 'Скачать DEB' --key "vibechat_${architecture}.deb" --keep-parts --ftp
