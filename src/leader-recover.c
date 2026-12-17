/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*-
 *
 * Leaving a session that has outlived the display manager that started it.
 *
 * With systemd, a GDM that dies takes its sessions with it. On the inits this
 * leader is for, a session survives, and a restarted GDM knows nothing about
 * it: when the session ends, nobody brings the login screen back and the user
 * is left looking at an empty virtual terminal.
 *
 * So the leader checks, on its way out, whether the GDM that started it is
 * still there. If not, it switches to the running greeter, or to GDM's
 * initial terminal, where GDM puts a greeter as soon as it becomes active,
 * and has logind end the login session.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>
#include <gio/gio.h>

#include "leader-recover.h"

#define LOGIND_NAME      "org.freedesktop.login1"
#define LOGIND_PATH      "/org/freedesktop/login1"
#define LOGIND_MANAGER   "org.freedesktop.login1.Manager"
#define LOGIND_SESSION   "org.freedesktop.login1.Session"
#define LOGIND_SEAT      "org.freedesktop.login1.Seat"
#define GDM_INITIAL_VT   1
#define CALL_TIMEOUT_MS  5000

static GVariant *
logind_call (GDBusConnection *bus,
             const char      *path,
             const char      *interface,
             const char      *method,
             GVariant        *parameters,
             const char      *reply_type)
{
        g_autoptr (GError) error = NULL;
        GVariant *reply;

        reply = g_dbus_connection_call_sync (bus, LOGIND_NAME, path, interface, method,
                                             parameters,
                                             reply_type ? G_VARIANT_TYPE (reply_type) : NULL,
                                             G_DBUS_CALL_FLAGS_NONE, CALL_TIMEOUT_MS,
                                             NULL, &error);
        if (reply == NULL)
                g_debug ("logind %s on %s failed: %s", method, path, error->message);

        return reply;
}

static GVariant *
session_property (GDBusConnection *bus,
                  const char      *path,
                  const char      *name)
{
        g_autoptr (GVariant) reply = NULL;
        GVariant *value = NULL;

        reply = logind_call (bus, path, "org.freedesktop.DBus.Properties", "Get",
                             g_variant_new ("(ss)", LOGIND_SESSION, name), "(v)");
        if (reply != NULL)
                g_variant_get (reply, "(v)", &value);

        return value;
}

static void
switch_to_greeter (GDBusConnection *bus,
                   const char      *seat_id,
                   const char      *seat_path)
{
        g_autoptr (GVariant) sessions = NULL;
        g_autoptr (GVariant) switched = NULL;
        g_autoptr (GVariantIter) iter = NULL;
        const char *session_seat, *path;

        sessions = logind_call (bus, LOGIND_PATH, LOGIND_MANAGER, "ListSessions",
                                NULL, "(a(susso))");
        if (sessions != NULL) {
                g_variant_get (sessions, "(a(susso))", &iter);
                while (g_variant_iter_loop (iter, "(&su&s&s&o)", NULL, NULL, NULL, &session_seat, &path)) {
                        g_autoptr (GVariant) class = NULL;

                        if (g_strcmp0 (session_seat, seat_id) != 0)
                                continue;
                        class = session_property (bus, path, "Class");
                        if (class == NULL ||
                            !g_variant_is_of_type (class, G_VARIANT_TYPE_STRING) ||
                            g_strcmp0 (g_variant_get_string (class, NULL), "greeter") != 0)
                                continue;

                        switched = logind_call (bus, path, LOGIND_SESSION, "Activate", NULL, NULL);
                        if (switched != NULL)
                                return;
                }
        }

        /* No greeter is running. GDM starts one when its initial terminal
         * becomes the active one. */
        switched = logind_call (bus, seat_path, LOGIND_SEAT, "SwitchTo",
                                g_variant_new ("(u)", (guint32) GDM_INITIAL_VT), NULL);
}

/* The process that started @pid, and that process's name. */
static gboolean
parent_of (guint32   pid,
           guint32  *parent,
           char    **parent_name)
{
        g_autofree char *stat_file = g_strdup_printf ("/proc/%u/stat", pid);
        g_autofree char *stat = NULL;
        g_autofree char *comm_file = NULL;
        const char *after_name;

        /* "pid (name) state ppid ..."; the name may itself contain ")" */
        if (!g_file_get_contents (stat_file, &stat, NULL, NULL) ||
            (after_name = strrchr (stat, ')')) == NULL ||
            sscanf (after_name + 1, " %*c %u", parent) != 1)
                return FALSE;

        comm_file = g_strdup_printf ("/proc/%u/comm", *parent);
        if (!g_file_get_contents (comm_file, parent_name, NULL, NULL))
                return FALSE;
        g_strstrip (*parent_name);

        return TRUE;
}

void
leader_recover_return_to_greeter (void)
{
        g_autoptr (GDBusConnection) bus = NULL;
        g_autoptr (GVariant) reply = NULL;
        g_autoptr (GVariant) leader = NULL;
        g_autoptr (GVariant) active = NULL;
        g_autoptr (GVariant) seat = NULL;
        g_autoptr (GVariant) ended = NULL;
        g_autofree char *own_path = NULL;
        g_autofree char *worker_parent_name = NULL;
        const char *own_id = g_getenv ("XDG_SESSION_ID");
        const char *seat_id, *seat_path;
        guint32 worker_parent;

        if (own_id == NULL || *own_id == '\0')
                return;

        bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
        if (bus == NULL)
                return;

        reply = logind_call (bus, LOGIND_PATH, LOGIND_MANAGER, "GetSession",
                             g_variant_new ("(s)", own_id), "(o)");
        if (reply == NULL)
                return;
        g_variant_get (reply, "(o)", &own_path);

        /* The session's leader, as far as logind is concerned, is the GDM
         * worker that opened it; GDM itself is that worker's parent. */
        leader = session_property (bus, own_path, "Leader");
        if (leader == NULL || !g_variant_is_of_type (leader, G_VARIANT_TYPE_UINT32))
                return;
        if (!parent_of (g_variant_get_uint32 (leader), &worker_parent, &worker_parent_name) ||
            g_strcmp0 (worker_parent_name, "gdm") == 0)
                return;

        g_message ("The display manager that started this session is gone; "
                   "returning to the login screen");

        /* Only take the screen away from ourselves. */
        active = session_property (bus, own_path, "Active");
        seat = session_property (bus, own_path, "Seat");
        if (active != NULL && g_variant_is_of_type (active, G_VARIANT_TYPE_BOOLEAN) &&
            g_variant_get_boolean (active) &&
            seat != NULL && g_variant_is_of_type (seat, G_VARIANT_TYPE ("(so)"))) {
                g_variant_get (seat, "(&s&o)", &seat_id, &seat_path);
                if (*seat_id != '\0')
                        switch_to_greeter (bus, seat_id, seat_path);
        }

        /* The worker that opened the session waits for a GDM that will never
         * answer, which would keep the login session open after us. Ending the
         * session makes logind stop the worker, and that closes it properly. */
        ended = logind_call (bus, own_path, LOGIND_SESSION, "Terminate", NULL, NULL);
}
