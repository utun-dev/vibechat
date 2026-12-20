#include "stream_obs_input.h"
#include "../../obs-bridge/protocol.h"
#include <QCoreApplication>
#include <cstring>
#include <utility>
#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif
extern "C" {
#include "../../../src/call/call_video_playout.h"
}

namespace {
QString trObs(const char* msg) { return QCoreApplication::translate("ChatGui", msg); }
constexpr int64_t FirstDataUs = 4000000, IdleUs = 2000000;
}

QString StreamObsInput::endpoint() {
#ifdef Q_OS_WIN
    return QString::fromStdWString(obsipc::endpoint());
#else
    return QFile::decodeName(obsipc::endpoint().c_str());
#endif
}

StreamObsInput::StreamObsInput(QObject* parent, const QString& localEndpoint) : QObject(parent) {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    m_server.setMaxPendingConnections(1);
    const auto name = localEndpoint.isEmpty() ? endpoint() : localEndpoint;
#ifndef Q_OS_WIN
    m_owner = std::make_unique<QLockFile>(name + QStringLiteral(".lock"));
    m_owner->setStaleLockTime(0);
    if (!m_owner->tryLock()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS local endpoint already in use or unavailable path=%s error=%d",
            qPrintable(name), int(m_owner->error())); return;
    }
    struct stat st{};
    if (!lstat(QFile::encodeName(name).constData(), &st) && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) {
        if (!QLocalServer::removeServer(name)) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS could not remove old local socket path=%s", qPrintable(name));
        else DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS removed old local socket path=%s", qPrintable(name));
    }
#endif
    if (name.isEmpty() || !m_server.listen(name)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS local server unavailable endpoint=%s reason=%s", qPrintable(name), qPrintable(m_server.errorString()));
    } else DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "OBS local server listening endpoint=%s", qPrintable(name));
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        auto* socket = m_server.nextPendingConnection();
        if (!socket) return;
#ifdef Q_OS_WIN
        // Qt ограничивает SID, но не запрещает SMB. Только ERROR_PIPE_LOCAL подтверждает локального клиента.
        wchar_t computer[256];
        const auto pipe = reinterpret_cast<HANDLE>(socket->socketDescriptor());
        const bool remote = GetNamedPipeClientComputerNameW(pipe, computer, sizeof(computer));
        const auto error = remote ? DWORD(0) : GetLastError();
        if (remote || error != ERROR_PIPE_LOCAL) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS local server rejected non-local pipe peer remote=%d error=%lu", remote, (unsigned long)error);
            socket->abort(); socket->deleteLater(); return;
        }
#endif
        if (m_socket) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS local server rejected a second connection");
            socket->abort(); socket->deleteLater(); return;
        }
        m_socket = socket; socket->setReadBufferSize(2 * obsipc::MaxBody);
        m_connectedAt = call_video_playout_now_us(); m_watch.start();
        connect(socket, &QLocalSocket::disconnected, this, [this] { disconnectPeer(trObs("OBS plugin disconnected.")); });
        connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
            while (m_socket == socket && socket->bytesAvailable()) {
                auto size = m_pending.size();
                auto need = size >= 4 ? qsizetype(obsipc::get(m_pending.constData(), 4)) + 4 : 4;
                if (need < 4 || need > 4 + obsipc::MaxBody || (size >= 4 && need < obsipc::Header)) {
                    disconnectPeer(trObs("Invalid OBS plugin message size.")); return;
                }
                m_pending += socket->read(need - size);
                if (size >= 4 && m_pending.size() == need) {
                    auto message = std::exchange(m_pending, {});
                    if (!receive(message)) {
                        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS invalid local message type=%u session=%llu bytes=%lld expected=%llu ready=%d",
                            uint8_t(message[4]), (unsigned long long)obsipc::get(message.constData() + 5, 8), (long long)message.size(),
                            (unsigned long long)m_session, m_ready);
                        disconnectPeer(trObs("Invalid OBS plugin message.")); return;
                    }
                }
            }
        });
    });
    m_watch.setInterval(250);
    connect(&m_watch, &QTimer::timeout, this, [this] {
        const auto now = call_video_playout_now_us();
        if (m_socket && !m_ready && now - m_connectedAt >= FirstDataUs) { disconnectPeer(trObs("OBS plugin did not complete the handshake.")); return; }
        if (!m_session) return;
        if (now - m_videoAt >= (m_lastVideo ? IdleUs : FirstDataUs)) fail(trObs("OBS is not sending video."));
        else if (m_audioRequired && now - m_audioAt >= (m_lastAudio ? IdleUs : FirstDataUs)) fail(trObs("OBS is not sending audio."));
    });
}

StreamObsInput::~StreamObsInput() {
    stop(); if (m_socket) m_socket->disconnect(this);
}

void StreamObsInput::setAudioRequired(bool required) {
    if (required && !m_audioRequired) m_audioAt = call_video_playout_now_us();
    m_audioRequired = required;
}

uint64_t StreamObsInput::start() {
    if (!m_ready || m_session || !m_mapping.create(obsipc::MapBytes, QStringLiteral("obs"))) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS start refused connected=%d active=%d mapping_error=%s",
            m_ready, m_session != 0, qPrintable(m_mapping.errorString())); return 0;
    }
    m_session = ++m_next;
    m_lastVideo = m_lastAudio = 0; m_size = {};
    m_videoAt = m_audioAt = call_video_playout_now_us();
    if (!send(obsipc::Start, m_session, m_mapping.name().toUtf8())) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS start request write failed session=%llu", (unsigned long long)m_session);
        m_session = 0; m_mapping.close(); return 0;
    }
    m_watch.start();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS local capture requested session=%llu", (unsigned long long)m_session);
    return m_session;
}

void StreamObsInput::stop() {
    const auto session = std::exchange(m_session, 0);
    if (!session) return;
    m_watch.stop(); m_mapping.close();
    if (m_socket && !send(obsipc::Stop, session)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS stop request write failed session=%llu", (unsigned long long)session);
        m_socket->abort();
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS local capture stopped session=%llu", (unsigned long long)session);
}

bool StreamObsInput::send(unsigned type, uint64_t session, const QByteArray& data) {
    if (!m_socket || m_socket->bytesToWrite() > obsipc::MaxBody) return false;
    QByteArray out(obsipc::Header, Qt::Uninitialized);
    obsipc::header(out.data(), obsipc::Type(type), session, data.size()); out += data;
    return m_socket->write(out) == out.size();
}

void StreamObsInput::disconnectPeer(const QString& reason) {
    auto* peer = std::exchange(m_socket, nullptr);
    if (!peer) return;
    m_watch.stop();
    peer->disconnect(this); peer->abort(); peer->deleteLater(); m_pending.clear();
    const bool ready = std::exchange(m_ready, false);
    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS local peer closed ready=%d reason=%s", ready, qPrintable(reason));
    fail(reason);
    if (ready) emit availabilityChanged();
}

void StreamObsInput::fail(const QString& reason) {
    const auto session = m_session;
    if (!session) return;
    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "OBS local capture failed session=%llu reason=%s", (unsigned long long)session, qPrintable(reason));
    stop(); emit failed(session, reason);
}

bool StreamObsInput::receive(const QByteArray& message) {
    const auto* p = reinterpret_cast<const uint8_t*>(message.constData());
    const auto type = p[4]; const auto session = obsipc::get(p + 5, 8);
    const auto size = message.size() - obsipc::Header; p += obsipc::Header;
    if (!m_ready) {
        if (type != obsipc::Hello || session || size != 4 || obsipc::get(p, 4) != obsipc::Version) return false;
        m_watch.stop(); m_ready = true; DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS plugin connected protocol=%u", obsipc::Version);
        emit availabilityChanged(); return true;
    }
    if (session && session < m_next + (m_session == 0)) return true; // Пакеты завершённого Stop ещё могут быть в pipe.
    if (!m_session || session != m_session) return false;
    if (type == obsipc::Format) {
        if (size != 8 || !m_size.isEmpty()) return false;
        const auto w = obsipc::get(p, 4), h = obsipc::get(p + 4, 4);
        if (!obsipc::validSize(w, h)) return false;
        m_size = QSize(w, h);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS input format session=%llu NV12=%ux%u PCM=S16/48000/2",
            (unsigned long long)session, unsigned(w), unsigned(h)); return true;
    }
    if (type == obsipc::Error && size > 0 && size <= 1024) {
        fail(QString::fromUtf8(reinterpret_cast<const char*>(p), size)); return true;
    }
    if (m_size.isEmpty()) return false;
    const auto now = call_video_playout_now_us();
    const auto validPts = [now](int64_t pts, int64_t previous) { return pts > previous && pts <= now + 250000 && pts >= now - 5000000; };
    if (type == obsipc::Frame && size == 9 && p[0] < obsipc::Slots) {
        const auto pts = int64_t(obsipc::get(p + 1, 8) / 1000);
        if (!validPts(pts, m_lastVideo)) return false;
        m_lastVideo = pts; m_videoAt = now;
        const auto bytes = m_size.width() * m_size.height() * 3 / 2;
        LiveNv12Frame frame{QByteArray(bytes + 64, Qt::Uninitialized), m_size};
        std::memcpy(frame.pixels.data(), m_mapping.data() + p[0] * obsipc::MaxFrame, bytes);
        std::memset(frame.pixels.data() + bytes, 0, 64); // Padding для SIMD swscale.
        if (!send(obsipc::Ack, session, QByteArray(1, char(p[0])))) return false;
        emit video(session, frame, pts); return true;
    }
    if (type == obsipc::Pcm && size > 8 && size <= 8 + obsipc::MaxAudioFrames * 4 && size % 4 == 0) {
        const auto pts = int64_t(obsipc::get(p, 8) / 1000);
        if (!validPts(pts, m_lastAudio)) return false;
        m_lastAudio = pts; m_audioAt = now;
        emit audio(session, QByteArray::fromRawData(reinterpret_cast<const char*>(p + 8), size - 8), pts); return true;
    }
    return false;
}
