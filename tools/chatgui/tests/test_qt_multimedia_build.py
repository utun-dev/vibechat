#!/usr/bin/env python3
"""Сборка патченного Qt: точная версия, SHA-256, повторный запуск и отказ без готового runtime."""
from pathlib import Path
import hashlib
import os
import shlex
import shutil
import subprocess
import tarfile
import tempfile

source = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='vibechat Qt build ') as temporary:
    root = Path(temporary)
    helper = root / 'gui/qt_multimedia'
    helper.mkdir(parents=True)
    for name in ('build.sh', 'camera-error-unicode.patch', 'active-camera-source.patch',
                 'camera-high-frame-rate.patch', 'mingw-constexpr.patch'):
        shutil.copyfile(source / 'qt_multimedia' / name, helper / name)
    commands = root / 'commands'
    commands.mkdir()
    prefix = root / 'ucrt64'
    gui_build = root / 'gui/build'
    fixture = root / 'download'
    fixture.mkdir()
    qt = root / 'archive/qtmultimedia-everywhere-src-6.10.2'

    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    write(qt / 'src/plugins/multimedia/ffmpeg/qwindowscamera.cpp', '''
#include "qwindowscamera_p.h"
#include "qsemaphore.h"
#include "qmutex.h"

#include <private/qmemoryvideobuffer_p.h>
#include <private/qwindowsmultimediautils_p.h>
#include <private/qcomobject_p.h>
#include <private/qwmf_support_p.h>

#include <QtCore/private/qsystemerror_p.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>

}

ComPtr<IMFMediaType> findVideoType(IMFSourceReader *reader, const QCameraFormat &format)
{
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> candidate;
        if (FAILED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, candidate.GetAddressOf())))
            break;
        if (candidate.Get()->size != format.resolution() || candidate.Get()->pixel != format.pixelFormat())
            continue;

        return candidate;
    }
    return {};
}

        return ac;
    }

    bool setFormat(const QCameraFormat &format)
    {
        flush();

        auto videoType = findVideoType(m_reader.Get(), format);
        if (videoType) {
            if (setCameraReaderFormat(m_reader.Get(), videoType.Get())) {
                m_frameFormat = { format.resolution(), format.pixelFormat() };
                m_videoFrameStride =

    void onReadSample(HRESULT status, LONGLONG timestamp, IMFSample *sample)
    {
        if (FAILED(status)) {
            const std::string msg{ std::system_category().message(status) };
            m_windowsCamera.updateError(QCamera::CameraError, QString::fromStdString(msg));
            return;
        }


        if (m_cameraFormat.isNull())
            m_cameraFormat = findBestCameraFormat(m_cameraDevice);
        m_active = ActiveCamera::create(*this, m_cameraDevice, m_cameraFormat);
        if (m_active)
            activeChanged(true);

    } else {
        m_active.reset();
        emit activeChanged(false);
    }
''')
    write(qt / 'src/multimedia/windows/qwindowsvideodevices.cpp', '''
    float maxFr = 0.f;

    if (SUCCEEDED(MFGetAttributeRatio(mediaFormat, MF_MT_FRAME_RATE_RANGE_MIN, &num, &den)))
        minFr = float(num) / float(den);

    if (SUCCEEDED(MFGetAttributeRatio(mediaFormat, MF_MT_FRAME_RATE_RANGE_MAX, &num, &den)))
        maxFr = float(num) / float(den);

    auto *f = new QCameraFormatPrivate{ QSharedData(), pixelFormat, resolution, minFr, maxFr };
''')
    write(qt / 'src/multimedia/video/qvideoframeformat.cpp', '''
QT_BEGIN_NAMESPACE

class QVideoFrameFormatPrivate : public QSharedData
{
public:
''')
    write(qt / 'src/multimedia/qmediametadata.cpp', 'QT_BEGIN_NAMESPACE\n\n')
    write(qt / 'LICENSES/LGPL-3.0-only.txt', 'Qt license fixture\n')
    def pack(qt_source):
        archive = fixture / (qt_source.name + '.tar.xz')
        with tarfile.open(archive, 'w:xz') as packed:
            packed.add(qt_source, arcname=qt_source.name)
        write(Path(str(archive) + '.sha256'), hashlib.sha256(archive.read_bytes()).hexdigest() + '  ' + archive.name + '\n')

    pack(qt)
    # В 6.11 меняются соседние includes и добавляются поля цвета в Windows backend.
    recent = qt.with_name('qtmultimedia-everywhere-src-6.11.2')
    shutil.copytree(qt, recent)
    camera_path = 'src/plugins/multimedia/ffmpeg/qwindowscamera.cpp'
    camera = (recent / camera_path).read_text().replace('#include <private/qmemoryvideobuffer_p.h>',
        '#include <private/qcameradevice_p.h>\n#include <private/qmemoryvideobuffer_p.h>')
    camera = camera.replace('        flush();\n\n        auto videoType', '        flush();\n        auto videoType')
    camera = camera.replace('                m_videoFrameStride =',
        '                m_frameFormat.setColorRange(QCameraFormatPrivate::getColorRange(format));\n'
        '                m_frameFormat.setColorSpace(QCameraFormatPrivate::getColorSpace(format));\n'
        '                m_videoFrameStride =')
    write(recent / camera_path, camera)
    devices_path = 'src/multimedia/windows/qwindowsvideodevices.cpp'
    devices = (recent / devices_path).read_text().replace('minFr = float(num) / float(den);\n\n',
        'minFr = float(num) / float(den);\n')
    write(recent / devices_path, devices.replace('minFr, maxFr };', 'minFr, maxFr , colorRange, colorSpace };'))
    pack(recent)

    def command(name, text):
        write(commands / name, '#!/usr/bin/env python3\n' + text)
        (commands / name).chmod(0o755)

    command('pkg-config', '''import os,sys
name=sys.argv[-1]
version=os.environ.get('QT_VERSION', '6.10.2')
print(os.environ.get('CORE_VERSION', version) if name=='Qt6Core' else version)
''')
    command('pacman', "print('qt6-base 6.10.2-1 qt6-multimedia 6.10.2-1 gcc 15.2.0-1')\n")
    command('curl', '''from pathlib import Path
import os,sys,shutil
url=next(a for a in sys.argv if a.startswith('https://'))
with open(os.environ['CURL_LOG'],'a') as log: log.write(url+'\\n')
out=Path(sys.argv[sys.argv.index('-o')+1]); shutil.copyfile(Path(os.environ['DOWNLOAD'])/url.rsplit('/',1)[1], out)
if os.environ.get('BAD_CHECKSUM') and url.endswith('.sha256'): out.write_text('0'*64+'  '+out.name.removesuffix('.sha256')+'\\n')
''')
    command('cmake', '''from pathlib import Path
import os,sys
args=sys.argv[1:]
with open(os.environ['CMAKE_LOG'],'a') as log: log.write(repr(args)+'\\n')
if os.environ.get('FAIL_BUILD'): sys.exit(9)
if '-S' in args:
    source=Path(args[args.index('-S')+1])
    camera=(source/'src/plugins/multimedia/ffmpeg/qwindowscamera.cpp').read_text()
    assert 'QSystemError::windowsComString(status)' in camera and 'std::system_category' not in camera
    assert '-DFEATURE_ffmpeg=ON' in args and '-DQT_BUILD_TESTS=OFF' in args
    assert any(a.startswith('-DFFMPEG_DIR=') for a in args)
    build=Path(args[args.index('-B')+1]); build.mkdir(parents=True,exist_ok=True)
    (build/'CMakeCache.txt').write_text('INSTALL_BINDIR:STRING=bin\\nINSTALL_PLUGINSDIR:STRING=share/qt6/plugins\\n')
else:
    assert args[:1]==['--build']
    assert args[args.index('--target')+1:args.index('--parallel')]==['MultimediaWidgets','QFFmpegMediaPlugin']
    build=Path(args[1])
    for name in ('bin/Qt6Multimedia.dll','bin/Qt6MultimediaWidgets.dll','share/qt6/plugins/multimedia/ffmpegmediaplugin.dll'):
        output=build/name; output.parent.mkdir(parents=True,exist_ok=True); output.write_text('patched Qt '+name)
    if os.environ.get('MISSING_PLUGIN'): (build/'share/qt6/plugins/multimedia/ffmpegmediaplugin.dll').unlink()
''')
    environment = {**os.environ, 'MSYSTEM': 'UCRT64', 'MSYSTEM_PREFIX': str(prefix),
                   'PATH': str(commands) + os.pathsep + os.environ['PATH'], 'DOWNLOAD': str(fixture),
                   'CURL_LOG': str(root / 'curl.log'), 'CMAKE_LOG': str(root / 'cmake.log')}

    def run(ok=True, **overrides):
        result = subprocess.run(['bash', str(helper / 'build.sh'), str(gui_build), '2'],
                                env={**environment, **overrides}, text=True, capture_output=True)
        assert (result.returncode == 0) == ok, result.stdout + result.stderr
        if not ok:
            assert 'ERROR:' in result.stdout + result.stderr
        return result

    run()
    marker = gui_build / 'chatgui_qt_multimedia_runtime.txt'
    runtime = Path(marker.read_text().strip())
    assert (runtime / 'plugins/multimedia/ffmpegmediaplugin.dll').is_file()
    assert '6.10.2' in (runtime / 'licenses/SOURCE.txt').read_text()
    assert (runtime / 'licenses/camera-error-unicode.patch').is_file()
    assert (runtime / 'licenses/active-camera-source.patch').is_file()
    assert (runtime / 'licenses/camera-high-frame-rate.patch').is_file()
    patched = (runtime.parent / 'source/src/plugins/multimedia/ffmpeg/qwindowscamera.cpp').read_text()
    assert patched.count('setProperty("_vibechatActiveMfCameraSource"') == 2
    assert patched.index('setProperty("_vibechatActiveMfCameraSource", QVariant())') < patched.index('m_active.reset()')
    assert 'GetCurrentMediaType' in patched and '_vibechatNegotiatedCameraFps' in patched
    # Компилируем именно функцию из наложенного патча, подставляя фиксированные MF media types.
    matcher = patched[patched.index('struct VibeChatCameraRate'):patched.index('        return ac;')]
    matcher_test = root / 'camera-rate-test.cpp'
    write(matcher_test, '''
#include <cassert>
#include <utility>
#include <vector>
using UINT32 = unsigned;
using DWORD = unsigned;
using REFGUID = int;
constexpr int MF_MT_FRAME_RATE = 0, MF_MT_FRAME_RATE_RANGE_MAX = 1, MF_SOURCE_READER_FIRST_VIDEO_STREAM = 0;
#define FAILED(result) ((result) < 0)
struct IMFMediaType { int size, pixel; UINT32 nominal, denominator, maximum; };
int MFGetAttributeRatio(IMFMediaType* type, REFGUID key, UINT32* numerator, UINT32* denominator) {
    *numerator = key == MF_MT_FRAME_RATE ? type->nominal : type->maximum;
    *denominator = key == MF_MT_FRAME_RATE ? type->denominator : 1;
    return *numerator ? 0 : -1;
}
int MFSetAttributeRatio(IMFMediaType* type, REFGUID, UINT32 n, UINT32 d) {
    type->nominal = n; type->denominator = d; return 0;
}
template<class T> struct ComPtr {
    T* pointer = nullptr;
    T* Get() const { return pointer; }
    T** GetAddressOf() { return &pointer; }
    explicit operator bool() const { return pointer != nullptr; }
};
struct IMFSourceReader {
    std::vector<IMFMediaType> types;
    int GetNativeMediaType(DWORD, DWORD i, IMFMediaType** type) {
        if (i >= types.size()) return -1;
        *type = &types[i]; return 0;
    }
};
struct QCameraFormat { int resolution() const { return 720; } int pixelFormat() const { return 1; } };
''' + matcher + '''
int main() {
    IMFSourceReader reader{{{720, 1, 60, 1, 0}, {720, 1, 240, 1, 0}, {720, 1, 60, 1, 120}, {720, 1, 120000, 1001, 0},
                            {720, 2, 480, 1, 0}, {1080, 1, 480, 1, 0}, {720, 1, 480000, 1001, 0}}};
    assert(findVideoType(&reader, {}, 0).Get() == &reader.types[0]);
    assert(findVideoType(&reader, {}, 120).Get() == &reader.types[3]);
    assert(findVideoType(&reader, {}, 480).Get() == &reader.types[6]);
    assert(!findVideoType(&reader, {}, 481));
    reader.types.erase(reader.types.begin() + 3);
    assert(findVideoType(&reader, {}, 120).Get() == &reader.types[2]);
    assert(reader.types[2].nominal == 120 && reader.types[2].denominator == 1);
}
''')
    matcher_exe = root / 'camera-rate-test'
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), '-std=c++17', str(matcher_test), '-o', str(matcher_exe)], check=True)
    subprocess.run([str(matcher_exe)], check=True)
    assert (runtime / 'licenses/LGPL-3.0-only.txt').is_file()
    plugin = runtime / 'plugins/multimedia/ffmpegmediaplugin.dll'
    plugin_stamp = plugin.stat().st_mtime_ns
    downloaded = (root / 'curl.log').read_text()
    run()
    assert (root / 'curl.log').read_text() == downloaded, 'Repeated build downloaded source again'
    assert marker.read_text().strip() == str(runtime)
    assert plugin.stat().st_mtime_ns == plugin_stamp, 'Repeated build changed an identical runtime DLL'
    print('PASS: matching Qt source, verified checksum, Unicode patch, paired DLLs, license notices and incremental rebuild')
    run(ok=False, CORE_VERSION='6.11.2')
    run(ok=False, FAIL_BUILD='1')
    run(ok=False, MISSING_PLUGIN='1')
    assert marker.read_text().strip() == str(runtime), 'Failed build published a different runtime'
    shutil.rmtree(helper / 'build')
    failed = run(ok=False, BAD_CHECKSUM='1')
    assert 'Qt source checksum mismatch' in failed.stderr
    assert not list((helper / 'build').glob('*/source'))
    print('PASS: Qt version mismatch, compiler failure, missing plugin and checksum mismatch fail explicitly')

    run(QT_VERSION='6.11.2')
    runtime = Path(marker.read_text().strip())
    patched = runtime.parent / 'source'
    camera = (patched / camera_path).read_text()
    devices = (patched / devices_path).read_text()
    assert '6.11.2' in (runtime / 'licenses/SOURCE.txt').read_text()
    assert '#include <QtCore/qvariant.h>' in camera and '#include <private/qcameradevice_p.h>' in camera
    assert 'GetCurrentMediaType' in camera and '_vibechatNegotiatedCameraFps' in camera
    assert '.setColorRange(' in camera and '.setColorSpace(' in camera
    assert 'colorRange, colorSpace' in devices and 'nominal >= 60.5f' in devices
    print('PASS: Qt 6.11 Windows camera patches preserve color metadata and high frame rates')

    active_patch = helper / 'active-camera-source.patch'
    write(active_patch, active_patch.read_text().replace('qmutex.h', 'not-a-qt-header.h', 1))
    failed = run(ok=False, QT_VERSION='6.11.2')
    assert 'active-camera-source.patch did not apply to Qt Multimedia 6.11.2' in failed.stderr
    assert marker.read_text().strip() == str(runtime)
