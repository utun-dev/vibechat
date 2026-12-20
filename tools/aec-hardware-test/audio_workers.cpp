#include "audio_workers.h"
#include "debug_config.h"
#include "echo_probe.h"

#include <QFile>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <cstring>

using namespace std::chrono_literals;

#include <QFile>

namespace aec_test {

Mp3Player::~Mp3Player() { stop(); }

QString Mp3Player::start(const QString& path, bool repeat, uint64_t startFrame, uint64_t playFrames) {
    stop();
    auto config = ma_decoder_config_init(ma_format_s16, 2, Rate);
    config.encodingFormat = ma_encoding_format_mp3;
#ifdef _WIN32
    const auto rc = ma_decoder_init_file_w(path.toStdWString().c_str(), &config, &m_decoder);
#else
    const auto rc = ma_decoder_init_file(QFile::encodeName(path).constData(), &config, &m_decoder);
#endif
    if (rc != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 open path=%s result=%d", qUtf8Printable(path), rc);
        return QStringLiteral("Не удалось открыть MP3 · %1").arg(QString::fromUtf8(ma_result_description(rc)));
    }
    m_open = true;
    ma_uint32 channels = 0, rate = 0;
    const auto format = ma_data_source_get_data_format(m_decoder.pBackend, nullptr, &channels, &rate, nullptr, 0);
    if (format != MA_SUCCESS || channels != 2) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: stereo MP3 required channels=%u format_result=%d", channels, format);
        stop();
        return QStringLiteral("Выберите стереофайл MP3.");
    }
    if (startFrame) {
        const auto seek = ma_decoder_seek_to_pcm_frame(&m_decoder, startFrame);
        if (seek != MA_SUCCESS) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 seek start_frame=%llu result=%d", (unsigned long long)startFrame, seek);
            stop();
            return QStringLiteral("Не удалось перейти к заданной позиции MP3.");
        }
    }
    m_pcm.reset(); m_readBlock.frames = m_readAt = 0;
    m_end = m_playedEnd = false; m_error = MA_SUCCESS; m_starved = 0;
    m_running = true;
    try { m_thread = std::thread(&Mp3Player::decode, this, repeat, playFrames); }
    catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 worker start failed: %s", e.what());
        stop();
        return QStringLiteral("Не удалось запустить декодер MP3.");
    }
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 opened path=%s native_rate=%u stereo repeat=%d start_frame=%llu limit_frames=%llu",
               qUtf8Printable(path), rate, repeat, (unsigned long long)startFrame, (unsigned long long)playFrames);
    return {};
}

void Mp3Player::stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_open) {
        ma_decoder_uninit(&m_decoder);
        m_open = false;
    }
}

void Mp3Player::decode(bool repeat, uint64_t playFrames) {
    bool madeProgress = false;
    uint64_t decoded = 0;
    while (m_running) {
        if (playFrames && decoded == playFrames) break;
        if (m_pcm.size() >= 60) { std::this_thread::sleep_for(2ms); continue; }
        AudioChunk block;
        ma_uint64 frames = 0;
        const auto request = playFrames ? std::min<uint64_t>(ChunkFrames, playFrames - decoded) : ChunkFrames;
        auto rc = ma_decoder_read_pcm_frames(&m_decoder, block.pcm.data(), request, &frames);
        if (frames) {
            madeProgress = true;
            decoded += frames;
            block.frames = unsigned(frames);
            if (!m_pcm.push(block)) { m_error = MA_BUSY; break; }
        }
        if (rc == MA_SUCCESS && frames) continue;
        if ((rc == MA_AT_END || rc == MA_SUCCESS) && madeProgress) {
            if (!repeat) break;
            rc = ma_decoder_seek_to_pcm_frame(&m_decoder, 0);
            if (rc == MA_SUCCESS) { madeProgress = false; continue; }
        }
        m_error = rc == MA_SUCCESS || rc == MA_AT_END ? MA_INVALID_FILE : rc;
        break;
    }
    m_end = true;
    if (m_error != MA_SUCCESS)
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 decode result=%d", m_error.load());
    else if (m_running) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "aec-test: MP3 decode finished decoded_frames=%llu frame_limit=%llu",
                                  (unsigned long long)decoded, (unsigned long long)playFrames);
}

void Mp3Player::fill(int16_t* stereo, unsigned frames) noexcept {
    unsigned done = 0;
    const int volume = m_volume.load(std::memory_order_relaxed);
    while (done < frames) {
        if (m_readAt == m_readBlock.frames) {
            if (!m_pcm.pop(m_readBlock)) break;
            m_readAt = 0;
        }
        const unsigned n = std::min(frames - done, m_readBlock.frames - m_readAt);
        for (unsigned i = 0; i < 2 * n; ++i) stereo[2 * done + i] = int16_t(m_readBlock.pcm[2 * m_readAt + i] * volume / 100);
        m_readAt += n; done += n;
    }
    if (done == frames) return;
    std::fill_n(stereo + 2 * done, 2 * (frames - done), 0);
    if (m_end && !m_pcm.readable()) m_playedEnd = true;
    else m_starved.fetch_add(frames - done, std::memory_order_relaxed);
}

MicWorker::~MicWorker() { stop(); }

QString MicWorker::start(rtla::TxSender& sender, int offsetUs, bool bypassAec, bool residualEcho,
                         AecProfile profile, bool agc, const HihatConfig& hihat, const QString& localModel) {
    stop();
    m_capture.reset(); m_render.reset(); m_events.reset(); m_spectrum.reset();
    if (hihat.armed && (profile == AecProfile::legacy || !hihat.valid())) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "hihat: invalid configuration profile=%s fft=%d start_hz=%d delay_ms=%d max_db=%d",
                    profileName(profile), hihat.fft, hihat.startHz, hihat.delayMs, hihat.maxDb);
        return QStringLiteral("Неверные параметры эксперимента ВЧ или выбран режим legacy.");
    }
    m_hihatEnabled = hihat.enabled;
    m_profile = profile;
    m_capturePosition = m_renderPosition = 0;
    m_captureDrops = m_renderDrops = 0;
    { const std::lock_guard lock(m_statsMutex); m_stats = {}; }
    m_offsetUs = offsetUs;
    m_bypassAec = bypassAec;
    try {
        if (profile == AecProfile::legacy) m_aec = std::make_unique<TimedAec>(residualEcho);
        else if (profile == AecProfile::webrtc) m_webrtc = std::make_unique<WebRtcEcho>(agc);
        else if (profile == AecProfile::localvqe) m_localvqe = std::make_unique<LocalVqeEcho>(QFile::encodeName(localModel).constData());
        else m_mumble = std::make_unique<MumbleEcho>(profile, agc);
        if (hihat.armed) {
            m_hihat = std::make_unique<HihatFilter>(hihat);
            if (!m_hihat->valid()) {
                DEBUG_ERROR(DEBUG_CATEGORY_AEC, "hihat: FFT initialization failed n=%d", hihat.fft);
                stop();
                return QStringLiteral("Не удалось инициализировать FFT эксперимента ВЧ.");
            }
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "hihat: ready fft=%d hop=%u start_hz=%d delay_mode=%s manual_ms=%d max_db=%d margin_ms=%d enabled=%d",
                       hihat.fft, m_hihat->latencyFrames(), hihat.startHz, hihat.autoDelay ? "auto" : "manual", hihat.delayMs, hihat.maxDb, hihat.marginMs, hihat.enabled);
        }
        if ((m_aec && m_aec->valid()) || (m_mumble && m_mumble->valid()) || (m_webrtc && m_webrtc->valid())
            || (m_localvqe && m_localvqe->valid())) {
            m_running = true;
            m_thread = std::thread(m_aec ? &MicWorker::process : &MicWorker::processPaired, this, std::ref(sender));
            return {};
        }
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "aec-test: DSP worker start failed: %s", e.what());
    }
    stop();
    return QStringLiteral("Не удалось запустить обработку AEC.");
}

void MicWorker::stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    m_aec.reset(); m_mumble.reset(); m_webrtc.reset(); m_localvqe.reset(); m_hihat.reset();
}

AudioStats MicWorker::stats() const {
    const std::lock_guard lock(m_statsMutex);
    return m_stats;
}

void MicWorker::capture(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap, bool missing, bool backendTime) noexcept {
    enqueue(false, pcm, frames, firstUs, route, gap, missing || !pcm, backendTime);
}

void MicWorker::render(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap, bool backendTime) noexcept {
    enqueue(true, pcm, frames, firstUs, route, gap, false, backendTime);
}

void MicWorker::enqueue(bool render, const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap,
                        bool missing, bool backendTime) noexcept {
    auto& position = render ? m_renderPosition : m_capturePosition;
    auto& queue = render ? m_render : m_capture;
    auto& drops = render ? m_renderDrops : m_captureDrops;
    const unsigned channels = render ? 2 : 1;
    for (unsigned offset = 0; offset < frames;) {
        AudioChunk block;
        block.position = position; block.frames = std::min(ChunkFrames, frames - offset);
        block.firstUs = firstUs + frameUs(offset); block.route = route;
        block.gap = gap && !offset; block.missing = missing; block.backendTime = backendTime;
        if (!missing) std::copy_n(pcm + channels * offset, channels * block.frames, block.pcm.data());
        const bool queued = m_profile == AecProfile::legacy ? queue.push(block) : m_events.push({block, render});
        if (!queued) drops.fetch_add(block.frames, std::memory_order_relaxed);
        offset += block.frames; position += block.frames;
    }
}

static double dbfs(double power, unsigned frames) {
    return frames ? 10 * std::log10(std::max(power / frames, 1e-12)) : -120;
}

struct LevelMeter {
    double power = 0;
    unsigned samples = 0, peak = 0, clips = 0;
    void add(int sample) {
        const unsigned amplitude = unsigned(std::abs(sample));
        const double normalized = sample / 32768.;
        power += normalized * normalized;
        peak = std::max(peak, amplitude);
        clips += amplitude >= 32767; ++samples;
    }
    double rmsDb() const { return dbfs(power, samples); }
    double peakDb() const { return 20 * std::log10(std::max(peak / 32768., 1e-6)); }
};

void MicWorker::process(rtla::TxSender& sender) {
    AudioStats view;
    AudioChunk captureBlock, renderBlock;
    VoiceCaptureClock clock;
    std::array<int16_t, Frame> raw{}, clean{}, previousRaw{};
    std::array<int16_t, Frame * 2> reference{};
    std::array<float, Frame> send{};
    LevelMeter rawInput, microphone, linear, processed, txSignal, speakerLeft, speakerRight, refLeft, refRight;
    EchoProbe echo;
    const char* referenceReason = "awaiting_capture";
    unsigned filled = 0, consumed = 0, measuredSamples = 0, latencyCount = 0;
    uint64_t expected = 0, route = 0, previousLosses = 0;
    int64_t expectedUs = 0, blockUs = 0, firstUs = 0, deadline = 0, reportAt = nowUs(), logAt = reportAt;
    double rawPower = 0, cleanPower = 0, latencySum = 0, latencyMax = 0;
    int offset = m_offsetUs.load();
    int lastBypass = -1;
    bool blockMissing = false, frameMissing = false;
    const bool residual = m_aec->usesResidual();
    bool previousMic = false, previousPrepared = false;
    while (m_running) {
        const int64_t now = nowUs();
        for (unsigned n = 0; n < 128 && m_render.pop(renderBlock); ++n) {
            view.renderBackendTime = renderBlock.backendTime;
            for (unsigned i = 0; i < renderBlock.frames; ++i) {
                speakerLeft.add(renderBlock.pcm[2 * i]); speakerRight.add(renderBlock.pcm[2 * i + 1]);
            }
            if (m_aec->render(renderBlock)) { ++view.referenceGaps; echo.reset(); previousPrepared = false; }
        }
        const int requestedOffset = m_offsetUs.load(std::memory_order_relaxed);
        if (requestedOffset != offset) {
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "aec-test: reference offset changed old_us=%d new_us=%d", offset, requestedOffset);
            offset = requestedOffset;
            m_aec->resetFilter(); echo.reset(); previousPrepared = false;
        }
        if (filled < Frame && consumed == captureBlock.frames && m_capture.pop(captureBlock)) {
            consumed = 0;
            view.captureBackendTime = captureBlock.backendTime;
            if (captureBlock.gap || captureBlock.position != expected || (expectedUs && captureBlock.route != route)
                || (expectedUs && std::abs(captureBlock.firstUs - expectedUs) > 20000)) {
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "aec-test: capture discontinuity expected=%llu actual=%llu clock_jump_us=%lld gap=%d",
                            (unsigned long long)expected, (unsigned long long)captureBlock.position,
                            expectedUs ? (long long)(captureBlock.firstUs - expectedUs) : 0LL, captureBlock.gap);
                ++view.captureGaps;
                filled = 0; clock.reset(); m_aec->resetFilter(); previousMic = previousPrepared = false;
                // Не передавать сырой звук даже в первом кадре после разрыва.
                frameMissing = true;
            }
            expected = captureBlock.position + captureBlock.frames;
            expectedUs = captureBlock.firstUs + frameUs(captureBlock.frames);
            route = captureBlock.route;
            blockUs = clock.map(captureBlock.position, captureBlock.firstUs);
            blockMissing = captureBlock.missing;
        }
        if (filled < Frame && consumed < captureBlock.frames) {
            if (!filled) firstUs = blockUs + frameUs(consumed);
            const auto n = std::min(Frame - filled, captureBlock.frames - consumed);
            if (blockMissing) frameMissing = true;
            std::copy_n(captureBlock.pcm.data() + consumed, n, raw.data() + filled);
            consumed += n; filled += n;
            if (filled == Frame) deadline = now + 20000;
        }
        bool progress = false;
        if (filled == Frame) {
            auto result = EchoResult::referenceMissing;
            if (frameMissing) { clean.fill(0); m_aec->resetFilter(); }
            else result = m_aec->process(raw.data(), firstUs, offset, now < deadline, clean.data(), reference.data());
            referenceReason = frameMissing ? "capture_gap" : m_aec->referenceStatus().reason;
            if (result != EchoResult::waiting) {
                const bool bypass = m_bypassAec.load(std::memory_order_relaxed);
                if (bypass != lastBypass) {
                    DEBUG_INFO(DEBUG_CATEGORY_AEC, "aec-test: RTLA mic=%s (AEC adaptation remains active)", bypass ? "raw" : "clean");
                    lastBypass = bypass;
                }
                if (!frameMissing) for (int16_t sample : raw) rawInput.add(sample);
                bool prepared = result == EchoResult::clean;
                if (prepared) {
                    echo.append(raw.data(), clean.data(), reference.data());
                    for (unsigned i = 0; i < Frame; ++i) {
                        linear.add(clean[i]);
                        refLeft.add(reference[2 * i]); refRight.add(reference[2 * i + 1]);
                    }
                    if (residual && m_aec->applyResidual(clean.data())) { prepared = false; referenceReason = "residual_failed"; }
                } else {
                    echo.reset();
                    if (!frameMissing) ++view.missedRefBlocks;
                }
                const auto& rawForOutput = residual ? previousRaw : raw; // Спектральный overlap-add добавляет один кадр задержки.
                const bool validRaw = !frameMissing && (!residual || previousMic);
                view.aligned = prepared && (!residual || previousPrepared);
                if (view.aligned) {
                    ++view.cleanBlocks; measuredSamples += Frame;
                    for (unsigned i = 0; i < Frame; ++i) {
                        const double in = rawForOutput[i] / 32768., out = clean[i] / 32768.;
                        rawPower += in * in; cleanPower += out * out;
                        microphone.add(rawForOutput[i]); processed.add(clean[i]);
                    }
                } else clean.fill(0);
                const bool sendRaw = bypass && validRaw;
                if (sendRaw) ++view.bypassBlocks;
                else if (!view.aligned) ++view.silentBlocks;
                const auto& pcm = sendRaw ? rawForOutput : clean;
                std::transform(pcm.begin(), pcm.end(), send.begin(), [](int16_t sample) { return sample / 32768.f; });
                if (sender.submit(send.data(), Frame) == rtla::TxSubmit::queued) {
                    for (int16_t sample : pcm) txSignal.add(sample);
                    const double age = std::max<int64_t>(0, nowUs() - firstUs + (residual ? frameUs(Frame) : 0)) / 1000.;
                    latencySum += age; latencyMax = std::max(latencyMax, age); ++latencyCount;
                } else ++view.txMissed;
                if (residual) { previousRaw = raw; previousMic = !frameMissing; previousPrepared = prepared; }
                filled = 0; frameMissing = false; progress = true;
            }
        }
        if (now - reportAt >= 250000) {
            view.rawDb = dbfs(rawPower, measuredSamples); view.cleanDb = dbfs(cleanPower, measuredSamples);
            view.txMeanMs = latencyCount ? latencySum / latencyCount : 0; view.txMaxMs = latencyMax;
            view.captureDrops = m_captureDrops.load(std::memory_order_relaxed);
            view.referenceDrops = m_renderDrops.load(std::memory_order_relaxed);
            { const std::lock_guard lock(m_statsMutex); m_stats = view; }
            if (now - logAt >= 1000000) {
                const auto losses = view.captureDrops + view.referenceDrops + view.captureGaps + view.referenceGaps + view.missedRefBlocks + view.txMissed;
                const auto level = losses != previousLosses ? DEBUG_LEVEL_WARN : DEBUG_LEVEL_DEBUG;
                if (debug_should_output(level, DEBUG_CATEGORY_AEC)) debug_output(level, DEBUG_CATEGORY_AEC, __func__, __FILE__, __LINE__,
                             "aec-test: raw_dbfs=%.1f clean_dbfs=%.1f delta_db=%.1f linear_dbfs=%.1f raw_clips=%u aligned=%d residual=%d "
                             "clean=%llu bypass=%llu silent=%llu no_ref=%llu capture_drop=%llu render_drop=%llu "
                             "capture_gaps=%llu render_gaps=%llu tx_missed=%llu tx_age_ms=%.2f/%.2f",
                             microphone.rmsDb(), processed.rmsDb(), microphone.rmsDb() - processed.rmsDb(), linear.rmsDb(), microphone.clips,
                             view.aligned, residual, (unsigned long long)view.cleanBlocks, (unsigned long long)view.bypassBlocks,
                             (unsigned long long)view.silentBlocks, (unsigned long long)view.missedRefBlocks,
                             (unsigned long long)view.captureDrops, (unsigned long long)view.referenceDrops, (unsigned long long)view.captureGaps,
                             (unsigned long long)view.referenceGaps, (unsigned long long)view.txMissed, view.txMeanMs, view.txMaxMs);
                const auto& ref = m_aec->referenceStatus();
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "aec-test: output rtla_dbfs=%.1f rtla_peak_dbfs=%.1f rtla_clips=%u rtla_samples=%u mode=%s "
                            "speaker_l_r_dbfs=%.1f/%.1f speaker_l_r_peak_dbfs=%.1f/%.1f reference_l_r_dbfs=%.1f/%.1f "
                            "reference_state=%s reference_offset_ms=%.1f reference_window_us=%lld..%lld wanted_us=%lld clocks=%s/%s",
                            txSignal.rmsDb(), txSignal.peakDb(), txSignal.clips, txSignal.samples, lastBypass == 1 ? "raw" : "aec",
                            speakerLeft.rmsDb(), speakerRight.rmsDb(), speakerLeft.peakDb(), speakerRight.peakDb(), refLeft.rmsDb(), refRight.rmsDb(),
                            referenceReason, offset / 1000., (long long)ref.fromUs, (long long)ref.toUs, (long long)ref.wantedUs,
                            view.captureBackendTime ? "backend" : "estimated", view.renderBackendTime ? "backend" : "estimated");
                if (const auto match = echo.measure()) {
                    DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "aec-test: acoustic correlation mic_input_dbfs=%.1f delay_ms=%.1f channel=%c "
                                "raw_corr=%.3f linear_corr=%.3f linear_echo_delta_db=%.1f",
                                rawInput.rmsDb(), match->delayMs, match->channel ? 'R' : 'L', match->rawCorrelation, match->cleanCorrelation,
                                match->correlatedAttenuationDb);
                } else DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "aec-test: acoustic correlation weak or insufficient history mic_input_dbfs=%.1f", rawInput.rmsDb());
                rawInput = microphone = linear = processed = txSignal = speakerLeft = speakerRight = refLeft = refRight = {};
                previousLosses = losses; logAt = now;
            }
            reportAt = now; measuredSamples = latencyCount = 0; rawPower = cleanPower = latencySum = latencyMax = 0;
        }
        if (!progress && (filled == Frame || (consumed == captureBlock.frames && !m_capture.readable())))
            std::this_thread::sleep_for(1ms);
    }
}

void MicWorker::processPaired(rtla::TxSender& sender) {
    const bool web = bool(m_webrtc), neural = bool(m_localvqe), speex = !web && !neural;
    const char* trace = neural ? "localvqe-aec" : web ? "webrtc-aec" : "mumble-aec";
    AudioStats view;
    MumbleResynchronizer sync;
    MumbleMicFrame mic, paired, matchedMic;
    using Stereo = std::array<int16_t, MumbleFrame * 2>;
    Stereo reference{}, matchedRef{}, nextRef{};
    const unsigned delay = neural ? LocalVqeEcho::captureDelayFrames() : web ? WebRtcEcho::captureDelayFrames() : MumbleFrame;
    const unsigned lagBlocks = (delay + MumbleFrame - 1) / MumbleFrame, cut = lagBlocks * MumbleFrame - delay;
    constexpr unsigned History = 7;
    static_assert(LocalVqeEcho::captureDelayFrames() <= History * MumbleFrame);
    struct Pair { MumbleMicFrame mic; Stereo ref; };
    std::array<Pair, History> history;
    unsigned historyNext = 0, historySize = 0;
    auto past = [&](unsigned lag) -> const Pair& { return history[(historyNext + History - lag) % History]; };
    auto splice = [&](const int16_t* a, const int16_t* b, int16_t* out, unsigned channels) {
        const auto first = (MumbleFrame - cut) * channels;
        std::copy_n(a + cut * channels, first, out);
        std::copy_n(b, cut * channels, out + first);
    };
    std::array<int16_t, MumbleFrame> linear{}, clean{}, silence{};
    std::array<float, MumbleFrame> send{};
    unsigned filled[2]{};
    uint64_t expected[2]{}, route[2]{}, micSkips = 0, refSkips = 0, resets = 0, losses = 0;
    bool seen[2]{}, missing = false, hihatPrimed = false;
    uint64_t plotDrops = 0;
    int64_t reportAt = nowUs(), logAt = reportAt;
    int lastBypass = -1, lastHihat = -1;
    unsigned latencyCount = 0, decisionCount = 0, speechSum = 0;
    double latencySum = 0, latencyMax = 0, pairDelaySum = 0, pairDelayMin = 0, pairDelayMax = 0;
    int64_t referenceUs = 0;
    LevelMeter raw, post, uiRaw, uiPost, mdf, tx, refL, refR;
    EchoProbe echo, outputEcho;
    Event item;
    auto submit = [&](int64_t firstUs) {
        if (sender.submit(send.data(), MumbleFrame) != rtla::TxSubmit::queued) { ++view.txMissed; return false; }
        for (float sample : send) tx.add(int(std::lround(sample * 32768.f)));
        if (firstUs) {
            const double age = std::max<int64_t>(0, nowUs() - firstUs) / 1000.;
            latencySum += age; latencyMax = std::max(latencyMax, age); ++latencyCount;
        }
        return true;
    };
    auto resetHihat = [&] {
        if (hihatPrimed) { m_hihat->reset(); hihatPrimed = false; }
    };
    auto resetEngine = [&] {
        historySize = 0;
        ++resets;
        if (neural) m_localvqe->reset();
        else if (web) m_webrtc->reset();
        else m_mumble->reset();
    };
    auto reset = [&] {
        sync.reset();
        filled[0] = filled[1] = 0;
        view.aligned = false;
        echo.reset(); outputEcho.reset(); resetHihat();
        resetEngine();
    };
    auto publish = [&] {
        view.rawDb = uiRaw.rmsDb(); view.cleanDb = uiPost.rmsDb();
        view.txMeanMs = latencyCount ? latencySum / latencyCount : 0; view.txMaxMs = latencyMax;
        view.captureDrops = m_captureDrops.load(std::memory_order_relaxed);
        view.referenceDrops = m_renderDrops.load(std::memory_order_relaxed);
        const std::lock_guard lock(m_statsMutex);
        m_stats = view;
    };

    while (m_running) {
        const bool progress = m_events.pop(item);
        if (progress) {
            const auto& chunk = item.chunk;
            const unsigned side = item.render ? 1 : 0;
            const unsigned channels = side + 1;
            const bool gap = chunk.gap || chunk.position != expected[side] || (seen[side] && route[side] != chunk.route);
            const bool newLoss = !side && chunk.missing && !missing;
            if (gap || newLoss) {
                ++(side ? view.referenceGaps : view.captureGaps);
                DEBUG_WARN(DEBUG_CATEGORY_AEC, "%s: discontinuity stream=%s expected=%llu position=%llu route=%016llx "
                           "previous_route=%016llx gap=%d missing=%d", trace, side ? "reference" : "mic",
                           (unsigned long long)expected[side], (unsigned long long)chunk.position, (unsigned long long)chunk.route,
                           (unsigned long long)route[side], chunk.gap, chunk.missing);
                reset();
            }
            seen[side] = true; route[side] = chunk.route; expected[side] = chunk.position + chunk.frames;
            (side ? view.renderBackendTime : view.captureBackendTime) = chunk.backendTime;
            if (!side) {
                if (missing && !chunk.missing) {
                    sync.reset(); filled[0] = filled[1] = 0; historySize = 0;
                }
                missing = chunk.missing;
            }
            for (unsigned offset = 0; (side || !missing) && offset < chunk.frames;) {
                if (!filled[side]) (side ? referenceUs : mic.firstUs) = chunk.firstUs + frameUs(offset);
                const auto n = std::min(MumbleFrame - filled[side], chunk.frames - offset);
                auto* destination = side ? reference.data() : mic.pcm.data();
                std::copy_n(chunk.pcm.data() + channels * offset, channels * n, destination + channels * filled[side]);
                offset += n; filled[side] += n;
                if (filled[side] != MumbleFrame) continue;
                filled[side] = 0;
                if (!side) {
                    if (sync.addMic(mic)) {
                        ++micSkips; echo.reset(); outputEcho.reset(); resetHihat();
                        if (!speex) resetEngine();
                    }
                    continue;
                }
                if (missing || !sync.takeMicForSpeaker(paired)) {
                    ++refSkips; ++view.missedRefBlocks; echo.reset(); outputEcho.reset();
                    // До первого mic не запускаем TX. Далее при потере пары держим сетевой такт тишиной.
                    if (seen[0]) { ++view.silentBlocks; send.fill(0); submit(0); }
                    resetHihat();
                    if (m_hihat) m_hihat->skipSpectra();
                    if (!speex && historySize) resetEngine();
                    view.aligned = false;
                    continue;
                }
                const bool valid = neural ? m_localvqe->process(paired, reference.data(), clean.data())
                    : web ? m_webrtc->process(paired, reference.data(), clean.data())
                          : m_mumble->process(paired, reference.data(), linear.data(), clean.data());
                // Компонуем dry PCM и референс на той же сетке, что и выход DSP.
                const bool micReady = historySize >= lagBlocks;
                if (micReady) {
                    const auto& left = past(lagBlocks);
                    const auto& laterMic = lagBlocks > 1 ? past(lagBlocks - 1).mic.pcm : paired.pcm;
                    const auto& laterRef = lagBlocks > 1 ? past(lagBlocks - 1).ref : reference;
                    splice(left.mic.pcm.data(), laterMic.data(), matchedMic.pcm.data(), 1);
                    splice(left.ref.data(), laterRef.data(), matchedRef.data(), 2);
                    if (m_hihat) {
                        const auto& following = lagBlocks > 2 ? past(lagBlocks - 2).ref : reference;
                        splice(laterRef.data(), following.data(), nextRef.data(), 2);
                    }
                    matchedMic.firstUs = left.mic.firstUs + frameUs(cut);
                }
                view.aligned = valid && micReady;
                const bool bypass = m_bypassAec.load(std::memory_order_relaxed);
                if (bypass != lastBypass) {
                    DEBUG_INFO(DEBUG_CATEGORY_AEC, "%s: RTLA mic=%s (AEC adaptation remains active)", trace, bypass ? "raw" : "clean");
                    lastBypass = bypass;
                }
                if (valid) {
                    if (speex) echo.append(paired.pcm.data(), linear.data(), reference.data(), MumbleFrame);
                    const double pairMs = (paired.firstUs - referenceUs) / 1000.;
                    if (!decisionCount) pairDelayMin = pairDelayMax = pairMs;
                    pairDelaySum += pairMs; pairDelayMin = std::min(pairDelayMin, pairMs); pairDelayMax = std::max(pairDelayMax, pairMs);
                    if (speex) speechSum += unsigned(m_mumble->speechPercent());
                    ++decisionCount;
                    for (unsigned i = 0; i < MumbleFrame; ++i) {
                        if (speex) mdf.add(linear[i]);
                        refL.add(reference[2 * i]); refR.add(reference[2 * i + 1]);
                    }
                }
                if (view.aligned) {
                    ++view.cleanBlocks;
                    outputEcho.append(matchedMic.pcm.data(), clean.data(), matchedRef.data(), MumbleFrame);
                    for (unsigned i = 0; i < MumbleFrame; ++i) {
                        raw.add(matchedMic.pcm[i]); post.add(clean[i]);
                        uiRaw.add(matchedMic.pcm[i]); uiPost.add(clean[i]);
                    }
                }
                const bool sendRaw = bypass && micReady;
                if (sendRaw) ++view.bypassBlocks;
                else if (!view.aligned) ++view.silentBlocks;
                const auto& pcm = sendRaw ? matchedMic.pcm : view.aligned ? clean : silence;
                const bool useHihat = m_hihat && view.aligned;
                if (useHihat) {
                    const bool enabled = m_hihatEnabled.load(std::memory_order_relaxed);
                    if (enabled != lastHihat) {
                        DEBUG_INFO(DEBUG_CATEGORY_AEC, "hihat: A/B attenuation=%s", enabled ? "on" : "off");
                        lastHihat = enabled;
                    }
                    send = m_hihat->process(matchedMic.pcm.data(), clean.data(), matchedRef.data(), enabled, sendRaw,
                                            nextRef.data());
                    const bool sent = submit(matchedMic.firstUs - frameUs(m_hihat->latencyFrames()));
                    if (sent) {
                        for (unsigned i = 0; i < MumbleFrame / m_hihat->latencyFrames(); ++i)
                            if (!m_spectrum.push(m_hihat->spectrum(send, i))) ++plotDrops;
                    } else m_hihat->skipSpectra();
                    hihatPrimed = true;
                } else {
                    resetHihat();
                    if (m_hihat) m_hihat->skipSpectra();
                    std::transform(pcm.begin(), pcm.end(), send.begin(), [](int16_t sample) { return sample / 32768.f; });
                    submit((sendRaw || view.aligned) ? matchedMic.firstUs : 0);
                }
                if (valid) {
                    history[historyNext] = {paired, reference};
                    historyNext = (historyNext + 1) % History;
                    historySize = std::min(historySize + 1, History);
                } else resetEngine();
            }
        }
        const auto now = nowUs();
        if (now - reportAt >= 250000) {
            publish();
            uiRaw = uiPost = {};
            reportAt = now;
        }
        if (now - logAt >= 1000000) {
            const auto totalLosses = view.captureDrops + view.referenceDrops + micSkips + refSkips + resets + view.txMissed;
            const auto level = totalLosses != losses ? DEBUG_LEVEL_WARN : DEBUG_LEVEL_DEBUG;
            char linearDb[32] = "n/a";
            if (speex) std::snprintf(linearDb, sizeof(linearDb), "%.1f", mdf.rmsDb());
            if (debug_should_output(level, DEBUG_CATEGORY_AEC)) debug_output(level, DEBUG_CATEGORY_AEC, __func__, __FILE__, __LINE__,
                "%s: raw_dbfs=%.1f linear_dbfs=%s clean_dbfs=%.1f delta_db=%.1f raw_clips=%u aligned=%d "
                "paired=%u clean=%llu bypass=%llu silent=%llu tx_missed=%llu mic_drop=%llu ref_drop=%llu mic_skip=%llu ref_skip=%llu "
                "mic_gaps=%llu ref_gaps=%llu resets=%llu fifo=%u pair_mic_minus_ref_ms=%.2f/%.2f/%.2f tx_age_ms=%.2f/%.2f",
                trace, raw.rmsDb(), linearDb, post.rmsDb(), raw.rmsDb() - post.rmsDb(), raw.clips, view.aligned,
                decisionCount, (unsigned long long)view.cleanBlocks, (unsigned long long)view.bypassBlocks, (unsigned long long)view.silentBlocks,
                (unsigned long long)view.txMissed, (unsigned long long)view.captureDrops, (unsigned long long)view.referenceDrops,
                (unsigned long long)micSkips, (unsigned long long)refSkips, (unsigned long long)view.captureGaps,
                (unsigned long long)view.referenceGaps, (unsigned long long)resets, sync.depth(),
                decisionCount ? pairDelaySum / decisionCount : 0., pairDelayMin, pairDelayMax, view.txMeanMs, view.txMaxMs);
            DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "%s: output rtla_dbfs=%.1f rtla_peak_dbfs=%.1f rtla_clips=%u rtla_samples=%u mode=%s "
                        "reference_l_r_dbfs=%.1f/%.1f clocks=%s/%s", trace,
                        tx.rmsDb(), tx.peakDb(), tx.clips, tx.samples, lastBypass == 1 ? "raw" : "aec", refL.rmsDb(), refR.rmsDb(),
                        view.captureBackendTime ? "backend" : "estimated", view.renderBackendTime ? "backend" : "estimated");
            if (web) {
                const auto apm = m_webrtc->stats();
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "webrtc-aec: APM delay_ms=%d erl_db=%.1f erle_db=%.1f (-1 delay / nan = unavailable)",
                            apm.delayMs.value_or(-1), apm.erlDb.value_or(NAN), apm.erleDb.value_or(NAN));
            } else if (neural) {
                const auto vqe = m_localvqe->stats();
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "localvqe-aec: inference_hops=%llu last_ms=%.2f max_ms=%.2f budget_ms=16",
                            (unsigned long long)vqe.hops, vqe.lastMs, vqe.maxMs);
            } else {
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mumble-aec: Speex agc_db=%d speech_probability_pct=%.1f",
                            m_mumble->gainDb(), decisionCount ? double(speechSum) / decisionCount : 0.);
            }
            const auto linearMatch = speex ? echo.measure() : std::nullopt;
            if (const auto& match = linearMatch) {
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mumble-aec: acoustic correlation delay_ms=%.1f channel=%c raw_corr=%.3f linear_corr=%.3f "
                            "linear_echo_delta_db=%.1f", match->delayMs, match->channel ? 'R' : 'L', match->rawCorrelation, match->cleanCorrelation,
                            match->correlatedAttenuationDb);
            } else if (speex) DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mumble-aec: acoustic correlation weak or insufficient history");
            if (const auto match = outputEcho.measure()) {
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "%s: processed acoustic correlation delay_ms=%.1f channel=%c raw_corr=%.3f post_corr=%.3f "
                            "post_echo_delta_db=%.1f", trace, match->delayMs, match->channel ? 'R' : 'L', match->rawCorrelation, match->cleanCorrelation,
                            match->correlatedAttenuationDb);
            }
            if (m_hihat) m_hihat->report(plotDrops, view.txMissed, view.txMeanMs);
            raw = post = mdf = tx = refL = refR = {};
            latencySum = latencyMax = pairDelaySum = pairDelayMin = pairDelayMax = 0;
            latencyCount = decisionCount = speechSum = 0;
            losses = totalLosses; logAt = now;
        }
        if (!progress) std::this_thread::sleep_for(1ms);
    }
    publish();
}

} // namespace aec_test
