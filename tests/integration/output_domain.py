#!/usr/bin/env python3
"""The output domain of a running scope: removed, half removed, and shared with its replacement.

usage: output_domain.py <mxl-scopes> <mxl-scopes-sample> [case ...]

Someone removes the domain, or only its domain_def.json, or removes it in the moment the output format
changes: within 3 s it is there again with the same id and grains are read from the flow. A second scope
with the same seed (a replacement that starts before the old one has ended) keeps the domain when the
first one stops with MXL_CLEANUP_ON_EXIT=true; the last one removes it.
A directory with another id, or with another domain below it, is never cleaned up.
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request

BIN, SAMPLE = sys.argv[1:3]
ONLY = sys.argv[3:]
LIMIT_S = 3.0
WEB = int(os.environ.get("DOMAIN_WEB_PORT", "18280"))

work = tempfile.mkdtemp(prefix="scopes-domain-", dir="/dev/shm")
root = work + "/mxl"
domain = root + "/scopes"


def http(port, path, body=None, method="GET"):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, data=body, headers={"Content-Type": "application/json"})
    with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
        return reply.read().decode()


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        try:
            if check():
                return time.monotonic() - start
        except (OSError, ValueError, KeyError):
            pass
        time.sleep(0.02)
    return None


def start(port):
    os.makedirs(f"{work}/config-{port}", exist_ok=True)
    env = dict(os.environ, MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=domain, SCOPES_STATE_DIR=f"{work}/config-{port}", SCOPES_OUTPUT_RATE="50",
               SCOPES_PREVIEW_MODE="off", NMOS_ENABLE="false", NMOS_SEED="domain-test", WEB_PORT=str(port), MXL_CLEANUP_ON_EXIT="true")
    log = open(f"{work}/scopes-{port}.log", "w")
    process = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
    if wait_for(lambda: http(port, "/readyz"), 10) is None:
        raise AssertionError("mxl-scopes is not ready")
    return process


def flow(port):
    return json.loads(http(port, "/api/v1/output"))["flow_id"]


def written(flow_id):
    """A reader that opens the flow by its path now gets a grain that was written after the call."""
    data = f"{domain}/{flow_id}.mxl-flow/data"
    if not os.path.exists(data) or not os.path.exists(domain + "/domain_def.json"):
        return False
    before = head(data)
    time.sleep(0.1)
    return head(data) != before and subprocess.run([SAMPLE, "--domain", domain, "--flow", flow_id, "--width", "640", "--at", "10,10"],
                                                      capture_output=True, check=False).returncode == 0


def head(data):
    with open(data, "rb") as source:
        return source.read(4096)


def away():
    """Removes the domain at once: a rename out of the MXL root."""
    os.rename(domain, f"{work}/gone-{time.time_ns()}")


def domain_id():
    with open(domain + "/domain_def.json") as source:
        return json.load(source)["id"]


def back(name, flow_id, wanted_id):
    took = wait_for(lambda: written(flow_id()) and domain_id() == wanted_id, 8)
    if took is None or took > LIMIT_S:
        raise AssertionError(f"the output is back after {'more than 8' if took is None else round(took, 1)} s")
    print(f"{name}: ok, {took:.1f} s")


def removed(port):
    wanted = domain_id()
    away()
    back("removed", lambda: flow(port), wanted)


def file_removed(port):
    wanted = domain_id()
    os.unlink(domain + "/domain_def.json")
    back("file_removed", lambda: flow(port), wanted)


def removed_at_format_change(port):
    wanted, old = domain_id(), flow(port)
    away()
    http(port, "/api/v1/config", json.dumps({"SCOPES_OUTPUT_FORMAT": "1280x720"}).encode(), "PUT")
    if wait_for(lambda: flow(port) != old, 2) is None:
        raise AssertionError("no new flow after the format change")
    back("removed_at_format_change", lambda: flow(port), wanted)


def foreign(port):
    """A directory prepared with another id, with a dead flow and a domain below it: nothing is removed."""
    kept = [f"{domain}/{name}" for name in ("domain_def.json", "33333333-3333-4333-8333-333333333333.mxl-flow/data", "below/domain_def.json")]
    scopes[port].send_signal(signal.SIGTERM)
    scopes[port].wait(15)
    if os.path.exists(domain):
        raise AssertionError("the scope did not remove its own domain")
    for directory, own in (("another id", False), ("own id, a domain below", True)):
        for path in kept[0 if not own else 2:]:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as out:
                out.write('{"id":"22222222-2222-4222-8222-222222222222","label":"other"}')
        scopes[port] = start(port)
        scopes[port].send_signal(signal.SIGTERM)
        scopes[port].wait(15)
        lost = [path for path in kept[0 if not own else 2:] if not os.path.exists(path)]
        away()
        if lost:
            raise AssertionError(f"{directory}: removed {lost}")
    print("foreign: ok, nothing removed")


def replacement(port):
    """The first scope (port) ends after its replacement has started."""
    second = start(port + 1)
    try:
        flow_id = flow(port + 1)
        inode = os.stat(f"{domain}/{flow_id}.mxl-flow/data").st_ino
        scopes[port].send_signal(signal.SIGTERM)
        if scopes[port].wait(15) != 143:
            raise AssertionError("the first scope did not end with 143")
        for _ in range(20):
            if not written(flow_id) or os.stat(f"{domain}/{flow_id}.mxl-flow/data").st_ino != inode:
                raise AssertionError("the first scope removed the domain of the second")
            time.sleep(0.05)
        print("replacement: ok, the flow went on")
    finally:
        second.send_signal(signal.SIGTERM)
        if second.wait(15) != 143:
            print("the second scope did not end with 143")
    if os.path.exists(domain):
        raise AssertionError("the last scope did not remove the domain")


scopes = {}


def main():
    failed = []
    for number, case in enumerate([removed, file_removed, removed_at_format_change, foreign, replacement]):
        if ONLY and case.__name__ not in ONLY:
            continue
        port = WEB + 2 * number
        try:
            scopes[port] = start(port)
            case(port)
        except AssertionError as problem:
            failed.append(case.__name__)
            print(f"{case.__name__}: FAILED, {problem}")
            with open(f"{work}/scopes-{port}.log") as text:
                print("".join(text.readlines()[-8:]), file=sys.stderr)
        finally:
            if scopes[port].poll() is None:
                scopes[port].send_signal(signal.SIGTERM)
                scopes[port].wait(15)
        sys.stdout.flush()
    print("test files left in " + work)
    if failed:
        print("failed: " + ", ".join(failed))
        return 1
    print("output domain: ok")
    return 0


sys.exit(main())
