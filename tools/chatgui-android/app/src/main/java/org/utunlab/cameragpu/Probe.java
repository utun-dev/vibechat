package org.utunlab.cameragpu;

import android.hardware.HardwareBuffer;
import android.hardware.SyncFence;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.params.ColorSpaceTransform;
import android.hardware.camera2.params.RggbChannelVector;
import android.view.Surface;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.Consumer;
import java.util.function.LongConsumer;

/** JNI-владелец единственного RAW worker. Слоты YUV живут до остановки EGL. */
public final class Probe implements AutoCloseable {
    private static final AtomicBoolean busy = new AtomicBoolean();
    private final CodecYuv[] writers;
    private final Consumer<String> error;
    private final LongConsumer begin;
    private final long offset = android.os.SystemClock.elapsedRealtimeNanos() - System.nanoTime();
    private boolean owned, running;
    private static final class Stamp {
        final long ptsUs, sensorUs;
        Stamp(long pts, long sensor) { ptsUs = pts; sensorUs = sensor; }
    }
    private volatile Stamp returned;

    public interface Timing {
        boolean returned(long ptsUs, long sensorNs, long acquiredNs);
        void lane(long ptsUs, int index, long readyNs, long drawNs, long queuedNs);
    }
    public Timing timing;

    private boolean rawReturned(long pts, long sensor, long received) {
        long us = (pts - offset) / 1000;
        if (writers.length != 0) returned = new Stamp(us, (sensor - offset) / 1000);
        return timing != null && timing.returned(us, sensor - offset, received - offset);
    }
    private void rawTiming(long pts, int index, long ready, long draw, long queued) {
        timing.lane((pts - offset) / 1000, index, ready == 0 ? 0 : ready - offset,
            draw == 0 ? 0 : draw - offset, queued == 0 ? 0 : queued - offset);
    }
    // Не ждём возврата RAW. Если энкодер обогнал камеру или запоздал, оставляем метку неизвестной.
    public long sensorUs(long pts) {
        Stamp frame = returned;
        return frame != null && frame.ptsUs == pts && frame.sensorUs <= pts ? frame.sensorUs : 0;
    }

    public Probe(int count, LongConsumer begin, Consumer<String> error) {
        this.begin = begin;
        this.error = error;
        writers = new CodecYuv[count];
    }
    public Surface open(CameraCharacteristics c, int rw, int rh, int activeRows, Surface[] outputs, int[] heights) throws IOException {
        if (!busy.compareAndSet(false, true)) throw new IOException("RAW worker busy");
        owned = true;
        try { System.loadLibrary("stream_raw"); }
        catch (LinkageError e) { throw new IOException("RAW library unavailable", e); }
        for (int i = 0; i < writers.length; ++i) writers[i] = new CodecYuv(outputs[i], 1280, heights[i]);
        int[] black = new int[4];
        c.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN).copyTo(black, 0);
        boolean setup = writers.length == 0;
        Surface input = openGpu(setup ? null : outputs[0], rw, rh, 1280, 720,
            c.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT),
            black, c.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL), null, setup ? "preview4" : "stripes" + writers.length,
            false, false, false, true, activeRows);
        if (input == null) throw new IOException("Cannot open RAW16 reader");
        running = true;
        return input;
    }
    public void color(CaptureResult result) {
        RggbChannelVector gains = result.get(CaptureResult.COLOR_CORRECTION_GAINS);
        ColorSpaceTransform transform = result.get(CaptureResult.COLOR_CORRECTION_TRANSFORM);
        if (!running || gains == null || transform == null) return;
        float[] g = new float[4], m = new float[9];
        gains.copyTo(g, 0);
        for (int i = 0; i < 9; i++) m[i] = transform.getElement(i / 3, i % 3).floatValue();
        setColor(result.get(CaptureResult.SENSOR_TIMESTAMP), g, m);
    }
    private HardwareBuffer dequeueYuv(int lane) throws IOException { return writers[lane].dequeue(); }
    private void queueYuv(long pts, int lane) throws IOException {
        if (lane == 0) begin.accept((pts - offset) / 1000);
        writers[lane].submit(pts - offset);
    }
    public interface Preview {
        boolean visible();
        boolean offer(PreviewSlot slot, SyncFence fence, long timestamp, long ptsUs);
    }

    /** Владелец слота меняется по цепочке GPU → готовый кадр → дисплей.
     * При замене готового кадра освобождаем его сразу, после показа ждём release fence без блокировки кодека. */
    public static final class PreviewSlot implements Consumer<SyncFence>, AutoCloseable {
        public final HardwareBuffer buffer;
        private SyncFence released;
        private boolean busy, closed;

        public PreviewSlot(HardwareBuffer buffer) { this.buffer = buffer; }

        public synchronized boolean acquire() {
            if (closed || busy) return false;
            if (released != null) {
                if (released.isValid() && !released.await(java.time.Duration.ZERO)) return false;
                released.close();
                released = null;
            }
            busy = true;
            return true;
        }

        @Override public synchronized void accept(SyncFence fence) {
            if (closed || !busy) {
                if (!closed) android.util.Log.e("CameraGpuProbe", "Duplicate preview release");
                if (fence != null) fence.close();
                return;
            }
            released = fence;
            busy = false;
        }

        @Override public synchronized void close() {
            closed = true;
            if (released != null) released.close();
            released = null;
            buffer.close();
        }
    }

    private Preview preview;
    private final ArrayList<PreviewSlot> slots = new ArrayList<>();
    private int skipped;
    public synchronized void setPreview(Preview next) { preview = next; }
    private synchronized HardwareBuffer previewBuffer(int index) {
        if (preview == null) return null;
        if (index != slots.size()) {
            android.util.Log.e("CameraGpuProbe", "Unexpected RAW preview allocation index=" + index);
            return null;
        }
        long gpu = HardwareBuffer.USAGE_GPU_COLOR_OUTPUT | HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE;
        // На Adreno читаемый формат исключает UBWC. CPU пиксели не читает.
        long display = gpu | HardwareBuffer.USAGE_COMPOSER_OVERLAY | HardwareBuffer.USAGE_CPU_READ_RARELY;
        try {
            HardwareBuffer buffer = HardwareBuffer.create(360, 640, HardwareBuffer.RGBA_8888, 1, display);
            slots.add(new PreviewSlot(buffer));
            return buffer;
        } catch (RuntimeException e) {
            android.util.Log.w("CameraGpuProbe", "RAW preview allocation failed, using ISP", e);
            return null;
        }
    }

    private synchronized int acquirePreview() {
        if (preview == null || !preview.visible()) return -1;
        for (int i = 0; i < slots.size(); i++) if (slots.get(i).acquire()) return i;
        if (++skipped == 1 || skipped % 60 == 0)
            android.util.Log.w("CameraGpuProbe", "RAW preview slots busy, skipped=" + skipped);
        return -1;
    }

    private void previewReady(long pts, int index) {
        try {
            SyncFence fence = CodecYuv.completion();
            synchronized (this) {
                if (pts == 0 || preview == null || !preview.offer(slots.get(index), fence, pts, (pts - offset) / 1000)) {
                    // GPU ещё может писать в слот. Его же fence служит условием повторного захвата.
                    slots.get(index).accept(fence);
                }
            }
        } catch (IOException e) {
            setPreview(null);
            android.util.Log.w("CameraGpuProbe", "RAW preview fence failed, using ISP", e);
        }
    }
    private void fail(String detail) { error.accept(detail); }
    private boolean deliver(ByteBuffer data, long ts) { throw new IllegalStateException("Unexpected packed RAW"); }
    private native Surface openGpu(Surface surface, int rw, int rh, int w, int h, int cfa, int[] black, int white,
        String path, String route, boolean early, boolean verify, boolean scalar, boolean noTimer, int activeRows);
    private static native void setColor(long ts, float[] gains, float[] matrix);
    private static native void closeGpu();
    public void close() {
        if (!owned) return;
        if (running) { closeGpu(); running = false; }
        for (int i = 0; i < writers.length; i++) {
            if (writers[i] != null) writers[i].close();
            writers[i] = null;
        }
        for (PreviewSlot slot : slots) slot.close();
        slots.clear();
        owned = false;
        busy.set(false);
    }
}
