/* C++-процесс интерполяции: общий буфер с плеером либо фильтр RGB24 между декодером и кодером FFmpeg.
 * stdout содержит только данные протокола. Сообщения stderr плеер записывает в категорию video. */
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSharedMemory>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include "rife.h"
#ifdef MOTION_AMT
#include <onnxruntime_cxx_api.h>
#endif

namespace {
struct Interpolator {
    virtual ~Interpolator() = default;
    virtual void render(unsigned char* a, unsigned char* b, float t, unsigned char* out) = 0;
};

struct VulkanRife final : Interpolator {
    int w, h;
    std::unique_ptr<RIFE> net;

    VulkanRife(int width, int height, int gpu, int scale, int factor) : w(width), h(height) {
        if (ncnn::create_gpu_instance() != 0) throw std::runtime_error("Vulkan initialization failed");
        if (gpu < 0) {
            for (int i = 0; i < ncnn::get_gpu_count(); ++i) {
                const auto type = ncnn::get_gpu_info(i).type();
                if (type == 0) { gpu = i; break; }
                if (type == 1 && gpu < 0) gpu = i;
            }
        }
        if (gpu < 0 || gpu >= ncnn::get_gpu_count() || ncnn::get_gpu_info(gpu).type() == 3)
            throw std::runtime_error("No hardware Vulkan device selected");
        const auto& info = ncnn::get_gpu_info(gpu);
        if (!scale) scale = info.type() == 0 && factor == 4 ? 2 : 4;
        const auto model = QString("rife-%1").arg(scale);
        if (!QFile::exists(model + "/flownet.bin") || !QFile::exists(model + "/flownet.param"))
            throw std::runtime_error("RIFE 4.6 model missing");
        fprintf(stderr, "RIFE 4.6 Vulkan gpu=%d name=%s flow=1/%d output=%dx%d factor=%d\n", gpu, info.device_name(), scale, w, h, factor);
        net = std::make_unique<RIFE>(gpu, false, false, false, 1, false, true);
        if (net->load(model.toStdString())) throw std::runtime_error("RIFE initialization failed");
    }

    ~VulkanRife() override {
        net.reset();
        ncnn::destroy_gpu_instance();
    }

    void render(unsigned char* a, unsigned char* b, float t, unsigned char* out) override {
        ncnn::Mat first(w, h, a, size_t(3), 3), second(w, h, b, size_t(3), 3), result(w, h, out, size_t(3), 3);
        if (net->process(first, second, t, result) || result.empty()) throw std::runtime_error("Vulkan RIFE inference failed");
    }
};

#ifdef MOTION_AMT
struct Amt final : Interpolator {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "AMT"};
    Ort::Session session{nullptr};
    Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::array<int64_t, 4> shape;
    std::vector<float> first, second;
    int w, h;

    Amt(int width, int height) : w(width), h(height) {
        if (w < 128 || h < 128 || w % 16 || h % 16 || w * h > 1280 * 720)
            throw std::runtime_error("AMT-S requires dimensions divisible by 16, minimum 128, at most 921600 pixels");
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(8);
        options.SetInterOpNumThreads(1);
        session = Ort::Session(env, "amt-s.onnx", options);
        shape = {1, 3, h, w};
        first.resize(w * h * 3);
        second.resize(first.size());
        fprintf(stderr, "AMT-S GoPro ONNX Runtime CPU threads=8 size=%dx%d\n", w, h);
    }

    void render(unsigned char* a, unsigned char* b, float t, unsigned char* out) override {
        const int area = w * h;
        for (int c = 0; c < 3; ++c) {
            for (int i = 0; i < area; ++i) {
                first[c * area + i] = a[i * 3 + c] / 255.f;
                second[c * area + i] = b[i * 3 + c] / 255.f;
            }
        }
        const int64_t scalar[] = {1, 1, 1, 1};
        Ort::Value inputs[] = {Ort::Value::CreateTensor<float>(cpu, first.data(), first.size(), shape.data(), 4),
            Ort::Value::CreateTensor<float>(cpu, second.data(), second.size(), shape.data(), 4),
            Ort::Value::CreateTensor<float>(cpu, &t, 1, scalar, 4)};
        const char* names[] = {"first", "second", "timestep"};
        const char* output[] = {"frame"};
        auto result = session.Run(Ort::RunOptions{nullptr}, names, inputs, 3, output, 1);
        if (result[0].GetTensorTypeAndShapeInfo().GetElementCount() != first.size()) throw std::runtime_error("Invalid AMT output shape");
        const auto* rgb = result[0].GetTensorData<float>();
        for (int c = 0; c < 3; ++c)
            for (int i = 0; i < area; ++i) out[i * 3 + c] = int(std::clamp(rgb[c * area + i], 0.f, 1.f) * 255.f + .5f);
    }
};
#endif

void writeData(const void* bytes, size_t size) {
    if (fwrite(bytes, 1, size, stdout) != size) throw std::runtime_error("Output write failed");
}

bool readFrame(void* data, size_t size) {
    const auto count = fread(data, 1, size, stdin);
    if (!count && feof(stdin)) return false;
    if (count != size) throw std::runtime_error("Truncated RGB24 input");
    return true;
}

int run(const QStringList& args) {
    if (args.size() < 6 || args.size() > 7)
        throw std::runtime_error("usage: vibechat-motion W H FACTOR auto|1|2|4|amt GPU_ID [-t=0.37|SHARED_KEY]");
    const int w = args[1].toInt(), h = args[2].toInt(), factor = args[3].toInt();
    bool valid = false;
    const int gpu = args[5].toInt(&valid);
    if (!valid || gpu < -1 || w < 32 || h < 32 || w > 4096 || h > 4096 || factor < 2 || factor > 16)
        throw std::runtime_error("Invalid motion parameters");
    const auto extra = args.value(6);
    const bool single = extra.startsWith("-t="), shared = !single && !extra.isEmpty();
    const float step = single ? extra.mid(3).toFloat() : 1.f / factor;
    if (!(step > 0 && step < 1)) throw std::runtime_error("Expected timestep between 0 and 1");
    if (!QDir::setCurrent(QCoreApplication::applicationDirPath() + "/motion-data")) throw std::runtime_error("No motion-data directory");
    const int bytes = w * h * 3;
    QSharedMemory memory(extra);
    std::vector<unsigned char> local;
    if (shared) {
        if (!memory.attach() || memory.size() < bytes * 3) throw std::runtime_error("Cannot attach player frame buffer");
    } else local.resize(size_t(bytes) * 3);
    auto* a = shared ? static_cast<unsigned char*>(memory.data()) : local.data();
    auto* b = a + bytes;
    auto* out = b + bytes;
    std::unique_ptr<Interpolator> model;
    QElapsedTimer clock;
    clock.start();
#ifdef MOTION_AMT
    if (args[4] == "amt") model = std::make_unique<Amt>(w, h);
    else
#endif
    {
        const int scale = args[4].toInt();
        if (args[4] != "auto" && scale != 1 && scale != 2 && scale != 4) throw std::runtime_error("Unsupported motion model");
        model = std::make_unique<VulkanRife>(w, h, gpu, scale, factor);
    }
    const double startup = clock.nsecsElapsed() / 1e6;
    if (shared) {
        // Слоты 0 и 1 — пара, слот 2 — результат. Запрос — доля интервала в единицах 1/65535, младший байт первым.
        for (int lo; (lo = fgetc(stdin)) != EOF; ) {
            const int hi = fgetc(stdin);
            if (hi < 0) throw std::runtime_error("Incomplete player timestep");
            const int position = lo + 256 * hi;
            if (position == 0 || position == 65535) throw std::runtime_error("Invalid player timestep");
            model->render(a, b, position / 65535.f, out);
            if (fputc(1, stdout) == EOF || fflush(stdout)) throw std::runtime_error("Player disconnected");
        }
        return 0;
    }
    if (!readFrame(a, bytes)) throw std::runtime_error("Missing input frame");
    int pairs = 0, generated = 0;
    double processing = 0, initial = 0;
    while (readFrame(b, bytes)) {
        if (!single) writeData(a, bytes);
        for (int k = 1; k < factor; ++k) {
            const auto start = clock.nsecsElapsed();
            model->render(a, b, k * step, out);
            const auto elapsed = (clock.nsecsElapsed() - start) / 1e6;
            if (!generated) initial = elapsed;
            processing += elapsed;
            ++generated;
            writeData(out, bytes);
            if (single) break;
        }
        ++pairs;
        if (single) break;
        std::swap(a, b);
    }
    if (!single) {
        // У последнего кадра нет правого соседа. Сохраняем полную длительность записи.
        for (int i = 0; i < factor; ++i) writeData(a, bytes);
    }
    if (single && !pairs) throw std::runtime_error("Expected two input frames");
    if (fflush(stdout)) throw std::runtime_error("Cannot flush output");
    fprintf(stderr, "motion pairs=%d generated=%d init_ms=%.2f first_ms=%.2f inference_ms=%.2f warm_fps=%.3f elapsed_ms=%.2f\n",
            pairs, generated, startup, initial, processing, generated > 1 ? (generated - 1) * 1000 / (processing - initial) : 0.,
            clock.nsecsElapsed() / 1e6);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // Два байта команды могут содержать CR, LF и Ctrl+Z.
    if (_setmode(_fileno(stdin), _O_BINARY) < 0 || _setmode(_fileno(stdout), _O_BINARY) < 0) {
        fprintf(stderr, "Motion error: cannot enable binary pipes\n");
        return 1;
    }
#endif
    QCoreApplication app(argc, argv);
    try { return run(app.arguments()); }
    catch (const std::exception& e) { fprintf(stderr, "Motion error: %s\n", e.what()); return 1; }
}
