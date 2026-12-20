#include <string.h>
#include "../../lib/debug_config.h"
#include "stream_media.h"

static int timing_valid(const struct stream_latency_wire *t) {
    return !t->present || (t->present == 1 && t->packed_unix <= INT64_MAX
        && (t->capture == STREAM_LATENCY_NO_CAPTURE || t->capture <= STREAM_LATENCY_LIMIT_US)
        && t->wait <= STREAM_LATENCY_LIMIT_US && t->process <= STREAM_LATENCY_LIMIT_US && t->pack <= STREAM_LATENCY_LIMIT_US
        && (t->shift == STREAM_LATENCY_NO_SHIFT || t->shift < 48000));
}

static void timing_write(uint8_t *p, const struct stream_latency_wire *t) {
    stream_write_be(p, t->packed_unix, 8);
    stream_write_be(p + 8, t->capture, 4); stream_write_be(p + 12, t->wait, 4);
    stream_write_be(p + 16, t->process, 4); stream_write_be(p + 20, t->pack, 4);
    stream_write_be(p + 24, t->shift, 2);
}

static struct stream_latency_wire timing_read(const uint8_t *p, int video, unsigned *invalid) {
    struct stream_latency_wire t = {stream_read_be(p, 8), stream_read_be(p + 8, 4), stream_read_be(p + 12, 4),
        stream_read_be(p + 16, 4), stream_read_be(p + 20, 4), stream_read_be(p + 24, 2), 1};
    if (timing_valid(&t) && (!video || !t.shift)) return t;
    ++*invalid;
    return (struct stream_latency_wire){0};
}

int stream_media_layout_valid(const struct stream_media_format *f) {
    if (!f || (f->stripes && (f->stripes > STREAM_MEDIA_STRIPES_MAX
        || (f->video_codec < STREAM_MEDIA_H264 || f->video_codec > STREAM_MEDIA_AV1)
        || f->width < 16 || f->height < 16 || (f->width | f->height) % 2))) return 0;
    unsigned y = 0;
    for (unsigned i = 0; i < STREAM_MEDIA_STRIPES_MAX - 1; i++) {
        unsigned next = f->stripe_y[i];
        if (i + 1 >= f->stripes) {
            if (next) return 0;
        } else {
            if (next % 2 || next < y + 16 || next + 16 > f->height) return 0;
            y = next;
        }
    }
    return 1;
}

int stream_media_same_layout(const struct stream_media_format *a, const struct stream_media_format *b) {
    return a->stripes == b->stripes && !memcmp(a->stripe_y, b->stripe_y, sizeof(a->stripe_y));
}

/* Проверить весь набор описаний до чтения payload или выделения памяти под кадр. */
static int media_validate(const struct stream_media_block *b, size_t *video_size, size_t *audio_size, uint32_t *first) {
    if (!b || b->video_count > STREAM_MEDIA_MAX_ENTRIES || b->audio_count > STREAM_MEDIA_MAX_ENTRIES
        || !b->format.revision || (!b->video_count && !b->audio_count)
        || b->format.video_codec < STREAM_MEDIA_H264 || b->format.video_codec > STREAM_MEDIA_H266
        || !stream_media_layout_valid(&b->format) || b->format.audio_codec > STREAM_MEDIA_LC3PLUS_STEREO
        || (b->format.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO && !b->format.stripes) || !b->format.width || b->format.width > 4096
        || !b->format.height || b->format.height > 4096 || b->format.rotation > 270 || b->format.rotation % 90) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media format/count invalid present=%d video=%u audio=%u codecs=%u/%u dimensions=%ux%u rotation=%u",
                    b != NULL, b ? b->video_count : 0, b ? b->audio_count : 0, b ? b->format.video_codec : 0,
                    b ? b->format.audio_codec : 0, b ? b->format.width : 0, b ? b->format.height : 0, b ? b->format.rotation : 0);
        return STREAM_ERR_FORMAT;
    }
    *video_size = *audio_size = 0; *first = UINT32_MAX;
    for (unsigned i = 0; i < b->video_count; i++) {
        const struct stream_media_video *v = &b->video[i];
        if (!v->data || !v->frame_id || !v->frame_size || v->frame_size > STREAM_MEDIA_MAX_FRAME || !v->length
            || v->offset >= v->frame_size || v->length > v->frame_size - v->offset
            || (v->flags & ~(STREAM_MEDIA_KEY | STREAM_MEDIA_ABORT_PREVIOUS))
            || ((v->flags & STREAM_MEDIA_ABORT_PREVIOUS) && (b->format.stripes < 2 || v->stripe))
            || v->stripe >= (b->format.stripes ? b->format.stripes : 1) || v->pts_us > INT64_MAX || v->length > STREAM_MEDIA_MAX_BLOCK - *video_size
            || !timing_valid(&v->timing) || (v->timing.present && v->timing.shift)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media video invalid entry=%u id=%llu offset=%u length=%u frame=%u flags=%u",
                        i, (unsigned long long)v->frame_id, v->offset, v->length, v->frame_size, v->flags);
            return STREAM_ERR_FORMAT;
        }
        if (i) {
            const struct stream_media_video *p = &b->video[i - 1];
            int same = p->frame_id == v->frame_id;
            int same_stripe = same && p->stripe == v->stripe;
            int previous_done = p->offset + p->length == p->frame_size;
            if ((same && v->pts_us != p->pts_us)
                || (same_stripe && (v->offset != p->offset + p->length || v->frame_size != p->frame_size || v->flags != p->flags))
                || (same && !same_stripe && (!previous_done || v->offset || v->stripe != p->stripe + 1))
                || (!same && (!previous_done || !stream_media_last_stripe(&b->format, p->stripe)
                    || v->frame_id <= p->frame_id || v->offset || v->stripe || v->pts_us <= p->pts_us))) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media video order invalid entry=%u frame=%llu/%llu offset=%u/%u pts=%llu/%llu",
                            i, (unsigned long long)p->frame_id, (unsigned long long)v->frame_id, p->offset + p->length, v->offset,
                            (unsigned long long)p->pts_us, (unsigned long long)v->pts_us);
                return STREAM_ERR_FORMAT;
            }
        }
        if (!v->offset && !v->stripe && *first == UINT32_MAX) *first = (uint32_t)*video_size;
        *video_size += v->length;
    }
    for (unsigned i = 0; i < b->audio_count; i++) {
        const struct stream_media_audio *a = &b->audio[i];
        unsigned samples = stream_media_audio_samples(b->format.audio_codec);
        if (!samples || !a->data || !a->length || a->length > STREAM_MEDIA_MAX_OPUS
            || (b->format.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO && !stream_media_lc3plus_bytes_valid(a->length))
            || a->samples != samples || a->pts_us > INT64_MAX || a->vad_active > 1 || !timing_valid(&a->timing)
            || (i && a->pts_us <= b->audio[i - 1].pts_us)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media audio invalid entry=%u length=%u samples=%u vad=%u", i, a->length, a->samples, a->vad_active);
            return STREAM_ERR_FORMAT;
        }
        *audio_size += a->length;
    }
    return STREAM_OK;
}

/* Канонический header и последовательные payload-области исключают перекрытия фрагментов. */
int stream_media_encode(const struct stream_media_block *b, uint8_t *output, size_t capacity, size_t *length) {
    size_t video_size, audio_size; uint32_t first;
    if (!output || !length) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media encode missing output"); return STREAM_ERR_ARGUMENT; }
    int result = media_validate(b, &video_size, &audio_size, &first);
    if (result != STREAM_OK) return result;
    size_t base = STREAM_MEDIA_HEADER_SIZE;
    size_t timing = base + b->video_count * STREAM_MEDIA_VIDEO_SIZE + b->audio_count * STREAM_MEDIA_AUDIO_SIZE;
    size_t header = timing;
    for (unsigned i = 0; i < b->video_count; i++) header += b->video[i].timing.present * STREAM_MEDIA_TIMING_SIZE;
    for (unsigned i = 0; i < b->audio_count; i++) header += b->audio[i].timing.present * STREAM_MEDIA_TIMING_SIZE;
    size_t total = header + video_size + audio_size;
    if (total > capacity || total > STREAM_MEDIA_MAX_BLOCK) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media encode capacity=%zu needed=%zu", capacity, total); return STREAM_ERR_ARGUMENT;
    }
    memset(output, 0, header);
    memcpy(output, STREAM_MEDIA_MAGIC, 4);
    if (b->format.stripes) {
        output[32] = b->format.stripes;
        for (unsigned i = 0; i < 3; i++) stream_write_be(output + 34 + i * 2, b->format.stripe_y[i], 2);
    }
    output[4] = b->format.video_codec; output[5] = b->format.audio_codec;
    output[6] = (uint8_t)b->video_count; output[7] = (uint8_t)b->audio_count;
    stream_write_be(output + 8, b->format.width, 2); stream_write_be(output + 10, b->format.height, 2);
    stream_write_be(output + 12, b->format.rotation, 2); stream_write_be(output + 14, header, 2);
    stream_write_be(output + 16, video_size, 4); stream_write_be(output + 20, audio_size, 4);
    stream_write_be(output + 24, first, 4); stream_write_be(output + 28, b->format.revision, 4);
    size_t payload = header, entry = base;
    for (unsigned i = 0; i < b->video_count; i++, entry += STREAM_MEDIA_VIDEO_SIZE) {
        const struct stream_media_video *v = &b->video[i];
        stream_write_be(output + entry, v->frame_id, 8); stream_write_be(output + entry + 8, v->pts_us, 8);
        stream_write_be(output + entry + 16, v->frame_size, 4); stream_write_be(output + entry + 20, v->offset, 4);
        stream_write_be(output + entry + 24, v->length, 4); output[entry + 28] = v->flags; output[entry + 29] = v->stripe;
        if (v->timing.present) {
            output[entry + 30] = 1; timing_write(output + timing, &v->timing); timing += STREAM_MEDIA_TIMING_SIZE;
        }
        memcpy(output + payload, v->data, v->length); payload += v->length;
    }
    for (unsigned i = 0; i < b->audio_count; i++, entry += STREAM_MEDIA_AUDIO_SIZE) {
        const struct stream_media_audio *a = &b->audio[i];
        stream_write_be(output + entry, a->pts_us, 8); stream_write_be(output + entry + 8, a->length, 4);
        stream_write_be(output + entry + 12, a->samples, 2);
        output[entry + 15] = a->vad_active;
        if (a->timing.present) {
            output[entry + 14] = 1; timing_write(output + timing, &a->timing); timing += STREAM_MEDIA_TIMING_SIZE;
        }
        memcpy(output + payload, a->data, a->length); payload += a->length;
    }
    *length = total;
    return STREAM_OK;
}

/* Проверить арифметику областей до вычисления указателей, затем валидировать все описания. */
int stream_media_parse(const uint8_t *data, size_t length, struct stream_media_block *out) {
    if (data && out && length >= 32 && length <= STREAM_MEDIA_MAX_BLOCK && !memcmp(data, "uAV", 3)
        && data[3] >= '0' && data[3] <= '9' && data[3] != STREAM_MEDIA_MAGIC[3]) return STREAM_ERR_MEDIA_VERSION;
    if (!data || !out || length < STREAM_MEDIA_HEADER_SIZE || length > STREAM_MEDIA_MAX_BLOCK || memcmp(data, STREAM_MEDIA_MAGIC, 4)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse bad prefix/length=%zu", length); return STREAM_ERR_FORMAT;
    }
    struct stream_media_block b = {.video_count = data[6], .audio_count = data[7]};
    b.format = (struct stream_media_format){(uint16_t)stream_read_be(data + 8, 2), (uint16_t)stream_read_be(data + 10, 2),
        (uint16_t)stream_read_be(data + 12, 2), data[4], data[5], (uint32_t)stream_read_be(data + 28, 4)};
    size_t base = STREAM_MEDIA_HEADER_SIZE;
    if (data[33]) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse invalid layout reserved=%u", data[33]); return STREAM_ERR_FORMAT;
    }
    b.format.stripes = data[32];
    for (unsigned i = 0; i < 3; i++) b.format.stripe_y[i] = (uint16_t)stream_read_be(data + 34 + i * 2, 2);
    size_t timing = base + b.video_count * STREAM_MEDIA_VIDEO_SIZE + b.audio_count * STREAM_MEDIA_AUDIO_SIZE;
    size_t header = (size_t)stream_read_be(data + 14, 2);
    size_t video_size = (size_t)stream_read_be(data + 16, 4), audio_size = (size_t)stream_read_be(data + 20, 4);
    if (b.video_count > STREAM_MEDIA_MAX_ENTRIES || b.audio_count > STREAM_MEDIA_MAX_ENTRIES || header > length
        || timing > header || video_size > length - header || audio_size != length - header - video_size
        || !b.format.revision) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse header/regions invalid length=%zu header=%zu video=%zu audio=%zu",
                    length, header, video_size, audio_size); return STREAM_ERR_FORMAT;
    }
    size_t entry = base, payload = header;
    for (unsigned i = 0; i < b.video_count; i++, entry += STREAM_MEDIA_VIDEO_SIZE) {
        struct stream_media_video *v = &b.video[i];
        *v = (struct stream_media_video){.frame_id = stream_read_be(data + entry, 8), .pts_us = stream_read_be(data + entry + 8, 8),
            .frame_size = (uint32_t)stream_read_be(data + entry + 16, 4), .offset = (uint32_t)stream_read_be(data + entry + 20, 4),
            .length = (uint32_t)stream_read_be(data + entry + 24, 4), .flags = data[entry + 28], .data = data + payload, .stripe = data[entry + 29]};
        if (v->length > header + video_size - payload || data[entry + 30] > 1 || data[entry + 31]
            || (data[entry + 30] && header - timing < STREAM_MEDIA_TIMING_SIZE)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse video bounds/reserved entry=%u", i); return STREAM_ERR_FORMAT;
        }
        if (data[entry + 30]) { v->timing = timing_read(data + timing, 1, &b.invalid_timing); timing += STREAM_MEDIA_TIMING_SIZE; }
        payload += v->length;
    }
    if (payload != header + video_size) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse video size mismatch"); return STREAM_ERR_FORMAT;
    }
    for (unsigned i = 0; i < b.audio_count; i++, entry += STREAM_MEDIA_AUDIO_SIZE) {
        struct stream_media_audio *a = &b.audio[i];
        *a = (struct stream_media_audio){.pts_us = stream_read_be(data + entry, 8),
            .length = (uint32_t)stream_read_be(data + entry + 8, 4), .samples = (uint16_t)stream_read_be(data + entry + 12, 2),
            .data = data + payload, .vad_active = data[entry + 15]};
        if (a->length > length - payload || data[entry + 14] > 1 || a->vad_active > 1
            || (data[entry + 14] && header - timing < STREAM_MEDIA_TIMING_SIZE)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse audio bounds/flags entry=%u timed=%u vad=%u", i, data[entry + 14], a->vad_active);
            return STREAM_ERR_FORMAT;
        }
        if (data[entry + 14]) { a->timing = timing_read(data + timing, 0, &b.invalid_timing); timing += STREAM_MEDIA_TIMING_SIZE; }
        payload += a->length;
    }
    size_t actual_video, actual_audio; uint32_t first;
    int result = media_validate(&b, &actual_video, &actual_audio, &first);
    if (result != STREAM_OK) return result;
    if (timing != header || actual_video != video_size || actual_audio != audio_size || stream_read_be(data + 24, 4) != first) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "media parse payload/first offset mismatch"); return STREAM_ERR_FORMAT;
    }
    b.first_frame_offset = first; *out = b;
    return STREAM_OK;
}

int stream_media_key_parse(const uint8_t *data, size_t length, const uint8_t **config, size_t *config_length,
                           const uint8_t **frame, size_t *frame_length) {
    if (!data || length < 5 || length > STREAM_MEDIA_MAX_FRAME || !config || !config_length || !frame || !frame_length) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "KEY envelope invalid length=%zu", length); return STREAM_ERR_FORMAT;
    }
    size_t n = (size_t)stream_read_be(data, 4);
    if (n > STREAM_MEDIA_MAX_CONFIG || n >= length - 4) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "KEY configuration invalid config=%zu total=%zu", n, length); return STREAM_ERR_FORMAT;
    }
    *config = data + 4; *config_length = n; *frame = data + 4 + n; *frame_length = length - 4 - n;
    return STREAM_OK;
}

