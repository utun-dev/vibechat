#include <jni.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

JNIEXPORT jint JNICALL Java_org_utunlab_cameragpu_Probe_startTimes(JNIEnv *env, jclass cls) {
    EGLDisplay d = eglGetCurrentDisplay();
    EGLSurface s = eglGetCurrentSurface(EGL_DRAW);
    PFNEGLGETFRAMETIMESTAMPSUPPORTEDANDROIDPROC test = (void *)eglGetProcAddress("eglGetFrameTimestampSupportedANDROID");
    if (!test || !eglSurfaceAttrib(d, s, EGL_TIMESTAMPS_ANDROID, EGL_TRUE))
        return 0;
    return (test(d, s, EGL_DISPLAY_PRESENT_TIME_ANDROID) ? 1 : 0) | (test(d, s, EGL_COMPOSITION_LATCH_TIME_ANDROID) ? 2 : 0);
}
JNIEXPORT jlong JNICALL Java_org_utunlab_cameragpu_Probe_frameId(JNIEnv *env, jclass cls) {
    PFNEGLGETNEXTFRAMEIDANDROIDPROC get = (void *)eglGetProcAddress("eglGetNextFrameIdANDROID");
    EGLuint64KHR id = 0;
    return get && get(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW), &id) ? (jlong)id : -1;
}
JNIEXPORT jlong JNICALL Java_org_utunlab_cameragpu_Probe_frameTime(JNIEnv *env, jclass cls, jlong id, jboolean present) {
    PFNEGLGETFRAMETIMESTAMPSANDROIDPROC get = (void *)eglGetProcAddress("eglGetFrameTimestampsANDROID");
    EGLint name = present ? EGL_DISPLAY_PRESENT_TIME_ANDROID : EGL_COMPOSITION_LATCH_TIME_ANDROID;
    EGLnsecsANDROID t = -1;
    return get && get(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW), id, 1, &name, &t) ? (jlong)t : -1;
}

JNIEXPORT jlongArray JNICALL Java_org_utunlab_cameragpu_Probe_displayStages(JNIEnv *env, jclass cls, jlong id) {
    EGLDisplay d = eglGetCurrentDisplay();
    EGLSurface s = eglGetCurrentSurface(EGL_DRAW);
    PFNEGLGETFRAMETIMESTAMPSUPPORTEDANDROIDPROC supported = (void *)eglGetProcAddress("eglGetFrameTimestampSupportedANDROID");
    PFNEGLGETFRAMETIMESTAMPSANDROIDPROC get = (void *)eglGetProcAddress("eglGetFrameTimestampsANDROID");
    const EGLint names[] = {EGL_RENDERING_COMPLETE_TIME_ANDROID, EGL_COMPOSITION_LATCH_TIME_ANDROID, EGL_FIRST_COMPOSITION_START_TIME_ANDROID,
                            EGL_DISPLAY_PRESENT_TIME_ANDROID};
    jlong values[4] = {-1, -1, -1, -1};
    for (int i = 0; i < 4; i++)
        if (supported && get && supported(d, s, names[i])) {
            EGLnsecsANDROID t = -1;
            if (get(d, s, id, 1, names + i, &t))
                values[i] = t;
        }
    jlongArray a = (*env)->NewLongArray(env, 4);
    if (a)
        (*env)->SetLongArrayRegion(env, a, 0, 4, values);
    return a;
}
