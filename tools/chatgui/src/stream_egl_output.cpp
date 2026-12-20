#include "stream_gpu_output.h"
#include "video_zoom_geometry.h"
#include "../../../lib/debug_config.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <xcb/shape.h>
#include <xcb/xcb.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

// Некоторые заголовки EGL 1.5 старше EGL_EXT_platform_xcb. Поддержку проверяем у драйвера.
#ifndef EGL_PLATFORM_XCB_EXT
#define EGL_PLATFORM_XCB_EXT 0x31DC
#define EGL_PLATFORM_XCB_SCREEN_EXT 0x31DE
#endif

namespace {
constexpr char vertexShader[] = R"(#version 300 es
uniform vec4 rect;
uniform int rotation;
out vec2 uv;
void main() {
    vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    gl_Position = vec4(mix(rect.xy, rect.zw, p), 0.0, 1.0);
    uv = rotation == 90 ? vec2(p.y, 1.0 - p.x) : rotation == 180 ? 1.0 - p :
         rotation == 270 ? vec2(1.0 - p.y, p.x) : p;
}
)";

constexpr char fragmentShader[] = R"(#version 300 es
precision highp float;
uniform sampler2D image;
in vec2 uv;
out vec4 color;
void main() { color = vec4(texture(image, uv).bgr, 1.0); }
)";

template<class T> using XReply = std::unique_ptr<T, decltype(&std::free)>;
template<class T> XReply<T> xReply(T* value) { return {value, &std::free}; }

bool extension(const char* list, std::string_view name) {
    if (!list) return false;
    for (std::string_view tail(list); !tail.empty();) {
        size_t n = tail.find(' ');
        if (tail.substr(0, n) == name) return true;
        if (n == std::string_view::npos) break;
        tail.remove_prefix(n + 1);
    }
    return false;
}

bool software(const char* renderer) {
    std::string key(renderer);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) { return std::tolower(ch); });
    for (auto* s : {"llvmpipe", "softpipe", "swrast", "software rasterizer", "lavapipe", "swiftshader"})
        if (key.find(s) != std::string::npos) return true;
    return false;
}
}

struct StreamGpuWake::Handles {
    int event = -1, timer = -1;
};

StreamGpuWake::StreamGpuWake() : m(std::make_unique<Handles>()) {
    m->event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m->event < 0) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL eventfd failed errno=%d", errno);
    m->timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (m->timer < 0) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL timerfd failed errno=%d", errno);
}

StreamGpuWake::~StreamGpuWake() {
    if (m->timer >= 0) close(m->timer);
    if (m->event >= 0) close(m->event);
}

bool StreamGpuWake::valid() const { return m->event >= 0 && m->timer >= 0; }

void StreamGpuWake::signal() {
    if (m->event < 0) return;
    uint64_t one = 1;
    ssize_t n;
    do { n = write(m->event, &one, sizeof(one)); } while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL signal failed errno=%d", errno);
}

StreamVideoOutput StreamGpuOutput::stage() { return StreamVideoOutput::EglSwap; }
const char* StreamGpuOutput::name() { return "egl_xcb"; }

struct StreamGpuOutput::Impl {
    struct Image {
        GLuint texture = 0;
        int width = 0, height = 0;
        unsigned rotation = 0;
    };

    uint64_t id;
    xcb_connection_t* x = nullptr;
    xcb_window_t parent = XCB_WINDOW_NONE, child = XCB_WINDOW_NONE, waitingParent = XCB_WINDOW_NONE;
    xcb_colormap_t colormap = XCB_COLORMAP_NONE;
    xcb_screen_t* screen = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLConfig config = nullptr;
    xcb_visualid_t visual = XCB_NONE;
    uint8_t depth = 0;
    GLuint program = 0, vertices = 0;
    GLint viewportUniform = -1, rotationUniform = -1;
    GLsync fence = nullptr;
    std::array<Image, 2> images;
    int width = 0, height = 0, shown = -1;
    int hostWidth = 0, hostHeight = 0;
    bool resizeChild = false, redraw = false, windowGone = false, failed = false;
    std::chrono::steady_clock::time_point waitingSince{};

    explicit Impl(uint64_t value) : id(value) {}
    ~Impl() {
        detach();
        if (display != EGL_NO_DISPLAY) {
            if (context != EGL_NO_CONTEXT && !eglDestroyContext(display, context)) eglError("destroy context");
            if (!eglTerminate(display)) eglError("terminate");
            eglReleaseThread();
        }
        if (x) xcb_disconnect(x);
    }

    bool eglError(const char* stage, EGLint error = eglGetError()) const {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL failed id=%llu stage=%s EGL=0x%x", (unsigned long long)id, stage, error);
        return false;
    }
    bool glOk(const char* stage) const {
        const auto error = glGetError();
        if (error == GL_NO_ERROR) return true;
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL GL failed id=%llu stage=%s GL=0x%x", (unsigned long long)id, stage, error);
        return false;
    }
    bool xCheck(xcb_void_cookie_t cookie, const char* stage, bool lostOk = false) const {
        auto error = xReply(xcb_request_check(x, cookie));
        const int connectionError = xcb_connection_has_error(x);
        if (!error && !connectionError) return true;
        if (!error) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL XCB failed id=%llu stage=%s connection_error=%d",
                (unsigned long long)id, stage, connectionError);
            return false;
        }
        if (lostOk && error->error_code == XCB_WINDOW) return true;
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL XCB failed id=%llu stage=%s code=%u resource=%#x",
            (unsigned long long)id, stage, error->error_code, error->resource_id);
        return false;
    }

    bool openX() {
        x = xcb_connect(nullptr, nullptr);
        if (!x || xcb_connection_has_error(x)) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL cannot connect X11 id=%llu error=%d",
                (unsigned long long)id, x ? xcb_connection_has_error(x) : -1);
            return false;
        }
        const auto* ext = xcb_get_extension_data(x, &xcb_shape_id);
        if (ext && ext->present) {
            auto version = xReply(xcb_shape_query_version_reply(x, xcb_shape_query_version(x), nullptr));
            if (version && (version->major_version > 1 || (version->major_version == 1 && version->minor_version >= 1))) return true;
        }
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL X11 Shape input region unavailable id=%llu", (unsigned long long)id);
        return false;
    }

    XReply<xcb_get_window_attributes_reply_t> attributes(xcb_window_t window) const {
        return xReply(xcb_get_window_attributes_reply(x, xcb_get_window_attributes(x, window), nullptr));
    }

    StreamGpuOutput::Surface awaitParent(xcb_window_t window) {
        const auto now = std::chrono::steady_clock::now();
        if (waitingParent != window) {
            waitingParent = window; waitingSince = now;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream EGL waiting for Qt window id=%llu parent=%#x", (unsigned long long)id, window);
        }
        if (now - waitingSince < std::chrono::milliseconds(250)) return StreamGpuOutput::Surface::Pending;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL Qt window did not become ready id=%llu parent=%#x", (unsigned long long)id, window);
        return StreamGpuOutput::Surface::Error;
    }

    void events() {
        if (!x) return;
        while (auto event = xReply(xcb_poll_for_event(x))) {
            switch (event->response_type & 0x7f) {
            case XCB_CONFIGURE_NOTIFY: {
                const auto* geometry = reinterpret_cast<const xcb_configure_notify_event_t*>(event.get());
                if (geometry->window == parent && (geometry->width != hostWidth || geometry->height != hostHeight)) {
                    hostWidth = geometry->width; hostHeight = geometry->height; resizeChild = true;
                }
                break;
            }
            case XCB_EXPOSE:
                if (reinterpret_cast<const xcb_expose_event_t*>(event.get())->window == child) redraw = true;
                break;
            case XCB_DESTROY_NOTIFY:
                if (reinterpret_cast<const xcb_destroy_notify_event_t*>(event.get())->window == child) windowGone = true;
                break;
            case 0: {
                auto* error = reinterpret_cast<const xcb_generic_error_t*>(event.get());
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL X11 event error id=%llu code=%u resource=%#x",
                    (unsigned long long)id, error->error_code, error->resource_id);
                failed = true; break;
            }
            default: break;
            }
        }
    }

    void detach() {
        if (surface != EGL_NO_SURFACE) {
            if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) eglError("detach context");
            if (!eglDestroySurface(display, surface)) eglError("destroy surface");
            surface = EGL_NO_SURFACE;
        }
        if (child) xCheck(xcb_destroy_window_checked(x, child), "destroy window", true);
        if (colormap) xCheck(xcb_free_colormap_checked(x, colormap), "free colormap");
        const uint32_t noEvents = 0;
        if (parent) xCheck(xcb_change_window_attributes_checked(x, parent, XCB_CW_EVENT_MASK, &noEvents), "unwatch video host", true);
        child = parent = XCB_WINDOW_NONE; colormap = XCB_COLORMAP_NONE;
        windowGone = resizeChild = false; width = height = hostWidth = hostHeight = 0;
    }

    bool init(xcb_window_t root, xcb_visualid_t preferred) {
        int index = 0;
        for (auto s = xcb_setup_roots_iterator(xcb_get_setup(x)); s.rem; xcb_screen_next(&s), ++index) {
            if (s.data->root == root) { screen = s.data; break; }
        }
        if (!screen || !extension(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), "EGL_EXT_platform_xcb")) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL XCB platform/screen unavailable id=%llu root=%#x", (unsigned long long)id, root);
            return false;
        }
        const EGLAttrib displayAttrs[]{EGL_PLATFORM_XCB_SCREEN_EXT, index, EGL_NONE};
        display = eglGetPlatformDisplay(EGL_PLATFORM_XCB_EXT, x, displayAttrs);
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) return eglError("initialize XCB display");
        const EGLint wanted[]{EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLint count = 0;
        if (!eglChooseConfig(display, wanted, nullptr, 0, &count)) return eglError("enumerate window configs");
        std::vector<EGLConfig> configs(count);
        if (count && !eglChooseConfig(display, wanted, configs.data(), count, &count)) return eglError("read window configs");
        auto visualDepth = [&](xcb_visualid_t v) -> uint8_t {
            for (auto d = xcb_screen_allowed_depths_iterator(screen); d.rem; xcb_depth_next(&d))
                for (auto i = xcb_depth_visuals_iterator(d.data); i.rem; xcb_visualtype_next(&i))
                    if (i.data->visual_id == v) return d.data->depth;
            return 0;
        };
        for (auto c : configs) {
            EGLint native = 0, lower = 0, upper = 0;
            if (!eglGetConfigAttrib(display, c, EGL_NATIVE_VISUAL_ID, &native)
                || !eglGetConfigAttrib(display, c, EGL_MIN_SWAP_INTERVAL, &lower)
                || !eglGetConfigAttrib(display, c, EGL_MAX_SWAP_INTERVAL, &upper)) return eglError("window config attributes");
            const auto v = xcb_visualid_t(native);
            const auto d = native ? visualDepth(v) : 0;
            if (!d || lower > 1 || upper < 1) continue;
            if (!config || v == preferred) { config = c; visual = v; depth = d; }
            if (v == preferred) break;
        }
        if (!config) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL no GLES3 window config with vsync id=%llu", (unsigned long long)id);
            return false;
        }
        if (!eglBindAPI(EGL_OPENGL_ES_API)) return eglError("bind GLES");
        const EGLint attributes[]{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
        return context != EGL_NO_CONTEXT || eglError("create GLES context");
    }

    bool initShaders() {
        const auto* value = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        if (!value) {
            glOk("read GL renderer");
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL missing GL renderer id=%llu", (unsigned long long)id);
            return false;
        }
        if (software(value)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL software renderer rejected id=%llu renderer=%s", (unsigned long long)id, value);
            return false;
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream EGL hardware id=%llu renderer=%s", (unsigned long long)id, value);
        auto compile = [&](GLenum type, const char* source) -> GLuint {
            auto shader = glCreateShader(type);
            if (!shader) { glOk("create shader"); return 0; }
            glShaderSource(shader, 1, &source, nullptr); glCompileShader(shader);
            GLint ok = 0; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (ok) return shader;
            char msg[512]{}; glGetShaderInfoLog(shader, sizeof(msg), nullptr, msg);
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL shader compile failed id=%llu type=%#x %s", (unsigned long long)id, type, msg);
            glDeleteShader(shader); return 0;
        };
        auto vs = compile(GL_VERTEX_SHADER, vertexShader);
        auto fs = vs ? compile(GL_FRAGMENT_SHADER, fragmentShader) : 0;
        if (!fs) { if (vs) glDeleteShader(vs); return false; }
        program = glCreateProgram();
        glAttachShader(program, vs); glAttachShader(program, fs); glLinkProgram(program);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint ok = 0; glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char msg[512]{}; glGetProgramInfoLog(program, sizeof(msg), nullptr, msg);
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL program link failed id=%llu %s", (unsigned long long)id, msg);
            return false;
        }
        glGenVertexArrays(1, &vertices); glBindVertexArray(vertices);
        glUseProgram(program);
        viewportUniform = glGetUniformLocation(program, "rect"); rotationUniform = glGetUniformLocation(program, "rotation");
        glUniform1i(glGetUniformLocation(program, "image"), 0);
        return glOk("initialize state");
    }
};

StreamGpuOutput::StreamGpuOutput(uint64_t id) : m(std::make_unique<Impl>(id)) {}
StreamGpuOutput::~StreamGpuOutput() = default;

StreamGpuOutput::Surface StreamGpuOutput::configure(const StreamGpuViewport& view) {
    auto& p = *m;
    if (!view.window || view.width <= 0 || view.height <= 0) return Surface::Pending;
    if (view.width > UINT16_MAX || view.height > UINT16_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL invalid viewport id=%llu size=%dx%d", (unsigned long long)p.id, view.width, view.height);
        return Surface::Error;
    }
    if (!p.x && !p.openX()) return Surface::Error;
    p.events();
    if (!healthy()) return Surface::Error;
    const auto window = xcb_window_t(view.window);
    if (p.windowGone || p.parent != window) {
        p.detach();
        auto host = p.attributes(window);
        if (!host || host->map_state != XCB_MAP_STATE_VIEWABLE) return p.awaitParent(window);
        // Размер клиента X11 меняется независимо от публикации геометрии из GUI-потока.
        const uint32_t hostEvents = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        if (!p.xCheck(xcb_change_window_attributes_checked(p.x, window, XCB_CW_EVENT_MASK, &hostEvents), "watch video host", true))
            return Surface::Error;
        p.parent = window;
        auto geometry = xReply(xcb_get_geometry_reply(p.x, xcb_get_geometry(p.x, window), nullptr));
        if (!geometry) { p.detach(); return p.awaitParent(window); }
        p.hostWidth = geometry->width; p.hostHeight = geometry->height;
        if (p.display == EGL_NO_DISPLAY && !p.init(geometry->root, host->visual)) return Surface::Error;
        if (p.screen->root != geometry->root) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream EGL moved to another X11 screen id=%llu", (unsigned long long)p.id);
            return Surface::Error;
        }
        p.colormap = xcb_generate_id(p.x);
        if (!p.xCheck(xcb_create_colormap_checked(p.x, XCB_COLORMAP_ALLOC_NONE, p.colormap, p.screen->root, p.visual), "create colormap"))
            return Surface::Error;
        const auto child = xcb_generate_id(p.x);
        // Qt сперва меняет размер родителя. Оба gravity сохраняют центр кадра на каждом из двух этапов.
        const uint32_t attrs[]{0, 0, XCB_GRAVITY_CENTER, XCB_GRAVITY_CENTER, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY, p.colormap};
        const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_BIT_GRAVITY | XCB_CW_WIN_GRAVITY | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
        if (!p.xCheck(xcb_create_window_checked(p.x, p.depth, child, window, 0, 0, p.hostWidth, p.hostHeight, 0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT, p.visual, mask, attrs), "create video window")) {
            if (!p.attributes(window)) { p.detach(); return p.awaitParent(window); }
            return Surface::Error;
        }
        p.child = child;
        const uint32_t below = XCB_STACK_MODE_BELOW;
        if (!p.xCheck(xcb_shape_rectangles_checked(p.x, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED,
            child, 0, 0, 0, nullptr), "pass through pointer input")
            || !p.xCheck(xcb_configure_window_checked(p.x, child, XCB_CONFIG_WINDOW_STACK_MODE, &below), "stack below overlay")
            || !p.xCheck(xcb_map_window_checked(p.x, child), "map video window")) {
            if (!p.attributes(window)) { p.detach(); return p.awaitParent(window); }
            return Surface::Error;
        }
        auto native = child; // EGL_EXT_platform_xcb принимает адрес xcb_window_t.
        const auto surfaceFailure = [&](const char* stage) {
            const auto error = eglGetError();
            if ((error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) && !p.attributes(child)) {
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream EGL window retired id=%llu stage=%s child=%#x",
                    (unsigned long long)p.id, stage, child);
                p.detach(); return p.awaitParent(window);
            }
            p.eglError(stage, error); return Surface::Error;
        };
        p.surface = eglCreatePlatformWindowSurface(p.display, p.config, &native, nullptr);
        if (p.surface == EGL_NO_SURFACE) return surfaceFailure("create video surface");
        if (!eglMakeCurrent(p.display, p.surface, p.surface, p.context)) return surfaceFailure("activate surface");
        if (!eglSwapInterval(p.display, 1)) return surfaceFailure("set vsync");
        if (!p.program && !p.initShaders()) return Surface::Error;
        p.waitingParent = XCB_WINDOW_NONE;
    } else if (p.resizeChild) {
        const uint32_t geometry[]{0, 0, uint32_t(p.hostWidth), uint32_t(p.hostHeight)};
        const uint16_t fields = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
        if (!p.xCheck(xcb_configure_window_checked(p.x, p.child, fields, geometry), "resize video window")) {
            if (!p.attributes(window)) { p.detach(); return p.awaitParent(window); }
            return Surface::Error;
        }
    } else return Surface::Ready;
    p.resizeChild = false; p.redraw = true; p.width = p.hostWidth; p.height = p.hostHeight;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream EGL surface id=%llu parent=%#x window=%#x size=%dx%d gui=%dx%d gravity=center",
        (unsigned long long)p.id, p.parent, p.child, p.width, p.height, view.width, view.height);
    return Surface::Ready;
}

bool StreamGpuOutput::upload(const uint8_t* data, int width, int height, int stride, unsigned rotation) {
    auto& p = *m;
    if (!data || width <= 0 || height <= 0 || stride / 4 < width || stride % 4) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL invalid BGRA upload id=%llu size=%dx%d stride=%d",
            (unsigned long long)p.id, width, height, stride);
        return false;
    }
    auto& img = p.images[p.shown == 0 ? 1 : 0];
    if (!img.texture) glGenTextures(1, &img.texture);
    glBindTexture(GL_TEXTURE_2D, img.texture);
    if (img.width != width || img.height != height) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        img.width = width; img.height = height;
    }
    img.rotation = rotation;
    // GLES3 принимает stride напрямую; BGRA возвращаем в RGB в шейдере.
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    return p.glOk("upload BGRA");
}

bool StreamGpuOutput::hasImage() const { return m->shown >= 0; }
bool StreamGpuOutput::needsRedraw() const { return m->redraw; }

bool StreamGpuOutput::healthy() const {
    if (m->failed) return false;
    const auto error = m->x ? xcb_connection_has_error(m->x) : 0;
    if (!error) return true;
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL X11 connection lost id=%llu error=%d", (unsigned long long)m->id, error);
    return false;
}

bool StreamGpuOutput::ready() {
    auto& p = *m;
    if (!p.fence) return !p.failed;
    const auto state = glClientWaitSync(p.fence, 0, 0);
    if (state == GL_TIMEOUT_EXPIRED) return false;
    if (state == GL_WAIT_FAILED) { p.glOk("wait for GPU"); p.failed = true; return false; }
    glDeleteSync(p.fence); p.fence = nullptr;
    return true;
}

StreamGpuOutput::Result StreamGpuOutput::present(const StreamGpuViewport& view, bool newFrame) {
    auto& p = *m;
    const auto slot = newFrame ? (p.shown == 0 ? 1 : 0) : p.shown;
    if (slot < 0 || !p.images[slot].texture || p.fence || p.surface == EGL_NO_SURFACE) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL present without ready surface/texture id=%llu", (unsigned long long)p.id);
        return Result::Error;
    }
    const auto& img = p.images[slot];
    const bool rotated = img.rotation == 90 || img.rotation == 270;
    const auto w = rotated ? img.height : img.width, h = rotated ? img.width : img.height;
    const auto scale = video_zoom::limits(p.width, p.height, w, h, view.upscaleToFit).scale(view.zoom);
    const auto x = video_zoom::axis(p.width, w, scale, view.panX), y = video_zoom::axis(p.height, h, scale, view.panY);
    glViewport(0, 0, p.width, p.height);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    auto left = 2 * x.origin / p.width - 1, right = 2 * (x.origin + x.size) / p.width - 1;
    if (view.mirrored) std::swap(left, right);
    glUniform4f(p.viewportUniform, left, 1 - 2 * y.origin / p.height, right, 1 - 2 * (y.origin + y.size) / p.height);
    glUniform1i(p.rotationUniform, img.rotation);
    glBindTexture(GL_TEXTURE_2D, img.texture); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!p.glOk("draw and fence") || !p.fence) return Result::Error;
    if (!eglSwapBuffers(p.display, p.surface)) {
        const auto error = eglGetError();
        if ((error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) && !p.attributes(p.child)) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream EGL surface retired during swap id=%llu", (unsigned long long)p.id);
            glFlush(); p.windowGone = true; return Result::Busy;
        }
        p.eglError("swap buffers", error); return Result::Error;
    }
    p.redraw = false;
    if (newFrame) p.shown = slot;
    return Result::Submitted;
}

bool StreamGpuOutput::wait(StreamGpuWake& wake, int64_t delayUs, bool gpu) {
    auto& p = *m;
    if (delayUs == 0) return true;
    // GLES fence без переносимого fd проверяем по таймеру, пока есть просроченный кадр.
    if (gpu && p.fence) delayUs = delayUs < 0 ? 1000 : std::min<int64_t>(delayUs, 1000);
    pollfd fds[]{{wake.m->event, POLLIN, 0}, {-1, POLLIN, 0}, {p.x ? xcb_get_file_descriptor(p.x) : -1, POLLIN, 0}};
    if (delayUs > 0) {
        itimerspec when{};
        when.it_value.tv_sec = delayUs / 1000000; when.it_value.tv_nsec = delayUs % 1000000 * 1000;
        if (timerfd_settime(wake.m->timer, 0, &when, nullptr) < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL arm timer failed id=%llu errno=%d", (unsigned long long)p.id, errno);
            return false;
        }
        fds[1].fd = wake.m->timer;
    }
    int result;
    do { result = poll(fds, 3, -1); } while (result < 0 && errno == EINTR);
    if (result < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL wait failed id=%llu errno=%d", (unsigned long long)p.id, errno);
        return false;
    }
    for (const auto& fd : fds) {
        if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL wait descriptor lost id=%llu fd=%d events=%#x",
                (unsigned long long)p.id, fd.fd, fd.revents);
            return false;
        }
    }
    for (unsigned i = 0; i < 2; ++i) if (fds[i].revents & POLLIN) {
        uint64_t counter;
        ssize_t n;
        do { n = read(fds[i].fd, &counter, sizeof(counter)); } while (n < 0 && errno == EINTR);
        if (n < 0 && errno != EAGAIN) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream EGL drain descriptor failed id=%llu errno=%d", (unsigned long long)p.id, errno);
            return false;
        }
    }
    if (fds[2].revents & POLLIN) p.events();
    return healthy();
}
