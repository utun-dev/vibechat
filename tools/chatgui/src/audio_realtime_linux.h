/* Настройки прямого захвата ALSA для клиента и аппаратного стенда. Вызывать до запуска микрофона. */
#pragma once
#include "debug_config.h"
#include "miniaudio.h"
#include <algorithm>
#include <cerrno>
#include <sched.h>
#include <sys/resource.h>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>

// Преобразует выбранный вход в локальный hw: PCM. MA_SUCCESS при успехе.
extern "C" ma_result audio_alsa_capture_id(ma_context* context, const ma_device_id* input, ma_device_id* id);

// Только для выбранного пользователем прямого входа hw:. Для минимальной задержки не ждать
// полного периода и не собирать фиксированный блок. За один проход забираем весь доступный PCM.
// На ALC274 при полной нагрузке шаг 16 дал возраст сэмпла 0,19 мс. Шаг 8 удвоил затраты CPU.
// Повторная проверка: test_audio_recovery --acoustic-latency <source> 3 io-dma 60 [шаг].
inline void configureAlsaCapture(ma_device_config& config) {
    config.periodSizeInFrames = 120;
    config.periodSizeInMilliseconds = 0;
    // 1920 кадров (40 мс при 48 кГц) страхуют паузу потока. Это ёмкость, не порог чтения.
    // Для минимальной задержки сохранить captureDrain и шаг 16 независимо от длины кольца.
    config.periods = 16;
    config.capture.shareMode = ma_share_mode_exclusive;
    config.alsa.captureFrameQuantum = 16; // Интервал проверки около 1/3 мс, размер порций переменный.
    config.alsa.captureDrain = MA_TRUE;
}

/* Настраивает только ожидающий worker до запуска PCM. D-Bus и логирование остаются на управляющем потоке. */
inline void requestAlsaRoundRobin(int tid, const char* role) {
    if (tid <= 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR unavailable: worker TID missing", role);
        return;
    }
    const auto service = QStringLiteral("org.freedesktop.RealtimeKit1");
    const auto path = QStringLiteral("/org/freedesktop/RealtimeKit1");
    const auto bus = QDBusConnection::systemBus();
    constexpr int timeoutMs = 250;
    auto message = QDBusMessage::createMethodCall(service, path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("GetAll"));
    message << service;
    const QDBusReply<QVariantMap> properties = bus.call(message, QDBus::Block, timeoutMs);
    if (!properties.isValid()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR unavailable tid=%d RTKit properties: %s", role, tid, qPrintable(properties.error().message()));
        return;
    }
    const auto limits = properties.value();
    const int priority = std::min(10, limits.value(QStringLiteral("MaxRealtimePriority")).toInt());
    const auto budgetUs = limits.value(QStringLiteral("RTTimeUSecMax")).toLongLong();
    if (priority <= 0 || budgetUs <= 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR unavailable tid=%d invalid RTKit limits priority=%d rttime_us=%lld", role, tid, priority, budgetUs);
        return;
    }

    // RTKit проверяет hard limit всего процесса. Сохраняем более строгие унаследованные значения.
    struct rlimit budget;
    if (getrlimit(RLIMIT_RTTIME, &budget) != 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR getrlimit(RTTIME) failed errno=%d", role, errno);
        return;
    }
    if (budget.rlim_max > static_cast<qulonglong>(budgetUs)) {
        budget.rlim_max = static_cast<rlim_t>(budgetUs);
        budget.rlim_cur = std::min(budget.rlim_cur, budget.rlim_max);
        if (setrlimit(RLIMIT_RTTIME, &budget) != 0) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR setrlimit(RTTIME) failed rttime_us=%lld errno=%d", role, budgetUs, errno);
            return;
        }
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "%s: process RTKit CPU limit soft_us=%llu hard_us=%llu", role, (unsigned long long)budget.rlim_cur, (unsigned long long)budget.rlim_max);
    }

    message = QDBusMessage::createMethodCall(service, path, service, QStringLiteral("MakeThreadRealtime"));
    message << qulonglong(tid) << uint(priority);
    const QDBusReply<void> reply = bus.call(message, QDBus::Block, timeoutMs);
    if (!reply.isValid()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA SCHED_RR unavailable tid=%d RTKit request: %s", role, tid, qPrintable(reply.error().message()));
        return;
    }

    const int policy = sched_getscheduler(tid);
    struct sched_param actual{};
    if (policy < 0 || sched_getparam(tid, &actual) != 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA RTKit policy check failed tid=%d errno=%d", role, tid, errno);
        return;
    }
    if ((policy & ~SCHED_RESET_ON_FORK) != SCHED_RR) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "%s: ALSA RTKit returned unexpected policy tid=%d policy=%#x priority=%d", role, tid, policy, actual.sched_priority);
        if (actual.sched_priority > 0) {
            const struct sched_param normal{};
            if (sched_setscheduler(tid, SCHED_OTHER | (policy & SCHED_RESET_ON_FORK), &normal) != 0)
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "%s: ALSA reset to SCHED_OTHER failed tid=%d errno=%d", role, tid, errno);
        }
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "%s: ALSA thread policy=SCHED_RR tid=%d priority=%d source=RTKit", role, tid, actual.sched_priority);
}
