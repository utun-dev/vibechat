#!/usr/bin/env python3
"""Настоящий DEB из маленького ELF-проекта: зависимости, плагины, лицензии и переносимость runtime."""
from pathlib import Path
import base64
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import xml.etree.ElementTree as ET

source = Path(__file__).resolve().parents[1]
root = Path(tempfile.mkdtemp(prefix='vibechat-deb-tests-'))
gui = root / 'repository with spaces/tools/chatgui'
repo = gui.parents[1]
site = repo / 'html'
site_source = source.parents[1] / 'html'
build = gui / 'build'
runtime = gui / 'runtime'
plugins = gui / 'qt plugins'
environment = {k: v for k, v in os.environ.items() if k not in ('MSYSTEM', 'LD_LIBRARY_PATH', 'DESTDIR')}


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


def run(*args, ok=True):
    result = subprocess.run(args, env=environment, capture_output=True, text=True)
    with (root / 'checks.log').open('a') as log:
        log.write(f'{args!r}: exit={result.returncode}\n{result.stdout}{result.stderr}\n')
    if ok:
        assert result.returncode == 0, result.stdout + result.stderr
    else:
        assert result.returncode != 0, 'Unexpected success'
        assert 'ERROR:' in result.stdout + result.stderr or 'CMake Error' in result.stderr
    return result


def check_publication(artifact, commands):
    remote = root / 'remote ftp' / 'htdocs'
    remote.mkdir(parents=True)
    write(repo / 'ftp.txt', 'FTP:\nftp://fixture:fixture%40password@example.invalid\n')
    environment['TEST_PUBLISH_REMOTE'] = str(remote.parent)
    environment['TEST_FAIL_UPLOAD'] = '1'
    fixture_curl = write(commands / 'curl', '''#!/usr/bin/env python3
import os, pathlib, shutil, signal, sys, time
from urllib.parse import unquote, urlsplit
args = sys.argv[1:]
assert args[:3] == ['--disable', '--config', '-'] and '--ssl-reqd' in args
assert 'fixture@password' not in ' '.join(args)
assert sys.stdin.read() == 'user = "fixture:fixture@password"\\n'
root = pathlib.Path(os.environ['TEST_PUBLISH_REMOTE'])

def values(flag):
    return [args[i + 1] for i, value in enumerate(args) if value == flag]

def done(reply, status=0):
    print(reply)
    sys.exit(status)

urls = [urlsplit(url) for url in values('--url')]
assert all(u.hostname == 'example.invalid' and u.username is None and u.path.startswith('//htdocs/') for u in urls)
paths = [root / unquote(url.path).lstrip('/') for url in urls]
if '--head' in args:
    if not paths[0].is_dir():
        done('550', 9)
    for quote in values('--quote'):
        optional = quote.startswith('*')
        command, remote_path = quote.lstrip('*').split(' ', 1)
        path = root / remote_path.lstrip('/')
        try:
            if command == 'MKD': path.mkdir()
            elif command == 'RNFR': original = path
            elif command == 'RNTO': original.replace(path)
            elif command == 'DELE': path.unlink()
            elif command == 'RMD': path.rmdir()
            else: raise AssertionError(command)
        except OSError:
            if not optional: done('550', 21)
    done('250')
if '--upload-file' in args:
    for local, path in zip(values('--upload-file'), paths):
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(local, path)
        if os.environ.get('TEST_FAIL_UPLOAD') == '1' and path.suffix == '.part':
            print('fixture@password', file=sys.stderr)
            done('426', 18)
        if os.environ.get('TEST_INTERRUPT_UPLOAD') == '1' and path.suffix == '.part':
            os.kill(os.getppid(), signal.SIGINT)
            time.sleep(10)
        print('226', flush=True)
else:
    for path, local in zip(paths, values('--output')):
        shutil.copyfile(path, local)
        print('226', flush=True)
''')
    for command in (fixture_curl, write(commands / 'cmake', '#!/bin/sh\necho "ERROR: publication invoked CMake" >&2\nexit 1\n'),
                    write(commands / 'cpack', '#!/bin/sh\necho "ERROR: publication invoked CPack" >&2\nexit 1\n')):
        command.chmod(0o755)
    previous_page = (site / 'index.html').read_text()
    write(remote / 'index.html', previous_page)

    def with_download_link(page, label, name):
        result, matches = re.subn(r'href="download\.php\?file=[^"]+"(?=>'+ re.escape(label) + r'</a>)',
                                  f'href="download.php?file={name}"', page)
        assert matches == 1
        return result

    deb = artifact.read_bytes()
    release = f'{artifact.stem}-{hashlib.sha256(deb).hexdigest()}.deb'
    parts = site / 'file-parts' / release
    failed = run('bash', str(gui / 'publish_deb.sh'), ok=False)
    assert 'FTP reply 426' in failed.stderr and 'fixture@password' not in failed.stderr + failed.stdout
    assert not list(remote.glob('.publish-download.*'))
    assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == previous_page
    local_current = site / 'file-parts' / ('.current-' + artifact.name)
    remote_current = remote / 'file-parts' / local_current.name
    assert not local_current.exists() and not remote_current.exists()
    assert b''.join(part.read_bytes() for part in sorted(parts.glob('*.part'))) == deb
    manifest = parts / 'manifest.json'
    assert json.loads(manifest.read_text()) == {'size': len(deb), 'parts': len(list(parts.glob('*.part')))}
    ignored = run('git', '-C', str(source.parents[1]), 'check-ignore', 'html/file-parts/' + release + '/manifest.json').stdout
    assert f'html/file-parts/{release}/manifest.json' in ignored
    assert run('git', '-C', str(source.parents[1]), 'check-ignore', 'ftp.txt').stdout.strip() == 'ftp.txt'
    inode = manifest.stat().st_ino
    del environment['TEST_FAIL_UPLOAD']
    published = run('bash', str(gui / 'publish_deb.sh'))
    assert artifact.name in published.stderr and release not in published.stderr
    assert 'Загрузка' in published.stderr and 'Файлы загружены' in published.stderr
    expected_page = with_download_link(previous_page, 'Скачать DEB', artifact.name)
    assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == expected_page
    assert local_current.read_text() == remote_current.read_text() == release
    run('bash', str(gui / 'publish_deb.sh'))
    assert manifest.stat().st_ino == inode and (remote / 'index.html').read_text() == expected_page
    remote_manifest = remote / 'file-parts' / release / 'manifest.json'
    assert remote_manifest.read_bytes() == manifest.read_bytes()
    remote_manifest.write_text('{}\n')
    failed = run('bash', str(gui / 'publish_deb.sh'), ok=False)
    assert 'FTP release already exists with different bytes' in failed.stderr
    assert remote_manifest.read_text() == '{}\n' and (remote / 'index.html').read_text() == expected_page
    remote_manifest.write_bytes(manifest.read_bytes())

    rebuilt_deb = root / 'rebuilt-deb'
    run('dpkg-deb', '-R', str(artifact), str(rebuilt_deb))
    write(rebuilt_deb / 'usr/share/doc/vibechat/replacement.txt', 'fixture package rebuilt with the same version\n')
    run('dpkg-deb', '--build', str(rebuilt_deb), str(artifact))
    rebuilt = artifact.read_bytes()
    replacement = f'{artifact.stem}-{hashlib.sha256(rebuilt).hexdigest()}.deb'
    assert replacement != release
    environment['TEST_FAIL_UPLOAD'] = '1'
    assert 'FTP reply 426' in run('bash', str(gui / 'publish_deb.sh'), ok=False).stderr
    assert local_current.read_text() == remote_current.read_text() == release
    assert (remote / 'index.html').read_text() == expected_page
    del environment['TEST_FAIL_UPLOAD']
    environment['TEST_INTERRUPT_UPLOAD'] = '1'
    interrupted = subprocess.run(['bash', str(gui / 'publish_deb.sh')], env=environment, capture_output=True, text=True, timeout=15)
    del environment['TEST_INTERRUPT_UPLOAD']
    assert interrupted.returncode == 130, interrupted.stdout + interrupted.stderr
    assert 'Публикация прервана' in interrupted.stderr and 'Traceback' not in interrupted.stderr
    assert local_current.read_text() == remote_current.read_text() == release
    assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == expected_page
    assert not list(remote.glob('.publish-download.*'))

    run('bash', str(gui / 'publish_deb.sh'))
    assert local_current.read_text() == remote_current.read_text() == replacement
    assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == expected_page
    assert b''.join(p.read_bytes() for p in sorted(remote_manifest.parent.glob('*.part'))) == deb
    assert b''.join(p.read_bytes() for p in sorted((remote_current.parent / replacement).glob('*.part'))) == rebuilt
    artifact.write_bytes(deb)
    print('PASS: an interrupted upload preserves the current DEB, a completed upload replaces it at the same URL', flush=True)

    exe_publish = site / 'upd_exe.sh'
    exe_name = re.search(r"^EXE_NAME='([^']+)'", exe_publish.read_text(), re.MULTILINE)[1]
    exe = write(site / 'app' / exe_name, 'fixture EXE\n')
    expected_page = with_download_link(expected_page, 'Скачать для Windows', exe.name)
    for contents in ('fixture EXE\n', 'fixture EXE rebuilt with the same version\n'):
        exe.write_text(contents)
        run('sh', str(exe_publish))
        exe_current = remote / 'file-parts' / ('.current-' + exe.name)
        exe_release = f'{exe.stem}-{hashlib.sha256(exe.read_bytes()).hexdigest()}.exe'
        assert exe_current.read_text() == exe_release
        assert (exe_current.parent / exe_release / '000000.part').read_text() == contents
        assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == expected_page
    print('PASS: Windows installer can be replaced at its original URL', flush=True)

    android = repo / 'tools/chatgui-android'
    android.mkdir()
    android_publish = android / 'publish_release.sh'
    shutil.copyfile(source.parent / 'chatgui-android' / android_publish.name, android_publish)
    for command in ('build.sh', 'build_release.sh', 'gradlew'):
        write(android / command, '#!/bin/sh\necho "ERROR: publication invoked Android build" >&2\nexit 1\n').chmod(0o755)
    assert 'Release APK not found' in run('bash', str(android_publish), ok=False).stderr
    apk_file = write(android / 'app/build/outputs/apk/release/app-release.apk', 'fixture release APK\n')
    metadata = {'variantName': 'release', 'elements': [{'outputFile': apk_file.name, 'versionName': '1.2.4'}]}
    apk_metadata = write(apk_file.parent / 'output-metadata.json', json.dumps(metadata))
    write(android / 'app/build.gradle.kts', 'versionName = "9.9.9"\n')
    apk = apk_file.read_bytes()
    apk_release = f'vibe_1.2.4-{hashlib.sha256(apk).hexdigest()}.apk'
    run('bash', str(android_publish))
    apk_name = 'vibe_1.2.4.apk'
    apk_page = with_download_link(expected_page, 'Скачать APK', apk_name)
    assert (site / 'index.html').read_text() == (remote / 'index.html').read_text() == apk_page
    for document_root in (site, remote):
        assert (document_root / 'file-parts' / ('.current-' + apk_name)).read_text() == apk_release
    assert (site / 'file-parts' / apk_release / '000000.part').read_bytes() == apk
    assert (remote / 'file-parts' / apk_release / '000000.part').read_bytes() == apk
    assert not list(apk_file.parent.glob('.publish.*'))
    metadata['variantName'] = 'debug'
    apk_metadata.write_text(json.dumps(metadata))
    assert 'invalid release APK metadata' in run('bash', str(android_publish), ok=False).stderr
    assert (remote / 'index.html').read_text() == apk_page
    print('PASS: Android publication uses the ready APK metadata and updates only the APK link', flush=True)
    (commands / 'cmake').unlink()
    (commands / 'cpack').unlink()
    print('PASS: FTP credentials stay on stdin, published parts are verified on retry and the page changes only after upload', flush=True)


try:
    for relative in ('build_nix.sh', 'package_deb.sh', 'publish_deb.sh', 'installer/linux.cmake', 'installer/deploy_linux.cmake.in',
                     'installer/linux_dependencies.cmake.in',
                     'installer/linux_licenses.py', 'installer/org.utun.vibechat.desktop',
                     'installer/org.utun.vibechat.appstream.xml'):
        target = gui / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / relative, target)
    if site_source.is_dir():
        for relative in ('index.html', 'publish_download.sh', 'upd_exe.sh', 'download.php', 'split_file.py', 'upload_ftp.py', 'file-parts/.htaccess'):
            target = site / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(site_source / relative, target)
    shutil.copyfile(source.parent / 'build_openssl.sh', gui.parent / 'build_openssl.sh')
    (gui / 'fixture-icon.png').write_bytes(base64.b64decode(
        'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jBxkAAAAASUVORK5CYII='))
    for name in ('LICENSE', 'LICENSING', 'THIRD_PARTY_NOTICES'):
        write(gui.parents[1] / name, 'fixture project license\n')
    dependency_log = root / 'dependency-preparation.log'
    write(gui.parent / 'prepare_dependencies.py', '''import pathlib, sys
assert sys.argv[1:4] in (['--only', 'common', '--if-needed'], ['--only', 'rlottie', '--if-needed']), sys.argv
with pathlib.Path(''' + repr(str(dependency_log)) + ''').open('a') as log:
    log.write(sys.argv[2] + '\\n')
''')
    # Локальная rlottie хранит уведомления рядом с исходниками, отдельно от каталога ELF-сборки.
    rlottie = write(gui / 'rlottie_build/librlottie.so.0.2', 'local runtime fixture\n')
    write(gui / 'rlottie_src/COPYING', 'rlottie LGPL notice\n')
    write(gui / 'rlottie_src/licenses/COPYING.MIT', 'bundled MIT notice\n')
    local_manifest = write(root / 'rlottie-runtime.txt', str(rlottie) + '\n')
    run('python3', str(gui / 'installer/linux_licenses.py'), str(local_manifest), str(root / 'rlottie-notices'))
    assert (root / 'rlottie-notices/rlottie/rlottie_src/COPYING').read_text() == 'rlottie LGPL notice\n'
    assert (root / 'rlottie-notices/rlottie/licenses/COPYING.MIT').read_text() == 'bundled MIT notice\n'
    print('PASS: locally built rlottie includes its main and bundled component license notices', flush=True)
    write(runtime / 'LICENSE', 'fixture private runtime license\n')
    write(plugins / 'LICENSE', 'fixture plugin license\n')
    write(gui / 'helper.c', 'int helper(void) { return 20; }\n')
    write(gui / 'fixture.c', 'int helper(void); int fixture(void) { return 22 + helper(); }\n')
    write(gui / 'pluginhelper.c', 'int pluginhelper(void) { return 5; }\n')
    write(gui / 'plugin.c', 'int pluginhelper(void); int plugin_result(void) { return pluginhelper(); }\n')
    for name, file in (('helper', 'helper.c'), ('fixture', 'fixture.c'), ('pluginhelper', 'pluginhelper.c')):
        arguments = ['cc', '-shared', '-fPIC', str(gui / file), '-Wl,-soname,lib' + name + '.so.1']
        if name == 'fixture':
            arguments += ['-L' + str(runtime), '-lhelper', '-Wl,-rpath,' + str(runtime)]
        run(*arguments, '-o', str(runtime / f'lib{name}.so.1'))
        (runtime / f'lib{name}.so').symlink_to(f'lib{name}.so.1')
    required = ('platforms/libqxcb.so', 'platforms/libqoffscreen.so', 'imageformats/libqjpeg.so',
                'imageformats/libqwebp.so', 'tls/libqopensslbackend.so', 'multimedia/libffmpegmediaplugin.so')
    for relative in required:
        target = plugins / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        run('cc', '-shared', '-fPIC', str(gui / 'plugin.c'), '-L' + str(runtime), '-lpluginhelper',
            '-Wl,-rpath,' + str(runtime), '-o', str(target))
    qmake = write(gui / 'qmake', '#!/bin/sh\nprintf "%s\\n" ' + shlex.quote(str(plugins)) + '\n')
    qmake.chmod(0o755)
    write(gui / 'main.c', '''#include <stdio.h>
#include <dlfcn.h>
#include <zlib.h>
int fixture(void);
int main(int argc, char **argv) {
    if (!zlibVersion()) return 3;
    if (argc > 1) {
        void *plugin = dlopen(argv[1], RTLD_NOW);
        if (!plugin) { fprintf(stderr, "%s\\n", dlerror()); return 1; }
        int (*result)(void) = dlsym(plugin, "plugin_result");
        if (!result) return 2;
        printf("%d\\n", result()); dlclose(plugin);
    } else printf("%d\\n", fixture());
    return 0;
}
''')
    write(gui / 'CMakeLists.txt', '''cmake_minimum_required(VERSION 3.21)
project(vibechat VERSION 1.2.3 LANGUAGES C)
file(WRITE "${CMAKE_BINARY_DIR}/chatgui_version.txt" "${PROJECT_VERSION}\\n")
option(CHATGUI_BUILD_DEB "Prepare the DEB" OFF)
option(CHATGUI_BUILD_USER_ARCHIVE "Prepare the user archive" OFF)
add_executable(vibechat main.c)
find_package(ZLIB REQUIRED)
target_link_libraries(vibechat PRIVATE "${CMAKE_SOURCE_DIR}/runtime/libfixture.so.1" dl ZLIB::ZLIB)
set(QT_PACKAGE Qt6)
set(GUI_CAPTURE_ENABLED 1)
set(QT_QMAKE "${CMAKE_SOURCE_DIR}/qmake")
set(CHATGUI_ICON_PNG "${CMAKE_CURRENT_BINARY_DIR}/app_icon.png")
configure_file(fixture-icon.png "${CHATGUI_ICON_PNG}" COPYONLY)
add_custom_target(chatgui_icon_png DEPENDS "${CHATGUI_ICON_PNG}")
set(UTUN_LICENSE_FILES "${CMAKE_SOURCE_DIR}/../../LICENSE" "${CMAKE_SOURCE_DIR}/../../LICENSING"
    "${CMAKE_SOURCE_DIR}/../../THIRD_PARTY_NOTICES")
include(installer/linux.cmake)
''')
    for args in (('--deb', '--asan'), ('--deb', '--debug'), ('--deb', '-j0'), ('--invalid',), ('--deb', '-j')):
        run('bash', str(gui / 'build_nix.sh'), *args, ok=False)
    run('bash', str(gui / 'package_deb.sh'), '--check')
    assert not build.exists(), 'Preflight created build artifacts'
    run('bash', str(gui / 'publish_deb.sh'), ok=False)
    run('bash', str(gui / 'build_nix.sh'), '-j', '2')
    executable = build / 'vibechat'
    compiled_at = executable.stat().st_mtime_ns
    before_package = executable.read_bytes()
    run('bash', str(gui / 'package_deb.sh'), '-j2')
    assert executable.stat().st_mtime_ns == compiled_at and executable.read_bytes() == before_package, 'Packaging relinked the shared Release'
    assert dependency_log.read_text().splitlines() == ['common', 'rlottie'] * 2, 'Desktop build skipped preparation or requested Android'
    artifact, = (build / 'installer').glob('vibechat_1.2.3_*.deb')
    assert not (gui / 'build-deb').exists()
    run('bash', str(gui / 'build_nix.sh'), '-j2')
    assert executable.stat().st_mtime_ns == compiled_at, 'Returning to ordinary build relinked the shared Release'
    print('PASS: ordinary Release and DEB use one executable without relinking in either direction', flush=True)
    assert run('dpkg-deb', '-f', str(artifact), 'Package').stdout.strip() == 'vibechat'
    dependencies = run('dpkg-deb', '-f', str(artifact), 'Depends').stdout
    assert 'libc6' in dependencies and 'libasound2' in dependencies
    assert 'zlib1g' not in dependencies, 'Bundled system library must not also become an APT dependency'
    archive = root / 'payload.tar'
    with archive.open('wb') as stream:
        subprocess.run(['dpkg-deb', '--fsys-tarfile', str(artifact)], stdout=stream, check=True, env=environment)
    with tarfile.open(archive) as payload:
        assert all(member.uid == member.gid == 0 for member in payload), 'DEB files must be owned by root'
    write(build / 'vibechat.cfg', 'PRIVATE CONFIG\n')
    write(build / 'chat_data/chats.db', 'PRIVATE DATABASE\n')
    main_source = gui / 'main.c'
    changed_main = main_source.read_text().replace('} else printf("%d\\n", fixture());', '} else printf("%d\\n", fixture() + 1);')
    assert 'fixture() + 1' in changed_main
    write(main_source, changed_main)
    # Прямая упаковка обязана пересобрать изменённый исходник, а не взять прежний ELF.
    run('bash', str(gui / 'package_deb.sh'))
    stage = root / 'extracted'
    run('dpkg-deb', '-x', str(artifact), str(stage))
    app = stage / 'opt/vibechat'
    assert (stage / 'usr/bin/vibechat').resolve() == app / 'bin/vibechat'
    assert (stage / 'usr/share/applications/org.utun.vibechat.desktop').exists()
    assert (stage / 'usr/share/pixmaps/org.utun.vibechat.png').exists()
    catalog = stage / 'usr/share/swcatalog/xml/org.utun.vibechat.appstream.xml'
    run('appstreamcli', 'validate', '--no-net', str(catalog))
    parsed_catalog = root / 'parsed-appstream.xml'
    run('appstreamcli', 'convert', '--format=xml', str(catalog), str(parsed_catalog))
    data = ET.parse(parsed_catalog).getroot().find('component')
    assert data.findtext('id') == 'org.utun.vibechat'
    assert data.findtext('pkgname') == 'vibechat', 'Discover cannot show a component without a package name'
    assert data.findtext('launchable') == 'org.utun.vibechat.desktop'
    assert (stage / data.findtext('icon').lstrip('/')).is_file()
    print('PASS: AppStream parses the packaged catalog with package vibechat, its launcher and bundled icon', flush=True)
    assert not list(stage.rglob('*.cfg')) and not list(stage.rglob('*.db'))
    assert not list(stage.rglob('*.c')) and not list(stage.rglob('CMakeCache.txt'))
    assert not (stage / 'debian').exists() and not (stage / 'DEBIAN').exists()
    assert (stage / 'usr/share/doc/vibechat/copyright').is_file()
    assert (stage / 'usr/share/doc/vibechat/runtime').is_dir()
    assert list((stage / 'usr/share/doc/vibechat/runtime').rglob('LICENSE'))
    assert '$ORIGIN/../lib' in run('readelf', '-d', str(app / 'bin/vibechat')).stdout
    runtime.rename(gui / 'hidden-runtime')
    assert run(str(app / 'bin/vibechat')).stdout.strip() == '43', 'Direct packaging used a stale executable'
    assert run(str(app / 'bin/vibechat'), str(app / 'plugins/platforms/libqxcb.so')).stdout.strip() == '5'
    (gui / 'hidden-runtime').rename(runtime)
    print('PASS: real DEB rebuilds changed sources, transitive ELF/plugins, relocated runtime, licenses, no private files', flush=True)

    commands = root / 'commands'
    environment['PATH'] = str(commands) + os.pathsep + environment['PATH']

    if site_source.is_dir():
        check_publication(artifact, commands)
    else:
        print('SKIP: website publication fixtures are outside the source archive', flush=True)

    previous_package = artifact.read_bytes()
    plugin = plugins / 'imageformats/libqwebp.so'
    saved_plugin = plugin.read_bytes()
    plugin.unlink()
    failed = run('bash', str(gui / 'package_deb.sh'), ok=False)
    assert 'Required Qt plugin missing' in failed.stderr
    plugin.write_bytes(saved_plugin)
    (runtime / 'libhelper.so.1').rename(runtime / 'missing-helper')
    failed = run('bash', str(gui / 'package_deb.sh'), ok=False)
    assert 'libhelper.so.1' in failed.stderr
    (runtime / 'missing-helper').rename(runtime / 'libhelper.so.1')
    (runtime / 'LICENSE').unlink()
    failed = run('bash', str(gui / 'package_deb.sh'), ok=False)
    assert 'no local license notices' in failed.stderr
    assert artifact.read_bytes() == previous_package, 'Failed packaging replaced the ready package'
    print('PASS: missing plugin, transitive dependency or license rejects packaging; invalid build arguments reject early', flush=True)
    write(runtime / 'LICENSE', 'fixture private runtime license\n')
    write(build / 'vibechat.cfg', 'DEVELOPER PROFILE\n')
    sudo = write(commands / 'sudo', '#!/bin/sh\nprintf "%s\\n" "$*" >> ' + shlex.quote(str(root / 'sudo.log')) + '\n')
    sudo.chmod(0o755)
    run('bash', str(gui / 'build_nix.sh'), '--full', '--installer', '-j2')
    dependency_commands = (root / 'sudo.log').read_text()
    assert 'apt-get update' in dependency_commands and 'apt-get install -y' in dependency_commands
    assert all(name in dependency_commands for name in ('dpkg-dev', 'qt6-multimedia-dev', 'libpipewire-0.3-dev', 'python3', 'appstream'))
    assert (build / 'vibechat.cfg').read_text() == 'DEVELOPER PROFILE\n'
    assert (build / 'chat_data/chats.db').read_text() == 'PRIVATE DATABASE\n'
    print('PASS: --full installs build dependencies through APT (mock sudo); --installer alias preserves developer build/profile', flush=True)
except BaseException:
    print(f'Linux installer test failed; diagnostic files: {root}', flush=True)
    raise
else:
    shutil.rmtree(root)
