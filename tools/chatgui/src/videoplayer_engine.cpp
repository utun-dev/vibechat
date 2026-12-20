#include <QCoreApplication>
#include "videoplayer_engine.h"
#include "video_frame_image.h"
#include "video_cache_policy.h"
#include "video_frame_marks.h"
#include "video_motion.h"
#include "video_pcm.h"
#include "video_compressor.h"
#include <thread>
#include "video_orientation.h"
#include "sound_manager.h"
#include "../../lib/debug_config.h"

#include <QThread>
#include <QMutex>
#include <QWaitCondition>
#include <QDateTime>
#include <QPointer>
#include <QScopeGuard>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <utility>

#ifdef HAVE_FFMPEG
#include "video_frame_cache.h"
#include "video_pcm_decoder.h"
#include "live_video_pixels.h"
#include <QFile>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_LINUX)
#include <sys/resource.h>
#elif defined(Q_OS_FREEBSD)
#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>
#endif
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
#endif

/* ── Worker: демюкс + декод в отдельном потоке ── */

// Монотонные отметки для разбивки времени от запроса до приёма RGB в GUI.
static qint64 jog_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

struct JogTiming {
    qint64 reached = -1; // Доступная позиция джога в мс. Может отставать от цели на время декодирования.
    qint64 queued = 0, picked = 0, converting = 0, posted = 0;
};
Q_DECLARE_METATYPE(JogTiming)

class Worker : public QObject {
    Q_OBJECT
public:
    QString path;
    std::shared_ptr<VideoDevice> device; // Настраивается GUI до запуска worker.
    std::shared_ptr<VideoFrameMarks> marks; // Метки одного файла. Живут независимо от остановки индексатора.
    QAtomicInt* abort = nullptr;
    QAtomicInt* paused = nullptr;
    QAtomicInt* reverse = nullptr;
    QAtomicInteger<qint64>* seekTargetMs = nullptr;
    QAtomicInteger<qint64>* originalPts = nullptr;
    QAtomicInt* buffered = nullptr;
    QAtomicInt* epoch = nullptr;
    QAtomicInt* cacheLimit = nullptr; // МБ из настроек, ноль — автоматический выбор.
    QAtomicInteger<qint64> previewMs{-1}; // Один заменяемый запрос миниатюры, без очереди при движении мыши.
    QAtomicInteger<qint64> reverseUs{0}, frameUs{0}; // Прогноз до стыка предыдущего GOP и время обработки кадра.
    QAtomicInt forecastMs{0}; // Подписанный путь по исходнику на ближайшие развёртки.
    QAtomicInteger<qint64> decodingSince{0}; // Начало текущего шага прямого хода, монотонные нс.
    QAtomicInt jogSerial{0}; // Меняется при развороте или отмене. Промахи одного направления не прерывают декодирование.
    QMutex stepMutex;
    QWaitCondition stepWake;
    int stepEpoch = -1; // GUI начинает серию шагов. Worker читает команду под stepMutex.
    int jogEpoch = -1; // Джог выбирает только последнюю цель, обычная перемотка отменяет всю серию.
    bool jogJump = false; // Порог GOP проверяется для текущей точки колеса или мыши, но не выбега.
    bool jogWindow = false; // Смещать окно оригиналов только для ленты SloMo, включая её выбег.
    bool jogWait = false; // Часы GUI ждут ответа для этой цели вне кеша.
    qint64 jogQueued = 0; // Время постановки последней цели под stepMutex.
    qint64 jogTarget = -1; // Под stepMutex. −1, если новых запросов от мыши нет.
    int jogDirection = 1; // С какой стороны пополнять запас после выдачи кадра.
    qint64 stepStartMs = 0;
    std::deque<int> steps; // ±1 — соседний кадр, 0 — GUI уже показал готовый кадр, нужен только запас вперёд.

signals:
    void opened(int width, int height, qint64 durationMs, bool hasAudio, int rotation);
    void audioDecoded(std::shared_ptr<VideoPcm> pcm);
    void frameDecoded(const VideoPicture& image, qint64 ptsMs, qint64 endMs, int epoch, int serial, JogTiming timing);
    void previewReady(qint64 ms, qint64 pts, const QImage& image);
    void cacheChanged(const QVector<qint64>& stamps, qint64 first, qint64 last, qint64 end, int epoch, int mb, int frames, double seconds);
    void error(const QString& msg);
    void decodeFinished(int epoch);

public slots:
    void run();
};

#ifdef HAVE_FFMPEG

static void worker_fail(Worker* w, const QString& msg) {
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: %s", qPrintable(msg));
    emit w->error(msg);
}

// Доступная физическая память на момент выбора бюджета. Учитываем ограничения контейнера и процесса.
static qint64 availableMemory() {
#ifdef Q_OS_WIN
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) return qint64(std::min(status.ullAvailPhys, status.ullAvailVirtual));
#elif defined(Q_OS_LINUX)
    auto read = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    auto kb = [&](const QString& path, const char* field) -> qint64 {
        for (const auto& line : read(path).split('\n'))
            if (line.startsWith(field)) return line.simplified().split(' ').value(1).toLongLong() * 1024;
        return 0;
    };
    qint64 available = kb("/proc/meminfo", "MemAvailable:");
    const auto group = read("/proc/self/cgroup").split('\n');
    for (const auto& entry : group) {
        if (!entry.startsWith("0::/")) continue;
        auto path = QString::fromUtf8(entry.mid(3));
        while (path.startsWith('/')) {
            if (path == "/") path.clear();
            const auto directory = QStringLiteral("/sys/fs/cgroup") + path;
            const auto maximum = read(directory + "/memory.max").trimmed().toLongLong();
            if (maximum > 0) {
                bool ok = false;
                const auto used = read(directory + "/memory.current").trimmed().toLongLong(&ok);
                if (ok) available = std::min<qint64>(available, maximum - used);
                else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: cannot read memory.current under %s", qPrintable(directory));
            }
            if (path.isEmpty()) break;
            path.truncate(std::max<qsizetype>(1, path.lastIndexOf('/')));
        }
    }
    rlimit limit{};
    if (getrlimit(RLIMIT_AS, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY)
        available = std::min<qint64>(available, qint64(limit.rlim_cur) - kb("/proc/self/status", "VmSize:"));
    if (available) return std::max<qint64>(1, available);
#elif defined(Q_OS_FREEBSD)
    unsigned int freePages = 0, inactive = 0;
    size_t size = sizeof(freePages);
    if (sysctlbyname("vm.stats.vm.v_free_count", &freePages, &size, nullptr, 0) == 0 &&
        sysctlbyname("vm.stats.vm.v_inactive_count", &inactive, &size, nullptr, 0) == 0)
        return (qint64(freePages) + inactive) * getpagesize();
#endif
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: available memory unknown, using 100 MB");
    return 0;
}

#ifdef Q_OS_LINUX
// После отказа драйвера FFmpeg повторяет запрос без отвергнутого аппаратного формата.
static AVPixelFormat playerFormat(AVCodecContext* decoder, const AVPixelFormat* choices) {
    AVPixelFormat software = AV_PIX_FMT_NONE;
    for (; *choices != AV_PIX_FMT_NONE; ++choices) {
        if (*choices == AV_PIX_FMT_VAAPI && decoder->sw_pix_fmt == AV_PIX_FMT_YUV420P) return *choices;
        const auto* desc = av_pix_fmt_desc_get(*choices);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL) && software == AV_PIX_FMT_NONE) software = *choices;
    }
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: VAAPI unavailable for %s, software format=%d", decoder->codec->name, int(software));
    return software;
}

static void enableVaapi(AVCodecContext* decoder, const AVCodec* codec) {
    const auto choice = qgetenv("VIBECHAT_VIDEO_VAAPI");
    if (choice == "0" || (codec->id != AV_CODEC_ID_H264 && codec->id != AV_CODEC_ID_HEVC)
        || decoder->pix_fmt != AV_PIX_FMT_YUV420P || ((decoder->width | decoder->height) & 1)
        || (choice.isEmpty() && qint64(decoder->width) * decoder->height < 640 * 360)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: software decode codec=%s size=%dx%d format=%d VAAPI=%s",
                    codec->name, decoder->width, decoder->height, int(decoder->pix_fmt), choice.constData());
        return;
    }
    for (int i = 0; const auto* config = avcodec_get_hw_config(codec, i); ++i) {
        if (config->device_type != AV_HWDEVICE_TYPE_VAAPI || !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) continue;
        const char* node = choice.isEmpty() || choice == "1" ? nullptr : choice.constData();
        const int rc = av_hwdevice_ctx_create(&decoder->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, node, nullptr, 0);
        if (rc < 0) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: VAAPI device=%s failed rc=%d, using CPU", node ? node : "auto", rc);
            return;
        }
        decoder->get_format = playerFormat;
        decoder->thread_count = 1;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: VAAPI device=%s codec=%s size=%dx%d",
                    node ? node : "auto", codec->name, decoder->width, decoder->height);
        return;
    }
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: FFmpeg has no VAAPI decoder for %s, using CPU", codec->name);
}
#endif

void Worker::run() {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* vdec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    int vidx = -1, aidx = -1;

    auto cleanup = [&]() {
        if (frame) av_frame_free(&frame);
        if (pkt) av_packet_free(&pkt);
        if (vdec) avcodec_free_context(&vdec);
        if (fmt) avformat_close_input(&fmt);
    };

    if (avformat_open_input(&fmt, path.toUtf8().constData(), nullptr, nullptr) != 0) {
        worker_fail(this, QCoreApplication::translate("ChatGui", "cannot open: %1").arg(path)); return;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        worker_fail(this, QCoreApplication::translate("ChatGui", "no stream info: %1").arg(path)); cleanup(); return;
    }

    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVCodecParameters* p = fmt->streams[i]->codecpar;
        if (p->codec_type == AVMEDIA_TYPE_VIDEO && vidx < 0) vidx = (int)i;
        else if (p->codec_type == AVMEDIA_TYPE_AUDIO && aidx < 0) aidx = (int)i;
    }
    if (vidx < 0) { worker_fail(this, QCoreApplication::translate("ChatGui", "no video stream: %1").arg(path)); cleanup(); return; }

    AVStream* vst = fmt->streams[vidx];
    int vw = vst->codecpar->width, vh = vst->codecpar->height;
    qint64 durMs = 0;
    if (fmt->duration != AV_NOPTS_VALUE) durMs = fmt->duration / 1000;
    else if (vst->duration != AV_NOPTS_VALUE && vst->time_base.num > 0)
        durMs = av_rescale_q(vst->duration, vst->time_base, AVRational{1, 1000});

    const int rotation = video_stream_rotation(vst);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoEngine: opened %s %dx%d rotation=%d dur=%lldms audio=%d",
               qPrintable(path), vw, vh, rotation, (long long)durMs, aidx >= 0 ? 1 : 0);
    emit opened(vw, vh, durMs, aidx >= 0, rotation);

    // Отдельный demux для PCM. jthread отменяет декодирование и дожидается выхода до удаления worker.
    std::jthread audio;
    if (aidx >= 0) {
        try {
            audio = std::jthread([this](std::stop_token stop) {
                decodeVideoPcm(stop, path, [this](auto pcm) { emit audioDecoded(std::move(pcm)); });
            });
        } catch (const std::exception& e) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: cannot start decoder: %s", e.what());
            emit audioDecoded({});
        }
    }

    {
        const AVCodec* vc = avcodec_find_decoder(vst->codecpar->codec_id);
        vdec = avcodec_alloc_context3(vc);
        if (vdec) vdec->thread_count = std::clamp(QThread::idealThreadCount(), 1, 4);
        if (!vc || !vdec || avcodec_parameters_to_context(vdec, vst->codecpar) < 0) {
            worker_fail(this, QCoreApplication::translate("ChatGui", "video decoder open failed")); cleanup(); return;
        }
#ifdef Q_OS_WIN
        videoEnableDecode(vdec, device);
#elif defined(Q_OS_LINUX)
        enableVaapi(vdec, vc);
#endif
        if (avcodec_open2(vdec, vc, nullptr) < 0) {
            worker_fail(this, QCoreApplication::translate("ChatGui", "video decoder open failed")); cleanup(); return;
        }
        frame = av_frame_alloc();
        pkt = av_packet_alloc();
        if (!frame || !pkt) { worker_fail(this, QCoreApplication::translate("ChatGui", "alloc failed")); cleanup(); return; }
        LiveVideoRgbConverter converter;
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
        constexpr bool rgb32 = LiveVideoRgbConverter::useRgb32;
#else
        constexpr bool rgb32 = false;
#endif
        int gen = 0; // Новый open начинает с 0; ранний seek должен быть обработан до выдачи его кадров.
        const AVRational rate = av_guess_frame_rate(fmt, vst, nullptr);
        const qint64 estimatedDuration = rate.num > 0 && rate.den > 0 ?
            std::max<qint64>(1, av_rescale_q(1, av_inv_q(rate), AVRational{1, 1000})) : 40;
        VideoFrameCache cache(fmt, vidx, vdec, pkt, frame, abort, epoch, estimatedDuration, marks.get(), &jogSerial);
        int serial = 0, setting = -1;
        VideoCachePolicy policy;
        QElapsedTimer memoryCheck;
        const double secondsPerFrame = rate.num > 0 && rate.den > 0 ? av_q2d(av_inv_q(rate)) : .04;
        // Два буфера на время джога. Пока GUI держит один, заполняем второй без новой аллокации.
        QImage jogImages[2];
        auto pixels = [&](const VideoFrameCache::Item& item, QImage& image) {
#ifdef Q_OS_WIN
            if (item.nv12) {
                image = videoSnapshot(*item.nv12);
                return !image.isNull();
            }
#endif
            const auto* fr = item.frame.get();
            if (image.isNull()) image = video_frame_image(vw, vh, rgb32);
            if (!image.isNull() && fr->width == vw && fr->height == vh && converter.convert(*fr, image) >= 0) return true;
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: RGB conversion failed src=%dx%d dst=%dx%d pts=%lldms",
                        fr->width, fr->height, vw, vh, (long long)item.ms);
            return false;
        };
        auto emitFrame = [&](const VideoFrameCache::Item* item, JogTiming timing = {}) {
            if (timing.queued) timing.converting = jog_ns();
            const auto ptsMs = item->ms;
            auto post = [&](VideoPicture picture) {
                if (serial != jogSerial.loadRelaxed()) {
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: superseded frame pts=%lldms serial=%d", (long long)ptsMs, serial);
                    return true;
                }
                buffered->fetchAndAddRelaxed(1);
                if (timing.queued) timing.posted = jog_ns();
                emit frameDecoded(picture, ptsMs, item->end, gen, serial, timing);
                return true;
            };
            if (item->nv12) return post({{}, item->nv12});
            QImage fresh;
            auto* buffer = &fresh;
            if (timing.queued) {
                for (auto& slot : jogImages) {
                    if (slot.isNull() || slot.isDetached()) { buffer = &slot; break; }
                }
            }
            auto& img = *buffer;
            if (!pixels(*item, img)) {
                worker_fail(this, QCoreApplication::translate("ChatGui", "Video frame conversion failed")); return false;
            }
            return post({img, {}});
        };

        QElapsedTimer cacheUpdate;
        const auto publishCache = [&](bool background = false) {
            frameUs.storeRelaxed(cache.decodeUs());
            reverseUs.storeRelaxed(cache.reverseUs());
            // За один такт джог может добавить сотни меток. По запросу кадра и в конце серии публикуем сразу.
            if (background && cacheUpdate.isValid() && cacheUpdate.elapsed() < 8) return;
            QVector<qint64> stamps;
            qint64 first, last;
            if (cache.takeSnapshot(stamps, first, last, originalPts->loadRelaxed(), buffered->loadRelaxed(), forecastMs.loadRelaxed())) {
                cacheUpdate.start();
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video cache: epoch=%d timeline=[%lld,%lld)ms new=%d",
                            gen, (long long)first, (long long)cache.cachedEndMs(), int(stamps.size()));
                const int frames = int(cache.capacity());
                emit cacheChanged(stamps, first, last, cache.cachedEndMs(), gen, policy.limit, frames, frames * secondsPerFrame);
            }
        };
        bool eof = false, stepping = false, jogging = false, jogPrefetch = false;
        int refill = 0;
        auto refillOne = [&] {
            if (marks) marks->setVideoBusy(true);
            const auto path = forecastMs.loadRelaxed();
            const bool more = jogPrefetch ? cache.refillJog(path) : cache.refill(refill, path);
            if (!more) refill = 0;
            if (marks) marks->setVideoBusy(false);
            publishCache(jogPrefetch && more && path > 0);
        };
        int direction = 1;
        while (!abort->loadRelaxed()) {
            const auto preview = previewMs.fetchAndStoreRelaxed(-1);
            if (preview >= 0) {
                const auto* item = cache.preview(preview);
                QImage image;
                if (item && !pixels(*item, image)) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video preview: conversion failed at %lldms, using index", (long long)preview);
                    image = {};
                }
                const auto pts = item ? item->ms : -1;
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video preview: cursor=%lldms cached=%lldms", (long long)preview, (long long)pts);
                emit previewReady(preview, pts, image);
            }
            const int mb = cacheLimit->loadRelaxed();
            if (setting != mb || (!mb && memoryCheck.elapsed() >= 5000)) {
                const int old = policy.limit;
                if (setting != mb) policy = {};
                setting = mb;
                const auto free = mb ? 0 : availableMemory();
                if (policy.update(mb, free, cache.bytes()) != old) {
                    cache.resize(policy.limit);
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video cache: mode=%s available=%lldMB limit=%dMB capacity=%zu frames",
                               mb ? "manual" : "auto", (long long)(free / VideoCachePolicy::MB), policy.limit, cache.capacity());
                    if (gen == epoch->loadAcquire() && old) {
                        if (jogging || (direction < 0 && (stepping || !paused->loadRelaxed()))) refill = direction;
                        publishCache();
                    }
                }
                memoryCheck.start();
            }
            const int requested = epoch->loadAcquire();
            const VideoFrameCache::Item* selected = nullptr;
            if (requested != gen || jogging) {
                JogTiming timing;
                qint64 anchor;
                bool waitForFrame = false, mayJump = false;
                {
                    QMutexLocker lock(&stepMutex);
                    serial = jogSerial.loadRelaxed();
                    stepping = stepEpoch == requested;
                    jogging = jogEpoch == requested;
                    jogPrefetch = jogging && jogWindow;
                    if (jogging) {
                        if (jogTarget < 0 || buffered->loadRelaxed()) {
                            if (refill && jogTarget < 0) { lock.unlock(); refillOne(); }
                            else stepWake.wait(&stepMutex, 10);
                            continue;
                        }
                        anchor = std::exchange(jogTarget, -1);
                        timing.queued = jogQueued;
                        waitForFrame = jogWait;
                        mayJump = jogJump;
                        if (jogQueued) timing.picked = jog_ns();
                        direction = jogDirection;
                    } else {
                        anchor = stepping ? stepStartMs : seekTargetMs->loadRelaxed();
                        direction = reverse->loadRelaxed() ? -1 : 1;
                    }
                }
                refill = 0;
                gen = requested;
                eof = false;
                if (marks) marks->setVideoBusy(true);
                const auto release = qScopeGuard([&] { if (marks) marks->setVideoBusy(false); });
                bool partial = false;
                const int rc = cache.seek(anchor, gen, stepping, selected, jogging, serial, mayJump, partial);
                if (rc == AVERROR_EXIT || epoch->loadAcquire() != gen) continue;
                if (rc < 0) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: seek failed epoch=%d target=%lldms rc=%d", gen, (long long)anchor, rc);
                    worker_fail(this, QCoreApplication::translate("ChatGui", "Cannot seek video")); cleanup(); return;
                }
                const auto stamp = selected->ms;
                if (waitForFrame) timing.reached = partial ? stamp : anchor;
                if (partial) {
                    QMutexLocker lock(&stepMutex);
                    if (serial != jogSerial.loadRelaxed()) continue;
                    if (jogTarget < 0) jogTarget = anchor;
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: partial=%lldms goal=%lldms", (long long)stamp, (long long)jogTarget);
                }
                const bool present = !jogging || stamp != originalPts->loadRelaxed() || timing.reached >= 0;
                if (!stepping && present && !emitFrame(selected, timing)) { cleanup(); return; }
                if (jogging) {
                    const int forecast = forecastMs.loadRelaxed();
                    refill = forecast ? (forecast < 0 ? -1 : 1) : direction;
                }
                publishCache();
                continue;
            }

            if (stepping) {
                QMutexLocker lock(&stepMutex);
                if (stepEpoch != gen) continue;
                if (steps.empty()) {
                    if (refill) { lock.unlock(); refillOne(); }
                    else stepWake.wait(&stepMutex, 15);
                    continue;
                }
                if (buffered->loadRelaxed() >= 2) { stepWake.wait(&stepMutex, 3); continue; }
                direction = steps.front();
                steps.pop_front();
            } else {
                if (paused->loadRelaxed() || eof) {
                    QMutexLocker lock(&stepMutex);
                    if (previewMs.loadRelaxed() < 0 && epoch->loadAcquire() == gen) stepWake.wait(&stepMutex, 10);
                    continue;
                }
                if (cache.queueFull(buffered->loadRelaxed(), originalPts->loadRelaxed(), direction, forecastMs.loadRelaxed())) {
                    if (refill) refillOne();
                    else QThread::msleep(3);
                    continue;
                }
            }

            // Нулевой шаг — первый сосед вперёд уже был в очереди GUI и сразу показан.
            if (marks) marks->setVideoBusy(true);
            const auto release = qScopeGuard([&] { if (marks) marks->setVideoBusy(false); });
            if (direction > 0) decodingSince.storeRelaxed(jog_ns());
            const auto finishStep = qScopeGuard([&] { decodingSince.storeRelaxed(0); });
            const int rc = direction ? cache.step(direction, selected) : 0;
            if (rc == AVERROR_EXIT || epoch->loadAcquire() != gen) continue;
            if (rc == AVERROR_EOF) {
                if (!stepping) {
                    eof = true;
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: end of decode epoch=%d direction=%d buffered=%d",
                                gen, direction, buffered->loadRelaxed());
                    emit decodeFinished(gen);
                }
            } else if (rc < 0) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: decode failed epoch=%d direction=%d rc=%d", gen, direction, rc);
                worker_fail(this, QCoreApplication::translate("ChatGui", "Cannot read video")); cleanup(); return;
            } else {
                if (selected && !emitFrame(selected)) { cleanup(); return; }
                if (stepping || direction < 0) refill = direction < 0 ? -1 : 1;
            }
            publishCache();
        }
    }

    cleanup();
}

#else /* HAVE_FFMPEG */

void Worker::run() {
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: built without FFmpeg");
    emit error(QCoreApplication::translate("ChatGui", "video unavailable (built without FFmpeg)"));
}

#endif /* HAVE_FFMPEG */

/* ── VideoPlayerEngine ── */

VideoPlayerEngine::VideoPlayerEngine(QObject* parent) : QObject(parent) {
    qRegisterMetaType<QImage>("QImage");
    qRegisterMetaType<JogTiming>();
    qRegisterMetaType<VideoPicture>();
    qRegisterMetaType<QVector<qint64>>();
    qRegisterMetaType<std::shared_ptr<VideoPcm>>();
    connect(this, &VideoPlayerEngine::positionChanged, this, [this](qint64 ms) {
        if (m_worker && m_worker->marks) m_worker->marks->moveTo(ms);
    });
    m_resumeReport.setSingleShot(true);
    connect(&m_resumeReport, &QTimer::timeout, this, [this] { reportResume("timer"); });
    connect(this, &VideoPlayerEngine::framePresented, this, [this] {
        if (m_resumeReport.isActive() && !m_resumeFrameUs && m_renderPtsMs != m_resumePts) m_resumeFrameUs = jog_ns() / 1000;
        if (m_jogHeld) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: presented pts=%lldms display=%.2fms target=%.2fms",
                                  (long long)m_renderPtsMs, m_displayMs, jogInputMs());
    });
    m_backgroundTimer.setInterval(16);
    connect(&m_backgroundTimer, &QTimer::timeout, this, [this] { presentTick(m_backgroundTimer.interval()); });
}

VideoPlayerEngine::~VideoPlayerEngine() {
    close();
}

void VideoPlayerEngine::setCacheLimitMb(int mb) {
    const auto& options = VideoCachePolicy::Options;
    if (std::find(options.begin(), options.end(), mb) == options.end()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: invalid setting %d MB, using auto", mb);
        mb = 0;
    }
    if (m_cacheLimit.fetchAndStoreRelaxed(mb) == mb) return;
    if (m_worker) m_worker->stepWake.wakeOne();
    emit cacheLimitChanged(mb);
}

// Проверяем комплект до запуска процесса. Опрос пультом не должен повторять сообщения об ошибке.
static QString motionUnavailableReason() {
#if defined(CHATGUI_MOTION) && defined(HAVE_FFMPEG)
    const QFileInfo helper(VideoMotion::executable());
    if (!helper.isFile() || !helper.isExecutable()) return "missing or non-executable helper " + helper.filePath();
    const auto root = QCoreApplication::applicationDirPath() + "/motion-data/rife-";
    for (int scale : {1, 2, 4}) {
        const auto model = root + QString::number(scale) + "/flownet.";
        for (auto suffix : {"bin", "param"}) {
            const QFileInfo file(model + suffix);
            if (!file.isReadable() || !file.isFile() || !file.size()) return "missing or unreadable model " + file.filePath();
        }
    }
    return {};
#else
    return QStringLiteral("built without CHATGUI_MOTION or FFmpeg");
#endif
}

bool VideoPlayerEngine::motionAvailable() {
    return motionUnavailableReason().isEmpty();
}

void VideoPlayerEngine::open(const QString& path, std::shared_ptr<VideoFrameMarks> marks) {
    close();
    m_path = path;
    const auto reason = motionUnavailableReason();
    m_useRife = m_motionEnabled && reason.isEmpty();
    if (!m_motionEnabled) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: smoothing disabled in player settings");
    else if (!m_useRife) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video motion: using original frames, %s", qPrintable(reason));
    m_seekPending = false; m_skipped = 0;
    m_abort.storeRelaxed(0);
    m_reverse.storeRelaxed(0);
    if (m_mode == Slow && m_speed <= 0) m_lastSlowRate = m_sliderRate = m_speed = 1.f;
    m_paused.storeRelaxed(0);
    m_epoch.storeRelaxed(0); m_seekTargetMs.storeRelaxed(0);
    m_decodeEof = false; m_videoEndMs = 0; m_pcm.reset(); m_audioClock = false; m_drainReportAt = 0;
    m_buffered.storeRelaxed(0);
    clearPending();
    m_renderFrame = {};
    m_durationMs = 0; m_positionMs = 0; m_hasAudio = false;
    m_videoWidth = m_videoHeight = m_videoRotation = 0;
    m_audioSampleRate = 0;

    m_thread = new QThread(this);
    m_worker = new Worker();
    m_worker->marks = std::move(marks);
    m_worker->path = path;
    m_worker->abort = &m_abort;
    m_worker->paused = &m_paused;
    m_worker->device = m_device;
    m_worker->reverse = &m_reverse;
    m_worker->seekTargetMs = &m_seekTargetMs;
    m_worker->originalPts = &m_originalPts;
    m_worker->buffered = &m_buffered;
    m_effectiveMb = m_cacheCapacity = 0; m_cacheSeconds = 0;
    m_worker->cacheLimit = &m_cacheLimit;
    m_worker->epoch = &m_epoch;
    forecast({VideoPlaybackClock::Linear, 0, m_speed});
    m_worker->moveToThread(m_thread);

    connect(m_thread, &QThread::started, m_worker, &Worker::run);
    uint64_t generation = ++m_openGeneration;
    connect(m_worker, &Worker::opened, this, [this, generation](int w, int h, qint64 duration, bool audio, int rotation) {
        if (generation == m_openGeneration) onWorkerOpened(w, h, duration, audio, rotation);
    });
    connect(m_worker, &Worker::audioDecoded, this, [this, generation](auto pcm) {
        if (generation == m_openGeneration) onAudioDecoded(std::move(pcm));
    });
    connect(m_worker, &Worker::frameDecoded, this,
            [this, generation](const VideoPicture& frame, qint64 pts, qint64 end, int epoch, int serial, JogTiming timing) {
        if (generation != m_openGeneration) return;
        const bool current = serial == m_worker->jogSerial.loadRelaxed();
        if (current && m_jogHeld && timing.queued && epoch == m_epoch.loadRelaxed()) {
            m_jogPostedNs = timing.posted;
            ++m_jogTimed;
            m_queueNs += timing.picked - timing.queued;
            m_seekNs += timing.converting - timing.picked;
            m_rgbNs += timing.posted - timing.converting;
            m_jogGuiWaitNs = jog_ns() - timing.posted;
            m_guiNs += m_jogGuiWaitNs;
        }
        if (current && epoch == m_epoch.loadRelaxed() && m_jogGoal >= 0 && timing.reached >= 0) {
            const double dt = m_deliveryClock.nsecsElapsed() / 1e6;
            const bool arrived = timing.reached == qRound64(m_jogGoal);
            const auto now = arrived ? m_jogGoal : double(timing.reached);
            const float actual = float((now - m_displayMs) / std::max(1., dt));
            const float rate = std::clamp(actual, std::min(0.f, m_requestedJogRate), std::max(0.f, m_requestedJogRate));
            if (m_wheelClock.isValid()) { m_wheelDelay += dt; m_wheelLast += dt; }
            m_deliveryClock.start();
            if (arrived) {
                m_jogGoal = -1;
                if (!m_jogHeld && !m_wheelClock.isValid()) m_jogClock.start();
            }
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: delivered=%.2fms waiting=%.2fms requested=%.2fx actual=%.2fx",
                        now, m_jogGoal, m_requestedJogRate, rate);
            QPointer<VideoPlayerEngine> guard(this);
            publishJog(now, now >= m_durationMs ? 0.f : rate);
            if (!guard || generation != m_openGeneration) return;
        }
        if (current) onFrameDecoded(frame, pts, end, epoch);
        else {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: discarded stale frame pts=%lldms serial=%d", (long long)pts, serial);
            m_buffered.fetchAndSubRelaxed(1);
            m_worker->stepWake.wakeOne();
        }
    });
    connect(m_worker, &Worker::previewReady, this, [this, generation](qint64 ms, qint64 pts, const QImage& image) {
        if (generation == m_openGeneration) emit previewReady(ms, pts, image);
    });
    connect(m_worker, &Worker::cacheChanged, this,
            [this, generation](const QVector<qint64>& stamps, qint64 first, qint64 last, qint64 end, int epoch, int mb, int frames, double seconds) {
        if (generation != m_openGeneration || epoch != m_epoch.loadRelaxed()) return;
        m_effectiveMb = mb; m_cacheCapacity = frames; m_cacheSeconds = seconds;
        if (!stamps.isEmpty() && stamps.front() == first && stamps.back() == last) m_cachedPts.clear();
        while (!m_cachedPts.empty() && m_cachedPts.front() < first) m_cachedPts.pop_front();
        while (!m_cachedPts.empty() && m_cachedPts.back() > last) m_cachedPts.pop_back();
        const auto split = m_cachedPts.empty() ? stamps.cbegin() : std::lower_bound(stamps.cbegin(), stamps.cend(), m_cachedPts.front());
        m_cachedPts.insert(m_cachedPts.begin(), stamps.cbegin(), split);
        m_cachedPts.insert(m_cachedPts.end(), split, stamps.cend());
        m_cachedEnd = end;
        emit frameCacheChanged();
    });
    connect(m_worker, &Worker::error, this, [this, generation](const QString& error) {
        if (generation == m_openGeneration) onWorkerError(error);
    });
    connect(m_worker, &Worker::decodeFinished, this, [this, generation](int epoch) {
        if (generation == m_openGeneration) onDecodeFinished(epoch);
    });

    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoEngine: open %s", qPrintable(path));
    m_thread->start();
}

void VideoPlayerEngine::play() {
    if (m_state != Paused) return;
    if (m_mode == Slow && !m_speed && m_sliderRate) setSlowRate(m_sliderRate);
    resumePlayback();
}

void VideoPlayerEngine::traceResume(qint64 startUs) {
    if (!m_pauseAge.isValid() || !m_audioPlayback || !debug_should_output(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO)) return;
    m_resumePts = m_renderPtsMs;
    m_resumeFrameUs = 0;
    SoundManager::instance()->beginVideoResume(m_audioPlayback, startUs, m_pauseAge.elapsed());
    m_resumeReport.start(1000);
}

void VideoPlayerEngine::reportResume(const char* reason) {
    m_resumeReport.stop();
    SoundManager::instance()->reportVideoResume(m_audioPlayback, m_resumeFrameUs, reason);
}

void VideoPlayerEngine::resumePlayback() {
    const auto startUs = jog_ns() / 1000;
    if (m_state != Paused) return;
    if (m_worker && m_worker->stepEpoch == m_epoch.loadRelaxed()) {
        seekMs(m_positionMs); // Совмещаем PCM с выбранным кадром и возвращаемся к очереди показа через общий кеш.
        if (m_state != Paused) return;
    }
    traceResume(startUs);
    m_paused.storeRelaxed(0);
    if (m_audioClock || (m_audioPlayback && videoScrubs(m_audioMode, m_speed))) SoundManager::instance()->resumePcm(m_audioPlayback);
    if (!m_audioClock) { m_elapsedBaseMs = m_positionMs; m_elapsed.restart(); }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: resume epoch=%d position=%lldms audio_clock=%d",
        m_epoch.loadRelaxed(), (long long)m_positionMs, m_audioClock);
    setState(Playing);
}

void VideoPlayerEngine::pause() {
    if (m_state != Playing) return;
    endRamp();
    stopJog();
    if (m_motion) m_motion->retime();
    m_positionMs = clockMs();
    m_paused.storeRelaxed(1);
    if (m_audioPlayback) SoundManager::instance()->pausePcm(m_audioPlayback);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: pause epoch=%d position=%lldms audio_clock=%d",
        m_epoch.loadRelaxed(), (long long)m_positionMs, m_audioClock);
    setState(Paused);
}

void VideoPlayerEngine::setMotionEnabled(bool enabled) {
    if (m_motionEnabled == enabled) return;
    m_motionEnabled = enabled;
    m_useRife = enabled && motionAvailable();
    if (enabled) prepareMotion();
    else m_motion.reset();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: enabled=%d session=%d mode=%d speed=%.2fx", enabled, motionLoaded(), int(m_mode), m_speed);
    emit motionEnabledChanged(enabled);
}

void VideoPlayerEngine::setMotion(Motion mode) {
    if (mode == m_mode) return;
    stopJog();
    if (m_motion) m_motion->retime();
    m_mode = mode;
    setMix(m_gain, 1.f);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: mode=%d playback=%.2fx RIFE=%d", int(mode), m_speed, m_useRife);
}

static const char* audioModeName(VideoAudioMode mode) {
    return mode == VideoAudioMode::Scratch ? "DJ scratch" : mode == VideoAudioMode::Stretch ? "PaulStretch" : "repeat";
}

bool VideoPlayerEngine::setCompressorDb(int db) {
    const auto& options = VideoCompressor::Options;
    if (std::find(options.begin(), options.end(), db) == options.end()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video compressor: invalid maximum gain %ddB", db);
        return false;
    }
    if (m_compressorDb == db) return true;
    m_compressorDb = db;
    if (m_audioPlayback) SoundManager::instance()->setVideoCompressor(m_audioPlayback, db);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video compressor: enabled=%d maxGain=%ddB", db != 0, db);
    emit compressorChanged(db);
    return true;
}

void VideoPlayerEngine::setSlowAudio(VideoAudioMode mode) {
    if (mode == m_slowAudio) return;
    m_slowAudio = mode;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video SloMo audio: %s speed=%.3fx",
               audioModeName(mode), m_speed);
    if (timelineActive()) setMix(m_gain, speed());
    else if (m_mode == Slow || m_rampClock.isValid()) setMix(m_gain, m_speed);
    emit slowAudioChanged();
}

void VideoPlayerEngine::setSlowRate(float rate) {
    if (m_mode != Slow) return;
    const bool reset = rate == 0 && m_speed == 0 && m_sliderRate != 0;
    m_sliderRate = std::clamp(rate, -3.f, 3.f);
    applySlowRate(m_sliderRate);
    if (reset) emit speedChanged();
}

void VideoPlayerEngine::applySlowRate(float rate, float jogRate) {
    endRamp();
    stopJog();
    m_jogRate = jogRate;
    const bool finished = m_state == Finished;
    setMix(m_gain, rate);
    if (!finished || (m_speed < 0 && !m_positionMs) || (m_speed > 0 && m_positionMs > 0)) return;
    if (m_state == Finished) seekMs(m_positionMs);
    resumePlayback();
}

void VideoPlayerEngine::previewFrame(qint64 ms) {
    if (!m_worker || m_abort.loadRelaxed()) {
        emit previewReady(ms, -1, {});
        return;
    }
    m_worker->previewMs.storeRelaxed(ms);
    m_worker->stepWake.wakeOne();
}

void VideoPlayerEngine::wheelTimeline(int steps) {
    if (!m_worker || m_state == Stopped || m_jogHeld || !steps || m_durationMs <= 0) return;
    if (timelineActive()) tickWheel();
    if (!m_worker || m_state == Stopped) return;
    const bool starting = !timelineActive();
    const auto base = starting ? double(m_positionMs) : m_wheel.target;
    const auto goal = std::clamp(base + steps * VideoWheelMotion::TimelineStep, 0., double(m_durationMs));
    if (goal == base) return;
    if (starting) {
        endRamp();
        if (m_wheelClock.isValid() || m_jogReturning) applySlowRate(m_sliderRate);
        else stopJog();
        if (m_state == Finished) setState(Paused);
        if (m_state == Paused) m_displayMs = m_positionMs;
    }
    cancelJogGoal();
    m_wheel.planTimeline(m_displayMs, goal);
    m_wheelLast = m_wheelDelay = 0;
    m_wheelClock.start();
    if (starting) {
        m_audioClock = false;
        if (m_audioPlayback) SoundManager::instance()->setPcmMix(m_audioPlayback, m_gain, pcmSpeed(), pcmMode());
        if (!m_frameSync) m_backgroundTimer.start();
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video timeline wheel: steps=%d from=%.2fms target=%.2fms duration=%.0fms rate=%.3fx paused=%d",
                steps, m_displayMs, goal, m_wheel.duration, m_wheel.velocity, m_state == Paused);
    updateJog(m_displayMs, float(m_wheel.velocity));
}

void VideoPlayerEngine::wheelJog(double steps) {
    if (!m_worker || m_state == Stopped || m_mode != Slow || m_jogHeld || !steps || m_durationMs <= 0) return;
    if (timelineActive()) stopJog();
    if (m_wheelClock.isValid()) tickWheel();
    if (!m_worker || m_state == Stopped) return;
    const bool starting = !m_wheelClock.isValid();
    const auto base = starting ? m_displayMs : m_wheel.targetAt(m_wheelLast - m_wheelDelay);
    const auto goal = std::clamp(base + steps * VideoWheelMotion::Step, 0., double(m_durationMs));
    if (starting) {
        applySlowRate(0, m_state == Playing ? speed() : m_jogRate);
        if (!m_worker || m_state == Stopped) return;
    }
    cancelJogGoal();
    m_wheel.plan(m_displayMs, m_jogRate, goal, m_state == Playing ? m_sliderRate : 0.);
    m_wheelLast = m_wheelDelay = 0;
    m_wheelClock.start();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video wheel: from=%.2fms speed=%.3fx step=%.2fms end=%.2fms rate=%.3fx duration=%.2fms",
                m_displayMs, m_jogRate, steps * VideoWheelMotion::Step, m_wheel.targetAt(m_wheel.duration), m_wheel.baseRate, m_wheel.duration);
    if (!m_frameSync) m_backgroundTimer.start();
    forecast(trajectory(m_displayMs, m_jogRate));
    publishJog(m_displayMs, m_jogRate);
    emit speedChanged();
}

void VideoPlayerEngine::tickWheel() {
    double rate;
    if (m_jogGoal >= 0) return;
    const double now = m_wheelClock.nsecsElapsed() / 1e6;
    const auto dt = std::max(0., now - m_wheelLast);
    m_wheelLast = now;
    const auto scale = transportScale(m_jogRate, dt);
    m_wheelDelay += dt * (1 - scale);
    const auto elapsed = now - m_wheelDelay;
    const auto point = trajectory(m_displayMs, m_jogRate).at(0);
    auto target = point.ms;
    rate = point.speed;
    bool done = elapsed >= m_wheel.duration;
    if (!m_wheel.timeline && (target < 0 || target > m_durationMs)) {
        target = std::clamp(target, 0., double(m_durationMs));
        done = target == 0 ? m_wheel.baseRate < 0 : m_wheel.baseRate > 0;
        if (!done) {
            m_wheel.plan(target, 0., m_wheel.target, m_wheel.baseRate);
            m_wheelLast = m_wheelDelay = 0;
            m_wheelClock.start();
        }
        rate = 0;
    }
    updateJog(target, float(rate));
    if (m_jogGoal >= 0) return;
    if (done && timelineActive()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video timeline wheel: reached %.2fms after %.1fms", target, elapsed);
        stopJog();
    } else if (done) {
        m_wheelClock.invalidate();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video wheel: reached %.2fms after %.1fms rate=%.3fx", target, elapsed, m_jogRate);
        if (m_wheel.baseRate != 0) resumeAfterJog();
        else returnFromJog();
        if (!needsTick()) m_backgroundTimer.stop();
    }
}

void VideoPlayerEngine::beginJog() {
    if (m_mode != Slow || m_state == Stopped || !m_worker) return;
    const double held = m_displayMs;
    applySlowRate(0);
    if (m_state == Stopped) return;
    m_jogHeld = true;
    m_jogMoves = m_jogRequests = m_jogShown = m_jogTicks = m_jogCached = 0;
    m_jogGuiWaitNs = m_jogPostedNs = 0;
    m_jogTimed = 0;
    m_queueNs = m_seekNs = m_rgbNs = m_guiNs = 0;
    m_dragClock.start();
    m_jogDuration.start();
    m_jogClock.start();
    // Захватываем именно видимое положение ленты, даже между двумя квантами PCM.
    updateJog(held, 0);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: grab at %.2fms paused=%d slider=%.2fx", m_displayMs, m_state == Paused, m_sliderRate);
}

void VideoPlayerEngine::moveJog(double ms) {
    if (!m_jogHeld || !m_worker) return;
    ++m_jogMoves;
    const double dt = m_jogClock.nsecsElapsed() / 1e6;
    m_jogClock.start();
    if (m_jogGoal >= 0 && (ms - m_jogGoal) * m_cachedJog < 0) cancelJogGoal();
    if (m_dragTarget >= 0 && ms > m_dragTarget) m_dragTarget = -1;
    const double delta = ms - jogInputMs();
    // Резкий разворот сразу меняет знак. Для остальных движений сглаживаем скорость, но не координату.
    const double previous = delta * m_jogRate > 0 && dt < 90. ? m_jogRate : 0.;
    const double weight = 1. - std::exp(-std::max(dt, 1.) / 28.);
    const auto rate = previous * (1. - weight) + weight * delta / std::clamp(dt, 1., 90.);
    followDrag(ms, float(std::clamp(rate, -16., 16.)));
}

void VideoPlayerEngine::followDrag(double target, float rate) {
    const double dt = std::clamp(m_dragClock.nsecsElapsed() / 1e6, .1, 90.);
    m_dragClock.start();
    m_dragTarget = -1;
    // При запасе более чем на один проход не вмешиваемся в прямое управление.
    if (rate < 0 && m_jogGoal < 0 && !m_cachedPts.empty() && target >= m_cachedPts.front()) {
        // Одиночный разворот внутри окна не требует предыдущего GOP. Разбиение на шаги
        // дало бы декодеру ложный сигнал о продолжительном движении назад.
        const auto reserveFrames = VideoCachePolicy::turnReserve(m_cacheCapacity);
        if (m_cachedJog > 0 && m_cachedPts.size() > reserveFrames && target >= m_cachedPts[reserveFrames] && target < m_cachedEnd) {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: cached turn target=%.2fms reserve=%zu frames", target, reserveFrames);
            updateJog(target, rate);
            return;
        }
        const double wait = m_worker->reverseUs.loadRelaxed() / 1000.;
        const double reserve = m_displayMs - m_cachedPts.front();
        if (wait > 5 && reserve > 0 && reserve < -rate * (1.25 * wait + dt)) {
            const double allowed = reserve / (1.25 * wait + dt);
            const double next = m_displayMs - allowed * dt;
            if (next > target) {
                m_dragTarget = target;
                m_requestedJogRate = rate;
                target = next;
                rate = float(-allowed);
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: reverse stock=%.1fms wait=%.1fms rate=%.2fx", reserve, wait, rate);
            }
        }
    }
    updateJog(target, rate);
}

void VideoPlayerEngine::endJog() {
    if (!m_jogHeld) return;
    cancelJogGoal();
    m_jogHeld = false;
    const double age = m_jogClock.nsecsElapsed() / 1e6;
    if (m_jogTimed) {
        const double scale = 1e-6 / m_jogTimed;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video jog: profile frames=%u mean_ms worker_wait=%.3f seek=%.3f rgb=%.3f gui_wait=%.3f",
                   m_jogTimed, m_queueNs * scale, m_seekNs * scale, m_rgbNs * scale, m_guiNs * scale);
    }
    m_jogClock.start();
    const auto rate = m_jogRate * std::clamp((90. - age) / 65., 0., 1.);
    updateJog(m_displayMs, std::abs(rate) < .05 ? 0.f : float(rate));
    returnFromJog();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video jog: release at %.2fms rate=%.3fx idle=%.1fms held=%lldms moves=%u ticks=%u "
               "requests=%u cached=%u originals=%u", m_displayMs, m_jogRate, age, (long long)m_jogDuration.elapsed(),
               m_jogMoves, m_jogTicks, m_jogRequests, m_jogCached, m_jogShown);
}

void VideoPlayerEngine::returnFromJog() {
    if (m_state != Playing || !m_sliderRate || m_jogHeld) return;
    m_jogReturning = true;
    m_jogLate.invalidate();
    m_returnCurve = {m_jogRate, m_sliderRate};
    m_returnMs = 0;
    m_jogClock.start();
    const auto clock = trajectory(m_displayMs, m_jogRate);
    forecast(clock);
    if (m_audioPlayback && !SoundManager::instance()->jogPcm(m_audioPlayback, clock)) {
        onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
        return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: returning from %.3fx to slider %.3fx at %.2fms duration=%.0fms",
                m_jogRate, m_sliderRate, m_displayMs, VideoTempoReturn::Duration);
    if (!m_frameSync) m_backgroundTimer.start();
    emit speedChanged();
}

void VideoPlayerEngine::cancelJogGoal() {
    m_dragTarget = -1;
    if (m_jogGoal < 0) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: cancel target=%.2fms reached=%.2fms", m_jogGoal, m_displayMs);
    m_jogGoal = -1;
    m_cachedJog = 0;
    QMutexLocker lock(&m_worker->stepMutex);
    m_worker->jogTarget = -1;
    m_worker->jogSerial.fetchAndAddRelaxed(1);
    m_worker->stepWake.wakeOne();
}

void VideoPlayerEngine::stopJog() {
    cancelJogGoal();
    const bool timeline = timelineActive();
    const bool returning = std::exchange(m_jogReturning, false);
    m_bookmarkEpoch = -1;
    m_wheelClock.invalidate();
    m_jogHeld = false;
    m_cachedJog = 0;
    if (timeline) {
        // Возвращаем обычную очередь кадров и часы PCM без изменения выбранной скорости.
        m_jogRate = 0;
        m_elapsed.restart();
        m_presentation.invalidate();
        if (m_worker && m_worker->jogEpoch == m_epoch.loadRelaxed()) queueVideo(m_positionMs);
        if (m_audioPlayback) {
            SoundManager::instance()->setPcmMix(m_audioPlayback, m_gain, m_speed, m_audioMode, m_displayMs);
            if (!alignAudio(m_positionMs, videoScrubs(m_audioMode, m_speed))) return;
        }
        if (!needsTick()) m_backgroundTimer.stop();
        emit speedChanged();
    } else if (returning || m_jogRate != 0 || m_jogDeferred) updateJog(m_displayMs, 0);
}

bool VideoPlayerEngine::jogGlide() const {
    return !m_wheelClock.isValid() && !m_jogHeld && m_state == Playing && m_jogRate != 0 && qAbs(m_jogRate) <= 1;
}

void VideoPlayerEngine::tickJog() {
    const double dt = m_jogClock.nsecsElapsed() / 1e6;
    if (m_jogHeld) {
        ++m_jogTicks;
        if (m_dragTarget >= 0) followDrag(m_dragTarget, m_requestedJogRate);
        if (m_dragTarget < 0 && dt >= 90.) updateJog(m_displayMs, 0);
        else if (m_jogDeferred) queueJogFrame(m_positionMs, m_cachedJog, true);
        return;
    }
    m_jogClock.start();
    const double goal = m_jogReturning ? m_returnCurve.target : 0.;
    double rate, distance;
    bool settled;
    if (m_jogReturning) {
        auto clock = trajectory(m_displayMs, m_jogRate);
        clock.scale = 1; // Ограничение для этого тика вычисляется ниже по новой скорости.
        const auto point = clock.at(dt);
        distance = point.ms - m_displayMs;
        rate = point.speed;
        m_returnMs += dt;
        settled = m_returnMs >= VideoTempoReturn::Duration || m_returnCurve.start == goal;
    } else {
        // Свободный выбег на паузе или при нулевом ползунке.
        rate = m_jogRate * std::exp(-dt / JogDecayMs);
        distance = (m_jogRate - rate) * JogDecayMs;
        settled = std::abs(rate) < .02;
    }
    const double scale = transportScale(rate, dt);
    const double next = m_displayMs + distance * scale;
    QPointer<VideoPlayerEngine> guard(this);
    updateJog(next, float((settled ? goal : rate) * scale));
    if (guard && m_jogGoal < 0 && m_jogReturning && (settled || (next <= 0 && goal < 0) || (next >= m_durationMs && goal > 0)))
        resumeAfterJog();
}

void VideoPlayerEngine::resumeAfterJog() {
    m_jogReturning = false;
    m_jogRate = 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: resumed at %.2fms slider=%.3fx", m_displayMs, m_sliderRate);
    setMix(m_gain, m_sliderRate);
}

void VideoPlayerEngine::queueJogFrame(qint64 position, int direction, bool cached) {
    QMutexLocker lock(&m_worker->stepMutex);
    if (m_worker->jogEpoch != m_epoch.loadRelaxed()) {
        m_worker->jogEpoch = m_epoch.fetchAndAddRelease(1) + 1;
        clearPending(true);
        m_seekPending = m_decodeEof = false;
        m_cachedJog = 0;
    }
    if (m_synthetic) m_originalPts.storeRelaxed(-1);
    // У worker одна заменяемая цель и не более одного выданного RGB. Позволяем ему закончить
    // конвертацию даже на медленных машинах, если курсор продолжает движение в ту же сторону.
    if (direction != m_cachedJog) m_worker->jogSerial.fetchAndAddRelaxed(1);
    m_cachedJog = direction;
    m_jogDeferred = false;
    m_worker->jogDirection = direction;
    m_worker->jogJump = m_jogHeld || m_wheelClock.isValid();
    m_worker->jogWindow = !timelineActive();
    m_worker->jogWait = m_jogGoal >= 0;
    m_worker->jogTarget = position;
    m_worker->jogQueued = m_jogHeld ? jog_ns() : 0;
    m_worker->stepWake.wakeOne();
    ++m_jogRequests;
    if (cached) ++m_jogCached;
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: target=%lldms direction=%d cached=%d serial=%d",
                (long long)position, direction, cached, m_worker->jogSerial.loadRelaxed());
}

void VideoPlayerEngine::updateJog(double ms, float rate) {
    const double target = std::clamp(ms, 0., double(m_durationMs));
    if ((target == 0 && rate < 0) || (target == m_durationMs && rate > 0)) rate = 0;
    // Упреждение относится к запросу мыши, даже если его выдача и часы PCM ещё ждут декодера.
    forecast(trajectory(target, m_dragTarget >= 0 ? m_requestedJogRate : rate));
    const auto position = qRound64(target);
    const int direction = position < m_positionMs ? -1 : 1;
    const bool ready = !m_cachedPts.empty() && position >= m_cachedPts.front() && position < m_cachedEnd;
    if (ready || !m_jogReturning) m_jogLate.invalidate();
    else if (!m_jogLate.isValid()) m_jogLate.start();
    const bool grace = m_jogReturning && m_jogLate.isValid() && m_jogLate.elapsed() < 60;
    if (m_worker && position != m_positionMs && (m_jogHeld || m_wheelClock.isValid() || m_jogReturning) &&
        (m_jogGoal >= 0 || (!ready && !grace))) {
        if (m_jogGoal < 0 && m_jogReturning && m_audioPlayback &&
            !SoundManager::instance()->jogPcm(m_audioPlayback, {VideoPlaybackClock::Linear, m_displayMs, 0})) {
            onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
            return;
        }
        if (m_jogGoal < 0) m_deliveryClock.start();
        m_jogGoal = target;
        m_requestedJogRate = rate;
        queueJogFrame(position, direction, false);
        if (!m_frameSync && !m_backgroundTimer.isActive()) m_backgroundTimer.start();
        return;
    }
    const float previous = std::exchange(m_jogRate, rate);
    if (jogGlide()) {
        // Возвращаем очередь и RIFE при переходе через 1× и перестраиваем её при смене направления.
        if (m_worker->jogEpoch == m_epoch.loadRelaxed() || (rate < 0) != bool(m_reverse.loadRelaxed())) {
            m_cachedJog = 0;
            m_jogDeferred = false;
            m_reverse.storeRelaxed(rate < 0);
            queueVideo(position);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: glide at %.2fms rate=%.3fx RIFE=%d", target, rate, m_useRife);
        }
    } else if (position == m_positionMs) {
        if (m_jogDeferred && (!m_jogHeld || !rate)) queueJogFrame(position, m_cachedJog, false);
    } else if (m_worker && (m_jogHeld || m_jogReturning || m_wheelClock.isValid() || m_worker->jogEpoch == m_epoch.loadRelaxed())) {
        const bool cached = rate != 0 && ready;
        // Первая цель, разворот и промах передаются сразу. Для одного хода мыши берём последнюю
        // позицию на развёртке. Лента и аудио продолжают получать движения с частотой мыши.
        if (m_jogHeld && cached && direction == m_cachedJog) m_jogDeferred = true;
        else queueJogFrame(position, direction, cached);
    }
    m_jogRate = previous;
    publishJog(target, rate);
}

void VideoPlayerEngine::publishJog(double target, float rate) {
    const auto position = qRound64(target);
    const float previous = std::exchange(m_jogRate, rate);
    if (!rate) m_cachedJog = 0;
    m_displayMs = target;
    m_positionMs = m_elapsedBaseMs = position;
    auto clock = trajectory(target, rate);
    if (m_jogGoal >= 0 || target <= 0 || target >= m_durationMs) clock = {VideoPlaybackClock::Drag, target, rate};
    if (m_audioPlayback && !SoundManager::instance()->jogPcm(m_audioPlayback, clock)) {
        onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
        return;
    }
    if (previous != rate) {
        if (rate == 0 && !m_wheelClock.isValid() && !m_jogReturning) {
            m_backgroundTimer.stop();
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video jog: stopped at %.2fms held=%d", target, m_jogHeld);
        } else if (!m_frameSync && !m_backgroundTimer.isActive()) m_backgroundTimer.start();
        emit speedChanged();
    }
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: position=%.3fms rate=%.3fx held=%d", target, rate, m_jogHeld);
    emit positionChanged(position);
}

void VideoPlayerEngine::setMix(float gain, float speed) {
    gain = std::clamp(gain, 0.f, 1.f);
    if (timelineActive() && speed == this->speed()) {
        m_gain = gain;
        if (m_audioPlayback) SoundManager::instance()->setPcmMix(m_audioPlayback, gain, pcmSpeed(), pcmMode());
        return;
    }
    if (m_jogRate != 0 && speed == m_jogRate) speed = 0; // Изменение громкости во время выбега.
    else if (speed != 0) stopJog();
    speed = std::clamp(speed, m_mode == Slow ? -3.f : .25f, 3.f);
    const bool changed = speed != m_speed;
    if (changed) endRamp();
    if (m_mode == Slow && speed != 0) m_sliderRate = m_lastSlowRate = speed;
    const bool turn = speed != 0 && (speed < 0) != bool(m_reverse.loadRelaxed());
    const auto mode = m_mode == Slow ? m_slowAudio : VideoAudioMode::Repeat;
    const bool scrub = videoScrubs(mode, speed);
    const bool switchAudio = !m_rampClock.isValid() && scrub != videoScrubs(m_audioMode, m_speed);
    if (changed || switchAudio) {
        m_presentation.invalidate();
        if (m_motion) {
            m_motion->retime();
            if (qAbs(speed) > 1) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: original frames only at %.2fx, Vulkan on standby", speed);
        }
        if (m_state == Playing && speed != 0) m_positionMs = clockMs();
        m_flow = 1;
        limitAudio();
        m_elapsedBaseMs = m_positionMs;
        m_elapsed.restart();
        if (turn || switchAudio || speed == 0 || m_speed == 0)
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: rate %.2f -> %.2f position=%lldms reverse=%d scrub=%d",
                        m_speed, speed, (long long)m_positionMs, speed < 0, scrub);
    }
    m_gain = gain;
    m_speed = speed;
    m_audioMode = mode;
    forecast(trajectory(m_displayMs, speed));
    if (m_audioPlayback) SoundManager::instance()->setPcmMix(m_audioPlayback, gain, pcmSpeed(), pcmMode(), m_positionMs);
    if (turn || (changed && m_worker && m_worker->jogEpoch == m_epoch.loadRelaxed())) {
        m_reverse.storeRelaxed(speed < 0);
        if (m_worker && !m_abort.loadRelaxed()) {
            // Смена направления перестраивает только выдачу кадров. Микшер склеит смену режима сам.
            queueVideo(m_positionMs);
            if (m_audioPlayback && !alignAudio(m_positionMs, scrub)) return;
        }
    } else if (m_audioPlayback && (switchAudio || (changed && speed == 0))) {
        if (!alignAudio(m_positionMs, scrub)) return;
    }
    if (changed) {
        if (speed == 0) m_backgroundTimer.stop();
        else if (!m_frameSync && m_state == Playing && !m_backgroundTimer.isActive()) m_backgroundTimer.start();
        emit speedChanged();
    }
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoEngine: gain=%.2f speed=%.2f", gain, speed);
}

qint64 VideoPlayerEngine::pauseFrame(double start, double span) const {
    if (!span) return -1;
    const auto ideal = start + span * .5;
    qint64 best = -1;
    const auto consider = [&](qint64 pts) {
        const double fraction = (pts - start) / span;
        // Не менять направление и не ускоряться в конце. При слишком редких кадрах останется последний оригинал.
        if (pts < 0 || fraction <= 0 || fraction > .8) return;
        // При равном расстоянии выбираем первый по ходу движения, независимо от порядка обхода кеша.
        const auto error = std::abs(pts - ideal);
        const auto previous = std::abs(best - ideal);
        if (best < 0 || error < previous || (error == previous && (span > 0 ? pts < best : pts > best))) best = pts;
    };
    // Индекс знает будущие PTS даже на высоких скоростях, когда тормозной путь длиннее очереди декодера.
    VideoFrameWindow window;
    if (m_worker->marks && m_worker->marks->lookup(qRound64(ideal), window)) {
        for (const auto& mark : window.marks) consider(mark.ms);
    } else {
        const auto next = std::lower_bound(m_cachedPts.begin(), m_cachedPts.end(), ideal);
        if (next != m_cachedPts.end()) consider(*next);
        if (next != m_cachedPts.begin()) consider(*std::prev(next));
        for (const auto& frame : m_pending) consider(m_reverse.loadRelaxed() ? -frame.second : frame.second);
    }
    return best;
}

void VideoPlayerEngine::beginRamp(bool play, qint64 bookmark) {
    const auto startUs = jog_ns() / 1000;
    stopJog();
    if (m_state == Stopped) return;
    if (play && m_mode == Slow && !m_speed && m_sliderRate) setSlowRate(m_sliderRate);
    double position = m_displayMs;
    const bool reversing = m_rampClock.isValid();
    const double factor = reversing ? m_ramp.sample(m_rampClock.nsecsElapsed() / 1e6, m_speed, position)
                                    : double(m_state == Playing);
    if (m_state == Paused && m_worker->stepEpoch == m_epoch.loadRelaxed()) seekMs(m_positionMs);
    if (m_state == Stopped) return;
    m_bookmarkTarget = bookmark;
    m_ramp = {position, factor, play};
    const double duration = m_ramp.durationMs();
    if (!play && bookmark < 0 && std::abs(m_speed) >= VideoPlaybackRamp::AlignRate) {
        const auto span = duration * m_speed * factor;
        m_ramp.stop = pauseFrame(position, span);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video pause: start=%.2fms nominal=%.2fms target=%.0fms rate=%.3fx",
                    position, position + span * .5, m_ramp.stop, m_speed * factor);
    }
    if (play && m_state == Paused) traceResume(startUs);
    m_rampClock.start();
    // При 0× звук удерживаемого фрагмента тоже затихает, хотя видеопозиция не меняется.
    if (!m_frameSync && !m_backgroundTimer.isActive()) m_backgroundTimer.start();
    if (m_motion) m_motion->retime();
    m_audioClock = false;
    if (m_audioPlayback) {
        // Один источник для всего перехода. Менять узел SoundTouch на каждой развёртке не требуется.
        auto* sound = SoundManager::instance();
        // Микшер меняет уровень на каждом отсчёте. При развороте продолжаем с текущего уровня даже между тиками GUI.
        sound->fadePcm(m_audioPlayback, reversing ? -1.f : float(factor), float(play), qRound(duration));
        sound->setPcmMix(m_audioPlayback, m_gain, pcmSpeed(), pcmMode());
        if (!sound->jogPcm(m_audioPlayback, trajectory(position, m_speed * factor))) {
            onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
            return;
        }
        if (!sound->isPcmPlaying(m_audioPlayback)) sound->resumePcm(m_audioPlayback);
    }
    m_paused.storeRelaxed(0);
    setState(Playing);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ramp: play=%d at=%.2fms factor=%.3f rate=%.2fx bookmark=%lld duration=%.1fms RIFE=%d audio=%s",
                play, position, factor, m_speed, (long long)bookmark, duration, m_useRife,
                !m_audioPlayback ? "none" : audioModeName(pcmMode()));
    emit speedChanged();
}

void VideoPlayerEngine::endRamp() {
    if (!m_rampClock.isValid()) return;
    m_rampClock.invalidate();
    if (!needsTick()) m_backgroundTimer.stop();
    if (m_motion) m_motion->retime();
    m_bookmarkTarget = -1;
    m_elapsedBaseMs = m_positionMs;
    m_elapsed.restart();
    m_presentation.invalidate();
    if (m_audioPlayback) {
        // После паузы узел отсоединён. При отмене перехода на ходу мягко возвращаем полный уровень.
        if (m_state == Paused) SoundManager::instance()->fadePcm(m_audioPlayback, 1.f, 1.f, 0);
        else SoundManager::instance()->fadePcm(m_audioPlayback, -1.f, 1.f, 10);
        SoundManager::instance()->setPcmMix(m_audioPlayback, m_gain, m_speed, m_audioMode, m_displayMs);
        if (!alignAudio(m_positionMs, videoScrubs(m_audioMode, m_speed))) return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ramp: end at %lldms state=%d", (long long)m_positionMs, m_state);
    emit speedChanged();
}

void VideoPlayerEngine::togglePlayPause() {
    if (m_state == Finished) seekMs(m_speed < 0 ? m_durationMs : 0);
    if (m_state == Playing || m_state == Paused) beginRamp(!playRequested());
}

void VideoPlayerEngine::startBookmark(qint64 ms) {
    if (m_mode == Slow && m_speed == 0) setMix(m_gain, m_lastSlowRate);
    seekMs(ms);
    if (m_state == Paused) {
        m_bookmarkEpoch = m_epoch.loadRelaxed();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: awaiting exact frame at %lldms epoch=%d", (long long)ms, m_bookmarkEpoch);
    }
}

void VideoPlayerEngine::playBookmark(qint64 ms) {
    if (!m_worker || m_state == Stopped || ms < 0 || ms > m_durationMs) return;
    if (m_state == Playing) beginRamp(false, ms);
    else startBookmark(ms);
}

void VideoPlayerEngine::stepFrame(int direction) {
    stopJog();
    if (direction != -1 && direction != 1) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: invalid frame direction=%d", direction);
        return;
    }
    if (m_state == Playing) pause();
    if (m_state != Paused || !m_worker) return;
    VideoPicture ready;
    QMutexLocker lock(&m_worker->stepMutex);
    if (m_worker->stepEpoch != m_epoch.loadRelaxed()) {
        m_worker->steps.clear();
        // Джог меняет позицию сразу. В очереди Qt ещё может находиться кадр предыдущего движения.
        const bool atCursor = m_seekPending || m_renderFrame.isNull() || m_worker->jogEpoch == m_epoch.loadRelaxed();
        m_worker->stepStartMs = atCursor ? m_positionMs : m_renderPtsMs;
        // Для первого шага вперёд при воспроизведении сосед обычно уже есть в очереди показа.
        if (direction > 0 && !m_reverse.loadRelaxed() && !m_pending.empty() && m_pending.front().second > m_worker->stepStartMs) {
            ready = m_pending.front().first;
            m_worker->stepStartMs = m_pending.front().second;
        }
        m_worker->stepEpoch = m_epoch.fetchAndAddRelease(1) + 1;
        clearPending(true);
        m_seekPending = m_decodeEof = false;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: frame stepping epoch=%d anchor=%lldms direction=%d ready=%d",
                    m_worker->stepEpoch, (long long)m_worker->stepStartMs, direction, !ready.isNull());
    }
    m_worker->steps.push_back(ready.isNull() ? direction : 0);
    m_worker->stepWake.wakeOne();
    lock.unlock();
    if (!ready.isNull()) presentStep(ready, m_worker->stepStartMs);
}

void VideoPlayerEngine::presentStep(const VideoPicture& image, qint64 ptsMs) {
    m_renderFrame = image;
    m_synthetic = false;
    m_positionMs = m_renderPtsMs = ptsMs;
    m_originalPts.storeRelaxed(ptsMs);
    m_displayMs = ptsMs;
    QPointer<VideoPlayerEngine> guard(this);
    const auto generation = m_openGeneration;
    const auto epoch = m_epoch.loadRelaxed();
    emit framePresented();
    if (guard && generation == m_openGeneration && epoch == m_epoch.loadRelaxed()) emit positionChanged(ptsMs);
}

bool VideoPlayerEngine::alignAudio(qint64 ms, bool seek) {
    auto* sound = SoundManager::instance();
    const auto frame = uint64_t(ms) * m_audioSampleRate / 1000;
    if (seek && !sound->seekPcm(m_audioPlayback, frame)) {
        onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
        return false;
    }
    const bool scrub = videoScrubs(m_audioMode, m_speed);
    m_audioClock = !scrub && frame < audioFrames();
    const bool playing = m_state == Playing && (scrub || m_audioClock);
    if (!scrub) limitAudio();
    if (playing && !sound->isPcmPlaying(m_audioPlayback)) sound->resumePcm(m_audioPlayback);
    if (!playing && sound->isPcmPlaying(m_audioPlayback)) sound->pausePcm(m_audioPlayback);
    return true;
}

VideoPlaybackClock VideoPlayerEngine::trajectory(double ms, double rate) const {
    VideoPlaybackClock clock{VideoPlaybackClock::Linear, ms, rate};
    if (m_rampClock.isValid()) {
        clock.kind = VideoPlaybackClock::Ramp;
        clock.rate = m_speed;
        // Последняя развёртка фиксирует конец перехода. Только прогноз заглядывает за него.
        clock.elapsed = std::min(m_ramp.durationMs(), m_rampClock.nsecsElapsed() / 1e6);
        clock.ramp = m_ramp;
    } else if (m_wheelClock.isValid()) {
        clock.kind = VideoPlaybackClock::Wheel;
        clock.elapsed = m_wheelLast - m_wheelDelay;
        clock.scale = m_flow;
        clock.wheel = m_wheel;
    } else if (m_jogReturning) {
        clock.kind = VideoPlaybackClock::Return;
        clock.coast = m_returnCurve;
        clock.elapsed = m_returnMs;
        clock.scale = m_flow;
    } else if (m_jogHeld) clock.kind = VideoPlaybackClock::Drag;
    return clock;
}

void VideoPlayerEngine::forecast(const VideoPlaybackClock& clock) {
    if (!m_worker) return;
    const auto horizon = VideoCachePolicy::horizonMs(m_worker->frameUs.loadRelaxed());
    m_worker->forecastMs.storeRelaxed(qRound(clock.ahead(horizon)));
}

qint64 VideoPlayerEngine::videoBoundary(int direction) const {
    // При развороте внутри кеша ждём только выдачу кадра. Даём микшеру до 35 мс реального времени.
    const auto lead = m_rampClock.isValid() || m_renderFrame.isNull() ? 0 : qRound64(35. * std::abs(m_speed) * m_flow);
    if (m_seekPending) {
        const auto target = m_seekTargetMs.loadRelaxed();
        if (!m_continuous || m_cachedPts.empty()) return target;
        return direction > 0 ? std::min(m_cachedEnd, target + lead) : std::max(m_cachedPts.front(), target - lead);
    }
    // За пределы готового видео разрешаем выйти не более чем на 40 мс исходника.
    const auto grace = std::min<qint64>(40, lead);
    if (direction > 0) return m_videoEndMs + grace;
    return std::max<qint64>(0, (m_pending.empty() ? m_renderPtsMs : -m_pending.back().second) - grace);
}

double VideoPlayerEngine::transportScale(double rate, double dt) {
    if (!m_worker || !rate || m_cachedPts.empty() || m_decodeEof) return m_flow = 1;
    const bool reverse = rate < 0;
    const double reserve = reverse ? m_displayMs - m_cachedPts.front() : m_cachedEnd - m_displayMs;
    const double frame = m_worker->frameUs.loadRelaxed() / 1000.;
    const auto since = m_worker->decodingSince.loadRelaxed();
    const double pending = since ? (jog_ns() - since) / 1e6 : 0.;
    const double wait = reverse ? m_worker->reverseUs.loadRelaxed() / 1000. : std::max(frame, pending);
    // Первую задержку видим до завершения декодирования. SoundTouch доигрывает готовый блок на старой скорости.
    const double budget = wait * 1.25 + std::min(dt, 20.) + (m_audioClock ? 30. : 0.);
    const double desired = wait > 0 && (reverse || wait > 1.)
        ? std::clamp(reserve / (std::abs(rate) * budget), .05, 1.) : 1.;
    const double old = m_flow;
    const double weight = 1 - std::exp(-dt / (desired < old ? (reverse ? 35. : 16.) : 120.));
    m_flow += (desired - old) * weight;
    if (m_flow > .995 && desired == 1) m_flow = 1;
    if (old >= .99 && m_flow < .99)
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video reserve: rate=%.2fx stock=%.1fms frame=%.2fms wait=%.1fms", rate, reserve, frame, wait);
    if (m_flow < 1)
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video reserve: stock=%.1fms wait=%.1fms requested=%.2fx actual=%.2fx", reserve, wait, rate, rate * m_flow);
    return m_flow;
}

void VideoPlayerEngine::limitAudio() {
    if (!m_audioPlayback || !m_audioSampleRate) return;
    const auto edge = m_decodeEof ? UINT64_MAX : uint64_t(videoBoundary(1)) * m_audioSampleRate / 1000;
    SoundManager::instance()->limitPcm(m_audioPlayback, edge, float(m_flow));
}

void VideoPlayerEngine::queueVideo(qint64 ms, bool seek) {
    m_flow = 1;
    m_seekPending = true;
    m_continuous = !seek;
    m_originalPts.storeRelaxed(-1);
    if (m_worker->marks) m_worker->marks->moveTo(ms);
    m_seekTargetMs.storeRelaxed(ms);
    m_epoch.fetchAndAddRelease(1);
    m_decodeEof = false; m_videoEndMs = 0; m_drainReportAt = 0;
    clearPending(!m_cachedPts.empty() && ms >= m_cachedPts.front() && ms < m_cachedEnd);
    limitAudio();
    m_worker->stepWake.wakeOne();
}

void VideoPlayerEngine::seekMs(qint64 ms) {
    if (m_resumeReport.isActive()) reportResume("seek");
    endRamp();
    stopJog();
    if (!m_worker || m_abort.loadRelaxed()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: seek ignored without active worker target=%lldms", (long long)ms); return;
    }
    if (ms < 0) ms = 0;
    if (m_durationMs > 0 && ms > m_durationMs) ms = m_durationMs;
    queueVideo(ms, true);
    if (m_audioPlayback && !alignAudio(ms)) return;
    m_elapsedBaseMs = ms; m_elapsed.restart();
    m_positionMs = ms;
    m_displayMs = ms;
    if (m_state == Finished) setState(Paused);
    emit positionChanged(ms);
}

void VideoPlayerEngine::stop() {
    if (m_resumeReport.isActive()) reportResume("stop");
    m_rampClock.invalidate();
    m_wheelClock.invalidate();
    m_bookmarkTarget = m_bookmarkEpoch = -1;
    m_jogGoal = -1;
    m_flow = 1;
    m_starved.invalidate();
    m_dragTarget = -1;
    m_jogHeld = m_jogReturning = false;
    m_jogDeferred = false;
    m_cachedJog = 0;
    m_jogRate = 0;
    if (m_worker) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: stop generation=%llu state=%d position=%lldms pending=%zu PCM=%llu",
        (unsigned long long)m_openGeneration, (int)m_state, (long long)m_positionMs, m_pending.size(),
        (unsigned long long)m_audioPlayback);
    ++m_openGeneration;
    m_abort.storeRelaxed(1);
    m_motion.reset();
    m_decodeEof = false; m_videoEndMs = 0; m_audioClock = false; m_pcm.reset(); m_drainReportAt = 0;
    clearPending();
    m_renderFrame = {};
    m_synthetic = false;
    if (m_audioPlayback) SoundManager::instance()->stopPcm(m_audioPlayback);
    m_audioPlayback = 0; m_audioSampleRate = 0; m_hasAudio = false;
    m_positionMs = 0;
    m_displayMs = 0;
    m_originalPts.storeRelaxed(-1);
    m_durationMs = 0;
    setState(Stopped);
}

void VideoPlayerEngine::close() {
    stop();
    if (m_thread) {
        m_abort.storeRelaxed(1);
        m_thread->quit();
        if (!m_thread->wait(2000)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video close: decoder still running after 2 seconds");
            m_thread->wait();
        }
        delete m_worker;
        m_worker = nullptr;
        delete m_thread;
        m_thread = nullptr;
    }
}

double VideoPlayerEngine::timerPosition() const {
    const VideoPlaybackClock clock{VideoPlaybackClock::Linear, m_elapsedBaseMs, m_speed * m_flow};
    return std::max(0., clock.at(m_elapsed.nsecsElapsed() / 1e6).ms);
}

qint64 VideoPlayerEngine::clockMs() {
    if (m_audioClock) {
        auto* sound = SoundManager::instance();
        const uint64_t cursor = sound->pcmCursor(m_audioPlayback);
        if (sound->isPcmPlaying(m_audioPlayback))
            return (qint64)(cursor * 1000 / (uint64_t)m_audioSampleRate);
        // Если устройство остановилось до определения длины, продолжим с последней позиции.
        m_audioClock = false;
        const auto frames = audioFrames();
        const auto end = frames == VideoPcm::UnknownLength ? cursor : frames;
        m_elapsedBaseMs = std::max(m_positionMs, (qint64)((end * 1000 + m_audioSampleRate - 1) / m_audioSampleRate));
        if (frames == VideoPcm::UnknownLength) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: playback stopped before EOF cursor=%llu", (unsigned long long)cursor);
            sound->stopPcm(m_audioPlayback);
            m_audioPlayback = 0;
            m_audioSampleRate = 0;
            m_hasAudio = false;
            m_pcm.reset();
        }
        m_elapsed.restart(); m_drainReportAt = 0;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoEngine: audio ended cursor=%llu/%llu timer_from=%lldms",
            (unsigned long long)cursor, (unsigned long long)end, (long long)m_elapsedBaseMs);
    }
    return qRound64(timerPosition());
}

void VideoPlayerEngine::prepareMotion() {
    if (!m_frameSync || !m_useRife || m_motion || !m_worker || m_abort.loadRelaxed() || !m_videoWidth || !m_videoHeight) return;
    m_motion = std::make_unique<VideoMotion>(m_pending, m_mode == Slow, QSize(m_videoWidth, m_videoHeight));
}

void VideoPlayerEngine::setFrameSync(bool enabled) {
    if (m_frameSync == enabled) return;
    m_frameSync = enabled;
    if (m_motion) m_motion->retime();
    if (enabled) { m_backgroundTimer.stop(); prepareMotion(); }
    else if (needsTick()) m_backgroundTimer.start();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: frame sync=%d background clock=%d", enabled, m_backgroundTimer.isActive());
}

void VideoPlayerEngine::setState(State s) {
    if (m_state == s) return;
    if (s != Playing && m_resumeReport.isActive()) reportResume(s == Paused ? "pause" : "end");
    if (s == Paused) m_pauseAge.start();
    else m_pauseAge.invalidate();
    if (m_audioPlayback) SoundManager::instance()->setVideoPaused(m_audioPlayback, s == Paused);
    m_state = s;
    m_presentation.invalidate();
    if (!m_frameSync && needsTick()) m_backgroundTimer.start();
    else m_backgroundTimer.stop();
    emit stateChanged((int)s);
}

QImage VideoPlayerEngine::currentFrame() const {
#ifdef Q_OS_WIN
    if (m_renderFrame.nv12 && m_renderFrame.rgb.isNull()) m_renderFrame.rgb = videoSnapshot(*m_renderFrame.nv12);
#endif
    return m_renderFrame.rgb;
}

bool VideoPlayerEngine::originalReady(qint64 ptsMs) const {
    if (ptsMs == m_originalPts.loadRelaxed() && (!m_synthetic || m_motion)) return true;
    if (std::binary_search(m_cachedPts.cbegin(), m_cachedPts.cend(), ptsMs)) return true;
    const auto stamp = m_reverse.loadRelaxed() ? -ptsMs : ptsMs;
    const auto it = std::lower_bound(m_pending.cbegin(), m_pending.cend(), stamp,
                                     [](const auto& item, qint64 value) { return item.second < value; });
    return it != m_pending.cend() && it->second == stamp;
}

void VideoPlayerEngine::clearPending(bool keepCache) {
    m_presentation.invalidate();
    if (!keepCache) m_cachedPts.clear();
    if (m_motion) m_motion->reset();
    m_buffered.fetchAndSubRelaxed((int)m_pending.size());
    m_pending.clear();
}

void VideoPlayerEngine::onWorkerOpened(int width, int height, qint64 durationMs, bool hasAudio, int rotation) {
    m_videoRotation = rotation;
    m_videoWidth = width;
    m_videoHeight = height;
    prepareMotion();
    m_durationMs = durationMs;
    m_hasAudio = hasAudio;
    const uint64_t generation = m_openGeneration; QPointer<VideoPlayerEngine> guard(this);
    emit opened(width, height, durationMs, hasAudio);
    if (!guard || generation != m_openGeneration) return;
    if (!hasAudio) {
        m_elapsedBaseMs = m_positionMs; // Обработчик opened может уже запросить seek.
        m_elapsed.restart();
        setState(Playing);
    }
}

uint64_t VideoPlayerEngine::audioFrames() const {
    return m_pcm ? uint64_t(m_pcm->frames.load()) : 0;
}

void VideoPlayerEngine::onAudioDecoded(std::shared_ptr<VideoPcm> pcm) {
    auto* sound = SoundManager::instance();
    if (m_audioPlayback) sound->stopPcm(m_audioPlayback);
    m_pcm = std::move(pcm);
    m_audioSampleRate = m_pcm ? m_pcm->rate : 0;
    const auto target = uint64_t(m_positionMs * m_audioSampleRate / 1000);
    m_audioPlayback = m_pcm ? sound->playVideoPcm(m_pcm, target, m_gain, pcmSpeed(), pcmMode()) : 0;
    m_hasAudio = m_audioPlayback != 0;
    m_audioClock = false;
    if (m_hasAudio) {
        if (m_state == Paused) sound->setVideoPaused(m_audioPlayback, true);
        if (m_compressorDb) sound->setVideoCompressor(m_audioPlayback, m_compressorDb);
        limitAudio();
        const bool scrub = videoScrubs(pcmMode(), pcmSpeed());
        m_audioClock = !scrub && target < audioFrames();
        if (m_state != Paused && (scrub || m_audioClock)) sound->resumePcm(m_audioPlayback);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: audio started rate=%d channels=%d whole=%d target=%llu",
                    m_audioSampleRate, m_pcm->channels, m_pcm->whole, (unsigned long long)target);
    } else {
        m_pcm.reset();
        m_audioSampleRate = 0;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoEngine: no audio data, video only");
    }
    m_elapsedBaseMs = m_positionMs;
    m_elapsed.restart();
    if (m_state != Paused) setState(Playing);
}

void VideoPlayerEngine::onFrameDecoded(const VideoPicture& image, qint64 ptsMs, qint64 endMs, int epoch) {
    if (epoch != m_epoch.loadRelaxed()) {
        m_buffered.fetchAndSubRelaxed(1);  /* устаревший кадр после seek — не будет показан */
        return;
    }
    m_videoEndMs = std::max(m_videoEndMs, endMs);
    if (m_worker->stepEpoch == epoch) {
        m_buffered.fetchAndSubRelaxed(1);
        m_worker->stepWake.wakeOne();
        presentStep(image, ptsMs);
        return;
    }
    const bool jog = m_worker->jogEpoch == epoch;
    const bool seek = std::exchange(m_seekPending, false);
    if (!jog) limitAudio();
    const bool first = m_renderFrame.isNull() && (m_speed == 0 || ptsMs <= m_positionMs) && (m_state == Playing || m_hasAudio);
    if (jog || first || (seek && (m_state == Paused || m_speed == 0 || m_reverse.loadRelaxed()))) {
        m_buffered.fetchAndSubRelaxed(1);
        if (jog) {
            if (m_jogHeld) ++m_jogShown;
            m_worker->stepWake.wakeOne();
        }
        QPointer<VideoPlayerEngine> guard(this);
        if (seek && m_bookmarkEpoch == epoch && m_state == Paused && !m_renderFrame.isNull()) {
            const auto generation = m_openGeneration;
            emit bookmarkFrameChanging();
            if (!guard || generation != m_openGeneration || epoch != m_epoch.loadRelaxed()) return;
        }
        m_renderFrame = image;
        m_synthetic = false;
        m_renderPtsMs = ptsMs;
        m_originalPts.storeRelaxed(ptsMs);
        if (!jog) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: first frame epoch=%d pts=%lldms paused=%d", epoch, (long long)ptsMs, m_state == Paused);
        emit framePresented();
        if (guard && seek && m_bookmarkEpoch == epoch && m_epoch.loadRelaxed() == epoch && m_state == Paused) beginRamp(true);
        return;
    }
    m_pending.push_back({ image, m_reverse.loadRelaxed() ? -ptsMs : ptsMs });
}

void VideoPlayerEngine::onWorkerError(const QString& msg) {
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoEngine: %s", qPrintable(msg));
    const uint64_t generation = m_openGeneration; QPointer<VideoPlayerEngine> guard(this);
    stop();
    if (guard && m_openGeneration == generation + 1) emit error(msg);
}

void VideoPlayerEngine::onDecodeFinished(int epoch) {
    if (epoch != m_epoch.loadRelaxed()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: stale EOF ignored epoch=%d current=%d", epoch, m_epoch.loadRelaxed()); return;
    }
    m_decodeEof = true;
    limitAudio();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoEngine: draining epoch=%d pending=%zu video_end=%lldms position=%lldms state=%d",
        epoch, m_pending.size(), (long long)m_videoEndMs, (long long)m_positionMs, (int)m_state);
}

double VideoPlayerEngine::presentationTime(qint64 clock) {
    if (!m_audioClock) return timerPosition();
    // PCM поступает порциями. Между развёртками ведём ленту и RIFE по монотонным часам,
    // плавно выбирая расхождение с микшером за пределами одного звукового кванта.
    const double delta = m_presentation.isValid() ? m_presentation.nsecsElapsed() * double(m_speed) * m_flow / 1e6 : 0.;
    m_presentation.start();
    if (delta <= 0.) return clock;
    const auto time = m_displayMs + delta;
    const auto error = clock - time;
    if (qAbs(error) <= 10. * m_speed) return time;
    if (qAbs(error) > 100.) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: resync PCM time=%.2fms clock=%lldms", time, (long long)clock);
        return clock;
    }
    return time + std::clamp(error, -.05 * delta, .05 * delta);
}

void VideoPlayerEngine::presentTick(double periodMs) {
    QPointer<VideoPlayerEngine> guard(this);
    if (m_wheelClock.isValid()) { tickWheel(); return; }
    if (m_jogGoal >= 0) return;
    const bool jog = m_jogReturning || m_jogRate != 0;
    if (jog) {
        tickJog();
        if (!guard || m_jogGoal >= 0 || !jogGlide()) return;
    } else if (m_state != Playing || (m_speed == 0 && !m_rampClock.isValid())) return;
    const uint64_t generation = m_openGeneration; const int epoch = m_epoch.loadRelaxed();
    const bool ramp = m_rampClock.isValid();
    const double rampMs = ramp ? m_rampClock.nsecsElapsed() / 1e6 : 0.;
    const bool rampDone = ramp && rampMs >= m_ramp.durationMs();
    const auto motion = trajectory(m_displayMs, m_speed * m_flow);
    if (!jog) forecast(motion);
    const auto point = motion.at(0);
    const double factor = ramp && m_speed ? point.speed / m_speed : 1.;
    if (ramp) m_displayMs = std::clamp(point.ms, 0., double(m_durationMs));
    qint64 clk = ramp ? qRound64(m_displayMs) : jog ? m_positionMs : clockMs();
    // Обе очереди упорядочены по ходу показа. Снаружи позиция и метки всегда в координатах файла.
    const int direction = m_reverse.loadRelaxed() ? -1 : 1;
    const double rate = qAbs(speed()) * factor;
    const bool interpolate = m_frameSync && m_motion && rate <= 1 && (ramp || rate < 1 || m_mode != Native);
    if (!jog && !ramp) m_displayMs = (interpolate || m_mode == Slow) ? presentationTime(clk) : double(clk);
    // Ограничение относится только к текущей очереди. EOF разрешает доиграть более длинную дорожку PCM.
    const auto allowed = videoBoundary(direction);
    const auto edge = direction > 0 ? std::max(m_positionMs, allowed) : std::min(m_positionMs, allowed);
    const bool waiting = !m_decodeEof && !jog && direction * (m_displayMs - edge) > 0;
    if (waiting) {
        if (!m_starved.isValid()) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video playback: waiting at %lldms requested=%.2fx", (long long)edge, m_speed);
            m_starved.start();
        }
        m_displayMs = clk = edge;
        m_elapsedBaseMs = edge;
        m_elapsed.restart();
        m_presentation.invalidate();
    } else if (m_starved.isValid()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video playback: resumed after %lldms ready=%lldms",
                    (long long)m_starved.elapsed(), (long long)edge);
        m_starved.invalidate();
    }
    if (!jog && !ramp) {
        const auto old = m_flow;
        if (transportScale(m_speed, periodMs) != old) {
            if (!m_audioClock) {
                m_elapsedBaseMs = m_displayMs;
                m_elapsed.restart();
            }
            limitAudio();
        }
    }
    const double due = direction * m_displayMs;

    VideoPicture show;
    bool have = false;
    // У оригиналов и вставок одна граница развёртки. Иначе при фазовом сдвиге PTS
    // оба кадра могут попасть на один тик, а соседний тик останется без обновления.
    const double deadline = due + (interpolate ? periodMs * rate * .25 : 0.);
    while (!m_pending.empty() && m_pending.front().second <= deadline) {
        if (have && (++m_skipped == 1 || !(m_skipped % 30)))
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoEngine: coalesced frames=%u epoch=%d clock=%lldms next=%lldms pending=%zu",
                        m_skipped, epoch, (long long)clk, (long long)m_pending.front().second, m_pending.size());
        show = m_pending.front().first;
        m_renderPtsMs = direction * m_pending.front().second;
        m_pending.pop_front();
        m_buffered.fetchAndSubRelaxed(1);
        have = true;
    }
    if (rampDone && !m_ramp.play && m_bookmarkTarget < 0 && std::abs(m_speed) >= VideoPlaybackRamp::AlignRate) {
        // При очень медленном ходе или быстром развороте до следующего кадра можно не доехать.
        // Восстанавливаем оригинал, а не последний синтезированный RIFE кадр.
        if (!have && m_synthetic && m_motion && !m_motion->original().isNull() && originalPts() >= 0) {
            show = m_motion->original();
            m_renderPtsMs = originalPts();
            have = true;
        }
        if (have || (!m_synthetic && originalPts() >= 0)) {
            if (m_ramp.stop >= 0 && m_renderPtsMs != clk)
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video pause: target=%lldms unavailable, using original=%lldms",
                           (long long)clk, (long long)m_renderPtsMs);
            // Если видео закончилось раньше аудио, сохраняем позицию в звуковом хвосте.
            const bool audioTail = m_decodeEof && direction > 0 && clk >= m_videoEndMs && m_audioSampleRate > 0 &&
                                   audioFrames() * 1000 > uint64_t(m_videoEndMs) * m_audioSampleRate;
            if (!audioTail) m_displayMs = clk = m_renderPtsMs;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video pause: position=%lldms frame=%lldms original=%d",
                    (long long)clk, (long long)m_renderPtsMs, have || !m_synthetic);
    }
    // Короткие фрагменты следуют видеочасам. Их источник непрерывен и не определяет EOF.
    const bool scrub = m_audioPlayback && videoScrubs(m_audioMode, m_speed);
    if (!jog && m_audioPlayback && (ramp || scrub)) {
        const auto pcm = waiting ? VideoPlaybackClock{VideoPlaybackClock::Linear, m_displayMs, 0}
                                 : ramp ? motion : trajectory(m_displayMs, m_speed * m_flow);
        if (!SoundManager::instance()->jogPcm(m_audioPlayback, pcm)) {
            onWorkerError(QCoreApplication::translate("ChatGui", "Cannot seek video"));
            return;
        }
    }
    const bool audioDone = scrub || !m_hasAudio || !SoundManager::instance()->isPcmPlaying(m_audioPlayback);
    const qint64 audioEnd = m_audioSampleRate > 0 ? (qint64)((audioFrames() * 1000 + m_audioSampleRate - 1) / m_audioSampleRate) : 0;
    const qint64 end = direction < 0 ? 0 : std::max(m_videoEndMs, audioEnd);
    const bool complete = !ramp && !jog && m_decodeEof && m_pending.empty() && (direction < 0 ? clk == 0 : clk >= end && audioDone);
    m_positionMs = complete ? end : clk;
    if (complete) {
        m_displayMs = end;
        if (scrub) SoundManager::instance()->pausePcm(m_audioPlayback);
    }
    if (have) {
        m_originalPts.storeRelaxed(m_renderPtsMs);
        m_renderFrame = show;
        m_synthetic = false;
    }
    if (m_motion && m_motion->failed()) {
        m_motion.reset();
        m_useRife = false;
    }
    if (m_frameSync && m_motion && !m_seekPending && rate > 0 && rate <= 1 && !m_renderFrame.isNull()) {
        auto pts = direction * m_renderPtsMs;
        if (!interpolate) {
            if (!m_synthetic) m_motion->standby(m_renderFrame, pts);
        } else if (m_motion->tick(deadline, periodMs, rate, !m_synthetic, m_renderFrame, pts)) {
            m_renderPtsMs = direction * pts;
            m_synthetic = true;
            have = true;
        }
    }
    if (have) {
        emit framePresented();
        if (!guard || generation != m_openGeneration || epoch != m_epoch.loadRelaxed() || m_state != Playing) return;
    }
    if (jog) return; // Лента и звук уже обновлены в updateJog().
    emit positionChanged(m_positionMs);
    if (!guard || generation != m_openGeneration || epoch != m_epoch.loadRelaxed() || m_state != Playing) return;

    if (rampDone && m_rampClock.isValid()) {
        const auto bookmark = m_bookmarkTarget;
        if (!m_ramp.play) {
            m_paused.storeRelaxed(1);
            if (m_audioPlayback) SoundManager::instance()->pausePcm(m_audioPlayback);
            setState(Paused);
        }
        endRamp();
        if (bookmark >= 0 && m_state == Paused) startBookmark(bookmark);
        return;
    }
    if (m_decodeEof && m_elapsed.elapsed() - m_drainReportAt >= 1000) {
        m_drainReportAt = m_elapsed.elapsed();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "VideoEngine: drain epoch=%d position=%lldms pending=%zu video_end=%lldms PCM=%llu/%llu playing=%d audio_clock=%d",
            epoch, (long long)clk, m_pending.size(), (long long)m_videoEndMs,
            (unsigned long long)SoundManager::instance()->pcmCursor(m_audioPlayback), (unsigned long long)audioFrames(),
            SoundManager::instance()->isPcmPlaying(m_audioPlayback), m_audioClock);
    }
    if (complete) {
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoEngine: playback finished epoch=%d position=%lldms video_end=%lldms audio_done=%d",
            epoch, (long long)m_positionMs, (long long)m_videoEndMs, audioDone);
        setState(Finished);
        if (guard && generation == m_openGeneration && epoch == m_epoch.loadRelaxed() && m_state == Finished) emit finished();
    }
}

#include "videoplayer_engine.moc"
