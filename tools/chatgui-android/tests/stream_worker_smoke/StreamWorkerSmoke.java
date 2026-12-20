import android.media.ImageReader;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.graphics.ImageFormat;
import android.graphics.PixelFormat;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.view.Surface;
import android.view.SurfaceControl;
import android.opengl.GLES20;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.lang.reflect.*;
import java.nio.file.*;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.concurrent.atomic.*;

/** Device smoke test: uses production classes from APK, without installing/stopping the user's app. */
public class StreamWorkerSmoke {
    static Object invoke(Object owner, String name, Object... args) throws Exception {
        for (Method m : owner.getClass().getDeclaredMethods()) {
            if (m.getName().equals(name) && m.getParameterCount() == args.length) {
                m.setAccessible(true);
                try { return m.invoke(owner, args); }
                catch (InvocationTargetException e) { throw new RuntimeException(name, e.getCause()); }
            }
        }
        throw new NoSuchMethodException(name);
    }
    static Class<?> type(String name) throws Exception { return Class.forName("com.utun.chat.data." + name); }
    static Object callback(Runnable body) throws Exception {
        Class<?> function = Class.forName("kotlin.jvm.functions.Function0");
        Object unit = Class.forName("kotlin.Unit").getField("INSTANCE").get(null);
        return Proxy.newProxyInstance(function.getClassLoader(), new Class<?>[]{function}, (p, m, a) -> {
            if (m.getName().equals("invoke")) { body.run(); return unit; }
            if (m.getName().equals("toString")) return "smoke callback";
            return null;
        });
    }
    static long underruns(String text) {
        return Long.parseLong(text.split("underruns=")[1].split(" ")[0]);
    }
    static long played(String text) { return Long.parseLong(text.split("played=")[1].split(" ")[0]); }
    // В app_process нет Application. Аудиомаршрутизатору нужны AudioManager и отдельный DataStore.
    static void prepareAudio(java.io.File directory) throws Exception {
        Class<?> thread = Class.forName("android.app.ActivityThread");
        // Тест выполняется под UID shell. systemMain дал бы AudioTrack чужой пакет android.
        Constructor<?> constructor = thread.getDeclaredConstructor();
        constructor.setAccessible(true);
        Object owner = constructor.newInstance();
        android.content.Context system = (android.content.Context)thread.getMethod("getSystemContext").invoke(owner);
        android.content.Context context = new android.content.ContextWrapper(system.createPackageContext("com.android.shell", 0)) {
            @Override public android.content.Context getApplicationContext() { return this; }
            @Override public java.io.File getFilesDir() { return directory; }
        };
        Class<?> appClass = Class.forName("com.utun.chat.ChatApplication");
        Object app = android.app.Instrumentation.newApplication(appClass, context);
        invoke(appClass.getField("Companion").get(null), "setInstance", app);
        invoke(app, "setConfigProvider", type("ConfigProvider").getConstructor(android.content.Context.class).newInstance(context));
    }

    public static void main(String[] args) throws Exception {
        Thread.setDefaultUncaughtExceptionHandler((t, e) -> { e.printStackTrace(); System.exit(1); });
        if (Looper.getMainLooper() == null) Looper.prepareMainLooper();
        if (args.length > 1 && args[1].equals("stripes")) { stripes(args); System.exit(0); }
        if (args.length == 1) prepareAudio(new java.io.File(args[0]).getParentFile());
        HandlerThread images = new HandlerThread("smoke-images"); images.start();
        ImageReader reader = ImageReader.newInstance(640, 480, ImageFormat.PRIVATE, 4);
        AtomicInteger received = new AtomicInteger();
        reader.setOnImageAvailableListener(r -> {
            try (android.media.Image image = r.acquireLatestImage()) { if (image != null) received.incrementAndGet(); }
        }, new Handler(images.getLooper()));
        Object noop = callback(() -> {});
        byte[] frame = Files.readAllBytes(Paths.get(args[0]));
        Object codec = type("StreamVideoCodec").getField("H264").get(null);
        Class<?> function = Class.forName("kotlin.jvm.functions.Function0");
        Constructor<?> frameCtor = type("StreamVideoPlayback$Frame").getConstructor(long.class, boolean.class,
            int.class, int.class, int.class, long.class, type("StreamVideoCodec"), byte[].class, byte[].class);
        try {
            if (args.length == 1) standard(reader.getSurface(), received, noop, frame, codec, frameCtor, function, Paths.get(args[0]).getParent());
            fast(reader.getSurface(), received, noop, frame, codec, frameCtor, function);
        } finally { reader.close(); images.quitSafely(); images.join(); }
        System.exit(0);
    }

    // Сравниваем режимы в том же формате и с тем же периодом записи, что и у StreamAudioOutput.
    // Первый сдвиг головки измеряет старт AudioTrack, не физический выход на динамик.
    static void audioTrackProbe(boolean fast) throws Exception {
        int stereo = AudioFormat.CHANNEL_OUT_STEREO, pcm = AudioFormat.ENCODING_PCM_16BIT;
        AudioTrack.Builder builder = new AudioTrack.Builder()
            .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
            .setAudioFormat(new AudioFormat.Builder().setSampleRate(48000).setChannelMask(stereo).setEncoding(pcm).build())
            .setBufferSizeInBytes(Math.max(3840, AudioTrack.getMinBufferSize(48000, stereo, pcm)))
            .setTransferMode(AudioTrack.MODE_STREAM);
        if (fast) builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
        AudioTrack track = builder.build();
        try {
            if (android.os.Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(1);
            short[] samples = new short[960];
            int frames = 0, offset = 0;
            long first = -1, start = System.nanoTime();
            track.play();
            while (System.nanoTime() - start < 600_000_000L) {
                int head = track.getPlaybackHeadPosition();
                if (first < 0 && head > 0) first = (System.nanoTime() - start) / 1000;
                if (frames - head < track.getBufferSizeInFrames()) {
                    int n = track.write(samples, offset, samples.length - offset, AudioTrack.WRITE_NON_BLOCKING);
                    if (n < 0) throw new AssertionError("AudioTrack write " + n);
                    frames += n / 2;
                    offset = (offset + n) % samples.length;
                }
                Thread.sleep(5);
            }
            System.out.println("AudioTrack fast=" + fast + " actual=" + track.getPerformanceMode() +
                " bufferFrames=" + track.getBufferSizeInFrames() + " firstHeadUs=" + first + " underruns=" + track.getUnderrunCount());
            if (first < 0) throw new AssertionError("AudioTrack stalled");
        } finally { track.release(); }
    }

    // Читаем PCM непосредственно из того же JNI, без сетевых и планировочных погрешностей.
    static void audioPolicy(Object lib, byte[] packet) throws Exception {
        for (int lanes = 1; lanes <= 4; ++lanes) for (boolean low : new boolean[]{true, false}) {
            long h = (Long)invoke(lib, "nativeStreamPlaybackCreate", 927L, 0L, true, low, lanes, 2, false);
            if (h == 0) throw new AssertionError("Playback init");
            try {
                int packets = low ? 3 : 38;
                for (int i = 0; i < packets; i++) {
                    if ((Integer)invoke(lib, "nativeStreamPlaybackFeed", h, i * 20000L, packet, false) < 0)
                        throw new AssertionError("Opus feed");
                    invoke(lib, "nativeStreamPlaybackPrepare", h);
                    int[] result = new int[4];
                    invoke(lib, "nativeStreamPlaybackRender", h, new short[960], 480, true, result);
                    if (result[0] != (i == packets - 1 ? 480 : 0)) throw new AssertionError("prefill lanes=" + lanes + " i=" + i);
                }
                invoke(lib, "nativeStreamPlaybackUpdate", h, System.nanoTime()/1000, 0L, packets*20000L, 40000L, false, !low, false);
                int[] after = new int[4];
                invoke(lib, "nativeStreamPlaybackRender", h, new short[960], 480, true, after);
                if (after[0] != 480 || after[3] != 0) throw new AssertionError("PCM lost on policy switch");
            } finally { invoke(lib, "nativeStreamPlaybackClose", h); }
        }
        System.out.println("PASS Opus 1-4 stripes prefill 60/750 ms, live policy switch, no PCM reset");
        for (int lanes : new int[]{1, 4}) {
            long h = (Long)invoke(lib, "nativeStreamPlaybackCreate", 927L, 0L, true, true, lanes, 2, false);
            if (h == 0) throw new AssertionError("Playback init before warmup");
            try {
                for (int i = 0; i < 15; i++) {
                    if (i == 3 && (!(Boolean)invoke(lib, "streamPlaybackAdvanceStart", h, 240000L)
                            || (Integer)invoke(lib, "nativeStreamPlaybackBuffered", h) != 0))
                        throw new AssertionError("Unplayed Opus after decoder warmup");
                    if ((Integer)invoke(lib, "nativeStreamPlaybackFeed", h, i * 20000L, packet, false) < 0)
                        throw new AssertionError("Opus preroll");
                }
                long[] clock = (long[])invoke(lib, "nativeStreamPlaybackUpdate", h, System.nanoTime()/1000, 0L, 300000L, 40000L, false, true, false);
                if (clock[0] != 240000 || clock[1] != 60000 || clock[3] != 1000 || clock[6] != 0)
                    throw new AssertionError("First Opus update " + java.util.Arrays.toString(clock));
                int[] rendered = new int[4];
                invoke(lib, "nativeStreamPlaybackRender", h, new short[960], 480, true, rendered);
                if (rendered[0] != 480 || rendered[3] != 0) throw new AssertionError("First PCM after warmup");
            } finally { invoke(lib, "nativeStreamPlaybackClose", h); }
        }
        System.out.println("PASS Opus after 240ms decoder warmup, reserve 60ms, tempo 1.0");
    }

    // Проверяем разные тоны в каналах только в памяти. В AudioTrack отправляем исключительно тишину.
    static byte[] lc3Stereo(Object lib, Path dir) throws Exception {
        long encoder = (Long)invoke(lib, "streamAudioEncoderCreate", true);
        if (encoder == 0) throw new AssertionError("LC3plus encoder init");
        byte[] silent, packets = new byte[240 * 40];
        long[] elapsed = new long[30];
        double step = 2 * Math.PI / 48000;
        try {
            short[] pcm = new short[960];
            boolean[] vad = new boolean[1];
            byte[] zero = (byte[])invoke(lib, "nativeStreamAudioEncode", encoder, pcm, false, 25, 1, vad);
            if (zero == null || zero.length != 320) throw new AssertionError("LC3plus silence");
            silent = Arrays.copyOf(zero, 40);
            for (int i = 0; i < elapsed.length; ++i) {
                for (int j = 0; j < 480; ++j) for (int c = 0; c < 2; ++c)
                    pcm[2 * j + c] = (short)(6000 * Math.sin(step * (400 + 400 * c) * (i * 480 + j)));
                long start = System.nanoTime();
                byte[] batch = (byte[])invoke(lib, "nativeStreamAudioEncode", encoder, pcm, false, 25, 1, vad);
                elapsed[i] = (System.nanoTime() - start) / 1000;
                if (batch == null || batch.length != 320) throw new AssertionError("LC3plus encode batch=" + i);
                System.arraycopy(batch, 0, packets, i * 320, 320);
            }
        } finally { invoke(lib, "streamAudioEncoderClose", encoder); }
        Arrays.sort(elapsed);
        System.out.println("LC3plus encode 10ms block us p50=" + elapsed[15] + " p95=" + elapsed[28] + " max=" + elapsed[29]);
        boolean desktop = Files.exists(dir.resolve("desktop.lc3"));
        if (desktop) {
            Files.write(dir.resolve("android.lc3"), packets);
            packets = Files.readAllBytes(dir.resolve("desktop.lc3"));
            if (packets.length != 240 * 40) throw new AssertionError("Desktop LC3plus length=" + packets.length);
        }
        Method feed = lib.getClass().getDeclaredMethod("nativeStreamPlaybackFeed", long.class, long.class, byte[].class, boolean.class);
        feed.setAccessible(true);
        for (int lanes : new int[]{1, 4}) {
            // Ещё две копии 300-мс сигнала моделируют холодный запуск аудиовыхода планшета.
            int first = lanes == 1 ? 192 : 192 + 2 * 240;
            long startPts = first * 1250L, ready = startPts + 30000;
            long h = (Long)invoke(lib, "nativeStreamPlaybackCreate", 927L, 0L, true, true, lanes, 3, false);
            if (h == 0) throw new AssertionError("LC3plus playback init");
            try {
                int[] rendered = new int[4];
                short[] pcm = new short[960];
                long begin = 0;
                for (int i = 0; i < first + 24; ++i) {
                    if (i == 24 && (!(Boolean)invoke(lib, "streamPlaybackAdvanceStart", h, startPts)
                            || (Integer)invoke(lib, "nativeStreamPlaybackBuffered", h) != 0))
                        throw new AssertionError("Unplayed LC3plus after decoder warmup");
                    if (i == 24) begin = System.nanoTime();
                    if (i == first) System.out.println("LC3plus preroll durationUs=" + (startPts - 30000) +
                        " elapsedUs=" + (System.nanoTime() - begin) / 1000);
                    if (lanes == 1 && i == first + 20) continue; // Потеря пакета в третьем периоде микшера.
                    int offset = (i % 240) * 40;
                    byte[] packet = Arrays.copyOfRange(packets, offset, offset + 40);
                    if ((Integer)feed.invoke(lib, h, i * 1250L, packet, false) != 0)
                        throw new AssertionError("LC3plus preroll i=" + i);
                    // Как и в StreamMixedPlayback, не запускаем mixer до первого update.
                    if (i >= first + 22 && (Boolean)invoke(lib, "nativeStreamPlaybackNeedsInput", h) != (i == first + 22))
                        throw new AssertionError("LC3plus prefill mismatch i=" + i);
                }
                long[] clock = (long[])invoke(lib, "nativeStreamPlaybackUpdate", h, System.nanoTime()/1000, 0L, ready, 40000L, false, true, false);
                if (clock[0] != startPts || clock[1] != 30000 || clock[3] != 1000 || clock[6] != 0)
                    throw new AssertionError("First LC3plus update " + Arrays.toString(clock));
                invoke(lib, "nativeStreamPlaybackRender", h, pcm, 480, true, rendered);
                if (rendered[0] != 480 || rendered[3] != 0) throw new AssertionError("First LC3plus PCM after warmup");
                for (int c = 0; c < 2; ++c) {
                    double x = 0, y = 0;
                    for (int j = 0; j < 480; ++j) {
                        double phase = step * ((desktop ? 500 : 400) + 400 * c) * j;
                        x += pcm[2*j + c] * Math.cos(phase); y += pcm[2*j + c] * Math.sin(phase);
                    }
                    double amplitude = 2 * Math.hypot(x, y) / 480;
                    if (!(amplitude > 4500 && amplitude < 7500)) throw new AssertionError("LC3plus channel=" + c + " amplitude=" + amplitude);
                }
                invoke(lib, "nativeStreamPlaybackUpdate", h, System.nanoTime()/1000, 480L, ready, 40000L, false, false, false);
                for (int i = 0; i < 2; ++i) {
                    invoke(lib, "nativeStreamPlaybackRender", h, pcm, 480, true, rendered);
                    if (rendered[0] != 480 || rendered[3] != 0) throw new AssertionError("LC3plus PCM lost on policy switch or gap");
                }
            } finally { invoke(lib, "nativeStreamPlaybackClose", h); }
        }
        System.out.println("PASS LC3plus " + (desktop ? "desktop" : "Android") +
            " -> Android stereo 1/4 stripes, 240/840ms warmup, reserve 30ms, tempo 1.0, PLC and policy switch");
        return silent;
    }

    static void standard(Surface surface, AtomicInteger received, Object noop, byte[] frame, Object codec,
                         Constructor<?> frameCtor, Class<?> function, Path dir) throws Exception {
        Object nativeLib = type("NativeLib").getField("INSTANCE").get(null);
        long opus = (Long)invoke(nativeLib, "streamAudioEncoderCreate", false);
        byte[] packet = (byte[])invoke(nativeLib, "nativeStreamAudioEncode", opus, new short[1920], false, 25, 1, new boolean[1]);
        invoke(nativeLib, "streamAudioEncoderClose", opus);
        if (packet == null) throw new AssertionError("Opus encode failed");
        // Код 2 означает, что требуется преобразовать length-prefixed в Annex B.
        // Этот путь обязан вернуться до обращения к издателю, которого в тестовом процессе нет.
        ByteBuffer slot = ByteBuffer.allocateDirect(24);
        slot.position(7);
        slot.putInt(2).put((byte)2).put((byte)1);
        for (int id : new int[]{1, 2}) {
            int rc = (Integer)invoke(nativeLib, "streamFeedDelta", 4242L, 123L, slot.asReadOnlyBuffer(), 7, 6,
                1L, 1280, 720, 90, true, id, 4, 3, 0L, 0L);
            if (rc != 2) throw new AssertionError("Direct NAL fallback failed codec=" + id + " result=" + rc);
        }
        System.out.println("PASS JNI read-only direct slot at offset 7, AVC/HEVC normalization fallback");
        audioPolicy(nativeLib, packet);
        byte[] lc3 = lc3Stereo(nativeLib, dir);
        Constructor<?> audioCtor = type("StreamMixedPlayback").getConstructor(long.class, long.class, boolean.class, function,
            int.class, int.class, boolean.class);
        AtomicReference<Object> currentAudio = new AtomicReference<>();
        AtomicInteger shown = new AtomicInteger();
        AtomicBoolean stalled = new AtomicBoolean();
        AtomicReference<Throwable> problem = new AtomicReference<>();
        Object render = callback(() -> {
            if (shown.incrementAndGet() == 15) {
                try {
                    Object audio = currentAudio.get();
                    String before = (String)invoke(audio, "getDescription");
                    System.out.println("STALL start " + before);
                    Thread.sleep(500);
                    String after = (String)invoke(audio, "getDescription");
                    System.out.println("STALL end " + after);
                    if (underruns(after) != underruns(before)) throw new AssertionError("Audio gap during video stall");
                    if (played(after) - played(before) < 20000) throw new AssertionError("Audio clock stalled with video");
                    stalled.set(true);
                } catch (Throwable e) { problem.set(e); }
            }
        });
        Object video = type("StreamVideoPlayback").getConstructor(long.class, Surface.class, long.class, function, function)
            .newInstance(4242L, surface, System.nanoTime() / 1000, noop, render);
        try {
            invoke(video, "start");
            for (int phase = 0; phase < 2; phase++) {
                if (phase != 0) invoke(video, "reset");
                int frames = phase == 0 ? 120 : 3;
                long duration = frames * 33333L;
                Object audio = audioCtor.newInstance(4242L + phase, 0L, true, noop, phase == 0 ? 4 : 0, phase == 0 ? 3 : 2, false);
                currentAudio.set(audio);
                long audioPts = 0, position = 0, deadline = System.nanoTime() + 15_000_000_000L;
                long firstUpdate = 0, firstPlayed = 0, opened = System.nanoTime();
                int supplied = 0;
                java.util.ArrayList<Long> leads = new java.util.ArrayList<>();
                java.util.ArrayList<Long> lag = new java.util.ArrayList<>();
                boolean videoFinished = false, audioFinished = false, done = false;
                try {
                    invoke(audio, "start");
                    while (System.nanoTime() < deadline) {
                        Object failure = invoke(video, "getFailure");
                        if (failure != null) throw new AssertionError("Video failed", (Throwable)failure);
                        if (problem.get() != null) throw new AssertionError("Stall test failed", problem.get());
                        while (audioPts < duration && (Boolean)invoke(audio, "getNeedsInput")) {
                            int result = (Integer)invoke(audio, "feed", audioPts, phase == 0 ? lc3 : packet, false);
                            if (result < 0) throw new AssertionError("Audio feed=" + result + " phase=" + phase);
                            audioPts += phase == 0 ? 1250 : 20000;
                        }
                        if (audioPts >= duration && !audioFinished) { invoke(audio, "finish"); audioFinished = true; }
                        invoke(audio, "prepare");
                        while (supplied < frames && (Boolean)invoke(video, "getWantsInput")) {
                            invoke(video, "offer", frameCtor.newInstance(supplied++ * 33333L, true, 640, 480, 0, 1L,
                                codec, new byte[0], frame));
                        }
                        if (supplied == frames && !videoFinished) { invoke(video, "finish"); videoFinished = true; }
                        Object state = invoke(video, "getState");
                        long lead = (Long)invoke(audio, "getLeadUs");
                        if (invoke(state, "getFirstOutputPts") != null && (phase != 0 || (Boolean)invoke(audio, "getOutputReady"))) {
                            if (firstUpdate == 0) {
                                firstUpdate = System.nanoTime();
                                System.out.println("Mixed output ready phase=" + phase + " warmupUs=" + (firstUpdate - opened) / 1000 +
                                    " " + invoke(audio, "getDescription"));
                                if (phase == 0 && played((String)invoke(audio, "getDescription")) != 0)
                                    throw new AssertionError("Startup PCM consumed before first clock update");
                            }
                            long[] clock = (long[])invoke(audio, "update", System.nanoTime() / 1000, audioPts, Math.max(40000L, lead + 20000), audioFinished);
                            if (clock == null) throw new AssertionError("Clock failed");
                            position = clock[0];
                            if (firstPlayed == 0 && position > 0) {
                                firstPlayed = System.nanoTime();
                                System.out.println("First mixed PCM phase=" + phase + " elapsedUs=" + (firstPlayed - firstUpdate) / 1000 +
                                    " positionUs=" + position + " tempo=" + clock[3] + " " + invoke(audio, "getDescription"));
                            }
                            if (position > 300000 && position + 300000 < duration) {
                                leads.add(lead);
                                lag.add((System.nanoTime() - firstUpdate) / 1000 - position);
                            }
                        }
                        invoke(video, "update", position, audioPts, lead);
                        if ((Boolean)invoke(state, "getEnded") && (Boolean)invoke(audio, "getDrained")) {
                            long decoded = (Long)invoke(state, "getDecoded");
                            if (decoded != frames || firstPlayed == 0) throw new AssertionError("Lost audio/video frames " + state);
                            if (!leads.isEmpty()) {
                                java.util.Collections.sort(leads);
                                java.util.Collections.sort(lag);
                                System.out.println("Device lead us p50=" + leads.get(leads.size()/2) +
                                    " p95=" + leads.get((leads.size()-1)*95/100) + " samples=" + leads.size() +
                                    " clockLagP50Us=" + lag.get(lag.size()/2) + " clockLagP95Us=" + lag.get((lag.size()-1)*95/100));
                            }
                            System.out.println("PASS phase=" + phase + " " + state + " " + invoke(audio, "getDescription"));
                            done = true; break;
                        }
                        Thread.sleep(5);
                    }
                    if (!done) throw new AssertionError("Drain timeout " + invoke(video, "getState") + " " + invoke(audio, "getDescription"));
                } finally { invoke(audio, "close"); }
            }
            if (!stalled.get()) throw new AssertionError("Stall was not exercised");
            System.out.println("PASS 500ms video stall: no new audio gaps; EOF/reset: 120 then 3 decoded; surfaces=" + received.get());
        } finally {
            invoke(video, "close");
        }
        // Сравнительные AudioTrack не должны прогревать Android перед проверкой первого запуска плеера.
        invoke(type("StreamAudioMixer").getField("INSTANCE").get(null), "awaitIdle");
        for (boolean fast : new boolean[]{false, true, true, false}) audioTrackProbe(fast);
    }

    static void fast(Surface surface, AtomicInteger received, Object noop, byte[] frame, Object codec,
                     Constructor<?> frameCtor, Class<?> function) throws Exception {
        Object surfaceGate = type("StreamVideoSurfaceGate").getConstructor().newInstance();
        Object fast = type("StreamVideoPlayback").getConstructor(long.class, Surface.class, long.class, function, function, surfaceGate.getClass())
            .newInstance(4244L, surface, System.nanoTime() / 1000, noop, noop, surfaceGate);
        try {
            int before = received.get(), offered = 0;
            boolean finished = false, done = false;
            invoke(fast, "start");
            long deadline = System.nanoTime() + 8_000_000_000L;
            while (System.nanoTime() < deadline) {
                Throwable failure = (Throwable)invoke(fast, "getFailure");
                if (failure != null) throw new AssertionError("Fast hardware decoder failed", failure);
                if (offered < 30 && (Boolean)invoke(fast, "getWantsInput"))
                    invoke(fast, "offer", frameCtor.newInstance(offered++ * 33333L, true, 640, 480, 0, 1L, codec, new byte[0], frame));
                if (offered == 30 && !finished) { invoke(fast, "finish"); finished = true; }
                Object state = invoke(fast, "getState");
                if ((Boolean)invoke(state, "getEnded") && received.get() > before) {
                    if ((Long)invoke(state, "getDecoded") != 30L || (Long)invoke(state, "getShown") != 30L)
                        throw new AssertionError("Fast hardware decoder lost output " + state);
                    System.out.println("PASS fast hardware AVC without presentation clock: " + state);
                    done = true; break;
                }
                Thread.sleep(5);
            }
            if (!done) throw new AssertionError("Fast hardware decoder timeout " + invoke(fast, "getState"));
        } finally {
            invoke(surfaceGate, "revoke"); invoke(fast, "close");
        }
    }

    static void checkPicture(ByteBuffer pixels, int stride, int pixel, int w, int h, int angle, int[] bounds, int sample) {
        int[] rgb = {0, 1, 2, 0};
        for (int i = 0; i + 1 < bounds.length; i++) {
            for (int row : new int[]{bounds[i]+10, (bounds[i]+bounds[i+1])/2, bounds[i+1]-10}) {
                int tag = 0;
                for (int bit = 0; bit < 5; bit++) {
                    float u = (72 + 96 * bit) / 1280f, v = row / 720f;
                    int x = (int)(w * (angle == 90 ? 1-v : angle == 180 ? 1-u : angle == 270 ? v : u));
                    int y = (int)(h * (angle == 90 ? u : angle == 180 ? 1-v : angle == 270 ? 1-u : v));
                    if ((pixels.get(y*stride + x*pixel) & 255) > 128) tag |= 1 << bit;
                }
                if (tag != sample) throw new AssertionError("Mixed frame " + sample + " lane=" + i + " row=" + row + " tag=" + tag);
            }
            float mid = (bounds[i] + bounds[i+1]) / 1440f;
            int x = (int)(w * (angle == 90 ? 1-mid : angle == 270 ? mid : 0.5f));
            int y = (int)(h * (angle == 0 ? mid : angle == 180 ? 1-mid : 0.5f));
            int pos = stride * y + pixel * x;
            int red = pixels.get(pos) & 255, green = pixels.get(pos + 1) & 255, blue = pixels.get(pos + 2) & 255;
            int[] c = {red, green, blue};
            if (c[rgb[i]] < 65 || (i != 3 && c[rgb[i]] < c[(rgb[i] + 1) % 3] + 35) || (i == 3 && green < 120))
                throw new AssertionError("stripe " + i + " rotation=" + angle + " RGB=" + red + "," + green + "," + blue);
        }
    }

    // Держим часы до окончания проверки. В этот момент EGL-поток закончил FBO,
    // но ещё не отдал его SurfaceControl. Поворот применяется транзакцией целиком.
    static void checkBuffer(Object player, int[] bounds, ByteBuffer rgba, int sample) throws Exception {
        Field handler = player.getClass().getDeclaredField("handler");
        handler.setAccessible(true);
        FutureTask<Void> verify = new FutureTask<>(() -> {
            int[] fbo = new int[1];
            GLES20.glGetIntegerv(GLES20.GL_FRAMEBUFFER_BINDING, fbo, 0);
            if (fbo[0] == 0) throw new AssertionError("Viewer FBO unavailable");
            GLES20.glReadPixels(0, 0, 1280, 720, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, rgba);
            if (GLES20.glGetError() != GLES20.GL_NO_ERROR) throw new AssertionError("FBO read failed");
            checkPicture(rgba, 1280*4, 4, 1280, 720, 0, bounds, sample);
            return null;
        });
        if (!((Handler)handler.get(player)).post(verify)) throw new AssertionError("EGL stopped");
        verify.get(2, TimeUnit.SECONDS);
    }

    /** GPU draw is checked on a test-only RGBA Surface. Production never reads back pixels. */
    static void stripes(String[] args) throws Exception {
        HandlerThread images = new HandlerThread("stripe-smoke-images"); images.start();
        ImageReader reader = ImageReader.newInstance(320, 180, PixelFormat.RGBA_8888, 3);
        AtomicInteger rotation = new AtomicInteger(), pictures = new AtomicInteger();
        long[] started = new long[32], elapsed = new long[32];
        int lanes = args.length - 5;
        int[] boundaries = new int[lanes + 1];
        for (int i = 1; i < lanes; ++i) boundaries[i] = ((720*i/lanes + 7) / 16) * 16;
        boundaries[lanes] = 720;
        boolean buffered = Boolean.parseBoolean(args[4]);
        ByteBuffer rgba = buffered ? ByteBuffer.allocateDirect(1280*720*4) : null;
        AtomicReference<Throwable> problem = new AtomicReference<>();
        reader.setOnImageAvailableListener(r -> {
            try (android.media.Image image = r.acquireNextImage()) {
                if (image == null) return;
                int sample = pictures.get();
                elapsed[sample] = (System.nanoTime() - started[sample]) / 1000;
                android.media.Image.Plane plane = image.getPlanes()[0]; ByteBuffer pixels = plane.getBuffer();
                if (buffered) throw new AssertionError("Unexpected fallback to Surface");
                checkPicture(pixels, plane.getRowStride(), plane.getPixelStride(), 320, 180, rotation.get(), boundaries, sample);
                pictures.incrementAndGet();
            } catch (Throwable t) { problem.compareAndSet(null, t); }
        }, new Handler(images.getLooper()));
        Class<?> function = Class.forName("kotlin.jvm.functions.Function0");
        Class<?> stripType = type("StreamStripe");
        Constructor<?> stripe = stripType.getConstructor(int.class, int.class, int.class, int.class);
        Constructor<?> frame = type("StreamVideoPlayback$Frame").getConstructor(long.class, boolean.class,
            int.class, int.class, int.class, long.class, type("StreamVideoCodec"), byte[].class, byte[].class, stripType, boolean.class, int.class, int.class);
        Object codec = type("StreamVideoCodec").getField(args[2]).get(null);
        boolean hardwareOnly = Boolean.parseBoolean(args[3]);
        Object noop = callback(() -> {});
        Object gate = type("StreamVideoSurfaceGate").getConstructor(boolean.class).newInstance(hardwareOnly);
        SurfaceControl parent = null;
        if (buffered) {
            type("NativeLib"); // Загружает libutun с импортом HardwareBuffer.
            parent = new SurfaceControl.Builder().setName("Stream-test-hidden").build();
            Object window = type("StreamViewerWindow").getConstructor(SurfaceControl.class, int.class, int.class).newInstance(parent, 1280, 720);
            invoke(gate, "setViewer", window);
        }
        Object player = type("StreamStripedPlayback").getConstructor(long.class, Surface.class, type("StreamVideoSurfaceGate"), function, function, boolean.class)
            .newInstance(4245L, reader.getSurface(), gate, noop, noop, false);
        ByteBuffer[] data = new ByteBuffer[lanes];
        for (int i = 0; i < lanes; i++) data[i] = ByteBuffer.wrap(Files.readAllBytes(Paths.get(args[i + 5])));
        try {
            invoke(player, "start"); invoke(player, "update", buffered ? 0L : Long.MAX_VALUE, -1L, 0L);
            long deadline = System.nanoTime() + 10_000_000_000L;
            for (int sample = 0; sample < 32; sample++) {
                int turn = 90 * (sample / 8);
                rotation.set(turn);
                started[sample] = System.nanoTime();
                long pts = 1000L + sample * 33333L;
                for (int lane = 0; lane < lanes; lane++) {
                    int length = data[lane].getInt(), offset = data[lane].position();
                    data[lane].position(offset + length);
                    Object geometry = stripe.newInstance(lane, lanes, boundaries[lane], boundaries[lane + 1] - boundaries[lane]);
                    boolean key = sample % 8 == 0 || sample % 8 == lane + 2;
                    invoke(player, "offer", frame.newInstance(pts, key, 1280, 720, turn, 1L,
                        codec, new byte[0], data[lane].array(), geometry, false, offset, length));
                }
                if (sample == 31) invoke(player, "finish");
                while (pictures.get() <= sample || (sample == 31 && !(Boolean)invoke(invoke(player, "getState"), "getEnded"))) {
                    Throwable failure = (Throwable)invoke(player, "getFailure");
                    if (failure != null || problem.get() != null) throw new AssertionError("Striped player failed", failure != null ? failure : problem.get());
                    if (System.nanoTime() >= deadline) throw new AssertionError("No output sample=" + sample + " " + invoke(player, "getState"));
                    if (buffered) {
                        Object state = invoke(player, "getState");
                        if ((Long)invoke(state, "getDecodedPts") == pts && elapsed[sample] == 0) {
                            if ((Long)invoke(state, "getShownPts") >= pts) throw new AssertionError("Shown before clock");
                            elapsed[sample] = (System.nanoTime() - started[sample]) / 1000;
                            checkBuffer(player, boundaries, rgba, sample);
                            invoke(player, "update", pts, pts, 0L);
                        }
                        if ((Long)invoke(state, "getShownPts") == pts) {
                            if ((Integer)invoke(state, "getShownRotation") != turn) throw new AssertionError("Wrong rotation");
                            pictures.set(sample + 1);
                        }
                    }
                    Thread.sleep(2);
                }
            }
            java.util.Arrays.sort(elapsed, 4, 32);
            System.out.println("Offer to " + (buffered ? "FBO ready" : "RGBA ImageReader") + " after warmup us p50=" + elapsed[17] + " p95=" + elapsed[30] + " max=" + elapsed[31]);
            System.out.println("PASS " + codec + " hardwareOnly=" + hardwareOnly + " stripes=" + lanes + " buffered=" + buffered + ", 0/90/180/270 on KEY, no reset, images=" + pictures.get() + " " + invoke(player, "getState"));
        } finally { invoke(player, "close"); if (parent != null) parent.release(); reader.close(); images.quitSafely(); images.join(); }
    }
}
