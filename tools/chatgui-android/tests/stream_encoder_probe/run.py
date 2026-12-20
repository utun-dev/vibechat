#!/usr/bin/env python3
"""Сравнить Surface encoder целого кадра и полос с ручными KEY без установки APK."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial")
    parser.add_argument("--sdk", type=Path, default=os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT"))
    parser.add_argument("--output", type=Path, help="Куда сохранить логи и битстримы (по умолчанию временная директория)")
    parser.add_argument("--codecs", nargs="+", choices=["h264", "hevc", "vp9", "av1"], default=["h264"])
    parser.add_argument("--lanes", nargs="+", type=int, choices=range(1, 5), default=[4])
    parser.add_argument("--fps", nargs="+", type=int, choices=[30, 60], default=[30, 60])
    parser.add_argument("--modes", nargs="+", choices=["direct", "frame", "serial", "pipelined"], default=["direct", "frame", "serial", "pipelined"])
    parser.add_argument("--bitrate", type=int, default=2_000_000, help="Общий запрошенный битрейт всех полос")
    args = parser.parse_args()
    project = Path(__file__).resolve().parents[2]
    sdk = args.sdk
    if sdk is None:
        properties = project / "local.properties"
        if properties.exists():
            sdk = next((Path(line.split("=", 1)[1]) for line in properties.read_text().splitlines() if line.startswith("sdk.dir=")), None)
    android = sdk / "platforms/android-36/android.jar" if sdk else None
    versions = sorted((sdk / "build-tools").glob("*/d8"), key=lambda p: tuple(int(n) for n in p.parent.name.split("."))) if sdk else []
    if not android or not android.is_file() or not versions or args.bitrate <= 0:
        parser.error("Требуются Android SDK 36, d8 и положительный битрейт")

    adb = ["adb", "-s", args.serial]
    output = args.output or Path(tempfile.mkdtemp(prefix="utun-stream-encoder-"))
    output.mkdir(parents=True, exist_ok=True)
    print(f"Results: {output.resolve()}", flush=True)
    remote = subprocess.check_output(adb + ["shell", "mktemp -d /data/local/tmp/utun-stream-encoder.XXXXXX"], text=True).strip()
    passed = True

    def run(*cmd):
        subprocess.run([str(x) for x in cmd], check=True, timeout=30)

    try:
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            run("javac", "-cp", android, "-d", work, Path(__file__).with_name("StreamEncoderProbe.java"))
            jar = work / "probe.jar"
            run(versions[-1], "--lib", android, "--min-api", 29, "--output", jar, *sorted(work.glob("*.class")))
            run(*adb, "push", jar, remote + "/probe.jar")
            for fps in args.fps:
                modes = [(mode, codec, n) for codec in args.codecs for mode in args.modes
                         for n in ([1] if mode in {"direct", "frame"} else args.lanes)]
                for mode, codec, n in modes:
                    name = f"{codec}-{mode}-{n}-{fps}"
                    command = f"CLASSPATH={remote}/probe.jar app_process {remote} StreamEncoderProbe {mode} {fps} {args.bitrate} {remote}/{name} {codec} {n}"
                    with (output / (name + ".log")).open("w") as log:
                        try:
                            subprocess.run(adb + ["shell", command], stdout=log, stderr=subprocess.STDOUT, check=True, timeout=30)
                        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as e:
                            print(f"FAIL {name}: {e}", flush=True)
                            passed = False
                            continue
                    for line in (output / (name + ".log")).read_text().splitlines():
                        if "STREAM_PROBE RESULT" in line:
                            print(line, flush=True)
                    counts = []
                    ext = "ivf" if codec in {"vp9", "av1"} else codec
                    for s in range(n):
                        file = output / f"{name}-{s}.{ext}"
                        run(*adb, "pull", f"{remote}/{file.name}", file)
                        result = subprocess.check_output(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_frames", "-show_entries",
                                                          "frame=pict_type", "-of", "json", str(file)], text=True, timeout=30)
                        types = [x.get("pict_type") for x in json.loads(result)["frames"]]
                        counts.append(f"s{s}={len(types)} frames,{types.count('B')} B,{file.stat().st_size} bytes")
                        passed &= len(types) == 120 and set(types) <= {"I", "P"}
                    print(f"BITSTREAM {name} " + " | ".join(counts), flush=True)
    finally:
        if remote.startswith("/data/local/tmp/utun-stream-encoder."):
            subprocess.run(adb + ["shell", "rm", "-r", remote], check=False, timeout=10)
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
