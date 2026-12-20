#!/usr/bin/env python3
"""Собрать и запустить аппаратный стенд AEC отдельно от VibeChat."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys


PROJECT = Path(__file__).resolve().parent
ROOT = PROJECT.parents[1]
WINDOWS = sys.platform == "win32"
PLATFORM = "windows" if WINDOWS else "linux"
CONFIG = "Release"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=PROJECT / "build" / PLATFORM, help="каталог сборки CMake")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1), help="число параллельных задач")
    parser.add_argument("--generator", help="генератор CMake")
    parser.add_argument("--test", action="store_true", help="собрать и запустить проверки без звуковой карты")
    webrtc = parser.add_mutually_exclusive_group()
    webrtc.add_argument("--with-webrtc", action="store_true", help="собрать WebRTC (по умолчанию)")
    webrtc.add_argument("--without-webrtc", action="store_true", help="не собирать WebRTC")
    parser.add_argument("--without-localvqe", action="store_true", help="не собирать LocalVQE")
    parser.add_argument("--no-run", action="store_true", help="не открывать окно после сборки и проверок")
    parser.add_argument("app_args", nargs=argparse.REMAINDER, metavar="-- [аргументы стенда]")
    args = parser.parse_args()
    if not WINDOWS and not sys.platform.startswith("linux"):
        parser.error("скрипт рассчитан на Linux и Windows")
    if args.jobs < 1:
        parser.error("--jobs должно быть больше нуля")

    app_args = args.app_args[1:] if args.app_args[:1] == ["--"] else args.app_args
    with_webrtc = not args.without_webrtc
    build = args.build_dir.expanduser().resolve()
    checks = "ON" if args.test else "OFF"
    configure = ["cmake", "-S", str(PROJECT), "-B", str(build), f"-DCMAKE_BUILD_TYPE={CONFIG}", f"-DAEC_TEST_CHECKS={checks}"]
    configure += [f"-DAEC_TEST_WEBRTC={'ON' if with_webrtc else 'OFF'}",
                  f"-DAEC_TEST_LOCALVQE={'OFF' if args.without_localvqe else 'ON'}"]
    generator = args.generator
    if WINDOWS and not generator and not os.environ.get("CMAKE_GENERATOR") and not (build / "CMakeCache.txt").is_file():
        if shutil.which("ninja"):
            generator = "Ninja"
        elif shutil.which("mingw32-make"):
            generator = "MinGW Makefiles"
    if generator:
        configure += ["-G", generator]
    compile_cmd = ["cmake", "--build", str(build), "--config", CONFIG, "--parallel", str(args.jobs)]
    if not args.test:
        compile_cmd += ["--target", "aec_hardware_test"]

    try:
        subprocess.run([sys.executable, str(ROOT / "tools" / "prepare_dependencies.py"), "--only", "common", "--if-needed"], check=True)
        subprocess.run(configure, check=True)
        subprocess.run(compile_cmd, check=True)
        name = "aec_hardware_test.exe" if WINDOWS else "aec_hardware_test"
        executable = next((path for path in (build / name, build / CONFIG / name) if path.is_file()), None)
        if executable is None:
            raise FileNotFoundError(f"не найден {name} в {build}")
        print(f"AEC: собран {executable}", flush=True)
        if args.test:
            subprocess.run(["ctest", "--test-dir", str(build), "-C", CONFIG, "--output-on-failure"], check=True)
        if not args.no_run:
            mp3 = min((path for path in Path.cwd().iterdir() if path.suffix.casefold() == ".mp3" and path.is_file()),
                      key=lambda path: (path.name.casefold(), path.name), default=None)
            command = [str(executable)]
            if mp3:
                print(f"AEC: запускаю с MP3 {mp3.name}", flush=True)
                command.append(str(mp3))
            else:
                print("AEC: в текущем каталоге нет MP3, выберите дорожку в окне", flush=True)
            subprocess.run(command + app_args, check=True)
    except KeyboardInterrupt:
        return 130
    except (OSError, subprocess.CalledProcessError) as error:
        print(f"AEC: ошибка: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
