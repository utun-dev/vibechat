#include "camera_controls_native.h"
#include "video_capture_protocol.h"
#include "debug_config.h"
#include <QCamera>
#include <QVariant>
#include <algorithm>
#include <limits>
#ifdef Q_OS_LINUX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfidl.h>
#include <dshow.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <array>
#include <cstring>
#endif

namespace {
// В worker нет переводчика GUI. Панель переводит стандартные ключи, а имя от драйвера оставляет как есть.
QString text(const char* label) { return QString::fromLatin1(label); }
}

#ifdef Q_OS_LINUX
namespace {
QString fault(int code) { return QStringLiteral("%1 (%2)").arg(QString::fromLocal8Bit(std::strerror(code))).arg(code); }

int cameraIoctl(int fd, unsigned long request, void* data) {
    int result;
    do { result = ioctl(fd, request, data); } while (result < 0 && errno == EINTR);
    return result;
}

bool displayControl(const v4l2_query_ext_ctrl& query) {
    const auto kind = V4L2_CTRL_ID2CLASS(query.id);
    if (kind != V4L2_CTRL_CLASS_USER && kind != V4L2_CTRL_CLASS_CAMERA) return false;
    if (query.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_WRITE_ONLY | V4L2_CTRL_FLAG_HAS_PAYLOAD)) return false;
    switch (query.id) {
    case V4L2_CID_EXPOSURE_AUTO_PRIORITY: // CallCameraRate удерживает постоянный FPS до закрытия камеры.
    case V4L2_CID_PRIVACY:
    case V4L2_CID_ROTATE:
    case V4L2_CID_ZOOM_CONTINUOUS:
        return false;
    default:
        return query.type == V4L2_CTRL_TYPE_INTEGER || query.type == V4L2_CTRL_TYPE_BOOLEAN
            || query.type == V4L2_CTRL_TYPE_MENU || query.type == V4L2_CTRL_TYPE_INTEGER_MENU;
    }
}

QString linuxName(const v4l2_query_ext_ctrl& query) {
    switch (query.id) {
    case V4L2_CID_FOCUS_AUTO: return text("Autofocus");
    case V4L2_CID_FOCUS_ABSOLUTE: return text("Focus");
    case V4L2_CID_EXPOSURE_AUTO: return text("Exposure mode");
    case V4L2_CID_EXPOSURE_ABSOLUTE: return text("Exposure time");
    case V4L2_CID_AUTO_WHITE_BALANCE: return text("Automatic white balance");
    case V4L2_CID_WHITE_BALANCE_TEMPERATURE: return text("White balance temperature");
    default: return QString::fromUtf8(query.name, strnlen(query.name, sizeof(query.name)));
    }
}

QString menuLabel(quint32 id, const v4l2_querymenu& item, bool integer) {
    if (id == V4L2_CID_EXPOSURE_AUTO) {
        switch (item.index) {
        case V4L2_EXPOSURE_AUTO: return text("Automatic");
        case V4L2_EXPOSURE_MANUAL: return text("Manual");
        case V4L2_EXPOSURE_SHUTTER_PRIORITY: return text("Shutter priority");
        case V4L2_EXPOSURE_APERTURE_PRIORITY: return text("Aperture priority");
        }
    }
    return integer ? QString::number(qint64(item.value))
        : QString::fromUtf8(reinterpret_cast<const char*>(item.name), strnlen(reinterpret_cast<const char*>(item.name), sizeof(item.name)));
}

bool manualAllowed(const CameraControls& controls, quint32 id) {
    quint32 mode = 0;
    switch (id) {
    case V4L2_CID_FOCUS_ABSOLUTE: mode = V4L2_CID_FOCUS_AUTO; break;
    case V4L2_CID_EXPOSURE_ABSOLUTE: case V4L2_CID_IRIS_ABSOLUTE: mode = V4L2_CID_EXPOSURE_AUTO; break;
    case V4L2_CID_RED_BALANCE: case V4L2_CID_BLUE_BALANCE: case V4L2_CID_WHITE_BALANCE_TEMPERATURE: mode = V4L2_CID_AUTO_WHITE_BALANCE; break;
    case V4L2_CID_GAIN: mode = V4L2_CID_AUTOGAIN; break;
    case V4L2_CID_HUE: mode = V4L2_CID_HUE_AUTO; break;
    default: return true;
    }
    for (const auto& control : controls) if (control.id == mode) {
        if (mode != V4L2_CID_EXPOSURE_AUTO) return !control.value;
        return control.value == V4L2_EXPOSURE_MANUAL || control.value == (id == V4L2_CID_IRIS_ABSOLUTE
            ? V4L2_EXPOSURE_APERTURE_PRIORITY : V4L2_EXPOSURE_SHUTTER_PRIORITY);
    }
    return true;
}
}

struct NativeCameraControls::Impl {
    QByteArray path;
    struct stat identity{};
    int identityError = 0, fd = -1;

    explicit Impl(const QCamera& camera) : path(camera.cameraDevice().id()) {
        if (!path.startsWith("/dev/video")) { identityError = ENOTSUP; return; }
        if (::stat(path.constData(), &identity) < 0) identityError = errno;
        else if (!S_ISCHR(identity.st_mode)) identityError = ENODEV;
    }
    ~Impl() { if (fd >= 0) ::close(fd); }

    QString open() {
        if (identityError) return fault(identityError);
        if (fd >= 0) return {};
        const int candidate = ::open(path.constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (candidate < 0) return fault(errno);
        struct stat current{};
        int error = 0;
        if (::fstat(candidate, &current) < 0) error = errno;
        else if (current.st_dev != identity.st_dev || current.st_ino != identity.st_ino || current.st_rdev != identity.st_rdev) error = ENODEV;
        if (error) { ::close(candidate); return fault(error); }
        fd = candidate;
        return {};
    }

    int access(quint32 id, qint32& value, unsigned long request) {
        v4l2_ext_control entry{}; entry.id = id; entry.value = value;
        v4l2_ext_controls controls{}; controls.which = V4L2_CTRL_WHICH_CUR_VAL; controls.count = 1; controls.controls = &entry;
        if (cameraIoctl(fd, request, &controls) < 0) return errno;
        value = entry.value;
        return 0;
    }

    CameraControlResult read() {
        CameraControlResult result;
        result.error = open();
        if (!result.error.isEmpty()) return result;
        quint32 previous = 0;
        while (result.controls.size() < VideoCaptureProtocol::MaxCameraControls) {
            v4l2_query_ext_ctrl query{}; query.id = previous | V4L2_CTRL_FLAG_NEXT_CTRL;
            if (cameraIoctl(fd, VIDIOC_QUERY_EXT_CTRL, &query) < 0) {
                if (errno != EINVAL) result.error = fault(errno);
                break;
            }
            if (query.id <= previous) { result.error = fault(EIO); break; }
            previous = query.id;
            if (!displayControl(query) || query.minimum > query.maximum || query.minimum < std::numeric_limits<qint32>::min()
                || query.maximum > std::numeric_limits<qint32>::max() || query.step > std::numeric_limits<qint32>::max()) continue;
            CameraControl control;
            control.id = query.id; control.label = linuxName(query);
            if (control.label.isEmpty()) continue;
            control.minimum = qint32(query.minimum); control.maximum = qint32(query.maximum); control.step = query.step ? qint32(query.step) : 1;
            control.writable = !(query.flags & (V4L2_CTRL_FLAG_INACTIVE | V4L2_CTRL_FLAG_GRABBED));
            const int error = access(control.id, control.value, VIDIOC_G_EXT_CTRLS);
            if (error) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "V4L2 camera read failed path=%s control=0x%x errno=%d", path.constData(), control.id, error);
                if (result.error.isEmpty()) result.error = fault(error);
                if (error == ENODEV) break;
                continue;
            }
            if (query.type == V4L2_CTRL_TYPE_BOOLEAN) control.kind = CameraControlKind::Toggle;
            if (query.id == V4L2_CID_EXPOSURE_ABSOLUTE) control.unit = CameraControlUnit::Exposure100us;
            if (query.type == V4L2_CTRL_TYPE_MENU || query.type == V4L2_CTRL_TYPE_INTEGER_MENU) {
                if (query.minimum < 0 || query.maximum - query.minimum >= VideoCaptureProtocol::MaxCameraOptions) continue;
                control.kind = CameraControlKind::Choice;
                for (qint64 index = query.minimum; index <= query.maximum; ++index) {
                    v4l2_querymenu item{}; item.id = control.id; item.index = quint32(index);
                    if (cameraIoctl(fd, VIDIOC_QUERYMENU, &item) == 0)
                        control.choices.append({qint32(index), menuLabel(control.id, item, query.type == V4L2_CTRL_TYPE_INTEGER_MENU)});
                    else if (errno != EINVAL) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "V4L2 camera menu read failed path=%s control=0x%x index=%u errno=%d",
                        path.constData(), control.id, item.index, errno);
                }
                if (control.choices.isEmpty()) continue;
            }
            result.controls.append(std::move(control));
        }
        for (auto& control : result.controls) control.writable = control.writable && manualAllowed(result.controls, control.id);
        return result;
    }

    QString write(const CameraControl& control, qint32 value) {
        if (fd < 0) return fault(ENODEV);
        const int error = access(control.id, value, VIDIOC_S_EXT_CTRLS);
        return error ? fault(error) : QString();
    }
};
#elif defined(Q_OS_WIN)
namespace {
constexpr GUID CameraPropertySet{STATIC_PROPSETID_VIDCAP_CAMERACONTROL};
constexpr GUID ImagePropertySet{STATIC_PROPSETID_VIDCAP_VIDEOPROCAMP};
constexpr GUID KsControlInterface{STATIC_IID_IKsControl};
constexpr quint32 AutoControl = 0x10000;
constexpr LONG AutoMode = CameraControl_Flags_Auto, ManualMode = CameraControl_Flags_Manual;

struct Setting {
    bool lens;
    ULONG property;
    const char* label;
    CameraControlUnit unit = CameraControlUnit::Native;
    const char* modeLabel = nullptr;
    quint32 id() const { return (lens ? 0x100 : 0x200) + property; }
};

constexpr Setting settings[] = {
    {true, CameraControl_Focus, "Focus", CameraControlUnit::Native, "Focus mode"},
    {true, CameraControl_Exposure, "Exposure time", CameraControlUnit::ExposureLog2Seconds, "Exposure mode"},
    {true, CameraControl_Iris, "Iris"}, {true, CameraControl_Zoom, "Zoom"},
    {true, CameraControl_Pan, "Pan"}, {true, CameraControl_Tilt, "Tilt"}, {true, CameraControl_Roll, "Roll"},
    {false, VideoProcAmp_WhiteBalance, "White balance temperature", CameraControlUnit::Native, "White balance mode"},
    {false, VideoProcAmp_Gain, "Gain"},
    {false, VideoProcAmp_Brightness, "Brightness"}, {false, VideoProcAmp_Contrast, "Contrast"},
    {false, VideoProcAmp_Saturation, "Saturation"}, {false, VideoProcAmp_Sharpness, "Sharpness"}, {false, VideoProcAmp_Hue, "Hue"},
    {false, VideoProcAmp_Gamma, "Gamma"}, {false, VideoProcAmp_ColorEnable, "Color enable"},
    {false, VideoProcAmp_BacklightCompensation, "Backlight compensation"}
};

QString hresult(HRESULT status) { return QStringLiteral("HRESULT 0x%1").arg(quint32(status), 8, 16, QLatin1Char('0')); }

template<class T> struct ReleaseInterface { void operator()(T* ptr) const { ptr->Release(); } };
template<class T> using Interface = std::unique_ptr<T, ReleaseInterface<T>>;
template<class T> Interface<T> queryInterface(IMFMediaSource* source, const GUID& iid) {
    T* pointer = nullptr;
    if (source) source->QueryInterface(iid, reinterpret_cast<void**>(&pointer));
    return Interface<T>(pointer);
}

struct PropertyState {
    LONG value = 0, mode = 0, capabilities = 0, minimum = 0, maximum = 0, step = 1;
    bool range = false, writable = false, viaKs = false;
};

template<class T> HRESULT readProperty(T& api, ULONG property, PropertyState& state) {
    LONG defaultValue = 0;
    const HRESULT status = api.Get(property, &state.value, &state.mode);
    if (FAILED(status)) return status;
    state.range = SUCCEEDED(api.GetRange(property, &state.minimum, &state.maximum, &state.step, &defaultValue, &state.capabilities))
        && state.step > 0 && state.minimum <= state.maximum;
    state.writable = state.range;
    return S_OK;
}

// Оба стандартных KS filter property используют поля Value/Flags/Capabilities одного формата.
static_assert(sizeof(KSPROPERTY_CAMERACONTROL_S) == sizeof(KSPROPERTY_VIDEOPROCAMP_S));
KSPROPERTY propertyKey(const Setting& setting, ULONG operation) {
    return {setting.lens ? CameraPropertySet : ImagePropertySet, setting.property, operation};
}

void readKsRange(IKsControl& api, const Setting& setting, PropertyState& state) {
    KSPROPERTY key = propertyKey(setting, KSPROPERTY_TYPE_BASICSUPPORT);
    ULONG bytes = 0;
    alignas(KSPROPERTY_DESCRIPTION) std::array<char, 4096> data{};
    if (FAILED(api.KsProperty(&key, sizeof(key), data.data(), data.size(), &bytes)) || bytes > data.size() || bytes < sizeof(ULONG)) return;
    ULONG flags = 0; std::memcpy(&flags, data.data(), sizeof(flags));
    state.writable = flags & KSPROPERTY_TYPE_SET;
    if (bytes < sizeof(KSPROPERTY_DESCRIPTION)) return;
    KSPROPERTY_DESCRIPTION description{}; std::memcpy(&description, data.data(), sizeof(description));
    bytes = std::min(bytes, description.DescriptionSize);
    size_t offset = sizeof(description);
    for (ULONG i = 0; i < description.MembersListCount && offset + sizeof(KSPROPERTY_MEMBERSHEADER) <= bytes; ++i) {
        KSPROPERTY_MEMBERSHEADER list{}; std::memcpy(&list, data.data() + offset, sizeof(list)); offset += sizeof(list);
        if (!list.MembersSize || !list.MembersCount || list.MembersCount > (bytes - offset) / list.MembersSize) return;
        // Только один диапазон: склеивание нескольких диапазонов создало бы недопустимые положения slider.
        if (list.MembersCount == 1 && list.MembersFlags == KSPROPERTY_MEMBER_STEPPEDRANGES && list.MembersSize == sizeof(KSPROPERTY_STEPPING_LONG)) {
            KSPROPERTY_STEPPING_LONG range{}; std::memcpy(&range, data.data() + offset, sizeof(range));
            state.minimum = range.Bounds.SignedMinimum; state.maximum = range.Bounds.SignedMaximum;
            if (!range.SteppingDelta || range.SteppingDelta > std::numeric_limits<LONG>::max()) return;
            state.step = LONG(range.SteppingDelta); state.range = state.minimum <= state.maximum; return;
        }
        if (list.MembersCount == 1 && list.MembersFlags == KSPROPERTY_MEMBER_RANGES && list.MembersSize == sizeof(KSPROPERTY_BOUNDS_LONG)) {
            KSPROPERTY_BOUNDS_LONG range{}; std::memcpy(&range, data.data() + offset, sizeof(range));
            state.minimum = range.SignedMinimum; state.maximum = range.SignedMaximum; state.range = state.minimum <= state.maximum; return;
        }
        offset += size_t(list.MembersCount) * list.MembersSize;
    }
}

struct CameraInterfaces {
    Interface<IAMCameraControl> lens;
    Interface<IAMVideoProcAmp> image;
    Interface<IKsControl> ks;

    explicit CameraInterfaces(const QCamera& camera) {
        // Заимствование только в потоке QCamera. Qt-плагин сбрасывает property до освобождения IMFMediaSource.
        auto* source = static_cast<IMFMediaSource*>(camera.property("_vibechatActiveMfCameraSource").value<void*>());
        lens = queryInterface<IAMCameraControl>(source, IID_IAMCameraControl);
        image = queryInterface<IAMVideoProcAmp>(source, IID_IAMVideoProcAmp);
        ks = queryInterface<IKsControl>(source, KsControlInterface);
    }

    HRESULT read(const Setting& setting, PropertyState& state) const {
        HRESULT status = E_NOINTERFACE;
        if (setting.lens && lens) status = readProperty(*lens, setting.property, state);
        if (!setting.lens && image) status = readProperty(*image, setting.property, state);
        if ((SUCCEEDED(status) && state.range) || !ks) return status;
        KSPROPERTY_CAMERACONTROL_S data{}; data.Property = propertyKey(setting, KSPROPERTY_TYPE_GET);
        ULONG bytes = 0;
        const HRESULT ksStatus = ks->KsProperty(&data.Property, sizeof(data), &data, sizeof(data), &bytes);
        if (FAILED(ksStatus)) return SUCCEEDED(status) ? status : ksStatus;
        if (bytes < sizeof(data)) return SUCCEEDED(status) ? status : E_UNEXPECTED;
        state = {}; state.value = data.Value; state.mode = LONG(data.Flags); state.capabilities = LONG(data.Capabilities); state.viaKs = true;
        readKsRange(*ks, setting, state);
        return S_OK;
    }

    HRESULT write(const Setting& setting, const PropertyState& state, LONG value, LONG mode) const {
        if (!state.viaKs) return setting.lens ? lens->Set(setting.property, value, mode) : image->Set(setting.property, value, mode);
        KSPROPERTY_CAMERACONTROL_S data{};
        data.Property = propertyKey(setting, KSPROPERTY_TYPE_SET); data.Value = value; data.Flags = ULONG(mode);
        ULONG bytes = 0;
        return ks->KsProperty(&data.Property, sizeof(data), &data, sizeof(data), &bytes);
    }
};

bool canChangeMode(const PropertyState& state) {
    return state.range && state.writable && (state.capabilities & (AutoMode | ManualMode)) == (AutoMode | ManualMode);
}
bool canChangeValue(const PropertyState& state) {
    return state.range && state.writable && state.minimum < state.maximum && !(state.mode & AutoMode);
}
}

struct NativeCameraControls::Impl {
    const QCamera& camera;
    explicit Impl(const QCamera& active) : camera(active) {}

    CameraControlResult read() {
        CameraInterfaces api(camera);
        if (!api.lens && !api.image && !api.ks) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Windows active camera exposes no control interfaces hr=0x%08x", unsigned(E_NOINTERFACE));
            return {{}, text("Camera controls are unavailable.")};
        }
        CameraControlResult result;
        for (const auto& setting : settings) {
            PropertyState state;
            const HRESULT status = api.read(setting, state);
            if (FAILED(status)) {
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Windows camera property unavailable id=0x%x hr=0x%08x", setting.id(), unsigned(status));
                continue;
            }
            const auto label = text(setting.label);
            if (canChangeMode(state)) {
                CameraControl mode{setting.id() | AutoControl, setting.modeLabel ? text(setting.modeLabel) : label,
                    CameraControlKind::Choice, CameraControlUnit::Native,
                    state.mode & AutoMode ? AutoMode : ManualMode, ManualMode, AutoMode, 1, true,
                    {{AutoMode, text("Automatic")}, {ManualMode, text("Manual")}}};
                result.controls.append(std::move(mode));
            }
            if (state.range && state.writable) {
                const auto kind = !setting.lens && setting.property == VideoProcAmp_ColorEnable && state.minimum == 0 && state.maximum == 1
                    ? CameraControlKind::Toggle : CameraControlKind::Integer;
                result.controls.append({setting.id(), label, kind, setting.unit, state.value, state.minimum, state.maximum,
                    state.step, canChangeValue(state), {}});
            }
        }
        return result;
    }

    QString write(const CameraControl& control, qint32 value) {
        for (const auto& setting : settings) if (setting.id() == (control.id & ~AutoControl)) {
            CameraInterfaces api(camera);
            PropertyState state;
            HRESULT status = api.read(setting, state);
            if (FAILED(status)) return hresult(status);
            if (control.id & AutoControl) {
                if (!canChangeMode(state) || (value != AutoMode && value != ManualMode)) return hresult(E_INVALIDARG);
                // Автоматика может вернуть значение вне ручного диапазона. MODE=MANUAL требует допустимого положения.
                const qint64 offset = qint64(std::clamp(state.value, state.minimum, state.maximum)) - state.minimum;
                const LONG manual = LONG(state.minimum + offset / state.step * state.step);
                status = api.write(setting, state, manual, value);
            } else {
                if (!canChangeValue(state) || value < state.minimum || value > state.maximum
                    || (qint64(value) - state.minimum) % state.step) return hresult(E_INVALIDARG);
                status = api.write(setting, state, value, ManualMode);
            }
            return FAILED(status) ? hresult(status) : QString();
        }
        return hresult(E_INVALIDARG);
    }
};
#else
struct NativeCameraControls::Impl {
    explicit Impl(const QCamera&) {}
    CameraControlResult read() { return {}; }
    QString write(const CameraControl&, qint32) { return text("Camera controls are unavailable."); }
};
#endif

NativeCameraControls::NativeCameraControls(const QCamera& camera) : m(std::make_unique<Impl>(camera)) {}
NativeCameraControls::~NativeCameraControls() = default;
CameraControlResult NativeCameraControls::read() { return m->read(); }
QString NativeCameraControls::write(const CameraControl& control, qint32 value) { return m->write(control, value); }
