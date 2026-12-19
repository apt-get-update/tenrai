/* SPDX-FileCopyrightText: Copyright (c) 2026 misc-de */
/* SPDX-FileCopyrightText: Copyright © 2019 Wim Taymans */
/* SPDX-License-Identifier: MIT */
/* The D-Bus device reservation (org.freedesktop.ReserveDevice1), the client
 * half only: take a sound card away from whoever holds it, give it back.
 *
 * Ported from PipeWire's src/tools/reserve.c and reserve.h (MIT, Copyright ©
 * 2019 Wim Taymans; pipewire/upstream/src/tools/ in this repository). What
 * changed: every bus call is asynchronous - the HAL runs on the daemon's main
 * loop, which must not wait for WirePlumber - and the owner is asked to let go
 * first (RequestRelease), as the protocol wants it.
 *
 * Main loop only: the connection is dispatched there (SPA's dbus support), and
 * every callback below comes from there. Never from the data thread.
 */
#pragma once

#include <stdint.h>

struct spa_log;
struct droid_reserve;

struct droid_reserve_events {
	/* The name is ours: the previous owner has let go of the card. */
	void (*acquired)(void *data);
	/* The owner refused, or the bus did. We stay queued for the name, but
	 * nobody should wait for it any more. */
	void (*denied)(void *data);
	/* We owned the name and lost it. */
	void (*lost)(void *data);
};

/* dbus_connection is a DBusConnection *, opaque here so that the node does not
 * need libdbus' headers. device_name is "AudioN", N the ALSA card number.
 * NULL with errno set when it could not even be started. */
struct droid_reserve *droid_reserve_new(void *dbus_connection,
		const char *device_name, const char *application_name,
		int32_t priority, struct spa_log *log,
		const struct droid_reserve_events *events, void *data);

/* Gives the name back (or leaves the queue) and frees everything. No event
 * fires after this returns. */
void droid_reserve_destroy(struct droid_reserve *r);
