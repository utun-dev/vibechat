/* Обход устойчивой задержки аппаратного JPEG на AMD. Один экземпляр на сессию Direct USB.
 * Видеопоток передаёт секундные замеры AMF и выполняет Restart на границе кадров.
 * После двух неудач до следующей сессии остаётся только диагностика. */
#pragma once

#include <algorithm>
#include <cstdint>

namespace UsbCamera {
class AmfJpegRecovery {
public:
    enum class Action { None, Restart, Improved, Failed, Disabled };
    // Задержка самой медленной полосы в мкс от подачи до пакета. backlog означает,
    // что заменялись кадры и готовые данные ждали преимущественно выхода энкодеров.
    // samples — минимум числа пакетов по полосам. Даже при сильной перегрузке хватает
    // трёх пакетов за секунду. Нулевой замер прерывает серию, например при смене битрейта.
    Action observe(uint64_t latency, unsigned samples, int fps, bool backlog) {
        if (failures == 2) return Action::None;
        if (warmup) { warmup = false; return Action::None; } // Окно с переоткрытием и старыми PTS.
        if (!latency || samples < 3 || fps <= 0) { previous = 0; return Action::None; }
        if (checking) {
            if (!previous) { previous = latency; return Action::None; }
            checking = false;
            after = std::max(previous, latency);
            previous = 0;
            if (after * 4 <= before * 3) return Action::Improved;
            return ++failures == 2 ? Action::Disabled : Action::Failed;
        }
        if (!backlog || latency * fps <= 1000000) { previous = 0; return Action::None; }
        if (!previous) { previous = latency; return Action::None; }
        before = std::min(previous, latency);
        previous = 0;
        warmup = checking = true;
        ++attempts;
        return Action::Restart;
    }

    unsigned attempts = 0, failures = 0; // Счётчики сессии, удачная попытка не обнуляет неудачи.
    uint64_t before = 0, after = 0;      // Лучшее окно до и худшее после, для журнала.
private:
    uint64_t previous = 0;              // Первое из двух соседних окон.
    bool warmup = false;                // Пропустить переходный интервал.
    bool checking = false;              // Оценить результат перед следующим решением.
};
}
