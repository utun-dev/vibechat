# Общая точка входа для тестов tcp_proxy_full. Подключать до первой настройки сети.
# PID namespace убирает оставшиеся процессы вместе с сетью даже при аварии сценария.
proxy_host_snapshot() {
    readlink /proc/self/ns/net || return 1
    sysctl -n net.ipv4.conf.all.rp_filter || return 1
    ip -4 rule show || return 1
    # table all работает и на хосте без таблицы 100.
    ip -4 -N route show table all | awk '/ table 100( |$)|10\.200\.100\.0\/24|dev tun_test_proxy( |$)/' || return 1
    iptables -w 3 -t nat -S
}

if (( EUID != 0 )); then
    echo "ERROR: tcp_proxy_full requires root for unshare, TUN and iptables" >&2
    exit 1
fi

if [[ ${1:-} != --proxy-child ]]; then
    parent_net=$(readlink /proc/self/ns/net)
    before=$(proxy_host_snapshot)
    rc=0
    unshare --net --pid --fork --mount-proc --kill-child bash "$0" --proxy-child "$parent_net" || rc=$?
    after=$(proxy_host_snapshot)
    if [[ $before != "$after" ]]; then
        echo "ERROR: parent network configuration changed during $0" >&2
        diff -u <(echo "$before") <(echo "$after") >&2 || true
        exit 1
    fi
    echo "Parent network $parent_net unchanged (test rc=$rc)"
    exit "$rc"
fi

child_net=$(readlink /proc/self/ns/net)
if [[ $$ != 1 || -z ${2:-} || $child_net == "$2" ]]; then
    echo "ERROR: refusing to configure an unisolated network ($child_net)" >&2
    exit 1
fi
echo "Isolated network $child_net (parent $2)"
shift 2
ip link set lo up
sysctl -w net.ipv4.conf.all.rp_filter=0
ip rule add fwmark 1 priority 199 table 100

UTUN_BIN="$SCRIPT_DIR/../../utun"
LOG_DIR="$SCRIPT_DIR/log"
[ -x "$UTUN_BIN" ] || { echo "ERROR: utun not found. Build first." >&2; exit 1; }

setup_tun_route() {
    for i in $(seq 1 60); do
        if [ -e "/proc/sys/net/ipv4/conf/tun_test_proxy/rp_filter" ]; then
            sysctl -w net.ipv4.conf.tun_test_proxy.rp_filter=0
            ip route replace 10.200.100.0/24 dev tun_test_proxy table 100
            ip route replace 10.200.100.0/24 dev tun_test_proxy          # main table anti-martian
            echo "  tun route ready (${i}x0.3s)"
            return 0
        fi
        sleep 0.3
    done
    echo "ERROR: tun_test_proxy not found after 18s" >&2
    return 1
}

wait_for_etcp() {
    for i in $(seq 1 40); do
        grep -q "Connection UP" "$LOG_DIR/exit_utun.log" 2>/dev/null \
            && grep -q "Connection UP" "$LOG_DIR/intermediate_utun.log" 2>/dev/null \
            && grep -q "Connection UP" "$LOG_DIR/client_utun.log" 2>/dev/null \
            && return 0
        sleep 0.5
    done
    return 1
}

# Сеть уничтожается при выходе. Завершаем узлы штатно, чтобы они успели сбросить логи.
cleanup() {
    echo "=== Cleanup ==="
    local pid
    for pid in "${proxy_pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${proxy_pids[@]}"; do wait "$pid" 2>/dev/null || true; done
}

# client.conf подключает клиента к intermediate, который соединяется с exit.
start_proxy_nodes() {
    local node
    proxy_pids=("$SERVER_PID")
    trap cleanup EXIT
    for node in exit intermediate client; do
        echo "Starting utun $node ..."
        "$UTUN_BIN" -c "$SCRIPT_DIR/$node.conf" -f -l "$LOG_DIR/${node}_utun.log" >"$LOG_DIR/${node}_stdout.log" 2>&1 &
        proxy_pids+=("$!")
    done
    setup_tun_route
    echo "Waiting for ETCP connection ..."
    wait_for_etcp || { echo "ERROR: ETCP timeout"; tail -20 "$LOG_DIR/client_utun.log"; exit 1; }
    echo "ETCP ready"
    sleep 1
}
