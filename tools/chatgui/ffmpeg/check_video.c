// Проверяем доступные в загруженных библиотеках компоненты до сборки и упаковки VibeChat.
#include <stdio.h>
#include <stdlib.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

static int missing(const void *component, const char *name) {
    if (component) return 0;
    fprintf(stderr, "[FFmpeg] ERROR: VibeChat requires %s\n", name);
    return 1;
}

int main(void) {
    int errors = 0;
    errors += missing(av_guess_format("mp4", NULL, NULL), "MP4 muxer");
    errors += missing(av_find_input_format("mov"), "MOV/MP4 demuxer");
    errors += missing(avcodec_find_encoder_by_name("libx264"), "libx264 encoder");
    errors += missing(avcodec_find_encoder_by_name("libvpx-vp9"), "libvpx-vp9 encoder");
    errors += missing(avcodec_find_encoder_by_name("libaom-av1"), "libaom-av1 encoder");
    errors += missing(avcodec_find_decoder(AV_CODEC_ID_VP9), "VP9 decoder");
    if (!avcodec_find_decoder_by_name("libdav1d"))
        errors += missing(avcodec_find_decoder_by_name("libaom-av1"), "AV1 software decoder (libdav1d or libaom-av1)");
    errors += missing(avcodec_find_encoder(AV_CODEC_ID_AAC), "AAC encoder");
    errors += missing(avcodec_find_decoder(AV_CODEC_ID_H264), "H.264 decoder");
    errors += missing(avcodec_find_decoder(AV_CODEC_ID_AAC), "AAC decoder");
    errors += missing(avcodec_find_encoder(AV_CODEC_ID_MJPEG), "MJPEG encoder for previews");
    errors += missing(av_guess_format("matroska", NULL, NULL), "Matroska muxer for recording");
    if (errors) {
        fprintf(stderr, "[FFmpeg] ERROR: %d missing components. Rebuild FFmpeg with tools/chatgui/ffmpeg/build_ffmpeg.sh or replace the libraries.\n",
                errors);
        return EXIT_FAILURE;
    }
    puts("[FFmpeg] Video checks passed: MP4 input/output, libx264, H.264 decoding, VP9 and AV1, AAC encoding/decoding, MJPEG and Matroska");
    return EXIT_SUCCESS;
}
