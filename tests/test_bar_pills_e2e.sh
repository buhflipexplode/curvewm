#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Isolated end-to-end integration test for curvewm 0.2.6 top-bar pills
# (MPRIS with user's /home/lesserfield/mpris/mpris_test, SNI + AppIndicator +
# XEmbed App Tray Pill, Notification Pill, and curvewm-x11 wake-outputs refresh).
# NEVER touches the live host session.
set -eu

REPO_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SCRATCH="/home/lesserfield/lfs/work/p32-live/bar-pills/e2e"
mkdir -p "$SCRATCH"

# Scrub all live session env vars BEFORE anything starts
unset DISPLAY WAYLAND_DISPLAY CURVEWM_SOCK CURVE_SHELL_BIN

if [ "${IN_PRIVATE_DBUS:-0}" != "1" ]; then
	unset DBUS_SESSION_BUS_ADDRESS
	exec env IN_PRIVATE_DBUS=1 dbus-run-session -- "$0" "$@"
fi

RT="/tmp/p32-wm-test.$$"
mkdir -p "$RT"
chmod 700 "$RT"
export XDG_RUNTIME_DIR="$RT"
export WLR_BACKENDS=headless
export WLR_RENDERER=pixman
export WLR_LIBINPUT_NO_DEVICES=1

PIDS=""
add_pid() { PIDS="$PIDS $1"; }
cleanup() {
	for p in $PIDS; do
		kill "$p" 2>/dev/null || true
	done
	sleep 0.2
	for p in $PIDS; do
		kill -9 "$p" 2>/dev/null || true
	done
	rm -rf "$RT"
}
trap cleanup EXIT INT TERM

# Build helper test clients into scratch
CC="${CC:-cc}"
CFLAGS="-std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I$REPO_DIR/src -Wall -Wextra -Wno-unused-parameter -O2"
$CC $CFLAGS $(pkg-config --cflags dbus-1) -o "$SCRATCH/sni_test_client" \
	"$REPO_DIR/tests/sni_test_client.c" $(pkg-config --libs dbus-1)
$CC $CFLAGS $(pkg-config --cflags xcb) -o "$SCRATCH/xembed_test_client" \
	"$REPO_DIR/tests/xembed_test_client.c" $(pkg-config --libs xcb)

CTL="$REPO_DIR/curvewm-ctl"
MPRIS_BIN="/home/lesserfield/mpris/mpris_test"
PASS=0
FAIL=0

assert_eq() {
	desc=$1; got=$2; want=$3
	if [ "$got" = "$want" ]; then
		PASS=$((PASS + 1))
	else
		printf 'FAIL: %s: got [%s], want [%s]\n' "$desc" "$got" "$want" >&2
		FAIL=$((FAIL + 1))
	fi
}

assert_lt() {
	desc=$1; a=$2; b=$3
	if [ "$a" -lt "$b" ]; then
		PASS=$((PASS + 1))
	else
		printf 'FAIL: %s: expected %s < %s\n' "$desc" "$a" "$b" >&2
		FAIL=$((FAIL + 1))
	fi
}

kv_get() {
	printf '%s\n' "$1" | awk -F= -v k="$2" '$1==k { sub(/^[^=]*=/, ""); print; exit }'
}

wait_sock() {
	sock=$1; i=0
	while [ $i -lt 50 ]; do
		[ -S "$sock" ] && return 0
		sleep 0.1
		i=$((i + 1))
	done
	return 1
}

wait_bar_kv() {
	sock=$1; key=$2; want=$3; tries=${4:-40}
	i=0
	while [ $i -lt "$tries" ]; do
		info=$("$CTL" -s "$sock" bar-info 2>/dev/null || true)
		got=$(kv_get "$info" "$key")
		if [ "$got" = "$want" ]; then
			printf '%s\n' "$info"
			return 0
		fi
		sleep 0.15
		i=$((i + 1))
	done
	"$CTL" -s "$sock" bar-info 2>/dev/null || true
	return 1
}

echo "=== Part 1: Headless curvewm (Wayland + XWayland) ==="
"$REPO_DIR/curvewm" >"$RT/wl.log" 2>&1 &
WL_PID=$!; add_pid "$WL_PID"
WL_SOCK="$RT/curvewm.sock"
wait_sock "$WL_SOCK"

info=$("$CTL" -s "$WL_SOCK" bar-info)
assert_eq "WL initial mpris_visible=0" "$(kv_get "$info" mpris_visible)" "0"
assert_eq "WL initial tray_count=0" "$(kv_get "$info" tray_count)" "0"
assert_eq "WL initial rect_media hidden" "$(kv_get "$info" rect_media)" "0,0,0,0"
assert_eq "WL initial rect_tray hidden" "$(kv_get "$info" rect_tray)" "0,0,0,0"
assert_eq "WL initial notif_unread=0" "$(kv_get "$info" notif_unread)" "0"

win_rect=$(kv_get "$info" rect_window)
notif_rect=$(kv_get "$info" rect_notif)
win_right=$(( $(printf '%s' "$win_rect" | cut -d, -f1) + $(printf '%s' "$win_rect" | cut -d, -f3) ))
notif_x=$(printf '%s' "$notif_rect" | cut -d, -f1)
notif_w=$(printf '%s' "$notif_rect" | cut -d, -f3)
assert_lt "WL notif pill right of focused window pill" "$win_right" "$notif_x"
assert_lt "WL notif pill has positive width" "20" "$notif_w"

# Notification state atomic update via inotify
printf 'unread=5\ndnd=0\ntotal=9\n' >"$RT/curve-notifications.state.tmp"
mv "$RT/curve-notifications.state.tmp" "$RT/curve-notifications.state"
info=$(wait_bar_kv "$WL_SOCK" notif_unread 5 20)
assert_eq "WL notif inotify unread=5" "$(kv_get "$info" notif_unread)" "5"
printf 'unread=5\ndnd=1\ntotal=9\n' >"$RT/curve-notifications.state.tmp"
mv "$RT/curve-notifications.state.tmp" "$RT/curve-notifications.state"
"$CTL" -s "$WL_SOCK" notif-changed >/dev/null
info=$("$CTL" -s "$WL_SOCK" bar-info)
assert_eq "WL notif dnd=1" "$(kv_get "$info" notif_dnd)" "1"

# MPRIS with user's compiled mpris_test binary (Track 1 Playing -> Track 2 Playing -> Track 3 Paused hidden)
"$MPRIS_BIN" >"$RT/mpris.log" 2>&1 &
MP_PID=$!; add_pid "$MP_PID"
info=$(wait_bar_kv "$WL_SOCK" mpris_title "Signal Path" 30)
assert_eq "WL MPRIS Track 1 visible" "$(kv_get "$info" mpris_visible)" "1"
assert_eq "WL MPRIS Track 1 artist" "$(kv_get "$info" mpris_artist)" "Bus Drivers"
assert_eq "WL MPRIS Track 1 title" "$(kv_get "$info" mpris_title)" "Signal Path"
media_w=$(kv_get "$info" rect_media | cut -d, -f3)
assert_lt "WL MPRIS pill width > 100" "100" "$media_w"

info=$(wait_bar_kv "$WL_SOCK" mpris_title "Zero Deps" 50)
assert_eq "WL MPRIS Track 2 visible" "$(kv_get "$info" mpris_visible)" "1"
assert_eq "WL MPRIS Track 2 artist" "$(kv_get "$info" mpris_artist)" "POSIX Crew"
assert_eq "WL MPRIS Track 2 title" "$(kv_get "$info" mpris_title)" "Zero Deps"

info=$(wait_bar_kv "$WL_SOCK" mpris_visible "0" 50)
assert_eq "WL MPRIS Track 3 Paused hidden" "$(kv_get "$info" mpris_visible)" "0"
assert_eq "WL MPRIS Track 3 rect_media=0" "$(kv_get "$info" rect_media)" "0,0,0,0"
kill "$MP_PID" 2>/dev/null || true
wait "$MP_PID" 2>/dev/null || true

# SNI (KDE) + AppIndicator + XEmbed on Wayland
"$SCRATCH/sni_test_client" kde >"$RT/sni1.log" 2>&1 &
S1_PID=$!; add_pid "$S1_PID"
"$SCRATCH/sni_test_client" appindicator "$RT/icon-theme" >"$RT/sni2.log" 2>&1 &
S2_PID=$!; add_pid "$S2_PID"
info=$(wait_bar_kv "$WL_SOCK" sni_count "2" 30)
assert_eq "WL SNI+AppIndicator sni_count=2" "$(kv_get "$info" sni_count)" "2"

tray_rect=$(kv_get "$info" rect_tray)
sys_rect=$(kv_get "$info" rect_systray)
tray_right=$(( $(printf '%s' "$tray_rect" | cut -d, -f1) + $(printf '%s' "$tray_rect" | cut -d, -f3) ))
sys_x=$(printf '%s' "$sys_rect" | cut -d, -f1)
assert_lt "WL App Tray pill strictly left of Systray pill" "$tray_right" "$sys_x"

# XEmbed via curvewm's lazy XWayland display
WL_XDISP=$(awk -F'DISPLAY=' '/XWayland/{d=$2} END{print d}' "$RT/wl.log" | tr -d ' \r\n')
if [ -n "$WL_XDISP" ]; then
	DISPLAY="$WL_XDISP" "$SCRATCH/xembed_test_client" -c 0xff33aa66 >"$RT/xemb_wl.log" 2>&1 &
	XE_PID=$!; add_pid "$XE_PID"
	info=$(wait_bar_kv "$WL_SOCK" xembed_count "1" 40)
	assert_eq "WL XEmbed xembed_count=1" "$(kv_get "$info" xembed_count)" "1"
	assert_eq "WL combined tray_count=3" "$(kv_get "$info" tray_count)" "3"
	kill "$XE_PID" 2>/dev/null || true
	wait "$XE_PID" 2>/dev/null || true
else
	echo "WARN: XWayland DISPLAY not found in wl.log"
	FAIL=$((FAIL + 1))
fi

kill "$S1_PID" "$S2_PID" 2>/dev/null || true
wait "$S1_PID" "$S2_PID" 2>/dev/null || true
info=$(wait_bar_kv "$WL_SOCK" tray_count "0" 30)
assert_eq "WL App Tray auto-hidden after exit" "$(kv_get "$info" rect_tray)" "0,0,0,0"

echo "=== Part 2: Headless curvewm-x11 (on isolated rootful Xwayland) ==="
WL_DISP=$(awk -F'WAYLAND_DISPLAY=' '/WAYLAND_DISPLAY=/{print $2}' "$RT/wl.log" | awk '{print $1}' | head -n1)
# Pick a free X11 display >= 58
X11_NUM=58
while [ -e "/tmp/.X${X11_NUM}-lock" ] || [ -S "/tmp/.X11-unix/X${X11_NUM}" ]; do
	X11_NUM=$((X11_NUM + 1))
done
X11_DISP=":${X11_NUM}"
WAYLAND_DISPLAY="$WL_DISP" Xwayland "$X11_DISP" -geometry 1280x720 -noreset >"$RT/xwl.log" 2>&1 &
XWL_PID=$!; add_pid "$XWL_PID"
i=0
while [ $i -lt 50 ] && [ ! -S "/tmp/.X11-unix/X${X11_NUM}" ]; do
	sleep 0.1
	i=$((i + 1))
done

# Kill Wayland curvewm? No, Xwayland needs its Wayland host! Just run curvewm-x11 on its own RT dir
RT2="$RT/x11"
mkdir -p "$RT2"
chmod 700 "$RT2"
DISPLAY="$X11_DISP" XDG_RUNTIME_DIR="$RT2" "$REPO_DIR/curvewm-x11" >"$RT/x11.log" 2>&1 &
X11_PID=$!; add_pid "$X11_PID"
X11_SOCK="$RT2/curvewm-x11.sock"
wait_sock "$X11_SOCK"

info=$("$CTL" -s "$X11_SOCK" bar-info)
assert_eq "X11 initial mpris_visible=0" "$(kv_get "$info" mpris_visible)" "0"
assert_eq "X11 initial tray_count=0" "$(kv_get "$info" tray_count)" "0"

# Notification state on X11
printf 'unread=2\ndnd=0\ntotal=4\n' >"$RT2/curve-notifications.state.tmp"
mv "$RT2/curve-notifications.state.tmp" "$RT2/curve-notifications.state"
info=$(wait_bar_kv "$X11_SOCK" notif_unread 2 20)
assert_eq "X11 notif unread=2" "$(kv_get "$info" notif_unread)" "2"

# MPRIS on X11 with real mpris_test
"$MPRIS_BIN" >"$RT/mpris_x11.log" 2>&1 &
MP2_PID=$!; add_pid "$MP2_PID"
info=$(wait_bar_kv "$X11_SOCK" mpris_visible "1" 30)
assert_eq "X11 MPRIS Track 1 visible" "$(kv_get "$info" mpris_visible)" "1"
assert_eq "X11 MPRIS Track 1 title" "$(kv_get "$info" mpris_title)" "Signal Path"
kill "$MP2_PID" 2>/dev/null || true
wait "$MP2_PID" 2>/dev/null || true

# SNI + AppIndicator + XEmbed on X11 (note curvewm Wayland still owns Watcher so X11 runs host-only mode for SNI + native XEmbed!)
"$SCRATCH/sni_test_client" kde >"$RT/sni3.log" 2>&1 &
S3_PID=$!; add_pid "$S3_PID"
DISPLAY="$X11_DISP" "$SCRATCH/xembed_test_client" -c 0xffcc5522 >"$RT/xemb_x11.log" 2>&1 &
XE2_PID=$!; add_pid "$XE2_PID"
info=$(wait_bar_kv "$X11_SOCK" tray_count "2" 35)
assert_eq "X11 sni_count=1 (via host-only mode)" "$(kv_get "$info" sni_count)" "1"
assert_eq "X11 xembed_count=1 (native mode)" "$(kv_get "$info" xembed_count)" "1"
tray_rect=$(kv_get "$info" rect_tray)
sys_rect=$(kv_get "$info" rect_systray)
tray_right=$(( $(printf '%s' "$tray_rect" | cut -d, -f1) + $(printf '%s' "$tray_rect" | cut -d, -f3) ))
sys_x=$(printf '%s' "$sys_rect" | cut -d, -f1)
assert_lt "X11 App Tray pill strictly left of Systray pill" "$tray_right" "$sys_x"
kill "$S3_PID" "$XE2_PID" 2>/dev/null || true
wait "$S3_PID" "$XE2_PID" 2>/dev/null || true

# Belt-and-suspenders wake-outputs IPC on curvewm-x11
"$CTL" -s "$X11_SOCK" wake-outputs >/dev/null
PASS=$((PASS + 1))

printf 'test_bar_pills_e2e: %d passed, %d failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
