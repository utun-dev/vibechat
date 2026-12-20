#!/usr/bin/env python3
"""Собирает и упаковывает VibeChat OBS bridge под Linux или Windows без установки в OBS."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


PROJECT = Path(__file__).resolve().parent
WINDOWS = sys.platform == "win32"
PLATFORM = "windows" if WINDOWS else "linux"


def run(stage, command):
    print(f"OBS bridge: {stage}", flush=True)
    try:
        subprocess.run(command, check=True)
    except subprocess.CalledProcessError as error:
        raise RuntimeError(f"{stage} завершилась с кодом {error.returncode}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, help="префикс OBS SDK с CMake-пакетами libobs и obs-frontend-api")
    parser.add_argument("--build-dir", type=Path, default=PROJECT / "build" / PLATFORM, help="каталог сборки CMake")
    parser.add_argument("--output-dir", type=Path, help="каталог архива, по умолчанию <build-dir>/dist")
    parser.add_argument("-j", "--jobs", type=int, help="число параллельных задач CMake")
    parser.add_argument("-D", dest="definitions", action="append", default=[], metavar="VAR=VALUE", help="параметр CMake")
    args = parser.parse_args()
    if not WINDOWS and not sys.platform.startswith("linux"):
        parser.error("скрипт рассчитан на Linux и Windows")
    if args.jobs is not None and args.jobs < 1:
        parser.error("--jobs должно быть больше нуля")
    if any(not value.partition("=")[0] or "=" not in value for value in args.definitions):
        parser.error("-D ожидает VAR=VALUE")

    build = args.build_dir.expanduser().resolve()
    output = args.output_dir.expanduser().resolve() if args.output_dir else build / "dist"
    configure = ["cmake", "-S", str(PROJECT), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release"]
    if args.sdk:
        sdk = args.sdk.expanduser().resolve()
        if not sdk.is_dir():
            parser.error(f"каталог OBS SDK не найден: {sdk}")
        # При другом SDK не оставляем пути, найденные CMake в предыдущей сборке.
        for key in ("libobs_DIR", "obs-frontend-api_DIR", "SIMDe_INCLUDE_DIR", "OBS_INCLUDE_DIR", "OBS_LIBRARY", "OBS_FRONTEND_LIBRARY"):
            configure.append(f"-U{key}")
        configure.append(f"-DCMAKE_PREFIX_PATH={sdk}")
    generator = os.environ.get("CMAKE_GENERATOR", "")
    if WINDOWS and not (build / "CMakeCache.txt").is_file() and (not generator or generator.startswith("Visual Studio")):
        configure += ["-A", "x64"]
    configure.extend(f"-D{value}" for value in args.definitions)

    compile_cmd = ["cmake", "--build", str(build), "--config", "Release", "--target", "vibechat-obs"]
    if args.jobs:
        compile_cmd += ["--parallel", str(args.jobs)]
    plugin = Path("obs-plugins/64bit/vibechat-obs.dll" if WINDOWS else "vibechat-obs/bin/64bit/vibechat-obs.so")
    try:
        run("конфигурация CMake", configure)
        run("сборка Release", compile_cmd)
        output.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".obs-bridge-", dir=output) as temp:
            stage = Path(temp) / "package"
            run("подготовка пакета", ["cmake", "--install", str(build), "--config", "Release", "--prefix", str(stage)])
            if not (stage / plugin).is_file():
                raise RuntimeError(f"в пакете нет собранного модуля {plugin}")
            docs = stage if WINDOWS else stage / "vibechat-obs"
            shutil.copyfile(PROJECT / "README.md", docs / "README.md")
            shutil.copyfile(PROJECT.parent.parent / "LICENSE", docs / "LICENSE")
            archive = Path(shutil.make_archive(str(Path(temp) / f"vibechat-obs-{PLATFORM}"), "zip" if WINDOWS else "gztar", stage))
            archive.replace(output / archive.name)
        print(f"OBS bridge: готов {output / archive.name}", flush=True)
    except (OSError, RuntimeError) as error:
        print(f"OBS bridge: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
