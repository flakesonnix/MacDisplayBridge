#!/usr/bin/env bash
# Easy mode: start the Mac viewer and sway nested inside it (or the demo app).
#
#   ./easy.sh user@linux-host          # sway nested, shown on your Mac
#   ./easy.sh user@linux-host demo     # just the demo app window
# (replace user@linux-host with your real SSH destination or ~/.ssh/config alias)
#
# Prerequisite: the guest is built in ~/macdisplay-guest on the Linux host
# (see README). Ctrl+C stops both sway and the viewer.
set -euo pipefail

HOST=${1:?usage: ./easy.sh user@linux-host [sway|demo]  (use your real SSH host or alias)}
MODE=${2:-sway}
ROOT=$(cd -- "$(dirname -- "$0")" && pwd)
cd "$ROOT"

# Word-splitting intentional: allows MDB_SSH="ssh -F cfg -p 2222".
SSH=(${MDB_SSH:-ssh})

# Deterministic guest runtime dir, independent of the SSH session environment.
RT='XDG_RUNTIME_DIR=$HOME/.macdisplay-runtime'

[ -x build/macdisplay-wayland ] || make >/dev/null

"${SSH[@]}" -o ConnectTimeout=10 "$HOST" true \
    || { echo "easy.sh: cannot SSH to '$HOST'. Replace the placeholder with a real destination, e.g. ./easy.sh user@192.168.1.10 or an alias from ~/.ssh/config (see 'ssh -G <alias>')." >&2; exit 1; }

"${SSH[@]}" "$HOST" "mkdir -p \$HOME/.macdisplay-runtime && chmod 700 \$HOME/.macdisplay-runtime && test -x \$HOME/macdisplay-guest/macdisplay-wayland" \
    || { echo "easy.sh: SSH works, but the guest build is missing at ~/macdisplay-guest on '$HOST' — build it first (see README)" >&2; exit 1; }

# Viewer in the background: runs the guest compositor over SSH.
./build/macdisplay-wayland "$HOST" sh -c "$RT exec ./macdisplay-guest/macdisplay-wayland" &
VIEWER=$!
trap 'kill $VIEWER 2>/dev/null || true' EXIT INT TERM

# Wait until the compositor socket exists (avoids a startup race).
"${SSH[@]}" "$HOST" "RT=\$HOME/.macdisplay-runtime; for i in \$(seq 1 50); do [ -S \"\$RT/wayland-mac\" ] && exit 0; sleep 0.2; done; exit 1" \
    || { echo "easy.sh: compositor did not start — see viewer output above" >&2; exit 1; }

case "$MODE" in
    sway) "${SSH[@]}" "$HOST" "$RT WLR_BACKENDS=wayland WAYLAND_DISPLAY=wayland-mac sway" ;;
    demo) "${SSH[@]}" "$HOST" "$RT WAYLAND_DISPLAY=wayland-mac ./macdisplay-guest/macdisplay-demo" ;;
    *) echo "usage: ./easy.sh user@linux-host [sway|demo]" >&2; exit 2 ;;
esac
