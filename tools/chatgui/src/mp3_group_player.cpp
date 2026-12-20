#include "mp3_group_player.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"
#include "mp3_duck_controls.h"
#include "mp3_mouse_slider.h"
#include "mp3_network_audio.h"
#include "../../cgathui_common/mp3/mp3_listener.h"
#include "mp3_player_window.h"
#include "mp3_spectrum.h"
#include "sound_manager.h"
#include "../transport/gui_bridge.h"
#include "chat/chat_mp3.h"
#include "debug_config.h"
#include "u_async.h"

#include <QDialog>
#include <QPushButton>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMap>
#include <QPointer>
#include <QRandomGenerator>
#include <QThreadPool>
#include <QTimer>
#include <QVBoxLayout>
#include <QtEndian>
#include <algorithm>

namespace {
using namespace Mp3NetworkAudio;
constexpr uint64_t Inactive = UINT64_MAX;

const uint8_t* data(const QByteArray& p) { return reinterpret_cast<const uint8_t*>(p.constData()); }
uint64_t nonce() { const auto v = QRandomGenerator::system()->generate64(); return v ? v : 1; }
QByteArray key(const QString& hex) {
    const auto input = hex.toLatin1(), decoded = QByteArray::fromHex(input);
    return decoded.size() == 32 && decoded.toHex() == input ? decoded : QByteArray{};
}
void append(QByteArray& p, uint64_t value) {
    const auto wire = qToBigEndian<quint64>(value);
    p.append(reinterpret_cast<const char*>(&wire), 8);
}
uint64_t word(const QByteArray& p, size_t off) { return Mp3NetworkAudio::word(encodedView(p), off); }
QByteArray key(const Address& address) { return QByteArray(reinterpret_cast<const char*>(address.data()), address.size()); }
Address address(const QByteArray& key) {
    Address value{};
    std::copy_n(data(key), value.size(), value.begin());
    return value;
}
uint64_t atMixerRate(uint64_t frame, unsigned rate) { return frame / rate * Rate + frame % rate * Rate / rate; }
QByteArray packet(Command command, uint64_t host, uint64_t client, uint64_t generation) {
    QByteArray p; p.append(char(command)); p.append(char(1)); append(p, host); append(p, client); append(p, generation); return p;
}

bool send(chat_mp3_lane lane, const QByteArray& group, const QByteArray& peer, const QByteArray& payload, uint64_t id = 0) {
    return gui_bridge_mp3_send(lane, group.isEmpty() ? nullptr : data(group), peer.isEmpty() ? nullptr : data(peer), data(payload),
                               payload.size(), id) == 0;
}

QString timeText(uint64_t frame) {
    const auto sec = frame / Rate;
    return QStringLiteral("%1:%2").arg(sec / 60, 2, 10, QLatin1Char('0')).arg(sec % 60, 2, 10, QLatin1Char('0'));
}
}

struct Mp3GroupPlayer::Impl {
    struct Server { QByteArray group, peer; uint64_t session, seen; };
    struct Client {
        uint64_t id = 0, touched = 0, generation = 0, next = 0, acknowledged = Inactive, first = 0;
    };
    Mp3GroupPlayer& owner;
    QWidget* parent;
    QTimer timer;
    QThreadPool pool;
    QPointer<Mp3PlayerWindow> remoteWindow;
    QByteArray watched, hostGroup;
    QMap<QByteArray, Server> servers;
    QMap<QByteArray, Client> clients;
    uint64_t hostId = 0, generation = 1, nextAnnounce = 0, origin = 0, end = 0, anchor = 0;
    QString path, title;
    bool playing = false, change = false, scheduled = false;
    int reportedListeners = -1;
    std::unique_ptr<Source> source;

    QByteArray selectedGroup, selectedPeer;
    uint64_t mixId = 0;
    bool attached = false;
    Sink sink;
    int duckDb, duckHoldMs;
    Listener listener{sink, [](const Target& target, Bytes payload) {
        return gui_bridge_mp3_send(CHAT_MP3_CONTROL, target.group.data(), target.peer.data(), payload.data(), payload.size(), 0) == 0;
    }, nonce};
    QDialog* dialog = nullptr;
    QLabel *trackLabel = nullptr, *statusLabel = nullptr, *timeLabel = nullptr;

    Impl(Mp3GroupPlayer& owner, QWidget* parent, int db, int holdMs) : owner(owner), parent(parent),
        duckDb(db), duckHoldMs(holdMs) {
        if (duckDb < 0 || duckDb > MaxDuckDb || duckHoldMs < 0 || duckHoldMs > MaxDuckHoldMs) {
            DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 listener: invalid saved VAD duck depth_db=%d hold_ms=%d", duckDb, duckHoldMs);
            duckDb = std::clamp(duckDb, 0, MaxDuckDb); duckHoldMs = std::clamp(duckHoldMs, 0, MaxDuckHoldMs);
        }
        duckHoldMs = Mp3DuckControls::holdStep(duckHoldMs) * Mp3DuckControls::HoldStepMs;
        sink.setVadDuck(duckDb, duckHoldMs);
        pool.setMaxThreadCount(2);
        timer.setTimerType(Qt::PreciseTimer); timer.setInterval(20);
        QObject::connect(&timer, &QTimer::timeout, &owner, [this] { tick(); });
        timer.start();
    }

    ~Impl() {
        listener.close();
        if (attached) SoundManager::instance()->detachStream(mixId);
        delete dialog;
        source.reset(); pool.waitForDone();
    }

    void updateSources() {
        const auto now = get_time_us();
        const auto available = std::any_of(servers.cbegin(), servers.cend(), [&](const auto& s) {
            return s.group == watched && now - s.seen < PresenceTtl;
        });
        emit owner.sourcesChanged(available);
    }

    uint64_t headBlock(uint64_t now) const {
        if (!playing || now <= anchor) return 0;
        return (now - anchor) / 100000;
    }

    int liveClients(uint64_t now) const {
        return int(std::count_if(clients.cbegin(), clients.cend(), [now](const Client& c) { return now - c.touched < ClientTtl; }));
    }

    void updateListenerCount(uint64_t now) {
        const auto count = liveClients(now);
        if (count == reportedListeners) return;
        reportedListeners = count;
        if (remoteWindow) remoteWindow->setListenerCount(count);
    }

    void sendState(const QByteArray& peer, const Client& client, bool newBuffer, uint64_t echo = 0, uint64_t received = 0) {
        auto p = packet(State, hostId, client.id, generation);
        const auto tx = get_time_us();
        p.append(char(playing)); p.append(char(1)); // Codec 1 — Opus stereo 48 kHz, 20 мс на пакет.
        append(p, echo); append(p, received); append(p, tx);
        append(p, playing ? anchor : std::min(anchor, tx)); append(p, origin); append(p, end); append(p, client.first);
        p.append(char((newBuffer ? ResetBuffer : 0) | (playing && scheduled ? ScheduledStart : 0)));
        p.append(title.toUtf8().left(512));
        send(CHAT_MP3_CONTROL, hostGroup, peer, p);
    }

    void resetClient(Client& client, uint64_t now) {
        const auto head = headBlock(now);
        client.first = source ? std::max(source->firstBlock(), head > 2 ? head - 2 : 0) : 0;
        client.next = client.first; client.acknowledged = Inactive; client.generation = generation;
    }

    void synchronizeHost(uint64_t now) {
        const bool changed = change;
        change = false;
        if (playing && !source && !clients.isEmpty() && origin + headBlock(now) * BlockFrames < end) {
            const auto head = headBlock(now);
            source = std::make_unique<Source>(pool, path, origin, end, head > 2 ? head - 2 : 0);
        }
        if (source && source->failed()) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: stopping failed producer generation=%llu", (unsigned long long)generation);
            source.reset(); playing = false; ++generation; change = true;
        }
        for (auto it = clients.begin(); it != clients.end();) {
            auto& c = it.value();
            if (now - c.touched >= ClientTtl) {
                DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: listener timed out peer=%s", it.key().toHex().constData());
                it = clients.erase(it); continue;
            }
            if (changed || c.generation != generation || (source && c.next < source->firstBlock())) {
                resetClient(c, now); sendState(it.key(), c, true);
            }
            if (playing && source) for (int i = 0; i < 4; ++i) {
                const auto block = source->block(c.next);
                if (block.isEmpty()) break;
                auto p = packet(Block, hostId, c.id, generation); append(p, c.next); p.append(block);
                if (!send(CHAT_MP3_AUDIO, hostGroup, it.key(), p)) break;
                ++c.next;
            }
            ++it;
        }
        updateListenerCount(now);
        if (clients.isEmpty()) source.reset();
    }

    void tick() {
        const auto now = get_time_us();
        if (hostId && now >= nextAnnounce) {
            send(CHAT_MP3_PRESENCE, hostGroup, {}, {}, hostId); nextAnnounce = now + PresenceUs;
        }
        for (auto it = servers.begin(); it != servers.end();) {
            if (now - it->seen >= PresenceTtl) { it = servers.erase(it); updateSources(); } else ++it;
        }
        if (hostId) synchronizeHost(now);
        listener.tick(now);
        if (listener.active()) updateClient(now);
        if (attached && sink.idle()) { SoundManager::instance()->detachStream(mixId); attached = false; }
    }

    void updateClient(uint64_t now) {
        if (!attached && !sink.idle()) {
            mixId = nonce();
            attached = SoundManager::instance()->attachStream(mixId, [this](float* out, unsigned count, int64_t first, uint64_t generation) {
                sink.mix(out, count, int64_t(get_time_us()), first, generation, nullptr, SoundManager::networkPresentationTime(first));
            });
        }
        const auto state = listener.snapshot(now);
        trackLabel->setText(QString::fromUtf8(state.title.data(), int(state.title.size())));
        timeLabel->setText(timeText(state.position) + QStringLiteral(" / ") + timeText(state.duration));
        using Phase = Listener::Phase;
        switch (state.phase) {
            case Phase::Connecting: statusLabel->setText(Mp3GroupPlayer::tr("Connecting…")); break;
            case Phase::Buffering: statusLabel->setText(Mp3GroupPlayer::tr("Buffering…")); break;
            case Phase::Listening: statusLabel->setText(Mp3GroupPlayer::tr("Listening")); break;
            case Phase::Paused: statusLabel->setText(Mp3GroupPlayer::tr("Paused")); break;
            case Phase::Disconnected: statusLabel->setText(Mp3GroupPlayer::tr("Server disconnected")); break;
            case Phase::Reconnecting: statusLabel->setText(Mp3GroupPlayer::tr("Reconnecting…")); break;
        }
    }

    void show(const Server& server) {
        if (listener.active() && server.peer == selectedPeer && server.group == selectedGroup) { dialog->raise(); return; }
        listener.close();
        if (!dialog) {
            dialog = new QDialog(parent);
            dialog->setObjectName(QStringLiteral("mp3NetworkPlayer"));
            dialog->setWindowTitle(Mp3GroupPlayer::tr("Network MP3 Player")); dialog->resize(540, 150);
            dialog->setMinimumWidth(420);
            dialog->setStyleSheet(R"(
                QDialog#mp3NetworkPlayer { background: #16212e; color: #e2ecf5; }
                QFrame#mp3NetworkReadout { background: #101923; border: 1px solid #3a526a; border-radius: 6px; }
                QLabel { color: #a8bacc; background: transparent; border: none; }
                QLabel#mp3NetworkTrack { color: #79d7ea; }
                QPushButton#mp3NetworkAnalyzer { background: #202c3b; color: #b6ecf6; border: 1px solid #3a526a; border-radius: 5px; padding: 4px; }
                QPushButton#mp3NetworkAnalyzer:hover { border-color: #79d7ea; }
                QSlider::groove:horizontal { height: 4px; background: #283a4a; border-radius: 2px; }
                QSlider::sub-page:horizontal { background: #51839b; border-radius: 2px; }
                QSlider::handle:horizontal { width: 10px; margin: -3px 0; background: #79d7ea; border-radius: 3px; }
                QSlider::handle:horizontal:focus { background: #e2ecf5; }
            )");
            auto* header = new QHBoxLayout(dialog);
            auto* readout = new QFrame(dialog); readout->setObjectName(QStringLiteral("mp3NetworkReadout"));
            auto* layout = new QVBoxLayout(readout); layout->setContentsMargins(9, 6, 9, 6); layout->setSpacing(3);
            header->addWidget(readout, 1);
            header->addWidget(new Mp3SpectrumWidget(sink.spectrum(), [this](int64_t now, Mp3SpectrumTap::Window& window) {
                return sink.readSpectrum(now, window);
            }, dialog), 0, Qt::AlignVCenter);
            trackLabel = new QLabel(readout); statusLabel = new QLabel(readout); timeLabel = new QLabel(readout);
            trackLabel->setObjectName(QStringLiteral("mp3NetworkTrack"));
            trackLabel->setTextFormat(Qt::PlainText); trackLabel->setWordWrap(true);
            layout->addWidget(trackLabel); layout->addWidget(statusLabel);
            auto* analysis = new QPushButton(Mp3GroupPlayer::tr("Analyzer"), readout);
            analysis->setObjectName("mp3NetworkAnalyzer");
            QObject::connect(analysis, &QPushButton::clicked, &owner, &Mp3GroupPlayer::analyzerRequested);
            auto* row = new QHBoxLayout;
            row->addWidget(timeLabel, 1); row->addWidget(analysis); layout->addLayout(row);
            auto* volume = new Mp3MouseSlider(readout); volume->setObjectName(QStringLiteral("mp3NetworkVolume"));
            volume->setRange(0, 100); volume->setValue(70); volume->setMinimumHeight(Mp3VolumeHitHeight);
            volume->setAccessibleName(Mp3GroupPlayer::tr("Volume")); layout->addWidget(volume);
            QObject::connect(volume, &QSlider::valueChanged, &owner, [this](int value) { sink.setVolume(mp3VolumeGain(value)); });
            QObject::connect(volume, &QSlider::sliderReleased, &owner, [volume] {
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 network: listener volume set by mouse percent=%d", volume->value());
            });
            layout->addWidget(new Mp3DuckControls(readout, QStringLiteral("mp3VadDuck"), duckDb, duckHoldMs,
                [this](int db, int holdMs) {
                    duckDb = db; duckHoldMs = holdMs; sink.setVadDuck(db, holdMs);
                }, [this](int db, int holdMs) { emit owner.listenerDuckChanged(db, holdMs); }));
            QObject::connect(dialog, &QDialog::finished, &owner, [this] { listener.close(); });
        }
        selectedGroup = server.group; selectedPeer = server.peer;
        trackLabel->clear(); statusLabel->setText(Mp3GroupPlayer::tr("Connecting…")); timeLabel->clear();
        dialog->show(); dialog->raise(); dialog->activateWindow();
        if (!listener.start({address(server.group), address(server.peer), server.session}, get_time_us()))
            statusLabel->setText(Mp3GroupPlayer::tr("Server disconnected"));
    }

    void handleClient(const QByteArray& peer, Command command, uint64_t clientId, uint64_t clientGen, uint64_t received, const QByteArray& p) {
        auto it = clients.find(peer);
        if (command == Leave) {
            if (p.size() == Header && it != clients.end() && it->id == clientId) {
                clients.erase(it); updateListenerCount(get_time_us());
            }
            return;
        }
        if (command != Hello || p.size() != Header + 16) return;
        const auto now = get_time_us();
        const bool fresh = it == clients.end() || it->id != clientId;
        if (fresh && clients.size() >= 32) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: listener limit reached"); return; }
        if (fresh) {
            it = clients.insert(peer, Client{}); it->id = clientId;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: listener joined peer=%s", peer.toHex().constData());
        }
        auto& c = it.value(); c.touched = now;
        updateListenerCount(now);
        if (playing && !source && origin + headBlock(now) * BlockFrames < end) {
            const auto head = headBlock(now);
            source = std::make_unique<Source>(pool, path, origin, end, head > 2 ? head - 2 : 0);
        }
        const bool reset = fresh || c.generation != generation || (source && c.next < source->firstBlock());
        if (reset) resetClient(c, now);
        else if (clientGen == c.generation) {
            const uint64_t acknowledged = word(p, Header + 8);
            if (acknowledged == c.acknowledged && acknowledged >= c.first && acknowledged < c.next) {
                c.next = acknowledged;
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 network: listener requests retransmit block=%llu", (unsigned long long)c.next);
            }
            c.acknowledged = acknowledged;
        }
        sendState(peer, c, reset, word(p, Header), received);
    }

    void receiveRemote(const QByteArray& group, const QByteArray& peer, const QByteArray& p) {
        const auto request = QJsonDocument::fromJson(p).object();
        const QString type = request.value("type").toString();
        if (request.value("v").toInt() != 1 || (type != "probe" && type != "state" && type != "command" && type != "speakers")) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: invalid request bytes=%d", int(p.size())); return;
        }
        const QString session = remoteWindow && hostId ? QString::number(hostId, 16) : QString();
        QByteArray response;
        if (!session.isEmpty() && type != "probe" && request.value("session").toString() == session) {
            if (type == "command") {
                const auto op = request.value("op").toString();
                const bool accepted = remoteWindow->remoteCommand(request);
                if (!accepted) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: refused op=%s peer=%s", qPrintable(op), peer.toHex().constData());
                if (accepted && (op == "seekPreview" || op == "volumePreview")) return;
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 remote: command peer=%s op=%s accepted=%d", peer.toHex().constData(),
                            qPrintable(op), accepted);
            }
            if (type == "speakers") {
                auto state = owner.speakerRequest ? owner.speakerRequest(QString::fromLatin1(hostGroup.toHex()), request) : QJsonObject{};
                state.insert("type", type); state.insert("v", 1); state.insert("session", session);
                state.insert("sequence", request.value("sequence"));
                response = QJsonDocument(state).toJson(QJsonDocument::Compact);
            } else response = remoteWindow->remoteStatePacket(request.value("first").toInt(), session);
            if (response.isEmpty()) return;
        } else {
            response = QJsonDocument(QJsonObject{{"v", 1}, {"type", "presence"}, {"session", session}}).toJson(QJsonDocument::Compact);
        }
        if (!send(CHAT_MP3_REMOTE, group, peer, response))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: reply not queued peer=%s session=%s", peer.toHex().constData(), qPrintable(session));
    }
};

Mp3GroupPlayer::Mp3GroupPlayer(QWidget* parent, int duckDb, int duckHoldMs)
    : QObject(parent), m(std::make_unique<Impl>(*this, parent, duckDb, duckHoldMs)) {}
Mp3GroupPlayer::~Mp3GroupPlayer() { host({}); }

QString Mp3GroupPlayer::trackTitle(bool listener) const {
    if (!listener) return m->title;
    return m->listener.active() && m->trackLabel ? m->trackLabel->text() : QString();
}

void Mp3GroupPlayer::observeMusic(Mp3SpectrumTap::Observer observer) { m->sink.observeMusic(observer); }

void Mp3GroupPlayer::watchGroup(const QString& group) { m->watched = key(group); m->updateSources(); }

void Mp3GroupPlayer::host(const QString& group) {
    const auto selected = key(group);
    if (selected == m->hostGroup) return;
    if (m->hostId) {
        m->playing = false; ++m->generation;
        for (auto it = m->clients.begin(); it != m->clients.end(); ++it) m->sendState(it.key(), it.value(), true);
    }
    m->clients.clear(); m->source.reset(); m->hostGroup = selected;
    m->scheduled = false; m->updateListenerCount(get_time_us());
    m->path.clear(); m->title.clear(); m->origin = m->end = m->anchor = 0;
    m->hostId = selected.isEmpty() ? 0 : nonce(); m->nextAnnounce = 0;
}

void Mp3GroupPlayer::setRemoteWindow(Mp3PlayerWindow* window) {
    if (m->remoteWindow && m->remoteWindow != window) {
        m->remoteWindow->setListenerCheck({});
        m->remoteWindow->setListenerCount(0);
    }
    m->remoteWindow = window;
    if (!window) return;
    window->setListenerCheck([player = QPointer<Mp3GroupPlayer>(this)](const QString& group) {
        return player && player->listenerCount(group) > 0;
    });
    m->reportedListeners = -1; m->updateListenerCount(get_time_us());
}

int Mp3GroupPlayer::listenerCount(const QString& group) const {
    return m->hostId && key(group) == m->hostGroup ? m->liveClients(get_time_us()) : 0;
}

void Mp3GroupPlayer::playback(const QString& group, const QString& path, const QString& title, qint64 frame, qint64 total, int rate,
                              bool playing, qint64 scheduledUs) {
    if (!m->hostId || key(group) != m->hostGroup || frame < 0 || frame > total) return;
    if (rate > 0 && total / rate > qint64(LimitFrames / Rate)) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: track too long"); return; }
    const uint64_t end = rate > 0 ? atMixerRate(total, unsigned(rate)) : 0;
    if (end > LimitFrames) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: track too long for streaming"); return; }
    m->path = path; m->title = title; m->anchor = get_time_us(); m->end = end;
    m->origin = rate > 0 ? atMixerRate(frame, unsigned(rate)) : 0;
    m->playing = playing && m->origin < m->end; m->source.reset(); ++m->generation; m->change = true;
    m->scheduled = m->playing && !frame && scheduledUs > 0;
    if (m->scheduled) {
        m->anchor = uint64_t(scheduledUs);
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: announcing start generation=%llu anchor_us=%lld listeners=%d",
                   (unsigned long long)m->generation, (long long)scheduledUs, m->liveClients(get_time_us()));
    }
}

void Mp3GroupPlayer::alignHost(const QString& group, qint64 frame, int rate, qint64 presentationUs) {
    if (!m->hostId || !m->playing || key(group) != m->hostGroup || rate <= 0 || frame < 0) return;
    const uint64_t at = atMixerRate(frame, unsigned(rate));
    if (m->scheduled && presentationUs <= 0) return;
    const uint64_t now = m->scheduled ? uint64_t(presentationUs) : get_time_us();
    if (at < m->origin || at > m->end) return;
    const uint64_t played = (at - m->origin) * 1000000 / Rate;
    if (played > now) return;
    m->anchor = uint64_t(int64_t(m->anchor) + (int64_t(now - played) - int64_t(m->anchor)) / 5);
}

void Mp3GroupPlayer::openClient(const QString& group) {
    const auto target = key(group); const auto now = get_time_us();
    QList<Impl::Server> choices; QStringList names;
    for (const auto& server : m->servers) if (server.group == target && now - server.seen < PresenceTtl) {
        choices.append(server); names.append(QString::fromLatin1(server.peer.toHex().left(16)));
    }
    if (choices.isEmpty()) { m->updateSources(); return; }
    int index = 0;
    if (choices.size() > 1) {
        bool ok = false;
        const auto name = QInputDialog::getItem(m->parent, tr("Network MP3 Player"), tr("Choose a player"), names, 0, false, &ok);
        if (!ok) return;
        index = names.indexOf(name);
    }
    if (index >= 0) m->show(choices[index]);
}

void Mp3GroupPlayer::receive(const uint8_t* bytes, int size) {
    const auto event = readEvent(bytes && size > 0 ? Bytes(bytes, size_t(size)) : Bytes{});
    if (!event) return;
    if (event->lane == CHAT_MP3_AUDIO) { m->listener.receive(*event, get_time_us()); return; }
    const auto group = key(event->group), peer = key(event->peer);
    const auto payload = event->payload;
    const auto p = QByteArray::fromRawData(reinterpret_cast<const char*>(payload.data()), int(payload.size()));
    if (event->lane == CHAT_MP3_PRESENCE) {
        if (p.size() != 8 || !word(p, 0)) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid presence event"); return; }
        m->listener.receive(*event, get_time_us());
        const auto mapKey = group + peer;
        if (m->servers.size() >= 256 && !m->servers.contains(mapKey)) return;
        m->servers.insert(mapKey, {group, peer, word(p, 0), event->received}); m->updateSources(); return;
    }
    if (event->lane == CHAT_MP3_REMOTE) { m->receiveRemote(group, peer, p); return; }
    const auto header = readHeader(payload);
    if (!header) return;
    const auto [command, host, client, generation] = *header;
    if (host == m->hostId && group == m->hostGroup && (command == Hello || command == Leave))
        m->handleClient(peer, command, client, generation, event->received, p);
    else m->listener.receive(*event, get_time_us());
}
