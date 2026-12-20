/* Немодальный анализатор. MainWindow создаёт один экземпляр и удаляет до Mp3GroupPlayer и SoundManager.
 * open выбирает только один вход. Микрофон запускается отдельной кнопкой и остаётся локальным. */
#pragma once
#include <QWidget>
#include <memory>

class Mp3GroupPlayer;
class MusicWindow final : public QWidget {
    Q_OBJECT
public:
    enum Source { Host, Listener, Microphone };
    MusicWindow(QWidget* parent, Mp3GroupPlayer* network);
    ~MusicWindow() override;
    void open(Source source);
    void stopMicrophone(); // Снять подписку и вернуть допуск перед звонком или эфиром.
signals:
    // Один результат за 20 мс PCM. Время монотонное в мкс, оценка субъективной активности 0…100.
    void driveChanged(qint64 timeUs, int drive);
    // В тех же координатах времени, последнее значение DEAM 1…9 за каждые 20 мс после прогрева.
    void arousalChanged(qint64 timeUs, float arousal);
    // Каждые 5 мс, включая тишину. Независимые оценки вероятности атак 0…1.
    void drumProbabilities(qint64 timeUs, float kick, float snare, float hiHat);
    // В начале атаки и после оценки хвоста с той же меткой времени. Тип 0 — бочка, 1 — снейр, 2 — хэт.
    // probability и strength в диапазоне 0…1. При разрыве источника незавершённый хвост отбрасывается.
    void drumHit(qint64 onsetUs, int type, float probability, float strength, bool final);
protected:
    void hideEvent(QHideEvent*) override;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
