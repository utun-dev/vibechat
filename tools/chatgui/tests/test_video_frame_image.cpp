/* Реальный swscale: SIMD не выходит за RGB-строки, QImage сохраняет буфер после освобождения копий. */
#include "../src/video_frame_image.h"
#include "../src/live_video_pixels.h"
#include <QtTest>
#include <QScopeGuard>
#include <algorithm>
#include <vector>
extern "C" {
#include <libswscale/swscale.h>
}

class VideoFrameImageTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); }

    void bounds_data() {
        QTest::addColumn<int>("width"); QTest::addColumn<int>("height"); QTest::addColumn<int>("flags");
        for (int flags : {SWS_BILINEAR, SWS_FAST_BILINEAR}) {
            for (int width = 1; width <= 65; width++)
                QTest::newRow(qPrintable(QString("%1x3-flags%2").arg(width).arg(flags))) << width << 3 << flags;
            for (int width : {160, 1720, 1919, 1920, 3440, 4096})
                QTest::newRow(qPrintable(QString("%1x720-flags%2").arg(width).arg(flags))) << width << 720 << flags;
        }
    }

    void bounds() {
        QFETCH(int, width); QFETCH(int, height); QFETCH(int, flags);
        AVFrame* source = av_frame_alloc(); QVERIFY(source);
        auto releaseSource = qScopeGuard([&] { av_frame_free(&source); });
        source->format = AV_PIX_FMT_YUV420P; source->width = width; source->height = height;
        QCOMPARE(av_frame_get_buffer(source, 32), 0);
        for (int plane = 0; plane < 3; plane++)
            memset(source->data[plane], plane ? 128 : 32, source->linesize[plane] * (plane ? (height + 1) / 2 : height));
        QImage image = video_frame_image(width, height); QVERIFY(!image.isNull());
        QCOMPARE(image.size(), QSize(width, height)); QCOMPARE(image.format(), QImage::Format_RGB888);
        SwsContext* converter = sws_getContext(width, height, AV_PIX_FMT_YUV420P, width, height, AV_PIX_FMT_RGB24,
            flags, nullptr, nullptr, nullptr);
        QVERIFY(converter); auto releaseConverter = qScopeGuard([&] { sws_freeContext(converter); });
        // Проверяем границу видимых строк отдельно от запаса аллокатора FFmpeg: он не должен скрывать переполнение.
        size_t bytes = (size_t)image.sizeInBytes(); std::vector<uint8_t> guarded(bytes + 256, 0xaa);
        uint8_t* output[4] = {guarded.data(), nullptr, nullptr, nullptr}; int strides[4] = {(int)image.bytesPerLine(), 0, 0, 0};
        QCOMPARE(sws_scale(converter, source->data, source->linesize, 0, height, output, strides), height);
        QVERIFY2(std::all_of(guarded.begin() + bytes, guarded.end(), [](uint8_t value) { return value == 0xaa; }),
            "swscale wrote beyond the RGB image allocation");
        output[0] = image.bits();
        QCOMPARE(sws_scale(converter, source->data, source->linesize, 0, height, output, strides), height);
        for (int y = 0; y < height; y++) QCOMPARE(memcmp(image.constScanLine(y), guarded.data() + y * strides[0], width * 3), 0);
        QColor corner = image.pixelColor(width - 1, height - 1), first = image.pixelColor(0, 0);
        QImage shared = image; image = {};
        QCOMPARE(shared.pixelColor(width - 1, height - 1), corner);
        QImage detached = shared; detached.fill(Qt::red);
        QCOMPARE(shared.pixelColor(0, 0), first); QCOMPARE(detached.pixelColor(0, 0), QColor(Qt::red));
    }

    void liveColors_data() {
        QTest::addColumn<int>("format");
        QTest::addColumn<int>("width");
        QTest::newRow("nv12") << int(AV_PIX_FMT_NV12) << 64;
        QTest::newRow("nv12-odd") << int(AV_PIX_FMT_NV12) << 65;
        QTest::newRow("yuv420p") << int(AV_PIX_FMT_YUV420P) << 64;
        QTest::newRow("p010") << int(AV_PIX_FMT_P010LE) << 64;
    }

    void liveColors() {
        QFETCH(int, format);
        QFETCH(int, width);
        AVFrame* source = av_frame_alloc(); QVERIFY(source);
        auto release = qScopeGuard([&] { av_frame_free(&source); });
        source->format = format; source->width = width; source->height = 4;
        QCOMPARE(av_frame_get_buffer(source, 32), 0);
        for (int plane = 0; plane < (format == AV_PIX_FMT_YUV420P ? 3 : 2); plane++) {
            for (int y = 0; y < (plane ? 2 : 4); y++) {
                uint8_t* row = source->data[plane] + y * source->linesize[plane];
                for (int x = 0; x < (plane ? (width + 1) / 2 : width); x++) {
                    if (format == AV_PIX_FMT_P010LE) {
                        auto store = [&](int pos, uint8_t v) { row[pos * 2] = 0; row[pos * 2 + 1] = v; };
                        if (!plane) store(x, 100);
                        else { store(x * 2, 104); store(x * 2 + 1, 180); }
                    } else if (format == AV_PIX_FMT_NV12 && plane) {
                        row[x * 2] = 104; row[x * 2 + 1] = 180;
                    } else row[x] = plane == 0 ? 100 : plane == 1 ? 104 : 180;
                }
            }
        }
        QImage image = video_frame_image(width, 8, LiveVideoRgbConverter::useRgb32);
        QVERIFY(!image.isNull());
        LiveVideoRgbConverter convert;
        struct TestColor { AVColorSpace matrix; AVColorRange range; int red, green, blue; };
        for (const auto& test : {TestColor{AVCOL_SPC_SMPTE170M, AVCOL_RANGE_MPEG, 181, 65, 49},
                 TestColor{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, 191, 75, 47},
                 TestColor{AVCOL_SPC_BT709, AVCOL_RANGE_JPEG, 182, 80, 55},
                 TestColor{AVCOL_SPC_UNSPECIFIED, AVCOL_RANGE_JPEG, 173, 71, 57}}) {
            source->colorspace = test.matrix; source->color_range = test.range;
            image.fill(Qt::magenta);
            QCOMPARE(convert.convert(*source, image, 2), 0);
            QCOMPARE(image.pixelColor(0, 1), QColor(Qt::magenta));
            QCOMPARE(image.pixelColor(width - 1, 6), QColor(Qt::magenta));
            for (const auto& point : {QPoint(0, 2), QPoint(width / 2, 4), QPoint(width - 1, 5)}) {
                const QColor decoded = image.pixelColor(point);
                // Округление libyuv и дизеринг swscale при уменьшении разрядности отличаются.
                QVERIFY2(std::abs(decoded.red() - test.red) <= 4 && std::abs(decoded.green() - test.green) <= 4
                         && std::abs(decoded.blue() - test.blue) <= 4, qPrintable(decoded.name()));
                QCOMPARE(decoded.alpha(), 255);
            }
        }
    }
};

QTEST_GUILESS_MAIN(VideoFrameImageTest)
#include "test_video_frame_image.moc"
