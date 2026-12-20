#include "music_models.h"
#include "debug_config.h"
#include <QFile>
#include <QCryptographicHash>
#include <cmath>
#include <future>
#ifdef MUSIC_DEAM
#include "deam.h"
#endif
#ifdef MUSIC_BEATNET
#include "beatnet/src/stream.h"
#endif
#ifdef MUSIC_XUMX
#include "xumx.h"
#endif

namespace Music {
struct Models::Impl {
#ifdef MUSIC_DEAM
    std::unique_ptr<Deam> deam;
    std::future<std::unique_ptr<Deam>> starting;
#endif
#ifdef MUSIC_BEATNET
    beatnet_model beat;
    std::unique_ptr<beatnet_stream> stream;
#endif
#ifdef MUSIC_XUMX
    std::unique_ptr<Xumx> xumx;
    std::future<std::unique_ptr<Xumx>> pending;
#endif
};

#if defined(MUSIC_XUMX) || defined(MUSIC_BEATNET) || defined(MUSIC_DEAM)
static bool verified(const QString& path, const char* sha) {
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) || hash.result().toHex() != sha) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: missing or invalid model file=%s error=%s", qPrintable(path), qPrintable(file.errorString()));
        return false;
    }
    return true;
}
#endif

Models::Models(const QString& directory, bool background) : data(std::make_unique<Impl>()) {
    Q_UNUSED(directory);
    Q_UNUSED(background);
#ifdef MUSIC_DEAM
    auto prepare = [directory]() -> std::unique_ptr<Deam> {
        const auto vgg = directory + QStringLiteral("/audioset-vggish-3.onnx");
        const auto head = directory + QStringLiteral("/deam-audioset-vggish-2.onnx");
        try {
            if (!verified(vgg, "b0b7db5247b20b8db66aae82bdfb4a298d38a34df200dd19b2de355227c8dd49") ||
                !verified(head, "81bfefc228e51ebceeb025d9f5d9867b00ea66ea706d1dcdd391e3c468132864")) return {};
            auto model = std::make_unique<Deam>(vgg, head);
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: VGGish + DEAM ready, history=975 ms hop=250 ms");
            return model;
        } catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: VGGish + DEAM initialization failed: %s", e.what());
            return {};
        }
    };
    if (background) data->starting = std::async(std::launch::async, prepare);
    else data->deam = prepare();
#endif
#ifdef MUSIC_BEATNET
    const auto model = directory + QStringLiteral("/beatnet/models/generic-f32.gguf");
    if (verified(model, "f1c1143ae016c7d525156591f6a99d864d1ddcc19129ae33982d08a6a4c41c5c")) {
        if (data->beat.load(QFile::encodeName(model).constData())) data->stream = std::make_unique<beatnet_stream>(data->beat);
        else DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: BeatNet+ load failed");
    }
#endif
#ifdef MUSIC_XUMX
    const auto file = directory + QStringLiteral("/xumx.onnx");
    auto load = [file]() -> std::unique_ptr<Xumx> {
        try {
            if (verified(file, "1f0cf2e927a63127ed38337b44a28cc1ce36124ceccf3f85c8b8cc9f1bd718a1"))
                return std::make_unique<Xumx>(file);
        } catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: xumx initialization failed: %s", e.what());
        }
        return {};
    };
    if (background) data->pending = std::async(std::launch::async, load);
    else data->xumx = load();
#endif
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: BeatNet+=%d xumx=%d directory=%s", hasBeat(), hasStems(), qPrintable(directory));
}

Models::~Models() = default;

bool Models::hasBeat() const {
#ifdef MUSIC_BEATNET
    return bool(data->stream);
#else
    return false;
#endif
}
bool Models::loading() const {
#ifdef MUSIC_XUMX
    return data->pending.valid();
#else
    return false;
#endif
}
bool Models::hasStems() const {
#ifdef MUSIC_XUMX
    return bool(data->xumx);
#else
    return false;
#endif
}
float Models::arousal(const float* stereo, bool catchUp) {
#ifdef MUSIC_DEAM
    if (data->starting.valid() && data->starting.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        data->deam = data->starting.get();
    if (data->deam) try {
        return data->deam->push(stereo, catchUp);
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: disabling DEAM, continuing with rhythmic drive: %s", e.what());
        data->deam.reset();
    }
#else
    Q_UNUSED(stereo);
    Q_UNUSED(catchUp);
#endif
    return 0;
}
void Models::reset() {
#ifdef MUSIC_DEAM
    if (data->deam) data->deam->reset();
#endif
#ifdef MUSIC_BEATNET
    if (data->stream) data->stream->reset();
#endif
}
std::vector<Beat> Models::beats(const float* mono) {
    std::vector<Beat> result;
#ifdef MUSIC_BEATNET
    if (data->stream) for (auto e : data->stream->push(mono, 441)) result.push_back({e.time, e.type == 1});
#else
    Q_UNUSED(mono);
#endif
    return result;
}
bool Models::separate(const float* stereo, Stems& output) {
#ifdef MUSIC_XUMX
    if (loading() && data->pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        data->xumx = data->pending.get();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: xumx preparation complete available=%d", hasStems());
    }
    if (data->xumx) try {
        output = data->xumx->run(stereo);
        for (auto& frame : output) for (float value : frame)
            if (!std::isfinite(value)) throw std::runtime_error("non-finite stem energy");
        return true;
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: disabling xumx: %s", e.what());
        data->xumx.reset();
    }
#else
    Q_UNUSED(stereo);
    Q_UNUSED(output);
#endif
    return false;
}
}
