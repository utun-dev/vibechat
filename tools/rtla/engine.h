/* Независимый от VST3 и UI тракт RTLA. Worker владеет сокетами и SRC; process вызывается только из потока DAW. */
#pragma once

#include "discovery.h"

#include <memory>
#include <string>

namespace rtla {

constexpr double meterFloorDbfs = -60.;
class TxSender;
struct TxStatus;
enum class TxSubmit;

// Диагностика вне аудиопотока. При RTLA_LOG пишет также в заданный файл.
void log(const char* level, const char* format, ...);
// Необязательный фильтр и приёмник хоста, устанавливаются до запуска worker. Без них действуют RTLA_DEBUG/RTLA_TRACE и stderr.
using LogFilter = bool (*)(const char* level);
using LogSink = void (*)(const char* level, const char* message);
void setLogSink(LogFilter filter, LogSink sink);

// Синхронный снимок одного источника (100 мс). UDP-счётчики в пакетах, PCM-счётчики в кадрах DAW.
struct SourceStats {
    Endpoint peer; // port=0 для свободного слота.
    Name name{};
    uint32_t session{}; // Меняется при повторном запуске источника, даже если его адрес прежний.
    bool playing{}, underrunning{};
    unsigned recovered{}, lost{}, latePackets{}, underruns{}, pressure{}, reordered{}, pastPackets{}, localDrops{};
    uint64_t missingFrames{}, expiredFrames{}, lateFrames{}, trimmedFrames{};
    // expiredFrames — выход SRC, отброшенный при записи за курсором DAW. lateFrames — подтверждённая часть этой просрочки.
    double jitterMs{}, depthMs{}, minimumMs{}, maximumMs{}, averageMs{}, targetMs{}, speed = 1.0;
    double peakDbfs = meterFloorDbfs; // Пик одного источника за интервал снимка до смешивания, ограничен [-60, 0].
};

enum class ListenState : uint32_t { off, pending, open, failed };

struct AudioStatus {
    Endpoint listen; // Адрес из текущего снимка, а не ещё не применённый запрос редактора.
    ListenState listenState{};
    int listenError{};
    unsigned hostBlock{}, rate{}, channels{}, packetFrames{};
    bool live{}, maxBelowBlock{};
    uint32_t counterReset{}; // Последний применённый сброс отображаемых счётчиков.
    std::array<SourceStats, maxSources> sources{};
};

class Engine {
public:
    explicit Engine(uint16_t findPort = discoveryPort);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Настройка/выделение памяти до process. false при неподдерживаемой конфигурации или проблеме запуска.
    bool start(unsigned rate, unsigned channels, unsigned maxBlock);
    void stop(); // Вне потока DAW, после прекращения process.
    void setProcessing(bool enabled) noexcept;
    // Недействительные настройки не заменяют текущие. Возвращает сообщение или пустую строку.
    std::string setConfig(const Config& config, bool checkLayout = true);
    Config config() const;
    uint32_t clearCounters() noexcept; // Ставит в очередь сброс трёх счётчиков редактора и возвращает его номер.
    std::string status() const; // Снимок для редактора; содержит последний ненулевой размер блока DAW.
    std::array<SourceStats, maxSources> sourceStats() const; // Те же измерения в числах, без разбора строки интерфейса.
    AudioStatus audioStatus() const; // Согласованный снимок RX и источников за последние ~100 мс.
    Discovered discovered() const;

    // Один непрерывный блок DAW, включая in-place. Возвращает маску полностью тихих выходов.
    uint64_t process(float* const* input, uint64_t inputSilence, float* const* output, unsigned frames, bool realtime, bool bypass = false) noexcept;

private:
    friend class TxSender;
    bool startImpl(unsigned rate, unsigned channels, unsigned maxBlock, bool txOnly);
    TxStatus txStatus() const;
    TxSubmit enqueueTx(const float* pcm, unsigned frames) noexcept;
    struct Impl;
    std::unique_ptr<Impl> p;
};

} // namespace rtla
