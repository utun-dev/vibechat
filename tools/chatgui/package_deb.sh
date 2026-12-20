#!/usr/bin/env bash
# DEB из общего Release. build_nix.sh подключает функции после выбора профиля.
# Прямой запуск передаёт аргументы build_nix.sh --deb, --check проверяет только инструменты.

package_deb_check() {
    local tool cmake_version
    [[ $(uname -s) = Linux && -z ${MSYSTEM:-} ]] || { echo "ERROR: DEB packaging requires Linux" >&2; return 1; }
    for tool in cmake cpack dpkg dpkg-deb dpkg-shlibdeps dpkg-query file objdump readelf python3 appstreamcli flock; do
        command -v "$tool" >/dev/null || {
            echo "ERROR: missing DEB build tool: $tool; run build_nix.sh --full --deb to install build dependencies" >&2
            return 1
        }
    done
    cmake_version=$(cmake --version)
    if [[ ! "$cmake_version" =~ version[[:space:]]([0-9]+)\.([0-9]+) ]] ||
       (( BASH_REMATCH[1] < 3 || (BASH_REMATCH[1] == 3 && BASH_REMATCH[2] < 21) )); then
        echo "ERROR: DEB packaging requires CMake 3.21 or newer" >&2; return 1
    fi
    echo "INFO: DEB packaging tools ready"
}

package_deb_create() (
    local build_dir=$1 version architecture name staging candidate artifact dependencies
    read -r version < "$build_dir/chatgui_version.txt"
    architecture=$(dpkg --print-architecture)
    name="vibechat_${version}_${architecture}.deb"
    artifact="$build_dir/installer/$name"
    if [[ ${POSE:-off} != off ]]; then artifact="${artifact%.deb}-pose-$POSE.deb"; fi
    mkdir -p -- "$build_dir/installer"
    staging=$(mktemp -d "$build_dir/installer/.deb.XXXXXXXX")
    trap 'rm -rf -- "$staging"' EXIT

    echo "INFO: packaging $build_dir/vibechat for $architecture with bundled libraries and system dependencies"
    cpack --config "$build_dir/CPackConfig.cmake" -G DEB -C Release -B "$staging"
    candidate="$staging/$name"
    if [[ ! -s "$candidate" || $(dpkg-deb -f "$candidate" Package) != vibechat ||
          $(dpkg-deb -f "$candidate" Version) != "$version" || $(dpkg-deb -f "$candidate" Architecture) != "$architecture" ]]; then
        echo "ERROR: CPack did not produce a valid $name in $staging" >&2; return 1
    fi
    dependencies=$(dpkg-deb -f "$candidate" Depends)
    mv -Tf -- "$candidate" "$artifact"
    echo "INFO: DEB system dependencies: $dependencies"
    echo "INFO: DEB ready: $artifact"
    echo "INFO: install with: sudo apt install \"$artifact\""
)

if [[ ${BASH_SOURCE[0]} = "$0" ]]; then
    set -euo pipefail
    if [[ $# = 1 && $1 = --check ]]; then
        package_deb_check
    else
        exec bash "$(dirname -- "$0")/build_nix.sh" --deb "$@"
    fi
fi
