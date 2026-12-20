#!/usr/bin/env python3
"""Run production APK media workers on a device without replacing the installed app."""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import zipfile


def main():
    project = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", help="adb serial of the test device")
    parser.add_argument("--sdk", type=Path, default=os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT"))
    parser.add_argument("--apk", type=Path, default=project / "app/build/outputs/apk/debug/app-debug.apk")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--fast-only", action="store_true", help="Test hardware AVC callbacks without initializing audio routing")
    mode.add_argument("--stripes", action="store_true", help="Test decoders and GPU composition with rotation")
    mode.add_argument("--desktop-lc3", type=Path, metavar="TEST_STREAM_PUBLISH",
                      help="Also exchange synthetic stereo LC3plus packets with desktop test_stream_publish")
    parser.add_argument("--lanes", type=int, choices=range(1, 5), default=4, help="Number of stripes")
    parser.add_argument("--buffered", action="store_true", help="Check HardwareBuffer before SurfaceControl submission (API 33+)")
    parser.add_argument("--codec", choices=["H264", "H265", "VP9", "AV1"], default="H264")
    parser.add_argument("--allow-cpu", action="store_true", help="Allow software decoding when hardware is unavailable")
    args = parser.parse_args()
    if (args.buffered or args.lanes != 4) and not args.stripes:
        parser.error("--buffered and --lanes require --stripes")
    sdk = args.sdk
    if sdk is None:
        properties = project / "local.properties"
        if properties.exists():
            for line in properties.read_text().splitlines():
                if line.startswith("sdk.dir="):
                    sdk = Path(line.split("=", 1)[1])
    if sdk is None or not args.apk.is_file():
        parser.error("Build assembleDebug first and specify --sdk or sdk.dir in local.properties")
    android = sdk / "platforms/android-36/android.jar"
    versions = sorted((sdk / "build-tools").glob("*/d8"), key=lambda p: tuple(int(n) for n in p.parent.name.split(".")))
    if not android.is_file() or not versions:
        parser.error("Android API 36 and build-tools with d8 are required")
    adb = ["adb", "-s", args.serial]

    def run(*command):
        subprocess.run([str(part) for part in command], check=True)

    with tempfile.TemporaryDirectory(prefix="utun-stream-worker-smoke-") as directory:
        work = Path(directory)
        if args.desktop_lc3:
            desktop = [str(args.desktop_lc3.resolve()), "lc3Stereo"]
            env = dict(os.environ, UTUN_TEST_LC3_DIR=str(work), QT_QPA_PLATFORM="offscreen")
            subprocess.run(desktop, env=env, check=True)
        classes = work / "classes"
        classes.mkdir()
        run("javac", "-cp", android, "-d", classes, Path(__file__).with_name("StreamWorkerSmoke.java"))
        jar = work / "smoke.jar"
        run(versions[-1], "--lib", android, "--min-api", "26", "--output", jar, *sorted(classes.glob("*.class")))
        frame = work / "key.h264"
        run("ffmpeg", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i", "color=size=640x480:rate=30:color=blue",
            "-frames:v", "1", "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
            "-x264-params", "repeat-headers=1", "-f", "h264", frame)
        stripes = []
        if args.stripes:
            bounds = [((720 * i // args.lanes + 7) // 16) * 16 for i in range(args.lanes)] + [720]
            for i in range(args.lanes):
                height = bounds[i+1] - bounds[i]
                color = ("red", "green", "blue", "yellow")[i]
                encoder, fmt, options = {
                    "H264": ("libx264", "h264", ["-preset", "ultrafast", "-tune", "zerolatency", "-x264-params", "repeat-headers=1:aud=1"]),
                    "H265": ("libx265", "hevc", ["-preset", "ultrafast", "-tune", "zerolatency", "-forced-idr", "1",
                            "-x265-params", "pools=none:log-level=error:open-gop=0:repeat-headers=1:aud=1"]),
                    "VP9": ("libvpx-vp9", "ivf", ["-deadline", "realtime", "-lag-in-frames", "0", "-cpu-used", "8"]),
                    "AV1": ("libaom-av1", "ivf", ["-usage", "realtime", "-lag-in-frames", "0", "-cpu-used", "8"]),
                }[args.codec]
                stripe = work / f"stripe-{i}.{fmt}"
                keys = [n for n in range(32) if n % 8 in (0, i + 2)]
                force = "expr:" + "+".join(f"eq(n,{n})" for n in keys[1:])
                # Код номера кадра дублируется в каждой полосе, вплоть до её границ.
                bars = ",".join(f"drawbox=x={32 + i*96}:w=80:h=ih:c=white:t=fill:enable='mod(floor(n/{1 << i}),2)'" for i in range(5))
                pattern = f"color=size=1280x{height}:rate=30:color={color},drawbox=x=0:w=512:h=ih:c=black:t=fill,{bars}"
                run("ffmpeg", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i", pattern,
                    "-frames:v", "32", "-c:v", encoder, *options, "-g", "600", "-bf", "0",
                    "-force_key_frames", force, "-f", fmt, stripe)
                packets = json.loads(subprocess.check_output(["ffprobe", "-loglevel", "error", "-show_packets",
                    "-show_entries", "packet=pos,size,flags", "-of", "json", str(stripe)]))["packets"]
                if len(packets) != 32 or [j for j, p in enumerate(packets) if "K" in p["flags"]] != keys:
                    raise RuntimeError(f"Unexpected {args.codec} KEY sequence for stripe {i}")
                raw = stripe.read_bytes()
                with stripe.open("wb") as out:
                    for p in packets:
                        start = int(p["pos"]) + (12 if fmt == "ivf" else 0)
                        size = int(p["size"])
                        out.write(size.to_bytes(4, "big") + raw[start:start+size])
                stripes.append(stripe)
        abi = subprocess.check_output(adb + ["shell", "getprop", "ro.product.cpu.abi"], text=True).strip()
        libraries = []
        with zipfile.ZipFile(args.apk) as apk:
            for name in apk.namelist():
                if name.startswith(f"lib/{abi}/") and name.endswith(".so"):
                    target = work / Path(name).name
                    target.write_bytes(apk.read(name))
                    libraries.append(target)
        if not libraries:
            parser.error(f"APK has no native libraries for {abi}")
        remote = subprocess.check_output(adb + ["shell", "mktemp -d /data/local/tmp/utun-stream-worker.XXXXXX"], text=True).strip()
        try:
            run(*adb, "push", jar, frame, *stripes, *libraries, remote + "/")
            run(*adb, "push", args.apk, remote + "/app.apk")
            if args.desktop_lc3:
                run(*adb, "push", work / "desktop.lc3", remote + "/")
            command = [f"CLASSPATH={remote}/smoke.jar:{remote}/app.apk", "app_process",
                       f"-Djava.library.path={remote}", remote, "StreamWorkerSmoke", remote + "/key.h264"]
            if args.fast_only:
                command.append("fast")
            if args.stripes:
                command.extend(["stripes", args.codec, str(not args.allow_cpu), str(args.buffered), *(f"{remote}/{p.name}" for p in stripes)])
            print(f"Testing {args.lanes} {args.codec} decoders and GPU composition" if args.stripes else "Testing real hardware AVC callbacks" if args.fast_only else
                  "Testing MediaCodec, LC3plus and Opus, 500ms video stall, EOF and reset. AudioTrack plays silence.", flush=True)
            run(*adb, "shell", " ".join(shlex.quote(part) for part in command))
            if args.desktop_lc3:
                run(*adb, "pull", remote + "/android.lc3", work / "android.lc3")
                subprocess.run(desktop, env=env, check=True)
        finally:
            if remote.startswith("/data/local/tmp/utun-stream-worker."):
                subprocess.run(adb + ["shell", "rm", "-r", remote], check=False, timeout=10)


if __name__ == "__main__":
    main()
