#!/usr/bin/env bash
exec "$(dirname -- "$0")/wifi_netem.sh" off "$@"
