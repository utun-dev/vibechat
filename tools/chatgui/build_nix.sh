#!/usr/bin/env bash
# Сборка VibeChat для Linux/FreeBSD; --full устанавливает зависимости и выполняет чистую сборку.
# На Linux --deb создаёт DEB, --user-archive — архив для установки без sudo на Ubuntu 26.04 x64.
set -euo pipefail
trap 'echo "ERROR: ChatGUI build failed at line $LINENO" >&2' ERR

# ============================================================================
# build_nix.sh — ChatGUI build (Linux / FreeBSD)
#
#   ./build_nix.sh            incremental build (Release on Linux)
#   ./build_nix.sh --full     "под ключ": deps + clean + configure + build
#   ./build_nix.sh -jN        parallel jobs
#   ./build_nix.sh --tests    build and run the ChatGUI tests
#   ./build_nix.sh --asan     build with AddressSanitizer
#   ./build_nix.sh --deb      Release build + Linux DEB package (alias: --installer)
# ============================================================================

SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -f "$SRC_DIR/../../proxy.sh" ]; then
    . "$SRC_DIR/../../proxy.sh" || { echo 'ERROR: cannot load proxy.sh' >&2; exit 1; }
fi
BUILD_DIR="$SRC_DIR/build"
POSE=off

FULL=0
DEBUG=0
ASAN=0
BUILD_DEB=0
BUILD_USER=0
RUN_TESTS=0
JOBS=""

usage() {
    echo "Usage: $0 [--full] [--tests] [-jN] [--debug|--asan|--deb|--installer|--user-archive]"
    echo "  --full   install deps + clean rebuild (all-in-one)"
    echo "  -jN      parallel build jobs (default: CPU count)"
    echo "  --pose off|compact|quality  include Motion Estimation (default off)"
    echo "  --tests  build and run the ChatGUI tests with CTest"
    echo "  --debug  build Debug in build-debug"
    echo "  --asan   build with AddressSanitizer in build-asan"
    echo "  --deb    package the shared Linux Release build in build/installer"
    echo "  --installer  alias for --deb"
    echo "  --user-archive  Ubuntu 26.04 x64 archive with system libraries"
    exit 0
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --full) FULL=1 ;;
        --pose)
            [[ $# -ge 2 ]] || { echo "ERROR: expected --pose off|compact|quality" >&2; exit 1; }
            shift; POSE=$1 ;;
        --tests) RUN_TESTS=1 ;;
        --debug) DEBUG=1 ;;
        --asan) ASAN=1 ;;
        --deb|--installer) BUILD_DEB=1 ;;
        --user-archive) BUILD_USER=1 ;;
        -j)
            [[ $# -gt 1 ]] || { echo "ERROR: -j requires a positive job count" >&2; exit 1; }
            shift; JOBS=$1 ;;
        -j*) JOBS="${1#-j}" ;;
        --jobs=*) JOBS="${1#--jobs=}" ;;
        -h|--help) usage ;;
        *) echo "ERROR: unknown option: $1" >&2; exit 1 ;;
    esac
    shift
done

OS_NAME="$(uname -s)"
case "$OS_NAME" in
    Linux)   OS_ID=linux; ;;
    FreeBSD) OS_ID=bsd;   ;;
    *) echo "Unsupported OS: $OS_NAME (supported: Linux, FreeBSD)" >&2; exit 1 ;;
esac
(( DEBUG + ASAN + BUILD_DEB + BUILD_USER <= 1 )) || {
    echo "ERROR: --debug, --asan, --deb and --user-archive cannot be combined" >&2; exit 1;
}
[[ "$BUILD_DEB" = 0 || "$OS_ID" = linux ]] || { echo "ERROR: --deb requires Linux" >&2; exit 1; }
if [[ "$DEBUG" = 1 ]]; then BUILD_DIR="$SRC_DIR/build-debug"; fi
if [[ "$ASAN" = 1 ]]; then BUILD_DIR="$SRC_DIR/build-asan"; fi

if [[ "$BUILD_USER" = 1 ]]; then
    [[ "$OS_ID" = linux ]] || { echo "ERROR: --user-archive requires Linux" >&2; exit 1; }
    BUILD_DIR="$SRC_DIR/build-user"
    source /etc/os-release
    [[ "$ID" = ubuntu && "$VERSION_ID" = 26.04 && $(uname -m) = x86_64 ]] || {
        echo "ERROR: --user-archive requires Ubuntu 26.04 x64" >&2; exit 1;
    }
fi

if [ -z "$JOBS" ]; then
    if [ "$OS_ID" = linux ]; then
        JOBS="$(nproc)"
    else
        JOBS="$(sysctl -n hw.ncpu)"
    fi
fi
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || { echo "ERROR: invalid job count: $JOBS" >&2; exit 1; }

install_deps() {
    echo "[deps] installing build dependencies..."
    local -a privilege=()
    if [[ $(id -u) != 0 ]]; then
        command -v sudo >/dev/null || { echo "ERROR: installing GUI dependencies requires root or sudo" >&2; exit 1; }
        privilege=(sudo --preserve-env=http_proxy,https_proxy,HTTP_PROXY,HTTPS_PROXY,no_proxy,NO_PROXY)
    fi
    if [ "$OS_ID" = linux ]; then
        command -v apt-get >/dev/null || {
            echo "ERROR: --full installs Linux GUI dependencies through apt; install them for your distribution and omit --full" >&2
            exit 1
        }
        "${privilege[@]}" apt-get update || { echo "ERROR: apt update failed; check network access and package-manager permissions" >&2; exit 1; }
        "${privilege[@]}" apt-get install -y build-essential cmake pkg-config python3 curl tar patch dpkg-dev file binutils appstream util-linux \
            qt6-base-dev qt6-multimedia-dev qt6-image-formats-plugins qt6-tools-dev-tools qt6-translations-l10n libusb-1.0-0-dev libjpeg-dev \
            librlottie-dev zlib1g-dev libssl-dev libx11-dev libxss-dev libpipewire-0.3-dev dbus-daemon \
            libegl-dev libgles-dev libvulkan1 libxcb1-dev libxcb-shape0-dev \
            libva-dev libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev libkf6syntaxhighlighting-dev libfuse3-dev fuse3 || {
            echo "ERROR: could not install GUI dependencies; check the apt error above" >&2; exit 1;
        }
        if [[ "$BUILD_USER" = 1 || "$BUILD_DEB" = 1 || "$POSE" != off ]]; then
            "${privilege[@]}" apt-get install -y libonnxruntime-dev
        fi
        if [[ "$POSE" != off ]]; then "${privilege[@]}" apt-get install -y ninja-build python3-venv; fi
    else
        "${privilege[@]}" pkg install -y cmake gmake python3 curl qt6-base qt6-imageformats qt6-multimedia qt6-tools qt6-translations \
            rlottie openssl ffmpeg kf6-syntax-highlighting
    fi
}

SAN_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
case "$POSE" in
    off) ;;
    compact|quality) BUILD_DIR="$BUILD_DIR-pose-$POSE" ;;
    *) echo "ERROR: invalid --pose $POSE, expected off|compact|quality" >&2; exit 1 ;;
esac
CMAKE_ARGS=(-DCHATGUI_POSE="$POSE")
BUILD_TYPE=""
if [[ "$OS_ID" = linux ]]; then BUILD_TYPE=Release; fi
if (( DEBUG || ASAN )); then BUILD_TYPE=Debug; fi
DEB_MODE=OFF
USER_MODE=OFF
MOTION_MODE=OFF
if [[ "$OS_ID" = linux ]]; then MOTION_MODE=ON; fi
if (( BUILD_DEB )); then DEB_MODE=ON; fi
if (( BUILD_USER )); then USER_MODE=ON; fi
if [ "$ASAN" -eq 1 ]; then
    echo "[build] ASAN ENABLED"
    CMAKE_ARGS+=(-DCMAKE_C_FLAGS="$SAN_FLAGS" -DCMAKE_CXX_FLAGS="$SAN_FLAGS" -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address)
fi

if [[ "$BUILD_USER" = 1 ]]; then
    CMAKE_ARGS+=(-DCMAKE_PREFIX_PATH=/usr
        -DCMAKE_C_FLAGS= -DCMAKE_CXX_FLAGS= -DCMAKE_EXE_LINKER_FLAGS=)
fi
if [[ -n "$BUILD_TYPE" ]]; then CMAKE_ARGS+=(-DCMAKE_BUILD_TYPE="$BUILD_TYPE"); fi
CMAKE_ARGS+=(-DCHATGUI_BUILD_DEB="$DEB_MODE" -DCHATGUI_BUILD_USER_ARCHIVE="$USER_MODE" -DCHATGUI_MOTION="$MOTION_MODE")

if (( FULL )); then install_deps; fi
if [[ "$BUILD_DEB" = 1 ]]; then
    source "$SRC_DIR/package_deb.sh"
    package_deb_check
fi
if [[ "$OS_ID" = linux ]]; then
    command -v flock >/dev/null || { echo "ERROR: flock is required for the Linux build (util-linux)" >&2; exit 1; }
    mkdir -p -- "$BUILD_DIR"
    exec 9<"$BUILD_DIR"
    flock 9
fi
if [[ "$OS_ID" = linux && "$BUILD_USER" = 0 && $(uname -m) = x86_64 ]]; then
    source "$SRC_DIR/../build_openssl.sh"
fi

command -v python3 >/dev/null || { echo "ERROR: Python 3.9+ is required; run $0 --full to install build tools" >&2; exit 1; }
python3 "$SRC_DIR/../prepare_dependencies.py" --only common --if-needed || {
    echo "ERROR: common dependency preparation failed" >&2; exit 1;
}
if [[ "$BUILD_USER" = 0 ]]; then
    python3 "$SRC_DIR/../prepare_dependencies.py" --only rlottie --if-needed --jobs "$JOBS" || {
        echo "ERROR: desktop rlottie preparation failed" >&2; exit 1;
    }
fi

if [[ "$MOTION_MODE" = ON ]]; then
    echo "INFO: preparing video interpolation (Vulkan RIFE, jobs=$JOBS)"
    python3 "$SRC_DIR/motion/prepare.py" --build "$BUILD_DIR" -j "$JOBS" || {
        echo "ERROR: video interpolation preparation failed" >&2; exit 1;
    }
fi

if [[ "$POSE" != off ]]; then
    [[ "$MOTION_MODE" = ON ]] || { echo "ERROR: pose requires Linux or Windows" >&2; exit 1; }
    bash "$SRC_DIR/pose/prepare.sh" "$BUILD_DIR" "$POSE" "$JOBS"
fi
cache="$BUILD_DIR/CMakeCache.txt"
cache_value() { sed -n "s/^$1:[^=]*=//p" "$cache"; }

reconfigure=0
if [[ -f "$cache" ]]; then
    # FindPkgConfig кеширует отдельно пути библиотек и результат проверки пакетов (включая пути заголовков).
    while IFS='=' read -r entry library; do
        [[ -f "$library" ]] && continue
        echo "WARN: cached library missing: ${entry%:*}=$library; repeating pkg-config checks" >&2
        CMAKE_ARGS+=(-U "${entry%:*}")
        reconfigure=1
    done < <(grep '^pkgcfg_lib_.*:FILEPATH=/' "$cache")
    if (( reconfigure )); then CMAKE_ARGS+=(-U '__pkg_config_checked_*'); fi

    # find_library и find_path используют кеш без проверки файлов. Обновляем пару вместе.
    onnx_lib=$(cache_value ONNXRUNTIME_LIB)
    onnx_include=$(cache_value ONNXRUNTIME_INCLUDE_DIR)
    if [[ ( "$onnx_lib" = /* && ! -f "$onnx_lib" ) ||
          ( "$onnx_include" = /* && ! -f "$onnx_include/onnxruntime/onnxruntime_c_api.h" ) ]]; then
        echo "WARN: stale ONNX Runtime cache (library=$onnx_lib, include=$onnx_include), repeating lookup" >&2
        CMAKE_ARGS+=(-U ONNXRUNTIME_LIB -U ONNXRUNTIME_INCLUDE_DIR)
        reconfigure=1
    fi
fi

if [[ -f "$cache" && "$BUILD_DIR" = "$SRC_DIR/build" && "$BUILD_TYPE" = Release ]]; then
    # Старый --asan записывал свои флаги в общий каталог. Снимаем только значения старого скрипта.
    if [[ $(cache_value CMAKE_C_FLAGS) = "$SAN_FLAGS" && $(cache_value CMAKE_CXX_FLAGS) = "$SAN_FLAGS" &&
          $(cache_value CMAKE_EXE_LINKER_FLAGS) = -fsanitize=address ]]; then
        echo "INFO: moving legacy ASAN configuration out of the shared Release build"
        CMAKE_ARGS+=(-DCMAKE_C_FLAGS= -DCMAKE_CXX_FLAGS= -DCMAKE_EXE_LINKER_FLAGS=)
        reconfigure=1
    fi
fi
if [[ ! -f "$cache" || "$FULL" = 1 || $(cache_value CHATGUI_BUILD_DEB) != "$DEB_MODE" ||
      $(cache_value CHATGUI_BUILD_USER_ARCHIVE) != "$USER_MODE" || $(cache_value CHATGUI_POSE) != "$POSE" || $(cache_value CHATGUI_MOTION) != "$MOTION_MODE" ||
      ( -n "$BUILD_TYPE" && $(cache_value CMAKE_BUILD_TYPE) != "$BUILD_TYPE" ) || "$reconfigure" = 1 ]]; then
    echo "INFO: configuring $BUILD_DIR profile=${BUILD_TYPE:-default} deb=$DEB_MODE"
    cmake -S "$SRC_DIR" -B "$BUILD_DIR" "${CMAKE_ARGS[@]}"
fi

BUILD_ARGS=(--parallel "$JOBS")
if [[ -n "$BUILD_TYPE" ]]; then BUILD_ARGS+=(--config "$BUILD_TYPE"); fi
if (( FULL )); then BUILD_ARGS+=(--clean-first); fi
BUILD_TARGETS=(vibechat vibechat_licenses)
if (( BUILD_DEB )); then BUILD_TARGETS=(vibechat chatgui_icon_png); fi
if (( BUILD_USER )); then BUILD_TARGETS=(vibechat); fi
if (( RUN_TESTS )); then
    BUILD_TARGETS=(all)
    if (( BUILD_DEB )); then BUILD_TARGETS+=(chatgui_icon_png); fi
fi
echo "INFO: building ${BUILD_TARGETS[*]} (tests=$RUN_TESTS, jobs=$JOBS)"
cmake --build "$BUILD_DIR" "${BUILD_ARGS[@]}" --target "${BUILD_TARGETS[@]}"

if (( RUN_TESTS )); then
    TEST_ARGS=(--output-on-failure)
    if [[ -n "$BUILD_TYPE" ]]; then TEST_ARGS+=(-C "$BUILD_TYPE"); fi
    echo "INFO: running ChatGUI tests in $BUILD_DIR"
    (cd "$BUILD_DIR" && ctest "${TEST_ARGS[@]}") || {
        result=$?
        echo "ERROR: ChatGUI tests failed (exit=$result); see $BUILD_DIR/Testing/Temporary/LastTest.log" >&2
        exit "$result"
    }
fi

if [[ "$BUILD_DEB" = 1 ]]; then
    package_deb_create "$BUILD_DIR"
elif [[ "$BUILD_USER" = 1 ]]; then
    python3 "$SRC_DIR/installer/package_user.py" "$BUILD_DIR"
fi

echo ""
if [ "$ASAN" -eq 1 ]; then
    echo "OK. Run: ASAN_OPTIONS=detect_leaks=1:halt_on_error=0 $BUILD_DIR/vibechat"
else
    echo "OK. Run: $BUILD_DIR/vibechat"
fi
