/* Ограниченный канал capture worker -> publisher. Родитель создаёт mapping и передаёт имя через Configure.
 * Один видеопоток пишет готовые access units, один читает. Захват не ждёт освобождения места или GUI.
 * Один mapping обслуживает одну конфигурацию источника. Закрытие одной стороны не инвалидирует отображение другой. */
#pragma once
#include "video_capture_buffer.h"
#include "live_video_encoder.h"
#include "../../../src/stream/stream_media.h"
#include <atomic>
#include <new>
#ifndef Q_OS_WIN
#include <cerrno>
#include <semaphore.h>
#endif

class UsbPublishLink {
public:
    enum State : unsigned { Opening, Hardware, Fallback };
    struct Rate {
        int bitrate; // Целевой битрейт всех полос вместе, бит/с.
        unsigned request; // Номер команды издателя. Выход несёт номер фактически применённой команды.
    };
    struct Counts {
        unsigned captured, converted, encoded; // Полный JPEG, готовый NV12 и комплект закодированных полос.
        unsigned usbErrors, dropped; // Повреждённые UVC-кадры и прочие события потери данных.
    };
    static_assert(std::atomic<Rate>::is_always_lock_free);
    static constexpr unsigned Capacity = 4 * STREAM_MEDIA_STRIPES_MAX; // Четыре полных кадра даже в режиме четырёх полос.
    struct Unit {
        LiveEncodedFrame frame; // PTS от начала трансляции, флаг KEY и сжатые данные.
        unsigned index = 0; // Номер полосы сверху вниз. Ноль для целого кадра.
        bool fullKey = false; // Все полосы этого кадра образуют точку восстановления потока.
        uint64_t captured = 0, ready = 0, submitted = 0, encoded = 0; // Монотонные мкс приёма UVC, готовности JPEG, подачи NV12 и выхода кодера.
        uint64_t enqueued = 0; // Монотонные мкс после копии в канал, до пробуждения издателя.
        unsigned depth = 0; // Число готовых единиц на момент take, включая эту.
        unsigned epoch = 0; // Меняется при повторном открытии энкодеров.
        unsigned keyRequest = 0; // Поколение восстановления, при котором кадр поступил в encoder.
        Rate rate{}; // Настройки энкодера на момент начала этого кадра.
    };
private:
    static constexpr unsigned Version = 5; // Формат общей памяти, один для worker и издателя.
    struct Slot {
        uint64_t pts, captured, ready, submitted, encoded, enqueued;
        uint32_t length, index, key, fullKey, keyRequest, epoch;
        Rate rate;
        uint8_t bytes[STREAM_MEDIA_MAX_FRAME];
    };
    struct Shared {
        uint32_t version;
        int fps, codec, width, height, bitrate, maxQp, rotation, level, references, vbvBits;
        LiveVideoProfile profile;
        bool manualKeyframes;
        bool adaptive;
        int64_t origin;
        char backend[64];
        std::atomic_uint state, write, read, requestKey, rejected, preview, dropped, usbErrors, notified;
        std::atomic_uint captured, converted, encoded;
        std::atomic<Rate> target;
        std::atomic_int qp;
#ifndef Q_OS_WIN
        sem_t ready;
#endif
        Slot entries[Capacity];
    };
    static_assert(std::atomic_uint::is_always_lock_free && std::atomic_int::is_always_lock_free);
    static_assert(sizeof(Shared) <= VideoCaptureProtocol::MaxFrameBytes);
    VideoCaptureBuffer buffer;
    Shared* data = nullptr;
#ifdef Q_OS_WIN
    HANDLE ready = nullptr;
#endif
    void notify() {
#ifdef Q_OS_WIN
        if (!SetEvent(ready)) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media wake error=%lu", GetLastError());
#else
        if (!data->notified.exchange(1) && sem_post(&data->ready)) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media wake error=%d", errno);
#endif
    }
public:
    ~UsbPublishLink() {
#ifdef Q_OS_WIN
        if (ready) CloseHandle(ready);
#endif
    }
    // Издатель создаёт канал с clock origin и начальными настройками encoder/preview. false при ошибке ОС.
    bool create(const LiveVideoConfig& c, int64_t origin, bool adaptive, bool preview) {
        if (!buffer.create(sizeof(Shared), QStringLiteral("usb-video"))) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB media mapping create: %s", qPrintable(buffer.errorString())); return false;
        }
        data = new (buffer.data()) Shared; // Заполняем только заголовок; байты слотов записываются перед publish.
        data->version = Version; data->fps = c.fps; data->codec = c.codec; data->width = c.width; data->height = c.height;
        data->rotation = c.rotation; data->level = c.level; data->references = c.references; data->vbvBits = c.vbvBits; data->profile = c.profile;
        data->manualKeyframes = c.manualKeyframes;
        data->bitrate = c.bitrate; data->maxQp = c.maxQp; data->adaptive = adaptive; data->origin = origin;
        qstrncpy(data->backend, c.backend.toLatin1().constData(), sizeof(data->backend));
        data->preview = preview; data->target.store({c.bitrate, 1}); data->rejected = 0; data->qp = c.maxQp;
        data->state = Opening; data->requestKey = 1;
        data->write = data->read = data->dropped = data->usbErrors = data->notified = 0;
        data->captured = data->converted = data->encoded = 0;
#ifdef Q_OS_WIN
        const auto event = buffer.name() + QStringLiteral("-ready");
        ready = CreateEventW(nullptr, FALSE, FALSE, reinterpret_cast<const wchar_t*>(event.utf16()));
        if (!ready) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB media event create error=%lu", GetLastError()); return false; }
#else
        if (sem_init(&data->ready, 1, 0)) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB media semaphore create error=%d", errno); return false; }
#endif
        return true;
    }
    QString name() const { return buffer.name(); }
    // Захват открывает канал по name() издателя. Пользоваться каналом можно после успешного attach.
    bool attach(const QString& name) {
        if (!buffer.attach(name, sizeof(Shared))) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media attach: %s", qPrintable(buffer.errorString())); return false;
        }
        data = reinterpret_cast<Shared*>(buffer.data());
        if (data->version != Version) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media mapping version=%u expected=%u", data->version, Version); return false; }
#ifdef Q_OS_WIN
        const auto event = name + QStringLiteral("-ready");
        ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, reinterpret_cast<const wchar_t*>(event.utf16()));
        if (!ready) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media event attach error=%lu", GetLastError()); return false; }
#endif
        return true;
    }
    // Снимок исходных настроек, последующие команды берутся из target(), qp() и preview().
    LiveVideoConfig config() const {
        LiveVideoConfig c;
        c.width = data->width; c.height = data->height; c.fps = data->fps; c.codec = data->codec;
        c.rotation = data->rotation; c.level = data->level; c.references = data->references; c.vbvBits = data->vbvBits; c.profile = data->profile;
        c.manualKeyframes = data->manualKeyframes; c.fastPixelPreparation = true;
        c.bitrate = data->bitrate; c.maxQp = data->maxQp;
        c.backend = QString::fromLatin1(data->backend, int(strnlen(data->backend, sizeof(data->backend))));
        return c;
    }
    int64_t origin() const { return data->origin; }
    bool adaptive() const { return data->adaptive; }
    State state() const { return State(data->state.load(std::memory_order_acquire)); }
    void setState(State value) { data->state.store(value, std::memory_order_release); notify(); }
    // Захват публикует готовность. false, если за время инициализации издатель выбрал fallback.
    bool activate() {
        unsigned expected = Opening;
        if (!data->state.compare_exchange_strong(expected, Hardware)) return false;
        notify(); return true;
    }
    // Смена поколения отменяет незавершённые данные и запрашивает полный KEY на следующем кадре.
    unsigned keyRequest() const { return data->requestKey.load(); }
    unsigned recover() { return ++data->requestKey; }
    Rate target() const { return data->target.load(); }
    // Единственный отправитель — видеопоток издателя. Повтор значения при откате тоже требует подтверждения.
    void setBitrate(int value) { data->target.store({value, target().request + 1}); }
    void rejectRate(unsigned request) { data->rejected = request; notify(); }
    bool rejected(unsigned request) const { return data->rejected.load() == request; }
    int qp() const { return data->qp.load(); }
    void setQp(int value) { data->qp = value; }
    bool preview() const { return data->preview.load(); }
    void setPreview(bool value) { data->preview = value; }
    // У каждой стадии собственный счётчик. Между чтениями может завершиться ещё один кадр.
    Counts counts() const {
        return {data->captured.load(), data->converted.load(), data->encoded.load(), data->usbErrors.load(), data->dropped.load()};
    }
    void drop(bool usb = false) { if (usb) ++data->usbErrors; else ++data->dropped; }
    void captured() { ++data->captured; }
    void converted() { ++data->converted; }
    void encoded() { ++data->encoded; }
    // Захват передаёт одну access unit. false при полном слоте или ошибке размера, ожидания свободного места нет.
    bool push(const Unit& unit) {
        const auto w = data->write.load(std::memory_order_relaxed);
        if (w - data->read.load(std::memory_order_acquire) >= std::size(data->entries)) return false;
        const auto size = unit.frame.data.size();
        if (size <= 0 || size > STREAM_MEDIA_MAX_FRAME) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB encoded unit invalid size=%lld", (long long)size); return false;
        }
        auto& slot = data->entries[w % std::size(data->entries)];
        slot.pts = unit.frame.pts; slot.key = unit.frame.key; slot.index = unit.index; slot.fullKey = unit.fullKey;
        slot.keyRequest = unit.keyRequest; slot.epoch = unit.epoch; slot.rate = unit.rate;
        slot.captured = unit.captured; slot.ready = unit.ready; slot.submitted = unit.submitted; slot.encoded = unit.encoded;
        slot.length = uint32_t(size); memcpy(slot.bytes, unit.frame.data.constData(), size);
        slot.enqueued = stream_latency_now();
        data->write.store(w + 1, std::memory_order_release); notify(); return true;
    }
    // Издатель забирает ближайшую единицу в свою память и освобождает слот. false при пустой очереди или ошибке.
    bool take(Unit& unit) {
        const auto r = data->read.load(std::memory_order_relaxed);
        const auto w = data->write.load(std::memory_order_acquire);
        if (r == w) return false;
        const auto& slot = data->entries[r % std::size(data->entries)];
        if (!slot.length || slot.length > STREAM_MEDIA_MAX_FRAME || slot.index >= STREAM_MEDIA_STRIPES_MAX) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB invalid encoded slot length=%u index=%u", slot.length, slot.index);
            data->read.store(r + 1, std::memory_order_release); recover(); return false;
        }
        unit.frame.data = QByteArray(reinterpret_cast<const char*>(slot.bytes), slot.length);
        unit.frame.pts = slot.pts; unit.frame.key = slot.key; unit.index = slot.index; unit.fullKey = slot.fullKey;
        unit.epoch = slot.epoch; unit.keyRequest = slot.keyRequest; unit.rate = slot.rate;
        unit.captured = slot.captured; unit.ready = slot.ready; unit.submitted = slot.submitted; unit.encoded = slot.encoded;
        unit.enqueued = slot.enqueued; unit.depth = w-r;
        data->read.store(r + 1, std::memory_order_release); return true;
    }
    // Издатель ждёт события готовности или 10 мс для обработки команд и остановки. Вызывать без внешнего mutex.
    void wait() {
#ifdef Q_OS_WIN
        if (WaitForSingleObject(ready, 10) == WAIT_FAILED) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media wake wait failed error=%lu", GetLastError());
            data->state.store(Fallback, std::memory_order_release);
        }
#else
        timespec end;
        clock_gettime(CLOCK_REALTIME, &end); end.tv_nsec += 10000000;
        if (end.tv_nsec >= 1000000000) { ++end.tv_sec; end.tv_nsec -= 1000000000; }
        int rc;
        do { rc = sem_timedwait(&data->ready, &end); } while (rc && errno == EINTR);
        if (!rc) data->notified = 0;
        else if (errno != ETIMEDOUT) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB media semaphore wait failed error=%d", errno);
            data->state.store(Fallback, std::memory_order_release);
        }
#endif
    }
};
