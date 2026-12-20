/* Прямое превью трансляции: передать QImage в GUI-потоке через submitFrame.
 * Видимый кадр выводится нативным renderer, при недоступности GPU — через VideoRenderWidget.
 * Пустой кадр очищает поверхность. Скрытый виджет хранит только последний снимок. */
#pragma once

#include "videoplayer_window.h"
#include <memory>

class StreamPreviewWidget final : public VideoRenderWidget {
public:
    // У окна камеры готовим GPU параллельно с захватом, у плитки сетки — при появлении кадра.
    enum class Start { OnFrame, OnShow };
    explicit StreamPreviewWidget(QWidget* parent = nullptr, Start start = Start::OnFrame);
    ~StreamPreviewWidget() override;
    void submitFrame(const QImage& image);
    quint64 presentedFrames() const; // GUI. Число новых кадров, принятых GPU Present или нарисованных Qt, включая переход между ними.

protected:
    bool event(QEvent* event) override;

private:
    void syncOutput();
    const Start m_start;
    struct Output;
    std::unique_ptr<Output> m_output;
};
