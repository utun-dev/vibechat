#include "../src/stream_audio_output.h"
#include "../src/stream_mixed_audio.h"
#include "../src/mix_pcm_queue.h"
#include "../../../src/stream/stream_catchup.h"
#include "../../../src/stream/stream_live_policy.h"
#include "../../../lib/debug_config.h"
extern "C" {
#include "../../../src/stream/stream_playback_audio.h"
#include "../../../lib/opus_codec.h"
}

#include <cassert>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef TEST_DIRECT_AUDIO_WRITES
namespace {
unsigned writeFaults = 0, zeroWrites = 0, partialWrites = 0; // Устройство трогает только свой поток, проверка после join.
const struct stream_audio_device_state* testSnapshot = nullptr;
bool emulateDeadline = false; // Меняется между прогонами, выход читает только после start.
std::vector<int16_t>* writtenPcm = nullptr;
}
extern "C" struct stream_audio_device_state __real_stream_audio_device_state(struct stream_audio_device*);
extern "C" struct stream_audio_device_state __wrap_stream_audio_device_state(struct stream_audio_device* device) {
    if (testSnapshot) return *testSnapshot;
    auto state = __real_stream_audio_device_state(device);
    if (emulateDeadline) { state.deadline = 1; state.output_delay = state.queued; }
    return state;
}
extern "C" int __real_stream_audio_device_write(struct stream_audio_device*, const int16_t*, unsigned);
extern "C" int __wrap_stream_audio_device_write(struct stream_audio_device* device, const int16_t* pcm, unsigned frames) {
    if (writeFaults == 2) { --writeFaults; ++zeroWrites; return 0; }
    const unsigned limit = writeFaults ? std::min(frames, 23u) : frames;
    const int accepted = __real_stream_audio_device_write(device, pcm, limit);
    if (writeFaults && accepted > 0) { --writeFaults; partialWrites += (unsigned)accepted < frames; }
    if (writtenPcm && accepted > 0) writtenPcm->insert(writtenPcm->end(), pcm, pcm + 2 * accepted);
    return accepted;
}
#endif

namespace {
using namespace std::chrono;
std::atomic<unsigned> emptyWithPcm{0};
unsigned dspRuns = 0, resampleRuns = 0;
int maxRequestedTempo = 1000, maxAppliedTempo = 1000;
void logHook(int level, const char*, const char* message) {
    if (level == DEBUG_LEVEL_WARN && std::strstr(message, "PCM waiting at empty device") && std::strstr(message, "ready=before"))
        emptyWithPcm++;
    const char* catchup = std::strstr(message, "direct audio catchup mode=");
    if (level == DEBUG_LEVEL_DEBUG && catchup) {
        char mode[16]; int requested = 0, applied = 0;
        assert(std::sscanf(catchup, "direct audio catchup mode=%15s requested_tempo=%d applied_tempo=%d", mode, &requested, &applied) == 3);
        assert(applied >= 1000 && applied <= requested && requested <= stream_catchup::maximum);
        dspRuns += !std::strcmp(mode, "soundtouch");
        resampleRuns += !std::strcmp(mode, "resample");
        maxRequestedTempo = std::max(maxRequestedTempo, requested);
        maxAppliedTempo = std::max(maxAppliedTempo, applied);
    }
}
int64_t clockUs() { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); }

int decode(void*, const uint8_t* data, size_t, int16_t* pcm) {
    std::fill_n(pcm, 120, data ? *data : 0);
    return 60;
}
void destroy(void*) {}
stream_playback_audio* makeAudio() {
    static int state = 0;
    auto* audio = stream_playback_audio_create_direct(0, 320, 60, &state, decode, destroy);
    assert(audio);
    return audio;
}

void testAdvanceBeforeFirstOutput() {
    // Видеодекодер запоздал. Держим предсказание кодека, но убираем из вывода старые PCM и VAD.
    for (const int64_t start : {0, 1000, 2500, 3001, 10000, 246001}) {
        int decoded = 0;
        auto* audio = stream_playback_audio_create_direct(0, 10, 60, &decoded,
            [](void* state, const uint8_t*, size_t, int16_t* pcm) {
                const int base = 60 * (*static_cast<int*>(state))++;
                for (int i = 0; i < 60; ++i) pcm[2 * i] = pcm[2 * i + 1] = int16_t(base + i);
                return 60;
            }, destroy);
        assert(audio);
        const uint8_t packet = 1;
        for (int i = 0; i < 8; ++i)
            assert(!stream_playback_audio_feed_timed(audio, i * 1250, &packet, 1, nullptr, 0, i == 0));
        assert(!stream_playback_audio_advance_start(audio, start));
        assert(stream_playback_audio_next_pts(audio) == (start > 10000 ? -1 : 10000));
        assert(stream_playback_audio_position(audio, 0) == start);
        assert(!stream_playback_audio_written(audio));
        const int first = int((start * 48 + 999) / 1000);
        assert(stream_playback_audio_buffered(audio) == unsigned(std::max(0, 480 - first)));
        while (stream_playback_audio_needs_input(audio))
            assert(!stream_playback_audio_feed(audio, decoded * 1250LL, &packet, 1));
        int16_t pcm[960];
        stream_playback_audio_render result{};
        assert(!stream_playback_audio_render_block(audio, pcm, 480, 1, &result));
        assert(result.media == 480 && !result.underrun);
        for (int i = 0; i < 480; ++i) assert(pcm[i * 2] == first + i && pcm[i * 2 + 1] == first + i);
        const auto played = stream_playback_audio_position(audio, 480);
        assert(played >= start + 10000 && played <= start + 10021);
        if (start >= 1250) {
            stream_playback_audio_observe_vad(audio, played, 10000000);
            assert(!stream_playback_audio_speech(audio, 10000000).duration_us);
            assert(!stream_playback_audio_vad_duck(10000000, 700));
        }
        assert(stream_playback_audio_advance_start(audio, played) < 0);
        stream_playback_audio_destroy(audio);
    }
    // После холодного запуска пришёл только свежий префикс LC3plus. Между ним и старым звуком не нужен PLC.
    auto* audio = makeAudio();
    const uint8_t packet = 11;
    assert(!stream_playback_audio_feed(audio, 0, &packet, 1));
    assert(!stream_playback_audio_advance_start(audio, 840000));
    for (int64_t pts = 830000; pts < 850000; pts += 1250) assert(!stream_playback_audio_feed(audio, pts, &packet, 1));
    assert(stream_playback_audio_buffered(audio) == 480);
    assert(stream_playback_audio_next_pts(audio) == 850000);
    assert(stream_playback_audio_feed(audio, 970000, &packet, 1) == -2); // После привязки разрыв остаётся ошибкой.
    stream_playback_audio_destroy(audio);
}

void testVadPlayback() {
    auto* a = makeAudio();
    auto* other = makeAudio();
    uint8_t input = 42;
    constexpr uint64_t now = 10000000;
    assert(!stream_playback_audio_feed_push_timed(a, 0, &input, 1, nullptr, 0));
    assert(!stream_playback_audio_feed_push_timed(a, 1250, &input, 1, nullptr, 1));
    assert(!stream_playback_audio_feed_push_timed(a, 2500, &input, 1, nullptr, 0));
    assert(!stream_playback_audio_feed_push_timed(other, 0, &input, 1, nullptr, 1));
    stream_playback_audio_observe_vad(a, 0, now);
    assert(!stream_playback_audio_speech(a, now).duration_us);
    assert(!stream_playback_audio_vad_duck(now, 700)); // Будущая речь ещё только в буфере.
    stream_playback_audio_observe_vad(a, 1250, now + 1250);
    assert(stream_playback_audio_vad_duck(now + 1250, 0));
    stream_playback_audio_observe_vad(other, 1000, now + 2000);
    stream_playback_audio_observe_vad(a, 2500, now + 2500);
    const auto spoken = stream_playback_audio_speech(a, now + 2500);
    assert(spoken.last_us == now + 2500 && spoken.duration_us == 1250 && !spoken.active);
    assert(stream_playback_audio_speech(other, now + 2500).active);
    assert(stream_playback_audio_speech(a, now + 5002000).duration_us == 500);
    assert(stream_playback_audio_vad_duck(now + 2500, 0)); // Другой зритель ещё говорит.
    stream_playback_audio_destroy(other);
    assert(!stream_playback_audio_vad_duck(now + 2500, 0));
    assert(stream_playback_audio_vad_duck(now + 702499, 700));
    assert(!stream_playback_audio_vad_duck(now + 702500, 700));
    stream_playback_audio_destroy(a);
    stream_playback_audio_source_vad(1, now + 800000);
    assert(stream_playback_audio_vad_duck(now + 800000, 0)); // Собственный эфир без viewer.
    stream_playback_audio_source_vad(0, now + 801250);
    assert(!stream_playback_audio_vad_duck(now + 801250, 0));
    assert(stream_playback_audio_vad_duck(now + 1499999, 700));
    assert(!stream_playback_audio_vad_duck(now + 1500000, 700));
}

int preparePush(stream_playback_audio* audio, int64_t live, unsigned device, unsigned limit, bool catchup,
                int64_t played = -1, unsigned targetUs = 0, unsigned unplayed = 0, int64_t floorAge = -1) {
    stream_playback_audio_push_state control{live, played, device, unplayed, limit, targetUs, catchup, floorAge};
    control.policy = [](int64_t excess) {
        auto command = stream_live_policy::audio(excess); command.ramp_frames = 0; return command;
    };
    return stream_playback_audio_prepare_push(audio, &control);
}

void testPcmUnderrun() {
    using Mode = PcmUnderrun::Mode;
    // 37 кадров в запросе на 48. Вторая дорожка не должна затухать вместе с первой.
    for (auto clock : {MixPcmQueue::Clock::Local, MixPcmQueue::Clock::Live}) {
        MixPcmQueue queue(64, clock);
        float input[128], mix[96];
        std::fill_n(input, 128, .5f);
        std::fill_n(mix, 96, .25f);
        assert(queue.write(input, 37) == 37 && queue.mix(mix, 48) == 11);
        assert(std::all_of(mix, mix + 76, [](float x) { return x == .75f; }));
        assert(mix[94] < .75f && mix[94] > .25f);
        assert(queue.position() == (clock == MixPcmQueue::Clock::Local ? 37 : 48));
        std::fill_n(mix, 96, .25f);
        assert(queue.mix(mix, 48) == 48);
        assert(mix[0] > mix[2] && mix[72] == .25f && mix[94] == .25f);
        const unsigned late = clock == MixPcmQueue::Clock::Local ? 0 : 59;
        if (late) assert(queue.write(input, late) == late);
        assert(queue.write(input, 48) == 48);
        std::fill_n(mix, 96, .25f);
        assert(!queue.mix(mix, 48) && !queue.buffered());
        assert(mix[0] == .25f && mix[2] > .25f && mix[94] == .75f);
    }

    // Непринятая запись посреди возврата не сдвигает огибающую и не меняет её начало.
    PcmUnderrun silent;
    int16_t pcm[4096 * 2];
    float local[960 * 2];
    std::fill_n(pcm, 4096 * 2, 16384);
    silent.render(pcm, 37, 48, 48);
    assert(silent.stats().silence == 11 && pcm[74] == 16384 && pcm[94] > 0);
    std::fill_n(pcm, 96, -16384);
    silent.commitMedia(pcm, 16);
    const auto expected = silent.media(-16384, 0, 0);
    assert(silent.peekLocal(local, 48, 48) == 48);
    silent.commitLocal(local, 0);
    assert(!silent.active() && silent.media(-16384, 0, 0) == expected);
    silent.commitMedia(pcm, 32);
    assert(silent.media(-16384, 0, 0) == -16384 && silent.stats().episodes == 1);

    // Начало подмены выдаётся сразу. Даём фоновому потоку время на FFT без ожиданий в render.
    PcmUnderrun stretch(Mode::PaulStretch);
    for (unsigned i = 0; i < 4096; ++i) {
        pcm[2*i] = int16_t(12000 * std::cos(i * .05));
        pcm[2*i+1] = -pcm[2*i];
    }
    stretch.commitMedia(pcm, 4096);
    assert(stretch.peekLocal(local, 48, 48) == 48);
    assert(local[0] * 32768 == pcm[8190] && local[1] * 32768 == pcm[8191]);
    stretch.commitLocal(local, 23);
    for (int i = 0; i < 100 && !stretch.stats().stretch; ++i) {
        std::this_thread::sleep_for(milliseconds(2));
        assert(stretch.peekLocal(local, 48, 48) == 48);
        stretch.commitLocal(local, 1);
    }
    assert(stretch.stats().stretch && !stretch.stats().late);
    stretch.render(pcm, 0, 480, 48);
    assert(std::any_of(pcm + 256, pcm + 960, [](int16_t v) { return std::abs(int(v)) > 100; }));
    const auto last = pcm[958];
    std::fill_n(pcm, 96, 1234);
    stretch.render(pcm, 48, 48, 48);
    assert(pcm[0] == last && pcm[94] == 1234 && !stretch.active());
    // Недостаточно новой истории. Ни один старый блок не должен прозвучать снова.
    stretch.render(pcm, 0, 96, 48);
    assert(pcm[0] == 1234 && !pcm[94] && !pcm[190] && stretch.stats().silence == 96);
    stretch.reset();
    std::fill_n(pcm, 4096 * 2, 0);
    stretch.render(pcm, 4096, 4096, 48);
    stretch.render(pcm, 0, 48, 48);
    assert(!pcm[0] && !pcm[94] && stretch.stats().silence == 144);
}

void testMixedGapTimeline() {
    // Реальные часы и PCM обоих режимов совпадают при одинаковой подаче, даже когда FFT не закончилась.
    for (auto output : {StreamMixOutput::WaveRt, StreamMixOutput::Alsa}) {
        const unsigned q = output == StreamMixOutput::Alsa ? 30 : 48;
        const auto floor = stream_mix_reserve::liveFloor(output, q, 60, 0);
        StreamMixedAudio tracks[]{StreamMixedAudio(PcmUnderrun::Mode::Silence), StreamMixedAudio(PcmUnderrun::Mode::PaulStretch)};
        stream_playback_audio* audio[]{makeAudio(), makeAudio()};
        StreamMixedAudio::Status status[2];
        StreamMixTiming d{output, q, 7, 1000000, 1000000, 0};
        unsigned next = 0;
        for (auto* a : audio) {
            stream_playback_audio_push_state control{};
            control.realtime = 1; control.input_limit_frames = 3840;
            control.policy = stream_live_policy::audio;
            assert(!stream_playback_audio_prepare_push(a, &control));
            assert(!stream_playback_audio_set_target_frames(a, floor));
        }
        auto feed = [&](unsigned packets) {
            while (packets--) {
                const auto sample = uint8_t(100 + (next / 1250) % 80);
                for (auto* a : audio) assert(!stream_playback_audio_feed_push(a, next, &sample, 1));
                next += 1250;
            }
        };
        auto tick = [&] {
            StreamMixedAudio::Render r[2];
            for (int i = 0; i < 2; ++i) {
                float out[96]{};
                tracks[i].publish({audio[i], 1, 7, 3, next, next - 1250, next <= 25000 ? 25u : 0u, floor, true});
                r[i] = tracks[i].render(out, q, d, 3, d.firstUs, 1);
                assert(tracks[i].read(status[i]));
                assert(!status[i].resync && !status[i].refill);
            }
            assert(r[0].media == r[1].media && r[0].tail == r[1].tail && r[0].underrun == r[1].underrun);
            assert(status[0].pts == status[1].pts && status[0].dropped == status[1].dropped);
            assert(status[0].historyFrames == status[1].historyFrames && status[0].played == status[1].played);
            assert(stream_playback_audio_tempo(audio[0]) == stream_playback_audio_tempo(audio[1]));
            assert(stream_playback_audio_buffered(audio[0]) == stream_playback_audio_buffered(audio[1]));
            assert(stream_playback_audio_written_pts(audio[0]) == stream_playback_audio_written_pts(audio[1]));
            d.firstUs += q * 1000 / 48;
            return r[0];
        };
        feed(20);
        for (unsigned n = 0; n < 1200; n += q) assert(tick().media == q);
        assert(tick().underrun);
        feed(1);
        assert(tick().media == q); // Возврат при 60 готовых кадрах, без повторного накопления и без приставки.
        if (q == 48) {
            const auto part = tick();
            assert(part.media == 12 && part.tail == 36 && part.underrun);
        }
        for (unsigned i = 0; i < 480 / q; ++i) assert(!tick().media);
        feed(16);
        assert(tick().media == q);
        for (int i = 0; i < 2; ++i) {
            const auto& g = status[i].gap;
            assert(g.count == 2 && g.missing == q + 480 + (q == 48 ? 36 : 0));
            assert(g.fill.mirror + g.fill.stretch + g.fill.silence == g.missing);
            tracks[i].retire();
            stream_playback_audio_destroy(audio[i]);
        }
    }
}

// В отличие от проверки быстродействия DSP, здесь используем настоящий бюджет истории и ограниченный ввод.
void testMixedReserveReduction() {
    for (auto output : {StreamMixOutput::WaveRt, StreamMixOutput::Alsa}) {
        const unsigned q = output == StreamMixOutput::Alsa ? 30 : 48;
        const auto floor = stream_mix_reserve::liveFloor(output, q, 60, 0);
        const int64_t lead = q == 30 ? 2500 : 2000;
        auto* audio = makeAudio();
        assert(!stream_playback_audio_set_target_frames(audio, floor));
        StreamMixedAudio mixed;
        StreamMixedAudio::Status status;
        stream_mix_reserve::Preparation preparation;
        stream_playback_audio_push_state control{};
        control.realtime = 1; control.policy = stream_live_policy::audio;
        StreamMixTiming device{output, q, 7, 1000000, 1000000, lead};
        uint64_t next = 0;
        const uint8_t input = 125;
        // Выбор 800 → 0 мс на отметке 100 мс. Сохраняем заполнение длинного FIFO, пока меняется темп.
        for (unsigned frame = 0; frame < 300 * 48; frame += q) {
            const unsigned selected = frame < 100 * 48 ? 800 : 0;
            const auto target = stream_mix_reserve::pcmFrames(selected, floor, lead);
            const auto edge = int64_t((frame + 800 * 48) / 60) * 1250;
            control.live_pts_us = edge;
            control.input_limit_frames = preparation.update(selected * 48, stream_mix_reserve::prepareLimit(target), edge - status.pts, lead);
            assert(!stream_playback_audio_prepare_push(audio, &control));
            while (next < uint64_t(edge) && stream_playback_audio_push_needs_input(audio)) {
                assert(!stream_playback_audio_feed_push(audio, next, &input, 1));
                next += 1250;
            }
            mixed.publish({audio, 1, 7, 3, edge, int64_t(next) - 1250, selected, floor, true});
            float out[96]{};
            assert(mixed.render(out, q, device, 3, device.firstUs - lead, 1).media == q);
            assert(mixed.read(status) && !status.refill && !status.resync && !status.dropped);
            device.firstUs += q * 1000 / 48;
            if (!selected) {
                assert(target == floor && preparation.held > 790 * 48);
                assert(status.historyFrames > 600 * 48 && stream_playback_audio_buffered(audio) > 600 * 48);
            }
        }
        assert(stream_playback_audio_written_pts(audio) > 300000);
        mixed.retire();
        stream_playback_audio_destroy(audio);
    }
}

void testPreparationLimit() {
    stream_mix_reserve::Preparation prep;
    constexpr unsigned normal = 80 * 48;
    for (unsigned ms : {40u, 200u, 800u}) {
        const auto limit = stream_mix_reserve::prepareLimit(stream_mix_reserve::pcmFrames(ms, 144, 2000));
        assert(prep.update(ms * 48, limit, ms * 1000, 2000) == limit);
        assert(prep.update(0, normal, ms * 1000, 2000) == limit);
        assert(prep.update(0, normal, 82001, 2000) == std::max(limit, normal + 1));
        assert(prep.update(0, normal, 82000, 2000) == normal);
    }
    // Цель не меняется. За время остановки накопились уже доступные пакеты.
    assert(prep.update(0, normal, 502000, 2000) == 500 * 48);
    assert(prep.update(0, normal, 2500000, 2000) == STREAM_PLAYBACK_DIRECT_FRAMES);
    assert(prep.update(0, normal, 100000, 2000) == STREAM_PLAYBACK_DIRECT_FRAMES);
    assert(prep.update(0, normal, 82000, 2000) == normal);
    assert(prep.update(38400, 42240, 800000) == 42240);
    assert(prep.update(144, 3984, 800000) == 42240);
    assert(prep.update(144, 3984, -1) == 3984);
}

// Пакет с известным содержимым: каждый sample проверяем через весь consumer, включая карту PTS.
void testMixedAlsaGap() {
    const auto alsa = StreamMixOutput::Alsa;
    const auto floor = stream_mix_reserve::liveFloor(alsa, 30, 60, 0);
    assert(floor == 144 && stream_mix_reserve::pcmFrames(0, floor, 2000) == 144);
    assert(stream_mix_reserve::liveFloor(alsa, 30, 60, 30) == 174);
    assert(stream_mix_reserve::liveFloor(alsa, 96, 60, 0) == 192);
    assert(stream_mix_reserve::liveFloor(alsa, 30, 960, 0) == 960);
    assert(stream_mix_reserve::liveFloor(StreamMixOutput::WaveRt, 48, 60, 0) == 240);
    assert(stream_mix_reserve::liveFloor(StreamMixOutput::System, 480, 60, 0) == 1560);
    assert(stream_mix_reserve::pcmFrames(40, floor, 2000) == 1824);
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 1200;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    assert(stream_playback_audio_set_target_frames(a, 60) == 0);
    uint8_t sample = 25;
    assert(stream_playback_audio_feed_push(a, 0, &sample, 1) == 0);
    StreamMixedAudio mixed;
    StreamMixedAudio::Control source{a, 1, 7, 3, 1250, 0, 0, 60, true};
    mixed.publish(source);
    StreamMixTiming device{StreamMixOutput::Alsa, 30, 7, 1000000, 1000000, 0};
    float out[60]{};
    auto tick = [&] {
        device.firstUs += 625;
        return mixed.render(out, 30, device, 3, device.firstUs, 1);
    };
    assert(tick().media == 30 && tick().media == 30);
    const auto gap = tick();
    assert(gap.underrun && gap.gapAfterMedia && gap.tail == 30);
    sample = 68;
    assert(stream_playback_audio_feed_push(a, 1250, &sample, 1) == 0);
    assert(tick().media == 30);
    StreamMixedAudio::Status status;
    assert(mixed.read(status) && status.dropped == 30 && !status.refill && !status.resync);
    assert(stream_playback_audio_written_pts(a) == 2500);
    // Поток сместился ровно на пакет и дальше приходит по 60 кадров каждые два кванта.
    // Если списывать каждую новую порцию целиком, микшер останется в тишине навсегда.
    assert(!tick().media && !tick().media);
    unsigned played = 0;
    for (unsigned packet = 2; packet < 10; ++packet) {
        assert(stream_playback_audio_feed_push(a, packet * 1250, &sample, 1) == 0);
        source.fed = packet * 1250; source.edge = source.fed + 1250;
        mixed.publish(source);
        played += tick().media;
        played += tick().media;
    }
    assert(mixed.read(status));
    std::fprintf(stderr, "ALSA clock shift: played=%u dropped=%u refill=%d resync=%d\n",
                 played, status.dropped, status.refill, status.resync);
    assert(played >= 360 && !status.resync);
    mixed.retire(); stream_playback_audio_destroy(a);
}

// Остановка writer на 5 мс при непрерывной подаче. Четыре кванта первичного заполнения
// запрашиваются подряд в одном проходе, а не спустя четыре периода реального времени.
void testMixedAlsaRestart() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 1200;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    assert(stream_playback_audio_set_target_frames(a, 144) == 0);
    StreamMixedAudio mixed;
    StreamMixedAudio::Control source{a, 1, 7, 3, 0, 0, 0, 144, true};
    StreamMixTiming d{StreamMixOutput::Alsa, 30, 7, 1000000, 1000000, 0};
    auto feed = [&](int count) {
        while (count--) {
            const uint8_t sample = 25 + source.edge / 1250;
            source.fed = source.edge;
            assert(stream_playback_audio_feed_push(a, source.edge, &sample, 1) == 0);
            source.edge += 1250;
        }
        mixed.publish(source);
    };
    auto render = [&](int64_t now, unsigned missing) {
        float output[60]{};
        const auto result = mixed.render(output, 30, d, 3, now, 1);
        assert(result.media == 30 && !result.underrun && result.missedBefore == missing);
        d.firstUs += 625;
    };
    feed(3);
    for (unsigned i = 0; i < 16; ++i) {
        render(d.firstUs, 0);
        if (i % 2) feed(1);
    }
    d.firstUs += 5000;
    feed(4);
    const auto restart = d.firstUs;
    for (int i = 0; i < 4; ++i) render(restart, i ? 0 : 240);
    for (unsigned i = 0; i < 80; ++i) {
        if (!(i % 2)) feed(1);
        const auto previous = stream_playback_audio_written_pts(a);
        render(d.firstUs, 0);
        assert(stream_playback_audio_written_pts(a) == previous + 625);
    }
    StreamMixedAudio::Status status;
    assert(mixed.read(status));
    std::fprintf(stderr, "ALSA restart: generation=%llu missed=%llu dropped=%u remaining=%u gaps=%llu\n",
                 (unsigned long long)status.device.generation, (unsigned long long)status.missed, status.dropped,
                 stream_playback_audio_buffered(a), (unsigned long long)status.gap.count);
    assert(status.device.generation == 7 && status.missed == 240 && status.dropped == 240);
    assert(!status.gap.count && !status.refill && !status.resync && stream_playback_audio_buffered(a) == 60);
    mixed.retire(); stream_playback_audio_destroy(a);
}

void testMixedLive() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 1200;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    assert(stream_playback_audio_set_target_frames(a, 60) == 0);
    for (unsigned i = 0; i < 20; ++i) {
        uint8_t sample = 25 + i;
        assert(stream_playback_audio_feed_push(a, i * 1250, &sample, 1) == 0);
    }
    StreamMixedAudio mixed;
    StreamMixedAudio::Control source{a, 1, 7, 3, 25000, 23750, 0, 60, false};
    mixed.publish(source);
    StreamMixTiming device{StreamMixOutput::WaveRt, 48, 7, 1000000, 1000000, 0};
    float out[96]{};
    const auto warming = mixed.render(out, 48, device, 3, device.firstUs, 1);
    assert(!warming.media && !warming.gapAfterMedia && !warming.missedBefore);
    assert(!stream_playback_audio_written(a)); // Общая точка старта ещё не разрешена.
    source.play = true; mixed.publish(source);
    StreamMixedAudio::Status status;
    // Управляющий поток не публикует снимки и не забирает часы в течение 25 квантов.
    // На середине — аппаратный скачок 15 мс, уже обработанный WaveRT.
    std::thread render([&] {
        for (unsigned tick = 0; tick < 25; ++tick) {
            device.firstUs += tick == 16 ? 16000 : 1000;
            std::fill_n(out, 96, 0.f);
            assert(mixed.render(out, 48, device, 3, device.firstUs, 1).media == 48);
            for (unsigned i = 0; tick >= 10 && i < 48; ++i) {
                const float expected = float(25 + (tick * 48 + i) / 60) / 32768.f;
                assert(out[2*i] == expected && out[2*i+1] == expected);
            }
        }
    });
    render.join();
    assert(mixed.read(status) && !status.dropped && !status.gap.count && status.played == 1152 && status.pts == 24000);
    device.firstUs += 1000;
    const auto gap = mixed.render(out, 48, device, 3, device.firstUs, 1);
    assert(gap.underrun && gap.gapAfterMedia && gap.tail == 48);
    device.firstUs += 1000;
    const auto refill = mixed.render(out, 48, device, 3, device.firstUs, 1);
    assert(!refill.underrun && !refill.media && refill.tail == 48 && stream_playback_audio_written_pts(a) == 25000);
    assert(mixed.read(status) && status.gap.missing == 96 && !status.refill && !status.dropped);
    uint8_t sample = 77;
    assert(stream_playback_audio_feed_push(a, 25000, &sample, 1) == 0);
    stream_playback_audio_finish(a); source.ended = true; mixed.publish(source);
    device.firstUs += 1000;
    assert(!mixed.render(out, 48, device, 4, device.firstUs, 1).media); // Старый источник на новом маршруте.
    assert(stream_playback_audio_buffered(a) == 60);
    assert(mixed.render(out, 48, device, 3, device.firstUs, 1).media == 48);
    device.firstUs += 1000;
    assert(mixed.render(out, 48, device, 3, device.firstUs, 1).media == 12);
    device.firstUs += 1000;
    mixed.render(out, 48, device, 3, device.firstUs, 1);
    assert(mixed.read(status) && status.end <= status.played && status.pts == 26250);
    mixed.retire(); stream_playback_audio_destroy(a);
}

void testMixedPrepareAhead() {
    const unsigned floor = stream_mix_reserve::pcmFrames(0, 240, 0);
    for (unsigned packets : {6u, 64u}) {
        auto* audio = makeAudio();
        stream_playback_audio_push_state control{};
        control.realtime = 1; control.input_limit_frames = stream_mix_reserve::prepareLimit(floor);
        assert(stream_playback_audio_prepare_push(audio, &control) == 0);
        assert(stream_playback_audio_set_target_frames(audio, floor) == 0);
        for (unsigned i = 0; i < packets; ++i) {
            assert(stream_playback_audio_push_needs_input(audio));
            const auto value = uint8_t(i + 1);
            assert(stream_playback_audio_feed_push(audio, i * 1250, &value, 1) == 0);
        }
        assert(stream_playback_audio_buffered(audio) == packets * 60);
        assert(bool(stream_playback_audio_push_needs_input(audio)) == (packets == 6));
        // Producer остановлен. Короткая пачка стартует сразу, длинная переживает 30 мс без подачи.
        const unsigned frames = std::min(packets * 60, 30u * 48);
        for (unsigned i = 0; i < frames; i += 48) {
            int16_t pcm[96];
            const auto count = std::min(frames - i, 48u);
            stream_playback_audio_render result{};
            assert(stream_playback_audio_render_mixer(audio, pcm, count, 1, &result) == 0 && result.media == count && !result.underrun);
            for (unsigned j = 0; j < count; ++j) assert(pcm[2*j] == int((i + j) / 60 + 1) && pcm[2*j] == pcm[2*j+1]);
        }
        assert(stream_playback_audio_position(audio, frames) == int64_t(frames) * 1000 / 48);
        assert(stream_playback_audio_push_needs_input(audio));
        stream_playback_audio_destroy(audio);
    }
}

static void testMixedDmaRecovery() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 3840;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    assert(stream_playback_audio_set_target_frames(a, 48) == 0);
    unsigned packet = 0;
    auto feed = [&](unsigned count) {
        while (count--) {
            const uint8_t sample = 25 + packet;
            assert(stream_playback_audio_feed_push(a, packet * 1250, &sample, 1) == 0);
            ++packet;
        }
    };
    feed(40);
    StreamMixedAudio mixed;
    mixed.publish({a, 1, 7, 3, 0, 0, 0, 48, true});
    StreamMixTiming d{StreamMixOutput::WaveRt, 48, 7, 1000000, 1000000, 0};
    float out[96]{};
    auto render = [&](unsigned missed) {
        d.missedFrames = missed; d.firstUs += (48 + missed) * 1000 / 48;
        std::fill_n(out, 96, 0.f);
        return mixed.render(out, 48, d, 3, d.firstUs, 1).media;
    };
    for (unsigned i = 0; i < 10; ++i) assert(render(0) == 48);
    // Из 1227 просроченных кадров 96 находились в FIFO и 17 были уже посчитаны в feeder.
    constexpr unsigned remainder = 1227 - 96 - 17;
    assert(render(remainder) == 48);
    for (unsigned i = 0; i < 48; ++i) assert(out[2 * i] == (i / 47.f) * ((25 + (480 + remainder + i) / 60) / 32768.f));
    assert(render(2200) == 0 && std::all_of(out, out + 96, [](float v) { return v == 0; }));
    assert(render(0) == 0);
    feed(50);
    assert(render(0) == 48);
    const unsigned expected = 480 + remainder + 48 + 2200 + 96 + 48;
    assert(stream_playback_audio_written_pts(a) == std::llround(expected * 1000. / 48));
    StreamMixedAudio::Status status;
    assert(mixed.read(status) && !status.refill && !status.resync && status.dropped == remainder + 2200 + 96);
    mixed.retire(); stream_playback_audio_destroy(a);
}

void testMixedRetireDuringRender() {
    static std::atomic<bool> inPolicy{false}, release{false};
    auto* a = makeAudio();
    stream_playback_audio_push_state c{};
    c.realtime = 1; c.input_limit_frames = 1200;
    c.policy = [](int64_t) -> stream_playback_catchup_command {
        inPolicy = true;
        while (!release.load()) std::this_thread::yield();
        return {1000, 1000, 0};
    };
    assert(stream_playback_audio_prepare_push(a, &c) == 0 && stream_playback_audio_set_target_frames(a, 60) == 0);
    for (unsigned i = 0; i < 10; ++i) {
        uint8_t sample = 12;
        assert(stream_playback_audio_feed_push(a, i * 1250, &sample, 1) == 0);
    }
    StreamMixedAudio mixed;
    mixed.publish({a, 1, 2, 1, 12500, 11250, 0, 60, true});
    StreamMixTiming device{StreamMixOutput::WaveRt, 48, 2, 1000000, 1000000, 0};
    float out[96]{};
    mixed.render(out, 48, device, 1, device.firstUs, 1);
    device.firstUs += 1000;
    std::thread rt([&] { mixed.render(out, 48, device, 1, device.firstUs, 1); });
    const auto deadline = steady_clock::now() + seconds(2);
    while (!inPolicy.load() && steady_clock::now() < deadline) std::this_thread::yield();
    assert(inPolicy.load());
    std::atomic<bool> retiring{false}, retired{false};
    std::thread worker([&] { retiring = true; mixed.retire(); stream_playback_audio_destroy(a); retired = true; });
    while (!retiring.load()) std::this_thread::yield();
    std::this_thread::sleep_for(milliseconds(5));
    assert(!retired.load());
    release = true; rt.join(); worker.join(); // Устройство может остановиться прямо здесь.
    assert(!mixed.render(out, 48, device, 1, device.firstUs, 1).media);
}

void testRealtimeRecovery() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.policy = stream_live_policy::audio; control.input_limit_frames = 240;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    uint8_t sample = 0;
    for (unsigned i = 0; i < 10; ++i) {
        sample = i + 1;
        assert(stream_playback_audio_feed_push(a, i * 1250, &sample, 1) == 0);
    }
    int16_t block[120], again[120];
    assert(stream_playback_audio_peek(a, block, 60) == 60);
    assert(stream_playback_audio_written(a) == 0);
    assert(stream_playback_audio_peek(a, again, 60) == 60 && std::equal(block, block + 120, again));
    assert(stream_playback_audio_commit(a, 20) == 0);
    stream_playback_audio_live_discontinuity(a, 120);
    stream_playback_audio_live_control(a, 12500, 20, 1250, false, 0, 0);
    assert(stream_playback_audio_peek(a, block, 60) == 40 && block[0] == 1); // Незаконченная запись не перерисовывается.
    assert(stream_playback_audio_commit(a, 40) == 0);
    assert(stream_playback_audio_position(a, 60) == 1250);
    stream_playback_audio_live_control(a, 12500, 60, 1250, false, 0, 0);
    assert(stream_playback_audio_peek(a, block, 60) == 60 && block[0] == 4); // 2 просроченных пакета сняты без движения hardware clock.
    assert(stream_playback_audio_position(a, 60) == 1250);
    assert(stream_playback_audio_commit(a, 60) == 0);
    assert(stream_playback_audio_position(a, 120) == 5000);
    stream_playback_audio_finish(a);
    while (!stream_playback_audio_empty(a)) {
        const unsigned n = stream_playback_audio_peek(a, block, 60);
        assert(n && !stream_playback_audio_commit(a, n));
    }
    assert(stream_playback_audio_position(a, stream_playback_audio_written(a)) == 12500);
    stream_playback_audio_destroy(a);
}

void testRealtimeDsp() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.policy = stream_live_policy::audio; control.input_limit_frames = 4000;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    uint8_t sample = 17;
    assert(stream_playback_audio_feed_push(a, 0, &sample, 1) == 0);
    stream_playback_audio_live_control(a, 220000, 0, 40000, true, UINT_MAX, 0);
    for (unsigned i = 1; i < 80; ++i) assert(stream_playback_audio_feed_push(a, i * 1250, &sample, 1) == 0);
    // Независимая работа DSP. До завершения любой готовый исходный квант остаётся доступен realtime.
    std::this_thread::sleep_for(milliseconds(50));
    int16_t block[96];
    bool stretched = false;
    for (unsigned i = 0; i < 50; ++i) {
        const auto written = stream_playback_audio_written(a);
        stream_playback_audio_live_control(a, 220000, written, 40000, true, UINT_MAX, 0);
        const auto n = stream_playback_audio_peek(a, block, 48);
        assert(n && !stream_playback_audio_commit(a, n));
        stretched |= stream_playback_audio_tempo(a) > 1100;
    }
    assert(stretched);
    stream_playback_audio_destroy(a);
}

void testRealtimeReserveReduction() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.policy = stream_live_policy::audio; control.input_limit_frames = 1920;
    uint64_t next = 0;
    const uint8_t sample = 29;
    int16_t block[96];
    const auto pts = [](uint64_t frame) { return (int64_t)(frame * 1000 / 48); };
    int64_t reserve = 800000;
    unsigned ticks = 0;
    while (ticks < 5000 && reserve > 41000) {
        const auto written = stream_playback_audio_written(a);
        const uint64_t edge = 38400 + ticks * 48;
        assert(stream_playback_audio_prepare_push(a, &control) == 0);
        stream_playback_audio_live_control(a, pts(edge), written, 40000, ticks != 0, UINT_MAX, 0);
        while (next + 60 <= edge && stream_playback_audio_push_needs_input(a)) {
            assert(!stream_playback_audio_feed_push(a, pts(next), &sample, 1));
            next += 60;
        }
        for (unsigned left = 48; left;) {
            const unsigned n = stream_playback_audio_peek(a, block, left);
            assert(n && !stream_playback_audio_commit(a, n)); left -= n;
        }
        // 48 кадров дают DSP реальную миллисекунду. В Windows ожидание 200 мкс может завершиться сразу.
        std::this_thread::sleep_for(milliseconds(1));
        ++ticks;
        reserve = pts(38400 + ticks * 48) - stream_playback_audio_position(a, stream_playback_audio_written(a));
    }
    std::fprintf(stderr, "realtime reserve 800->40ms ticks=%u remaining_us=%lld\n", ticks, (long long)reserve);
    assert(reserve >= 40000 && reserve <= 41000);
    stream_playback_audio_destroy(a);
}

void testRealtimeOneFrameGain(int64_t holdUs) {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.policy = stream_live_policy::audio; control.input_limit_frames = 240;
    assert(stream_playback_audio_prepare_push(a, &control) == 0);
    uint8_t sample = 25;
    for (unsigned i = 0; i < 10; ++i) assert(!stream_playback_audio_feed_push(a, i * 1250, &sample, 1));
    int16_t block[96];
    for (unsigned i = 0; i < 8; ++i) {
        const auto written = stream_playback_audio_written(a);
        stream_playback_audio_live_control(a, 10020 + i * 1000, written, 10000, true, UINT_MAX, holdUs);
        const auto n = stream_playback_audio_peek(a, block, 48);
        assert(n == 48 && !stream_playback_audio_commit(a, n));
    }
    assert(stream_playback_audio_position(a, 8 * 48) == (holdUs ? 8000 : 8021));
    stream_playback_audio_destroy(a);
}

void testRealtimeOwnerPolicy() {
    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 4000;
    control.policy = [](int64_t) -> stream_playback_catchup_command {
        return {1000, 1010, 0}; // Владелец отключил SoundTouch и заказал 1%.
    };
    assert(!stream_playback_audio_prepare_push(a, &control));
    uint8_t sample = 1;
    for (unsigned i = 0; i < 80; ++i) assert(!stream_playback_audio_feed_push(a, i * 1250, &sample, 1));
    int16_t block[200];
    for (unsigned i = 0; i < 20; ++i) {
        const auto written = stream_playback_audio_written(a);
        stream_playback_audio_live_control(a, 500000, written, 40000, true, UINT_MAX, 0);
        assert(stream_playback_audio_peek(a, block, 100) == 100);
        assert(!stream_playback_audio_commit(a, 100));
        assert(stream_playback_audio_tempo(a) == 1010);
    }
    assert(stream_playback_audio_position(a, 2000) == 42083); // Ровно 2020 исходных кадров.
    stream_playback_audio_destroy(a);
}

void testHistoryGain() {
    StreamAudioReserveHistory h;
    assert(h.observe(1000000, 5000000, -96, 0).minimum == -96);   // На выводе не хватило 2 мс.
    assert(h.observe(1010000, 5010000, 4800, 0).gain == 0);  // При той же задержке пришёл целый пакет.
    assert(h.observe(1017000, 5010000, 4800, 0).gain == 240); // 7 мс накопили, 5 мс можно снять.
    assert(h.observe(1027000, 5023000, 4800, 0).gain == 96);  // 3 мс уже отыграли.
    assert(h.observe(1037000, 5035000, 4800, 0).gain == 0);   // Сняли остаток, даже при полном FIFO.
    assert(h.observe(3100000, 7098000, 480, 120).gain == 360); // Старый провал вышел из окна.
    assert(h.observe(3100000, 7098000, 480, 0).gain == 480); // Более низкий рабочий минимум применяется сразу.

    auto* a = makeAudio();
    stream_playback_audio_push_state control{};
    control.realtime = 1; control.input_limit_frames = 1200;
    control.policy = [](int64_t) -> stream_playback_catchup_command { return {1000, 1010, 0}; };
    assert(!stream_playback_audio_prepare_push(a, &control));
    const uint8_t sample = 80;
    for (unsigned i = 0; i < 20; ++i) assert(!stream_playback_audio_feed_push(a, i * 1250, &sample, 1));
    // Устройство ещё не проиграло ни кадра. Большой индексированный запас разрешает догон,
    // но из исторического бюджета можно списать всего два кадра: по одному в двух разных блоках с частичной записью.
    StreamAudioReserveHistory history;
    assert(history.observe(1000000, 0, 2, 0).gain == 2);
    int16_t block[200];
    for (unsigned tick = 0; tick < 10; ++tick) {
        const auto written = stream_playback_audio_written(a);
        const auto limit = history.observe(1000000 + (written * 1000 + 24) / 48, stream_playback_audio_written_pts(a), 500, 0);
        stream_playback_audio_live_control(a, 500000, 0, 10000, true, limit.gain, 0);
        const auto n = stream_playback_audio_peek(a, block, 100);
        assert(n && !stream_playback_audio_commit(a, std::min(n, 50u)));
    }
    assert(stream_playback_audio_written(a) == 500 && stream_playback_audio_written_pts(a) == 10458);
    stream_playback_audio_destroy(a);
}

void testCommit() {
    auto* audio = makeAudio();
    uint8_t input = 1;
    assert(stream_playback_audio_feed(audio, 0, &input, 1) == 0);
    input = 2;
    assert(stream_playback_audio_feed(audio, 1250, &input, 1) == 0);
    stream_playback_audio_tail tail{};
    assert(stream_playback_audio_get_tail(audio, &tail) && tail.ready_us > 0);
    assert(tail.end_pts_us == 2500 && tail.packet_us == 1250 && tail.frames == 120);
    int16_t scratch[120];
    assert(stream_playback_audio_peek(audio, scratch, 60) == 60);
    assert(scratch[0] == 1 && scratch[118] == 1);
    assert(stream_playback_audio_written(audio) == 0 && stream_playback_audio_buffered(audio) == 120);
    assert(stream_playback_audio_commit(audio, 50) == 0);
    assert(stream_playback_audio_peek(audio, scratch, 60) == 60 && scratch[18] == 1 && scratch[20] == 2);
    assert(stream_playback_audio_commit(audio, 15) == 0);
    assert(stream_playback_audio_written(audio) == 65 && stream_playback_audio_buffered(audio) == 55);
    assert(stream_playback_audio_position(audio, 50) == 1042);
    assert(stream_playback_audio_position(audio, 65) == 1354);
    assert(stream_playback_audio_written_pts(audio) == 1354);
    assert(stream_playback_audio_get_tail(audio, &tail) && tail.frames == 55 && tail.end_pts_us == 2500);
    stream_playback_audio_destroy(audio);
}

void testStartupAndConcealment() {
    constexpr int64_t key = 1000000, live = 1257000;
    const auto start = StreamAudioOutput::startPts(key, live, 480);
    assert(start == 1247000 && StreamAudioOutput::startPts(key, key + 5000, 480) == key);
    static int state = 0;
    auto* audio = stream_playback_audio_create_direct(start, 10, 60, &state, decode, destroy);
    assert(audio);
    uint8_t input = 1;
    assert(stream_playback_audio_feed_push(audio, 1245000, &input, 1) == 0);
    assert(stream_playback_audio_buffered(audio) == 0);
    for (unsigned ready : {24u, 84u, 144u}) {
        assert(stream_playback_audio_feed_push(audio, 1250000, &input, 1) == STREAM_PLAYBACK_AUDIO_RETRY_PACKET);
        assert(stream_playback_audio_buffered(audio) == ready);
    }
    assert(stream_playback_audio_feed_push(audio, 1250000, &input, 1) == 0);
    assert(stream_playback_audio_buffered(audio) == 204);
    assert(stream_playback_audio_written_pts(audio) == start);
    assert(stream_playback_audio_commit(audio, 204) == 0);
    assert(stream_playback_audio_written_pts(audio) == 1251250);
    stream_playback_audio_destroy(audio);
}

void testLatencyMarker() {
    int state = 0;
    auto* audio = stream_playback_audio_create_direct(0, 10, 60, &state, decode, destroy);
    assert(audio && !preparePush(audio, -1, 0, 480, 0));
    stream_latency_sample timing{};
    timing.source.present = 1; timing.source.shift = 63; timing.generation = 1; timing.pts = 0;
    const uint8_t input = 1;
    assert(!stream_playback_audio_feed_push_timed(audio, 0, &input, 1, &timing, 0));
    stream_playback_audio_marker mark{};
    assert(!stream_playback_audio_commit_timed(audio, 60, &mark) && !mark.timing.source.present);
    assert(!stream_playback_audio_feed_push(audio, 1250, &input, 1));
    assert(!stream_playback_audio_commit_timed(audio, 3, &mark) && !mark.timing.source.present);
    assert(!stream_playback_audio_commit_timed(audio, 1, &mark) && mark.timing.source.present && mark.frame == 63);
    assert(mark.timing.decode_begin && mark.timing.prepared >= mark.timing.decoded && mark.timing.decoded >= mark.timing.decode_begin);
    timing.pts = 2500; timing.source.shift = 60;
    assert(!stream_playback_audio_feed_push_timed(audio, 2500, &input, 1, &timing, 0));
    assert(stream_playback_audio_feed_push(audio, 5000, &input, 1) == STREAM_PLAYBACK_AUDIO_RETRY_PACKET);
    assert(!stream_playback_audio_commit_timed(audio, 176, &mark) && !mark.timing.source.present);
    timing = {}; timing.generation = 1; timing.pts = 5000; timing.ready_mono = stream_latency_now();
    assert(!stream_playback_audio_feed_push_timed(audio, 5000, &input, 1, &timing, 0));
    assert(!stream_playback_audio_commit_timed(audio, 1, &mark) && mark.frame == 240);
    assert(!mark.timing.source.present && mark.timing.ready_mono == timing.ready_mono && mark.timing.prepared);
    stream_playback_audio_destroy(audio);
}

void testMixedLatencyMarkerAndTarget() {
    auto* audio = makeAudio();
    assert(!stream_playback_audio_set_target_frames(audio, 60));
    const uint8_t input = 1;
    stream_latency_sample timing{};
    timing.source.present = 1; timing.source.shift = 30; timing.generation = 1; timing.pts = 0;
    assert(!stream_playback_audio_feed_timed(audio, 0, &input, 1, &timing, 1, 0));
    int16_t pcm[120];
    stream_playback_audio_render render{};
    assert(!stream_playback_audio_render_block(audio, pcm, 24, true, &render));
    assert(render.media == 24 && !render.timing.source.present && !stream_playback_audio_buffering(audio));
    assert(!stream_playback_audio_set_target_frames(audio, 480) && !stream_playback_audio_buffering(audio));
    assert(!stream_playback_audio_render_block(audio, pcm, 36, true, &render));
    assert(render.media == 36 && render.timing.source.present && render.timing_offset == 6);
    assert(render.timing.prepared >= render.timing.decoded && render.timing.decoded >= render.timing.decode_begin);
    assert(!stream_playback_audio_render_block(audio, pcm, 60, true, &render));
    assert(render.underrun && !render.timing.source.present && stream_playback_audio_buffering(audio));
    assert(!stream_playback_audio_set_target_frames(audio, 60));
    assert(!stream_playback_audio_feed(audio, 1250, &input, 1));
    assert(!stream_playback_audio_render_block(audio, pcm, 60, true, &render));
    assert(!stream_playback_audio_buffering(audio) && !render.timing.source.present);
    stream_playback_audio_set_tempo(audio, 1200);
    assert(stream_playback_audio_tempo(audio) == 1020);
    auto before = stream_playback_audio_buffered(audio);
    assert(stream_playback_audio_feed_timed(audio, 50000, &input, 1, nullptr, 1, 0) == STREAM_PLAYBACK_AUDIO_RETRY_PACKET);
    assert(stream_playback_audio_buffered(audio) <= before + 60);
    stream_playback_audio_destroy(audio);
}

void testOpus() {
    auto* encoder = opus_codec_encoder_create(48000, 2);
    auto* audio = stream_playback_audio_create_opus_direct(0, 320);
    assert(encoder && audio);
    std::array<int16_t, 1920> pcm{};
    for (unsigned i = 0; i < pcm.size(); i++) pcm[i] = (i % 64) * 192 - 6000;
    uint8_t packet[1275];
    int bytes = opus_codec_encode(encoder, pcm.data(), 960, packet, sizeof(packet));
    assert(bytes > 0);
    assert(stream_playback_audio_feed_push(audio, 0, packet, (size_t)bytes) == 0);
    assert(stream_playback_audio_buffered(audio) == 960 && stream_playback_audio_latency_us(audio) == 0);
    assert(stream_playback_audio_peek(audio, pcm.data(), 960) == 960);
    assert(std::any_of(pcm.begin(), pcm.end(), [](int16_t value) { return value != 0; }));
    assert(stream_playback_audio_commit(audio, 960) == 0);
    opus_codec_encoder_destroy(encoder);
    stream_playback_audio_destroy(audio);
}

void testHybrid(unsigned packet, unsigned reserve) {
    struct Tone {
        unsigned packet, next = 0;
        static int16_t sample(unsigned frame) { return (int16_t)std::lrint(12000 * std::sin(frame * (2 * 3.141592653589793 * 700 / 48000))); }
    } tone{packet};
    auto* audio = stream_playback_audio_create_direct(0, 100, packet, &tone,
        [](void* context, const uint8_t*, size_t, int16_t* pcm) {
            auto& t = *static_cast<Tone*>(context);
            for (unsigned i = 0; i < t.packet; i++) {
                pcm[2 * i] = Tone::sample(t.next++);
                pcm[2 * i + 1] = -pcm[2 * i];
            }
            return (int)t.packet;
        }, destroy);
    assert(audio);
    const auto pts = [](uint64_t frame) { return (int64_t)std::llround(frame * (1000000.0 / 48000)); };
    const unsigned startDsp = dspRuns;
    const uint8_t input = 1;
    uint64_t written = 0;
    int64_t last = 0;
    int16_t previous = 0;
    unsigned largestStep = 0, crossings = 0;
    std::array<int16_t, 384> scratch{}, repeated{};
    const auto pump = [&](unsigned live, bool catchup, unsigned targetUs) {
        assert(!preparePush(audio, pts(live), 0, reserve, catchup, last, targetUs));
        while (tone.next + packet <= live && stream_playback_audio_push_needs_input(audio))
            assert(stream_playback_audio_feed_push(audio, pts(tone.next), &input, 1) == 0);
    };
    const auto consume = [&] {
        const unsigned count = stream_playback_audio_peek(audio, scratch.data(), 173);
        assert(count);
        assert(stream_playback_audio_peek(audio, repeated.data(), 173) == count);
        assert(std::equal(scratch.begin(), scratch.begin() + 2 * count, repeated.begin()));
        assert(stream_playback_audio_written(audio) == written);
        const unsigned accepted = (count + 1) / 2;
        for (unsigned i = 0; i < accepted; i++) {
            const int16_t value = scratch[2 * i];
            assert(scratch[2 * i + 1] == -value);
            largestStep = std::max(largestStep, (unsigned)std::abs(value - previous));
            crossings += previous < 0 && value >= 0;
            previous = value;
        }
        assert(stream_playback_audio_commit(audio, accepted) == 0);
        written += accepted;
        const int64_t position = stream_playback_audio_position(audio, written);
        assert(position > last);
        last = position;
    };
    pump(((reserve + packet - 1) / packet) * packet, false, (unsigned)pts(reserve));
    assert(stream_playback_audio_peek(audio, scratch.data(), 16) == 16);
    for (unsigned i = 0; i < 16; ++i) assert(scratch[2 * i] == Tone::sample(i));
    const unsigned burst = reserve + 48000;
    maxRequestedTempo = maxAppliedTempo = 1000;
    while (written < reserve + 24000) { pump(burst + (unsigned)written, true, (unsigned)pts(reserve)); consume(); }
    const auto saved = last - pts(written);
    const double pitch = crossings * 48000.0 / written;
    std::fprintf(stderr, "catchup packet=%u reserve=%u saved_us=%lld dsp=%u pitch=%.1f peak_step=%u\n", packet, reserve,
                 (long long)saved, dspRuns - startDsp, pitch, largestStep);
    assert(dspRuns > startDsp && maxRequestedTempo == 1600 && maxAppliedTempo == 1600);
    assert(saved > 265000 && saved < 325000 && pitch > 670 && pitch < 730 && largestStep < 3300);

    // Повышение цели защищает доступный запас, уже подготовленный PCM не переписывается.
    const unsigned raisedTargetUs = (unsigned)(pts(burst + written) - last) + 1000;
    const unsigned beforeDsp = dspRuns, beforeResample = resampleRuns;
    for (unsigned step = 0; step < 150; ++step) {
        pump(burst + (unsigned)written, true, raisedTargetUs);
        consume();
    }
    assert(dspRuns == beforeDsp && resampleRuns == beforeResample);
    const unsigned inputFrames = tone.next;
    stream_playback_audio_finish(audio);
    while (!stream_playback_audio_empty(audio)) {
        assert(stream_playback_audio_prepare(audio) == 0);
        consume();
    }
    assert(last == pts(inputFrames));
    stream_playback_audio_destroy(audio);
}

void testResamplingRate(unsigned packet, int64_t excess, int tempo, int64_t floorAge = -1) {
    auto* audio = stream_playback_audio_create_direct(0, 100, packet, &packet,
        [](void* arg, const uint8_t*, size_t, int16_t* pcm) {
            unsigned frames = *static_cast<unsigned*>(arg);
            std::fill_n(pcm, frames * 2, 1);
            return (int)frames;
        }, destroy);
    assert(audio);
    const uint8_t input = 1;
    const int64_t period = (int64_t)packet * 1000 / 48;
    const unsigned beforeDsp = dspRuns;
    maxRequestedTempo = maxAppliedTempo = 1000;
    assert(!preparePush(audio, period, 0, packet, false));
    assert(stream_playback_audio_feed_push(audio, 0, &input, 1) == 0);
    assert(stream_playback_audio_commit(audio, packet) == 0);
    for (int i = 1; i <= 100; ++i) {
        const int64_t played = i * period;
        assert(!preparePush(audio, played + 50000 + excess, 0, packet, true, played, 50000, 0, floorAge));
        assert(stream_playback_audio_feed_push(audio, played, &input, 1) == 0);
        assert(stream_playback_audio_commit(audio, stream_playback_audio_buffered(audio)) == 0);
    }
    const auto written = stream_playback_audio_written(audio);
    const unsigned wanted = std::min(tempo, 1020);
    assert(stream_playback_audio_position(audio, written) == 101 * period);
    assert(std::abs((int64_t)written - (packet + 100000 * packet / wanted)) <= 1);
    assert(dspRuns == beforeDsp && maxRequestedTempo == stream_catchup::tempo(excess) && std::abs(maxAppliedTempo - (int)wanted) <= 1);
    stream_playback_audio_destroy(audio);
}

void testQueuedGain() {
    auto* audio = makeAudio();
    const uint8_t input = 1;
    constexpr int64_t live = 2500000;
    unsigned queued = 0;
    int64_t pts = 0;
    for (unsigned i = 0; i < 500; ++i, pts += 1250) {
        assert(!preparePush(audio, live, 0, 60, true, 0, 2000000, queued));
        assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
        const unsigned n = stream_playback_audio_buffered(audio);
        assert(!stream_playback_audio_commit(audio, n));
        queued += n;
    }
    assert(pts - queued * 1000 / 48 > 10000);
    for (int64_t played : {0, -1}) {
        for (unsigned i = 0; i < 40; ++i, pts += 1250) {
            const auto floorAge = i < 20 ? -1 : 0;
            const auto target = i < 20 ? 2490000 : 2460000; // При свежей просадке 30 из 40 мс защищены.
            assert(!preparePush(audio, live, 0, 60, true, played, target, queued, floorAge));
            assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
            assert(stream_playback_audio_buffered(audio) == 60);
            assert(!stream_playback_audio_commit(audio, 60));
            queued += 60;
        }
    }
    assert(stream_playback_audio_written_pts(audio) == pts);
    stream_playback_audio_destroy(audio);
}

void testEnvelope() {
    using Envelope = StreamAudioEnvelope;
    Envelope envelope;
    assert(envelope.gain(0) == 1.0f && envelope.commit(60) == 0);
    envelope.rise();
    assert(envelope.gain(0) == 0.0f && envelope.gain(95) == 1.0f);
    for (unsigned i = 1; i < Envelope::frames; ++i) assert(envelope.gain(i) > envelope.gain(i - 1));
    const float attack = envelope.gain(27);
    assert(envelope.commit(27) == 27 && envelope.gain(0) == attack);
    assert(envelope.commit(0) == 0 && envelope.gain(0) == attack);
    assert(envelope.commit(69) == 69 && !envelope.active());
    assert(Envelope::tailGain(1, 96) == 0.0f && Envelope::tailGain(96, 96) == 1.0f);
}

void testDevice(ma_backend backend, bool timed = false) {
    auto* audio = makeAudio();
    if (timed) assert(!preparePush(audio, -1, 0, 180 * 60, 0));
    StreamAudioOutput output;
    std::mutex lock;
    StreamAudioOutput::Position position;
    std::atomic<bool> ready{false}, forceStall{false}, ended{false};
    int16_t firstSample = 0, lastSample = 0;
    bool fadedRestart = false, steadyFull = false;
    unsigned samples = 0, measured = 0, diagnosedGaps = 0, diagnosedRecoveries = 0;
    assert(output.start(1, backend, nullptr, [&](StreamAudioOutput& device) {
        if (forceStall.exchange(false)) {
            std::this_thread::sleep_for(milliseconds(80));
#ifdef TEST_DIRECT_AUDIO_WRITES
            writeFaults = 2;
#endif
        }
        std::lock_guard guard(lock);
        const auto previous = position;
        position = device.render(audio, clockUs(), true, ended, 1);
        if (position.gaps > previous.gaps) {
            if (backend != ma_backend_pulseaudio) assert(firstSample == 0);
            fadedRestart = true;
        }
    }, [&](bool active) { ready = active; }, [&](bool, const int16_t* pcm, unsigned frames, int64_t, bool) {
        firstSample = pcm[0]; lastSample = pcm[(frames - 1) * 2];
        steadyFull |= lastSample == 64;
    }, timed ? StreamAudioOutput::Timing([&](const stream_latency_sample& data) {
        assert(data.written >= data.prepared);
        ++samples; measured += data.output >= data.written;
    }) : StreamAudioOutput::Timing{}, timed ? StreamAudioOutput::Diagnostic([&](const stream_latency_event& e) {
        diagnosedGaps += e.kind == STREAM_LATENCY_UNDERRUN;
        diagnosedRecoveries += e.kind == STREAM_LATENCY_AUDIO_RECOVERED;
        if (e.kind == STREAM_LATENCY_PCM_WAITING && e.reason == 1) ++emptyWithPcm;
    }) : StreamAudioOutput::Diagnostic{}));
    for (int i = 0; i < 200 && !ready; i++) std::this_thread::sleep_for(milliseconds(10));
    assert(ready);
    assert(output.capacityFrames() > 0);
    assert(output.initialReserve() > 0);
    if (backend != ma_backend_wasapi) assert(output.initialReserve() <= 40 * StreamAudioOutput::framesPerMs);
    uint8_t input = 64;
    int64_t pts = 0;
    auto feed = [&] {
        stream_latency_sample timing{};
        timing.source.present = timed && !(pts % 50000); timing.pts = pts;
        if (timed) assert(!stream_playback_audio_feed_push_timed(audio, pts, &input, 1, &timing, 0));
        else assert(!stream_playback_audio_feed(audio, pts, &input, 1));
    };
    for (int i = 0; i < 120; i++, pts += 1250) feed();
    output.wake();
    const auto wait = [&](auto predicate) {
        for (int i = 0; i < 400; ++i) {
            { std::lock_guard guard(lock); if (predicate()) return; }
            std::this_thread::sleep_for(milliseconds(5));
        }
        assert(false && "direct audio device did not reach expected playback state");
    };
    wait([&] { return position.frames > 0; });
    forceStall = true; output.wake();
    wait([&] { return position.gaps > 0; });
    {
        std::lock_guard guard(lock);
        for (int i = 0; i < 60; i++, pts += 1250) feed();
        stream_playback_audio_finish(audio);
        ended = true;
    }
    output.wake();
    wait([&] { return !position.draining && position.frames == 180 * 60; });
    output.stop();
    assert(output.capacityFrames() == 0);
    assert(stream_playback_audio_empty(audio));
    assert(position.frames == 180 * 60);
    assert(steadyFull && fadedRestart);
    if (timed) {
        assert(samples && measured && diagnosedGaps && diagnosedRecoveries);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio device timing passed samples=%u measured=%u gaps=%u recovered=%u",
                   samples, measured, diagnosedGaps, diagnosedRecoveries);
    }
    if (backend != ma_backend_pulseaudio) assert(emptyWithPcm > 0 && lastSample == 0);
#ifdef TEST_DIRECT_AUDIO_WRITES
    assert(zeroWrites == 1 && partialWrites == 1);
#endif
    stream_playback_audio_destroy(audio);
}

#ifdef TEST_DIRECT_AUDIO_WRITES
enum class PulseTest { saturated, paced, source, soak, shortStream };

void testPulseStress(PulseTest scenario, const char* pcmPath, bool timed = false) {
    struct Marker {
        uint32_t next = 7;
        static int decode(void* arg, const uint8_t*, size_t, int16_t* pcm) {
            auto& marker = *static_cast<Marker*>(arg);
            for (unsigned i = 0; i < 60; ++i) {
                marker.next = marker.next * 1664525u + 1013904223u;
                const int16_t value = (int16_t)(4096 + (marker.next >> 20));
                pcm[2 * i] = marker.next & 0x80000 ? value : -value;
                pcm[2 * i + 1] = -pcm[2 * i];
            }
            return 60;
        }
    } marker;
    constexpr unsigned intervalFrames = 48000;
    const unsigned stallCount = scenario == PulseTest::shortStream || scenario == PulseTest::soak ? 0
        : scenario == PulseTest::source ? 6 : 10;
    const unsigned duration = scenario == PulseTest::shortStream ? 0 : scenario == PulseTest::soak ? 60 : stallCount + 1;
    const unsigned total = duration * intervalFrames + 60;
    auto* audio = stream_playback_audio_create_direct(0, 100, 60, &marker, Marker::decode, destroy);
    assert(audio && !preparePush(audio, -1, 0, 2880, 0));
    StreamAudioOutput output;
    StreamAudioOutput::Position position;
    unsigned fed = 0, stalls = 0;
    int64_t releaseAt = 0, recoveryMax = 0, startedAt = 0, refEnd = 0;
    uint64_t referenced = 0;
    unsigned samples = 0, measured = 0, diagnosedGaps = 0, diagnosedRecoveries = 0;
    int64_t previousWake = 0, maxWake = 0;
    std::atomic<bool> done{false}, fault{false};
    bool ended = false, started = false, sawDrain = false;
    std::vector<int16_t> pcm;
    if (pcmPath) {
        pcm.reserve(total * 2);
        writtenPcm = &pcm;
    }
    assert(output.start(5, ma_backend_pulseaudio, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        const auto wake = clockUs();
        if (previousWake && !releaseAt) maxWake = std::max(maxWake, wake - previousWake);
        previousWake = wake;
        const uint64_t written = stream_playback_audio_written(audio);
        if (stalls < stallCount && position.frames >= (stalls + 1) * intervalFrames) {
            assert(!releaseAt && position.gaps == stalls);
            ++stalls;
            if (scenario == PulseTest::source) {
                releaseAt = clockUs() + 85000;
            } else {
                std::this_thread::sleep_for(milliseconds(65 + (stalls % 3) * 5));
                releaseAt = clockUs();
            }
        }
        const unsigned demand = position.inputLimit ? position.inputLimit : output.initialReserve();
        const unsigned live = (unsigned)std::min<int64_t>(total, 1920 + (clockUs() - startedAt) * 48 / 1000);
        const auto needPcm = [&] {
            if (scenario == PulseTest::saturated || scenario == PulseTest::shortStream) return fed < written + 2880;
            if (scenario == PulseTest::source && clockUs() < releaseAt) return false;
            return fed + 60 <= live && stream_playback_audio_buffered(audio) + position.deviceFrames < demand;
        };
        for (const uint8_t input = 1; fed < total && needPcm(); fed += 60) {
            const int64_t pts = (int64_t)fed * 1000 / 48;
            if (timed && !(pts % STREAM_LATENCY_PERIOD_US)) {
                stream_latency_sample timing{};
                timing.source.present = 1; timing.pts = pts;
                assert(!stream_playback_audio_feed_push_timed(audio, pts, &input, 1, &timing, 0));
            } else assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
        }
        if (fed == total && !ended) { stream_playback_audio_finish(audio); ended = true; }
        const auto previous = position;
        position = device.render(audio, clockUs(), true, ended, 1);
        assert(position.frames >= previous.frames && position.frames <= position.playLimit);
        assert(position.playLimit <= stream_playback_audio_written(audio));
        if (position.gaps != previous.gaps) {
            if (!releaseAt) DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio stress unexpected underrun fed=%u written=%llu "
                                        "played=%llu queue=%u demand=%u", fed, (unsigned long long)written,
                                        (unsigned long long)position.frames, position.deviceFrames, position.inputLimit);
            assert(releaseAt && clockUs() >= releaseAt && position.gaps == previous.gaps + 1);
            recoveryMax = std::max(recoveryMax, clockUs() - releaseAt);
            releaseAt = 0;
        }
        sawDrain |= position.draining;
        if (!position.draining && position.frames == total) done = true;
    }, [&](bool active) {
        if (active && !started) { started = true; startedAt = clockUs(); }
        else if (!active && !done) fault = true;
    }, [&](bool, const int16_t*, unsigned frames, int64_t first, bool) {
        assert(first >= refEnd);
        refEnd = first + frames * 1000 / 48;
        referenced += frames;
    }, timed ? StreamAudioOutput::Timing([&](const stream_latency_sample& data) {
        assert(data.written >= data.prepared);
        ++samples; measured += data.output >= data.written;
    }) : StreamAudioOutput::Timing{}, timed ? StreamAudioOutput::Diagnostic([&](const stream_latency_event& e) {
        diagnosedGaps += e.kind == STREAM_LATENCY_UNDERRUN;
        diagnosedRecoveries += e.kind == STREAM_LATENCY_AUDIO_RECOVERED;
    }) : StreamAudioOutput::Diagnostic{}));
    const auto deadline = steady_clock::now() + seconds(duration + 6);
    while (!done && !fault && steady_clock::now() < deadline) std::this_thread::sleep_for(milliseconds(5));
    output.stop();
    writtenPcm = nullptr;
    assert(done && !fault && sawDrain && stalls == stallCount && position.gaps == stalls && !releaseAt);
    assert(recoveryMax < 100000 && position.frames == total);
    assert(referenced <= total);
    if (timed) assert(samples && measured && diagnosedGaps == stalls && diagnosedRecoveries == stalls);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio PulseAudio stress passed frames=%u stalls=%u max_recovery_us=%lld elapsed_us=%lld "
               "aec_reference_frames=%llu max_wake_us=%lld timed=%d samples=%u measured=%u",
               total, stalls, (long long)recoveryMax, (long long)(clockUs() - startedAt), (unsigned long long)referenced,
               (long long)maxWake, timed, samples, measured);
    if (pcmPath) {
        FILE* file = std::fopen(pcmPath, "wb");
        assert(file && pcm.size() == total * 2);
        assert(std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), file) == pcm.size());
        assert(std::fclose(file) == 0);
    }
    stream_playback_audio_destroy(audio);
}

void testPredictedTail() {
    StreamAudioOutput output;
    auto* audio = makeAudio();
    std::vector<int16_t> accepted;
    std::atomic<bool> done{false};
    assert(output.start(3, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        struct stream_audio_device_state snapshot{};
        snapshot.capacity = snapshot.writable = 1920;
        snapshot.period = 480; snapshot.queue_known = 1; snapshot.played = -1; snapshot.route = "test";
        testSnapshot = &snapshot;
        stream_playback_audio_push_state control{};
        control.realtime = 1; control.input_limit_frames = 3840;
        control.policy = stream_live_policy::audio;
        assert(!stream_playback_audio_prepare_push(audio, &control));
        const uint8_t input = 64;
        for (int64_t pts = 0; pts < 10000; pts += 1250) assert(stream_playback_audio_feed_push(audio, pts, &input, 1) == 0);
        device.render(audio, clockUs(), true, false, 1, 10000, 0);
        assert(accepted.size() == 480 && accepted.back() == 64);
        accepted.clear();

        // Драйвер ещё играет последние 12 сэмплов, в SPSC больше нет медиа.
        snapshot.queued = 12;
        const int64_t late = clockUs() + 1600;
        writeFaults = 2;
        assert(device.render(audio, late, true, false, 1, 10000, 0).gaps == 0);
        assert(accepted.empty() && stream_playback_audio_written(audio) == 480);
        device.render(audio, late + 10, true, false, 1, 10000, 0);
        assert(accepted.size() == 23 && accepted.front() == 64);
        snapshot.queued = 35;
        auto position = device.render(audio, late + 20, true, false, 1, 10000, 0);
        assert(accepted.size() == 468 && position.deviceFrames == 480 && position.mediaDeviceFrames == 12);
        assert(accepted.front() == 64); // Стык первого синтетического кадра с последним медиа.
        assert(stream_playback_audio_written_pts(audio) == 10000 && !stream_playback_audio_buffered(audio));
        accepted.clear();

        // Возврат на месте. Даже первая частичная запись продвигает медиа, приставки нет.
        const uint8_t next = 100;
        assert(stream_playback_audio_feed_push(audio, 10000, &next, 1) == 0);
        assert(stream_playback_audio_feed_push(audio, 11250, &next, 1) == 0);
        snapshot.queued = 300;
        const auto before = stream_playback_audio_written(audio);
        writeFaults = 2;
        device.render(audio, late + 30, true, false, 1, 12500, 0);
        assert(accepted.empty() && stream_playback_audio_written(audio) == before);
        device.render(audio, late + 40, true, false, 1, 12500, 0);
        assert(accepted.size() == 23 && stream_playback_audio_written_pts(audio) == 10479);
        device.render(audio, late + 50, true, false, 1, 12500, 0);
        assert(accepted.size() == 120);
        assert(std::all_of(accepted.end() - 24, accepted.end(), [](int16_t sample) { return sample == 100; }));
        assert(stream_playback_audio_written(audio) == before + accepted.size() && stream_playback_audio_written_pts(audio) == 12500);
        testSnapshot = nullptr;
        done = true;
    }, [](bool) {}, [&](bool, const int16_t* pcm, unsigned frames, int64_t, bool) {
        for (unsigned i = 0; i < frames; ++i) accepted.push_back(pcm[i * 2]);
    }));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop();
    stream_playback_audio_destroy(audio);
}

void testDeadlineReserve() {
    StreamAudioOutput output;
    auto* audio = makeAudio();
    struct stream_audio_device_state state{};
    state.capacity = state.writable = STREAM_ALSA_DEADLINE_RING;
    state.period = 120; state.queue_known = state.deadline = 1; state.played = -1;
    testSnapshot = &state;
    std::atomic<bool> done{false};
    assert(output.start(6, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        assert(device.deadlineMode() && device.capacityFrames() == STREAM_ALSA_DEADLINE_RING);
        const uint8_t input = 64;
        for (int64_t pts = 0; pts < 25000; pts += 1250) assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
        int64_t now = clockUs() + 2000;
        const auto render = [&](int64_t at) { return device.render(audio, at, true, false, 1, 1000000, 0); };
        auto position = render(now);
        assert(position.deviceFrames == 90 && position.inputLimit == 570 && !position.gaps);
        state.queued = 61; state.output_delay = 71;
        position = render(now += 600);
        assert(position.deviceFrames == 61 && stream_playback_audio_written(audio) == 90);
        state.queued = 60; state.output_delay = 70;
        position = render(now += 25);
        assert(position.frames == 20 && position.deviceFrames == 90 && stream_playback_audio_written(audio) == 120);

        state.queued = state.output_delay = 0;
        state.underrun = 1;
        for (unsigned gap = 1; gap <= 3; ++gap) {
            position = render(now += 5000);
            assert(position.gaps == gap && position.deviceFrames == 90 && position.inputLimit == 570 && !position.catchup);
        }
        state.underrun = 0;
        position = render(now += 600);
        assert(position.gaps == 3 && position.deviceFrames == 90 && position.inputLimit == 570);
        done = true;
    }, [](bool) {}));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop(); testSnapshot = nullptr;
    stream_playback_audio_destroy(audio);
}

void testSharedWasapiReserve() {
    constexpr unsigned period = 480, capacity = 1056, floor = capacity + period;
    StreamAudioOutput output;
    auto* audio = makeAudio();
    struct stream_audio_device_state state{};
    state.capacity = state.writable = capacity; state.period = period;
    state.queue_known = state.wasapi_shared = 1; state.route = "Shared WASAPI";
    testSnapshot = &state;
    std::atomic<bool> done{false};
    assert(output.start(9, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        assert(device.initialReserve() == floor && device.effectiveTargetFrames(0) == floor);
        assert(device.effectiveTargetFrames(period) == floor && device.effectiveTargetFrames(1920) == 1920);
        const auto start = clockUs();
        int64_t pts = 0;
        auto fill = [&](unsigned target) {
            assert(!preparePush(audio, -1, state.queued, device.effectiveTargetFrames(target), false));
            const uint8_t sample = 64;
            while (stream_playback_audio_push_needs_input(audio)) {
                assert(!stream_playback_audio_feed_push(audio, pts, &sample, 1));
                pts += 1250;
            }
        };
        fill(1920);
        auto position = device.render(audio, start, true, false, 1, -1, 1920);
        assert(position.inputLimit == 1920 && position.deviceFrames == capacity);
        for (unsigned tick = 1; tick <= 20; ++tick) {
            const unsigned selected = tick % 2 ? period : 0;
            // Снятый WASAPI период уже покинул клиентскую очередь, но ещё не прозвучал.
            state.played = (tick - 1) * period;
            state.queued = (unsigned)(stream_playback_audio_written(audio) - tick * period);
            state.writable = capacity - state.queued;
            fill(selected);
            const auto time = start + tick * 10000;
            const auto ready = stream_playback_audio_buffered(audio);
            // Даже если writer проснулся на полный период позже, следующий PCM уже готов.
            assert(ready >= 2 * period);
            position = device.render(audio, time, true, false, 1, position.playedPts + 30000, selected);
            assert(!position.gaps && position.inputLimit == floor && position.mediaDeviceFrames == capacity);
            assert(position.deviceFrames == capacity + period);
            assert(stream_playback_audio_buffered(audio) >= period);
            assert(position.floorAgeUs >= 0);
        }
        done = true;
    }, [](bool) {}));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop(); testSnapshot = nullptr;
    stream_playback_audio_destroy(audio);
}

void testSharedWasapiCatchup() {
    constexpr unsigned period = 480, capacity = 1056, floor = capacity + period;
    StreamAudioOutput output;
    auto* audio = makeAudio();
    struct stream_audio_device_state state{};
    state.capacity = state.writable = capacity;
    state.period = period;
    state.queue_known = state.wasapi_shared = 1;
    testSnapshot = &state;
    std::atomic<bool> done{false};
    assert(output.start(10, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        stream_playback_audio_push_state control{};
        control.realtime = 1;
        control.policy = stream_live_policy::audio;
        control.input_limit_frames = floor;
        const auto start = clockUs();
        int64_t next = 0, lag = 0;
        const uint8_t sample = 29;
        unsigned refills = 0;
        // На входе уже накопилось 250 мс. Декодер работает до пробуждения WASAPI, по предыдущему padding.
        for (unsigned tick = 0; tick <= 1500; ++tick) {
            const int64_t elapsed = tick * 10000;
            control.live_pts_us = 250000 + elapsed;
            assert(!stream_playback_audio_prepare_push(audio, &control));
            while (next + 1250 <= control.live_pts_us && stream_playback_audio_push_needs_input(audio)) {
                assert(!stream_playback_audio_feed_push(audio, next, &sample, 1));
                next += 1250;
            }
            state.played = tick ? (tick - 1) * period : 0;
            state.queued = unsigned(stream_playback_audio_written(audio) - tick * period);
            state.writable = capacity - state.queued;
            auto position = device.render(audio, start + elapsed, true, false, 1, control.live_pts_us, 0);
            // На границе результата SoundTouch и обычного PCM peek возвращает только первый участок.
            // Как и штатный worker, повторяем только при нулевом ожидании, не продвигая часы устройства.
            while (device.immediateRender()) {
                const auto queued = unsigned(stream_playback_audio_written(audio) - tick * period);
                assert(queued > state.queued && queued <= capacity);
                if (!refills++) std::fprintf(stderr, "Shared WASAPI immediate refill tick=%u accepted=%u writable=%u buffered=%u\n",
                                             tick, queued - state.queued, state.writable, stream_playback_audio_buffered(audio));
                state.queued = queued;
                state.writable = capacity - queued;
                position = device.render(audio, start + elapsed, true, false, 1, control.live_pts_us, 0);
            }
            if (position.gaps || position.inputLimit != floor || position.mediaDeviceFrames != capacity)
                std::fprintf(stderr, "Shared WASAPI tick=%u queued=%u writable=%u remaining=%u gaps=%u limit=%u media=%u\n",
                             tick, state.queued, state.writable, stream_playback_audio_buffered(audio),
                             position.gaps, position.inputLimit, position.mediaDeviceFrames);
            assert(!position.gaps && position.inputLimit == floor && position.mediaDeviceFrames == capacity);
            control.device_frames = position.mediaDeviceFrames;
            control.input_limit_frames = position.prepareLimit();
            lag = control.live_pts_us - position.playedPts;
        }
        std::fprintf(stderr, "Shared WASAPI catchup 250ms remaining_us=%lld immediate_refills=%u\n", (long long)lag, refills);
        assert(lag >= 32000 && lag < 60000);
        done = true;
    }, [](bool) {}));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop();
    testSnapshot = nullptr;
    stream_playback_audio_destroy(audio);
}

void testWaveRtReserve() {
    constexpr unsigned period = 48, codecFrames = 60;
    StreamAudioOutput output;
    auto* audio = makeAudio();
    struct stream_audio_device_state state{};
    state.capacity = 3 * period; state.period = state.writable = period;
    state.queue_known = state.mixed = 1; state.route = "WaveRT";
    testSnapshot = &state;
    std::atomic<bool> done{false};
    assert(output.start(7, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        assert(device.initialReserve() == state.capacity + period);
        const int64_t start = clockUs();
        int64_t pts = 0;
        uint64_t submitted = 0, dmaEnds[2]{};
        StreamAudioOutput::Position position;
        const uint8_t input = 64;
        for (unsigned tick = 0; tick < 40; ++tick) {
            const auto written = stream_playback_audio_written(audio);
            if (tick) {
                assert(written - submitted == period);
                submitted += period;
                auto& end = dmaEnds[tick % 2];
                state.played = end; end = submitted;
                state.queued = (unsigned)(written - state.played);
            }
            const unsigned reserve = position.inputLimit ? position.inputLimit : device.initialReserve();
            assert(!preparePush(audio, -1, state.queued, reserve, 0));
            while (stream_playback_audio_push_needs_input(audio)) {
                assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
                pts += codecFrames * 1000 / 48;
            }
            position = device.render(audio, start + tick * 1000, true, false, 1, -1, 0);
            assert(!position.gaps && stream_playback_audio_written(audio) == submitted + period);
        }
        assert(position.deviceFrames == state.capacity);
        done = true;
    }, [](bool) {}));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop(); testSnapshot = nullptr;
    stream_playback_audio_destroy(audio);
}

void testPulseFixedReserve() {
    StreamAudioOutput output;
    auto* audio = makeAudio();
    struct stream_audio_device_state state{};
    state.capacity = 1920; state.period = 240; state.prebuffer = 1200; state.writable = 480;
    state.queue_known = 1; state.played = -1; state.underrun_frame = -1;
    testSnapshot = &state;
    std::atomic<bool> done{false};
    assert(output.start(8, ma_backend_null, nullptr, [&](StreamAudioOutput& device) {
        if (done) return;
        const uint8_t input = 1;
        const auto limit = state.prebuffer;
        assert(device.initialReserve() == limit);
        const auto render = [&](int64_t now) { return device.render(audio, now, true, false, 1, 1000000, 0); };
        for (int64_t pts = 0; pts < 25000; pts += 1250) {
            assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
            assert(render(clockUs()).inputLimit == limit);
            if (pts < 23750) assert(!stream_playback_audio_written(audio));
        }
        assert(stream_playback_audio_written(audio) == 480);
        state.writable = 0;
        state.playing = 1;
        const auto floorAt = clockUs();
        const auto floor = device.render(audio, floorAt, true, false, 1, 0, 0);
        assert(floor.playedPts == 0 && floor.floorAgeUs == 0);
        auto above = device.render(audio, floorAt + 499999, true, false, 1, 30000, 0);
        assert(above.floorAgeUs == 499999 && stream_catchup::recently_low(above.floorAgeUs));
        above = device.render(audio, floorAt + 500000, true, false, 1, 30000, 0);
        assert(above.floorAgeUs == 500000 && !stream_catchup::recently_low(above.floorAgeUs));
        above = device.render(audio, floorAt + 500001, true, false, 1, 30000, 480);
        assert(above.floorAgeUs == -1);
        device.render(audio, floorAt + 500002, true, false, 1, 30000, 0);
        for (unsigned i = 1; i <= 3; ++i) {
            const auto now = floorAt + 500002 + i * 2000;
            state.playing = 0; state.underrun = 1; state.underrun_at = now - 1000;
            auto position = render(now);
            assert(position.inputLimit == limit && !position.catchup);
            state.playing = 1; state.underrun = 0; state.resumed_at = now;
            position = render(now);
            assert(position.inputLimit == limit && position.gaps == i && position.catchup);
        }
        state.queue_known = 0;
        assert(!render(clockUs()).catchup);
        done = true;
    }, [](bool) {}));
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(done);
    output.stop(); testSnapshot = nullptr;
    stream_playback_audio_destroy(audio);
}

void testDeadlinePaced(const char* hw, unsigned seconds, bool injectStall, bool preferAlsa = false, const char* sink = nullptr) {
    emulateDeadline = !hw && !preferAlsa;
    ma_device_id selected{};
    if (hw) {
        assert(strlen(hw) < sizeof(selected.alsa));
        std::strcpy(selected.alsa, hw);
    }
    if (sink) {
        assert(strlen(sink) < sizeof(selected.pulse));
        std::strcpy(selected.pulse, sink);
    }
    const ma_backend backend = preferAlsa ? ma_backend_pulseaudio : hw ? ma_backend_alsa : ma_backend_null;
    StreamAudioOutput output;
    auto* audio = makeAudio();
    assert(!preparePush(audio, -1, 0, 2880, 0));
    std::atomic<bool> ready{false}, ended{false}, wrongOutput{false}, stall{false};
    std::atomic<uint64_t> played{0};
    unsigned gaps = 0, maxQueue = 0, recoveries = 0, emptyWithReady = 0;
    std::vector<uint64_t> delays;
    delays.reserve(seconds * 20 + 10);
    assert(output.start(7, backend, hw || sink ? &selected : nullptr, [&](StreamAudioOutput& device) {
        if (!device.deadlineMode()) { wrongOutput = true; return; }
        if (stall.exchange(false)) std::this_thread::sleep_for(milliseconds(20));
        const auto position = device.render(audio, clockUs(), true, ended, 1);
        maxQueue = std::max(maxQueue, position.deviceFrames);
        gaps = position.gaps; played = position.frames;
    }, [&](bool active) { ready = active; }, {}, [&](const stream_latency_sample& sample) {
        if (sample.output >= sample.written) delays.push_back(sample.output - sample.written);
    }, [&](const stream_latency_event& event) {
        recoveries += event.kind == STREAM_LATENCY_AUDIO_RECOVERED;
        emptyWithReady += event.kind == STREAM_LATENCY_PCM_WAITING && event.reason == 1;
    }, preferAlsa || hw));
    for (int i = 0; i < 200 && !ready; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(ready);
    std::this_thread::sleep_for(milliseconds(5));
    assert(!wrongOutput);
    const uint8_t input = 64;
    const auto start = steady_clock::now();
    const unsigned packets = seconds * 800;
    // Задержка прихода повторяется пачками, но общий темп остаётся 48 кГц.
    for (unsigned i = 0; i < packets; ++i) {
        if (i >= 16) std::this_thread::sleep_until(start + microseconds((i - 16) * 1250 + (i % 80 == 40 ? 5000 : 0)));
        stream_latency_sample timing{};
        timing.pts = int64_t(i) * 1250; timing.source.present = i % 40 == 0;
        assert(!stream_playback_audio_feed_push_timed(audio, timing.pts, &input, 1, &timing, 0));
        if (injectStall && i == packets / 2) stall = true;
        output.wake();
        assert(!wrongOutput);
    }
    stream_playback_audio_finish(audio); ended = true; output.wake();
    for (int i = 0; i < 400 && played < packets * 60; ++i) std::this_thread::sleep_for(milliseconds(5));
    output.stop();
    assert(!wrongOutput && stream_playback_audio_empty(audio) && played == packets * 60);
    assert(maxQueue && maxQueue <= STREAM_ALSA_DEADLINE_RING);
    assert(recoveries == gaps);
    if (injectStall) assert(gaps > 0);
    std::sort(delays.begin(), delays.end());
    const auto p95 = delays.empty() ? 0 : delays[(delays.size() * 95 - 1) / 100];
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "ALSA deadline paced completed seconds=%u played_frames=%llu max_queued_frames=%u "
               "underruns=%u recovered=%u empty_with_ready=%u timed=%zu output_p95_us=%llu",
               seconds, (unsigned long long)played.load(), maxQueue, gaps, recoveries, emptyWithReady, delays.size(), (unsigned long long)p95);
    stream_playback_audio_destroy(audio);
    emulateDeadline = false;
}
#endif

#if defined(__linux__) || defined(_WIN32)
void testExtraReserve(ma_backend backend) {
    const unsigned extra = 800 * StreamAudioOutput::framesPerMs;
    StreamAudioOutput output;
    auto* audio = makeAudio();
    std::mutex lock;
    StreamAudioOutput::Position position;
    unsigned requested = extra;
    std::atomic<bool> ready{false};
    assert(output.start(2, backend, nullptr, [&](StreamAudioOutput& device) {
        std::lock_guard guard(lock);
        position = device.render(audio, clockUs(), true, false, 0, -1, requested);
    }, [&](bool active) { ready = active; }));
    const auto wait = [&](auto predicate) {
        for (int i = 0; i < 400; ++i) {
            { std::lock_guard guard(lock); if (predicate()) return; }
            std::this_thread::sleep_for(milliseconds(5));
        }
        assert(false && "direct audio reserve did not reach expected state");
    };
    wait([&] { return ready.load(); });
    int64_t pts = 0;
    const auto feed = [&](unsigned packets) {
        const uint8_t input = 1;
        std::lock_guard guard(lock);
        for (unsigned i = 0; i < packets; ++i, pts += 1250) assert(stream_playback_audio_feed_push(audio, pts, &input, 1) == 0);
        output.wake();
    };
    const auto select = [&](unsigned frames) {
        std::lock_guard guard(lock);
        requested = frames;
        output.wake();
    };
    const unsigned initial = output.initialReserve();
    feed(80);
    wait([&] { return position.inputLimit == extra && !stream_playback_audio_written(audio); });
    select(0);
    unsigned base = 0;
    wait([&] {
        if (!position.frames) return false;
        base = position.inputLimit;
        return base == initial;
    });
    select(extra);
    uint64_t written = 0;
    wait([&] {
        written = stream_playback_audio_written(audio);
        // PulseAudio оставляет хвост короче порции внутри prebuffer до следующей подкачки.
        const unsigned tailLimit = backend == ma_backend_pulseaudio ? base : 1;
        return position.inputLimit == extra && position.deviceFrames < tailLimit;
    });
    feed(660);
    wait([&] { return stream_playback_audio_written(audio) > written && !position.gaps; });
    select(0);
    wait([&] { return position.inputLimit == base && !position.gaps; });
    output.stop();
    stream_playback_audio_destroy(audio);
}
#endif

#ifdef _WIN32
/* Реальное shared-устройство, без слышимого выхода. Producer выдаёт пакеты порциями
 * раз в 17 мс, то есть его callbacks намеренно не совпадают с периодом WASAPI. */
void testWasapiLowReserve() {
    StreamAudioOutput output;
    auto* audio = makeAudio();
    std::mutex lock;
    const HANDLE demand = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    constexpr DWORD highResolution = 0x00000002;
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
    assert(demand && timer);
    const HANDLE events[] = {demand, timer};
    StreamAudioOutput::Position position;
    unsigned selected = 40 * StreamAudioOutput::framesPerMs;
    int64_t pts = 0, live = -1;
    std::atomic<bool> ready{false};
    assert(output.start(10, ma_backend_wasapi, nullptr, [&](StreamAudioOutput& device) {
        std::lock_guard guard(lock);
        const auto previous = position;
        const auto buffered = stream_playback_audio_buffered(audio);
        const auto written = stream_playback_audio_written(audio);
        position = device.render(audio, clockUs(), true, false, 0, live, selected);
        // В реальном плеере запись будит producer, а не ждёт прихода следующей пачки из сети.
        if (stream_playback_audio_written(audio) != written || previous.catchup != position.catchup ||
            previous.inputLimit != position.inputLimit || (buffered + previous.mediaDeviceFrames >= previous.inputLimit &&
            buffered + position.mediaDeviceFrames < position.inputLimit)) assert(SetEvent(demand));
    }, [&](bool active) { ready = active; }));
    for (unsigned i = 0; i < 400 && !ready; ++i) std::this_thread::sleep_for(milliseconds(5));
    assert(ready && output.initialReserve() > 480);
    assert(output.effectiveTargetFrames(0) == output.initialReserve());
    constexpr unsigned batchMs = 17;
    constexpr unsigned settings[] = {1920, 480, 0, 480, 1920};
    constexpr unsigned stages[] = {0, 35, 155, 275, 395, 455};
    const auto start = steady_clock::now();
    unsigned batch = 0, stage = 0;
    std::unique_lock guard(lock);
    for (;;) {
        const auto elapsed = duration_cast<microseconds>(steady_clock::now() - start).count();
        const auto due = unsigned(elapsed / (1000 * batchMs));
        const auto before = stream_playback_audio_buffered(audio);
        if (due >= batch) {
            live = int64_t(due) * batchMs * 1000 + 48000;
            batch = due + 1;
            if (due >= stages[stage + 1]) {
                std::fprintf(stderr, "Shared WASAPI low reserve selected=%u effective=%u frames=%llu gaps=%u\n",
                             selected, position.inputLimit, (unsigned long long)position.frames, position.gaps);
                assert(position.inputLimit == output.effectiveTargetFrames(selected) && position.frames > 480 && !position.gaps);
                if (++stage == std::size(settings)) break;
                selected = settings[stage];
                output.wake();
            }
        }
        const auto target = output.effectiveTargetFrames(selected);
        const auto written = stream_playback_audio_written(audio);
        const auto unplayed = unsigned(written - std::min(written, position.frames));
        assert(!preparePush(audio, live, position.mediaDeviceFrames, target, position.catchup,
                            position.playedPts, target * 1000 / 48, unplayed, position.floorAgeUs));
        const uint8_t input = 0;
        while (pts <= live && stream_playback_audio_push_needs_input(audio)) {
            assert(!stream_playback_audio_feed_push(audio, pts, &input, 1));
            pts += 1250;
        }
        if (stream_playback_audio_buffered(audio) > before) output.wake();
        const auto remaining = start + milliseconds(batch * batchMs) - steady_clock::now();
        LARGE_INTEGER deadline{};
        deadline.QuadPart = -std::max<int64_t>(1, duration_cast<nanoseconds>(remaining).count() / 100);
        assert(SetWaitableTimer(timer, &deadline, 0, nullptr, nullptr, FALSE));
        guard.unlock();
        assert(WaitForMultipleObjects(2, events, FALSE, 1000) <= WAIT_OBJECT_0 + 1);
        guard.lock();
    }
    guard.unlock();
    output.stop();
    CloseHandle(timer);
    CloseHandle(demand);
    stream_playback_audio_destroy(audio);
}
#endif
}

int main(int argc, char** argv) {
    debug_set_level(DEBUG_LEVEL_INFO);
    debug_enable_console(1);
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
    debug_set_log_hook(logHook);
    testPcmUnderrun(); testMixedGapTimeline(); testPreparationLimit(); testMixedReserveReduction();
    testHistoryGain(); testMixedLive(); testMixedAlsaGap(); testMixedPrepareAhead(); testMixedRetireDuringRender();
    testMixedDmaRecovery(); testMixedAlsaRestart();
    if (argc > 1 && !std::strcmp(argv[1], "--mixed-live")) return 0;
    testCommit(); testRealtimeRecovery(); testRealtimeDsp(); testRealtimeReserveReduction();
    testRealtimeOneFrameGain(0); testRealtimeOneFrameGain(1000); testRealtimeOwnerPolicy();
    testStartupAndConcealment(); testLatencyMarker(); testMixedLatencyMarkerAndTarget(); testOpus(); testEnvelope();
    testAdvanceBeforeFirstOutput(); testVadPlayback();
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_TRACE);
    testHybrid(60, 960); testHybrid(960, 960); testHybrid(60, 38400);
    testResamplingRate(60, 30000, 1000, 499999); testResamplingRate(60, 30000, 1200, 500000);
    testResamplingRate(960, 90000, 1400, 0); testResamplingRate(960, 150000, 1600); testQueuedGain();
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
#ifdef __linux__
#ifdef TEST_DIRECT_AUDIO_WRITES
    if (argc > 1 && !std::strcmp(argv[1], "--alsa-preference")) {
        const unsigned seconds = argc > 2 ? (unsigned)std::strtoul(argv[2], nullptr, 10) : 12;
        assert(seconds > 0 && seconds <= 600);
        testDeadlinePaced(nullptr, seconds, false, true, argc > 3 ? argv[3] : nullptr);
        return 0;
    }
    if (argc > 1 && (!std::strcmp(argv[1], "--alsa-deadline") || !std::strcmp(argv[1], "--alsa-deadline-sim"))) {
        const bool simulate = !std::strcmp(argv[1], "--alsa-deadline-sim");
        const int timeArg = simulate ? 2 : 3;
        const unsigned seconds = argc > timeArg ? (unsigned)std::strtoul(argv[timeArg], nullptr, 10) : 12;
        assert(seconds > 0 && seconds <= 600 && (simulate || argc > 2));
        const bool stall = argc > timeArg + 1 && !std::strcmp(argv[timeArg + 1], "--stall");
        testDeadlinePaced(simulate ? nullptr : argv[2], seconds, stall);
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--pulse-stress")) {
        testPulseStress(PulseTest::saturated, argc > 2 ? argv[2] : nullptr);
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--pulse-paced")) {
        testPulseStress(PulseTest::paced, argc > 2 ? argv[2] : nullptr);
        return 0;
    }
    if (argc > 1 && (!std::strcmp(argv[1], "--pulse-source") || !std::strcmp(argv[1], "--pulse-source-timing"))) {
        testPulseStress(PulseTest::source, argc > 2 ? argv[2] : nullptr, !std::strcmp(argv[1], "--pulse-source-timing"));
        return 0;
    }
    if (argc > 1 && (!std::strcmp(argv[1], "--pulse-soak") || !std::strcmp(argv[1], "--pulse-soak-timing"))) {
        testPulseStress(PulseTest::soak, argc > 2 ? argv[2] : nullptr, !std::strcmp(argv[1], "--pulse-soak-timing"));
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--pulse-short")) {
        testPulseStress(PulseTest::shortStream, argc > 2 ? argv[2] : nullptr);
        return 0;
    }
#endif
    ma_backend backend = ma_backend_null;
    if (argc > 1 && !std::strcmp(argv[1], "--pulse")) backend = ma_backend_pulseaudio;
    bool timed = argc > 1 && !std::strcmp(argv[1], "--alsa-timing");
    if (timed || (argc > 1 && !std::strcmp(argv[1], "--alsa"))) backend = ma_backend_alsa;
    testDevice(backend, timed);
    testExtraReserve(backend);
#ifdef TEST_DIRECT_AUDIO_WRITES
    testPredictedTail();
    testDeadlineReserve();
    testWaveRtReserve();
    testSharedWasapiReserve();
    testSharedWasapiCatchup();
    testPulseFixedReserve();
#endif
#elif defined(_WIN32)
    if (argc > 1 && !std::strcmp(argv[1], "--wasapi-low-reserve")) testWasapiLowReserve();
    if (argc > 1 && !std::strcmp(argv[1], "--wasapi")) {
        testDevice(ma_backend_wasapi);
        testExtraReserve(ma_backend_wasapi);
    }
#endif
}
