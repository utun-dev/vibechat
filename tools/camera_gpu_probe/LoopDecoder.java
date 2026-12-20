package org.utunlab.cameragpu;

import android.media.*;
import android.view.Surface;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.Arrays;

/** Декодирование на том же телефоне для изоляции задержки вывода от сети. Владелец — поток codecHandler. */
final class LoopDecoder implements AutoCloseable {
    final Probe app;
    final MediaCodec codec;
    final PrintWriter log;
    final ArrayDeque<Integer> free = new ArrayDeque<>();
    final ArrayDeque<Packet> pending = new ArrayDeque<>();
    static final class Packet {
        final long pts, available;
        final byte[] data;
        Packet(long p, long a, byte[] b) {
            pts = p;
            available = a;
            data = b;
        }
    }
    LoopDecoder(Probe owner, MediaFormat source, Surface surface) throws IOException {
        app = owner;
        log = new PrintWriter(new File(app.getFilesDir(), "decode.csv"));
        log.println("event,pts_us,encoded_ns,queue_or_output_ns,released_ns,surface_ns");
        MediaFormat f = MediaFormat.createVideoFormat("video/avc", app.width, app.height);
        for (String key : new String[] {"csd-0", "csd-1"})
            if (source.containsKey(key))
                f.setByteBuffer(key, source.getByteBuffer(key).duplicate());
        String name = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findDecoderForFormat(f);
        if (name == null)
            throw new IOException("No AVC decoder");
        codec = MediaCodec.createByCodecName(name);
        if (!codec.getCodecInfo().isHardwareAccelerated())
            throw new IOException("Software decoder " + name);
        boolean low =
            codec.getCodecInfo().getCapabilitiesForType("video/avc").isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency);
        if (low)
            f.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
        app.log("DISPLAY decoder=" + name + " lowLatency=" + low);
        codec.setCallback(new MediaCodec.Callback() {
            public void onInputBufferAvailable(MediaCodec c, int idx) {
                if (!app.ended) {
                    free.add(idx);
                    drain();
                }
            }
            public void onError(MediaCodec c, MediaCodec.CodecException e) {
                app.fail("loop decoder " + e);
            }
            public void onOutputFormatChanged(MediaCodec c, MediaFormat format) {
                app.log("DECODE format=" + format);
            }
            public void onOutputBufferAvailable(MediaCodec c, int idx, MediaCodec.BufferInfo b) {
                if (app.ended) {
                    c.releaseOutputBuffer(idx, false);
                    return;
                }
                long out = System.nanoTime();
                // Буфер декодера публикуется с меткой исходного кадра в монотонных часах дисплея.
                long stamp = b.presentationTimeUs * 1000;
                if (!"direct".equals(app.route))
                    stamp -= android.os.SystemClock.elapsedRealtimeNanos() - System.nanoTime();
                c.releaseOutputBuffer(idx, stamp);
                log.println("output," + b.presentationTimeUs + ",0," + out + "," + System.nanoTime() + "," + stamp);
            }
        }, app.codecHandler);
        codec.configure(f, surface, null, 0);
        codec.start();
    }
    void packet(byte[] data, int size, long pts, long arrival) {
        if (pending.size() >= 8) {
            app.fail("decoder input backlog");
            return;
        }
        pending.add(new Packet(pts, arrival, Arrays.copyOf(data, size)));
        drain();
    }
    void drain() {
        try {
            while (!free.isEmpty() && !pending.isEmpty()) {
                int i = free.remove();
                Packet p = pending.remove();
                ByteBuffer b = codec.getInputBuffer(i);
                b.clear();
                b.put(p.data);
                codec.queueInputBuffer(i, 0, p.data.length, p.pts, 0);
                log.println("input," + p.pts + "," + p.available + "," + System.nanoTime() + ",0,0");
            }
        } catch (Exception e) {
            app.fail("decoder input " + e);
        }
    }
    public void close() {
        codec.release();
        log.close();
    }
}
