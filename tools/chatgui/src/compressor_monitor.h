/* Локальный монитор компрессора 48 кГц. Один производитель PCM (AudioCapture)
 * и GUI, читающий только уровни через pop(). Рабочий поток обрабатывает копию
 * сигнала. Остановить подписку до уничтожения объекта. Никакого выхода в микшер. */
#pragma once
#include "audio_event_queue.h"
#include <mutex>
#include <thread>

class CompressorMonitor {
public:
    enum class Profile { Broadcast, Call, Voice };
    struct Settings {
        bool enabled = true; // При обходе графики входа и выхода совпадают.
        int gain = 20, rise = 2; // дБ и кратность в секунду.
        int history = 200, ahead = 0, noise = 0; // Голосовые: окна в мс и подавление Speex в дБ (0 — обход).
        bool operator==(const Settings&) const = default;
    };
    struct Point {
        double input = -96, output = -96, gain = 0; // Пики одного участка 10 мс в dBFS, усиление в дБ.
        bool gap = false; // Перед точкой оборвалась непрерывность графика.
    };
    struct Range {
        double low, high; // Пиковые уровни в dBFS от начала окна до выбранной точки включительно.
    };
    static constexpr int levelWindowMs = 500; // Скользящее окно шкал входа и выхода, независимо от длины графика.
    // Диапазон до курсора включительно в непустом массиве точек. Окно не пересекает пропуск PCM.
    static Range levelRange(const Point* first, const Point* cursor, double Point::*member);
    CompressorMonitor(Profile profile, Settings settings); // Запускает обработку, состояние проверять через failed().
    ~CompressorMonitor(); // Останавливает worker без ожидания слива остатка PCM.
    void configure(Settings settings); // GUI, новые параметры со следующего блока.
    void submit(const int16_t* pcm, unsigned frames, int channels, bool gap); // Вход: произвольные порции mono/stereo s16.
    bool pop(Point& point) { return levels.pop(point); } // GUI, false при пустой очереди.
    bool failed() const { return error.load(); } // Ошибка запуска или обработки.
private:
    static constexpr unsigned framesPerBlock = 960; // 20 мс, кратно окнам компрессора и кадрам LC3plus.
    struct Block {
        std::array<int16_t, framesPerBlock * 2> pcm{};
        int channels = 0;
        bool gap = false;
    };
    void run(); // Единственный владелец фильтра, компрессора и очереди упреждения.
    void wake() { ++events; events.notify_one(); }
    const Profile profile;
    Settings settings;
    std::mutex settingsMutex; // Только GUI и обработчик монитора, callback устройства его не берёт.
    AudioEventQueue<Block, 16> input;
    AudioEventQueue<Point, 128> levels;
    Block pending; // Накапливаем 20 мс до публикации с аппаратного потока.
    unsigned used = 0;
    std::atomic<unsigned> events{0}, dropped{0};
    std::atomic<bool> stop{false}, error{false};
    std::thread worker;
};
