/* RTLA TX для приложений без DAW. Управление и снимки вне realtime, submit — один producer PCM. */
#pragma once

#include "protocol.h"

#include <memory>

namespace rtla {

struct TxConfig {
    std::array<Endpoint, 3> to{}; // port=0 отключает слот.
    Name name{};
    unsigned packetFrames = 0; // 0 выбирает делитель номинального блока автоматически.
    bool float32 = true, redundant = true;
};

enum class TxState { off, starting, ready, failed };
enum class TxSubmit { queued, notReady, overrun, invalid };

struct TxStatus {
    TxState state = TxState::off;
    unsigned packetFrames = 0;
    uint64_t datagrams = 0, sendErrors = 0, droppedFrames = 0;
    std::string detail; // Локальное состояние TX, не подтверждение получения.
};

class Engine;

class TxSender {
public:
    TxSender();
    ~TxSender();
    TxSender(const TxSender&) = delete;
    TxSender& operator=(const TxSender&) = delete;

    // Успех возвращает пустую строку. Сокет открывается worker, готовность проверяется через status.
    // Повторный start и stop допустимы только после прекращения submit.
    std::string start(const TxConfig& config, unsigned rate, unsigned channels, unsigned blockFrames);
    void stop();
    TxStatus status() const;

    // Заимствованный interleaved float PCM, 1..blockFrames кадров. Копирует без аллокаций и ожиданий.
    // Worker отправляет пакеты в темпе PCM, а не в темпе вызовов producer.
    TxSubmit submit(const float* pcm, unsigned frames) noexcept;

private:
    std::unique_ptr<Engine> m_engine;
    unsigned m_blockFrames = 0; // Меняется только при остановленном producer.
};

} // namespace rtla
