#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
echo "INFO: preparing Motion Estimation profile=$2"
python3 -B "$here/prepare.py" "$1" "$2"
bash "$here/build_opencv.sh" "$1/pose-deps" "$3"
