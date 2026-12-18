curvewm
=======

Permissive 0BSD Wayland desktop compositor (wlroots 0.18), companion XCB/X11
window manager (curvewm-x11), real monitor brightness and power helpers
(curve-brightness, curve-power-ctl), and UNIX IPC control client (curvewm-ctl)
for Curve Linux.

Features
--------

- 10 workspaces (Alt+1..0 switch, Alt+Shift+1..0 move, scroll wheel on bar
  workspace strip) with occupied bitmask, minimize, fullscreen, and
  multi-monitor per-output window layout (Alt+Comma / Alt+Period).
- Hybrid 3-mode layout engine shared across Wayland and X11:
  * Master-Stack with 10px outer/inner gaps (1=100%, 2=57.5/42.5%,
    3=59% master + 52.5/47.5% stack, 4=2x2 grid, 5+=master + stack)
  * Gapless tiled mode (0px outer, 2px dividers, 0px window borders)
  * Free Floating mode
- Clean frameless window geometry across all Wayland, XWayland, and X11
  windows: negotiates xdg-decoration SERVER_SIDE without any server-side
  titlebar, framing windows strictly with a 2px #EA8383 active border and
  1px inactive border (0px in gapless and fullscreen modes).
- Per-output 38px Kerno-style top bar rendered via pixman-1 + fcft in Matte
  Dark and Daylight Paper themes: Curve logo pill, 5-dot scrollable workspace
  strip, focused window actions pill, notification pill (bell + unread badge +
  DND toggle), local date and clock pill, auto-hiding native D-Bus MPRIS
  now-playing pill (shown only while Playing), 2s non-blocking hardware
  telemetry pill, auto-hiding App Tray pill (StatusNotifierItem, AppIndicator
  with native Matte-Dark dbusmenu popups, and XEmbed), quick settings status
  pill, and layout cycle button.
- Multi-format static picture wallpapers (.jpg/.jpeg, .png, .bmp, .tga, and
  optional .webp) with crisp bilinear cover-scaling per monitor, 0% scrim by
  default, recursive ~/Pictures/Wallpaper and ~/Pictures/Wallpapers startup
  discovery, live curvewm-ctl wallpaper switching, X11 _XROOTPMAP_ID and
  ESETROOT_PMAP_ID root pixmap publishing, and bundled CC0-1.0 natural
  landscape photographs in /usr/share/backgrounds/curve/.
- 3-tier real monitor brightness (/usr/bin/curve-brightness): laptop sysfs
  backlight, external desktop monitor VESA DDC/CI VCP 0x10 over /dev/i2c-*,
  and compositor CRTC gamma LUT fallback (wlr_output_state_set_gamma_lut and
  wlr-gamma-control-unstable-v1 on Wayland, xcb_randr_set_crtc_gamma on X11).
- Hardware power and VT-safe suspend/resume helper (/usr/bin/curve-power-ctl)
  delegating S3 suspend to elogind / nvidia-sleep.sh, with DRM session-active
  CRTC modeset + wake-outputs recovery, ext-session-lock-v1 screen locking
  (swaylock on Wayland, slock on X11), and bounded session logs in
  ~/.local/state/curvewm/{curvewm,yserver,curvewm-x11}.log.

Building and Testing
--------------------

  bmake all
  bmake check
  bmake DESTDIR=/path/to/stage PREFIX=/usr install

License
-------

0BSD (see COPYING). Bundled protocol XML files under protocols/ carry their
upstream MIT notices, src/stb_image.h is MIT OR Unlicense, and bundled natural
landscape photographs under assets/ are dedicated to the public domain under
CC0-1.0 (see assets/WALLPAPERS.CC0).
