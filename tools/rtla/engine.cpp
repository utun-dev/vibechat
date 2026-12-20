#include "engine.h"
#include "tx_sender.h"
#include "playout.h"
#include "reserve.h"
#include "udp.h"

#include <samplerate.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace rtla {
using namespace std::chrono;
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);

static int64_t nowUs() { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); }
static LogFilter logFilter;
static LogSink logSink;
void setLogSink(LogFilter filter, LogSink sink) { logFilter = filter; logSink = sink; }
static bool traceRx() { static const bool enabled = std::getenv("RTLA_TRACE") != nullptr; return logFilter ? logFilter("TRACE") : enabled; }

void log(const char* level, const char* format, ...) {
    if (logFilter && !logFilter(level)) return;
    char msg[512];
    va_list args;
    va_start(args, format); std::vsnprintf(msg, sizeof(msg), format, args); va_end(args);
    if (logSink) { logSink(level, msg); return; }
    static std::mutex lock;
    const std::lock_guard<std::mutex> guard(lock);
    std::fprintf(stderr, "RTLA %lld %s %s\n", static_cast<long long>(nowUs()), level, msg);
    if (const char* path = std::getenv("RTLA_LOG")) {
        if (FILE* f = std::fopen(path, "a")) {
            std::fprintf(f, "%lld %s %s\n", static_cast<long long>(nowUs()), level, msg); std::fclose(f);
        }
    }
}

// Однописатель/одночитатель. Индексы в кадрах, численно не сбрасываются до остановки обоих потоков.
class Ring {
public:
    void setup(unsigned frames, unsigned ch) {
        capacity = 1;
        while (capacity < frames) capacity *= 2;
        channels = ch; pcm.assign(size_t(capacity) * ch, 0.f);
        read.store(0); write.store(0);
    }

    // Producer копирует входные каналы DAW в FIFO передачи.
    bool push(float* const* planar, uint64_t silence, unsigned frames) noexcept {
        const auto w = write.load(std::memory_order_relaxed), r = read.load(std::memory_order_acquire);
        if (frames > capacity - (w - r)) return false;
        for (unsigned i = 0; i < frames; ++i) {
            auto* out = at(w + i);
            for (unsigned ch = 0; ch < channels; ++ch) out[ch] = planar && planar[ch] && !(silence & (1ull << ch)) ? planar[ch][i] : 0.f;
        }
        write.store(w + frames, std::memory_order_release);
        return true;
    }

    bool pushInterleaved(const float* pcm, unsigned frames) noexcept {
        const auto w = write.load(std::memory_order_relaxed), r = read.load(std::memory_order_acquire);
        if (frames > capacity - (w - r)) return false;
        const auto first = std::min(frames, capacity - unsigned(w & (capacity - 1)));
        std::memcpy(at(w), pcm, size_t(first) * channels * sizeof(float));
        if (first < frames) std::memcpy(at(w + first), pcm + size_t(first) * channels, size_t(frames - first) * channels * sizeof(float));
        write.store(w + frames, std::memory_order_release);
        return true;
    }

    // Consumer читает только целый UDP-блок.
    bool pull(float* interleaved, unsigned frames) noexcept {
        const auto w = write.load(std::memory_order_acquire);
        const auto r = read.load(std::memory_order_relaxed);
        if (w - r < frames) return false;
        const auto first = std::min(frames, capacity - unsigned(r & (capacity - 1)));
        std::memcpy(interleaved, at(r), size_t(first) * channels * sizeof(float));
        if (first < frames) std::memcpy(interleaved + first * channels, pcm.data(), size_t(frames - first) * channels * sizeof(float));
        read.store(r + frames, std::memory_order_release);
        return true;
    }

    void discard() { read.store(write.load(std::memory_order_acquire), std::memory_order_release); }

    unsigned queued() const {
        const auto r = read.load(std::memory_order_acquire);
        return unsigned(write.load(std::memory_order_acquire) - r);
    }

private:
    float* at(uint64_t frame) { return pcm.data() + size_t(frame & (capacity - 1)) * channels; }
    std::vector<float> pcm;
    unsigned channels{}, capacity{};
    alignas(64) std::atomic<uint64_t> read{0};
    alignas(64) std::atomic<uint64_t> write{0};
};

// Аудиоколбэк накапливает экстремум без мьютекса, worker забирает его при публикации.
// Поколение в той же атомарной переменной не даёт старому колбэку обновить переиспользованный слот.
template<bool Maximum>
struct CallbackExtreme {
    static constexpr uint32_t initial = Maximum ? 0u : UINT32_MAX;
    std::atomic<uint64_t> packed{initial};

    void reset(unsigned generation) { packed.store((uint64_t(generation) << 32) | initial, std::memory_order_relaxed); }
    uint32_t take(unsigned generation) {
        return uint32_t(packed.exchange((uint64_t(generation) << 32) | initial, std::memory_order_relaxed));
    }

    void observe(unsigned generation, uint32_t value) noexcept {
        auto prior = packed.load(std::memory_order_relaxed);
        while (uint32_t(prior >> 32) == generation && (Maximum ? value > uint32_t(prior) : value < uint32_t(prior)) &&
            !packed.compare_exchange_weak(prior, (uint64_t(generation) << 32) | value, std::memory_order_relaxed)) {}
    }
};

struct AudioSlot {
    Playout pcm;
    std::atomic<unsigned> generation{0}, ack{0}, target{0}, maxQueue{0}, underruns{0};
    std::atomic<bool> active{false}, running{false}, underrunning{false};
    std::atomic<uint64_t> missingFrames{0}, trimmedFrames{0};
    CallbackExtreme<false> mixLow;
    CallbackExtreme<true> mixPeak;
    unsigned writerGeneration{}; // Только worker.

    // Worker сначала прекращает запись, затем ждёт ack перед воспроизведением новой эпохи.
    void reset() {
        active.store(false, std::memory_order_release);
        const auto next = generation.fetch_add(1, std::memory_order_release) + 1;
        mixLow.reset(next); mixPeak.reset(next);
    }

    unsigned depth() const { return active.load(std::memory_order_acquire) ? pcm.depth(maxQueue.load(std::memory_order_relaxed)) : 0; }

    double takePeakDbfs(unsigned gen) {
        const auto bits = mixPeak.take(gen);
        float peak;
        std::memcpy(&peak, &bits, sizeof(peak));
        return peak > 0.f ? std::max(meterFloorDbfs, 20. * std::log10(double(peak))) : meterFloorDbfs;
    }

    bool writerReady() {
        const auto gen = generation.load(std::memory_order_relaxed);
        if (ack.load(std::memory_order_acquire) != gen) return false;
        if (writerGeneration != gen) { pcm.rebase(); writerGeneration = gen; }
        return true;
    }

    unsigned mix(float* const* out, unsigned frames) noexcept {
        const unsigned gen = generation.load(std::memory_order_acquire);
        if (gen != ack.load(std::memory_order_relaxed)) {
            pcm.abandon(); underrunning.store(false, std::memory_order_relaxed);
            running.store(false, std::memory_order_release); ack.store(gen, std::memory_order_release);
        }
        if (!active.load(std::memory_order_acquire)) return 0;
        const auto ceiling = maxQueue.load(std::memory_order_relaxed);
        if (frames > ceiling) {
            running.store(false, std::memory_order_release); underrunning.store(false, std::memory_order_relaxed); return 0;
        }
        const bool started = running.load(std::memory_order_relaxed);
        const auto mixed = pcm.mix(out, frames, std::min(ceiling - 1, target.load(std::memory_order_relaxed)), ceiling, started);
        mixLow.observe(gen, mixed.missing ? 0u : pcm.depth(ceiling));
        if (mixed.peak > 0.f) {
            const float peak = std::min(mixed.peak, 1.f);
            uint32_t bits; // Битовые представления неотрицательных IEEE-754 float упорядочены так же, как значения.
            std::memcpy(&bits, &peak, sizeof(bits));
            mixPeak.observe(gen, bits);
        }
        if (!started && mixed.timeline) running.store(true, std::memory_order_release);
        if (mixed.trimmed) trimmedFrames.fetch_add(mixed.trimmed, std::memory_order_relaxed);
        if (mixed.missing) {
            // Считаем один эпизод до первого полного блока после нехватки.
            if (!underrunning.load(std::memory_order_relaxed)) underruns.fetch_add(1, std::memory_order_relaxed);
            missingFrames.fetch_add(mixed.missing, std::memory_order_release);
        }
        underrunning.store(mixed.missing != 0, std::memory_order_relaxed);
        return mixed.timeline;
    }
};

constexpr unsigned reorderSize = 128;
constexpr int64_t diagnosticGapUs = 10000, idleUs = 250000;

struct ReorderEntry {
    int64_t seq = -1;
    int64_t lostSeq = -1; // Один раз распознаём оригинал, пришедший после решения подменить этот пакет.
    unsigned expiredOnLoss{};
    bool redundant = false;
    std::array<uint8_t, maxDatagram - headerSize> data;
};

struct Source {
    Endpoint key;
    Name name{};
    int64_t nameSeq{};
    Packet format;
    SRC_STATE* src{};
    std::array<ReorderEntry, reorderSize> queue;
    Reserve reserve;
    Declick fade;
    int64_t next{}, highest{}, firstSeq{}, lastAt{}, gapAt{}, reportAt{};
    unsigned seenUnderruns{}, underrunBase{}, recovered{}, lost{}, latePackets{}, reordered{}, invalidPcm{}, drops{}, longGaps{}, pressure{}, pastPackets{};
    unsigned depthCount{}, depthMin{UINT32_MAX}, depthMax{}, reportedLoss{};
    uint64_t missingBase{}, seenMissing{}, trimBase{}, reportedTrim{}, expiredFrames{}, lateFrames{}, reportedLate{}, pendingLate{};
    double jitter{}, depthTotal{}, averageDepth{};
    bool damaged{}, gapInPipeline{};
    uint32_t session{};
    struct { unsigned underruns{}, recovered{}, lost{}; } panelBase; // Только экран: полные счётчики остаются у транспорта.

    ~Source() { if (src) src_delete(src); }
};

struct Engine::Impl {
    mutable std::mutex control;
    Config desired;
    unsigned revision = 1;
    std::string snapshot = "Audio engine inactive";
    AudioStatus monitor;
    TxStatus txMonitor;
    Discovery discovery;
    std::thread worker;
    unsigned rate{}, channels{};
    bool streaming{}; // Меняется только до активации и после остановки аудиоколбэка.
    bool txOnly{}; // Не запускаем discovery и не выделяем RX буферы.
    Ring tx;
    std::array<AudioSlot, maxSources> audio;
    std::array<Source, maxSources> sources;
    std::atomic<bool> closing{false}, processing{false}, passthru{true}, txReady{false};
    std::atomic<unsigned> lastBlock{0}, txDrops{0};
    std::atomic<uint32_t> counterReset{0};
    uint32_t nextSession{}; // Только worker.
    std::atomic<uint64_t> mode{0}, preparedMode{0}; // Старшие 32 бита — поколение, младшие — первый realtime-блок или 0 при остановке.
    std::atomic<int64_t> nextCallbackUs{0};
    Sock rx = badSock, out = badSock;
    std::array<sockaddr_in, 3> destinations{};
    unsigned destinationCount{}, rxBad{}, rxErrors{}, txErrors{}, sourceLimit{};
    uint64_t sentDatagrams{}, sendFailures{}; // Счётчики отдельного TX за весь запуск.
    int listenError{};
    std::string rxLabel, txLabel;
    std::array<float, maxSamples> decodeScratch{}, current{}, previous{};
    std::vector<float> mapped, converted;
    uint16_t sequence{}, txFrames{}; // Маршрут отправки использует этот размер до следующего открытия сокета.
    bool havePrevious{};
    bool namesOnTx{};
    int64_t nextTxName{};
    int64_t txDueUs{}, txPaceLagUs{}; // Только отдельный TX: ближайший слот PCM и максимальное опоздание за отчёт.
    unsigned txPaceRemainder{}, txPaceLatePackets{}, txPaceBlock{}; // Остаток времени, просроченные пакеты, номинальный блок producer.

    explicit Impl(uint16_t findPort) : discovery(findPort) {}

    void observeDepth(unsigned i, unsigned frames) {
        auto& s = sources[i];
        s.depthMin = std::min(s.depthMin, frames);
        s.depthMax = std::max(s.depthMax, frames);
    }

    void resetPanelCounters(uint32_t revision) {
        unsigned count = 0;
        for (unsigned i = 0; i < maxSources; ++i) {
            auto& s = sources[i];
            if (!s.key.port) continue;
            s.panelBase = {audio[i].underruns.load(std::memory_order_relaxed), s.recovered, s.lost};
            ++count;
        }
        log("INFO", "editor counters cleared instance=%p revision=%u sources=%u", static_cast<void*>(this), revision, count);
    }

    void chooseMode(unsigned frames) noexcept {
        const auto old = mode.load(std::memory_order_relaxed);
        if (bool(uint32_t(old)) != bool(frames)) mode.store((((old >> 32) + 1) << 32) | frames, std::memory_order_release);
    }

    unsigned framesMs(unsigned ms) const { return (ms * rate + 999) / 1000; }

    void retire(unsigned i, const char* reason) {
        auto& s = sources[i];
        if (!s.key.port) return;
        const auto& a = audio[i];
        log("INFO", "source end instance=%p peer=%s reason=%s last_seq=%lld recovered=%u lost=%u underruns=%u missing_pcm=%llu late_pcm=%llu pressure=%u",
            static_cast<void*>(this), endpointText(s.key).c_str(), reason, static_cast<long long>(s.highest), s.recovered, s.lost,
            a.underruns.load() - s.underrunBase, static_cast<unsigned long long>(a.missingFrames.load() - s.missingBase),
            static_cast<unsigned long long>(s.lateFrames), s.pressure);
        audio[i].reset();
        if (s.src) s.src = src_delete(s.src);
        s.key = {};
    }

    bool begin(unsigned i, const Endpoint& peer, const Packet& p, int64_t now, const Config& cfg, const char* reason) {
        auto& s = sources[i]; auto& a = audio[i];
        retire(i, reason);
        int error = 0;
        s.src = src_new(SRC_SINC_FASTEST, int(channels), &error);
        if (!s.src) { log("ERROR", "SRC create peer=%s channels=%u error=%s", endpointText(peer).c_str(), channels, src_strerror(error)); return false; }
        s.key = peer; s.format = p; s.format.current = nullptr; s.format.name.reset();
        s.highest = s.firstSeq = p.seq; s.lastAt = now;
        s.name = {}; s.nameSeq = INT64_MIN;
        s.session = ++nextSession;
        s.next = (p.redundant && p.seq != 0) ? p.seq - 1 : p.seq;
        s.gapAt = s.reportAt = 0;
        s.reserve = {}; s.reserve.configure(cfg.minMs, cfg.maxMs); s.fade.reset(rates[p.rateIndex]);
        s.underrunBase = s.seenUnderruns = a.underruns.load(std::memory_order_relaxed);
        s.panelBase = {s.underrunBase, 0, 0};
        s.missingBase = s.seenMissing = a.missingFrames.load(std::memory_order_acquire);
        s.trimBase = a.trimmedFrames.load(std::memory_order_relaxed);
        s.recovered = s.lost = s.latePackets = s.reordered = s.invalidPcm = s.drops = s.longGaps = s.pressure = s.pastPackets = s.depthCount = s.reportedLoss = 0;
        s.expiredFrames = s.lateFrames = s.pendingLate = s.reportedLate = s.reportedTrim = 0;
        s.jitter = s.depthTotal = s.averageDepth = 0.0; s.damaged = s.gapInPipeline = false;
        s.depthMin = UINT32_MAX; s.depthMax = 0;
        for (auto& entry : s.queue) entry.seq = entry.lostSeq = -1;
        a.target.store(framesMs(cfg.minMs), std::memory_order_relaxed);
        a.maxQueue.store(framesMs(cfg.maxMs), std::memory_order_relaxed);
        log("INFO", "source start instance=%p peer=%s reason=%s sr=%u ch=%u frames=%u seq=%u float32=%d redundant=%d reserve_ms=%u max_ms=%u",
            static_cast<void*>(this), endpointText(peer).c_str(), reason, rates[p.rateIndex], p.channels, p.frames, p.seq,
            int(p.float32), int(p.redundant), cfg.minMs, cfg.maxMs);
        return true;
    }

    void addEntry(Source& s, int64_t seq, bool redundant, const uint8_t* data) {
        if (seq < s.next || seq >= s.next + reorderSize) return;
        auto& entry = s.queue[unsigned(seq) % reorderSize];
        if (entry.seq == seq && (!entry.redundant || redundant)) return;
        entry.seq = seq; entry.redundant = redundant;
        std::memcpy(entry.data.data(), data, s.format.blockBytes());
    }

    static int64_t unwrap(const Source& s, uint16_t seq) {
        const unsigned delta = uint16_t(seq - uint16_t(s.highest));
        return s.highest + (delta < 32768 ? int(delta) : int(delta) - 65536);
    }

    static void updateName(Source& s, int64_t seq, const Name& name) {
        if (seq <= s.nameSeq) return;
        s.nameSeq = seq;
        if (s.name != name) {
            s.name = name;
            log("INFO", "RX name updated peer=%s seq=%lld bytes=%u", endpointText(s.key).c_str(),
                static_cast<long long>(seq), unsigned(nameText(name).size()));
        }
    }

    // Статистика по новым верхним номерам. Дубликат и поздний пакет не продлевают сессию.
    void ingest(const Endpoint& peer, const Packet& p, int64_t now, const Config& cfg) {
        unsigned i = 0, vacant = maxSources;
        for (; i < maxSources; ++i) {
            if (sources[i].key == peer) break;
            if (!sources[i].key.port && vacant == maxSources) vacant = i;
        }
        if (i == maxSources) i = vacant;
        if (i == maxSources) { ++sourceLimit; return; }
        auto& s = sources[i];
        int64_t seq = p.seq;
        const char* start = !s.key.port ? "first_packet" : now - s.lastAt > idleUs ? "idle" : nullptr;
        if (!start) {
            seq = unwrap(s, p.seq);
            const bool sameFormat = p.frames == s.format.frames && p.rateIndex == s.format.rateIndex && p.channels == s.format.channels &&
                p.float32 == s.format.float32 && p.redundant == s.format.redundant;
            if (seq < s.next) {
                ++s.pastPackets;
                auto& e = s.queue[unsigned(seq) % reorderSize];
                const bool late = sameFormat && seq >= 0 && e.lostSeq == seq;
                if (late) {
                    ++s.latePackets; e.lostSeq = -1;
                    s.lateFrames += e.expiredOnLoss; s.pendingLate += e.expiredOnLoss;
                }
                if (traceRx()) log("TRACE", "RX past UDP peer=%s seq=%lld next=%lld late=%d expired_pcm=%u", endpointText(peer).c_str(),
                    static_cast<long long>(seq), static_cast<long long>(s.next), int(late), late ? e.expiredOnLoss : 0);
                return;
            }
            if (!sameFormat) {
                if (seq <= s.highest) { ++rxBad; return; }
                start = "format_change";
            } else if (seq - s.highest > 2 * reorderSize) start = "sequence_jump";
        }
        if (start) {
            if (!begin(i, peer, p, now, cfg, start)) return;
            seq = p.seq;
        }
        if (p.name) {
            Name name;
            if (parseName(*p.name, name)) updateName(s, seq, name);
            else if (++rxBad == 1) log("WARN", "RX ignored invalid UTF-8 name peer=%s", endpointText(peer).c_str());
        }
        if (p.redundant) addEntry(s, seq - 1, true, p.current + p.blockBytes());
        if (seq >= s.next + reorderSize) {
            ++s.pressure;
            drain(i, now, cfg, false, seq - reorderSize + 1);
            if (!s.key.port || seq >= s.next + reorderSize) { ++s.drops; return; }
        }
        if (seq > s.highest) {
            const auto elapsed = now - s.lastAt;
            const double expected = double(seq - s.highest) * p.frames * 1000000.0 / rates[p.rateIndex];
            s.jitter += (std::abs(double(elapsed) - expected) - s.jitter) / 16.0;
            if (elapsed > diagnosticGapUs) ++s.longGaps;
            s.lastAt = now; s.highest = seq;
        } else if (seq < s.highest) ++s.reordered;
        addEntry(s, seq, false, p.current);
        drain(i, now, cfg, false);
    }

    bool render(unsigned i, const uint8_t* data) {
        auto& s = sources[i]; auto& a = audio[i]; const auto& p = s.format;
        if (data) {
            s.invalidPcm += decodeBlock(p, data, decodeScratch.data());
            for (unsigned n = 0; n < p.frames; ++n) {
                const auto* in = decodeScratch.data() + n * p.channels;
                auto* outFrame = mapped.data() + n * channels;
                for (unsigned c = 0; c < channels; ++c) {
                    if (p.channels == 1 && channels == 2) outFrame[c] = in[0];
                    else if (p.channels == 2 && channels == 1) outFrame[c] = 0.5f * in[0] + 0.5f * in[1];
                    else outFrame[c] = c < p.channels ? in[c] : 0.f;
                }
            }
        } else std::fill_n(mapped.data(), p.frames * channels, 0.f);
        s.fade.missing(!data);
        for (unsigned n = 0; n < p.frames; ++n) {
            auto* frame = mapped.data() + n * channels;
            for (unsigned ch = 0; ch < channels; ++ch) frame[ch] = s.fade.sample(ch, frame[ch]);
            s.fade.finishFrame();
        }
        SRC_DATA io{};
        io.data_in = mapped.data(); io.input_frames = p.frames;
        io.data_out = converted.data(); io.output_frames = long(converted.size() / channels);
        io.src_ratio = double(rate) / rates[p.rateIndex] / s.reserve.speed();
        const int error = src_process(s.src, &io);
        if (error || io.input_frames_used != io.input_frames) {
            log("ERROR", "SRC process peer=%s error=%s consumed=%ld/%ld ratio=%.6f",
                endpointText(s.key).c_str(), src_strerror(error), io.input_frames_used, io.input_frames, io.src_ratio);
            retire(i, "src_error"); return false;
        }
        const auto n = unsigned(io.output_frames_gen);
        if (n) {
            const auto pushed = a.pcm.push(converted.data(), n);
            if (!pushed.ok) {
                ++s.drops; a.reset(); s.reserve.interrupt(); s.damaged = true;
                log("WARN", "RX PCM capacity exhausted peer=%s generated=%u seq=%lld; flush local output",
                    endpointText(s.key).c_str(), n, static_cast<long long>(s.next - 1));
                return false;
            }
            s.expiredFrames += pushed.expired;
            // Выход sinc зависит также от соседнего входа. Пока после UDP-дыры не было свежего PCM,
            // не приписываем просроченные кадры именно опозданию доставленных данных.
            if (data && pushed.expired && !s.gapInPipeline) {
                s.lateFrames += pushed.expired; s.pendingLate += pushed.expired; s.damaged = true;
            }
            if (data && !pushed.expired) s.gapInPipeline = false;
            a.active.store(true, std::memory_order_release);
            observeDepth(i, a.depth());
        }
        return true;
    }

    // Учитываем дедлайн первого DAW-блока, которому не хватит уже готового PCM. До старта часы источника ещё не идут.
    bool gapDue(const AudioSlot& a, const Source& s, int64_t now, unsigned capMs) const {
        const auto block = lastBlock.load(std::memory_order_relaxed);
        const auto next = nextCallbackUs.load(std::memory_order_acquire);
        if (a.running.load(std::memory_order_acquire) && block && next) {
            const auto lead = int64_t(a.depth() / block) * block * 1000000 / rate;
            return now >= next + lead - 500; // Небольшой запас на декодирование и SRC, не целый период опроса.
        }
        const auto packetUs = int64_t(s.format.frames) * 1000000 / rates[s.format.rateIndex];
        return now - s.gapAt >= std::min<int64_t>(capMs * 1000, std::clamp<int64_t>(packetUs * 2, 2000, 8000));
    }

    // В течение recv-пачки выдаём только готовое. По дедлайну решаем после её чтения, чтобы не потерять уже принятый пакет.
    // forceBefore освобождает только необходимый префикс окна; остальные пропуски всё ещё могут дождаться пакета.
    void drain(unsigned i, int64_t now, const Config& cfg, bool checkDeadline, int64_t forceBefore = 0) {
        auto& s = sources[i]; auto& a = audio[i];
        if (!a.writerReady()) return;
        while (s.next <= s.highest || s.next < forceBefore) {
            auto& e = s.queue[unsigned(s.next) % reorderSize];
            if (e.seq == s.next) {
                if (e.redundant && s.next >= s.firstSeq) {
                    ++s.recovered;
                    if (traceRx()) log("TRACE", "RX UDP restored peer=%s seq=%lld ready_frames=%u",
                        endpointText(s.key).c_str(), static_cast<long long>(s.next), a.depth());
                }
                ++s.next; e.seq = -1; s.gapAt = 0;
                if (!render(i, e.data.data())) break;
                continue;
            }
            if (!s.gapAt) s.gapAt = now;
            if (s.next >= forceBefore && (!checkDeadline || !gapDue(a, s, now, cfg.maxMs))) break;
            if (traceRx()) log("TRACE", "RX UDP lost peer=%s seq=%lld ready_frames=%u wait_us=%lld reason=%s",
                endpointText(s.key).c_str(), static_cast<long long>(s.next), a.depth(), static_cast<long long>(now - s.gapAt),
                s.next < forceBefore ? "window_pressure" : a.running.load() ? "deadline" : "prefill");
            const auto missingSeq = s.next++;
            const auto before = s.expiredFrames;
            ++s.lost; s.damaged = s.gapInPipeline = true;
            if (!render(i, nullptr)) break;
            e.lostSeq = missingSeq;
            e.expiredOnLoss = unsigned(s.expiredFrames - before);
        }
    }

    void sourceTick(unsigned i, int64_t now, const Config& cfg) {
        auto& s = sources[i]; auto& a = audio[i];
        if (!s.key.port) return;
        if (now - s.lastAt > idleUs) { retire(i, "idle"); return; }
        drain(i, now, cfg, true);
        if (!s.key.port) return;
        const auto missing = a.missingFrames.load(std::memory_order_acquire);
        const auto underruns = a.underruns.load(std::memory_order_relaxed);
        const bool starved = missing != s.seenMissing;
        const bool running = a.running.load(std::memory_order_acquire);
        const auto ready = a.depth();
        observeDepth(i, ready);
        const double depth = ready * 1000.0 / rate;
        s.depthTotal += depth; ++s.depthCount;
        if (starved) s.seenMissing = missing;
        if (underruns != s.seenUnderruns) {
            s.seenUnderruns = underruns;
            log("WARN", "underrun peer=%s depth_ms=%.2f target_ms=%.2f host_block=%u seq=%lld missing_pcm=%llu udp_lost=%u",
                endpointText(s.key).c_str(), depth, s.reserve.target(), lastBlock.load(), static_cast<long long>(s.next),
                static_cast<unsigned long long>(missing - s.missingBase), s.lost);
        }
        const double before = s.reserve.target();
        if (s.pendingLate) {
            s.reserve.late(now, s.pendingLate * 1000.0 / rate);
            s.pendingLate = 0;
        }
        s.reserve.observe(now, depth, running, s.damaged, starved);
        s.damaged = false;
        if (s.reserve.target() != before) log("INFO", "reserve peer=%s old_ms=%.2f target_ms=%.2f depth_ms=%.2f late_pcm=%llu",
            endpointText(s.key).c_str(), before, s.reserve.target(), depth, static_cast<unsigned long long>(s.lateFrames));
    }

    void applyRx(const Config& cfg, bool retry) {
        closeSocket(rx); rx = badSock;
        for (unsigned i = 0; i < maxSources; ++i) retire(i, "listen_change");
        const int priorError = listenError;
        listenError = 0;
        if (!cfg.listen.port) { discovery.setListener({}); rxLabel = "RX off"; return; }
        rx = openUdp(cfg.listen, UdpRole::audioRx, listenError);
        if (rx == badSock) discovery.setListener({});
        else discovery.setListener(cfg.listen, cfg.name);
        rxLabel = "RX " + endpointText(cfg.listen);
        if (listenError) rxLabel += " failed (OS " + std::to_string(listenError) + ')';
        if (!retry || listenError != priorError) log(listenError ? "ERROR" : "INFO", "instance=%p %s", static_cast<void*>(this), rxLabel.c_str());
    }

    void describeTx() {
        sockaddr_in self{}; SockLen length = sizeof(self);
        if (getsockname(out, reinterpret_cast<sockaddr*>(&self), &length) != 0)
            log("WARN", "TX getsockname instance=%p os_error=%d", static_cast<void*>(this), ioError());
        txLabel = "TX :" + std::to_string(ntohs(self.sin_port)) + " -> " + std::to_string(destinationCount)
            + " (" + std::to_string(txFrames) + " frames/packet)";
    }

    void applyTx(const Config& cfg, unsigned hostBlock, bool newSession, bool keepPcm = false) {
        nextTxName = 0;
        destinationCount = 0;
        for (unsigned i = 0; i < cfg.to.size(); ++i) if (cfg.sending(i)) destinations[destinationCount++] = address(cfg.to[i]);
        if (!newSession && destinationCount && out != badSock) {
            describeTx();
            log("INFO", "TX routes updated instance=%p destinations=%u keeping_port next_seq=%u",
                static_cast<void*>(this), destinationCount, sequence);
            return;
        }
        txReady.store(false, std::memory_order_release);
        if (!keepPcm) tx.discard();
        const Sock stale = out; out = badSock;
        sequence = 0; havePrevious = false; namesOnTx = false;
        txDueUs = txPaceLagUs = 0; txPaceRemainder = txPaceLatePackets = 0;
        txPaceBlock = hostBlock;
        txLabel = "TX off";
        txFrames = cfg.frames ? cfg.frames : uint16_t(packetFramesForBlock(hostBlock, channels, cfg.float32, cfg.redundant));
        if (destinationCount) {
            const auto invalid = validate(cfg, channels);
            if (!invalid.empty()) txLabel = "TX: " + invalid;
            else if (!txFrames) txLabel = "TX: no packet size fits the host block";
            else if (rateIndex(rate) < 0) txLabel = "TX: unsupported host sample rate";
            else {
                int error = 0;
                out = openUdp({}, UdpRole::audioTx, error);
                if (error) txLabel = "TX socket failed (OS " + std::to_string(error) + ')';
                else {
                    describeTx();
                    if (!cfg.frames && txFrames == 1 && hostBlock > 1)
                        log("WARN", "TX auto host_block=%u: only 1 frame per packet divides the block within UDP budget", hostBlock);
                    txReady.store(true, std::memory_order_release);
                }
            }
            log(out == badSock ? "ERROR" : "INFO",
                "instance=%p %s sr=%u ch=%u host_block=%u packet_frames=%u mode=%s float32=%d redundant=%d paced=%d",
                static_cast<void*>(this), txLabel.c_str(), rate, channels, hostBlock, txFrames, cfg.frames ? "manual" : "auto",
                int(cfg.float32), int(cfg.redundant), txOnly);
        }
        closeSocket(stale); // Новый ephemeral bind уже выполнен, старый порт не мог переиспользоваться.
    }

    void receive(const Config& cfg) {
        std::array<uint8_t, maxDatagram + 1> bytes;
        for (unsigned tries = 0; tries < 2048; ++tries) {
            sockaddr_in peer{}; SockLen length = sizeof(peer);
            const auto n = recvfrom(rx, reinterpret_cast<char*>(bytes.data()), int(bytes.size()), 0, reinterpret_cast<sockaddr*>(&peer), &length);
            if (n < 0) {
                const int error = ioError();
                if (!again(error) && ++rxErrors == 1) log("WARN", "UDP recv instance=%p os_error=%d", static_cast<void*>(this), error);
                break;
            }
            if (n < 4) continue;
            if (!std::memcmp(bytes.data(), "RTLM", 4)) {
                uint16_t seq; Name name;
                const auto key = endpoint(peer);
                if (!readAudioName(bytes.data(), size_t(n), seq, name)) {
                    if (++rxBad == 1) log("WARN", "RX malformed RTLM peer=%s", endpointText(key).c_str());
                } else for (auto& s : sources) if (s.key == key) {
                    const auto reference = unwrap(s, seq);
                    if (reference >= s.firstSeq && reference <= s.highest + reorderSize) updateName(s, reference, name);
                    break;
                }
                continue;
            }
            if (std::memcmp(bytes.data(), "RTLA", 4)) continue;
            Packet packet;
            if (const auto* reason = parsePacket(bytes.data(), size_t(n), packet)) {
                if (++rxBad == 1) log("WARN", "UDP malformed peer=%s bytes=%lld reason=%s", endpointText(endpoint(peer)).c_str(),
                    static_cast<long long>(n), reason);
            } else ingest(endpoint(peer), packet, nowUs(), cfg);
        }
    }

    // У standalone producer свой такт и крупные блоки. Раскладываем блок по времени PCM, не отсылаем его одним залпом.
    void advanceTxPace(int64_t now) {
        const unsigned duration = txFrames * 1000000u;
        const auto lag = now - txDueUs;
        txPaceLagUs = std::max(txPaceLagUs, lag);
        if (lag > std::max(2000u, duration / rate)) ++txPaceLatePackets;
        // После короткого опоздания возвращаемся к исходной сетке: приёмник уже воспроизводит по ней.
        // Если часы захвата идут быстрее, накопившийся сверх обычной пачки PCM не должен расти до переполнения.
        const unsigned correction = tx.queued() > std::max<unsigned>(txPaceBlock, txFrames) ? duration / 200 : 0;
        const unsigned numerator = duration - correction + txPaceRemainder;
        txDueUs += numerator / rate;
        txPaceRemainder = numerator % rate;
    }

    void send(const Config& cfg) {
        std::array<uint8_t, maxDatagram> bytes;
        Packet packet{0, txFrames, uint8_t(rateIndex(rate)), uint8_t(channels), cfg.float32, cfg.redundant};
        const auto label = nameText(cfg.name);
        namesOnTx |= !label.empty();
        const auto now = namesOnTx ? nowUs() : 0;
        bool attachName = namesOnTx && now >= nextTxName;
        const auto audioBytes = headerSize + packet.blockBytes() * (cfg.redundant ? 2 : 1);
        for (unsigned count = 0; count < 4096; ++count) {
            const auto sentAt = txOnly ? nowUs() : 0;
            if ((txOnly && sentAt < txDueUs) || !tx.pull(current.data(), txFrames)) break;
            if (txOnly) advanceTxPace(sentAt);
            packet.seq = sequence++;
            const bool sidecar = attachName && audioBytes + label.size() + 1 > maxDatagram;
            packet.name = attachName && !sidecar ? std::optional<std::string_view>(label) : std::nullopt;
            const int size = int(writePacket(bytes.data(), packet, current.data(), havePrevious ? previous.data() : nullptr));
            if (!size) {
                if (++txErrors == 1) log("ERROR", "TX encode size invalid pcm_bytes=%u name_bytes=%u", audioBytes, unsigned(label.size()));
                break;
            }
            const auto named = sidecar ? std::optional<NameDatagram>(audioName(packet.seq, cfg.name)) : std::nullopt;
            for (unsigned i = 0; i < destinationCount; ++i) {
                const auto ret = sendto(out, reinterpret_cast<const char*>(bytes.data()), size, 0,
                    reinterpret_cast<const sockaddr*>(&destinations[i]), sizeof(destinations[i]));
                if (txOnly) {
                    if (ret == size) ++sentDatagrams;
                    else ++sendFailures;
                }
                if (ret != size && ++txErrors == 1) log("WARN", "UDP send instance=%p to=%s seq=%u bytes=%d os_error=%d",
                    static_cast<void*>(this), endpointText(endpoint(destinations[i])).c_str(), packet.seq, size, ioError());
                if (named) {
                    const auto nameSent = sendto(out, reinterpret_cast<const char*>(named->bytes.data()), int(named->size), 0,
                        reinterpret_cast<const sockaddr*>(&destinations[i]), sizeof(destinations[i])) == int(named->size);
                    if (txOnly) {
                        if (nameSent) ++sentDatagrams;
                        else ++sendFailures;
                    }
                    if (!nameSent && ++txErrors == 1)
                        log("WARN", "TX RTLM peer=%s seq=%u os_error=%d", endpointText(endpoint(destinations[i])).c_str(), packet.seq, ioError());
                }
            }
            if (attachName) {
                if (traceRx()) log("TRACE", "TX name seq=%u carrier=%s pcm_bytes=%u name_bytes=%u",
                    packet.seq, sidecar ? "RTLM" : "inline", audioBytes, unsigned(label.size()));
                nextTxName = now + nameEveryMs * 1000;
                attachName = false;
            }
            if (cfg.redundant) { std::copy_n(current.data(), packet.samples(), previous.data()); havePrevious = true; }
        }
    }

    void publish(bool live, const Config& cfg, int64_t now, uint32_t resetRevision) {
        static const bool debug = std::getenv("RTLA_DEBUG") != nullptr;
        std::string text = rxLabel + "   |   " + txLabel;
        AudioStatus current;
        current.listen = cfg.listen; current.live = live; current.rate = rate; current.channels = channels;
        current.listenError = live ? listenError : 0;
        current.counterReset = resetRevision;
        current.listenState = !cfg.listen.port ? ListenState::off : !live ? ListenState::pending :
            rx != badSock ? ListenState::open : ListenState::failed;
        if (!live) text = "Waiting for realtime DAW processing";
        const auto block = lastBlock.load(std::memory_order_relaxed);
        current.hostBlock = block;
        current.packetFrames = live ? txFrames : 0;
        current.maxBelowBlock = rx != badSock && block > framesMs(cfg.maxMs);
        if (block) text += "   |   " + std::to_string(block) + " frames @ " + std::to_string(rate) + " Hz";
        else text += "   |   DAW block: --";
        if (current.maxBelowBlock) text += "   |   Max delay shorter than DAW block";
        for (unsigned i = 0; i < maxSources; ++i) {
            auto& s = sources[i];
            if (!s.key.port) continue;
            if (s.depthCount) { s.averageDepth = s.depthTotal / s.depthCount; s.depthTotal = 0; s.depthCount = 0; }
            auto& a = audio[i];
            auto& row = current.sources[i];
            row.peer = s.key; row.name = s.name; row.session = s.session; row.playing = a.running.load(std::memory_order_relaxed);
            row.underrunning = a.underrunning.load(std::memory_order_relaxed);
            const auto underruns = a.underruns.load(std::memory_order_relaxed);
            row.recovered = s.recovered - s.panelBase.recovered;
            row.lost = s.lost - s.panelBase.lost; row.latePackets = s.latePackets;
            row.underruns = underruns - s.panelBase.underruns;
            row.pressure = s.pressure; row.reordered = s.reordered; row.pastPackets = s.pastPackets; row.localDrops = s.drops;
            row.missingFrames = s.seenMissing - s.missingBase; row.expiredFrames = s.expiredFrames; row.lateFrames = s.lateFrames;
            row.trimmedFrames = a.trimmedFrames.load(std::memory_order_relaxed) - s.trimBase;
            const auto gen = a.generation.load(std::memory_order_relaxed);
            const auto ready = a.depth(), mixLow = a.mixLow.take(gen);
            row.peakDbfs = a.takePeakDbfs(gen);
            observeDepth(i, ready);
            row.jitterMs = s.jitter / 1000.0; row.depthMs = ready * 1000.0 / rate; row.averageMs = s.averageDepth;
            row.minimumMs = std::min(s.depthMin, mixLow) * 1000.0 / rate;
            row.maximumMs = s.depthMax * 1000.0 / rate;
            s.depthMin = UINT32_MAX; s.depthMax = 0;
            row.targetMs = s.reserve.target(); row.speed = s.reserve.speed();
            char line[256];
            std::snprintf(line, sizeof(line), "\n%-21s %7.2f  %9.2f  %9.2f  %9u  %9u  %9u  %s",
                endpointText(row.peer).c_str(), row.jitterMs, row.depthMs, row.averageMs, row.underruns, row.recovered, row.lost,
                row.underrunning ? "starved" : row.playing ? "playing" : "buffering");
            text += line;
            const bool warning = s.invalidPcm || s.lost != s.reportedLoss || row.lateFrames != s.reportedLate || row.trimmedFrames != s.reportedTrim;
            if (now - s.reportAt >= 1000000 && (warning || (logFilter ? logFilter("DEBUG") : debug))) {
                log(warning ? "WARN" : "DEBUG",
                    "peer=%s seq=%lld jitter_ms=%.2f queue_ms=%.2f interval_min_ms=%.2f interval_max_ms=%.2f target_ms=%.2f speed=%.7f "
                    "peak_dbfs=%.1f udp_restored=%u udp_lost=%u udp_late=%u "
                    "underruns=%u missing_pcm=%llu expired_pcm=%llu late_pcm=%llu trim_pcm=%llu pressure=%u reorder=%u past_seq=%u drops=%u invalid_pcm=%u gaps_over_10ms=%u",
                    endpointText(row.peer).c_str(), static_cast<long long>(s.highest), row.jitterMs, row.averageMs, row.minimumMs, row.maximumMs,
                    row.targetMs, row.speed, row.peakDbfs, s.recovered, s.lost, row.latePackets, underruns - s.underrunBase,
                    static_cast<unsigned long long>(row.missingFrames), static_cast<unsigned long long>(row.expiredFrames),
                    static_cast<unsigned long long>(row.lateFrames), static_cast<unsigned long long>(row.trimmedFrames),
                    row.pressure, row.reordered, row.pastPackets, row.localDrops, s.invalidPcm, s.longGaps);
                s.reportAt = now; s.invalidPcm = 0; s.reportedLoss = s.lost; s.reportedLate = row.lateFrames; s.reportedTrim = row.trimmedFrames;
            }
        }
        const std::lock_guard<std::mutex> guard(control);
        snapshot = std::move(text); monitor = current;
        if (txOnly) txMonitor = {out != badSock ? TxState::ready : TxState::failed,
                                current.packetFrames, sentDatagrams, sendFailures, txDrops.load(std::memory_order_relaxed), txLabel};
    }

    void run() {
#ifdef _WIN32
        WSADATA wsa;
        const int startup = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (startup) {
            log("ERROR", "WSAStartup code=%d", startup);
            const std::lock_guard<std::mutex> guard(control);
            snapshot = "Winsock startup failed"; monitor.listen = desired.listen;
            monitor.listenState = ListenState::failed; monitor.listenError = startup;
            if (txOnly) txMonitor = {TxState::failed, 0, 0, 0, 0, snapshot};
            return;
        }
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_MODIFY_STATE | SYNCHRONIZE); // High-resolution (Win10 1803+).
        if (!timer) log("WARN", "high-resolution network timer unavailable os_error=%lu", GetLastError());
#endif
        Config cfg;
        unsigned applied = 0, lastDrops = 0, lastBadBlock = 0;
        auto appliedReset = counterReset.load(std::memory_order_acquire);
        uint64_t currentMode = 0;
        int64_t report = 0, errorReport = 0, paceReport = 0, nextBind = 0;
        while (!closing.load(std::memory_order_acquire)) {
            const auto requestedMode = mode.load(std::memory_order_acquire);
            const auto hostBlock = uint32_t(requestedMode);
            const bool live = hostBlock != 0;
            const bool modeChanged = requestedMode != currentMode;
            bool rxChanged = modeChanged, txFormatChanged = modeChanged, routesChanged = false, delayChanged = false, nameChanged = false;
            {
                const std::lock_guard<std::mutex> guard(control);
                if (revision != applied) {
                    rxChanged |= applied == 0 || desired.listen != cfg.listen;
                    routesChanged = desired.to != cfg.to || desired.sendMuted != cfg.sendMuted;
                    txFormatChanged |= applied == 0 || desired.frames != cfg.frames ||
                        desired.float32 != cfg.float32 || desired.redundant != cfg.redundant;
                    delayChanged = desired.minMs != cfg.minMs || desired.maxMs != cfg.maxMs;
                    nameChanged = desired.name != cfg.name;
                    cfg = desired; applied = revision;
                }
            }
            if (modeChanged) {
                currentMode = requestedMode;
                if (!live) {
                    txReady.store(false, std::memory_order_release);
                    closeSocket(rx); rx = badSock; closeSocket(out); out = badSock; tx.discard();
                    discovery.setListener({});
                    for (unsigned i = 0; i < maxSources; ++i) retire(i, "not_realtime");
                }
                log("INFO", "instance=%p realtime=%d generation=%u first_block=%u",
                    static_cast<void*>(this), int(live), uint32_t(currentMode >> 32), hostBlock);
            }
            const auto drops = txDrops.load(std::memory_order_relaxed);
            const auto requestedReset = counterReset.load(std::memory_order_acquire);
            if (requestedReset != appliedReset) { resetPanelCounters(requestedReset); appliedReset = requestedReset; }
            if (live) {
                if (!txOnly && (rxChanged || (listenError && nowUs() >= nextBind))) {
                    applyRx(cfg, !rxChanged);
                    nextBind = nowUs() + 1000000;
                } else if (nameChanged && rx != badSock) discovery.setListener(cfg.listen, cfg.name);
                if (nameChanged) nextTxName = 0;
                const bool newTx = txFormatChanged || drops != lastDrops;
                if (newTx || routesChanged) applyTx(cfg, hostBlock, newTx);
                if (drops != lastDrops) log("WARN", "TX audio FIFO overflow instance=%p dropped_frames=%u; new session",
                    static_cast<void*>(this), drops - lastDrops);
                if (delayChanged) for (unsigned i = 0; i < maxSources; ++i) if (sources[i].key.port) {
                    sources[i].reserve.configure(cfg.minMs, cfg.maxMs);
                    audio[i].target.store(framesMs(cfg.minMs)); audio[i].maxQueue.store(framesMs(cfg.maxMs));
                }
                if (out != badSock) {
                    if (txOnly && tx.queued() >= txFrames) {
                        const auto now = nowUs(), blockUs = int64_t(txPaceBlock) * 1000000 / rate;
                        if (txDueUs && now - txDueUs > std::max<int64_t>(50000, 2 * blockUs)) {
                            log("WARN", "TX cadence restart instance=%p stalled_us=%lld queued_frames=%u",
                                static_cast<void*>(this), static_cast<long long>(now - txDueUs), tx.queued());
                            applyTx(cfg, hostBlock, true, true);
                        }
                        // Небольшой запас сглаживает фазу соседних больших PCM-блоков.
                        if (!txDueUs) txDueUs = now + std::min<int64_t>(10000, blockUs / 2);
                    }
                    if (out != badSock) send(cfg);
                }
                if (rx != badSock) receive(cfg);
                if (!txOnly) {
                    const auto now = nowUs();
                    for (unsigned i = 0; i < maxSources; ++i) sourceTick(i, now, cfg);
                }
            }
            lastDrops = drops;
            preparedMode.store(currentMode, std::memory_order_release);
            const auto now = nowUs();
            if (now - report >= 100000) {
                const auto block = lastBlock.load(std::memory_order_relaxed);
                const unsigned badBlock = rx != badSock && block > framesMs(cfg.maxMs) ? block : 0;
                if (badBlock && !lastBadBlock) log("WARN", "RX max delay shorter than host block instance=%p rate=%u block=%u max_ms=%u",
                    static_cast<void*>(this), rate, block, cfg.maxMs);
                lastBadBlock = badBlock;
                publish(live, cfg, now, appliedReset); report = now;
            }
            if (now - errorReport >= 1000000 && (rxBad || rxErrors || txErrors || sourceLimit)) {
                log("WARN", "UDP summary instance=%p malformed=%u rx_errors=%u tx_errors=%u source_limit=%u",
                    static_cast<void*>(this), rxBad, rxErrors, txErrors, sourceLimit);
                rxBad = rxErrors = txErrors = sourceLimit = 0; errorReport = now;
            }
            if (txOnly && now - paceReport >= 1000000) {
                if (txPaceLatePackets) log("WARN", "TX cadence instance=%p late_packets=%u lag_max_us=%lld queued_frames=%u packet_frames=%u",
                    static_cast<void*>(this), txPaceLatePackets, static_cast<long long>(txPaceLagUs), tx.queued(), txFrames);
                else if (traceRx()) log("TRACE", "TX cadence instance=%p lag_max_us=%lld queued_frames=%u packet_frames=%u",
                    static_cast<void*>(this), static_cast<long long>(txPaceLagUs), tx.queued(), txFrames);
                txPaceLatePackets = 0; txPaceLagUs = 0; paceReport = now;
            }
            int64_t waitUs = rx != badSock || out != badSock ? 1000 : 5000;
            if (txOnly && out != badSock && txDueUs > now) waitUs = std::min(waitUs, txDueUs - now);
#ifdef _WIN32
            LARGE_INTEGER timeout;
            timeout.QuadPart = -10 * waitUs;
            if (timer && SetWaitableTimer(timer, &timeout, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
            else std::this_thread::sleep_for(microseconds(waitUs));
#else
            std::this_thread::sleep_for(microseconds(waitUs));
#endif
        }
        for (unsigned i = 0; i < maxSources; ++i) retire(i, "deactivated");
        closeSocket(rx); rx = badSock; closeSocket(out); out = badSock;
#ifdef _WIN32
        if (timer) CloseHandle(timer);
        WSACleanup();
#endif
    }
};

Engine::Engine(uint16_t findPort) : p(std::make_unique<Impl>(findPort)) {}
Engine::~Engine() { stop(); }

bool Engine::start(unsigned rate, unsigned channels, unsigned maxBlock) {
    return startImpl(rate, channels, maxBlock, false);
}

bool Engine::startImpl(unsigned rate, unsigned channels, unsigned maxBlock, bool txOnly) {
    stop();
    if (!rate || !channels || channels > maxChannels) {
        log("ERROR", "unsupported host configuration sr=%u ch=%u max_block=%u", rate, channels, maxBlock); return false;
    }
    const std::lock_guard<std::mutex> guard(p->control);
    p->rate = rate; p->channels = channels;
    p->txOnly = txOnly;
    p->sentDatagrams = p->sendFailures = 0;
    p->rxBad = p->rxErrors = p->txErrors = p->sourceLimit = 0;
    p->lastBlock.store(0); p->mode.store(0); p->preparedMode.store(0);
    p->streaming = rate >= 8000 && rate <= 384000 && maxBlock <= 65536;
    if (!p->streaming) {
        p->snapshot = "Network disabled for this DAW sample rate or maximum block size";
        log("WARN", "dry only instance=%p sr=%u ch=%u max_block=%u", static_cast<void*>(p.get()), rate, channels, maxBlock);
        return true;
    }
    try {
        p->tx.setup(std::max(2 * maxBlock, p->framesMs(100)), channels);
        if (!txOnly) {
            for (auto& a : p->audio) {
                a.pcm.setup(p->framesMs(maxDelayMs + 40) + maxBlock, channels, rate);
                a.active.store(false); a.running.store(false); a.ack.store(a.generation.load()); a.underruns.store(0);
                a.missingFrames.store(0); a.trimmedFrames.store(0); a.underrunning = false; a.writerGeneration = a.ack.load();
            }
            p->mapped.resize(maxSamples * channels);
            p->converted.resize((maxSamples * 9 + 256) * channels);
            p->discovery.start();
        } else {
            p->txMonitor.state = TxState::starting;
            p->lastBlock.store(maxBlock, std::memory_order_relaxed);
            p->chooseMode(maxBlock);
        }
        p->closing.store(false); p->txDrops.store(0); p->nextCallbackUs.store(0);
        p->worker = std::thread([this] { p->run(); });
    } catch (const std::exception& e) {
        p->discovery.stop();
        p->streaming = false;
        if (txOnly) p->txMonitor = {TxState::failed, 0, 0, 0, 0, e.what()};
        log("ERROR", "activate instance=%p sr=%u ch=%u max_block=%u why=%s", static_cast<void*>(p.get()), rate, channels, maxBlock, e.what());
        return false;
    }
    log("INFO", "activate instance=%p sr=%u ch=%u max_block=%u", static_cast<void*>(p.get()), rate, channels, maxBlock);
    return true;
}

void Engine::stop() {
    setProcessing(false);
    if (p->worker.joinable()) {
        p->closing.store(true, std::memory_order_release); p->worker.join();
        log("INFO", "deactivate instance=%p", static_cast<void*>(p.get()));
    }
    p->discovery.stop();
    p->txReady.store(false, std::memory_order_relaxed);
    const std::lock_guard<std::mutex> guard(p->control);
    p->streaming = false; p->snapshot = "Audio engine inactive"; p->monitor = {}; p->txMonitor = {};
}

TxStatus Engine::txStatus() const {
    const std::lock_guard<std::mutex> guard(p->control);
    auto status = p->txMonitor;
    status.droppedFrames = p->txDrops.load(std::memory_order_relaxed);
    if (status.state == TxState::off) status.droppedFrames = 0;
    return status;
}

TxSubmit Engine::enqueueTx(const float* pcm, unsigned frames) noexcept {
    if (!p->txReady.load(std::memory_order_acquire)) return TxSubmit::notReady;
    if (p->tx.pushInterleaved(pcm, frames)) return TxSubmit::queued;
    p->txDrops.fetch_add(frames, std::memory_order_relaxed);
    return TxSubmit::overrun;
}

void Engine::setProcessing(bool enabled) noexcept {
    p->processing.store(enabled, std::memory_order_release);
    if (!enabled) p->chooseMode(0);
}

std::string Engine::setConfig(const Config& cfg, bool checkLayout) {
    const std::lock_guard<std::mutex> guard(p->control);
    auto error = validate(cfg, checkLayout ? p->channels : 0);
    if (!error.empty()) { log("WARN", "settings rejected instance=%p why=%s", static_cast<void*>(p.get()), error.c_str()); return error; }
    p->desired = cfg; ++p->revision;
    p->passthru.store(cfg.passthru, std::memory_order_release);
    return {};
}

Config Engine::config() const { const std::lock_guard<std::mutex> guard(p->control); return p->desired; }
uint32_t Engine::clearCounters() noexcept { return p->counterReset.fetch_add(1, std::memory_order_release) + 1; }
std::string Engine::status() const {
    const std::lock_guard<std::mutex> guard(p->control);
    const auto block = p->lastBlock.load(std::memory_order_relaxed);
    if (!p->streaming && block) return p->snapshot + "   |   " + std::to_string(block) + " frames @ " + std::to_string(p->rate) + " Hz";
    return p->snapshot;
}

std::array<SourceStats, maxSources> Engine::sourceStats() const {
    const std::lock_guard<std::mutex> guard(p->control);
    return p->monitor.sources;
}

AudioStatus Engine::audioStatus() const {
    const std::lock_guard<std::mutex> guard(p->control);
    auto view = p->monitor;
    if (!p->streaming) {
        view.listen = p->desired.listen;
        view.listenState = view.listen.port ? ListenState::pending : ListenState::off;
        view.rate = p->rate; view.channels = p->channels; view.hostBlock = p->lastBlock.load(std::memory_order_relaxed);
    }
    return view;
}

Discovered Engine::discovered() const { return p->discovery.snapshot(); }

uint64_t Engine::process(float* const* input, uint64_t inputSilence, float* const* output, unsigned frames, bool realtime, bool bypass) noexcept {
    const unsigned channels = p->channels;
    if (!frames || !output || !channels) return 0;
    const bool live = realtime && !bypass && p->streaming && p->processing.load(std::memory_order_acquire);
    const auto callbackAt = live ? nowUs() : 0;
    p->lastBlock.store(frames, std::memory_order_relaxed);
    p->chooseMode(live ? frames : 0);
    const bool network = live && p->mode.load(std::memory_order_relaxed) == p->preparedMode.load(std::memory_order_acquire);
    if (network && p->txReady.load(std::memory_order_acquire) && !p->tx.push(input, inputSilence, frames))
        p->txDrops.fetch_add(frames, std::memory_order_relaxed);
    uint64_t silent = 0;
    const bool dry = bypass || p->passthru.load(std::memory_order_acquire);
    for (unsigned i = 0; i < channels; ++i) {
        if (!output[i]) continue;
        if (dry && input && input[i] && !(inputSilence & (1ull << i))) {
            if (output[i] != input[i]) std::memmove(output[i], input[i], size_t(frames) * sizeof(float));
        } else { std::fill_n(output[i], frames, 0.f); silent |= 1ull << i; }
    }
    if (network) for (auto& a : p->audio) if (a.mix(output, frames)) silent = 0;
    p->nextCallbackUs.store(live ? callbackAt + int64_t(frames) * 1000000 / p->rate : 0, std::memory_order_release);
    return silent;
}

} // namespace rtla
