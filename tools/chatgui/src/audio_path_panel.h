/* Общая панель настроек звука. Размещается внутри AudioDeviceSettingsPage.
 * Обработчики меняют активный маршрут сразу. Таймер рисует только пока панель видна. */
#pragma once
#include "audiodevicesettingspage.h"
#include "acoustic_loop.h"
#include "audio_capture.h"
#include "compressor_monitor.h"
#include <QElapsedTimer>
#include <QPixmap>

class AudioPathPanel final : public QWidget {
public:
    explicit AudioPathPanel(AudioDeviceSettingsPage* page);
    void stopMonitor(); // Отсоединить микрофон до теста, смены устройства или закрытия.
    void load(); // После перечисления устройств, при заблокированном сохранении.
    void select(AudioDeviceSettingsPage::Profile profile);
    void measure(const AcousticLoop::Stats& stats); // Снимок непрерывного теста или пустой при старте.
    void setDeviceInfo(const audio_path::Device& out, const audio_path::Device& in); // Снимки активных маршрутов, только GUI.
    void refresh(); // Изменились настройки, видимость или геометрия секций.
    QSize sizeHint() const override { return {692, minimumHeight()}; }
private:
    bool event(QEvent*) override; // Подсказки с границами измерений при наведении.
    void resizeEvent(QResizeEvent*) override;
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;
    void paintEvent(QPaintEvent*) override;
    void layoutControls();
    QRect monitorArea() const; // Стекло с графиком и шкалами, без регуляторов.
    void drawBackground(QPainter& painter); // Карточки, подписи и сетка, общие для всех позиций прокрутки.
    void drawDevices(QPainter& painter); // Движение и показания двух аудиобуферов.
    void drawProbe(QPainter& painter); // Активная посылка поверх схемы аудиотракта.
    void drawCompressor(QPainter& painter);
    void drawMonitor(QPainter& painter); // Показания, кривые и курсор поверх сетки.
    void drawTraces(QPainter& painter, double low, double high); // Скользящий слой кривых, без курсора и сетки.
    CompressorMonitor::Settings monitorSettings() const;
    void toggleMonitor(bool active);
    void updateMonitor(); // GUI, переносит готовые уровни в скользящее окно.
    void resetCurve();
    void tick();

    AudioDeviceSettingsPage& page;
    QTimer timer;
    QElapsedTimer clock;
    int position = 600, points = 0; // Курсор и число заполненных точек за последние 6 секунд.
    qint64 frameAt = 0, probeAt = -1000, recoverAt = 0, lastPointAt = 0;
    unsigned probes = 0;
    AcousticLoop::Stats stats;
    QString lastProbe = QStringLiteral("—"); // Последняя завершённая проба, включая отсутствие отклика или разрыв.
    QVector<double> history; // Последние 600 меток этой проверки. -1 нет ответа, -2 разрыв.
    QSlider* mark;
    QRect plot;
    void drawHistory(QPainter& painter);
    using Point = CompressorMonitor::Point;
    std::array<Point, 601> curve{};
    QPixmap background; // Фон видимой панели в масштабе экрана, сбрасывается при изменении настроек.
    QPixmap traces; // По целому числу пикселей на 10 мс. Переносим готовую историю без повторной растеризации.
    int pendingPoints = 0, traceWidth = 0; // Новые точки со времени отрисовки и логическая ширина графика.
    double traceLow = 0, traceHigh = 0, traceDpr = 0; // Изменение шкалы или DPI требует пересборки слоя.
    std::unique_ptr<CompressorMonitor> monitor; // Поток анализа жив только во время индикации.
    AudioCapture microphone; // Должен отключиться до удаления monitor.
    QString monitorError;
    QComboBox *mode, *bitrate, *streamRate, *callRate, *radioRate;
    std::array<QPushButton*, 3> tabs;
    QSlider *reserve, *queue, *gain, *rise, *cursor;
    QPushButton *archive, *fold, *more, *play;
    int profile = 0; // 0 эфир, 1 звонок, 2 голосовое сообщение.
    bool narrow = false;
    int pad = 24, body = 644, top = 0, processor = 0, encoder = 0;
    QRect output[3], input[4], graph; // Геометрия тракта и графика в координатах панели.
    audio_path::Device playback, capture;
};
