/* PCM результата сетевого MP3, Opus-блоки 100 мс и общий выход с логарифмическим crossfade.
 * Source владеет отменяемым worker; Sink получает блоки в GUI, а mix вызывается из общего аудиопотока. */
#pragma once

#include "../../cgathui_common/mp3/mp3_network_sink.h"
#include <QByteArray>
#include <QString>
#include <cstdint>
#include <functional>
#include <memory>

class QThreadPool;

namespace Mp3NetworkAudio {
inline Bytes encodedView(const QByteArray& block) {
    return {reinterpret_cast<const uint8_t*>(block.constData()), size_t(block.size())};
}

class Source {
public:
    Source(QThreadPool& pool, QString path, uint64_t origin, uint64_t end, uint64_t firstBlock);
    ~Source(); // Перестать публиковать, worker сам освобождает декодер при выходе.
    QByteArray block(uint64_t index) const; // Пустой — не готов или больше не хранится.
    uint64_t firstBlock() const; // Старейший доступный индекс, либо первый ожидаемый.
    bool failed() const; // Декодер/кодек не смог подготовить поток.
    struct State;
private:
    std::shared_ptr<State> m_state;
};

}
