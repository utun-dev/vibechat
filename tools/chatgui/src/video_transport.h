/* Профили движения плеера. Время в миллисекундах, скорость в долях 1×.
 * Между событиями ввода вычисляем позицию по прошедшему времени, независимо от частоты развёртки. */
#pragma once

#include <algorithm>
#include <cmath>

// Возврат к ползунку после отпускания джога. Последние 60 мс ускорение линейно спадает до нуля.
struct VideoTempoReturn {
    static constexpr double Duration = 600., Tail = 60.;
    float start = 0, target = 0; // Скорость при отпускании и заданный темп.
    bool operator==(const VideoTempoReturn&) const = default;

    double slope() const { return (double(start) - target) / (Duration - Tail / 2); }

    // Мгновенная скорость через elapsed мс после отпускания.
    double speed(double elapsed) const {
        const double left = std::max(0., Duration - elapsed);
        return target + slope() * (left < Tail ? left * left / (2 * Tail) : left - Tail / 2);
    }

    // Первообразная веса скорости по оставшемуся времени.
    static double area(double elapsed) {
        const double left = std::max(0., Duration - elapsed);
        return left < Tail ? left * left * left / (6 * Tail) : left * (left - Tail) / 2 + Tail * Tail / 6;
    }

    // Путь по исходнику в мс за dt, включая смену направления и выход на постоянную скорость.
    double distance(double elapsed, double dt) const {
        return target * dt + slope() * (area(elapsed) - area(elapsed + dt));
    }

    // Один шаг на выходной PCM-кадр независимо от числа каналов. Вернуть время следующего блока.
    double steps(float* out, unsigned count, unsigned rate, double elapsed, float scale) const {
        const double dt = 1000. / rate;
        for (unsigned i = 0; i < count; ++i) out[i] = float(scale * distance(elapsed + i * dt, dt) / dt);
        return elapsed + count * dt;
    }
};

struct VideoWheelMotion {
    static constexpr double TimelineStep = 300.; // Мс на одно деление основной шкалы.
    static constexpr double TimelineDuration = 150.; // Время до новой цели от последнего события.
    bool timeline = false; // На основной шкале скорость постоянна, на ленте джога есть разгон и торможение.
    static constexpr double Step = 200.; // Смещение на одно деление колеса.
    static constexpr double Accel = Step / (150. * 150.); // Два участка по 150 мс для одиночного щелчка.
    double target = 0, baseRate = 0; // Цель в момент щелчка и темп, с которым она движется дальше.
    double direction = 1, peak = 0; // Знак начального ускорения и модуль пиковой скорости.
    double start = 0, velocity = 0; // Позиция и направленная скорость при смене цели.
    double accelerationEnd = 0, brakeStart = 0, duration = 0; // Границы фаз разгона, хода с ограничением и торможения.

    // Колесо над основной шкалой. Начинаем в текущей точке, добавляем шаги к прежней цели.
    void planTimeline(double position, double goal) {
        timeline = true;
        baseRate = 0;
        start = position;
        target = goal;
        duration = TimelineDuration;
        velocity = (goal - position) / duration;
    }

    // По ходу воспроизведения колесо добавляет смещение к движущейся позиции ползунка.
    // На паузе или при прокрутке против хода сначала доезжаем до неподвижной цели.
    void plan(double position, double speed, double goal, double sliderRate = 0) {
        timeline = false;
        start = position;
        target = goal;
        const double delta = goal - position;
        baseRate = delta * sliderRate > 0 ? sliderRate : 0.;
        speed -= baseRate;
        direction = delta >= speed * std::abs(speed) / (2 * Accel) ? 1 : -1;
        velocity = speed * direction;
        const double energy = std::max(0., Accel * delta * direction + velocity * velocity / 2);
        const double limit = 16. - direction * baseRate;
        peak = std::min(limit, std::sqrt(energy));
        accelerationEnd = std::max(0., (peak - velocity) / Accel);
        const double cruise = std::max(0., energy - limit * limit) / (limit * Accel);
        brakeStart = accelerationEnd + cruise;
        duration = brakeStart + peak / Accel;
    }

    // Точка отсчёта для следующего щелчка с учётом уже прошедшего времени.
    double targetAt(double ms) const { return target + baseRate * ms; }

    // За пределами профиля микшер и прогноз продолжают ход на скорости ползунка.
    double sample(double ms, double& speed) const {
        if (ms >= duration) { speed = baseRate; return targetAt(ms); }
        if (timeline) { speed = velocity; return start + velocity * ms; }
        if (ms < accelerationEnd) {
            speed = baseRate + direction * (velocity + Accel * ms);
            return start + ms * (baseRate + direction * (velocity + Accel * ms / 2));
        }
        const double braking = duration - std::max(ms, brakeStart);
        const double extra = direction * Accel * braking;
        speed = baseRate + extra;
        return targetAt(ms) - extra * (braking / 2 + std::max(0., brakeStart - ms));
    }
};

struct VideoPlaybackRamp {
    static constexpr double AlignRate = .1; // Ниже 0,1× оставляем дробную позицию после обычного торможения.
    static constexpr double Duration = 300.; // Время полного перехода между паузой и выбранным темпом.
    double start = 0, factor = 0; // Медиапозиция и доля заданной скорости в момент команды.
    bool play = false; // true — разгон, false — остановка.
    double stop = -1; // PTS оригинала в мс. Без доступной цели используем обычную линейную смену скорости.

    double durationMs() const { return Duration * std::abs(double(play) - factor); } // При развороте отрезок короче.

    // Позиция и доля заданной скорости спустя ms. rate — темп воспроизведения со знаком.
    double sample(double ms, double rate, double& position) const {
        const double duration = durationMs();
        if (!play && stop >= 0) {
            if (ms >= duration) { position = stop; return 0.; }
            // Остаток пути пропорционален остатку времени в степени p. Производная в начале
            // равна текущей скорости, в конце равна нулю. При p=2 торможение равномерное.
            const double p = rate * factor * duration / (stop - start);
            const double left = 1. - ms / duration;
            const double speed = std::pow(left, p - 1.);
            position = stop - (stop - start) * left * speed;
            return factor * speed;
        }
        const double t = std::min(ms, duration);
        const double current = std::clamp(factor + (play ? t : -t) / Duration, 0., 1.);
        position = start + rate * t * (factor + current) / 2;
        return current;
    }
};

// Снимок траектории для выдачи кадра, упреждения декодера и начала блока PCM.
// Время, координаты и интервал от точки публикации в мс. scale учитывает запас видео.
struct VideoPlaybackClock {
    enum Kind { Linear, Drag, Return, Wheel, Ramp } kind = Linear;
    double position = 0, rate = 0; // У Ramp rate — выбранный темп, фактор вычисляется по кривой.
    double elapsed = 0, scale = 1; // Время от начала перехода и доля темпа.
    VideoTempoReturn coast{};
    VideoWheelMotion wheel{};
    VideoPlaybackRamp ramp{};

    struct Point { double ms, speed; }; // Положение и мгновенная производная.
    // Координата и скорость через dt мс после публикации, включая завершение перехода.
    Point at(double dt) const {
        const double t = elapsed + dt;
        switch (kind) {
        case Return: return {position + scale * coast.distance(elapsed, dt), scale * coast.speed(t)};
        case Wheel: {
            double speed;
            const auto ms = wheel.sample(elapsed + dt * scale, speed);
            return {ms, speed * scale};
        }
        case Ramp: {
            double ms;
            const auto factor = ramp.sample(t, rate, ms);
            if (ramp.play) ms += rate * std::max(0., t - ramp.durationMs());
            return {ms, rate * factor};
        }
        default: return {position + dt * rate, rate};
        }
    }

    // Знак указывает направление пополнения после возможного разворота.
    double ahead(double horizon) const {
        const auto p = at(horizon);
        const auto distance = p.ms - at(0).ms;
        return p.speed && distance * p.speed <= 0 ? p.speed * horizon : distance;
    }
};
