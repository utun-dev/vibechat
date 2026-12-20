#!/usr/bin/env bash
# Офлайн-экспорт с постоянной частотой кадров. Исходник не меняем, существующий файл не заменяем.
set -euo pipefail
if (( $# < 2 || $# > 4 )); then
    echo "Usage: $0 input output.mp4 [auto|1|2|4|amt] [slow|smooth]" >&2
    exit 2
fi
input=$1
output=$2
model=${3:-auto}
mode=${4:-slow}
helper=${VIBECHAT_MOTION_BIN:-"$(dirname "$0")/../build/vibechat-motion"}
if [[ ! -x "$helper" ]]; then echo "Missing helper: $helper" >&2; exit 1; fi
if [[ -e "$output" ]]; then echo "File exists: $output" >&2; exit 1; fi
mapfile -t meta < <(ffprobe -v error -select_streams v:0 -show_entries stream=width,height,avg_frame_rate:stream_side_data=rotation \
    -of default=nw=1:nk=1 "$input")
if (( ${#meta[@]} < 3 )) || [[ ! ${meta[2]} =~ ^[1-9][0-9]*/[1-9][0-9]*$ ]]; then
    echo "Cannot determine frame rate of $input" >&2
    exit 1
fi
w=${meta[0]} h=${meta[1]} fps=${meta[2]} rotation=${meta[3]:-0}
if (( rotation % 180 != 0 )); then w=${meta[1]} h=${meta[0]}; fi
case "$mode" in
    slow) factor=4; rate=$fps; audio=atempo=0.5,atempo=0.5 ;;
    smooth) factor=2; rate="$((2 * ${fps%/*}))/${fps#*/}"; audio=anull ;;
    *) echo "Unknown motion mode: $mode" >&2; exit 2 ;;
esac
echo "Rendering $mode model=$model size=${w}x$h fps=$fps -> $rate" >&2
ffmpeg -v error -nostdin -i "$input" -map 0:v:0 -vf "fps=$fps,scale=$w:$h" -pix_fmt rgb24 -f rawvideo - |
    "$helper" "$w" "$h" "$factor" "$model" "${VIBECHAT_MOTION_GPU:--1}" |
    ffmpeg -v error -nostdin -n -f rawvideo -pixel_format rgb24 -video_size "${w}x$h" -framerate "$rate" -i - -i "$input" \
        -map 0:v:0 -map '1:a:0?' -af "$audio" -c:a aac -c:v libx264 -preset veryfast -crf 17 -pix_fmt yuv420p -movflags +faststart "$output"
