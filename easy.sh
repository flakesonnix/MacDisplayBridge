#!/usr/bin/env bash
# Easy mode — everything automatic.
#
#   ./easy.sh                          # detect SSH host, else boot a local VM;
#                                      # build viewer+guest if needed; sway nested
#   ./easy.sh user@linux-host          # explicit SSH host
#   ./easy.sh demo                     # demo app instead of sway
#   ./easy.sh --vm                     # force the built-in Alpine VM
#   MDB_HOST=user@linux-host ./easy.sh # host via environment
#
# Host and mode can be given in either order. The built-in VM reuses the
# portable QEMU + Alpine ISO from ~/Library/Application Support/NixOS Disk
# and stays running for the next run (MDB_VM_STOP=1 shuts it down on exit).
# Ctrl+C stops sway/the demo and the viewer.
set -euo pipefail

usage() {
    echo "usage: ./easy.sh [user@linux-host] [sway|demo] [--vm]   (no args = fully automatic)" >&2
    echo "       MDB_HOST=user@linux-host ./easy.sh [sway|demo]" >&2
    exit 2
}

HOST=${MDB_HOST:-}
MODE=sway
VMODE=${MDB_VM:-0}
for arg in "$@"; do
    case "$arg" in
        sway|demo) MODE=$arg ;;
        --vm) VMODE=1 ;;
        *) [ -z "$HOST" ] && HOST=$arg || usage ;;
    esac
done

ROOT=$(cd -- "$(dirname -- "$0")" && pwd)
cd "$ROOT"

# Word-splitting intentional: allows MDB_SSH="ssh -F cfg -p 2222".
SSH=(${MDB_SSH:-ssh})

# Deterministic guest runtime dir, independent of the SSH session environment.
RT='XDG_RUNTIME_DIR=$HOME/.macdisplay-runtime'

[ -x build/macdisplay-wayland ] || make >/dev/null

# --- built-in Alpine VM (used when no SSH host is available/given) ----------
SUPPORT="$HOME/Library/Application Support/NixOS Disk"
VM_DIR=${MDB_VM_DIR:-$HOME/.local/share/macdisplaybridge/vm}

free_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'
}

vm_ssh_config() {
    mkdir -p "$VM_DIR"
    cat > "$VM_DIR/ssh_config" <<EOF
Host wayland-vm
  HostName 127.0.0.1
  Port $1
  User wayland
  IdentityFile $VM_DIR/id_ed25519
  UserKnownHostsFile $VM_DIR/known_hosts
  StrictHostKeyChecking yes
  ServerAliveInterval 30
EOF
}

ensure_vm() {
    mkdir -p "$VM_DIR/http"
    [ -f "$VM_DIR/id_ed25519" ] || ssh-keygen -q -t ed25519 -N '' -f "$VM_DIR/id_ed25519"
    cp "$VM_DIR/id_ed25519.pub" "$VM_DIR/http/id_ed25519.pub"

    local port=${MDB_VM_PORT:-}
    [ -n "$port" ] || { [ -f "$VM_DIR/vm.port" ] && port=$(cat "$VM_DIR/vm.port"); }
    [ -n "$port" ] || port=$(free_port)
    echo "$port" > "$VM_DIR/vm.port"
    vm_ssh_config "$port"

    local pid=""
    [ -f "$VM_DIR/qemu.pid" ] && pid=$(cat "$VM_DIR/qemu.pid")
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        if ssh -F "$VM_DIR/ssh_config" -o BatchMode=yes -o ConnectTimeout=5 wayland-vm 'sudo -n true' 2>/dev/null; then
            echo "easy.sh: reusing running VM (port $port)"
            return 0
        fi
        echo "easy.sh: restarting unresponsive VM ..."
        kill "$pid" 2>/dev/null || true
        sleep 2
        kill -9 "$pid" 2>/dev/null || true
    fi

    local qemu=${MDB_QEMU:-$SUPPORT/qemu-portable/bin/qemu-system-x86_64}
    local iso=${MDB_ISO:-$SUPPORT/alpine-virt-3.25.1-x86_64.iso}
    local kernel=${MDB_KERNEL:-$SUPPORT/boot/vmlinuz-virt}
    local initrd=${MDB_INITRD:-$SUPPORT/boot/initramfs-virt}
    for f in "$qemu" "$iso" "$kernel" "$initrd"; do
        [ -f "$f" ] || { echo "easy.sh: VM file not found: $f (override with MDB_QEMU/MDB_ISO/MDB_KERNEL/MDB_INITRD)" >&2; exit 1; }
    done

    rm -f "$VM_DIR/serial.sock" "$VM_DIR/monitor.sock"
    echo "easy.sh: booting built-in Alpine VM (first run installs sway + build deps inside) ..."
    local largs=()
    [ -d "$SUPPORT/qemu-portable/share/qemu" ] && largs=(-L "$SUPPORT/qemu-portable/share/qemu")
    "$qemu" -no-user-config "${largs[@]}" \
        -machine q35 -accel hvf -cpu host -smp 4 -m 4096 \
        -kernel "$kernel" -initrd "$initrd" \
        -append "console=ttyS0,115200 modules=loop,squashfs,sd-mod,usbhid ip=dhcp quiet" \
        -drive "file=$iso,format=raw,media=cdrom,readonly=on" \
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$port-:22" \
        -device virtio-net-pci,netdev=net0 \
        -display none \
        -monitor "unix:$VM_DIR/monitor.sock,server=on,wait=off" \
        -chardev "socket,id=console,path=$VM_DIR/serial.sock,server=on,wait=off,logfile=$VM_DIR/serial.log,logappend=on" \
        -serial chardev:console \
        -pidfile "$VM_DIR/qemu.pid" -daemonize

    # Serve only the public key (for the guest's authorized_keys) during setup.
    local http_port; http_port=$(free_port)
    python3 -m http.server "$http_port" --bind 127.0.0.1 --directory "$VM_DIR/http" >/dev/null 2>&1 &
    local http_pid=$!

    python3 - "$VM_DIR" "$http_port" <<'PYEOF'
import re, socket, sys, time
state, http_port = sys.argv[1], sys.argv[2]
path = state + "/serial.sock"
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
deadline = time.time() + 60
while True:
    try:
        s.connect(path); break
    except OSError:
        if time.time() > deadline: sys.exit("easy.sh: VM serial socket never appeared")
        time.sleep(0.5)
s.settimeout(5)
buf = bytearray()
def read_until(needle, timeout):
    global buf
    needle = needle.encode(); end = time.time() + timeout
    while needle not in buf:
        if time.time() > end: raise TimeoutError("waiting for " + needle.decode())
        try: chunk = s.recv(4096)
        except socket.timeout: continue
        if not chunk: raise ConnectionError("serial closed")
        buf.extend(chunk)
    i = buf.index(needle) + len(needle)
    out = bytes(buf[:i]).decode(errors="replace"); del buf[:i]
    return out
def run(cmd, timeout=120, check=False):
    # Marker split as MDB_DO''NE: the tty echoes typed input, and the echoed
    # text must not contain the contiguous needle MDB_DONE.
    s.sendall((cmd + "; echo EXIT:$?\necho MDB_DO''NE\n").encode())
    out = read_until("MDB_DONE", timeout)
    m = re.findall(r"EXIT:(\d+)", out)
    code = int(m[-1]) if m else -1
    if check and code != 0:
        sys.exit(f"easy.sh: VM setup step failed ({code}): {cmd}\n{out[-2000:]}")
    return code
read_until("login:", 300)
s.sendall(b"root\n"); time.sleep(1)
try:
    read_until("Password:", 10); s.sendall(b"\n")
except TimeoutError:
    pass
run("echo MDB_SHELL_READY", 60)
run("printf '%s\\n' 'https://dl-cdn.alpinelinux.org/alpine/v3.25/main' 'https://dl-cdn.alpinelinux.org/alpine/v3.25/community' > /etc/apk/repositories", 30, check=True)
run("ip link set eth0 up; udhcpc -i eth0 || true", 90)
run("apk add --no-cache openssh sudo sway swaybg xwayland foot font-dejavu build-base pkgconf linux-headers wayland-dev wayland-protocols libxkbcommon-dev xkeyboard-config", 1500, check=True)
run("adduser -D wayland 2>/dev/null; passwd -d wayland; mkdir -p /home/wayland/.ssh", 60, check=True)
run("printf 'wayland ALL=(ALL) NOPASSWD: ALL\\n' > /etc/sudoers.d/wayland; chmod 440 /etc/sudoers.d/wayland; su wayland -c 'sudo -n whoami' | grep -qx root", 60, check=True)
run(f"wget -q -O /home/wayland/.ssh/authorized_keys http://10.0.2.2:{http_port}/id_ed25519.pub", 60, check=True)
run("chmod 700 /home/wayland/.ssh; chmod 600 /home/wayland/.ssh/authorized_keys; chown -R wayland:wayland /home/wayland; test -s /home/wayland/.ssh/authorized_keys", 60, check=True)
run("rc-service sshd start || /usr/sbin/sshd", 60, check=True)
print("VM guest setup complete", flush=True)
PYEOF
    local setup_rc=$?
    kill "$http_pid" 2>/dev/null || true
    wait "$http_pid" 2>/dev/null || true
    [ "$setup_rc" -eq 0 ] || { echo "easy.sh: VM setup failed (see $VM_DIR/serial.log)" >&2; exit 1; }

    for i in $(seq 1 30); do
        ssh-keyscan -p "$port" -t ed25519 127.0.0.1 > "$VM_DIR/known_hosts" 2>/dev/null && break
        sleep 2
    done
    for i in $(seq 1 30); do
        ssh -F "$VM_DIR/ssh_config" -o BatchMode=yes -o ConnectTimeout=5 wayland-vm true 2>/dev/null && break
        sleep 2
        [ "$i" = 30 ] && { echo "easy.sh: VM did not start answering SSH (see $VM_DIR/serial.log)" >&2; exit 1; }
    done
    echo "easy.sh: VM ready on 127.0.0.1:$port"
}

# --- pick the host: explicit/MDB_HOST > auto-detect > built-in VM ----------
if [ -z "$HOST" ] && [ "$VMODE" != 1 ]; then
    for cand in $(awk '/^Host[[:space:]]/{for(i=2;i<=NF;i++) if($i!~/[*?]/) print $i}' ~/.ssh/config 2>/dev/null | sort -u); do
        case "$cand" in github.com|gitlab.com|bitbucket.org|codeberg.org|sr.ht) continue ;; esac
        if "${SSH[@]}" -o BatchMode=yes -o ConnectTimeout=4 "$cand" 'test "$(uname -s)" = Linux' 2>/dev/null; then
            HOST=$cand
            echo "easy.sh: auto-detected host $HOST"
            break
        fi
    done
fi

if [ "$VMODE" = 1 ] || [ -z "$HOST" ]; then
    ensure_vm
    HOST=wayland-vm
    SSH=(ssh -F "$VM_DIR/ssh_config")
    export MDB_SSH="ssh -F $VM_DIR/ssh_config"
    export MDB_SSH_OPTIONS="-F $VM_DIR/ssh_config"
fi

"${SSH[@]}" -o ConnectTimeout=10 "$HOST" true \
    || { echo "easy.sh: cannot SSH to '$HOST'. Use a real destination, e.g. user@192.168.1.10 or an alias from ~/.ssh/config (see 'ssh -G <alias>'), or run with --vm." >&2; exit 1; }

"${SSH[@]}" "$HOST" "mkdir -p \$HOME/.macdisplay-runtime && chmod 700 \$HOME/.macdisplay-runtime"

# Auto-build the guest component on the host if it is missing.
if ! "${SSH[@]}" "$HOST" 'test -x $HOME/macdisplay-guest/macdisplay-wayland'; then
    echo "easy.sh: building guest on $HOST (first run only) ..."
    tar -C guest -cf - Makefile compositor.c demo.c \
        | "${SSH[@]}" "$HOST" 'mkdir -p ~/macdisplay-guest && tar -xf - -C ~/macdisplay-guest'
    "${SSH[@]}" "$HOST" 'cd ~/macdisplay-guest && { make >/dev/null || { command -v nix-shell >/dev/null && nix-shell -p gcc gnumake pkg-config wayland wayland-protocols libxkbcommon linuxHeaders --run make >/dev/null || /nix/var/nix/profiles/default/bin/nix-shell -p gcc gnumake pkg-config wayland wayland-protocols libxkbcommon linuxHeaders --run make >/dev/null; }; }' \
        || { echo "easy.sh: guest build failed on '$HOST' — install the build dependencies there (see README) or build it manually." >&2; exit 1; }
fi

# Viewer in the background: runs the guest compositor over SSH.
./build/macdisplay-wayland "$HOST" sh -c "$RT exec ./macdisplay-guest/macdisplay-wayland" &
VIEWER=$!
cleanup() {
    kill ${VIEWER:-} 2>/dev/null || true
    if [ "$VMODE" = 1 ] && [ "${MDB_VM_STOP:-0}" = 1 ] && [ -f "$VM_DIR/qemu.pid" ]; then
        kill "$(cat "$VM_DIR/qemu.pid")" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

# Wait until the compositor socket exists (avoids a startup race).
"${SSH[@]}" "$HOST" "RT=\$HOME/.macdisplay-runtime; for i in \$(seq 1 50); do [ -S \"\$RT/wayland-mac\" ] && exit 0; sleep 0.2; done; exit 1" \
    || { echo "easy.sh: compositor did not start — see viewer output above" >&2; exit 1; }

case "$MODE" in
    sway)
        # Launch sway with Mod1 (Alt) instead of the default Mod4 (Super):
        # copy the guest's sway config and rewrite only the $mod line.
        "${SSH[@]}" "$HOST" "RT=\$HOME/.macdisplay-runtime; SRC=\$HOME/.config/sway/config; [ -f \"\$SRC\" ] || SRC=/etc/sway/config; if [ -f \"\$SRC\" ]; then sed 's/^set \\\$mod Mod4/set \$mod Mod1/' \"\$SRC\" > \"\$RT/sway-config\"; else printf 'set \$mod Mod1\\nbindsym \$mod+Return exec foot\\n' > \"\$RT/sway-config\"; fi"
        "${SSH[@]}" "$HOST" "$RT WLR_BACKENDS=wayland WAYLAND_DISPLAY=wayland-mac sway -c \$HOME/.macdisplay-runtime/sway-config" ;;
    demo) "${SSH[@]}" "$HOST" "$RT WAYLAND_DISPLAY=wayland-mac ./macdisplay-guest/macdisplay-demo" ;;
    *) usage ;;
esac
