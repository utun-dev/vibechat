/* Панель локального превью и оптического теста. Не владеет захватом: окно подаёт те же
 * кадры, что показывало до теста, и отменяет тест перед запуском трансляции. GUI-поток. */
#pragma once
#include <QWidget>
#include <memory>

class QImage;

class CameraLatencyPanel : public QWidget {
    Q_OBJECT
public:
    explicit CameraLatencyPanel(QWidget* parent = nullptr);
    ~CameraLatencyPanel() override;
    void receive(const QImage& image, qint64 cameraPts = -1, quint64 generation = 0);
    void setPreviewMirrored(bool mirrored); // Меняет только обычное превью, не оптический тест.
    bool cameraReady() const; // Принят кадр действующего источника камеры.
    bool testing() const; // Режим теста, включая итог и предложение повторить калибровку.
    bool start(int selectedFps); // false, если нет кадра камеры или окно не показано.
    void stop();
signals:
    void availabilityChanged(); // Изменился первый/последний кадр или состояние теста.
    void previewRateChanged(double fps); // Раз в секунду по выведенным кадрам. При смене источника и скрытии сразу -1.
protected:
    bool eventFilter(QObject* object, QEvent* event) override;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
