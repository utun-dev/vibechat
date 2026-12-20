#include "radio_spectrum.h"
#include "audio_event_queue.h"
#include "debug_config.h"

// Та же float ABI KissFFT, что у встроенного SpeexDSP и спектра проигрывателя.
#ifndef FLOATING_POINT
#define FLOATING_POINT
#endif
#include "../../../lib/speexdsp/kiss_fftr.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <numeric>
#include <vector>

struct RadioSpectrum::Impl {
    struct Block {
        uint64_t epoch; // Чётное поколение — RX, нечётное — TX, ноль — наблюдателей нет.
        int64_t time;
        unsigned frames;
        int channels;
        int16_t pcm[960 * 2];
    };
    AudioEventQueue<Block, 20> queue; // До 12 ожидающих блоков. Producer не трогает состояние FFT.
    std::atomic<uint64_t> active{0};
    std::atomic<unsigned> overflow{0}, invalid{0};
    unsigned viewers = 0;
    bool tx = false;
    uint64_t generation = 0, windows = 0;
    int64_t lastBlock = 0, lastDecay = 0, lastLog = 0;
    int filled = 0, channels = 0;
    std::array<std::array<float, Window>, 2> samples{};
    std::array<float, Window> hann{}, input{};
    std::array<kiss_fft_cpx, Window / 2 + 1> bins{};
    std::vector<std::max_align_t> storage;
    kiss_fftr_cfg fft = nullptr;
    float norm = 0, referenceDb = -38;
    std::array<int, Bars + 1> edges{};
    std::array<float, HighHz * Window / Rate + 1> sidelobePower{}; // Доля мощности гула вне основного лепестка окна.
    Levels levels{};

    float binPower(int k) const {
        return bins[k].r * bins[k].r + bins[k].i * bins[k].i;
    }

    void analyze() {
        Levels power{};
        float below = 0, rawFirst = 0;
        for (int ch = 0; ch < channels; ++ch) {
            // Постоянное смещение после умножения на окно попало бы в оценку гула на 25 Гц.
            const auto& pcm = samples[ch];
            const float mean = std::accumulate(pcm.begin(), pcm.end(), 0.f) / Window;
            for (int i = 0; i < Window; ++i) input[i] = (pcm[i] - mean) * hann[i];
            kiss_fftr(fft, input.data(), bins.data());
            // У периодического окна Ханна тон 75 Гц даёт половину амплитуды (четверть мощности)
            // на 100 Гц. Убираем утечку до авторегулировки масштаба, для каждого канала отдельно.
            float hum = 0;
            for (int k = 1; k < edges[0]; ++k) hum += binPower(k);
            below += hum;
            const float adjacent = .25f * binPower(edges[0] - 1);
            for (int b = 0; b < Bars; ++b) {
                for (int k = edges[b]; k < edges[b + 1]; ++k) {
                    const float raw = binPower(k);
                    if (b == 0) rawFirst += raw;
                    const float leak = hum * sidelobePower[k] + (k == edges[0] ? adjacent : 0.f);
                    power[b] += std::max(0.f, raw - leak);
                }
            }
        }
        // Суммируем энергии, а не амплитуды: противофазное стерео не пропадает.
        auto dbfs = [this](float value) { return 10.f * std::log10(std::max(1e-12f, value * norm / channels)); };
        for (auto& db : power) db = dbfs(db);
        const float peak = *std::max_element(power.begin(), power.end());
        constexpr float stepMs = 1000.f * Hop / Rate;
        // Быстро принимаем громкий пик, медленно возвращаем усиление. Тишину не растягиваем до полного масштаба.
        const float targetDb = std::clamp(peak, -38.f, -10.f);
        referenceDb += (targetDb - referenceDb) * (1.f - std::exp(-stepMs / (targetDb > referenceDb ? 18.f : 800.f)));
        for (int b = 0; b < Bars; ++b) {
            const float target = std::clamp(1.f + (power[b] - referenceDb) / 42.f, 0.f, 1.f);
            const float delta = target - levels[b];
            // Резкий фронт сохраняет согласные. Устойчивый голос меньше мерцает, пауза гаснет быстрее.
            const float tauMs = delta > 0 ? 28.f - 18.f * delta : 170.f + 80.f * delta;
            levels[b] += delta * (1.f - std::exp(-stepMs / tauMs));
            if (levels[b] < .001f) levels[b] = 0;
        }
        ++windows;
        DEBUG_TRACE(DEBUG_CATEGORY_RADIO, "Spectrum: tx=%d window=%llu below=%.1fdBFS first=%.1f->%.1fdBFS peak=%.1fdBFS reference=%.1fdBFS",
                    tx, (unsigned long long)windows, dbfs(below), dbfs(rawFirst), power[0], peak, referenceDb);
    }

    void append(const Block& block) {
        if (channels != block.channels || block.time - lastBlock > 80000) filled = 0;
        channels = block.channels; lastBlock = block.time; lastDecay = lastBlock + 40000;
        const int16_t* pcm = block.pcm;
        for (unsigned i = 0; i < block.frames; ++i) {
            for (int ch = 0; ch < channels; ++ch) samples[ch][filled] = *pcm++ / 32768.f;
            if (++filled != Window) continue;
            analyze();
            filled = Window - Hop;
            for (int ch = 0; ch < channels; ++ch)
                std::memmove(samples[ch].data(), samples[ch].data() + Hop, filled * sizeof(float));
        }
    }
};

RadioSpectrum::RadioSpectrum() : m(std::make_unique<Impl>()) {
    size_t bytes = 0;
    kiss_fftr_alloc(Window, 0, nullptr, &bytes);
    m->storage.resize((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
    if (bytes) m->fft = kiss_fftr_alloc(Window, 0, m->storage.data(), &bytes);
    if (!m->fft) {
        DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "Spectrum: KissFFT plan unavailable size=%d", Window);
        return;
    }
    double energy = 0;
    for (int i = 0; i < Window; ++i) {
        const double w = .5 - .5 * std::cos(2 * std::numbers::pi * i / Window);
        m->hann[i] = float(w); energy += w * w;
    }
    m->norm = float(2 / (Window * energy));
    // Сдвинутая логарифмическая шкала оставляет низким полосам как минимум один бин 25 Гц.
    for (int b = 0; b < Bars; ++b) {
        const double hz = (LowHz + 350.) * std::pow((HighHz + 350.) / (LowHz + 350.), double(b) / Bars) - 350;
        // Первый центр FFT не ниже границы. Округление к ближайшему отдавало 175 Гц третьей полосе вместо второй.
        m->edges[b] = int(std::ceil(hz * Window / Rate));
    }
    m->edges[Bars] = int(m->sidelobePower.size()); // Включаем верхнюю границу 8 кГц.
    // Оценка боковых лепестков Ханна для гула между бинами: около −31 дБ на первом,
    // далее спад на 18 дБ за октаву (мощность обратно пропорциональна шестой степени расстояния).
    for (int k = m->edges[0]; k < m->edges[Bars]; ++k) {
        const int distance = std::max(2, k - m->edges[0] + 1);
        m->sidelobePower[k] = float(.001 * std::pow(2. / distance, 6));
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "Spectrum: Hann rate=%d window=%d hop=%d bars=%d range=%d..%dHz attack=10..28ms release=90..170ms",
                Rate, Window, Hop, Bars, LowHz, HighHz);
}

RadioSpectrum::~RadioSpectrum() = default;

int64_t RadioSpectrum::nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void RadioSpectrum::watch(bool visible) {
    if (!visible && !m->viewers) {
        DEBUG_WARN(DEBUG_CATEGORY_RADIO, "Spectrum: unbalanced panel hide"); return;
    }
    const bool wasVisible = m->viewers != 0;
    if (visible) ++m->viewers; else --m->viewers;
    if (wasVisible != (m->viewers != 0)) reset();
}

void RadioSpectrum::setTransmitting(bool tx) {
    if (m->tx != tx) { m->tx = tx; reset(); }
}

void RadioSpectrum::reset() {
    m->active.store(0);
    Impl::Block block;
    while (m->queue.pop(block)) {}
    const unsigned overflow = m->overflow.exchange(0), invalid = m->invalid.exchange(0);
    if (overflow || invalid)
        DEBUG_WARN(DEBUG_CATEGORY_RADIO, "Spectrum: discarded PCM blocks overflow=%u invalid=%u, flushing analysis", overflow, invalid);
    m->filled = 0; m->lastBlock = m->lastDecay = m->lastLog = 0;
    m->levels.fill(0); m->windows = 0; m->referenceDb = -38;
    if (m->viewers && m->fft) m->active.store(2 * ++m->generation + m->tx);
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "Spectrum: reset viewers=%u tx=%d generation=%llu", m->viewers, m->tx,
                (unsigned long long)m->generation);
}

bool RadioSpectrum::accepts(bool tx) const {
    const auto epoch = m->active.load();
    return epoch && (epoch & 1) == tx;
}

void RadioSpectrum::push(bool tx, const int16_t* pcm, unsigned frames, int channels, int64_t now) {
    const auto epoch = m->active.load();
    if (!epoch || (epoch & 1) != tx) return;
    if (!pcm || !frames || frames > 960 || (channels != 1 && channels != 2)) { ++m->invalid; return; }
    Impl::Block block{epoch, now, frames, channels, {}};
    std::memcpy(block.pcm, pcm, sizeof(int16_t) * frames * channels);
    if (!m->queue.push(block)) ++m->overflow;
}

const RadioSpectrum::Levels& RadioSpectrum::updateLevels(int64_t now) {
    const auto epoch = m->active.load();
    if (m->overflow.load() || m->invalid.load()) { reset(); return m->levels; }
    Impl::Block block;
    while (m->queue.pop(block)) {
        if (block.epoch != epoch || now - block.time > 160000) continue;
        m->append(block);
    }
    if (m->lastBlock && now > m->lastDecay) {
        const float factor = std::exp(-float(now - m->lastDecay) / 100000.f);
        for (auto& level : m->levels) level = level * factor < .001f ? 0 : level * factor;
        m->lastDecay = now;
        if (now - m->lastBlock > 80000) m->filled = 0;
    }
    if (m->windows && now - m->lastLog >= 3000000) {
        DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "Spectrum: tx=%d channels=%d windows=%llu reference=%.1fdBFS first_display=%.3f peak_display=%.3f",
                    m->tx, m->channels, (unsigned long long)m->windows, m->referenceDb, m->levels[0],
                    *std::max_element(m->levels.begin(), m->levels.end()));
        m->lastLog = now;
    }
    return m->levels;
}

uint64_t RadioSpectrum::windows() const { return m->windows; }
