#include "xumx.h"
#include <onnxruntime_cxx_api.h>
#include <pocketfft_hdronly.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>
#include <stdexcept>

namespace Music {
namespace {
using Complex = std::complex<float>;
constexpr int Size = 18060, Quarter = Size / 4, Fade = 4516, Nyquist = Size / 2;
constexpr int Frames = 26460, Past = 19404, Step = 6174, Slices = 4;
constexpr double Pi = std::numbers::pi;
using Buffer = std::vector<Complex>;

// Четверти соседних срезов циклически сдвинуты в противоположные стороны.
int rotated(int i, int slice, int length) {
    return (i + (slice % 2 ? 1 : 3) * length / 4) % length;
}

void transform(Buffer& buf, bool forward) {
    constexpr auto stride = sizeof(Complex);
    pocketfft::c2c<float>({buf.size()}, {stride}, {stride}, {0}, forward, buf.data(), buf.data(),
                          forward ? 1.f : 1.f / buf.size());
}

struct Bin {
    int index;
    float analysis, synthesis;
};
struct Band {
    std::vector<Bin> bins;
    int group, offset;
};
struct Group {
    int width, count = 0;
    Buffer input, output;
    explicit Group(int width) : width(width) {}
    int start(int channel, int offset, int slice) const {
        return ((channel * count + offset) * Slices + slice) * width;
    }
};

// Параметры фиксированной шкалы из sevagh/xumx-sliCQ v2, nsgfwin_sl и nsdual.
std::vector<Band> makeBands(std::vector<Group>& groups) {
    constexpr int last = 262;
    std::array<double, last + 1> center{};
    const double low = std::asinh(32.9 / 600), high = std::asinh(22050. / 600);
    for (int i = 1; i <= last; ++i)
        center[i] = 600 * std::sinh(low + (i - 1) * (high - low) / (last - 1)) * Size / 44100;
    std::vector<double> weight(Size);
    std::vector<Band> bands;
    for (int i = 0; i <= last; ++i) {
        double spread = i == 0 ? 2 * center[1] : i == last ? 2 * (Nyquist - center[last - 1]) : center[i+1] - center[i-1];
        const int width = std::max(16, 4 * int(std::round(spread / 4)));
        const int at = 2 * int(std::round(center[i] / 2));
        if (groups.empty() || groups.back().width != width) groups.emplace_back(width);
        Band band{{}, int(groups.size() - 1), groups.back().count++};
        for (int k = 0; k < width; ++k) {
            const int delta = k < width / 2 ? k : k - width;
            const int index = (at + Size + delta) % Size;
            const double a = 2 * Pi * k / width;
            double g = .35872 + .48832 * std::cos(a) + .14128 * std::cos(2*a) + .01168 * std::cos(3*a);
            if (i == 0 || i == last) {
                const int inner = i == 0 ? 16 : 288;
                const int x = std::clamp(std::abs(delta) - (width - inner) / 2, 0, inner / 2);
                g = .5 + .5 * std::cos(2 * Pi * x / inner);
            }
            weight[index] += width * g * g;
            if (i > 0 && i < last) weight[(Size - index) % Size] += width * g * g;
            band.bins.push_back({index, float(g), float(g * width)});
        }
        bands.push_back(std::move(band));
    }
    for (auto& band : bands) for (auto& bin : band.bins) bin.synthesis /= weight[bin.index];
    return bands;
}

float window(int i) {
    int x = std::min(i, Size - i) - (Quarter - Fade / 2);
    return float(.5 - .5 * std::cos(Pi * std::clamp(x, 0, Fade) / Fade));
}
}

struct Xumx::Impl {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "VibeChat xumx"};
    Ort::Session session{nullptr};
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Group> groups;
    std::vector<Band> bands = makeBands(groups);
    std::vector<std::string> inputKeys, outputKeys;
    std::vector<const char*> inputs, outputs;
    std::vector<Ort::Value> inputValues, outputValues;
    Buffer spectrum = Buffer(Size), scratch;
    std::vector<float> envelope = std::vector<float>(Size);

    explicit Impl(const QString& file) {
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(2);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning", "0");
#ifdef _WIN32
        session = Ort::Session(env, file.toStdWString().c_str(), options);
#else
        session = Ort::Session(env, file.toUtf8().constData(), options);
#endif
        if (session.GetInputCount() != groups.size() || session.GetOutputCount() != groups.size())
            throw std::runtime_error("xumx: unexpected number of frequency groups");
        for (int i = 0; i < Size; ++i) envelope[i] = window(i);
        for (size_t i = 0; i < groups.size(); ++i) {
            auto& g = groups[i];
            inputKeys.push_back("xcomplex" + std::to_string(i));
            outputKeys.push_back("ycomplex" + std::to_string(i));
            std::array<int64_t,7> shape{4, 1, 2, g.count, Slices, g.width, 2};
            g.input.resize(2 * g.count * Slices * g.width);
            g.output.resize(4 * g.input.size());
            inputValues.push_back(Ort::Value::CreateTensor<float>(memory, reinterpret_cast<float*>(g.input.data()),
                                                                   2 * g.input.size(), shape.data() + 1, 6));
            outputValues.push_back(Ort::Value::CreateTensor<float>(memory, reinterpret_cast<float*>(g.output.data()),
                                                                    2 * g.output.size(), shape.data(), 7));
        }
        for (const auto& k : inputKeys) inputs.push_back(k.c_str());
        for (const auto& k : outputKeys) outputs.push_back(k.c_str());
    }

    void encode(const float* audio, int channel, int s) {
        for (int i = 0; i < Size; ++i) {
            const int t = i + (s - 1) * Nyquist;
            spectrum[rotated(i, s, Size)] = t >= 0 && t < Frames ? envelope[i] * audio[t] : 0;
        }
        transform(spectrum, true);
        for (const auto& band : bands) {
            auto& g = groups[band.group];
            auto* target = g.input.data() + g.start(channel, band.offset, s);
            scratch.resize(g.width);
            for (int k = 0; k < g.width; ++k) {
                const auto& b = band.bins[k];
                scratch[k] = spectrum[b.index] * b.analysis;
            }
            transform(scratch, false);
            for (int k = 0; k < g.width; ++k) target[k] = scratch[rotated(k, s, g.width)];
        }
    }

    void decode(float* audio, int channel, int s) {
        std::fill(spectrum.begin(), spectrum.end(), Complex{});
        for (const auto& band : bands) {
            auto& g = groups[band.group];
            const auto* src = g.output.data() + g.start(channel, band.offset, s);
            scratch.resize(g.width);
            for (int k = 0; k < g.width; ++k) scratch[rotated(k, s, g.width)] = src[k];
            transform(scratch, true);
            for (int k = 0; k < g.width; ++k) {
                const auto& b = band.bins[k];
                if (b.index <= Nyquist) spectrum[b.index] += scratch[k] * b.synthesis;
            }
        }
        for (int i = 1; i < Nyquist; ++i) spectrum[Size - i] = std::conj(spectrum[i]);
        transform(spectrum, false);
        const int start = Past - (s - 1) * Nyquist;
        for (int i = 0; i < Step; ++i) audio[i] += spectrum[rotated(start + i, s, Size)].real();
    }
};

Xumx::Xumx(const QString& file) : data(std::make_unique<Impl>(file)) {}
Xumx::~Xumx() = default;

Stems Xumx::run(const float* stereo) {
    auto& d = *data;
    for (int ch = 0; ch < 2; ++ch) for (int s = 0; s < Slices; ++s) d.encode(stereo + ch * Frames, ch, s);
    d.session.Run(Ort::RunOptions{nullptr}, d.inputs.data(), d.inputValues.data(), d.inputs.size(),
                  d.outputs.data(), d.outputValues.data(), d.outputs.size());
    Stems result{};
    // В окне 440…580 мс пересекаются только два последних среза.
    constexpr int order[] = {3, 0, 1, 2};
    for (int row = 0; row < 4; ++row) for (int ch = 0; ch < 2; ++ch) {
        std::array<float, Step> signal{};
        for (int s : {2, 3}) d.decode(signal.data(), order[row] * 2 + ch, s);
        for (int i = 0; i < Step; ++i) result[i / 882][row] += signal[i] * signal[i] / 1764;
    }
    return result;
}
}
