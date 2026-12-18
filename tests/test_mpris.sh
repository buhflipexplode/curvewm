#!/bin/sh
# SPDX-License-Identifier: 0BSD
#
# test_mpris.sh - Integration tests for native MPRIS2 (mpris_dbus.c, curve-mpris,
# curve-hotkey) inside an isolated dbus-run-session. Never touches the live bus.
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_DIR=$(cd "$SCRIPT_DIR/.." && pwd)
BUILD_DIR="${CURVE_MPRIS_BUILD_DIR:-/home/lesserfield/lfs/work/p32-live/bar-pills/mpris}"
MPRIS_TEST_BIN="${MPRIS_TEST_BIN:-/home/lesserfield/mpris/mpris_test}"

if [ "${1:-}" != "--inner" ]; then
	mkdir -p "$BUILD_DIR"

	CFLAGS="-std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Wall -Wextra -Wno-unused-parameter -O2"
	DBUS_CFLAGS=$(pkg-config --cflags dbus-1)
	DBUS_LIBS=$(pkg-config --libs dbus-1)

	WARN_LOG="$BUILD_DIR/build_warnings.log"
	: > "$WARN_LOG"

	echo "[build] Compiling curve-mpris, test_mpris_watch, test_mpris_fake_player into $BUILD_DIR"
	# shellcheck disable=SC2086
	cc $CFLAGS $DBUS_CFLAGS -I"$REPO_DIR/src" \
		"$REPO_DIR/src/curve-mpris.c" \
		"$REPO_DIR/src/mpris_dbus.c" \
		"$REPO_DIR/src/dbus_util.c" \
		$DBUS_LIBS -o "$BUILD_DIR/curve-mpris" 2>>"$WARN_LOG"

	# shellcheck disable=SC2086
	cc $CFLAGS $DBUS_CFLAGS -I"$REPO_DIR/src" \
		"$REPO_DIR/tests/test_mpris_watch.c" \
		"$REPO_DIR/src/mpris_dbus.c" \
		"$REPO_DIR/src/dbus_util.c" \
		$DBUS_LIBS -o "$BUILD_DIR/test_mpris_watch" 2>>"$WARN_LOG"

	# shellcheck disable=SC2086
	cc $CFLAGS $DBUS_CFLAGS \
		"$REPO_DIR/tests/test_mpris_fake_player.c" \
		$DBUS_LIBS -o "$BUILD_DIR/test_mpris_fake_player" 2>>"$WARN_LOG"

	if [ -s "$WARN_LOG" ]; then
		echo "FAIL: compiler produced warnings:" >&2
		cat "$WARN_LOG" >&2
		exit 1
	fi
	echo "[build] PASS: zero compiler warnings"

	if command -v oksh >/dev/null 2>&1; then
		oksh -n "$REPO_DIR/bin/curve-hotkey"
		oksh -n "$REPO_DIR/tests/test_mpris.sh"
		echo "[syntax] PASS: oksh -n clean for bin/curve-hotkey and tests/test_mpris.sh"
	fi

	RUN_DIR="/tmp/p32-mpris-test.$$"
	mkdir -p "$RUN_DIR"
	chmod 700 "$RUN_DIR"
	trap 'rm -rf "$RUN_DIR"' EXIT INT TERM

	# Isolate completely from the user's live session bus.
	LIVE_BUS="${DBUS_SESSION_BUS_ADDRESS:-}"
	unset DBUS_SESSION_BUS_ADDRESS
	export XDG_RUNTIME_DIR="$RUN_DIR"
	export CURVE_LIVE_BUS_GUARD="$LIVE_BUS"

	dbus-run-session -- sh "$0" --inner "$BUILD_DIR" "$RUN_DIR"
	exit $?
fi

BUILD_DIR=$2
RUN_DIR=$3
CM="$BUILD_DIR/curve-mpris"
WATCH="$BUILD_DIR/test_mpris_watch"
FAKE="$BUILD_DIR/test_mpris_fake_player"
TAB=$(printf '\t')

if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ]; then
	echo "FAIL: DBUS_SESSION_BUS_ADDRESS not set inside dbus-run-session" >&2
	exit 1
fi
if [ -n "${CURVE_LIVE_BUS_GUARD:-}" ] && [ "$DBUS_SESSION_BUS_ADDRESS" = "$CURVE_LIVE_BUS_GUARD" ]; then
	echo "FAIL: refused to run against live session bus" >&2
	exit 1
fi

PIDS=""
cleanup() {
	for p in $PIDS; do
		kill "$p" 2>/dev/null || :
	done
	wait 2>/dev/null || :
}
trap cleanup EXIT INT TERM

add_pid() {
	PIDS="$PIDS $1"
}

stop_pid() {
	pid=$1
	kill "$pid" 2>/dev/null || :
	wait "$pid" 2>/dev/null || :
}

PASS_COUNT=0
fail() {
	echo "FAIL: $*" >&2
	exit 1
}
pass() {
	PASS_COUNT=$((PASS_COUNT + 1))
	echo "PASS: $*"
}

assert_eq() {
	label=$1
	got=$2
	want=$3
	if [ "$got" != "$want" ]; then
		fail "$label: got '$got', want '$want'"
	fi
	pass "$label"
}

wait_file_grep() {
	file=$1
	pat=$2
	tenths=$3
	i=0
	while [ "$i" -lt "$tenths" ]; do
		if [ -f "$file" ] && grep -Fq "$pat" "$file"; then
			return 0
		fi
		sleep 0.1
		i=$((i + 1))
	done
	return 1
}

wait_status_eq() {
	want=$1
	tenths=$2
	i=0
	got=""
	while [ "$i" -lt "$tenths" ]; do
		got=$("$CM" status)
		if [ "$got" = "$want" ]; then
			return 0
		fi
		sleep 0.2
		i=$((i + 2))
	done
	echo "Last status was: '$got'" >&2
	return 1
}

# ------------------------------------------------------------------
# Suite 0: CLI basics & empty/missing bus
# ------------------------------------------------------------------
"$CM" -h >/dev/null || fail "curve-mpris -h failed"
pass "curve-mpris -h exits 0"

got=$(DBUS_SESSION_BUS_ADDRESS="unix:path=$RUN_DIR/no-such-bus" "$CM" status)
assert_eq "status with unreachable bus" "$got" "None${TAB}${TAB}"

got=$("$CM" status)
assert_eq "status on empty bus" "$got" "None${TAB}${TAB}"

got=$("$CM" list)
assert_eq "list on empty bus" "$got" ""

if "$CM" play-pause >/dev/null 2>&1; then fail "play-pause should exit 1 with no player"; fi
if "$CM" next >/dev/null 2>&1; then fail "next should exit 1 with no player"; fi
if "$CM" prev >/dev/null 2>&1; then fail "prev should exit 1 with no player"; fi
if "$CM" previous >/dev/null 2>&1; then fail "previous should exit 1 with no player"; fi
pass "control commands exit 1 with no player"

# ------------------------------------------------------------------
# Suite 1: /home/lesserfield/mpris/mpris_test 3-phase cycle + watcher + monitor
# ------------------------------------------------------------------
if [ ! -x "$MPRIS_TEST_BIN" ]; then
	fail "mpris_test binary not found at $MPRIS_TEST_BIN"
fi

WATCH1_LOG="$RUN_DIR/watch1.log"
MON_LOG="$RUN_DIR/monitor.log"
MPRIS_LOG="$RUN_DIR/mpris_test.log"

"$WATCH" 30 >"$WATCH1_LOG" 2>&1 &
WATCH1_PID=$!
add_pid "$WATCH1_PID"
wait_file_grep "$WATCH1_LOG" "READY" 30 || fail "test_mpris_watch did not become ready"

dbus-monitor --session "type='method_call',interface='org.mpris.MediaPlayer2.Player'" \
	>"$MON_LOG" 2>&1 &
MON_PID=$!
add_pid "$MON_PID"
sleep 0.2

"$MPRIS_TEST_BIN" >"$MPRIS_LOG" 2>&1 &
MPRIS_PID=$!
add_pid "$MPRIS_PID"

# Phase 1: Bus Drivers - Signal Path [Playing]
wait_status_eq "Playing${TAB}Bus Drivers${TAB}Signal Path" 30 || fail "Phase 1 not observed"
pass "mpris_test phase 1 via curve-mpris status"

got=$("$CM" list)
assert_eq "curve-mpris list during phase 1" "$got" \
	"org.mpris.MediaPlayer2.testplayer${TAB}Playing${TAB}Bus Drivers${TAB}Signal Path"

# Exercise play-pause / next / prev / previous against mpris_test
"$CM" play-pause || fail "curve-mpris play-pause failed"
"$CM" next || fail "curve-mpris next failed"
"$CM" prev || fail "curve-mpris prev failed"
"$CM" previous || fail "curve-mpris previous failed"
pass "play-pause/next/prev/previous exit 0 against mpris_test"

# Phase 2: POSIX Crew - Zero Deps [Playing] (~5s after start)
wait_status_eq "Playing${TAB}POSIX Crew${TAB}Zero Deps" 80 || fail "Phase 2 not observed"
pass "mpris_test phase 2 via curve-mpris status"

# Phase 3: Bus Drivers - Idle Standstill [Paused] (~10s after start)
wait_status_eq "Paused${TAB}Bus Drivers${TAB}Idle Standstill" 80 || fail "Phase 3 not observed"
pass "mpris_test phase 3 via curve-mpris status"

# Kill mpris_test and confirm disappearance
stop_pid "$MPRIS_PID"
wait_status_eq "None${TAB}${TAB}" 30 || fail "status did not return None after killing mpris_test"
pass "status returns None after killing mpris_test"

wait_file_grep "$WATCH1_LOG" "CHANGE visible=0 status=Stopped bus= artist= title= count=0" 30 || {
	cat "$WATCH1_LOG" >&2
	fail "watcher did not report player removal"
}

stop_pid "$WATCH1_PID"
stop_pid "$MON_PID"

grep -Fq "CHANGE visible=1 status=Playing bus=org.mpris.MediaPlayer2.testplayer artist=Bus Drivers title=Signal Path count=1" "$WATCH1_LOG" \
	|| { cat "$WATCH1_LOG" >&2; fail "watcher missed track 1 (visible=1)"; }
grep -Fq "CHANGE visible=1 status=Playing bus=org.mpris.MediaPlayer2.testplayer artist=POSIX Crew title=Zero Deps count=1" "$WATCH1_LOG" \
	|| { cat "$WATCH1_LOG" >&2; fail "watcher missed track 2 (visible=1)"; }
grep -Fq "CHANGE visible=0 status=Paused bus=org.mpris.MediaPlayer2.testplayer artist=Bus Drivers title=Idle Standstill count=1" "$WATCH1_LOG" \
	|| { cat "$WATCH1_LOG" >&2; fail "watcher missed track 3 (visible=0)"; }
grep -Fq "CHANGE visible=0 status=Stopped bus= artist= title= count=0" "$WATCH1_LOG" \
	|| { cat "$WATCH1_LOG" >&2; fail "watcher missed post-kill removal (visible=0)"; }
pass "test_mpris_watch verified tracks 1-2 visible=1, track 3 visible=0, post-kill visible=0"

grep -Fq "member=PlayPause" "$MON_LOG" || { cat "$MON_LOG" >&2; fail "dbus-monitor missed PlayPause"; }
grep -Fq "member=Next" "$MON_LOG"      || { cat "$MON_LOG" >&2; fail "dbus-monitor missed Next"; }
grep -Fq "member=Previous" "$MON_LOG"  || { cat "$MON_LOG" >&2; fail "dbus-monitor missed Previous"; }
pass "dbus-monitor confirmed PlayPause, Next, Previous reached mpris_test"

# ------------------------------------------------------------------
# Suite 2: Fake player edge cases & curve-hotkey integration
# ------------------------------------------------------------------
WATCH2_LOG="$RUN_DIR/watch2.log"
FAKE1_LOG="$RUN_DIR/fake1.log"
FAKE2_LOG="$RUN_DIR/fake2.log"

"$WATCH" 20 >"$WATCH2_LOG" 2>&1 &
WATCH2_PID=$!
add_pid "$WATCH2_PID"
wait_file_grep "$WATCH2_LOG" "READY" 30 || fail "watch2 did not become ready"

# fake1: Paused-only player with xesam:artist as single string 's'
"$FAKE" fake1 Paused "Solo Artist" "Paused Track" s >"$FAKE1_LOG" 2>&1 &
FAKE1_PID=$!
add_pid "$FAKE1_PID"
wait_file_grep "$FAKE1_LOG" "READY org.mpris.MediaPlayer2.fake1" 30 || fail "fake1 not ready"

wait_status_eq "Paused${TAB}Solo Artist${TAB}Paused Track" 20 || fail "fake1 paused status wrong"
pass "single-string xesam:artist and Paused status parsed"

wait_file_grep "$WATCH2_LOG" "CHANGE visible=0 status=Paused bus=org.mpris.MediaPlayer2.fake1 artist=Solo Artist title=Paused Track count=1" 20 \
	|| { cat "$WATCH2_LOG" >&2; fail "watch2 missed paused-only fake1"; }

# PlayPause must target the Paused-only player, which toggles it to Playing via partial PropertiesChanged
"$CM" play-pause || fail "play-pause against Paused-only player failed"
wait_file_grep "$FAKE1_LOG" "CALL PlayPause" 20 || fail "fake1 did not receive PlayPause"
wait_file_grep "$WATCH2_LOG" "CHANGE visible=1 status=Playing bus=org.mpris.MediaPlayer2.fake1 artist=Solo Artist title=Paused Track count=1" 20 \
	|| { cat "$WATCH2_LOG" >&2; fail "watch2 did not see Paused->Playing with metadata preserved"; }
pass "Paused-only player targeted by play-pause and partial PropertiesChanged preserved metadata"

"$CM" next || fail "next against fake1 failed"
"$CM" prev || fail "prev against fake1 failed"
wait_file_grep "$FAKE1_LOG" "CALL Next" 20     || fail "fake1 did not receive Next"
wait_file_grep "$FAKE1_LOG" "CALL Previous" 20 || fail "fake1 did not receive Previous"
pass "fake1 recorded Next and Previous calls"

# fake2: Paused initially with multi-element 'as' artist -> "Lead, Co-Artist"
"$FAKE" fake2 Paused "Lead" "Before Invalidate" multi >"$FAKE2_LOG" 2>&1 &
FAKE2_PID=$!
add_pid "$FAKE2_PID"
wait_file_grep "$FAKE2_LOG" "READY org.mpris.MediaPlayer2.fake2" 30 || fail "fake2 not ready"

list_out=$("$CM" list)
printf '%s\n' "$list_out" | grep -Fq "org.mpris.MediaPlayer2.fake1${TAB}Playing${TAB}Solo Artist${TAB}Paused Track" \
	|| fail "list missing fake1: $list_out"
printf '%s\n' "$list_out" | grep -Fq "org.mpris.MediaPlayer2.fake2${TAB}Paused${TAB}Lead, Co-Artist${TAB}Before Invalidate" \
	|| fail "list missing fake2 multi-artist join: $list_out"
pass "multi-element xesam:artist array joined with ', ' and list shows both players"

got=$("$CM" status)
assert_eq "Playing beats Paused" "$got" "Playing${TAB}Solo Artist${TAB}Paused Track"

# SIGUSR1 on fake2 emits invalidated [PlaybackStatus, Metadata] and switches to Playing "After Invalidate"
kill -USR1 "$FAKE2_PID"
wait_file_grep "$WATCH2_LOG" "CHANGE visible=1 status=Playing bus=org.mpris.MediaPlayer2.fake2 artist=Lead, Co-Artist title=After Invalidate count=2" 30 \
	|| { cat "$WATCH2_LOG" >&2; fail "watch2 missed invalidated GetAll re-query / most-recent Playing"; }
pass "invalidated properties triggered GetAll and most-recent Playing took precedence"

stop_pid "$FAKE1_PID"
stop_pid "$WATCH2_PID"

# Test bin/curve-hotkey resolving curve-mpris next to the script (with no curve-mpris on PATH)
HOTKEY_DIR="$RUN_DIR/hotkey_bin"
mkdir -p "$HOTKEY_DIR"
cp "$REPO_DIR/bin/curve-hotkey" "$HOTKEY_DIR/curve-hotkey"
cp "$CM" "$HOTKEY_DIR/curve-mpris"
chmod +x "$HOTKEY_DIR/curve-hotkey" "$HOTKEY_DIR/curve-mpris"

got=$("$HOTKEY_DIR/curve-hotkey" media-status)
assert_eq "curve-hotkey media-status via adjacent curve-mpris" "$got" \
	"Playing${TAB}Lead, Co-Artist${TAB}After Invalidate"

"$HOTKEY_DIR/curve-hotkey" media-next
"$HOTKEY_DIR/curve-hotkey" media-prev
"$HOTKEY_DIR/curve-hotkey" media-play-pause
wait_file_grep "$FAKE2_LOG" "CALL Next" 20      || fail "curve-hotkey media-next missed fake2"
wait_file_grep "$FAKE2_LOG" "CALL Previous" 20  || fail "curve-hotkey media-prev missed fake2"
wait_file_grep "$FAKE2_LOG" "CALL PlayPause" 20 || fail "curve-hotkey media-play-pause missed fake2"
wait_status_eq "Paused${TAB}Lead, Co-Artist${TAB}After Invalidate" 20 || fail "fake2 did not pause via curve-hotkey"
pass "curve-hotkey media-status/next/prev/play-pause work end-to-end"

stop_pid "$FAKE2_PID"

echo "ALL TESTS PASSED ($PASS_COUNT assertions)"
