#include "compressor_monitor.h"
#include "audio_compressor.h"
#include "debug_config.h"
#include "speex_ns.h"
#include "stream/stream_media.h"
#include <algorithm>
#include <cmath>
#include <memory>

CompressorMonitor::Range CompressorMonitor::levelRange(const Point* first, const Point* cursor, double Point::*member) {
    Range levels{cursor->*member, cursor->*member};
    constexpr int windowPoints = levelWindowMs / 10; // По одной точке на 10 мс PCM.
    for (int i = 1; i < windowPoints && cursor > first && !cursor->gap; ++i) {
        --cursor;
        levels.low = std::min(levels.low, cursor->*member);
        levels.high = std::max(levels.high, cursor->*member);
    }
    return levels;
}

CompressorMonitor::CompressorMonitor(Profile profile, Settings settings) : profile(profile), settings(settings) {
    try { worker = std::thread([this] { run(); }); }
    catch (const std::system_error& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor monitor: worker start failed: %s", e.what());
        error = true;
    }
}

CompressorMonitor::~CompressorMonitor() {
    stop = true;
    wake();
    if (worker.joinable()) worker.join();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "compressor monitor: stopped profile=%d dropped_blocks=%u", int(profile), dropped.load());
}

void CompressorMonitor::configure(Settings next) {
    std::lock_guard lock(settingsMutex);
    settings = next;
}

void CompressorMonitor::submit(const int16_t* pcm, unsigned frames, int channels, bool gap) {
    if (gap || !pcm || channels != pending.channels) {
        used = 0;
        pending.gap = true;
        pending.channels = channels;
    }
    if (!pcm || channels < 1 || channels > 2) return;
    while (frames) {
        const auto n = std::min(frames, framesPerBlock - used);
        std::copy_n(pcm, n * channels, pending.pcm.data() + used * channels);
        frames -= n;
        pcm += n * channels;
        used += n;
        if (used != framesPerBlock) continue;
        used = 0;
        pending.gap = !input.push(pending);
        if (pending.gap) ++dropped;
        else wake();
    }
}

static double peakDb(const int16_t* pcm, unsigned samples) {
    int peak = 0;
    for (unsigned i = 0; i < samples; ++i) peak = std::max(peak, std::abs(int(pcm[i])));
    return peak ? 20 * std::log10(peak / 32768.) : -96.;
}

void CompressorMonitor::run() {
    std::unique_ptr<audio_compressor, decltype(&audio_compressor_destroy)> ac(audio_compressor_create(), audio_compressor_destroy);
    std::unique_ptr<speex_ns, decltype(&speex_ns_destroy)> ns(nullptr, speex_ns_destroy);
    const bool voice = profile == Profile::Voice;
    const unsigned quantum = profile == Profile::Broadcast ? STREAM_MEDIA_LC3PLUS_SAMPLES : framesPerBlock;
    std::array<std::array<double,2>, 26> peaks{}; // До 500 мс упреждения записи плюс новый блок.
    unsigned sequence = 0, losses = 0, channels = 0;
    Settings current;
    bool gap = true;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "compressor monitor: started profile=%d quantum=%u", int(profile), quantum);
    while (!stop) {
        const unsigned version = events.load();
        Block block;
        if (!input.pop(block)) {
            if (!stop) events.wait(version);
            continue;
        }
        Settings next;
        {
            std::lock_guard lock(settingsMutex);
            next = settings;
        }
        const unsigned count = profile == Profile::Broadcast ? block.channels : 1;
        if (count == 1 && block.channels == 2) {
            for (unsigned i = 0; i < framesPerBlock; ++i)
                block.pcm[i] = int16_t((int(block.pcm[2*i]) + block.pcm[2*i+1]) / 2);
        }
        if (block.gap || channels != count || (voice && next != current)) {
            channels = count;
            current = next;
            sequence = 0;
            gap = true;
            if (voice) {
                ns.reset(next.noise ? speex_ns_create(1, next.noise) : nullptr);
                audio_compressor_config_t config{};
                config.sample_rate = 48000; config.channels = 1; config.use_shared_settings = 1;
                config.lookback_ms = next.history; config.lookahead_ms = next.ahead;
                config.max_gain_db = next.gain; config.rise_rate_per_sec = next.rise;
                if ((next.noise && !ns) || audio_compressor_configure(ac.get(), &config)) break;
                audio_compressor_set_enabled(ac.get(), next.enabled);
            } else if (audio_compressor_configure_live(ac.get(), 48000, channels, next.enabled, next.gain, next.rise, quantum, 0)) break;
        }
        auto* pcm = block.pcm.data();
        if (ns && speex_ns_process_frame(ns.get(), pcm, framesPerBlock)) break;
        const unsigned half = framesPerBlock / 2 * channels;
        peaks[sequence % peaks.size()] = {peakDb(pcm,half), peakDb(pcm+half,half)};
        ++sequence;
        const int16_t* output = pcm;
        if (voice) {
            audio_compressor_clear_output(ac.get());
            if (audio_compressor_push(ac.get(), pcm, framesPerBlock)) break;
            if (!audio_compressor_output_size(ac.get())) continue;
            output = audio_compressor_output(ac.get());
        }
        // Сопоставляем пики того же PCM даже при упреждении. В эфире компрессор
        // обновляет усиление каждые 60 кадров, а одна точка графика покрывает 480.
        const unsigned ahead = voice && next.enabled ? next.ahead / 20 : 0;
        const auto& original = peaks[(sequence - 1 - ahead) % peaks.size()];
        bool failed = false;
        for (unsigned i = 0; i < 2; ++i) {
            if (!voice) {
                const auto n = quantum * channels;
                for (unsigned pos = i * half; pos < (i+1) * half; pos += n) {
                    if (audio_compressor_process_frame(ac.get(), pcm+pos, pcm+pos, n)) { failed = true; break; }
                }
                if (failed) break;
            }
            gap = !levels.push({original[i], peakDb(output + i*half, half), audio_compressor_gain_db(ac.get()), gap});
            if (gap && (++losses == 1 || losses % 100 == 0))
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "compressor monitor: GUI fell behind, dropped_points=%u", losses);
        }
        if (failed) break;
    }
    if (!stop) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor monitor: processing failed profile=%d", int(profile));
        error = true;
    }
}
