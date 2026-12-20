/* Выбор программного декодера для плеера и проверки KEY при открытии полос.
 * Для AV1 нативный av1 требует аппаратного устройства. Возвращает заимствованный codec или nullptr. */
#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
}

inline const AVCodec* streamSoftwareDecoder(AVCodecID id) {
    if (id != AV_CODEC_ID_AV1) return avcodec_find_decoder(id);
    if (const auto* dav1d = avcodec_find_decoder_by_name("libdav1d")) return dav1d;
    return avcodec_find_decoder_by_name("libaom-av1");
}
