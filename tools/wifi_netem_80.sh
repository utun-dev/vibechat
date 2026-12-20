#!/usr/bin/env bash
exec "$(dirname -- "$0")/wifi_netem.sh" "${1-80}" "${2-1.0}" "${@:3}"
