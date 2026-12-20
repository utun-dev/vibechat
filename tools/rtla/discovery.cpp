#include "discovery.h"
#include "udp.h"

#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace rtla {
namespace {

using namespace std::chrono;
using Clock = steady_clock;
constexpr auto interval = milliseconds(nameEveryMs);
constexpr auto expiry = seconds(3), reportInterval = seconds(1);

struct Interface {
    Endpoint local, broadcast;
};

std::vector<Interface> interfaces(uint16_t port) {
    std::vector<Interface> result;
    const auto add = [&](Endpoint local, unsigned prefix) {
        if (!prefix || prefix >= 31 || !local.ip[0] || local.ip[0] == 127 || local.ip[0] >= 224) return;
        for (const auto& entry : result) if (entry.local == local) return;
        auto dest = local; dest.port = port;
        for (unsigned bit = prefix; bit < 32; ++bit) dest.ip[bit / 8] |= uint8_t(128u >> (bit % 8));
        result.push_back({local, dest});
    };
#ifdef _WIN32
    ULONG length = 16384, error = ERROR_BUFFER_OVERFLOW;
    std::vector<uint8_t> buffer;
    for (unsigned i = 0; i < 3 && error == ERROR_BUFFER_OVERFLOW; ++i) {
        buffer.resize(length);
        error = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &length);
    }
    if (error == ERROR_NO_DATA) return result;
    if (error != NO_ERROR) { log("WARN", "discovery GetAdaptersAddresses error=%lu", error); return result; }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_PPP ||
            a->IfType == IF_TYPE_TUNNEL) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            const auto* sa = u->Address.lpSockaddr;
            if (sa && sa->sa_family == AF_INET) add(endpoint(*reinterpret_cast<const sockaddr_in*>(sa)), u->OnLinkPrefixLength);
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) { log("WARN", "discovery getifaddrs error=%d", errno); return result; }
    for (auto* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_UP) ||
            !(a->ifa_flags & IFF_BROADCAST) || (a->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) continue;
        const auto mask = ntohl(reinterpret_cast<const sockaddr_in*>(a->ifa_netmask)->sin_addr.s_addr);
        unsigned prefix = 0;
        for (uint32_t m = mask; m & 0x80000000u; m <<= 1) ++prefix;
        add(endpoint(*reinterpret_cast<const sockaddr_in*>(a->ifa_addr)), prefix);
    }
    freeifaddrs(list);
#endif
    return result;
}

struct Sender {
    Sock socket;
    Endpoint local, destination;
};

// Явный loopback не должен объявляться на физических интерфейсах. В одной DAW его видно локально.
struct Loopback {
    const void* owner;
    uint16_t discovery;
    NamedListener listener;
};
std::mutex loopbackLock;
std::vector<Loopback> loopback;

} // namespace

struct Discovery::Impl {
    struct Peer { NamedListener listener; uint64_t instance; Clock::time_point seen; };
    const uint16_t port;
    std::mutex lock;
    std::condition_variable changed;
    std::thread worker;
    bool closing{};
    unsigned revision{};
    Endpoint bound;
    Name name{};
    Discovered published;

    explicit Impl(uint16_t p) : port(p) {}

    void run() {
#ifdef _WIN32
        WSADATA wsa{};
        if (const int error = WSAStartup(MAKEWORD(2, 2), &wsa)) {
            log("ERROR", "discovery WSAStartup error=%d", error);
            const std::lock_guard<std::mutex> guard(lock); published.error = error; return;
        }
#endif
        // Идентификатор не используется для аутентификации. Различает два слушателя с одинаковым портом.
        const uint64_t id = (uint64_t(system_clock::now().time_since_epoch().count()) ^
            uint64_t(reinterpret_cast<uintptr_t>(this))) | 1;
        std::array<Peer, maxListeners> peers{};
        std::vector<Sender> senders;
        const auto closeSenders = [&] { for (const auto& s : senders) closeSocket(s.socket); senders.clear(); };
        Sock input = badSock;
        int error = 0, priorError = 0;
        auto nextRx = Clock::time_point{}, nextSend = nextRx, nextScan = nextRx;
        unsigned applied = 0, rejected = 0, dropped = 0;
        auto nextReport = nextRx;
        Endpoint priorBound;
        for (;;) {
            Endpoint local;
            Name label;
            unsigned rev;
            {
                std::unique_lock<std::mutex> guard(lock);
                if (closing) break;
                local = bound; label = name; rev = revision;
            }
            const auto now = Clock::now();
            if (input == badSock && now >= nextRx) {
                input = openUdp({{}, port}, UdpRole::discoveryRx, error);
                if (input != badSock) log("INFO", "discovery UDP opened port=%u", port);
                else if (error != priorError) log("WARN", "discovery bind port=%u os_error=%d", port, error);
                priorError = error; nextRx = now + expiry;
            }
            const bool renamed = rev != applied;
            if (renamed) {
                if (priorBound != local) { nextSend = nextScan = now; priorBound = local; }
                applied = rev;
            }
            if (now >= nextScan) {
                closeSenders();
                if (local.port && local.ip[0] != 127) for (const auto& iface : interfaces(port)) {
                    if (local.ip != Endpoint{}.ip && local.ip != iface.local.ip) continue;
                    int err = 0;
                    const auto sock = openUdp(iface.local, UdpRole::broadcastTx, err);
                    if (sock != badSock) senders.push_back({sock, {iface.local.ip, local.port}, iface.broadcast});
                    else log("WARN", "discovery broadcast source=%s os_error=%d", ipText(iface.local).c_str(), err);
                }
                if (local.port && local.ip[0] != 127 && senders.empty())
                    log("WARN", "discovery no broadcast interface for %s", endpointText(local).c_str());
                nextScan = now + seconds(5);
            }
            const bool periodic = now >= nextSend;
            if (periodic || renamed) {
                if (periodic) nextSend = now + interval;
                for (const auto& s : senders) {
                    const auto dest = address(s.destination);
                    const auto send = [&](const uint8_t* bytes, unsigned size, const char* kind) {
                        const auto n = sendto(s.socket, reinterpret_cast<const char*>(bytes), int(size), 0,
                            reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
                        if (n != int(size)) log("WARN", "discovery %s listen=%s to=%s os_error=%d",
                            kind, endpointText(s.local).c_str(), endpointText(s.destination).c_str(), ioError());
                        else if (std::getenv("RTLA_TRACE")) log("TRACE", "discovery %s listen=%s to=%s",
                            kind, endpointText(s.local).c_str(), endpointText(s.destination).c_str());
                    };
                    if (periodic) {
                        const auto bytes = announce(s.local, id);
                        send(bytes.data(), unsigned(bytes.size()), "RTLD");
                    }
                    const auto named = announceName({s.local, label}, id);
                    send(named.bytes.data(), named.size, "RTLN");
                }
            }
            for (auto& p : peers) if (p.listener.endpoint.port && now - p.seen >= expiry) {
                log("INFO", "discovery expired peer=%s age_ms=%lld", endpointText(p.listener.endpoint).c_str(),
                    static_cast<long long>(duration_cast<milliseconds>(now - p.seen).count()));
                p = {};
            }
            for (unsigned n = 0; input != badSock && n < 64; ++n) {
                std::array<uint8_t, announcementSize + 2 + maxNameBytes> bytes;
                sockaddr_in from{}; SockLen length = sizeof(from);
                const auto count = recvfrom(input, reinterpret_cast<char*>(bytes.data()), int(bytes.size()), 0,
                    reinterpret_cast<sockaddr*>(&from), &length);
                if (count < 0) {
                    const int err = ioError();
                    if (!again(err) && ++rejected == 1) log("WARN", "discovery recv os_error=%d", err);
                    break;
                }
                NamedListener listener; uint64_t sender;
                const bool named = count >= 4 && !std::memcmp(bytes.data(), "RTLN", 4);
                const bool valid = named ? readAnnouncedName(bytes.data(), size_t(count), listener, sender) :
                    readAnnouncement(bytes.data(), size_t(count), listener.endpoint, sender);
                const auto& peer = listener.endpoint;
                if (!valid || endpoint(from).ip != peer.ip) { ++rejected; continue; }
                if (sender == id) continue;
                auto it = std::find_if(peers.begin(), peers.end(), [&](const Peer& p) { return p.listener.endpoint == peer; });
                if (it == peers.end()) {
                    it = std::find_if(peers.begin(), peers.end(), [](const Peer& p) { return !p.listener.endpoint.port; });
                    if (it == peers.end()) { ++dropped; continue; }
                    log("INFO", "discovery found peer=%s", endpointText(peer).c_str());
                }
                if (it->instance != sender) it->listener.name = {};
                if (named && it->listener.name != listener.name) {
                    it->listener.name = listener.name;
                    log("INFO", "discovery name updated peer=%s bytes=%u", endpointText(peer).c_str(), unsigned(nameText(listener.name).size()));
                }
                it->listener.endpoint = peer; it->instance = sender; it->seen = now;
            }
            if (now >= nextReport && (rejected || dropped)) {
                log("WARN", "discovery discarded invalid=%u list_full=%u", rejected, dropped);
                nextReport = now + reportInterval; rejected = dropped = 0;
            }
            Discovered view;
            view.error = error;
            unsigned count = 0;
            for (const auto& p : peers) if (p.listener.endpoint.port) view.listeners[count++] = p.listener;
            {
                const std::lock_guard<std::mutex> guard(loopbackLock);
                for (const auto& p : loopback) if (p.owner != this && p.discovery == port && count < view.listeners.size() &&
                    std::none_of(view.listeners.begin(), view.listeners.begin() + count,
                        [&](const NamedListener& n) { return n.endpoint == p.listener.endpoint; }))
                    view.listeners[count++] = p.listener;
            }
            std::unique_lock<std::mutex> guard(lock);
            published = view;
            changed.wait_for(guard, milliseconds(25), [&] { return closing || revision != applied; });
        }
        closeSenders(); closeSocket(input);
#ifdef _WIN32
        WSACleanup();
#endif
    }
};

Discovery::Discovery(uint16_t port) : p(std::make_unique<Impl>(port)) {}
Discovery::~Discovery() { stop(); }

void Discovery::start() {
    if (!p->port) return;
    p->closing = false;
    p->worker = std::thread([this] { p->run(); });
}

void Discovery::stop() {
    if (!p->worker.joinable()) return;
    setListener({});
    {
        const std::lock_guard<std::mutex> guard(p->lock); p->closing = true;
    }
    p->changed.notify_one(); p->worker.join();
    const std::lock_guard<std::mutex> guard(p->lock); p->published = {};
}

void Discovery::setListener(Endpoint bound, const Name& name) {
    if (!p->port) return;
    {
        const std::lock_guard<std::mutex> guard(p->lock);
        if (p->bound == bound && p->name == name) return;
        p->bound = bound; p->name = name; ++p->revision;
    }
    {
        const std::lock_guard<std::mutex> guard(loopbackLock);
        const auto it = std::find_if(loopback.begin(), loopback.end(), [&](const Loopback& l) { return l.owner == p.get(); });
        if (bound.port && bound.ip[0] == 127) {
            if (it == loopback.end()) loopback.push_back({p.get(), p->port, {bound, name}});
            else it->listener = {bound, name};
        } else if (it != loopback.end()) loopback.erase(it);
    }
    p->changed.notify_one();
}

Discovered Discovery::snapshot() const {
    const std::lock_guard<std::mutex> guard(p->lock);
    return p->published;
}

} // namespace rtla
