/* System tray main() */

/*
 * Copyright (C) 2002 Red Hat, Inc.
 * Copyright (C) 2003-2006 Vincent Untz
 * Copyright (C) 2011 Perberos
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
 */

#include <config.h>

#include <string.h>

#include <mate-panel-applet.h>
#include <mate-panel-applet-gsettings.h>

#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <gio/gio.h>

#include "main.h"
#include "na-grid.h"
#include "status-notifier/sn-item.h"
#include "status-notifier/sn-item-v0.h"
#ifdef HAVE_X11
#include "system-tray/na-tray-child.h"
#endif

#ifdef PROVIDE_WATCHER_SERVICE
# include "libstatus-notifier-watcher/gf-status-notifier-watcher.h"
#endif

#define NOTIFICATION_AREA_ICON "mate-panel-notification-area"

typedef struct
{
  GtkWidget *preferences_dialog;
  GtkWidget *min_icon_size_spin;
  GtkWidget *autohide_spin;
  GtkWidget *icons_grid;
} NAPreferencesDialog;

struct _NaTrayAppletPrivate
{
  GtkWidget               *grid;

  NAPreferencesDialog     *dialog;
  GtkBuilder              *builder;

  GSettings               *settings;
  gint                     min_icon_size;
  guint                    overflow_autohide_ms;

#ifdef PROVIDE_WATCHER_SERVICE
  GfStatusNotifierWatcher *sn_watcher;
#endif
};

G_DEFINE_TYPE_WITH_PRIVATE (NaTrayApplet, na_tray_applet, PANEL_TYPE_APPLET)

static void rebuild_icons_list                     (NaTrayApplet *applet);
static void na_preferences_dialog_icon_state_changed (GtkComboBox  *combo,
                                                      gpointer      applet);

static void (*parent_class_realize) (GtkWidget *widget);
static void (*parent_class_style_updated) (GtkWidget *widget);
static void (*parent_class_change_background)(MatePanelApplet* panel_applet, MatePanelAppletBackgroundType type, GdkRGBA* color, cairo_pattern_t* pattern);
static void (*parent_class_change_orient)(MatePanelApplet       *panel_applet, MatePanelAppletOrient  orient);

#ifdef PROVIDE_WATCHER_SERVICE
/* Quite dirty way of providing the org.kde.StatusNotifierWatcher service
 * ourselves, in case the session doesn't already */

static GfStatusNotifierWatcher *sn_watcher_service = NULL;

static GfStatusNotifierWatcher *
sn_watcher_service_ref (void)
{
  GSettings *settings;
  settings = g_settings_new ("org.mate.panel");

  if (g_settings_get_boolean (settings, "enable-sni-support") == TRUE)
    {
      if (sn_watcher_service != NULL)
        g_object_ref (sn_watcher_service);
      else
        {
          sn_watcher_service = gf_status_notifier_watcher_new ();
          g_object_add_weak_pointer ((GObject *) sn_watcher_service,
                                     (gpointer *) &sn_watcher_service);
        }
    }

  g_object_unref (settings);
  return sn_watcher_service;
}
#endif

static GtkOrientation
get_gtk_orientation_from_applet_orient (MatePanelAppletOrient orient)
{
  switch (orient)
    {
    case MATE_PANEL_APPLET_ORIENT_LEFT:
    case MATE_PANEL_APPLET_ORIENT_RIGHT:
      return GTK_ORIENTATION_VERTICAL;
    case MATE_PANEL_APPLET_ORIENT_UP:
    case MATE_PANEL_APPLET_ORIENT_DOWN:
    default:
      return GTK_ORIENTATION_HORIZONTAL;
    }

  g_assert_not_reached ();

  return GTK_ORIENTATION_HORIZONTAL;
}

/* Which way the overflow drawer opens.
 *
 * The applet's orient already names it: the panel maps its own edge through
 * get_mate_panel_applet_orient() (PANEL_ORIENTATION_BOTTOM -> ORIENT_UP), and
 * libmate-panel-applet anchors its own popup menu the same way (ORIENT_UP
 * hangs the menu above the widget). So the value is the direction the drawer
 * grows in, on both backends - unlike any guess from the screen geometry,
 * which cannot work on Wayland where the panel surface origin answers
 * surface-relative. */
static NaOpenDirection
get_open_direction_from_applet_orient (MatePanelAppletOrient orient)
{
  switch (orient)
    {
    case MATE_PANEL_APPLET_ORIENT_UP:    return NA_OPEN_UP;
    case MATE_PANEL_APPLET_ORIENT_DOWN:  return NA_OPEN_DOWN;
    case MATE_PANEL_APPLET_ORIENT_LEFT:  return NA_OPEN_LEFT;
    case MATE_PANEL_APPLET_ORIENT_RIGHT: return NA_OPEN_RIGHT;
    }

  g_assert_not_reached ();

  return NA_OPEN_UP;
}

static void
gsettings_changed_min_icon_size (GSettings    *settings,
                                 gchar        *key,
                                 NaTrayApplet *applet)
{
  applet->priv->min_icon_size = g_settings_get_int (settings, key);

  if (applet->priv->dialog)
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (applet->priv->dialog->min_icon_size_spin),
                               applet->priv->min_icon_size);

  na_grid_set_min_icon_size (NA_GRID (applet->priv->grid), applet->priv->min_icon_size);
}

static void
gsettings_changed_overflow_autohide (GSettings    *settings,
                                     gchar        *key,
                                     NaTrayApplet *applet)
{
  applet->priv->overflow_autohide_ms = g_settings_get_int (settings, key);

  if (applet->priv->dialog != NULL && applet->priv->dialog->autohide_spin != NULL)
    gtk_spin_button_set_value (GTK_SPIN_BUTTON (applet->priv->dialog->autohide_spin),
                               applet->priv->overflow_autohide_ms);

  na_grid_set_overflow_autohide_ms (NA_GRID (applet->priv->grid),
                                    applet->priv->overflow_autohide_ms);
}

static void
gsettings_changed_icon_lists (GSettings    *settings,
                              gchar        *key,
                              NaTrayApplet *applet)
{
  g_auto(GStrv) ids = g_settings_get_strv (settings, key);

  if (g_strcmp0 (key, KEY_HIDDEN_ICONS) == 0)
    na_grid_set_hidden_icons (NA_GRID (applet->priv->grid), (const gchar *const *) ids);
  else
    na_grid_set_overflow_icons (NA_GRID (applet->priv->grid), (const gchar *const *) ids);
}

static void
setup_gsettings (NaTrayApplet *applet)
{
  applet->priv->settings = mate_panel_applet_settings_new (MATE_PANEL_APPLET (applet), NA_TRAY_SCHEMA);
  g_signal_connect_object (G_OBJECT(applet->priv->settings), "changed::" KEY_MIN_ICON_SIZE, G_CALLBACK (gsettings_changed_min_icon_size), applet, 0);
  g_signal_connect_object (G_OBJECT(applet->priv->settings), "changed::" KEY_HIDDEN_ICONS, G_CALLBACK (gsettings_changed_icon_lists), applet, 0);
  g_signal_connect_object (G_OBJECT(applet->priv->settings), "changed::" KEY_OVERFLOW_ICONS, G_CALLBACK (gsettings_changed_icon_lists), applet, 0);
  g_signal_connect_object (G_OBJECT(applet->priv->settings), "changed::" KEY_OVERFLOW_AUTOHIDE_MS, G_CALLBACK (gsettings_changed_overflow_autohide), applet, 0);
}

/* Push the current values of the overflow keys into the grid.  The "changed"
 * signals only fire on a change, so the initial state has to be applied by
 * hand, exactly like min-icon-size is in na_tray_applet_realize(). */
static void
apply_overflow_settings (NaTrayApplet *applet)
{
  g_auto(GStrv) hidden;
  g_auto(GStrv) overflow;

  hidden = g_settings_get_strv (applet->priv->settings, KEY_HIDDEN_ICONS);
  na_grid_set_hidden_icons (NA_GRID (applet->priv->grid),
                            (const gchar *const *) hidden);

  overflow = g_settings_get_strv (applet->priv->settings, KEY_OVERFLOW_ICONS);
  na_grid_set_overflow_icons (NA_GRID (applet->priv->grid),
                              (const gchar *const *) overflow);

  applet->priv->overflow_autohide_ms =
    g_settings_get_int (applet->priv->settings, KEY_OVERFLOW_AUTOHIDE_MS);
  na_grid_set_overflow_autohide_ms (NA_GRID (applet->priv->grid),
                                    applet->priv->overflow_autohide_ms);
}

static void
na_preferences_dialog_min_icon_size_changed (NaTrayApplet  *applet,
                                             GtkSpinButton *spin_button)
{
  applet->priv->min_icon_size = gtk_spin_button_get_value_as_int (spin_button);
  g_settings_set_int (applet->priv->settings, KEY_MIN_ICON_SIZE, applet->priv->min_icon_size);
}

static void
na_preferences_dialog_autohide_changed (NaTrayApplet  *applet,
                                        GtkSpinButton *spin_button)
{
  applet->priv->overflow_autohide_ms =
    (guint) gtk_spin_button_get_value_as_int (spin_button);
  g_settings_set_int (applet->priv->settings, KEY_OVERFLOW_AUTOHIDE_MS,
                      applet->priv->overflow_autohide_ms);
}

/* The id lists are the storage; a combo change rewrites whichever list the
 * icon belongs to.  States are: 0 = always visible, 1 = overflow, 2 = hidden.
 *
 * Connected with g_signal_connect(), NOT g_signal_connect_swapped(): the
 * "changed" signal carries no arguments, so a swapped connection would invoke
 * this two-parameter handler with the combo coming from an uninitialized
 * register.  That is undefined behaviour, and it segfaulted in
 * g_type_check_instance() on a live session (dmesg 2026-10-19 23:25:41). */
static void
na_preferences_dialog_icon_state_changed (GtkComboBox  *combo,
                                          gpointer      user_data)
{
  NaTrayApplet *applet = user_data;
  const gchar *id = g_object_get_data (G_OBJECT (combo), "na-icon-id");
  gint state = gtk_combo_box_get_active (combo);
  g_auto(GStrv) hidden = NULL;
  g_auto(GStrv) overflow = NULL;
  g_autoptr(GPtrArray) new_hidden = NULL;
  g_autoptr(GPtrArray) new_overflow = NULL;

  if (id == NULL)
    return;

  hidden = g_settings_get_strv (applet->priv->settings, KEY_HIDDEN_ICONS);
  overflow = g_settings_get_strv (applet->priv->settings, KEY_OVERFLOW_ICONS);

  new_hidden = g_ptr_array_new_with_free_func (g_free);
  new_overflow = g_ptr_array_new_with_free_func (g_free);

  for (guint i = 0; hidden[i] != NULL; i++)
    if (g_strcmp0 (hidden[i], id) != 0)
      g_ptr_array_add (new_hidden, g_strdup (hidden[i]));

  for (guint i = 0; overflow[i] != NULL; i++)
    if (g_strcmp0 (overflow[i], id) != 0)
      g_ptr_array_add (new_overflow, g_strdup (overflow[i]));

  if (state == 1)
    g_ptr_array_add (new_overflow, g_strdup (id));
  else if (state == 2)
    g_ptr_array_add (new_hidden, g_strdup (id));

  g_ptr_array_add (new_hidden, NULL);
  g_ptr_array_add (new_overflow, NULL);

  /* One write per key, and the grid reacts via the "changed" signal. */
  g_settings_set_strv (applet->priv->settings, KEY_HIDDEN_ICONS,
                       (const gchar *const *) new_hidden->pdata);
  g_settings_set_strv (applet->priv->settings, KEY_OVERFLOW_ICONS,
                       (const gchar *const *) new_overflow->pdata);
}

/* An identifier such as "StatusNotifierItem-1234-1" says nothing about which
 * icon it is, so each row also shows the item's own artwork.  An SNI item is our
 * own widget tree, so its GtkImage is reachable; an XEmbed client paints itself
 * into a foreign X window and keeps no pixmap on our side, hence the fallback. */
static GtkWidget *
find_item_image (GtkWidget *widget)
{
  GList     *children, *l;
  GtkWidget *found = NULL;

  if (GTK_IS_IMAGE (widget))
    return widget;

  if (!GTK_IS_CONTAINER (widget))
    return NULL;

  children = gtk_container_get_children (GTK_CONTAINER (widget));
  for (l = children; l != NULL && found == NULL; l = l->next)
    found = find_item_image (l->data);
  g_list_free (children);

  return found;
}

static GdkPixbuf *
item_pixbuf (NaItem *item,
             gint    size)
{
  GtkWidget      *image;
  GdkPixbuf      *pixbuf;

  if (!GTK_IS_WIDGET (item))
    return NULL;

  /* Ask the item FIRST: an XEmbed child is a GtkSocket with no GtkImage at all,
   * so looking for one first would return before reaching the client's window. */
#ifdef HAVE_X11
  if (NA_IS_TRAY_CHILD (item))
    return na_tray_child_get_icon_pixbuf (NA_TRAY_CHILD (item), size);
#endif

  image = find_item_image (GTK_WIDGET (item));
  if (image == NULL)
    return SN_IS_ITEM_V0 (item) ? sn_item_v0_get_icon_pixbuf (SN_ITEM_V0 (item), size)
                                : NULL;

  pixbuf = gtk_image_get_pixbuf (GTK_IMAGE (image));
  if (pixbuf != NULL)
    g_object_ref (pixbuf);
  else if (SN_IS_ITEM_V0 (item))
    {
      /* GTK 3.24 has no gtk_image_get_surface(), and an SNI icon is usually
       * surface-backed, so ask the item for its artwork instead. */
      return sn_item_v0_get_icon_pixbuf (SN_ITEM_V0 (item), size);
    }

  if (pixbuf == NULL)
    return NULL;

  if (gdk_pixbuf_get_width (pixbuf) != size ||
      gdk_pixbuf_get_height (pixbuf) != size)
    {
      GdkPixbuf *scaled = gdk_pixbuf_scale_simple (pixbuf, size, size,
                                                   GDK_INTERP_BILINEAR);

      g_object_unref (pixbuf);
      pixbuf = scaled;
    }

  return pixbuf;
}

/* The pixel size the tray draws its icons at, which is also what a row shows.
 * min-icon-size is the user's own setting for exactly that; only if it is unset
 * fall back to the icon theme's menu size, and to 22 px if the theme registers
 * none. */
static gint
row_icon_size (NaTrayApplet *applet)
{
  gint icon_size = applet->priv->min_icon_size;

  if (icon_size <= 0)
    {
      GtkIconSize menu_size = GTK_ICON_SIZE_MENU;

      if (!gtk_icon_size_lookup (menu_size, &icon_size, NULL) || icon_size <= 0)
        icon_size = 22;
    }

  return icon_size;
}

static void
append_icon_row (NaTrayApplet *applet,
                 NaItem       *item,
                 gint          row)
{
  GtkWidget *grid = applet->priv->dialog->icons_grid;
  const gchar *id = na_item_get_id (item);
  NaItemState state = na_grid_get_item_state (NA_GRID (applet->priv->grid), item);
  GtkWidget *image;
  GtkWidget *label;
  GtkWidget *combo;
  g_autofree gchar *display = NULL;

  /* Items without any identifier cannot be addressed by a setting at all. */
  if (id == NULL)
    return;

  /* Mark the legacy half so the row is recognisable: its icon leaves the
   * panel as a WINDOW, not as a widget, which is invisible to the user but
   * matters when something goes wrong. */
  if (na_grid_item_is_sni (NA_GRID (applet->priv->grid), item))
    display = g_strdup (id);
  else
    display = g_strdup_printf (_("%s (system tray)"), id);

  image = gtk_image_new ();
  {
    GdkPixbuf  *pixbuf = item_pixbuf (item, row_icon_size (applet));

    if (pixbuf != NULL)
      {
        gtk_image_set_from_pixbuf (GTK_IMAGE (image), pixbuf);
        g_object_unref (pixbuf);
      }
    else
      gtk_image_set_from_icon_name (GTK_IMAGE (image), "image-missing",
                                    GTK_ICON_SIZE_MENU);
  }
  gtk_widget_set_valign (image, GTK_ALIGN_CENTER);
  gtk_widget_show (image);
  gtk_grid_attach (GTK_GRID (grid), image, 0, row, 1, 1);

  label = gtk_label_new (display);
  gtk_widget_set_halign (label, GTK_ALIGN_START);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_show (label);
  gtk_grid_attach (GTK_GRID (grid), label, 1, row, 1, 1);

  combo = gtk_combo_box_text_new ();
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("Shown on the panel"));
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("In the overflow popup"));
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("Hidden completely"));

  gtk_combo_box_set_active (GTK_COMBO_BOX (combo),
                            state == NA_ITEM_STATE_OVERFLOW ? 1 :
                            state == NA_ITEM_STATE_HIDDEN   ? 2 : 0);
  g_object_set_data_full (G_OBJECT (combo), "na-icon-id",
                          g_strdup (id), g_free);
  g_signal_connect (combo, "changed",
                    G_CALLBACK (na_preferences_dialog_icon_state_changed),
                    applet);

  gtk_widget_show (combo);
  gtk_grid_attach (GTK_GRID (grid), combo, 2, row, 1, 1);
}

static void
destroy_row_cb (GtkWidget *widget,
                gpointer   user_data)
{
  (void) user_data;
  gtk_widget_destroy (widget);
}

static gint
cmp_str_ptr (gconstpointer a,
             gconstpointer b)
{
  return g_strcmp0 (*(const gchar *const *) a, *(const gchar *const *) b);
}

/* Red cross that deletes a stored setting.
 *
 * It exists for one case only: an application that is not running but whose id
 * is still in hidden-icons or overflow-icons.  The list above is built from
 * LIVE icons, so such an id never gets a row of its own - without this button
 * the setting is unreachable, and the only way out is `gsettings reset`, which
 * throws away every setting at once.  A running application needs no cross: its
 * combo moves it back to "Shown on the panel" just as well.
 *
 * The artwork is drawn here, not taken from the icon theme.  A symbolic icon
 * would have been the obvious choice, but its colour comes from the style
 * context the icon is drawn in, and a provider added to the button's own
 * context does not reach the GtkImage child: measured, the cross came out in the
 * theme's foreground colour, i.e. plain grey.  Painting a filled red disc with a
 * white cross is both theme-proof and unmistakably a delete button, which a thin
 * grey glyph is not. */
#define NA_FORGET_RED      0.753, 0.110, 0.157   /* #c01c28 */
#define NA_FORGET_RED_HOT  0.878, 0.106, 0.141   /* #e01b24 */

static cairo_surface_t *
forget_icon_surface (gint    size,
                     gdouble r,
                     gdouble g,
                     gdouble b)
{
  cairo_surface_t *surface;
  cairo_t         *cr;
  gdouble          radius = size / 2.0;
  gdouble          arm = size * 0.24;      /* half-length of a cross stroke */
  gdouble          width = MAX (2.0, size * 0.11);

  surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, size, size);
  cr = cairo_create (surface);

  cairo_set_antialias (cr, CAIRO_ANTIALIAS_BEST);

  /* The disc: a solid red target reads as "remove" at a glance, and gives the
   * white cross something to sit on so it survives a light panel theme too. */
  cairo_arc (cr, radius, radius, radius - 0.5, 0, 2 * G_PI);
  cairo_set_source_rgb (cr, r, g, b);
  cairo_fill (cr);

  /* The cross, drawn as two strokes with round caps: crisper than a font glyph
   * and it scales exactly to the row's icon size. */
  cairo_set_source_rgb (cr, 1.0, 1.0, 1.0);
  cairo_set_line_width (cr, width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_move_to (cr, radius - arm, radius - arm);
  cairo_line_to (cr, radius + arm, radius + arm);
  cairo_move_to (cr, radius + arm, radius - arm);
  cairo_line_to (cr, radius - arm, radius + arm);
  cairo_stroke (cr);

  cairo_destroy (cr);
  cairo_surface_flush (surface);

  return surface;
}

static GtkWidget *
forget_button_new (NaTrayApplet *applet)
{
  GtkWidget *button;
  GtkWidget *image;
  gint size = row_icon_size (applet);

  button = gtk_button_new ();
  gtk_button_set_relief (GTK_BUTTON (button), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text (button,
                               _("Forget this setting"));
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (button, GTK_ALIGN_CENTER);
  /* The disc IS the artwork, so the button adds no padding of its own: its
   * minimum size is the theme's, which is close enough to the icon and keeps
   * the cross from being clipped. */
  gtk_widget_set_size_request (button, size + 6, size + 6);

  image = gtk_image_new ();
  gtk_widget_set_valign (image, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (image, GTK_ALIGN_CENTER);
  gtk_widget_show (image);
  gtk_container_add (GTK_CONTAINER (button), image);

  /* Two surfaces per button: the normal red and a brighter one for hover.  They
   * are swapped on crossing, which needs no CSS and cannot be overridden by the
   * user's theme. */
  {
    cairo_surface_t *normal = forget_icon_surface (size, NA_FORGET_RED);
    cairo_surface_t *hot    = forget_icon_surface (size, NA_FORGET_RED_HOT);

    gtk_image_set_from_surface (GTK_IMAGE (image), normal);

    g_object_set_data_full (G_OBJECT (button), "na-forget-normal",
                            normal, (GDestroyNotify) cairo_surface_destroy);
    g_object_set_data_full (G_OBJECT (button), "na-forget-hot",
                            hot, (GDestroyNotify) cairo_surface_destroy);
  }

  return button;
}

/* Drop the id from both lists.  Nothing else can: the row has no icon behind
 * it, so there is no combo state that would rewrite the settings for it. */
static void
forget_icon_setting_cb (GtkButton *button,
                        gpointer   user_data)
{
  NaTrayApplet *applet = user_data;
  const gchar *id = g_object_get_data (G_OBJECT (button), "na-icon-id");
  g_auto(GStrv) hidden = NULL;
  g_auto(GStrv) overflow = NULL;
  g_autoptr(GPtrArray) new_hidden = NULL;
  g_autoptr(GPtrArray) new_overflow = NULL;

  if (id == NULL)
    return;

  hidden = g_settings_get_strv (applet->priv->settings, KEY_HIDDEN_ICONS);
  overflow = g_settings_get_strv (applet->priv->settings, KEY_OVERFLOW_ICONS);

  new_hidden = g_ptr_array_new_with_free_func (g_free);
  new_overflow = g_ptr_array_new_with_free_func (g_free);

  for (guint i = 0; hidden[i] != NULL; i++)
    if (g_strcmp0 (hidden[i], id) != 0)
      g_ptr_array_add (new_hidden, g_strdup (hidden[i]));

  for (guint i = 0; overflow[i] != NULL; i++)
    if (g_strcmp0 (overflow[i], id) != 0)
      g_ptr_array_add (new_overflow, g_strdup (overflow[i]));

  g_ptr_array_add (new_hidden, NULL);
  g_ptr_array_add (new_overflow, NULL);

  g_settings_set_strv (applet->priv->settings, KEY_HIDDEN_ICONS,
                       (const gchar *const *) new_hidden->pdata);
  g_settings_set_strv (applet->priv->settings, KEY_OVERFLOW_ICONS,
                       (const gchar *const *) new_overflow->pdata);

  rebuild_icons_list (applet);
}

/* After the combo of a forgotten row rewrote the settings: "Shown on the panel"
 * removes the id, and the row then represents nothing.  Connected with
 * g_signal_connect_after(), so the write above has already happened.
 *
 * The rebuild must NOT run here: it destroys every row, including this combo,
 * while its own "changed" emission is still on the stack - and GtkComboBox
 * touches its private data after the handlers return, so the widget is freed
 * under it.  Defer to an idle, and take a reference on the applet so a dialog
 * closed in between cannot leave it dangling. */
static gboolean
rebuild_list_idle_cb (gpointer data)
{
  NaTrayApplet *applet = data;

  rebuild_icons_list (applet);
  g_object_unref (applet);
  return G_SOURCE_REMOVE;
}

static void
rebuild_list_after_state_change (GtkComboBox *combo,
                                 gpointer     user_data)
{
  NaTrayApplet *applet = user_data;

  g_idle_add (rebuild_list_idle_cb, g_object_ref (applet));
}

static gboolean
forget_button_crossing_cb (GtkWidget        *button,
                           GdkEventCrossing *event,
                           gpointer          user_data)
{
  GtkWidget       *image = gtk_bin_get_child (GTK_BIN (button));
  cairo_surface_t *surface;
  const gchar     *key;

  if (image == NULL)
    return FALSE;

  key = (event->type == GDK_ENTER_NOTIFY) ? "na-forget-hot" : "na-forget-normal";
  surface = g_object_get_data (G_OBJECT (button), key);

  if (surface != NULL)
    gtk_image_set_from_surface (GTK_IMAGE (image), surface);

  return FALSE;
}

/* A stored setting whose application is not running.  No item, no artwork to
 * preview, and the cross on the right is the only way to remove it. */
static void
append_forgotten_row (NaTrayApplet *applet,
                      const gchar  *id,
                      gint          state,
                      gint          row)
{
  GtkWidget *grid = applet->priv->dialog->icons_grid;
  GtkWidget *image;
  GtkWidget *label;
  GtkWidget *combo;
  GtkWidget *forget;
  g_autofree gchar *display = NULL;

  display = g_strdup_printf (_("%s (not running)"), id);

  image = gtk_image_new_from_icon_name ("application-x-executable",
                                        GTK_ICON_SIZE_MENU);
  gtk_image_set_pixel_size (GTK_IMAGE (image), row_icon_size (applet));
  gtk_widget_set_valign (image, GTK_ALIGN_CENTER);
  gtk_widget_show (image);
  gtk_grid_attach (GTK_GRID (grid), image, 0, row, 1, 1);

  label = gtk_label_new (display);
  gtk_widget_set_halign (label, GTK_ALIGN_START);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_show (label);
  gtk_grid_attach (GTK_GRID (grid), label, 1, row, 1, 1);

  combo = gtk_combo_box_text_new ();
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("Shown on the panel"));
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("In the overflow popup"));
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (combo), _("Hidden completely"));

  /* Set before connecting, or building the row would rewrite the setting. */
  gtk_combo_box_set_active (GTK_COMBO_BOX (combo), state);
  g_object_set_data_full (G_OBJECT (combo), "na-icon-id",
                          g_strdup (id), g_free);
  g_signal_connect (combo, "changed",
                    G_CALLBACK (na_preferences_dialog_icon_state_changed),
                    applet);
  g_signal_connect_after (combo, "changed",
                          G_CALLBACK (rebuild_list_after_state_change), applet);

  gtk_widget_show (combo);
  gtk_grid_attach (GTK_GRID (grid), combo, 2, row, 1, 1);

  forget = forget_button_new (applet);
  g_object_set_data_full (G_OBJECT (forget), "na-icon-id",
                          g_strdup (id), g_free);
  g_signal_connect (forget, "clicked",
                    G_CALLBACK (forget_icon_setting_cb), applet);
  g_signal_connect (forget, "enter-notify-event",
                    G_CALLBACK (forget_button_crossing_cb), applet);
  g_signal_connect (forget, "leave-notify-event",
                    G_CALLBACK (forget_button_crossing_cb), applet);
  gtk_widget_show (forget);
  gtk_grid_attach (GTK_GRID (grid), forget, 3, row, 1, 1);
}

static void
rebuild_icons_list (NaTrayApplet *applet)
{
  GtkWidget *grid;
  const GSList *items;
  gint row = 0;
  g_autoptr(GHashTable) live = NULL;
  g_autoptr(GHashTable) forgotten = NULL;
  g_autoptr(GPtrArray) order = NULL;
  g_auto(GStrv) hidden = NULL;
  g_auto(GStrv) overflow = NULL;

  if (applet->priv->dialog == NULL || applet->priv->dialog->icons_grid == NULL)
    return;

  grid = applet->priv->dialog->icons_grid;

  /* Destroy the rows, not the grid itself. */
  gtk_container_foreach (GTK_CONTAINER (grid), destroy_row_cb, NULL);

  /* Ids of the icons that are here right now: anything in the settings but not
   * in this set belongs to an application that is not running. */
  live = g_hash_table_new (g_str_hash, g_str_equal);

  items = na_grid_get_items (NA_GRID (applet->priv->grid));
  for (const GSList *l = items; l != NULL; l = l->next)
    {
      const gchar *id = na_item_get_id (l->data);

      append_icon_row (applet, l->data, row++);

      if (id != NULL)
        g_hash_table_add (live, (gpointer) id);
    }

  /* Stored settings with no icon behind them.  These rows are the only way to
   * see and delete such a setting: without them it survives forever, invisible,
   * because the list above can never show an id whose application is gone.
   *
   * hidden-icons is read first so that an id in both lists reports "hidden",
   * matching the order item_state() checks them in. */
  hidden = g_settings_get_strv (applet->priv->settings, KEY_HIDDEN_ICONS);
  overflow = g_settings_get_strv (applet->priv->settings, KEY_OVERFLOW_ICONS);

  forgotten = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  order = g_ptr_array_new_with_free_func (g_free);

  for (guint i = 0; hidden[i] != NULL; i++)
    {
      if (hidden[i][0] == '\0' || g_hash_table_contains (live, hidden[i]))
        continue;

      g_hash_table_insert (forgotten, g_strdup (hidden[i]),
                           GINT_TO_POINTER (NA_ITEM_STATE_HIDDEN));
      g_ptr_array_add (order, g_strdup (hidden[i]));
    }

  for (guint i = 0; overflow[i] != NULL; i++)
    {
      if (overflow[i][0] == '\0' || g_hash_table_contains (live, overflow[i]) ||
          g_hash_table_contains (forgotten, overflow[i]))
        continue;

      g_hash_table_insert (forgotten, g_strdup (overflow[i]),
                           GINT_TO_POINTER (NA_ITEM_STATE_OVERFLOW));
      g_ptr_array_add (order, g_strdup (overflow[i]));
    }

  g_ptr_array_sort (order, cmp_str_ptr);

  for (guint i = 0; i < order->len; i++)
    {
      const gchar *id = g_ptr_array_index (order, i);

      append_forgotten_row (applet, id,
                            GPOINTER_TO_INT (g_hash_table_lookup (forgotten, id)),
                            row++);
    }

  gtk_widget_show_all (grid);
}

static gboolean
na_preferences_dialog_hide_event (GtkWidget    *widget,
                                  GdkEvent     *event,
                                  NaTrayApplet *applet)
{
  gtk_widget_hide (applet->priv->dialog->preferences_dialog);
  return TRUE;
}

static void
na_preferences_dialog_response (NaTrayApplet *applet,
                                int           response,
                                GtkWidget    *preferences_dialog)
{
  switch (response)
    {
    case GTK_RESPONSE_CLOSE:
      gtk_widget_hide (preferences_dialog);
      break;
    default:
      break;
    }
}

static void
ensure_prefs_window_is_created (NaTrayApplet *applet)
{
  if (applet->priv->dialog)
    return;

  applet->priv->dialog = g_new0 (NAPreferencesDialog, 1);

  applet->priv->dialog->preferences_dialog = GTK_WIDGET (gtk_builder_get_object (applet->priv->builder, "notification_area_preferences_dialog"));

  gtk_window_set_icon_name (GTK_WINDOW (applet->priv->dialog->preferences_dialog), NOTIFICATION_AREA_ICON);

  applet->priv->dialog->min_icon_size_spin = GTK_WIDGET (gtk_builder_get_object (applet->priv->builder, "min_icon_size_spin"));
  g_return_if_fail (applet->priv->dialog->min_icon_size_spin != NULL);

  applet->priv->dialog->icons_grid = GTK_WIDGET (gtk_builder_get_object (applet->priv->builder, "icons_grid"));
  g_return_if_fail (applet->priv->dialog->icons_grid != NULL);

  gtk_spin_button_set_range (GTK_SPIN_BUTTON (applet->priv->dialog->min_icon_size_spin), 7, 130);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (applet->priv->dialog->min_icon_size_spin), applet->priv->min_icon_size);

  g_signal_connect_swapped (applet->priv->dialog->min_icon_size_spin, "value-changed",
                            G_CALLBACK (na_preferences_dialog_min_icon_size_changed),
                            applet);

  applet->priv->dialog->autohide_spin = GTK_WIDGET (gtk_builder_get_object (applet->priv->builder, "autohide_spin"));
  g_return_if_fail (applet->priv->dialog->autohide_spin != NULL);

  /* 0 = never hide automatically; the upper bound of 60 s is generous enough to
   * debug a stuck drawer; 100 ms steps, because finer control is pointless. */
  gtk_spin_button_set_range (GTK_SPIN_BUTTON (applet->priv->dialog->autohide_spin), 0, 60000);
  gtk_spin_button_set_increments (GTK_SPIN_BUTTON (applet->priv->dialog->autohide_spin), 100, 500);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (applet->priv->dialog->autohide_spin),
                             applet->priv->overflow_autohide_ms);

  g_signal_connect_swapped (applet->priv->dialog->autohide_spin, "value-changed",
                            G_CALLBACK (na_preferences_dialog_autohide_changed),
                            applet);

  /* The list is only meaningful while the dialog is up; it is rebuilt in
   * properties_dialog() every time the dialog is opened. */

  g_signal_connect_swapped (applet->priv->dialog->preferences_dialog, "response",
                            G_CALLBACK (na_preferences_dialog_response), applet);

  g_signal_connect (applet->priv->dialog->preferences_dialog, "delete-event",
                    G_CALLBACK (na_preferences_dialog_hide_event), applet);
}

static void
properties_dialog (GtkAction    *action,
                   NaTrayApplet *applet)
{
  ensure_prefs_window_is_created (applet);

  /* Dismiss the drawer right away: the user came to change icon states, not to
   * look at the drawer, and moving an icon with the drawer visible is exactly
   * the case where the panel layout diverged from the grid layout. With the
   * default auto-hide the drawer would close by itself, but at
   * overflow-autohide-ms = 0 it would stay up. */
  na_grid_popdown_overflow (NA_GRID (applet->priv->grid));

  /* Icons come and go, so the list is rebuilt on every opening. */
  rebuild_icons_list (applet);

  gtk_window_set_screen (GTK_WINDOW (applet->priv->dialog->preferences_dialog),
                         gtk_widget_get_screen (GTK_WIDGET (applet)));
  gtk_window_present (GTK_WINDOW (applet->priv->dialog->preferences_dialog));
}

static void help_cb(GtkAction* action, NaTrayApplet* applet)
{
	GError* error = NULL;
	char* uri;
	#define NA_HELP_DOC "mate-user-guide"

	uri = g_strdup_printf("help:%s/%s", NA_HELP_DOC, "panels-notification-area");
	gtk_show_uri_on_window (NULL, uri, gtk_get_current_event_time (), &error);
	g_free(uri);

	if (error && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_error_free(error);
	}
	else if(error)
	{
		GtkWidget* dialog;
		char* primary;

		primary = g_markup_printf_escaped (_("Could not display help document '%s'"), NA_HELP_DOC);
		dialog = gtk_message_dialog_new (NULL, GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", primary);

		gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", error->message);

		g_error_free(error);
		g_free(primary);

		g_signal_connect(dialog, "response", G_CALLBACK (gtk_widget_destroy), NULL);

		gtk_window_set_icon_name (GTK_WINDOW (dialog), NOTIFICATION_AREA_ICON);
		gtk_window_set_screen (GTK_WINDOW (dialog), gtk_widget_get_screen (GTK_WIDGET (applet)));
		/* we have no parent window */
		gtk_window_set_skip_taskbar_hint (GTK_WINDOW (dialog), FALSE);
		gtk_window_set_title (GTK_WINDOW (dialog), _("Error displaying help document"));

		gtk_widget_show (dialog);
	}
}

static void about_cb(GtkAction* action, NaTrayApplet* applet)
{
	const gchar* authors[] = {
		"Havoc Pennington <hp@redhat.com>",
		"Anders Carlsson <andersca@gnu.org>",
		"Vincent Untz <vuntz@gnome.org>",
		"Alberts Muktupāvels",
		"Colomban Wendling <cwendling@hypra.fr>",
		"Fabien Broquard <braikar@gmail.com>",
		NULL
	};

	const char* documenters[] = {
		"Sun GNOME Documentation Team <gdocteam@sun.com>",
		NULL
	};

	GtkWidget *about = g_object_new (GTK_TYPE_ABOUT_DIALOG,
		"program-name", _("Notification Area"),
		"title", _("About Notification Area"),
		"authors", authors,
		/* "comments", _(comments), */
		"copyright", _("Copyright \xc2\xa9 2002 Red Hat, Inc.\n"
		               "Copyright \xc2\xa9 2003-2006 Vincent Untz\n"
		               "Copyright \xc2\xa9 2011 Perberos\n"
		               "Copyright \xc2\xa9 2012-2021 MATE developers"),
		"documenters", documenters,
		"logo-icon-name", NOTIFICATION_AREA_ICON,
		"translator-credits", _("translator-credits"),
		"version", VERSION,
		NULL);

	g_signal_connect_swapped (about, "response",
	                          G_CALLBACK (gtk_widget_destroy), about);
	gtk_widget_show (about);
}

static const GtkActionEntry menu_actions [] = {
	{ "SystemTrayPreferences", "document-properties", N_("_Preferences"),
	  NULL, NULL,
	  G_CALLBACK (properties_dialog) },
	{ "SystemTrayHelp", "help-browser", N_("_Help"),
	  NULL, NULL,
	  G_CALLBACK (help_cb) },
	{ "SystemTrayAbout", "help-about", N_("_About"),
	  NULL, NULL,
	  G_CALLBACK (about_cb) }
};

static void
na_tray_applet_realize (GtkWidget *widget)
{
  NaTrayApplet      *applet = NA_TRAY_APPLET (widget);
  if (parent_class_realize)
    parent_class_realize (widget);

  GtkActionGroup* action_group;
  action_group = gtk_action_group_new("NA Applet Menu Actions");
  gtk_action_group_set_translation_domain(action_group, GETTEXT_PACKAGE);
  gtk_action_group_add_actions(action_group, menu_actions, G_N_ELEMENTS(menu_actions), applet);
  mate_panel_applet_setup_menu_from_resource (MATE_PANEL_APPLET (applet),
                                              NA_RESOURCE_PATH "notification-area-menu.xml",
                                              action_group);
  g_object_unref(action_group);

  setup_gsettings (applet);

  /* load min icon size */
  gsettings_changed_min_icon_size (applet->priv->settings, KEY_MIN_ICON_SIZE, applet);

  /* load the overflow state: the "changed" handlers only fire on change */
  apply_overflow_settings (applet);

  applet->priv->builder = gtk_builder_new ();
  gtk_builder_set_translation_domain (applet->priv->builder, GETTEXT_PACKAGE);
  gtk_builder_add_from_resource (applet->priv->builder, NA_RESOURCE_PATH "notification-area-preferences-dialog.ui", NULL);
}

static void
na_tray_applet_dispose (GObject *object)
{
  g_clear_object (&NA_TRAY_APPLET (object)->priv->settings);
#ifdef PROVIDE_WATCHER_SERVICE
  g_clear_object (&NA_TRAY_APPLET (object)->priv->sn_watcher);
#endif

  g_clear_object (&NA_TRAY_APPLET (object)->priv->builder);

  G_OBJECT_CLASS (na_tray_applet_parent_class)->dispose (object);
}

static void
na_tray_applet_style_updated (GtkWidget *widget)
{
  NaTrayApplet    *applet = NA_TRAY_APPLET (widget);
  gint             padding;
  gint             icon_size;

  if (parent_class_style_updated)
    parent_class_style_updated (widget);

  if (!applet->priv->grid)
    return;

  gtk_widget_style_get (widget,
                        "icon-padding", &padding,
                        "icon-size", &icon_size,
                        NULL);
  g_object_set (applet->priv->grid,
                "icon-padding", padding,
                "icon-size", icon_size,
                NULL);
}

static void
na_tray_applet_change_background(MatePanelApplet* panel_applet, MatePanelAppletBackgroundType type, GdkRGBA* color, cairo_pattern_t* pattern)
{
  NaTrayApplet *applet = NA_TRAY_APPLET (panel_applet);

  if (parent_class_change_background) {
    parent_class_change_background (panel_applet, type, color, pattern);
  }

  if (applet->priv->grid)
    na_grid_force_redraw (NA_GRID (applet->priv->grid));
}

static void
na_tray_applet_change_orient (MatePanelApplet       *panel_applet,
                              MatePanelAppletOrient  orient)
{
  NaTrayApplet *applet = NA_TRAY_APPLET (panel_applet);

  if (parent_class_change_orient)
    parent_class_change_orient (panel_applet, orient);

  if (!applet->priv->grid)
    return;

  gtk_orientable_set_orientation (GTK_ORIENTABLE (applet->priv->grid),
                                  get_gtk_orientation_from_applet_orient (orient));
  na_grid_set_open_direction (NA_GRID (applet->priv->grid),
                              get_open_direction_from_applet_orient (orient));
}

static gboolean
na_tray_applet_button_press_event (GtkWidget      *widget,
                                   GdkEventButton *event)
{
  /* Prevent the panel from poping up the applet's popup on the the items,
   * which may also popup a menu which then conflicts.
   * This doesn't prevent the menu from poping up on the applet handle. */

  /* Swallowing here is safe: X propagates an event up the window chain only
   * when the owning window did not select it, so a press that reached this
   * handler was not delivered to the tray client. If the client took it, this
   * handler is not called at all. */
  if (event->button == 3)
    {
      /* Pass a right click on the ARROW on: the panel then shows the applet
       * menu (Properties, Move, Remove). Before this the menu was reachable
       * only by clicking to the left of the arrow, because every right click
       * was swallowed here. Tray icons are still swallowed, or the panel menu
       * would cover the application's own menu. */
      if (na_grid_is_chevron_at (NA_GRID (NA_TRAY_APPLET (widget)->priv->grid),
                                 (gint) event->x_root, (gint) event->y_root))
        return GTK_WIDGET_CLASS (na_tray_applet_parent_class)->button_press_event (widget, event);

      return TRUE;
    }

  return GTK_WIDGET_CLASS (na_tray_applet_parent_class)->button_press_event (widget, event);
}

static gboolean
na_tray_applet_focus (GtkWidget        *widget,
                      GtkDirectionType  direction)
{
  NaTrayApplet *applet = NA_TRAY_APPLET (widget);

  /* We let the grid handle the focus movement because we behave more like a
   * container than a single applet.  But if focus didn't move, we let the
   * applet do its thing. */
  if (gtk_widget_child_focus (applet->priv->grid, direction))
    return TRUE;

  return GTK_WIDGET_CLASS (na_tray_applet_parent_class)->focus (widget, direction);
}

static void
na_tray_applet_class_init (NaTrayAppletClass *class)
{
  GObjectClass     *object_class = G_OBJECT_CLASS (class);
  GtkWidgetClass   *widget_class = GTK_WIDGET_CLASS (class);
  MatePanelAppletClass *applet_class = MATE_PANEL_APPLET_CLASS (class);

  object_class->dispose = na_tray_applet_dispose;

  parent_class_realize = widget_class->realize;
  widget_class->realize = na_tray_applet_realize;

  parent_class_style_updated = widget_class->style_updated;
  widget_class->style_updated = na_tray_applet_style_updated;
  parent_class_change_background = applet_class->change_background;
  applet_class->change_background = na_tray_applet_change_background;

  widget_class->button_press_event = na_tray_applet_button_press_event;
  widget_class->focus = na_tray_applet_focus;

  parent_class_change_orient = applet_class->change_orient;
  applet_class->change_orient = na_tray_applet_change_orient;

  gtk_widget_class_install_style_property (
          widget_class,
          g_param_spec_int ("icon-padding",
                            "Padding around icons",
                            "Padding that should be put around icons, in pixels",
                            0, G_MAXINT, 0,
                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  gtk_widget_class_install_style_property (
          widget_class,
          g_param_spec_int ("icon-size",
                            "Icon size",
                            "If non-zero, hardcodes the size of the icons in pixels",
                            0, G_MAXINT, 0,
                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  gtk_widget_class_set_css_name (widget_class, "na-tray-applet");
}

static void
na_tray_applet_init (NaTrayApplet *applet)
{
  MatePanelAppletOrient orient;
  AtkObject *atko;

  applet->priv = na_tray_applet_get_instance_private (applet);

#ifdef PROVIDE_WATCHER_SERVICE
  applet->priv->sn_watcher = sn_watcher_service_ref ();
#endif

  orient = mate_panel_applet_get_orient (MATE_PANEL_APPLET (applet));
  applet->priv->grid = na_grid_new (get_gtk_orientation_from_applet_orient (orient));
  na_grid_set_open_direction (NA_GRID (applet->priv->grid),
                              get_open_direction_from_applet_orient (orient));

  gtk_container_add (GTK_CONTAINER (applet), GTK_WIDGET (applet->priv->grid));
  gtk_widget_show (GTK_WIDGET (applet->priv->grid));

  atko = gtk_widget_get_accessible (GTK_WIDGET (applet));
  atk_object_set_name (atko, _("Panel Notification Area"));

  mate_panel_applet_set_flags (MATE_PANEL_APPLET (applet),
                          MATE_PANEL_APPLET_HAS_HANDLE|MATE_PANEL_APPLET_EXPAND_MINOR);
}

static gboolean
applet_factory (MatePanelApplet *applet,
                const gchar *iid,
                gpointer     user_data)
{
  if (!(strcmp (iid, "NotificationArea") == 0 ||
        strcmp (iid, "SystemTrayApplet") == 0))
    return FALSE;

#ifndef NOTIFICATION_AREA_INPROCESS
  gtk_window_set_default_icon_name (NOTIFICATION_AREA_ICON);
#endif

  gtk_widget_show_all (GTK_WIDGET (applet));

  return TRUE;
}

#ifdef NOTIFICATION_AREA_INPROCESS
	MATE_PANEL_APPLET_IN_PROCESS_FACTORY ("NotificationAreaAppletFactory",
				 NA_TYPE_TRAY_APPLET,
				 "NotificationArea",
				 applet_factory,
				 NULL)
#else
	MATE_PANEL_APPLET_OUT_PROCESS_FACTORY ("NotificationAreaAppletFactory",
				  NA_TYPE_TRAY_APPLET,
				  "NotificationArea",
				  applet_factory,
				  NULL)
#endif
