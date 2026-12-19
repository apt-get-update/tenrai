/* SPDX-FileCopyrightText: Copyright (c) 2026 misc-de */
/* SPDX-License-Identifier: MIT */
/* droid-reserve.c against a real bus (dbus-run-session gives a private one).
 *
 * The other side is a stand-in for WirePlumber's module-reserve-device and
 * alsa.lua, as they behave in 0.5 (modules/module-reserve-device/
 * reserve-device.c, transitions.c): it owns the name with DO_NOT_QUEUE and
 * ALLOW_REPLACEMENT at priority -20, answers RequestRelease from anyone at or
 * above that by giving the name up and saying true, and when the name is free
 * again takes it back. What is checked is the protocol on the wire, not
 * WirePlumber itself.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dbus/dbus.h>

#include <spa/support/log.h>
#include <spa/utils/string.h>

#include "droid-reserve.h"

#define NAME_AUDIO "org.freedesktop.ReserveDevice1.Audio1"
#define PATH_AUDIO "/org/freedesktop/ReserveDevice1/Audio1"

static int failures, checks;

static bool check(const char *what, bool cond)
{
	checks++;
	printf("  %s %s\n", cond ? "\033[32mok\033[0m  " : "\033[31mFAIL\033[0m", what);
	if (!cond)
		failures++;
	return cond;
}

/* ------------------------------------------------ WirePlumber's side */

static struct {
	DBusConnection *c;
	int32_t priority;
	bool owns;
	bool refuse;           /* answer false, keep the name */
	bool silent;           /* never answer RequestRelease */
	unsigned release_requests;
	int32_t asked_priority;
} wp;

static bool wp_own(void)
{
	int r = dbus_bus_request_name(wp.c, NAME_AUDIO,
			DBUS_NAME_FLAG_DO_NOT_QUEUE | DBUS_NAME_FLAG_ALLOW_REPLACEMENT, NULL);
	wp.owns = r == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER;
	return wp.owns;
}

static DBusHandlerResult wp_object(DBusConnection *c, DBusMessage *m, void *data)
{
	DBusMessage *reply;
	dbus_bool_t yes;
	int32_t prio = 0;

	if (!dbus_message_is_method_call(m, "org.freedesktop.ReserveDevice1", "RequestRelease"))
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	dbus_message_get_args(m, NULL, DBUS_TYPE_INT32, &prio, DBUS_TYPE_INVALID);
	wp.release_requests++;
	wp.asked_priority = prio;
	if (wp.silent)
		return DBUS_HANDLER_RESULT_HANDLED;
	yes = !wp.refuse && prio >= wp.priority;
	if (yes) {
		/* alsa.lua: destroy the device, then rd:call("release") - which
		 * gives the name up and only then answers */
		dbus_bus_release_name(c, NAME_AUDIO, NULL);
		wp.owns = false;
	}
	reply = dbus_message_new_method_return(m);
	dbus_message_append_args(reply, DBUS_TYPE_BOOLEAN, &yes, DBUS_TYPE_INVALID);
	dbus_connection_send(c, reply, NULL);
	dbus_message_unref(reply);
	return DBUS_HANDLER_RESULT_HANDLED;
}

static const DBusObjectPathVTable wp_vtable = { .message_function = wp_object };

/* --------------------------------------------------------- our side */

static struct {
	unsigned acquired, denied, lost;
	struct droid_reserve *destroy_in_callback;
} ev;

static void on_acquired(void *data)
{
	ev.acquired++;
	if (ev.destroy_in_callback) {
		droid_reserve_destroy(ev.destroy_in_callback);
		ev.destroy_in_callback = NULL;
	}
}
static void on_denied(void *data) { ev.denied++; }
static void on_lost(void *data) { ev.lost++; }

static const struct droid_reserve_events events = {
	.acquired = on_acquired, .denied = on_denied, .lost = on_lost,
};

static DBusConnection *us;

/* Both sides run until cond() holds or half a second without it. */
static bool pump(bool (*cond)(void))
{
	int i;

	for (i = 0; i < 500; i++) {
		if (cond && cond())
			return true;
		dbus_connection_read_write_dispatch(us, 1);
		while (dbus_connection_dispatch(us) == DBUS_DISPATCH_DATA_REMAINS);
		dbus_connection_read_write_dispatch(wp.c, 0);
		while (dbus_connection_dispatch(wp.c) == DBUS_DISPATCH_DATA_REMAINS);
	}
	return cond ? cond() : true;
}

static bool got_acquired(void) { return ev.acquired > 0; }
static bool got_denied(void) { return ev.denied > 0; }
static bool name_free(void) { return !dbus_bus_name_has_owner(wp.c, NAME_AUDIO, NULL); }

static char *owner(void)
{
	static char buf[64];
	DBusMessage *m, *r;
	const char *s = "";

	m = dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
			DBUS_INTERFACE_DBUS, "GetNameOwner");
	s = NAME_AUDIO;
	dbus_message_append_args(m, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID);
	r = dbus_connection_send_with_reply_and_block(wp.c, m, 1000, NULL);
	dbus_message_unref(m);
	buf[0] = '\0';
	if (r && dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID))
		snprintf(buf, sizeof(buf), "%s", s);
	if (r)
		dbus_message_unref(r);
	return buf;
}

/* Not dbus_bus_get_private(): that one files the connection under libdbus'
 * global bus lock, and closing it then takes the two locks the other way
 * round (ThreadSanitizer, inside libdbus). The bus is the same. */
static DBusConnection *connect_bus(void)
{
	const char *address = getenv("DBUS_SESSION_BUS_ADDRESS");
	DBusConnection *c;

	if (!address || !(c = dbus_connection_open_private(address, NULL)))
		return NULL;
	if (!dbus_bus_register(c, NULL)) {
		dbus_connection_close(c);
		dbus_connection_unref(c);
		return NULL;
	}
	dbus_connection_set_exit_on_disconnect(c, false);
	return c;
}

static void reset(void)
{
	memset(&ev, 0, sizeof(ev));
	wp.refuse = wp.silent = false;
	wp.release_requests = 0;
	if (!wp.owns)
		wp_own();
}

int main(void)
{
	struct droid_reserve *r, *r2;

	printf("droid-reserve\n");
	if (!(us = connect_bus()) || !(wp.c = connect_bus())) {
		printf("  \033[31mFAIL\033[0m no session bus - run under dbus-run-session\n");
		return 1;
	}
	wp.priority = -20;
	dbus_connection_register_object_path(wp.c, PATH_AUDIO, &wp_vtable, NULL);

	printf("\na free card\n");
	memset(&ev, 0, sizeof(ev));
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	check("the reservation starts", r != NULL);
	check("and the name is ours", pump(got_acquired) && ev.acquired == 1);
	check("owned by us", spa_streq(owner(), dbus_bus_get_unique_name(us)));
	droid_reserve_destroy(r);
	check("given back", pump(name_free));

	printf("\nWirePlumber holds it\n");
	reset();
	check("WirePlumber owns the name", wp.owns);
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	check("asked to release it", pump(got_acquired) && wp.release_requests == 1);
	check("with our priority", wp.asked_priority == 0);
	check("it let go, the name came to us", ev.acquired == 1 && ev.denied == 0 &&
			spa_streq(owner(), dbus_bus_get_unique_name(us)));
	check("WirePlumber taking it back now fails", !wp_own());
	{
		/* WirePlumber's acquire transition asks us in turn */
		DBusMessage *m = dbus_message_new_method_call(NAME_AUDIO, PATH_AUDIO,
				"org.freedesktop.ReserveDevice1", "RequestRelease");
		DBusPendingCall *p = NULL;
		DBusMessage *reply;
		dbus_bool_t b = true;
		int32_t prio = 1000;

		dbus_message_append_args(m, DBUS_TYPE_INT32, &prio, DBUS_TYPE_INVALID);
		dbus_connection_send_with_reply(wp.c, m, &p, 1000);
		dbus_message_unref(m);
		pump(NULL);
		dbus_pending_call_block(p);
		reply = dbus_pending_call_steal_reply(p);
		dbus_pending_call_unref(p);
		check("a release request to us is refused, whatever the priority",
				reply && dbus_message_get_args(reply, NULL, DBUS_TYPE_BOOLEAN, &b,
					DBUS_TYPE_INVALID) && !b);
		if (reply)
			dbus_message_unref(reply);
	}
	check("and the name stays", spa_streq(owner(), dbus_bus_get_unique_name(us)));
	droid_reserve_destroy(r);
	check("released: free for WirePlumber", pump(name_free));
	check("which takes it again", wp_own());

	printf("\nWirePlumber refuses\n");
	reset();
	wp.refuse = true;
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	check("denied", pump(got_denied) && ev.acquired == 0);
	check("WirePlumber keeps it", wp.owns && !spa_streq(owner(), dbus_bus_get_unique_name(us)));
	droid_reserve_destroy(r);
	pump(NULL);
	dbus_bus_release_name(wp.c, NAME_AUDIO, NULL);
	wp.owns = false;
	check("out of the queue: nobody gets it behind WirePlumber's back", pump(name_free));

	printf("\na lower priority is refused by WirePlumber itself\n");
	reset();
	r = droid_reserve_new(us, "Audio1", "Tenrai call", -30, NULL, &events, NULL);
	check("denied", pump(got_denied));
	droid_reserve_destroy(r);
	pump(NULL);

	printf("\nedges\n");
	reset();
	wp.silent = true;
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	pump(NULL);
	check("an owner that never answers: no event yet", ev.acquired == 0 && ev.denied == 0);
	droid_reserve_destroy(r);
	pump(NULL);
	check("destroyed with the call in flight: nothing fires", ev.acquired == 0 &&
			ev.denied == 0);
	dbus_bus_release_name(wp.c, NAME_AUDIO, NULL);
	wp.owns = false;
	pump(name_free);

	memset(&ev, 0, sizeof(ev));
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	ev.destroy_in_callback = r;
	check("destroyed from inside its own event", pump(got_acquired) &&
			ev.destroy_in_callback == NULL);
	check("and the name is free", pump(name_free));

	memset(&ev, 0, sizeof(ev));
	r = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	r2 = droid_reserve_new(us, "Audio1", "Tenrai call", 0, NULL, &events, NULL);
	check("the same card twice on one connection is refused", r && !r2 && errno == EEXIST);
	droid_reserve_destroy(r);
	pump(NULL);
	check("not a bus name", !droid_reserve_new(us, "1Audio", "x", 0, NULL, &events, NULL) &&
			errno == EINVAL);
	check("no connection", !droid_reserve_new(NULL, "Audio1", "x", 0, NULL, &events, NULL));
	droid_reserve_destroy(NULL);

	dbus_connection_close(us);
	dbus_connection_unref(us);
	dbus_connection_close(wp.c);
	dbus_connection_unref(wp.c);
	dbus_shutdown();

	printf("\n  %d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
