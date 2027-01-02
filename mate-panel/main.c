/* Mate panel: Initialization routines
 * (C) 1997,1998,1999,2000 the Free Software Foundation
 * (C) 2000 Eazel, Inc.
 * Copyright (C) 2012-2021 MATE Developers
 *
 * Authors: Federico Mena
 *          Miguel de Icaza
 *          George Lebl
 */

#include <config.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>

#include <glib/gi18n.h>

#include <libegg/eggdesktopfile.h>
#include <libegg/eggsmclient.h>

#include <libpanel-util/panel-cleanup.h>
#include <libpanel-util/panel-glib.h>

#include "panel-profile.h"
#include "panel-config-global.h"
#include "panel-shell.h"
#include "panel-multimonitor.h"
#include "panel-session.h"
#include "panel-schemas.h"
#include "panel-stock-icons.h"
#include "panel-lockdown.h"
#include "panel-icon-names.h"
#include "panel-reset.h"
#include "panel-run-dialog.h"

#ifdef HAVE_X11
#include "panel-action-protocol.h"
#include "xstuff.h"
#endif

#ifdef HAVE_WAYLAND
#include "wayland-backend.h"
#endif

/* globals */
GSList *panels = NULL;
GSList *panel_list = NULL;

static char*    layout;
static gboolean replace = FALSE;
static gboolean reset = FALSE;
static gboolean run_dialog = FALSE;
static gboolean execute = FALSE;
static char   **execute_argv = NULL;

static const GOptionEntry options[] = {
  { "replace", 0, 0, G_OPTION_ARG_NONE, &replace, N_("Replace a currently running panel"), NULL },
  /* this feature was request in #mate irc channel */
  { "reset", 0, 0, G_OPTION_ARG_NONE, &reset, N_("Reset the panel configuration to default"), NULL },
  /* open run dialog */
  { "run-dialog", 0, 0, G_OPTION_ARG_NONE, &run_dialog, N_("Execute the run dialog"), NULL },
  { "execute", 'x', 0, G_OPTION_ARG_NONE, &execute, N_("Execute the remainder of the command line"), NULL },
  /* default panels layout */
  { "layout", 0, 0, G_OPTION_ARG_STRING, &layout, N_("Set the default panel layout"), NULL },
  { NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

static void
parsing_error_cb (GtkCssProvider *provider,
                  GtkCssSection  *section,
                  GError         *error,
                  gpointer        user_data)
{
    g_warning ("Can't parse mate-panel's CSS custom description: %s\n", error->message);
}

int
main (int argc, char **argv)
{
	char           *desktopfile;
	GOptionContext *context;
	GError         *error;
	GdkDisplay     *display;
	GdkScreen      *screen;
	GtkCssProvider *css;
	GtkStyleProvider *provider;
	const gchar    *resource;
	guint          priority;
	int             i, j;
	int             status = 0;

	for (i = 1; i < argc; i++) {
		if (strcmp (argv[i], "-x") == 0 || strcmp (argv[i], "--execute") == 0) {
			execute = TRUE;
			if (i + 1 < argc) {
				execute_argv = g_new0 (char *, argc - i);
				for (j = i + 1; j < argc; j++)
					execute_argv[j - i - 1] = g_strdup (argv[j]);
			}
			argc = i + 1;
			break;
		}
	}

	bindtextdomain (GETTEXT_PACKAGE, MATELOCALEDIR);
	bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
	textdomain (GETTEXT_PACKAGE);

	/* We will register explicitly when we're ready -- see panel-session.c */
	egg_sm_client_set_mode (EGG_SM_CLIENT_MODE_DISABLED);

	g_set_prgname ("mate-panel");

	desktopfile = panel_g_lookup_in_applications_dirs ("mate-panel.desktop");
	if (desktopfile) {
		egg_set_desktop_file (desktopfile);
		g_free (desktopfile);
	}

	context = g_option_context_new ("");
	g_option_context_add_group (context,
				    egg_sm_client_get_option_group ());
	g_option_context_add_group (context, gtk_get_option_group (TRUE));
	g_option_context_add_main_entries (context, options, GETTEXT_PACKAGE);

	#if defined(HAVE_X11) && defined(HAVE_WAYLAND)
		gdk_set_allowed_backends ("wayland,x11");
	#elif defined(HAVE_WAYLAND)
		gdk_set_allowed_backends ("wayland");
	#else
		gdk_set_allowed_backends ("x11");
	#endif

	gtk_init (&argc, &argv);

	error = NULL;
	if (!g_option_context_parse (context, &argc, &argv, &error)) {
		g_printerr ("%s\n", error->message);
		g_error_free (error);
		g_option_context_free (context);

		return 1;
	}

	g_option_context_free (context);

	if (execute) {
		if (execute_argv == NULL) {
			g_printerr (_("Option \"%s\" requires specifying the command to run on the rest of the command line\n"),
			            "--execute/-x");
			g_strfreev (execute_argv);
			return 1;
		}
		if (!run_dialog) {
			g_printerr (_("Option \"%s\" requires \"--run-dialog\"\n"), "--execute/-x");
			g_strfreev (execute_argv);
			return 1;
		}
	}

	/* set the default layout */
	if (layout != NULL && layout[0] != 0)
	{
		GSettings *settings;
		settings = g_settings_new (PANEL_SCHEMA);
		g_settings_set_string (settings, PANEL_DEFAULT_LAYOUT, layout);
		g_object_unref (settings);
		g_message ("Panel layout set to '%s'", layout);
		/* exit, except if reset argument is given */
		if (!reset)
			return 0;
	}

	/* reset the configuration and exit. */
	if (reset == TRUE)
	{
		panel_reset();
		return 0;
	}

	/* open the run dialog and exit */
	if (run_dialog == TRUE)
	{
		panel_init_stock_icons_and_items ();
		panel_multimonitor_init ();
		panel_global_config_load ();
		panel_lockdown_init ();
		panel_profile_settings_load ();
		if (execute)
			status = panel_run_dialog_execute_command (gdk_screen_get_default (),
			                                          execute_argv) ? 0 : 1;
		else {
			panel_run_dialog_present (gdk_screen_get_default (),
			                          gtk_get_current_event_time ());
			panel_run_dialog_quit_on_destroy ();
			gtk_main ();
		}
		panel_lockdown_finalize ();
		panel_cleanup_do ();
		g_strfreev (execute_argv);
		return status;
	}

	if (!egg_get_desktop_file ()) {
		g_set_application_name (_("Panel"));
		gtk_window_set_default_icon_name (PANEL_ICON_PANEL);
	}

	if (!panel_shell_register (replace)) {
		panel_cleanup_do ();
		return -1;
	}

	display = gdk_display_get_default ();

#ifdef HAVE_X11
	if (GDK_IS_X11_DISPLAY (display))
		panel_action_protocol_init ();
#endif

	panel_multimonitor_init ();
	panel_init_stock_icons_and_items ();

	panel_global_config_load ();
	panel_lockdown_init ();
	panel_profile_load ();

	/*add forbidden lists to ALL panels*/
	g_slist_foreach (panels,
	                 (GFunc)panel_widget_add_forbidden,
	                 NULL);

#ifdef HAVE_X11
	if (GDK_IS_X11_DISPLAY (display)) {
		xstuff_init ();
	}
#endif

	/* Flush to make sure our struts are seen by everyone starting
	 * immediate after (eg, the caja desktop). */
	gdk_display_flush (display);

	/* Do this at the end, to be sure that we're really ready when
	 * connecting to the session manager */
	panel_session_init ();

	/*Load a css file from a GResource so the drag handle image can be loaded*/
	screen = gdk_screen_get_default ();
	css = gtk_css_provider_new ();
	provider = GTK_STYLE_PROVIDER (css);
	resource = "/org/mate/panel/theme/mate-panel.css";
	priority = GTK_STYLE_PROVIDER_PRIORITY_FALLBACK;

	g_signal_connect (provider, "parsing-error", G_CALLBACK (parsing_error_cb), NULL);

	gtk_css_provider_load_from_resource (css, resource);
	gtk_style_context_add_provider_for_screen (screen, provider, priority);

	g_object_unref (provider);

	gtk_main ();

	panel_lockdown_finalize ();

	panel_cleanup_do ();

	return 0;
}
