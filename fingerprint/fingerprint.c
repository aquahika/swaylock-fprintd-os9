/*
 * Based on fprintd util to verify a fingerprint
 * Copyright (C) 2008 Daniel Drake <dsd@gentoo.org>
 * Copyright (C) 2020 Marco Trevisan <marco.trevisan@canonical.com>
 * Copyright (C) 2023 Alexandr Lutsai <s.lyra@ya.ru>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <gio/gio.h>

#include "fingerprint.h"
#include "log.h"

// Limit for the D-Bus calls that block the event loop
#define CALL_TIMEOUT_MS 1000
#define RETRY_INTERVAL_US G_USEC_PER_SEC

static void display_message(struct FingerprintState *state, const char *fmt, ...) {
	va_list(args);
	va_start(args, fmt);
	vsnprintf(state->status, sizeof(state->status), fmt, args);
	va_end(args);

	state->sw_state->auth_state = AUTH_STATE_FINGERPRINT;
	state->sw_state->fingerprint_msg = state->status;
	damage_state(state->sw_state);
	schedule_auth_idle(state->sw_state);
}

// Only the first of a series of failures is shown, as retries follow each other
static void report_error(struct FingerprintState *state, const char *what, GError *error) {
	swaylock_log(state->failures == 0 ? LOG_ERROR : LOG_DEBUG, "%s: %s", what, error->message);
	if (state->failures++ == 0) {
		display_message(state, "Fingerprint error");
	}
}

static void create_manager(struct FingerprintState *state) {
	g_autoptr(GError) error = NULL;
	state->manager = fprint_dbus_manager_proxy_new_sync(
		state->connection,
		G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
			G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START_AT_CONSTRUCTION,
		"net.reactivated.Fprint",
		"/net/reactivated/Fprint/Manager",
		NULL, &error);
	if (state->manager == NULL) {
		report_error(state, "Failed to get Fprintd manager", error);
		return;
	}
	g_dbus_proxy_set_default_timeout(G_DBUS_PROXY(state->manager), CALL_TIMEOUT_MS);

	swaylock_log(LOG_DEBUG, "FPrint manager created");
}

static void proxy_signal_cb(GDBusProxy *proxy, const gchar *sender_name,
	const gchar *signal_name, GVariant *parameters, gpointer user_data);
static void claimed_cb(GObject *obj, GAsyncResult *res, gpointer user_data);

static void call_no_reply(FprintDBusDevice *device, const char *method) {
	g_dbus_proxy_call(G_DBUS_PROXY(device), method, NULL,
		G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, NULL, NULL, NULL);
}

static void close_device(struct FingerprintState *state) {
	if (state->device == NULL) {
		return;
	}

	g_signal_handlers_disconnect_by_func(state->device, proxy_signal_cb, state);
	call_no_reply(state->device, "VerifyStop");
	call_no_reply(state->device, "Release");
	g_clear_object(&state->device);
	state->started = state->completed = state->match = FALSE;
	state->next_open = g_get_monotonic_time() + RETRY_INTERVAL_US;
}

// Drops the session, fingerprint_verify() then opens a new one
static void reset_session(struct FingerprintState *state, const char *reason) {
	// Without a device it is being retried already, and a match must not be lost
	if (state->device == NULL || (state->completed && state->match)) {
		return;
	}

	swaylock_log(state->failures > 1 ? LOG_DEBUG : LOG_INFO,
		"Fingerprint session reset: %s", reason);
	close_device(state);
}

// Claims the next of state->paths, claimed_cb() moves on to the one after it
static void claim_next_device(struct FingerprintState *state) {
	g_autoptr(GError) error = NULL;
	const char *path = state->paths[state->next_path++];
	swaylock_log(LOG_DEBUG, "Fingerprint: using device %s", path);
	state->device = fprint_dbus_device_proxy_new_sync(
		state->connection,
		G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
			G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START_AT_CONSTRUCTION,
		"net.reactivated.Fprint",
		path, NULL, &error);
	if (state->device == NULL) {
		report_error(state, "failed to connect to device", error);
		return;
	}

	g_signal_connect(state->device, "g-signal", G_CALLBACK(proxy_signal_cb), state);
	// Claiming opens the sensor, which can take long: do not wait for it
	fprint_dbus_device_call_claim(state->device, "", NULL, claimed_cb, state);
}

static void open_device(struct FingerprintState *state) {
	g_autoptr(GError) error = NULL;
	g_autofree char *default_path = NULL;
	if (!fprint_dbus_manager_call_get_default_device_sync(state->manager, &default_path, NULL, &error)) {
		report_error(state, "Impossible to verify", error);
		return;
	}

	// fprintd can keep a sensor that re-enumerated while claimed as a stale
	// device, even as the default one, next to the new one. That one cannot be
	// claimed again, so the others are tried after the default device.
	g_auto(GStrv) all = NULL;
	fprint_dbus_manager_call_get_devices_sync(state->manager, &all, NULL, NULL);
	g_autoptr(GStrvBuilder) paths = g_strv_builder_new();
	g_strv_builder_add(paths, default_path);
	for (char **path = all; path != NULL && *path != NULL; path++) {
		if (!g_str_equal(*path, default_path)) {
			g_strv_builder_add(paths, *path);
		}
	}
	g_strfreev(state->paths);
	state->paths = g_strv_builder_end(paths);
	state->next_path = 0;
	claim_next_device(state);
}

static void verify_result(GObject *object, const char *result, gboolean done, void *user_data) {
	struct FingerprintState *state = user_data;
	swaylock_log(LOG_INFO, "Verify result: %s (%s)", result, done ? "done" : "not done");
	if (g_str_equal (result, "verify-disconnected")) {
		reset_session(state, "disconnected");
		return;
	}

	state->match = g_str_equal (result, "verify-match");
	if (g_str_equal (result, "verify-retry-scan")) {
		display_message(state, "Retry");
		return;
	} else if(g_str_equal (result, "verify-swipe-too-short")) {
		display_message(state, "Retry, too short");
		return;
	} else if(g_str_equal (result, "verify-finger-not-centered")) {
		display_message(state, "Retry, not centered");
		return;
	} else if(g_str_equal (result, "verify-remove-and-retry")) {
		display_message(state, "Remove and retry");
		return;
	}

	if(state->match) {
		display_message(state, "Fingerprint OK");
	} else if (g_str_equal (result, "verify-no-match")) {
		display_message(state, "No match");
		state->sw_state->auth_state = AUTH_STATE_FINGERPRINT_INVALID;
		start_shake(state->sw_state);
	} else {
		display_message(state, "Retry");
	}

	state->completed = TRUE;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_proxy_call_sync(G_DBUS_PROXY(state->device),
		"VerifyStop", NULL, G_DBUS_CALL_FLAGS_NONE, CALL_TIMEOUT_MS, NULL, &error);
	if (reply == NULL) {
		if (!state->match) {
			report_error(state, "VerifyStop failed", error);
		}
		reset_session(state, "error");
	}
}

static void verify_started_cb(GObject *obj, GAsyncResult *res, gpointer user_data) {
	struct FingerprintState *state = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = fprint_dbus_device_call_verify_start_finish(FPRINT_DBUS_DEVICE(obj), res, &error);
	if (FPRINT_DBUS_DEVICE(obj) != state->device) {
		return; // the session was reset meanwhile
	}

	if (!ok) {
		report_error(state, "VerifyStart failed", error);
		reset_session(state, "error");
		return;
	}

	swaylock_log(LOG_DEBUG, "Verify started!");
	state->started = TRUE;
	state->failures = 0;
}

static void proxy_signal_cb(GDBusProxy	*proxy,
							const gchar *sender_name,
							const gchar *signal_name,
							GVariant	*parameters,
							gpointer	 user_data)
{
	struct FingerprintState *state = user_data;
	if (!state->started) {
		return;
	}

	if (!g_str_equal(signal_name, "VerifyStatus")) {
		return;
	}

	const gchar *result;
	gboolean done;
	g_variant_get(parameters, "(&sb)", &result, &done);
	verify_result(G_OBJECT (proxy), result, done, user_data);
}

static void start_verify(struct FingerprintState *state) {
	/* This one is funny. We connect to the signal immediately to avoid
	 * race conditions. However, we must ignore any authentication results
	 * that happen before our start call returns.
	 * This is because the verify call itself may internally try to verify
	 * against fprintd (possibly using a separate account).
	 *
	 * To do so, we *must* use the async version of the verify call, as the
	 * sync version would cause the signals to be queued and only processed
	 * after it returns.
	 */
	state->started = state->completed = state->match = FALSE;
	fprint_dbus_device_call_verify_start(state->device, "any", NULL,
										 verify_started_cb,
										 state);
}

static void claimed_cb(GObject *obj, GAsyncResult *res, gpointer user_data) {
	struct FingerprintState *state = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = fprint_dbus_device_call_claim_finish(FPRINT_DBUS_DEVICE(obj), res, &error);
	if (FPRINT_DBUS_DEVICE(obj) != state->device) {
		return; // the session was reset meanwhile
	}

	if (!ok) {
		// we need to wait while device can be claimed
		swaylock_log(LOG_DEBUG, "failed to claim the device: %s(%d)", error->message, error->code);
		if (state->paths[state->next_path] == NULL) {
			close_device(state);
			return;
		}
		g_signal_handlers_disconnect_by_func(state->device, proxy_signal_cb, state);
		g_clear_object(&state->device);
		claim_next_device(state);
		return;
	}

	swaylock_log(LOG_DEBUG, "FPrint device opened");
	start_verify(state);
}

static void prepare_for_sleep_cb(GDBusConnection *connection, const gchar *sender_name,
		const gchar *object_path, const gchar *interface_name, const gchar *signal_name,
		GVariant *parameters, gpointer user_data) {
	gboolean sleeping = TRUE;
	if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(b)"))) {
		g_variant_get(parameters, "(b)", &sleeping);
	}
	// Released before the sleep too, as fprintd keeps a sensor that leaves the
	// bus while claimed as a stale device. That signal can come too late or not
	// at all, so the session is reset again on resume.
	struct FingerprintState *state = user_data;
	state->sleeping = sleeping;
	reset_session(state, sleeping ? "sleep" : "resume");
}

static void fprintd_vanished_cb(GDBusConnection *connection, const gchar *name,
		gpointer user_data) {
	reset_session(user_data, "fprintd restarted");
}

void fingerprint_init(struct FingerprintState *fingerprint_state,
					  struct swaylock_state *swaylock_state) {
	memset(fingerprint_state, 0, sizeof(struct FingerprintState));
	fingerprint_state->sw_state = swaylock_state;
	g_autoptr(GError) error = NULL;
	fingerprint_state->connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
	if (fingerprint_state->connection == NULL) {
		report_error(fingerprint_state, "Failed to connect to system bus", error);
		return;
	}

	// The sensor can re-enumerate during sleep, which ends the verification silently
	g_dbus_connection_signal_subscribe(fingerprint_state->connection,
		"org.freedesktop.login1", "org.freedesktop.login1.Manager", "PrepareForSleep",
		"/org/freedesktop/login1", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
		prepare_for_sleep_cb, fingerprint_state, NULL);
	g_bus_watch_name_on_connection(fingerprint_state->connection, "net.reactivated.Fprint",
		G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, fprintd_vanished_cb, fingerprint_state, NULL);
}

int fingerprint_verify(struct FingerprintState *fingerprint_state) {
	/* VerifyStatus signals are processing, do not wait for completion. */
	g_main_context_iteration (NULL, FALSE);
	if (fingerprint_state->connection == NULL) {
		return false;
	}

	if (fingerprint_state->device == NULL) {
		if (fingerprint_state->sleeping || g_get_monotonic_time() < fingerprint_state->next_open) {
			return false;
		}
		if (fingerprint_state->manager == NULL) {
			create_manager(fingerprint_state);
		}
		if (fingerprint_state->manager != NULL) {
			open_device(fingerprint_state);
		}
		// Counted from the end, as the calls above can block until they time out
		fingerprint_state->next_open = g_get_monotonic_time() + RETRY_INTERVAL_US;
		return false;
	}

	if (!fingerprint_state->completed) {
		return false;
	}

	if (!fingerprint_state->match) {
		start_verify(fingerprint_state);
		return false;
	}

	return true;
}

void fingerprint_deinit(struct FingerprintState *fingerprint_state) {
	close_device(fingerprint_state);
}
