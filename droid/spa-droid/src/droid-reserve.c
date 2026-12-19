/* SPDX-FileCopyrightText: Copyright (c) 2026 misc-de */
/* SPDX-FileCopyrightText: Copyright © 2019 Wim Taymans */
/* SPDX-License-Identifier: MIT */
/* The client half of org.freedesktop.ReserveDevice1, see droid-reserve.h.
 *
 * Ported from PipeWire's src/tools/reserve.c (MIT, Copyright © 2019 Wim
 * Taymans). The protocol: http://git.0pointer.de/?p=reserve.git;a=blob;f=reserve.txt
 *
 *   1. RequestName(org.freedesktop.ReserveDevice1.AudioN), without
 *      DO_NOT_QUEUE: free, the name is ours at once; held, we wait in the
 *      bus' queue behind the owner.
 *   2. Held: RequestRelease(priority) to the owner. WirePlumber (module
 *      reserve-device, alsa.lua) destroys its ALSA device for the card and
 *      gives the name up, and the bus hands it to us: NameAcquired.
 *   3. Done: ReleaseName. The name is free; WirePlumber takes it again and
 *      creates the ALSA device anew.
 *
 * No ALLOW_REPLACEMENT: the card is the call's until the call lets it go.
 * A RequestRelease aimed at us is answered with false for the same reason.
 *
 * Every call to the bus is asynchronous: this runs on the daemon's main loop,
 * and the owner may well need that loop to finish its own release.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dbus/dbus.h>

#include <spa/support/log.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

#include "droid-reserve.h"

#define NAME "droid-reserve"
#define SERVICE_NAMESPACE "org.freedesktop.ReserveDevice1"
#define OBJECT_PREFIX "/org/freedesktop/ReserveDevice1/"
/* An owner that does not answer within this is treated as one that said no. */
#define CALL_TIMEOUT_MS 5000

struct droid_reserve {
	DBusConnection *connection;
	struct spa_log *log;
	const struct droid_reserve_events *events;
	void *data;

	int32_t priority;
	char service_name[128];
	char object_path[128];
	char application_name[64];

	DBusPendingCall *request_name;     /* our RequestName, in flight */
	DBusPendingCall *request_release;  /* our RequestRelease, in flight */

	bool filtering;
	bool registered;
	bool queued;        /* asked for the name: owned or waiting for it */
	bool owned;
	bool settled;       /* acquired or denied has been reported */
};

/* From reserve.c: cf. dbus-marshal-validate.c:_dbus_validate_bus_name_full */
static bool valid_device_name(const char *name)
{
	const char *p = name;

	if (!p || !*p)
		return false;
	for (; *p; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		    *p == '-' || *p == '_')
			continue;
		if (*p >= '0' && *p <= '9' && p != name)
			continue;
		return false;
	}
	return true;
}

/* Report once, and as the last thing touching r: the listener may destroy it. */
static void settle(struct droid_reserve *r, bool acquired)
{
	const struct droid_reserve_events *ev = r->events;
	void *data = r->data;

	if (r->settled)
		return;
	r->settled = true;
	if (acquired && ev->acquired)
		ev->acquired(data);
	else if (!acquired && ev->denied)
		ev->denied(data);
}

/* --------------------------------------------- the object we export */

static dbus_bool_t add_variant(DBusMessage *m, int type, const void *data)
{
	DBusMessageIter iter, sub;
	char t[2] = { (char) type, 0 };

	dbus_message_iter_init_append(m, &iter);
	if (!dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, t, &sub))
		return false;
	if (!dbus_message_iter_append_basic(&sub, type, data)) {
		dbus_message_iter_abandon_container(&iter, &sub);
		return false;
	}
	return dbus_message_iter_close_container(&iter, &sub);
}

static DBusHandlerResult object_handler(DBusConnection *c, DBusMessage *m, void *userdata)
{
	struct droid_reserve *r = userdata;
	DBusMessage *reply = NULL;
	DBusError error;

	dbus_error_init(&error);

	if (dbus_message_is_method_call(m, SERVICE_NAMESPACE, "RequestRelease")) {
		int32_t priority;
		dbus_bool_t no = false;

		if (!dbus_message_get_args(m, &error, DBUS_TYPE_INT32, &priority,
					DBUS_TYPE_INVALID))
			goto invalid;
		/* A call is on the card: nobody gets it, whatever the priority. */
		spa_log_info(r->log, NAME " %s: release requested (priority %d) - "
				"refused, a call holds the card", r->service_name, priority);
		if (!(reply = dbus_message_new_method_return(m)) ||
		    !dbus_message_append_args(reply, DBUS_TYPE_BOOLEAN, &no,
					DBUS_TYPE_INVALID))
			goto oom;
	} else if (dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "Get")) {
		const char *interface, *property;

		if (!dbus_message_get_args(m, &error, DBUS_TYPE_STRING, &interface,
					DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID))
			goto invalid;
		if (!spa_streq(interface, SERVICE_NAMESPACE))
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
		if (spa_streq(property, "ApplicationName") ||
		    spa_streq(property, "ApplicationDeviceName")) {
			const char *s = r->application_name;
			if (!(reply = dbus_message_new_method_return(m)) ||
			    !add_variant(reply, DBUS_TYPE_STRING, &s))
				goto oom;
		} else if (spa_streq(property, "Priority")) {
			if (!(reply = dbus_message_new_method_return(m)) ||
			    !add_variant(reply, DBUS_TYPE_INT32, &r->priority))
				goto oom;
		} else if (!(reply = dbus_message_new_error_printf(m,
					DBUS_ERROR_UNKNOWN_PROPERTY,
					"Unknown property %s", property))) {
			goto oom;
		}
	} else {
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	dbus_connection_send(c, reply, NULL);
	dbus_message_unref(reply);
	return DBUS_HANDLER_RESULT_HANDLED;

invalid:
	if ((reply = dbus_message_new_error(m, DBUS_ERROR_INVALID_ARGS,
					"Invalid arguments"))) {
		dbus_connection_send(c, reply, NULL);
		dbus_message_unref(reply);
	}
	dbus_error_free(&error);
	return DBUS_HANDLER_RESULT_HANDLED;
oom:
	if (reply)
		dbus_message_unref(reply);
	dbus_error_free(&error);
	return DBUS_HANDLER_RESULT_NEED_MEMORY;
}

static const DBusObjectPathVTable vtable = {
	.message_function = object_handler,
};

/* ----------------------------------------------- what the bus tells us */

static DBusHandlerResult filter_handler(DBusConnection *c, DBusMessage *m, void *userdata)
{
	struct droid_reserve *r = userdata;
	const char *name = NULL;
	bool acquired;

	acquired = dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameAcquired");
	if (!acquired && !dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameLost"))
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	/* Only the bus itself says who owns a name; anyone else could send a
	 * signal with that member to us. */
	if (!spa_streq(dbus_message_get_sender(m), DBUS_SERVICE_DBUS) ||
	    !dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID) ||
	    !spa_streq(name, r->service_name))
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	if (acquired) {
		if (!r->owned) {
			r->owned = true;
			spa_log_info(r->log, NAME " %s acquired", r->service_name);
			settle(r, true);
		}
	} else if (r->owned) {
		r->owned = false;
		r->queued = false;
		spa_log_warn(r->log, NAME " %s lost", r->service_name);
		if (r->events->lost)
			r->events->lost(r->data);
	}
	/* Others on this connection may want the same signal. */
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* A finished call: its reply, or NULL; the pending call is gone afterwards. */
static DBusMessage *finish(DBusPendingCall **slot, DBusPendingCall *pending)
{
	DBusMessage *reply = dbus_pending_call_steal_reply(pending);

	dbus_pending_call_unref(pending);
	*slot = NULL;
	return reply;
}

static void on_request_release(DBusPendingCall *pending, void *userdata)
{
	struct droid_reserve *r = userdata;
	DBusMessage *reply = finish(&r->request_release, pending);
	dbus_bool_t released = false;

	if (reply == NULL || dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
		spa_log_warn(r->log, NAME " %s: the owner did not answer RequestRelease%s%s",
				r->service_name, reply ? ": " : "",
				reply ? dbus_message_get_error_name(reply) : "");
	} else if (!dbus_message_get_args(reply, NULL, DBUS_TYPE_BOOLEAN, &released,
				DBUS_TYPE_INVALID)) {
		released = false;
	}
	if (reply)
		dbus_message_unref(reply);

	if (released) {
		/* The name comes with NameAcquired, which may already be here. */
		spa_log_info(r->log, NAME " %s: the owner lets go", r->service_name);
		return;
	}
	if (r->owned)
		return;
	spa_log_warn(r->log, NAME " %s: the owner keeps the card", r->service_name);
	settle(r, false);
}

static int request_release(struct droid_reserve *r)
{
	DBusMessage *m;
	DBusPendingCall *pending = NULL;

	if (!(m = dbus_message_new_method_call(r->service_name, r->object_path,
					SERVICE_NAMESPACE, "RequestRelease")))
		return -ENOMEM;
	if (!dbus_message_append_args(m, DBUS_TYPE_INT32, &r->priority, DBUS_TYPE_INVALID) ||
	    !dbus_connection_send_with_reply(r->connection, m, &pending, CALL_TIMEOUT_MS) ||
	    pending == NULL) {
		dbus_message_unref(m);
		return -EIO;
	}
	dbus_message_unref(m);
	/* No reply can be dispatched before this: that only happens from the
	 * main loop, which is where we are. */
	if (!dbus_pending_call_set_notify(pending, on_request_release, r, NULL)) {
		dbus_pending_call_cancel(pending);
		dbus_pending_call_unref(pending);
		return -ENOMEM;
	}
	r->request_release = pending;
	return 0;
}

static void on_request_name(DBusPendingCall *pending, void *userdata)
{
	struct droid_reserve *r = userdata;
	DBusMessage *reply = finish(&r->request_name, pending);
	uint32_t res = 0;
	int err;

	if (reply == NULL || dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR ||
	    !dbus_message_get_args(reply, NULL, DBUS_TYPE_UINT32, &res, DBUS_TYPE_INVALID)) {
		spa_log_warn(r->log, NAME " %s: RequestName failed%s%s", r->service_name,
				reply ? ": " : "",
				reply && dbus_message_get_error_name(reply)
					? dbus_message_get_error_name(reply) : "");
		if (reply)
			dbus_message_unref(reply);
		settle(r, false);
		return;
	}
	dbus_message_unref(reply);

	switch (res) {
	case DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER:
	case DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER:
		/* Nobody had it. NameAcquired says the same, whichever is first. */
		r->queued = true;
		if (!r->owned) {
			r->owned = true;
			spa_log_info(r->log, NAME " %s acquired, it was free", r->service_name);
		}
		settle(r, true);
		return;
	case DBUS_REQUEST_NAME_REPLY_IN_QUEUE:
		r->queued = true;
		spa_log_info(r->log, NAME " %s is held - asking the owner to release it",
				r->service_name);
		if ((err = request_release(r)) < 0) {
			spa_log_warn(r->log, NAME " %s: RequestRelease not sent: %s",
					r->service_name, spa_strerror(err));
			settle(r, false);
		}
		return;
	default:
		spa_log_warn(r->log, NAME " %s: RequestName answered %u", r->service_name, res);
		settle(r, false);
		return;
	}
}

static int request_name(struct droid_reserve *r)
{
	DBusMessage *m;
	DBusPendingCall *pending = NULL;
	const char *name = r->service_name;
	uint32_t flags = 0;   /* queue, and never let anyone replace us */

	if (!(m = dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
					DBUS_INTERFACE_DBUS, "RequestName")))
		return -ENOMEM;
	if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &name,
				DBUS_TYPE_UINT32, &flags, DBUS_TYPE_INVALID) ||
	    !dbus_connection_send_with_reply(r->connection, m, &pending, CALL_TIMEOUT_MS) ||
	    pending == NULL) {
		dbus_message_unref(m);
		return -EIO;
	}
	dbus_message_unref(m);
	if (!dbus_pending_call_set_notify(pending, on_request_name, r, NULL)) {
		dbus_pending_call_cancel(pending);
		dbus_pending_call_unref(pending);
		return -ENOMEM;
	}
	r->request_name = pending;
	return 0;
}

/* ------------------------------------------------------------- API */

struct droid_reserve *droid_reserve_new(void *dbus_connection,
		const char *device_name, const char *application_name,
		int32_t priority, struct spa_log *log,
		const struct droid_reserve_events *events, void *data)
{
	struct droid_reserve *r;
	int res;

	if (dbus_connection == NULL || events == NULL || !valid_device_name(device_name) ||
	    strlen(device_name) > 64) {
		errno = EINVAL;
		return NULL;
	}
	if ((r = calloc(1, sizeof(*r))) == NULL)
		return NULL;

	r->connection = dbus_connection_ref(dbus_connection);
	r->log = log;
	r->events = events;
	r->data = data;
	r->priority = priority;
	snprintf(r->service_name, sizeof(r->service_name), SERVICE_NAMESPACE ".%s", device_name);
	snprintf(r->object_path, sizeof(r->object_path), OBJECT_PREFIX "%s", device_name);
	snprintf(r->application_name, sizeof(r->application_name), "%s",
			application_name ? application_name : "");

	if (!dbus_connection_add_filter(r->connection, filter_handler, r, NULL)) {
		res = -ENOMEM;
		goto error;
	}
	r->filtering = true;
	/* Fails when the path is taken: a second reservation of the same card
	 * on this connection. */
	if (!dbus_connection_try_register_object_path(r->connection, r->object_path,
				&vtable, r, NULL)) {
		res = -EEXIST;
		goto error;
	}
	r->registered = true;

	if ((res = request_name(r)) < 0)
		goto error;
	spa_log_debug(r->log, NAME " %p: reserving %s", r, r->service_name);
	return r;

error:
	droid_reserve_destroy(r);
	errno = -res;
	return NULL;
}

void droid_reserve_destroy(struct droid_reserve *r)
{
	if (r == NULL)
		return;

	if (r->request_name) {
		dbus_pending_call_cancel(r->request_name);
		dbus_pending_call_unref(r->request_name);
		r->request_name = NULL;
		/* The bus may have queued us already; the reply will not say. */
		r->queued = true;
	}
	if (r->request_release) {
		dbus_pending_call_cancel(r->request_release);
		dbus_pending_call_unref(r->request_release);
		r->request_release = NULL;
	}
	if (r->filtering)
		dbus_connection_remove_filter(r->connection, filter_handler, r);
	if (r->registered)
		dbus_connection_unregister_object_path(r->connection, r->object_path);

	/* Owner or still waiting in the queue: either way out, without waiting
	 * for the answer. The next owner (WirePlumber) gets NameOwnerChanged. */
	if (r->queued || r->owned) {
		DBusMessage *m = dbus_message_new_method_call(DBUS_SERVICE_DBUS,
				DBUS_PATH_DBUS, DBUS_INTERFACE_DBUS, "ReleaseName");
		const char *name = r->service_name;

		if (m && dbus_message_append_args(m, DBUS_TYPE_STRING, &name,
					DBUS_TYPE_INVALID)) {
			dbus_message_set_no_reply(m, true);
			if (!dbus_connection_send(r->connection, m, NULL))
				spa_log_warn(r->log, NAME " %s: ReleaseName not sent",
						r->service_name);
			else
				spa_log_info(r->log, NAME " %s released", r->service_name);
		}
		if (m)
			dbus_message_unref(m);
	}

	dbus_connection_unref(r->connection);
	free(r);
}
