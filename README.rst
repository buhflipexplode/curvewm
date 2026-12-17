curvewm
=======

Permissive 0BSD Wayland desktop compositor (wlroots 0.18), companion XCB/X11
window manager (curvewm-x11), and UNIX IPC control client (curvewm-ctl) for
Curve Linux.

Features
--------

- 10 workspaces (Alt+1..0 switch, Alt+Shift+1..0 move, scroll wheel on bar
  workspace strip) with occupied bitmask, minimize, and fullscreen states.
- Hybrid 3-mode layout engine shared across Wayland and X11:
  * Master-Stack with 10px outer/inner gaps (1=100%, 2=57.5/42.5%,
    3=59% master + 52.5/47.5% stack, 4=2x2 grid, 5+=master + stack)
  * Gapless tiled mode (0px outer, 2px dividers)
  * Free Floating mode
- Frameless terminal rule (suppresses SSD titlebar on foot and st while keeping
  a crisp 2px #EA8383 active focus border) and refined 36px matte SSD titlebars
  for non-terminal windows with a 3px vertical coral focus bar, Pebble icon,
  title, Maximize, and Close buttons.
- 38px Kerno-style top bar rendered via pixman-1 + fcft in Matte Dark and
  Daylight Paper themes (auto-hides if an external layer-shell top bar claims
  an exclusive zone or via --no-bar): Curve logo pill, 5-dot scrollable
  workspace strip, focused window pill, local date and clock pill, auto-hiding
  MPRIS media pill, 2s non-blocking hardware telemetry pill (CPU/RAM/Disk/GPU/Net
  with coral threshold alerts), quick settings status pill, and layout cycle
  button.
- Bundled 0BSD architectural concrete wallpaper at
  /usr/share/backgrounds/curve/concrete.png rendered with configurable scrim
  (auto-yields if external swaybg runs).
- UNIX IPC sockets ($XDG_RUNTIME_DIR/curvewm.sock and curvewm-x11.sock) with
  curvewm-ctl status, subscribe, workspace, layout, window, scrim, and theme
  commands.
- Hardware helper /usr/bin/curve-hotkey (volume, brightness, MPRIS media,
  screenshots, screen lock), /usr/bin/curve-logout, startcurve, startcurve-x11,
  lazy XWayland, rootless yserver, ext-idle-notify-v1, and
  wlr-output-power-management-v1 (curve-dpms).

Building and Testing
--------------------

  bmake all
  bmake check
  bmake DESTDIR=/path/to/stage PREFIX=/usr install

License
-------

0BSD (see COPYING). Bundled protocol XML files under protocols/ carry their
upstream MIT notices.
