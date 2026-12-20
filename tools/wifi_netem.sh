#!/usr/bin/env bash
# Симметрично добавляет задержку и случайные потери пакетам Linux Wi-Fi.

export LC_ALL=C

fail() {
    printf 'wifi_netem: ошибка: %s\n' "$*" >&2
    exit 1
}

if [[ ${1-} == --help || ${1-} == -h ]]; then
    cat <<'EOF'
wifi_netem.sh [добавка_к_RTT_мс [потери_%]]  — по умолчанию 40 мс и 0.5%
wifi_netem.sh off                      — снять netem, установленный скриптом

Половина задержки и полный процент потерь применяются в каждом направлении.
Например: sudo ./tools/wifi_netem.sh 60 1.5
Если Wi-Fi интерфейсов несколько, задайте нужный через WIFI_IFACE:
sudo WIFI_IFACE=wlan0 ./tools/wifi_netem.sh 60ms 1.5%
EOF
    exit
fi

if [[ ${1-} == off ]]; then
    [[ $# == 1 ]] || fail 'режим off не принимает задержку и потери'
    mode=off
else
    [[ $# -le 2 ]] || fail 'ожидаются задержка и потери (см. --help)'
    mode=on
    rtt=${1-40}
    loss=${2-0.5}
    rtt=${rtt%ms}
    loss=${loss%\%}
    number='^[0-9]+([.][0-9]+)?$'
    [[ $rtt =~ $number ]] || fail "неверная добавка к RTT в мс: $rtt"
    [[ $loss =~ $number ]] || fail "неверные потери в процентах: $loss"
    delay=$(awk -v ms="$rtt" 'BEGIN { printf "%.15g", ms / 2 }') || fail "не удалось разделить задержку $rtt мс"
fi

for tool in ip tc; do
    command -v "$tool" >/dev/null || fail "команда $tool не найдена (нужен iproute2)"
done

is_wifi() {
    [[ -d $1/wireless || -e $1/phy80211 ]]
}

iface=${WIFI_IFACE-}
if [[ -n $iface ]]; then
    [[ $iface != */* ]] && is_wifi "/sys/class/net/$iface" || fail "интерфейс '$iface' не найден или не является Wi-Fi"
else
    interfaces=()
    for path in /sys/class/net/*; do
        if is_wifi "$path"; then
            interfaces+=("${path##*/}")
        fi
    done
    case ${#interfaces[@]} in
        0) fail 'Wi-Fi интерфейс не найден' ;;
        1) iface=${interfaces[0]} ;;
        *) fail "найдено несколько Wi-Fi интерфейсов (${interfaces[*]}), укажите WIFI_IFACE" ;;
    esac
fi

# Входящие пакеты идут через выделенный IFB. Блок ingress и имя IFB привязаны к ifindex Wi-Fi.
link=$(ip -o link show dev "$iface") || fail "не удалось прочитать параметры интерфейса $iface"
ifindex=${link%%:*}
ifb=ifbwn$ifindex
block=$((0x7e010000 + ifindex))
group=32257
handle=7e01:
root_qdisc=$(tc qdisc show dev "$iface" root) || fail "не удалось прочитать корневую очередь на $iface"
ingress_qdisc=$(tc qdisc show dev "$iface" ingress) || fail "не удалось прочитать входящую очередь на $iface"
ifb_links=$(ip -o link show group "$group" type ifb) || fail 'не удалось прочитать интерфейсы IFB'
own_root=false
own_ingress=false
own_ifb=false
[[ $root_qdisc == "qdisc netem $handle root "* ]] && own_root=true
[[ $ingress_qdisc == "qdisc ingress ffff: parent ffff:fff1 ingress_block $block "* ]] && own_ingress=true
[[ $ifb_links == *" $ifb: "* ]] && own_ifb=true

disable_netem() {
    if $own_ingress; then
        tc qdisc del dev "$iface" ingress_block "$block" ingress || fail "не удалось снять входящую очередь с $iface"
    fi
    if $own_ifb; then
        ip link del dev "$ifb" || fail "не удалось удалить IFB $ifb для $iface"
    fi
    if $own_root; then
        tc qdisc del dev "$iface" root handle "$handle" || fail "не удалось снять исходящую очередь с $iface"
    fi
}

abort_apply() {
    printf 'wifi_netem: ошибка: %s на %s (IFB %s). Снимаю настройки netem этого скрипта.\n' "$1" "$iface" "$ifb" >&2
    disable_netem
    exit 1
}

if [[ $mode == off ]]; then
    if $own_root || $own_ingress || $own_ifb; then
        disable_netem
        printf 'wifi_netem: %s: netem выключен\n' "$iface"
    else
        printf 'wifi_netem: %s: netem этого скрипта не включён\n' "$iface"
    fi
    exit
fi

if [[ -n $root_qdisc && $root_qdisc != qdisc\ *\ 0:\ root\ * ]] && ! $own_root; then
    fail "на $iface уже настроена другая корневая очередь: $root_qdisc"
fi
filters=
if $own_ingress; then
    filters=$(tc filter show block "$block") || fail "не удалось прочитать фильтры входящей очереди на $iface"
    if [[ -n $filters && $filters != *"mirred (Egress Redirect to device $ifb)"* ]]; then
        fail "в блоке $block на $iface перенаправление не ведёт на $ifb, снимите настройки через off"
    fi
else
    [[ -z $ingress_qdisc ]] || fail "на $iface уже настроена другая входящая очередь: $ingress_qdisc"
    qdiscs=$(tc qdisc show) || fail 'не удалось проверить занятость блока входящей очереди'
    if [[ $qdiscs == *"_block $block "* ]]; then
        fail "блок входящей очереди $block для $iface уже занят"
    fi
fi

new_ifb=false
if ! $own_ifb; then
    ip link add dev "$ifb" group "$group" type ifb || fail "не удалось создать IFB $ifb для $iface"
    own_ifb=true
    new_ifb=true
fi

netem=(root handle "$handle" netem delay "${delay}ms" loss "${loss}%")
if ! tc qdisc replace dev "$ifb" "${netem[@]}"; then
    if $new_ifb; then
        ip link del dev "$ifb" || fail "не удалось удалить IFB $ifb после ошибки настройки входящей очереди"
    fi
    fail "не удалось настроить входящую очередь на $ifb (задержка ${delay} мс, потери ${loss}%)"
fi
ip link set dev "$ifb" up || abort_apply 'не удалось поднять IFB'
if ! $own_ingress; then
    tc qdisc add dev "$iface" ingress_block "$block" ingress || abort_apply 'не удалось создать входящую очередь'
    own_ingress=true
fi
if [[ -z $filters ]]; then
    tc filter add block "$block" pref 1 matchall skip_hw action mirred egress redirect dev "$ifb" ||
        abort_apply 'не удалось направить входящие пакеты на IFB'
fi
tc qdisc replace dev "$iface" "${netem[@]}" || abort_apply 'не удалось настроить исходящую очередь'
printf 'wifi_netem: %s: +%s мс к RTT, по %s мс и %s%% потерь в каждом направлении (вход через %s)\n' \
    "$iface" "$rtt" "$delay" "$loss" "$ifb"
