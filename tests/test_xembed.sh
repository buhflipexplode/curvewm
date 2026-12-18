#!/bin/sh
# SPDX-License-Identifier: 0BSD
#
# test_xembed.sh - Build and run the XEmbed system-tray test suite in a fully
# isolated headless Wayland + rootful Xwayland environment.
#
# Never connects to or signals any live desktop compositor or X display.
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_DIR="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"

if [ -n "${XEMBED_BUILD_DIR:-}" ]; then
	BUILD_DIR="$XEMBED_BUILD_DIR"
elif [ -d "/home/lesserfield/lfs/work" ]; then
	BUILD_DIR="/home/lesserfield/lfs/work/p32-live/bar-pills/xembed"
else
	BUILD_DIR="/tmp/p32-xembed-build.$$"
fi
mkdir -p "$BUILD_DIR"

CC="${CC:-cc}"
PKG_CONFIG="${PKG_CONFIG:-pkg-config}"
CFLAGS_BASE="-std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Wall -Wextra -Wno-unused-parameter -O2"

XCB_CFLAGS="$($PKG_CONFIG --cflags xcb xcb-composite xcb-damage)"
XCB_LIBS="$($PKG_CONFIG --libs xcb xcb-composite xcb-damage)"
CLIENT_CFLAGS="$($PKG_CONFIG --cflags xcb)"
CLIENT_LIBS="$($PKG_CONFIG --libs xcb)"

echo "[build] compiling xembed_tray, test_xembed, and xembed_test_client into $BUILD_DIR"
# shellcheck disable=SC2086
$CC $CFLAGS_BASE -I"$REPO_DIR/src" $XCB_CFLAGS \
	-c "$REPO_DIR/src/xembed_tray.c" -o "$BUILD_DIR/xembed_tray.o"
# shellcheck disable=SC2086
$CC $CFLAGS_BASE -I"$REPO_DIR/src" $XCB_CFLAGS \
	"$REPO_DIR/tests/test_xembed.c" "$BUILD_DIR/xembed_tray.o" \
	$XCB_LIBS -o "$BUILD_DIR/test_xembed"
# shellcheck disable=SC2086
$CC $CFLAGS_BASE $CLIENT_CFLAGS \
	"$REPO_DIR/tests/xembed_test_client.c" \
	$CLIENT_LIBS -o "$BUILD_DIR/xembed_test_client"

# Never inherit live session display or D-Bus activation variables.
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS

RTDIR="/tmp/p32-xembed-test.$$"
mkdir -p "$RTDIR"
chmod 0700 "$RTDIR"
export XDG_RUNTIME_DIR="$RTDIR"

WM_PID=""
XW_PID=""
cleanup() {
	if [ -n "$XW_PID" ]; then
		kill "$XW_PID" 2>/dev/null || true
		wait "$XW_PID" 2>/dev/null || true
	fi
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2>/dev/null || true
		wait "$WM_PID" 2>/dev/null || true
	fi
	rm -rf "$RTDIR"
}
trap cleanup EXIT INT TERM

if [ -x "$REPO_DIR/curvewm" ]; then
	WM_BIN="$REPO_DIR/curvewm"
elif [ -x "/usr/bin/curvewm" ]; then
	WM_BIN="/usr/bin/curvewm"
else
	echo "error: no curvewm binary found for headless Wayland host" >&2
	exit 1
fi

if [ ! -x "/usr/bin/Xwayland" ]; then
	echo "error: /usr/bin/Xwayland not found" >&2
	exit 1
fi

echo "[env] starting isolated headless Wayland compositor ($WM_BIN) in $RTDIR"
WLR_BACKENDS=headless \
WLR_RENDERER=pixman \
WLR_LIBINPUT_NO_DEVICES=1 \
WLR_HEADLESS_OUTPUTS=1 \
	"$WM_BIN" --no-bar >"$RTDIR/wm.log" 2>&1 &
WM_PID=$!

WL_SOCK=""
i=0
while [ "$i" -lt 100 ]; do
	for sock in "$RTDIR"/wayland-[0-9]*; do
		if [ -S "$sock" ]; then
			WL_SOCK="$(basename "$sock")"
			break
		fi
	done
	if [ -n "$WL_SOCK" ]; then
		break
	fi
	if ! kill -0 "$WM_PID" 2>/dev/null; then
		echo "error: headless compositor exited prematurely:" >&2
		cat "$RTDIR/wm.log" >&2
		exit 1
	fi
	sleep 0.05
	i=$((i + 1))
done

if [ -z "$WL_SOCK" ]; then
	echo "error: timed out waiting for headless Wayland socket" >&2
	cat "$RTDIR/wm.log" >&2
	exit 1
fi
export WAYLAND_DISPLAY="$WL_SOCK"

# Pick a free high display number (>= 57) so we never touch :0 or :1.
DISP_NUM=57
while [ -e "/tmp/.X${DISP_NUM}-lock" ] || [ -S "/tmp/.X11-unix/X${DISP_NUM}" ]; do
	DISP_NUM=$((DISP_NUM + 1))
	if [ "$DISP_NUM" -gt 120 ]; then
		echo "error: no free X display number in 57..120" >&2
		exit 1
	fi
done

echo "[env] starting isolated rootful Xwayland :${DISP_NUM} on WAYLAND_DISPLAY=${WAYLAND_DISPLAY}"
/usr/bin/Xwayland ":${DISP_NUM}" -geometry 1280x720 -noreset \
	>"$RTDIR/xwayland.log" 2>&1 &
XW_PID=$!

i=0
while [ "$i" -lt 100 ]; do
	if [ -S "/tmp/.X11-unix/X${DISP_NUM}" ]; then
		break
	fi
	if ! kill -0 "$XW_PID" 2>/dev/null; then
		echo "error: Xwayland exited prematurely:" >&2
		cat "$RTDIR/xwayland.log" >&2
		exit 1
	fi
	sleep 0.05
	i=$((i + 1))
done

if [ ! -S "/tmp/.X11-unix/X${DISP_NUM}" ]; then
	echo "error: timed out waiting for Xwayland :${DISP_NUM}" >&2
	cat "$RTDIR/xwayland.log" >&2
	exit 1
fi

export DISPLAY=":${DISP_NUM}"
echo "[run] running test_xembed against DISPLAY=${DISPLAY}"
"$BUILD_DIR/test_xembed" "$BUILD_DIR/xembed_test_client"
