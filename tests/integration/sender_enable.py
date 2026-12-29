#!/usr/bin/env python3
"""IS-05 master_enable of the sender: false stops writing the flow and removes it, true writes it again.

usage: sender_enable.py <mxl-scopes> <mxl-scopes-sample>

After every step IS-05 (active and staged), IS-04, the status API, the metric and the disk must say the same,
and the scope stays ready. Two readers have the flow open: the scope's own input and a second scope. Also:
twice the same, a restart while off, a new output format while off, the domain removed while off.
"""

import http.client
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

BIN, SAMPLE = sys.argv[1:3]
WEB = int(os.environ.get("SENDER_WEB_PORT", "18390"))
READER = WEB + 10
work = tempfile.mkdtemp(prefix="scopes-sender-", dir="/dev/shm")
root = work + "/mxl"
output = root + "/scopes"
failed = []


def call(path, port=WEB, method="GET", body=None):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
            return reply.status, reply.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()
    except OSError:
        return 0, b"{}"


def get(path, port=WEB):
    return json.loads(call(path, port)[1])


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        if check():
            return time.monotonic() - start
        time.sleep(0.02)
    return None


def expect(what, ok, detail=""):
    print(("ok      " if ok else "FAILED  ") + what + ("" if ok else f": {detail}"), flush=True)
    if not ok:
        failed.append(what)


def start(port=WEB, seed="sender-enable", directory=output):
    env = dict(os.environ, MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=directory, SCOPES_STATE_DIR=f"{work}/config-{port}", SCOPES_OUTPUT_RATE="50",
               SCOPES_PREVIEW_MODE="off", NMOS_ENABLE="true", NMOS_REGISTRY_ADDRESS="", NMOS_PORT=str(port + 1000),
               NMOS_SEED=seed, WEB_PORT=str(port), MXL_CLEANUP_ON_EXIT="false")
    process = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
    if wait_for(lambda: call("/readyz", port)[0] == 200, 15) is None:
        expect("ready after the start", False, call("/readyz", port))
    return process


def stop(process):
    process.send_signal(signal.SIGTERM)
    return process.wait(15)


def patch(kind, item, body, port=WEB):
    return call(f"/x-nmos/connection/v1.2/single/{kind}/{item}/staged", port + 1000, "PATCH", {"activation": {"mode": "activate_immediate"}, **body})[0]


def switch(enable):
    return patch("senders", get("/api/v1/info")["sender_id"], {"master_enable": enable})


def staged_from(address, body):
    connection = http.client.HTTPConnection("127.0.0.1", WEB + 1000, timeout=5, source_address=(address, 0))
    connection.request("PATCH", f"/x-nmos/connection/v1.2/single/senders/{get('/api/v1/info')['sender_id']}/staged", json.dumps(body), {"Content-Type": "application/json"})
    status = connection.getresponse().status
    connection.close()
    return status


def on_disk(flow):
    return os.path.exists(f"{output}/{flow}.mxl-flow/data")


def differences(want):
    sender = get("/api/v1/info")["sender_id"]
    active, staged = (get(f"/x-nmos/connection/v1.2/single/senders/{sender}/{name}", WEB + 1000) for name in ("active", "staged"))
    item = get(f"/x-nmos/node/v1.3/senders/{sender}", WEB + 1000)
    if "transport_params" not in active or "transport_params" not in staged or "subscription" not in item:
        return ["the sender is not in NMOS yet"]  # it follows the first flow within about 100 ms
    status = get("/api/v1/output")
    flow = active["transport_params"][0]["mxl_flow_id"]
    said = {"active": active["master_enable"], "staged": staged["master_enable"], "IS-04": item["subscription"]["active"], "disk": on_disk(flow),
            "enabled": status.get("enabled"), "writing": status["writing"],
            "metric": f'mxl_scopes_sender_enabled{{sender="Scopes Out Video"}} {int(want)}\n'.encode() in call("/metrics")[1] and want}
    same = item["flow_id"] == status["flow_id"] == flow and get(f"/x-nmos/node/v1.3/flows/{flow}", WEB + 1000).get("id") == flow
    return [] if same and all(value is want for value in said.values()) else [said, item["flow_id"], status["flow_id"], flow]


def agree(when, want):
    wait_for(lambda: not differences(want), 1)
    expect(when, not differences(want), differences(want))
    expect(f"{when}: ready", call("/readyz")[0] == 200, call("/readyz"))


def frames():
    return get("/api/v1/output")["frames"]


def running(port):
    return get("/api/v1/input", port)["state"] == "running"


def main():
    scope = start()
    reader = start(READER, "sender-reader", root + "/reader")
    try:
        agree("on at the start", True)
        flow = get("/api/v1/output")["flow_id"]
        domain = get("/api/v1/output")["domain_id"]
        for port in (WEB, READER):
            patch("receivers", get("/api/v1/info", port)["receiver_id"],
                  {"sender_id": None, "master_enable": True, "transport_params": [{"mxl_domain_id": domain, "mxl_flow_id": flow}]}, port)
        expect("two readers have the flow", wait_for(lambda: running(WEB) and running(READER), 5) is not None)

        expect("PATCH false", switch(False) == 200)
        agree("off", False)
        before, late = frames(), get("/api/v1/output")["late"]
        picture = call("/api/v1/snapshot.png")
        call("/api/v1/scope", method="PATCH", body={"mode": "vectorscope"})
        expect("the picture goes on while off", picture[0] == 200 and wait_for(lambda: call("/api/v1/snapshot.png")[1] != picture[1], 3) is not None)
        expect("both readers see no signal", wait_for(lambda: not running(WEB) and not running(READER), 3) is not None)
        expect("no frames are counted, none is late", frames() == before and get("/api/v1/output")["late"] == late)
        expect("PATCH false again", switch(False) == 200)
        agree("off twice", False)

        begin = time.monotonic()
        switch(True)
        wait_for(lambda: on_disk(flow) and frames() > before, 3)
        expect("the first grain within 1 s", time.monotonic() - begin < 1, f"{time.monotonic() - begin:.2f} s")
        agree("on again", True)
        expect("the same flow id", get("/api/v1/output")["flow_id"] == flow)
        expect("a reader gets the picture", subprocess.run([SAMPLE, "--domain", output, "--flow", flow, "--width", "1920", "--at", "10,10"],
                                                            capture_output=True, check=False).returncode == 0)
        expect("both readers are back", wait_for(lambda: running(WEB) and running(READER), 3) is not None)

        switch(False)
        agree("off for the format change", False)
        call("/api/v1/config", method="PUT", body={"SCOPES_OUTPUT_FORMAT": "1280x720"})
        expect("a new flow id", wait_for(lambda: get("/api/v1/output")["flow_id"] != flow, 2) is not None)
        agree("off after a new format", False)

        expect("exit 143", stop(scope) == 143, scope.returncode)
        scope = start()
        agree("off after a restart", False)
        os.rename(output, f"{work}/gone")
        begin = time.monotonic()
        switch(True)
        wait_for(lambda: on_disk(get("/api/v1/output")["flow_id"]) and frames() > 0, 3)
        expect("on after the domain was removed, within 1 s", time.monotonic() - begin < 1, f"{time.monotonic() - begin:.2f} s")
        agree("on after the restart", True)
        stop(scope)
        scope = start()
        agree("on after another restart", True)
        later = {"master_enable": False, "activation": {"mode": "activate_scheduled_relative", "requested_time": "2:0"}}
        answers = staged_from("127.0.0.2", later), staged_from("127.0.0.3", {"master_enable": True})
        expect("off is scheduled, another client is refused meanwhile", answers == (202, 423), answers)
        expect("still on until then", get("/api/v1/output")["writing"] and on_disk(get("/api/v1/output")["flow_id"]))
        wait_for(lambda: not get("/api/v1/output")["enabled"], 4)
        agree("off at the scheduled time", False)
        stop(scope)
        with open(work + "/scopes.log") as text:
            lines = [json.loads(line) for line in text if '"sender_enabled"' in line or '"sender_disabled"' in line]
        expect("every change is logged once, with the client", [line["client"] for line in lines] == ["127.0.0.1"] * 4 + ["127.0.0.2"], lines)
    finally:
        for process in (scope, reader):
            if process.poll() is None:
                process.kill()
                process.wait()
        log.close()
        if failed:
            with open(work + "/scopes.log") as text:
                print("".join(text.readlines()[-20:]), file=sys.stderr)
        print("test files left in " + work)
    print(f"failed: {len(failed)}" if failed else "sender enable: ok")
    return 1 if failed else 0


log = open(work + "/scopes.log", "w")
sys.exit(main())
