package org.utunlab.cameragpu;

import android.graphics.ImageFormat;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.util.Log;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.LinkedHashMap;

/** Только контрольный прогон. Сравниваем скачки яркости через стык и внутри полосы по одинаковым PTS. */
final class StripeDecode implements AutoCloseable {
    private final MediaCodec[] decoders;
    private final LinkedHashMap<Long, byte[][]> frames = new LinkedHashMap<>();
    private int complete, dropped;
    private long seam, adjacent, samples;

    private final boolean pulse;

    StripeDecode(int count, boolean pulse) {
        this.pulse = pulse;
        decoders = new MediaCodec[count];
    }

    void open(int lane, MediaFormat format) throws IOException {
        MediaCodec decoder = MediaCodec.createDecoderByType("video/avc");
        decoders[lane] = decoder;
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
        decoder.configure(format, null, null, 0);
        decoder.start();
    }

    void packet(int lane, ByteBuffer bytes, MediaCodec.BufferInfo info) throws IOException {
        MediaCodec decoder = decoders[lane];
        drain(decoder, lane);
        int index = decoder.dequeueInputBuffer(20000);
        if (index < 0) throw new IOException("Stripe decoder stalled lane=" + lane);
        bytes.position(info.offset).limit(info.offset + info.size);
        decoder.getInputBuffer(index).put(bytes);
        decoder.queueInputBuffer(index, 0, info.size, info.presentationTimeUs, 0);
        drain(decoder, lane);
    }

    private void drain(MediaCodec decoder, int lane) throws IOException {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        for (;;) {
            int index = decoder.dequeueOutputBuffer(info, 0);
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) return;
            if (index < 0) continue;
            try (Image image = decoder.getOutputImage(index)) {
                if (image == null || image.getFormat() != ImageFormat.YUV_420_888 || image.getCropRect().width() != 1280)
                    throw new IOException("Invalid decoded stripe lane=" + lane);
                Image.Plane y = image.getPlanes()[0];
                ByteBuffer data = y.getBuffer();
                byte[][] rows = frames.computeIfAbsent(info.presentationTimeUs, key -> new byte[decoders.length][]);
                byte[] edges = rows[lane] = new byte[4 * 1280];
                for (int j = 0; j < 4; j++) {
                    int line = j < 2 ? image.getCropRect().top + j : image.getCropRect().bottom + j - 4;
                    int offset = data.position() + line * y.getRowStride() + image.getCropRect().left;
                    for (int x = 0; x < 1280; x++) edges[j * 1280 + x] = data.get(offset + x);
                }
                if (frames.size() > 32) {
                    frames.remove(frames.keySet().iterator().next());
                    dropped++;
                }
                compare(info.presentationTimeUs, rows);
            } finally {
                decoder.releaseOutputBuffer(index, false);
            }
        }
    }

    private void compare(long pts, byte[][] rows) {
        for (byte[] part : rows) if (part == null) return;
        for (int i = 1; i < rows.length; i++) {
            for (int x = 0; x < 1280; x++) {
                int a = rows[i - 1][2560 + x] & 255, b = rows[i - 1][3840 + x] & 255;
                int c = rows[i][x] & 255, d = rows[i][1280 + x] & 255;
                seam += Math.abs(b - c);
                adjacent += Math.abs(a - b) + Math.abs(c - d);
                samples++;
            }
        }
        if (pulse || decoders.length == 4) {
            StringBuilder values = new StringBuilder(pulse ? "PulseY pts=" : "MarkerY pts=").append(pts);
            for (byte[] part : rows) {
                for (int line : new int[]{0, 3}) {
                    for (int half = 0; half < 2; half++) {
                        int sum = 0;
                        for (int x = 0; x < 640; x++) sum += part[line * 1280 + half * 640 + x] & 255;
                        values.append(' ').append(sum);
                    }
                }
            }
            Log.d("CameraGpuProbe", values.toString());
        }
        frames.remove(pts);
        complete++;
    }

    public void close() {
        for (MediaCodec decoder : decoders) if (decoder != null) decoder.release();
        Log.i("CameraGpuProbe", "Decoded sets=" + complete + " evicted=" + dropped + " pending=" + frames.size()
              + " seamY=" + seam / (double)Math.max(1, samples) + " adjacentY=" + adjacent / (double)Math.max(1, 2 * samples));
    }
}
