# MacDock

A tiny, macOS-style dock and LXQt panel replacement for X11, written in C with
Cairo and Xlib. It is built for low-end machines: **one thread, no GPU, no
compositor, no Electron/WebKit/Qt runtime**, and it sleeps completely while
nothing is happening.

![MacDock idle](docs/screenshot.png)
![MacDock hover magnification](docs/hover.png)

## What it replaces

The old LXQt panel showed a flat, cramped strip of task buttons. MacDock turns
that strip into a floating glass shelf in the middle of the bottom edge:

- **No reserved blank strip** — like the macOS Dock, MacDock floats over the
  bottom of the screen and publishes no EWMH strut. Maximized windows extend
  all the way to the bottom edge behind it, with the dock overlaying their
  lower edge.
- **Compact by default** — 40 px icons in a 62 px shelf (~550–630 px wide with
  the default pinned apps and a few tray icons), instead of a chunky taskbar.
- **Auto-hide with slide animation** — after you open/activate an app (or
  click Trash), or after the pointer leaves the shelf, the dock snaps back to
  its resting layout and smoothly slides down off-screen. Move the cursor to
  the bottom edge of the screen (the old shelf gap) and it rises back up with
  the same spring animation. Hover magnification and tooltips start once the
  rising shelf reaches its resting position, so a cursor resting in the bottom
  edge strip does not flash a tooltip in and collapse it again; moving onto
  the shelf during the slide starts hover as soon as it lands. The dock stays
  up while the cursor is on the bottom edge, the shelf, or a tray icon, and
  slides away again when you leave.
- **Smooth rounded corners** — the glass shelf is drawn as an anti-aliased
  Cairo surface with a 2 px transparent margin, and the X bounding/input shape
  follows the rendered anti-aliased silhouette rather than a coarse integer
  arc. Corners stay smoothly curved with or without a compositor, and the
  outer desktop keeps showing live outside the shelf.
- **Glass shelf** — deep slate glass with cool light pools, top sheen, rim
  light and crisp inner highlights. It is a self-contained surface, so it looks
  good over a dark editor, a bright browser or the desktop.
- **Real Dock magnification** — moving the pointer along the shelf smoothly
  enlarges the hovered icon and its neighbours. The shelf grows and re-centres
  itself with the icons, and the icons lift up out of the shelf. Springs run at
  60 fps only while something is moving.
- **Hover tooltips** — a small glass label above the icon ("Brave", "Files",
  "Volume 50%", the full date, ...), fading in and out.
- **Tight hover shape** — while hovering, only the shelf, the opaque lifted-icon
  silhouettes and the tooltip are drawn by the dock; the rest of the desktop
  keeps animating and stays click-through, and lifted icons remain clickable.
  During layout animation the hover shape only grows, then tightens to the
  exact silhouette once the icons settle, so the window below never flashes
  black while it repaints.
- **Running indicators** — running apps get a soft dot under the icon; the
  active app's dot is brighter and larger. With `auto_hide=0`, launching an app
  also plays a short two-hop Dock bounce.
- **Pinned + running apps** — your pinned favourites stay on the left; any
  other running window shows up automatically as a temporary icon (popping in
  at its slot) and disappears when its last window closes. Clicking a running
  app raises it (or cycles through its windows); clicking a non-running app
  launches it.
- **Launchpad-style Applications button** — the colourful 3×3 grid on the far
  left opens `lxqt-runner` (the old Alt+F2 launcher).
- **Right-hand cluster** — divider, Trash, XEmbed system tray, speaker and clock:
  - Trash opens `pcmanfm-qt trash:///`.
  - Tray icons (`nm-applet`, Discord, etc.) are embedded natively via XEmbed
    and sit on subtle dark rounded tiles, so clients that draw opaque black
    windows still look like neat macOS-style utility buttons.
  - Speaker: left click mutes/unmutes, scroll wheel changes volume by 5%,
    right click opens `pavucontrol-qt`. The tooltip shows the current level.
  - Clock: time + date, tooltip shows the full weekday/date; updates once a
    minute with no polling loop.
- **Desktop entry support** — `.desktop` files are read from
  `~/.local/share/applications`, `/usr/share/applications` and Flatpak/Snap
  exports. Window matching uses `StartupWMClass`, desktop ID and
  `_NET_WM_PID` + `/proc/<pid>/cmdline`.
- **Crisp built-in vector icons** for Files (finder-style face), Terminal,
  Trash and Applications, drawn with Cairo at the icon cache resolution. Other
  apps use their PNG icon (hicolor / Oxygen / Adwaita); if there is no PNG, a
  pleasant gradient tile with initials is generated.

## Performance on the target machine

Measured on the live LXQt session (`i3-3110M`, 8 GB RAM, 1280×720, Xorg,
Openbox, C `-O2`, binary `~/.local/bin/macdock`, single thread):

| Metric | Result |
| --- | --- |
| Idle CPU (20 s while hidden, spanning a clock minute tick) | **0.0 %** — `0` jiffies consumed |
| Idle resident memory (`VmRSS`) | **~14.3–16.9 MB** (fresh start ~14.3; up to ~16.9 after reveal/hover/launch activity and extra tray clients) |
| Resident memory while magnifying / tooltip visible | **~16.3–17.7 MB** |
| Peak resident memory (`VmHWM`) after hover + launch/close tests | **~16.4–17.7 MB** (still under the 20 MB target) |
| Threads | **1** |

The old `lxqt-panel` process used ~84 MB RSS on the same machine. Runtime
dependencies are only `libc`, `libcairo`, `libX11`, `libXext`, `libm`,
`libpng`, `libfontconfig`, `libfreetype`, `libpixman` and `libz` (all already
installed on a typical LXQt system).

### Why idle CPU is 0 %

- The main loop is a single `poll()` on the X11 socket. There is no periodic
  heartbeat ticker, no background thread and no polling for window lists.
- Window switches arrive as `PropertyNotify` events on the EWMH root properties
  (`_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_CURRENT_DESKTOP`).
- Hover motion only wakes the 60 fps spring integrator; once the springs settle
  (`< 0.015 px`), the timer stops and the process goes back to sleep.
- The clock wakes the process once per minute at the next minute boundary.
- Text is rendered into cached surfaces (clock per minute, tooltip per name),
  so animation frames do no font layout work and allocate nothing.
- Pixel buffers are larger than 64 KiB and are forced through `mmap`
  (`mallopt(M_MMAP_THRESHOLD, 64 KiB)`), then returned to the kernel on settle
  with `malloc_trim(0)` and on free, keeping RSS flat over time.

## Install

```bash
git clone https://github.com/salmanbarii/Mac-Dock-for-Arch-LXQT.git
cd Mac-Dock-for-Arch-LXQT
./install.sh
```

`install.sh` is per-user and idempotent. It:

1. builds `./macdock` with `make`,
2. installs `~/.local/bin/macdock` and a tiny `~/.local/bin/macdock-autostart`
   wrapper (logs go to `~/.cache/macdock.log`),
3. writes `~/.config/macdock/config` on first install, importing your
   `[quicklaunch]` entries from `~/.config/lxqt/panel.conf` and appending
   Files + Terminal,
4. disables `lxqt-panel`'s autostart for your user with an XDG override
   (`~/.config/autostart/lxqt-panel.desktop`, `Hidden=true`) and adds
   `~/.config/autostart/macdock.desktop`,
5. stops `lxqt-panel`, waits for it to release the tray, and starts MacDock.

Run it again at any time to rebuild/redeploy; run `./uninstall.sh` to remove
MacDock and bring the LXQt panel back immediately (the autostart entries are
restored too). Your config and logs are kept on uninstall.

### Manual run

The dock takes over the XEmbed system-tray selection, so stop `lxqt-panel`
first if it is running:

```bash
make
pkill -x lxqt-panel
./macdock
```

If another panel owns the tray, MacDock waits up to 3 seconds for it to release
it and then exits with a clear message. Logs are only printed to stderr when
run manually (or appended to `~/.cache/macdock.log` from autostart).

## Usage

| Action | Result |
| --- | --- |
| Move cursor to bottom edge | Dock rises up (smooth slide). Hover magnification starts once the shelf reaches its resting position, so a cursor resting in the bottom edge strip does not make a tooltip flash in and collapse again. It stays while the cursor is on the edge, shelf or tray |
| Move cursor off the dock | After a short grace period it slides back down |
| Hover an app icon | Magnification + shelf expansion + tooltip |
| Left click a non-running app | Launch it, then slide the dock away |
| Left click a running app | Activate its window (cycles if it has several), then slide the dock away |
| Middle click an app | Launch another instance, then slide the dock away |
| Left click Applications (3×3 grid) | Open `lxqt-runner`, then slide the dock away |
| Left click Trash | Open trash in `pcmanfm-qt`, then slide the dock away |
| Left click speaker | Toggle mute (dock stays visible) |
| Scroll on speaker | Volume ±5% (dock stays visible) |
| Right click speaker | Open `pavucontrol-qt` (dock stays visible) |
| Hover clock | Tooltip with full weekday, date and year |
| Click system tray icon | Handled by the applet itself (network menu, etc.); dock stays visible while over it |

At startup the dock shows for about 1.25 s and then slides away automatically.
The bottom-edge trigger strip is input-only and click-through, and is kept
above newly mapped windows at all times so resting the pointer on the bottom
edge never starts a hide/reveal bounce. If you prefer the dock always visible,
set `auto_hide=0` in the config.

Other running windows that are not pinned appear between the pinned apps and
the divider. Pin an app permanently by adding its `.desktop` filename to
`pinned=` in `~/.config/macdock/config`.

## Configuration

`~/.config/macdock/config` (or `$XDG_CONFIG_HOME/macdock/config`); see
[`config.example`](config.example). Changes apply after restarting the dock.

| Key | Default | Meaning |
| --- | --- | --- |
| `pinned` | 7 desktop IDs | Comma-separated `.desktop` filenames, in dock order (`none` for no apps) |
| `icon_size` | `40` | Base icon edge in px; hovered icon is `icon_size * max_scale` |
| `gap` | `6` | Gap between icons / items |
| `pad` | `10` | Horizontal padding inside the shelf |
| `shelf_height` | `62` | Glass shelf height |
| `bottom_gap` | `5` | Gap between shelf and bottom edge; also the height of the bottom-edge trigger strip (min 2 px) |
| `shadow_top` | `8` | Extra overlay headroom above the shelf for lifted icons and tooltips |
| `overflow_height` | `52` | Additional hover-overlay height above `shadow_top`; this much of the screen is overlaid by the dock window (never reserved) |
| `max_scale` | `1.55` | Magnification at the cursor |
| `bump_radius` | `2.15` | Magnification falloff in icon slots |
| `stiffness` / `damping` | `430` / `34` | Spring constants for icons and shelf (raise stiffness for snappier, lower for lazier) |
| `dot_size` | `3.6` | Running-indicator dot diameter |
| `tray_size` | `20` | Embedded tray icon square size |
| `show_launcher` | `1` | Show the Applications grid button |
| `enable_tray` | `1` | Claim the XEmbed tray selection |
| `enable_clock` | `1` | Show the clock |
| `enable_volume` | `1` | Show the speaker button |
| `enable_trash` | `1` | Show the trash button |
| `clock_24h` | `1` | `1` = 24-hour clock, `0` = 12-hour |
| `auto_hide` | `1` | Slide away after opening an app or leaving the shelf; bottom-edge trigger brings it back. Set `0` to keep it always visible |

Restart after editing:

```bash
pkill -x macdock
~/.local/bin/macdock-autostart &
```

MacDock publishes **no EWMH strut**, so the window manager's work area stays the
full screen and maximized windows reach the bottom edge. The idle X shape is
just the rounded glass shelf; the extra overlay height above it
(`overflow_height + shadow_top`) only becomes visible while you hover to make
room for lifted icons and the tooltip, and it is captured live from the screen
at hover time so it blends with whatever window is behind it. `shadow_side` is
still accepted in old config files for compatibility, but is no longer used.

## How it works (short tour)

| File | Role |
| --- | --- |
| `src/main.c` | X11 setup, EWMH dock window type, `poll()` event loop, tray (XEmbed), hover/click handling, clock/volume helpers |
| `src/config.c` | Config parser, string/allocation helpers, monotonic clock |
| `src/desktop.c` | `.desktop` registry, EWMH window matching, pinned + dynamic app list, launching and activation |
| `src/icons.c` | PNG icon lookup/scaling and Cairo-drawn built-in icons (launcher, trash, Files, Terminal, fallback tile) |
| `src/render.c` | Hover backdrop capture, glass shelf cache, shape masks, spring targets, magnified layout, icons/dots/tooltip, clock/tooltip caches |
| `src/macdock.h` | Shared data structures and declarations |
| `install.sh` / `uninstall.sh` | Per-user install, autostart switching and rollback |

Rendering details worth knowing:

- The dock window is an override-redirect, borderless floating window with
  **no strut**; it still advertises `_NET_WM_WINDOW_TYPE_DOCK` and the usual
  skip-taskbar/pager hints, but staying unmanaged lets MacDock raise itself
  directly above fullscreen and always-on-top applications when it is shown or
  when another window is mapped/activated. It is rendered with Cairo into an
  X11 pixmap back buffer that is also installed as the window's background
  pixmap. The bottom-edge trigger is a separate override-redirect `InputOnly`
  strip, kept on top of newly mapped windows while the dock is hidden.
- **Rounded corners without a compositor:** the glass shelf is drawn as an
  anti-aliased ARGB surface with a 2 px transparent margin. While the dock is
  unmapped (startup) or slid off-screen (auto-hide), `backdrop_capture_idle()`
  grabs a small slice of the real screen behind where the shelf will appear;
  that slice backs the anti-aliasing fringe, stays screen-aligned under the
  shelf while it slides, and erases the old shelf silhouette from the hover
  capture when the shelf shrinks. The
  idle bounding and input shapes are derived from the shelf surface's
  anti-aliased alpha: every pixel the curve touches is inside the 1-bit shape,
  so Cairo's partial coverage blends into the captured bytes instead of being
  clipped by a stair-stepped integer arc. The outer 2 px margin stays
  click-through and the live desktop shows immediately outside the shelf.
  While hovering, a single `XGetImage` captures the live content behind the
  dock window and is replayed under the lifted icons and tooltip. The bounding
  shape expands only to the shelf silhouette plus the opaque alpha silhouettes
  of the lifted icons and the tooltip pill, so transparent corners and the
  rest of the desktop keep showing the live screen.
- **No black flashes over the window behind:** the back buffer is the window
  background pixmap, and frames are rendered into it *before* the bounding
  shape changes so newly exposed pixels of the dock itself come from the fresh
  frame. Uncovering part of an X11 window below is different: the X server
  exposes the dock's whole shape bounding box to that window, and slow
  repainting clients (Electron/Chromium with a black window background) can
  clear it to black for a frame before their next paint. To prevent that,
  MacDock keeps server-side copies of the captured idle/hover background and
  immediately paints the uncovered rectangles into the windows below the dock
  (only below it in stacking order, clipped to their visible regions, and
  skipped when a compositing manager owns `_NET_WM_CM_S*`). While the hover
  layout is animating, the bounding shape accumulates a grow-only union of the
  shelf, lifted-icon and tooltip silhouettes so it never shrinks and uncovers
  the window behind; once settled it tightens to the exact silhouette with the
  underlay in place. Lifted icons are also in the input shape so the pointer
  can move up onto them without collapsing hover. Idle shape updates are
  cached so unchanged frames never touch the shape extension.
- **Auto-hide that cannot ghost:** clicking an app/launcher/trash calls
  `render_snap_to_idle()`, snapping icons, shelf width and tooltip to rest,
  trimming the overlay shape immediately and rendering a clean idle frame
  before the whole window slides away via `XMoveWindow`. The window keeps its
  rounded shelf shape throughout the slide and its background slice is drawn
  screen-aligned, so animated desktop content behind the shelf does not leave
  a stale rectangular band or ghosted corners. `XMoveWindow` on a shaped
  window exposes the old shape's whole bounding box on the window below,
  including the transparent corner spandrels outside the rounded mask, so
  each uncovered row and that full old box are filled with the captured
  background on the window below before the frame is flushed. This avoids
  both black bands and one-frame black corner wedges while that window
  repaints. A 127 px-tall shaped window moves as one unit, so there is no
  per-frame shape clipping during the slide.
  The
  bottom trigger is a tiny `InputOnly` window that is re-raised above newly
  mapped windows while the dock is hidden; pointer queries on the root prevent
  hiding while the cursor rests on the shelf or an embedded tray icon. Hover
  magnification and tooltips are deferred until the rising shelf reaches its
  resting offset: a pointer resting in the bottom trigger strip is briefly
  crossed by the rising shelf, and hovering there would make the tooltip flash
  in and collapse again once the shelf settles above the pointer. Moving onto
  the shelf during the reveal starts hover as soon as the slide lands, and
  moving away aborts the reveal instead of finishing it only to hide again.
  Popup menus, tooltips,
  notifications and drag icons are left above the dock when it re-raises above
  newly mapped windows, while fullscreen and always-on-top apps stay below it.
  The whole auto-hide/reveal code path is skipped when `auto_hide=0`.
- Hover targets are solved iteratively: each icon's magnification is
  `cos²(u)` of its distance from the cursor, then icons are re-laid out and the
  shelf width grows by exactly the extra icon widths. Spring-integrated icon
  sizes, centres, shelf width and hide offset track those targets at up to
  60 fps.
- XEmbed tray icons are reparented into the dock window, resized to
  `tray_size`×`tray_size` (20×20 here) and repositioned whenever the shelf
  moves. A client that mapped its window before requesting to dock is first
  withdrawn cleanly from the window manager so the WM cannot unmap or steal it
  back mid-dock. Tray clients using a visual depth different from the dock
  (32-bit ARGB icon windows) are skipped with a logged notice; 24-bit icons
  (nm-applet, Discord, notification/clipboard applets here) dock normally.
- No `lxqt-panel`, Qt, GTK, GVFS, WebKit or other heavy runtime is linked.

## Requirements

- X11 session with a compositor-free-friendly EWMH window manager (tested on
  Openbox/LXQt; the dock uses standard EWMH atoms and the X Shape extension).
- Build deps: `gcc` or `clang`, `make`, `pkg-config`, `cairo`, `libX11`,
  `libXext` headers (Arch: `base-devel cairo libx11 libxext`).
- Runtime fonts: DejaVu Sans (default; falls back to Cairo's default sans if
  missing).
- Optional: `lxqt-runner` (Applications button), `pactl` (volume control,
  PipeWire/PulseAudio), `pavucontrol-qt` (right-click speaker), `pcmanfm-qt`
  (Trash), `lxqt-clip`/`nm-applet`/Discord etc. for tray icons.

## Limitations / notes

- X11 only. Multi-monitor setups are rendered on the default X screen's bottom
  strip; changing resolution/rotation needs a dock restart.
- There is no outer drop shadow outside the shelf (that needs a compositor).
  The shelf's anti-aliased rounded outline uses the background slice captured
  when the dock was hidden/unmapped for its subpixel edge pixels; the rest of
  the corner shows the live desktop. If content directly behind those border
  pixels changes while the dock stays visible, a thin 1 px fringe can lag
  until the next reveal or hover. Hover/tooltip overflow always uses a fresh
  capture. Without a compositor the anti-black-flash underlay briefly paints
  that captured background into the repainting window below before the
  application paints over it; with a compositor it is skipped because
  redirected windows keep their own contents.
- With `auto_hide=1` the bottom `bottom_gap` pixels of the screen (5 px by
  default) belong to the input-only trigger strip, so clicks in that thin strip
  activate the dock instead of passing to a window below. Set `auto_hide=0` if
  you need that strip clickable.
- Maximized windows fill the full screen behind the dock, so the dock overlays
  the bottom of their content (like the macOS Dock). Because the dock is
  override-redirect and explicitly raised, it also appears above fullscreen and
  always-on-top windows (Discord, browsers, games, video players) when you move
  the pointer to the bottom edge. Applications that grab the pointer/kernel
  input exclusively can still intercept cursor movement before X11 sees it.
  The shelf and tooltip are click-through outside their silhouettes, while
  lifted icon tops above the shelf edge stay part of the input shape and can
  be clicked or hovered.
- A panel conflict (another tray owner) is reported and MacDock exits rather
  than running with two trays. Stop `lxqt-panel` first or use `install.sh`.
- Icons that only exist as SVG are shown with their PNG equivalent when one is
  available (e.g. Files/Terminal have built-in vector icons) and otherwise with
  the generated initial tile. There is no librsvg dependency to keep RSS low.
- Config is read at startup only.

## Uninstall

```bash
./uninstall.sh
```

This stops MacDock, removes its autostart entry and binaries, removes the
`lxqt-panel` autostart override, and starts `lxqt-panel` again. Config and
backups under `~/.config/macdock` are kept.

## License

MIT — see [`LICENSE`](LICENSE).
