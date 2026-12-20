#include "video_remote.h"
#include "video_controls.h"
#include "videoplayer_engine.h"
#include "videoplayer_window.h"
#include "chat/chat_mp3.h"
#include "debug_config.h"
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QtEndian>
#include <algorithm>

VideoRemoteController::VideoRemoteController(VideoPlayerWindow* window)
    : QObject(window), player(window), panel(window->controls()), engine(panel->engine()) {
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, this, [this] {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video remote: timed out gesture=%s", qPrintable(gesture));
        release();
    });
    connect(panel, &VideoControls::localInput, this, &VideoRemoteController::release);
    connect(panel, &VideoControls::bookmarkFile, this, [this] {
        timeout.stop();
        gesture.clear();
        owner.clear();
        opening = true;
        if (!session.isEmpty() && (!player->source() || player->source()->group != QString::fromLatin1(channel.toHex()))) {
            announce("closed");
            session.clear();
        }
        received.clear();
        viewers.clear();
    });
    connect(engine, &VideoPlayerEngine::speedChanged, this, [this] {
        if (session.isEmpty() || viewers.isEmpty() || engine->playbackClock().kind != VideoPlaybackClock::Ramp) return;
        QJsonObject event{{"v", 1}, {"session", session}, {"event", "ramp"}};
        writeMotion(event);
        notifyViewers(event);
    });
    connect(window, &VideoPlayerWindow::fileOpened, this, [this, window] {
        const auto source = window->source();
        if (!source || source->group.isEmpty()) return;
        opening = false;
        channel = QByteArray::fromHex(source->group.toLatin1());
        session = QString::number(QRandomGenerator::system()->generate64(), 16);
        announce("opened");
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video remote: ready group=%.12s session=%s", qPrintable(source->group), qPrintable(session));
    });
    connect(window, &VideoPlayerWindow::closed, this, [this] {
        timeout.stop();
        if (!session.isEmpty()) announce("closed");
        viewers.clear();
        session.clear();
    });
}

void VideoRemoteController::announce(const QString& event) {
    const QJsonObject data{{"v", 1}, {"session", session}, {"event", event}};
    emit remoteEvent(channel, {}, QJsonDocument(data).toJson(QJsonDocument::Compact));
}

void VideoRemoteController::notifyViewers(const QJsonObject& event) {
    const auto bytes = QJsonDocument(event).toJson(QJsonDocument::Compact);
    for (auto it = viewers.begin(); it != viewers.end();) {
        if (it.value().elapsed() >= 2000) it = viewers.erase(it);
        else {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: event=%s session=%s stamp=%lld peer=%.12s",
                        qPrintable(event["event"].toString()), qPrintable(session), (long long)stamp, it.key().toHex().constData());
            emit remoteEvent(channel, it.key(), bytes);
            ++it;
        }
    }
}

void VideoRemoteController::release() {
    if (gesture.isEmpty()) return;
    timeout.stop();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: release %s resume=%d", qPrintable(gesture), resume);
    if (gesture == "jog") engine->endJog();
    else if (resume) engine->play();
    gesture.clear();
    owner.clear();
}

bool VideoRemoteController::command(const QByteArray& peer, const QJsonObject& r, qint64 seq) {
    const auto op = r["op"].toString();
    const int v = r["value"].toInt(INT_MIN);
    if (panel->localDrag() || (engine->jogHeld() && gesture != "jog")) return false;
    if (op == "begin") {
        const auto kind = r["kind"].toString();
        if (!gesture.isEmpty() || (kind != "seek" && kind != "jog")) return false;
        resume = engine->state() == VideoPlayerEngine::Playing;
        if (kind == "jog") {
            engine->beginJog();
            if (!engine->jogHeld()) return false;
            jogAnchor = engine->presentationMs();
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: jog grab=%lld phone=%dms anchor=%.2fms pts=%lldms slider=%.2fx",
                        (long long)seq, v, jogAnchor, (long long)engine->originalPts(), engine->sliderRate());
        } else if (resume) engine->pause();
        owner = peer;
        gesture = kind;
        grab = seq;
        timeout.start(1100);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: grab %s seq=%lld", qPrintable(gesture), (long long)seq);
        return true;
    }
    if (op == "move" || op == "end" || op == "hold") {
        if (gesture.isEmpty() || peer != owner || r["grab"].toDouble() != grab) return false;
        if (op == "hold") {
            timeout.start(1100);
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: hold grab=%lld display=%.2fms", (long long)grab, engine->presentationMs());
            return true;
        }
        if (gesture == "seek") {
            if (v < 0 || v > engine->durationMs()) return false;
            if (engine->positionMs() != v) engine->seekMs(v);
        } else if (r.contains("delta") || op == "move") {
            // Отсутствие delta при отпускании означает захват без движения. Нулевое смещение — возврат к началу жеста.
            const int delta = r["delta"].toInt(INT_MIN);
            if (delta < -engine->durationMs() || delta > engine->durationMs()) return false;
            const auto target = std::clamp(jogAnchor + delta, 0., double(engine->durationMs()));
            if (qAbs(engine->jogInputMs() - target) >= .5) engine->moveJog(target);
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: jog grab=%lld delta=%dms target=%.2fms display=%.2fms pts=%lldms",
                        (long long)grab, delta, target, engine->presentationMs(), (long long)engine->originalPts());
        }
        timeout.start(1100);
        if (op == "end") release();
        return true;
    }
    if (!gesture.isEmpty()) return false;
    const bool slow = engine->motion() == VideoPlayerEngine::Slow;
    if (op == "play" && (v == 0 || v == 1)) {
        if (engine->playRequested() != bool(v)) panel->togglePlay(false);
    } else if (op == "adjacent" && (v == 1 || v == -1)) return panel->adjacentVideo(v > 0);
    else if (op == "step" && (v == 1 || v == -1)) engine->stepFrame(v);
    else if (op == "volume" && v >= 0 && v <= 100) panel->setVolumePercent(v);
    else if (op == "compressor") return engine->setCompressorDb(v);
    else if (op == "mute") panel->mute();
    else if (op == "slow" && (v == 0 || v == 1)) panel->setPlaybackMode(v, false);
    else if (op == "audio" && v >= 0 && v <= 2) engine->setSlowAudio(VideoAudioMode(v));
    else if (op == "rate" && slow && v >= -300 && v <= 300) engine->setSlowRate(v / 100.f);
    else if (op == "speed" && !slow && v >= 25 && v <= 300) panel->setPlaybackMode(false, false, v / 100.f);
    else if (op == "smooth" && !slow && engine->motionEnabled() && engine->motionAvailable()) panel->setPlaybackMode(false, true);
    else if (op == "prev" || op == "next") return panel->adjacentBookmark(op == "next");
    else if (r["rev"].toInt(-1) != panel->bookmarkRevision()) return false;
    else if (op == "select") return panel->chooseBookmark(v, false);
    else if (op == "enter" && v == panel->selectedBookmark()) return panel->chooseBookmark(v, true);
    else if (op == "edit") return panel->changeBookmark(r["from"].toInt(-2), v);
    else return false;
    return true;
}

void VideoRemoteController::writeMotion(QJsonObject& out) {
    const auto clock = engine->playbackClock();
    out["stamp"] = double(++stamp);
    out["playing"] = engine->playRequested();
    out["speed"] = clock.rate;
    // После отпускания движение возможно и при playing=false. Мгновенной скорости для прогноза недостаточно.
    if (clock.kind == VideoPlaybackClock::Return) {
        out["coast"] = QJsonObject{{"start", clock.coast.start}, {"target", clock.coast.target},
                                   {"elapsed", clock.elapsed}, {"scale", clock.scale}};
    } else if (engine->jogCoasting()) {
        out["coast"] = QJsonObject{{"decay", VideoPlayerEngine::JogDecayMs}};
    }
    if (clock.kind != VideoPlaybackClock::Ramp) return;
    out["ramp"] = QJsonObject{{"start", clock.ramp.start}, {"factor", clock.ramp.factor}, {"stop", clock.ramp.stop},
                              {"elapsed", clock.elapsed}, {"duration", VideoPlaybackRamp::Duration}};
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: ramp stamp=%lld elapsed=%.2f start=%.2f stop=%.2f factor=%.3f rate=%.3f",
                (long long)stamp, clock.elapsed, clock.ramp.start, clock.ramp.stop, clock.ramp.factor, clock.rate);
}

void VideoRemoteController::snapshot(QJsonObject& out, const QJsonObject& r) {
    const auto frame = panel->currentFrameNumber();
    out["position"] = double(engine->positionMs());
    out["display"] = engine->presentationMs();
    out["duration"] = double(engine->durationMs());
    writeMotion(out);
    out["rate"] = qRound(engine->sliderRate() * 100);
    out["mode"] = int(engine->motion());
    out["smooth"] = engine->motionEnabled() && engine->motionAvailable();
    out["audio"] = int(engine->slowAudio());
    out["volume"] = panel->volumePercent();
    out["compressor"] = engine->compressorDb();
    out["start"] = double(engine->cachedStartMs());
    out["stop"] = double(engine->cachedEndMs());
    out["frame"] = double(frame.value);
    out["exact"] = frame.exact;
    out["selected"] = double(panel->selectedBookmark());
    out["rev"] = panel->bookmarkRevision();
    out["count"] = int(panel->bookmarks().size());
    if (gesture == "jog") {
        out["grab"] = double(grab);
        out["anchor"] = jogAnchor;
    }
    if (r["session"].toString() != session) {
        out["history"] = panel->hasVideoHistory();
        return;
    }
    // Не больше одного дополнительного блока на ответ. Контрольные команды не повторяют индексы.
    if (r["op"] != "state") return;
    const int first = r["rev"].toInt(-1) == panel->bookmarkRevision() ? r["first"].toInt(0) : 0;
    QByteArray bytes;
    const auto append = [&](qint64 ms) {
        const auto be = qToBigEndian(qint32(ms));
        bytes.append(reinterpret_cast<const char*>(&be), 4);
    };
    const auto target = r["frameAt"].toInt(-1);
    if (engine->motion() == VideoPlayerEngine::Slow && target >= 0 && target <= engine->durationMs()) {
        const auto window = panel->remoteFrames(target);
        out["frameAt"] = target;
        out["sent"] = r["sent"];
        if (window.marks.isEmpty()) return;
        for (auto mark : window.marks) {
            append(mark.ms);
            bytes.append(char(mark.key));
        }
        out["frames"] = QString::fromLatin1(bytes.toBase64());
        out["left"] = window.first;
        out["right"] = window.last;
    } else if (first >= 0 && first < panel->bookmarks().size()) {
        out["first"] = first;
        for (int i = first; i < panel->bookmarks().size() && i - first < 180; ++i) append(panel->bookmarks()[i]);
        out["marks"] = QString::fromLatin1(bytes.toBase64());
    } else if (!r["keys"].toBool() && !panel->keyMap().isEmpty()) out["keys"] = QString::fromLatin1(panel->keyMap().toBase64());
}

QByteArray VideoRemoteController::reply(const QByteArray& group, const QByteArray& peer, const QByteArray& payload) {
    if (opening || session.isEmpty() || group != channel || engine->state() == VideoPlayerEngine::Stopped) return {};
    const auto r = QJsonDocument::fromJson(payload).object();
    if (r.contains("event")) return {}; // Уведомление другого ПК в той же группе устройств.
    const auto op = r["op"].toString();
    const double n = r["seq"].toDouble();
    if (r["v"].toInt() != 1 || op.isEmpty() || n < 1 || n > 9007199254740991. || n != qint64(n)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video remote: invalid request bytes=%d", int(payload.size()));
        return {};
    }
    QJsonObject out{{"session", session}, {"seq", n}, {"v", 1}};
    if (op != "probe") {
        if (op == "state") {
            player->remotePolled();
            viewers[peer].start();
        } else {
            auto& last = received[peer];
            const bool fresh = r["session"].toString() == session && n > last;
            if (fresh) last = qint64(n);
            const bool ok = fresh && command(peer, r, last);
            if (!ok) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video remote: refused op=%s seq=%.0f fresh=%d rev=%d/%d gesture=%s local=%d",
                                qPrintable(op), n, fresh, r["rev"].toInt(-1), panel->bookmarkRevision(), qPrintable(gesture), panel->localDrag());
            else if (op == "hold" || op == "move") return {};
            else if (op == "rate" || op == "volume")
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: %s=%d", qPrintable(op), r["value"].toInt());
            else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: applied op=%s seq=%.0f", qPrintable(op), n);
            out["ok"] = ok;
        }
        snapshot(out, r);
    }
    const auto bytes = QJsonDocument(out).toJson(QJsonDocument::Compact);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: %s seq=%.0f bytes=%d", qPrintable(op), n, int(bytes.size()));
    if (bytes.size() > CHAT_MP3_MAX_PAYLOAD) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video remote: response too large bytes=%d", int(bytes.size()));
        return {};
    }
    return bytes;
}
