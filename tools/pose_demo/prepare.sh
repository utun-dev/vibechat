#!/usr/bin/env bash
# Самостоятельный Linux-демонстратор. Окружение и веса находятся вне исходников.
set -euo pipefail
trap 'echo "ERROR: pose demo setup failed at line $LINENO" >&2' ERR
if [[ $# -lt 1 || $# -gt 2 || $1 != /* || ( $# == 2 && $2 != quality && $2 != detail && $2 != 3d ) ]]; then
    echo "Usage: $0 /absolute/path/to/pose-runtime [quality|detail|3d]" >&2
    exit 2
fi
root=$1
mkdir -p "$root/models"
if [[ ! -x "$root/venv/bin/python" ]]; then
    uv venv --python 3.12 "$root/venv"
fi
uv pip install --python "$root/venv/bin/python" numpy==2.5.5 openvino==2026.5.1 opencv-python==5.1.0.95
work=$(mktemp -d)
trap 'rm -f -- "$work/part" "$work/archive.zip"; rmdir -- "$work"' EXIT
fetch_pose_weights() {
    local model="$root/models/$1" sha=$2 url=$3 archive_sha=${4:-}
    if [[ ! -f "$model" ]]; then
        echo "INFO: downloading $1"
        for attempt in {1..20}; do
            if curl --fail --location --show-error --continue-at - --output "$work/part" "$url"; then break; fi
            echo "WARN: $1 download $attempt interrupted, resuming" >&2
        done
        if [[ -n "$archive_sha" ]]; then
            echo "$archive_sha  $work/part" | sha256sum --check
            mv "$work/part" "$work/archive.zip"
            unzip -p "$work/archive.zip" "${5:-end2end.onnx}" > "$work/part"
        fi
        echo "$sha  $work/part" | sha256sum --check
        mv -- "$work/part" "$model"
    fi
    echo "$sha  $model" | sha256sum --check
}
fetch_pose_weights yolo26m-pose.onnx b88de24c03d876db75301642922c2fd83ae889fe4de56bd93d243c39fe309283 \
    https://huggingface.co/onnx-community/yolo26m-pose-ONNX/resolve/23490a6ab8ef37c5760a3bd1fa16175dab8e373f/onnx/model.onnx
if [[ $# == 2 ]]; then
    fetch_pose_weights yolo26x-pose.onnx 5bff1f4d49f638ab830559fcefe0560e4e9f0e82d861ef2d929114ef48d5c37c \
        https://huggingface.co/onnx-community/yolo26x-pose-ONNX/resolve/d509b9564770d30c9cf993643b3f29b01f994a35/onnx/model.onnx
    fetch_pose_weights rtmo-l.onnx 090096ca90f29163cc4f67137dcc0cd4b2ee95ea0af11764fbfda88dd2ae1140 \
        https://download.openmmlab.com/mmpose/v1/projects/rtmo/onnx_sdk/rtmo-l_16xb16-600e_body7-640x640-b37118ce_20231211.zip \
        17b361174d759d974879f9fb46d564ae658d004bfa070e6f1c9ad275d3fd6b87
fi
if [[ ${2:-} == 3d ]]; then
    fetch_pose_weights rtmo-s.onnx d0703d40d19f3921da51ae725402d5fdae4d2478c7442072d3101bd396f370d8 \
        https://download.openmmlab.com/mmpose/v1/projects/rtmo/onnx_sdk/rtmo-s_8xb32-600e_body7-640x640-dac2bf74_20231211.zip \
        3da7ad88b209f9da8be87ba5c325610639af04de3b5c8a96649b98cd9e2848a2
    fetch_pose_weights pose-heavy.tflite a0fe0e6cbaeb36b6075fe520cfca38b0e212b258b6c4c6caf407c7ef5e3ff55c \
        https://storage.googleapis.com/mediapipe-models/pose_landmarker/pose_landmarker_heavy/float16/1/pose_landmarker_heavy.task \
        64437af838a65d18e5ba7a0d39b465540069bc8aae8308de3e318aad31fcbc7b pose_landmarks_detector.tflite
fi
if [[ ${2:-} == detail ]]; then
    fetch_pose_weights rtmpose-x.onnx df0c0fa91e9870b1515dcaff741fd76cc753dcfb12786862f61b243bae81cd52 \
        https://download.openmmlab.com/mmpose/v1/projects/rtmposev1/onnx_sdk/rtmpose-x_simcc-body7_pt-body7_700e-384x288-71d7b7e9_20230629.zip \
        1174dd5ccf780501835017eb7376a93fc202238457549a8af8f6aa6d44ae548a '*/end2end.onnx'
fi
install -d "$root/app"
source_dir=$(cd "$(dirname "$0")" && pwd)
for file in viewer.py model.py tracker.py motion.py overlay.py benchmark.py test_pose.py; do
    install -m 644 "$source_dir/$file" "$root/app/$file"
done
install -m 755 "$source_dir/pose.sh" "$root/pose"
if [[ ${2:-} == 3d ]]; then
    for file in geometry3d.py lift3d.py pair3d.py sources3d.py orbit3d.py viewer3d.py export3d.py scene.html scene.js test_pose3d.py; do
        install -m 644 "$source_dir/$file" "$root/app/$file"
    done
    ln -sfn pose "$root/pair3d"
    echo "INFO: interactive 3D pair viewer ready. Run $root/pair3d --video FILE or --rig RIG.json"
fi
if [[ $# == 2 ]]; then
    ln -sfn pose "$root/quality"
    ln -sfn pose "$root/fast"
    echo "INFO: RTMO-l and dual model viewers ready. Run $root/fast or $root/quality with --video FILE"
fi
if [[ ${2:-} == detail ]]; then
    ln -sfn pose "$root/detail"
    echo "INFO: RTMPose-X refinement ready. Run $root/detail with --video FILE"
fi
echo "INFO: ready. Run $root/pose --video FILE"
