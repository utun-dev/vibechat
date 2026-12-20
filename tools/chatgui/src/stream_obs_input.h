/* Сервер OBS в GUI-потоке. Handshake не включает raw output. start/stop владеют отдельными mapping и поколением.
 * Frame копируется из слота до Ack. Сигналы заимствуют аргументы на время вызова. Ошибка завершает только данный захват. */
#pragma once
#include "live_video_encoder.h"
#include "video_capture_buffer.h"
#include <QLocalServer>
#include <QLockFile>
#include <QTimer>
#include <memory>

class StreamObsInput : public QObject {
    Q_OBJECT
public:
    explicit StreamObsInput(QObject* parent = nullptr, const QString& localEndpoint = {});
    ~StreamObsInput() override;

    bool available() const { return m_ready; }

    void setAudioRequired(bool required); // Превью показывает видео даже без PCM. Формат и плагин не меняются.
    uint64_t start(); // 0 при отказе. Одновременно разрешён один захват.
    void stop(); // Не ждёт OBS и сохраняет handshake для нового захвата.
    static QString endpoint();
signals:
    void availabilityChanged();
    void video(uint64_t session, const LiveNv12Frame& frame, int64_t ptsUs);
    void audio(uint64_t session, const QByteArray& pcm, int64_t ptsUs);
    void failed(uint64_t session, const QString& reason);
private:
    std::unique_ptr<QLockFile> m_owner; // На Unix держит право удалить свой stale socket после падения процесса.
    QLocalServer m_server;
    QLocalSocket* m_socket = nullptr;
    QTimer m_watch;
    QByteArray m_pending;
    VideoCaptureBuffer m_mapping;
    QSize m_size;
    uint64_t m_session = 0, m_next = 0;
    int64_t m_connectedAt = 0;
    int64_t m_videoAt = 0, m_audioAt = 0, m_lastVideo = 0, m_lastAudio = 0;
    bool m_ready = false;
    bool m_audioRequired = true;
    bool send(unsigned type, uint64_t session, const QByteArray& data = {});
    bool receive(const QByteArray& message);
    void disconnectPeer(const QString& reason);
    void fail(const QString& reason);
};
