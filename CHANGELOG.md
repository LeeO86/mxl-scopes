# Changelog

## [Unreleased]

Changes to know before the update:

- **A reverse proxy must pass `Host` or `X-Forwarded-Host` as the browser sent it**, with a port other than 80 and 443. `WEB_PORT` now answers 403 to a change or a WebSocket from a page whose `Origin` is neither of them. Requests without an `Origin` (scripts, probes) work as before. `/widgets` and `NMOS_PORT` keep their CORS headers.
- **A request body has at most 256 KiB** (was 16 MiB); more is answered with 413. Settings and routes are a few KiB.
- `MXL_CLEANUP_ON_EXIT=true` removes only MXL's files from the output domain. When there are other files, they and the directory stay, with `domain_kept` in the log.

Added:

- Checks of `flow_def.json` and `domain_def.json`: at most 64 KiB, and a raster in whole numbers. The input shows `format_mismatch` while the file is wrong.
- The reason `history_too_short` of the input, when the source keeps only one grain.
- More limits on `WEB_PORT`: a WebSocket client that is more than 256 KiB behind is closed (was 1 MiB), and large answers that clients do not read take at most 64 MiB together, then 503.

Fixed:

- JSON with a number out of range is refused, in requests (400) and in files.
- A `flow_def.json` that is written again under the same flow id is used within 3 s.
- The scope draws its picture also with an input offset (`SCOPES_INPUT_OFFSET_GRAINS`) as long as the source's history, and with a source that keeps two grains.
- With a source that keeps one grain, the scope waits and takes little CPU.
- `/livez` and `/readyz` answer also with more than 1000 idle connections on `NMOS_PORT` (the scope raises its limit of open files to the highest allowed), and while many clients load the snapshot: a new one is encoded at most every 500 ms per scale.

## 1.6.0 (2026-12-29)

Changes to know before the update:

- **The sender can now really be switched off by NMOS.** IS-05 `master_enable: false` stops writing the output flow and removes it from the disk; `true` writes it again with the same flow id. Before, the sender said "off" and went on. The state survives a restart (`senders.json` in the state directory; older versions ignore the file). After a downgrade the scope is on air again; a later update reads the old `senders.json` and switches the sender off again, so delete the file if you do not want that. The input, the preview and the snapshot go on, and `/readyz` stays 200. A controller that sets `master_enable: false` on the scope now takes it off air.
- **An output directory of another domain ends the start with exit code 78.** This is when `MXL_OUTPUT_DOMAIN_ID` is set and the `domain_def.json` in `MXL_OUTPUT_DOMAIN_DIR` has another id. Nothing is written there. Before, it was only logged. Without `MXL_OUTPUT_DOMAIN_ID` nothing changes.
- **`STATE_DIR` now works**, as a second name of `SCOPES_STATE_DIR` in the environment. It was ignored before, so check whether it is set. Both names with different values end the start with 78. An empty value of either name means not set (an empty `SCOPES_STATE_DIR` ended with 78 before).
- **`/livez` answers 503 when a media thread has not moved for 10 s** (was 5 s), with its name in the body and in the log (`media_thread_stalled`). It is 200 during the start.
- **The licence label of the image is `MIT AND Apache-2.0 AND GPL-2.0-or-later`; it was `MIT`.** The image ships FFmpeg as Ubuntu builds it, under the GPL, and the scope in it is linked with it. This was so in earlier images too; only the label was wrong. The source code stays MIT. See "Licence" in the README.
- **No more image tags `X.Y` and `X`.** Use the full version. The old ones stay on 1.5.0 and older. The tag `git-<commit>` is made for `main` only.

Added:

- Metric `mxl_scopes_sender_enabled{sender}` (0/1), `enabled` in `GET /api/v1/output`, "off by NMOS" in the Status and NMOS tabs, and the log lines `sender_enabled` and `sender_disabled` with the address of the client.
- `THIRD_PARTY_LICENSES.md`: all third-party software in the image with version, licence and source. The image has the licence texts in `/usr/share/doc/mxl-scopes/`.
- A release image is only built after all unit and integration tests passed on the tagged commit.

Fixed:

- Domain ids with capital letters are the same id: an input domain with capital letters in its `domain_def.json` is now found.
- The release job stops when the registry does not clearly say that the version is new.
- The line of measurements in the widget says "no connection" while the scope cannot be reached. Before, it kept the last values.
- An IS-05 PATCH with `null` for `mxl_domain_id` or `mxl_flow_id` on a sender now means its own domain and flow, like `auto` (BCP-007-03). Before, `/active` showed `null`.

## 1.5.0 (2026-12-28)

A scope finds its input again in more cases, its output survives an overlap of two instances, and readiness no longer depends on the registry. No setting was renamed or removed.

### Changed

- **`/readyz` stays 200 when the NMOS registry is lost later.** It is 503 until the node was registered once, then the registry does not count any more. For an alert use the metric `mxl_scopes_nmos_registry_up`; `/readyz` also has the new field `nmos_registered`.
- **`MXL_CLEANUP_ON_EXIT=true` removes only the scope's own output domain**: its `domain_def.json` must have the id of this instance, no other domain may be below it, and no other process may write a flow in it (log `domain_cleanup_skipped`). Before, a stopping scope removed the domain of its replacement. In a directory with another id no left-over flows are cleaned up.
- The web port keeps at most 256 connections and closes the quietest one for a new one, so idle connections no longer keep the probes from answering. The NMOS port has no such limit.
- Malformed requests with very deep JSON are refused (400).
- The check at the start that `NMOS_PORT` is really ours waits up to 10 s on a busy host (was about 3 s), and ends at once when another node answers there.
- A source that was away for a long time is shown within 3 s (the longest pause between two tries is 2 s, was 5 s).

### Fixed

Input:

- **NO SIGNAL for ever** after the flow was replaced by one with a lower grain rate (for example 50p to 25p).
- **NO SIGNAL for ever** when the flow went on in another directory with the same domain id (an original and its mirror) while the old files stayed. After 1 s without a grain the scope now looks for a copy that is running and takes it (log `input_other_domain`). When several directories have the domain id, the one with the flow is used, then the original before a mirror.
- The last picture of a flow whose writer is long gone no longer shows as a running input after a route or a restart.
- Flow files that nobody writes were opened about 50 times a second, each time with a log line. Now it is every 2 s, and at once when they are replaced.
- `input_grains_skipped_total` missed some grains when the writer of the input left out grains.

Output:

- The output domain is made again when it was removed during a change of the output format or before the flow existed, and also when only `domain_def.json` was removed (log `output_domain_lost`).
- A left-over directory of the output flow without its `data` file stopped the output for good. It is now removed, only in the scope's own domain and when nobody writes there (log `output_flow_leftover_removed`).
- Two scopes with the same ids no longer delete each other's flow again and again.

NMOS and start:

- After a change of the output format or rate, the list of flows had an empty entry, the source kept the old rate, and the sender's constraints named the old flow.
- `auto` in a PATCH on the sender now gives the flow the scope writes (it gave an empty flow and a zero domain).
- A receiver that is enabled without a sender id is now active on IS-04 too, as on IS-05.
- A start with `WEB_PORT` or `NMOS_PORT` in use could crash instead of ending with exit code 75.
- `config.json` and `routes.json` are synced to disk before they replace the old file, so a power cut leaves the old or the new content. A failed write is logged (`state_write_failed`).

### Added

- The start checks the kernel's TAI offset (37 s). When it is wrong, every grain index is off: log `timing_untrusted`, `timing_trusted` in `/readyz` and metric `mxl_scopes_timing_trusted` 0. The scope runs all the same.
- Metric `mxl_scopes_input_grains_invalid_total`: grains the writer of the input marked as invalid (they are not analysed).
- README: what an instance writes and needs (flows, shared memory, labels, state files, delay). New [docs/contract-conformance.md](docs/contract-conformance.md).
- A version tag now creates the GitHub release with these notes, the image digest and the Kubernetes example.

## 1.4.0 (2026-12-02)

Fixes and features from comparing the scope with a reference waveform monitor on 8-bit content in 10-bit SDI/ST 2110 (luma codes on multiples of 4).

### Fixed

- **Dotted traces and horizontal lines with 8-bit content.** Such a picture uses every 4th code, and at 1080 lines each code has about one plot row, so only every 4th row was lit, with three dark rows in between: horizontal stripes, and traces that looked like dots. When a plane's content is 8 bits (at least 16 different 8-bit steps, at most 2 % of the samples elsewhere), each sample is now spread over the 4 codes of its 8-bit step, a quarter each: an even trace, the counts kept. A row that holds two codes (every 33rd or so) shows the count per code, so it is not brighter. In addition, a gap of up to one 8-bit step between two lit cells of a column is closed (the empty cell at the dimmer neighbour). Wider gaps (real gaps in the picture) stay open.
- **Bright columns every 8 to 9 pixels.** 1920 samples go into 1722 plot columns, so every 9th column or so got two samples per line and was brighter. Each column is now weighted to the same share of samples (a single sample always stays visible).
- **Too dim, and pumping.** The brightness now follows a fixed value per sample hit: one hit is about 50 % (before about 21 %), two about 64 %, twelve are full brightness, at the default `SCOPES_INTENSITY` of 100 %. **If you raised `SCOPES_INTENSITY` (for example to 1000 %) to see the 1.3 trace, lower it to about 100–200 %**: at 1000 % the trace is now saturated (most lit pixels at full brightness). It was never scaled to the brightest cell of a picture; the pumping came from showing each update on its own (`SCOPES_ACCUMULATE=latest`): a picture with large flat areas and the next with detail looked very different. New afterglow (below) smooths it. Golden pictures with a non-saturated trace changed.
- **Input state flipping between `running` and `holding`** (about 35 times a second, each change logged, the UI showing `holding`) while grains came steadily: the state counted from the grain's origin time, so a flow whose latency is near 3 frames (behind a processing stage) went to `holding` with every grain. `holding` and `no_signal` now count from when the newest grain arrived.
- **Output flow lost.** When someone removed the output domain or flow while the scope ran, the scope kept writing into a file nobody could open, and the multiviewer showed no signal. The writer now checks the flow's data file once a second; when it is gone or another one, it writes the domain again (same id), creates the flow again, logs `output_flow_lost` and `output_flow_restored`, and counts `mxl_scopes_output_flow_restored_total`.
- The moiré of the downscaled multiviewer tile and preview came from the empty rows and the double columns; it goes with the two fixes above.

### Added

- **Afterglow**: new setting `SCOPES_AFTERGLOW_MS` (`afterglow_ms` in `PATCH /api/v1/scope`, a slider in the Scope tab), 0–2000 ms, default 160, live. A trace fades to half in that time instead of disappearing at the next update, like the phosphor of an analogue scope. 0 shows each update on its own (as before).
- **yRGB parade**: new mode `yrgb-parade` ("yRGB parade"): Y′, R′, G′ and B′ waveforms side by side, four panels. The measurements of the luma waveform and the RGB gamut share.
- **Split layout**: `SCOPES_LAYOUT=split` (`layout` in `PATCH /api/v1/scope`, a select in the Scope tab): the mode on the left (the luma waveform when the mode is the vectorscope), the vectorscope on the right. New setting `SCOPES_SPLIT_RATIO` (`split_ratio`), 50–80 % of the width for the left part, default 67, live. `/api/v1/output` has `split_x` where the vectorscope's part starts.
- **Vectorscope centre box**: a box around the centre (neutral), at 1× the size of the colour target boxes, growing with the zoom.
- **Vectorscope boxes over the trace**: the colour target boxes and the centre box are drawn over the trace, so a dense trace no longer hides them. The rest of the graticule stays behind the trace.
- **Vectorscope trace ends at the hue ring**: the trace is cut on the circle (the inner edge of the hue ring), no longer at the square around it. At 5× this replaced a straight edge at the plot's sides.
- **Vectorscope zoom without a dot lattice**: at 5× one chroma code is about two cells, so the plot showed a regular grid of dots (one per code pair). The cells between neighbouring codes are now closed along both axes (as the gaps of the waveforms).
- `mxl-scopes-bench --png OUT --v210 FILE`: one picture of a raw v210 frame as PNG (with `--modes`, `--trace-color`, `--layout`, `--zoom`). `--modes split` times the split layout.
- `/api/v1/info` and the metrics report the version 1.4.0; the build stops when `src/version.hpp` and the CMake project version differ.
- The display cells pass runs with AVX2 or AVX-512 (whichever `SCOPES_SIMD` chose; the scalar pass stays): about 5 times faster than scalar (0.5 against 2.8 ms on a dense 1080p picture), the same picture. Luma on bars at 1080p every frame is back at p99 3.0 ms (AVX2).

## 1.3.0 (2026-11-17)

- The graticule is behind the trace now (it was blended over it). A trace on a graticule line keeps its colour: a black picture is a green line on the 0 % line, not a grey one. The trace covers the line by its intensity, so a faint trace still lets the line show. The golden pictures and hashes changed for that.
- `SCOPES_INTENSITY` goes up to 1000 % (was 400 %), also in `PATCH /api/v1/scope` and the Scope tab slider.
- New mode `vectorscope` ("Vectorscope"): the Cb/Cr 2D histogram in a square plot in the middle of the output, with a hue ring, rings, vectors to the six colours, the skin-tone line and BT.709 target boxes at 75 % and 100 %. The graticule level and width apply; the graticule is behind the trace. No measurements in this mode. Works with the key output, the NMOS `scope-mode` tag and flow description, the UI and the widget.
- New setting `SCOPES_VECTOR_ZOOM` (`vector_zoom` in `PATCH /api/v1/scope`, a select in the Scope tab): 1, 2 or 5, live; the zoom shows as "2×" right of the plot.
- Brighter traces on real pictures: the intensity curve is logarithmic now, `I = 1023 × ln(1 + 100 x) / ln(101)`, `x = min(1, g × c / c_ref)`. A cell with 1/20 of its column's samples is still at full brightness, but a sparse cell is readable: at 1080 lines one hit is about 21 % (before: `SCOPES_TRACE_MIN`, 9 %), ten hits 62 % (before 14 %). On a camera picture 80 % of the lit cells were at the minimum before. Bars and flat fields look the same. `SCOPES_INTENSITY` still scales it (1–1000 %). Every golden picture with a non-saturated trace changed.
- New trace colour `picture` ("picture colour") for `luma` and `vectorscope`: each trace point in the colour of the picture samples in it (one colour per pixel pair, as 4:2:2 chroma), brightened to the brightest colour of its hue (luma lifted to at least 15 % first, so black noise stays near grey), its brightness still from the intensity. It costs more CPU than the other colours (numbers in `docs/performance.md`); green, white and amber keep their speed.

## 1.2.1 (2026-11-05)

- Same as 1.2.0 below, with `SCOPES_VERSION` set right (v1.2.0 had 1.1.0 there; its image was refused, no 1.2.0 image exists).

## 1.2.0 (2026-11-05, no image)

- Fix: the input reader read fewer grains than the source wrote (about 48 of 50 per second at 1080p50 with 25 Hz updates in the field, 35 of 50 in the RGB parade in the lab). A wait for the next grain that ran out (MXL answers `MXL_ERR_OUT_OF_RANGE_TOO_EARLY`, not `MXL_ERR_TIMEOUT`) was followed by a 10 ms pause. The update that followed then often ended after the next grain had come, and the reader jumped over one grain. No pause after such a wait now.
- New metric `mxl_scopes_input_grains_skipped_total`: grains the reader jumps over when it is behind (§2.2). Until now they were not counted anywhere. `accumulate_dropped_total` counts such a jump once (before, a wait that ran out could count the same gap again).
- New setting `SCOPES_GRATICULE_WIDTH` (`graticule_width` in `PATCH /api/v1/scope`, a slider in the Scope tab): thickness of the graticule lines, 1–4 px, live. The default 1 draws the same picture as before (golden hashes unchanged).

## 1.1.0

M3 and M4 of IMPLEMENTATION_PLAN.md in one release (the maintainer's decision of 2026-10-23): the WebRTC preview, the Vue UI, the widget, Blend2D texts, and the hardening for the platform. Release notes for the platform: `docs/release-notes-1.1.0.md`.

### M4 (2026-10-23)

- AMWA nmos-testing IS-04-01, IS-05-01, IS-05-02 and BCP-007-03-01 in CI (`tests/nmos/amwa.sh`), every non-Pass result listed with its reason. Fix: the receiver's IS-04 `caps` keep `media_types` (BCP-007-03-01 test_07 failed before).
- Standard process metrics on `/metrics`: `process_cpu_seconds_total`, `process_resident_memory_bytes`, `process_start_time_seconds`, `process_open_fds`.
- `deploy/k8s/deployment.yaml`, `deploy/grafana/mxl-scopes.json` with provisioning and a Prometheus config, `docker/docker-compose.demo.yaml`.
- RSS per mode measured; the 1 h soak with two instances on one node; the platform's numbers (keyed scope over a picture on multiviewer 1.4.6, CPU and RSS per mode on a desktop CPU) in `docs/performance.md`.
- `docs/cuda-design.md`: the design of a CUDA backend.

### M3 (2026-10-23)

- WebRTC preview of the platform preview contract: H.264 (libx264; h264_nvenc when a GPU has it) over RTSP to a shared MediaMTX (`PREVIEW_PUBLISH_URL`) or the image's own MediaMTX 1.20.1, path `<PREVIEW_PATH_PREFIX>/scope`, `SCOPES_PREVIEW_HEIGHT` (540) and `SCOPES_PREVIEW_FPS` (25, at most the update rate); about 0.15 core. Metrics `preview_publish_mode`, `preview_publish_state`, `preview_encoder`, `preview_frames_total`, `preview_encode_seconds`.
- Vue 3 web UI in the family look (Scope with the preview, controls and measurements; Input; NMOS with IS-05 activation; Status; Settings with export and import).
- Operator-screen widget `scope` (`/widgets`, `/widget/scope?controls&measurements&theme`).
- Texts with Blend2D and DejaVu Sans (the pictures change; new golden PNGs).
- `GET /api/v1/snapshot.png` is RGBA with the key as alpha when the output has a key.
- Faster v210 unpack (whole groups without bounds checks).

## 1.0.0

First release: the stage-1 scopes of SPECIFICATION.md as milestones M0–M2 of IMPLEMENTATION_PLAN.md (released after M2 by the maintainer's decision of 2026-10-23; the WebRTC preview, the widget and the hardening of M3–M4 follow). Release notes for the platform: `docs/release-notes-1.0.0.md`.

### M2 (2026-10-22)

- 32-bit histogram cells when 16 bits do not hold an update (UHD on a small output, a parade, `all`): every line is analysed; the line step is no longer raised.
- `SCOPES_THREADS` 1–8: strip workers share the analyse and the trace step; the same picture for any thread count. RGB parade every frame at 1080p50: about 6 ms per update on two cores instead of 10 (lab), the CPU in all about the same.
- Measurements (§4.7) per mode: luma min, max, mean and legal shares, chroma out of range, R′G′B′ out of gamut (counted exactly per pixel); `GET /api/v1/measurements`, the WebSocket, the web page, metrics.
- `SCOPES_OUTPUT_KEY=true`: `video/v210a` with a key plane (background `SCOPES_BG_ALPHA`, trace, graticule, texts).
- `SCOPES_OUTPUT_FORMAT`, `SCOPES_OUTPUT_RATE` and `SCOPES_OUTPUT_KEY` apply live with a new output flow id (`PUT /api/v1/config` lists them as `flow_keys`).
- Mode `ycbcr-overlay`: Y′ white, Cb blue, Cr red on one code axis; capped like the RGB overlay.
- `renderer.threads` in the status; `mxl-scopes-bench --threads`; `mxl-scopes-sample --key-height`; a CI job runs the thread tests under ThreadSanitizer.
- Review fixes: a strip-worker split past the last strip (a wide input on few columns, 3–8 threads) no longer reads out of bounds; a grain without a picture for the current raster is black with key 0 instead of zeros; the worker pool rethrows a part's exception after all parts are done; a redraw without counts keeps the last measurements; the config import lists `flow_keys`. CI builds the unit tests with `-D_GLIBCXX_ASSERTIONS`.

### M1 (2026-10-16)

- Decisions of 2026-10-22: `rgb-overlay` updates at most every n-th input frame, at most 30 Hz (25 Hz from 50p, 29.97 Hz from 59.94p), instead of skipping ticks at `frame`; the RGB parade CPU every frame is accepted for M1; SPECIFICATION §2 describes the trace computed on the analysing thread.

- Modes `ycbcr-parade`, `rgb-parade` and `rgb-overlay`: scalar reference, AVX2 and AVX-512 analyse steps, byte-exact; R′G′B′ in Q13 (§4.8); three-panel parade layout with a Cb/Cr graticule; the overlay adds R′, G′ and B′; a live mode change keeps the output flow id and updates the NMOS flow description and mode tag; metrics per mode.
- `SCOPES_ACCUMULATE=all`: every frame (or field) between two updates goes into the update.
- The trace is computed on the analysing thread; the writer only patches the groups that differ, so a slow update skips ticks and never delays an output grain.
- The AVX2 analyse step multiplies with `vpmaddwd`: luma 15 % faster, same bytes.
- No cell overflow can end the process: the line step is raised when the counts would not fit 16 bits (a UHD input on a small output, a parade, `all`), shown as `renderer.line_step`; other table errors show `FORMAT`. A settings change is drawn at once. `all` takes every grain in turn, counts what it cannot add (`mxl_scopes_accumulate_dropped_total`) and normalises to the grains of each update.
- `mxl-scopes-bench --modes`, the `scene` pattern, golden pictures of every mode, `docs/performance.md` with the CPU per mode.

### M0 (2026-10-15)

- Review fixes (2026-10-16): interlaced input (MXL field grains, 1080i50 tff and bff) with grain-size checks; the reader no longer spins on invalid or partial head grains; non-blocking HTTP server that drops a stalled WebSocket client; a taken NMOS port exits 75; counters print as integers; a stricter torn-read check; cleanup removes only our own domain; config import needs JSON and validates routes.

- Measured on the lab class (Skylake-SP, 1080p50 in and out, AVX2): about 0.25 core at 25 Hz and 0.45 core every frame for a real picture, bars 0.1–0.15 and 0.2 core; SPECIFICATION §13 updated. The mostly idle core runs at a lower clock; a performance power profile on the host lowers the figures.
- The render step skips empty stretches and leaves rows without a trace unwritten; `analyse_cpu_seconds` exports the analyse thread's CPU time.

- Luma waveform engine: scalar reference, AVX2 and AVX-512 analyse steps (run-time dispatch AVX-512 → AVX2 → scalar), bit-exact; intensity grows with the hits per cell (softer curve, §4.4); integer intensity and colour tables; graticule in mV, % and code, limited and full range; caption and state texts; packed v210 output written line by line.
- MXL input: domain scan, the routed flow analysed in place in the ring with a torn-read check, `waiting`, `running`, `holding`, `no_signal`, `format_mismatch`, re-open on flow re-creation.
- MXL output: own domain (BCP-007-03 `domain_def.json`), TAI-paced writer that renders straight into the output grain and rewrites only the trace groups that differ per ring slot (no render buffer, no full copy), output rate `input` or fixed; a new rate mints a new flow id.
- Update rate `frame` or 1–60 Hz on TAI ticks; line and pixel steps.
- NMOS node: one receiver, one sender, UUIDv5 ids, route persistence and restore into IS-05 and IS-04.
- REST: info, status, input, output, scope (GET, PATCH), snapshot PNG, config with export, import and `KEY=value`; `/livez`, `/readyz`, `/metrics`; WebSocket events.
- Web page: snapshot with live controls, input, NMOS, status and settings tabs.
- `mxl-scopes-bench`, `mxl-scopes-writer`, `mxl-scopes-sample`; unit and integration tests; CI and the container image.
