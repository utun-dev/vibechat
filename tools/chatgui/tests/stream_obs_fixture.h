/* Синтетический OBS с настоящим framing/mapping и часами захвата. Работает в GUI-потоке теста. */
#pragma once
#include "../src/stream_obs_input.h"
#include "../../obs-bridge/protocol.h"
#include "../../../src/call/call_video_playout.h"
#include <array>
#include <cmath>
#include <cstring>

class StreamObsFixture : public QObject {
    QLocalSocket socket;
    QTimer timer;
    QByteArray input;
    VideoCaptureBuffer mapping;
    std::array<bool, obsipc::Slots> busy{};
    uint64_t session = 0;
    int64_t nextVideo = 0, audioOrigin = 0;
    uint64_t samples = 0;
    void send(obsipc::Type type, uint64_t id, const QByteArray& payload = {}) {
        QByteArray bytes(obsipc::Header, Qt::Uninitialized);
        obsipc::header(bytes.data(), type, id, payload.size()); socket.write(bytes + payload);
    }

    void tick() {
        constexpr unsigned width = 320, height = 180, AudioFrames = 1024;
        const auto now = call_video_playout_now_us();
        if (now >= nextVideo) {
            for (unsigned i = 0; i < busy.size(); ++i) if (!busy[i]) {
                auto* frame = mapping.data() + i * obsipc::MaxFrame;
                std::memset(frame, (nextVideo / 33333) % 30 ? 90 : 220, width * height);
                for (unsigned j = 0; j < width * height / 2; j += 2) { frame[width * height + j] = 90; frame[width * height + j + 1] = 185; }
                QByteArray video(9, Qt::Uninitialized); video[0] = char(i);
                obsipc::put(video.data() + 1, uint64_t(nextVideo) * 1000, 8);
                busy[i] = true; send(obsipc::Frame, session, video); break;
            }
            nextVideo += 33333;
        }
        auto first = uint64_t(audioOrigin) * 1000 + samples * 1000000000 / 48000;
        if (uint64_t(now) * 1000 < first + AudioFrames * 1000000000ull / 48000 + uint64_t(audioDelayUs) * 1000) return;
        QByteArray audio(8 + 4 * AudioFrames, Qt::Uninitialized); obsipc::put(audio.data(), first, 8);
        for (unsigned i = 0; i < AudioFrames; ++i) {
            const auto v = int16_t(12500. * std::sin(6.283185307 * 1700. * (samples + i) / 48000.));
            obsipc::put(audio.data() + 8 + 4 * i, 0, 2); obsipc::put(audio.data() + 10 + 4 * i, uint16_t(v), 2);
        }
        samples += AudioFrames; send(obsipc::Pcm, session, audio);
    }
public:
    bool rejectStart = false, protocolError = false;
    unsigned audioDelayUs = 0; // Дополнительное опоздание доставки PCM, без изменения исходных PTS.
    unsigned starts = 0, stops = 0;
    explicit StreamObsFixture(const QString& endpoint = StreamObsInput::endpoint()) {
        timer.setInterval(4); timer.setTimerType(Qt::PreciseTimer);
        connect(&timer, &QTimer::timeout, this, [this] { tick(); });
        connect(&socket, &QLocalSocket::disconnected, this, [this] { timer.stop(); });
        connect(&socket, &QLocalSocket::connected, this, [this] {
            QByteArray hello(4, Qt::Uninitialized); obsipc::put(hello.data(), obsipc::Version, 4); send(obsipc::Hello, 0, hello);
        });
        connect(&socket, &QLocalSocket::readyRead, this, [this] {
            input += socket.readAll();
            while (input.size() >= obsipc::Header) {
                const auto n = qsizetype(obsipc::get(input.constData(), 4)) + 4;
                if (n < obsipc::Header || n > obsipc::MaxBody + 4) { protocolError = true; socket.abort(); return; }
                if (n > input.size()) return;
                const auto type = input[4]; const auto id = obsipc::get(input.constData() + 5, 8);
                const auto payload = input.mid(obsipc::Header, n - obsipc::Header); input.remove(0, n);
                if (type == obsipc::Start) {
                    ++starts;
                    if (rejectStart) { send(obsipc::Error, id, "Fixture rejected start"); continue; }
                    if (!mapping.attach(QString::fromUtf8(payload), obsipc::MapBytes)) { protocolError = true; socket.abort(); return; }
                    session = id; busy.fill(false); nextVideo = audioOrigin = call_video_playout_now_us(); samples = 0;
                    QByteArray size(8, Qt::Uninitialized); obsipc::put(size.data(), 320, 4); obsipc::put(size.data() + 4, 180, 4);
                    send(obsipc::Format, id, size); timer.start();
                } else if (type == obsipc::Stop) {
                    ++stops;
                    if (id == session) { timer.stop(); mapping.close(); session = 0; }
                } else if (type == obsipc::Ack && id == session && payload.size() == 1 && uint8_t(payload[0]) < busy.size()) {
                    busy[uint8_t(payload[0])] = false;
                }
            }
        });
        socket.connectToServer(endpoint);
    }

    void disconnect() { timer.stop(); socket.abort(); mapping.close(); }
};
