/* Проверки служебного UDP discovery и привязки объявления к реально открывшемуся аудиосокету. */
#include "test_support.h"
#include "udp.h"

using namespace rtla_test;

static bool contains(const Engine& engine, Endpoint e) {
    const auto found = engine.discovered();
    return std::any_of(found.listeners.begin(), found.listeners.end(), [&](const NamedListener& n) { return n.endpoint == e; });
}

static bool hasName(const Engine& engine, Endpoint e, const Name& name) {
    const auto found = engine.discovered();
    return std::any_of(found.listeners.begin(), found.listeners.end(),
        [&](const NamedListener& n) { return n.endpoint == e && n.name == name; });
}

static void discoveryPackets(unsigned port, Engine& finder, const Udp& from) {
    auto peer = from.key(); peer.port = 39300; // Аудио слушается не на служебном или исходящем порте.
    const auto dest = address({{127, 0, 0, 1}, uint16_t(port)});
    const auto sendRaw = [&](const uint8_t* data, unsigned size) {
        CHECK(sendto(from.fd, reinterpret_cast<const char*>(data), int(size), 0,
            reinterpret_cast<const sockaddr*>(&dest), sizeof(dest)) == int(size));
    };
    const auto send = [&](const Announcement& a) { sendRaw(a.data(), unsigned(a.size())); };
    const auto sendName = [&](Endpoint ep, uint64_t id, const Name& label) {
        const auto packet = announceName({ep, label}, id); sendRaw(packet.bytes.data(), packet.size);
    };
    auto foreignAddress = peer; foreignAddress.ip[3] = 2;
    send(announce(foreignAddress, 7)); // Ложный IP в payload.
    auto malformed = announce(peer, 7); malformed[4] = 99; send(malformed);
    std::this_thread::sleep_for(milliseconds(80));
    CHECK(!contains(finder, peer) && !contains(finder, foreignAddress));
    const auto bytes = announce(peer, 7);
    auto sent = steady_clock::now();
    Name name;
    CHECK(parseName(u8"Studio \u0410", name));
    sendName(peer, 7, name); // RTLD потерян или придёт после имени.
    CHECK(waitFor([&] { return hasName(finder, peer, name); }, milliseconds(450)));
    const auto foundMs = duration_cast<milliseconds>(steady_clock::now() - sent).count();
    send(bytes);
    std::this_thread::sleep_for(milliseconds(100));
    CHECK(hasName(finder, peer, name));
    sendName(peer, 7, {});
    CHECK(waitFor([&] { return hasName(finder, peer, {}); }, milliseconds(450)));
    sent = steady_clock::now();
    send(bytes); send(bytes);
    std::this_thread::sleep_for(milliseconds(100));
    const auto list = finder.discovered().listeners;
    CHECK(std::count_if(list.begin(), list.end(), [&](const NamedListener& n) { return n.endpoint == peer; }) == 1);
    CHECK(waitFor([&] { return !contains(finder, peer); }, milliseconds(3300)));
    const auto expiredMs = duration_cast<milliseconds>(steady_clock::now() - sent).count();
    CHECK(expiredMs >= 2900 && expiredMs <= 3400);
    std::printf("discovery wire peer=%s found_after_ms=%lld expiry_after_last_announcement_ms=%lld duplicates=1 row invalid=2 rejected\n",
        endpointText(peer).c_str(), static_cast<long long>(foundMs), static_cast<long long>(expiredMs));
}

static void listenBinding(unsigned port, Engine& finder) {
    Udp blocked, next;
    Engine rx{uint16_t(port)};
    Config cfg; cfg.listen = blocked.key();
    CHECK(rx.setConfig(cfg).empty() && rx.start(48000, 1, 128));
    std::array<float, 128> audio{};
    float* out[]{audio.data()};
    rx.setProcessing(true); rx.process(nullptr, 0, out, 128, true);
    CHECK(waitFor([&] { return rx.audioStatus().listenState == ListenState::failed; }));
    CHECK(rx.audioStatus().listenError && !contains(finder, cfg.listen));
    const int bindError = rx.audioStatus().listenError;
    blocked.close();
    CHECK(waitFor([&] { return contains(finder, cfg.listen); }, milliseconds(1600)));
    CHECK(waitFor([&] { return rx.audioStatus().listenState == ListenState::open; }));
    cfg.listen = next.key(); next.close();
    CHECK(parseName("Local studio", cfg.name));
    CHECK(rx.setConfig(cfg).empty());
    CHECK(waitFor([&] { return hasName(finder, cfg.listen, cfg.name); }, milliseconds(400)));
    CHECK(waitFor([&] { return rx.audioStatus().listenState == ListenState::open; }));
    CHECK(!contains(rx, cfg.listen)); // Не показываем свой слушатель, но видим другой на этом же хосте.
    rx.setProcessing(false);
    CHECK(waitFor([&] { return !contains(finder, cfg.listen); }, milliseconds(400)));
    std::printf("discovery local: unsuccessful bind os_error=%d not advertised; retry, rebind and removal detected\n", bindError);
}

// Дополнительная проверка на машине с активным IPv4 LAN: реально отправляется directed broadcast.
static void lanBroadcast(uint16_t port, Engine& finder) {
    int error = 0;
    const auto capture = openUdp({{}, port}, UdpRole::discoveryRx, error);
    CHECK(capture != badSock && !error);
    Udp reserve;
    Config cfg; cfg.listen = {{}, reserve.key().port}; reserve.close();
    CHECK(parseName(u8"LAN \u0421\u0442\u0443\u0434\u0438\u044f", cfg.name));
    Engine rx(port);
    CHECK(rx.setConfig(cfg).empty() && rx.start(48000, 1, 128));
    std::array<float, 128> audio{};
    float* out[]{audio.data()};
    rx.setProcessing(true);
    const auto start = steady_clock::now();
    rx.process(nullptr, 0, out, 128, true);
    Endpoint peer, first;
    uint64_t sender = 0;
    const auto findPacket = [&](milliseconds budget) {
        return waitFor([&] {
            std::array<uint8_t, maxDatagram> data;
            sockaddr_in source{}; SockLen length = sizeof(source);
            for (unsigned i = 0; i < 32; ++i) {
                const auto n = recvfrom(capture, reinterpret_cast<char*>(data.data()), int(data.size()), 0,
                    reinterpret_cast<sockaddr*>(&source), &length);
                if (n < 0) return false;
                if (readAnnouncement(data.data(), size_t(n), peer, sender) && peer.port == cfg.listen.port &&
                    peer.ip == endpoint(source).ip && (!first.port || first == peer)) return true;
            }
            return false;
        }, budget);
    };
    CHECK(findPacket(milliseconds(700)));
    const auto firstAt = steady_clock::now();
    first = peer;
    CHECK(waitFor([&] { return hasName(finder, first, cfg.name); }, milliseconds(450)) && !contains(rx, first));
    CHECK(findPacket(milliseconds(1500)));
    const auto periodicMs = duration_cast<milliseconds>(steady_clock::now() - firstAt).count();
    CHECK(periodicMs >= 390 && periodicMs <= 750);
    CHECK(parseName("New studio", cfg.name) && rx.setConfig(cfg).empty());
    CHECK(waitFor([&] { return hasName(finder, first, cfg.name); }, milliseconds(350)));
    std::printf("discovery broadcast peer=%s startup_ms=%lld period_ms=%lld\n", endpointText(first).c_str(),
        static_cast<long long>(duration_cast<milliseconds>(firstAt - start).count()), static_cast<long long>(periodicMs));
    closeSocket(capture);
}

int main() {
#ifdef _WIN32
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    {
        Udp lease, sender;
        const auto port = lease.key().port; lease.close();
        Engine finder(port);
        Config cfg; cfg.listen = {};
        CHECK(finder.setConfig(cfg).empty() && finder.start(48000, 1, 128));
        listenBinding(port, finder);
        discoveryPackets(port, finder, sender);
        if (std::getenv("RTLA_TEST_LAN")) lanBroadcast(port, finder);
    }
#ifdef _WIN32
    WSACleanup();
#endif
}
