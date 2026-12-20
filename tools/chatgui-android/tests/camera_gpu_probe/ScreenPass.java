package org.utunlab.cameragpu;

import android.graphics.SurfaceTexture;
import android.opengl.GLES11Ext;
import android.view.Choreographer;
import android.view.Surface;
import java.io.*;
import java.nio.*;
import java.util.ArrayDeque;
import static android.opengl.GLES20.*;

/** Один OES-проход в окно дисплея. Все методы исполняются на UI-потоке с текущим EGL-контекстом. */
final class ScreenPass implements AutoCloseable {
    final Probe app;
    final boolean vsync, paced;
    final long[] warmup = new long[48];
    int warm, settling = 16;
    boolean calibrated;
    long playoutOffset, anchor, lastPresent, lastSource;
    double periodNs;
    void observePresentation(long pts, long submitted, long ready, long latch, long present) {
        if (!paced || present <= 0)
            return;
        long sourceGap = pts - lastSource;
        if (lastSource != 0 && (sourceGap <= 0 || sourceGap > 150_000_000L)) {
            warm = 0;
            settling = 16;
            calibrated = false;
            lastPresent = 0;
        }
        lastSource = pts;
        double nominal = 1e9 / app.getDisplay().getRefreshRate();
        if (periodNs == 0 || Math.abs(periodNs - nominal) > nominal * .12) {
            periodNs = nominal;
            warm = 0;
            settling = 16;
            calibrated = false;
            lastPresent = 0;
        }
        if (lastPresent > 0) {
            long diff = present - lastPresent;
            long cycles = Math.round(diff / periodNs);
            if (cycles >= 1 && cycles <= 5) {
                double observed = (double)diff / cycles;
                if (Math.abs(observed - periodNs) < periodNs * .025)
                    periodNs += (observed - periodNs) * .05;
            }
        }
        anchor = lastPresent = present;
        if (settling > 0) {
            settling--;
            return;
        }
        // Готовность GPU и время от latch до показа не включают назначенное нами ожидание очереди.
        long gpuReady = ready > 0 ? ready : submitted;
        long composition = latch > 0 && latch <= present ? present - latch : Math.round(periodNs);
        warmup[warm++] = gpuReady - pts + composition;
        if (warm == warmup.length) {
            java.util.Arrays.sort(warmup);
            // Округление к ближайшему VSYNC может сдвинуть показ на полпериода назад.
            long measured = warmup[45] + Math.round(.6 * periodNs);
            if (!calibrated) {
                playoutOffset = measured;
                calibrated = true;
                app.log("SCREEN pacing calibrated ready-to-latch margin periods=0.6 sample=P95");
            } else {
                long step = Math.round(periodNs / 16);
                playoutOffset += Math.max(-step, Math.min(step, measured - playoutOffset));
            }
            warm = 0;
        }
    }
    final SurfaceTexture texture;
    final Surface surface;
    final PrintWriter times;
    final int program, tex, position, transform, rotation;
    final float[] matrix = new float[16];
    final FloatBuffer vertices = ByteBuffer.allocateDirect(6 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
    final ArrayDeque<long[]> pending = new ArrayDeque<>();
    boolean scheduled, closed;
    long available, callbacks, draws;
    int orientation = 270;
    boolean mirror;
    static int shader(int type, String source) {
        int id = glCreateShader(type);
        glShaderSource(id, source);
        glCompileShader(id);
        int[] ok = {0};
        glGetShaderiv(id, GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0)
            throw new IllegalStateException(glGetShaderInfoLog(id));
        return id;
    }
    ScreenPass(Probe owner, boolean sync, boolean mirrored) throws IOException {
        app = owner;
        vsync = sync;
        paced = owner.screenMode.endsWith("paced");
        mirror = mirrored;
        int[] name = {0};
        glGenTextures(1, name, 0);
        tex = name[0];
        glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex);
        glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        texture = new SurfaceTexture(tex);
        texture.setDefaultBufferSize(app.width, app.height);
        surface = new Surface(texture);
        int vert = shader(GL_VERTEX_SHADER, "attribute vec2 p;uniform mat4 m;uniform mat2 r;varying vec2 uv;"
                                                + "void main(){gl_Position=vec4(p,0.,1.);uv=(m*vec4(r*(p*.5)+.5,0.,1.)).xy;}");
        int frag = shader(GL_FRAGMENT_SHADER, "#extension GL_OES_EGL_image_external : require\nprecision mediump float;"
                                                  + "varying vec2 uv;uniform samplerExternalOES s;void main(){gl_FragColor=texture2D(s,uv);}");
        program = glCreateProgram();
        glAttachShader(program, vert);
        glAttachShader(program, frag);
        glLinkProgram(program);
        int[] ok = {0};
        glGetProgramiv(program, GL_LINK_STATUS, ok, 0);
        if (ok[0] == 0)
            throw new IOException(glGetProgramInfoLog(program));
        glDeleteShader(vert);
        glDeleteShader(frag);
        position = glGetAttribLocation(program, "p");
        transform = glGetUniformLocation(program, "m");
        rotation = glGetUniformLocation(program, "r");
        vertices.put(new float[] {-1, -1, 3, -1, -1, 3}).position(0);
        times = new PrintWriter(new File(app.getFilesDir(), "render.csv"));
        times.println("texture_ns,available_ns,vsync_ns,start_ns,updated_ns,draw_called_ns,before_swap_ns,after_swap_ns,egl_id,requested_present_ns,render_complete_" +
                      "ns,latch_ns,compose_start_ns,present_ns");
        texture.setOnFrameAvailableListener(t -> {
            if (closed || app.ended)
                return;
            callbacks++;
            available = System.nanoTime();
            if (scheduled)
                return;
            if (vsync) {
                scheduled = true;
                Choreographer.getInstance().postFrameCallback(this::render);
            } else
                render(0);
        }, app.ui);
    }
    void render(long tick) {
        if (closed || app.ended)
            return;
        scheduled = false;
        try {
            long start = System.nanoTime();
            app.current(app.displayVideo);
            texture.updateTexImage();
            texture.getTransformMatrix(matrix);
            long stamp = texture.getTimestamp(), updated = System.nanoTime();
            glDisable(GL_SCISSOR_TEST);
            glClearColor(.06f, .06f, .06f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            int areaH = app.videoHeight;
            boolean portrait = orientation % 180 != 0;
            float aspect = portrait ? (float)app.height / app.width : (float)app.width / app.height;
            int width = Math.min(app.videoWidth, Math.round(areaH * aspect)), height = Math.round(width / aspect);
            glViewport((app.videoWidth - width) / 2, (areaH - height) / 2, width, height);
            glUseProgram(program);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex);
            glUniformMatrix4fv(transform, 1, false, matrix, 0);
            double angle = Math.toRadians(orientation);
            float c = (float)Math.cos(angle), s = (float)Math.sin(angle), flip = mirror ? -1 : 1;
            glUniformMatrix2fv(rotation, 1, false, new float[] {c * flip, s * flip, -s, c}, 0);
            glEnableVertexAttribArray(position);
            glVertexAttribPointer(position, 2, GL_FLOAT, false, 0, vertices);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            long issued = System.nanoTime();
            long id = Probe.frameId(), before = System.nanoTime(), requested = 0;
            if (paced && calibrated) {
                long period = Math.round(periodNs);
                long target = anchor + Math.round((double)(stamp + playoutOffset - anchor) / period) * period;
                if (target > before && target - before < 4 * period) {
                    requested = target - period / 2;
                    if (!android.opengl.EGLExt.eglPresentationTimeANDROID(app.display, app.displayVideo, requested))
                        throw new IOException("eglPresentationTime display");
                }
            }
            if (!android.opengl.EGL14.eglSwapBuffers(app.display, app.displayVideo))
                throw new IOException("display swap");
            long after = System.nanoTime();
            draws++;
            pending.add(new long[] {stamp, available, tick, start, updated, issued, before, after, id, requested});
            if (draws % 120 == 0)
                app.log("SCREEN actualHz=" + app.getDisplay().getRefreshRate() + " drawn=" + draws);
            collect(false);
        } catch (Exception e) {
            app.fail("display render " + e);
        }
    }
    void collect(boolean finish) {
        long now = System.nanoTime();
        while (!pending.isEmpty()) {
            long[] ev = pending.peek();
            if (!finish && now - ev[7] < 100_000_000L)
                break;
            long[] egl = Probe.displayStages(ev[8]);
            if (!finish && egl[3] == -2 && now - ev[7] < 500_000_000L)
                break;
            observePresentation(ev[0], ev[6], egl[0], egl[1], egl[3]);
            StringBuilder row = new StringBuilder();
            for (long v : ev)
                row.append(v).append(',');
            for (int i = 0; i < egl.length; i++) {
                if (i > 0)
                    row.append(',');
                row.append(egl[i]);
            }
            times.println(row);
            pending.remove();
        }
    }
    public void close() {
        closed = true;
        collect(true);
        times.close();
        texture.setOnFrameAvailableListener(null);
        surface.release();
        texture.release();
        glDeleteTextures(1, new int[] {tex}, 0);
        glDeleteProgram(program);
        app.log("SCREEN callbacks=" + callbacks + " drawn=" + draws + " vsync=" + vsync);
    }
}
