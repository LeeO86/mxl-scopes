#!/bin/bash
# Writes the list of the third-party software in the image and the licence texts:
#   docker/third-party.sh OUT  ->  OUT/THIRD_PARTY_LICENSES.md, OUT/licenses/<name>.txt
# Runs in the build stage of docker/Dockerfile, which has all the sources; a missing licence text ends it with an
# error. The copy in the repository is the output of the last run (README "Licence").
set -euo pipefail
out=$1
repo=$(cd "$(dirname "$0")/.." && pwd)
: "${MXL_REF:?}" "${NMOS_CPP_REF:?}" "${MEDIAMTX_VERSION:?}"
: "${MXL_SRC:=/tmp/mxl}" "${NMOS_SRC:=/opt/nmos-cpp}" "${BLEND2D_SRC:=$repo/build/_deps/blend2d_src-src}" "${VUE_LICENSE:=/tmp/vue-LICENSE}"
vcpkg=$MXL_SRC/build/vcpkg_installed/x64-linux/share
vendored=$repo/third_party
nmos_vendored=$NMOS_SRC/Development/third_party
mkdir -p "$out/licenses"
list=$out/THIRD_PARTY_LICENSES.md

# row <name> <version> <licence> <source> <use> <file with the licence text, or - when the image has it elsewhere>
row() {
    local text="licenses/$1.txt"
    if [ "$6" = - ]; then text=$7; else cp "$6" "$out/$text"; fi
    echo "| $1 | $2 | $3 | $4 | $5 | \`$text\` |" >> "$list"
}
port() { sed -n "/\"versionInfo\"/{s/.*: \"\(.*\)\".*/\1/p;q}" "$vcpkg/$1/vcpkg.spdx.json"; }
package() { dpkg-query -W -f '${Version}' "$1"; }
mit() { printf '%s\n\n' "$1"; sed -n '/^Permission is hereby granted/,$p' "$vcpkg/fmt/copyright" | sed '/^--- Optional/,$d'; }

cat > "$list" <<'TEXT'
# Third-party software in the image

Made by `docker/third-party.sh` during the image build. The source code of mxl-scopes is MIT (`LICENSE`). The container image is not only MIT: it ships FFmpeg as Ubuntu builds it (with x264), under the GPL, version 2 or later, and `mxl-scopes` in it is linked with that FFmpeg and with Apache-2.0 code. The binary in the image is therefore distributed under the GPL, version 3, as a whole. `NOTICE` names the code taken from sibling projects, some of it Apache-2.0. In the image this file and the licence texts are in `/usr/share/doc/mxl-scopes/`; a text is named there relative to that directory.

| Name | Version | Licence | Source | Use | Text |
| --- | --- | --- | --- | --- | --- |
TEXT

row MXL "$MXL_REF" Apache-2.0 https://github.com/dmf-mxl/mxl "shared library" "$MXL_SRC/LICENSE.txt"
row fmt "$(port fmt)" MIT https://github.com/fmtlib/fmt "in libmxl" "$vcpkg/fmt/copyright"
row spdlog "$(port spdlog)" MIT https://github.com/gabime/spdlog "in libmxl" "$vcpkg/spdlog/copyright"
row stduuid "$(port stduuid)" MIT https://github.com/mariusbancila/stduuid "in libmxl" "$vcpkg/stduuid/copyright"
row ms-gsl "$(port ms-gsl)" MIT https://github.com/microsoft/GSL "in libmxl" "$vcpkg/ms-gsl/copyright"
row libuuid "$(port libuuid)" BSD-3-Clause https://sourceforge.net/projects/libuuid/ "in libmxl" /usr/share/doc/uuid-dev/copyright
row picojson 1.3.0 BSD-2-Clause https://github.com/kazuho/picojson "in the binary and in libmxl" "$vcpkg/picojson/copyright"
row nmos-cpp "$NMOS_CPP_REF" Apache-2.0 https://github.com/sony/nmos-cpp "in the binary, with the AMWA NMOS schemas (Apache-2.0)" "$NMOS_SRC/LICENSE"
mit "$(sed -n '/^# jwt-cpp/,$p' "$nmos_vendored/jwt-cpp/README.md")" > "$out/jwt-cpp.tmp"
row jwt-cpp "as in nmos-cpp" MIT https://github.com/Thalhammer/jwt-cpp "in the binary" "$out/jwt-cpp.tmp"
mit "$(cat "$nmos_vendored/nlohmann/README.md")" > "$out/nlohmann.tmp"
row nlohmann-json 3.11.3 MIT "https://github.com/nlohmann/json, https://github.com/pboettch/json-schema-validator" "in the binary, with its schema validator" "$out/nlohmann.tmp"
rm "$out/jwt-cpp.tmp" "$out/nlohmann.tmp"
row websocketpp "$(package libwebsocketpp-dev)" BSD-3-Clause https://github.com/zaphoyd/websocketpp "in the binary (headers)" /usr/share/doc/libwebsocketpp-dev/copyright
row boost "$(package libboost1.83-dev)" BSL-1.0 https://www.boost.org "in the binary (headers); its libraries are Ubuntu packages" /usr/share/doc/libboost1.83-dev/copyright
row blend2d 0.21.2 Zlib https://blend2d.com "in the binary" "$BLEND2D_SRC/LICENSE.md"
row asmjit "as in blend2d" Zlib https://asmjit.com "in the binary" "$BLEND2D_SRC/3rdparty/asmjit/LICENSE.md"
row stb "image_write 1.16" "MIT or public domain" https://github.com/nothings/stb "in the binary" <(sed -n '/^This software is available under 2 licenses/,/^\*\//p' "$vendored/stb/stb_image_write.h")
row font8x8 "font8x8_basic.h" "public domain" https://github.com/dhepper/font8x8 "in the binary" <(sed -n '1,/\*\//p' "$vendored/font8x8_basic.h")
row dejavu-sans 2.37 "Bitstream Vera and Arev licences" https://dejavu-fonts.github.io "font in the binary" "$vendored/dejavu/LICENSE"
row vue "$(sed -n '/"node_modules\/vue": {/,/}/s/.*"version": "\(.*\)".*/\1/p' "$repo/web/package-lock.json")" MIT https://github.com/vuejs/core "in the web UI" "$VUE_LICENSE"
row MediaMTX "$MEDIAMTX_VERSION" MIT https://github.com/bluenviron/mediamtx "separate program; its Go modules are in its go.mod" - /usr/share/doc/mediamtx/LICENSE

cat >> "$list" <<'TEXT'

The rest of the image are packages of Ubuntu 24.04, among them FFmpeg (built by Ubuntu with x264: GPL-2.0-or-later), OpenSSL, cpprestsdk and curl. Their names and versions are in `ubuntu-packages.txt` next to this file in the image, their licence texts in `/usr/share/doc/<package>/copyright`, their sources at https://launchpad.net/ubuntu.
TEXT
if find "$out/licenses" -type f -size -40c | grep .; then
    echo "licence text missing or empty" >&2
    exit 1
fi
chmod -R a+rX "$out"
