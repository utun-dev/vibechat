"""One isolated measurement on an explicitly selected phone. Raw traces require adb root."""

import argparse
import csv
import re
import subprocess
import shlex
import time
import uuid
from pathlib import Path

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("serial")
p.add_argument("out", type=Path)
p.add_argument("route", choices=["direct", "gpu", "upload", "packed", "packed-upload", "writer", "writer-upload", "stripes", "stripes-upload", "stripes-control", "stripes-decode"])
p.add_argument("--stripes", type=int, choices=range(1, 5), default=3)
p.add_argument("camera")
p.add_argument("seconds", type=int)
p.add_argument("--width", type=int, default=1280)
p.add_argument("--height", type=int, default=720)
p.add_argument("--raw60", action="store_true", help="OnePlus 15 front RAW60 stripes")
p.add_argument("--pulse", action="store_true", help="Alternate exposure to check decoded stripe timing")
p.add_argument("--ae", action="store_true")
p.add_argument("--high-speed", action="store_true", help="Camera2 constrained 120 fps, single AVC Surface without preview")
p.add_argument("--encoder-limit", type=int, choices=[30, 60], help="Limit Surface input to MediaCodec in high-speed mode")
p.add_argument("--hz", type=int, default=0)
p.add_argument(
    "--screen",
    choices=[
        "preview-immediate",
        "preview-vsync",
        "decoder-immediate",
        "decoder-vsync",
        "preview-paced",
        "decoder-paced",
        "preview-layer",
        "decoder-layer",
    ],
)
p.add_argument("--early-release", action="store_true")
p.add_argument("--scalar", action="store_true")
p.add_argument("--no-timer", action="store_true")
p.add_argument("--verify-gpu", action="store_true")
p.add_argument("--chart", action="store_true")
p.add_argument("--trace", action="store_true")
p.add_argument("--trace-codec", action="store_true", help="Trace ISP and Qualcomm VIDC input/output events together (adb root)")
p.add_argument("--no-video", action="store_true")
args = p.parse_args()
if min(args.seconds, args.width, args.height) <= 0:
    p.error("Duration and output dimensions must be positive")
if args.pulse and (args.route != "stripes-decode" or args.ae):
    p.error("--pulse requires stripes-decode with manual exposure")
if args.raw60 and not args.route.startswith("stripes"):
    p.error("--raw60 requires stripes")
if args.high_speed and (args.route != "direct" or args.screen):
    p.error("--high-speed requires direct without --screen")
if args.encoder_limit and not args.high_speed:
    p.error("--encoder-limit requires --high-speed")
if args.route != "direct" and (args.width % 4 or args.height % 2):
    p.error("RAW probe needs width divisible by four and even height")
if args.route == "stripes-control" and (not args.verify_gpu or args.stripes < 2):
    p.error("Negative control requires --verify-gpu and multiple stripes")
if args.route.startswith("stripes") and (args.screen or not args.no_video or args.height != 720 or args.width != 1280):
    p.error("Stripe timing requires 1280x720 --no-video without --screen")
args.out.mkdir(parents=True, exist_ok=False)
adb = ["adb", "-s", args.serial]
package = "org.utunlab.cameragpu"


def call(*parts):
    return subprocess.check_output(adb + list(parts), text=True).strip()


def shell(script):
    return call("shell", script)


def sample(load):
    data = shell("""for p in $(pidof org.utunlab.cameragpu cameraserver media.hwcodec media.codec media.swcodec android.hardware.camera.provider@2.4-service_64) $(ps -A -o PID,NAME | awk '/camera.provider|media.c2|hardware.media.c2/{print $1}'); do echo PIDNAME $p $(tr "\\000" " " </proc/$p/cmdline 2>/dev/null); cat /proc/$p/stat 2>/dev/null; done
cat /proc/uptime
cat /sys/class/kgsl/kgsl-3d0/gpubusy 2>/dev/null
cat /sys/class/kgsl/kgsl-3d0/gpuclk 2>/dev/null
dumpsys thermalservice | grep -E 'Thermal Status:|mName=AP,|mName=BAT,' |head -3
true""")
    load.write(str(time.monotonic()) + "\n" + data + "\n\n")
    load.flush()


base = "/sys/kernel/tracing/instances/camgpu_" + uuid.uuid4().hex[:8]
has_trace = False
direct_layer = (args.screen or "").endswith("-layer")
layer_name = None
layer_poll = None
layer_output = None


def start_layer_poll(logs):
    global layer_name, layer_poll, layer_output
    if layer_poll is not None:
        return
    m = re.search(r"DIRECT_LAYER view=([a-f0-9]+)", logs)
    if not m:
        return
    pattern = (
        r"RequestedLayerState\{(" + m[1] + r" SurfaceView\[org\.utunlab\.cameragpu[^}]*?\]\(BLAST\)#\d+) parentId="
    )
    target = re.search(pattern, shell("dumpsys SurfaceFlinger --list"))
    if not target:
        return
    layer_name = target[1]
    command = "while :; do echo POLL; dumpsys SurfaceFlinger --latency " + shlex.quote(layer_name) + "; sleep .18; done"
    layer_output = (args.out / "layer-polls.txt").open("wb")
    layer_poll = subprocess.Popen(adb + ["shell", command], stdout=layer_output)


def finish_layer_poll():
    global layer_poll
    if layer_poll is None:
        return
    layer_poll.terminate()
    layer_poll.wait()
    layer_output.close()
    layer_poll = None
    sf_frames = set()
    for line in (args.out / "layer-polls.txt").read_text().splitlines():
        if not re.fullmatch(r"\s*\d+\s+\d+\s+\d+\s*", line):
            continue
        row = tuple(map(int, line.split()))
        if 0 < row[1] < 2**62 and 0 < row[2] < 2**62:
            sf_frames.add(row)
    with (args.out / "layer.csv").open("w") as f:
        writer = csv.writer(f)
        writer.writerow(["desired_ns", "present_ns", "ready_ns"])
        writer.writerows(sorted(sf_frames, key=lambda r: r[1]))


try:
    if args.trace or args.trace_codec:
        shell("mkdir " + base)
        has_trace = True
        events = ["camera/cam_isp_activated_irq"]
        if args.trace_codec:
            events += ["msm_vidc_events/msm_v4l2_vidc_buffer_event_" + edge for edge in ("start", "end")]
        shell(
            "cd "
            + base
            + " && echo 0 > tracing_on && echo mono > trace_clock && echo 4096 > buffer_size_kb"
            + "".join(" && echo 1 > events/" + event + "/enable" for event in events)
            + " && echo 1 > tracing_on"
        )
    start = shell("date '+%m-%d %T.%3N'")
    call("shell", "am", "force-stop", package)
    call(
        "shell",
        "am",
        "start",
        "-n",
        package + "/.Probe",
        "--es",
        "route",
        args.route,
        "--ez", "pulse", str(args.pulse).lower(),
        "--ez", "raw60", str(args.raw60).lower(),
        "--ei", "stripes", str(args.stripes),
        "--es",
        "camera",
        args.camera,
        "--ei",
        "width",
        str(args.width),
        "--ei",
        "height",
        str(args.height),
        "--ei",
        "seconds",
        str(args.seconds),
        "--ei",
        "hz",
        str(args.hz),
        "--ez",
        "scalar",
        str(args.scalar).lower(),
        "--ez",
        "noTimer",
        str(args.no_timer).lower(),
        "--ez",
        "early",
        str(args.early_release).lower(),
        "--ez",
        "verify",
        str(args.verify_gpu).lower(),
        "--ez",
        "chart",
        str(args.chart).lower(),
        "--ez",
        "video",
        str(not args.no_video).lower(),
        "--ez",
        "manual",
        str(not args.ae).lower(),
        "--ez",
        "highSpeed",
        str(args.high_speed).lower(),
        "--ei",
        "encoderLimit",
        str(args.encoder_limit or 0),
        *(["--es", "screen", args.screen] if args.screen else []),
    )
    deadline = time.monotonic() + args.seconds + 25
    log_lines = {}
    with (args.out / "load.txt").open("w") as load:
        while time.monotonic() < deadline:
            sample(load)
            # At 120 fps verbose vendor output can evict session parameters from logcat before DONE.
            current = call("logcat", "-d", "-T", start, "-v", "time", "CameraGpuProbe:V", "AndroidRuntime:E", "*:S")
            log_lines.update(dict.fromkeys(current.splitlines()))
            logs = "\n".join(log_lines)
            if direct_layer:
                start_layer_poll(logs)
            if "DONE " in logs or "FATAL EXCEPTION" in logs:
                break
            time.sleep(0.65 if direct_layer else 2)
    (args.out / "log.txt").write_text(logs + "\n")
    done = re.search(r"DONE .* encoded=(\d+)", logs)
    if not done or int(done[1]) < 3 or "FAIL " in logs or "FATAL EXCEPTION" in logs:
        diagnostics = call(
            "logcat",
            "-d",
            "-T",
            start,
            "-v",
            "time",
            "CameraGpuProbe:V",
            "Camera3-Device:E",
            "CamX:E",
            "libEGL:E",
            "gralloc:E",
            "AndroidRuntime:E",
            "*:S",
        )
        (args.out / "errors.txt").write_text(diagnostics + "\n")
        raise RuntimeError(logs[-1800:])
    if direct_layer:
        finish_layer_poll()
        if not (args.out / "layer.csv").exists():
            raise RuntimeError("No matching SurfaceFlinger layer")
    for name in (
        (["render.csv"] if args.screen and not direct_layer else [])
        + (["decode.csv"] if (args.screen or "").startswith("decoder") else [])
        + ["packets.csv", "meta.csv", "display.csv"]
        + (["gpu.csv"] if args.route != "direct" else [])
        + ([] if args.no_video else ["video.h264"])
    ):
        with (args.out / name).open("wb") as f:
            subprocess.run(adb + ["exec-out", "run-as", package, "cat", "files/" + name], stdout=f, check=True)
    if (
        args.route != "direct"
        and not subprocess.run(adb + ["shell", "run-as", package, "test", "-f", "files/gpu.csv.profile.csv"]).returncode
    ):
        with (args.out / "profile.csv").open("wb") as f:
            subprocess.run(
                adb + ["exec-out", "run-as", package, "cat", "files/gpu.csv.profile.csv"], stdout=f, check=True
            )
    print(args.out, next(line for line in logs.splitlines() if "DONE " in line), flush=True)
except BaseException:
    call("shell", "am", "force-stop", package)
    raise
finally:
    finish_layer_poll()
    if has_trace:
        try:
            shell("echo 0 > " + base + "/tracing_on")
            with (args.out / "trace.txt").open("wb") as f:
                subprocess.run(adb + ["exec-out", "cat", base + "/trace"], stdout=f, check=True)
        finally:
            shell("rmdir " + base)
