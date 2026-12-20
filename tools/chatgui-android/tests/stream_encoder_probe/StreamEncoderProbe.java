import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Build;
import android.view.Surface;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLongArray;
import java.util.concurrent.atomic.AtomicReference;

/** Изолированный тест Surface encoder с ручными KEY. Сеть и Android UI не используются. */
public final class StreamEncoderProbe {
    private static String mime = "video/avc", extension = ".h264";
    private static boolean ivf;
    private static int lanes = 4;
    private static final int WIDTH = 1280, HEIGHT = 720, WARMUP = 8, FRAMES = 120, FIRST_PTS = 1_000_000;
    private final String mode, output;
    private final int fps, count, bitrate;
    // Как в desktop 720p: границы округлены до ближайших 16 строк.
    private final int[] rows;
    private final int[] requested = new int[FRAMES];
    private final long[] source = new long[FRAMES];
    private final long[] submitted = new long[FRAMES];
    private final Encoder[] encoders;
    private final AtomicReference<Throwable> failure = new AtomicReference<>();

    private final class Encoder implements AutoCloseable {
        final int index;
        final MediaCodec codec;
        final boolean[] keys = new boolean[FRAMES];
        final AtomicLongArray complete = new AtomicLongArray(FRAMES);
        final Surface surface;
        final Thread drain;

        Encoder(int index, MediaCodecInfo info, int profile) throws Exception {
            String name = info.getName();
            this.index = index;
            int height = rows[index + 1] - rows[index];
            MediaFormat f = MediaFormat.createVideoFormat(mime, WIDTH, height);
            f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            f.setInteger(MediaFormat.KEY_PROFILE, profile);
            f.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            f.setInteger(MediaFormat.KEY_BIT_RATE, bitrate * height / HEIGHT);
            f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, ivf ? 600 : -1);
            f.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
            f.setInteger(MediaFormat.KEY_LATENCY, 0);
            f.setInteger(MediaFormat.KEY_PRIORITY, 0);
            f.setInteger(MediaFormat.KEY_OPERATING_RATE, info.isHardwareAccelerated() ? Math.max(fps, 120) : fps);
            if (mode.equals("pipelined") || mode.equals("serial")) {
                f.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709);
                f.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
                f.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
            } else if (fps == 60 && info.getCapabilitiesForType(mime).getEncoderCapabilities()
                    .isBitrateModeSupported(MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)) {
                f.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
            }
            log("requested index=" + index + " name=" + name + " " + f);
            MediaCodec created = MediaCodec.createByCodecName(name);
            Surface input = null;
            try {
                created.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                input = created.createInputSurface();
                created.start();
            } catch (Exception e) {
                if (input != null) input.release();
                created.release();
                throw e;
            }
            codec = created; surface = input;
            drain = new Thread(this::receive, "codec-drain-" + index);
        }

        private void receive() {
            try (FileOutputStream stream = new FileOutputStream(output + "-" + index + extension)) {
                if (ivf) {
                    ByteBuffer header = ByteBuffer.allocate(32).order(java.nio.ByteOrder.LITTLE_ENDIAN);
                    header.putInt(0x46494b44).putShort((short)0).putShort((short)32).putInt(mime.equals("video/av01") ? 0x31305641 : 0x30395056);
                    header.putShort((short)WIDTH).putShort((short)(rows[index + 1] - rows[index])).putInt(1000000).putInt(1).putInt(FRAMES).putInt(0);
                    stream.write(header.array());
                }
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                long previous = -1;
                while (!Thread.interrupted() && failure.get() == null) {
                    int slot = codec.dequeueOutputBuffer(info, 2000);
                    if (slot == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        MediaFormat actual = codec.getOutputFormat();
                        log("actual index=" + index + " latency=" + reported(actual, MediaFormat.KEY_LATENCY) +
                            " bframes=" + reported(actual, MediaFormat.KEY_MAX_B_FRAMES) + " " + actual);
                    }
                    if (slot < 0) continue;
                    try {
                        boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                        if (info.size > 0 && !config && (info.flags & MediaCodec.BUFFER_FLAG_PARTIAL_FRAME) == 0) {
                            long pts = info.presentationTimeUs;
                            int frame = (int) Math.round((pts - FIRST_PTS) * (double) fps / 1_000_000);
                            check(frame >= 0 && frame < FRAMES && Math.abs(pts - pts(frame)) <= 2 && pts > previous,
                                "invalid output PTS index=" + index + " pts=" + pts + " previous=" + previous);
                            keys[frame] = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                            previous = pts; complete.set(frame, System.nanoTime());
                        }
                        if (info.size > 0 && !(ivf && config)) {
                            if (ivf) stream.write(ByteBuffer.allocate(12).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                                .putInt(info.size).putLong(info.presentationTimeUs).array());
                            ByteBuffer data = codec.getOutputBuffer(slot);
                            data.position(info.offset).limit(info.offset + info.size);
                            while (data.hasRemaining()) stream.getChannel().write(data);
                        }
                    } finally { codec.releaseOutputBuffer(slot, false); }
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return;
                }
            } catch (Throwable e) { failure.compareAndSet(null, e); }
        }

        @Override public void close() {
            try { codec.release(); }
            finally { surface.release(); }
        }
    }

    private static final class Gpu implements AutoCloseable {
        private final EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        private final EGLContext context;
        private final EGLSurface[] windows;
        private final int program, texture, fbo, position, uv;
        private final FloatBuffer quad = ByteBuffer.allocateDirect(64).order(ByteOrder.nativeOrder()).asFloatBuffer();

        Gpu(Encoder[] encoders) {
            int[] version = new int[2];
            egl(EGL14.eglInitialize(display, version, 0, version, 1), "initialize");
            int[] attrs = {EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT, EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                0x3142, 1, EGL14.EGL_NONE}; // EGL_RECORDABLE_ANDROID
            EGLConfig[] configs = new EGLConfig[1];
            int[] count = new int[1], end = {EGL14.EGL_NONE};
            egl(EGL14.eglChooseConfig(display, attrs, 0, configs, 0, 1, count, 0) && count[0] > 0, "chooseConfig");
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                new int[]{EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
            egl(context != EGL14.EGL_NO_CONTEXT, "createContext");
            windows = new EGLSurface[encoders.length];
            for (int i = 0; i < windows.length; i++) {
                windows[i] = EGL14.eglCreateWindowSurface(display, configs[0], encoders[i].surface, end, 0);
                egl(windows[i] != EGL14.EGL_NO_SURFACE, "createWindow " + i);
            }
            current(0);
            program = GLES20.glCreateProgram();
            GLES20.glAttachShader(program, shader(GLES20.GL_VERTEX_SHADER,
                "attribute vec2 p,t; varying vec2 v; void main(){v=t; gl_Position=vec4(p,0.,1.);}"));
            GLES20.glAttachShader(program, shader(GLES20.GL_FRAGMENT_SHADER,
                "precision mediump float; varying vec2 v; uniform sampler2D s; void main(){gl_FragColor=texture2D(s,v);}"));
            GLES20.glLinkProgram(program);
            GLES20.glGetProgramiv(program, GLES20.GL_LINK_STATUS, count, 0);
            check(count[0] != 0, "program link: " + GLES20.glGetProgramInfoLog(program));
            position = GLES20.glGetAttribLocation(program, "p"); uv = GLES20.glGetAttribLocation(program, "t");
            GLES20.glGenTextures(1, count, 0); texture = count[0];
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texture);
            GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, WIDTH, HEIGHT, 0,
                GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, null);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_NEAREST);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_NEAREST);
            GLES20.glGenFramebuffers(1, count, 0); fbo = count[0];
            GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, fbo);
            GLES20.glFramebufferTexture2D(GLES20.GL_FRAMEBUFFER, GLES20.GL_COLOR_ATTACHMENT0, GLES20.GL_TEXTURE_2D, texture, 0);
            check(GLES20.glCheckFramebufferStatus(GLES20.GL_FRAMEBUFFER) == GLES20.GL_FRAMEBUFFER_COMPLETE, "invalid FBO");
        }

        private static int shader(int kind, String source) {
            int shader = GLES20.glCreateShader(kind);
            GLES20.glShaderSource(shader, source); GLES20.glCompileShader(shader);
            int[] ok = new int[1]; GLES20.glGetShaderiv(shader, GLES20.GL_COMPILE_STATUS, ok, 0);
            check(ok[0] != 0, "shader compilation: " + GLES20.glGetShaderInfoLog(shader));
            return shader;
        }

        private void current(int i) { egl(EGL14.eglMakeCurrent(display, windows[i], windows[i], context), "makeCurrent " + i); }

        void source(int frame, boolean direct) {
            current(0); GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, direct ? 0 : fbo);
            GLES20.glViewport(0, 0, WIDTH, HEIGHT);
            GLES20.glClearColor(0.13f, 0.21f, 0.32f, 1); GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            GLES20.glEnable(GLES20.GL_SCISSOR_TEST);
            for (int i = 0; i < 32; i++) {
                GLES20.glScissor((frame * 13 + i * 271) % WIDTH, (frame * 7 + i * 113) % HEIGHT, 130, 74);
                GLES20.glClearColor((i % 7) / 7f, (i % 5) / 5f, (i % 3) / 3f, 1);
                GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            }
            GLES20.glDisable(GLES20.GL_SCISSOR_TEST);
        }

        void submit(int i, int top, int bottom, long pts) {
            current(i); GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0);
            GLES20.glViewport(0, 0, WIDTH, bottom - top);
            float lo = 1f - bottom / (float) HEIGHT, hi = 1f - top / (float) HEIGHT;
            quad.clear(); quad.put(-1).put(-1).put(0).put(lo).put(1).put(-1).put(1).put(lo)
                .put(-1).put(1).put(0).put(hi).put(1).put(1).put(1).put(hi);
            GLES20.glUseProgram(program);
            quad.position(0); GLES20.glVertexAttribPointer(position, 2, GLES20.GL_FLOAT, false, 16, quad);
            quad.position(2); GLES20.glVertexAttribPointer(uv, 2, GLES20.GL_FLOAT, false, 16, quad);
            GLES20.glEnableVertexAttribArray(position); GLES20.glEnableVertexAttribArray(uv);
            GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            check(GLES20.glGetError() == GLES20.GL_NO_ERROR, "draw stripe " + i);
            swap(i, pts);
        }

        void swap(int i, long pts) {
            egl(EGLExt.eglPresentationTimeANDROID(display, windows[i], pts * 1000), "timestamp " + i);
            egl(EGL14.eglSwapBuffers(display, windows[i]), "swap " + i);
        }

        @Override public void close() {
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
            for (EGLSurface window : windows) EGL14.eglDestroySurface(display, window);
            EGL14.eglDestroyContext(display, context); EGL14.eglTerminate(display); EGL14.eglReleaseThread();
        }
    }

    private StreamEncoderProbe(String mode, int fps, int bitrate, String output) {
        check(List.of("direct", "frame", "serial", "pipelined").contains(mode), "invalid mode " + mode);
        check(fps == 30 || fps == 60, "expected 30 or 60 fps");
        this.mode = mode; this.fps = fps; this.bitrate = bitrate; this.output = output;
        rows = new int[(mode.equals("direct") || mode.equals("frame") ? 1 : lanes) + 1];
        for (int i = 1; i < rows.length - 1; i++) rows[i] = ((HEIGHT * i / lanes + 7) / 16) * 16;
        rows[rows.length - 1] = HEIGHT;
        count = rows.length - 1; encoders = new Encoder[count];
    }

    private void run() throws Throwable {
        int base = mime.equals("video/avc") ? MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline :
            mime.equals("video/hevc") ? MediaCodecInfo.CodecProfileLevel.HEVCProfileMain :
            mime.equals("video/av01") ? MediaCodecInfo.CodecProfileLevel.AV1ProfileMain8 : MediaCodecInfo.CodecProfileLevel.VP9Profile0;
        int constrained = mime.equals("video/avc") ? MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedBaseline : base;
        MediaCodecInfo[] codecs = new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos();
        Arrays.sort(codecs, java.util.Comparator.comparing(MediaCodecInfo::isHardwareAccelerated).reversed());
        for (MediaCodecInfo info : codecs) {
            if (!info.isEncoder() || (!ivf && !info.isHardwareAccelerated()) || !Arrays.asList(info.getSupportedTypes()).contains(mime)) continue;
            MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(mime);
            if (Arrays.stream(caps.colorFormats).noneMatch(x -> x == MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)) continue;
            int profile = Arrays.stream(caps.profileLevels).mapToInt(p -> p.profile)
                .filter(p -> p == base || p == constrained).max().orElse(0);
            boolean supported = profile != 0 && caps.getMaxSupportedInstances() >= count;
            for (int i = 0; i < count; i++) supported &= caps.getVideoCapabilities().areSizeAndRateSupported(WIDTH, rows[i + 1] - rows[i], fps);
            log("candidate=" + info.getName() + " hw=" + info.isHardwareAccelerated() + " model=" + Build.MODEL + " sdk=" + Build.VERSION.SDK_INT + " mode=" + mode +
                " fps=" + fps + " instances=" + caps.getMaxSupportedInstances() + " supported=" + supported);
            if (!supported) continue;
            try {
                for (int i = 0; i < count; i++) encoders[i] = new Encoder(i, info, profile);
                measure(); return;
            } finally {
                for (Encoder e : encoders) if (e != null) e.drain.interrupt();
                for (Encoder e : encoders) if (e != null) { e.drain.join(1500); e.close(); }
            }
        }
        throw new IllegalStateException("No matching Surface encoder supports requested mode");
    }

    private long pts(int i) { return FIRST_PTS + (long) i * 1_000_000 / fps; }
    private void measure() throws Throwable {
        try (Gpu gpu = new Gpu(encoders)) {
            for (Encoder e : encoders) e.drain.start();
            boolean direct = mode.equals("direct");
            long period = 1_000_000_000L / fps, next = System.nanoTime();
            long due = 0;
            int lane = 0;
            for (int i = 0; i < FRAMES; i++) {
                if (failure.get() != null) throw failure.get();
                long wait = next - System.nanoTime();
                if (wait > 0) TimeUnit.NANOSECONDS.sleep(wait);
                source[i] = System.nanoTime(); next = Math.max(next + period, source[i]);
                gpu.source(i, direct);
                boolean full = i == 0 || i == FRAMES / 2;
                if (full || pts(i) >= due) {
                    requested[i] = full ? (1 << count) - 1 : 1 << lane;
                    lane = full ? 0 : (lane + 1) % count;
                    due = pts(i) + 1000000 / count;
                    if (i > 0) for (Encoder e : encoders) if ((requested[i] & (1 << e.index)) != 0) {
                        android.os.Bundle sync = new android.os.Bundle();
                        sync.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                        e.codec.setParameters(sync);
                    }
                }
                for (int s = 0; s < count; s++) {
                    if (direct) gpu.swap(s, pts(i));
                    else gpu.submit(s, rows[s], rows[s + 1], pts(i));
                    if (mode.equals("serial")) {
                        long deadline = System.nanoTime() + 250_000_000L;
                        while (encoders[s].complete.get(i) == 0 && failure.get() == null && System.nanoTime() < deadline)
                            TimeUnit.MICROSECONDS.sleep(100);
                        if (failure.get() != null) throw failure.get();
                        check(encoders[s].complete.get(i) != 0, "serial stalled without further input frame=" + i + " stripe=" + s);
                    }
                }
                submitted[i] = System.nanoTime();
            }
            for (Encoder e : encoders) e.codec.signalEndOfInputStream();
            for (Encoder e : encoders) { e.drain.join(3000); check(!e.drain.isAlive(), "missing EOS stripe=" + e.index); }
            if (failure.get() != null) throw failure.get();
        }
        List<Long> first = new ArrayList<>(), all = new ArrayList<>(), submit = new ArrayList<>();
        for (int i = WARMUP; i < FRAMES; i++) {
            long top = encoders[0].complete.get(i), last = top;
            for (Encoder e : encoders) {
                long time = e.complete.get(i);
                check(time >= source[i], "missing output stripe=" + e.index + " frame=" + i);
                last = Math.max(last, time);
            }
            first.add(top - source[i]); all.add(last - source[i]); submit.add(submitted[i] - source[i]);
        }
        double inputFps = (FRAMES - WARMUP - 1) * 1e9 / (source[FRAMES - 1] - source[WARMUP]);
        log(String.format(Locale.ROOT, "RESULT mode=%s target_fps=%d input_fps=%.2f samples=%d first_ms=%s all_ms=%s submit_ms=%s",
            mode, fps, inputFps, first.size(), quantiles(first), quantiles(all), quantiles(submit)));
        int mismatches = 0;
        for (int i = 0; i < FRAMES; i++) {
            int actual = 0;
            for (Encoder e : encoders) if (e.keys[i]) actual |= 1 << e.index;
            if (actual != requested[i]) { log("KEY mismatch frame=" + i + " expected=" + requested[i] + " actual=" + actual); mismatches++; }
        }
        check(mismatches == 0, "unexpected KEY masks " + mismatches);
    }

    private static String reported(MediaFormat f, String key) { return f.containsKey(key) ? Integer.toString(f.getInteger(key)) : "unreported"; }
    private static String quantiles(List<Long> values) {
        values.sort(null);
        return String.format(Locale.ROOT, "p50=%.2f,p95=%.2f,max=%.2f", values.get(values.size() / 2) / 1e6,
            values.get((int) Math.ceil(values.size() * .95) - 1) / 1e6, values.get(values.size() - 1) / 1e6);
    }
    private static void egl(boolean ok, String step) { check(ok, step + " EGL error=0x" + Integer.toHexString(EGL14.eglGetError())); }
    private static void check(boolean ok, String detail) { if (!ok) throw new IllegalStateException(detail); }
    private static void log(String message) { System.out.println("STREAM_PROBE " + message); }
    public static void main(String[] args) throws Throwable {
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            error.printStackTrace(System.err);
            System.exit(1);
        });
        check(Build.VERSION.SDK_INT >= 29, "Hardware verification requires API 29+");
        if (args.length >= 6) {
            lanes = Integer.parseInt(args[5]);
            switch (args[4]) {
                case "hevc": mime = "video/hevc"; extension = ".hevc"; break;
                case "vp9": mime = "video/x-vnd.on2.vp9"; ivf = true; break;
                case "av1": mime = "video/av01"; ivf = true; break;
            }
            if (ivf) extension = ".ivf";
        }
        new StreamEncoderProbe(args[0], Integer.parseInt(args[1]), Integer.parseInt(args[2]), args[3]).run();
    }
}
