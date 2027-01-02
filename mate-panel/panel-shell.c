/*
 * panel-shell.c: panel shell interface implementation
 *
 * Copyright (C) 2001 Ximian, Inc.
 * Copyright (C) 2008 Red Hat, Inc.
 * Copyright (C) 2008 Novell, Inc.
 * Copyright (C) 2010 Carlos Garcia Campos <carlosgc@gnome.org>
 * Copyright (C) 2012-2021 MATE Developers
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
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 *
 * Authors:
 *      Jacob Berkman <jacob@ximian.com>
 *      Colin Walters <walters@verbum.org>
 *      Vincent Untz <vuntz@gnome.org>
 */

#include <config.h>
#include <glib/gi18n.h>

#include <libpanel-util/panel-cleanup.h>

#include "applet.h"
#include "drawer.h"
#include "launcher.h"
#include "menu.h"
#include "panel-addto.h"
#include "panel-globals.h"
#include "panel-lockdown.h"
#include "panel-menu-bar.h"
#include "panel-menu-button.h"
#include "panel-multimonitor.h"
#include "panel-profile.h"
#include "panel-properties-dialog.h"
#include "panel-session.h"
#include "panel-schemas.h"
#include "panel-toplevel.h"
#include "panel-widget.h"

#include "panel-shell.h"

#define PANEL_DBUS_SERVICE "org.mate.Panel"

#define PANEL_DBUS_SHELL_PATH "/org/mate/panel/Shell"
#define PANEL_DBUS_SHELL_IFACE "org.mate.Panel.Shell"

#define WINDOW_LIST_APPLET_SCHEMA "org.mate.panel.applet.window-list"
#define WINDOW_LIST_APPLET_PREFS_PATH "/org/mate/panel/objects/%s/prefs/"

static GDBusConnection *dbus_connection = NULL;

static gboolean
panel_shell_window_list_key_is_valid (const gchar *key)
{
	GSettingsSchemaSource *source;
	GSettingsSchema *schema;
	gboolean valid;

	source = g_settings_schema_source_get_default ();
	if (source == NULL)
		return FALSE;

	schema = g_settings_schema_source_lookup (source,
						  WINDOW_LIST_APPLET_SCHEMA,
						  TRUE);
	if (schema == NULL)
		return FALSE;

	valid = g_settings_schema_has_key (schema, key);
	g_settings_schema_unref (schema);

	return valid;
}
static guint shell_object_id = 0;

static const gchar panel_shell_introspection_xml[] =
	"<node>"
	"  <interface name='" PANEL_DBUS_SHELL_IFACE "'>"
	"    <method name='AddToPanel'>"
	"      <arg type='s' name='toplevel_id' direction='in'/>"
	"    </method>"
	"    <method name='GetObjects'>"
	"      <arg type='s' name='toplevel_id' direction='in'/>"
	"      <arg type='as' name='object_ids' direction='out'/>"
	"    </method>"
	"    <method name='MoveObject'>"
	"      <arg type='s' name='object_id' direction='in'/>"
	"      <arg type='i' name='direction' direction='in'/>"
	"      <arg type='b' name='moved' direction='out'/>"
	"    </method>"
	"    <method name='ShowProperties'>"
	"      <arg type='s' name='object_id' direction='in'/>"
	"      <arg type='b' name='shown' direction='out'/>"
	"    </method>"
	"    <method name='ShowMainMenu'/>"
	"    <method name='GetMonitors'>"
	"      <arg type='a(isss(iiii)b)' name='monitors' direction='out'/>"
	"    </method>"
	"    <method name='GetObjectProperty'>"
	"      <arg type='s' name='object_id' direction='in'/>"
	"      <arg type='s' name='key' direction='in'/>"
	"      <arg type='v' name='value' direction='out'/>"
	"    </method>"
	"    <method name='SetObjectProperty'>"
	"      <arg type='s' name='object_id' direction='in'/>"
	"      <arg type='s' name='key' direction='in'/>"
	"      <arg type='v' name='value' direction='in'/>"
	"    </method>"
	"    <signal name='MonitorsChanged'/>"
	"  </interface>"
	"</node>";

static gboolean
panel_shell_neighbor_locked (PanelWidget *panel_widget,
			     AppletInfo  *info,
			     int          direction)
{
	GList      *l;
	AppletData *ad;
	AppletData *neighbor;
	AppletInfo *neighbor_info;

	if (g_settings_get_boolean (info->settings, PANEL_OBJECT_LOCKED_KEY))
		return TRUE;

	for (l = panel_widget->applet_list; l; l = l->next) {
		ad = l->data;
		if (ad->applet == info->widget)
			break;
	}

	if (l == NULL)
		return FALSE;

	l = direction > 0 ? l->next : l->prev;
	if (l == NULL)
		return FALSE;

	neighbor = l->data;
	if (neighbor->pack_type != ad->pack_type)
		return FALSE;

	neighbor_info = g_object_get_data (G_OBJECT (neighbor->applet), "applet_info");

	return neighbor_info != NULL &&
	       g_settings_get_boolean (neighbor_info->settings, PANEL_OBJECT_LOCKED_KEY);
}

static gboolean
panel_shell_refuse_if_locked_down (GDBusMethodInvocation *invocation)
{
	if (!panel_lockdown_get_locked_down ())
		return FALSE;

	g_dbus_method_invocation_return_error_literal (invocation,
						       G_DBUS_ERROR,
						       G_DBUS_ERROR_ACCESS_DENIED,
						       "The panel is locked down");
	return TRUE;
}

static GSettings *
panel_shell_get_window_list_settings (const gchar           *object_id,
				      GDBusMethodInvocation *invocation)
{
	AppletInfo *info;
	GSettings *settings;
	gchar *iid, *path;
	gboolean supported;

	info = mate_panel_applet_get_by_id (object_id);
	if (info == NULL) {
		g_dbus_method_invocation_return_error (invocation,
						       G_DBUS_ERROR,
						       G_DBUS_ERROR_INVALID_ARGS,
						       "Unknown object '%s'",
						       object_id);
		return NULL;
	}

	if (info->type != PANEL_OBJECT_APPLET) {
		g_dbus_method_invocation_return_error (invocation,
						       G_DBUS_ERROR,
						       G_DBUS_ERROR_INVALID_ARGS,
						       "Object '%s' is not an applet",
						       object_id);
		return NULL;
	}

	iid = g_settings_get_string (info->settings, PANEL_OBJECT_APPLET_IID_KEY);
	supported = iid != NULL &&
		    (g_str_has_suffix (iid, "WindowListApplet") ||
		     g_str_has_suffix (iid, "TasklistApplet"));
	g_free (iid);

	if (!supported) {
		g_dbus_method_invocation_return_error (invocation,
						       G_DBUS_ERROR,
						       G_DBUS_ERROR_INVALID_ARGS,
						       "Object '%s' has no window list properties",
						       object_id);
		return NULL;
	}

	path = g_strdup_printf (WINDOW_LIST_APPLET_PREFS_PATH, object_id);
	settings = g_settings_new_with_path (WINDOW_LIST_APPLET_SCHEMA, path);
	g_free (path);

	return settings;
}

static void
panel_shell_show_main_menu (void)
{
	AppletInfo  *info;
	PanelWidget *panel_widget;
	GtkWidget   *menu;

	info = mate_panel_applet_get_by_type (PANEL_OBJECT_MENU_BAR, NULL);
	if (info != NULL) {
		panel_menu_bar_popup_menu (PANEL_MENU_BAR (info->widget),
					   GDK_CURRENT_TIME);
		return;
	}

	info = mate_panel_applet_get_by_type (PANEL_OBJECT_MENU, NULL);
	if (info != NULL &&
	    !panel_menu_button_get_use_menu_path (PANEL_MENU_BUTTON (info->widget))) {
		panel_menu_button_popup_menu (PANEL_MENU_BUTTON (info->widget),
					      1, GDK_CURRENT_TIME);
		return;
	}

	if (panels == NULL)
		return;

	panel_widget = panels->data;
	menu = get_main_menu (panel_widget);
	if (gtk_widget_get_visible (menu))
		return;

	gtk_menu_popup_at_widget (GTK_MENU (menu), GTK_WIDGET (panel_widget),
				  GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST,
				  NULL);
}

static void
panel_shell_method_call (GDBusConnection       *connection,
			 const gchar           *sender,
			 const gchar           *object_path,
			 const gchar           *interface_name,
			 const gchar           *method_name,
			 GVariant              *parameters,
			 GDBusMethodInvocation *invocation,
			 gpointer               user_data)
{
	if (g_strcmp0 (method_name, "AddToPanel") == 0) {
		const gchar   *toplevel_id;
		PanelToplevel *toplevel;

		if (panel_shell_refuse_if_locked_down (invocation))
			return;

		g_variant_get (parameters, "(&s)", &toplevel_id);
		toplevel = panel_profile_get_toplevel_by_id (toplevel_id);

		if (toplevel == NULL) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Unknown panel '%s'",
							       toplevel_id);
			return;
		}

		panel_addto_present (NULL, panel_toplevel_get_panel_widget (toplevel));
		g_dbus_method_invocation_return_value (invocation, NULL);
	} else if (g_strcmp0 (method_name, "GetObjects") == 0) {
		const gchar     *toplevel_id;
		PanelToplevel   *toplevel;
		PanelWidget     *panel_widget;
		GVariantBuilder  builder;
		GList           *l;

		g_variant_get (parameters, "(&s)", &toplevel_id);
		toplevel = panel_profile_get_toplevel_by_id (toplevel_id);

		if (toplevel == NULL) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Unknown panel '%s'",
							       toplevel_id);
			return;
		}

		panel_widget = panel_toplevel_get_panel_widget (toplevel);
		g_variant_builder_init (&builder, G_VARIANT_TYPE ("as"));
		for (l = panel_widget->applet_list; l; l = l->next) {
			AppletData *ad = l->data;
			AppletInfo *info = g_object_get_data (G_OBJECT (ad->applet), "applet_info");
			const char *id = info ? mate_panel_applet_get_id (info) : NULL;

			if (id != NULL)
				g_variant_builder_add (&builder, "s", id);
		}

		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new ("(as)", &builder));
	} else if (g_strcmp0 (method_name, "MoveObject") == 0) {
		const gchar *object_id;
		gint32       direction;
		AppletInfo  *info;
		PanelWidget *panel_widget;
		gboolean     moved = FALSE;

		if (panel_shell_refuse_if_locked_down (invocation))
			return;

		g_variant_get (parameters, "(&si)", &object_id, &direction);
		info = mate_panel_applet_get_by_id (object_id);

		if (info == NULL) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Unknown object '%s'",
							       object_id);
			return;
		}

		panel_widget = PANEL_WIDGET (gtk_widget_get_parent (info->widget));
		if (panel_widget != NULL && mate_panel_applet_can_freely_move (info) &&
		    !panel_shell_neighbor_locked (panel_widget, info, direction))
			moved = panel_widget_move_applet (panel_widget, info->widget, direction);

		if (moved)
			mate_panel_applet_save_queued_positions ();

		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new ("(b)", moved));
	} else if (g_strcmp0 (method_name, "ShowProperties") == 0) {
		const gchar *object_id;
		AppletInfo  *info;
		gboolean     shown = FALSE;

		if (panel_shell_refuse_if_locked_down (invocation))
			return;

		g_variant_get (parameters, "(&s)", &object_id);
		info = mate_panel_applet_get_by_id (object_id);

		if (info != NULL && info->type == PANEL_OBJECT_LAUNCHER) {
			launcher_properties (info->data);
			shown = TRUE;
		} else if (info != NULL && info->type == PANEL_OBJECT_DRAWER) {
			panel_properties_dialog_present (((Drawer *) info->data)->toplevel);
			shown = TRUE;
		}

		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new ("(b)", shown));
	} else if (g_strcmp0 (method_name, "ShowMainMenu") == 0) {
		panel_shell_show_main_menu ();
		g_dbus_method_invocation_return_value (invocation, NULL);
	} else if (g_strcmp0 (method_name, "GetMonitors") == 0) {
		GVariantBuilder builder;
		int             primary = panel_multimonitor_get_primary ();
		int             n = panel_multimonitor_monitors ();
		int             i;

		g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(isss(iiii)b)"));
		for (i = 0; i < n; i++) {
			char *id = panel_multimonitor_get_monitor_id (i);
			char *connector = panel_multimonitor_get_connector (i);
			char *name = panel_multimonitor_get_display_name (i);

			g_variant_builder_add (&builder, "(isss(iiii)b)", i,
					       id ? id : "",
					       connector ? connector : "",
					       name ? name : "",
					       panel_multimonitor_x (i),
					       panel_multimonitor_y (i),
					       panel_multimonitor_width (i),
					       panel_multimonitor_height (i),
					       primary >= 0 ? i == primary : i == 0);
			g_free (id);
			g_free (connector);
			g_free (name);
		}

		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new ("(a(isss(iiii)b))", &builder));
	} else if (g_strcmp0 (method_name, "GetObjectProperty") == 0) {
		const gchar     *object_id;
		const gchar     *key;
		GSettings       *settings;
		GVariant        *value;

		g_variant_get (parameters, "(&s&s)", &object_id, &key);
		settings = panel_shell_get_window_list_settings (object_id, invocation);
		if (settings == NULL)
			return;

		if (!panel_shell_window_list_key_is_valid (key)) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Unknown property '%s'",
							       key);
			g_object_unref (settings);
			return;
		}

		value = g_settings_get_value (settings, key);
		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new ("(v)", value));
		g_variant_unref (value);
		g_object_unref (settings);
	} else if (g_strcmp0 (method_name, "SetObjectProperty") == 0) {
		const gchar     *object_id;
		const gchar     *key;
		GSettings       *settings;
		GVariant        *value;
		GVariant        *expected;

		g_variant_get (parameters, "(&s&sv)", &object_id, &key, &value);

		if (panel_shell_refuse_if_locked_down (invocation)) {
			g_variant_unref (value);
			return;
		}

		settings = panel_shell_get_window_list_settings (object_id, invocation);
		if (settings == NULL) {
			g_variant_unref (value);
			return;
		}

		if (!panel_shell_window_list_key_is_valid (key)) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Unknown property '%s'",
							       key);
			g_variant_unref (value);
			g_object_unref (settings);
			return;
		}

		if (!g_settings_is_writable (settings, key)) {
			g_dbus_method_invocation_return_error_literal (invocation,
								       G_DBUS_ERROR,
								       G_DBUS_ERROR_ACCESS_DENIED,
								       "The property cannot be changed");
			g_variant_unref (value);
			g_object_unref (settings);
			return;
		}

		expected = g_settings_get_value (settings, key);
		if (!g_variant_is_of_type (value, g_variant_get_type (expected))) {
			g_dbus_method_invocation_return_error (invocation,
							       G_DBUS_ERROR,
							       G_DBUS_ERROR_INVALID_ARGS,
							       "Property '%s' has unexpected type",
							       key);
			g_variant_unref (expected);
			g_variant_unref (value);
			g_object_unref (settings);
			return;
		}
		g_variant_unref (expected);

		g_settings_set_value (settings, key, value);
		g_variant_unref (value);
		g_object_unref (settings);
		g_dbus_method_invocation_return_value (invocation, NULL);
	}
}

void
panel_shell_monitors_changed (void)
{
	if (dbus_connection == NULL || shell_object_id == 0)
		return;

	g_dbus_connection_emit_signal (dbus_connection, NULL,
				       PANEL_DBUS_SHELL_PATH, PANEL_DBUS_SHELL_IFACE,
				       "MonitorsChanged", NULL, NULL);
}

static const GDBusInterfaceVTable panel_shell_vtable = {
	panel_shell_method_call,
	NULL,
	NULL,
	{ 0 }
};

static void
panel_shell_export_object (void)
{
	GDBusNodeInfo *node;
	GError        *error = NULL;

	node = g_dbus_node_info_new_for_xml (panel_shell_introspection_xml, NULL);
	if (node == NULL)
		return;

	shell_object_id = g_dbus_connection_register_object (dbus_connection,
							     PANEL_DBUS_SHELL_PATH,
							     node->interfaces[0],
							     &panel_shell_vtable,
							     NULL, NULL, &error);
	if (shell_object_id == 0) {
		g_warning ("Cannot export the panel shell object: %s", error->message);
		g_error_free (error);
	}

	g_dbus_node_info_unref (node);
}

static void
panel_shell_on_name_lost (GDBusConnection *connection,
			  const gchar     *sender_name,
			  const gchar     *object_path,
			  const gchar     *interface_name,
			  const gchar     *signal_name,
			  GVariant        *parameters,
			  gpointer         user_data)
{
	/* We lost our DBus name, and there is something replacing us.
	 * Tell the SM not to restart us automatically, then exit. */
	g_printerr ("Panel leaving: a new panel shell is starting.\n");

	panel_session_do_not_restart ();
	panel_shell_quit ();
}

static void
panel_shell_cleanup (gpointer data)
{
	if (dbus_connection != NULL) {
		if (shell_object_id != 0) {
			g_dbus_connection_unregister_object (dbus_connection, shell_object_id);
			shell_object_id = 0;
		}
		g_object_unref (dbus_connection);
		dbus_connection = NULL;
	}
}

gboolean
panel_shell_register (gboolean replace)
{
	GBusNameOwnerFlags flags;
	guint32            request_name_reply;
	GVariant          *result;
	gboolean           retval = FALSE;
	GError            *error = NULL;

	if (dbus_connection != NULL)
		return TRUE;

	panel_cleanup_register (PANEL_CLEAN_FUNC (panel_shell_cleanup), NULL);

	/* There isn't a sync version of g_bus_own_name, so we have to requeste
	 * the name manually here. There's no ui yet so it's safe to use this
	 * sync api */
	dbus_connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
	if (dbus_connection == NULL) {
		g_warning ("Cannot register the panel shell: %s", error->message);
		goto register_out;
	}

	flags = G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT;
	if (replace)
		flags |= G_BUS_NAME_OWNER_FLAGS_REPLACE;

	result = g_dbus_connection_call_sync (dbus_connection,
					      "org.freedesktop.DBus",
					      "/org/freedesktop/DBus",
					      "org.freedesktop.DBus",
					      "RequestName",
					      g_variant_new ("(su)",
							     PANEL_DBUS_SERVICE,
							     flags),
					      G_VARIANT_TYPE ("(u)"),
					      G_DBUS_CALL_FLAGS_NONE,
					      -1, NULL, &error);
	if (!result) {
		g_warning ("Cannot register the panel shell: %s",
			   error->message);
		g_error_free (error);

		goto register_out;
	}

	g_variant_get (result, "(u)", &request_name_reply);
	g_variant_unref (result);

	switch (request_name_reply) {
	case 1: /* DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER */
	case 4: /* DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER */
		retval = TRUE;
		panel_shell_export_object ();
		g_dbus_connection_signal_subscribe (dbus_connection,
						    "org.freedesktop.DBus",
						    "org.freedesktop.DBus",
						    "NameLost",
						    "/org/freedesktop/DBus",
						    PANEL_DBUS_SERVICE,
						    G_DBUS_SIGNAL_FLAGS_NONE,
						    (GDBusSignalCallback)panel_shell_on_name_lost,
						    NULL, NULL);
		break;
	case 2: /* DBUS_REQUEST_NAME_REPLY_IN_QUEUE */
	case 3: /* DBUS_REQUEST_NAME_REPLY_EXISTS */
		g_printerr ("Cannot register the panel shell: there is "
			    "already one running.\n");
		break;
	default:
		g_warning ("Cannot register the panel shell: unhandled "
			   "reply %u from RequestName", request_name_reply);
	}

register_out:

	if (!retval) {
		panel_session_do_not_restart ();
		panel_shell_cleanup (NULL);
	}

	return retval;
}

void
panel_shell_quit (void)
{
	GSList *toplevels_to_destroy, *l;

        toplevels_to_destroy = g_slist_copy (panel_toplevel_list_toplevels ());
        for (l = toplevels_to_destroy; l; l = l->next)
		gtk_widget_destroy (l->data);
        g_slist_free (toplevels_to_destroy);

	gtk_main_quit ();
}
