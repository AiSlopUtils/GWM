# GWM — Geo's Window Manager

An **infinite-canvas desktop environment** for Linux/Xorg, in a single C file.

Windows live at coordinates on an unbounded 2D canvas. A viewport (pan offset +
zoom factor) decides what you see. **Zoom is pure display scaling**: window
contents are scaled like an image by the compositor — apps never resize or
reflow when you zoom. And **zoom is permanent and fully interactive**: you can
click, type, scroll and drag windows at any zoom level, and the zoom stays
where you put it. GWM is an XRender **compositor**, which also draws the
window decorations and animates pan/zoom transitions smoothly.

## Building

```sh
sudo apt install build-essential libx11-dev libxext-dev libxrender-dev \
                 libxcomposite-dev libxdamage-dev libxfixes-dev \
                 libxinerama-dev
make
sudo make install        # installs /usr/local/bin/gwm
```

Needs the X Composite, Render, and Damage extensions (present on any stock
Xorg). Without `libxdamage-dev` it builds in poll-repaint mode using the
vendored headers in `vendor/` — fine for testing, slightly higher idle CPU.
Optional: `libimlib2-dev` at build time enables wallpaper support.

### Tests and development tools

Run the X11 regression suite on a private virtual display. On Debian or
Ubuntu, install the following additional packages and run the tests.

```sh
sudo apt install xvfb xauth x11-utils x11-xserver-utils libxtst-dev python3
make test
make -B test HAVE_DAMAGE=0 HAVE_XINERAMA=0
make -B                         # return to the auto-detected build
```

`make tools` builds `demoapp`, a window that prints the coordinates of each
click, and `xdo`, a small XTest input driver. Both use the current display.
For example, on a test display with GWM running, try
`./xdo down Super_L key equal up Super_L wait 500 move 320 330 click 1`.

## Running

```sh
echo 'exec gwm' > ~/.xinitrc
startx
```

To pick GWM from a display manager (GDM/LightDM/SDDM) instead of startx,
install a session entry:

```sh
sudo tee /usr/share/xsessions/gwm.desktop >/dev/null <<'EOF'
[Desktop Entry]
Name=GWM
Comment=Infinite-canvas window manager
Exec=gwm
Type=Application
EOF
```

GTK/GNOME apps need a D-Bus session; display managers provide one. With
startx, use `exec dbus-launch --exit-with-session gwm` in `~/.xinitrc`.

### ASUS DialPad with startx

Turn **clockwise** to zoom the canvas in and **counterclockwise** to zoom out.
Each step works like Super+wheel at the pointer. The GWM layout applies in
every app, including Firefox and VS Code. It keeps the model's center button
and Shift+turn volume controls. Ordinary mouse and touchpad scrolling still
work as usual.

1. Run `make && sudo make install` in GWM to install `gwm`, `gwm-dialpad`
   and the zoom layout. The driver is optional and installed separately.
2. If needed, install the [ASUS DialPad driver](https://github.com/asus-linux-drivers/asus-dialpad-driver/tree/v2.6.1)
   for X11. Its v2.6.1 [installer sends hardware information, including
   the laptop UUID](https://github.com/asus-linux-drivers/asus-dialpad-driver/blob/v2.6.1/install_finished_send_anonymous_report.sh).
   Run it as your regular user, choose your model, answer **no** to the
   systemd service, and reboot when prompted.

   ```sh
   git clone --branch v2.6.1 https://github.com/asus-linux-drivers/asus-dialpad-driver.git
   cd asus-dialpad-driver
   XDG_SESSION_TYPE=x11 bash install.sh
   ```

   Run only one copy of the driver. If you already enabled its user service,
   switch to launching it from `startx` with
   `systemctl --user disable --now "asus_dialpad_driver@$USER.service"`.
3. In `~/.xinitrc`, insert the first line below just before your existing
   `exec` line. Use your model name without `.py` (`proartp16`,
   `asusvivobook16x` or `zenbookpro14`).

   ```sh
   gwm-dialpad proartp16 &
   exec gwm
   ```

4. Start a fresh X session. Hold the touchpad's top-right icon for one second
   with any co-activator key you chose, release it, then turn the dial.
   The default step is 90°. For finer control, lower `default_treshold`
   in `/usr/share/asus-dialpad-driver/dialpad_dev`.

For a custom driver location, set `ASUS_DIALPAD_DIR` to its install directory.
The launcher uses the driver's own Python environment and reads the dial
geometry from its stock layout. To check zoom independently, run `gwm --zoom-in` or
`gwm --zoom-out` in a terminal inside GWM. Super+0 resets zoom.

## Keybindings

Mod = Super (the Windows key).

| Keys | Action |
|---|---|
| `Mod+Arrow keys` | pan the canvas |
| `Mod+=` / `Mod+-` | zoom in / out (out: smooth image-like scaling; in: sharp whole steps, 100→200→300→400%) |
| `Mod+scroll wheel` | zoom at the cursor |
| `Mod+0` | reset zoom to 100% |
| `Mod+R` | launcher — type a command, `Tab` completes, `Enter` runs. The last 5 commands you've run appear below the input box; click one to run it again |
| `Mod+M` | Task manager with system graphs, a RAM-sorted window list and system tray. Scroll with the wheel and double-click a row to restore a window and switch to it. |
| `Mod+1…9` | Switch workspace. Each workspace remembers its pan and zoom. |
| `Mod+Shift+1…9` | Move the focused window to another workspace, keeping it in view. |
| `PrintScreen` | Save the monitor under the pointer as a PNG in `$TMPDIR` (default `/tmp`). Captures in the same second get numbered suffixes. |
| `Mod+Enter` | spawn a terminal |
| `Mod+Shift+Left/Right` | snap focused window to left / right half |
| `Mod+Shift+Up` | toggle maximize |
| `Mod+Shift+Down` | restore snapped window |
| `Mod+Tab` | cycle focus (flies to the window) |
| `Mod+F` | maximize the focused window (toggle — same as the green title-bar button) |
| `Mod+Q` | close window |
| `Mod+L` | lock the screen (runs the `locker` command from the config; install `i3lock`) |
| `Mod+Shift+L` | log out (ends the session, back to the login screen) |
| `Mod+Shift+E` | quit GWM |
| `Mod+Left-drag` | Move a window. Release at the left or right edge for half-screen tiling, at the top to maximize, or in a corner for quarter tiling. |
| `Mod+Right-drag` | resize window |

**Window decorations** work without a modifier. The red button closes a window,
yellow minimizes it and green toggles maximize. Restore minimized windows
from `Mod+M`. Click the title bar to focus and raise a window. Drag it to
move or snap the window, or drag a border or corner to resize. At very small
zoom levels the buttons disappear and the entire title bar becomes a drag
area. Drag empty canvas to pan. Focus follows the mouse.

EWMH support includes `_NET_WM_STATE_FULLSCREEN` (browser F11 / video
fullscreen fills the viewport with no decorations), `_NET_ACTIVE_WINDOW`
(apps asking for attention fly the canvas to them), and `_NET_CLIENT_LIST`
(wmctrl and scripts work). GWM is also the XEmbed system tray manager: tray
apps (nm-applet, pavucontrol, blueman, ...) dock their icons into the bottom
row of the `Mod+M` panel and are fully clickable there.

## Configuration

GWM reads `~/.config/gwm/config.yml` (or `~/.gwm.yml`) at startup, and
writes a commented default on first run. A pre-rename
`~/.config/infinawm/config.yml` is still read as a fallback:

```yaml
# programs launched once at startup, separated by spaces
autostart: "nm-applet pavucontrol xterm"

# colors, hex (#rgb / #rrggbb)
background_color: "#000000"
border_color: "#ffffff"
focus_color: "#4a90e2"

# wallpaper (png/jpg). Scaled to cover the screen and screen-FIXED:
# windows pan and zoom over it, the background never moves.
background_image: "~/Pictures/wall.png"

# battery shown in the Mod+M panel: a name from /sys/class/power_supply
# (e.g. BAT0, BAT1). Empty = auto-detect the first battery.
battery: "BAT0"

# low-battery popup threshold (%). A warning appears when the battery
# drops to or below this level while discharging. Set to 0 to disable.
battery_warn: 15
```

Wallpaper support needs Imlib2 at build time (`sudo apt install
libimlib2-dev`, then rebuild) — without it the image setting is ignored and
the flat background color is used.

## How it works

- The WM takes `SubstructureRedirect` on the root and redirects all windows
  offscreen with `XCompositeRedirectSubwindows(..., Manual)`.
- Each frame it composites every window's backing pixmap onto a backbuffer,
  scaled by the zoom factor with `XRenderSetPictureTransform` (bilinear) —
  that's the image-like zoom. Title bars, buttons and borders are drawn
  straight into the backbuffer — clients are never reparented or resized by
  zooming.
- Input while zoomed uses a **pointer-anchored layout**. GWM aligns the X11
  windows with the rendered pixel under the cursor as it moves. Before
  dispatching a click or wheel event, GWM checks the layout again at the
  exact press coordinates. Distant windows are parked outside the viewport
  to avoid wrapping X11's 16-bit positions.
- Decoration input (title bars, resize bands) is caught by one invisible
  `InputOnly` "frame" window per client, stacked directly beneath it.
- Pan/zoom changes animate by easing the viewport toward its target each frame.
- The launcher is a tiny built-in bar (no dmenu dependency) with PATH scanning
  and Tab completion.

## Repo layout

```
src/gwm.c           the entire WM + compositor
Makefile            auto-detects dev headers, falls back to vendor/
vendor/             minimal X11 extension headers for header-less builds
tools/              XTest input driver and demo window
tests/              Xvfb regression tests
```

Multi-monitor: the canvas pans and zooms as one large viewport spanning all
monitors, but snapping, `Mod+F` maximize, and fullscreen target the monitor
the window is on, and the wallpaper is duplicated per monitor (needs
`libxinerama-dev` at build time; without it everything spans).

Known limitations: windows that set minimum size hints can still be resized
smaller (apps clamp themselves when they care).
