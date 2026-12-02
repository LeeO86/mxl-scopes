# mxl-scopes 1.4.0

Fixes and features from test users who compared the scope with a reference waveform monitor on 8-bit content in 10-bit SDI / ST 2110. Every item is in `CHANGELOG.md`.

## Upgrade and rollback — read first

- **In-place upgrade from 1.3.x.** Ports and NMOS resources are unchanged.
- **Brightness changed.** One sample hit is now about 50 % bright (1.3: about 21 %). **If you raised `SCOPES_INTENSITY` (for example to 1000 %) to see the 1.3 trace, lower it to about 100–200 %**, or the trace is saturated.
- **Rollback to 1.3.x needs the 1.4.0 settings removed first.** 1.3.x does not know the new settings and values and does not start with them (it crash-loops). Before going back, remove or reset: `SCOPES_LAYOUT` (`split`), `SCOPES_SPLIT_RATIO`, `SCOPES_AFTERGLOW_MS`, and the mode `yrgb-parade` in `SCOPES_MODE`. Settings saved through the UI or API count too. Intensity, graticule width and trace colour values that 1.3 has are fine.

## Fixed

- **Dotted traces and horizontal stripes with 8-bit content:** each sample of an 8-bit plane is spread over the 4 codes of its 8-bit step, so the trace is even.
- **Bright columns every 8 to 9 pixels** (1920 samples into 1722 columns): each column gets the same share of samples.
- **Too dim and pumping:** a fixed brightness per sample hit, plus the new afterglow.
- **Input state flipping between `running` and `holding`** behind a processing stage: the state counts from when the newest grain arrived.
- **Output flow lost** when the output domain or flow was removed while the scope ran: the writer creates it again (same id).
- The moiré of the downscaled multiviewer tile goes with the first two fixes.

## Added

- **Afterglow** (`SCOPES_AFTERGLOW_MS`, 0–2000 ms, default 160, live): a trace fades to half in that time, like a phosphor.
- **yRGB parade** (`yrgb-parade`): Y′, R′, G′ and B′ side by side.
- **Split layout** (`SCOPES_LAYOUT=split`, `SCOPES_SPLIT_RATIO` 50–80 %, default 67): the mode on the left, the vectorscope on the right.
- **Vectorscope:** a centre box that grows with the zoom; the target boxes over the trace; the trace cut at the hue ring; no dot lattice at 5×.
- The display pass runs with AVX2 or AVX-512 (as `SCOPES_SIMD` chose): about 5 times faster than scalar, the same picture.

## Image

- `ghcr.io/leeo86/mxl-scopes:1.4.0`, built by the container workflow from the tag `v1.4.0` (= `8e9bfe7`).
- Digest: **sha256:b17ce98435659fb1b8b0ec7ac248bce1dfc7cbf6c75d3aa0f3bd274b2f5898b4** (the image index; pin it); linux/amd64 manifest `sha256:e87e3d76aeb857a049ce6c4aefa99f0bbc975df145642204924640279cb8eb86`.
- Unchanged: uid 1000, MXL 218ddaa.

## What changes for the platform

- **New settings** (catalog): `SCOPES_AFTERGLOW_MS` (integer 0–2000, default 160), `SCOPES_LAYOUT` (`single` or `split`, default `single`), `SCOPES_SPLIT_RATIO` (integer 50–80, default 67). New value of `SCOPES_MODE`: `yrgb-parade`.
- **New metric:** `mxl_scopes_output_flow_restored_total`.
- `/api/v1/output` has `split_x` in the split layout.
- The rollback note above.

## Tested

- CI green: build and unit tests, TSan, Dockerfile, image; scalar, AVX2 and AVX-512 render the same bytes.
- Live tests on test-all with the test builds (2026-12-01/02) by the test users and the platform; their corrections are in this release.
