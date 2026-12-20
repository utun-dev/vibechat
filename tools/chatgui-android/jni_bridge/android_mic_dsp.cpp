/* Стереореференс кадров AAudio и AudioTrack на монотонной шкале. В истории только
 * собственные выходы приложения. Один MicProcessor на открытый физический вход. */
#include <jni.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include "audio_compressor.h"
#include "speex_ns.h"
#include "android_audio_path.h"
#include "debug_config.h"
#include "voice_dsp/mic_processor.h"

namespace {
using namespace voice_dsp;
constexpr unsigned StereoBlock = MumbleFrame * 2;
constexpr unsigned InputFrames = MumbleFrame * 2;
constexpr unsigned MicMask = 63;
struct Render {
    int route = 0;
    int64_t first = 0;
    unsigned frames = 0;
    std::array<int16_t, StereoBlock> pcm{};
};
std::mutex refLock;
std::map<int64_t, std::deque<Render>> renderers; // Tap owner -> ограниченные блоки одного выходного устройства.
std::atomic<unsigned> config{MicMask};

std::atomic<bool> probeEnabled{false};
std::atomic<uint64_t> probeCapture{0}, probePairs{0}, probeLocks{0}, probePeakCorrelation{0};

struct Input {
    MicProcessor dsp;
    const unsigned channels, frames;
    int route = 0;
    int64_t last = 0, captureClock = 0, pairs = 0, gaps = 0, report = 0;
    bool hadReference = false;
    std::array<double, 6> energy{};
    std::array<float, HihatBands> bands{};
    unsigned used = 0;
    Input(unsigned c, bool fast) : dsp(c, fast ? MicProcessor::Mode::Adaptive : MicProcessor::Mode::Fixed),
                                   channels(c), frames(fast ? MumbleFrame : InputFrames) {}
};

bool reference(int route, int64_t first, std::array<int16_t, StereoBlock>& pcm, int& missingTail) {
    if (route <= 0) return false;
    std::array<int32_t, StereoBlock> sum{};
    std::array<bool, MumbleFrame> supplied{};
    std::lock_guard guard(refLock);
    for (const auto& [id, blocks] : renderers) {
        (void)id;
        // Последний из пересекающихся блоков в одной линии — приоритет при переоценке AudioTrack clock.
        std::array<bool, MumbleFrame> seen{};
        int64_t nextUs = 0, nextOffset = 0;
        for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
            if (it->route != route) continue;
            auto offset = std::llround(double(it->first - first) * .048);
            if (offset >= MumbleFrame || offset + it->frames < 0) continue;
            // После округления двух соседних меток коррекция < 1/2 отсчёта иногда
            // давала дыру в один отсчёт. Непрерывный PCM отсчитываем от общей границы.
            if (nextUs && std::abs(nextUs - it->first - frameUs(it->frames)) <= 10)
                offset = nextOffset - it->frames;
            nextUs = it->first;
            nextOffset = offset;
            if (offset + it->frames <= 0) continue;
            for (unsigned i = unsigned(std::max(0LL, -offset)); i < it->frames && offset + i < MumbleFrame; ++i) {
                unsigned sample = unsigned(offset + i);
                if (seen[sample]) continue;
                seen[sample] = supplied[sample] = true;
                for (unsigned ch = 0; ch < 2; ++ch) sum[2 * sample + ch] += it->pcm[2 * i + ch];
            }
        }
    }
    for (unsigned i = 0; i < sum.size(); ++i) pcm[i] = int16_t(std::clamp(sum[i], -32768, 32767));
    if (!supplied.back()) {
        missingTail = int(std::find(supplied.rbegin(), supplied.rend(), true) - supplied.rbegin());
        return false;
    }
    return std::all_of(supplied.begin(), supplied.end(), [](bool valid) { return valid; });
}
void appendReference(int64_t owner, Render& chunk) {
    std::lock_guard guard(refLock);
    auto& history = renderers[owner];
    if (!history.empty()) {
        auto& prev = history.back();
        const auto next = prev.first + frameUs(prev.frames);
        // Плавно ведём сетку соседних порций, не создавая дыр из-за джиттера timestamp.
        if (prev.route != chunk.route || chunk.first < next - 20000) history.clear();
        else if (std::abs(chunk.first - next) <= 1500) {
            // Короткие порции AAudio сразу видны читателю. Храним соседние порции вместе до размера блока DSP.
            if (owner < 0 && prev.frames + chunk.frames <= MumbleFrame) {
                std::copy_n(chunk.pcm.begin(), chunk.frames * 2, prev.pcm.begin() + prev.frames * 2);
                prev.frames += chunk.frames;
                return;
            }
            chunk.first = next + std::clamp<int64_t>((chunk.first - next) / 16, -10, 10);
        }
    }
    history.push_back(chunk);
    while (history.size() > 512 || history.front().first < chunk.first - 400000) history.pop_front();
}
} // namespace

void android_audio_reference(int64_t owner, int device, int64_t firstUs, const int16_t* stereo) {
    static_assert(MumbleFrame % AndroidReferenceFrames == 0);
    Render chunk{device, firstUs, AndroidReferenceFrames};
    std::copy_n(stereo, AndroidReferenceFrames * 2, chunk.pcm.begin());
    try { appendReference(owner, chunk); }
    catch (const std::bad_alloc&) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "AAudio reference allocation failed"); }
}

void android_audio_forget(int64_t owner) {
    std::lock_guard guard(refLock);
    renderers.erase(owner);
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeReanchor(JNIEnv*, jobject, jlong handle) {
    auto* input = reinterpret_cast<Input*>(handle);
    if (!input) return;
    input->dsp.invalidateReference(true);
    input->last = input->captureClock = 0;
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "Reanchor microphone and speaker timestamps, retaining echo weights");
}

extern "C" {

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeDynamics(JNIEnv*, jobject, jint gain, jint rise) {
    audio_compressor_set_live_dynamics(gain, rise);
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "Android live compressor gain=%d rise=%d", gain, rise);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeSettings(JNIEnv*, jobject, jint mask) {
    config = unsigned(mask) & MicMask;
    audio_compressor_set_live_mic_settings(mask & 32, mask & 8, mask & 16);
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "android mic DSP flags=%u", config.load());
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeProbe(JNIEnv* env, jobject, jlongArray output) {
    if (!output) {
        probeCapture = 0; probePairs = 0; probeLocks = 0; probePeakCorrelation = 0; probeEnabled = true; return;
    }
    probeEnabled = false;
    const jlong values[] = {jlong(probeCapture.load()), jlong(probePairs.load()), jlong(probeLocks.load()), jlong(probePeakCorrelation.load())};
    if (env->GetArrayLength(output) == 4) env->SetLongArrayRegion(output, 0, 4, values);
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeOpen(JNIEnv*, jobject, jint channels, jboolean fast) {
    if (channels != 1 && channels != 2) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP invalid channels=%d", channels); return 0;
    }
    try {
        auto input = std::make_unique<Input>(unsigned(channels), fast != JNI_FALSE);
        if (input->dsp.valid()) {
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "android mic DSP initialized channels=%d block_frames=%u adaptive=%d delay_ms=%u ref=playback",
                       channels, input->frames, fast, fast ? 10 * MicProcessor::adaptiveDelay(config.load()) : 20u);
            return reinterpret_cast<jlong>(input.release());
        }
    } catch (const std::bad_alloc&) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP allocation failed");
        return 0;
    }
    DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP initialization failed"); return 0;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeClose(JNIEnv*, jobject, jlong handle) {
    delete reinterpret_cast<Input*>(handle);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeRemoveReference(JNIEnv*, jobject, jlong owner) {
    android_audio_forget(owner);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeRender(
    JNIEnv* env, jobject, jlong owner, jint route, jlong first, jshortArray data, jint offset, jint count, jint channels) {
    if (!(config.load(std::memory_order_relaxed) & (Echo | Spikes)) || route <= 0 || !data || first <= 0 ||
        (channels != 1 && channels != 2) || offset < 0 || count <= 0 || count % channels ||
        offset > env->GetArrayLength(data) || count > env->GetArrayLength(data) - offset) return;
    try {
        for (int consumed = 0; consumed < count;) {
            Render chunk;
            chunk.route = route; chunk.first = first + frameUs(consumed / channels);
            chunk.frames = std::min(unsigned((count - consumed) / channels), MumbleFrame);
            std::array<int16_t, StereoBlock> raw;
            env->GetShortArrayRegion(data, offset + consumed, chunk.frames * channels, raw.data());
            if (env->ExceptionCheck()) return;
            for (unsigned i = 0; i < chunk.frames; ++i) {
                chunk.pcm[2 * i] = raw[i * channels]; chunk.pcm[2 * i + 1] = raw[i * channels + channels - 1];
            }
            consumed += chunk.frames * channels;
            appendReference(owner, chunk);
        }
    } catch (const std::bad_alloc&) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP playback history allocation failed");
    }
}

/* Номер блока с исходной меткой времени: 0 — текущий, 1 — предыдущий. -1 — прогрев, -2 — ошибка. */
JNIEXPORT jint JNICALL Java_com_utun_chat_data_AndroidMicDsp_nativeCapture(
    JNIEnv* env, jobject, jlong handle, jint route, jlong first, jshortArray pcm, jshortArray out,
    jint testMask, jintArray monitor) {
    auto* input = reinterpret_cast<Input*>(handle);
    if (!input || first <= 0 || !pcm || !out || env->GetArrayLength(pcm) != int(input->frames * input->channels) ||
        env->GetArrayLength(out) != int(input->frames * input->channels)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP invalid capture handle/size/timestamp"); return -2;
    }
    const auto flags = (testMask >= 0 ? unsigned(testMask) : config.load(std::memory_order_relaxed)) & MicPreset;
    const auto period = frameUs(input->frames);
    const bool discontinuity = input->last && (input->route != route || std::abs(first - input->last - period) > 8000);
    if (discontinuity) {
        DEBUG_INFO(DEBUG_CATEGORY_AEC, "android mic DSP discontinuity output=%d->%d capture_delta_us=%lld",
                   input->route, route, (long long)(first - input->last));
        const bool shortGap = input->route == route && first > input->last &&
                              first - input->last - period <= MicProcessor::referenceHoldBlocks * period;
        if (!input->dsp.reset(shortGap)) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP reset failed route=%d", route); return -2; }
    }
    // Timestamp ADC квантуется/дрожит, но последовательность PCM непрерывна.
    // Подстройка касается только выборки референса, исходные PTS не меняются.
    if (!input->last || discontinuity) input->captureClock = first;
    else {
        const auto predicted = input->captureClock + period;
        input->captureClock = predicted + std::clamp<int64_t>((first - predicted) / 16, -100, 100);
    }
    input->last = first; input->route = route;
    std::array<int16_t, InputFrames * 2> raw{}, filtered{};
    env->GetShortArrayRegion(pcm, 0, input->frames * input->channels, raw.data());
    if (env->ExceptionCheck()) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP PCM access failed"); return -2; }
    int age = 1;
    MicMetrics metrics{};
    const bool probe = probeEnabled.load(std::memory_order_relaxed);
    const bool debug = debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_AEC);
    for (unsigned block = 0; block < input->frames / MumbleFrame; ++block) {
        std::array<int16_t, StereoBlock> stereo{};
        const auto t = input->captureClock + frameUs(block * MumbleFrame);
        int missingTail = 0;
        const bool ref = flags & (Echo | Spikes) ? reference(route, t, stereo, missingTail) : false;
        if (monitor) {
            const jint present[] = {ref, missingTail};
            env->SetIntArrayRegion(monitor, 0, 2, present);
        }
        if (ref != input->hadReference) {
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "android mic DSP route=%d ref=%s", route, ref ? "playback" : "none");
            input->hadReference = ref;
        }
        if (ref) ++input->pairs; else ++input->gaps;
        const auto* referencePcm = ref ? stereo.data() : nullptr;
        auto* stats = (debug || probe) ? &metrics : nullptr;
        bool produced;
        if (input->frames == MumbleFrame) {
            const auto back = input->dsp.pushAdaptive(raw.data(), referencePcm, flags, filtered.data(), stats);
            produced = back.has_value();
            age = produced ? int(*back) : -1;
        } else {
            const auto offset = block * MumbleFrame * input->channels;
            produced = input->dsp.push(raw.data() + offset, referencePcm, flags, filtered.data() + offset, stats);
            if (!produced) age = -1;
        }
        if (produced && probe) {
            probeCapture.fetch_add(1, std::memory_order_relaxed);
            if (ref) probePairs.fetch_add(1, std::memory_order_relaxed);
            if (metrics.alignment.locked) probeLocks.fetch_add(1, std::memory_order_relaxed);
            const auto corr = uint64_t(std::lround(10000.f * metrics.alignment.correlation));
            auto peak = probePeakCorrelation.load(std::memory_order_relaxed);
            while (corr > peak && !probePeakCorrelation.compare_exchange_weak(peak, corr, std::memory_order_relaxed)) {}
        }
        if (produced && debug) {
            input->used += MumbleFrame * input->channels;
            for (unsigned i = 0; i < metrics.energy.size(); ++i) input->energy[i] += metrics.energy[i];
            for (unsigned i = 0; i < HihatBands; ++i) input->bands[i] = std::max(input->bands[i], metrics.cutDb[i]);
        }
    }
    if (!input->report || first - input->report >= 1000000) {
        DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "android mic DSP route=%d pairs=%lld no_ref=%lld locked=%d lag_samples=%.1f corr=%.3f flags=%u",
                    route, (long long)input->pairs, (long long)input->gaps, metrics.alignment.locked, metrics.alignment.lagSamples,
                    metrics.alignment.correlation, flags);
        if (debug && input->used) {
            auto db = [&](unsigned i) { return 10 * std::log10(std::max(input->energy[i] / input->used, 1e-12)); };
            const auto& b = input->bands;
            DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "android mic DSP route=%d pcm_dbfs=%.1f/%.1f/%.1f/%.1f ref_lr=%.1f/%.1f "
                        "fft_cut_db=%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f",
                        route, db(0), db(1), db(2), db(3), db(4), db(5), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
        input->report = first; input->pairs = input->gaps = input->used = 0;
        input->energy = {}; input->bands = {};
    }
    if (age < 0) return age;
    env->SetShortArrayRegion(out, 0, input->frames * input->channels, filtered.data());
    if (env->ExceptionCheck()) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "android mic DSP PCM write failed"); return -2; }
    return age;
}

} // extern "C"

namespace {
struct Preview {
    audio_compressor* ac = audio_compressor_create();
    speex_ns* ns = nullptr;
    // Только пики. До 500 мс упреждения записи при длительности блока 20 мс.
    std::array<float, 26> peaks{};
    unsigned head = 0, pending = 0;
    bool message = false;

    ~Preview() {
        speex_ns_destroy(ns);
        audio_compressor_destroy(ac);
    }

    int record(int16_t* pcm, float levels[4]) {
        if (pending >= peaks.size() || speex_ns_process_frame(ns, pcm, 960) || audio_compressor_push(ac, pcm, 960)) return -1;
        audio_compressor_measure(nullptr, pcm, pcm, 960, levels);
        peaks[(head + pending) % peaks.size()] = levels[0];
        ++pending;
        const auto count = audio_compressor_output_size(ac);
        if (!count) return 0;
        if (count != 960) return -1;
        const auto* out = audio_compressor_output(ac);
        audio_compressor_measure(ac, out, out, count, levels);
        levels[0] = peaks[head];
        head = (head + 1) % peaks.size();
        --pending;
        audio_compressor_clear_output(ac);
        return 1;
    }
};
}

extern "C" JNIEXPORT jlong JNICALL Java_com_utun_chat_data_CompressorMonitor_nativeCreate(
    JNIEnv*, jobject, jint gain, jint rise, jint back, jint ahead, jboolean enabled, jint noise, jint mask) {
    auto* p = new (std::nothrow) Preview;
    if (!p || !p->ac) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Cannot allocate local compressor");
        delete p;
        return 0;
    }
    p->message = ahead > 0;
    int rc;
    if (p->message) {
        audio_compressor_config_t config{};
        config.sample_rate = 48000;
        config.channels = 1;
        config.block_duration_ms = 20;
        config.lookback_ms = back;
        config.lookahead_ms = ahead;
        config.max_gain_db = gain;
        config.rise_rate_per_sec = rise;
        config.use_shared_settings = 1;
        rc = audio_compressor_configure(p->ac, &config);
        audio_compressor_set_enabled(p->ac, enabled);
        if (noise) p->ns = speex_ns_create(1, noise);
    } else {
        rc = audio_compressor_configure_live(p->ac, 48000, 1, 1, gain, rise, 960, 0);
    }
    // Первый блок лениво создаёт VAD. До запуска микрофона не выдаём ни PCM, ни показания.
    if (!rc) {
        int16_t silence[960]{};
        if (p->message) {
            rc = audio_compressor_push(p->ac, silence, 960);
            if (!rc) rc = audio_compressor_flush(p->ac);
        } else {
            rc = audio_compressor_preview(p->ac, mask & 32, mask & 8, mask & 16, gain, rise);
            if (!rc) rc = audio_compressor_process_frame(p->ac, silence, silence, 960);
        }
        audio_compressor_reset(p->ac);
    }
    if (rc || (noise && !p->ns)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Cannot create local compressor gain=%d rise=%d ahead=%d noise=%d", gain, rise, ahead, noise);
        delete p;
        return 0;
    }
    return reinterpret_cast<jlong>(p);
}

extern "C" JNIEXPORT jint JNICALL Java_com_utun_chat_data_CompressorMonitor_nativeProcess(
    JNIEnv* env, jobject, jlong handle, jshortArray frame, jint gain, jint rise, jint mask, jfloatArray meter) {
    auto* p = reinterpret_cast<Preview*>(handle);
    if (!p || !frame || !meter || env->GetArrayLength(frame) != 960 || env->GetArrayLength(meter) != 4) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Invalid compressor monitor buffers");
        return -1;
    }
    int16_t input[960], output[960];
    float levels[4];
    env->GetShortArrayRegion(frame, 0, 960, input);
    if (env->ExceptionCheck()) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Cannot read compressor monitor PCM");
        return -1;
    }
    if (p->message) {
        const auto status = p->record(input, levels);
        if (status < 0) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Voice monitor failed pending=%u", p->pending);
        if (status <= 0) return status;
    } else {
        if (audio_compressor_preview(p->ac, mask & 32, mask & 8, mask & 16, gain, rise) ||
            audio_compressor_process_frame(p->ac, input, output, 960)) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Compressor monitor failed gain=%d rise=%d mask=%d", gain, rise, mask);
            return -1;
        }
        audio_compressor_measure(p->ac, input, output, 960, levels);
    }
    env->SetFloatArrayRegion(meter, 0, 4, levels);
    return 1;
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_CompressorMonitor_nativeClose(JNIEnv*, jobject, jlong handle) {
    delete reinterpret_cast<Preview*>(handle);
}
