#include "usb_publish_worker.h"
#include "usb_amf_recovery.h"
#include "usb_gpu_video.h"
#include "usb_jpeg_queue.h"
#include "stream_key_schedule.h"
#include "stream_video_stripes.h"
#include "../../../src/call/call_video_playout.h"
#include <QScopeGuard>
#include <QThreadPool>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <optional>
#include <thread>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/frame.h>
}
namespace {
void freeSurface(AVFrame* frame) { av_frame_free(&frame); }
using Surface = std::shared_ptr<AVFrame>;
struct PreviewFrame { UsbCamera::Frame frame; std::vector<Surface> surfaces; };

using Job = UsbCamera::JpegQueue::Part;
// Считаем полные JPEG до замены ожидающего кадра. Первые восемь интервалов выделены
// отдельно, чтобы секундное среднее не скрыло смену частоты при настройке выдержки.
struct JpegCadence {
    UsbCamera::Frame first;
    int64_t previous = 0, longest = 0;
    unsigned intervals = 0;
    bool startup = true;
    void received(UsbCamera::Frame frame, int fps) {
        if (!first.number) { first = frame; previous = frame.pts; return; }
        longest = std::max(longest, frame.pts - previous);
        previous = frame.pts;
        const auto elapsed = frame.pts - first.pts;
        ++intervals;
        if (elapsed <= 0 || (startup ? intervals < 8 : elapsed < 1000000)) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU JPEG input startup=%d requested_fps=%d complete_fps=%.1f "
            "frames=%llu..%llu intervals=%u avg_gap_us=%lld max_gap_us=%lld",
            int(startup), fps, intervals*1000000.0/elapsed, (unsigned long long)first.number, (unsigned long long)frame.number,
            intervals, (long long)(elapsed/intervals), (long long)longest);
        first = frame; longest = 0; intervals = 0; startup = false;
    }
};

// Декодер владеет поверхностью до окончания записи. Указатель на Picture хранить нельзя:
// пока AMF возвращает JPEG, сборку может отменить обрыв USB или новый запрос KEY.
struct DecodePart {
    Job job;
    Surface canvas;
    unsigned index;
    uint64_t started = 0, finished = 0;
};

// В VA-API avcodec_send_frame может ждать битовый поток. Каждая полоса получает последовательный encoder,
// его результат забирает общий video worker, сохраняющий PTS и порядок публикации.
struct StripeResult {
    unsigned index, recovery;
    uint64_t pts, ready, decodeAt, convertedAt, submitted = 0, finished = 0;
    bool ok = true;
    QList<LiveEncodedFrame> output;
};

// Время до получения битстрима включает обработку на GPU и задержку опроса. Измеряем их верхние границы отдельно.
struct AmfTiming {
    uint64_t last = 0, gapMax = 0, pollMax = 0, ageSum = 0, ageMax = 0;
    unsigned polls = 0, frames = 0, peak = 0;
    void received(uint64_t age) {
        ++frames; ageSum += age; ageMax = std::max(ageMax, age);
    }
    void report(unsigned index, unsigned pending) {
        if (!peak) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF encoder=%u output_frames=%u submit_to_output_us(avg/max)=%llu/%llu "
            "pending(now/peak)=%u/%u polls=%u poll_gap_max_us=%llu poll_call_max_us=%llu",
            index+1, frames, (unsigned long long)(frames ? ageSum/frames : 0), (unsigned long long)ageMax,
            pending, peak, polls, (unsigned long long)gapMax, (unsigned long long)pollMax);
        const auto previous = last;
        *this = {}; last = previous;
    }
};

struct Picture {
    UsbCamera::Frame frame;
    uint64_t pts;
    unsigned keys, recovery, next = 0, inputs = 0, outputs = 0;
    int rows = 0;
    bool interrupted = false; // Дождаться выхода всех поданных полос, чтобы у декодера остались те же опоры.
    std::array<uint64_t,4> ready{}, submitted{}, encoded{};
    Surface canvas;
    std::array<LiveEncodedFrame, 4> units;
    std::vector<Surface> preview;
    UsbPublishLink::Rate rate{};
};
}

struct UsbPublishWorker::Impl {
    std::shared_ptr<UsbPublishLink> link;
    LiveVideoConfig config;
    unsigned count;
    std::array<int, 3> cuts;
    Preview preview;
    std::mutex lock, previewLock;
    std::condition_variable wake, previewWake;
#ifdef Q_OS_WIN
    HANDLE jobEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE pollTimer = CreateWaitableTimerExW(nullptr, nullptr, 2 /* HIGH_RESOLUTION */, TIMER_MODIFY_STATE | SYNCHRONIZE);
#endif
    UsbCamera::JpegQueue jobs;
    uint64_t cancelled = 0; // Под lock. Обрыв кадра, который уже начал читать декодер.
    uint64_t rejectedFrame = 0, reportReplacementAt = 0; // Только поток входа JPEG.
    JpegCadence cadence; // Только поток входа JPEG, независимо от очереди GPU.
    std::atomic_uint64_t replacedFrames{0}; // Приёмник заменил ещё не начатый кадр.
    std::atomic_bool stop{false};
    PreviewFrame latest;
    std::thread worker, viewer;
    std::unique_ptr<UsbGpuVideo> gpu;
    QThreadPool jpegWorker; // Только AMF. Одна часть в работе, очередь кадров остаётся в JpegQueue.
    bool decoding = false; // Только video worker. До получения результата не забираем новую часть.
    std::optional<DecodePart> decoded; // Передача владения обратно video worker под lock.
    using Encoders = std::array<std::unique_ptr<LiveVideoEncoder>, 4>;
    Encoders encoders, replacement;
    std::array<AVBufferRef*, 4> pools{}; // Заимствованы у gpu до завершения всех задач смены битрейта.
    QThreadPool rateWorker;
    std::atomic_bool rateReady{false}; // Публикует готовый replacement для переключения между кадрами.
    unsigned retiring = 0; // Старые AMF-сессии в replacement. По одной после подачи последней полосы кадра.
    int openingRate = 0;
    uint64_t openingAt = 0;
    std::deque<Picture> pictures;
    unsigned frameLimit = LiveVideoEncoder::AsyncStripeFrames; // Число начатых кадров до получения последней полосы.
    std::array<std::unique_ptr<QThreadPool>,4> stripes;
    std::array<unsigned,4> inFlight{};
    std::vector<StripeResult> completed; // Передача результатов под lock, только video worker работает с pictures.
    bool pollAmf = false;
    std::array<unsigned,4> amfPending{}; // Даже отменённый PTS остаётся во внутренней очереди драйвера до QueryOutput.
    std::array<uint64_t,4> amfProgress{}; // Начало ожидания либо время последнего аппаратного результата этого энкодера.
    std::array<AmfTiming,4> amfTiming{};
#ifdef Q_OS_WIN
    UsbCamera::AmfJpegRecovery jpegRecovery;
    bool restartJpeg = false; // Только видеопоток, до первой части следующего кадра.
    unsigned measuredEpoch = 1; // Пропускаем окно, в котором сменились энкодеры.
#endif
    uint64_t lastPoll = 0, lastOutput = 0;
    unsigned partsWithPoll = 0, partsWithOutput = 0;
    uint64_t encodeWaitUs = 0, encodeWaitMax = 0;
    unsigned completedRecovery = 0, epoch = 1, stalledQueues = 0;
    unsigned loggedEpoch = 0;
    uint64_t nextSlowInput = 0;
    int currentQp = -1;
    unsigned appliedRequest = 1, failedRequest = 0;
    int64_t retryRateAt = 0;
    StreamKeySchedule keySchedule;
    int64_t reportAt = 0;
    unsigned measured = 0;
    uint64_t queueUs = 0, queueMax = 0, decodeUs = 0, decodeMax = 0, encodeUs = 0, encodeMax = 0;
    bool striped;
    Impl(std::shared_ptr<UsbPublishLink> channel, unsigned stripes, std::array<int,3> rows, Preview callback)
        : link(std::move(channel)), config(link->config()), count(stripes ? stripes : 1), cuts(rows), preview(std::move(callback)), striped(stripes != 0) {}
    ~Impl() {
#ifdef Q_OS_WIN
        if (jobEvent) CloseHandle(jobEvent);
        if (pollTimer) CloseHandle(pollTimer);
#endif
    }
    void signal() {
#ifdef Q_OS_WIN
        if (jobEvent) SetEvent(jobEvent);
#endif
        wake.notify_one();
    }
    bool encoding() const {
        const auto& pending = pollAmf ? amfPending : inFlight;
        return std::any_of(pending.begin(), pending.end(), [](unsigned n){ return n != 0; });
    }
    // Учитываем только ожидания с готовым JPEG. Время получения данных с камеры сюда не входит.
    enum class Wait { Ready, Input, Jpeg, Bitrate, Stripe, Frame };
    uint64_t blockedJpeg = 0, blockedBitrate = 0, blockedStripe = 0, blockedFrame = 0, reportedReplaced = 0;
    std::array<uint64_t,4> blockedOutput{}; // Какая полоса должна вернуться, чтобы продолжить.
    Wait jobWait() const {
        const auto* next = jobs.front();
        if (!next) return Wait::Input;
        if (decoding) return Wait::Jpeg;
        const auto& job = *next;
        if ((!stripes[0] && !pollAmf) || job.recovery != link->keyRequest()) return Wait::Ready;
        if (!job.top && rateReady && encoding()) return Wait::Bitrate;
        const auto& pending = pollAmf ? amfPending : inFlight;
        for (unsigned i = 0; i < count; ++i) {
            if (job.top == top(i) && pending[i] >= frameLimit) return Wait::Stripe;
        }
        if (!job.top && pictures.size() >= frameLimit && pictures.front().recovery == job.recovery && encoding()) return Wait::Frame;
        return Wait::Ready;
    }
    void waitJobs(std::unique_lock<std::mutex>& guard, bool poll) {
        const auto ready = [&]{
            return stop || cancelled || link->state() == UsbPublishLink::Fallback || decoded || !completed.empty() || jobWait() == Wait::Ready;
        };
        if (ready()) return;
        const auto reason = jobWait();
        const auto started = reason == Wait::Input ? 0 : call_video_playout_now_us();
        // Пока lock отпущен, приёмник может заменить ожидающий JPEG. Не храним указатель на него.
        const int row = started ? jobs.front()->top : 0;
        const auto account = qScopeGuard([&] {
            if (!started) return;
            const auto us = call_video_playout_now_us() - started;
            if (reason == Wait::Jpeg) blockedJpeg += us;
            else if (reason == Wait::Bitrate) blockedBitrate += us;
            else if (reason == Wait::Stripe) {
                blockedStripe += us;
                for (unsigned i = 0; i < count; ++i) if (row == top(i)) blockedOutput[i] += us;
            } else if (reason == Wait::Frame) {
                blockedFrame += us;
                blockedOutput[pictures.front().next] += us;
            }
        });
#ifdef Q_OS_WIN
        if (jobEvent && pollTimer) {
            LARGE_INTEGER due; due.QuadPart = -10000; // 1 мс; новый USB-фрагмент прерывает ожидание.
            if (!poll || SetWaitableTimer(pollTimer,&due,0,nullptr,nullptr,FALSE)) {
                HANDLE handles[]{jobEvent, pollTimer};
                guard.unlock();
                // Состояние fallback может изменить издатель в другом процессе без локального сигнала jobEvent.
                const DWORD rc = WaitForMultipleObjects(poll ? 2 : 1, handles, FALSE, 100);
                guard.lock();
                if (rc != WAIT_FAILED) return;
            }
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU poll timer failed error=%lu", GetLastError());
            CloseHandle(pollTimer); pollTimer = nullptr;
        }
#endif
        wake.wait_for(guard, std::chrono::milliseconds(poll ? 1 : 100), ready);
    }
    int top(unsigned i) const { return i ? cuts[i-1] : 0; }
    int bottom(unsigned i) const { return i+1 == count ? config.height : cuts[i]; }
    void fallback(const char* stage) {
        const std::lock_guard guard(lock);
        if (link->state() != UsbPublishLink::Fallback) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU switching to capture fallback stage=%s codec=%d stripes=%u", stage, config.codec, count);
            link->setState(UsbPublishLink::Fallback);
        }
        signal();
    }
    Encoders openEncoders(const QString& name, int bitrate) const {
        Encoders candidate;
        for (unsigned i = 0; i < count; ++i) {
            if (stop || link->state() == UsbPublishLink::Fallback) return {};
            auto c = config;
            c.backend = name; c.bitrate = bitrate;
            StreamVideoStripes::configure(c, striped ? count : 0, top(i), bottom(i));
            candidate[i] = std::make_unique<LiveVideoEncoder>();
            const auto openAt = call_video_playout_now_us();
            if (!candidate[i]->open(c, LiveVideoEncoder::Backend::HardwareOnly, pools[i])
                || (link->adaptive() && !candidate[i]->canSetMaxQp())) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU encoder rejected name=%s stripe=%u/%u size=%dx%d bitrate=%d adaptive_qp=%d reason=%s",
                    qPrintable(name),i+1,count,c.width,c.height,c.bitrate,link->adaptive(),qPrintable(candidate[i]->error()));
                return {};
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU encoder ready stripe=%u/%u bitrate=%d open_probe_us=%lld",
                i+1, count, c.bitrate, (long long)(call_video_playout_now_us() - openAt));
        }
        return candidate;
    }
    // Вызывается на первой части кадра. Проба и закрытие сессий на RX 480 занимали до 270 мс.
    // Пока готовится замена, старые энкодеры продолжают выдачу. Переключаем все полосы одним KEY.
    void updateRate(int64_t pts) {
        const auto target = link->target();
        if (openingRate) {
            if (!rateReady || encoding()) return;
            rateReady = false;
            const int rate = std::exchange(openingRate, 0);
            if (rate != target.bitrate) {
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU superseded bitrate=%d latest=%d", rate, target.bitrate);
            } else if (!replacement[0]) {
                failedRequest = target.request; retryRateAt = pts + 5000000;
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU bitrate rejected request=%u target=%d keeping=%d retry_ms=5000",
                    failedRequest, rate, config.bitrate);
                link->rejectRate(failedRequest);
                return;
            } else {
                encoders.swap(replacement);
                config.bitrate = rate; currentQp = -1; failedRequest = 0; appliedRequest = target.request;
                pictures.clear(); keySchedule.restart(); ++epoch;
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU bitrate applied target=%d epoch=%u request=%u prepare_us=%llu", rate, epoch, appliedRequest,
                    (unsigned long long)(call_video_playout_now_us() - openingAt));
            }
            if (pollAmf && replacement[0]) retiring = count;
            else rateWorker.start([retired = std::move(replacement)]() mutable { retired = {}; });
        }
        if (target.bitrate == config.bitrate) {
            if (target.request != appliedRequest) {
                appliedRequest = target.request; keySchedule.restart();
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU retaining bitrate=%d request=%u, forcing KEY", config.bitrate, appliedRequest);
            }
            return;
        }
        if (retiring || (target.request == failedRequest && pts < retryRateAt)) return;
        openingRate = target.bitrate; openingAt = call_video_playout_now_us();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU preparing bitrate=%d current=%d request=%u", openingRate, config.bitrate, target.request);
        rateWorker.start([this, name = encoders[0]->name(), rate = openingRate] {
            replacement = openEncoders(name, rate);
            rateReady = true;
        });
    }
    void drainStripes() {
        for (auto& pool : stripes) if (pool) { pool->clear(); pool->waitForDone(); }
        completed.clear(); inFlight = {};
    }
    bool open() {
        rateWorker.setMaxThreadCount(1);
        const auto adapters = UsbGpuVideo::adapters();
#ifdef Q_OS_WIN
        const char* api = "amf";
#else
        const char* api = "vaapi";
#endif
        const auto names = LiveVideoEncoder::registeredEncoders(config.codec, LiveVideoEncoder::Backend::HardwareOnly);
        for (const auto& name : names) {
            if (!name.endsWith(QString::fromLatin1("_") + api) || (!config.backend.isEmpty() && name != config.backend)) continue;
            for (const auto& adapter : adapters) {
                if (stop || link->state() == UsbPublishLink::Fallback) return false;
                encoders = {}; gpu = std::make_unique<UsbGpuVideo>();
                if (!gpu->open(adapter.toLatin1(), {config.width, config.height}).isEmpty()) continue;
                unsigned i = 0;
                for (; i < count; ++i) {
                    pools[i] = gpu->pool({config.width, bottom(i) - top(i)});
                    if (!pools[i]) break;
                }
                if (i != count) continue;
                encoders = openEncoders(name, config.bitrate);
                if (!encoders[0]) continue;
                pollAmf = name.endsWith(QStringLiteral("_amf"));
                if (pollAmf) {
                    // В Low Latency допускаем следующий кадр, пока выходит предыдущий. Остальные ждут в сменяемом JPEG-слоте.
                    if (striped) frameLimit = 2;
                    jpegWorker.setMaxThreadCount(1); jpegWorker.setExpiryTimeout(-1);
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB AMF independent JPEG decoder parts_in_flight=1 encoders=%u frame_limit=%u",
                        count, frameLimit);
                }
                if (striped && name.endsWith(QStringLiteral("_vaapi"))) {
                    for (unsigned i = 0; i < count; ++i) {
                        stripes[i] = std::make_unique<QThreadPool>();
                        stripes[i]->setMaxThreadCount(1); stripes[i]->setExpiryTimeout(-1);
                    }
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB VAAPI independent stripe encoders=%u max_pending_per_encoder=%u",
                        count, LiveVideoEncoder::AsyncStripeFrames);
                }
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU media encoder=%s adapter=%s size=%dx%d fps=%d parts=%u bitrate=%d jpeg_slots=3 replace_on_eof=1",
                    qPrintable(name), qPrintable(adapter), config.width, config.height, config.fps, count, config.bitrate);
                return true;
            }
        }
        return false;
    }
    void previewLoop() {
        UsbGpuPreview convert;
        // Уменьшение на GPU требует целых пар UV в каждой выходной полосе NV12.
        int divisor = config.width*config.height > 1280*720 && config.width%4 == 0 ? 2 : 1;
        for (unsigned i = 0; i < count; ++i) if ((bottom(i)-top(i))%4) divisor = 1;
        bool announced = false;
        unsigned previewFailures = 0;
        for (;;) {
            PreviewFrame job;
            {
                std::unique_lock guard(previewLock); previewWake.wait(guard, [&]{ return stop || !latest.surfaces.empty(); });
                if (stop) return;
                job = std::exchange(latest, {});
            }
            if (!link->preview() || link->state() != UsbPublishLink::Hardware) continue;
            preview(job.frame, divisor, [&](QImage& image) {
                std::array<const AVFrame*, STREAM_MEDIA_STRIPES_MAX> parts{};
                for (unsigned i = 0; i < count; ++i) parts[i] = job.surfaces[i].get();
                const int rc = convert.paint({parts.data(), count}, image);
                if (rc < 0) {
                    if (divisor == 2) {
                        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU reduced preview failed rc=%d, retry full size next frame", rc);
                        divisor = 1; announced = false;
                    } else if (!previewFailures++ || previewFailures % 60 == 0) {
                        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU preview readback failed rc=%d failures=%u", rc, previewFailures);
                    }
                    return false;
                }
                if (!announced) {
                    const int pixels = image.width()*image.height();
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU preview input=%dx%d parts=%u output=%dx%d NV12_bytes=%d RGB32_bytes=%d",
                        config.width, config.height, count, image.width(), image.height(), pixels*3/2, pixels*4);
                    announced = true;
                }
                return link->preview() && link->state() == UsbPublishLink::Hardware;
            });
        }
    }
    void collect(unsigned index, QList<LiveEncodedFrame>& output, uint64_t completedAt = 0, uint64_t pollStarted = 0) {
        if (pollAmf) {
            if (size_t(output.size()) > amfPending[index]) { fallback("AMF returned more outputs than submitted inputs"); return; }
            completedAt = call_video_playout_now_us();
            auto& timing = amfTiming[index];
            timing.peak = std::max(timing.peak, amfPending[index]);
            timing.gapMax = std::max(timing.gapMax, completedAt - timing.last);
            timing.last = completedAt;
            if (pollStarted) {
                ++timing.polls; timing.pollMax = std::max(timing.pollMax, completedAt - pollStarted);
                lastPoll = completedAt;
                if (!output.isEmpty()) lastOutput = completedAt;
            }
            amfPending[index] -= unsigned(output.size());
            if (!output.isEmpty()) amfProgress[index] = completedAt;
        }
        for (auto& unit : output) {
            auto it = std::find_if(pictures.begin(), pictures.end(), [&](const Picture& p){return p.pts == unit.pts;});
            if (it == pictures.end()) continue; // После отмены аппаратная очередь ещё возвращает старые PTS.
            if (it->recovery != link->keyRequest()) continue;
            if (striped && (unit.key != bool(it->keys & (1u << index)) || !it->units[index].data.isEmpty())) {
                fallback("unexpected strip IDR or duplicate output"); return;
            }
            it->encoded[index] = completedAt ? completedAt : call_video_playout_now_us();
            if (pollAmf) amfTiming[index].received(completedAt - it->submitted[index]);
            it->units[index] = std::move(unit);
            if (++it->outputs == count) link->encoded();
        }
        while (!pictures.empty()) {
            auto& p = pictures.front();
            if (p.recovery != link->keyRequest()) { pictures.pop_front(); continue; }
            unsigned i = p.next;
            if (p.units[i].data.isEmpty()) break;
            UsbPublishLink::Unit unit;
            unit.frame = std::move(p.units[i]); unit.index = i; unit.fullKey = striped ? p.keys == ((1u<<count)-1) : unit.frame.key;
            unit.captured = uint64_t(p.frame.pts); unit.ready = p.ready[i]; unit.submitted = p.submitted[i]; unit.encoded = p.encoded[i];
            unit.keyRequest = p.recovery; unit.epoch = epoch; unit.rate = p.rate;
            if (!link->push(unit)) {
                link->drop(); link->recover();
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB encoder output queue full capacity=%u pts=%llu stripe=%u/%u capture_age_us=%llu",
                    UsbPublishLink::Capacity, (unsigned long long)p.pts, i+1, count, (unsigned long long)(call_video_playout_now_us()-unit.captured));
                pictures.clear(); return;
            }
            stalledQueues = 0;
            if (++p.next == count || (p.interrupted && p.next == p.inputs)) pictures.pop_front();
        }
    }
#ifdef Q_OS_WIN
    void checkJpegLatency(uint64_t interval, uint64_t drops, uint64_t outputWait) {
        uint64_t latency = 0;
        unsigned samples = amfTiming.front().frames;
        const bool sameEncoders = std::exchange(measuredEpoch, epoch) == epoch;
        if (sameEncoders && !openingRate && !retiring && interval < 1500000) {
            for (unsigned i = 0; i < count; ++i) {
                const auto& t = amfTiming[i];
                samples = std::min(samples, t.frames);
                if (!samples) break;
                latency = std::max(latency, t.ageSum/t.frames);
            }
        }
        const bool backlog = drops >= 2 && outputWait >= interval/10 && outputWait > std::max(blockedJpeg, blockedBitrate);
        using Action = UsbCamera::AmfJpegRecovery::Action;
        const auto action = jpegRecovery.observe(latency, samples, config.fps, backlog);
        if (action == Action::None) return;
        if (action == Action::Restart) {
            restartJpeg = true;
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG restart requested attempt=%u before_us=%llu fps=%d min_packets=%u "
                "replaced=%llu output_wait_us=%llu", jpegRecovery.attempts, (unsigned long long)jpegRecovery.before,
                config.fps, samples, (unsigned long long)drops, (unsigned long long)outputWait);
            return;
        }
        if (action == Action::Improved) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG restart improved attempt=%u before_us=%llu after_us=%llu failures=%u monitoring=1",
                jpegRecovery.attempts, (unsigned long long)jpegRecovery.before, (unsigned long long)jpegRecovery.after, jpegRecovery.failures);
        } else {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG restart ineffective attempt=%u before_us=%llu after_us=%llu failures=%u/2 disabled_for_session=%d",
                jpegRecovery.attempts, (unsigned long long)jpegRecovery.before, (unsigned long long)jpegRecovery.after,
                jpegRecovery.failures, int(action == Action::Disabled));
        }
    }
#endif
    void measure(uint64_t queuedAt, uint64_t decodeAt, uint64_t convertDone, uint64_t submitAt, uint64_t encodeDone) {
        if (!queuedAt || (!pollAmf && !debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO))) return;
        const uint64_t queue = decodeAt - queuedAt, decode = convertDone - decodeAt, encode = encodeDone - submitAt;
        const uint64_t wait = submitAt - convertDone; encodeWaitUs += wait; encodeWaitMax = std::max(encodeWaitMax, wait);
        ++measured; queueUs += queue; decodeUs += decode; encodeUs += encode;
        queueMax = std::max(queueMax,queue); decodeMax = std::max(decodeMax,decode); encodeMax = std::max(encodeMax,encode);
        if (!reportAt) reportAt = encodeDone;
        if (encodeDone < uint64_t(reportAt) + 1000000) return;
        const auto replaced = replacedFrames.load(std::memory_order_relaxed);
        const auto drops = replaced - reportedReplaced;
        const auto outputWait = blockedFrame + blockedStripe;
#ifdef Q_OS_WIN
        if (pollAmf) checkJpegLatency(encodeDone - reportAt, drops, outputWait);
#endif
        const auto largest = std::max({outputWait, blockedJpeg, blockedBitrate});
        const char* cause = !largest ? "no_wait_observed" : largest == outputWait ? "waiting_for_encoder_output"
            : largest == blockedJpeg ? "jpeg_worker_busy" : "bitrate_switch";
        const auto limiter = std::max_element(blockedOutput.begin(), blockedOutput.end());
        const unsigned stripe = *limiter ? unsigned(limiter - blockedOutput.begin()) + 1 : 0;
        const auto& slow = amfTiming[stripe ? stripe-1 : 0];
        if (drops) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,
            "USB GPU backlog replaced=%llu dominant_wait=%s interval_us=%llu ready_input_blocked_us(jpeg/bitrate/stripe_limit/frame_limit)=%llu/%llu/%llu/%llu "
            "frame_limit=%u most_waited_stripe=%u/%u stripe_wait_us=%llu AMF_submit_to_packet_avg_us=%llu AMF_poll_gap_max_us=%llu",
            (unsigned long long)drops, cause, (unsigned long long)(encodeDone - reportAt),
            (unsigned long long)blockedJpeg, (unsigned long long)blockedBitrate, (unsigned long long)blockedStripe, (unsigned long long)blockedFrame,
            frameLimit, stripe, count, (unsigned long long)*limiter,
            (unsigned long long)(stripe && slow.frames ? slow.ageSum/slow.frames : 0), (unsigned long long)(stripe ? slow.gapMax : 0));
        reportedReplaced = replaced;
        blockedFrame = blockedStripe = blockedJpeg = blockedBitrate = 0;
        blockedOutput = {};
        if (pollAmf) {
            for (unsigned i = 0; i < count; ++i) amfTiming[i].report(i, amfPending[i]);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG overlap parts=%u with_poll=%u with_output=%u",
                measured, partsWithPoll, partsWithOutput);
            partsWithPoll = partsWithOutput = 0;
        }
        // Асинхронный драйвер может вернуть управление задолго до готовности поверхности или пакета.
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU pipeline parts=%u queue_us(avg/max)=%llu/%llu jpeg_vpp_call_us=%llu/%llu "
            "encoder_call_us=%llu/%llu encoder_wait_us=%llu/%llu pending_frames=%zu/%u",
            measured, (unsigned long long)(queueUs/measured), (unsigned long long)queueMax,
            (unsigned long long)(decodeUs/measured), (unsigned long long)decodeMax,(unsigned long long)(encodeUs/measured),
            (unsigned long long)encodeMax,
            (unsigned long long)(encodeWaitUs/measured), (unsigned long long)encodeWaitMax, pictures.size(), frameLimit);
        reportAt = encodeDone; measured = 0; queueUs = queueMax = decodeUs = decodeMax = encodeUs = encodeMax = encodeWaitUs = encodeWaitMax = 0;
    }
    void submitStripe(StripeResult job, Surface surface, bool key) {
        ++inFlight[job.index];
        auto* encoder = encoders[job.index].get(); // drainStripes ждёт задачи перед заменой или освобождением контекста.
        stripes[job.index]->start([this, job = std::move(job), surface = std::move(surface), key, encoder]() mutable {
            if (!stop && job.recovery == link->keyRequest()) {
                job.submitted = call_video_playout_now_us();
                job.ok = encoder->encodeSurface(*surface, job.pts, key, job.output);
                job.finished = call_video_playout_now_us();
            }
            { std::lock_guard guard(lock); completed.push_back(std::move(job)); }
            signal();
        });
    }
    void finishStripe(StripeResult& job) {
        --inFlight[job.index];
        if (!job.submitted || job.recovery != link->keyRequest()) return;
        if (!job.ok) { fallback("VAAPI stripe encode"); return; }
        measure(job.ready, job.decodeAt, job.convertedAt, job.submitted, job.finished);
        const auto p = std::find_if(pictures.begin(), pictures.end(), [&](const Picture& picture){ return picture.pts == job.pts; });
        if (p != pictures.end()) p->submitted[job.index] = job.submitted;
        collect(job.index, job.output, job.finished);
    }
    // Потеря хвоста UVC не откатывает состояние энкодеров. Поданные полосы нужны декодеру как опоры.
    void cancelPicture(uint64_t number) {
        if (pictures.empty() || pictures.back().frame.number != number) return;
        auto& picture = pictures.back();
        picture.interrupted = true;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU incomplete frame=%llu submitted=%u published=%u draining=%u earlier_frames=%zu",
            (unsigned long long)number, picture.inputs, picture.next, picture.inputs-picture.next, pictures.size()-1);
        if (picture.next == picture.inputs) pictures.pop_back();
    }
    void decode(DecodePart& part) {
        const auto& j = part.job;
        const int y = top(part.index);
        part.started = call_video_playout_now_us();
        if (!part.canvas) part.canvas = Surface(gpu->allocate({config.width, bottom(part.index) - y}), freeSurface);
        if (part.canvas && !gpu->write(j.data, config.width, j.height, *part.canvas, j.top - y)) part.canvas.reset();
        part.finished = call_video_playout_now_us();
    }
    bool process(Job& j) {
        if (j.recovery != link->keyRequest()) return true;
        if (!j.top) {
            updateRate(j.frame.pts);
            while (!pictures.empty() && pictures.front().recovery != j.recovery) pictures.pop_front();
            if (pictures.size() >= frameLimit) {
                if (++stalledQueues >= 3) { fallback("encoder repeatedly accepted frames without matching output PTS"); return true; }
                link->drop(); link->recover(); pictures.clear();
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU encoder pending frame limit reached"); return true;
            }
            const auto pts = std::max<int64_t>(1, j.frame.pts - link->origin());
            const unsigned all = (1u<<count)-1;
            const bool full = completedRecovery != j.recovery;
            const unsigned keys = full ? all : keySchedule.keys(pts, count);
            pictures.push_back({j.frame, uint64_t(pts), keys, j.recovery});
            if (completedRecovery != j.recovery)
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU starting KEY frame=%llu requested_generation=%u last_completed=%u",
                    (unsigned long long)j.frame.number, j.recovery, completedRecovery);
            pictures.back().rate = {config.bitrate, appliedRequest};
        }
        if (pictures.empty() || pictures.back().frame.number != j.frame.number || pictures.back().recovery != j.recovery) return true;
        auto& p = pictures.back();
        if (j.top != p.rows || j.height <= 0 || j.top+j.height > config.height) return false;
        const unsigned index = p.inputs;
        if (index >= count || j.top < top(index) || j.top + j.height > bottom(index)) return false;
        DecodePart part{std::move(j), std::move(p.canvas), index};
        if (!pollAmf) {
            decode(part);
            return finishDecode(part);
        }
        decoding = true;
#ifdef Q_OS_WIN
        const bool restart = !part.job.top && std::exchange(restartJpeg, false);
        jpegWorker.start([this, restart, part = std::move(part)]() mutable {
            const auto start = restart ? call_video_playout_now_us() : 0;
            if (restart) gpu->resetJpegDecoders();
            decode(part);
            if (restart) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG restart frame=%llu first_part_us=%llu ok=%d",
                (unsigned long long)part.job.frame.number, (unsigned long long)(part.finished - start), int(bool(part.canvas)));
            { std::lock_guard guard(lock); decoded.emplace(std::move(part)); }
            signal();
        });
#endif
        return true;
    }
    bool finishDecode(DecodePart& part) {
        const auto& j = part.job;
        if (!part.canvas) return false;
        if (j.recovery != link->keyRequest() || pictures.empty()) return true;
        auto& p = pictures.back();
        if (p.interrupted || p.frame.number != j.frame.number || p.recovery != j.recovery) return true;
        const unsigned index = part.index;
        const auto decodeAt = part.started, convertedAt = part.finished;
        if (pollAmf) {
            // Считаем только вызовы, завершившиеся между началом и концом реальной работы с JPEG.
            if (lastPoll > decodeAt && lastPoll <= convertedAt) ++partsWithPoll;
            if (lastOutput > decodeAt && lastOutput <= convertedAt) ++partsWithOutput;
        }
        p.canvas = std::move(part.canvas);
        p.rows += j.height;
        if (p.rows != bottom(index)) { measure(j.ready,decodeAt,convertedAt,convertedAt,convertedAt); return true; }
        if (p.rows == config.height) link->converted();
        const int qp = link->qp();
        if (qp != currentQp) {
            for (unsigned i=0; i<count; ++i) if (encoders[i]->canSetMaxQp() && !encoders[i]->setMaxQp(qp < 0 ? 51 : qp)) return false;
            currentQp = qp;
        }
        QList<LiveEncodedFrame> output;
        p.ready[index] = j.ready; p.submitted[index] = call_video_playout_now_us();
        if (stripes[index]) {
            submitStripe({index, j.recovery, p.pts, j.ready, decodeAt, convertedAt}, p.canvas, p.keys & (1u<<index));
        } else {
            if (!encoders[index]->encodeSurface(*p.canvas, p.pts, p.keys & (1u<<index), output)) return false;
            if (pollAmf) {
                if (!amfPending[index]) amfTiming[index].last = amfProgress[index] = p.submitted[index];
                ++amfPending[index];
            }
            const uint64_t submitted = call_video_playout_now_us();
            measure(j.ready,decodeAt,convertedAt,p.submitted[index],submitted);
            if (pollAmf && (loggedEpoch != epoch || (submitted >= nextSlowInput && submitted - decodeAt >= 10000))) {
                if (index + 1 == count) loggedEpoch = epoch;
                nextSlowInput = submitted + 1000000;
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF input frame=%llu stripe=%u/%u epoch=%u key=%d queue_us=%llu "
                    "jpeg_vpp_call_us=%llu encoder_wait_us=%llu encoder_call_us=%llu",
                    (unsigned long long)j.frame.number, index+1, count, epoch, !!(p.keys & (1u<<index)),
                    (unsigned long long)(decodeAt-j.ready), (unsigned long long)(convertedAt-decodeAt),
                    (unsigned long long)(p.submitted[index]-convertedAt), (unsigned long long)(submitted-p.submitted[index]));
            }
        }
        if (index + 1 == count) completedRecovery = j.recovery;
        const bool full = p.keys == (1u << count) - 1;
        if (full ? index + 1 == count : (p.keys & (1u << index)) != 0) {
            keySchedule.submitted(p.pts, count, p.keys);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU KEY frame=%llu pts=%llu mask=%#x next_interval_us=%lld",
                    (unsigned long long)j.frame.number, (unsigned long long)p.pts, p.keys, (long long)(StreamKeySchedule::PeriodUs/count));
        }
        if (link->preview()) p.preview.push_back(p.canvas);
        p.canvas.reset(); ++p.inputs;
        if (p.rows == config.height) {
            // На RX 480 закрытие сразу четырёх сессий на другом потоке задерживает подачу первого KEY на 30–40 мс.
            // Пул из одного потока также гарантирует, что следующая проба начнётся после освобождения последней сессии.
            if (retiring) {
                const auto i = --retiring;
                rateWorker.start([encoder = std::move(replacement[i]), i]() mutable {
                    const auto started = call_video_playout_now_us();
                    encoder.reset();
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF retired encoder stripe=%u close_us=%lld",
                        i+1, (long long)(call_video_playout_now_us()-started));
                });
            }
            if (p.preview.size() == count) {
                PreviewFrame next{p.frame, std::move(p.preview)};
                { std::lock_guard guard(previewLock); std::swap(latest, next); }
                previewWake.notify_one(); // Старые поверхности освобождаются вне блокировки.
            }
        }
        if (!stripes[index]) collect(index, output);
        return true;
    }
    void run() {
#ifdef Q_OS_WIN
        if (!jobEvent || !pollTimer) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB high-resolution wait unavailable, using condition variable");
#endif
        const auto release = qScopeGuard([&]{
            jpegWorker.waitForDone();
            decoded.reset();
            rateWorker.waitForDone();
            drainStripes();
            replacement = {}; encoders = {}; gpu.reset();
        });
        if (!open()) { fallback("no compatible GPU encoder"); return; }
        if (link->state() == UsbPublishLink::Fallback || stop) return;
        if (!link->activate()) return;
        std::vector<StripeResult> results;
        while (!stop && link->state() == UsbPublishLink::Hardware) {
            Job j{};
            std::optional<DecodePart> part;
            uint64_t aborted = 0;
            results.clear();
            {
                std::unique_lock guard(lock);
                waitJobs(guard, pollAmf && encoding());
                if (stop || link->state() == UsbPublishLink::Fallback) break;
                if (!completed.empty()) results.swap(completed);
                aborted = std::exchange(cancelled, 0);
                if (decoded) {
                    part.swap(decoded);
                    decoding = false;
                } else if (jobWait() == Wait::Ready) j = jobs.take();
            }
            if (aborted) cancelPicture(aborted);
            for (auto& result : results) finishStripe(result);
            if (link->state() != UsbPublishLink::Hardware) break;
            if (part && !finishDecode(*part)) { fallback("JPEG decode or AMF encode"); break; }
            if (j.frame.number && !process(j)) { fallback("JPEG decode or encode"); break; }
            if (pollAmf) {
                for (unsigned i = 0; i < count; ++i) if (amfPending[i]) {
                    QList<LiveEncodedFrame> out;
                    const auto pollStarted = call_video_playout_now_us();
                    if (!encoders[i]->encode({}, 0, false, out)) { fallback("AMF output poll"); break; }
                    collect(i, out, 0, pollStarted);
                    const auto waited = call_video_playout_now_us() - amfProgress[i];
                    if (amfPending[i] && waited >= 500000) {
                        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB AMF output stalled encoder=%u/%u pending=%u elapsed_us=%llu",
                            i+1, count, amfPending[i], (unsigned long long)waited);
                        fallback("AMF output timeout"); break;
                    }
                }
            }
        }
    }
};

UsbPublishWorker::UsbPublishWorker(std::shared_ptr<UsbPublishLink> channel, unsigned stripes, std::array<int,3> cuts, Preview preview)
    : m(std::make_unique<Impl>(std::move(channel),stripes,cuts,std::move(preview))) {
    m->viewer = std::thread([this]{m->previewLoop();});
    try { m->worker = std::thread([this]{m->run();}); }
    catch (...) { {std::lock_guard lock(m->previewLock); m->stop = true;} m->previewWake.notify_one(); m->viewer.join(); throw; }
}
UsbPublishWorker::~UsbPublishWorker() {
    { std::scoped_lock guard(m->lock, m->previewLock); m->stop = true; }
    m->signal(); m->previewWake.notify_one();
    m->worker.join(); m->viewer.join();
}
void UsbPublishWorker::part(UsbCamera::Frame f, int y, int h, std::vector<uint8_t> jpeg) {
    if (m->link->state() != UsbPublishLink::Hardware) { m->rejectedFrame = f.number; return; }
    const bool last = y + h == m->config.height;
    if (last) { // Только после JPEG EOI и UVC EOF.
        m->link->captured();
        m->cadence.received(f, m->config.fps);
    }
    if (m->rejectedFrame == f.number) return;
    const uint64_t ready = call_video_playout_now_us();
    UsbCamera::Frame skipped;
    const char* error;
    {
        std::lock_guard guard(m->lock);
        error = m->jobs.put({f, y, h, std::move(jpeg), m->link->keyRequest(), ready}, last, skipped);
        if (error && m->jobs.cancel(f.number)) m->cancelled = f.number;
    }
    m->signal();
    if (error) {
        m->rejectedFrame = f.number;
        m->link->drop();
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU rejected JPEG frame=%llu row=%d reason=%s", (unsigned long long)f.number, y, error);
        return;
    }
    if (skipped.number) {
        m->link->drop();
        const auto replaced = m->replacedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t age = ready - skipped.pts;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB GPU skips unstarted frame=%llu for frame=%llu age_us=%llu",
            (unsigned long long)skipped.number, (unsigned long long)f.number, (unsigned long long)age);
        if (ready >= m->reportReplacementAt) {
            m->reportReplacementAt = ready + 1000000;
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU dropped_unstarted_total=%llu last_frame=%llu age_us=%llu keeping_started=1",
                (unsigned long long)replaced, (unsigned long long)skipped.number, (unsigned long long)age);
        }
    }
}
void UsbPublishWorker::cancel(UsbCamera::Frame f, UsbCamera::FrameResult reason) {
    m->link->drop(reason == UsbCamera::FrameResult::UsbError);
    bool started;
    {
        std::lock_guard guard(m->lock);
        started = m->jobs.cancel(f.number);
        if (started) m->cancelled = f.number;
    }
    if (started) m->signal();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU cancels incomplete frame=%llu started=%d", (unsigned long long)f.number, started);
}
void UsbPublishWorker::rawRequired() { m->fallback("JPEG lacks independently decodable strips"); }
