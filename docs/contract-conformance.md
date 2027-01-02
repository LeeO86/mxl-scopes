# Conformance

How mxl-scopes meets the contract for MXL media functions. Status: met, gap, or not applicable. § means `SPECIFICATION.md`. "Tested with the image" means by hand with the container image, not in CI. A SHOULD that is not met is a gap too, or is named with "SHOULD" in the text.

136 met, 6 gaps, 47 not applicable.

| Id | Status | Evidence |
| --- | --- | --- |
| CON-1 | met | This table. The gaps below are open. |
| CON-2 | met | This table. |
| CON-3 | met | This table: a deviation from a SHOULD is a gap with "SHOULD" in the text. |
| CON-4 | met | This file. |
| CFG-1 | met | `src/config/config.cpp`; one optional JSON file (`SCOPES_CONFIG_FILE`). |
| CFG-2 | met | `tests/unit/test_config.cpp` "environment beats the file, the file beats the defaults". A live display setting changed by the API wins over the environment until the restart, and the answer lists it as `not_persisted`. |
| CFG-3 | met | `tests/unit/test_config.cpp` "unknown environment variables are ignored". |
| CFG-4 | met | Exit 78 with the name of the setting. Tested with the image. |
| CFG-5 | met | SPECIFICATION §8 (name, default, live or restart, meaning); the short table in the README. |
| CFG-6 | met | All names of Annex A that exist here. The state directory is `SCOPES_STATE_DIR`, with `STATE_DIR` as a second name (`tests/unit/test_config.cpp`). |
| CFG-7 | met | There are no secrets; the export says `"secrets": false`. |
| CFG-8 | met | Nothing is fetched at start, and no proxy setting is read (README). |
| CFG-9 | met | The environment wins over `config.json`; `routes.json` holds only the connection. |
| MXL-1 | met | `resolveDomain()` in `src/domain/scan.cpp` scans at every try; two domains with one id: the one with the flow, then the one found alive, then the original (`tests/unit/test_config.cpp`). |
| MXL-2 | met | `tests/integration/scope.sh`. |
| MXL-3 | met | Exit 78 when `MXL_OUTPUT_DOMAIN_ID` is set ("other_id"), else log `domain_id_mismatch`; the file stays; `tests/integration/output_domain.py` "foreign". |
| MXL-4 | met | Only `MXL_OUTPUT_DOMAIN_DIR` is written; a mirror there exits 78 (tested with the image), and so does a directory with another id than `MXL_OUTPUT_DOMAIN_ID` (`tests/integration/output_domain.py` "other_id"). Without that setting the scope takes the id it finds (log `domain_id_mismatch`) and writes there; it never cleans up or removes such a directory. |
| MXL-5 | met | `domain_def.json` and `options.json` are only written when they are missing (`src/mxlio/io.cpp`). |
| MXL-6 | met | No `hostIPC` in `deploy/`; tested in containers with their own IPC namespace. |
| MXL-18 | met | Clean-up of old flows and removal only with the own id in `domain_def.json`, read again right before; never with another domain inside or while another process writes there; files that are not MXL's stay. `tests/integration/output_domain.py`. |
| MXL-7 | met | Reads and writes `video/v210` and `video/v210a`. |
| MXL-8 | met | The flow id depends on raster, rate and key; README says which settings change it. `tests/integration/nmos_state.py`. |
| MXL-9 | met | `MXL_HISTORY_DURATION_NS`, default 200 ms. |
| MXL-10 | met | README "What an instance writes and needs". |
| MXL-11 | not applicable | No audio. The video writer gives 1, and it commits one grain at a time (`src/mxlio/io.cpp`). |
| MXL-12 | met | `tests/integration/reopen.py`: 23 cases, the new picture within 3 s; also with a long hold time and with `SCOPES_ACCUMULATE=all`. A mirror and its origin with the same domain id, one or both of them dead, are part of it. |
| MXL-13 | met | `input_grains_skipped_total`, `input_grains_invalid_total`, `input_resyncs_total`. |
| MXL-14 | met | `SCOPES_INPUT_OFFSET_GRAINS`, at most what the history of the source allows (`tests/integration/limits.py`). |
| MXL-15 | met | Commit in `docker/Dockerfile` and `.github/workflows/ci.yaml`. |
| MXL-16 | not applicable | A rule for the whole installation; the commit is in the label `io.dmf.mxl.revision` and in `mxl_scopes_info`. |
| MXL-17 | met | No change of the commit since 1.0.0; it would be an entry of its own in `CHANGELOG.md`. |
| TIM-1 | met | `mxlGetCurrentIndex()` and the index functions of MXL (`src/mxlio/io.cpp`). |
| TIM-2 | met | The writer is paced by TAI. |
| TIM-3 | met | Log `timing_untrusted`, `timing_trusted` in `/readyz` and as metric; the start goes on. `tests/unit/test_api.cpp` for the answer; the check on a host with a wrong offset is not tested. |
| TIM-4 | not applicable | One output. |
| TIM-5 | gap | Documented (README). SHOULD: there is no metric for the delay. |
| NMOS-1 | met | nmos-cpp; the AMWA suites run in CI (`tests/nmos/amwa.sh`). |
| NMOS-2 | met | `src/nmos/node.cpp`; AMWA BCP-007-03-01 in CI. |
| NMOS-3 | met | UUIDv5; the same ids after a restart in `tests/integration/nmos_state.py`. |
| NMOS-4 | met | One receiver and one sender with fixed keys (`src/nmos/ids.cpp`). |
| NMOS-5 | met | `tests/unit/test_config.cpp` "UUIDv5 ids are stable and distinct". |
| NMOS-6 | met | `NMOS_LABEL`. |
| NMOS-7 | met | On node and device, `tests/integration/nmos_state.py`. |
| NMOS-8 | met | `Scopes In:Video`, `Scopes Out:Video`. |
| NMOS-9 | met | README "What an instance writes and needs". |
| NMOS-10 | met | One label per direction. |
| NMOS-11 | not applicable | Labels cannot be changed by a user. |
| NMOS-12 | met | Always one receiver and one sender; the format follows from `SCOPES_OUTPUT_FORMAT`, `SCOPES_OUTPUT_RATE` and `SCOPES_OUTPUT_KEY`. |
| NMOS-13 | met | SPECIFICATION §8.2. |
| NMOS-14 | met | Default `false`; the AMWA suites run in CI with DNS-SD off. |
| NMOS-15 | met | Registry killed and back empty: the node returns, `tests/integration/nmos_state.py`. |
| NMOS-16 | met | `src/config/config.cpp`, `src/nmos/node.cpp`. |
| NMOS-17 | met | A loopback address or `0.0.0.0` in `NMOS_HOST_ADDRESS` exits 78 (tested with the image); the default is the first non-loopback IPv4. |
| NMOS-18 | met | `PREVIEW_WHEP_URL`, `PREVIEW_HLS_URL`. |
| NMOS-19 | met | Also after a format change, `tests/integration/nmos_state.py`. |
| NMOS-20 | met | `tests/integration/scope.sh`, `reopen.py`. |
| NMOS-21 | met | `tests/integration/reopen.py` "off_on". |
| NMOS-22 | met | `tests/integration/nmos_state.py`, `tests/integration/sender_enable.py`. |
| NMOS-23 | met | State `waiting`, then `running` when the flow appears; `tests/integration/reopen.py` "late_source". |
| NMOS-24 | met | `routes.json`; tested with a killed and restarted container. |
| NMOS-25 | met | It never sends anything to other nodes. |
| NMOS-26 | met | `master_enable: false` on the sender removes the flow, `true` writes it again; IS-05, IS-04 and the disk agree, `tests/integration/sender_enable.py`. |
| NMOS-27 | met | The API answers as soon as the process listens; nothing at start holds it up. |
| NET-1 | met | README "Ports", also the ports of MediaMTX; the NMOS WebSocket port is `NMOS_PORT` + 1. |
| NET-2 | met | Tested with the image: two instances in one network namespace. |
| NET-3 | met | CI step "Exit codes" (web and NMOS port). |
| NET-4 | met | `deploy/k8s/deployment.yaml` uses the pod network. |
| NET-5 | met | There are no such listeners. |
| NET-6 | met | MediaMTX takes RTSP on `127.0.0.1` only (`src/preview/plan.cpp`). |
| NET-7 | gap | The scope, the settings and the preview (with `PREVIEW_WHEP_URL` / `PREVIEW_HLS_URL`) are made for an HTTPS proxy under its own name; the proxy must pass `Host` or `X-Forwarded-Host` (README "API"). The NMOS tab sends its IS-05 activation to `NMOS_PORT` of the page's host, which a proxy does not serve. SHOULD: the UI uses absolute paths and does not work under a sub-path. Not tested behind a proxy. |
| NET-8 | not applicable | There are no uploads. |
| HLT-1 | met | Only the heartbeats of the renderer and the writer count (10 s), `tests/unit/test_api.cpp`. |
| HLT-2 | met | `tests/integration/nmos_state.py`, `tests/unit/test_api.cpp`. "Registered" means that the Query API has returned the node of this process, not an old record. |
| HLT-3 | met | The input is not part of it. |
| HLT-4 | met | With 1200 idle connections to `NMOS_PORT` the probes answer (`tests/integration/limits.py`): the scope raises its limit of open files to the highest allowed. `NMOS_PORT` has no limit of its own. The web port keeps at most 256 connections and answers with 1200 idle clients (`tests/unit/test_http.cpp`, "many idle connections" and "a WebSocket client that stops reading does not stall the server"). Not measured under full CPU load. |
| HLT-5 | not applicable | The start takes less than a second. |
| HLT-6 | met | README "Exit codes"; 75, 78 and 143 tested with the image. |
| SHD-1 | met | 143 after 0.4 s in the lab: media stopped, node deleted, then the domain removed. `tests/integration/scope.sh`. |
| SHD-2 | met | `tests/integration/output_domain.py`. |
| SHD-3 | met | MediaMTX gets SIGTERM, then SIGKILL (`src/preview/child.cpp`). |
| SHD-4 | met | 4.4 s in the lab with a registry that does not answer; a watchdog ends the process after `SHUTDOWN_TIMEOUT_S`. |
| SHD-5 | met | SIGKILL and start with the domain left behind, tested with the image; a left-over flow directory without data: `tests/integration/output_domain.py` "half_flow". |
| SHD-6 | met | Stop and start in any order. An overlap at a replacement does not remove the domain of the new one (`tests/integration/output_domain.py` "replacement"), but two instances with one seed must not go on together. |
| STA-1 | met | `SCOPES_STATE_DIR`, default `/config`. |
| STA-2 | gap | Without `PREVIEW_PUBLISH_URL` the generated `mediamtx.yml` is in the state directory, next to the operator state. There are no recordings and no library. |
| STA-3 | met | README "What an instance writes and needs". |
| STA-4 | met | Settings and the route are read before the first frame. |
| STA-5 | met | `writeFileAtomic()` in `src/util/atomicfile.cpp`. No database. |
| STA-6 | met | No paths, addresses or ports, except settings saved in the UI, over which the environment wins. |
| STA-7 | met | 1.4 reads the files of 1.0 to 1.3. An older version ends with exit 78 and names the value it does not know; it does not change the file. |
| STA-8 | not applicable | There is no library. |
| STA-9 | not applicable | There is no library. |
| STA-10 | not applicable | There is no library. |
| STA-11 | met | The old state stays, `state_write_failed` is logged, media goes on; tested with a full volume. |
| STA-12 | not applicable | There is no playback. |
| STA-13 | not applicable | There are no secrets. |
| EXP-1 | met | `GET /api/v1/config/export`: settings and route. |
| EXP-2 | met | `POST /api/v1/config/import`; the route applies at the next start. |
| EXP-3 | met | README: an import merges. There are no media files. |
| EXP-4 | not applicable | There are no secrets. |
| EXP-5 | not applicable | There are no media files. |
| API-1 | met | README "API", SPECIFICATION §9.2. SHOULD: there is no OpenAPI document. |
| API-2 | met | `/api/v1/events`; `tests/unit/test_http.cpp`. |
| API-3 | met | The state comes from the server over the WebSocket. |
| API-4 | not applicable | There is no token. |
| API-5 | met | `/api/v1/info`, `mxl_scopes_info`. |
| OBS-1 | met | `src/ops/metrics.cpp`. |
| OBS-2 | met | `mxl_scopes_`; only the four standard process metrics have no prefix. |
| OBS-3 | met | SPECIFICATION §10. New names are only added. |
| OBS-4 | met | Mode, state and level from fixed lists. |
| OBS-5 | met | `mxl_scopes_info{version,mxl_revision,backend,simd}`. |
| OBS-6 | met | `mxl_scopes_timing_trusted`. |
| OBS-7 | not applicable | No real-time scheduling. |
| OBS-8 | met | Output late and missed; input skipped, invalid and re-opened; updates skipped and torn. |
| OBS-11 | met | `src/ops/metrics.cpp`. |
| OBS-9 | met | `/metrics` is made from counters in memory, on the web thread. |
| OBS-10 | met | JSON lines with a level on stdout. SHOULD: there is no general rate limit for repeated errors. |
| PRV-1 | met | Shared mode, `tests/integration/preview.sh`. |
| PRV-2 | met | Own mode, `tests/integration/preview.sh`. |
| PRV-3 | met | RTSP over TCP (`src/preview/publisher.cpp`). |
| PRV-4 | met | `<PREVIEW_PATH_PREFIX>/scope`. |
| PRV-5 | met | The UI uses the two settings; only the built-in server is addressed by the host name of the page. |
| PRV-6 | met | One H.264 stream. No audio. |
| PRV-7 | gap | SHOULD: the stream is published all the time, not only while somebody watches. |
| PRV-8 | met | The preview is not part of readiness; the status and the UI show the error. |
| WID-1 | met | `tests/unit/test_widgets.cpp`. |
| WID-2 | met | `/widget/scope`. |
| WID-3 | met | Default `'self'`; an invalid value exits 78 (tested with the image). |
| WID-4 | met | `tests/unit/test_widgets.cpp`. |
| WID-5 | met | `tests/unit/test_widgets.cpp`. |
| WID-6 | met | `web/src/components/WidgetPage.vue`. |
| WID-7 | met | 320×180. Not checked by a test. |
| WID-8 | gap | With `controls` the widget has two small selects; the size of its targets was not measured. |
| WID-9 | met | It reconnects by itself; the line of measurements says "no connection" while the scope does not answer. Checked in the code, not by a test. |
| WID-10 | met | There is no dangerous action. |
| WID-11 | met | There is no login. |
| WID-12 | met | All parameters are optional. |
| TAL-1 | not applicable | No tally. |
| TAL-2 | not applicable | No tally. |
| TAL-3 | not applicable | No tally. |
| TAL-4 | not applicable | No tally. |
| TAL-5 | not applicable | No tally. |
| TAL-6 | not applicable | No tally. |
| TAL-7 | not applicable | The picture is measured, not passed through. |
| SEC-1 | met | uid 1000 in the image; tested with uid 12345. |
| SEC-2 | met | Tested with all capabilities dropped and `no-new-privileges`. |
| SEC-3 | met | Tested with a read-only root file system and a `/tmp` of 16 MiB. |
| SEC-4 | not applicable | It writes its output domain into the MXL root. |
| SEC-5 | not applicable | There are no uploads. An import is JSON of at most 256 KiB. |
| RES-1 | met | `docs/performance.md`, README. |
| RES-2 | met | No fixed CPUs; the number of threads is `SCOPES_THREADS`. |
| RES-3 | not applicable | There are no memory checks. |
| RES-4 | met | AVX2 and AVX-512 are detected at run time, with a scalar path (`SCOPES_SIMD`). |
| RES-5 | met | Ordinary threads; nothing prevents exclusive CPUs. |
| RES-6 | met | README "What an instance writes and needs". |
| RT-1 | not applicable | No real-time scheduling. |
| RT-2 | not applicable | No real-time scheduling. |
| RT-3 | not applicable | No real-time scheduling. |
| RT-4 | not applicable | No real-time scheduling. |
| RT-5 | not applicable | No real-time scheduling. |
| GPU-1 | met | Optional (README), only to encode the preview (NVENC). GPU memory of the encoder session: not measured. |
| GPU-2 | met | Without NVENC the preview uses x264; `mxl_scopes_preview_encoder` shows it. |
| GPU-3 | met | No NVENC session: x264, logged once (`src/preview/publisher.cpp`). A full GPU was not tested. |
| CLS-1 | not applicable | Not a gateway or permanent function. |
| CLS-2 | not applicable | Not a gateway or permanent function. |
| CLS-3 | not applicable | Not a gateway or permanent function. |
| CLS-4 | not applicable | Not a gateway or permanent function. |
| CLS-5 | not applicable | Not a gateway or permanent function. |
| CLS-6 | not applicable | Not a replication agent. |
| REL-1 | met | Only full versions, never pushed twice (`.github/workflows/container.yaml`). |
| REL-2 | met | `CHANGELOG.md`. |
| REL-3 | met | `.github/workflows/container.yaml`. |
| REL-4 | met | The image build runs the unit tests; the integration tests run on every pull request, on `main`, and for a version tag before its image is built. |
| REL-5 | met | `tests/integration/scope.sh`, `tests/integration/nmos_state.py`. |
| REL-6 | met | README, SPECIFICATION §10 (metrics), `CHANGELOG.md`, `LICENSE`, `NOTICE`, `THIRD_PARTY_LICENSES.md`, `deploy/`. |
| REL-7 | met | Examples use documentation addresses. The history of the repository is not rewritten. |
| REL-8 | gap | The release has tag, image digest and the changelog section. Commit, MXL commit, rollback and hardware tests are not listed for every release. |
| REL-9 | met | In `CHANGELOG.md`. |
| PLT-1 | not applicable | For the platform. |
| PLT-2 | not applicable | For the platform. |
| PLT-3 | not applicable | For the platform. |
| PLT-4 | not applicable | For the platform. |
| PLT-5 | not applicable | For the platform. |
| PLT-6 | not applicable | For the platform. |
| PLT-7 | not applicable | For the platform. |
| PLT-8 | not applicable | For the platform. |
| PLT-9 | not applicable | For the platform. |
| PLT-10 | not applicable | For the platform. |
| PLT-11 | not applicable | For the platform. |
