#include "deam.h"
#include <onnxruntime_cxx_api.h>
#include <pocketfft_hdronly.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace Music {
namespace {
constexpr int Taps = 63, Frame = 400, Fft = 512, Bands = 64, Frames = 96, Hop = 160;
constexpr double Pi = std::numbers::pi;
struct MelBin {
    int index;
    float left, right;
};

Ort::Session openModel(Ort::Env& env, const QString& path) {
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(2);
    options.SetInterOpNumThreads(1);
    options.AddConfigEntry("session.intra_op.allow_spinning", "0");
#ifdef _WIN32
    return Ort::Session(env, path.toStdWString().c_str(), options);
#else
    return Ort::Session(env, path.toUtf8().constData(), options);
#endif
}
}

struct Deam::Impl {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "VibeChat DEAM"};
    Ort::Session extractor, head;
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::array<float, Taps> filter{};
    std::array<float, Frame> hann{};
    std::array<MelBin, Fft/2+1> mel{};
    std::array<float, Taps-1+960> mono{};
    std::array<float, Frame> samples{};
    std::array<float, Frames*Bands> patch{};
    int filled = 0, frames = 0, next = Frames;
    float latest = 0;

    Impl(const QString& vggish, const QString& deam) : extractor(openModel(env, vggish)), head(openModel(env, deam)) {
        // ФНЧ перед прореживанием 48 → 16 кГц. Задержка 31 исходный отсчёт.
        for (int i = 0; i < Taps; ++i) {
            const double n = i - Taps/2;
            filter[i] = float((n ? std::sin(Pi*n/3)/(Pi*n) : 1./3) * (.5 + .5 * std::cos(Pi*n/(Taps/2))));
        }
        const float total = std::accumulate(filter.begin(), filter.end(), 0.f);
        for (float& x : filter) x /= total;
        for (int i = 0; i < Frame; ++i) hann[i] = float(.5 - .5 * std::cos(2*Pi*i/(Frame-1)));
        // Треугольники HTK в мел-шкале. Каждая частота участвует максимум в двух соседних полосах.
        const double low = std::log1p(125./700), high = std::log1p(7500./700);
        for (int i = 0; i <= Fft/2; ++i) {
            const double x = (std::log1p(i*16000./Fft/700) - low) * (Bands+1)/(high-low);
            const int center = int(std::floor(x));
            mel[i] = {center-1, float(1+center-x), float(x-center)};
        }
    }

    void pushFrame() {
        std::array<float, Fft> window{};
        for (int i = 0; i < Frame; ++i) window[i] = samples[i] * hann[i];
        std::array<std::complex<float>, Fft/2+1> spectrum;
        pocketfft::r2c<float>({Fft}, {sizeof(float)}, {sizeof(std::complex<float>)}, 0, true, window.data(), spectrum.data(), 1.f);
        std::move(patch.begin()+Bands, patch.end(), patch.begin());
        auto* bands = patch.data() + (Frames-1)*Bands;
        std::fill_n(bands, Bands, .01f);
        for (int i = 0; i <= Fft/2; ++i) {
            const auto& b = mel[i];
            const float amplitude = std::abs(spectrum[i]);
            if (b.index >= 0 && b.index < Bands) bands[b.index] += b.left * amplitude;
            if (b.index >= -1 && b.index+1 < Bands) bands[b.index+1] += b.right * amplitude;
        }
        for (int i = 0; i < Bands; ++i) bands[i] = std::log(bands[i]);
        std::move(samples.begin()+Hop, samples.end(), samples.begin());
        filled -= Hop;
        ++frames;
    }

    float infer() {
        // Первый Reshape в audioset-vggish-3 восстанавливает [1,1,96,64]. Сохраняем порядок кадр → полоса.
        constexpr int64_t shape[] = {1, Bands, Frames};
        auto input = Ort::Value::CreateTensor<float>(memory, patch.data(), patch.size(), shape, 3);
        const char* audio = "melspectrogram";
        const char* embedding = "embeddings";
        auto features = extractor.Run(Ort::RunOptions{nullptr}, &audio, &input, 1, &embedding, 1);
        const char* output = "model/Identity:0";
        const char* hidden = "model/Placeholder:0";
        auto result = head.Run(Ort::RunOptions{nullptr}, &hidden, features.data(), 1, &output, 1);
        const float arousal = result.front().GetTensorData<float>()[1];
        if (!std::isfinite(arousal)) throw std::runtime_error("DEAM returned non-finite arousal");
        return std::clamp(arousal, 1.f, 9.f);
    }
};

Deam::Deam(const QString& vggish, const QString& deam) : data(std::make_unique<Impl>(vggish, deam)) {}
Deam::~Deam() = default;
void Deam::reset() {
    data->mono.fill(0);
    data->filled = data->frames = 0;
    data->next = Frames;
    data->latest = 0;
}

float Deam::push(const float* stereo, bool catchUp) {
    auto& d = *data;
    for (int i = 0; i < 960; ++i) d.mono[Taps-1+i] = .5f * (stereo[2*i] + stereo[2*i+1]);
    for (int i = 0; i < 960; i += 3) {
        d.samples[d.filled++] = std::inner_product(d.filter.begin(), d.filter.end(), d.mono.begin()+i, 0.f);
        if (d.filled < Frame) continue;
        d.pushFrame();
        if (!catchUp && d.frames >= d.next) {
            d.latest = d.infer();
            d.next = d.frames + 25;
        }
    }
    std::copy_n(d.mono.begin()+960, Taps-1, d.mono.begin());
    return d.latest;
}
}
