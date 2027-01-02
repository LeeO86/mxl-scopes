#!/usr/bin/env python3
"""Files and clients that do not follow the rules: the scope goes on and comes back by itself.

usage: limits.py <mxl-scopes> <mxl-scopes-writer> [case ...]

values: a running flow gets a flow_def.json with a wrong raster, or one that is no JSON or larger than 64 KiB:
the input says format_mismatch. With the right file again, under the same flow id, it runs within 3 s.
domains: other domains below the MXL root with such a domain_def.json do not disturb a new route.
history: a source with 1 grain of history gives no picture, says why and takes little CPU; with 2 or 3 it runs,
and so it does when SCOPES_INPUT_OFFSET_GRAINS is longer than the history.
idle: 1200 idle connections to the NMOS port and 300 to the web port, the probes answer.
"""

import json
import os
import resource
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

BIN, WRITER = sys.argv[1:3]
ONLY = sys.argv[3:]
LIMIT_S = 3.0
WEB = int(os.environ.get("LIMITS_WEB_PORT", "18310"))
NMOS = WEB + 1000
DOMAIN_ID = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
VIDEO = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"

work = tempfile.mkdtemp(prefix="scopes-limits-", dir="/dev/shm")
root = work + "/mxl"
source = root + "/cam"
writers = []


def http(path, body=None, method="GET", port=WEB):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, data=body, headers={"Content-Type": "application/json"})
    with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
        return reply.read().decode()


def status():
    view = json.loads(http("/api/v1/input"))
    return view["state"], view["reason"]


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        try:
            if check():
                return time.monotonic() - start
        except OSError:
            pass
        time.sleep(0.02)
    return None


def expect(what, seconds, check):
    took = wait_for(check, seconds)
    if took is None:
        raise AssertionError(f"{what}: not within {seconds} s, {status()}")
    return took


def running():
    """New grains arrive, and the raster is the right one."""
    view = json.loads(http("/api/v1/input"))
    time.sleep(0.2)
    after = json.loads(http("/api/v1/input"))
    return after["state"] == "running" and (after["width"], after["height"]) == (1920, 1080) and after["grains"] > view["grains"]


def route(enable):
    receiver = json.loads(http("/api/v1/info"))["receiver_id"]
    http(f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", json.dumps({
        "sender_id": None, "master_enable": enable, "activation": {"mode": "activate_immediate"},
        "transport_params": [{"mxl_domain_id": DOMAIN_ID, "mxl_flow_id": VIDEO}]}).encode(), "PATCH", NMOS)


def stop_writers():
    for writer in writers:
        writer.send_signal(signal.SIGTERM)
        writer.wait()
    writers.clear()


def start_source(history_ms=200, *extra):
    """A new flow with this history, routed."""
    route(False)
    stop_writers()
    if os.path.exists(source):
        os.rename(source, f"{work}/old-{time.time_ns()}")
    os.makedirs(source)
    write(source + "/domain_def.json", json.dumps({"id": DOMAIN_ID, "label": "src"}))
    write(source + "/options.json", json.dumps({"urn:x-mxl:option:history_duration/v1.0": history_ms * 1_000_000}))
    writers.append(subprocess.Popen([WRITER, "--domain", source, "--flow", VIDEO] + list(extra)))
    wait_for(lambda: os.path.exists(f"{source}/{VIDEO}.mxl-flow/data"), 5)
    route(True)


def write(path, text):
    """In one step, as MXL does it."""
    with open(path + ".new", "w", encoding="utf-8") as out:
        out.write(text)
    os.rename(path + ".new", path)


def cpu_seconds(pid):
    with open(f"/proc/{pid}/stat", encoding="utf-8") as text:
        fields = text.read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def values(scope):
    start_source()
    expect("the source runs", 10, running)
    file = f"{source}/{VIDEO}.mxl-flow/flow_def.json"
    with open(file, encoding="utf-8") as text:
        good = text.read()
    bad = {f"{key} {value}": json.dumps(json.loads(good) | {key: "VALUE"}).replace('"VALUE"', value)
           for key in ("frame_width", "frame_height") for value in ("0", "-1", "1.5", "2147483647", "1e300", "1e999", '"1920"')}
    bad["no JSON"] = good[:-20]
    bad["larger than 64 KiB"] = json.dumps(json.loads(good) | {"label": "x" * 70000})
    slowest = 0.0
    for name, text in bad.items():
        write(file, text)
        expect(f"{name}: refused", LIMIT_S, lambda: status()[0] == "format_mismatch")
        write(file, good)
        slowest = max(slowest, expect(f"{name}: runs again with the right file", LIMIT_S, running))
    print(f"values: ok, {len(bad)} files, back after at most {slowest:.1f} s")


def domains(scope):
    for number, text in enumerate(('{"id":1e999}', '{"id":"x","a":[-1e999]}', '{"id":"y","label":"' + "x" * 70000 + '"}', "[" * 1000, "")):
        os.makedirs(f"{root}/other{number}")
        write(f"{root}/other{number}/domain_def.json", text)
    start_source()
    expect("the source runs", LIMIT_S, running)
    print("domains: ok")


def history(scope):
    start_source(20)
    expect("1 grain: the reason", LIMIT_S, lambda: status() == ("waiting", "history_too_short"))
    before = cpu_seconds(scope.pid)
    time.sleep(3)
    load = (cpu_seconds(scope.pid) - before) / 3
    if load > 0.5:
        raise AssertionError(f"1 grain of history: {load:.2f} CPU")
    for milliseconds, offset, extra in ((40, 0, ()), (60, 0, ()), (60, 0, ("--rate", "25", "--interlace", "tff")), (200, 30, ())):
        http("/api/v1/scope", json.dumps({"input_offset_grains": offset}).encode(), "PATCH")
        start_source(milliseconds, *extra)
        expect(f"{milliseconds} ms of history, offset {offset} {extra}", LIMIT_S, running)
        updates = json.loads(http("/api/v1/status"))["renderer"]["updates"]
        expect(f"{milliseconds} ms of history, offset {offset} {extra}: the picture is updated", LIMIT_S, lambda: json.loads(http("/api/v1/status"))["renderer"]["updates"] > updates + 10)
    print(f"history: ok, {load:.2f} CPU with 1 grain")


def idle(scope):
    resource.setrlimit(resource.RLIMIT_NOFILE, (resource.getrlimit(resource.RLIMIT_NOFILE)[1],) * 2)
    clients = [socket.create_connection(("127.0.0.1", NMOS), 5) for _ in range(1200)] + [socket.create_connection(("127.0.0.1", WEB), 5) for _ in range(300)]
    try:
        slowest = 0.0
        for path in ("/livez", "/readyz") * 5:
            start = time.monotonic()
            http(path)
            slowest = max(slowest, time.monotonic() - start)
        if slowest > 1:
            raise AssertionError(f"a probe took {slowest:.1f} s")
        print(f"idle: ok, slowest probe {slowest:.2f} s")
    finally:
        for client in clients:
            client.close()


def main():
    os.makedirs(root)
    env = dict(os.environ, MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=root + "/scopes", SCOPES_STATE_DIR=work + "/config", SCOPES_OUTPUT_FORMAT="640x360",
               SCOPES_OUTPUT_RATE="50", SCOPES_PREVIEW_MODE="off", NMOS_ENABLE="true", NMOS_REGISTRY_ADDRESS="", NMOS_PORT=str(NMOS), NMOS_SEED="limits",
               WEB_PORT=str(WEB), MXL_CLEANUP_ON_EXIT="true")
    failed = []
    for case in (values, domains, history, idle):
        if ONLY and case.__name__ not in ONLY:
            continue
        with open(f"{work}/scopes-{case.__name__}.log", "w", encoding="utf-8") as log:
            # The usual limit of open files in a container.
            scope = subprocess.Popen(["/bin/sh", "-c", f"ulimit -Sn 1024; exec {BIN}"], env=env, stdout=log, stderr=log)
        try:
            if wait_for(lambda: http("/readyz"), 10) is None:
                raise AssertionError("mxl-scopes is not ready")
            case(scope)
            http("/livez")
        except (AssertionError, OSError) as problem:
            failed.append(case.__name__)
            print(f"{case.__name__}: FAILED, {problem}, process {'runs' if scope.poll() is None else f'ended with {scope.returncode}'}")
        stop_writers()
        if scope.poll() is None:
            scope.send_signal(signal.SIGTERM)
            if scope.wait(15) != 143:
                failed.append(f"exit code {scope.returncode}")
        sys.stdout.flush()
    print("test files left in " + work)
    if failed:
        print("failed: " + ", ".join(failed))
        return 1
    print("limits: ok")
    return 0


sys.exit(main())
