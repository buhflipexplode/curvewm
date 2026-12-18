#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Isolated test runner for the StatusNotifierItem / AppIndicator tray module.
# Runs entirely inside a private dbus-run-session and never touches the live
# session bus or desktop environment.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
OUT_DIR="${OUT_DIR:-/home/lesserfield/lfs/work/p32-live/bar-pills/sni}"
RT_DIR="/tmp/p32-sni-test"

mkdir -p "$OUT_DIR" "$RT_DIR"
chmod 700 "$RT_DIR"

cleanup() {
	rm -rf "$RT_DIR"
}
trap cleanup EXIT

# Isolate from any live desktop session environment.
unset DBUS_SESSION_BUS_ADDRESS DISPLAY WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$RT_DIR"

CC="${CC:-cc}"
CFLAGS="-std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I$REPO_DIR/src -Wall -Wextra -Wno-unused-parameter -O2"
DBUS_CFLAGS=$(pkg-config --cflags dbus-1)
DBUS_LIBS=$(pkg-config --libs dbus-1)

$CC $CFLAGS $DBUS_CFLAGS -o "$OUT_DIR/sni_test_client" \
	"$REPO_DIR/tests/sni_test_client.c" $DBUS_LIBS

$CC $CFLAGS $DBUS_CFLAGS -o "$OUT_DIR/test_app_tray" \
	"$REPO_DIR/tests/test_app_tray.c" \
	"$REPO_DIR/src/app_tray.c" \
	"$REPO_DIR/src/dbusmenu.c" \
	"$REPO_DIR/src/tray_icon.c" \
	"$REPO_DIR/src/dbus_util.c" \
	$DBUS_LIBS -lm

dbus-run-session -- "$OUT_DIR/test_app_tray" "$OUT_DIR/sni_test_client"
