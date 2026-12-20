package org.utunlab.cameragpu;
import android.app.Activity;
import android.graphics.*;
import android.hardware.camera2.*;
import android.hardware.camera2.params.*;
import android.media.*;
import android.opengl.*;
import android.os.*;
import android.util.*;
import android.view.*;
import java.util.*;
import java.io.*;
import java.nio.ByteBuffer;
import static android.opengl.EGL14.*;
import static android.opengl.GLES20.*;

public final class Probe extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("probe");
    }
    static native int startTimes();
    static native long[] displayStages(long id);
    ScreenPass screen;
    Surface videoWindow;
    EGLConfig cfg;
    EGLSurface displayVideo;
    int videoWidth, videoHeight, requestedHz;
    boolean launched;
    boolean directLayer() {
        return screenMode != null && screenMode.endsWith("-layer");
    }
    String screenMode;
    LoopDecoder loopDecoder;
    CodecYuv yuvWriter;
    android.hardware.HardwareBuffer dequeueYuv() throws IOException {
        return yuvWriter.dequeue();
    }
    void queueYuv(long ts) throws IOException {
        yuvWriter.submit(ts);
    }
    static native long frameId();
    static native long frameTime(long id, boolean present);
    native Surface openGpu(Surface encoder, int rawWidth, int rawHeight, int width, int height, int cfa, int[] black, int white, String path,
                           String route, boolean early, boolean verify, boolean scalar, boolean noTimer);
    static native void setColor(long timestamp, float[] gains, float[] matrix);
    static native void closeGpu();
    final java.util.concurrent.ConcurrentLinkedQueue<Integer> inputSlots = new java.util.concurrent.ConcurrentLinkedQueue<>();
    boolean layoutLogged;
    // Вызывается GPU-потоком после завершения compute. Плоскости проверяем на реальном входном слоте.
    boolean deliver(ByteBuffer source, long pts) {
        Integer idx = inputSlots.poll();
        if (idx == null)
            return false;
        try {
            Image im = encoder.getInputImage(idx);
            if (im == null)
                throw new IOException("codec has no accessible input image");
            try {
                Image.Plane[] planes = im.getPlanes();
                int size = copyNv12(source, planes[0].getBuffer().slice(), planes[1].getBuffer().slice(), planes[2].getBuffer().slice(), width,
                                    height, planes[0].getRowStride(), planes[1].getRowStride(), planes[2].getRowStride(),
                                    planes[1].getPixelStride(), planes[2].getPixelStride());
                long copied = System.nanoTime();
                if (size < 0)
                    throw new IOException("incompatible input plane layout");
                if (!layoutLogged) {
                    log("NV12 codec Y/U/V strides=" + planes[0].getRowStride() + "/" + planes[1].getRowStride() + "/" + planes[2].getRowStride() +
                        " chroma pixelStride=" + planes[1].getPixelStride() + " submittedBytes=" + size);
                    try (android.hardware.HardwareBuffer hb = im.getHardwareBuffer()) {
                        log("NV12 codec exposes HardwareBuffer=" +
                            (hb == null ? "null" : ("format=" + hb.getFormat() + " usage=" + hb.getUsage())));
                    } catch (UnsupportedOperationException e) {
                        log("NV12 codec HardwareBuffer unavailable: " + e);
                    }
                    layoutLogged = true;
                }
                im.close();
                im = null;
                encoder.queueInputBuffer(idx, 0, size, pts, 0);
                codecTiming(copied, System.nanoTime());
            } finally {
                if (im != null)
                    im.close();
            }
            return true;
        } catch (Exception e) {
            fail("NV12 submission " + e);
            return false;
        }
    }
    static native void codecTiming(long copied, long queued);
    static native int copyNv12(ByteBuffer source, ByteBuffer y, ByteBuffer u, ByteBuffer v, int w, int h, int ys, int us, int vs, int up, int vp);
    final Handler ui = new Handler(Looper.getMainLooper());
    final HandlerThread cameraThread = new HandlerThread("CameraControl"), codecThread = new HandlerThread("CodecDrain");
    Handler cam, codecHandler;
    CameraDevice device;
    CameraCaptureSession session;
    MediaCodec encoder;
    Surface encoderSurface, input, preview;
    SurfaceTexture previewTexture;
    volatile boolean ended;
    boolean manual, keepVideo, gpuOpened, chart;
    String trial, route, camera;
    int seconds, width, height, w, h, seq = -1, phase, flags, count, captures, losses, failures;
    PrintWriter stimuli, meta, packets;
    BufferedOutputStream video;
    EGLDisplay display;
    EGLContext context;
    EGLSurface win;
    final ArrayDeque<long[]> pending = new ArrayDeque<>();
    static final float[][] CHART = {{.10f, .10f, .10f}, {.80f, .80f, .80f}, {.75f, .15f, .15f}, {.15f, .75f, .15f},
                                    {.15f, .15f, .75f}, {.75f, .65f, .15f}, {.15f, .65f, .70f}, {.75f, .48f, .38f}};
    final Random random = new Random(94831);
    long nextChange, deadline;
    void log(String s) {
        Log.i("CameraGpuProbe", s);
    }
    void fail(String s) {
        Log.e("CameraGpuProbe", "FAIL " + trial + " " + s);
        ui.post(this::stop);
    }
    public void onCreate(Bundle b) {
        super.onCreate(b);
        route = getIntent().getStringExtra("route");
        camera = getIntent().getStringExtra("camera");
        screenMode = getIntent().getStringExtra("screen");
        chart = getIntent().getBooleanExtra("chart", false);
        manual = getIntent().getBooleanExtra("manual", true);
        keepVideo = getIntent().getBooleanExtra("video", true);
        width = getIntent().getIntExtra("width", 1280);
        height = getIntent().getIntExtra("height", 720);
        seconds = getIntent().getIntExtra("seconds", 32);
        trial = route + " id=" + camera;
        cameraThread.start();
        codecThread.start();
        cam = new Handler(cameraThread.getLooper());
        codecHandler = new Handler(codecThread.getLooper());
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON | WindowManager.LayoutParams.FLAG_FULLSCREEN);
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.screenBrightness = .85f;
        lp.layoutInDisplayCutoutMode = 1;
        getWindow().setAttributes(lp);
        getWindow().getDecorView().setSystemUiVisibility(5894);
        SurfaceView v = new SurfaceView(this);
        v.getHolder().addCallback(this);
        requestedHz = getIntent().getIntExtra("hz", 0);
        if (requestedHz > 0) {
            WindowManager.LayoutParams attr = getWindow().getAttributes();
            android.view.Display.Mode current = getDisplay().getMode();
            for (android.view.Display.Mode m : getDisplay().getSupportedModes())
                if (Math.abs(m.getRefreshRate() - requestedHz) < 1 && m.getPhysicalWidth() == current.getPhysicalWidth() &&
                    m.getPhysicalHeight() == current.getPhysicalHeight()) {
                    attr.preferredDisplayModeId = m.getModeId();
                    getWindow().setAttributes(attr);
                    break;
                }
        }
        if (screenMode == null)
            setContentView(v);
        else {
            android.widget.LinearLayout layout = new android.widget.LinearLayout(this);
            layout.setOrientation(1);
            layout.addView(v, new android.widget.LinearLayout.LayoutParams(-1, 0, 2));
            SurfaceView second = new SurfaceView(this);
            if (directLayer()) {
                second.getHolder().setFixedSize(width, height);
                log("DIRECT_LAYER view=" + Integer.toHexString(System.identityHashCode(second)));
            }
            layout.addView(second, new android.widget.LinearLayout.LayoutParams(-1, 0, 3));
            second.getHolder().addCallback(new SurfaceHolder.Callback() {
                public void surfaceCreated(SurfaceHolder holder) {
                    videoWindow = holder.getSurface();
                    tryLaunch();
                }
                public void surfaceChanged(SurfaceHolder h, int f, int w, int height) {}
                public void surfaceDestroyed(SurfaceHolder h) {
                    stop();
                }
            });
            setContentView(layout);
        }
    }
    public void surfaceCreated(SurfaceHolder holder) {
        try {
            stimuli = new PrintWriter(new File(getFilesDir(), "display.csv"));
            stimuli.println("seq,phase,id,before_swap_ns,after_swap_ns,present_ns,latch_ns");
            display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if (!eglInitialize(display, new int[1], 0, new int[1], 0))
                throw new Exception("eglInitialize");
            EGLConfig[] config = new EGLConfig[1];
            int[] cnt = new int[1];
            int[] attrs = {EGL_RENDERABLE_TYPE,
                           EGL_OPENGL_ES2_BIT,
                           EGL_SURFACE_TYPE,
                           EGL_WINDOW_BIT,
                           EGL_RED_SIZE,
                           8,
                           EGL_GREEN_SIZE,
                           8,
                           EGL_BLUE_SIZE,
                           8,
                           EGL_NONE};
            if (!eglChooseConfig(display, attrs, 0, config, 0, 1, cnt, 0) || cnt[0] == 0)
                throw new Exception("eglChooseConfig");
            cfg = config[0];
            context = eglCreateContext(display, config[0], EGL_NO_CONTEXT, new int[] {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE}, 0);
            win = eglCreateWindowSurface(display, config[0], holder.getSurface(), new int[] {EGL_NONE}, 0);
            if (!eglMakeCurrent(display, win, win, context))
                throw new Exception("eglMakeCurrent " + eglGetError());
            flags = startTimes();
            int[] val = new int[1];
            eglQuerySurface(display, win, EGL_WIDTH, val, 0);
            w = val[0];
            eglQuerySurface(display, win, EGL_HEIGHT, val, 0);
            h = val[0];
            log("DISPLAY " + trial + " size=" + w + "x" + h + " timing_flags=" + flags + " hz=" + getDisplay().getRefreshRate());
            tryLaunch();
        } catch (Exception e) {
            fail(e.toString());
        }
    }
    void current(EGLSurface surface) {
        if (!eglMakeCurrent(display, surface, surface, context))
            throw new IllegalStateException("eglMakeCurrent " + eglGetError());
    }
    void tryLaunch() {
        if (launched || ended || win == null || (screenMode != null && videoWindow == null))
            return;
        try {
            launched = true;
            if (screenMode != null && !directLayer()) {
                if (requestedHz > 0)
                    videoWindow.setFrameRate(requestedHz, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT, Surface.CHANGE_FRAME_RATE_ALWAYS);
                displayVideo = eglCreateWindowSurface(display, cfg, videoWindow, new int[] {EGL_NONE}, 0);
                current(displayVideo);
                int[] dim = {0};
                eglQuerySurface(display, displayVideo, EGL_WIDTH, dim, 0);
                videoWidth = dim[0];
                eglQuerySurface(display, displayVideo, EGL_HEIGHT, dim, 0);
                videoHeight = dim[0];
                int supported = startTimes();
                screen = new ScreenPass(this, screenMode.endsWith("vsync"), screenMode.startsWith("preview"));
                log("SCREEN separate layer " + videoWidth + "x" + videoHeight + " timestamp flags=" + supported + " requestedHz=" + requestedHz);
            }
            nextChange = System.nanoTime() + 2_000_000_000L;
            deadline = nextChange + seconds * 1_000_000_000L;
            draw();
            cam.post(this::open);
        } catch (Exception e) {
            fail("display setup " + e);
        }
    }
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}
    public void surfaceDestroyed(SurfaceHolder holder) {
        stop();
    }
    void draw() {
        if (ended)
            return;
        long now = System.nanoTime();
        if (now > deadline) {
            stop();
            return;
        }
        if (screen != null)
            current(win);
        boolean change = paintMarker(now);
        long id = change ? frameId() : -1, before = System.nanoTime();
        if (!eglSwapBuffers(display, win)) {
            fail("eglSwap error=" + eglGetError());
            return;
        }
        recordMarker(change, id, before, System.nanoTime());
        ui.postDelayed(this::draw, 21);
    }
    boolean paintMarker(long now) {
        boolean change = now >= nextChange && now < deadline - 1_000_000_000L;
        if (change) {
            ++seq;
            phase = chart ? seq % 8 : 1 - phase;
            nextChange = now + (370 + random.nextInt(240)) * 1_000_000L;
        }
        glDisable(GL_SCISSOR_TEST);
        glClearColor(.06f, .06f, .06f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        for (int i = 0; i < 2; i++) {
            float v = (phase == i) ? .94f : .08f;
            int bottom = screenMode == null ? h * 6 / 10 : 0;
            glScissor(i * w / 2, bottom, w / 2, h - bottom);
            if (chart) {
                float[] c = CHART[phase];
                glClearColor(c[0], c[1], c[2], 1);
            } else
                glClearColor(v, v, v, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        return change;
    }
    void recordMarker(boolean change, long id, long before, long after) {
        long now = after;
        if (change)
            pending.add(new long[] {seq, phase, id, before, after});
        for (Iterator<long[]> it = pending.iterator(); it.hasNext();) {
            long[] ev = it.next();
            if (now - ev[3] < 100_000_000L)
                continue;
            long present = (flags & 1) != 0 ? frameTime(ev[2], true) : -1, latch = (flags & 2) != 0 ? frameTime(ev[2], false) : -1;
            if ((present == -2 || latch == -2) && now - ev[3] < 400_000_000L)
                continue;
            stimuli.println(ev[0] + "," + ev[1] + "," + ev[2] + "," + ev[3] + "," + ev[4] + "," + present + "," + latch);
            it.remove();
        }
    }
    Size inputSize(Size[] sizes) {
        return Arrays.stream(sizes)
            .filter(s -> s.getWidth() >= width && s.getHeight() >= height)
            .min(Comparator.<Size>comparingLong(s -> (long)s.getWidth() * s.getHeight())
                     .thenComparingDouble(s -> Math.abs((double)s.getWidth() / s.getHeight() - (double)width / height)))
            .orElseThrow(() -> new IllegalArgumentException("No input covering " + width + "x" + height));
    }
    void open() {
        try {
            if (route == null || camera == null)
                throw new IOException("Missing camera or route in launch arguments");
            if (route.startsWith("writer") && Build.VERSION.SDK_INT < 33)
                throw new IOException("ImageWriter YUV output with SyncFence requires Android API 33");
            CameraManager manager = getSystemService(CameraManager.class);
            CameraCharacteristics c = manager.getCameraCharacteristics(camera);
            if (c.get(CameraCharacteristics.LENS_FACING) != CameraCharacteristics.LENS_FACING_FRONT)
                throw new IOException("not a front camera");
            StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            boolean direct = "direct".equals(route);
            Size size = inputSize(direct ? map.getOutputSizes(MediaCodec.class) : map.getOutputSizes(ImageFormat.RAW_SENSOR));
            if (direct && (size.getWidth() != width || size.getHeight() != height))
                throw new IOException("Exact direct Surface size unavailable");
            log("INPUT " + trial + " size=" + size + " output=" + width + "x" + height + " manual=" + manual);
            meta = new PrintWriter(new File(getFilesDir(), "meta.csv"));
            meta.println("sensor_ns,exposure_ns,skew_ns,duration_ns");
            prepareEncoder();
            if (route.startsWith("writer"))
                yuvWriter = new CodecYuv(encoderSurface, width, height);
            input = encoderSurface;
            if (!direct) {
                int[] black = new int[4];
                c.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN).copyTo(black, 0);
                input = openGpu(encoderSurface, size.getWidth(), size.getHeight(), width, height,
                                c.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT), black,
                                c.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL), new File(getFilesDir(), "gpu.csv").getPath(), route,
                                getIntent().getBooleanExtra("early", false), getIntent().getBooleanExtra("verify", false),
                                getIntent().getBooleanExtra("scalar", false), getIntent().getBooleanExtra("noTimer", false));
                gpuOpened = input != null;
                if (!gpuOpened)
                    throw new IOException("GPU route unavailable; see native log");
            }
            // Дренируем второй выход в потоке его GL-контекста, как в контрольном режиме камеры.
            ui.post(() -> {
                try {
                    if (screen != null)
                        screen.orientation = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
                    if ("preview-layer".equals(screenMode))
                        preview = videoWindow;
                    else if (screen != null && screenMode.startsWith("preview"))
                        preview = screen.surface;
                    else {
                        int[] tex = {0};
                        glGenTextures(1, tex, 0);
                        glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex[0]);
                        previewTexture = new SurfaceTexture(tex[0]);
                        previewTexture.setDefaultBufferSize(width, height);
                        previewTexture.setOnFrameAvailableListener(t -> {
                            if (!ended)
                                t.updateTexImage();
                        }, ui);
                        preview = new Surface(previewTexture);
                    }
                    cam.post(() -> {
                        try {
                            if (ended)
                                return;
                            manager.openCamera(camera, new CameraDevice.StateCallback() {
                                public void onOpened(CameraDevice d) {
                                    if (ended) {
                                        d.close();
                                        return;
                                    }
                                    device = d;
                                    configure();
                                }
                                public void onDisconnected(CameraDevice d) {
                                    d.close();
                                    fail("disconnected");
                                }
                                public void onError(CameraDevice d, int err) {
                                    d.close();
                                    fail("camera error " + err);
                                }
                            }, cam);
                        } catch (Exception e) {
                            fail(e.toString());
                        }
                    });
                } catch (Exception e) {
                    fail("preview " + e);
                }
            });
        } catch (Exception e) {
            fail(e.toString());
        }
    }
    void prepareEncoder() throws IOException {
        MediaFormat f = MediaFormat.createVideoFormat("video/avc", width, height);
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, route.startsWith("packed") ? MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar
                                                                              : MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        f.setInteger(MediaFormat.KEY_FRAME_RATE, 30);
        f.setInteger(MediaFormat.KEY_BIT_RATE, 4000000);
        f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        f.setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline);
        f.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
        f.setInteger(MediaFormat.KEY_LATENCY, 0);
        f.setInteger(MediaFormat.KEY_PRIORITY, 0);
        f.setInteger(MediaFormat.KEY_OPERATING_RATE, 120);
        f.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709);
        f.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
        f.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
        String name = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findEncoderForFormat(f);
        if (name == null)
            throw new IOException("No AVC encoder for " + f);
        encoder = MediaCodec.createByCodecName(name);
        if (!encoder.getCodecInfo().isHardwareAccelerated())
            throw new IOException("Selected software encoder " + name);
        log("ENCODER " + name + " " + f);
        if (keepVideo)
            video = new BufferedOutputStream(new FileOutputStream(new File(getFilesDir(), "video.h264")), 262144);
        packets = new PrintWriter(new File(getFilesDir(), "packets.csv"));
        packets.println("pts_us,arrival_ns,boottime_ns");
        encoder.setCallback(new MediaCodec.Callback() {
            byte[] copy = new byte[65536];
            public void onInputBufferAvailable(MediaCodec c, int idx) {
                if (!ended)
                    inputSlots.add(idx);
            }
            public void onError(MediaCodec c, MediaCodec.CodecException e) {
                fail("encoder " + e);
            }
            public void onOutputFormatChanged(MediaCodec c, MediaFormat f) {
                log("FORMAT " + f);
                if (screenMode != null && screenMode.startsWith("decoder"))
                    try {
                        loopDecoder = new LoopDecoder(Probe.this, f, directLayer() ? videoWindow : screen.surface);
                    } catch (Exception e) {
                        fail("decoder creation " + e);
                    }
            }
            public void onOutputBufferAvailable(MediaCodec c, int idx, MediaCodec.BufferInfo b) {
                try {
                    if (!ended && b.size > 0) {
                        ByteBuffer buf = c.getOutputBuffer(idx);
                        buf.position(b.offset);
                        buf.limit(b.offset + b.size);
                        if (copy.length < b.size)
                            copy = new byte[b.size];
                        buf.get(copy, 0, b.size);
                        long arrived = System.nanoTime(), boot = SystemClock.elapsedRealtimeNanos();
                        if (video != null)
                            video.write(copy, 0, b.size);
                        if ((b.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                            packets.println(b.presentationTimeUs + "," + arrived + "," + boot);
                            if (loopDecoder != null)
                                loopDecoder.packet(copy, b.size, b.presentationTimeUs, arrived);
                            count++;
                        }
                    }
                } catch (Exception e) {
                    fail("encoded data " + e);
                } finally {
                    c.releaseOutputBuffer(idx, false);
                }
            }
        }, codecHandler);
        encoder.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        if (!route.startsWith("packed"))
            encoderSurface = encoder.createInputSurface();
        encoder.start();
    }
    void configure() {
        try {
            CaptureRequest.Builder b = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
            b.addTarget(input);
            b.addTarget(preview);
            b.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(30, 30));
            if (manual) {
                b.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF);
                b.set(CaptureRequest.SENSOR_FRAME_DURATION, 33333333L);
                b.set(CaptureRequest.SENSOR_EXPOSURE_TIME, 4000000L);
                b.set(CaptureRequest.SENSOR_SENSITIVITY, 1200);
            }
            SessionConfiguration config = new SessionConfiguration(
                0, Arrays.asList(new OutputConfiguration(input), new OutputConfiguration(preview)), cam::post,
                new CameraCaptureSession.StateCallback() {
                    public void onConfigureFailed(CameraCaptureSession s) {
                        fail("session configuration rejected");
                    }
                    public void onConfigured(CameraCaptureSession s) {
                        if (ended) {
                            s.close();
                            return;
                        }
                        session = s;
                        try {
                            s.setRepeatingRequest(b.build(), new CameraCaptureSession.CaptureCallback() {
                                public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest req, TotalCaptureResult r) {
                                    if (ended)
                                        return;
                                    long sensor = r.get(CaptureResult.SENSOR_TIMESTAMP);
                                    meta.println(sensor + "," + r.get(CaptureResult.SENSOR_EXPOSURE_TIME) + "," +
                                                 r.get(CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW) + "," +
                                                 r.get(CaptureResult.SENSOR_FRAME_DURATION));
                                    if (gpuOpened)
                                        color(r, sensor);
                                    captures++;
                                }
                                public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
                                    if (++failures == 1)
                                        log("capture failed reason=" + f.getReason());
                                }
                                public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest r, Surface t, long fr) {
                                    if (++losses == 1)
                                        log("buffer lost frame=" + fr);
                                }
                            }, cam);
                        } catch (Exception e) {
                            fail(e.toString());
                        }
                    }
                });
            config.setSessionParameters(b.build());
            device.createCaptureSession(config);
        } catch (Exception e) {
            fail(e.toString());
        }
    }
    void color(TotalCaptureResult r, long sensor) {
        RggbChannelVector g = r.get(CaptureResult.COLOR_CORRECTION_GAINS);
        ColorSpaceTransform m = r.get(CaptureResult.COLOR_CORRECTION_TRANSFORM);
        if (captures == 5)
            log("COLOR gains=" + g + " matrix=" + m);
        if (g == null || m == null)
            return;
        float[] gains = new float[4], matrix = new float[9];
        g.copyTo(gains, 0);
        for (int col = 0; col < 3; col++)
            for (int row = 0; row < 3; row++)
                matrix[col * 3 + row] = m.getElement(col, row).floatValue();
        setColor(sensor, gains, matrix);
    }
    void stop() {
        if (ended)
            return;
        ended = true;
        if (stimuli != null)
            stimuli.close();
        cam.post(() -> {
            try {
                if (session != null)
                    session.close();
                if (device != null)
                    device.close();
                if (gpuOpened) {
                    closeGpu();
                    input.release();
                }
                if (yuvWriter != null)
                    yuvWriter.close();
                if (meta != null)
                    meta.close();
            } catch (Exception e) {
                Log.e("CameraGpuProbe", "FAIL camera release", e);
            }
            codecHandler.post(() -> {
                try {
                    if (loopDecoder != null)
                        loopDecoder.close();
                    if (encoder != null)
                        encoder.release();
                    if (encoderSurface != null)
                        encoderSurface.release();
                    if (video != null)
                        video.close();
                    if (packets != null)
                        packets.close();
                } catch (Exception e) {
                    Log.e("CameraGpuProbe", "FAIL codec release", e);
                }
                ui.post(() -> {
                    if (screen != null) {
                        current(displayVideo);
                        screen.close();
                        eglDestroySurface(display, displayVideo);
                    }
                    if (preview != null && preview != videoWindow && (screen == null || preview != screen.surface))
                        preview.release();
                    if (previewTexture != null)
                        previewTexture.release();
                    if (display != null) {
                        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                        if (win != null)
                            eglDestroySurface(display, win);
                        if (context != null)
                            eglDestroyContext(display, context);
                        eglTerminate(display);
                    }
                    log("DONE " + trial + " encoded=" + count + " captures=" + captures + " changes=" + (seq + 1) + " failures=" + failures +
                        " lost=" + losses);
                    cameraThread.quitSafely();
                    codecThread.quitSafely();
                    finish();
                });
            });
        });
    }
}
