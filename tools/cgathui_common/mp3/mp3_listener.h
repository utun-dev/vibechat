/* Сетевой клиент MP3. События, tick и snapshot вызываются из одного управляющего потока.
 * Аудиовыход использует потокобезопасный Sink. Время сети — get_time_us(), позиции — PCM-кадры 48 кГц. */
#pragma once

#include "mp3_network_sink.h"
#include "chat/chat_mp3.h"
#include <array>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Mp3NetworkAudio {
enum Command : uint8_t { Hello = 1, State = 2, Block = 3, Leave = 4 };
inline constexpr size_t Header = 26;
inline constexpr uint64_t PresenceUs = 5000000, PresenceTtl = 15000000, ClientTtl = 5000000;
inline constexpr uint64_t LimitFrames = Rate * 86400;
enum StateFlag : uint8_t { ResetBuffer = 1, ScheduledStart = 2 };

using Address = std::array<uint8_t, 32>;
struct Target {
    Address group, peer;
    uint64_t session;
};

struct Event {
    chat_mp3_lane lane;
    Address group, peer;
    uint64_t received;
    Bytes payload; // Ссылка на входной пакет, действительна только при обработке события.
};

struct PacketHeader {
    Command command;
    uint64_t host, client, generation;
};

std::optional<Event> readEvent(Bytes bytes);
std::optional<PacketHeader> readHeader(Bytes bytes);
uint64_t word(Bytes bytes, size_t offset); // Читает BE64 после проверки длины вызывающим кодом.

class Listener {
public:
    enum class Phase : uint8_t { Connecting, Buffering, Listening, Paused, Disconnected, Reconnecting };
    struct Snapshot {
        Phase phase;
        uint64_t position, duration, generation, session;
        const std::string& title; // Действительна до следующего события или close.
    };
    struct ClockEstimate {
        uint64_t rttUs = 0; // Среднее время в обе стороны без обработки на сервере.
        int64_t offsetUs = 0; // Средняя поправка, которую надо прибавить к локальным часам.
        size_t samples = 0; // Число замеров в окне. При нуле оценки ещё нет.
        uint64_t oneWayUs() const { return rttUs / 2; } // Оценка для симметричного пути.
    };
    using Send = std::function<bool(const Target& target, Bytes payload)>; // Адаптер ставит CONTROL в очередь группы.
    using NewClientId = std::function<uint64_t()>; // Новый ненулевой случайный ID или 0 при ошибке.

    Listener(Sink& sink, Send send, NewClientId newClientId);
    bool start(Target target, uint64_t now); // Выбрать устройство и сразу отправить Hello; false при невалидной цели или ошибке ID.
    void close(); // Leave и плавное завершение звука. Повторный вызов безопасен.
    void tick(uint64_t now); // Keepalive и таймаут; выбор сервера переживает потерю сессии.
    void receive(const Event& event, uint64_t now); // Принять событие выбранных группы и пира. now — текущее локальное время отправки.
    Snapshot snapshot(uint64_t now);
    ClockEstimate clockEstimate() const { return m_clock; } // Текущая оценка для активной сессии, в микросекундах.

    bool active() const { return m_target.session != 0; } // Пользователь не отключился, включая ожидание сервера.

private:
    static constexpr size_t ClockWindow = 10;
    struct ClockSample { uint64_t rttUs; int64_t offsetUs; };
    struct Probes {
        Probes() = default;
        explicit Probes(uint64_t now) : started(now), nextProbe(now), nextAck(now) {}
        uint64_t started = 0, nextProbe = 0, nextAck = 0; // Начало серии и сроки следующей пробы и аудио-ACK.
        std::deque<uint64_t> pending; // Метки отправленных Hello, ещё не давших замер.
        std::optional<ClockSample> take(uint64_t echo, uint64_t received, uint64_t serverRx, uint64_t serverTx);
    };
    struct Reorder {
        uint64_t generation = 0;
        std::map<uint64_t, std::vector<uint8_t>> blocks;
        bool select(uint64_t generation); // Поколение очереди движется только вперёд.
    };
    struct Candidate {
        uint64_t session, client, seen; // Предложенная сессия, ID проверки и время последнего объявления.
        Probes probes; // Свой график проверки, пока текущая сессия ещё может звучать.
        Reorder reorder; // Блоки, пришедшие раньше подтверждающего State.
    };
    void leave(uint64_t session, uint64_t client, uint64_t generation);
    void probe(Probes& probes, uint64_t session, uint64_t client, uint64_t generation, uint64_t now);
    void updateClock(ClockSample sample, uint64_t received);
    void discardCandidate();
    void resetStream(); // Погасить старый звук и сбросить часы и поколения, не меняя выбранное устройство.
    void presence(const Event& event, uint64_t now);
    void state(uint64_t generation, uint64_t received, Bytes payload, bool candidate);
    void block(uint64_t generation, Bytes payload, bool candidate);
    void flushBlocks();

    Sink& m_sink;
    Send m_send;
    NewClientId m_newClientId;
    Target m_target{};
    std::optional<Candidate> m_candidate;
    Probes m_probes;
    uint64_t m_client = 0, m_generation = 0, m_lastState = 0;
    uint64_t m_origin = 0, m_end = 0, m_anchor = 0, m_applied = 0;
    std::array<ClockSample, ClockWindow> m_clockSamples{};
    size_t m_clockNext = 0; // Позиция записи, перезаписывает старейший замер в полном окне.
    ClockEstimate m_clock;
    uint64_t m_nextClockLog = 0;
    bool m_playing = false;
    Phase m_phase = Phase::Disconnected;
    std::string m_title;
    Reorder m_reorder;
};
}
