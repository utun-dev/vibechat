#include "music_analysis.h"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace Music {
static float unit(float x) { return std::clamp(x, 0.f, 1.f); }

// Секции Баттерворта для 48 кГц. Числитель gain * (1 ± 2z⁻¹ + z⁻²).
double Percussion::Biquad::apply(double x, double gain, double sign, double a1, double a2) {
    const double v = gain * x, y = v + z1;
    z1 = 2 * sign * v - a1 * y + z2;
    z2 = v - a2 * y;
    return y;
}

// Плавное сравнение мощностей. В точке равенства оценка 0,5, ниже и выше неё нет скачка.
static float above(float value, float reference) {
    const float x = value / (value + reference + 1e-12f);
    const float a = x * x, b = (1 - x) * (1 - x);
    return a * a / (a * a + b * b);
}

void Percussion::integrate(DrumFrame& frame, int row, float onset, float shape, float power, float baseline) {
    // Кривая реагирует и на слабые, и на повторные атаки внутри уже открытого события.
    constexpr float release[] = {.90f, .86f, .80f};
    const float probability = std::max(onset, previous[row] * release[row]);
    frame.probability[row] = previous[row] = probability;
    sum.probabilities[row] = std::max(sum.probabilities[row], probability);

    // Порог нужен только для отметки начала. Первые 15 мс уточняют атаку, затем проверяем хвост.
    constexpr int length[] = {18, 16, 9}; // 90, 80 и 45 мс.
    constexpr int attackFrames = 3;
    auto& v = voices[row];
    if (v.event.start < 0) {
        if (onset < .35f) return;
        v.event.start = frame.index;
        v.event.atUs = frame.atUs;
        v.baseline = baseline;
    }
    const int age = int(frame.index - v.event.start) + 1;
    const float excess = std::max(0.f, power - v.baseline);
    v.energy += excess;
    if (age <= attackFrames) {
        v.peak = std::max(v.peak, excess);
        v.attack = std::max(v.attack, onset);
        v.event.probability = v.attack;
    } else {
        // Проверяем спектр и спад мощности. Отсутствие хвоста и устойчивый тон дают меньше подтверждений.
        const int n = age - attackFrames;
        const float expected = v.peak * std::exp2(-3.f * n / (length[row] - attackFrames));
        const float fit = 2 * std::sqrt(excess * expected) / (excess + expected + 1e-12f);
        v.tail += shape * fit;
        const float weight = .35f * n / (length[row] - attackFrames);
        v.event.probability = std::lerp(v.attack, v.tail / n, weight);
    }
    // Сила в шкале −60…0 дБ по пику атаки и средней мощности всей огибающей.
    const float level = .5f * (v.peak + v.energy / age);
    v.event.strength = unit(1 + std::log10(level + 1e-12f) / 6);
    v.event.final = age == length[row];
    frame.events[row] = v.event;
    if (v.event.final) v = {};
}

DrumFrame Percussion::classify(Levels p, float firstHigh, int64_t atUs) {
    DrumFrame frame;
    frame.index = step++;
    frame.atUs = atUs;
    const float prior = std::accumulate(background.begin(), background.end(), 0.f);
    const float total = std::accumulate(p.begin(), p.end(), 0.f);
    const float floor = 1e-8f + .001f * std::max(prior, total);
    const auto [low, body, mid, high] = p;
    const auto rise = [&](int band, float noise, float ratio) {
        const float gain = p[band] / (background[band] + noise * floor);
        return above(std::max(0.f, gain - 1), ratio - 1);
    };
    // После тишины у Opus встречается тихое предэхо за один блок до атаки.
    const float audible = above(total, 1e-5f);

    // Два варианта бочки — глубокий бас и короткий удар с более высоким началом.
    const float deep = above(low, .2f * total) * above(low, .7f * std::max(body, mid));
    const float punch = above(body, .45f * total) * above(low, .04f * body) * above(.4f * body, mid) * above(.004f * body, high);
    const float kick = std::max(deep * rise(0, 4, 4.5f), punch * rise(1, 4, 5));
    integrate(frame, 0, kick * audible, std::max(deep, punch), low + .5f * body, background[0] + .5f * background[1]);

    // Отношение выходов двух секций ФВЧ выделяет область над срезом даже у хэта поверх бочки.
    const float crisp = unit((.32f * high - firstHigh) / (.06f * high + 1e-12f)) * above(high, .045f * mid);
    const float b = body / (background[1] + 4 * floor);
    const float m = mid / (background[2] + 2 * floor);
    const float h = high / (background[3] + .25f * floor);
    const float snap = above(mid, .43f * total) * std::max(above(.08f * mid, high), above(b, .75f));
    const float noise = above(body, .08f * total) * above(mid, .035f * total) * above(high, .003f * total) *
                        above(mid, .14f * high) * std::max(1 - crisp, above(high, .15f * body));
    const float ring = previous[1]; // Хвост до текущего окна, независимо от порога регистрации события.
    const float snare = std::max(snap * rise(2, 2, 4.5f), noise * above(b, .75f) * rise(2, 2, 1.55f) * rise(3, .25f, 2.6f));
    integrate(frame, 1, snare * audible, std::max(snap, noise), mid + .25f * body, background[2] + .25f * background[1]);

    // В хвосте снейра требуем более выраженный верх. Совместный фронт остаётся возможным.
    const float bright = above(h, 2.2f * m) * above(high, .045f * mid) * above(background[3], .0001f * prior) *
                         std::max(above(.85f, b), above(1.55f, m));
    const float metallic = above(high, .0018f * total) * std::max(crisp, bright);
    const float hat = metallic * rise(3, .25f, 3.2f) * std::lerp(1.f, crisp * above(high, mid), ring);
    integrate(frame, 2, hat * audible, std::max(crisp, above(high, .25f * mid)), high, background[3]);
    for (size_t j = 0; j < p.size(); ++j) background[j] += .062f * (p[j] - background[j]);
    return frame;
}

DrumFrame Percussion::feed(const float* stereo, int64_t atUs) {
    Levels narrow{};
    Levels p{};
    float full = 0, firstHigh = 0;
    for (int i = 0; i < Chunk * 2; ++i) {
        const float x = stereo[i];
        auto& f = filter[i % 2];
        // Разности сглаженных сигналов на 145, 1100, 5200 Гц. Два канала независимо.
        f[0] += .0188f * (x - f[0]);
        f[1] += .1341f * (x - f[1]);
        f[2] += .4937f * (x - f[2]);
        float bands[] = {f[0], f[1] - f[0], f[2] - f[1], x - f[2]};
        for (int j = 0; j < 4; ++j) p[j] += bands[j] * bands[j];
        // 0–155, 155–580, 650–4250 и >7000 Гц. Для разметки ударов достаточно текущих 5 мс.
        auto& q = bandpass[i % 2];
        const double low = q[0].apply(x, .000101456464, 1, -1.97130831, .971714134);
        const double body = q[1].apply(x, .000744277308, 1, -1.93885555, .943191562);
        const double mid = q[3].apply(x, .04125354, 1, -1.37892886, .57227359);
        const double high = q[5].apply(x, .28641029, -1, -.70256717, .15409279);
        firstHigh += float(high * high);
        const double v[] = {low, q[2].apply(body, 1, -1, -1.97948603, .980012299),
                            q[4].apply(mid, 1, -1, -1.88959687, .89814016), q[6].apply(high, 1, -1, -.93396739, .53420921)};
        for (int j = 0; j < 4; ++j) narrow[j] += float(v[j] * v[j]);
        full += x * x;
    }
    full /= Chunk * 2;
    sum.power += full / Steps;
    Levels rise{};
    for (int j = 0; j < 4; ++j) {
        narrow[j] /= Chunk * 2;
        p[j] /= Chunk * 2;
        sum.bands[j] += p[j] / Steps;
        float floor = .006f * full + 1e-10f;
        rise[j] = unit((p[j] - 1.65f * average[j]) / (p[j] + floor));
        average[j] += .094f * (p[j] - average[j]);
    }
    if (cooldown > 0) --cooldown;
    const auto drums = classify(narrow, firstHigh / (Chunk * 2), atUs);
    if (full < 1e-7f) return drums;
    const float bright = .4f * rise[2] + .6f * rise[3];
    const float kick = .7f * rise[0] + .3f * rise[1];
    const float score = std::max(kick, bright);
    sum.bassAttack = std::max(sum.bassAttack, kick);
    if (cooldown || score < .42f) return drums;
    cooldown = 10;
    sum.attack = std::max(sum.attack, score);
    return drums;
}

Features Percussion::take() {
    auto result = sum;
    sum = {};
    return result;
}

void Tracker::add(Beat beat) {
    const double t = beat.seconds;
    if (!recent.empty() && t - recent.back().seconds < .105) return;
    recent.push_back(beat);
    if (recent.size() > 30) recent.pop_front();
    if (state.period && t - state.last > 3.5 && recent.size() >= 7) {
        // Менять темп только по целой серии устойчивых интервалов. Шумовые метки в яме не сбивают прогноз.
        double step = (t - recent[recent.size() - 7].seconds) / 6;
        bool consistent = step >= .30 && step <= .86;
        for (size_t j = recent.size() - 6; j < recent.size(); ++j)
            consistent &= std::abs(recent[j].seconds - recent[j-1].seconds - step) < .055;
        if (consistent && std::abs(step - state.period) > .035 && std::abs(step - state.period * 2) > .05) {
            state = {}; votes = {}; matched.clear();
            recent.erase(recent.begin(), recent.end() - 7);
        }
    }
    if (!state.period) {
        if (recent.size() < 5) return;
        // Выбор согласованной цепочки с пропусками, включая синкопы и ложные атаки.
        double best = 0;
        for (size_t k = 0; k + 1 < recent.size(); ++k) {
            for (size_t j = k + 1; j < recent.size(); ++j) {
                double d = recent[j].seconds - recent[k].seconds;
                if (d > .86) break;
                if (d < .30) continue;
                double score = 0;
                for (auto e : recent) {
                    const double err = std::remainder(e.seconds - recent[k].seconds, d);
                    if (std::abs(err) < .063) score += 1 - std::abs(err) * 5;
                }
                if (score > best) {
                    best = score;
                    state.period = d; state.zero = recent[k].seconds;
                }
            }
        }
        if (best < std::max(3.9, recent.size() * .42)) { state = {}; return; }
        auto history = std::move(recent);
        recent.clear();
        for (auto e : history) add(e);
        return;
    }
    int tick = int(std::round((t - state.zero) / state.period));
    const double err = t - (state.zero + tick * state.period);
    if (std::abs(err) > std::min(.075, .2 * state.period) || (!matched.empty() && tick <= matched.back().tick)) return;
    state.last = t;
    matched.push_back({tick, t});
    if (matched.size() > 96) matched.pop_front();
    if (beat.down) {
        const int phase = (tick % 4 + 4) % 4;
        if (votes[phase] < 12) ++votes[phase];
        for (int i = 0; i < 4; ++i) if (i != phase && votes[i]) --votes[i];
        if (votes[phase] >= 2 && (state.bar < 0 || votes[phase] > votes[state.bar] + 2)) state.bar = phase;
    }
    if (matched.size() < 4) return;
    // Линейная регрессия по согласованным целым номерам долей. Оси сдвинуты к последнему событию.
    double x = 0, y = 0, xx = 0, xy = 0;
    for (auto p : matched) {
        double n = p.tick - tick, dt = p.time - t;
        x += n; y += dt; xx += n * n; xy += n * dt;
    }
    const double count = matched.size();
    double slope = (count * xy - x * y) / (count * xx - x * x);
    const double phase = t + (y - slope * x) / count;
    state.period = std::clamp(slope, .30, .86);
    state.zero = phase - tick * state.period;
}

Motion Dynamics::update(const Features& mix, const Levels* stems, double period) {
    // Отношения мощностей сохраняются при изменении усиления. Абсолютный порог только для пауз.
    power += .095f * (mix.power - power);
    drums += .095f * ((stems ? (*stems)[0] : 0.f) - drums);
    density += .035f * (mix.attack - density);
    bass += .045f * (mix.bassAttack - bass);
    const float share = stems ? unit(std::sqrt(drums / (power + 1e-10f)) * 1.85f) : unit(11 * density);
    const float hits = unit(10 * density);
    const float movement = unit(5 * bass);
    const float tempo = period > 0 ? unit(float(60 / period - 70) / 100) : .35f;
    const float activity = .58f * share + .23f * hits + .19f * movement;
    pulse += .095f * (activity - pulse);
    pace += .05f * (tempo - pace);
    const auto previous = current.phase;
    // Отдельно замечаем общий спад всех партий хотя бы на 12 дБ, удерживаемый более секунды.
    recentPower = std::max(recentPower * .998f, power);
    fading = power < .063f * recentPower && quiet < 20 ? fading + 1 : 0;
    quiet = mix.power < 1e-7f ? quiet + 1 : 0;
    // Быстрые изменения ведёт ритм. Нейросеть добавляет оценку характера всей смеси.
    current.arousal = mix.arousal;
    const float rhythm = 100 * pulse * (.77f + .23f * pace);
    const float combined = mix.arousal > 0 ? .7f * rhythm + .3f * (mix.arousal - 1) * 12.5f : rhythm;
    const float drive = quiet > 12 ? 0.f : combined;
    current.drive += .085f * (drive - current.drive);
    reference = std::max(reference * .9992f, pulse);
    if (quiet > 20) {
        current.phase = Phase::Quiet;
        strong = weak = recovery = 0; reference = recentPower = 0;
    } else if (fading >= 55 && pulse < .35f) {
        current.phase = Phase::Fading;
        strong = weak = recovery = 0;
    } else if (current.phase == Phase::Break || current.phase == Phase::Dip) {
        if (pulse > std::max(.39f, reference * .68f) && share > .48f) ++recovery;
        else recovery = 0;
        if (recovery >= 6) {
            current.phase = Phase::Return;
            recovery = 75; weak = strong = 0;
        } else if (++weak >= std::max(100, int(period * 200))) current.phase = Phase::Dip;
    } else {
        if (current.phase == Phase::Return && --recovery <= 0) current.phase = Phase::Playing;
        if ((current.phase == Phase::Quiet || current.phase == Phase::Fading) && !quiet) current.phase = Phase::Playing;
        if (pulse > .48f) strong = std::min(200, strong + 1);
        if (strong >= 90 && pulse < reference * .55f && share < .35f) ++weak;
        else weak = 0;
        if (weak >= 13) { current.phase = Phase::Break; recovery = 0; }
    }
    current.changed = current.phase != previous;
    return current;
}

Resampler::Resampler() {
    constexpr double pi = std::numbers::pi;
    for (int k = 0; k < 147; ++k) {
        auto& coeff = kernel[k];
        for (int i = 0; i < Taps; ++i) {
            const double x = i - Taps / 2 + 1 - k / 147.;
            coeff[i] = float((x == 0 ? .9 : std::sin(.9 * pi * x) / (pi * x)) * (.5 + .5 * std::cos(2 * pi * x / Taps)));
        }
        float sum = std::accumulate(coeff.begin(), coeff.end(), 0.f);
        for (auto& c : coeff) c /= sum;
    }
}

void Resampler::push(const float* stereo, float* left, float* right, float* mono) {
    std::copy_n(stereo, 1920, pcm.begin() + Taps * 2);
    for (int i = 0; i < 882; ++i) {
        const float* p = pcm.data() + 2 * (i * 160 / 147);
        const auto& coeff = kernel[i * 160 % 147];
        float a = 0, b = 0;
        for (float c : coeff) { a += *p++ * c; b += *p++ * c; }
        left[i] = a; right[i] = b;
        if (i % 2) mono[i / 2] = .25f * (left[i-1] + right[i-1] + a + b);
    }
    std::copy_n(pcm.data() + 1920, Taps * 2, pcm.data());
}
}

namespace Music {
Processor::Processor(Models& models) : models(models) { models.reset(); }

bool Processor::feed(const float* stereo, Features features, Result& result, bool catchUp) {
    constexpr int frames = 26460, advance = 6174;
    float mono[441];
    const int offset = 19404 + count * 882;
    resampler.push(stereo, window.data() + offset, window.data() + frames + offset, mono);
    if (models.hasBeat()) {
        for (auto beat : models.beats(mono)) tracker.add(beat);
    } else if (features.attack > .53f) tracker.add({(index + count) * .02, false});
    features.arousal = models.arousal(stereo, catchUp);
    pending[count++] = features;
    if (count < 8) return false;

    if (!catchUp) {
        result.index = index;
        result.grid = tracker.grid();
        result.beatNet = models.hasBeat();
        Stems stems;
        result.stems = models.separate(window.data(), stems);
        result.loading = models.loading();
        for (size_t j = 0; j < result.columns.size(); ++j) {
            result.columns[j].power = result.stems ? stems[j] : pending[j].bands;
            result.columns[j].motion = dynamics.update(pending[j], result.stems ? &stems[j] : nullptr, result.grid.period);
        }
    }
    for (int c : {0, frames}) std::move(window.begin() + c + advance, window.begin() + c + frames, window.begin() + c);
    count = 1; pending[0] = pending[7]; index += 7;
    return !catchUp;
}
}
