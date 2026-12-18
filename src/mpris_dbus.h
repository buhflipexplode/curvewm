/* SPDX-License-Identifier: 0BSD */
/*
 * mpris_dbus.h - Native MPRIS2 "now playing" tracker for the curvewm bar
 * (no playerctl, no glib). Talks to the session bus through libdbus-1.
 *
 * How it works:
 *   1. ListNames on the bus -> every org.mpris.MediaPlayer2.* name is a player.
 *   2. NameOwnerChanged tells us when players appear or exit.
 *   3. For each player: Properties.GetAll("org.mpris.MediaPlayer2.Player"),
 *      then Properties.PropertiesChanged on /org/mpris/MediaPlayer2 keeps
 *      PlaybackStatus and Metadata (xesam:title, xesam:artist) up to date.
 *
 * Bar visibility rule: the pill is shown only while at least one player is
 * "Playing". Paused / Stopped / no players => hidden.
 *
 * Control target rule (bar buttons and media hotkeys):
 *   the most recently Playing player, else the most recently Paused player,
 *   else any player. So the Play key resumes a paused player.
 */
#ifndef CURVE_MPRIS_DBUS_H
#define CURVE_MPRIS_DBUS_H

#include <stdbool.h>

enum mpris_status {
	MPRIS_STATUS_STOPPED = 0,
	MPRIS_STATUS_PAUSED,
	MPRIS_STATUS_PLAYING,
};

struct mpris_now_playing {
	bool visible;                /* true only when status == PLAYING */
	enum mpris_status status;
	char bus_name[128];          /* e.g. org.mpris.MediaPlayer2.testplayer */
	char artist[96];             /* xesam:artist (as or s), joined with ", " */
	char title[128];             /* xesam:title */
};

struct mpris;

/* on_change(data) is called (from mpris_dispatch) whenever the value returned
 * by mpris_get_now_playing() may have changed. May be NULL. */
struct mpris *mpris_create(void (*on_change)(void *data), void *data);
void mpris_destroy(struct mpris *m);

/* Session-bus fd to poll for POLLIN (-1 while not connected). The fd can
 * change after a reconnect, so re-check it after mpris_tick(). */
int mpris_get_fd(const struct mpris *m);

/* Call when the fd is readable. Never blocks. */
void mpris_dispatch(struct mpris *m);

/* Call about once per second: reconnects to the bus if it went away and
 * pumps any buffered messages. */
void mpris_tick(struct mpris *m);

/* Fill *out with the player the bar should show. Returns out->visible. */
bool mpris_get_now_playing(const struct mpris *m, struct mpris_now_playing *out);

/* Send org.mpris.MediaPlayer2.Player.{PlayPause,Next,Previous} to the
 * control target. Return false if there is no player at all. */
bool mpris_play_pause(struct mpris *m);
bool mpris_next(struct mpris *m);
bool mpris_previous(struct mpris *m);

/* For the curve-mpris CLI: block (polling the bus) until the initial
 * ListNames + GetAll replies have arrived or timeout_ms elapsed. */
bool mpris_wait_ready(struct mpris *m, int timeout_ms);

/* For the curve-mpris CLI: number of known players and a per-player view. */
int mpris_player_count(const struct mpris *m);
bool mpris_player_info(const struct mpris *m, int idx, struct mpris_now_playing *out);

#endif /* CURVE_MPRIS_DBUS_H */
