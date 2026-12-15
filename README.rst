.. SPDX-License-Identifier: 0BSD

=======
curvewm
=======

``curvewm`` provides the minimal desktop window managers and session launchers
for Curve Linux under the 0BSD license, built on a permissive graphics stack
without Cairo or GLib:

* ``curvewm``: Wayland desktop compositor built on ``wlroots-0.18``,
  ``pixman-1``, ``fcft``, and ``libxkbcommon``.
* ``curvewm-x11``: companion XCB/X11 window manager built on ``libxcb``,
  ``xcb-keysyms``, ``pixman-1``, and ``fcft`` for running on ``yserver`` or
  any X11 display server.
* ``startcurve`` and ``starty``: clean POSIX shell launchers for Curve Linux
  Wayland (``curvewm``) and X11 (``yserver`` + ``curvewm-x11``) desktop
  sessions.

Features
========

* Automatic Wayland renderer selection with ``pixman`` software fallback so
  both hardware/virgl GLES2 and dumb-buffer KMS displays work reliably.
* Integrated 28 px top status bar rendered via ``pixman`` and ``fcft`` showing
  the distribution identifier, focused window title, keybinding hints, and UTC
  clock.
* Server-side window borders and ``fcft`` titlebars for Wayland
  ``xdg_toplevel`` windows, plus ``wlr-layer-shell-v1`` support for launchers
  such as ``fuzzel``.
* Optional ``--yserver`` (``-y``) flag in ``curvewm`` launching ``yserver`` in
  rootless Wayland mode (``yserver -displayfd N --rootless``) and exporting
  ``DISPLAY`` automatically to child applications.
* Companion ``curvewm-x11`` window manager matching ``curvewm``'s palette,
  status bar, window borders, and keybindings for native ``yserver`` sessions
  with ``st`` and ``dmenu``.

Dependencies
============

* Wayland compositor (``curvewm``): ``wlroots-0.18`` (MIT),
  ``wayland-server`` and ``wayland-protocols`` (MIT), ``pixman-1`` (MIT),
  ``fcft`` (MIT), ``xkbcommon`` (MIT), ``libdrm`` (MIT).
* X11 window manager (``curvewm-x11``): ``libxcb`` (MIT), ``xcb-keysyms``
  (MIT), ``xkbcommon`` (MIT), ``pixman-1`` (MIT), ``fcft`` (MIT).

Building
========

.. code-block:: sh

   make
   make DESTDIR=/path/to/pkg PREFIX=/usr install

Usage
=====

.. code-block:: sh

   curvewm [-s startup-command] [-y | --yserver]
   curvewm-x11 [-s startup-command]
   startcurve
   starty

Keybindings
===========

* ``Alt+Enter``: launch terminal (``$TERMINAL``; ``foot`` on Wayland, ``st``
  on X11)
* ``Alt+D``: launch application menu (``$MENU``; ``fuzzel`` on Wayland,
  ``dmenu_run`` on X11)
* ``Alt+Q``: close focused window
* ``Alt+F``: toggle maximize on focused window
* ``Alt+Tab``: cycle focus to the next window
* ``Alt+Shift+E``: exit compositor / window manager
* ``Alt+LeftClick`` (or Wayland titlebar drag): move window
* ``Alt+RightClick``: resize window

References
==========

``curvewm`` and ``curvewm-x11`` were written from scratch against the public
Wayland and X11/XCB protocol specifications, ``wlroots`` 0.18 headers and its
CC0-1.0 ``tinywl`` reference example, and the MIT ``fcft``, ``pixman``,
``libxcb``, and ``libxkbcommon`` headers. The bundled
``protocols/wlr-layer-shell-unstable-v1.xml`` protocol specification is
copyright 2017 Drew DeVault under the MIT license.

License
=======

``curvewm`` source code, scripts, build files, and documentation are licensed
under the Zero-Clause BSD (``0BSD``) license; see ``COPYING``.
