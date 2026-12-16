#!/bin/sh
# Add the MeshCore repeater to a tezuka_fw checkout (tested on tag v0.3.24).
#   usage: tezuka/install.sh /path/to/tezuka_fw
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(dirname "$HERE")
TZ=${1:?usage: $0 /path/to/tezuka_fw}
[ -f "$TZ/external.desc" ] || { echo "$TZ is not a tezuka_fw tree"; exit 1; }

mkdir -p "$TZ/package/meshcore-sdr" "$TZ/app/meshcore-sdr"
cp "$HERE"/package/meshcore-sdr/* "$TZ/package/meshcore-sdr/"
chmod +x "$TZ/package/meshcore-sdr/S62meshcore"
cp "$HERE/Dashboard/meshcore.jsx" "$HERE/Dashboard/ltecal.jsx" "$TZ/Dashboard/"
# repeater sources, built by package/meshcore-sdr (MeshCore itself is downloaded at build time)
cp -r "$REPO/src" "$REPO/tools" "$REPO/CMakeLists.txt" "$TZ/app/meshcore-sdr/"
# menu entry, start-at-boot switch, package selection, MQTT client WebSockets,
# LTE calibration + Kalibrate stop/timeout, Maia page and spectrum frame-rate fixes
(cd "$TZ" && patch -p1 --forward < "$HERE/patches/0001-tezuka-v0.3.24-meshcore.patch")
echo "Done. Build with: ./build.sh libre"
