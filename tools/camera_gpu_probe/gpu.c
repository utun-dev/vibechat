#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <media/NdkImageReader.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <limits.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gpu_probe.h"
#include "shader.h"

#define INFO(...) __android_log_print(ANDROID_LOG_INFO, "CameraGpuProbe", __VA_ARGS__)
#define WARN(...) __android_log_print(ANDROID_LOG_WARN, "CameraGpuProbe", __VA_ARGS__)
#define ERR(...) __android_log_print(ANDROID_LOG_ERROR, "CameraGpuProbe", __VA_ARGS__)
// Один кадр собирается, один ждёт отправки, остальные может удерживать SurfaceFlinger до release fence.
#define PREVIEW_SLOTS 4

// Один Activity, один источник RAW. EGL и GL принадлежат только рабочему потоку.
struct render {
    JavaVM *vm;
    jobject owner;
    JNIEnv *env;
    jmethodID deliver, fail;
    ANativeWindow *window;
    AImageReader *reader;
    pthread_t thread;
    bool started, stop, pending, packed, want_import, yuv;
    unsigned notifications, acquired, output, miss, timers;
    bool negative_control, preview_only;
    int stripes;
    int rw, rh, w, h, cfa, mode, left, top, cw, ch;
    float black[4], white, gain[4], matrix[9];
    struct {
        int64_t ts;
        float gain[4], matrix[9];
    } colors[12];
    unsigned color_write;
    FILE *log, *profile;
    bool early_release, probe_completion, sample_slot, writer, scalar, no_timer, pair, exact;
    jmethodID dequeue_yuv, queue_yuv, raw_returned, raw_timing;
    GLuint fbo, preview[PREVIEW_SLOTS], preview_fbo[PREVIEW_SLOTS], preview_program;
    int64_t preview_pts;
    GLint preview_gain, preview_color;
    jmethodID preview_buffer, preview_acquire, preview_ready;
    int64_t mapped, copied, queued;
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    GLuint program, texture, storage, queries[8];
    int query_lane[8];
    int64_t query_ts[8];
    bool query_active[8];
    GLint origin, extent, out_size, gains, ccm;
    PFNGLBEGINQUERYEXTPROC begin_query;
    PFNGLENDQUERYEXTPROC end_query;
    PFNGLGETQUERYOBJECTUI64VEXTPROC query_value;
    PFNGLGETQUERYOBJECTUIVEXTPROC query_ready;
    PFNEGLPRESENTATIONTIMEANDROIDPROC present;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC client_buffer;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image;
    PFNEGLCREATESYNCKHRPROC create_sync;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence;
};
static struct render g;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static GLuint compile(GLenum type, const char **parts, int count) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, count, parts, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char message[2048];
        glGetShaderInfoLog(shader, sizeof(message), NULL, message);
        ERR("Shader compile: %s", message);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint link_program(GLuint a, GLuint b) {
    GLuint prog = glCreateProgram();
    glAttachShader(prog, a);
    if (b)
        glAttachShader(prog, b);
    glLinkProgram(prog);
    glDeleteShader(a);
    if (b)
        glDeleteShader(b);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char msg[2048];
        glGetProgramInfoLog(prog, sizeof(msg), NULL, msg);
        ERR("GPU program link: %s", msg);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static bool setup_egl(void) {
    g.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g.display, NULL, NULL))
        return false;
    EGLConfig cfg = NULL;
    EGLint count = 0;
    EGLint yuv_attr[] = {EGL_RENDERABLE_TYPE,
                         EGL_OPENGL_ES3_BIT_KHR,
                         EGL_SURFACE_TYPE,
                         EGL_WINDOW_BIT,
                         EGL_RECORDABLE_ANDROID,
                         1,
                         EGL_COLOR_BUFFER_TYPE,
                         EGL_YUV_BUFFER_EXT,
                         EGL_YUV_SUBSAMPLE_EXT,
                         EGL_YUV_SUBSAMPLE_4_2_0_EXT,
                         EGL_NONE};
    if (!g.packed && !g.writer && eglChooseConfig(g.display, yuv_attr, &cfg, 1, &count) && count) {
        g.surface = eglCreateWindowSurface(g.display, cfg, g.window, NULL);
        g.yuv = g.surface != EGL_NO_SURFACE;
    }
    INFO("EGL recordable YUV420 configs=%d actualSurface=%d inputWindowFormat=0x%x", count, g.yuv,
         g.window ? ANativeWindow_getFormat(g.window) : 0);
    if (!g.yuv) {
        EGLint attrs[] = {EGL_RENDERABLE_TYPE,
                          EGL_OPENGL_ES3_BIT_KHR,
                          EGL_SURFACE_TYPE,
                          (g.packed || g.writer) ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT,
                          EGL_RED_SIZE,
                          8,
                          EGL_GREEN_SIZE,
                          8,
                          EGL_BLUE_SIZE,
                          8,
                          EGL_RECORDABLE_ANDROID,
                          (g.packed || g.writer) ? EGL_DONT_CARE : 1,
                          EGL_NONE};
        if (!eglChooseConfig(g.display, attrs, &cfg, 1, &count) || !count)
            return false;
        EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        g.surface = (g.packed || g.writer) ? eglCreatePbufferSurface(g.display, cfg, pb) : eglCreateWindowSurface(g.display, cfg, g.window, NULL);
    }
    g.yuv |= g.writer;
    EGLint context[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g.context = eglCreateContext(g.display, cfg, EGL_NO_CONTEXT, context);
    if (!g.surface || !g.context || !eglMakeCurrent(g.display, g.surface, g.surface, g.context))
        return false;
    if (!g.packed && !g.writer && !eglSwapInterval(g.display, 0))
        WARN("encoder EGL swapInterval(0) error=0x%x", eglGetError());
    INFO("GPU %s / %s route=%s", glGetString(GL_RENDERER), glGetString(GL_VERSION),
         g.preview_only ? "full frame preview" : g.writer ? "direct encoder YUV image"
         : g.packed ? "compute to NV12"
         : g.yuv    ? "YUV window"
                    : "RGB window");
    const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
    INFO("RAW import capabilities externalBuffer=%d imageStorage=%d memoryObject=%d",
         !!strstr(extensions, "GL_EXT_external_buffer"), !!strstr(extensions, "GL_EXT_EGL_image_storage"), !!strstr(extensions, "GL_EXT_memory_object"));
    g.present = (void *)eglGetProcAddress("eglPresentationTimeANDROID");
    g.create_image = (void *)eglGetProcAddress("eglCreateImageKHR");
    g.destroy_image = (void *)eglGetProcAddress("eglDestroyImageKHR");
    g.client_buffer = (void *)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    g.bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    g.create_sync = (void *)eglGetProcAddress("eglCreateSyncKHR");
    g.destroy_sync = (void *)eglGetProcAddress("eglDestroySyncKHR");
    g.dup_fence = (void *)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!g.no_timer && strstr((const char *)glGetString(GL_EXTENSIONS), "GL_EXT_disjoint_timer_query")) {
        g.begin_query = (void *)eglGetProcAddress("glBeginQueryEXT");
        g.end_query = (void *)eglGetProcAddress("glEndQueryEXT");
        g.query_value = (void *)eglGetProcAddress("glGetQueryObjectui64vEXT");
        g.query_ready = (void *)eglGetProcAddress("glGetQueryObjectuivEXT");
        glGenQueries(8, g.queries);
    }
    glGenTextures(1, &g.texture);
    glBindTexture(GL_TEXTURE_2D, g.texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return (g.packed || g.present) && glGetError() == GL_NO_ERROR;
}

static bool jni_ok(const char *action);

// Для каждого экранного слота создаём FBO один раз. В кадре нет выделений и промежуточного blit.
static bool preview_target(int index) {
    jobject buffer = (*g.env)->CallObjectMethod(g.env, g.owner, g.preview_buffer, index);
    if (!jni_ok("preview buffer") || !buffer) return false;
    AHardwareBuffer *hb = AHardwareBuffer_fromHardwareBuffer(g.env, buffer);
    AHardwareBuffer_Desc desc = {0};
    if (hb) AHardwareBuffer_describe(hb, &desc);
    if ((int)desc.width != g.h / 2 || (int)desc.height != g.w / 2) {
        WARN("Unexpected RAW preview size %ux%u slot=%d", desc.width, desc.height, index);
        (*g.env)->DeleteLocalRef(g.env, buffer);
        return false;
    }
    EGLImageKHR image = hb ? g.create_image(g.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, g.client_buffer(hb), NULL) : EGL_NO_IMAGE_KHR;
    (*g.env)->DeleteLocalRef(g.env, buffer);
    if (!image) {
        WARN("RAW preview EGLImage error=%x", eglGetError());
        return false;
    }
    glGenTextures(1, &g.preview[index]);
    glBindTexture(GL_TEXTURE_2D, g.preview[index]);
    g.bind_image(GL_TEXTURE_2D, image);
    g.destroy_image(g.display, image);
    glGenFramebuffers(1, &g.preview_fbo[index]);
    glBindFramebuffer(GL_FRAMEBUFFER, g.preview_fbo[index]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.preview[index], 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER), err = glGetError();
    if (err || status != GL_FRAMEBUFFER_COMPLETE) {
        WARN("RAW preview target failed GL=%x status=%x", err, status);
        return false;
    }
    return true;
}

static bool preview_texture(void) {
    if (!g.preview_buffer || !g.client_buffer || !g.create_image || !g.destroy_image || !g.bind_image) return false;
    for (int i = 0; i < PREVIEW_SLOTS; i++)
        if (!preview_target(i)) return false;
    INFO("RAW preview %dx%d slots=%d stripes=%d whole frames", g.h / 2, g.w / 2, PREVIEW_SLOTS, g.stripes);
    return true;
}

static bool make_program(bool preview) {
    const char *vert = vertex_shader;
    const char *parts[] = {g.packed ? "#version 310 es\n" : "#version 300 es\n",
                           g.yuv ? "#extension GL_EXT_YUV_target : require\n" : "",
                           g.exact ? "#define EXACT_CELL\n" : "",
                           g.pair ? "#define PAIR_UPLOAD\n" : "",
                           g.mode == 2 ? read_norm : read_uint,
                           raw_shader,
                           NULL};
    GLuint a, b = 0;
    if (g.packed) {
        parts[6] = packed_shader;
        a = compile(GL_COMPUTE_SHADER, parts, 7);
    } else {
        parts[6] =
            g.writer ? "uniform int top; layout(yuv) out vec4 dst; void main(){dst=vec4(toYuv(pixel(ivec2(gl_FragCoord.xy)+ivec2(0,top)))/255.,1.);}"
            : g.yuv
                ? "layout(yuv) out vec4 dst; void main(){ivec2 p=ivec2(gl_FragCoord.xy);p.y=outputSize.y-1-p.y;dst=vec4(toYuv(pixel(p))/255.,1.);}"
                : "out vec4 dst; void main(){ivec2 p=ivec2(gl_FragCoord.xy);p.y=outputSize.y-1-p.y;dst=vec4(pixel(p),1.);}";
        if (preview) parts[6] = "out vec4 dst; void main(){ dst=vec4(pixel(2*ivec2(gl_FragCoord.yx)),1.); }";
        a = compile(GL_VERTEX_SHADER, &vert, 1);
        b = compile(GL_FRAGMENT_SHADER, parts, 7);
        if (!b) {
            glDeleteShader(a);
            return false;
        }
    }
    if (!a)
        return false;
    GLuint program = link_program(a, b);
    if (!program)
        return false;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "source"), 0);
    glUniform4fv(glGetUniformLocation(program, "black"), 1, g.black);
    glUniform1f(glGetUniformLocation(program, "white"), g.white);
    glUniform1i(glGetUniformLocation(program, "cfa"), g.cfa);
    glUniform2i(glGetUniformLocation(program, "outputSize"), g.w, g.h);
    glUniform2i(glGetUniformLocation(program, "origin"), g.mode ? g.left : 0, g.mode ? g.top : 0);
    glUniform2i(glGetUniformLocation(program, "extent"), g.cw, g.ch);
    if (preview) {
        if (glGetError() != GL_NO_ERROR) {
            glDeleteProgram(program);
            return false;
        }
        g.preview_gain = glGetUniformLocation(program, "gain");
        g.preview_color = glGetUniformLocation(program, "color");
        g.preview_program = program;
        return true;
    }
    g.program = program;
    g.gains = glGetUniformLocation(program, "gain");
    g.ccm = glGetUniformLocation(program, "color");
    if (g.packed) {
        glGenBuffers(1, &g.storage);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, g.storage);
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)g.w * g.h * 3 / 2, NULL, GL_STREAM_READ);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, g.storage);
    }
    INFO("Bayer input=%dx%d crop=%d,%d %dx%d output=%dx%d import=%d shader=%s", g.rw, g.rh, g.left, g.top, g.cw, g.ch, g.w, g.h, g.mode,
         g.packed ? "resize+BT709+NV12 compute"
         : g.yuv  ? "resize+BT709 YUV fragment"
                  : "resize+BT709 RGB fragment");
    return glGetError() == GL_NO_ERROR;
}

struct imported_buffer {
    AHardwareBuffer *buffer;
    uint64_t id;
    EGLImageKHR image;
    GLuint texture;
};
static struct imported_buffer imports[12];
static unsigned import_count;
static struct imported_buffer destinations[32];
static unsigned destination_count;

static bool jni_ok(const char *action) {
    if (!(*g.env)->ExceptionCheck(g.env))
        return true;
    (*g.env)->ExceptionDescribe(g.env);
    (*g.env)->ExceptionClear(g.env);
    ERR("codec YUV %s failed (Java exception logged)", action);
    return false;
}

static bool bind_destination(int lane, int height) {
    jobject object = (*g.env)->CallObjectMethod(g.env, g.owner, g.dequeue_yuv, lane);
    if (!jni_ok("dequeue") || !object)
        return false;
    AHardwareBuffer *hb = AHardwareBuffer_fromHardwareBuffer(g.env, object);
    (*g.env)->DeleteLocalRef(g.env, object);
    uint64_t id;
    if (!hb || AHardwareBuffer_getId(hb, &id)) {
        ERR("No codec YUV HardwareBuffer id");
        return false;
    }
    unsigned i = 0;
    while (i < destination_count && destinations[i].id != id)
        i++;
    if (i == destination_count) {
        if (i == 32) {
            ERR("Unexpected codec buffer pool growth");
            return false;
        }
        AHardwareBuffer_Desc d;
        AHardwareBuffer_describe(hb, &d);
        if (!i)
            INFO("Codec YUV target %ux%u format=0x%x usage=0x%llx", d.width, d.height, d.format, (unsigned long long)d.usage);
        if (d.width != (unsigned)g.w || d.height != (unsigned)height || !(d.usage & AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT))
            return false;
        struct imported_buffer *slot = &destinations[i];
        slot->image = g.create_image(g.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, g.client_buffer(hb), NULL);
        if (!slot->image) {
            ERR("YUV target eglCreateImage err=%x", eglGetError());
            return false;
        }
        slot->id = id;
        slot->buffer = hb;
        AHardwareBuffer_acquire(hb);
        destination_count++;
        glGenTextures(1, &slot->texture);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, slot->texture);
        g.bind_image(GL_TEXTURE_EXTERNAL_OES, slot->image);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    }
    if (!g.fbo)
        glGenFramebuffers(1, &g.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_EXTERNAL_OES, destinations[i].texture, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER), error = glGetError();
    if (status != GL_FRAMEBUFFER_COMPLETE || error) {
        ERR("Codec YUV FBO status=%x GL=%x", status, error);
        return false;
    }
    return true;
}

static bool bind_import(AHardwareBuffer *buffer) {
    uint64_t id;
    if (AHardwareBuffer_getId(buffer, &id))
        return false;
    for (unsigned i = 0; i < import_count; i++)
        if (imports[i].id == id) {
            glBindTexture(GL_TEXTURE_2D, imports[i].texture);
            // На Adreno 840 одного glBindTexture мало. После первой полосы видна старая часть RAW
            // с предыдущего оборота слота. Обновляем привязку EGLImage после записи каждой полосы.
            if (g.stripes) g.bind_image(GL_TEXTURE_2D, imports[i].image);
            return true;
        }
    if (import_count == sizeof(imports) / sizeof(*imports) || !g.client_buffer || !g.create_image || !g.bind_image)
        return false;
    struct imported_buffer *slot = &imports[import_count];
    slot->image = g.create_image(g.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, g.client_buffer(buffer), NULL);
    if (slot->image == EGL_NO_IMAGE_KHR) {
        WARN("RAW eglCreateImageKHR failed 0x%x", eglGetError());
        return false;
    }
    glGenTextures(1, &slot->texture);
    glBindTexture(GL_TEXTURE_2D, slot->texture);
    g.bind_image(GL_TEXTURE_2D, slot->image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    GLenum error = glGetError();
    if (error) {
        WARN("RAW bind to GL_TEXTURE_2D failed 0x%x", error);
        glDeleteTextures(1, &slot->texture);
        g.destroy_image(g.display, slot->image);
        return false;
    }
    AHardwareBuffer_acquire(buffer);
    slot->buffer = buffer;
    slot->id = id;
    import_count++;
    return true;
}

static int validate_import(AHardwareBuffer *hb, const AHardwareBuffer_Desc *desc) {
    if (!(desc->usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE)) {
        WARN("RAW buffer lacks GPU_SAMPLED_IMAGE; use upload");
        return 0;
    }
    void *base = NULL;
    if (AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, -1, NULL, &base) || !base) {
        WARN("RAW validation CPU lock failed");
        return 0;
    }
    const uint16_t *samples = base;
    uint16_t ref[64];
    int lo = 65535, hi = 0;
    for (int i = 0; i < 64; i++) {
        int x = (i * 173 + 31) % g.rw, y = (i * 109 + 11) % g.rh;
        ref[i] = samples[(size_t)y * desc->stride + x];
        if (ref[i] < lo)
            lo = ref[i];
        if (ref[i] > hi)
            hi = ref[i];
    }
    if (AHardwareBuffer_unlock(hb, NULL)) {
        WARN("RAW validation CPU unlock failed");
        return 0;
    }
    if (hi - lo < 4) {
        WARN("RAW validation has insufficient scene contrast %d..%d", lo, hi);
        return 0;
    }
    GLuint test = 0, fbo = 0;
    glGenTextures(1, &test);
    glBindTexture(GL_TEXTURE_2D, test);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 64, 1);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, test, 0);
    int matched = 0;
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && bind_import(hb)) {
        const char *vert = vertex_shader;
        for (int mode = 1; mode <= 2; mode++) {
            const char *frag[] = {"#version 300 es\n", mode == 1 ? read_uint : read_norm,
                                  "precision highp float; precision highp int; uniform ivec2 size;out vec4 result;"
                                  "void main(){int i=int(gl_FragCoord.x);int n=int(rawAt(ivec2((i*173+31)%size.x,(i*109+11)%size.y)));"
                                  "result=vec4(float(n&255)/255.,float((n>>8)&255)/255.,0.,1.);}"};
            GLuint vs = compile(GL_VERTEX_SHADER, &vert, 1), fs = compile(GL_FRAGMENT_SHADER, frag, 3);
            if (!vs || !fs) {
                if (vs)
                    glDeleteShader(vs);
                if (fs)
                    glDeleteShader(fs);
                continue;
            }
            GLuint prog = link_program(vs, fs);
            if (!prog)
                continue;
            glUseProgram(prog);
            glUniform2i(glGetUniformLocation(prog, "size"), g.rw, g.rh);
            glViewport(0, 0, 64, 1);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            uint8_t bytes[64 * 4] = {0};
            glReadPixels(0, 0, 64, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
            int equal = 0;
            for (int i = 0; i < 64; i++)
                equal += ref[i] == (bytes[4 * i] | bytes[4 * i + 1] << 8);
            GLenum error = glGetError();
            INFO("RAW import validation mode=%d exact=%d/64 range=%d..%d GL=0x%x", mode, equal, lo, hi, error);
            glDeleteProgram(prog);
            if (equal == 64 && !error) {
                matched = mode;
                break;
            }
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &test);
    return matched;
}

static bool wait_fd(int fd) {
    if (fd < 0)
        return true;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int rc;
    do {
        rc = poll(&p, 1, 1000);
    } while (rc < 0 && errno == EINTR);
    close(fd);
    if (rc <= 0 || !(p.revents & POLLIN)) {
        ERR("acquire fence wait rc=%d revents=0x%x", rc, p.revents);
        return false;
    }
    return true;
}

static void drain_queries(void) {
    if (!g.query_ready)
        return;
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    for (int i = 0; i < 8; i++) {
        if (!g.query_active[i])
            continue;
        if (disjoint) {
            g.query_active[i] = false;
            continue;
        }
        GLuint ready = 0;
        g.query_ready(g.queries[i], GL_QUERY_RESULT_AVAILABLE_EXT, &ready);
        if (ready) {
            GLuint64 ns = 0;
            g.query_value(g.queries[i], GL_QUERY_RESULT_EXT, &ns);
            if (g.stripes)
                fprintf(g.profile, "%lld,%d,%llu\n", (long long)g.query_ts[i], g.query_lane[i], (unsigned long long)ns);
            else fprintf(g.log, "timer,%lld,%llu,0,0,0,0,0\n", (long long)g.query_ts[i], (unsigned long long)ns);
            g.timers++;
            g.query_active[i] = false;
        }
    }
}

JNIEXPORT void JNICALL Java_org_utunlab_cameragpu_Probe_codecTiming(JNIEnv *env, jclass cls, jlong copied, jlong queued) {
    g.copied = copied;
    g.queued = queued;
}

static bool deliver_packed(int64_t ts) {
    GLsizeiptr length = (GLsizeiptr)g.w * g.h * 3 / 2;
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    void *bytes = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, length, GL_MAP_READ_BIT);
    g.mapped = now_ns();
    if (!bytes) {
        ERR("NV12 map failed GL=0x%x", glGetError());
        return false;
    }
    JNIEnv *env = g.env;
    jobject buffer = (*env)->NewDirectByteBuffer(env, bytes, length);
    jboolean sent = (*env)->CallBooleanMethod(env, g.owner, g.deliver, buffer, (jlong)(ts / 1000));
    (*env)->DeleteLocalRef(env, buffer);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        ERR("Java codec submission failed");
        sent = false;
    }
    if (!glUnmapBuffer(GL_SHADER_STORAGE_BUFFER)) {
        ERR("NV12 mapping no longer valid");
        return false;
    }
    if (sent)
        g.output++;
    else
        g.miss++;
    return true;
}

#include "stripes.h"

static bool frame(void) {
    AImage *image = NULL;
    int fd = -1;
    int64_t acquire_started = now_ns();
    // Пропуск слота оставил бы его ранний PTS до следующего оборота пула.
    media_status_t rc = g.stripes ? AImageReader_acquireNextImageAsync(g.reader, &image, &fd)
                                  : AImageReader_acquireLatestImageAsync(g.reader, &image, &fd);
    if (rc == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
        return true;
    if (rc || !image) {
        ERR("RAW acquire error %d", rc);
        return false;
    }
    int64_t acquired = now_ns(), ts = 0;
    bool ok = false;
    AHardwareBuffer *hb = NULL;
    if (AImage_getTimestamp(image, &ts) || AImage_getHardwareBuffer(image, &hb) || !hb) {
        ERR("RAW timestamp or buffer missing");
        goto release;
    }
    // Синхронизация чтения. На A52 в штатном режиме acquire fd равен -1.
    if (!wait_fd(fd)) {
        fd = -1;
        goto release;
    }
    fd = -1;
    if (!g.acquired) {
        AHardwareBuffer_Desc d;
        AHardwareBuffer_describe(hb, &d);
        INFO("RAW actual %ux%u format=%d stride=%u usage=0x%llx", d.width, d.height, d.format, d.stride, (unsigned long long)d.usage);
        if (d.width != (unsigned)g.rw || d.height != (unsigned)g.rh || d.format != AIMAGE_FORMAT_RAW16) {
            ERR("unexpected RAW layout");
            goto release;
        }
#ifndef STREAM_RAW_APP
        inspect_gpu_apis(hb);
#endif
        g.mode = g.want_import ? validate_import(hb, &d) : 0;
        g.exact = !g.scalar && g.cw == 2 * g.w && g.ch == 2 * g.h;
        g.pair = !g.stripes && g.exact && !g.mode && !(d.stride % 2);
        INFO("Bayer shader exact2x=%d pairUpload=%d gpuTimers=%d", g.exact, g.pair, !g.no_timer);
        if (!g.mode) {
            glBindTexture(GL_TEXTURE_2D, g.texture);
            glTexStorage2D(GL_TEXTURE_2D, 1, g.pair ? GL_RG16UI : GL_R16UI, g.pair ? g.cw / 2 : g.cw, g.ch);
        }
        if (!g.preview_only && !make_program(false)) goto release;
        if (g.mode && preview_texture() && !make_program(true)) WARN("RAW preview shader unavailable, keeping ISP preview");
    }
    g.acquired++;
    if (g.stripes) {
        ok = stripe_return(hb, ts);
        pthread_mutex_lock(&lock);
        g.pending = true; // Проверить остаток очереди при объединении уведомлений.
        pthread_mutex_unlock(&lock);
        if (ok && g.mode) {
            EGLSyncKHR sync = g.create_sync ? g.create_sync(g.display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL) : EGL_NO_SYNC_KHR;
            if (sync) glFlush();
            int fence = sync ? g.dup_fence(g.display, sync) : -1;
            if (sync) g.destroy_sync(g.display, sync);
            if (fence < 0) {
                ERR("Stripe RAW release fence export failed");
                ok = false;
            } else {
                AImage_deleteAsync(image, fence);
                image = NULL;
            }
        }
        goto release;
    }
    drain_queries();
    int slot = g.acquired % 8;
    bool timed = g.begin_query && !g.query_active[slot];
    int64_t upload_start = now_ns(), plane_ready = 0, copied_raw = 0;
    if (g.mode) {
        if (!bind_import(hb)) {
            ERR("RAW import failed on later buffer");
            goto release;
        }
    } else {
        uint8_t *base = NULL;
        int length = 0, stride = 0;
        if (AImage_getPlaneRowStride(image, 0, &stride) || AImage_getPlaneData(image, 0, &base, &length) || !base || stride <= 0 ||
            (int64_t)(g.top + g.ch - 1) * stride + (g.left + g.cw) * 2 > length) {
            ERR("invalid RAW plane bounds stride=%d length=%d", stride, length);
            goto release;
        }
        plane_ready = now_ns();
        glBindTexture(GL_TEXTURE_2D, g.texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / (g.pair ? 4 : 2));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.pair ? g.cw / 2 : g.cw, g.ch, g.pair ? GL_RG_INTEGER : GL_RED_INTEGER, GL_UNSIGNED_SHORT,
                        base + (size_t)g.top * stride + g.left * 2);
        copied_raw = now_ns();
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        AImage_delete(image);
        image = NULL;
    }
    int64_t transferred = now_ns();
    if (g.writer && !bind_destination(0, g.h))
        goto release;
    int64_t uploaded = now_ns();
    float gain[4], matrix[9];
    int64_t color_ts;
    pthread_mutex_lock(&lock);
    memcpy(gain, g.gain, sizeof gain);
    memcpy(matrix, g.matrix, sizeof matrix);
    color_ts = 0;
    for (unsigned i = 0; i < 12; i++)
        if (g.colors[i].ts > color_ts && g.colors[i].ts <= ts) {
            color_ts = g.colors[i].ts;
            memcpy(gain, g.colors[i].gain, sizeof gain);
            memcpy(matrix, g.colors[i].matrix, sizeof matrix);
        }
    pthread_mutex_unlock(&lock);
    glUseProgram(g.program);
    glUniform4fv(g.gains, 1, gain);
    glUniformMatrix3fv(g.ccm, 1, GL_FALSE, matrix);
    if (timed)
        g.begin_query(GL_TIME_ELAPSED_EXT, g.queries[slot]);
    int64_t before_draw = now_ns();
    if (g.packed)
        glDispatchCompute((g.w / 4 + 7) / 8, (g.h / 2 + 7) / 8, 1);
    else {
        glViewport(0, 0, g.w, g.h);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    int64_t after_dispatch = now_ns();
    if (timed) {
        g.end_query(GL_TIME_ELAPSED_EXT);
        g.query_active[slot] = true;
        g.query_ts[slot] = ts;
    }
    int64_t issued = now_ns(), verified = 0;
    if (g.probe_completion && (g.acquired % 8) == 0) {
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        GLenum wait = fence ? glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 250000000) : GL_WAIT_FAILED;
        if (fence)
            glDeleteSync(fence);
        if (wait != GL_CONDITION_SATISFIED && wait != GL_ALREADY_SIGNALED) {
            ERR("Diagnostic GL completion error=0x%x", wait);
            goto release;
        }
        verified = now_ns();
    }
    int64_t fence_created = 0, flushed = 0, duplicated = 0, released = 0;
    g.mapped = 0;
    g.copied = 0;
    g.queued = 0;
    int64_t submit = 0, returned = 0;
    for (int pass = 0; pass < 2; pass++) {
        bool releasing = (pass == 0) == g.early_release;
        if (releasing) {
            if (!image)
                continue;
            if (g.packed && !g.early_release) {
                // Mapping the compute result completed all RAW reads for this dispatch.
                AImage_delete(image);
                image = NULL;
                released = now_ns();
                continue;
            }

            EGLSyncKHR sync = g.create_sync ? g.create_sync(g.display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL) : EGL_NO_SYNC_KHR;
            if (!sync) {
                ERR("cannot create RAW release fence");
                goto release;
            }
            fence_created = now_ns();
            glFlush();
            flushed = now_ns();
            int fence = g.dup_fence(g.display, sync);
            g.destroy_sync(g.display, sync);
            if (fence < 0) {
                ERR("cannot export RAW release fence");
                goto release;
            }
            duplicated = now_ns();
            AImage_deleteAsync(image, fence);
            released = now_ns();
            image = NULL;

        } else {
            submit = now_ns();
            if (g.packed) {
                if (!deliver_packed(ts))
                    goto release;
            } else {
                if (g.writer) {
                    (*g.env)->CallVoidMethod(g.env, g.owner, g.queue_yuv, (jlong)ts, 0);
                    if (!jni_ok("queue"))
                        goto release;
                } else if (!g.present(g.display, g.surface, ts) || !eglSwapBuffers(g.display, g.surface)) {
                    ERR("encoder EGL swap error 0x%x", eglGetError());
                    goto release;
                }
                g.output++;
            }
            returned = now_ns();
        }
    }
    fprintf(g.profile, "%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld\n", (long long)ts,
            (long long)uploaded, (long long)before_draw, (long long)issued, (long long)verified, (long long)fence_created, (long long)flushed,
            (long long)duplicated, (long long)released, (long long)submit, (long long)g.mapped, (long long)g.copied, (long long)g.queued,
            (long long)returned, (long long)now_ns(), (long long)after_dispatch, (long long)acquire_started, (long long)plane_ready,
            (long long)copied_raw, (long long)transferred);
    GLenum err = glGetError();
    if (err) {
        ERR("frame GL error 0x%x", err);
        goto release;
    }
    fprintf(g.log, "frame,%lld,%lld,%lld,%lld,%lld,%lld,%lld\n", (long long)ts, (long long)acquired, (long long)upload_start, (long long)uploaded,
            (long long)submit, (long long)returned, (long long)color_ts);
    ok = true;
release:
    if (fd >= 0)
        close(fd);
    if (image) {
        if (g.mode && !ok)
            glFinish();
        AImage_delete(image);
    }
    return ok;
}

static void notify_image(void *priv, AImageReader *reader) {
    pthread_mutex_lock(&lock);
    g.pending = true;
    g.notifications++;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
}

static void *worker(void *unused) {
    JNIEnv *env = NULL;
    if ((*g.vm)->AttachCurrentThread(g.vm, &env, NULL) != JNI_OK) {
        ERR("GPU worker JVM attach failed");
        return NULL;
    }
    g.env = env;
    bool ok = setup_egl();
    if (!ok)
        ERR("GPU EGL initialization failed EGL=0x%x", eglGetError());
    while (ok) {
        pthread_mutex_lock(&lock);
        while (!g.stop && !g.pending && !g.stripes)
            pthread_cond_wait(&wake, &lock);
        bool stop = g.stop;
        bool pending = g.pending;
        g.pending = false;
        pthread_mutex_unlock(&lock);
        if (stop)
            break;
        if (pending)
            ok = frame();
        if (ok && g.stripes) {
            ok = stripe_poll();
            if (!pending) usleep(150);
        }
    }
    if (!ok) {
        jstring msg = (*env)->NewStringUTF(env, "GPU pipeline failed, see first native error in logcat");
        (*env)->CallVoidMethod(env, g.owner, g.fail, msg);
        (*env)->DeleteLocalRef(env, msg);
    }
    if (g.context) {
        if (g.stripes) stripe_close();
        glDeleteTextures(PREVIEW_SLOTS, g.preview);
        glDeleteFramebuffers(PREVIEW_SLOTS, g.preview_fbo);
        glDeleteProgram(g.preview_program);
        drain_queries();
        for (unsigned i = 0; i < import_count; i++) {
            glDeleteTextures(1, &imports[i].texture);
            g.destroy_image(g.display, imports[i].image);
            AHardwareBuffer_release(imports[i].buffer);
        }
        for (unsigned i = 0; i < destination_count; i++) {
            glDeleteTextures(1, &destinations[i].texture);
            g.destroy_image(g.display, destinations[i].image);
            AHardwareBuffer_release(destinations[i].buffer);
        }
        destination_count = 0;
        import_count = 0;
        eglMakeCurrent(g.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(g.display, g.context);
    }
    if (g.surface)
        eglDestroySurface(g.display, g.surface);
    if (g.display)
        eglTerminate(g.display);
    eglReleaseThread();
    (*g.vm)->DetachCurrentThread(g.vm);
    return NULL;
}

static void close_gpu(JNIEnv *env) {
    pthread_mutex_lock(&lock);
    g.stop = true;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    if (g.started)
        pthread_join(g.thread, NULL);
    if (g.reader)
        AImageReader_delete(g.reader);
    if (g.window)
        ANativeWindow_release(g.window);
    if (g.profile)
        fclose(g.profile);
    if (g.log)
        fclose(g.log);
    if (g.owner)
        (*env)->DeleteGlobalRef(env, g.owner);
    INFO("RAW done callbacks=%u acquired=%u encodedInputs=%u unavailableCodecSlots=%u gpuTimers=%u", g.notifications, g.acquired, g.output, g.miss,
         g.timers);
    memset(&g, 0, sizeof g);
}

JNIEXPORT jobject JNICALL Java_org_utunlab_cameragpu_Probe_openGpu(JNIEnv *env, jobject owner, jobject surface, jint rw, jint rh, jint w, jint h,
                                                                   jint cfa, jintArray black, jint white, jstring path, jstring route,
                                                                   jboolean early, jboolean verify, jboolean scalar, jboolean no_timer, jint active_rows) {
    const char *name = (*env)->GetStringUTFChars(env, route, NULL);
    g.early_release = early;
    g.probe_completion = verify;
    // Полный readback каждого RAW60 занимает больше периода кадра. Проверяем один оборотный слот.
    g.sample_slot = verify && active_rows < rh;
    if (g.sample_slot) INFO("RAW60 verification limited to slot 0");
    g.scalar = scalar;
    g.no_timer = no_timer;
    g.preview_only = !strcmp(name, "preview4");
    if (g.preview_only || !strncmp(name, "stripes", 7))
        g.stripes = name[strlen(name) - 1] - '0';
    g.negative_control = strstr(name, "stripes-control") != NULL;
    if (g.preview_only) INFO("RAW setup preview only, stripes=%d, no codec", g.stripes);
    g.writer = g.stripes || !strncmp(name, "writer", 6);
    g.packed = !strncmp(name, "packed", 6);
    g.want_import = strstr(name, "upload") == NULL;
    (*env)->ReleaseStringUTFChars(env, route, name);
    if (w < 4 || h < 2 || rw < w || active_rows < h || active_rows > rh || (w % 4) || (h % 2) || cfa < 0 || cfa > 3) {
        ERR("unsupported dimensions or CFA %dx%d -> %dx%d cfa=%d", rw, rh, w, h, cfa);
        return NULL;
    }
    g.rw = rw;
    g.rh = rh;
    g.w = w;
    g.h = h;
    g.white = white;
    g.cfa = cfa;
    // Близкий к 2:1 Bayer позволяет восстановить цвет по одному блоку 2x2.
    if (rw >= 2 * w && active_rows >= 2 * h && rw <= 2 * w * 1.04) {
        g.cw = 2 * w;
        g.ch = 2 * h;
    } else {
        g.cw = rw;
        g.ch = (int64_t)rw * h / w;
        if (g.ch > active_rows) {
            g.ch = active_rows;
            g.cw = (int64_t)active_rows * w / h;
        }
    }
    g.cw &= ~1;
    g.ch &= ~1;
    g.left = ((rw - g.cw) / 2) & ~1;
    g.top = ((active_rows - g.ch) / 2) & ~1;
    INFO("RAW %dx%d active rows=%d crop=%dx%d at %d,%d", rw, rh, active_rows, g.cw, g.ch, g.left, g.top);
    jint bl[4];
    (*env)->GetIntArrayRegion(env, black, 0, 4, bl);
    for (int i = 0; i < 4; i++) {
        g.black[i] = bl[i];
        g.gain[i] = 1;
    }
    g.matrix[0] = g.matrix[4] = g.matrix[8] = 1;
#ifndef STREAM_RAW_APP
    const char *file = (*env)->GetStringUTFChars(env, path, NULL);
    char profile_path[PATH_MAX];
    snprintf(profile_path, sizeof profile_path, "%s.profile.csv", file);
    g.profile = fopen(profile_path, "w");
    g.log = fopen(file, "w");
    (*env)->ReleaseStringUTFChars(env, path, file);
    if (!g.log || !g.profile) {
        ERR("open GPU timing log: %s", strerror(errno));
        goto failed;
    }
    if (g.stripes) fprintf(g.profile, "pts_us,lane,gpu_ns\n");
    else fprintf(g.profile,
            "sensor_ns,uploaded_ns,before_draw_ns,issued_ns,verified_ns,fence_created_ns,flushed_ns,duplicated_ns,released_ns,submit_ns,mapped_ns,"
            "copied_ns,queued_ns,returned_ns,finished_ns,after_dispatch_ns,acquire_start_ns,plane_ready_ns,copied_raw_ns,transferred_ns\n");
    if (g.stripes) fprintf(g.log, "pts_us,sensor_ns,slot,lane,ready_ns,draw_ns,queued_ns,returned_ns,bad_rows\n");
    else fprintf(g.log, "event,sensor_ns,acquired_or_gpu_ns,upload_start_ns,uploaded_ns,submit_ns,returned_ns,color_sensor_ns\n");
#endif
    (*env)->GetJavaVM(env, &g.vm);
    g.owner = (*env)->NewGlobalRef(env, owner);
    jclass cls = (*env)->GetObjectClass(env, owner);
    g.dequeue_yuv = (*env)->GetMethodID(env, cls, "dequeueYuv", "(I)Landroid/hardware/HardwareBuffer;");
    g.queue_yuv = (*env)->GetMethodID(env, cls, "queueYuv", "(JI)V");
#ifdef STREAM_RAW_APP
    if (active_rows < rh) {
        g.preview_buffer = (*env)->GetMethodID(env, cls, "previewBuffer", "(I)Landroid/hardware/HardwareBuffer;");
        g.preview_acquire = (*env)->GetMethodID(env, cls, "acquirePreview", "()I");
        g.preview_ready = (*env)->GetMethodID(env, cls, "previewReady", "(JI)V");
    }
    g.raw_returned = (*env)->GetMethodID(env, cls, "rawReturned", "(JJJ)Z");
    g.raw_timing = (*env)->GetMethodID(env, cls, "rawTiming", "(JIJJJ)V");
#endif
    g.deliver = (*env)->GetMethodID(env, cls, "deliver", "(Ljava/nio/ByteBuffer;J)Z");
    g.fail = (*env)->GetMethodID(env, cls, "fail", "(Ljava/lang/String;)V");
    (*env)->DeleteLocalRef(env, cls);
    g.window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (!g.packed && !g.preview_only && !g.window) {
        ERR("missing codec window");
        goto failed;
    }
    uint64_t usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    if (g.want_import)
        usage |= AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    media_status_t rc = AImageReader_newWithUsage(rw, rh, AIMAGE_FORMAT_RAW16, usage, 4, &g.reader);
    if (rc && g.want_import) {
        WARN("RAW reader CPU|GPU rejected rc=%d; trying CPU", rc);
        rc = AImageReader_new(rw, rh, AIMAGE_FORMAT_RAW16, 4, &g.reader);
    }
    if (rc) {
        ERR("RAW reader error=%d", rc);
        goto failed;
    }
    AImageReader_BufferRemovedListener removed = {.onBufferRemoved = stripe_removed};
    if (g.stripes && AImageReader_setBufferRemovedListener(g.reader, &removed)) {
        ERR("RAW removal listener unavailable");
        goto failed;
    }
    ANativeWindow *input = NULL;
    AImageReader_ImageListener listener = {.onImageAvailable = notify_image};
    if (AImageReader_setImageListener(g.reader, &listener) || AImageReader_getWindow(g.reader, &input)) {
        ERR("RAW listener/window failed");
        goto failed;
    }
    if (pthread_create(&g.thread, NULL, worker, NULL)) {
        ERR("start GPU worker failed");
        goto failed;
    }
    g.started = true;
    return ANativeWindow_toSurface(env, input);
failed:
    close_gpu(env);
    return NULL;
}

JNIEXPORT void JNICALL Java_org_utunlab_cameragpu_Probe_setColor(JNIEnv *env, jclass cls, jlong ts, jfloatArray gain, jfloatArray mat) {
    pthread_mutex_lock(&lock);
    unsigned i = g.color_write++ % 12;
    g.colors[i].ts = ts;
    (*env)->GetFloatArrayRegion(env, gain, 0, 4, g.colors[i].gain);
    (*env)->GetFloatArrayRegion(env, mat, 0, 9, g.colors[i].matrix);
    pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_org_utunlab_cameragpu_Probe_closeGpu(JNIEnv *env, jclass cls) {
    close_gpu(env);
}

JNIEXPORT jint JNICALL Java_org_utunlab_cameragpu_Probe_copyNv12(JNIEnv *env, jclass cls, jobject src, jobject y, jobject u, jobject v, jint w,
                                                                 jint h, jint ys, jint us, jint vs, jint up, jint vp) {
    const uint8_t *source = (*env)->GetDirectBufferAddress(env, src);
    uint8_t *yp = (*env)->GetDirectBufferAddress(env, y);
    uint8_t *uv = (*env)->GetDirectBufferAddress(env, u), *vv = (*env)->GetDirectBufferAddress(env, v);
    int64_t length = (int64_t)w * h;
    if (!source || !yp || !uv || !vv || !w || !h || ys < w || us <= 0 || vs <= 0 || up <= 0 || vp <= 0)
        return -1;
    if ((*env)->GetDirectBufferCapacity(env, y) < (int64_t)(h - 1) * ys + w ||
        (*env)->GetDirectBufferCapacity(env, u) < (int64_t)(h / 2 - 1) * us + (w / 2 - 1) * up + 1 ||
        (*env)->GetDirectBufferCapacity(env, v) < (int64_t)(h / 2 - 1) * vs + (w / 2 - 1) * vp + 1 ||
        (*env)->GetDirectBufferCapacity(env, src) < length * 3 / 2)
        return -1;
    if (ys == w)
        memcpy(yp, source, length);
    else
        for (int r = 0; r < h; r++)
            memcpy(yp + (size_t)r * ys, source + (size_t)r * w, w);
    source += length;
    if ((uintptr_t)vv == (uintptr_t)uv + 1 && up == 2 && vp == 2 && us == vs) {
        if (us == w)
            memcpy(uv, source, length / 2);
        else
            for (int r = 0; r < h / 2; r++)
                memcpy(uv + (size_t)r * us, source + (size_t)r * w, w);
    } else {
        for (int r = 0; r < h / 2; r++)
            for (int x = 0; x < w / 2; x++) {
                uv[(size_t)r * us + (size_t)x * up] = source[(size_t)r * w + 2 * x];
                vv[(size_t)r * vs + (size_t)x * vp] = source[(size_t)r * w + 2 * x + 1];
            }
    }
    return (jint)(length * 3 / 2);
}
