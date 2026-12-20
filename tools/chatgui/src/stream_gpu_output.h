/* Нативный вывод live-видео. Renderer владеет поверхностью и контекстом, GUI передаёт окно и геометрию. */
#pragma once

#include <cstdint>
#include <memory>

enum class StreamVideoOutput { QtPaint, DxgiSubmit, EglSwap };

struct StreamGpuViewport {
    uintptr_t window = 0;
    int width = 0, height = 0;
    bool visible = false;
    double zoom = 0, panX = 0, panY = 0; // Физический масштаб и сдвиг в пикселях ориентированного кадра.
    bool upscaleToFit = false; // Автоматическое вписывание допускает увеличение до размера области.
    bool mirrored = false; // Отражается ориентированное изображение, без новой загрузки текстуры.
    bool operator==(const StreamGpuViewport& other) const {
        return window == other.window && width == other.width && height == other.height && visible == other.visible
            && zoom == other.zoom && panX == other.panX && panY == other.panY && upscaleToFit == other.upscaleToFit && mirrored == other.mirrored;
    }
};

class StreamGpuWake {
public:
    StreamGpuWake();
    ~StreamGpuWake();
    StreamGpuWake(const StreamGpuWake&) = delete;
    StreamGpuWake& operator=(const StreamGpuWake&) = delete;
    bool valid() const;
    void signal(); // Любой поток. Сигнал остаётся взведённым до ожидания.
private:
    struct Handles;
    std::unique_ptr<Handles> m;
    friend class StreamGpuOutput;
};

class StreamGpuOutput {
public:
    enum class Surface { Ready, Pending, Error };
    enum class Result { Submitted, Busy, Error };
    static StreamVideoOutput stage();
    static const char* name();
    explicit StreamGpuOutput(uint64_t id);
    ~StreamGpuOutput();

    // Установить цель. Pending означает, что GUI ещё не опубликовал готовое окно.
    Surface configure(const StreamGpuViewport& view);

    // Данные BGRA не сохраняются после вызова; выбранный CPU-слот можно освободить.
    bool upload(const uint8_t* data, int width, int height, int stride, unsigned rotation);
    bool hasImage() const; // Есть последний успешно переданный кадр для изменения геометрии без новой загрузки.
    bool needsRedraw() const; // Нативная поверхность запросила перерисовку без нового кадра.
    bool ready();
    bool healthy() const; // Проверка устройства, если драйвер долго не даёт разрешения на вывод.

    // Present со входной текстурой либо перерисовка последней. Busy не продвигает состояние.
    Result present(const StreamGpuViewport& view, bool newFrame);
#ifdef _WIN32
    // После Submitted сопоставить frame с DXGI и вернуть период развёртки в мкс.
    // Только для композиции DWM с достоверной статистикой. Иначе 0.
    int64_t observeDisplay(uint64_t frame, int64_t before);
#endif

    // Ожидание команды, дедлайна (-1 без таймера) или готовности GPU, без участия Qt.
    bool wait(StreamGpuWake& wake, int64_t delayUs, bool gpu);
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
