/* Узкий UVC backend для High-Speed isochronous MJPEG. Управление в одном потоке,
 * callbacks выполняются в потоке декодирования. Владелец сохраняет выходные пиксели до finish. */
#pragma once

#include "usb_camera_catalog.h"
#include "video_capture_rate.h"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct CameraControlResult;

namespace UsbCamera {
struct Frame {
    uint64_t number = 0; // Монотонный номер внутри одного сеанса.
    int64_t pts = 0; // Время первой порции в монотонной шкале приложения.
};
enum class FrameResult { Complete, UsbError, DecodeOverrun, Cancelled };
struct Output {
    // acquire возвращает плотно упакованный RGB32-буфер полного кадра, или nullptr для пропуска кадра.
    std::function<uint8_t*(Frame)> acquire;
    // ready сообщает неизменяемые строки полосы. Последняя полоса появляется только на исправном EOF.
    std::function<void(Frame, unsigned)> ready;
    // finish освобождает кадр источника; при ошибке ранее выданные полосы отменяются.
    std::function<void(Frame, FrameResult)> finish;
    // Для GPU: самостоятельный JPEG, верхняя строка и высота. Владение данными переходит получателю.
    // При count=1 внутренние части собираются в полный кадр. При несовместимых границах count>1 используется acquire/ready.
    using JpegPart = std::function<void(Frame, int, int, std::vector<uint8_t>)>;
    std::function<void(Frame)> paced; // Необязательный счётчик намеренных пропусков до acquire и декодирования.
    JpegPart jpeg;
    std::function<bool()> useJpeg; // Проверяется один раз на кадр, учитывает отказ аппаратного worker.
    int outputFps = VideoCaptureRate::Standard; // Предел FPS по PTS до разбора JPEG.
    // До первого видимого кадра. true пропускает JPEG целиком, до выдачи полос на CPU или GPU.
    std::function<bool(int64_t)> warmingUp;
};

/* Индексы полос задаются тремя внутренними границами; count=1 отдаёт целый кадр.
 * packet и lost вызываются последовательно. Пустые USB-пакеты пропускает вызывающий. */
class FrameReader {
public:
    FrameReader(Mode mode, unsigned count, std::array<int, 3> boundaries, Output output);
    ~FrameReader();
    // Отменяет незаконченный кадр. Пустой выход приостанавливает выдачу, сохраняя прогрев и темп камеры.
    void redirect(unsigned count, std::array<int, 3> boundaries, Output output);
    void packet(const uint8_t* data, unsigned size, int64_t arrival);
    void lost();          // Ошибка USB-пакета, остаток текущего FID отбрасывается.
    void decodeOverrun(); // Разрыв очереди; прерывает кадр и ищет следующий JPEG SOI.
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

/* Запуск/остановка синхронны. При отказе start возвращает описание этапа и ошибки USB.
 * stop отменяет все запросы, дожидается callbacks и освобождает драйвер. */
class Input {
public:
    virtual ~Input() = default;
    // Поток владельца. id=0 читает список, иначе записывает проверенное значение и перечитывает настройки.
    virtual CameraControlResult controls(uint32_t id, int32_t value);
    // Синхронно отключает прежние callbacks. До следующего redirect можно заблокировать выдачу пустым Output.
    // Частота выдачи не меняется. Вызывать между успешным start и остановкой.
    virtual void redirect(unsigned count, std::array<int, 3> boundaries, Output output) = 0;
    virtual std::string start(const std::string& id, Mode mode, unsigned count, std::array<int, 3> boundaries,
                              Output output, std::function<void(std::string)> failed) = 0;
};
// До первой временной записи сохраняем исходные параметры у родителя. mode=0 снимает резерв.
struct ExposureBackup {
    int32_t mode = 0, time = 0; // Режим AE и выдержка в 100 мкс. time=0 при изменении только AE Priority.
    int32_t fixed = 0; // Назначенная выдержка. Не отменяем чужое изменение ручного режима.
};
class Capture final : public Input {
public:
    // Уведомление в потоке владельца, аргументы — адрес устройства на USB и резерв.
    using Backup = std::function<void(uint8_t, ExposureBackup)>;
    // Ограничение выдержки временное, только по явному запросу пользователя.
    explicit Capture(Backup backup = {}, bool prioritizeFps = false);
    ~Capture() override;
    // После аварии вернуть настройки того же устройства без запуска видеопотока. false при ошибке.
    static bool recover(const std::string& id, uint8_t address, ExposureBackup backup);
    CameraControlResult controls(uint32_t id, int32_t value) override;

    std::string start(const std::string& id, Mode mode, unsigned count, std::array<int, 3> boundaries,
                      Output output, std::function<void(std::string)> failed) override;

    void redirect(unsigned count, std::array<int, 3> boundaries, Output output) override;
    void stop();
private:
    // Без mode открывает только VideoControl и проверяет USB-адрес. Пустая строка при успехе.
    std::string open(const std::string& id, const Mode* mode, uint8_t address);
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
