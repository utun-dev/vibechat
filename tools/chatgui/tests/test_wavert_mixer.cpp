#include "../transport/wavert_clock.h"
#include "../transport/wavert_mixer.h"
#include "../transport/wavert_render_window.h"
#include "../src/stream_mix_reserve.h"
#include <cassert>
#ifdef _WIN32
#include "../transport/win_default_audio_events.h"

static void defaultEndpointEvents() {
    auto* events = new WinDefaultAudioEvents;
    events->OnDefaultDeviceChanged(eRender, eCommunications, L"headset");
    events->OnDefaultDeviceChanged(eCapture, eMultimedia, L"mic");
    assert(!events->generation(false) && !events->generation(true));
    events->OnDefaultDeviceChanged(eCapture, eConsole, L"mic");
    assert(!events->generation(false) && events->generation(true) == 1);
    events->OnDefaultDeviceChanged(eRender, eConsole, nullptr);
    assert(events->generation(false) == 1 && events->generation(true) == 1);
    events->Release();
}
#endif

static void mix() {
    WaveRtMixer mixer;
    const float first[] = {0.75f, -0.75f, 0.25f, -0.25f, 0.5f, 0.5f};
    const float second[] = {0.75f, -0.75f, 0.75f, -0.75f};
    const float third[] = {-0.75f, 0.75f, 0.5f, -0.5f};
    int16_t output[6]{};
    mixer.clear(3);
    mixer.add(first, 3);
    mixer.add(second, 2);
    mixer.add(third, 2);
    assert(mixer.pcm16(output, 3) == 2);
    assert(output[0] == 24576 && output[1] == -24576); // Промежуточный перегруз не портит сумму.
    assert(output[2] == 32767 && output[3] == -32768);
    assert(output[4] == 16384 && output[5] == 16384); // Короткий источник не задерживает другие.
    mixer.clear(3);
    mixer.add(first, 1, 2);
    assert(mixer.pcm16(output, 3) == 0);
    assert(output[0] == 0 && output[1] == 0 && output[2] == 0 && output[3] == 0);
    assert(output[4] == 24576 && output[5] == -24576);
}

static void clockFit() {
    for (unsigned frames : {16u, 48u}) {
        for (double drift : {-0.00008, 0.00008}) {
            WaveRtClock clock;
            clock.reset(frames);
            const double actual = frames * 1000000.0 / 48000 * (1 + drift);
            const int64_t start = 1000000000;
            for (int64_t n = 0; n < 180000; ++n) {
                if (n % 100 == 98 || n % 103 == 102) continue;
                const int64_t now = start + std::llround(n * actual) + (n % 3 - 1) * 5;
                assert(clock.event(now) == n);
                if (n > 128) {
                    assert(clock.ready());
                    assert(std::abs(clock.at(n + 1) - (start + (n + 1) * actual)) <= 10);
                }
            }
        }
    }
}

static void captureWindow() {
    constexpr unsigned frames = 48, fifo = 32;
    for (unsigned base : {0u, frames}) {
        const auto dma = WaveRtCaptureWindow::cursor(base + 17, frames, fifo);
        const WaveRtCaptureWindow window(dma, frames);
        assert(window.half() == base / frames); // На Realtek сырая позиция указала бы половину, которую уже перезаписывает DMA.
        assert(window.canRead());
        assert(window.stillSafe(WaveRtCaptureWindow::cursor(base + 19, frames, fifo), 50));
        assert(!window.stillSafe(dma - 1, 50));
        assert(!window.stillSafe(dma, 1000)); // За время вытеснения позиция могла пройти кольцо целиком.
    }
    const WaveRtCaptureWindow late(WaveRtCaptureWindow::cursor(11, frames, fifo), frames);
    assert(!late.canRead());
    const WaveRtCaptureWindow nearBoundary(39, frames);
    assert(nearBoundary.canRead());
    assert(nearBoundary.stillSafe(40, 20));
    assert(!nearBoundary.stillSafe(41, 40));
    assert(!nearBoundary.stillSafe(48, 200));
}

static auto renderPosition(WaveRtRenderWindow& window, unsigned play, unsigned transfer, int64_t at) {
    using Window = WaveRtRenderWindow;
    const Window::Sample sample{at, play, transfer, true};
    return window.observe({sample, sample, sample}, Window::requestedRing, 32, at - 60, at + 10);
}

static void renderWindow() {
    using Window = WaveRtRenderWindow;
    Window w;
    constexpr unsigned ring = Window::requestedRing, fifo = 32;
    constexpr unsigned p = ring - 60;
    assert(renderPosition(w, p, p, 100000) == Window::Position::Valid);
    assert(w.safe() == p + fifo + Window::guard);
    w.committed(w.goal(ring));
    assert(w.end() - w.play() == fifo + Window::guard + Window::minimum);
    assert(renderPosition(w, 13, 13 + fifo, 101500) == Window::Position::Valid);
    assert(w.play() == ring + 13 && w.reserve(101500) == Window::lowReserve - 1);
    w.tune(101500, false);
    assert(w.target() == Window::minimum); // Недобор на входе не увеличивает задержку DMA.
    w.tune(101500, true);
    assert(w.target() > Window::minimum);
    w.committed(w.goal(ring));
    assert(renderPosition(w, 13 + 240, 13 + 240 + fifo, 106500) == Window::Position::Valid);
    assert(w.end() < w.safe() && w.start() == w.safe());
    const auto zero = w.clearRange(ring);
    assert(zero.first >= w.safe() && zero.first >= w.end());
    assert(zero.end <= w.play() + ring - Window::zeroGuard);
    w.tune(106500, true);
    assert(w.target() == Window::minimum + Window::quantum);
    w.committed(w.goal(ring));
    assert(renderPosition(w, 20, 52, 106700) == Window::Position::Invalid);
    assert(renderPosition(w, 20, 52, 140000) == Window::Position::Ambiguous);
    const unsigned before = w.target();
    assert(renderPosition(w, 253, 285, 300105500) == Window::Position::Ambiguous);
    assert(renderPosition(w, 301, 333, 300106500) == Window::Position::Reanchored);
    w.committed(w.goal(ring));
    w.tune(300106500, false);
    assert(w.target() == before - Window::quantum);
}

static void renderZerosAfterWrap() {
    using Window = WaveRtRenderWindow;
    Window w;
    constexpr unsigned ring = Window::requestedRing, fifo = 32, q = Window::quantum;
    std::array<int, ring> dma{};
    const std::array<unsigned, 4> probes{0, 27, 55, 74};
    uint64_t clearCursor = ring;
    for (unsigned tick = 0; tick < 96; ++tick) {
        const bool signal = tick < probes[1] || (tick >= probes[2] && tick < probes[3]);
        const unsigned read = tick * q;
        assert(renderPosition(w, read % ring, (read + fifo) % ring, 100000 + tick * 1000) == Window::Position::Valid);
        const auto old = dma;
        const auto zero = w.clearRange(ring);
        assert(zero.first == clearCursor);
        if (tick != 6) { // Пропущенная очистка сама не продвигает курсор.
            if (tick == 7) assert(zero.end - zero.first == 2 * q);
            for (auto i = zero.first; i < zero.end; ++i) dma[i % ring] = 0;
            w.cleared(zero.end);
            clearCursor = zero.end;
        }
        for (auto i = read + ring - Window::zeroGuard; i < read + ring; ++i) assert(dma[i % ring] == old[i % ring]);
        for (auto next = w.start(); next + q <= w.goal(ring); next += q) {
            for (auto i = next; i < next + q; ++i) dma[i % ring] = signal;
            w.committed(next + q);
        }
        for (auto i = w.end(); i < clearCursor; ++i) assert(!dma[i % ring]);
        if (tick >= probes[1] + 4 && tick < probes[2])
            for (unsigned i = 0; i < q; ++i) assert(!dma[(read + i) % ring]); // Нет повтора первого сигнала на обороте.
    }
}

static void renderCleanupOvertaken() {
    using Window = WaveRtRenderWindow;
    Window w;
    constexpr unsigned ring = Window::requestedRing, read = 1479;
    assert(renderPosition(w, 0, 32, 100000) == Window::Position::Valid);
    w.committed(332);
    assert(renderPosition(w, read, read + 32, 130813) == Window::Position::Valid);
    const auto pending = w.clearRange(ring);
    assert(pending.first == ring + 23 && pending.first == w.safe());
    assert(w.start() - w.end() == 1227 && pending.end == read + ring - Window::zeroGuard);
    w.cleared(pending.end);
    w.committed(w.start() + Window::quantum);
    const unsigned before = w.target();
    const unsigned afterPause = read + 42 * 48;
    const auto observe = [&](unsigned p, int64_t at) { return renderPosition(w, p % ring, (p + 32) % ring, at); };
    assert(observe(afterPause, 172813) == Window::Position::Ambiguous);
    assert(observe(afterPause, 173813) == Window::Position::Ambiguous); // Совпали три неподвижных снимка.
    assert(observe(afterPause + 48, 174813) == Window::Position::Reanchored);
    assert(w.play() == afterPause + 48 && w.safe() == w.play() + 80 && w.target() == before);
    assert(w.clearRange(ring).first == w.safe() && w.timeAt(w.play()) == 174813);
}

static void checkBeforeDmaWrite() {
    using Window = WaveRtRenderWindow;
    constexpr unsigned ring = Window::requestedRing, fifo = 32, play = ring - 5;
    constexpr int64_t at = 100000;
    Window w;
    assert(renderPosition(w, play, play, at) == Window::Position::Valid);
    const auto first = w.safe();
    assert(w.writeDeadline(first, play, play, ring, fifo, at, at) == at + 1000);
    // Пока готовился микс, DMA перешёл через ноль. Защита позволяет закончить этот квант.
    assert(w.writeDeadline(first, 4, 4, ring, fifo, at + 190, at + 200) > at + 800);
    assert(!w.writeDeadline(first, 4, 4 + 128, ring, fifo, at + 190, at + 200));
    assert(!w.writeDeadline(first, 4, 4, ring, fifo, at + 190, at + Window::accessBudgetUs));
    assert(!w.writeDeadline(first, 4, 4, ring, fifo, at + 190, at + 32000));
    assert(!w.end()); // Отказ не подтверждает PCM и не продвигает курсор записи.
}

static void primeClearedDma() {
    using Window = WaveRtRenderWindow;
    for (unsigned ready : {0u, 24u, 48u, 96u}) {
        Window w(Window::maximum);
        assert(renderPosition(w, 60, 60, 100000) == Window::Position::Valid);
        w.prime(Window::requestedRing, ready);
        assert(w.end() == w.goal(Window::requestedRing) - std::max(48u, ready));
        assert(renderPosition(w, 156, 156, 102000) == Window::Position::Valid);
        assert(w.start() == w.end()); // Первое пробуждение запоздало на тик, имеющийся PCM целиком помещается в кольцо.
    }
}

static void renderCursorBatch() {
    using Window = WaveRtRenderWindow;
    constexpr unsigned ring = Window::requestedRing;
    Window w;
    // Первый снимок ошибочен. Два остальных согласуются через конец кольца с учётом времени.
    const Window::Samples wrap{{{100000, 500, 532, true}, {100021, ring - 1, 31, true}, {100063, 1, 33, true}}};
    assert(w.observe(wrap, ring, 32, 99990, 100080) == Window::Position::Valid);
    assert(w.play() == ring - 1 && w.safe() == ring + 1 + 32 + Window::guard);
    assert(w.timeAt(ring + 1) == 100063);
    const Window::Samples bad{{{101000, 40, 72, true}, {101021, 48, 32, true}, {101042, 72, 104, true}}};
    assert(w.observe(bad, ring, 32, 100980, 101060) == Window::Position::Invalid);
    assert(w.observe(bad, ring, 32, 100980, 101480) == Window::Position::Late);
    assert(w.play() == ring - 1); // После отклонённого замера границы DMA не меняются.

    Window clock;
    for (unsigned tick = 0; tick < 160; ++tick) {
        const unsigned read = tick * Window::quantum, noise = tick % 3;
        assert(renderPosition(clock, read % ring, (read + 32) % ring, 200000 + tick * 1000 + noise * 20) == Window::Position::Valid);
    }
    assert(std::abs(clock.timeAt(160 * Window::quantum) - 360020) <= 5);
}

static void renderPcmDeadline() {
    using Window = WaveRtRenderWindow;
    constexpr unsigned q = Window::quantum;
    Window w(6 * q);
    assert(renderPosition(w, 0, 32, 100000) == Window::Position::Valid);
    w.committed(w.goal(Window::requestedRing));
    assert(renderPosition(w, 2 * q, 2 * q + 32, 102000) == Window::Position::Valid);
    assert(w.reserve(102000) == 4 * q);
    assert(!w.canWait(w.end(), q, 102000));
    w.committed(w.end() + q);
    const auto second = w.end();
    assert(w.canWait(second, 0, 102000));
    assert(renderPosition(w, 3 * q, 3 * q + 32, 103000) == Window::Position::Valid);
    assert(!w.canWait(second, q, 103000)); // Второй квант появился с запасом и займёт исходное место.
    assert(renderPosition(w, 6 * q, 6 * q + 32, 106000) == Window::Position::Valid);
    assert(!w.canWait(second, 0, 106000)); // Дальше ждать нельзя даже без PCM.

    w.committed(w.safe() + Window::lowReserve);
    const auto before = w.target();
    w.tune(106000, true);
    assert(w.target() == before); // Ровно 0,5 мс достаточно.
    assert(w.reserve(106021) == Window::lowReserve - 1);
    w.tune(106021, false);
    assert(w.target() == before);
    w.tune(106021, true);
    assert(w.target() == before + q);
    // Вручную поднимаем и опускаем нижнюю границу, сохраняя добавку автоматики.
    w.setMinimum(Window::minimum + 2*q);
    assert(w.target() == before + 3*q);
    w.setMinimum(Window::minimum);
    assert(w.target() == before + q);
}

static void mixedReserve() {
    using namespace stream_mix_reserve;
    assert(pcmFrames(180, 240, 3000) == 8496);
    assert(pcmFrames(180, 240, 0) == 8640);
    assert(pcmFrames(0, 240, 3000) == 240);
    assert(!canResume(0, 8640, 180000, 180000, false));
    assert(!canResume(8640, 8640, 4000, 180000, false));
    assert(canResume(8640, 8640, 180000, 180000, false));
    assert(canResume(1, 8640, 20, 180000, true));

    Edge edge;
    int16_t source[2 * Edge::ramp]{};
    float out[2 * Edge::ramp]{};
    edge.add(out, source, Edge::ramp, Edge::ramp, 1.0f);
    edge.add(out, source, 0, Edge::ramp, 1.0f);
    for (const auto sample : out) assert(sample == 0.0f);
    std::fill_n(source, 2 * Edge::ramp, 100);
    edge.add(out, source, Edge::ramp, Edge::ramp, 0.01f);
    assert(out[0] == 0 && out[2 * Edge::ramp - 1] == 1.0f);
    std::fill_n(out, 2 * Edge::ramp, 0.0f);
    edge.add(out, source, 0, Edge::ramp, 0.01f);
    assert(out[0] == 1.0f && out[2 * Edge::ramp - 1] == 0.0f);
}

static void timerCapture() {
    WaveRtCapturePeriod period;
    WaveRtCaptureDrain drain;
    const unsigned ring = 1920;
    assert(drain.observe(1910, ring, 1000) && !drain.available());
    assert(!period.changed(48));
    assert(drain.observe(38, ring, 2000) && drain.available()==48);
    auto tail = drain.next(256);
    assert(tail.first==1910 && tail.count==10 && drain.commit(tail.count,40,2040));
    assert(drain.next(256).first==0 && drain.commit(38,42,2080));
    // 10 + 38 кадров при переходе через ноль не должны дважды переобучать AEC.
    assert(!period.changed(48) && !period.changed(48));
    assert(drain.observe(1478,ring,32000) && drain.available()==1440);
    for (unsigned read=0; read<1440;) {
        const auto part = drain.next(256);
        assert(part.first==38+read && part.count && part.count<=256);
        assert(!period.changed(48));
        assert(drain.commit(part.count,1480,32040)); read += part.count;
    }
    assert(period.changed(96) && !period.changed(96));
    assert(!drain.available() && !drain.observe(1478,ring,72000)); // Не пропустить незаметный оборот.
    drain = {};
    assert(drain.observe(0,ring,1) && drain.observe(0,ring,1001) && !drain.observe(0,ring,4001));
    drain = {};
    assert(drain.observe(100,ring,1) && !drain.observe(98,ring,1001));
    assert(drain.observe(148,ring,1001) && !drain.commit(48,100,41001));
}

int main() {
    timerCapture();
#ifdef _WIN32
    defaultEndpointEvents();
#endif
    mix();
    clockFit();
    captureWindow();
    renderWindow();
    renderZerosAfterWrap();
    renderCleanupOvertaken();
    checkBeforeDmaWrite();
    primeClearedDma();
    renderCursorBatch();
    renderPcmDeadline();
    mixedReserve();
}
