#include <string.h>
#include <lc3plus.h>

#include "../../../lib/debug_config.h"
#include "../../../lib/mem.h"
#include "../../../src/stream/stream_media.h"
#include "android_stream_lc3plus.h"

struct android_lc3 {
    LC3PLUS_Enc *encoder;
    LC3PLUS_Dec *decoder;
};

void android_lc3_destroy(void *state) {
    struct android_lc3 *c = state;
    if (!c) return;
    if (c->encoder && lc3plus_enc_free_memory(c->encoder) != LC3PLUS_OK)
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus encoder release failed");
    if (c->decoder && lc3plus_dec_free_memory(c->decoder) != LC3PLUS_OK)
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus decoder release failed");
    u_free(c->encoder); u_free(c->decoder); u_free(c);
}

void *android_lc3_create(int encode) {
    const int rate = 48000, channels = 2, bitrate = 256000;
    const int size = encode ? lc3plus_enc_get_size(rate, channels) : lc3plus_dec_get_size(rate, channels);
    struct android_lc3 *c = size > 0 ? u_calloc(1, sizeof(*c)) : NULL;
    void *state = c ? u_calloc(1, (size_t)size) : NULL;
    if (!state) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus allocation failed encode=%d size=%d", encode, size);
        u_free(c); return NULL;
    }
    int result = encode ? lc3plus_enc_init(state, rate, channels, 0, NULL)
                        : lc3plus_dec_init(state, rate, channels, LC3PLUS_PLC_ADVANCED, 0);
    if (result != LC3PLUS_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus initialization failed encode=%d result=%d", encode, result);
        u_free(state); u_free(c); return NULL;
    }
    if (encode) {
        c->encoder = state;
        result = lc3plus_enc_set_frame_dms(c->encoder, LC3PLUS_FRAME_DURATION_1p25MS);
        if (!result) result = lc3plus_enc_set_bitrate(c->encoder, bitrate);
    } else {
        c->decoder = state;
        result = lc3plus_dec_set_frame_dms(c->decoder, LC3PLUS_FRAME_DURATION_1p25MS);
    }
    const int samples = result ? 0 : encode ? lc3plus_enc_get_input_samples(c->encoder) : lc3plus_dec_get_output_samples(c->decoder);
    const int bytes = result || !encode ? STREAM_MEDIA_LC3PLUS_BYTES : lc3plus_enc_get_num_bytes(c->encoder);
    if (result || samples != STREAM_MEDIA_LC3PLUS_SAMPLES || bytes != STREAM_MEDIA_LC3PLUS_BYTES) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus profile failed encode=%d result=%d samples=%d bytes=%d", encode, result, samples, bytes);
        android_lc3_destroy(c); return NULL;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "Android LC3plus %s rate=%d channels=%d frame_us=1250 bitrate=%d bytes=%d",
        encode ? "encoder" : "decoder", rate, channels, bitrate, bytes);
    return c;
}

int android_lc3_encode(void *state, const int16_t *pcm, uint8_t *packet) {
    struct android_lc3 *c = state;
    int16_t left[STREAM_MEDIA_LC3PLUS_SAMPLES], right[STREAM_MEDIA_LC3PLUS_SAMPLES], *planes[] = {left, right};
    for (unsigned i = 0; i < STREAM_MEDIA_LC3PLUS_SAMPLES; i++) { left[i] = pcm[2 * i]; right[i] = pcm[2 * i + 1]; }
    int bytes = 0;
    int result = lc3plus_enc16(c->encoder, planes, packet, &bytes, NULL);
    if (result || bytes != STREAM_MEDIA_LC3PLUS_BYTES) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus encode failed result=%d bytes=%d", result, bytes); return -1;
    }
    return bytes;
}

int android_lc3_decode(void *state, const uint8_t *packet, size_t bytes, int16_t *pcm) {
    struct android_lc3 *c = state;
    if (packet ? !stream_media_lc3plus_bytes_valid(bytes) : bytes != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus invalid packet bytes=%zu present=%d", bytes, packet != NULL); return -1;
    }
    uint8_t data[STREAM_MEDIA_LC3PLUS_MAX_BYTES] = {0};
    if (packet) memcpy(data, packet, bytes);
    int16_t left[STREAM_MEDIA_LC3PLUS_SAMPLES], right[STREAM_MEDIA_LC3PLUS_SAMPLES], *planes[] = {left, right};
    int result = lc3plus_dec16(c->decoder, data, (int)bytes, planes, NULL, !packet);
    if (result != LC3PLUS_OK && result != LC3PLUS_DECODE_ERROR) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android LC3plus decode failed result=%d bytes=%zu", result, bytes); return -1;
    }
    if (result == LC3PLUS_DECODE_ERROR && packet) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "Android LC3plus concealed invalid packet");
    for (unsigned i = 0; i < STREAM_MEDIA_LC3PLUS_SAMPLES; i++) { pcm[2 * i] = left[i]; pcm[2 * i + 1] = right[i]; }
    return STREAM_MEDIA_LC3PLUS_SAMPLES;
}
