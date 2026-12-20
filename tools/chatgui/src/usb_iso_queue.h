/* Ограниченная очередь заранее выделенных слотов между одним USB-потоком и одним декодером. */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#ifdef _WIN32
#include "platform_compat.h"
#include "debug_config.h"
#include <system_error>
#else
#include <semaphore>
#endif

namespace UsbCamera {
#ifdef _WIN32
// В MinGW std::counting_semaphore может будить через mutex. USB-поток не должен его ждать.
template<std::size_t Max>
class IsoWake {
public:
    IsoWake() : handle(CreateSemaphoreW(nullptr, 0, LONG(Max), nullptr)) {
        if (!handle) throw std::system_error(int(GetLastError()), std::system_category(), "USB decode semaphore");
    }

    ~IsoWake() {
        if (!CloseHandle(handle)) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB decode semaphore close error=%lu", (unsigned long)GetLastError());
    }

    void acquire() { check(WaitForSingleObject(handle, INFINITE) == WAIT_OBJECT_0, "wait"); }

    void release() { check(ReleaseSemaphore(handle, 1, nullptr) != 0, "release"); }

private:
    static void check(bool success, const char* operation) {
        if (success) return;
        // HANDLE остаётся валидным до join, предел счётчика равен глубине очереди плюс сигнал закрытия.
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB decode semaphore %s error=%lu", operation, (unsigned long)GetLastError());
        std::terminate();
    }
    HANDLE handle;
};
#endif

template<class Batch, std::size_t Depth>
class IsoQueue {
public:
    template<class Init>
    explicit IsoQueue(Init init) { for (auto& batch : batches) init(batch); }

    // Производитель получает слот без ожидания. Успешный reserve всегда завершается publish.
    Batch* reserve(unsigned& depth) {
        const auto w = write.load(std::memory_order_relaxed);
        depth = unsigned(w - read.load(std::memory_order_acquire));
        return depth == Depth ? nullptr : &batches[w % Depth];
    }

    void publish() {
        write.store(write.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        available.release();
    }

    // Декодер удерживает слот до release, после close не читает накопившиеся данные.
    const Batch* wait() {
        available.acquire();
        if (closed.load(std::memory_order_acquire)) return nullptr;
        (void)write.load(std::memory_order_acquire); // Публикация содержимого слота, в том числе с нативным семафором.
        return &batches[read.load(std::memory_order_relaxed) % Depth];
    }

    void release() { read.store(read.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

    // Вызывается после последнего publish, в том числе если USB-поток не удалось запустить.
    void close() {
        if (!closed.exchange(true, std::memory_order_acq_rel)) available.release();
    }

private:
    static_assert(Depth && !(Depth & (Depth - 1))); // Индексация сохраняется при переполнении счётчиков.
    std::array<Batch, Depth> batches{};
    std::atomic<std::size_t> write{0}, read{0};
    std::atomic<bool> closed{false};
#ifdef _WIN32
    IsoWake<Depth + 1> available;
#else
    std::counting_semaphore<Depth + 1> available{0};
#endif
};
}
