/* Узлы tests/stream_catchup.py. Служебный SOCK_SEQPACKET наследуется от стенда,
 * сетевой трафик идёт только через UDP ядра. Сырые дорожки читаются один раз до старта.
 * Вызовы publish/watch выполняются в GUI-потоке сетевого Qt-теста. */
#pragma once
#include "../src/stream_lc3plus.h"
#include <sys/socket.h>

namespace catchup_test {
static int controlFd() { return qEnvironmentVariableIntValue("UTUN_CATCHUP_FD"); }

static bool reply(const QByteArray& data) {
    if (::send(controlFd(), data.data(), data.size(), MSG_DONTWAIT | MSG_NOSIGNAL) == data.size()) return true;
    qCritical("catchup control send failed errno=%d", errno);
    return false;
}

// Обработка команд на GUI-потоке, не блокирует poll ядра. Закрытие родителя останавливает оба узла.
template<class Tick> static bool serve(Tick tick) {
    QEventLoop loop;
    QTimer timer;
    timer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
        char buf[64];
        const auto n = ::recv(controlFd(), buf, sizeof(buf), MSG_DONTWAIT);
        if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            qCritical("catchup control disconnected n=%lld errno=%d", (long long)n, errno);
            loop.exit(1); return;
        }
        const QByteArray command(buf, n > 0 ? n : 0);
        if (command == "stop") { loop.exit(0); return; }
        if (!tick(command)) { qCritical() << "catchup node failed, command" << command; loop.exit(1); }
    });
    timer.start(5);
    return loop.exec() == 0;
}

static void publish(const QString& group) {
    constexpr int width = 640, height = 360, pixels = width * height * 3 / 2;
    QFile raw("video.nv12"), pcm("audio.pcm");
    QVERIFY(raw.open(QIODevice::ReadOnly) && pcm.open(QIODevice::ReadOnly));
    const auto images = raw.readAll(), samples = pcm.readAll();
    QVERIFY(images.size() >= pixels && !(images.size() % pixels) && samples.size() >= 240);
    const auto id = gui_stream_next_id();
    stream_media_format format{width, height, 0, STREAM_MEDIA_H264, STREAM_MEDIA_LC3PLUS_STEREO, 1, 1, {}};
    LiveVideoConfig config;
    config.width = width; config.height = height; config.backend = "libx264"; config.bitrate = 1400000;
    LiveVideoEncoder codec;
    QVERIFY2(codec.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(codec.error()));
    std::unique_ptr<void, decltype(&streamLc3Destroy)> lc3(streamLc3Create(true), streamLc3Destroy);
    QVERIFY(lc3);
    QVERIFY(gui_stream_publish_open(id, group, format));
    auto close = qScopeGuard([&] { gui_stream_publish_stop(id); });
    QVERIFY(gui_stream_publish_audio(id, true));
    stream_publisher_status status{};
    QTRY_VERIFY_WITH_TIMEOUT(gui_stream_publish_status(id, status) && status.state == STREAM_PUBLISHER_LIVE, 5000);
    std::atomic<bool> running{true};
    std::atomic<unsigned> sentVideo{0}, sentAudio{0}, refused{0};
    const auto start = stream_latency_now() + 50000;
    auto waitFor = [](uint64_t pts) {
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::microseconds(pts)));
    };
    qInfo("catchup source H264 640x360 30 fps + LC3plus 48 kHz stereo 1.25ms, start_us=%llu", (unsigned long long)start);
    std::thread sound([&] {
        for (uint64_t i = 0; running; ++i) {
            const auto pts = start + i * 1250;
            waitFor(pts);
            const auto* data = samples.constData() + 240 * (i % (samples.size() / 240));
            uint8_t bytes[40];
            const int size = streamLc3Encode(lc3.get(), reinterpret_cast<const int16_t*>(data), bytes);
            const int ok = size > 0 ? gui_stream_publish_feed(id, false, pts, false,
                QByteArray::fromRawData(reinterpret_cast<const char*>(bytes), size)) : -1;
            if (ok < 0) { qCritical("LC3plus publish failed size=%d", size); running = false; break; }
            if (ok) ++sentAudio;
            else ++refused;
        }
    });
    std::thread picture([&] {
        for (uint64_t i = 0; running; ++i) {
            const auto pts = start + i * 1000000 / 30;
            waitFor(pts);
            const auto* data = images.constData() + pixels * (i % (images.size() / pixels));
            const LiveNv12Frame frame{QByteArray::fromRawData(data, pixels), QSize(width, height)};
            stream_publisher_status current{};
            QList<LiveEncodedFrame> output;
            const bool key = i % 30 == 0 || (gui_stream_publish_status(id, current) && current.need_key);
            if (!codec.encodeNv12(frame, pts, key, output)) {
                qCritical() << "H264 encode failed" << codec.error(); running = false; break;
            }
            for (const auto& unit : output) {
                const int ok = gui_stream_publish_stripe(id, 0, unit.pts, unit.key, unit.key, unit.data, format);
                if (ok < 0) { qCritical("H264 publish failed"); running = false; break; }
                if (ok) ++sentVideo;
                else ++refused;
            }
        }
    });
    auto stop = qScopeGuard([&] { running = false; sound.join(); picture.join(); });
    const bool success = serve([&](const QByteArray& cmd) {
        if (!running || cmd.isEmpty()) return running.load();
        if (cmd != "stats" || !gui_stream_publish_status(id, status) || status.state != STREAM_PUBLISHER_LIVE) return false;
        return reply(QByteArray("tx ") + QByteArray::number(stream_latency_now()) + ' ' + QByteArray::number(sentVideo.load())
            + ' ' + QByteArray::number(sentAudio.load()) + ' ' + QByteArray::number(refused.load())
            + ' ' + QByteArray::number(status.transport_bytes) + ' ' + QByteArray::number(status.inflight_bytes)
            + ' ' + QByteArray::number(status.retransmits) + ' ' + QByteArray::number(status.video_discarded)
            + ' ' + QByteArray::number(status.acked_1s));
    });
    qInfo("catchup publisher sent video=%u audio=%u refused=%u", sentVideo.load(), sentAudio.load(), refused.load());
    QVERIFY(success && sentVideo && sentAudio);
}

static void watch(const QString& group, const LiveStreamSource& source) {
    auto* manager = SoundManager::instance();
    alsaOpenError = -ENODEV;
    manager->setLinuxAudioRouting({}, manager->captureDevice(), true);
    streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false);
    streamPlaybackExtraMs = 0; streamPlaybackAudioExtraMs = 0;
    QFile sound("audio.csv"), picture("video.csv"), histogram("reserve.csv");
    QVERIFY(sound.open(QIODevice::WriteOnly) && picture.open(QIODevice::WriteOnly) && histogram.open(QIODevice::WriteOnly));
    QTextStream a(&sound), v(&picture), h(&histogram);
    h << "at,delivery,audio_hold,video_hold";
    for (char track : {'a', 'v', 'A', 'V'})
        for (int i = 0; i <= STREAM_RESERVE_MAX_MS; ++i) h << ',' << track << i;
    h << '\n';
    a << "at,pts,edge,fed,target,lead,interval,dropped,mirror,paul,silence,dsp,slow,gain,late,frames,before,floor,history,media,tail,window,request,refill\n";
    v << "at,pts,edge,position,reserve,target,floor_age,offset,shift,frame,queued,tempo,waiting,input,kind\n";
    enabled = true;
    auto reset = qScopeGuard([] { enabled = false; });
    StreamPlayerWindow window(group, source.id, source.epoch, "Low latency network test");
    window.show();
    unsigned shown = 0, heard = 0;
    bool started = false;
    auto drain = [&] {
        return audio.drain([&](const Audio& s) {
            heard += s.media;
            a << s.at << ',' << s.pts << ',' << s.edge << ',' << s.fed << ',' << s.target << ',' << s.lead << ',' << s.interval << ','
              << s.dropped << ',' << s.mirror << ',' << s.paul << ',' << s.silence << ',' << s.dsp << ',' << s.slow << ',' << s.gain
              << ',' << s.late << ',' << s.frames << ',' << s.before << ',' << s.floor << ',' << s.history << ',' << s.media << ','
              << s.tail << ',' << s.window << ',' << s.request << ',' << s.refill << '\n';
            return a.status() == QTextStream::Ok;
        }) && video.drain([&](const Video& s) {
            shown += s.kind == 1;
            v << s.at << ',' << s.pts << ',' << s.edge << ',' << s.position << ',' << s.reserve << ',' << s.target << ','
              << s.floorAge << ',' << s.offset << ',' << s.shift << ',' << s.frame << ',' << s.queued << ',' << s.tempo << ','
              << s.waiting << ',' << s.input << ',' << s.kind << '\n';
            return v.status() == QTextStream::Ok;
        }) && reserves.drain([&](const Reserve& s) {
            h << s.at << ',' << s.delivery << ',' << s.audioHold << ',' << s.videoHold;
            for (const auto* track : {&s.audio, &s.video})
                for (const double gap : track->gap_us) h << ',' << qRound64(gap);
            for (const auto* track : {&s.audio, &s.video})
                for (const auto total : track->total_us) h << ',' << total;
            h << '\n';
            return h.status() == QTextStream::Ok;
        });
    };
    const bool success = serve([&](const QByteArray& cmd) {
        if (!drain() || window.failed() || audio.lost || video.lost || reserves.lost) return false;
        if (!started && shown >= 20 && heard >= 24000 && nonzeroSamples) {
            started = true;
            if (!reply("ready")) return false;
        }
        if (const auto end = decoderEnd.exchange(0)) {
            if (!reply("video " + QByteArray::number(decoderStart.load()) + ' ' + QByteArray::number(end))) return false;
        }
        if (cmd.isEmpty()) return true;
        const auto now = stream_latency_now();
        if (cmd == "stats") return reply("rx " + QByteArray::number(now) + ' ' + QByteArray::number(shown)
            + ' ' + QByteArray::number(heard) + ' ' + QByteArray::number(nonzeroSamples.load()));
        const auto ms = cmd.mid(cmd.indexOf(' ') + 1).toUInt();
        if (!ms || ms > 1000) return false;
        if (cmd.startsWith("video ")) { videoPauseMs = ms; return true; }
        if (!cmd.startsWith("pcm ")) return false;
        pausePcmUntil = now + ms * 1000;
        qInfo("catchup PCM input pause at_us=%llu duration_ms=%u", (unsigned long long)now, ms);
        return reply("pcm " + QByteArray::number(now) + ' ' + QByteArray::number(pausePcmUntil.load()));
    });
    window.stopAsync();
    QTRY_VERIFY_WITH_TIMEOUT(window.released(), 5000);
    QVERIFY(drain());
    a.flush(); v.flush(); h.flush();
    QVERIFY(!reserves.lost && h.status() == QTextStream::Ok);
    qInfo("catchup viewer frames=%u media_frames=%u lost audio=%u video=%u", shown, heard, audio.lost.load(), video.lost.load());
    QVERIFY(success && started && !audio.lost && !video.lost && a.status() == QTextStream::Ok && v.status() == QTextStream::Ok);
}
}
