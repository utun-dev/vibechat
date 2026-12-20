/* Реальные UDP-сокеты и имитация DAW. Сценарий задаёт, когда пакет ушёл и когда дошёл; RTLA работает в своих потоках. */
#include "test_support.h"

#include <cmath>
#include <vector>

using namespace rtla_test;

// Для теста околомиллисекундный дедлайн важен и на Windows без изменения системного таймера.
static void until(steady_clock::time_point deadline) {
    if (deadline - steady_clock::now() > milliseconds(4)) std::this_thread::sleep_until(deadline - milliseconds(3));
    while (steady_clock::now() < deadline) std::this_thread::yield();
}

static void report(const char* label, const SourceStats& s) {
    std::printf("%s peer=%s state=%s queue_ms=%.2f interval_min_ms=%.2f interval_max_ms=%.2f avg_ms=%.2f target_ms=%.2f speed=%.7f jitter_ms=%.2f "
        "peak_dbfs=%.1f udp_restored=%u udp_lost=%u udp_late=%u reorder=%u past_seq=%u pressure=%u underruns=%u missing_pcm_frames=%llu "
        "expired_pcm_frames=%llu late_pcm_frames=%llu trim_frames=%llu local_drops=%u\n",
        label, endpointText(s.peer).c_str(), s.underrunning ? "starved" : s.playing ? "running" : "prefill",
        s.depthMs, s.minimumMs, s.maximumMs, s.averageMs, s.targetMs, s.speed, s.jitterMs, s.peakDbfs,
        s.recovered, s.lost, s.latePackets, s.reordered, s.pastPackets, s.pressure, s.underruns, static_cast<unsigned long long>(s.missingFrames),
        static_cast<unsigned long long>(s.expiredFrames), static_cast<unsigned long long>(s.lateFrames),
        static_cast<unsigned long long>(s.trimmedFrames), s.localDrops);
}

static void startRx(Engine& rx, Udp& listener, unsigned rate, unsigned channels, unsigned block, unsigned reserve, float* const* output) {
    Config cfg; cfg.listen = listener.key(); cfg.minMs = uint16_t(reserve); cfg.passthru = false;
    listener.close();
    CHECK(rx.setConfig(cfg).empty() && rx.start(rate, channels, block));
    rx.setProcessing(true); rx.process(nullptr, 0, output, block, true);
    const auto status = "RX " + endpointText(cfg.listen) + " ";
    CHECK(waitFor([&] { return rx.status().find(status) != std::string::npos; }));
}

static void lateAtCallback() {
    Engine rx(0); Udp listener, sender;
    std::array<float, 128> audio{}; float* out[]{audio.data()};
    startRx(rx, listener, 48000, 1, 128, 1, out);
    std::array<float, 64> pcm; pcm.fill(.21f);
    auto packet = [&](unsigned seq) { sender.push(listener.local, Packet{uint16_t(seq), 64, 1, 1, true, false}, pcm.data(), nullptr); };
    for (unsigned seq = 0; seq < 6; ++seq) packet(seq);
    CHECK(waitFor([&] { return source(rx, sender.key()).depthMs > 6.; }));
    CHECK(source(rx, sender.key()).peakDbfs == meterFloorDbfs); // Готовый буфер ещё не звучит.
    const auto t0 = steady_clock::now();
    for (int block = 0; block < 4; ++block) {
        until(t0 + microseconds(block * 2667));
        rx.process(nullptr, 0, out, 128, true);
        if (block == 0) CHECK(audio.back() > .20f && audio.back() < .22f);
    }
    const auto lastOutput = audio.back();
    // Маркер целиком лежит в пропущенном времени. Всё остальное доходит обычным порядком, UDP-потерь нет.
    pcm.fill(-.90f); packet(6);
    pcm.fill(.45f);
    for (unsigned seq = 7; seq < 12; ++seq) packet(seq);
    std::puts("scenario=deadline: UDP #6 held until after four DAW callbacks; #7..11 released with it; no datagram dropped");
    CHECK(waitFor([&] { return source(rx, sender.key()).lateFrames > 0; }));
    const auto s = source(rx, sender.key()); report("deadline", s);
    CHECK(s.minimumMs <= s.depthMs && s.depthMs <= s.maximumMs);
    CHECK(s.playing && s.underruns == 1 && s.lost == 0 && s.recovered == 0);
    CHECK(s.missingFrames >= 128 && s.missingFrames < 192 && s.expiredFrames == s.missingFrames && s.lateFrames == s.missingFrames && s.targetMs > 1.);
    rx.process(nullptr, 0, out, 128, true);
    CHECK(audio.back() > .39f && *std::min_element(audio.begin(), audio.end()) >= -.02f);
    float step = 0, previous = lastOutput;
    for (float x : audio) { step = std::max(step, std::abs(previous - x)); previous = x; }
    std::printf("deadline resumed in next callback, max sample step=%.4f, final=%.4f, old marker absent\n", step, audio.back());
    CHECK(step < .09f);
}

static void pressureBurst() {
    Engine rx(0); Udp listener, sender;
    constexpr unsigned channels = 16, block = 4096;
    std::vector<std::array<float, block>> audio(channels);
    std::array<float*, channels> out{};
    for (unsigned ch = 0; ch < out.size(); ++ch) out[ch] = audio[ch].data();
    startRx(rx, listener, 192000, channels, block, 3, out.data());
    std::array<float, 9 * channels> pcm; pcm.fill(.2f);
    auto packet = [&](unsigned seq) { sender.push(listener.local, Packet{uint16_t(seq), 9, 5, uint8_t(channels), true, true}, pcm.data(), pcm.data()); };
    for (unsigned seq = 0; seq < 640; ++seq) {
        packet(seq);
        if (seq % 64 == 63) std::this_thread::sleep_for(milliseconds(4));
    }
    CHECK(waitFor([&] { return source(rx, sender.key()).depthMs > 26.; }));
    rx.process(nullptr, 0, out.data(), block, true);
    CHECK(audio[0].back() > .18f);
    const auto burst = steady_clock::now();
    for (unsigned seq = 642; seq < 850; ++seq) packet(seq); // Потеря #640 и #641. Дубль #641 — в #642.
    const auto span = duration_cast<microseconds>(steady_clock::now() - burst).count();
    std::printf("scenario=pressure: 16 channels at 192 kHz, 9 frames/packet, dropped #640..641, 208 following packets in %lld us\n", static_cast<long long>(span));
    CHECK(waitFor([&] { return source(rx, sender.key()).lost > 0; }));
    const auto s = source(rx, sender.key()); report("pressure", s);
    CHECK(s.playing && s.lost == 1 && s.recovered == 1 && s.underruns == 0 && s.localDrops == 0);
    if (span < 15000) CHECK(s.pressure > 0); // На перегруженном хосте дедлайн тоже может закрыть дыру раньше переполнения.
    const auto expected = (850 * 9. - 4096.) * 1000. / 192000.;
    CHECK(s.depthMs >= expected - 0.2 && s.depthMs <= expected + 0.1); // В очереди остались аудио до и после дыры, а не только хвост после рестарта.
}

struct Percentiles {
    double min{}, p50{}, p95{}, max{};
};

static Percentiles quantiles(std::vector<double> data) {
    CHECK(!data.empty());
    std::sort(data.begin(), data.end());
    return {data.front(), data[(data.size() - 1) / 2], data[(data.size() * 95 + 99) / 100 - 1], data.back()};
}

// Пакеты по 64 кадра идут пачками TX 256 кадров. RX DAW тикает независимо по 128 кадров.
// Поверх loopback моделируем джиттер, перестановку, дубль, одиночную и парную потерю, краткую задержку пачки.
static void jitterRun(bool impaired) {
    constexpr unsigned rate = 48000, packetFrames = 64, senderBlock = 256, receiverBlock = 128, total = 73728;
    constexpr unsigned markerPeriod = 2048, firstMarker = 2080, impairment = total / 3;
    constexpr unsigned firstSeq = 65200;
    std::vector<float> signal(total);
    for (unsigned i = 0; i < total; ++i) signal[i] = .08f * float(std::sin(i * (6.28318530718 * 237. / rate)));
    for (unsigned i = firstMarker; i < total; i += markerPeriod) signal[i] += .99f;
    auto usAt = [rate](unsigned frame) { return int64_t(frame) * 1000000 / rate; };
    struct Event { int64_t us; unsigned seq; };
    std::vector<Event> events;
    const unsigned dropped[] = {405, 525, 526, 633, 757, 758, 881, 882};
    for (unsigned seq = 0; seq < total / packetFrames; ++seq) {
        const auto txTime = usAt(seq * packetFrames / senderBlock * senderBlock);
        if (impaired && std::find(std::begin(dropped), std::end(dropped), seq) != std::end(dropped)) {
            std::printf("network inject t=%.3f ms ordinal=%u seq=%u drop\n", txTime / 1000., seq, firstSeq + seq);
            continue;
        }
        const auto variation = impaired ? (seq * 177u + 13u) % 620u : seq % 4 * 80;
        const int skew = impaired && ((seq >= 548 && seq < 552) || (seq >= 908 && seq < 912)) ? 9100 : 0;
        events.push_back({txTime + 250 + variation + skew, seq});
        if (impaired && (seq == 671 || seq == 831)) {
            events.push_back({txTime + 4400, seq});
            std::printf("network inject t=%.3f ms ordinal=%u seq=%u duplicate\n", (txTime + 4400) / 1000., seq, firstSeq + seq);
        }
        if (skew) std::printf("network inject t=%.3f ms ordinal=%u seq=%u held %d us\n", txTime / 1000., seq, firstSeq + seq, skew);
    }
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.us < b.us; });
    Engine rx(0); Udp listener, sender;
    std::array<float, receiverBlock> audio{}; float* out[]{audio.data()};
    startRx(rx, listener, rate, 1, receiverBlock, 4, out);
    const auto start = steady_clock::now() + milliseconds(6);
    struct Peak { unsigned frame; float level; };
    std::vector<Peak> heard;
    std::vector<double> scheduler;
    struct Sample { unsigned frame; SourceStats state; };
    std::vector<Sample> samples;
    unsigned next = 0, frame = 0;
    while (frame < total) {
        const bool udp = next < events.size() && events[next].us < usAt(frame);
        const auto when = udp ? events[next].us : usAt(frame);
        until(start + microseconds(when));
        if (udp) {
            const auto seq = events[next++].seq;
            sender.push(listener.local, Packet{uint16_t(firstSeq + seq), uint16_t(packetFrames), 1, 1, true, true}, signal.data() + seq * packetFrames,
                seq ? signal.data() + (seq - 1) * packetFrames : nullptr);
        } else {
            scheduler.push_back(duration_cast<microseconds>(steady_clock::now() - start).count() / 1000. - when / 1000.);
            rx.process(nullptr, 0, out, receiverBlock, true);
            for (unsigned i = 0; i < receiverBlock; ++i) if (audio[i] > .62f) {
                const auto at = frame + i;
                // После дробного SRC один импульс иногда даёт два соседних сэмпла выше порога, но это один пик.
                if (heard.empty() || at - heard.back().frame > 8) heard.push_back({at, audio[i]});
                else if (audio[i] > heard.back().level) heard.back() = {at, audio[i]};
            }
            if (frame % 5120 == 0) samples.push_back({frame, source(rx, sender.key())});
            frame += receiverBlock;
        }
    }
    const auto wall = quantiles(scheduler);
    unsigned last = 0, unexpected = 0;
    std::vector<double> before, after;
    for (const auto& peak : heard) {
        const auto h = peak.frame;
        if (h < firstMarker) { ++unexpected; continue; }
        const auto id = (h - firstMarker) / markerPeriod;
        const auto mark = firstMarker + id * markerPeriod;
        const auto ms = (h - mark) * 1000. / rate;
        if (id + 1 <= last || ms > 25) ++unexpected;
        last = id + 1;
        (mark < impairment ? before : after).push_back(ms);
        std::printf("marker case=%s id=%u input_frame=%u output_frame=%u latency_ms=%.3f\n", impaired ? "impaired" : "clean", id, mark, h, ms);
    }
    for (const auto& sample : samples) if (sample.state.peer.port) {
        std::printf("health t=%.0f ms ", sample.frame * 1000. / rate); report(impaired ? "impaired" : "clean", sample.state);
    }
    const auto s = source(rx, sender.key()); report(impaired ? "impaired/final" : "clean/final", s);
    CHECK(before.size() >= 9 && after.size() >= 17);
    const auto early = quantiles(before), tail = quantiles(after);
    std::printf("latency case=%s markers=%zu before_p50=%.3f after_min/p50/p95/max=%.3f/%.3f/%.3f/%.3f ms callback_scheduler_p95/max=%.3f/%.3f ms\n",
        impaired ? "impaired" : "clean", heard.size(), early.p50, tail.min, tail.p50, tail.p95, tail.max, wall.p95, wall.max);
    CHECK(unexpected == 0 && tail.p95 <= early.p95 + 5.34 && tail.p95 < 18.0 && s.localDrops == 0);
    if (impaired) CHECK(s.recovered >= 4 && s.lost >= 3 && s.pastPackets > 0);
    else CHECK(s.recovered == 0 && s.lost == 0);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    WSADATA wsa;
    CHECK(!WSAStartup(MAKEWORD(2, 2), &wsa));
#endif
    lateAtCallback(); pressureBurst(); jitterRun(false); jitterRun(true);
    std::puts("RTLA real UDP deadline, burst pressure, clean and impaired marker latency: PASS");
#ifdef _WIN32
    WSACleanup();
#endif
}
