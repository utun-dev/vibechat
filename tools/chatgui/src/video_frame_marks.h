/* Ленивые метки ленты одного видео. Общий объект у индексатора и декодера оригиналов.
 * Каждый проход передаёт соседние PTS, при перемотке связь с предыдущим кадром сбрасывается.
 * Время в мс. Внутри только метаданные. Записи по обе стороны разрыва не считаются соседями. */
#pragma once

#include <QMetaType>
#include <QMutex>
#include <QVector>
#include <QWaitCondition>
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <vector>
#include <memory>

// Метки исходных кадров в порядке показа. Содержит только окрестность позиции SloMo, без изображений.
struct VideoFrameWindow {
    struct Mark {
        qint64 ms; // PTS в тех же миллисекундах, что у декодера плеера.
        bool key; // Ключевой кадр по флагу кадра или пакета, независимо от разрежения индекса перемотки.
    };
    static constexpr int Capacity = 128;
    QVector<Mark> marks;
    bool first = false, last = false; // Известно начало либо конец видеопотока.

    double position(double ms) const; // Дробный номер между соседними PTS, ограниченный крайними кадрами.
    double shifted(double ms, double frames) const; // Перемещение ленты в кадрах с интерполяцией по PTS. За окном — средний шаг.
    bool covers(double ms, int margin = 0) const; // Есть ли вокруг ms по margin кадров либо известная граница файла.
};
Q_DECLARE_METATYPE(VideoFrameWindow)

class VideoFrameMarks {
public:
    // У основного декодера нет ожиданий. Дорогой резервный проход ленты уступает ему между пакетами.
    void setVideoBusy(bool busy) {
        QMutexLocker lock(&m_mutex);
        m_busy = busy;
        if (!busy) m_idle.wakeOne();
    }

    // Ограничиваем ожидание, чтобы можно было проверить отмену запроса/закрытие плеера.
    bool waitForVideo() {
        QMutexLocker lock(&m_mutex);
        if (m_busy) m_idle.wait(&m_mutex, 10);
        return !m_busy;
    }

    static constexpr int Radius = 300; // Секунд с каждой стороны курсора, независимо от FPS.
    static constexpr int Margin = 54; // 45 видимых кадров и запас до запроса следующего окна.
    static constexpr qint64 None = std::numeric_limits<qint64>::min();

    // Курсор задаёт диапазон записи. Дальний индексатор не вытесняет актуальные секунды при обороте кольца.
    void moveTo(qint64 ms) { m_center.store(ms / 1000, std::memory_order_relaxed); }
    bool nearby(qint64 ms) const { return std::abs(ms / 1000 - m_center.load(std::memory_order_relaxed)) <= Radius; }

    // Частота нужна только для сжатия нумерации. Каждый результат сверяем с порядком реальных PTS.
    void setFrameRate(double fps) {
        QMutexLocker lock(&m_mutex);
        m_perMs = fps / 1000.;
    }

    // Номер показанного оригинала по его PTS (от 1). За концом непрерывного прохода доступна только оценка.
    struct Number { qint64 value = 0; bool exact = false; };
    Number frameNumber(qint64 ms) {
        QMutexLocker lock(&m_mutex);
        if (ms == None) return {};
        if (m_runs.empty() || ms > m_through) {
            if (!m_perMs) return {};
            const auto first = m_runs.empty() ? 0 : m_runs.front().ms;
            return {1 + qRound64(qMax<qint64>(0, ms - first) * m_perMs), false};
        }
        const auto end = std::upper_bound(m_runs.begin(), m_runs.end(), ms, [](qint64 t, const Run& run) { return t < run.ms; });
        if (end == m_runs.begin()) return {};
        return {ordinal(*std::prev(end), ms), true};
    }

    enum Source { Packet, Scan, Decoder }; // Локальный запрос пакетов, полный проход с начала или готовое изображение.

    // Метка из декодера или пакета. previous — PTS предыдущего кадра того же прохода, None после seek.
    // При совпадении PTS флаг ключа из декодера имеет приоритет.
    void add(qint64 ms, bool key, qint64 previous, bool first, Source source) {
        QMutexLocker lock(&m_mutex);
        // Декодер может опередить индексатор, но только вдоль непрерывной цепочки от первого кадра.
        if (source != Packet && ms > m_through && (m_runs.empty() ? first : previous == m_through)) {
            ++m_count;
            if (m_runs.empty() || ordinal(m_runs.back(), ms) != m_count) m_runs.push_back({ms, m_count});
            m_through = ms;
        }
        if (!nearby(ms)) return;
        const bool decoded = source == Decoder;
        auto& row = insert(ms);
        if (!row.decoded || decoded) row.mark.key = key;
        if (previous != None && previous < ms && (decoded || !row.decoded || row.previous == None)) row.previous = previous;
        row.decoded |= decoded;
        row.first |= first;
    }

    // Конец потока, если декодер дочитал его до EOF.
    void finish(qint64 ms) {
        if (ms == None) return;
        QMutexLocker lock(&m_mutex);
        if (nearby(ms)) insert(ms).last = true;
    }

    // Достаточно ли меток в интервале (либо уже достигнут край файла). Проверяется только при подготовке запаса.
    bool coversRange(qint64 from, qint64 to) {
        QMutexLocker lock(&m_mutex);
        qint64 previous = None;
        // При 29,97 fps граница целой секунды обычно расположена между соседними ячейками.
        for (auto second = std::max<qint64>(0, from / 1000 - 1); second <= to / 1000 + 1; ++second) {
            const auto& slot = bucket(second);
            if (slot.second != second || !nearby(second * 1000)) continue;
            for (const auto& row : slot.rows) {
                if (row.mark.ms > from && !row.first && (previous == None || row.previous != previous)) return false;
                if (row.last || row.mark.ms >= to) return true;
                previous = row.mark.ms;
            }
        }
        return false;
    }

    // Подтверждённый ключ среди предыдущих room соседей. Порядок показа важен для MP4 с B-кадрами.
    bool previousKeyFits(qint64 edge, size_t room) {
        QMutexLocker lock(&m_mutex);
        for (size_t n = 0; n <= room && nearby(edge); ++n) {
            const auto& slot = bucket(edge / 1000);
            if (slot.second != edge / 1000) break;
            const auto it = std::lower_bound(slot.rows.begin(), slot.rows.end(), edge,
                                             [](const Row& row, qint64 t) { return row.mark.ms < t; });
            if (it == slot.rows.end() || it->mark.ms != edge) break;
            if (n && it->mark.key) return true;
            if (it->previous == None) break;
            edge = it->previous;
        }
        return false;
    }

    // Отдать связный участок у target с запасом margin либо известным краем файла.
    // Ячейки с другим номером секунды и разрывы между проходами не считаются попаданием.
    bool lookup(qint64 target, VideoFrameWindow& out, int margin = Margin) {
        QMutexLocker lock(&m_mutex);
        const auto center = target / 1000;
        if (!nearby(target)) return false;
        auto start = center;
        constexpr int half = VideoFrameWindow::Capacity / 2;
        int before = 0;
        for (; start > std::max<qint64>(0, center - Radius); --start) {
            const auto& slot = bucket(start);
            if (slot.second != start) continue;
            before += start == center ? std::count_if(slot.rows.begin(), slot.rows.end(),
                [target](const Row& row) { return row.mark.ms <= target; }) : int(slot.rows.size());
            if (before >= half) break;
        }
        VideoFrameWindow result;
        result.marks.reserve(VideoFrameWindow::Capacity);
        for (auto second = start; second <= center + Radius; ++second) {
            const auto& slot = bucket(second);
            if (slot.second != second || !nearby(second * 1000)) continue;
            for (const auto& row : slot.rows) {
                auto& marks = result.marks;
                if (!marks.isEmpty() && row.previous != marks.back().ms) {
                    if (marks.back().ms >= target) return accept(result, target, out, margin);
                    marks.clear();
                }
                if (marks.isEmpty()) result.first = row.first;
                if (row.mark.ms <= target && marks.size() == half) { marks.removeFirst(); result.first = false; }
                marks.append(row.mark);
                result.last = row.last;
                if (row.last || marks.size() == VideoFrameWindow::Capacity) return accept(result, target, out, margin);
            }
        }
        return accept(result, target, out, margin);
    }

private:
    struct Row {
        VideoFrameWindow::Mark mark;
        qint64 previous = None; // Только подтверждённый сосед. Скачок не создаёт связь через непрочитанный участок.
        bool decoded = false; // Ключевой флаг получен от декодера оригиналов.
        bool first = false, last = false;
    };
    struct Bucket {
        qint64 second = None; // Абсолютный номер секунды защищает от старых данных при обороте кольца.
        std::vector<Row> rows; // Отсортированы по PTS. Память выделяется по мере чтения.
    };
    std::atomic<qint64> m_center{0}; // Абсолютная секунда воспроизведения.
    QMutex m_mutex; // Только метаданные. Чтение файла и декодирование идут вне блокировки.
    QWaitCondition m_idle; // Будим дополнительный проход после выдачи оригинала.
    bool m_busy = false; // Декодер готовит изображение или запас оригиналов.
    std::array<Bucket, 2 * Radius + 1> m_ring;
    struct Run { qint64 ms, number; }; // Начало участка, где все номера точно восстанавливаются по одной формуле.
    std::vector<Run> m_runs; // Обычно одна запись на весь CFR-файл. Не вытесняется при обороте кольца.
    double m_perMs = 0; // Номинальные кадры/мс. До открытия индексатора запоминаем каждый номер явно.
    qint64 m_count = 0, m_through = None; // Количество и PTS последнего пронумерованного оригинала.
    qint64 ordinal(const Run& run, qint64 ms) const { return run.number + qRound64((ms - run.ms) * m_perMs); }

    Bucket& bucket(qint64 second) {
        constexpr int count = 2 * Radius + 1;
        return m_ring[(second % count + count) % count];
    }
    Row& insert(qint64 ms) {
        const auto second = ms / 1000;
        auto& slot = bucket(second);
        if (slot.second != second) { slot.second = second; slot.rows.clear(); }
        auto& rows = slot.rows;
        auto it = std::lower_bound(rows.begin(), rows.end(), ms, [](const Row& row, qint64 t) { return row.mark.ms < t; });
        if (it == rows.end() || it->mark.ms != ms) it = rows.insert(it, Row{{ms, false}});
        return *it;
    }
    static bool accept(VideoFrameWindow& result, qint64 target, VideoFrameWindow& out, int margin) {
        if (!result.covers(target, margin)) return false;
        out = std::move(result);
        return true;
    }
};
