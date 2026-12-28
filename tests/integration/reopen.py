#!/usr/bin/env python3
"""A source that pauses, stops, disappears or is re-created must come back by itself.

usage: reopen.py <mxl-scopes> <mxl-scopes-writer> <mxl-scopes-sample> [case ...]

One input routed by IS-05. The source is a flat grey, so the output shows one row of trace at its level.
Every case changes the source and measures how long after the source is back the output shows the trace of
the new level (and no longer the old one), so a state that only stayed does not count. Limit: 3 s. While
the source is away the trace must be gone after SCOPES_HOLD_MS. The cases that replace the flow at once
run again with a long hold time, and all of them with SCOPES_ACCUMULATE=all.
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request

BIN, WRITER, SAMPLE = sys.argv[1:4]
ONLY = sys.argv[4:]
LIMIT_S = 3.0
WEB = int(os.environ.get("REOPEN_WEB_PORT", "18270"))
NMOS = WEB + 1000
DOMAIN_ID = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
OTHER_ID = "cccccccc-cccc-4ccc-8ccc-cccccccccccc"
VIDEO = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"
OTHER_VIDEO = "dddddddd-dddd-4ddd-8ddd-dddddddddddd"
OLD_Y, NEW_Y = 300, 700
WIDTH = 640

work = tempfile.mkdtemp(prefix="scopes-reopen-", dir="/dev/shm")
root = work + "/mxl"
# The directory name of the other domain is the beginning of this one's.
source, other, trash = root + "/cam10", root + "/cam1", work + "/trash"
writers = []


def http(path, body=None, method="GET", port=WEB):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, data=body,
                                     headers={"Content-Type": "application/json"})
    with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
        return reply.read().decode()


def make_domain(path, domain_id, mirror=False):
    os.makedirs(path, exist_ok=True)
    with open(path + "/domain_def.json", "w") as out:
        json.dump({"id": domain_id, "label": "src"} | ({"x-mxl-fabrics-agent": {"mirror": True}} if mirror else {}), out)
    with open(path + "/options.json", "w") as out:
        out.write('{"urn:x-mxl:option:history_duration/v1.0":200000000}')


def write(y, *extra, domain=None, flow=VIDEO):
    size = [] if "--width" in extra else ["--width", "320", "--height", "180"]
    writers.append(subprocess.Popen([WRITER, "--domain", domain or source, "--flow", flow, "--pattern", "flat", "--level", str(y)] + size + list(extra)))
    return writers[-1]


def end(writer, how=signal.SIGKILL):
    writer.send_signal(how)
    writer.wait()


def away(path):
    """Moves a directory out of the MXL root at once (the open files stay readable, as after a delete)."""
    os.makedirs(trash, exist_ok=True)
    os.rename(path, f"{trash}/{time.time_ns()}")


def flow_away():
    path = f"{source}/{VIDEO}.mxl-flow"
    if os.path.exists(path):
        away(path)


def state():
    return json.loads(http("/api/v1/input"))["state"]


def trace(y):
    """The output shows the trace of the flat level y."""
    out = json.loads(http("/api/v1/output"))
    plot = out["plot"]
    row = plot["y"] + plot["height"] - 1 - (y * plot["height"] >> 10)
    result = subprocess.run([SAMPLE, "--domain", root + "/scopes", "--flow", out["flow_id"], "--width", str(WIDTH), "--at", f"{plot['x'] + 101},{row}"],
                            capture_output=True, text=True, check=False)
    return result.returncode == 0 and int(result.stdout) > 400


def shows(y):
    return trace(y) and not trace(NEW_Y if y == OLD_Y else OLD_Y)


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        if check():
            return time.monotonic() - start
        time.sleep(0.02)
    return None


def metric(name):
    return sum(float(line.rsplit(" ", 1)[1]) for line in http("/metrics").splitlines() if line.split("{")[0].split(" ")[0] == "mxl_scopes_" + name)


def switches():
    with open(work + "/scopes.log") as text:
        return text.read().count("input_other_domain")


def route(enable, domain_id=DOMAIN_ID, flow=VIDEO):
    receiver = json.loads(http("/api/v1/info"))["receiver_id"]
    http(f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", json.dumps({
        "sender_id": None, "master_enable": enable, "activation": {"mode": "activate_immediate"},
        "transport_params": [{"mxl_domain_id": domain_id, "mxl_flow_id": flow}]}).encode(), "PATCH", NMOS)


def gone(seconds, hold_ms):
    """The source is away: after the hold time the trace is gone and the input says so."""
    time.sleep(hold_ms / 1000 + 0.7)
    if state() not in ("no_signal", "waiting") or trace(OLD_Y):
        raise AssertionError(f"source away, but state {state()}, trace {trace(OLD_Y)}")
    time.sleep(max(0.0, seconds - hold_ms / 1000 - 0.7))


# Each case gets the running writer (level OLD_Y) and returns once the source with the returned level is back.
def pause(writer, hold_ms):
    writer.send_signal(signal.SIGSTOP)
    gone(5, hold_ms)
    writer.send_signal(signal.SIGCONT)
    return OLD_Y


def deleted(writer, hold_ms):
    end(writer, signal.SIGTERM)
    flow_away()
    gone(5, hold_ms)
    write(NEW_Y)
    return NEW_Y


def replaced(writer, hold_ms, *extra):
    """A new flow at once: the head of the old one stands still."""
    end(writer)
    flow_away()
    write(NEW_Y, *extra)
    return NEW_Y


def replaced_slower(writer, hold_ms):
    return replaced(writer, hold_ms, "--rate", "25")


def replaced_raster(writer, hold_ms):
    return replaced(writer, hold_ms, "--width", "640", "--height", "360")


def replaced_interlaced(writer, hold_ms):
    return replaced(writer, hold_ms, "--rate", "25", "--interlace", "tff")


def replaced_after_invalid(writer, hold_ms):
    """The last grain of the old flow is invalid (flag set)."""
    end(writer)
    flow_away()
    last = write(OLD_Y, "--valid-grains", "50")
    time.sleep(1.5)
    return replaced(last, hold_ms)


def refused(writer, hold_ms):
    """Replaced by a flow the scope refuses (wider than 3840): FORMAT, then a good one."""
    end(writer)
    flow_away()
    bad = write(OLD_Y, "--width", "3888", "--height", "64")
    if wait_for(lambda: state() == "format_mismatch", LIMIT_S) is None:
        raise AssertionError(f"the raster is not refused: {state()}")
    return replaced(bad, hold_ms)


def killed(writer, hold_ms):
    end(writer)
    gone(5, hold_ms)
    write(NEW_Y)
    return NEW_Y


def domain_gone(writer, hold_ms, seconds=5):
    end(writer)
    away(source)
    gone(seconds, hold_ms)
    make_domain(source, DOMAIN_ID)
    write(NEW_Y)
    return NEW_Y


def domain_gone_long(writer, hold_ms):
    return domain_gone(writer, hold_ms, 9)


def renamed(writer, hold_ms):
    """As a mirror is rebuilt: the new flow is complete and running before it is moved into place."""
    make_domain(work + "/next", OTHER_ID)
    write(NEW_Y, domain=work + "/next")
    time.sleep(0.5)
    end(writer)
    flow_away()
    os.rename(f"{work}/next/{VIDEO}.mxl-flow", f"{source}/{VIDEO}.mxl-flow")
    return NEW_Y


def same_activation(writer, hold_ms):
    """An unchanged IS-05 activation right after the flow was replaced."""
    y = replaced(writer, hold_ms)
    route(True)
    return y


def off_on(writer, hold_ms):
    route(False)
    if wait_for(lambda: state() == "not_routed" and not trace(OLD_Y), 2) is None:
        raise AssertionError("master_enable false did not stop the input")
    route(True)
    return OLD_Y


def other_domain(writer, hold_ms):
    """A re-route to a domain whose directory name is the beginning of the current one's."""
    make_domain(other, OTHER_ID)
    write(NEW_Y, domain=other, flow=OTHER_VIDEO)
    time.sleep(0.5)
    route(True, OTHER_ID, OTHER_VIDEO)
    return NEW_Y


def late_source(writer, hold_ms):
    """Routed to a flow that was never there and appears after 9 s."""
    make_domain(other, OTHER_ID)
    route(True, OTHER_ID, OTHER_VIDEO)
    time.sleep(9)
    if state() != "waiting" or trace(OLD_Y):
        raise AssertionError(f"no source, but state {state()}")
    write(NEW_Y, domain=other, flow=OTHER_VIDEO)
    return NEW_Y


def moved_to_mirror(writer, hold_ms):
    """The writer is killed, its files stay; the flow goes on in a mirror with the same domain id."""
    end(writer)
    make_domain(other, DOMAIN_ID, mirror=True)
    write(NEW_Y, domain=other)
    return NEW_Y


def moved_from_mirror(writer, hold_ms):
    """The other way round: the input reads a mirror whose writer is killed, the flow goes on in the origin."""
    make_domain(source, DOMAIN_ID, mirror=True)
    end(writer)
    make_domain(other, DOMAIN_ID)
    write(NEW_Y, domain=other)
    return NEW_Y


def there_and_back(writer, hold_ms):
    """To the mirror and back to the origin, where the files of the first writer still are."""
    moved_to_mirror(writer, hold_ms)
    if wait_for(lambda: shows(NEW_Y), LIMIT_S) is None:
        raise AssertionError("the mirror is not shown")
    end(writers[-1])
    time.sleep(hold_ms / 1000 + 3)
    if state() != "no_signal" or trace(NEW_Y):
        raise AssertionError(f"no flow is alive, but state {state()}")
    write(OLD_Y)
    return OLD_Y


def two_dead(writer, hold_ms):
    """Dead files in both directories: NO SIGNAL without a break and no swapping, then the mirror starts again."""
    make_domain(other, DOMAIN_ID, mirror=True)
    second = write(OLD_Y, domain=other)
    time.sleep(0.5)
    end(writer)
    end(second)
    time.sleep(hold_ms / 1000 + 1.5)
    swaps = switches()
    until = time.monotonic() + 5
    while time.monotonic() < until:
        if state() != "no_signal" or trace(OLD_Y):
            raise AssertionError(f"both flows are dead, but state {state()}, trace {trace(OLD_Y)}")
    if switches() != swaps:
        raise AssertionError(f"{switches() - swaps} swaps between two dead copies")
    write(NEW_Y, domain=other)
    return NEW_Y


def copied(writer, hold_ms):
    """The flow's files are a copy made by another tool: nobody writes them, and MXL calls them invalid at every read."""
    end(writer)
    shutil.copytree(f"{source}/{VIDEO}.mxl-flow", work + "/copy")
    flow_away()
    os.rename(work + "/copy", f"{source}/{VIDEO}.mxl-flow")
    gone(0, hold_ms)
    before = metric("input_resyncs_total")
    time.sleep(5)
    opened = metric("input_resyncs_total") - before
    if opened > 4:
        raise AssertionError(f"opened {opened:.0f} times in 5 s")


def copied_replaced(writer, hold_ms):
    copied(writer, hold_ms)
    flow_away()
    write(NEW_Y)
    return NEW_Y


def copied_mirror(writer, hold_ms):
    copied(writer, hold_ms)
    make_domain(other, DOMAIN_ID, mirror=True)
    write(NEW_Y, domain=other)
    return NEW_Y


def dead_flow(writer, hold_ms):
    """Routed to a flow whose writer was killed long ago: its last picture never shows as a running input."""
    route(False)
    make_domain(other, OTHER_ID)
    dead = write(OLD_Y, domain=other, flow=OTHER_VIDEO)
    time.sleep(0.5)
    end(dead)
    time.sleep(1.5)
    route(True, OTHER_ID, OTHER_VIDEO)
    seen = wait_for(lambda: state() == "running" or trace(OLD_Y), 1.5)
    if seen is not None:
        raise AssertionError(f"the last picture of a dead flow is shown, state {state()}")
    write(NEW_Y, domain=other, flow=OTHER_VIDEO)
    return NEW_Y


AT_ONCE = [replaced, replaced_slower, replaced_raster, replaced_interlaced, replaced_after_invalid, renamed, same_activation]
CASES = [pause, deleted] + AT_ONCE + [refused, killed, domain_gone, domain_gone_long, off_on, other_domain, late_source, moved_to_mirror, moved_from_mirror, there_and_back, two_dead, copied_replaced, copied_mirror, dead_flow]


def stop_writers():
    for writer in writers:
        if writer.poll() is None:
            writer.send_signal(signal.SIGCONT)
            end(writer)
    writers.clear()


def reset():
    """The source as every case expects it: running at OLD_Y and shown."""
    stop_writers()
    for path in (source, other, work + "/next"):
        if os.path.exists(path):
            away(path)
    make_domain(source, DOMAIN_ID)
    route(False)
    route(True)


def run(name, hold_ms, accumulate, cases):
    """One scope with these settings through the cases; the names of the failed ones."""
    make_domain(source, DOMAIN_ID)
    env = dict(os.environ, MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=root + "/scopes", SCOPES_STATE_DIR=work + "/config",
               SCOPES_OUTPUT_FORMAT="640x360", SCOPES_OUTPUT_RATE="50", SCOPES_UPDATE_RATE="25", SCOPES_PREVIEW_MODE="off",
               SCOPES_HOLD_MS=str(hold_ms), SCOPES_ACCUMULATE=accumulate, NMOS_ENABLE="true", NMOS_REGISTRY_ADDRESS="",
               NMOS_PORT=str(NMOS), NMOS_SEED="reopen", WEB_PORT=str(WEB), MXL_CLEANUP_ON_EXIT="true")
    failed = []
    log = open(work + "/scopes.log", "w")
    scope = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
    try:
        def alive():
            try:
                return http("/livez")
            except OSError:
                return False
        if wait_for(alive, 10) is None:
            raise AssertionError("mxl-scopes did not start")
        for case in cases:
            if ONLY and case.__name__ not in ONLY:
                continue
            title = f"{case.__name__} ({name})"
            reset()
            writer = write(OLD_Y)
            try:
                if wait_for(lambda: shows(OLD_Y), 10) is None:
                    raise AssertionError("the source is not shown before the case")
                before = metric("input_resyncs_total")
                want = case(writer, hold_ms)
                back = wait_for(lambda: shows(want) and state() == "running", 12)
                if back is None or back > LIMIT_S:
                    raise AssertionError(f"trace back after {'more than 12' if back is None else round(back, 1)} s, state {state()}")
                time.sleep(0.5)
                if not shows(want) or state() != "running":
                    raise AssertionError("the trace did not stay")
                print(f"{title}: ok, {back:.1f} s, resyncs +{metric('input_resyncs_total') - before:.0f}")
            except AssertionError as problem:
                failed.append(title)
                print(f"{title}: FAILED, {problem}")
            sys.stdout.flush()
        if scope.poll() is not None:
            failed.append(f"mxl-scopes ended with {scope.returncode}")
        else:
            scope.send_signal(signal.SIGTERM)
            if scope.wait(15) != 143:
                failed.append(f"exit code {scope.returncode} after SIGTERM")
    finally:
        if scope.poll() is None:
            scope.kill()
        stop_writers()
        log.close()
        if failed:
            with open(work + "/scopes.log") as text:
                print("".join(text.readlines()[-30:]), file=sys.stderr)
    return failed


def main():
    failed = run("hold 1 s", 1000, "latest", CASES) + run("hold 5 s", 5000, "latest", AT_ONCE + [moved_to_mirror]) + run("accumulate all", 1000, "all", AT_ONCE)
    print("test files left in " + work)
    if failed:
        print("failed: " + ", ".join(failed))
        return 1
    print("reopen: ok")
    return 0


sys.exit(main())
