#!/usr/bin/env python3
"""Report native capability flags for an explicitly chosen X11 application."""
import argparse
import json
import os
from pathlib import Path
import select
import subprocess
import time


def request(helper, operation):
    helper.stdin.write(json.dumps({"operation": operation}).encode() + b"\n")
    deadline = time.monotonic() + 3
    reply = bytearray()
    while len(reply) < 8192:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([helper.stdout], [], [], remaining)[0]:
            break
        chunk = helper.stdout.read(8192 - len(reply))
        if not chunk:
            break
        reply.extend(chunk)
        if reply.endswith(b"\n"):
            return json.loads(reply)
    raise RuntimeError("The native helper did not return a complete metadata reply.")


def summarize(first, last, witness, executable):
    if first.get("text") or last.get("text"):
        raise RuntimeError("The native helper returned unexpected text.")
    matched = Path(last.get("app", "")).name == executable
    stable = matched and bool(last.get("id")) and (
        first.get("app"), first.get("id")) == (last.get("app"), last.get("id"))
    result = {"applicationDetected": matched, "sameFieldObserved": stable}
    if stable:
        for name in ("known", "plain", "focused", "editable", "password", "locked"):
            result[name] = last.get(name) is True
        result["inputMethodTarget"] = bool(witness.get("window")) and (
            witness.get("app"), witness.get("field")) == (last["app"], last["id"])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("appdir", type=Path, help="Path to Reword.AppDir")
    parser.add_argument("executable", help="Target executable basename")
    parser.add_argument("--delay", type=int, choices=range(0, 16), default=4,
                        help="Seconds to focus the test field")
    args = parser.parse_args()
    if Path(args.executable).name != args.executable or not args.executable:
        parser.error("Use an executable basename.")
    if os.environ.get("XDG_SESSION_TYPE") != "x11" or not os.environ.get("DISPLAY"):
        parser.error("Run inside the X11 desktop being tested.")
    root = args.appdir.resolve()
    binary = root / "usr/bin/reword-native-helper"
    if not binary.is_file() or not os.access(binary, os.X_OK):
        parser.error("The AppDir does not contain an executable native helper.")
    try:
        bus = subprocess.run([
            "gdbus", "call", "--session", "--timeout", "2", "--dest", "org.a11y.Bus",
            "--object-path", "/org/a11y/bus", "--method", "org.freedesktop.DBus.Properties.Get",
            "org.a11y.Status", "IsEnabled",
        ], capture_output=True, timeout=3, check=False)
    except (OSError, subprocess.TimeoutExpired):
        parser.error("Could not check the desktop accessibility service.")
    if bus.returncode or bus.stdout.strip() != b"(<true>,)":
        parser.error("Desktop accessibility must already be enabled.")
    if args.delay:
        print("Focus the test field now.", flush=True)
        time.sleep(args.delay)
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "usr/lib"))
    with subprocess.Popen([binary], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, bufsize=0) as helper:
        try:
            first = request(helper, "inspect")["field"]
            witness = request(helper, "input-method-target")
            last = request(helper, "inspect")["field"]
            print(json.dumps(summarize(first, last, witness, args.executable), indent=2))
        except (OSError, ValueError, KeyError, RuntimeError):
            parser.exit(1, "The native helper could not complete the metadata probe.\n")
        finally:
            helper.stdin.close()
            try:
                helper.wait(timeout=2)
            except subprocess.TimeoutExpired:
                helper.kill()


if __name__ == "__main__":
    main()
