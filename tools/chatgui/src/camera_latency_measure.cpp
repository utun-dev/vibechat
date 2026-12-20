#include "camera_latency_measure.h"
#include "debug_config.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <vector>

namespace CameraLatency {
namespace {

constexpr Time Ms = 1000;
constexpr Time NoFramesUs = 2 * MaximumUs;
constexpr int MinContrast = 18;
enum class Phase { Idle, LeftBase, LeftFlash, RightBase, RightFlash, BothLight, Settle, Rise, Fall, Edge, Gap, Done, Failed };

const char* failureName(Failure failure) {
    constexpr const char* names[] = {"none", "left-marker", "right-marker", "geometry", "contrast", "no-feedback", "no-frames", "movement"};
    return names[unsigned(failure)];
}

const char* phaseName(Phase phase) {
    constexpr const char* names[] = {"idle", "left-base", "left-flash", "right-base", "right-flash", "both-light",
        "settle", "rise", "fall", "edge", "gap", "done", "failed"};
    return names[unsigned(phase)];
}

int luma(const QImage& image, int x, int y) {
    if (image.format() == QImage::Format_RGB32 || image.format() == QImage::Format_ARGB32)
        return qGray(reinterpret_cast<const QRgb*>(image.constScanLine(y))[x]);
    return qGray(image.pixel(x, y));
}

/* Яркость центра минус яркость неподвижной рамки вокруг метки. Ослабляет влияние
 * автоэкспозиции, которая может одновременно поднять или опустить яркость всего кадра. */
template<class Fetch>
int signalIn(QSize size, const QRectF& rect, Fetch fetch) {
    const auto c = rect.center();
    const auto sample = [&](double x, double y) {
        return fetch(std::clamp(int(c.x() + x * rect.width()), 0, size.width() - 1),
            std::clamp(int(c.y() + y * rect.height()), 0, size.height() - 1));
    };
    int inside = 0, surround = 0;
    for (double y : {-0.20, 0.0, 0.20}) for (double x : {-0.20, 0.0, 0.20}) inside += sample(x, y);
    for (double a : {-0.25, 0.0, 0.25}) surround += sample(-0.67, a) + sample(0.67, a) + sample(a, -0.67) + sample(a, 0.67);
    return inside / 9 - surround / 12;
}

int markerSignal(const QImage& image, const QRectF& rect) {
    return signalIn(image.size(), rect, [&](int x, int y) { return luma(image, x, y); });
}

/* Калибровка использует маленькую сетку средних. После нахождения областей к полному кадру не возвращаемся. */
struct Grid {
    QSize size;
    std::vector<int> sums;
    int count = 0;
    void reset(QSize newSize) { size = newSize; sums.assign(size_t(size.width()) * size.height(), 0); count = 0; }
    int signal(QSize frame, const QRectF& rect) const {
        const double sx = double(size.width()) / frame.width(), sy = double(size.height()) / frame.height();
        const QRectF zone(rect.x() * sx, rect.y() * sy, rect.width() * sx, rect.height() * sy);
        return signalIn(size, zone, [&](int x, int y) { return sums[y * size.width() + x] / count; });
    }
    void add(const QImage& image) {
        ++count;
        for (int y = 0; y < size.height(); ++y) {
            const int sy = (2 * y + 1) * image.height() / (2 * size.height());
            for (int x = 0; x < size.width(); ++x) {
                const int sx = (2 * x + 1) * image.width() / (2 * size.width());
                sums[size_t(y) * size.width() + x] += luma(image, sx, sy);
            }
        }
    }
};

QRectF locate(const Grid& dark, const Grid& light, QSize frame, const QRectF& hint = {}) {
    if (dark.count < 3 || !light.count) return {};
    const int w = light.size.width(), h = light.size.height(), n = w * h;
    std::vector<int> delta(n);
    for (int i = 0; i < n; ++i) delta[i] = light.sums[i] / light.count - dark.sums[i] / dark.count;
    auto background = delta;
    std::nth_element(background.begin(), background.begin() + n / 2, background.end());
    const int level = std::max(0, background[n / 2]);
    const int peak = *std::max_element(delta.begin(), delta.end()) - level;
    const int cutoff = level + std::max(25, peak * 45 / 100);
    std::vector<int> component;
    component.reserve(n);
    QRect best;
    int largest = 0, second = 0;
    for (int i = 0; i < n; ++i) {
        if (delta[i] < cutoff) continue;
        component.clear(); component.push_back(i); delta[i] = 0;
        QRect box;
        for (size_t j = 0; j < component.size(); ++j) {
            const int k = component[j], x = k % w, y = k / w;
            box |= QRect(x, y, 1, 1);
            const int neighbors[] = {x ? k - 1 : -1, x + 1 < w ? k + 1 : -1, y ? k - w : -1, y + 1 < h ? k + w : -1};
            for (int p : neighbors) if (p >= 0 && delta[p] >= cutoff) {
                delta[p] = 0; component.push_back(p);
            }
        }
        const int area = box.width() * box.height(), pixels = int(component.size());
        if (box.width() < 3 || box.height() < 3 || pixels * 2 < area || area > n / 3
            || !box.left() || !box.top() || box.right() == w - 1 || box.bottom() == h - 1) continue;
        if (!hint.isEmpty() && !hint.contains(QPointF((box.center().x() + .5) * frame.width() / w,
            (box.center().y() + .5) * frame.height() / h))) continue;
        if (pixels > largest) { second = largest; largest = pixels; best = box; }
        else second = std::max(second, pixels);
    }
    if (!largest || second * 3 >= largest * 2) return {};
    const double sx = double(frame.width()) / w, sy = double(frame.height()) / h;
    return {best.x() * sx, best.y() * sy, best.width() * sx, best.height() * sy};
}

struct Levels {
    std::array<int, 2> sums{};
    int count = 0;
    void add(const std::array<int, 2>& gray) { ++count; for (unsigned i = 0; i < 2; ++i) sums[i] += gray[i]; }
    double get(unsigned i) const { return count ? double(sums[i]) / count : 0; }
};

struct Crossing {
    Time before = -1, first = -1;
};
struct Sensor {
    bool stable = false;
    int consecutive = 0;
    Time stableAt = -1, candidateAt = -1;
    Crossing update(int y, int low, int high, Time pts) {
        const bool next = stable ? y > low : y >= high;
        if (next == stable) { consecutive = 0; stableAt = pts; return {}; }
        if (!consecutive++) candidateAt = pts;
        if (consecutive < 2) return {};
        const Crossing crossing{stableAt, candidateAt};
        stable = next; stableAt = pts; consecutive = 0;
        return crossing;
    }
};

/* Проверка центра по маленькой сетке вокруг исходной области. */
bool centered(const QImage& dark, const QImage& bright, const QRectF& roi) {
    if (dark.isNull() || bright.isNull()) return false;
    constexpr int Radius = 5;
    const auto c = roi.center();
    double sx = 0, sy = 0, weight = 0;
    for (int y = -Radius; y <= Radius; ++y) for (int x = -Radius; x <= Radius; ++x) {
        const int px = int(c.x() + roi.width() * x * 0.14), py = int(c.y() + roi.height() * y * 0.14);
        if (px < 0 || py < 0 || px >= dark.width() || py >= dark.height()) continue;
        const int diff = luma(bright, px, py) - luma(dark, px, py);
        if (diff < MinContrast) continue;
        sx += x * diff; sy += y * diff; weight += diff;
    }
    return weight >= 6 * MinContrast && std::abs(sx) <= 1.8 * weight && std::abs(sy) <= 1.8 * weight;
}

Time quantile(std::vector<Time> v, size_t index) {
    std::nth_element(v.begin(), v.begin() + index, v.end());
    return v[index];
}
}

struct Measure::Impl {
    explicit Impl(quint32 seed) : rng(seed) {}
    std::minstd_rand rng;
    Phase phase = Phase::Idle;
    Pattern colors;
    Report stats;
    QSize frameSize, gridSize;
    QRectF firstResponse;
    std::array<QRectF, 2> regions;
    std::array<int, 2> low{}, high{};
    std::array<Levels, 2> levels;
    std::array<Sensor, 2> sensors;
    std::array<Crossing, 2> edge;
    std::array<QImage, 2> stableImages; // По одному опорному CPU-кадру на уровень, пиксели не копируются.
    std::array<Grid, 4> grid;
    Grid instant;
    Time screenPeriod = 0, phaseAt = 0, deadline = 0, lastSample = 0, lastPts = -1, lastFrame = 0;
    Time sourceBudget = 0, captureAge = 0;
    std::vector<Time> latency, periods;
    bool recovery = false;

    void fail(Failure code) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera latency test phase=%s failed=%s accepted=%d skipped=%d",
            phaseName(phase), failureName(code), stats.accepted, stats.skipped);
        phase = Phase::Failed; stats.state = State::Retry; stats.failure = code;
        colors = {};
        stableImages = {}; grid = {}; instant = {};
    }

    Time hold() const { return std::max(6 * stats.period, MaximumUs + 60 * Ms); }
    Time settleHold() const { return MaximumUs * 2 + std::max(120 * Ms, 6 * stats.period); }

    void phaseTo(Phase next, Time now, Time duration) {
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "camera latency test %s -> %s duration_us=%lld", phaseName(phase), phaseName(next), (long long)duration);
        phase = next; phaseAt = now; deadline = now + duration; lastSample = 0;
    }

    void start(QSize size, Time cameraPeriod, Time refresh, Time now) {
        colors = {}; stats = {}; frameSize = size; firstResponse = {};
        stats.period = std::clamp<Time>(cameraPeriod, 1000, 1000000); screenPeriod = refresh;
        latency.clear(); periods.clear(); levels = {}; sensors = {}; edge = {}; regions = {}; stableImages = {};
        lastPts = -1; lastFrame = now; sourceBudget = MaximumUs; captureAge = 0; recovery = false;
        gridSize = size.scaled(QSize(192, 144), Qt::KeepAspectRatio).expandedTo(QSize(8, 8));
        if (size.isEmpty()) { fail(Failure::Geometry); return; }
        for (auto& sample : grid) sample.reset(gridSize);
        instant.reset(gridSize);
        stats.state = State::Finding;
        phaseTo(Phase::LeftBase, now, hold());
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency test start camera=%dx%d camera_period_us=%lld screen_period_us=%lld",
            size.width(), size.height(), (long long)stats.period, (long long)screenPeriod);
    }
    void stop() { phase = Phase::Idle; stableImages = {}; grid = {}; instant = {}; stats = {}; colors = {}; }

    void sampleGeometry(const QImage& image, Time now) {
        const bool flash = phase == Phase::LeftFlash || phase == Phase::RightFlash;
        const bool trackFirst = flash && firstResponse.isEmpty() && now - phaseAt >= captureAge;
        if (lastSample && now - lastSample < 20 * Ms) return;
        const bool plateau = deadline - now <= std::max(6 * stats.period, 180 * Ms);
        if (!plateau && !trackFirst) return;
        lastSample = now;
        if (trackFirst) {
            instant.reset(gridSize); instant.add(image);
            firstResponse = locate(grid[0], instant, frameSize);
        }
        if (plateau) grid[unsigned(colors.leftLight) + 2 * unsigned(colors.rightLight)].add(image);
    }
    QRectF marker(unsigned shade) {
        // Живое превью может показать ещё одну вспышку. Подтверждаем область, которая засветилась первой.
        if (grid[shade].count < 3) return {};
        const auto hint = firstResponse.adjusted(-firstResponse.width() * .25, -firstResponse.height() * .25,
            firstResponse.width() * .25, firstResponse.height() * .25);
        auto result = locate(grid[0], grid[shade], frameSize, hint);
        if (result.isEmpty() && !hint.isEmpty()) result = locate(grid[0], grid[shade], frameSize);
        firstResponse = {};
        return result;
    }
    bool installThreshold(unsigned i, double dark, double bright) {
        if (bright - dark < MinContrast) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera latency contrast insufficient marker=%u dark=%.1f bright=%.1f min_delta=%d",
                i, dark, bright, MinContrast);
            return false;
        }
        low[i] = qRound(dark + .35 * (bright - dark)); high[i] = qRound(dark + .65 * (bright - dark));
        return true;
    }
    bool calibrateSignals() {
        for (unsigned i = 0; i < grid.size(); ++i) if (grid[i].count < 3) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera latency insufficient calibration frames pattern=%u count=%d", i, grid[i].count);
            return false;
        }
        for (unsigned i = 0; i < regions.size(); ++i) {
            const unsigned mask = 1U << i, other = 3U ^ mask;
            const auto black = grid[0].signal(frameSize, regions[i]), blackOther = grid[other].signal(frameSize, regions[i]);
            const auto white = grid[mask].signal(frameSize, regions[i]), whiteOther = grid[3].signal(frameSize, regions[i]);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency marker=%u contrast relative to surround dark=%d/%d bright=%d/%d",
                i, black, blackOther, white, whiteOther);
            if (!installThreshold(i, std::max(black, blackOther), std::min(white, whiteOther))) return false;
        }
        return true;
    }
    bool refreshSignals() {
        if (!levels[0].count || !levels[1].count) return false;
        for (unsigned i = 0; i < regions.size(); ++i) if (!installThreshold(i, levels[0].get(i), levels[1].get(i))) return false;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera latency refreshed thresholds source=%d-%d feedback=%d-%d", low[0], high[0], low[1], high[1]);
        return true;
    }

    void beginEdge(Phase next, bool bright, Time now) {
        colors.leftLight = bright; edge = {};
        const auto allowance = stats.period * 3 + captureAge;
        phaseTo(next, now, std::clamp(sourceBudget + allowance, MaximumUs + 250 * Ms, 3 * MaximumUs));
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "camera latency switch phase=%s light=%d attempt=%d", phaseName(next), bright, stats.attempts);
    }
    void complete() {
        phase = Phase::Done; stats.state = State::Finished;
        if (latency.size() == Transitions) stats.p95 = quantile(latency, (95 * latency.size() + 99) / 100 - 1);
        stableImages = {};
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency done accepted=%d skipped=%d median_us=%lld p95_us=%lld period_us=%lld",
            stats.accepted, stats.skipped, (long long)stats.median, (long long)stats.p95, (long long)stats.period);
    }
    void again(Time now) {
        if (stats.attempts >= Transitions) { complete(); return; }
        // Небольшой jitter после фактического подтверждения, без фиксированной выдержки на каждом переходе.
        const Time maxJitter = std::max(stats.period, screenPeriod);
        phaseTo(Phase::Gap, now, std::uniform_int_distribution<Time>(0, maxJitter)(rng));
    }
    void skip(const char* reason, Time now) {
        ++stats.attempts; ++stats.skipped;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera latency transition dropped attempt=%d reason=%s limit_us=%lld",
            stats.attempts, reason, (long long)MaximumUs);
        if (stats.attempts >= Transitions) { complete(); return; }
        recovery = true;
        // Не менять следующий фронт, пока предыдущий цвет не дошёл до обеих областей.
        phaseTo(Phase::Gap, now, MaximumUs + std::max(3 * stats.period, captureAge));
    }
    void accept(const QImage& image, const std::array<int, 2>& gray, Time now) {
        const Time delay = edge[1].first - edge[0].first;
        if (delay <= 0 || delay > MaximumUs || edge[0].before < 0 || edge[1].before < 0) {
            if (phase == Phase::Edge) skip("wrong order, bounds or over limit", now); else fail(Failure::NoFeedback);
            return;
        }
        if (phase == Phase::Rise || phase == Phase::Fall) {
            sourceBudget = phase == Phase::Rise ? now - phaseAt : std::max(sourceBudget, now - phaseAt);
            if (phase == Phase::Rise) { beginEdge(Phase::Fall, false, now); return; }
            stats.state = State::Measuring; levels = {};
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency calibrated delay_us=%lld command_to_feedback_us=%lld",
                (long long)delay, (long long)sourceBudget);
            again(now); return;
        }
        ++stats.attempts; ++stats.accepted;
        stats.latest = delay; latency.push_back(delay);
        const auto mid = latency.size() / 2;
        stats.median = quantile(latency, mid);
        if (!(latency.size() % 2)) stats.median = (stats.median + quantile(latency, mid - 1)) / 2;
        stats.lower = std::max<Time>(0, edge[1].before - edge[0].first);
        stats.upper = edge[1].first - edge[0].before;
        const unsigned level = colors.leftLight;
        levels[level].add(gray); stableImages[level] = image;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera latency accepted %d/%d delay_us=%lld range=%lld..%lld",
            stats.accepted, stats.attempts, (long long)delay, (long long)stats.lower, (long long)stats.upper);
        if (stats.accepted % RecheckEvery == 0) {
            if (!centered(stableImages[0], stableImages[1], regions[0]) || !centered(stableImages[0], stableImages[1], regions[1])) {
                fail(Failure::Moving); return;
            }
            if (!refreshSignals()) { fail(Failure::Contrast); return; }
            levels = {};
        }
        again(now);
    }

    void frame(const QImage& image, Time pts, Time now) {
        if (phase == Phase::Idle || phase == Phase::Done || phase == Phase::Failed) return;
        if (image.size() != frameSize) { fail(Failure::Geometry); return; }
        if (pts < 0 || pts <= lastPts) return;
        if (lastPts >= 0) {
            periods.push_back(pts - lastPts);
            if (periods.size() >= 9) {
                stats.period = std::clamp<Time>(quantile(periods, periods.size() / 2), 1000, 1000000); periods.clear();
            }
        }
        captureAge = std::clamp(now - pts, Time(0), MaximumUs);
        lastPts = pts; lastFrame = now;
        if (phase <= Phase::BothLight) { sampleGeometry(image, now); return; }

        const std::array<int, 2> gray{markerSignal(image, regions[0]), markerSignal(image, regions[1])};
        // Один кадр уже может запустить воспроизведение отклика. Два нужны только для подтверждения измеренного фронта.
        colors.rightLight = colors.rightLight ? gray[0] > low[0] : gray[0] >= high[0];
        for (unsigned i = 0; i < 2; ++i) {
            const auto changed = sensors[i].update(gray[i], low[i], high[i], pts);
            if (phase != Phase::Gap && phase != Phase::Settle && changed.first >= phaseAt
                && sensors[i].stable == colors.leftLight && edge[i].first < 0) {
                edge[i] = changed;
                if (!i) deadline = std::max(deadline, now + MaximumUs + 2 * stats.period);
            }
        }
        if (phase == Phase::Gap || phase == Phase::Settle) return;
        if (edge[0].first >= 0 && edge[1].first >= 0) { accept(image, gray, now); return; }
        const bool tooLate = edge[0].first >= 0 && pts - edge[0].first > MaximumUs + stats.period;
        if (tooLate) {
            if (phase == Phase::Edge) skip("camera feedback beyond 800 ms", now); else fail(Failure::NoFeedback);
        }
    }

    void tick(Time now) {
        if (phase == Phase::Idle || phase == Phase::Done || phase == Phase::Failed) return;
        if (now - lastFrame > NoFramesUs) { fail(Failure::NoFrames); return; }
        if (now < deadline) return;
        switch (phase) {
        case Phase::LeftBase:
            colors.leftLight = true; phaseTo(Phase::LeftFlash, now, hold()); break;
        case Phase::LeftFlash:
            regions[0] = marker(1);
            if (regions[0].isEmpty()) { fail(Failure::LeftNotFound); break; }
            colors.leftLight = false; phaseTo(Phase::RightBase, now, hold()); break;
        case Phase::RightBase:
            colors.rightLight = true; phaseTo(Phase::RightFlash, now, hold()); break;
        case Phase::RightFlash:
            regions[1] = marker(2);
            if (regions[1].isEmpty()) { fail(Failure::RightNotFound); break; }
            if (regions[0].intersects(regions[1]) || std::abs(regions[0].center().y() - regions[1].center().y()) > frameSize.height() * .18) {
                fail(Failure::Geometry); break;
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency marker regions source=%.0f,%.0f %.0fx%.0f feedback=%.0f,%.0f %.0fx%.0f",
                regions[0].x(), regions[0].y(), regions[0].width(), regions[0].height(),
                regions[1].x(), regions[1].y(), regions[1].width(), regions[1].height());
            stats.state = State::Calibrating;
            colors.leftLight = true; phaseTo(Phase::BothLight, now, hold()); break;
        case Phase::BothLight:
            if (!calibrateSignals()) { fail(Failure::Contrast); break; }
            grid = {}; instant = {}; colors.leftLight = colors.rightLight = false; colors.driveFeedback = true;
            phaseTo(Phase::Settle, now, settleHold()); break;
        case Phase::Settle:
            if (sensors[0].stable || sensors[1].stable) fail(Failure::NoFeedback); else beginEdge(Phase::Rise, true, now);
            break;
        case Phase::Rise:
        case Phase::Fall:
            fail(Failure::NoFeedback); break;
        case Phase::Edge:
            skip("optical transition timed out", now); break;
        case Phase::Gap:
            if (recovery) {
                if (sensors[0].stable != colors.leftLight || sensors[1].stable != colors.leftLight) { fail(Failure::NoFeedback); break; }
                recovery = false;
            }
            beginEdge(Phase::Edge, !colors.leftLight, now); break;
        default: break;
        }
    }
};

Measure::Measure(quint32 seed) : d(std::make_unique<Impl>(seed)) {}
Measure::~Measure() = default;
void Measure::start(QSize size, Time period, Time refresh, Time now) { d->start(size, period, refresh, now); }
void Measure::stop() { d->stop(); }
void Measure::tick(Time now) { d->tick(now); }
void Measure::frame(const QImage& image, Time pts, Time now) { d->frame(image, pts, now); }
Pattern Measure::pattern() const { return d->colors; }
Report Measure::report() const { return d->stats; }
}
