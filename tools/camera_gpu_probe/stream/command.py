#!/usr/bin/env python3
"""Передать одну команду активной Android instrumentation через каталог её отдельного тестового профиля."""
import argparse
import shlex
import subprocess
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("serial")
parser.add_argument("command", nargs="+", help="ready, quiet, source, hide, show, view, stop, channels, join, quit")
args = parser.parse_args()
prefix = ["adb", "-s", args.serial, "shell", "run-as", "com.utun.stripeprobe", "sh", "-c"]


def run(script, **kwargs):
    return subprocess.run([*prefix, shlex.quote(script)], **kwargs)


if args.command == ["ready"]:
    run("cat files/test-ready", check=True)
else:
    run("rm -f files/test-response && cat > files/test-command.tmp && mv files/test-command.tmp files/test-command",
        input=" ".join(args.command).encode(), check=True)
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        reply = run("cat files/test-response 2>/dev/null", capture_output=True, text=True)
        if reply.returncode == 0:
            print(reply.stdout)
            raise SystemExit(1 if reply.stdout.startswith("error:") else 0)
        time.sleep(0.1)
    parser.exit(1, "Нет ответа от instrumentation за 20 секунд. Проверьте adb logcat -s StripeProbe.\n")
