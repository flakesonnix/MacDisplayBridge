# MacDisplayBridge

Open individual Linux application windows on a macOS desktop. X11 apps use
XQuartz in rootless mode. Wayland apps connect to a small compositor on Linux;
the macOS viewer creates an AppKit window for each Wayland toplevel. Run the
Linux apps on an SSH-accessible machine or VM.

## Screenshots

The Wayland demo running on Linux, shown as two native macOS windows on the desktop:

![Wayland demo windows on the macOS desktop](docs/screenshots/wayland-desktop.png)
![Wayland demo window](docs/screenshots/wayland-demo.png)
![Second Wayland demo window](docs/screenshots/wayland-second-window.png)

## Wayland

On the Mac, install the Apple Command Line Tools if needed, then run `make`
from this directory. The viewer is `build/macdisplay-wayland`.

On the Linux host, install the compiler and Wayland development dependencies
(Debian/Ubuntu package names):

```sh
sudo apt install build-essential pkg-config libwayland-dev wayland-protocols libxkbcommon-dev
```

From the Mac, copy and build the Linux component. Replace `user@linux-host`
with your SSH destination or a host alias:

```sh
ssh user@linux-host 'mkdir -p "$HOME/macdisplay-guest"'
scp guest/Makefile guest/compositor.c guest/demo.c user@linux-host:macdisplay-guest/
ssh user@linux-host 'make -C "$HOME/macdisplay-guest"'
```

On NixOS, you can build in a temporary development shell instead:

```sh
ssh user@linux-host 'cd "$HOME/macdisplay-guest" && nix-shell -p gcc gnumake pkg-config wayland wayland-protocols libxkbcommon linuxHeaders --run make'
```

Start the viewer in a Mac terminal and leave it running:

```sh
build/macdisplay-wayland user@linux-host ./macdisplay-guest/macdisplay-wayland
```

In another terminal, launch the demo as the **same Linux user**. Its window
appears on the Mac; click and resize it to exercise the return path:

```sh
ssh user@linux-host 'WAYLAND_DISPLAY=wayland-mac ./macdisplay-guest/macdisplay-demo'
```

Run the same command again for a second window. The demo takes an optional
window title as its argument. You can also launch a compatible
software-rendered Wayland app. For example, try
`GDK_BACKEND=wayland WAYLAND_DISPLAY=wayland-mac your-app` on Linux. Use
`--socket NAME` after the remote executable and set `WAYLAND_DISPLAY=NAME` on
the app if you need a second compositor session. If SSH doesn't set
`XDG_RUNTIME_DIR`, create a private directory on Linux
(`install -d -m 700 "$HOME/.macdisplay-runtime"`) and export
`XDG_RUNTIME_DIR="$HOME/.macdisplay-runtime"` in both the compositor's and
the client's environment.

The viewer uses standard SSH configuration and host keys. The compositor opens
a user-local Wayland socket; the bridge uses the encrypted SSH session's
standard input and output. It sends copied `wl_shm` pixels and receives
window resize, close, and input events. It works best for small
software-rendered windows on a LAN or a local VM.

This prototype implements `xdg_toplevel` windows, XRGB8888/ARGB8888 shared
memory buffers, and basic input. GPU buffers, popups, subsurfaces, clipboard,
drag and drop, IMEs, and non-US keyboard layouts are outside this first version.
An app that requests an `xdg_popup` is disconnected. Toolkit compatibility
depends on which Wayland features the app requires.

## X11

Install [XQuartz](https://www.xquartz.org/). Leave **Full-screen mode** off for
rootless operation. If `DISPLAY` is missing after installation, log out of
macOS and back in. On the Linux host, `sshd` must allow X11 forwarding and
`xauth` must be installed.

```sh
bin/x11mac doctor
bin/x11mac demo
bin/x11mac ssh user@linux-host xterm
```

`demo` launches XQuartz's local `xclock`. The last command opens a Linux X11
application over SSH using untrusted X11 forwarding; install `xterm` on Linux
or substitute another X11 app. For a local X11 program, use
`bin/x11mac run -- PROGRAM [ARGS...]`. For apps that require trusted X11
forwarding, opt in with `bin/x11mac ssh --trusted user@linux-host xterm`.
