/* Синтетическая Bayer-таблица с известным цветом. GPU сравнивается с независимым CPU-эталоном NV12. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include "../shader.h"

enum { W = 12, H = 4 };
static uint16_t bayer[2 * W * 2 * H];
static uint8_t expected[W * H * 3 / 2];
static float cb[W * H], cr[W * H];
static float oetf(float x) {
    return x < .018f ? 4.5f * x : 1.099f * powf(x, .45f) - .099f;
}
static void pattern(int cfa) {
    const int pattern[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int i = y * W + x;
            uint16_t rgb[] = {x * 57 + 12, y * 171 + x * 9 + 33, x * 33 + y * 71 + 13};
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++)
                    bayer[(2 * y + dy) * 2 * W + 2 * x + dx] = rgb[pattern[cfa][2 * dy + dx]] + 64;
            float r = oetf(rgb[0] / 959.f), g = oetf(rgb[1] / 959.f), b = oetf(rgb[2] / 959.f), luma = .2126f * r + .7152f * g + .0722f * b;
            expected[i] = lroundf(16 + 219 * luma);
            cb[i] = 128 + 224 * (b - luma) / 1.8556f;
            cr[i] = 128 + 224 * (r - luma) / 1.5748f;
        }
    for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2) {
            int i = y * W + x, uv = W * H + y / 2 * W + x;
            expected[uv] = lroundf((cb[i] + cb[i + 1] + cb[i + W] + cb[i + W + 1]) * .25f);
            expected[uv + 1] = lroundf((cr[i] + cr[i + 1] + cr[i + W] + cr[i + W + 1]) * .25f);
        }
}
int main(int argc, char **argv) {
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(d, NULL, NULL)) {
        fprintf(stderr, "EGL initialize failed, use EGL_PLATFORM=surfaceless\n");
        return 1;
    }
    EGLint cfg[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE}, n;
    EGLConfig c;
    assert(eglChooseConfig(d, cfg, &c, 1, &n) && n);
    EGLContext ctx = eglCreateContext(d, c, EGL_NO_CONTEXT, (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE});
    EGLSurface s = eglCreatePbufferSurface(d, c, (EGLint[]){EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE});
    assert(eglMakeCurrent(d, s, s, ctx));
    GLuint p = glCreateProgram(), shader = glCreateShader(GL_COMPUTE_SHADER);
    const char *variant = argc > 1 ? argv[1] : "generic";
    int pair = !strcmp(variant, "paired");
    int exact = pair || !strcmp(variant, "exact");
    if (argc > 2 || (!exact && strcmp(variant, "generic"))) {
        fprintf(stderr, "Usage: %s [generic|exact|paired]\n", argv[0]);
        return 2;
    }
    const char *src[] = {"#version 310 es\n", exact ? "#define EXACT_CELL\n" : "", pair ? "#define PAIR_UPLOAD\n" : "", read_uint, raw_shader,
                         packed_shader};
    glShaderSource(shader, 6, src, NULL);
    glCompileShader(shader);
    glAttachShader(p, shader);
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char msg[2048];
        glGetShaderInfoLog(shader, sizeof msg, NULL, msg);
        fprintf(stderr, "Shader: %s\n", msg);
        return 1;
    }
    glUseProgram(p);
    glUniform4f(glGetUniformLocation(p, "black"), 64, 64, 64, 64);
    glUniform1f(glGetUniformLocation(p, "white"), 1023);
    glUniform4f(glGetUniformLocation(p, "gain"), 1, 1, 1, 1);
    glUniform2i(glGetUniformLocation(p, "extent"), 2 * W, 2 * H);
    glUniform2i(glGetUniformLocation(p, "outputSize"), W, H);
    glUniformMatrix3fv(glGetUniformLocation(p, "color"), 1, 0, (float[]){1, 0, 0, 0, 1, 0, 0, 0, 1});
    GLuint tex, ssbo;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, pair ? GL_RG16UI : GL_R16UI, pair ? W : 2 * W, 2 * H);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenBuffers(1, &ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof expected, NULL, GL_STREAM_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
    for (int cfa = 0; cfa < 4; cfa++) {
        pattern(cfa);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, pair ? W : 2 * W, 2 * H, pair ? GL_RG_INTEGER : GL_RED_INTEGER, GL_UNSIGNED_SHORT, bayer);
        glUniform1i(glGetUniformLocation(p, "cfa"), cfa);
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        const uint8_t *actual = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, sizeof expected, GL_MAP_READ_BIT);
        assert(actual && glGetError() == GL_NO_ERROR);
        for (unsigned i = 0; i < sizeof expected; i++)
            if (abs(actual[i] - expected[i]) > 1) {
                fprintf(stderr, "cfa=%d byte=%u got=%d want=%d\n", cfa, i, actual[i], expected[i]);
                return 1;
            }
        assert(glUnmapBuffer(GL_SHADER_STORAGE_BUFFER));
    }
    printf("%s: four Bayer orders, GPU NV12 luma/chroma match CPU within 1 code value\n", variant);
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(d, s);
    eglDestroyContext(d, ctx);
    eglTerminate(d);
    return 0;
}
