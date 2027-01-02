#!/usr/bin/env python3
"""Readiness against the registry, and IS-04 and IS-05 that say the same.

usage: nmos_state.py <mxl-scopes> [ignored ...]

/readyz: 503 with a reason until the node was registered once, 200 from then on, also while the registry
is away (nmos_registered false, nmos_registry_up 0) and after it came back empty. Then the output format
changes: flow, source and sender on IS-04, the sender on IS-05 and the flow on disk must agree. The same
ids come back after a restart.
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

BIN = sys.argv[1]
WEB = int(os.environ.get("NMOS_STATE_WEB_PORT", "18290"))
NMOS, REGISTRY = WEB + 1000, WEB + 2000
HERE = os.path.dirname(os.path.abspath(__file__))
work = tempfile.mkdtemp(prefix="scopes-nmos-", dir="/dev/shm")
root = work + "/mxl"
failed = []


def http(path, port=WEB, method="GET", body=None):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
            return reply.status, reply.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode()
    except OSError:
        return 0, ""


def node(path):
    return json.loads(http("/x-nmos/node/v1.3/" + path, NMOS)[1])


def connection(path):
    return json.loads(http("/x-nmos/connection/v1.2/single/" + path, NMOS)[1])


def wait_for(check, seconds):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if check():
            return True
        time.sleep(0.1)
    return False


def expect(what, ok, detail=""):
    print(("ok      " if ok else "FAILED  ") + what + ("" if ok else f": {detail}"))
    sys.stdout.flush()
    if not ok:
        failed.append(what)


def start_registry():
    return subprocess.Popen([sys.executable, HERE + "/registry_stub.py", str(REGISTRY)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def start(log):
    env = dict(os.environ, MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=root + "/scopes", SCOPES_STATE_DIR=work + "/config",
               SCOPES_PREVIEW_MODE="off", NMOS_ENABLE="true", NMOS_REGISTRY_ADDRESS="127.0.0.1",
               NMOS_REGISTRY_PORT=str(REGISTRY), NMOS_PORT=str(NMOS), NMOS_SEED="nmos-state", NMOS_TAGS='{"urn:x-example:site":["a","b"]}',
               WEB_PORT=str(WEB), MXL_CLEANUP_ON_EXIT="true")
    return subprocess.Popen([BIN], env=env, stdout=log, stderr=log)


def metric(name):
    for line in http("/metrics")[1].splitlines():
        if line.startswith("mxl_scopes_" + name + " "):
            return float(line.split()[-1])
    return None


def ids():
    return {kind: sorted(item["id"] for item in node(kind) if item) for kind in ("devices", "sources", "flows", "senders", "receivers")} | {"node": node("self")["id"]}


def agree(when, raster, rate):
    """The sender: IS-04 flow, source and sender, IS-05 and the flow on disk."""
    sender = node("senders")[0]
    active, staged = (connection(f"senders/{sender['id']}/{name}") for name in ("active", "staged"))
    allowed = connection(f"senders/{sender['id']}/constraints")[0]
    flow = active["transport_params"][0]["mxl_flow_id"]
    expect(f"{when}: IS-04 sender names the active flow", sender["flow_id"] == flow, f"{sender['flow_id']} != {flow}")
    expect(f"{when}: IS-05 staged and constraints name it", staged["transport_params"][0]["mxl_flow_id"] == flow and allowed["mxl_flow_id"].get("enum") == [flow],
           f"{staged['transport_params'][0]}, {allowed}")
    flows = node("flows")
    expect(f"{when}: no empty entry in the IS-04 lists", None not in flows, flows)
    flows = [item for item in flows if item is not None]
    expect(f"{when}: one IS-04 flow, with the format",
           [item["id"] for item in flows] == [flow] and (flows[0]["frame_width"], flows[0]["frame_height"]) == raster and flows[0]["grain_rate"]["numerator"] == rate,
           [(item["id"], item["frame_width"], item["frame_height"], item["grain_rate"]) for item in flows])
    source = node("sources")[0]
    expect(f"{when}: IS-04 source has the rate", source["grain_rate"]["numerator"] == rate, source["grain_rate"])
    with open(f"{root}/scopes/{flow}.mxl-flow/flow_def.json") as text:
        disk = json.load(text)
    expect(f"{when}: the flow on disk", (disk["frame_width"], disk["frame_height"], disk["grain_rate"]["numerator"]) == (*raster, rate), disk)
    return sender["id"], flow


def change(raster, rate):
    answer = http("/api/v1/config", method="PUT", body={"SCOPES_OUTPUT_FORMAT": raster, "SCOPES_OUTPUT_RATE": str(rate)})
    expect(f"{raster} at {rate} is taken", answer[0] == 200, answer)
    time.sleep(2)


def main():
    os.makedirs(root)
    log = open(work + "/scopes.log", "w")
    registry = None
    scope = start(log)
    try:
        expect("starts without a registry", wait_for(lambda: http("/livez")[0] == 200, 10))
        time.sleep(2)
        status, body = http("/readyz")
        expect("not ready before the first registration, with the reason", status == 503 and json.loads(body).get("reason") == "not_registered", f"{status} {body}")
        registry = start_registry()
        expect("ready once registered", wait_for(lambda: http("/readyz")[0] == 200, 30), http("/readyz"))
        expect("nmos_registered true", json.loads(http("/readyz")[1]).get("nmos_registered") is True, http("/readyz"))

        registry.kill()
        registry.wait()
        expect("nmos_registry_up goes to 0", wait_for(lambda: metric("nmos_registry_up") == 0, 10))
        status, body = http("/readyz")
        expect("stays ready while the registry is away", status == 200 and json.loads(body).get("nmos_registered") is False, f"{status} {body}")
        registry = start_registry()
        expect("registers again with an empty registry", wait_for(lambda: metric("nmos_registry_up") == 1, 40))

        tag = "urn:x-example:site"
        expect("NMOS_TAGS on node and device", node("self")["tags"].get(tag) == ["a", "b"] and node("devices")[0]["tags"].get(tag) == ["a", "b"])
        json.loads(http("/widgets")[1])

        first = ids()
        agree("start", (1920, 1080), 50)
        change("1280x720", 25)
        sender, flow = agree("new format", (1280, 720), 25)
        expect("the registry has the new flow", wait_for(lambda: json.loads(http(f"/x-nmos/query/v1.3/senders/{sender}", REGISTRY + 1)[1] or "{}").get("flow_id") == flow, 10))
        change("1920x1080", 50)
        agree("back again", (1920, 1080), 50)
        before = connection(f"senders/{sender}/active")["transport_params"]
        for value, enable in ((None, False), (None, True), ("auto", False), ("auto", True)):
            status, body = http(f"/x-nmos/connection/v1.2/single/senders/{sender}/staged", NMOS, "PATCH",
                                {"master_enable": enable, "activation": {"mode": "activate_immediate"},
                                 "transport_params": [{"mxl_domain_id": value, "mxl_flow_id": value}]})
            after = connection(f"senders/{sender}/active")
            expect(f"sender: {json.dumps(value)} is the flow it writes, master_enable {enable}",
                   status == 200 and (after["master_enable"], after["transport_params"]) == (enable, before), f"{status} {before} -> {after}")

        receiver = node("receivers")[0]["id"]
        for enable in (True, False):
            http(f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", NMOS, "PATCH",
                 {"sender_id": None, "master_enable": enable, "activation": {"mode": "activate_immediate"},
                  "transport_params": [{"mxl_domain_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "mxl_flow_id": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"}]})
            time.sleep(1)
            seen = node(f"receivers/{receiver}")["subscription"]["active"], connection(f"receivers/{receiver}/active")["master_enable"]
            expect(f"receiver without a sender id, master_enable {enable}: IS-04 and IS-05 agree", seen == (enable, enable), seen)

        # The NMOS tab of the web UI is a page of the web port: the browser asks first, then sends the PATCH.
        path, page = f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", f"http://127.0.0.1:{WEB}"
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        asked = urllib.request.Request(f"http://127.0.0.1:{NMOS}{path}", method="OPTIONS", headers={
            "Origin": page, "Access-Control-Request-Method": "PATCH", "Access-Control-Request-Headers": "content-type"})
        sent = urllib.request.Request(f"http://127.0.0.1:{NMOS}{path}", method="PATCH", headers={"Origin": page, "Content-Type": "application/json"},
                                      data=b'{"master_enable":false,"activation":{"mode":"activate_immediate"}}')
        with opener.open(asked, timeout=5) as reply:
            allow = {name: reply.headers.get("Access-Control-Allow-" + name, "") for name in ("Origin", "Methods", "Headers")}
        expect("NMOS port: a page may send a PATCH with Content-Type",
               allow["Origin"] in ("*", page) and "PATCH" in allow["Methods"] and "content-type" in allow["Headers"].lower(), allow)
        with opener.open(sent, timeout=5) as reply:
            expect("NMOS port: the PATCH of a page is taken and it can read the answer",
                   reply.status == 200 and reply.headers.get("Access-Control-Allow-Origin") in ("*", page), (reply.status, dict(reply.headers)))

        # Killed: the registry keeps the old record. The new process is ready only after its own registration.
        scope.kill()
        scope.wait()
        registry.send_signal(signal.SIGSTOP)
        scope = start(log)
        wait_for(lambda: http("/livez")[0] == 200, 10)
        registry.send_signal(signal.SIGCONT)
        expect("ready after a kill and a restart", wait_for(lambda: http("/readyz")[0] == 200, 30), http("/readyz"))
        again = ids()
        expect("the same ids after a restart", again == first, f"{first} -> {again}")
        scope.send_signal(signal.SIGTERM)
        expect("exit 143 after SIGTERM", scope.wait(15) == 143, scope.returncode)
        expect("the node left the registry", http(f"/x-nmos/query/v1.3/nodes/{first['node']}", REGISTRY + 1)[0] == 404)
    finally:
        for process in (scope, registry):
            if process is not None and process.poll() is None:
                process.kill()
                process.wait()
        log.close()
        if failed:
            with open(work + "/scopes.log") as text:
                print("".join(text.readlines()[-20:]), file=sys.stderr)
        print("test files left in " + work)
    if failed:
        print(f"failed: {len(failed)}")
        return 1
    print("nmos state: ok")
    return 0


sys.exit(main())
