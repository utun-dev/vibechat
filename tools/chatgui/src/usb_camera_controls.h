/* Настройки прямого USB-захвата. Объект живёт от захвата интерфейса VC до его освобождения.
 * activate восстанавливает профиль до запуска видео. restore отменяет только временный приоритет FPS.
 * request читает настройки или сохраняет правку диалога. Вызовы сериализованы владельцем камеры. */
#pragma once
#include "camera_controls.h"
#include "usb_camera_settings.h"
#include "usb_camera.h"
#include "debug_config.h"
#include <algorithm>
#include <functional>

namespace UsbCamera {
struct UvcSetting {
    uint8_t selector, bit, size; // Бит в bmControls не всегда совпадает с номером селектора.
    const char* label; // Название для перевода в диалоге.
    bool signedValue = false; // Brightness и Hue передаются как знаковые 16 бит.
};

class Controls {
    // Старший байт — UVC entity, младший — селектор. Доступны только объявленные моделью параметры.
    using Setting = UvcSetting;
    static constexpr Setting Mode{2, 1, 1, "Exposure mode"}, Priority{3, 2, 1, "AE priority"}, Exposure{4, 3, 4, "Exposure time"};
    static constexpr Setting Brightness{2, 0, 2, "Brightness", true};
    static constexpr Setting Camera[]{Mode, Exposure, {8, 17, 1, "Autofocus"}, {6, 5, 2, "Focus"}, {11, 9, 2, "Zoom"}};
    static constexpr Setting Processing[]{
        Brightness, {3, 1, 2, "Contrast"}, {4, 9, 2, "Gain"}, {6, 2, 2, "Hue", true},
        {7, 3, 2, "Saturation"}, {8, 4, 2, "Sharpness"}, {9, 5, 2, "Gamma"}, {1, 8, 2, "Backlight compensation"},
        {11, 12, 1, "Automatic white balance"}, {10, 6, 2, "White balance temperature"}
    };
    enum Request { Set = 1, Current = 0x81, Minimum, Maximum, Resolution, Info = 0x86 };
    uint8_t terminal = 0, processor = 0;
    uint32_t camera = 0, processing = 0;
    int32_t savedMode = 0, savedTime = 0, limit = 0;
    QString settingsPath; // Профиль открытого устройства. Пустой путь отключает сохранение.
    Settings values; // Последние подтверждённые настройки пользователя без временной коррекции FPS.
    bool changedMode = false, changedTime = false, changedPriority = false;
    CameraControls snapshot; // После записи числового значения обновляем только его. Смена режима требует нового опроса.

    bool read(uint8_t unit, const Setting& field, Request request, int32_t& value) const {
        value = 0;
        if (!transfer(unit, field.selector, request, request == Info ? 1 : field.size, value)) return false;
        if (field.signedValue && request != Info && request != Resolution) value = int16_t(value);
        return true;
    }
    bool write(uint8_t unit, const Setting& field, int32_t value) const {
        int32_t actual = 0;
        if (!transfer(unit, field.selector, Set, field.size, value) || !read(unit, field, Current, actual)) return false;
        if (actual == value) return true;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB control readback mismatch unit=%u selector=%u requested=%d actual=%d",
            unit, field.selector, value, actual);
        return false;
    }

    static quint32 controlId(uint8_t unit, const Setting& field) { return (quint32(unit) << 8) | field.selector; }

    const CameraControl* find(uint8_t unit, const Setting& field) const {
        for (const auto& c : snapshot) if (c.id == controlId(unit, field)) return &c;
        return nullptr;
    }

    // Запись яркости на RYS может сбросить экспозицию. Применяем обработку до режима и выдержки.
    void applySettings() {
        bool changed = false;
        auto apply = [&](uint8_t unit, const Setting& field) {
            const auto it = values.constFind(controlId(unit, field));
            if (it == values.cend()) return;
            const auto* c = find(unit, field);
            if (c && c->value == it.value()) {
                // После сброса RYS иногда сообщает Manual, сохраняя блокировку выдержки от автоматики.
                const auto* time = find(terminal, Exposure);
                if (!resetsExposure || c->id != controlId(terminal, Mode) || c->value != 1) return;
                if (!time || time->writable || !values.contains(time->id)) return;
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB manual exposure locked, reselecting mode before restoring saved time");
            }
            if (!c || !c->accepts(it.value()) || !write(unit, field, it.value())) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB saved control unavailable id=%u value=%d", it.key(), it.value());
                return;
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB restored %s id=%u previous=%d value=%d", field.label, c->id, c->value, it.value());
            changed = true;
            if (field.size == 1) { readAll(); changed = false; } // У режима меняются зависимые поля и их диапазоны.
        };
        for (const auto& field : Processing) apply(processor, field);
        if (changed) { readAll(); changed = false; }
        for (const auto& field : Camera) apply(terminal, field);
        if (changed) readAll();
    }

    // Автоматическая выдержка, фокус и баланс белого меняются сами и не являются настройками пользователя.
    void remember(quint32 edited) {
        const auto mode = controlId(terminal, Mode), time = controlId(terminal, Exposure);
        for (const auto& c : snapshot) {
            if (limit && (c.id == mode || c.id == time) && edited != time) continue;
            if (c.accepts(c.value) || (limit && edited == time && c.id == mode)) values.insert(c.id, c.value);
            else values.remove(c.id);
        }
    }

public:
    // Обмен UVC с указанием entity, селектора, запроса, числа байт и значения на входе/выходе.
    using Transfer = std::function<bool(uint8_t, uint8_t, uint8_t, uint8_t, int32_t&)>;
    Transfer transfer;
    bool resetsExposure = false; // RYS 15aa:1555 сбрасывает AE при запуске сенсора и после записи яркости.
    std::function<void(ExposureBackup)> backup; // Вызывается до SET_CUR и после успешного возврата настроек.

    // До PROBE/COMMIT опрос нужен профилю, приоритету FPS и восстановлению экспозиции RYS.
    void activate(uint8_t ct, uint32_t ctBits, uint8_t pu, uint32_t puBits, uint32_t interval, bool prioritize,
                  const QString& path = {}) {
        terminal = ct; camera = ctBits; processor = pu; processing = puBits;
        settingsPath = path;
        values = path.isEmpty() ? Settings{} : loadSettings(path);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB controls terminal=%u mask=%#x processing=%u mask=%#x fps_priority=%d source=%s count=%lld",
            ct, ctBits, pu, puBits, int(prioritize), values.isEmpty() ? "camera" : "profile", (long long)values.size());
        if (values.isEmpty() && !prioritize && !resetsExposure) {
            snapshot.clear();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB camera defaults retained, UVC control queries deferred until settings are requested");
            return;
        }
        readAll();
        if (!values.isEmpty()) applySettings();
        remember(0);
        if (prioritize) { prioritizeRate(interval); readAll(); }
        const auto* mode = find(terminal, Mode);
        const auto* time = find(terminal, Exposure);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB startup exposure mode=%d writable=%d exposure_us=%lld maximum_us=%lld",
            mode ? mode->value : 0, mode && mode->writable, time ? time->value * 100LL : 0, time ? time->maximum * 100LL : 0);
    }

    // Возвращает true, когда выдержку выбирает автоматика (Auto или Aperture priority).
    bool autoExposure() const {
        const auto* mode = find(terminal, Mode);
        return mode && (mode->value == 2 || mode->value == 8);
    }

    // Проверяем режим после запуска сенсора (id=0) или записи другого параметра. false при ошибке UVC.
    bool keepExposure(uint32_t id) const {
        const auto* setting = find(terminal, Mode);
        if (!setting) return true;
        const auto expected = setting->value;
        // На RYS сразу после SET_CUR яркости GET_CUR иногда ещё возвращает 8, хотя сенсор уже переходит в 1.
        if (resetsExposure && id == controlId(processor, Brightness) && expected == 8 && setting->accepts(expected)) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB reapplying automatic exposure after brightness change");
            return write(terminal, Mode, expected);
        }
        int32_t mode, actual;
        if (!read(terminal, Mode, Current, mode)) return false;
        if (mode != expected) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure reset after=%s id=%u mode=%d restoring=%d",
                id ? "control" : "sensor start", id, mode, expected);
            if ((!limit && !setting->accepts(expected)) || !write(terminal, Mode, expected)) return false;
        }
        if (expected != 1 && expected != 4) return true;
        const auto* time = find(terminal, Exposure);
        if (!time || !time->writable) return true;
        if (!read(terminal, Exposure, Current, actual)) return false;
        if (actual == time->value) return true;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure reset id=%u current_us=%lld restoring_us=%lld", id, actual * 100LL, time->value * 100LL);
        return write(terminal, Exposure, time->value);
    }

private:
    // interval в 100 нс. Без AE Priority ограничиваем выдержку с учётом аппаратного шага в 100 мкс.
    void prioritizeRate(uint32_t interval) {
        const auto ct = terminal;
        if (!terminal || !(camera & (1u << Mode.bit)) || !read(ct, Mode, Current, savedMode)) return;
        const bool automatic = savedMode == 2 || savedMode == 8;
        if (automatic && (camera & (1u << Priority.bit))) {
            int32_t priority;
            if (!read(ct, Priority, Current, priority)) return;
            if (priority) {
                if (backup) backup({savedMode});
                changedPriority = true;
                if (!write(ct, Priority, 0)) { restore(); return; }
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB exposure automatic, fixed frame rate priority=%d->0", priority);
            return;
        }
        if (!automatic && savedMode != 1 && savedMode != 4) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB unsupported exposure mode=%d", savedMode); return;
        }
        if (!(camera & (1u << Exposure.bit)) || !read(ct, Exposure, Current, savedTime)) return;
        int32_t minimum, maximum, step, modes;
        if (!read(ct, Exposure, Minimum, minimum) || !read(ct, Exposure, Maximum, maximum)
            || !read(ct, Exposure, Resolution, step)) return;
        const auto cap = std::min(int32_t(interval / 1000), maximum);
        if (minimum <= 0 || step <= 0 || cap < minimum || savedTime < minimum || savedTime > maximum) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure cannot meet frame period cap=%d min=%d max=%d step=%d current=%d",
                cap, minimum, maximum, step, savedTime);
            return;
        }
        if (automatic) {
            if (!read(ct, Mode, Resolution, modes) || !(modes & 1)) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB manual exposure unavailable mode=%d", savedMode); return;
            }
        }
        limit = minimum + (cap - minimum) / step * step;
        const auto fixedTime = std::min(savedTime, limit);
        if (automatic || fixedTime != savedTime) {
            if (backup) backup({savedMode, savedTime, fixedTime});
            changedMode = automatic;
            if (automatic && !write(ct, Mode, 1)) { restore(); return; }
            changedTime = true;
            if (!write(ct, Exposure, fixedTime)) { restore(); return; }
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB fixed frame rate mode=%d exposure_us=%lld->%lld limit_us=%lld",
            savedMode, savedTime * 100LL, fixedTime * 100LL, limit * 100LL);
    }

public:
    // В другом процессе после аварии. Проверяем дескриптор и текущее состояние до первой записи.
    bool recover(uint8_t ct, uint32_t bits, ExposureBackup saved) {
        const bool automatic = saved.mode == 2 || saved.mode == 8;
        const bool priority = !saved.time;
        const bool valid = priority ? automatic && !saved.fixed : saved.fixed > 0 && saved.time >= saved.fixed;
        int32_t mode = 0, current = 0;
        if (!ct || !valid || (!automatic && saved.mode != 1 && saved.mode != 4) || !(bits & (1u << Mode.bit))
            || !(bits & (1u << (priority ? Priority.bit : Exposure.bit))) || !read(ct, Mode, Current, mode)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure backup unavailable terminal=%u mask=%#x mode=%d", ct, bits, saved.mode);
            return false;
        }
        if (priority || !automatic) {
            if (!read(ct, priority ? Priority : Exposure, Current, current)) return false;
            if (current != saved.fixed || mode != saved.mode) {
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB recovery skipped, setting already changed mode=%d current=%d", mode, current);
                return true;
            }
        } else if (mode != 1) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB recovery skipped, camera no longer in manual mode=%d", mode);
            return true;
        }
        terminal = ct; savedMode = saved.mode; savedTime = saved.time;
        changedPriority = priority; changedMode = !priority && automatic; changedTime = !priority;
        return restore();
    }

    // До закрытия VC, в том числе при неполном запуске или неудачной записи. false сохраняет резерв у родителя.
    bool restore() {
        bool ok = true;
        int32_t actual;
        if (changedMode && read(terminal, Mode, Current, actual) && actual == savedMode) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB camera already returned to automatic exposure mode=%d", actual);
        } else {
            if (changedTime && (!read(terminal, Exposure, Current, actual) || actual != savedTime)
                && !write(terminal, Exposure, savedTime)) ok = false;
            if (changedMode && !write(terminal, Mode, savedMode)) ok = false;
        }
        if (changedPriority && !write(terminal, Priority, 1)) ok = false;
        if (!ok) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure restore incomplete mode=%d exposure=%d", savedMode, savedTime);
        else if (changedMode || changedPriority || changedTime) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB exposure restored mode=%d exposure=%d priority_changed=%d", savedMode, savedTime, int(changedPriority));
            if (backup) backup({});
        }
        changedMode = changedTime = changedPriority = false; limit = 0; snapshot.clear();
        return ok;
    }

    // Нулевой id читает список. Профиль записывается только после успешной правки через диалог.
    CameraControlResult request(uint32_t id, int32_t value) {
        QString error;
        bool refresh = true;
        if (id) {
            if (snapshot.isEmpty()) readAll();
            const auto unit = uint8_t(id >> 8);
            const auto* begin = unit == terminal ? std::begin(Camera) : std::begin(Processing);
            const auto* end = unit == terminal ? std::end(Camera) : std::end(Processing);
            const auto* field = std::find_if(begin, end, [id](const auto& f) { return f.selector == (id & 255); });
            auto item = std::find_if(snapshot.begin(), snapshot.end(), [id](const CameraControl& c) { return c.id == id; });
            if (item != snapshot.end() && item->value == value && item->accepts(value)) return {snapshot, {}};
            if (item == snapshot.end() || field == end || !item->accepts(value) || !write(unit, *field, value)) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB control rejected id=%u value=%d", id, value);
                error = QStringLiteral("This camera value is not available.");
            } else if (id != controlId(terminal, Mode) && id != controlId(terminal, Exposure) && !keepExposure(id)) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB exposure restore failed after control id=%u", id);
                error = QStringLiteral("This camera value is not available.");
            } else if (item->kind == CameraControlKind::Integer) {
                if (field->size == 4 && !changedMode && changedTime) {
                    changedTime = false;
                    if (backup) backup({});
                }
                item->value = value;
                refresh = false;
            }
        }
        if (refresh) readAll();
        if (id && error.isEmpty() && !settingsPath.isEmpty()) {
            remember(id);
            if (!saveSettings(settingsPath, values)) error = QStringLiteral("Could not save camera settings.");
        }
        return {snapshot, error};
    }

private:
    void readAll() {
        snapshot.clear();
        bool autoFocus = false, autoWhite = false, autoTime = false;
        auto inspect = [&](uint8_t unit, uint32_t bits, const Setting& field) {
            if (!unit || !(bits & (1u << field.bit))) return;
            CameraControl c;
            c.id = controlId(unit, field);
            c.label = QString::fromLatin1(field.label);
            int32_t info;
            if (!read(unit, field, Info, info) || !(info & 1) || !read(unit, field, Current, c.value)) return;
            c.writable = (info & 6) == 2;
            if (unit == terminal && field.selector == Mode.selector) {
                int32_t modes;
                if (!read(unit, field, Resolution, modes)) return;
                c.kind = CameraControlKind::Choice;
                const char* labels[] = {"Manual", "Automatic", "Shutter priority", "Automatic exposure (aperture priority)"};
                for (int i = 0; i < 4; ++i) if (modes & (1 << i)) c.choices.append({1 << i, QString::fromLatin1(labels[i])});
                if (c.choices.isEmpty()) return;
                autoTime = c.value == 2 || c.value == 8;
                if (limit) c.writable = false;
            } else if (field.size == 1) {
                c.kind = CameraControlKind::Toggle; c.maximum = 1;
                if (unit == terminal) autoFocus = c.value;
                else autoWhite = c.value;
            } else {
                if (!read(unit, field, Minimum, c.minimum) || !read(unit, field, Maximum, c.maximum)
                    || !read(unit, field, Resolution, c.step)) return;
                if (field.size == 4) {
                    if (autoTime) c.writable = false;
                    c.unit = CameraControlUnit::Exposure100us;
                    if (limit) c.maximum = std::min(c.maximum, limit);
                }
                if ((unit == terminal && field.selector == 6 && autoFocus)
                    || (unit == processor && field.selector == 10 && autoWhite)) c.writable = false;
                if (c.minimum > c.maximum || c.step <= 0) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB invalid control range id=%u min=%d max=%d step=%d", c.id, c.minimum, c.maximum, c.step);
                    return;
                }
            }
            snapshot.append(c);
        };
        for (const auto& field : Camera) inspect(terminal, camera, field);
        for (const auto& field : Processing) inspect(processor, processing, field);
    }
};
}
