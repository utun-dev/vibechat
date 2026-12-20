/* Интерполяция для VideoPlayerEngine. GUI передаёт будущую пару кадров FFmpeg отдельному процессу RIFE.
 * tick() вызывается по часам плеера, reset() отменяет результат старой перемотки. Звук никогда не ждёт GPU.
 * Слоты общей памяти — два исходных RGB24 и один результат. После записи слота
 * владелец отправляет команду по каналу процесса. Перезапись пары разрешена только после последнего ответа. */
#pragma once

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include "video_picture.h"
#if defined(Q_OS_WIN) && defined(HAVE_FFMPEG)
#include "video_dxgi.h"
#endif
#include <QProcess>
#include <QSharedMemory>
#include <QUuid>
#include <cmath>
#include <cstring>
#include <deque>
#include <utility>
#include "debug_config.h"

class VideoMotion {
    using Frames = std::deque<std::pair<VideoPicture, qint64>>;
public:
    static QString executable() {
#ifdef Q_OS_WIN
        return QCoreApplication::applicationDirPath() + "/vibechat-motion.exe";
#else
        return QCoreApplication::applicationDirPath() + "/vibechat-motion";
#endif
    }

    // pending — очередь оригиналов движка, живёт дольше сеанса. slow выбирает профиль качества для замедления.
    VideoMotion(const Frames& pending, bool slow, QSize size)
        : m_pending(pending), m_size(size), m_memory(QUuid::createUuid().toString(QUuid::Id128)) {
        const int w = size.width(), h = size.height();
        if (w < 32 || h < 32 || w > 4096 || h > 4096 || w * h > 3840 * 2160) {
            fail(QString("unsupported video size %1x%2").arg(w).arg(h));
            return;
        }
        m_bytes = w * h * 3;
        if (!m_memory.create(m_bytes * 3)) { fail(m_memory.errorString()); return; }
        QObject::connect(&m_process, &QProcess::readyReadStandardOutput, &m_process, [this] { receive(); });
        QObject::connect(&m_process, &QProcess::readyReadStandardError, &m_process, [this] {
            const auto text = m_process.readAllStandardError().trimmed();
            if (text.contains("error") || text.contains("failed")) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video motion: %s", text.constData());
            else if (text.contains("RIFE ")) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: %s", text.constData() + text.indexOf("RIFE "));
            else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: %s", text.constData());
        });
        QObject::connect(&m_process, &QProcess::errorOccurred, &m_process, [this] { fail(m_process.errorString()); });
        QObject::connect(&m_process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), &m_process,
                         [this](int code) { fail(QString("helper exited with code %1").arg(code)); });
        // Приоритет у частоты показа. Синтез и финальное совмещение остаются в размере оригинала.
        const auto scale = qEnvironmentVariable("VIBECHAT_MOTION_SCALE", w * h >= 1280 * 720 ? "4" : "auto");
        const auto gpu = qEnvironmentVariable("VIBECHAT_MOTION_GPU", "-1");
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: start %dx%d slow=%d gpu=%s scale=%s", w, h, slow, qPrintable(gpu), qPrintable(scale));
        m_clock.start();
        m_process.start(executable(), {QString::number(w), QString::number(h), QString::number(slow ? 4 : 2), scale, gpu, m_memory.key()});
    }

    ~VideoMotion() {
        m_process.disconnect();
        if (m_process.state() != QProcess::NotRunning) {
            m_process.kill();
            if (!m_process.waitForFinished(500)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video motion: helper shutdown timeout");
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: stop ticks=%u pairs=%u generated=%u shown=%u", m_ticks, m_pairs, m_received, m_shown);
    }

    bool failed() const { return m_failed; } // При ошибке плеер продолжает с исходными кадрами на выбранной скорости.

    // Новая скорость или пауза. Прогнозы для прежних часов устарели, исходная пара ещё пригодна.
    void retime() {
        m_ready.clear();
        m_stale = m_busy;
        m_sent = m_targetRefresh = m_ticks;
    }

    // До ответа GPU память остаётся занятой, старый результат больше не попадёт в очередь.
    void reset() {
        retime();
        m_source = {};
        m_left = m_right = 0;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: reset outstanding=%d", m_busy);
    }

    // На обычной скорости прогреваем Vulkan одной парой. Результат не показываем.
    // Держим актуальный оригинал на случай начала торможения между двумя исходными кадрами.
    void standby(const VideoPicture& frame, qint64 pts) {
        m_source = {frame, pts};
        if (m_received || m_busy || m_pending.empty() || m_pending.front().second <= pts) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: preparing Vulkan for playback ramps");
        submit(m_source, m_pending.front(), (pts + m_pending.front().second) * .5, m_ticks);
        m_stale = true;
    }

    // Последний оригинал до интерполяции для остановки между кадрами. Изображение разделяет буфер с RIFE.
    const VideoPicture& original() const { return m_source.first; }

    // Вызывать только в момент развёртки. deadline — крайний PTS этого тика, period — период экрана в мс.
    // Оригинал сохраняется отдельно, чтобы результат RIFE никогда не становился входом следующего расчёта.
    bool tick(double deadline, double period, double speed, bool original, VideoPicture& frame, qint64& pts) {
        if (original) m_source = {frame, pts};
        else if (m_source.first.isNull()) return false; // После включения поверх вставки ждём первый оригинал.
        ++m_ticks;
        m_tick.start();
        m_time = deadline;
        m_period = period;
        m_speed = speed;
        bool changed = false;
        while (!m_ready.empty() && m_ready.front().second <= deadline) {
            if (m_ready.front().second > m_source.second) {
                frame = {std::move(m_ready.front().first), {}};
                pts = qRound64(m_ready.front().second);
                changed = true;
            }
            m_ready.pop_front();
        }
        if (changed) ++m_shown;
        pump();
        return changed;
    }

private:
    const Frames& m_pending; // Оригиналы по ходу движения, заимствованы из GUI-потока.
    const QSize m_size;
    QSharedMemory m_memory;
    QProcess m_process;
    int m_bytes = 0; // Байт на слот RGB24.
    Frames::value_type m_source; // Последний показанный оригинал и его метка (−PTS при движении назад).
    std::deque<std::pair<QImage, double>> m_ready; // Не больше трёх кадров, метки с долями мс для малых скоростей.
    bool m_failed = false, m_busy = false, m_stale = false; // Старый ответ после seek читаем и отбрасываем.
    QElapsedTimer m_tick, m_inference; // Время от последней развёртки и от отправки задания.
    double m_time = 0, m_period = 16, m_speed = 1; // Позиция на развёртке, её период и модуль скорости.
    double m_cost = 32; // Сглаженная длительность одного расчёта с доставкой, мс.
    double m_prepareMs = 0; // Суммарная подготовка пар в GUI, включая чтение и преобразование NV12.
    double m_requested = 0; // Цель последнего запроса, мс.
    unsigned m_ticks = 0, m_sent = 0, m_targetRefresh = 0; // Текущая развёртка, развёртки подачи и показа последнего запроса.
    qint64 m_left = 0, m_right = 0; // Метки пары в общей памяти, чтобы не копировать её повторно.
    QElapsedTimer m_clock;
    unsigned m_pairs = 0, m_received = 0, m_shown = 0; // Счётчики всего сеанса для диагностики задержек.

    void fail(const QString& why) {
        if (!m_failed) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video motion: using original frames, %s", qPrintable(why));
        m_failed = true;
    }

    // Копируем только полезные пиксели. У FFmpeg между строками есть байты выравнивания.
    bool copy(const VideoPicture& picture, int slot) {
        auto* out = static_cast<uchar*>(m_memory.data()) + slot * m_bytes;
#if defined(Q_OS_WIN) && defined(HAVE_FFMPEG)
        if (picture.nv12) return videoCopyRgb24(*picture.nv12, m_size, out);
#endif
        const auto& frame = picture.rgb;
        if (frame.size() != m_size || (frame.format() != QImage::Format_RGB888 && frame.format() != QImage::Format_RGB32)) return false;
        const int stride = m_size.width() * 3;
        // Упаковываем RGB32 прямо в слот RIFE без промежуточного изображения.
        if (frame.format() == QImage::Format_RGB32) {
            for (int y = 0; y < m_size.height(); ++y) {
                const auto* row = reinterpret_cast<const QRgb*>(frame.constScanLine(y));
                for (int x = 0; x < m_size.width(); ++x) {
                    *out++ = qRed(row[x]);
                    *out++ = qGreen(row[x]);
                    *out++ = qBlue(row[x]);
                }
            }
        } else if (frame.bytesPerLine() == stride) std::memcpy(out, frame.constBits(), m_bytes);
        else for (int y = 0; y < m_size.height(); ++y) std::memcpy(out + y * stride, frame.constScanLine(y), stride);
        return true;
    }

    // Расчёт на первую развёртку, до которой успеет GPU. Число вставок не фиксируем:
    // при перегрузке перескакиваем через просроченные цели, при быстром GPU ограничиваем опережение.
    void pump() {
        if (m_failed || m_busy || m_ticks == m_sent || m_ready.size() >= 3 || m_pending.empty() || m_speed <= 0) return;
        const double elapsed = m_tick.nsecsElapsed() / 1e6;
        if (elapsed > 2 * m_period) return;
        const double step = m_period * m_speed;
        // Разрешение на один запрос даёт только tick(). Разрешения не накапливаются.
        // На D3D11 чтение следующей пары может ждать декодер. Оставляем одну развёртку запаса,
        // если в очереди уже есть оба оригинала для более позднего показа.
        auto lead = qMax(1u, unsigned(std::ceil((elapsed + m_cost) / m_period)));
        if (m_source.first.nv12 && m_time + (lead + 1) * step < m_pending.back().second) ++lead;
        if (m_ticks + lead <= m_targetRefresh) return;
        double target = m_time + (lead - .25) * step;
        auto refresh = m_ticks + lead;
        const auto* left = &m_source;
        for (const auto& right : m_pending) {
            const auto a = left->second, b = right.second;
            // Первую развёртку после смены исходного кадра отдаём оригиналу.
            if (target < a + step * .75) {
                if (b - a <= step || refresh != m_ticks + lead) return;
                target += step;
                ++refresh;
            }
            if (target >= b - step * .25 || b <= a) { left = &right; continue; }
            if (target <= a) return;
            submit(*left, right, target, refresh);
            return;
        }
    }

    // Пара уже выбрана по времени. Слоты свободны до отправки следующего запроса.
    void submit(const Frames::value_type& left, const Frames::value_type& right, double target, unsigned refresh) {
        const auto a = left.second, b = right.second;
        m_inference.start();
        if (m_left != a || m_right != b) {
            // Общий кадр соседних пар уже преобразован. Повторно читать NV12 с устройства не нужно.
            const bool reuse = m_left != m_right && m_right == a;
            auto* slotsBase = static_cast<uchar*>(m_memory.data());
            if (reuse) std::memcpy(slotsBase, slotsBase + m_bytes, m_bytes);
            if ((!reuse && !copy(left.first, 0)) || !copy(right.first, 1)) {
                fail("cannot read original frames as RGB24");
                return;
            }
            m_left = a;
            m_right = b;
            m_prepareMs += m_inference.nsecsElapsed() / 1e6;
            ++m_pairs;
        }
        const int t = qBound(1, qRound(65535. * (target - a) / (b - a)), 65534);
        const char request[] = {char(t & 255), char(t >> 8)};
        m_requested = target;
        m_sent = m_ticks;
        m_targetRefresh = refresh;
        m_busy = true;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video motion: pair=%lld..%lld target=%.3f t=%.5f period=%.3f speed=%.2f",
                    (long long)a, (long long)b, target, t / 65535., m_period, m_speed);
        if (m_process.write(request, 2) != 2) fail(m_process.errorString());
    }

    void receive() {
        const auto reply = m_process.readAllStandardOutput();
        if (!m_busy || reply.size() != 1 || reply.at(0) != 1) { fail("unexpected response"); return; }
        m_busy = false;
        // Первый запрос включает загрузку модели и компиляцию шейдеров.
        if (m_received++) m_cost += .2 * (qMin(250., m_inference.nsecsElapsed() / 1e6) - m_cost);
        else DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video motion: first Vulkan result in %lldms", (long long)m_clock.elapsed());
        if (!m_stale) {
            const auto* rgb = static_cast<const uchar*>(m_memory.constData()) + 2 * m_bytes;
            const int w = m_size.width(), h = m_size.height();
            auto frame = QImage(rgb, w, h, w * 3, QImage::Format_RGB888).copy();
            if (frame.isNull()) { fail("cannot copy interpolated frame"); return; }
            m_ready.emplace_back(std::move(frame), m_requested);
        }
        m_stale = false;
        if (m_received == 1 || m_clock.elapsed() >= 2000) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video motion: elapsed=%lldms cost=%.2fms pair_avg=%.2fms period=%.2fms "
                        "pairs=%u generated=%u shown=%u queued=%zu", (long long)m_clock.elapsed(), m_cost,
                        m_prepareMs / qMax(1u, m_pairs), m_period, m_pairs, m_received, m_shown, m_ready.size());
            m_clock.restart();
        }
        pump();
    }
};
