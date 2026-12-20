#include "audio_workers.h"
#include "debug_config.h"
#include "test_support.h"

#include <cmath>
#include <numbers>

using namespace aec_test;
using namespace rtla_test;

static void checkMumbleToRtla() {
    Udp wire;
    TxConfig config;
    config.to[0] = wire.key();
    TxSender tx;
    CHECK(tx.start(config, Rate, 1, MumbleFrame).empty());
    CHECK(waitFor([&] { return tx.status().state == TxState::ready; }));
    MicWorker mic;
    CHECK(mic.start(tx, 0, false, false, AecProfile::mumbleMixed).isEmpty());

    const auto at = nowUs();
    std::array<int16_t, MumbleFrame> pcm;
    std::array<int16_t, MumbleFrame * 2> reference{};
    for (unsigned i = 0; i < MumbleFrame; ++i) pcm[i] = int16_t(4000 * std::sin(2 * std::numbers::pi * 440 * i / Rate));
    unsigned micBlock = 0, refBlock = 0;
    auto capture = [&](bool gap = false) { mic.capture(pcm.data(), MumbleFrame, at + frameUs(micBlock++ * MumbleFrame), 5, gap, false, true); };
    auto render = [&] { mic.render(reference.data(), MumbleFrame, at + frameUs(refBlock++ * MumbleFrame), 9, false, true); };
    uint16_t sequence = 0;
    auto receive = [&](bool bypass, bool silence) {
        bool audible = false;
        for (unsigned i = 0; i < MumbleFrame / 120; ++i) {
            std::array<uint8_t, maxDatagram> data;
            std::array<float, maxSamples> out;
            sockaddr_in peer{};
            const auto bytes = wire.take(data.data(), peer, 300);
            Packet packet;
            CHECK(bytes > 0 && !parsePacket(data.data(), size_t(bytes), packet));
            CHECK(packet.seq == sequence++ && packet.channels == 1 && packet.frames == 120);
            CHECK(!decodeBlock(packet, packet.current, out.data()));
            for (unsigned j = 0; j < packet.frames; ++j) {
                if (bypass) CHECK(out[j] == pcm[i * packet.frames + j] / 32768.f);
                if (silence) CHECK(out[j] == 0.f);
                audible |= std::abs(out[j]) > 0.02f;
            }
        }
        return audible;
    };

    capture(); render(); // S1a: одиночный mic остаётся в очереди; по RTLA идёт только тишина.
    CHECK(!receive(false, true));
    capture(); render(); // Постфильтр ещё не выдал предыдущий кадр.
    CHECK(!receive(false, true));
    mic.setBypassAec(true);
    capture(); render();
    CHECK(receive(true, false));
    mic.setBypassAec(false);
    bool audible = false;
    for (unsigned i = 0; i < 7; ++i) { capture(); render(); audible |= receive(false, false); }
    CHECK(audible); // Нулевой референс не превращает тон микрофона в тишину.
    capture(true); render();
    CHECK(!receive(false, true)); // При разрыве в RTLA не попадает необработанный звук.
    mic.stop(); tx.stop();
}

static void checkHihatToRtla(int fft, AecProfile profile, const QString& model = {}) {
    const unsigned processorDelay = profile == AecProfile::localvqe ? LocalVqeEcho::captureDelayFrames()
        : profile == AecProfile::webrtc ? WebRtcEcho::captureDelayFrames() : MumbleFrame;
    const unsigned warmup = 1 + (processorDelay + MumbleFrame - 1) / MumbleFrame;
    Udp wire;
    TxConfig config;
    config.to[0] = wire.key();
    TxSender tx;
    CHECK(tx.start(config, Rate, 1, MumbleFrame).empty());
    CHECK(waitFor([&] { return tx.status().state == TxState::ready; }));
    HihatConfig hihat;
    hihat.armed = true; hihat.fft = fft;
    MicWorker mic;
    CHECK(mic.start(tx, 0, true, false, profile, false, hihat, model).isEmpty());

    const auto at = nowUs();
    unsigned lag = unsigned(fft) / 2;
    uint16_t sequence = 0;
    std::array<int16_t, MumbleFrame> pcm;
    std::array<int16_t, MumbleFrame * 2> reference{};
    for (unsigned block = 0; block < warmup + 5; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) pcm[i] = int16_t((block + 1) * 1000 + i);
        const auto first = at + frameUs(block * MumbleFrame);
        mic.capture(pcm.data(), MumbleFrame, first, 5, false, false, true);
        mic.render(reference.data(), MumbleFrame, first, 9, false, true);
        for (unsigned p = 0; p < MumbleFrame / 120; ++p) {
            std::array<uint8_t, maxDatagram> data;
            std::array<float, maxSamples> out;
            sockaddr_in peer{};
            const auto bytes = wire.take(data.data(), peer, 300);
            Packet packet;
            CHECK(bytes > 0 && !parsePacket(data.data(), size_t(bytes), packet));
            CHECK(packet.seq == sequence++ && packet.channels == 1 && packet.frames == 120);
            CHECK(!decodeBlock(packet, packet.current, out.data()));
            for (unsigned j = 0; j < packet.frames; ++j) {
                const int source = int(block * MumbleFrame + p * packet.frames + j) - int(MumbleFrame + processorDelay + lag);
                const int v = block * MumbleFrame + p * packet.frames + j >= warmup * MumbleFrame + lag && source >= 0 ? (source / int(MumbleFrame) + 1) * 1000 + source % int(MumbleFrame) : 0;
                CHECK(out[j] == v / 32768.f);
            }
        }
        if (block >= warmup) {
            SpectrumColumn column;
            CHECK(waitFor([&] { return mic.takeSpectrum(column); }));
            CHECK(column.hop == lag);
            for (unsigned p = 1; p < MumbleFrame / lag; ++p) CHECK(waitFor([&] { return mic.takeSpectrum(column); }));
        }
        if (block == 2) mic.setHihatEnabled(false); // Отключение эффекта не меняет сдвиг RTLA.
    }
    mic.stop(); tx.stop();
}

int main(int argc, char** argv) {
    debug_config_init();
#ifdef _WIN32
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    Udp wire;
    TxConfig txCfg;
    txCfg.to[0] = wire.key();
    TxSender tx;
    CHECK(tx.start(txCfg, Rate, 1, Frame).empty());
    CHECK(waitFor([&] { return tx.status().state == TxState::ready; }));
    MicWorker mic;
    CHECK(mic.start(tx, 0).isEmpty());

    uint16_t sequence = 0;
    auto read = [&](bool silence, const int16_t* bypassPcm = nullptr) {
        std::array<uint8_t, maxDatagram> data;
        std::array<float, maxSamples> pcm;
        sockaddr_in peer{};
        bool audible = false;
        for (unsigned i = 0; i < 8; ++i) {
            const auto bytes = wire.take(data.data(), peer, 300);
            Packet packet;
            CHECK(bytes > 0 && !parsePacket(data.data(), size_t(bytes), packet));
            CHECK(packet.seq == sequence++ && packet.channels == 1 && packet.frames == 120);
            CHECK(decodeBlock(packet, packet.current, pcm.data()) == 0);
            for (unsigned s = 0; s < packet.frames; ++s) {
                if (silence) CHECK(pcm[s] == 0);
                if (bypassPcm) CHECK(pcm[s] == bypassPcm[i * packet.frames + s] / 32768.f);
                audible |= std::abs(pcm[s]) > 0.02f;
            }
        }
        return audible;
    };

    const auto at = nowUs();
    std::array<int16_t, Frame> raw;
    std::array<int16_t, Frame * 2> render{};
    for (unsigned j = 0; j < Frame; ++j) raw[j] = int16_t(2000 * std::sin(2 * std::numbers::pi * 440 * j / Rate));
    mic.capture(raw.data(), Frame, at, 5, false, false, true);
    CHECK(!read(true)); // Без референса сырой микрофон не должен появиться даже в первом пакете.
    bool audible = false;
    for (unsigned i = 1; i < 6; ++i) {
        const auto first = at + frameUs(i * Frame);
        mic.render(render.data(), Frame, first, 9, false, true);
        mic.capture(raw.data(), Frame, first, 5, false, false, true);
        audible |= read(false);
    }
    CHECK(audible); // Действительный нулевой референс оставляет голос вместо сетевой тишины.
    const auto hole = at + frameUs(6 * Frame);
    mic.render(render.data(), Frame, hole, 9, false, true);
    mic.capture(raw.data(), Frame, hole, 5, true, false, true);
    CHECK(!read(true)); // Разрыв захвата: фильтр сброшен, первый кадр после разрыва заглушён.

    mic.setBypassAec(true);
    mic.capture(raw.data(), Frame, hole + frameUs(Frame), 5, false, false, true);
    CHECK(read(false, raw.data())); // Без референса в явном обходе передаётся точный сырой PCM.
    mic.setBypassAec(false);
    mic.capture(raw.data(), Frame, hole + frameUs(2 * Frame), 5, false, false, true);
    CHECK(!read(true)); // Очищенный тракт возвращается на том же UDP-потоке.

    mic.stop(); tx.stop(); wire.close();
    checkMumbleToRtla();
    for (int fft : {480, 960}) {
        checkHihatToRtla(fft, AecProfile::mumbleMixed);
        if (WebRtcEcho::available()) checkHihatToRtla(fft, AecProfile::webrtc);
        if (LocalVqeEcho::available()) {
            CHECK(argc == 2);
            checkHihatToRtla(fft, AecProfile::localvqe, QString::fromLocal8Bit(argv[1]));
        }
    }
#ifdef _WIN32
    WSACleanup();
#endif
    std::puts("Capture worker to RTLA: missing ref, capture gap, local tone and live AEC bypass: PASS");
}
