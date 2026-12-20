"""Размеры очередей ограничителей tc. По одному сокету на namespace вместо запуска tc на каждый интерфейс."""
from collections import defaultdict
import os
import socket
import struct


def records(data, header):
    """Netlink-сообщения и вложенные атрибуты выровнены по 4 байтам."""
    offset = 0
    size = struct.calcsize(header)
    while offset < len(data):
        length, kind, *rest = struct.unpack_from(header, data, offset)
        if length < size or length > len(data) - offset:
            raise ValueError(f"invalid netlink record at {offset}, size={length}")
        yield kind, data[offset + size:offset + length]
        offset += (length + 3) & ~3


def qdiscs(sock):
    # RTM_GETQDISC, NLM_F_REQUEST | NLM_F_DUMP, пустой tcmsg.
    sock.send(struct.pack("=IHHII20x", 36, 38, 0x301, 1, 0))
    while True:
        for kind, body in records(sock.recv(65536), "=IHHII"):
            if kind == 3:  # NLMSG_DONE
                if body and struct.unpack_from("=i", body)[0]:
                    raise RuntimeError("qdisc dump interrupted")
                return
            if kind != 36:  # RTM_NEWQDISC
                raise RuntimeError(f"unexpected netlink response {kind}: {body[:4]!r}")
            index, _, parent = struct.unpack_from("=iII", body, 4)
            if parent != 0xffffffff:
                continue
            attrs = dict(records(body[20:], "=HH"))
            if attrs.get(1) != b"tbf\0":
                continue
            stats = dict(records(attrs[7], "=HH"))  # TCA_STATS2
            packets, backlog, drops = struct.unpack_from("=III", stats[3])
            yield index, packets, backlog, drops


def setup(stack, net, nodes):
    interfaces = defaultdict(dict)
    for name, client in nodes.items():
        interfaces[name]["eth0"] = name, "up"
        interfaces[client.node.nat or "r" + client.node.country]["p" + name] = name, "down"
    sockets = []
    with open("/proc/self/ns/net") as home:
        for namespace, devices in interfaces.items():
            net.prefix(namespace)
            keeper, _ = net.namespaces[namespace]
            with open(f"/proc/{keeper.pid}/ns/net") as target:
                try:
                    os.setns(target.fileno(), os.CLONE_NEWNET)
                    sock = stack.enter_context(socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, socket.NETLINK_ROUTE))
                    sock.settimeout(1)
                    sockets.append((sock, {socket.if_nametoindex(dev): key for dev, key in devices.items()}))
                finally:
                    os.setns(home.fileno(), os.CLONE_NEWNET)
    log = stack.enter_context((net.directory / "inflight-qdisc.csv").open("w"))
    log.write("t,node,side,packets,backlog,drops\n")

    def sample(now):
        for sock, indexes in sockets:
            missing = set(indexes)
            for index, packets, backlog, drops in qdiscs(sock):
                if index in indexes:
                    node, side = indexes[index]
                    log.write(f"{now()},{node},{side},{packets},{backlog},{drops}\n")
                    missing.remove(index)
            if missing:
                raise RuntimeError(f"missing TBF for {[indexes[index] for index in missing]}")
        log.flush()

    return sample
