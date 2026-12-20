#!/usr/bin/env bash
# Этот файл устанавливается рядом с venv, app и models в каталоге демонстратора.
set -eu
root=$(cd -- "$(dirname -- "$0")" && pwd)
if [[ -d "$root/icd/etc/OpenCL/vendors" ]]; then
    export OCL_ICD_VENDORS="$root/icd/etc/OpenCL/vendors"
    export LD_LIBRARY_PATH="$root/icd/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
export OPENVINO_TELEMETRY_DISABLED=1 PYTHONDONTWRITEBYTECODE=1
unset PYTHONHOME PYTHONPATH QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH
if [[ -n "${DISPLAY:-}" ]]; then export QT_QPA_PLATFORM=xcb; fi
has_source=false
stride=1
for arg in "$@"; do
    case "$arg" in
        --video|--video=*) has_source=true; stride=2 ;;
        --pipe|--camera|--camera=*|--rig|--rig=*) has_source=true ;;
    esac
done
if [[ $has_source == false && -f "$root/example.mp4" ]]; then
    set -- --video "$root/example.mp4" --start "${POSE_START:-0}" "$@"
    stride=2
fi
options=(--model "$root/models/yolo26m-pose.onnx")
case "${0##*/}" in
    pair3d)
        exec "$root/venv/bin/python" "$root/app/viewer3d.py" --models "$root/models" --cache "$root/compiled" --stride "$stride" "$@"
        ;;
    fast) options=(--model "$root/models/rtmo-l.onnx" --motion predict) ;;
    quality|detail)
        options=(--model "$root/models/rtmo-l.onnx" --second-model "$root/models/yolo26x-pose.onnx" --motion predict)
        if [[ ${0##*/} == detail ]]; then
            options+=(--refine-model "$root/models/rtmpose-x.onnx")
            if [[ $stride == 2 ]]; then stride=3; fi
        fi
        options+=(--stride "$stride")
        ;;
esac
exec "$root/venv/bin/python" "$root/app/viewer.py" --cache "$root/compiled" "${options[@]}" "$@"
