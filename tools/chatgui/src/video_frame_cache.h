/* Общий кеш оригиналов для воспроизведения и шагов. Только поток декодера.
 * На открытии step(+1) читает с начала. При смене эпохи seek() выбирает позицию в кеше
 * или читает от ключа. Между командами refill() пополняет запас для шагов и реверса,
 * refillJog() сдвигает окно оригиналов по направлению джога.
 * Объекты FFmpeg заимствованы, кеш владеет только ссылками на декодированные кадры. */
#pragma once

#include <QAtomicInt>
#include <QElapsedTimer>
#include <QVector>
#include <QScopeGuard>
#include <algorithm>
#include <deque>
#include <limits>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
}
#include "debug_config.h"
#include "video_frame_marks.h"
#include "video_cache_policy.h"
#include "video_picture.h"
#ifdef Q_OS_WIN
#include "video_dxgi.h"
#endif

class VideoFrameCache {
public:
    struct Release { void operator()(AVFrame* frame) const { av_frame_free(&frame); } };
    struct Item {
        std::unique_ptr<AVFrame, Release> frame; // Оригинал в RAM, в том числе NV12 после VAAPI.
        std::shared_ptr<VideoNv12> nv12; // Аппаратный оригинал вне пула декодера.
        qint64 ms = 0, end = 0; // Интервал показа в мс.
        size_t bytes = 0; // Объём с учётом выравнивания.
    };
    static constexpr int Ahead = 5; // Минимальный запас, включая очередь выдачи в GUI.

    VideoFrameCache(AVFormatContext* format, int stream, AVCodecContext* decoder, AVPacket* packet, AVFrame* scratch,
                    QAtomicInt* abort, QAtomicInt* epoch, qint64 estimatedDuration, VideoFrameMarks* marks, QAtomicInt* jogSerial)
        : m_format(format), m_stream(stream), m_decoder(decoder), m_packet(packet), m_frame(scratch),
          m_abort(abort), m_epoch(epoch), m_base(format->streams[stream]->time_base), m_estimatedDuration(estimatedDuration),
          m_marks(marks), m_jogSerial(jogSerial) {}

    qint64 cachedEndMs() const { return m_frames.empty() ? 0 : m_frames.back().end; } // Конец показа последнего оригинала.
    // Учитываем реальный интервал PTS, в том числе у VFR. Не раздуваем очередь RGB на больших разрешениях.
    bool queueFull(int queued, qint64 shown, int direction, int forecastMs) {
        const auto size = int64_t(m_decoder->width) * m_decoder->height * 4;
        const int cap = std::clamp<int64_t>((64 << 20) / std::max<int64_t>(1, size), Ahead, 24);
        const auto aheadMs = std::max(0, direction * forecastMs);
        return queued >= Ahead && (queued >= cap || shown < 0 || direction * (m_position - shown) >= aheadMs);
    }
    // Оценки в мкс. Считаем только работу декодера и сохранение в RAM, без ожидания GUI.
    qint64 decodeUs() const { return qRound64(m_frameUs); }
    qint64 reverseUs() const {
        if (m_begin || m_frames.empty() || !m_frameUs) return 0;
        const auto edge = m_frames.front().ms;
        if (edge <= 0) return 0;
        const auto* key = m_prefix.empty() ? previousKey(edge - 1) : nullptr;
        const auto start = !m_prefix.empty() ? m_prefix.back().ms : key ? ms(key->timestamp)
                           : std::max<qint64>(0, edge - m_lastGop);
        const auto frames = std::max(1., std::ceil(double(edge - start) / std::max<qint64>(1, m_estimatedDuration)));
        return qRound64((frames + 1) * m_frameUs + (m_prefix.empty() ? m_seekUs : 0));
    }

    size_t bytes() const { return m_bytes; } // Включает недостроенный предыдущий GOP.
    size_t capacity() const { // Сколько кадров этого видео в среднем поместится при текущем лимите.
        const auto count = m_frames.size() + m_prefix.size();
        return count ? std::min(m_maxFrames, m_maxBytes / (m_bytes / count)) : m_maxFrames;
    }

    // Сменить лимит без перемотки. Вытесняем дальнее упреждение, затем самую старую историю.
    void resize(int mb) {
        m_maxBytes = size_t(mb) * VideoCachePolicy::MB;
        m_maxFrames = size_t(mb);
        if (m_bytes > m_maxBytes || m_frames.size() + m_prefix.size() > m_maxFrames) discardPrefix();
        while (m_bytes > m_maxBytes || m_frames.size() > m_maxFrames) {
            if (remaining(1) > Ahead || (!remaining(-1) && remaining(1))) dropLast();
            else dropFirst();
        }
        m_changed = true;
        m_report.invalidate();
    }

    // Конец показа в мс. Та же граница используется при поиске и при доигрывании последнего кадра.
    qint64 endMs(const AVFrame* frame) const {
#if LIBAVUTIL_VERSION_MAJOR >= 58
        const int64_t duration = frame->duration;
#else
        const int64_t duration = frame->pkt_duration;
#endif
        return ms(frame->pts) + (duration > 0 ? std::max<qint64>(1, ms(duration)) : m_estimatedDuration);
    }

    // Кадр для миниатюры, без изменения курсора и пополнения кеша. Заимствован до следующей операции.
    const Item* preview(qint64 target) const {
        return contains(target) ? frameAt(target) : nullptr;
    }

    // Перейти к target (мс) и вернуть кадр под курсором. Для шага оставляем точную опору между
    // оригиналами, в том числе после RIFE. Результат заимствован до следующего обращения, код ошибки — FFmpeg.
    int seek(qint64 target, int generation, bool stepping, const Item*& result, bool jog, int serial, bool mayJump, bool& partial) {
        m_jogTurn = jog && generation == m_generation && m_serial != serial;
        m_serial = serial;
        const auto decodedBefore = m_decoded;
        QElapsedTimer timer;
        timer.start();
        const bool changed = generation != m_generation;
        m_generation = generation;
        if (changed) { m_changed = true; m_filling = false; } // Публикуем снимок новой эпохи даже при попадании в кеш.
        bool hit = contains(target);
        // Левый край наращиваем целыми GOP. Поиск предыдущего ключа не удаляет уже готовую историю.
        if (jog && !hit && !m_frames.empty() && target < m_frames.front().ms) {
            const auto gap = m_frames.front().ms - target;
            const auto interval = keyInterval(m_frames.front().ms);
            if (!mayJump || !interval || gap <= interval) {
                while (!m_frames.empty() && target < m_frames.front().ms && !m_begin) {
                    m_position = m_frames.front().ms;
                    const int rc = prepend();
                    if (rc == AVERROR_EOF) break;
                    if (rc < 0) return rc;
                }
                hit = contains(target) || (m_begin && !m_frames.empty() && target < m_frames.front().ms);
            }
        }
        // Большой скачок внутри GOP продолжаем от декодированного хвоста, без повторного прохода от ключа.
        bool extend = false;
        partial = false;
        if (jog && !hit && !m_frames.empty() && target > m_frames.back().ms) {
            const auto gap = target - cachedEndMs();
            const auto interval = keyInterval(m_frames.back().ms);
            extend = !mayJump || !interval || gap <= interval;
            if (!extend || !m_forward)
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video cache: forward gap=%lldms GOP=%lldms action=%s",
                            (long long)gap, (long long)interval, extend ? "restore tail" : "seek key");
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video cache: forward gap=%lldms GOP=%lldms extend=%d", (long long)gap, (long long)interval, extend);
        } else if (m_forward && !m_frames.empty() && target > m_frames.back().ms) {
            const auto* key = previousKey(target);
            const auto tail = m_frames.back().ms;
            // У части контейнеров индекс появляется только при первом seek. Дальний переход без него доверяем демультиплексору.
            const auto* stream = m_format->streams[m_stream];
            const bool indexed = stream->nb_frames && avformat_index_get_entries_count(stream) >= stream->nb_frames;
            if (jog || indexed) extend = key ? ms(key->timestamp) <= tail : target - tail <= 32 * m_estimatedDuration;
        }
        if (hit) {
            ++m_hits;
        } else {
            const auto first = m_frames.empty() ? 0 : m_frames.front().ms;
            const auto last = m_frames.empty() ? -1 : m_frames.back().ms;
            if (!extend) {
                discardPrefix();
                m_blockSize = 0;
                const int rc = seekDecoder(target);
                if (rc < 0) return rc;
                m_frames.clear();
                m_bytes = 0;
                m_begin = target == 0;
                m_end = false;
                m_forward = true;
            }
            // Запоминаем и опорные кадры до цели, но конвертируем в RGB только саму цель.
            do {
                const int next = append();
                if (next == AVERROR_EOF && !m_frames.empty()) break;
                if (next < 0) return next;
                const auto stamp = ms(m_frame->pts);
                if (stamp >= first && stamp <= last) ++m_overlap;
                // Не держим курсор на месте до конца длинного прохода. Следующая порция продолжит с хвоста.
                if (jog && extend && endMs(m_frame) <= target && timer.elapsed() >= 5) {
                    partial = true;
                    break;
                }
            } while (endMs(m_frame) <= target);
        }
        if (cancelled()) return AVERROR_EXIT;
        result = frameAt(target);
        m_position = stepping ? target : result->ms;
        if (changed || (!hit && timer.elapsed() >= 80)) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video cache: epoch=%d target=%lldms source=%s frame=%lldms stepping=%d jog=%d decoded=%llu elapsed=%lldms",
                        generation, (long long)target, hit ? "cache" : extend ? "tail" : "key", (long long)result->ms, stepping, jog,
                        (unsigned long long)(m_decoded - decodedBefore), (long long)timer.elapsed());
            m_report.invalidate();
        }
        return 0;
    }

    // Сосед по времени показа, direction = ±1. Возврат 0 и заимствованный кадр, EOF, отмена либо ошибка FFmpeg.
    int step(int direction, const Item*& result) {
        if (cancelled()) return AVERROR_EXIT;
        size_t count = remaining(direction);
        if (count) ++m_hits;
        else if (direction > 0) {
            const int rc = append();
            if (rc < 0) return rc;
            result = m_frames.empty() ? &m_extra : &m_frames.back();
            m_position = result->ms;
            return 0;
        } else {
            const int rc = prepend();
            if (rc < 0) return rc;
            count = remaining(-1);
            if (!count) return AVERROR_EOF;
        }
        const auto& item = m_frames[direction < 0 ? count - 1 : m_frames.size() - count];
        m_position = item.ms;
        result = &item;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video cache: hit direction=%d pts=%lldms remaining=%zu", direction, (long long)m_position, count - 1);
        return 0;
    }

    // Подписанный путь в мс исходника за горизонт прогноза. Уступаем GUI после каждого оригинала,
    // даже при восстановлении декодера от ключа. true — продолжить при следующем простое.
    bool refillJog(int forecastMs) {
        if (!forecastMs || cancelled() || m_frames.empty()) return false;
        const bool forward = forecastMs > 0;
        if (forward ? m_end : m_begin) return false;
        const auto limit = capacity();
        if (limit < 2) return false;
        const auto count = remaining(forward ? 1 : -1);
        const auto target = limit * 3 / 5;
        // На первом движении после разворота бережём запас для повторного взмаха.
        if (count >= target) return false;
        if (m_jogTurn && count >= VideoCachePolicy::turnReserve(limit)) {
            ++m_jogHolds;
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog prefetch: hold on turn path=%dms frames=%zu/%zu", forecastMs, count, limit);
            return false;
        }
        m_jogTurn = false;
        const auto stock = forward ? m_frames.back().ms - m_position : m_position - m_frames.front().ms;
        const double wait = forward ? 0. : reverseUs() / 1000.;
        const double horizon = VideoCachePolicy::horizonMs(decodeUs());
        const bool urgent = stock < std::abs(forecastMs) * std::max(1., 1.25 * wait / horizon);
        // При достаточном запасе оставляем декодер на том краю, где уже начато чтение.
        if (m_forward != forward && count * 3 >= limit && !urgent) return false;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog prefetch: path=%dms stock=%lldms frames=%zu/%zu GOP=%.1fms urgent=%d",
                    forecastMs, (long long)stock, count, target, wait, urgent);
        if (forward) {
            if (m_frames.front().ms >= m_position && m_bytes + m_frames.back().bytes > m_maxBytes) return false;
            return append(true) == 0;
        }
        // Не перечитываем длинный GOP ради нескольких кадров. При угрозе опустошения
        // начинаем заранее и разрешаем занять ещё пятую часть окна за счёт будущего.
        if (m_prefix.empty()) {
            const auto room = target - count;
            if (!urgent && count * 5 >= limit * 2 && (!m_blockSize || m_blockSize > room)
                && (!m_marks || !m_marks->previousKeyFits(m_frames.front().ms, room))) return false;
            ++m_jogGops;
        }
        return prepend(true, urgent ? limit / 5 : limit - target - 1) >= 0;
    }

    // Один короткий проход между проверками команд GUI. true — продолжить при следующем простое.
    bool refill(int direction, int forecastMs = 0) {
        if (cancelled() || m_frames.empty()) return false;
        if (direction > 0) {
            m_filling = false;
            const auto count = remaining(1);
            if (m_end || count >= 24 || (count >= Ahead && m_frames.back().ms - m_position >= forecastMs)) return false;
            if (m_frames.front().ms >= m_position && m_bytes + m_frames.back().bytes > m_maxBytes) return false;
            return append(true) == 0;
        }
        const auto limit = capacity();
        const auto behind = remaining(-1);
        if (m_begin || !limit) return false;
        // Можно вытеснить дальнее будущее. Если для очередного GOP доступно <20%, подождём,
        // кроме случая, когда он помещается целиком. Срочный step() не зависит от порога.
        const auto keep = behind + 1 + std::min<size_t>(Ahead, remaining(1));
        const auto room = limit > keep ? limit - keep : 0;
        if (m_prefix.empty()) {
            if (!room) { m_filling = false; return false; }
            const auto edge = m_frames.front().ms;
            // Если место заканчивается, разрешаем только подтверждённый целый блок. В индексах MP4
            // могут быть DTS вместо PTS, поэтому считаем соседей по ленте. Без меток ориентир — последний GOP.
            // Для медленного декодера начинаем сборку заранее, как только есть место для блока.
            if (behind * 2 < limit || reverseUs() * 4 > qint64(behind) * m_estimatedDuration * 1000) m_filling = true;
            const bool small = room * 5 < limit;
            const bool wait = small || (!m_filling && (!m_blockSize || room < m_blockSize));
            if (wait && (!m_marks || !m_marks->previousKeyFits(edge, room))) {
                m_filling = false;
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video cache: defer GOP edge=%lldms room=%zu/%zu history=%zu",
                            (long long)edge, room, limit, behind);
                return false;
            }
        }
        return prepend(true) >= 0;
    }

    // Передаём в GUI новые PTS и обе границы для вытеснения. После seek нужен полный снимок новой эпохи.
    bool takeSnapshot(QVector<qint64>& stamps, qint64& first, qint64& last, qint64 shown, int queued, int forecastMs) {
        if (cancelled()) return false;
        if (!m_report.isValid() || m_report.elapsed() >= 1000) report(shown, queued, forecastMs);
        if (!m_changed) return false;
        first = m_frames.empty() ? 0 : m_frames.front().ms;
        last = m_frames.empty() ? -1 : m_frames.back().ms;
        const bool reset = m_snapshotGen != m_generation || first > m_last || last < m_first;
        for (auto it = m_frames.begin(); it != m_frames.end() && (reset || it->ms < m_first); ++it) stamps.append(it->ms);
        if (!reset && last > m_last) {
            auto it = std::upper_bound(m_frames.begin(), m_frames.end(), m_last, [](qint64 t, const Item& f) { return t < f.ms; });
            for (; it != m_frames.end(); ++it) stamps.append(it->ms);
        }
        m_first = first; m_last = last; m_snapshotGen = m_generation;
        m_changed = false;
        return true;
    }

private:
    bool contains(qint64 target) const {
        return !m_frames.empty() && target >= m_frames.front().ms && (target < m_frames.back().end || m_end);
    }

    const Item* frameAt(qint64 target) const {
        auto it = std::upper_bound(m_frames.begin(), m_frames.end(), target, [](qint64 t, const Item& item) { return t < item.ms; });
        if (it != m_frames.begin()) --it;
        return it == m_frames.end() ? &m_extra : &*it;
    }

    size_t m_maxFrames = 100, m_maxBytes = 100000000; // Два независимых предела для оригиналов.
    int m_snapshotGen = -1; // Эпоха последнего отправленного снимка.
    qint64 m_first = 0, m_last = -1; // Границы опубликованного участка, мс.
    Item m_extra; // Единственный оригинал, превышающий бюджет. Доступен до следующего append().
    AVFormatContext* m_format;
    int m_stream;
    AVCodecContext* m_decoder;
    AVPacket* m_packet;
    AVFrame* m_frame;
    QAtomicInt *m_abort, *m_epoch;
    AVRational m_base;
    qint64 m_estimatedDuration; // Длительность в мс, если декодер её не указал.
    VideoFrameMarks* m_marks; // Заимствован у worker на время чтения файла.
    QAtomicInt* m_jogSerial; // Новое движение отменяет старую цель даже в пределах одной эпохи.
    int m_serial = 0;
    qint64 m_previous = VideoFrameMarks::None; // Связь между соседними декодированными PTS до перемотки.
    bool m_firstPass = true; // Чтение ведётся от начала файла.
    std::deque<Item> m_prefix; // Предыдущий GOP до стыка с кешем. Входит в общий бюджет.
    std::deque<Item> m_frames; // Непрерывная последовательность по PTS, независимо от направления.
    size_t m_bytes = 0;
    qint64 m_position = std::numeric_limits<qint64>::min(); // Последний выданный оригинал или опора первого шага.
    int m_generation = 0;
    bool m_begin = true, m_end = false; // Известные границы видео, пока не вытеснены из кеша.
    size_t m_blockSize = 0; // Оценка размера следующего блока по последнему присоединённому.
    bool m_filling = false; // Идёт серия фоновых проходов по предыдущим GOP.
    bool m_changed = false; // Нужен свежий снимок для GUI.
    bool m_forward = true; // Декодер читает хвост кеша, включая проход от ключа до стыка.
    bool m_jogTurn = false; // Первая цель после смены направления в одной серии джога.
    QElapsedTimer m_report;
    bool m_vaapiLogged = false; // Первый успешный перенос аппаратного кадра в RAM.
    uint64_t m_hits = 0, m_decoded = 0, m_seeks = 0, m_overlap = 0; // За файл, включая повторный проход от ключа до хвоста.
    unsigned m_jogGops = 0, m_jogHolds = 0; // Фоновые проходы назад и пропуски подгрузки при разворотах.

    bool cancelled() const {
        return m_abort->loadRelaxed() || m_epoch->loadAcquire() != m_generation || m_jogSerial->loadRelaxed() != m_serial;
    }
    qint64 ms(int64_t pts) const { return av_rescale_q(pts, m_base, AVRational{1, 1000}); }
    size_t remaining(int direction) const { return remaining(direction, m_position); }
    size_t remaining(int direction, qint64 cursor) const {
        if (direction < 0) return std::lower_bound(m_frames.begin(), m_frames.end(), cursor,
            [](const Item& item, qint64 t) { return item.ms < t; }) - m_frames.begin();
        return m_frames.end() - std::upper_bound(m_frames.begin(), m_frames.end(), cursor,
            [](qint64 t, const Item& item) { return t < item.ms; });
    }

    double m_frameUs = 0, m_seekUs = 0; // Скользящие средние для текущего файла и его декодера.
    void measureFrame(const QElapsedTimer& timer) {
        const double us = timer.nsecsElapsed() / 1000.;
        m_frameUs = m_frameUs ? m_frameUs + (us - m_frameUs) / 8 : us;
    }

    qint64 m_lastGop = 0, m_keyPts = VideoFrameMarks::None; // Последний измеренный интервал и ключ непрерывного прохода.

    // Интервал ключей у хвоста кеша. При неполном индексе опираемся на последовательный декод.
    qint64 keyInterval(qint64 tail) const {
        const auto* key = previousKey(tail);
        if (!key) return m_lastGop;
        const auto* next = avformat_index_get_entry_from_timestamp(m_format->streams[m_stream], key->timestamp + 1, 0);
        if (next && next->timestamp > key->timestamp) return ms(next->timestamp) - ms(key->timestamp);
        return m_lastGop;
    }

    const AVIndexEntry* previousKey(qint64 position) const {
        const auto ts = av_rescale_q_rnd(position, AVRational{1, 1000}, m_base, AV_ROUND_DOWN);
        return avformat_index_get_entry_from_timestamp(m_format->streams[m_stream], ts, AVSEEK_FLAG_BACKWARD);
    }

    void report(qint64 shown, int queued, int forecastMs) {
        const auto cursor = shown < 0 ? m_position : shown;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video cache: %s=%lldms behind=%zu ahead=%zu queued=%d forecast=%dms frames=%zu/%zu bytes=%zu/%zu "
                    "hits=%llu decoded=%llu seeks=%llu redecode=%llu reverse=%.1fms jogGOP=%u jogHold=%u",
                    shown < 0 ? "issued" : "shown", (long long)cursor, remaining(-1, cursor), remaining(1, cursor),
                    queued, forecastMs, m_frames.size(), m_maxFrames, m_bytes, m_maxBytes,
                    (unsigned long long)m_hits, (unsigned long long)m_decoded, (unsigned long long)m_seeks, (unsigned long long)m_overlap,
                    reverseUs() / 1000., m_jogGops, m_jogHolds);
        m_report.start();
    }

    // Найти ключ не позже заданной позиции. После чтения назад положение декодера у хвоста утрачено.
    int seekDecoder(qint64 position) {
        const auto ts = av_rescale_q_rnd(position, AVRational{1, 1000}, m_base, AV_ROUND_DOWN);
        m_forward = false;
        QElapsedTimer timer;
        timer.start();
        const int rc = av_seek_frame(m_format, m_stream, ts, AVSEEK_FLAG_BACKWARD);
        if (rc < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video cache: seek failed position=%lldms rc=%d", (long long)position, rc);
            return rc;
        }
        avcodec_flush_buffers(m_decoder);
        const double us = timer.nsecsElapsed() / 1000.;
        m_seekUs = m_seekUs ? m_seekUs + (us - m_seekUs) / 4 : us;
        m_previous = VideoFrameMarks::None;
        m_keyPts = VideoFrameMarks::None;
        m_firstPass = position == 0;
        ++m_seeks;
        return 0;
    }

    // Следующий кадр в порядке показа с учётом задержанных B-кадров.
    int read() {
        while (!cancelled()) {
            int rc = avcodec_receive_frame(m_decoder, m_frame);
            if (!rc) {
                m_frame->pts = m_frame->best_effort_timestamp;
                if (m_frame->pts != AV_NOPTS_VALUE) {
                    ++m_decoded;
                    const auto stamp = ms(m_frame->pts);
                    if (m_frame->flags & AV_FRAME_FLAG_KEY) {
                        if (m_keyPts != VideoFrameMarks::None && stamp > m_keyPts) m_lastGop = stamp - m_keyPts;
                        m_keyPts = stamp;
                    }
                    if (m_marks) {
                        const bool first = stamp == 0 || (m_firstPass && m_previous == VideoFrameMarks::None);
                        m_marks->add(stamp, m_frame->flags & AV_FRAME_FLAG_KEY, m_previous, first, VideoFrameMarks::Decoder);
                    }
                    m_previous = stamp;
                    return 0;
                }
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: discarded frame without timestamp");
                continue;
            }
            if (rc == AVERROR_EOF && m_marks) m_marks->finish(m_previous);
            if (rc != AVERROR(EAGAIN)) return rc;
            rc = av_read_frame(m_format, m_packet);
            if (!rc && m_packet->stream_index != m_stream) { av_packet_unref(m_packet); continue; }
            if (rc < 0 && rc != AVERROR_EOF) return rc;
            rc = avcodec_send_packet(m_decoder, rc == AVERROR_EOF ? nullptr : m_packet);
            av_packet_unref(m_packet);
            if (rc < 0) return rc;
        }
        return AVERROR_EXIT;
    }

    void dropFirst() {
        m_bytes -= m_frames.front().bytes;
        m_frames.pop_front();
        m_begin = false;
        m_changed = true;
    }

    void dropLast() {
        m_bytes -= m_frames.back().bytes;
        m_frames.pop_back();
        m_end = m_forward = false;
        m_changed = true;
    }

    void discardPrefix() {
        for (const auto& item : m_prefix) m_bytes -= item.bytes;
        m_prefix.clear();
    }

    // При очень длинном GOP сохраняем ближайший к стыку хвост, не превышая бюджет даже в процессе чтения.
    int store(qint64 stamp, bool prefix = false, size_t keepAhead = Ahead) {
        size_t bytes = sizeof(AVFrame);
        Item item;
        item.ms = stamp;
        item.end = endMs(m_frame);
#ifdef Q_OS_WIN
        if (m_frame->format == AV_PIX_FMT_D3D11) {
            item.nv12 = videoStage(m_frame, bytes);
            if (!item.nv12) return AVERROR_EXTERNAL;
        } else
#elif defined(Q_OS_LINUX)
        if (m_frame->format == AV_PIX_FMT_VAAPI) {
            // Не удерживаем поверхности декодера на всё время жизни кеша. В RAM остаются две плоскости NV12.
            item.frame.reset(av_frame_alloc());
            auto* dst = item.frame.get();
            if (dst) dst->format = AV_PIX_FMT_NV12;
            const int rc = dst ? av_hwframe_transfer_data(dst, m_frame, 0) : AVERROR(ENOMEM);
            if (rc < 0) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video cache: VAAPI download failed pts=%lldms rc=%d", (long long)stamp, rc);
                return rc;
            }
            dst->color_range = m_frame->color_range;
            dst->colorspace = m_frame->colorspace;
            dst->color_trc = m_frame->color_trc;
            if (!m_vaapiLogged) {
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video cache: VAAPI decoded %dx%d RAM=NV12 stride=%d/%d",
                           dst->width, dst->height, dst->linesize[0], dst->linesize[1]);
                m_vaapiLogged = true;
            }
        } else
#endif
        {
            item.frame.reset(av_frame_clone(m_frame));
            if (!item.frame) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video cache: cannot retain frame pts=%lldms", (long long)stamp);
                return AVERROR(ENOMEM);
            }
        }
        if (auto* frame = item.frame.get()) {
            for (auto* buf : frame->buf) if (buf) bytes += buf->size;
            for (int i = 0; i < frame->nb_extended_buf; ++i) bytes += frame->extended_buf[i]->size;
            for (int i = 0; i < frame->nb_side_data; ++i) bytes += frame->side_data[i]->size;
        }
        item.bytes = bytes;
        if (bytes > m_maxBytes) {
            if (!prefix) m_extra = std::move(item);
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: frame exceeds budget bytes=%zu", bytes);
            return AVERROR(ENOSPC);
        }
        while (m_frames.size() + m_prefix.size() >= m_maxFrames || m_bytes + bytes > m_maxBytes) {
            if (!prefix) dropFirst();
            else if (remaining(1) > keepAhead || (m_prefix.empty() && remaining(1))) dropLast();
            else if (!m_prefix.empty()) {
                m_bytes -= m_prefix.front().bytes;
                m_prefix.pop_front();
            } else {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: no space for previous GOP cached=%zu incoming=%zu", m_bytes, bytes);
                return AVERROR(ENOSPC);
            }
        }
        if (prefix) m_prefix.push_back(std::move(item));
        else m_frames.push_back(std::move(item));
        m_bytes += bytes;
        if (!prefix) m_changed = true;
        return 0;
    }

    // Продолжить последовательный декод. После реверса восстанавливаем декодер только при выходе за правый край.
    int append(bool background = false) {
        m_extra = {};
        if (m_end) return AVERROR_EOF;
        const auto edge = m_frames.empty() ? std::numeric_limits<qint64>::min() : m_frames.back().ms;
        if (!m_forward) {
            discardPrefix();
            const int rc = seekDecoder(edge);
            if (rc < 0) return rc;
            m_forward = true;
        }
        while (!cancelled()) {
            QElapsedTimer timer;
            timer.start();
            const int rc = read();
            const auto measured = qScopeGuard([&] { if (!rc) measureFrame(timer); });
            if (rc < 0) {
                if (rc == AVERROR_EOF) m_end = true;
                else if (rc != AVERROR_EXIT) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video cache: forward decode failed rc=%d", rc);
                return rc;
            }
            const auto stamp = ms(m_frame->pts);
            if (stamp <= edge) {
                ++m_overlap;
                if (background) return 0;
                continue;
            }
            const int saved = store(stamp);
            if (saved == AVERROR(ENOSPC)) {
                // Слишком большой одиночный кадр всё равно можно показать напрямую.
                while (!m_frames.empty()) dropFirst();
                return 0;
            }
            return saved;
        }
        return AVERROR_EXIT;
    }

    // Идём от ближайшего предыдущего ключа вперёд до стыка. Публикуем весь блок за один раз.
    // В фоне уступаем очередь показа после каждого кадра, сохраняя позицию декодера и частичный GOP.
    int prepend(bool background = false, size_t keepAhead = Ahead) {
        if (m_begin || m_frames.empty() || m_frames.front().ms <= 0) { m_begin = true; return AVERROR_EOF; }
        const auto edge = m_frames.front().ms;
        if (m_prefix.empty()) {
            const int seek = seekDecoder(edge - 1);
            if (seek < 0) return seek;
        }
        do {
            QElapsedTimer timer;
            timer.start();
            int rc = read();
            const auto measured = qScopeGuard([&] { if (!rc) measureFrame(timer); });
            if (rc == 0) {
                const auto stamp = ms(m_frame->pts);
                if (stamp >= edge) {
                    ++m_overlap;
                    if (m_prefix.empty()) { m_begin = true; return AVERROR_EOF; }
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video cache: joined previous GOP at %lldms start=%lldms frames=%zu background=%d",
                                (long long)edge, (long long)m_prefix.front().ms, m_prefix.size(), background);
                    m_blockSize = m_prefix.size();
                    while (!m_prefix.empty()) { m_frames.push_front(std::move(m_prefix.back())); m_prefix.pop_back(); }
                    m_changed = true;
                    return 0;
                }
                rc = store(stamp, true, keepAhead);
            }
            if (rc < 0) {
                if (rc != AVERROR_EXIT) {
                    discardPrefix();
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video cache: previous GOP failed edge=%lldms rc=%d", (long long)edge, rc);
                }
                return rc;
            }
        } while (!background);
        return 0;
    }
};
