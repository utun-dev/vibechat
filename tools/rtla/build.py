#!/usr/bin/env python3
"""Сборка RTLA Release и установка готового VST3 в каталог пользователя или DAW."""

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


def install_dir():
    if not WINDOWS:
        return Path.home() / ".vst"
    common = os.environ.get("CommonProgramW6432") or os.environ.get("CommonProgramFiles")
    if not common:
        raise ValueError("CommonProgramFiles не задан. Укажи --install-dir.")
    return Path(common) / "VST3"


def install_bundle(bundle, destination):
    # Оба переименования на одном диске. Загруженный модуль не перезаписывается на месте.
    source = bundle.resolve()
    destination = destination.resolve()
    if source == destination or source in destination.parents:
        raise ValueError(f"Каталог установки не может быть внутри исходного плагина: {destination}")
    target = destination / bundle.name
    if source == target.resolve():
        print(f"RTLA: сборка уже находится в {target}", flush=True)
        return

    destination.mkdir(parents=True, exist_ok=True)
    stage_root = destination
    if WINDOWS and destination.parent.stat().st_dev == destination.stat().st_dev:
        # Windows может удерживать старый модуль даже после замены. Не оставляем его в дереве, которое сканирует DAW.
        stage_root = destination.parent
    try:
        stage = Path(tempfile.mkdtemp(prefix=".rtla-install-", dir=stage_root))
    except PermissionError:
        if stage_root == destination:
            raise
        stage = Path(tempfile.mkdtemp(prefix=".rtla-install-", dir=destination))
    prepared = stage / "new"
    backup = stage / "previous"
    keep_backup = False
    try:
        shutil.copytree(bundle, prepared)
        if target.exists() or target.is_symlink():
            target.rename(backup)
        try:
            prepared.rename(target)
        except OSError:
            if backup.exists() or backup.is_symlink():
                try:
                    backup.rename(target)
                except OSError as error:
                    keep_backup = True
                    raise OSError(f"Не удалось вернуть предыдущий плагин в {target}. Копия осталась в {backup}") from error
            raise
    finally:
        if not keep_backup:
            try:
                shutil.rmtree(stage)
            except OSError as error:
                print(f"RTLA: не удалось очистить {stage}: {error}", file=sys.stderr)
    print(f"RTLA: установлен {target}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, help="распакованный VST3 SDK с подмодулями")
    parser.add_argument("--build-dir", type=Path, default=PROJECT / "build" / PLATFORM, help="каталог сборки CMake")
    parser.add_argument("--install-dir", type=Path, help="каталог для RTLA.vst3 вместо системного значения по умолчанию")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1), help="число параллельных задач сборки")
    args = parser.parse_args()
    if not WINDOWS and not sys.platform.startswith("linux"):
        parser.error("скрипт рассчитан на Linux и Windows")
    if args.jobs < 1:
        parser.error("--jobs должно быть больше нуля")

    build = args.build_dir.expanduser().resolve()
    cached = (build / "CMakeCache.txt").is_file()
    sdk = args.sdk or os.environ.get("VST3_SDK_ROOT")
    if not sdk and not cached:
        sdk = Path.home() / "dev" / "vst3sdk"
        if not sdk.is_dir():
            parser.error("для первой сборки укажи --sdk или VST3_SDK_ROOT")

    configure = ["cmake", "-S", str(PROJECT), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release"]
    if sdk:
        configure.append(f"-DVST3_SDK_ROOT={Path(sdk).expanduser().resolve()}")
    if WINDOWS and not cached and not os.environ.get("CMAKE_GENERATOR"):
        configure += ["-G", "Visual Studio 17 2022", "-A", "x64"]

    try:
        destination = args.install_dir.expanduser().resolve() if args.install_dir else install_dir()
        subprocess.run(configure, check=True)
        subprocess.run(["cmake", "--build", str(build), "--config", "Release", "--target", "RTLA", "--parallel", str(args.jobs)], check=True)
        bundle = PROJECT / "vst3" / PLATFORM / "Release" / "RTLA.vst3"
        print(f"RTLA: собран {bundle}", flush=True)
        install_bundle(bundle, destination)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"RTLA: ошибка: {error}", file=sys.stderr)
        if WINDOWS and isinstance(error, PermissionError):
            print("Для записи в Program Files запусти скрипт от администратора. Если плагин загружен, закрой DAW.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
