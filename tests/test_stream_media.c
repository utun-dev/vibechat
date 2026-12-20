#include "stream_address_fixture.h"
/* Границы FEC-пачек, все пары потерь, ненулевой offset начала, malformed wire и восстановление после GAP. */
#include <stdlib.h>
#include <string.h>

#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include "../lib/u_async.h"
#include "../src/stream/stream_source.h"
#include "../src/stream/stream_media.h"
#include "../src/stream/stream_media_buffer.h"
#include "../src/stream/stream_frame_meter.h"
#include "../src/stream/stream_wire.h"

#define CHECK(x) do { if (!(x)) { debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_ERROR); DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "stream media test line=%d: %s", __LINE__, #x); exit(1); } } while (0)

static unsigned batches;
static uint8_t expected_video[9000];
static void ready(struct stream_source *source, uint64_t seq, void *arg) {
    (void)source; (void)arg; CHECK(seq == batches++);
}

/* Канонический формат и сохранение выходного view при ошибке всех классов полей. */
static void test_media(void) {
    struct stream_media_block b = {.format = {1280, 720, 90, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS, 1}, .video_count = 1, .audio_count = 1};
    b.video[0] = (struct stream_media_video){1, 1000000, sizeof(expected_video), 0, 6000, STREAM_MEDIA_KEY, expected_video};
    b.audio[0] = (struct stream_media_audio){1000000, 3, 960, (const uint8_t *)"ops"};
    b.audio[0].vad_active = 1;
    uint8_t wire[7080], saved[7080]; size_t length = 0;
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_OK);
    memcpy(saved, wire, length);
    struct stream_media_block parsed;
    CHECK(stream_media_parse(wire, length, &parsed) == STREAM_OK && parsed.first_frame_offset == 0);
    CHECK(parsed.audio_count == 1 && parsed.audio[0].length == 3 && parsed.audio[0].vad_active == 1 && !memcmp(parsed.audio[0].data, "ops", 3));
    const unsigned mutations[] = {0, 4, 5, 6, 7, 8, 12, 14, 16, 20, 24, 33, 56, 60, 64, 68, 69, 70, 80, 84, 86, 87};
    for (unsigned i = 0; i < sizeof(mutations) / sizeof(mutations[0]); i++) {
        memcpy(wire, saved, length); wire[mutations[i]] = 255;
        struct stream_media_block before; memset(&before, 0xa5, sizeof(before)); parsed = before;
        CHECK(stream_media_parse(wire, length, &parsed) < 0 && !memcmp(&parsed, &before, sizeof(before)));
    }
    for (size_t i = 0; i < length; i++) CHECK(stream_media_parse(saved, i, &parsed) < 0);
    b.video[0].offset = 6000; b.video[0].length = 3000; b.video[0].data = expected_video + 6000;
    b.audio_count = 0;
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_OK);
    CHECK(stream_media_parse(wire, length, &parsed) == STREAM_OK && parsed.first_frame_offset == UINT32_MAX);
    b.video_count = 2;
    b.video[1] = (struct stream_media_video){2, 1040000, sizeof(expected_video), 0, 3000, STREAM_MEDIA_KEY, expected_video};
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_OK);
    CHECK(stream_media_parse(wire, length, &parsed) == STREAM_OK && parsed.first_frame_offset == 3000);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS media: nonzero frame start, malformed fields and atomic parser output");
}

/* Две короткие записи остаются двумя пачками; каждый медиазаголовок переживает любую пару потерь 6+2. */
static void test_batches(void) {
    struct stream_descriptor d = {.group_id = 1, .group_key = {1, [31] = 1},  .source_epoch = 3, .n = 8, .r = 2,
        .block_size = STREAM_RS_DEFAULT_SIZE};
    uint8_t key[32] = {1}; struct stream_encoder *encoder = NULL;
    d.source = stream_test_public(key);
    CHECK(stream_encoder_create(&encoder, &d, key) == STREAM_OK);
    struct stream_media_block b = {.format = {1280, 720, 90, STREAM_MEDIA_H264, 0, 1}, .video_count = 1};
    b.video[0] = (struct stream_media_video){1, 1000000, 100, 0, 100, STREAM_MEDIA_KEY, expected_video};
    uint8_t input[7080], output[7080]; size_t length = 0;
    CHECK(stream_media_encode(&b, input, sizeof(input), &length) == STREAM_OK);
    const uint8_t *blocks[RS_MAX_BLOCKS];
    size_t part_size = 0;
    CHECK(stream_encoder_encode(encoder, 0, 1, 0, input, length, blocks, &part_size) == STREAM_OK && part_size < 1300);
    for (unsigned a = 0; a < 8; a++) for (unsigned c = a + 1; c < 8; c++) {
        struct stream_buffer *buffer = NULL; size_t decoded = 0;
        CHECK(stream_buffer_create(&buffer, &d, stream_encoder_public_key(encoder), 8 * 1300) == STREAM_OK);
        for (unsigned i = 0; i < 8; i++) if (i != a && i != c) CHECK(stream_buffer_put(buffer, blocks[i], part_size) == STREAM_OK);
        CHECK(stream_buffer_decode(buffer, 0, output, sizeof(output), &decoded) == STREAM_OK);
        CHECK(decoded == length && !memcmp(input, output, length));
        struct stream_media_block parsed; CHECK(stream_media_parse(output, decoded, &parsed) == STREAM_OK);
        stream_buffer_destroy(buffer);
    }
    struct UASYNC *ua = uasync_create(); struct stream_source *source = NULL;
    CHECK(ua && stream_source_create(&source, ua, &d, key, ready, NULL) == STREAM_OK);
    CHECK(stream_source_write_block(source, input, length) == STREAM_OK && batches == 1);
    CHECK(stream_source_write_block(source, input, length) == STREAM_OK && batches == 2);
    size_t accepted = 10;
    CHECK(stream_source_write(source, input, length, &accepted) == STREAM_ERR_ARGUMENT && accepted == 0);
    CHECK(stream_source_finish(source) == STREAM_OK);
    CHECK(stream_source_write_block(source, input, length) == STREAM_ERR_STATE);
    stream_source_destroy(source);
    CHECK(stream_source_create(&source, ua, &d, key, ready, NULL) == STREAM_ERR_ARGUMENT);
    source = NULL;
    CHECK(stream_source_create(&source, ua, &d, key, NULL, NULL) == STREAM_OK);
    CHECK(stream_source_write(source, input, length, &accepted) == STREAM_OK && accepted == length);
    CHECK(stream_source_write_block(source, input, length) == STREAM_ERR_ARGUMENT);
    stream_source_destroy(source); uasync_destroy(ua, 0); stream_encoder_destroy(encoder);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS batches: atomic boundaries, all FEC losses and mode isolation");
}

/* Стерео обозначается в wire явно; 960 — число кадров на канал. */
static void test_stereo(void) {
    struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1}, .audio_count = 1};
    b.audio[0] = (struct stream_media_audio){1000000, 3, 960, (const uint8_t *)"ops"};
    uint8_t wire[7080]; size_t length = 0;
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_OK);
    struct stream_media_block parsed;
    CHECK(stream_media_parse(wire, length, &parsed) == STREAM_OK && parsed.format.audio_codec == STREAM_MEDIA_OPUS_STEREO);
    CHECK(parsed.audio[0].samples == 960 && parsed.audio[0].length == 3 && !memcmp(parsed.audio[0].data, "ops", 3));
    b.audio[0].samples = 1920;
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_ERR_FORMAT);
    b.audio[0].samples = 960; b.format.audio_codec = 3;
    CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_ERR_FORMAT);
}

static void test_codecs(void) {
    uint8_t wire[256], key[] = {0, 0, 0, 2, 11, 12, 13}; size_t length = 0;
    struct stream_media_block b = {.format = {64, 64, 0, STREAM_MEDIA_H264, 0, 1}, .video_count = 1};
    b.video[0] = (struct stream_media_video){1, 0, sizeof(key), 0, sizeof(key), STREAM_MEDIA_KEY, key};
    struct stream_media_block parsed;
    for (unsigned codec = STREAM_MEDIA_H264; codec <= STREAM_MEDIA_H266; codec++) {
        b.format.video_codec = codec;
        CHECK(stream_media_encode(&b, wire, sizeof(wire), &length) == STREAM_OK && !memcmp(wire, "uAV5", 4));
        CHECK(stream_media_parse(wire, length, &parsed) == STREAM_OK && parsed.format.video_codec == codec);
    }
    for (unsigned version = '2'; version <= '4'; ++version) {
        wire[3] = version; CHECK(stream_media_parse(wire, length, &parsed) == STREAM_ERR_MEDIA_VERSION);
    }
    wire[3] = 0xff; CHECK(stream_media_parse(wire, length, &parsed) == STREAM_ERR_FORMAT);
    const uint8_t *config, *frame; size_t config_size, frame_size;
    CHECK(stream_media_key_parse(key, sizeof(key), &config, &config_size, &frame, &frame_size) == STREAM_OK);
    CHECK(config_size == 2 && frame_size == 1 && config[0] == 11 && frame[0] == 13);
    for (size_t n = 0; n < sizeof(key); n++) CHECK(stream_media_key_parse(key, n, &config, &config_size, &frame, &frame_size) < 0);
    key[0] = 1; CHECK(stream_media_key_parse(key, sizeof(key), &config, &config_size, &frame, &frame_size) < 0);
    memset(key, 0, 4); CHECK(stream_media_key_parse(key, sizeof(key), &config, &config_size, &frame, &frame_size) == STREAM_OK);
}

struct media_fixture {
    struct stream_encoder *encoder;
    struct stream_buffer *buffer;
    struct stream_media_store *store;
    struct stream_media_cursor *cursor;
    uint64_t seq;
    unsigned parts;
};

static void media_fixture_open_mode(struct media_fixture *f, int direct) {
    struct stream_descriptor d = {.group_id = 1, .group_key = {1, [31] = 1},  .source_epoch = 3,
        .n = 8, .r = 2, .block_size = STREAM_RS_DEFAULT_SIZE};
    uint8_t key[32] = {1}; memset(f, 0, sizeof(*f));
    if (direct) { d.n = 1; d.r = 0; d.block_size = STREAM_DIRECT_SIZE; }
    f->parts = d.n - d.r;
    d.source = stream_test_public(key);
    CHECK(stream_encoder_create(&f->encoder, &d, key) == STREAM_OK);
    const size_t bytes = direct ? 32u * STREAM_BLOCK_MAX_SIZE : 128u * 1300;
    CHECK(stream_buffer_create(&f->buffer, &d, stream_encoder_public_key(f->encoder), bytes) == STREAM_OK);
    CHECK(stream_media_store_create(&f->store, f->buffer, &d) == STREAM_OK);
    CHECK(stream_media_cursor_create(&f->cursor, f->store, STREAM_MEDIA_TRACK_VIDEO | STREAM_MEDIA_TRACK_AUDIO) == STREAM_OK);
}

static void media_fixture_open(struct media_fixture *f) { media_fixture_open_mode(f, 0); }

static void media_fixture_close(struct media_fixture *f) {
    stream_media_cursor_destroy(f->cursor); stream_media_store_destroy(f->store);
    stream_buffer_destroy(f->buffer); stream_encoder_destroy(f->encoder);
}

/* Проверяем настоящий путь: сериализация, RS-кольцо, проверка подписи, индекс и независимый cursor. */
static int media_fixture_feed(struct media_fixture *f, const struct stream_media_block *b) {
    uint8_t wire[STREAM_DIRECT_SIZE], decoded[STREAM_DIRECT_SIZE]; size_t length = 0, part_size = 0, decoded_size = 0;
    const uint8_t *parts[RS_MAX_BLOCKS];
    CHECK(stream_media_encode(b, wire, sizeof(wire), &length) == STREAM_OK);
    CHECK(stream_encoder_encode(f->encoder, f->seq, 1, 0, wire, length, parts, &part_size) == STREAM_OK);
    for (unsigned i = 0; i < f->parts; i++) CHECK(stream_buffer_put(f->buffer, parts[i], part_size) == STREAM_OK);
    if (f->parts == 1) CHECK(stream_buffer_put(f->buffer, parts[0], part_size) == STREAM_DUPLICATE);
    CHECK(stream_buffer_decode(f->buffer, f->seq, decoded, sizeof(decoded), &decoded_size) == STREAM_OK);
    CHECK(length == decoded_size && !memcmp(wire, decoded, length));
    return stream_media_store_feed(f->store, f->seq++, decoded, decoded_size);
}

static void test_later_audio_seek(void) {
    struct media_fixture f; media_fixture_open_mode(&f, 1);
    struct stream_media_block b = {.format = {64, 64, 0, STREAM_MEDIA_H264, STREAM_MEDIA_LC3PLUS_STEREO, 1, 2, {32}}, .video_count = 1};
    const uint8_t audio[STREAM_MEDIA_LC3PLUS_BYTES] = {0};
    for (unsigned frame = 0; frame < 5; frame++) for (unsigned stripe = 0; stripe < 2; stripe++) {
        b.video[0] = (struct stream_media_video){1 + frame, 1 + 16667 * frame, 12, 0, 12,
            frame == 0 ? STREAM_MEDIA_KEY : 0, expected_video, stripe};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    }
    int64_t first = -2;
    CHECK(stream_media_cursor_seek_track(f.cursor, STREAM_MEDIA_TRACK_AUDIO, 1, &first) == STREAM_WAIT && first == -2);
    b.video_count = 0; b.audio_count = 2;
    for (unsigned i = 0; i < b.audio_count; i++)
        b.audio[i] = (struct stream_media_audio){300097 + 1250 * i, sizeof(audio), STREAM_MEDIA_LC3PLUS_SAMPLES, audio};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_seek_track(f.cursor, STREAM_MEDIA_TRACK_AUDIO, 1, &first) == STREAM_OK && first == 300097);
    struct stream_media_packet packet;
    int result = stream_media_cursor_read(f.cursor, 300097, 0, 40000, &packet);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "startup audio fixture seek_pts=1 expected_first=300097 read_result=%d", result);
    CHECK(result == STREAM_OK && packet.kind == STREAM_MEDIA_READ_AUDIO && packet.audio.pts_us == 300097);
    CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_OK && packet.video.pts_us == 1);
    CHECK(packet.ready_mono && !packet.ready_unix && !packet.video.timing.present && packet.first_seq == packet.last_seq);
    CHECK(stream_media_cursor_seek_track(f.cursor, STREAM_MEDIA_TRACK_AUDIO, 400000, &first) == STREAM_WAIT && first == 300097);
    stream_media_store_finish(f.store);
    CHECK(stream_media_cursor_seek_track(f.cursor, STREAM_MEDIA_TRACK_AUDIO, 400000, &first) == STREAM_OK && first == -1);
    media_fixture_close(&f);
}

static void test_latency_metadata(void) {
    struct media_fixture f; media_fixture_open(&f);
    struct stream_media_block b = {.format = {64, 64, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1}, .video_count = 1};
    b.video[0] = (struct stream_media_video){1, 1000000, 16, 0, 8, STREAM_MEDIA_KEY, expected_video, 0,
        {1700000000000000, 1250, 500, 300, 600, 0, 1}};
    uint8_t bytes[128]; size_t length = 0;
    CHECK(stream_media_encode(&b, bytes, sizeof(bytes), &length) == STREAM_OK);
    CHECK(length == STREAM_MEDIA_HEADER_SIZE + STREAM_MEDIA_VIDEO_SIZE + STREAM_MEDIA_TIMING_SIZE + 8);
    CHECK(stream_media_encode(&b, bytes, length - 1, &length) == STREAM_ERR_ARGUMENT);
    unsigned flag = STREAM_MEDIA_HEADER_SIZE + 30;
    struct stream_media_block out;
    stream_write_be(bytes + STREAM_MEDIA_HEADER_SIZE + STREAM_MEDIA_VIDEO_SIZE + 12, STREAM_LATENCY_LIMIT_US + 1, 4);
    CHECK(stream_media_parse(bytes, length, &out) == STREAM_OK && out.invalid_timing == 1 && !out.video[0].timing.present);
    CHECK(out.video[0].length == 8 && !memcmp(out.video[0].data, expected_video, 8));
    bytes[flag] = 0; CHECK(stream_media_parse(bytes, length, &out) == STREAM_ERR_FORMAT);
    bytes[flag] = 2; CHECK(stream_media_parse(bytes, length, &out) == STREAM_ERR_FORMAT);
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    b.video[0].offset = 8; b.video[0].data += 8; b.video[0].timing.pack = 1700; b.video[0].timing.packed_unix += 1100;
    b.audio_count = 1;
    b.audio[0] = (struct stream_media_audio){1000000, 3, 960, (const uint8_t *)"ops",
        {0, STREAM_LATENCY_NO_CAPTURE, 1000, 125, 500, 312, 1}, 1};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    struct stream_media_packet packet;
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, 20000, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_VIDEO);
    CHECK(packet.video.timing.present && packet.video.timing.pack == 1700 && packet.ready_mono && !packet.ready_unix);
    CHECK(packet.last_seq == packet.first_seq + 1);
    CHECK(packet.received_mono && packet.received_mono <= packet.ready_mono);
    CHECK(packet.video.length == 16 && !memcmp(packet.video.data, expected_video, 16));
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, 20000, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_AUDIO);
    CHECK(packet.audio.timing.present && packet.audio.timing.shift == 312 && packet.audio.timing.capture == STREAM_LATENCY_NO_CAPTURE);
    CHECK(packet.audio.vad_active == 1);
    b.video_count = 0; b.audio[0].pts_us += 20000; b.audio[0].timing = (struct stream_latency_wire){0};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 0, 40000, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_AUDIO);
    CHECK(packet.audio.pts_us == 1020000 && !packet.audio.timing.present && packet.ready_mono && !packet.ready_unix);
    media_fixture_close(&f);
}

static void test_link_telemetry_wire(void) {
    uint8_t bytes[1 + 2 * STREAM_TELEMETRY_ROW_SIZE];
    struct stream_telemetry sent = {.count = 2}, received;
    sent.rows[0] = (struct stream_telemetry_row){.node.ed = {1}, .sample = 1, .rtt_min_us = 2900, .rtt_max_us = 11000,
        .jitter_us = 1300, .loss_permille = 27,
        .flags = STREAM_TELEMETRY_JITTER | STREAM_TELEMETRY_ORDER_KNOWN | STREAM_TELEMETRY_LOSS};
    sent.rows[1] = (struct stream_telemetry_row){.node.ed = {2}, .sample = 2, .rtt_min_us = 18000, .rtt_max_us = 18000,
        .flags = STREAM_TELEMETRY_JITTER | STREAM_TELEMETRY_ORDER_KNOWN | STREAM_TELEMETRY_ORDERED | STREAM_TELEMETRY_LOSS};
    CHECK(stream_telemetry_write(bytes, &sent) == sizeof(bytes));
    CHECK(stream_telemetry_read(bytes, sizeof(bytes), &received) == STREAM_OK);
    CHECK(received.count == 2 && received.rows[0].rtt_min_us == 2900 && received.rows[0].rtt_max_us == 11000);
    CHECK(received.rows[0].jitter_us == 1300 && received.rows[0].loss_permille == 27 && received.rows[0].flags == sent.rows[0].flags);
    CHECK(!received.rows[1].jitter_us && !received.rows[1].loss_permille && received.rows[1].flags == sent.rows[1].flags);
    CHECK(stream_telemetry_read(bytes, sizeof(bytes) - 1, &received) == STREAM_ERR_FORMAT);
    bytes[57] |= STREAM_TELEMETRY_ORDERED; bytes[57] &= ~STREAM_TELEMETRY_ORDER_KNOWN;
    CHECK(stream_telemetry_read(bytes, sizeof(bytes), &received) == STREAM_ERR_FORMAT);
}

/* Размер и кодек внутри revision и аудио внутри эпохи неизменны; регрессия live revision запрещена. */
static void test_format_conflicts(void) {
    for (unsigned conflict = 0; conflict < 4; conflict++) {
        struct media_fixture f; media_fixture_open(&f);
        struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 2},
            .video_count = 1};
        b.video[0] = (struct stream_media_video){1, 1000000, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        if (conflict == 0) b.format.revision = 1;
        else if (conflict == 1) b.format.width++;
        else { b.format.revision++; b.format.audio_codec = conflict == 2 ? STREAM_MEDIA_OPUS : 0; }
        b.video[0].frame_id++; b.video[0].pts_us += 40000;
        CHECK(media_fixture_feed(&f, &b) == STREAM_ERR_CONFLICT);
        media_fixture_close(&f);
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS media store: revision regression, conflicting video and changed/removed audio rejected");
}

/* Аудио между фрагментами не влияет на угол кадра. Попытка довернуть сам фрагмент недопустима. */
static void test_frame_rotation(void) {
    struct media_fixture f; media_fixture_open(&f);
    struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1},
        .video_count = 1, .audio_count = 1};
    b.video[0] = (struct stream_media_video){1, 0, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
    b.audio[0] = (struct stream_media_audio){0, 3, 960, (const uint8_t *)"ops"};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    struct stream_media_packet packet;
    CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_OK && packet.format.rotation == 0);
    b.audio_count = 0; b.format.rotation = 90;
    b.video[0] = (struct stream_media_video){2, 40000, 12, 0, 6, 0, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    b.video_count = 0; b.audio_count = 1; b.audio[0].pts_us = 20000; b.format.rotation = 0;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    b.video_count = 1; b.audio_count = 0; b.format.rotation = 90;
    b.video[0].offset = 6; b.video[0].data = expected_video + 6;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 0, 1, -1, &packet) == STREAM_OK && packet.video.frame_id == 2);
    CHECK(packet.format.rotation == 90 && packet.format.revision == 1 && !packet.video.flags);
    CHECK(stream_media_cursor_read(f.cursor, 0, 0, 0, &packet) == STREAM_OK && packet.audio.pts_us == 0);
    CHECK(stream_media_cursor_read(f.cursor, 20000, 0, 0, &packet) == STREAM_OK && packet.audio.pts_us == 20000);
    b.video[0] = (struct stream_media_video){3, 80000, 12, 0, 6, 0, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    b.video[0].offset = 6; b.video[0].data = expected_video + 6; b.format.rotation = 180;
    CHECK(media_fixture_feed(&f, &b) == STREAM_ERR_CONFLICT);
    media_fixture_close(&f);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS rotation on fragmented delta with uninterrupted audio, rejected turn inside frame");
}

/* Новая revision начинается с целого KEY; аудио и отстающий reader сохраняют собственные позиции. */
static void test_revision_transition(void) {
    struct media_fixture f; media_fixture_open(&f);
    struct stream_media_block b = {.format = {1280, 720, 90, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1},
        .video_count = 1, .audio_count = 1};
    b.video[0] = (struct stream_media_video){1, 1000000, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
    b.audio[0] = (struct stream_media_audio){1000000, 3, 960, (const uint8_t *)"ops"};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    struct stream_media_packet packet; struct stream_media_status status; struct stream_media_cursor *slow = NULL;
    CHECK(stream_media_cursor_create(&slow, f.store, STREAM_MEDIA_TRACK_VIDEO) == STREAM_OK);
    CHECK(stream_media_cursor_status(slow, &status) == STREAM_OK && status.initialized);
    CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_OK && packet.format.revision == 1);
    b.audio_count = 0;
    b.video[0] = (struct stream_media_video){2, 1040000, 12, 0, 6, 0, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet) == STREAM_WAIT);
    b.format = (struct stream_media_format){1920, 1080, 270, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 2};
    b.video[0] = (struct stream_media_video){3, 1080000, 12, 0, 12, 0, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_status(f.cursor, &status) == STREAM_OK && status.video_us == 1000000);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet) == STREAM_WAIT);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 0, 0, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_AUDIO);
    CHECK(packet.audio.pts_us == 1000000 && packet.format.audio_codec == STREAM_MEDIA_OPUS_STEREO);
    b.video_count = 0; b.audio_count = 1; b.audio[0].pts_us = 1020000;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1020000, 0, 0, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_AUDIO);
    CHECK(packet.audio.pts_us == 1020000);
    b.video_count = 1; b.audio_count = 0;
    b.video[0] = (struct stream_media_video){4, 1120000, 12, 0, 6, STREAM_MEDIA_KEY, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet) == STREAM_WAIT);
    b.video[0].offset = 6; b.video[0].data = expected_video + 6;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_VIDEO);
    CHECK(packet.format.revision == 2 && packet.video.frame_id == 4 && packet.video.flags == STREAM_MEDIA_KEY);
    CHECK(packet.video.length == 12 && !memcmp(packet.video.data, expected_video, 12));
    CHECK(stream_media_cursor_read(slow, -1, 1, -1, &packet) == STREAM_OK && packet.format.revision == 1);
    CHECK(stream_media_cursor_read(slow, 1000000, 1, -1, &packet) == STREAM_OK && packet.format.revision == 2);
    CHECK(packet.video.frame_id == 4);
    /* Полный KEY новой конфигурации выдаётся сразу, без таймера и искусственной задержки. */
    b.format.revision = 3; b.video[0] = (struct stream_media_video){5, 1160000, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_cursor_read(f.cursor, 1120000, 1, -1, &packet) == STREAM_OK && packet.format.revision == 3);
    CHECK(packet.video.frame_id == 5 && packet.video.flags == STREAM_MEDIA_KEY);
    stream_media_cursor_destroy(slow);
    media_fixture_close(&f);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS cursor revisions: missing/fragmented KEY, immediate complete KEY, independent audio and history");
}

/* Пропущенный блок, нарушенные фрагменты и вытеснение запрещают P-кадры до нового целого KEY. */
static void test_cursor_key_recovery(void) {
    for (unsigned failure = 0; failure < 3; failure++) {
        struct media_fixture f; media_fixture_open(&f);
        struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, 0, 1}, .video_count = 1};
        b.video[0] = (struct stream_media_video){1, 1000000, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        struct stream_media_packet packet;
        CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_OK);
        b.video[0] = (struct stream_media_video){2, 1040000, 12, 0, 6, 0, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet) == STREAM_WAIT);
        if (failure == 0) { stream_media_store_gap(f.store, f.seq, f.seq); f.seq++; }
        else if (failure == 1) {
            b.video[0].offset = 5; b.video[0].data = expected_video + 5;
            CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        } else {
            for (unsigned i = 0; i < 48; i++) {
                b.video[0] = (struct stream_media_video){3 + i, 1080000 + i * 40000, 12, 0, 12, 0, expected_video};
                CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
            }
        }
        int result = stream_media_cursor_read(f.cursor, 1000000, 1, -1, &packet);
        CHECK(result == (failure == 2 ? STREAM_EXPIRED : STREAM_GAP));
        stream_media_cursor_reset(f.cursor);
        b.video[0] = (struct stream_media_video){100, 4000000, 12, 0, 12, 0, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_WAIT);
        b.video[0] = (struct stream_media_video){101, 4040000, 12, 0, 6, STREAM_MEDIA_KEY, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_WAIT);
        b.video[0].offset = 6; b.video[0].data = expected_video + 6;
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &packet) == STREAM_OK && packet.kind == STREAM_MEDIA_READ_VIDEO);
        CHECK(packet.video.frame_id == 101 && packet.video.flags == STREAM_MEDIA_KEY && packet.video.length == 12);
        CHECK(!memcmp(packet.video.data, expected_video, 12));
        media_fixture_close(&f);
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS cursor recovery: GAP, fragment discontinuity and expiry resume only from a complete KEY");
}

/* Объявлять можно только целый сохранённый KEY; незавершённый новый кадр не заменяет предыдущую точку старта. */
static void test_recovery_positions(void) {
    struct media_fixture f; media_fixture_open(&f);
    struct stream_media_recovery position;
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && !position.key_valid && position.last_seq == UINT64_MAX);
    CHECK(position.video_us == -1 && position.key_us == -1);
    struct stream_media_block b = {.format = {64, 64, 0, STREAM_MEDIA_H264, 0, 1}, .video_count = 1};
    b.video[0] = (struct stream_media_video){1, 0, 12, 0, 6, STREAM_MEDIA_KEY, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && !position.key_valid && position.last_seq == 0);
    CHECK(position.video_us == -1 && position.key_us == -1);
    b.video[0].offset = 6; b.video[0].data = expected_video + 6;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && position.key_valid);
    CHECK(position.key_seq == 0 && position.key_last_seq == 1 && position.last_seq == 1);
    CHECK(position.video_us == 0 && position.key_us == 0);
    b.video[0] = (struct stream_media_video){2, 40000, 12, 0, 6, STREAM_MEDIA_KEY, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && position.key_valid);
    CHECK(position.key_seq == 0 && position.key_last_seq == 1 && position.last_seq == 2);
    CHECK(position.video_us == 0 && position.key_us == 0);
    b.video[0].offset = 6; b.video[0].data = expected_video + 6;
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && position.key_seq == 2 && position.key_last_seq == 3);
    CHECK(position.video_us == 40000 && position.key_us == 40000);
    for (unsigned i = 0; i < 48; i++) {
        b.video[0] = (struct stream_media_video){3 + i, 80000 + i * 40000, 12, 0, 12, 0, expected_video};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    }
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && !position.key_valid && position.last_seq == f.seq - 1);
    CHECK(position.video_us == 1960000 && position.key_us == -1);
    b.video[0] = (struct stream_media_video){100, 4000000, 12, 0, 12, STREAM_MEDIA_KEY, expected_video};
    CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && position.key_valid && position.key_seq == f.seq - 1);
    stream_media_store_gap(f.store, f.seq, f.seq);
    CHECK(stream_media_store_recovery(f.store, &position) == STREAM_OK && !position.key_valid && position.last_seq == f.seq);
    media_fixture_close(&f);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS recovery positions: complete/fragmented KEY, retained previous KEY, eviction and GAP");
}

/* Ранний выход полосы, общий KEY и восстановление по последовательным KEY после пропуска. */
static void test_stripes(void) {
    static uint8_t large[16000];
    for (unsigned n = 1; n <= STREAM_MEDIA_STRIPES_MAX; n++) {
        struct media_fixture f; media_fixture_open_mode(&f, 1);
        struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, 0, 1, n, {192, 368, 544}}, .video_count = 1};
        for (unsigned i = n - 1; i < 3; i++) b.format.stripe_y[i] = 0;
        CHECK(stream_media_layout_valid(&b.format));
        b.format.stripe_y[0]++;
        CHECK(!stream_media_layout_valid(&b.format));
        b.format.stripe_y[0]--;

        struct stream_media_recovery recovery;
        struct stream_media_packet out;
        struct stream_media_status status;
        for (unsigned i = 0; i < n; i++) {
            b.video[0] = (struct stream_media_video){1, 0, 12, 0, 12, STREAM_MEDIA_KEY, large, i};
            CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
            CHECK(stream_media_store_recovery(f.store, &recovery) == STREAM_OK && recovery.key_valid == (i + 1 == n));
        }
        for (unsigned i = 0; i < n; i++) {
            CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &out) == STREAM_OK);
            CHECK(out.video.frame_id == 1 && out.video.stripe == i && out.format.stripes == n);
        }

        b.format.rotation = 90;
        b.video[0] = (struct stream_media_video){2, 33333, sizeof(large), 0, 12000, 0, large, 0};
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, 0, 1, -1, &out) == STREAM_WAIT);
        b.video[0].offset = 12000; b.video[0].length = sizeof(large) - 12000; b.video[0].data = large + 12000;
        CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
        CHECK(stream_media_cursor_read(f.cursor, 0, 1, -1, &out) == STREAM_OK);
        CHECK(out.format.rotation == 90 && out.format.revision == 1);
        CHECK(out.video.frame_id == 2 && !out.video.stripe && out.video.length == sizeof(large));
        CHECK(stream_media_cursor_status(f.cursor, &status) == STREAM_OK && status.video_us == (n == 1 ? 33333 : 0));

        if (n > 1) {
            b.format.rotation = 270;
            // Первая полоса кадра 2 уже выдана декодеру. Новый P продолжает обе цепочки без GAP и повторного KEY.
            for (unsigned i = 0; i < n; ++i) {
                b.video[0] = (struct stream_media_video){3, 50000, 12, 0, 12, i ? 0 : STREAM_MEDIA_ABORT_PREVIOUS, large, i};
                CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
                CHECK(stream_media_cursor_read(f.cursor, 0, 1, -1, &out) == STREAM_OK);
                CHECK(out.format.rotation == 270 && out.format.revision == 1);
                CHECK(out.video.frame_id == 3 && out.video.stripe == i && out.video.flags == b.video[0].flags);
            }
            CHECK(stream_media_cursor_status(f.cursor, &status) == STREAM_OK && status.video_us == 50000);
            CHECK(stream_media_store_recovery(f.store, &recovery) == STREAM_OK && recovery.key_valid && recovery.key_us == 0);
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS ABORT_PREVIOUS stripes=%u partial=2 next_delta=3 previous_key_preserved=1", n);
        }

        stream_media_store_gap(f.store, f.seq, f.seq); f.seq++;
        CHECK(stream_media_cursor_read(f.cursor, 0, 1, -1, &out) == STREAM_GAP);
        stream_media_cursor_reset(f.cursor);
        uint64_t first = f.seq;
        for (unsigned step = 0; step <= n; step++) {
            uint64_t id = 3 + step, pts = 66666 + step * 250000;
            const unsigned key_stripe = (step + 1) % n;
            for (unsigned i = 0; i < n; i++) {
                b.video[0] = (struct stream_media_video){id, pts, 12, 0, 12, i == key_stripe ? STREAM_MEDIA_KEY : 0, large, i};
                CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
            }
            CHECK(stream_media_store_recovery(f.store, &recovery) == STREAM_OK);
            CHECK(recovery.key_valid == (step >= n - 1));
            if (step < n - 1) CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &out) == STREAM_WAIT);
            else CHECK(recovery.key_seq == first + (step == n ? n : 0) && recovery.key_last_seq == f.seq - 1 && recovery.key_us == (int64_t)pts);
        }
        CHECK(stream_media_cursor_status(f.cursor, &status) == STREAM_OK && status.initialized && status.start_us == recovery.key_us);
        for (unsigned step = 1; step <= n; step++) for (unsigned i = 0; i < n; i++) {
            CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &out) == STREAM_OK);
            CHECK(out.video.frame_id == 3 + step && out.video.stripe == i && !!(out.video.flags & STREAM_MEDIA_KEY) == (i == (step + 1) % n));
        }
        media_fixture_close(&f);

        media_fixture_open_mode(&f, 1);
        b.format.video_codec = STREAM_MEDIA_VP9;
        CHECK(stream_media_layout_valid(&b.format));
        b.format.video_codec = STREAM_MEDIA_AV1;
        CHECK(stream_media_layout_valid(&b.format));
        b.format.video_codec = STREAM_MEDIA_H266;
        CHECK(!stream_media_layout_valid(&b.format));
        b.format.video_codec = STREAM_MEDIA_H265;
        CHECK(stream_media_layout_valid(&b.format));
        for (unsigned frame = 1; frame <= 2; ++frame) {
            if (frame == 2) { stream_media_store_gap(f.store, f.seq, f.seq); ++f.seq; stream_media_cursor_reset(f.cursor); }
            const uint64_t key_seq = f.seq;
            for (unsigned i = 0; i < n; ++i) {
                b.video[0] = (struct stream_media_video){frame, 33333 * frame, 12, 0, 12, STREAM_MEDIA_KEY, large, i};
                CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
                CHECK(stream_media_store_recovery(f.store, &recovery) == STREAM_OK && recovery.key_valid == (i + 1 == n));
            }
            CHECK(recovery.key_seq == key_seq && recovery.key_last_seq == f.seq - 1);
            for (unsigned i = 0; i < n; ++i) {
                CHECK(stream_media_cursor_read(f.cursor, -1, 1, -1, &out) == STREAM_OK);
                CHECK(out.format.video_codec == STREAM_MEDIA_H265 && out.video.frame_id == frame && out.video.stripe == i);
            }
        }
        media_fixture_close(&f);
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS direct media: 1/2/3/4 stripes, early output and recovery after GAP (AVC rolling keys, HEVC full IDRs)");
}

static void test_frame_marks(void) {
    struct media_fixture f; media_fixture_open_mode(&f, 1);
    struct stream_frame_meter *meter = stream_frame_meter_create();
    CHECK(meter); stream_frame_meter_retain(meter); stream_media_store_set_frame_meter(f.store, meter);
    struct stream_media_block b = {.format = {1280, 720, 0, STREAM_MEDIA_H264, 0, 1, 4, {192, 368, 544}}, .video_count = 1};
    for (unsigned frame = 0; frame < 3; ++frame) {
        for (unsigned stripe = 0; stripe < 4; ++stripe) {
            const int key = frame == 0 || (frame == 1 && stripe == 2);
            b.video[0] = (struct stream_media_video){1 + frame, 16667 * frame, 12, 0, 12, key ? STREAM_MEDIA_KEY : 0, expected_video, stripe};
            CHECK(media_fixture_feed(&f, &b) == STREAM_OK);
            CHECK(stream_frame_meter_tail(meter) == frame + (stripe == 3));
        }
    }
    stream_media_store_gap(f.store, f.seq, f.seq);
    uint64_t cursor = 0, lost = 0;
    struct stream_frame_mark marks[4];
    CHECK(stream_frame_meter_read(meter, &cursor, UINT64_MAX, marks, 4, &lost) == 4 && !lost);
    CHECK(marks[0].id == 1 && marks[0].kind == STREAM_FRAME_KEY && marks[0].at);
    CHECK(marks[1].id == 2 && marks[1].kind == STREAM_FRAME_STRIPE_KEY && marks[1].pts == 16667);
    CHECK(marks[2].id == 3 && marks[2].kind == STREAM_FRAME_DELTA && marks[2].generation == marks[0].generation);
    CHECK(!marks[3].id && marks[3].generation == marks[2].generation + 1);
    media_fixture_close(&f); stream_frame_meter_release(meter); stream_frame_meter_release(meter);
}

int main(int argc, char **argv) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO);
    /* Усечения проверяются массово; ожидаемые отказы не загромождают диагностический лог. */
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DISABLED);
    size_t before = u_get_allocated_count();
    for (unsigned i = 0; i < sizeof(expected_video); i++) expected_video[i] = (uint8_t)(i * 31 + 7);
    if (argc == 2 && !strcmp(argv[1], "--revision-transition")) {
        debug_set_level(DEBUG_LEVEL_ERROR); debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        test_revision_transition(); test_frame_rotation(); test_cursor_key_recovery();
    } else if (argc == 2 && !strcmp(argv[1], "--audio-seek")) {
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
        test_later_audio_seek();
    } else {
        CHECK(argc == 1);
        test_media(); test_batches(); test_stereo(); test_codecs(); test_latency_metadata(); test_link_telemetry_wire();
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
        test_revision_transition(); test_frame_rotation(); test_cursor_key_recovery(); test_format_conflicts();
        test_recovery_positions(); test_stripes(); test_frame_marks(); test_later_audio_seek();
    }
    CHECK(u_get_allocated_count() == before);
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "PASS stream_media: protocol, FEC, frame recovery, boundaries, no leaks");
    return 0;
}
