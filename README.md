# mxl-scopes

Video scopes for MXL: a media function that reads one MXL video flow and writes a waveform monitor (luma, YCbCr and RGB parades and overlays) or a vectorscope as an ordinary MXL video flow. The multiviewer or any other MXL function can show it, keyed over the picture if wanted. Operators also see it in a browser and on operator screens.

Part of [mxl-stack](https://github.com/LeeO86/mxl-stack), a collection of open-source MXL media functions with Docker Compose and Kubernetes examples.

![mxl-scopes: RGB parade of colour bars](docs/images/web-ui.png)

**Status: 1.6.0 (M0–M4).** Every stage-1 mode (luma waveform, YCbCr, RGB and yRGB parades, RGB and YCbCr overlays) and the vectorscope run end to end: MXL in, MXL out (with a key if wanted), NMOS, REST, metrics with the measurements, a web page with a snapshot; strip workers share the work over several cores. A WebRTC preview, a Vue UI and an operator-screen widget show it in the browser. Release notes: [CHANGELOG.md](CHANGELOG.md). CPU per mode: [docs/performance.md](docs/performance.md). What differs from the specification today is listed under "Deviations" in [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md). Read [SPECIFICATION.md](SPECIFICATION.md) for the design.

## At a glance

- C++20, one process per scope, one video input per instance.
- Input `video/v210` (or `v210a`), BT.709, up to 3840×2160.
- Output `video/v210`, or `video/v210a` with a key for overlays, default 1920×1080 at the input rate.
- Modes: `luma`, `ycbcr-parade`, `rgb-parade`, `rgb-overlay`, `ycbcr-overlay`, `vectorscope` (from 1.3; live, the output flow id stays). Later: `luma-chroma`, HDR.
- Trace colours: green, white, amber, or `picture`: each point in the colour of the picture samples in it (luma waveform and vectorscope, from 1.3).
- Configurable update rate (`frame`, or 1–60 Hz) and reduced sampling, to save CPU.
- CPU engine with AVX-512, AVX2 and a scalar reference, bit-exact; a CUDA backend can be added later.
- NMOS IS-04/IS-05 with BCP-007-03; web UI and REST; `/livez`, `/readyz`, `/metrics`; the `scope` widget; WebRTC preview through the platform's preview contract.

## Ports

| Port | Setting | Default |
| --- | --- | --- |
| Web UI, REST, probes, metrics, widgets | `WEB_PORT` | 8170 |
| NMOS Node and Connection APIs | `NMOS_PORT` | 3322 (+1 reserved) |
| Built-in MediaMTX RTSP / WHEP / HLS / ICE (only without `PREVIEW_PUBLISH_URL`) | `MEDIAMTX_*_PORT` | 8574 / 8579 / 8578 / 8279 |

## Settings

Environment > `SCOPES_CONFIG_FILE` (flat JSON, else `<SCOPES_STATE_DIR>/config.json`) > defaults. All keys and their meaning: SPECIFICATION §8. 

| Key | Default | |
| --- | --- | --- |
| `SCOPES_MODE` | `luma` | `luma`, `ycbcr-parade`, `rgb-parade`, `yrgb-parade`, `rgb-overlay`, `ycbcr-overlay`, `vectorscope`, live (`luma-chroma` exits 78) |
| `SCOPES_LAYOUT`, `SCOPES_SPLIT_RATIO` | `single`, 67 | live; `split`: the mode on the left (luma for the vectorscope), the vectorscope on the right, the left part 50–80 % of the width |
| `SCOPES_UPDATE_RATE` | `25` | `frame` or 1–60 Hz, live; the overlays run at most every n-th input frame, at most 30 Hz (25 Hz from 50p) |
| `SCOPES_ACCUMULATE` | `latest` | `latest` or `all` (every frame between two updates), live |
| `SCOPES_LINE_STEP`, `SCOPES_PIXEL_STEP` | 1, 1 | live; 32-bit histogram cells when 16 bits would not hold an update (UHD on a small output, a parade, `all`) |
| `SCOPES_RANGE`, `SCOPES_GRATICULE_UNITS`, `SCOPES_GRATICULE_LEVEL` | `limited`, `mv`, 60 | live |
| `SCOPES_GRATICULE_WIDTH` | 1 | live; thickness of the graticule lines, 1–4 px (the traces are not lines and keep their size) |
| `SCOPES_INTENSITY`, `SCOPES_TRACE_MIN`, `SCOPES_TRACE_COLOR`, `SCOPES_CAPTION` | 100, 96, `green`, `true` | live; intensity 1–1000 % (at 100 % one sample hit is about half brightness; from 1.4 about 100–200 % suits most pictures, a setting raised for 1.3 should be lowered); the trace colour (`green`, `white`, `amber`, `picture`) applies to `luma` and `vectorscope` (the parades and the overlays colour each component) |
| `SCOPES_AFTERGLOW_MS` | 160 | live, 0–2000: a trace fades to half in this time, like a phosphor; 0 shows each update on its own |
| `SCOPES_VECTOR_ZOOM` | 1 | `1`, `2` or `5`, live: the vectorscope zoomed around its centre (shown as "2×") |
| `SCOPES_OUTPUT_FORMAT`, `SCOPES_OUTPUT_RATE` | `1920x1080`, `input` | live with a new output flow id (`PUT /api/v1/config`; `input` follows the routed flow) |
| `SCOPES_OUTPUT_KEY`, `SCOPES_BG_ALPHA` | `false`, 0 | `true`: `video/v210a`, the scope over a picture in a multiviewer (key: background `SCOPES_BG_ALPHA`, trace at its intensity, graticule at its level, texts opaque); the key live with a new output flow id, `SCOPES_BG_ALPHA` live |
| `SCOPES_HOLD_MS`, `SCOPES_INPUT_OFFSET_GRAINS` | 1000, 0 | live |
| `SCOPES_THREADS` | 1 | 1–8 at start: the renderer and `SCOPES_THREADS` − 1 strip workers share the analyse and trace steps (same picture for any count; `renderer.threads` in the status) |
| `SCOPES_SIMD` | `auto` | `auto`, `avx512`, `avx2`, `scalar` (`auto` = AVX2; AVX-512 only when set to `avx512`, it measured slower so far) |
| `SCOPES_PREVIEW_MODE`, `SCOPES_PREVIEW_FPS`, `SCOPES_PREVIEW_HEIGHT` | `webrtc`, 25, 540 | the WebRTC preview (H.264, x264; NVENC when a GPU has it) of the platform preview contract: `PREVIEW_PUBLISH_URL` set publishes `<PREVIEW_PATH_PREFIX>/scope` to a shared MediaMTX, empty runs the image's MediaMTX on the `MEDIAMTX_*` ports; `off` publishes nothing |
| `SCOPES_STATE_DIR` (or `STATE_DIR`) | `/config` | `config.json`, `routes.json`, `senders.json`, `mediamtx.yml` (own preview mode); both names with different values exit 78 |
| `MXL_DOMAIN_SCAN_PATH`, `MXL_OUTPUT_DOMAIN_DIR`, `MXL_OUTPUT_DOMAIN_ID`, `MXL_HISTORY_DURATION_NS`, `MXL_CLEANUP_ON_EXIT` | `/Volumes/mxl`, `/Volumes/mxl/scopes-<id>`, UUIDv5 of the seed, 200 ms, `false` | when `MXL_OUTPUT_DOMAIN_ID` is set and the directory has another id, the start ends with 78 |
| `NMOS_*`, `WEB_*`, `LOG_LEVEL`, `LOG_FORMAT`, `SHUTDOWN_TIMEOUT_S` | as the sibling functions | |

## API

| Path | |
| --- | --- |
| `GET /api/v1/info`, `/api/v1/status` (`/statusz`), `/api/v1/input`, `/api/v1/output` | state, SIMD level, ids, counters, the modes built; the output's plot and panels |
| `GET`, `PATCH /api/v1/scope` | display settings, live; 400 on an invalid value |
| `GET /api/v1/snapshot.png` | the latest scope picture |
| `GET /widgets`, `GET /widget/scope?controls=&measurements=&theme=dark\|light\|transparent` | the operator-screen widget: the scope picture (WebRTC, else HLS, else the snapshot), optionally the mode and update rate and one line of measurements; `frame-ancestors` from `WIDGET_FRAME_ANCESTORS` |
| `GET /api/v1/measurements` | luma min, max, mean and legal shares; chroma out of range; R′G′B′ out of gamut (per mode, null where the mode has no plane, all null in the vectorscope; also on the WebSocket and as metrics) |
| `GET /api/v1/events` | WebSocket, status and settings five times a second |
| `GET`, `PUT /api/v1/config`; `GET /api/v1/config/export`, `POST /api/v1/config/import`, `GET /api/v1/config/env` | settings with their origin |
| `/livez`, `/readyz`, `/metrics` | probes; Prometheus, prefix `mxl_scopes_` |

There is no login: run it in a trusted network or behind a proxy with a login. A browser page of another site can neither change anything on `WEB_PORT` nor open the WebSocket (403). The `Origin` must be the `Host` or the `X-Forwarded-Host` of the request, so **a reverse proxy must pass one of them as the browser sent it, with a port other than 80 and 443** (nginx: `proxy_set_header Host $http_host;`). Requests without an `Origin` (scripts, probes) are accepted. A request body has at most 256 KiB.

## What an instance writes and needs

- **Flows:** one, `video/v210` (or `video/v210a` with `SCOPES_OUTPUT_KEY=true`), `SCOPES_OUTPUT_FORMAT` at `SCOPES_OUTPUT_RATE`. A change of format, rate or key makes a new flow id, and so does an input with another rate while the rate is `input`: connections to the output have to be made again. A fixed rate keeps the id.
- **Shared memory:** the output ring holds `MXL_HISTORY_DURATION_NS` (200 ms): 10 grains at 50p, 53 MiB for 1080p50 `video/v210` (measured). With a key it is half as much again, for 2160p four times as much (calculated). It counts towards the container's memory.
- **Labels:** receiver `Scopes In Video`, sender `Scopes Out Video` (group hints `Scopes In:Video`, `Scopes Out:Video`).
- **State files** in `SCOPES_STATE_DIR`: `config.json` (settings changed in the UI or by the API), `routes.json` (the active connection) and `senders.json` (the sender switched on or off by IS-05). `mediamtx.yml` is generated at every start. An import merges: settings that are not in the document stay, settings of the environment are skipped, the route applies at the next start.
- **Delay:** at most one update interval plus 2 output frames from the input picture to the scope that shows it (25 Hz updates and 50p: 80 ms).
- **Rights:** any uid that can write the output domain and the state directory, no capabilities, a read-only root file system with a `/tmp` of 16 MiB. No GPU needed. No proxy setting is read, and nothing is fetched from the internet.
- **Sender off:** IS-05 `master_enable: false` removes the output flow from the disk, `true` writes it again with the same id; the state survives a restart. With `NMOS_ENABLE=false` the sender is always on. Switching on starts like a new flow: 2160p50 with a key and 1 s of history (1.6 GB) loses 13 to 16 grains in the first 3 s, then none.
- **Readiness:** `/readyz` is 200 when the output flow exists (or NMOS has switched the sender off) and the node was registered once. A registry that goes away later shows as `nmos_registered: false` and `mxl_scopes_nmos_registry_up` 0.
- **Late grains:** `mxl_scopes_output_frames_late_total` rises when the CPU limit of the container holds the scope back; a missed grain counts as late too ([docs/performance.md](docs/performance.md)).
- One instance per seed: stop the old one before the new one starts.

[docs/contract-conformance.md](docs/contract-conformance.md) says how the function meets the contract for MXL media functions.

## Build

```sh
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release        # scopes-core, unit tests, benchmark
cmake --build build && ./build/unit-tests
./build/mxl-scopes-bench --rasters 1920x1080 --strips 64 --steps 1/1 --modes luma,rgb-parade   # engine time per update
```

With libmxl (and `-DSCOPES_WITH_NMOS=ON -DNMOS_CPP_DIR=...`) the build adds `mxl-scopes`, `mxl-scopes-writer` (test patterns) and `mxl-scopes-sample`; `mxl-scopes` needs the FFmpeg libraries (`libavcodec-dev libavformat-dev libavutil-dev`) for the preview, and builds the web UI (`web/`, Vue 3 and Vite, one embedded HTML file) with npm when npm is there, else embeds a `web/dist/index.html` built before. `docker/Dockerfile` builds everything at the pins (a Node stage for the UI, MediaMTX from its image).

## Lab run

The image `ghcr.io/leeo86/mxl-scopes` (`1.6.0`; `nightly-dev` from `main`) needs no GPU (NVENC is used for the preview when a GPU with it is passed in):

```sh
docker run --rm --name scopes --network host --cpuset-cpus 25 \
  -v /Volumes/mxl:/Volumes/mxl -v scopes-config:/config \
  -e NMOS_REGISTRY_ADDRESS=<registry ip> -e NMOS_HOST_ADDRESS=<host ip> \
  -e NMOS_SEED=lab-scopes-1 -e MXL_CLEANUP_ON_EXIT=true \
  ghcr.io/leeo86/mxl-scopes:1.6.0
```

Route the receiver "Scopes In Video" over IS-05, open `http://<host>:8170/`, and route the sender "Scopes Out Video" to a multiviewer tile. Without a controller, `mxl-scopes-writer --domain DIR --flow UUID --pattern bars75` (or `scene`, a colour picture) in the same image writes a test flow, and a `routes.json` in `/config` routes it at start.

## Deploy and monitor

- `deploy/k8s/deployment.yaml`: the Kubernetes example (pod network, probes, the MXL hostPath, `/config`, the shared preview; 500m CPU and 384Mi requested, 2 CPUs and 768Mi as limits).
- `deploy/grafana/mxl-scopes.json`: the Grafana dashboard (updates, late and missed grains, analyse and render time, input state, measurements, preview, CPU, memory), with provisioning and `deploy/prometheus/prometheus.yml`.
- `docker/docker-compose.demo.yaml`: a registry, a colour bar writer, the scope, Prometheus and Grafana on one machine.
- `/metrics` also has `process_cpu_seconds_total`, `process_resident_memory_bytes`, `process_start_time_seconds` and `process_open_fds`.

## Tests

- `./build/unit-tests`: the engine (SIMD = scalar byte for byte, threads, cell widths), measurements, key, preview plan and scaler, widgets, API, config.
- `tests/integration/scope.sh` and `tests/integration/preview.sh` (MediaMTX release binary): the process with MXL, NMOS, the output, the preview and the widget routes.
- `tests/integration/reopen.py`: a source that pauses, stops, is replaced or moves to another directory; `tests/integration/output_domain.py`: the output domain is removed, or shared with a replacement; `tests/integration/nmos_state.py`: readiness while the registry comes and goes, IS-04 against IS-05 after a format change; `tests/integration/sender_enable.py`: the sender switched off and on by IS-05.
- `tests/nmos/amwa.sh off build/mxl-scopes`: AMWA IS-04-01, IS-05-01, IS-05-02 and BCP-007-03-01 with an nmos-cpp registry (CI); every non-Pass result is listed with its reason in `tests/nmos/amwa-expected-off.json`.

## Exit codes

0 `--help`/`--version`, 75 a port or another startup failure, 78 invalid configuration, 143 SIGTERM/SIGINT.

## Licence

The source code is MIT (`LICENSE`). The container image is not only MIT: it ships FFmpeg as Ubuntu builds it (with x264), under the GPL, version 2 or later, and `mxl-scopes` in it is linked with that FFmpeg and with Apache-2.0 code. The binary in the image is therefore distributed under the GPL, version 3, as a whole. Third-party software in the image: [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md), made by `docker/third-party.sh`; after a change of a dependency, copy the new one from the image (`/usr/share/doc/mxl-scopes/`).
