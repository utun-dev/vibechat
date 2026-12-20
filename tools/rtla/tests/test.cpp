#include "counter_flash.h"
#include "playout.h"
#include "reserve.h"
#include "test_support.h"

#include <cstring>

using namespace rtla;
using namespace rtla_test;
using namespace std::chrono;

static void counterFlashTest() {
    CounterFlash flash;
    const auto now = CounterFlash::Clock::time_point(seconds(10));
    flash.update(1, 0, {3, 999, 13}, now);
    CHECK(!flash.lit(0, now) && !flash.lit(1, now) && !flash.lit(2, now));
    const auto event = now + milliseconds(100);
    flash.update(1, 0, {4, 1000, 13}, event);
    CHECK(flash.lit(0, event) && flash.lit(1, event) && !flash.lit(2, event));
    const auto nearExpiry = event + milliseconds(499);
    flash.update(1, 0, {4, 1001, 13}, nearExpiry);
    CHECK(flash.lit(0, nearExpiry) && !flash.lit(0, nearExpiry + milliseconds(1)));
    CHECK(flash.lit(1, nearExpiry + milliseconds(499)) && !flash.lit(1, nearExpiry + milliseconds(500)));
    flash.update(1, 1, {0, 0, 1}, nearExpiry + milliseconds(2));
    CHECK(!flash.lit(0, nearExpiry + milliseconds(2)) && !flash.lit(1, nearExpiry + milliseconds(2)));
    CHECK(flash.lit(2, nearExpiry + milliseconds(2))); // Уже новая потеря, произошедшая после ручного сброса.
    flash.update(2, 1, {0, 4, 0}, nearExpiry + milliseconds(3));
    CHECK(!flash.lit(0, nearExpiry + milliseconds(3)) && !flash.lit(1, nearExpiry + milliseconds(3)) && !flash.lit(2, nearExpiry + milliseconds(3)));
    std::puts("Counter flash: full-count wrap, 500 ms duration, extension, clear and replacement session verified");
}

static void protocolTest() {
    Endpoint e;
    CHECK(parseEndpoint("127.0.0.1:7777", e));
    CHECK(endpointText(e) == "127.0.0.1:7777");
    CHECK(!parseEndpoint("127.0.0.1:65536", e) && !parseEndpoint("127.256.0.1:7", e));
    CHECK(e.port == 7777);
    Config cfg, restored;
    CHECK(endpointText(cfg.listen) == "0.0.0.0:5551" && cfg.frames == 0);
    cfg.to[0] = e;
    auto state = saveConfig(cfg);
    CHECK(loadConfig(state.data(), state.size(), restored) && restored.listen == cfg.listen && restored.to[0] == e && restored.frames == 0);
    CHECK(parseEndpoint("", cfg.listen));
    state = saveConfig(cfg);
    CHECK(loadConfig(state.data(), state.size(), restored) && !restored.listen.port);
    state[0] = 0;
    CHECK(!loadConfig(state.data(), state.size(), restored));
    CHECK(frameLimit(2, true, true) == 74 && frameLimit(16, true, true) == 9);
    CHECK(validate(cfg, 16).empty());
    CHECK(packetFramesForBlock(0, 2, true, true) == 0);
    CHECK(packetFramesForBlock(73, 2, true, true) == 73); // Блок целиком в одном пакете.
    CHECK(packetFramesForBlock(256, 2, true, true) == 64);
    CHECK(packetFramesForBlock(480, 2, true, true) == 60); // Не степень двойки, делитель больше, чем при делении пополам.
    CHECK(packetFramesForBlock(256, 2, true, false) == 128);
    CHECK(packetFramesForBlock(256, 16, true, true) == 8);
    CHECK(packetFramesForBlock(127, 2, true, true) == 1); // Простой блок, большего делителя нет.
    cfg.frames = 64;
    CHECK(!validate(cfg, 16).empty());
    state = saveConfig(cfg);
    CHECK(loadConfig(state.data(), state.size(), restored) && restored.frames == 64);
    CHECK((packetChoices == std::array<uint16_t, 8>{0, 4, 8, 16, 32, 64, 128, 256}));
    cfg.sendMuted = 1;
    state = saveConfig(cfg);
    CHECK(loadConfig(state.data(), state.size(), restored) && restored.sendMuted == 1 && restored.to[0] == e && !restored.sending(0));
    CHECK(validate(restored, 16).empty());
    CHECK(parseName(u8"Studio \u0410", cfg.name));
    CHECK(!parseName(std::string(33, 'a'), cfg.name) && !parseName("bad\nname", cfg.name) &&
        !parseName("\xed\xa0\x80", cfg.name) && !parseName("\xf0\x80\x80\x80", cfg.name));
    state = saveConfig(cfg);
    CHECK(loadConfig(state.data(), state.size(), restored) && restored.name == cfg.name);
    state[3] = '1';
    CHECK(loadConfig(state.data(), legacyConfigBytes, restored) && nameText(restored.name).empty() && restored.to[0] == e &&
        restored.sendMuted == cfg.sendMuted);

    const float current[]{+0.25f, -0.5f}, previous[]{-1.0f, 0.125f};
    std::array<uint8_t, maxDatagram> bytes;
    for (bool wide : {false, true}) {
        Packet proto{65535, 1, 1, 2, wide, true}, decoded;
        const auto size = writePacket(bytes.data(), proto, current, previous);
        CHECK(!parsePacket(bytes.data(), size, decoded));
        CHECK(decoded.seq == 65535 && decoded.frames == 1 && decoded.channels == 2 && decoded.float32 == wide && decoded.redundant);
        float output[2];
        CHECK(!decodeBlock(decoded, decoded.current, output) && output[0] == current[0] && output[1] == current[1]);
        CHECK(!decodeBlock(decoded, decoded.current + decoded.blockBytes(), output) && output[0] == previous[0] && output[1] == previous[1]);
        CHECK(parsePacket(bytes.data(), size - 1, decoded));
        proto.name = nameText(cfg.name);
        const auto named = writePacket(bytes.data(), proto, current, previous);
        CHECK(named == size + proto.name->size() + 1 && (bytes[5] & 4));
        CHECK(!parsePacket(bytes.data(), named, decoded) && decoded.frames == proto.frames && decoded.name == proto.name);
        CHECK(!decodeBlock(decoded, decoded.current + decoded.blockBytes(), output) && output[0] == previous[0]);
        bytes[named - 1] = maxNameBytes + 1;
        CHECK(parsePacket(bytes.data(), named, decoded));
    }
}

static void reserveTest() {
    Reserve surplus, slow, flat, periodicLoss, realShortage;
    for (int i = 0; i <= 130; ++i) {
        const auto time = i * Reserve::interval;
        surplus.observe(time, 20.0, true);
        slow.observe(time, 11.0 - i * 0.006, true);
        flat.observe(time, 10.0 + ((i + 2) % 4) * 0.3, true);
        periodicLoss.observe(time, 20.0, true, i % 50 == 49);
        realShortage.observe(time, 20.0, true, false, i % 50 == 49);
    }
    CHECK(surplus.speed() > 1.005 && surplus.speed() <= 1.010001);
    CHECK(slow.speed() < 1. && slow.speed() > 0.999);
    CHECK(flat.speed() == 1.0);
    CHECK(periodicLoss.speed() > 1.005 && periodicLoss.target() == 10.0);
    CHECK(realShortage.speed() == 1.0 && realShortage.minimum() == 0.0 && realShortage.target() == 10.0);
    realShortage.late(2620000, 2.0);
    realShortage.late(2630000, 2.0);
    CHECK(realShortage.target() == 12.0);
    for (int i = 131; i <= 400; ++i) realShortage.observe(i * Reserve::interval, 20.0, true);
    CHECK(realShortage.target() == 10.0 && realShortage.speed() > 1.005);
    std::printf("reserve synthetic: base=10 ms repeated UDP loss speed=%.5f; confirmed late target=12 ms -> %.2f ms; slow clock speed=%.7f\n",
        periodicLoss.speed(), realShortage.target(), slow.speed());
    slow.interrupt(); CHECK(slow.speed() < 1.0);
    surplus.interrupt(); CHECK(surplus.speed() == 1.0);
}

static void playoutTest() {
    Playout playout;
    playout.setup(512, 1, 48000);
    std::array<float, 96> initial; initial.fill(0.5f);
    std::array<float, 64> left{}; float* out[]{left.data()};
    CHECK(playout.push(initial.data(), 96).ok);
    const auto start = playout.mix(out, 64, 48, 512, false);
    CHECK(start.timeline == 48 && !start.missing && start.peak == 0.5f && playout.depth(512) == 48);
    CHECK(left[15] == 0.f && left[63] == 0.5f); // Не ждём ещё один DAW-блок: старт посередине.
    left.fill(0);
    const auto gap = playout.mix(out, 64, 48, 512, true);
    CHECK(gap.timeline == 64 && gap.missing == 16 && gap.peak == 0.5f && !playout.depth(512));
    CHECK(left[47] == 0.5f && left[48] < 0.5f && left[48] > 0.45f);
    std::array<float, 80> late;
    std::fill_n(late.data(), 16, -100.f); // Маркер старого PCM не должен прозвучать даже в переходе.
    std::fill_n(late.data() + 16, 64, 0.75f);
    const auto pushed = playout.push(late.data(), late.size());
    CHECK(pushed.ok && pushed.expired == 16);
    left.fill(0);
    const auto resume = playout.mix(out, 64, 48, 512, true);
    CHECK(!resume.missing && resume.timeline == 64 && resume.peak == 0.75f && left.back() == 0.75f);
    CHECK(*std::min_element(left.begin(), left.end()) > 0.f);
    std::printf("DAW deadline: mid-block start=%u frames; callback shortage=%u; late PCM rejected=%u; next block OK, no replay\n",
        start.timeline, gap.missing, pushed.expired);

    playout.abandon(); playout.rebase();
    CHECK(playout.push(initial.data(), 96).ok);
    left.fill(0);
    CHECK(playout.mix(out, 64, 0, 64, true).trimmed == 32);

    Playout stereo;
    stereo.setup(512, 2, 48000);
    std::array<float, 128> pcm;
    for (unsigned i = 0; i < pcm.size(); i += 2) { pcm[i] = 0.125f; pcm[i + 1] = -0.75f; }
    CHECK(stereo.push(pcm.data(), 64).ok);
    std::array<float, 64> right;
    left.fill(0.9f); right.fill(0.9f);
    float* stereoOut[]{left.data(), right.data()};
    CHECK(stereo.mix(stereoOut, 64, 0, 512, true).peak == 0.75f); // Отрицательный пик правого канала, не сумма с локальным входом.
    pcm.fill(0.f);
    CHECK(stereo.push(pcm.data(), 64).ok && stereo.mix(stereoOut, 64, 0, 512, true).peak == 0.f);
}

// В модели источник отпускает по 64 кадра со своим физическим тактом и микроджиттером.
// DAW расходует по 128, пока выход SRC накапливается с темпом настоящего регулятора.
static void clockSkewTest() {
    for (const int ppm : {-320, -150, -70, 70, 150, 320}) {
        Reserve governor; governor.configure(4, 100);
        unsigned sent = 0, callbacks = 0, underruns = 0;
        double frames = 5.1 * 48, minimum = frames, maximum = frames;
        const double clock = 48000 * (1.0 + ppm / 1000000.);
        for (int64_t us = 0; us < 60000000; us += 250) {
            while (double(sent) * 64000000 / clock + (sent * 157 % 137) <= us) { frames += 64. / governor.speed(); ++sent; }
            bool missing = false;
            while (callbacks * 128000000LL / 48000 <= us) {
                missing = frames < 128.; underruns += missing;
                frames = std::max(0., frames - 128.); ++callbacks;
            }
            if (us % 1000 == 0) governor.observe(us, frames / 48, true, false, missing);
            minimum = std::min(minimum, frames); maximum = std::max(maximum, frames);
            if (us && us % 10000000 == 0) std::printf("clock model t=%.0f s skew=%+d ppm queue_ms=%.3f speed=%.7f underruns=%u\n",
                us / 1000000., ppm, frames / 48., governor.speed(), underruns);
        }
        std::printf("clock model skew=%+d ppm duration=60 s callbacks=%u queue_min/max=%.3f/%.3f ms underruns=%u\n",
            ppm, callbacks, minimum / 48., maximum / 48., underruns);
        CHECK(!underruns && minimum > 48. && maximum < 10.5 * 48.);
    }
}

static void txTest() {
    Udp a, b, d;
    Engine tx(0); Config cfg;
    cfg.listen = {};
    cfg.to = {a.key(), b.key(), d.key()};
    CHECK(tx.setConfig(cfg).empty() && tx.start(48000, 2, 1024));
    tx.setProcessing(true);
    std::array<float, 1024> l, r, dl, dr; l.fill(0.25f); r.fill(-0.5f);
    float* in[]{l.data(), r.data()}, *out[]{dl.data(), dr.data()};
    CHECK(tx.process(in, 0, out, 1024, false) == 0 && l == dl && r == dr);
    std::array<uint8_t, maxDatagram> bytes; sockaddr_in from{};
    CHECK(a.take(bytes.data(), from, 20) == 0);
    tx.process(in, 0, out, 480, true);
    CHECK(waitFor([&] { return tx.status().find("60 frames/packet") != std::string::npos; }));
    tx.process(in, 0, out, 480, true);
    tx.process(in, 0, out, 1024, true); // DAW изменила размер колбэка, но UDP-сессия сохраняет формат.
    constexpr int packets = (480 + 1024) / 60;
    constexpr int expectedSize = headerSize + 60 * 2 * sizeof(float) * 2;
    uint16_t port = 0;
    for (auto* capture : {&a, &b, &d}) {
        for (int i = 0; i < packets; ++i) {
            Packet p;
            const int size = capture->take(bytes.data(), from, 200);
            CHECK(size == expectedSize && !parsePacket(bytes.data(), size_t(size), p) && p.seq == i && p.frames == 60);
            CHECK(!port || port == from.sin_port); port = from.sin_port;
            std::array<float, maxSamples> pcm;
            decodeBlock(p, p.current, pcm.data()); CHECK(pcm[0] == 0.25f && pcm[1] == -0.5f);
            decodeBlock(p, p.current + p.blockBytes(), pcm.data()); CHECK(pcm[0] == (i ? 0.25f : 0.f));
        }
        CHECK(capture->take(bytes.data(), from, 10) == 0);
    }
    std::printf("TX auto: offline=1024, first realtime=480, next realtime blocks=480/1024, packet=%d bytes, %d packets per destination\n",
        expectedSize, packets);
    cfg.sendMuted = 2;
    CHECK(tx.setConfig(cfg).empty());
    CHECK(waitFor([&] { return tx.status().find("-> 2 (60 frames/packet)") != std::string::npos; }));
    tx.process(in, 0, out, 60, true);
    for (auto* capture : {&a, &d}) {
        Packet p;
        const int size = capture->take(bytes.data(), from, 200);
        CHECK(size == expectedSize && !parsePacket(bytes.data(), size_t(size), p) && p.seq == packets && from.sin_port == port);
    }
    CHECK(b.take(bytes.data(), from, 35) == 0);
    cfg.sendMuted = 0;
    CHECK(tx.setConfig(cfg).empty());
    CHECK(waitFor([&] { return tx.status().find("-> 3 (60 frames/packet)") != std::string::npos; }));
    tx.process(in, 0, out, 60, true);
    for (auto* capture : {&a, &b, &d}) {
        Packet p;
        const int size = capture->take(bytes.data(), from, 200);
        CHECK(size == expectedSize && !parsePacket(bytes.data(), size_t(size), p) && p.seq == packets + 1 && from.sin_port == port);
    }
    std::printf("TX route changes: port=%u unchanged, remaining destinations seq=%d -> %d, muted destination received no datagram\n",
        ntohs(port), packets, packets + 1);
    cfg.frames = 72;
    CHECK(tx.setConfig(cfg).empty());
    CHECK(waitFor([&] { return tx.status().find("72 frames/packet") != std::string::npos; }));
    tx.process(in, 0, out, 1024, true);
    Packet p;
    const int size = a.take(bytes.data(), from, 200);
    CHECK(size == 1160 && !parsePacket(bytes.data(), size_t(size), p) && p.seq == 0 && from.sin_port != port);
    CHECK(waitFor([&] { return tx.status().find("1024 frames @ 48000 Hz") != std::string::npos; }));
}

static SourceStats readStats(const Engine& rx, const Endpoint& peer) {
    const auto s = source(rx, peer);
    CHECK(s.peer.port && s.jitterMs >= 0 && s.depthMs >= 0 && s.averageMs >= 0);
    CHECK(s.minimumMs >= 0 && s.minimumMs <= s.depthMs && s.depthMs <= s.maximumMs);
    CHECK(s.minimumMs <= s.averageMs + 1e-8 && s.averageMs <= s.maximumMs + 1e-8);
    return s;
}

// Настоящие TX и RX без discovery. UDP-прокси проверяет формат и доставляет устаревшие метаданные.
static void audioNameTest(unsigned block) {
    Engine tx(0), rx(0);
    Udp proxy, listener;
    Config cfg, rxCfg; cfg.listen = {};
    cfg.to[0] = proxy.key();
    rxCfg.listen = listener.key(); listener.close();
    CHECK(parseName(std::string(maxNameBytes, 'N'), cfg.name));
    CHECK(tx.setConfig(cfg).empty() && rx.setConfig(rxCfg).empty() && tx.start(48000, 2, block) && rx.start(48000, 2, block));
    tx.setProcessing(true); rx.setProcessing(true);
    std::array<float, 74> left{}, right{};
    float* out[]{left.data(), right.data()};
    tx.process(nullptr, 0, out, block, true); rx.process(nullptr, 0, out, block, true);
    CHECK(waitFor([&] { return rx.audioStatus().listenState == ListenState::open && tx.audioStatus().packetFrames == block; }));
    unsigned seq = 0;
    uint16_t txPort = 0;
    std::array<uint8_t, maxDatagram> bytes;
    auto forward = [&](const uint8_t* data, unsigned size) {
        CHECK(sendto(proxy.fd, reinterpret_cast<const char*>(data), int(size), 0,
            reinterpret_cast<const sockaddr*>(&listener.local), sizeof(listener.local)) == int(size));
    };
    auto transfer = [&](std::optional<bool> expected, bool deliverName = true) {
        tx.process(nullptr, 0, out, block, true);
        sockaddr_in from{};
        Packet p;
        const unsigned pcmBytes = headerSize + block * 16;
        const int n = proxy.take(bytes.data(), from, 200);
        CHECK(n > 0 && n <= int(maxDatagram));
        CHECK(!parsePacket(bytes.data(), size_t(n), p) && p.seq == seq && p.frames == block);
        CHECK(!txPort || txPort == from.sin_port); txPort = from.sin_port;
        const bool fits = pcmBytes + nameText(cfg.name).size() + 1 <= maxDatagram;
        bool named = p.name.has_value();
        if (named) CHECK(fits && *p.name == nameText(cfg.name));
        CHECK(n == int(pcmBytes + (named ? nameText(cfg.name).size() + 1 : 0)));
        if (!deliverName && named) { bytes[5] &= ~4; forward(bytes.data(), pcmBytes); }
        else forward(bytes.data(), unsigned(n));
        if (!fits) {
            Name read; uint16_t reference;
            const int count = proxy.take(bytes.data(), from, expected.value_or(false) ? 200 : 20);
            CHECK(count >= 0);
            if (count > 0) {
                CHECK(readAudioName(bytes.data(), size_t(count), reference, read));
                CHECK(reference == seq && read == cfg.name && from.sin_port == txPort);
                named = true;
                if (deliverName) forward(bytes.data(), unsigned(count));
            }
        }
        CHECK(!expected || *expected == named);
        ++seq;
        return named;
    };
    transfer(true, false);
    const auto firstAt = steady_clock::now();
    CHECK(waitFor([&] { const auto s = source(rx, proxy.key()); return s.peer.port && nameText(s.name).empty(); }));
    bool repeated = false;
    while (!repeated && steady_clock::now() - firstAt < milliseconds(750)) {
        repeated = transfer(std::nullopt);
        if (!repeated) std::this_thread::sleep_for(milliseconds(28));
    }
    const auto repeatMs = duration_cast<milliseconds>(steady_clock::now() - firstAt).count();
    CHECK(repeated && repeatMs >= 440 && repeatMs <= 750);
    CHECK(waitFor([&] { return source(rx, proxy.key()).name == cfg.name; }));
    const auto session = source(rx, proxy.key()).session;
    const auto stale = audioName(0, cfg.name);
    cfg.name = {};
    CHECK(tx.setConfig(cfg).empty());
    std::this_thread::sleep_for(milliseconds(25));
    transfer(true);
    forward(stale.bytes.data(), stale.size);
    CHECK(waitFor([&] { return source(rx, proxy.key()).name == cfg.name; }));
    std::this_thread::sleep_for(milliseconds(100));
    const auto s = source(rx, proxy.key());
    CHECK(s.session == session && s.name == cfg.name && !s.lost && !s.recovered);
    std::printf("TX/RX name frames=%u path=%s no_discovery repeat_after_drop_ms=%lld session=%u unchanged, clear and obsolete metadata verified\n",
        block, block == 64 ? "inline" : "sidecar", static_cast<long long>(repeatMs), session);
}

static void rxTest() {
    Udp listen, first, second;
    Engine rx(0); Config cfg;
    cfg.listen = listen.key(); cfg.passthru = false;
    listen.close();
    CHECK(rx.setConfig(cfg).empty() && rx.start(48000, 2, 1024));
    rx.setProcessing(true);
    std::array<float, 1024> left{}, right{};
    float* out[]{left.data(), right.data()};
    rx.process(nullptr, 0, out, 1024, true);
    std::this_thread::sleep_for(milliseconds(40));
    std::array<float, 128> a, b;
    a.fill(0.125f); b.fill(0.25f);
    unsigned seq2 = 0, good = 0;
    auto wake = steady_clock::now();
    for (unsigned block = 0; block < 37; ++block) {
        for (unsigned i = block * 16; i < block * 16 + 16; ++i) {
            if (i == 25 || i == 49 || i == 50) continue;
            first.push(listen.local, Packet{uint16_t(65520 + i), 64, 1, 2, true, true}, a.data(), a.data());
        }
        const unsigned end = (block + 1) * 1024 * 44100 / 48000 / 64;
        for (; seq2 < end; ++seq2) second.push(listen.local, Packet{uint16_t(seq2), 64, 0, 1, true, false}, b.data(), nullptr);
        wake += microseconds(21333);
        std::this_thread::sleep_until(wake);
        rx.process(nullptr, 0, out, 1024, true);
        if (std::abs(left[512] - .375f) < .02f && std::abs(right[512] - .375f) < .02f) ++good;
    }
    CHECK(good >= 25);
    CHECK(rx.status().find(endpointText(second.key())) != std::string::npos);
    const auto before = readStats(rx, first.key());
    const auto other = readStats(rx, second.key());
    CHECK(std::abs(before.peakDbfs - 20. * std::log10(.125)) < 0.6 && std::abs(other.peakDbfs - 20. * std::log10(.25)) < 0.6);
    std::printf("RX concurrent meters peer1=%.2f dBFS peer2=%.2f dBFS mixed_sample=%.3f; independent peak before sum\n",
        before.peakDbfs, other.peakDbfs, left[512]);
    CHECK(before.recovered == 2 && before.lost == 1); // Одиночная потеря и последний из двух пропусков; предыдущий блок на старте не считается потерей.
    for (unsigned i = 0; i < 7; ++i) {
        std::this_thread::sleep_for(milliseconds(21));
        rx.process(nullptr, 0, out, 1024, true);
    }
    const auto after = readStats(rx, first.key());
    CHECK(after.underruns > before.underruns && after.missingFrames > before.missingFrames && after.recovered == 2 && after.lost == 1);
    CHECK(after.playing); // Таймлайн не останавливается, пока сессия жива.

    const auto reset = rx.clearCounters();
    const unsigned seqAfter = 65520 + 37 * 16;
    for (unsigned i = 0; i < 8; ++i) {
        first.push(listen.local, Packet{uint16_t(seqAfter + i), 64, 1, 2, true, true}, a.data(), a.data());
        second.push(listen.local, Packet{uint16_t(seq2 + i), 64, 0, 1, true, false}, b.data(), nullptr);
    }
    CHECK(waitFor([&] { return rx.audioStatus().counterReset == reset; }));
    const auto cleared = readStats(rx, first.key());
    const auto otherCleared = readStats(rx, second.key());
    CHECK(!cleared.underruns && !cleared.recovered && !cleared.lost && !otherCleared.underruns && !otherCleared.recovered && !otherCleared.lost);
    CHECK(cleared.session == after.session && otherCleared.session == other.session && cleared.playing && cleared.missingFrames >= after.missingFrames);
    // Два UDP-пакета пропускаем уже после сброса, чтобы проверить отсчёт с нуля в той же сессии.
    for (unsigned i : {10, 11})
        first.push(listen.local, Packet{uint16_t(seqAfter + i), 64, 1, 2, true, true}, a.data(), a.data());
    CHECK(waitFor([&] { const auto s = source(rx, first.key()); return s.lost == 1 && s.recovered == 1; }));
    const auto resumed = readStats(rx, first.key());
    CHECK(resumed.session == after.session);
    std::printf("RX clear revision=%u session=%u prior=%u/%u/%u cleared=0/0/0 new=%u/%u/%u continued same stream\n",
        reset, after.session, after.underruns, after.recovered, after.lost, resumed.underruns, resumed.recovered, resumed.lost);

    std::this_thread::sleep_for(milliseconds(370));
    CHECK(rx.status().find(endpointText(first.key())) == std::string::npos);
    rx.process(nullptr, 0, out, 1024, true);
    CHECK(left[512] == 0 && right[512] == 0);
}

int main() {
#ifdef _WIN32
    WSADATA wsa;
    CHECK(!WSAStartup(MAKEWORD(2, 2), &wsa));
#endif
    counterFlashTest(); protocolTest(); reserveTest(); playoutTest(); clockSkewTest(); txTest(); audioNameTest(64); audioNameTest(74); rxTest();
    std::puts("RTLA protocol, reserve, three-destination TX, RX mix/SRC/loss/idle: PASS");
#ifdef _WIN32
    WSACleanup();
#endif
}
