/* Сетка времени WaveRT по событиям пакетов или подтверждённым позициям DMA. */
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// AEC учитывает только изменение режима драйвера. Размер очередной порции PCM
// может меняться на каждом опросе курсора, особенно на стыке концов кольца.
class WaveRtCapturePeriod {
public:
    bool changed(unsigned nativeFrames) {
        const bool changed = previous && previous != nativeFrames;
        previous = nativeFrames;
        return changed;
    }
private:
    unsigned previous = 0; // Первый снимок после открытия задаёт исходный период.
};

/* Вход WaveRT без уведомлений. Таймер лишь задаёт период опроса, число кадров определяет
 * аппаратная граница чтения. Читаем все накопившиеся кадры, включая хвост при переходе через ноль.
 * При неоднозначном обороте или недостоверном курсоре не отдаём PCM. */
class WaveRtCaptureDrain {
public:
    static constexpr unsigned requestedRing = 1920;
    struct Span { unsigned first, count; }; // Непрерывный участок до конца кольца.
    bool observe(unsigned cursor, unsigned ring, int64_t now) {
        if (ring < requestedRing || cursor >= ring) return false;
        if (!m_at) {
            m_at = now; m_read = m_head = cursor; m_ring = ring;
            return true;
        }
        const auto elapsed = now - m_at;
        if (elapsed < 0 || ring != m_ring || elapsed * 48 >= (ring - 48) * 1000LL) return false;
        const unsigned delta = distance(m_head, cursor);
        if (!delta) return elapsed < 4000;
        // Не принимаем скачок назад за полный оборот. Проверка нужна до любого чтения.
        if (delta + m_ready + 48 >= ring || std::abs(int64_t(delta)*1000 - elapsed*48) > 96*1000) return false;
        m_at = now; m_head = cursor; m_ready += delta;
        return true;
    }
    unsigned available() const { return m_ready; }
    Span next(unsigned limit) const { return {m_read, std::min({limit,m_ready,m_ring-m_read})}; }
    // Проверить второй снимок после копирования, прежде чем отдавать данные подписчикам.
    bool commit(unsigned count, unsigned after, int64_t now) {
        if (!count || count > m_ready || after >= m_ring || now < m_at) return false;
        const unsigned space = m_ring - m_ready;
        if (distance(m_head,after) >= space || (now-m_at)*48 >= space*1000LL) return false;
        m_ready -= count;
        m_read = (m_read + count) % m_ring;
        return true;
    }
private:
    unsigned distance(unsigned a, unsigned b) const { return (b+m_ring-a)%m_ring; }
    unsigned m_read = 0, m_head = 0, m_ring = 0, m_ready = 0;
    int64_t m_at = 0;
};

/* Окно чтения завершённой половины по курсору DMA в кадрах внутри кольца из двух пакетов. */
class WaveRtCaptureWindow {
public:
    static unsigned cursor(unsigned position, unsigned frames, unsigned lead) { return (position + lead) % (2 * frames); }

    WaveRtCaptureWindow(unsigned dma, unsigned frames) : m_dma(dma), m_frames(frames) {}

    unsigned half() const { return 1u - m_dma / m_frames; }

    bool canRead() const { return hasMargin(m_dma); }

    // Время ограничивает незаметный оборот кольца, курсор не должен дойти до читаемой половины.
    bool stillSafe(unsigned after, int64_t elapsedUs) const {
        return elapsedUs < m_frames * 1000 / 48 && after >= m_dma && after / m_frames == m_dma / m_frames && hasMargin(after);
    }
private:
    // Запас от неточного снимка курсора непосредственно у границы DMA.
    bool hasMargin(unsigned dma) const { return m_frames - dma % m_frames >= 8; }
    unsigned m_dma, m_frames;
};

class WaveRtClock {
public:
    void reset(unsigned frames) {
        *this = {};
        m_nominal = m_period = frames * 1000000.0 / 48000;
    }

    int64_t event(int64_t us) {
        if (!m_initialized) { m_origin = us; m_initialized = true; }
        const double measured = double(us - m_origin);
        const auto packet = static_cast<int64_t>(std::llround((measured - m_offset) / m_period));
        if (packet <= m_lastEvent) return packet;
        m_lastEvent = packet;
        if (std::abs(measured - (m_offset + packet * m_period)) > m_period * 0.30) return packet;
        save(measured, packet);
        return packet;
    }

    // В единицах reset(). Курсор уже проверен вызывающим кодом; целый кадр грубее, чем фаза уведомления.
    void observe(int64_t unit, int64_t us) {
        if (unit <= m_lastEvent) return;
        if (!m_initialized) {
            m_origin = us; m_offset = -unit * m_period; m_initialized = true;
        }
        m_lastEvent = unit;
        save(double(us - m_origin), unit);
    }

    bool ready() const { return m_index >= 16; }

    double at(int64_t packet) const { return m_origin + m_offset + packet * m_period; }

    double position(int64_t us) const { return (double(us - m_origin) - m_offset) / m_period; }

    double period() const { return m_period; }
private:
    struct Observation { double us; int64_t packet; };
    void save(double us, int64_t unit) {
        m_history[m_index++ % m_history.size()] = {us, unit};
        if (m_index >= 16 && (m_index % 32 == 0 || m_index == 16)) fit(us, unit);
    }

    void fit(double us, int64_t packet) {
        const auto count = std::min(m_index, m_history.size());
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (size_t i = 0; i < count; ++i) {
            double x = double(m_history[i].packet - packet), y = m_history[i].us - us;
            sx += x; sy += y; sxx += x * x; sxy += x * y;
        }
        const double period = (sxy - sx * sy / count) / (sxx - sx * sx / count);
        if (!std::isfinite(period)) return;
        m_period = std::clamp(period, m_nominal * 0.999, m_nominal * 1.001);
        m_offset = us + (sy - m_period * sx) / count - packet * m_period;
    }

    std::array<Observation, 128> m_history{};
    size_t m_index = 0;
    int64_t m_origin = 0, m_lastEvent = -1;
    double m_nominal = 0, m_period = 1, m_offset = 0;
    bool m_initialized = false;
};
