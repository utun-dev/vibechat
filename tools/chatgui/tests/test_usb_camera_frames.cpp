#include "../src/usb_camera.h"
#include "../src/usb_amf_recovery.h"
#include "../src/usb_camera_modes.h"
#include "../src/usb_camera_controls.h"
#include "../src/usb_iso_queue.h"
#include "../src/usb_jpeg_queue.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <thread>
#include <jpeglib.h>
#include <QCoreApplication>
#include <QTemporaryDir>

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (0)

constexpr UsbCamera::Mode Mode{160, 96, 30};
using UsbCamera::FrameResult;

// Настоящие значения RYS, включая отрицательную яркость и режимы 1/8.
void cameraControls() {
    UsbCamera::Controls controls;
    int32_t mode = 8, time = 470, priority = 1, brightness = 65531;
    bool fail = false, resetExposure = false, timeLocked = false;
    unsigned transfers = 0, writes = 0;
    UsbCamera::ExposureBackup backup;
    controls.backup = [&](auto next) { backup = next; };
    controls.transfer = [&](uint8_t unit, uint8_t selector, uint8_t req, uint8_t size, int32_t& value) {
        ++transfers;
        const bool bright = unit == 2 && selector == 2;
        auto& current = bright ? brightness : selector == 2 ? mode : selector == 3 ? priority : time;
        CHECK(size == (req == 0x86 ? 1 : bright ? 2 : selector == 4 ? 4 : 1));
        if (req == 1) {
            ++writes;
            if (fail && selector == 4) { fail = false; return false; }
            current = bright ? uint16_t(value) : value;
            if (unit == 1 && selector == 2) timeLocked = false;
            if (bright && resetExposure) { mode = 8; time = 470; }
        } else if (req == 0x81) value = current;
        else if (req == 0x86) value = selector == 4 && timeLocked ? 15 : 3;
        else if (req == 0x82) value = bright ? 65472 : 3;
        else if (req == 0x83) value = bright ? 64 : 2047;
        else if (req == 0x84) value = bright ? 1 : selector == 2 ? 9 : 2;
        else CHECK(false);
        return true;
    };
    controls.activate(1, 0x0a, 2, 1, 166666, false);
    CHECK(!transfers);
    auto snapshot = controls.request(0, 0);
    CHECK(transfers && !writes && snapshot.controls.size() == 3 && snapshot.controls.front().writable);
    CHECK(snapshot.controls.back().value == -5 && snapshot.controls.back().minimum == -64);
    CHECK(controls.restore());
    transfers = 0;
    controls.activate(1, 0x0a, 2, 1, 166666, false);
    CHECK(!transfers);
    CHECK(controls.request(514, -9).error.isEmpty() && int16_t(brightness) == -9);
    controls.restore();
    controls.activate(1, 0x0e, 2, 1, 166666, true);
    CHECK(priority == 0 && mode == 8 && time == 470);
    CHECK(backup.mode == 8 && !backup.time);
    const auto automaticPriority = backup;
    controls.restore();
    CHECK(priority == 1 && writes == 3 && !backup.mode);
    priority = 0;
    UsbCamera::Controls recovery;
    recovery.transfer = controls.transfer;
    CHECK(recovery.recover(1, 0x0e, automaticPriority) && priority == 1);
    controls.activate(1, 0x0a, 2, 1, 166666, true);
    CHECK(mode == 1 && time == 165);
    CHECK(backup.mode == 8 && backup.time == 470 && backup.fixed == 165);
    const auto automaticTime = backup;
    snapshot = controls.request(0, 0);
    CHECK(!snapshot.controls.front().writable && snapshot.controls[1].maximum == 165);
    CHECK(!controls.request(260, 167).error.isEmpty() && time == 165);
    CHECK(controls.request(260, 151).error.isEmpty() && time == 151);
    resetExposure = true;
    CHECK(controls.request(514, -8).error.isEmpty() && mode == 1 && time == 151);
    controls.restore();
    CHECK(mode == 8 && time == 470 && !backup.mode);
    mode = 1; time = 151;
    CHECK(recovery.recover(1, 0x0a, automaticTime) && mode == 8 && time == 470);
    const auto before = writes;
    CHECK(recovery.recover(1, 0x0a, automaticTime) && writes == before);
    CHECK(!recovery.recover(1, 0x02, automaticTime) && writes == before);
    mode = 1;
    controls.activate(1, 0x0a, 2, 1, 166666, true);
    const auto manualTime = backup;
    CHECK(manualTime.mode == 1 && manualTime.time == 470 && time == 165);
    controls.request(0, 0);
    CHECK(controls.request(260, 145).error.isEmpty() && !backup.mode);
    controls.restore();
    CHECK(recovery.recover(1, 0x0a, manualTime) && time == 145);
    time = 165;
    CHECK(recovery.recover(1, 0x0a, manualTime) && time == 470);
    mode = 8;
    fail = true;
    controls.activate(1, 0x0a, 2, 1, 166666, true);
    CHECK(mode == 8 && time == 470 && !fail);
    controls.restore();

    controls.resetsExposure = true;
    QTemporaryDir directory;
    CHECK(directory.isValid());
    const auto path = directory.filePath("camera.ini");
    const auto other = directory.filePath("other.ini");
    const QByteArray id = "uvc-usb:15aa:1555:3.3", port = "uvc-usb:15aa:1555:3.5", model = "uvc-usb:15aa:1556:3.3";
    CHECK(UsbCamera::settingsFile(id, {}) != UsbCamera::settingsFile(port, {}));
    CHECK(UsbCamera::settingsFile(id, {}) != UsbCamera::settingsFile(model, {}));
    CHECK(UsbCamera::settingsFile(id, "ABC") == UsbCamera::settingsFile(port, "ABC"));
    CHECK(UsbCamera::settingsFile(id, "ABC") != UsbCamera::settingsFile(id, "XYZ"));
    CHECK(UsbCamera::settingsFile(id, "ABC") != UsbCamera::settingsFile(model, "ABC"));
    CHECK(UsbCamera::exposureInterval(100000, 50) == 200000 && UsbCamera::exposureInterval(333333, 30) == 333333);
    auto open = [&](const QString& file, bool prioritize = false) {
        controls.activate(1, 0x0a, 2, 1, UsbCamera::exposureInterval(100000, 50), prioritize, file);
        return controls.request(0, 0).controls;
    };
    // Первый запуск не создаёт профиль и не трогает автоэкспозицию даже при 100 FPS на входе.
    writes = transfers = 0; time = 166; brightness = 0;
    controls.activate(1, 0x0a, 2, 1, 200000, false, path);
    CHECK(transfers && controls.autoExposure());
    const auto untouched = controls.request(0, 0).controls;
    CHECK(controls.request(514, 0).error.isEmpty());
    CHECK(!writes && !QFile::exists(path) && mode == 8 && time == 166);
    CHECK(untouched.front().accepts(1) && untouched.front().accepts(8) && !untouched.at(1).writable);
    // При старте сенсор 15aa:1555 переходит из режима 8 в 1. Автоматике возвращаем только режим.
    mode = 1; time = 150;
    CHECK(controls.autoExposure() && controls.keepExposure(0) && mode == 8 && time == 150 && writes == 1);
    CHECK(controls.keepExposure(0) && writes == 1 && !QFile::exists(path));
    // Даже при мгновенном ответе «8» на запись яркости нужен новый SET_CUR режима до ответа диалогу.
    CHECK(controls.request(514, -1).error.isEmpty() && writes == 3 && mode == 8);
    CHECK(UsbCamera::loadSettings(path).value(258) == 8 && !UsbCamera::loadSettings(path).contains(260));
    CHECK(controls.request(258, 1).controls.at(1).accepts(315));
    CHECK(UsbCamera::loadSettings(path).value(258) == 1);
    CHECK(controls.request(260, 315).error.isEmpty() && UsbCamera::loadSettings(path).value(260) == 315);
    CHECK(controls.request(514, -7).error.isEmpty() && mode == 1 && time == 315);
    const auto manual = UsbCamera::loadSettings(path);
    CHECK(manual.value(514) == -7 && manual.value(260) == 315);
    fail = true;
    CHECK(!controls.request(260, 317).error.isEmpty() && UsbCamera::loadSettings(path) == manual);
    CHECK(controls.restore() && mode == 1 && time == 315);
    // Другая камера и повторное открытие без расхождений не получают SET_CUR.
    writes = 0;
    open(other);
    CHECK(!writes && !QFile::exists(other) && controls.restore());
    open(path);
    CHECK(!writes && controls.restore());
    timeLocked = true; time = 166;
    CHECK(open(path).at(1).writable && !timeLocked && time == 315 && controls.restore());
    writes = 0;
    // Переподключение сбросило настройки. Запись яркости тоже сбрасывает режим на 8.
    brightness = 0; time = 166;
    open(path);
    CHECK(writes == 3 && mode == 1 && time == 315 && int16_t(brightness) == -7);
    mode = 8; time = 166;
    CHECK(controls.keepExposure(0) && mode == 1 && time == 315);
    CHECK(controls.request(258, 8).error.isEmpty() && mode == 8);
    CHECK(!UsbCamera::loadSettings(path).contains(260) && UsbCamera::loadSettings(path).value(258) == 8);
    CHECK(controls.restore());
    mode = 1; time = 469; writes = 0;
    open(path);
    CHECK(writes == 1 && mode == 8 && time == 469);
    mode = 1; time = 333;
    CHECK(controls.keepExposure(0) && mode == 8 && time == 333 && writes == 2 && controls.restore());
    // Явное временное ограничение по 50 FPS не попадает в профиль при правке яркости.
    CHECK(open(path, true).at(1).maximum == 199 && time == 199);
    CHECK(controls.request(514, -11).error.isEmpty() && time == 199);
    CHECK(UsbCamera::loadSettings(path).value(258) == 8 && !UsbCamera::loadSettings(path).contains(260));
    CHECK(controls.restore() && mode == 8);
    // Профиль с неподдерживаемыми значениями не должен переключать камеру или сбрасывать её в default.
    CHECK(UsbCamera::saveSettings(other, {{258, 2}, {514, -99}, {260, 315}}));
    controls.resetsExposure = false;
    writes = transfers = 0;
    controls.activate(1, 0x0a, 2, 1, 200000, false, other);
    CHECK(transfers);
    CHECK(!writes && mode == 8 && int16_t(brightness) == -11 && controls.restore());
}

void jpegQueue() {
    UsbCamera::JpegQueue queue;
    UsbCamera::Frame skipped;
    const auto put = [&](uint64_t number, int top, bool last, uint64_t expectedDrop = 0) {
        UsbCamera::JpegQueue::Part part{{number, 0}, top, 16, {uint8_t(number)}, unsigned(top + 1), 0};
        CHECK(!queue.put(std::move(part), last, skipped));
        CHECK(skipped.number == expectedDrop);
    };
    const auto take = [&](uint64_t number, int top) {
        CHECK(queue.front() && queue.front()->frame.number == number);
        auto part = queue.take();
        CHECK(part.frame.number == number && part.top == top && part.recovery == 1 && part.data.at(0) == uint8_t(number));
    };
    // GPU начинает читать до EOF. Вход отдаёт память полосы, не копируя её.
    std::vector<uint8_t> data(512, 7);
    auto* address = data.data();
    CHECK(!queue.put({{1, 0}, 0, 16, std::move(data), 1, 0}, false, skipped));
    CHECK(queue.front() && !skipped.number);
    auto first = queue.take();
    CHECK(first.data.data() == address && !queue.front());
    put(1, 16, true);
    put(2, 0, true);
    put(3, 0, false);
    CHECK(!queue.cancel(3)); // Неполная замена не вытесняет готовый кадр 2.
    put(4, 0, false);
    put(4, 16, true, 2);
    take(1, 16); // Уже начатый кадр защищён до последней полосы.
    take(4, 0);
    take(4, 16);
    CHECK(!queue.front() && first.data[0] == 7);

    put(5, 0, true);
    put(6, 0, false);
    take(5, 0); // Готовый JPEG доступен и в середине приёма следующего.
    take(6, 0);
    CHECK(queue.cancel(6) && !queue.front());
    for (unsigned i = 7; i <= 106; ++i) put(i, 0, true, i == 7 ? 0 : i - 1);
    take(106, 0);
    CHECK(!queue.front());
}

void isoQueue() {
    UsbCamera::IsoQueue<unsigned, 4> queue([](auto&) {});
    unsigned depth = 0;
    for (unsigned i = 0; i < 4; ++i) {
        auto* slot = queue.reserve(depth);
        CHECK(slot && depth == i);
        *slot = i; queue.publish();
    }
    CHECK(!queue.reserve(depth) && depth == 4);
    auto* held = queue.wait();
    CHECK(held && *held == 0 && !queue.reserve(depth)); // Производитель не затирает слот, пока декодер его читает.
    queue.release();
    auto* slot = queue.reserve(depth);
    CHECK(slot && depth == 3);
    *slot = 5; queue.publish(); // URB 4 пропущен, новый слот сохраняет фактический номер.
    std::latch drained(1);
    auto consumer = std::thread([&] {
        for (const unsigned expected : {1, 2, 3, 5}) {
            const auto* batch = queue.wait();
            CHECK(batch && *batch == expected);
            queue.release();
        }
        drained.count_down();
        CHECK(!queue.wait());
    });
    drained.wait();
    queue.close(); consumer.join();

    UsbCamera::IsoQueue<unsigned, 1> stopping([](auto&) {});
    CHECK(stopping.reserve(depth)); stopping.publish();
    stopping.close();
    CHECK(!stopping.wait()); // Закрытие имело место, пока группа оставалась в очереди.
}

std::vector<uint8_t> makeJpeg(bool tables, unsigned restartRows = 0) {
    jpeg_compress_struct encoder{};
    jpeg_error_mgr error;
    encoder.err = jpeg_std_error(&error);
    jpeg_create_compress(&encoder);
    unsigned char* data = nullptr;
    unsigned long length = 0;
    jpeg_mem_dest(&encoder, &data, &length);
    encoder.image_width = Mode.width; encoder.image_height = Mode.height;
    encoder.input_components = 3; encoder.in_color_space = JCS_RGB;
    jpeg_set_defaults(&encoder);
    encoder.comp_info[0].v_samp_factor = 1; // 4:2:2, MCU 16x8 как у обеих UVC камер.
    encoder.restart_in_rows = restartRows;
    if (!tables) {
        encoder.dc_huff_tbl_ptrs[0]->sent_table = encoder.dc_huff_tbl_ptrs[1]->sent_table = TRUE;
        encoder.ac_huff_tbl_ptrs[0]->sent_table = encoder.ac_huff_tbl_ptrs[1]->sent_table = TRUE;
    }
    jpeg_start_compress(&encoder, tables);
    std::array<uint8_t, Mode.width * 3> line{};
    while (encoder.next_scanline < encoder.image_height) {
        for (unsigned i = 0; i < line.size(); ++i) line[i] = uint8_t(i * 31 + encoder.next_scanline * 11);
        JSAMPROW row = line.data();
        CHECK(jpeg_write_scanlines(&encoder, &row, 1) == 1);
    }
    jpeg_finish_compress(&encoder);
    std::vector<uint8_t> result(data, data + length);
    std::free(data); jpeg_destroy_compress(&encoder);
    return result;
}

std::vector<uint8_t> rgb(const std::vector<uint8_t>& jpeg, int height) {
    jpeg_decompress_struct d{};
    jpeg_error_mgr errors;
    d.err = jpeg_std_error(&errors); jpeg_create_decompress(&d);
    jpeg_mem_src(&d, jpeg.data(), jpeg.size());
    CHECK(jpeg_read_header(&d, TRUE) == JPEG_HEADER_OK);
    d.out_color_space = JCS_EXT_BGRA;
    CHECK(jpeg_start_decompress(&d) && d.output_width == Mode.width && d.output_height == unsigned(height));
    std::vector<uint8_t> result(Mode.width * height * 4);
    while (d.output_scanline < d.output_height) {
        JSAMPROW line = result.data() + d.output_scanline * Mode.width * 4;
        CHECK(jpeg_read_scanlines(&d, &line, 1) == 1);
    }
    CHECK(jpeg_finish_decompress(&d));
    jpeg_destroy_decompress(&d);
    return result;
}

void compressedParts(bool tables, unsigned restarts, unsigned count, bool truncate, int expectedWholeParts = 2) {
    const auto jpeg = makeJpeg(tables, restarts);
    int parts = 0, cpuFrames = 0, final = 0, errors = 0, nextY = 0;
    bool eof = false;
    std::vector<uint8_t> pixels(Mode.width * Mode.height * 4);
    const auto original = rgb(makeJpeg(true, restarts), Mode.height);
    UsbCamera::Output output;
    output.acquire = [&](UsbCamera::Frame) { ++cpuFrames; return pixels.data(); };
    output.ready = [&](UsbCamera::Frame, unsigned index) { CHECK(index == unsigned(parts++)); };
    output.jpeg = [&](UsbCamera::Frame, int top, int height, std::vector<uint8_t> bytes) {
        CHECK(top == nextY && height > 0);
        nextY += height;
        CHECK((nextY == Mode.height) == eof);
        auto band = rgb(bytes, height);
        CHECK(std::equal(band.begin(), band.end(), original.begin() + top * Mode.width * 4));
        ++parts;
    };
    output.finish = [&](UsbCamera::Frame, FrameResult result) {
        if (result == FrameResult::Complete) ++final;
        else { CHECK(result == FrameResult::UsbError); ++errors; }
    };
    UsbCamera::FrameReader reader(Mode, count, {16, 48, 64}, std::move(output));
    // Лишние байты в первом заголовке при смене режима камеры. Не переключаем сессию на CPU.
    auto corrupt = jpeg;
    corrupt.insert(corrupt.begin() + 2, 32, 0x55);
    corrupt.insert(corrupt.begin(), {2, 3});
    reader.packet(corrupt.data(), unsigned(corrupt.size()), 500);
    CHECK(errors == 1 && !cpuFrames && !parts && !final);
    errors = 0;
    // Каждая пара байтов маркера пересекает границу двух USB пакетов.
    for (size_t i = 0; i < jpeg.size() - (truncate ? 2 : 0); ++i) {
        uint8_t packet[] = {2, 0, jpeg[i]};
        reader.packet(packet, sizeof(packet), 1000 + i);
    }
    const int expectedParts = count == 1 && restarts ? expectedWholeParts : int(count);
    CHECK(!final && !errors && parts == expectedParts - 1);
    eof = true;
    const uint8_t end[] = {2, 2};
    reader.packet(end, sizeof(end), 100000);
    CHECK(cpuFrames == int(!restarts && count > 1));
    CHECK(truncate ? errors == 1 && !final : !errors && final == 1 && parts == expectedParts);
    if (cpuFrames && final) CHECK(original == pixels);
}

void cameraRedirect(std::vector<uint8_t> jpeg) {
    jpeg.insert(jpeg.begin(), {2, 2});
    std::vector<uint8_t> pixels(Mode.width * Mode.height * 4);
    unsigned warming = 0, cancelled = 0, completed = 0, stripes = 0;
    UsbCamera::Output output{
        [&](UsbCamera::Frame frame) { CHECK(frame.number == cancelled + completed + 1); return pixels.data(); },
        [&](UsbCamera::Frame, unsigned stripe) { CHECK(stripe == stripes++); },
        [&](UsbCamera::Frame, FrameResult result) {
            if (result == FrameResult::Cancelled) ++cancelled;
            else { CHECK(result == FrameResult::Complete); ++completed; }
        }
    };
    output.warmingUp = [&](int64_t) { return ++warming == 1; };
    UsbCamera::FrameReader reader(Mode, 1, {}, output);
    reader.packet(jpeg.data(), unsigned(jpeg.size()), 1000);
    reader.redirect(1, {}, {});
    reader.redirect(1, {}, output);
    jpeg[1] = 1;
    reader.packet(jpeg.data(), 16, 2000);
    reader.redirect(1, {}, {});
    CHECK(warming == 2 && cancelled == 1 && completed == 0);
    reader.redirect(4, {16,48,64}, output);
    jpeg[1] = 3;
    reader.packet(jpeg.data(), unsigned(jpeg.size()), 2000); // Тот же FID после смены выхода.
    CHECK(!completed && !stripes);
    jpeg[1] = 2;
    reader.packet(jpeg.data(), unsigned(jpeg.size()), 3000);
    CHECK(completed == 1 && stripes == 4);
    stripes = 0;
    reader.redirect(1, {}, output);
    jpeg[1] = 3;
    reader.packet(jpeg.data(), unsigned(jpeg.size()), 4000);
    CHECK(completed == 2 && stripes == 1 && warming == 2);
}

void cameraRate(const std::vector<uint8_t>& jpeg, int fps, int target, unsigned stripes, bool compressed = false) {
    std::vector<uint8_t> pixels(Mode.width * Mode.height * 4);
    uint64_t active = 0;
    int acquired = 0, finished = 0, paced = 0;
    int64_t last = -1;
    unsigned ready = 0;
    UsbCamera::Output output{
        [&](UsbCamera::Frame frame) {
            CHECK(!compressed);
            CHECK(frame.pts > last && frame.number > active);
            active = frame.number; last = frame.pts; ready = 0; ++acquired;
            return pixels.data();
        },
        [&](UsbCamera::Frame frame, unsigned stripe) { CHECK(frame.number == active && stripe == ready++); },
        [&](UsbCamera::Frame frame, FrameResult result) {
            CHECK(result == FrameResult::Complete && ready == stripes && frame.number == active); ++finished;
        },
        [&](UsbCamera::Frame frame) { CHECK(frame.number > active); ++paced; }
    };
    output.outputFps = target;
    int warming = 0;
    output.warmingUp = [&](int64_t pts) { ++warming; return pts < 1000000; };
    if (compressed) output.jpeg = [&](UsbCamera::Frame frame, int top, int, std::vector<uint8_t>) {
        if (!top) {
            CHECK(frame.number > active && frame.pts > last);
            active = frame.number; last = frame.pts; ready = 0; ++acquired;
        }
        CHECK(frame.number == active);
        ++ready;
    };
    UsbCamera::FrameReader input({Mode.width, Mode.height, fps}, stripes, {16, 48, 64}, std::move(output));
    // У 480 FPS второй кадр прореживается ещё до allocate. Повреждённому JPEG нельзя попасть в декодер.
    auto packet = jpeg;
    packet.insert(packet.begin(), {2, 0});
    packet[1] = 3;
    input.packet(packet.data(), unsigned(packet.size()), 900000);
    CHECK(!acquired && !paced && !finished && warming == 1);
    for (int i = 0; i < fps * 2; ++i) {
        const auto pts = 1000000 + i * 1000000ll / fps;
        packet[1] = uint8_t(2 | (i & 1));
        if (fps == 480 && i == 1) {
            const uint8_t invalid[] = {2, 3, 0xff, 0xd8, 0, 0};
            input.packet(invalid, sizeof(invalid), pts);
        } else input.packet(packet.data(), unsigned(packet.size()), pts);
    }
    CHECK(std::abs(acquired - 2 * target) <= 1 && acquired == finished);
    CHECK(paced == fps * 2 - acquired && warming == 2);

    // Увеличилась выдержка, камера временно выдаёт 10 FPS. Медленные кадры не прореживаем.
    const auto previous = finished;
    for (int i = 0; i < 10; ++i) {
        packet[1] = uint8_t(2 | (i & 1));
        input.packet(packet.data(), unsigned(packet.size()), 3100000 + i * 100000);
    }
    CHECK(finished == previous + 10);
}

void amfJpegRecovery() {
    using Recovery = UsbCamera::AmfJpegRecovery;
    using Action = Recovery::Action;
    Recovery session;
    const auto window = [&](uint64_t latency, bool backlog = true) { return session.observe(latency, 55, 60, backlog); };
    for (int i = 0; i < 10; ++i) {
        CHECK(window(31000, false) == Action::None); // Редкий вход, очередь не вытесняется.
        CHECK(window(31000) == Action::None);
        CHECK(window(4500) == Action::None); // Разовый всплеск.
    }
    const auto restart = [&] {
        CHECK(window(31000) == Action::None);
        CHECK(window(30000) == Action::Restart);
        CHECK(session.before == 30000);
        CHECK(window(70000) == Action::None); // Переоткрытие не попадает в оценку.
    };
    restart();
    CHECK(window(4400, false) == Action::None);
    CHECK(window(31000) == Action::Failed); // Одной быстрой секунды недостаточно.
    restart();
    CHECK(window(4500, false) == Action::None);
    CHECK(window(0) == Action::None); // Нет сопоставимых данных.
    CHECK(window(5200, false) == Action::None);
    CHECK(window(4400, false) == Action::Improved);
    CHECK(session.after == 5200 && session.failures == 1);
    restart();
    CHECK(window(30000) == Action::None);
    CHECK(window(31000) == Action::Disabled);
    for (int i = 0; i < 30; ++i) CHECK(window(31000) == Action::None);
    CHECK(session.attempts == 3 && session.failures == 2);
    session = {};
    CHECK(session.observe(31000, 25, 30, true) == Action::None);
    CHECK(session.observe(31000, 25, 30, true) == Action::None);
    restart();
    CHECK(window(22000) == Action::None);
    CHECK(window(22500) == Action::Improved);
    CHECK(session.failures == 0 && session.attempts == 1);
    session = {};
    for (unsigned samples : {25u, 2u, 25u, 0u, 25u}) CHECK(session.observe(55000, samples, 60, true) == Action::None);
    CHECK(session.observe(55000, 25, 60, true) == Action::Restart);
    CHECK(session.observe(80000, 20, 60, true) == Action::None);
    CHECK(session.observe(51000, 24, 60, true) == Action::None);
    CHECK(session.observe(52000, 25, 60, true) == Action::Failed);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    amfJpegRecovery();
    debug_config_init();
    debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_INFO);
    cameraControls();
    debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_NONE);
    isoQueue();
    jpegQueue();
    for (bool tables : {false, true}) {
        for (bool restart : {false, true}) {
            for (unsigned count : {1u, 2u, 3u, 4u}) {
                compressedParts(tables, restart, count, false);
                compressedParts(tables, restart, count, true);
            }
        }
    }
    compressedParts(true, 3, 1, false);       // 3 MCU-строки на интервал, единственная выровненная граница y=48.
    compressedParts(true, 12, 1, false, 1);   // DRI равен всему кадру, RST внутри скана отсутствует.
    auto jpeg = makeJpeg(true), noHuffman = makeJpeg(false);
    CHECK(noHuffman.size() < jpeg.size());
    cameraRedirect(jpeg);
    std::vector<uint8_t> pixels(Mode.width * Mode.height * 4), reference;
    uint64_t current = 0;
    unsigned ready = 0, good = 0, usbErrors = 0, overruns = 0;
    bool allowFinal = false, allowAcquire = true;
    UsbCamera::FrameReader input(Mode, 4, {16, 48, 64}, {
        [&](UsbCamera::Frame frame) {
            CHECK(frame.number > current && frame.pts >= 1000);
            ready = 0; current = frame.number;
            return allowAcquire ? pixels.data() : nullptr;
        },
        [&](UsbCamera::Frame frame, unsigned stripe) {
            CHECK(frame.number == current && stripe == ready++);
            CHECK(stripe != 3 || allowFinal);
        },
        [&](UsbCamera::Frame frame, FrameResult result) {
            CHECK(frame.number == current);
            if (result == FrameResult::Complete) { CHECK(ready == 4); ++good; }
            else if (result == FrameResult::UsbError) { CHECK(ready < 4); ++usbErrors; }
            else { CHECK(result == FrameResult::DecodeOverrun && ready < 4); ++overruns; }
        }
    });

    auto feed = [&](const std::vector<uint8_t>& bytes, unsigned fid, bool finish, size_t limit, bool splitStart = false) {
        for (size_t pos = 0; pos < limit; ) {
            size_t size = splitStart && !pos ? 1 : std::min(limit - pos, size_t(97));
            uint8_t data[99] = {2, uint8_t(fid)};
            std::memcpy(data + 2, bytes.data() + pos, size);
            input.packet(data, unsigned(size + 2), 1000 + pos);
            pos += size;
        }
        if (finish) {
            allowFinal = true;
            const uint8_t eof[] = {2, uint8_t(2 | fid)};
            input.packet(eof, sizeof(eof), 30000);
            allowFinal = false;
        }
    };
    feed(jpeg, 0, false, jpeg.size(), true);
    CHECK(ready == 3 && !good);
    const uint8_t eof[] = {2, 2};
    allowFinal = true;
    input.packet(eof, sizeof(eof), 30000);
    allowFinal = false;
    CHECK(good == 1);
    reference = pixels;
    feed(jpeg, 1, false, jpeg.size() / 2);
    input.lost();
    CHECK(good == 1 && usbErrors == 1 && overruns == 0);
    feed(jpeg, 1, true, jpeg.size());
    CHECK(good == 1 && usbErrors == 1); // Остаток повреждённого FID отбрасывается.
    feed(noHuffman, 0, true, noHuffman.size());
    CHECK(good == 2 && pixels == reference);
    feed(jpeg, 1, true, jpeg.size() / 2);
    CHECK(good == 2 && usbErrors == 2); // EOF раньше JPEG EOI.
    allowAcquire = false; feed(jpeg, 0, true, jpeg.size());
    CHECK(good == 2 && usbErrors == 2); // Нет свободного слота.
    allowAcquire = true; feed(jpeg, 1, true, jpeg.size());
    CHECK(good == 3 && pixels == reference);
    feed(jpeg, 0, false, jpeg.size() / 2);
    input.decodeOverrun();
    CHECK(good == 3 && usbErrors == 2 && overruns == 1);
    feed(jpeg, 0, true, jpeg.size()); // После разрыва FID мог переключиться дважды. Принимаем новый JPEG по SOI.
    CHECK(good == 4 && usbErrors == 2 && overruns == 1 && pixels == reference);
    const auto intervals = UsbCamera::continuousIntervals(333333, 20833, 583333, 12500);
    CHECK(std::find(intervals.begin(), intervals.end(), 20833) != intervals.end());
    CHECK(std::find(intervals.begin(), intervals.end(), 83333) != intervals.end());
    CHECK(UsbCamera::nominalFps(20833) == 480 && UsbCamera::nominalFps(20800) > 480);
    CHECK(UsbCamera::continuousIntervals(333333, 333333, 111111, 1).empty());
    const auto bands = makeJpeg(true, 1);
    for (const int fps : {30, 37, 60, 90, 100, 120, 144, 240, 480}) {
        for (const int target : VideoCaptureRate::StreamModes) {
            if (target > fps) continue;
            cameraRate(jpeg, fps, target, 1);
            cameraRate(jpeg, fps, target, 4);
            cameraRate(bands, fps, target, 4, true);
        }
    }
}
