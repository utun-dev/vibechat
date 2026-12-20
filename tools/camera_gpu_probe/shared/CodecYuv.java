package org.utunlab.cameragpu;

import android.hardware.DataSpace;
import android.hardware.HardwareBuffer;
import android.hardware.SyncFence;
import android.media.Image;
import android.media.ImageWriter;
import android.opengl.*;
import android.view.Surface;
import java.io.IOException;
import java.time.Duration;

/** Доступ к YUV-слотам Surface энкодера и передача fence записи GPU (API 33+). */
final class CodecYuv implements AutoCloseable {
    final ImageWriter writer;
    Image image;
    HardwareBuffer buffer;
    CodecYuv(Surface surface, int w, int h) {
        writer = new ImageWriter.Builder(surface)
                     .setWidthAndHeight(w, h)
                     .setMaxImages(3)
                     .setHardwareBufferFormat(HardwareBuffer.YCBCR_420_888)
                     .setDataSpace(DataSpace.DATASPACE_BT709)
                     .setUsage(HardwareBuffer.USAGE_GPU_COLOR_OUTPUT | HardwareBuffer.USAGE_VIDEO_ENCODE)
                     .build();
    }
    HardwareBuffer dequeue() throws IOException {
        image = writer.dequeueInputImage();
        try (SyncFence fd = image.getFence()) {
            if (fd.isValid() && !fd.await(Duration.ofMillis(200)))
                throw new IOException("codec YUV acquire fence timeout");
        }
        buffer = image.getHardwareBuffer();
        if (buffer == null)
            throw new IOException("codec YUV image has no HardwareBuffer");
        return buffer;
    }
    static SyncFence completion() throws IOException {
        EGLDisplay d = EGL14.eglGetCurrentDisplay();
        EGLSync sync = EGL15.eglCreateSync(d, EGLExt.EGL_SYNC_NATIVE_FENCE_ANDROID, new long[] {EGL14.EGL_NONE}, 0);
        if (sync == null || sync == EGL15.EGL_NO_SYNC)
            throw new IOException("YUV native fence allocation");
        try {
            GLES20.glFlush();
            return EGLExt.eglDupNativeFenceFDANDROID(d, sync);
        } finally {
            EGL15.eglDestroySync(d, sync);
        }
    }
    void submit(long timestamp) throws IOException {
        try (SyncFence fd = completion()) {
            if (!fd.isValid()) throw new IOException("invalid YUV completion fence");
            image.setFence(fd);
        }
        image.setTimestamp(timestamp);
        writer.queueInputImage(image);
        image = null;
        buffer.close();
        buffer = null;
    }
    public void close() {
        if (buffer != null)
            buffer.close();
        if (image != null)
            image.close();
        writer.close();
    }
}
