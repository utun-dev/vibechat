/* Windows WaveRT. Поток общего микшера забирает готовый PCM источников и передаёт микс через короткую очередь.
 * У циклического выхода при 48 кГц это два кванта по 1 мс. Диспетчер складывает готовые дорожки и пишет в DMA.
 * Так блокировка плеера или подготовка музыки не удерживает поток DMA. Размер кольца не задаёт задержку звука.
 * Проверка default через MMDevice на Realtek занимала около 16 мс. Перечитываем его при событии Windows.
 * Диспетчер владеет KS pins. У каждого выхода один producer, входные callbacks выполняются в диспетчере. */
#pragma once
#ifdef _WIN32

#include <cstdint>
#include <functional>
#include <memory>
#include "../src/audio_reference_gap.h"

class WaveRtDispatcher;

// Результат попытки открытия WaveRT для диагностики перехода на WASAPI.
enum class WaveRtOpenFailure { None, Unavailable, Busy, AccessDenied };

class WaveRtAudio {
public:
    struct State {
        unsigned period, queued, writable, capacity; // Кадры на канал, queued включает ещё не проигранный PCM.
        uint64_t played; // Позиция источника по подтверждённому прогрессу DMA. При пропуске перескакивает просроченный PCM.
        bool healthy, underrun;
        int64_t nextUs; // Оценка DAC-времени первого кадра, ещё не принятого приложением в очередь.
        unsigned generation; // Меняется при переоткрытии pin.
        unsigned ringFrames, targetFrames; // Ёмкость DMA и цель записи от безопасной границы.
        uint64_t firstFrame; // Номер первого кадра, который feeder может сейчас дописать с сохранением времени источника.
    };
    using Capture = std::function<void(const int16_t*, unsigned, int64_t firstUs, unsigned missing, bool measured)>;

    using Reference = std::function<void(const int16_t*, unsigned, int64_t firstUs, AudioReferenceGap gap)>;

    // id — WASAPI ID, nullptr означает default. failure получает причину отказа.
    // timedMixer включает запись float с номером кадра из state().firstFrame для восстановления времени после пропуска.
    static std::unique_ptr<WaveRtAudio> open(const wchar_t* id, Capture capture = {}, Reference reference = {},
                                             WaveRtOpenFailure* failure = nullptr, bool timedMixer = false);

    ~WaveRtAudio();
    WaveRtAudio(const WaveRtAudio&) = delete;
    WaveRtAudio& operator=(const WaveRtAudio&) = delete;
    bool start();
    void stop();
    State state();
    void drainReference(); // Только feeder. Вызывает AEC callbacks вне диспетчера DMA.
    int dmaQueued() const; // Вывод, подтверждённая запись перед PlayOffset. -1 при событийном режиме.
    unsigned ringFrames() const; // Фактическая ёмкость отображённого кольца, без чтения событий.
    unsigned periodFrames() const; // Текущий период без потребления события underrun.

    // Принять столько кадров, сколько вмещает очередь до следующего пакета DMA.
    unsigned write(const int16_t* stereo, unsigned frames);

    // firstFrame — номер в шкале микшера. Возвращает 0, если за время сведения блок успел просрочиться.
    unsigned write(const float* stereo, unsigned frames, unsigned generation, uint64_t firstFrame);
    intptr_t event() const; // Заимствованный HANDLE, сигнализирует прогресс и отказ устройства.
    static uint64_t endpointRoute(const wchar_t* id); // Общий ключ MMDevice для WaveRT и WASAPI, 0 при неизвестном ID.
    uint64_t route() const; // Ключ реально открытого endpoint.
    bool isDefault() const;
    bool defaultChanged() const; // Только управляющий поток с инициализированным COM.

private:
    friend class WaveRtDispatcher;
    struct Client;
    explicit WaveRtAudio(std::shared_ptr<WaveRtDispatcher> dispatcher, std::shared_ptr<Client> client);
    std::shared_ptr<WaveRtDispatcher> m_dispatcher;
    std::shared_ptr<Client> m_client;
};

bool wavert_enabled();
void wavert_set_enabled(bool enabled);

// Снять запрет после отказа только с этого выхода. nullptr означает системный выход по умолчанию.
void wavert_allow_render_retry(const wchar_t* id);
#endif
