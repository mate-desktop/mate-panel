/* na-tray-child.c
 * Copyright (C) 2002 Anders Carlsson <andersca@gnu.org>
 * Copyright (C) 2003-2006 Vincent Untz
 * Copyright (C) 2008 Red Hat, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include <config.h>

#ifndef HAVE_X11
#error file should only be built when HAVE_X11 is enabled
#endif

#include <string.h>

#include "na-tray-child.h"

#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <gdk/gdk.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>

#include "na-item.h"

enum
{
  PROP_0,
  PROP_ORIENTATION
};

static void na_item_init (NaItemInterface *iface);

G_DEFINE_TYPE_WITH_CODE (NaTrayChild, na_tray_child, GTK_TYPE_SOCKET,
                         G_IMPLEMENT_INTERFACE (GTK_TYPE_ORIENTABLE, NULL)
                         G_IMPLEMENT_INTERFACE (NA_TYPE_ITEM, na_item_init))

static void
na_tray_child_finalize (GObject *object)
{
  NaTrayChild *child = NA_TRAY_CHILD (object);

  g_clear_pointer (&child->id, g_free);

  G_OBJECT_CLASS (na_tray_child_parent_class)->finalize (object);
}

static void
na_tray_child_realize (GtkWidget *widget)
{
  NaTrayChild *child = NA_TRAY_CHILD (widget);
  GdkVisual *visual = gtk_widget_get_visual (widget);
  GdkWindow *window;

  GTK_WIDGET_CLASS (na_tray_child_parent_class)->realize (widget);

  window = gtk_widget_get_window (widget);

  if (child->has_alpha)
    {
      /* We have real transparency with an ARGB visual and the Composite
       * extension. */

      /* Set a transparent background */
      cairo_pattern_t *transparent = cairo_pattern_create_rgba (0, 0, 0, 0);
      gdk_window_set_background_pattern (window, transparent);
      gdk_window_set_composited (window, TRUE);
      cairo_pattern_destroy (transparent);

      child->parent_relative_bg = FALSE;
    }
  else if (visual == gdk_window_get_visual(gdk_window_get_parent(window)))
    {
      /* Otherwise, if the visual matches the visual of the parent window, we
       * can use a parent-relative background and fake transparency. */
      gdk_window_set_background_pattern (window, NULL);

      child->parent_relative_bg = TRUE;
    }
  else
    {
      /* Nothing to do; the icon will sit on top of an ugly gray box */
      child->parent_relative_bg = FALSE;
    }

  gdk_window_set_composited (window, child->composited);

  gtk_widget_set_app_paintable (GTK_WIDGET (child),
                                child->parent_relative_bg || child->has_alpha);
}

static void
na_tray_child_style_set (GtkWidget *widget,
                         GtkStyle  *previous_style)
{
  /* The default handler resets the background according to the new style.
   * We either use a transparent background or a parent-relative background
   * and ignore the style background. So, just don't chain up.
   */
}

#if !GTK_CHECK_VERSION (3, 23, 0)
static void
na_tray_child_get_preferred_width (GtkWidget *widget,
                                   gint      *minimal_width,
                                   gint      *natural_width)
{
  gint scale;
  scale = gtk_widget_get_scale_factor (widget);
  GTK_WIDGET_CLASS (na_tray_child_parent_class)->get_preferred_width (widget,
                                                                      minimal_width,
                                                                      natural_width);

  if (*minimal_width < 16)
    *minimal_width = 16;

  if (*natural_width < 16)
    *natural_width = 16;

  *minimal_width = *minimal_width / scale;
  *natural_width = *natural_width / scale;
}

static void
na_tray_child_get_preferred_height (GtkWidget *widget,
                                    gint      *minimal_height,
                                    gint      *natural_height)
{
  gint scale;
  scale = gtk_widget_get_scale_factor (widget);
  GTK_WIDGET_CLASS (na_tray_child_parent_class)->get_preferred_height (widget,
                                                                       minimal_height,
                                                                       natural_height);

  if (*minimal_height < 16)
    *minimal_height = 16;

  if (*natural_height < 16)
    *natural_height = 16;

  *minimal_height = *minimal_height / scale;
  *natural_height = *natural_height / scale;
}
#endif

/* The plug window should completely occupy the area of the child, so we won't
 * get an expose event. But in case we do (the plug unmaps itself, say), this
 * expose handler draws with real or fake transparency.
 */
static gboolean
na_tray_child_draw (GtkWidget *widget,
                    cairo_t *cr)
{
  NaTrayChild *child = NA_TRAY_CHILD (widget);

  if (na_tray_child_has_alpha (child))
    {
      /* Clear to transparent */
      cairo_set_source_rgba (cr, 0, 0, 0, 0);
      cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
      cairo_paint (cr);
    }
  else if (child->parent_relative_bg)
    {
      /* Clear to parent-relative pixmap */
      GdkWindow *window;
      cairo_surface_t *target;
      GdkRectangle clip_rect;

      window = gtk_widget_get_window (widget);
      target = cairo_get_group_target (cr);

      gdk_cairo_get_clip_rectangle (cr, &clip_rect);

      /* Clear to parent-relative pixmap
       * We need to use direct X access here because GDK doesn't know about
       * the parent relative pixmap. */
      cairo_surface_flush (target);

      XClearArea (GDK_WINDOW_XDISPLAY (window),
                  GDK_WINDOW_XID (window),
                  clip_rect.x, clip_rect.y,
                  clip_rect.width, clip_rect.height,
                  False);
      cairo_surface_mark_dirty_rectangle (target,
                                          clip_rect.x, clip_rect.y,
                                          clip_rect.width, clip_rect.height);
    }

  return FALSE;
}

/* Children with alpha channels have been set to be composited by calling
 * gdk_window_set_composited(). We need to paint these children ourselves.
 *
 * FIXME: is that still needed on GTK3?  Seems like it could be done in draw().
 */
static gboolean
na_tray_child_draw_on_parent (NaItem    *item,
                              GtkWidget *parent,
                              cairo_t   *parent_cr)
{
  if (na_tray_child_has_alpha (NA_TRAY_CHILD (item)))
    {
      GtkWidget    *widget = GTK_WIDGET (item);
      GtkAllocation parent_allocation = { 0 };
      GtkAllocation allocation;

      /* if the parent doesn't have a window, our allocation is not relative to
       * the context coordinates but to the parent's allocation */
      if (! gtk_widget_get_has_window (parent))
	gtk_widget_get_allocation (parent, &parent_allocation);

      gtk_widget_get_allocation (widget, &allocation);
      allocation.x -= parent_allocation.x;
      allocation.y -= parent_allocation.y;

      cairo_save (parent_cr);
      gdk_cairo_set_source_window (parent_cr,
                                   gtk_widget_get_window (widget),
                                   allocation.x,
                                   allocation.y);
      cairo_rectangle (parent_cr, allocation.x, allocation.y, allocation.width, allocation.height);
      cairo_clip (parent_cr);
      cairo_paint (parent_cr);
      cairo_restore (parent_cr);
    }

  return TRUE;
}

static void
na_tray_child_get_property (GObject    *object,
                            guint       property_id,
                            GValue     *value,
                            GParamSpec *pspec)
{
  switch (property_id)
    {
      case PROP_ORIENTATION:
        /* whatever */
        g_value_set_enum (value, GTK_ORIENTATION_HORIZONTAL);
        break;

      default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
        break;
    }
}

static void
na_tray_child_set_property (GObject      *object,
                            guint         property_id,
                            const GValue *value,
                            GParamSpec   *pspec)
{
  switch (property_id)
    {
      case PROP_ORIENTATION:
	/* we so don't care */
        break;

      default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
        break;
    }
}

/* Hack to keep order of some known system-tray elements.  For a wm_class
 * match, give it category @category and ID @id.
 *
 * TODO: improve this to play well if one of those elements were to start
 *       using SNI instead */
static const struct
{
  const gchar *const wm_class;
  const gchar *const id;
  NaItemCategory category;
} wmclass_categories[] = {
  /* order is LTR, so higher category and higher ASCII ordering on the right */
  { "keyboard",                   "~01-keyboard",  NA_ITEM_CATEGORY_HARDWARE },
  { "Mate-volume-control-applet", "~02-volume",    NA_ITEM_CATEGORY_HARDWARE },
  { "Bluetooth-applet",           "~03-bluetooth", NA_ITEM_CATEGORY_HARDWARE },
  { "Nm-applet",                  "~04-network",   NA_ITEM_CATEGORY_HARDWARE },
  { "Mate-power-manager",         "~05-battery",   NA_ITEM_CATEGORY_HARDWARE },
};

/* An XEmbed client paints into its own window, so there is no pixmap on our
 * side to show in the preferences list.  Two sources do work:
 *   - _NET_WM_ICON, which nearly every tray client sets precisely for this;
 *   - a themed icon named after its WM_CLASS, for clients that set none.
 * A window grab is deliberately NOT used: without a compositor the foreign
 * window usually has no readable contents, and with one it may be redirected. */
static GdkPixbuf *
pixbuf_from_net_wm_icon (GdkDisplay *display,
                         Window      window,
                         gint        size)
{
  Atom      atom;
  Atom      type = None;
  gint      format = 0;
  gulong    nitems = 0, bytes_after = 0;
  guchar   *data = NULL;
  gulong   *icons;
  gulong    i, best = 0, best_diff = G_MAXULONG;
  GdkPixbuf *pixbuf = NULL;

  atom = gdk_x11_get_xatom_by_name_for_display (display, "_NET_WM_ICON");

  gdk_x11_display_error_trap_push (display);
  if (XGetWindowProperty (GDK_DISPLAY_XDISPLAY (display), window, atom, 0,
                          G_MAXLONG, False, AnyPropertyType, &type, &format,
                          &nitems, &bytes_after, &data) != Success)
    {
      gdk_x11_display_error_trap_pop_ignored (display);
      return NULL;
    }
  gdk_x11_display_error_trap_pop_ignored (display);

  if (data == NULL || format != 32 || type != XA_CARDINAL)
    {
      if (data != NULL)
        XFree (data);
      return NULL;
    }

  /* ARGB icons are stored as a list of (width, height, pixels...) blocks; pick
   * the one closest to the requested size, preferring one that is not smaller. */
  icons = (gulong *) data;
  for (i = 0; i + 1 < nitems; )
    {
      gulong w = icons[i], h = icons[i + 1];
      gulong diff;

      /* A client controls this property; bound both factors before multiplying,
       * or w*h wraps and the bounds check passes on nonsense. */
      if (w == 0 || h == 0 || w > 4096 || h > 4096 || w * h > nitems - i - 2)
        break;

      diff = (w >= (gulong) size) ? w - (gulong) size : (gulong) size - w;
      if (best_diff == G_MAXULONG || diff < best_diff)
        {
          best_diff = diff;
          best = i;
        }

      i += 2 + w * h;
    }

  if (best_diff != G_MAXULONG)
    {
      gint   w = (gint) icons[best];
      gint   h = (gint) icons[best + 1];
      gint   x, y;
      guchar *pixels;
      gint   rowstride;

      pixbuf = gdk_pixbuf_new (GDK_COLORSPACE_RGB, TRUE, 8, w, h);
      pixels = gdk_pixbuf_get_pixels (pixbuf);
      rowstride = gdk_pixbuf_get_rowstride (pixbuf);

      for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
          {
            gulong pixel = icons[best + 2 + y * w + x];
            guchar *p = pixels + y * rowstride + x * 4;

            p[0] = (pixel >> 16) & 0xff;
            p[1] = (pixel >> 8) & 0xff;
            p[2] = pixel & 0xff;
            p[3] = (pixel >> 24) & 0xff;
          }
    }

  XFree (data);

  return pixbuf;
}

/* A tray client usually keeps its icon in its .desktop file rather than in the
 * window, and neither the class nor the .desktop name is the icon name
 * ("AnyDesk" -> anydesk, "mate-volume-control-status-icon" ->
 * mate-volume-control.desktop -> multimedia-volume-control).  Resolve through
 * several spellings, and remember that Icon= may be an absolute path. */
static GdkPixbuf *
load_icon_by_name (GtkIconTheme *theme,
                   const gchar  *name,
                   gint          size)
{
  GdkPixbuf *pixbuf;
  gchar     *path;
  gint       i;

  if (name == NULL || name[0] == '\0')
    return NULL;

  if (g_path_is_absolute (name))
    return gdk_pixbuf_new_from_file_at_scale (name, size, size, TRUE, NULL);

  pixbuf = gtk_icon_theme_load_icon (theme, name, size,
                                     GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
  if (pixbuf != NULL)
    return pixbuf;

  /* A few applets of our own install artwork straight into an icons directory,
   * either as a file or as a one-icon theme directory.  Look under every data
   * directory, not just /usr/share: XDG_DATA_DIRS is where a prefix puts them. */
  {
    const gchar * const *dirs = g_get_system_data_dirs ();

    for (i = 0; pixbuf == NULL && dirs[i] != NULL; i++)
      {
        gchar *dir = g_build_filename (dirs[i], "icons", NULL);

        path = g_strdup_printf ("%s" G_DIR_SEPARATOR_S "%s.svg", dir, name);
        if (g_file_test (path, G_FILE_TEST_EXISTS))
          pixbuf = gdk_pixbuf_new_from_file_at_scale (path, size, size, TRUE, NULL);
        g_free (path);

        if (pixbuf == NULL)
          {
            path = g_strdup_printf ("%s" G_DIR_SEPARATOR_S "%s.png", dir, name);
            if (g_file_test (path, G_FILE_TEST_EXISTS))
              pixbuf = gdk_pixbuf_new_from_file_at_scale (path, size, size, TRUE, NULL);
            g_free (path);
          }

        if (pixbuf == NULL)
          {
            GDir        *d;
            const gchar *entry;

            path = g_build_filename (dir, name, NULL);
            d = g_dir_open (path, 0, NULL);
            if (d != NULL)
              {
                while ((entry = g_dir_read_name (d)) != NULL)
                  {
                    if (g_str_has_suffix (entry, ".svg") ||
                        g_str_has_suffix (entry, ".png"))
                      {
                        gchar *file = g_build_filename (path, entry, NULL);

                        pixbuf = gdk_pixbuf_new_from_file_at_scale (file, size,
                                                                    size, TRUE, NULL);
                        g_free (file);
                        if (pixbuf != NULL)
                          break;
                      }
                  }
                g_dir_close (d);
              }
            g_free (path);
          }

        g_free (dir);
      }
  }

  return pixbuf;
}

static GdkPixbuf *
icon_from_desktop (const gchar *cls,
                   gint         size)
{
  gchar       *lower, *path, *icon = NULL;
  GKeyFile    *key_file;
  GdkPixbuf   *pixbuf = NULL;
  GtkIconTheme *theme;
  const gchar * const *dirs;
  gint         i;

  lower = g_ascii_strdown (cls, -1);

  /* XDG_DATA_DIRS, not /usr/share: the .desktop file of a client installed
   * into a prefix lives under that prefix. */
  dirs = g_get_system_data_dirs ();
  for (i = 0; dirs[i] != NULL; i++)
    {
      path = g_strdup_printf ("%s" G_DIR_SEPARATOR_S "applications"
                              G_DIR_SEPARATOR_S "%s.desktop", dirs[i], lower);
      if (g_file_test (path, G_FILE_TEST_EXISTS))
        break;
      g_free (path);
      path = NULL;
    }
  g_free (lower);

  if (path == NULL)
    return NULL;

  key_file = g_key_file_new ();
  if (g_key_file_load_from_file (key_file, path, G_KEY_FILE_NONE, NULL))
    icon = g_key_file_get_string (key_file, "Desktop Entry", "Icon", NULL);
  g_key_file_free (key_file);
  g_free (path);

  if (icon != NULL)
    {
      theme = gtk_icon_theme_get_default ();
      pixbuf = load_icon_by_name (theme, icon, size);
    }

  g_free (icon);
  return pixbuf;
}

static GdkPixbuf *
pixbuf_from_wm_class (GdkDisplay *display,
                      Window      window,
                      gint        size)
{
  static const gchar *suffixes[] = {
    "-status-icon", "-applet", "-daemon", "-gtk", "-service", ".py", NULL
  };
  XClassHint    hint = { NULL, NULL };
  GtkIconTheme *theme;
  GdkPixbuf    *pixbuf = NULL;
  gchar        *names[8] = { NULL };
  gint          nnames = 0;

  gdk_x11_display_error_trap_push (display);
  if (XGetClassHint (GDK_DISPLAY_XDISPLAY (display), window, &hint) == 0)
    {
      gdk_x11_display_error_trap_pop_ignored (display);
      return NULL;
    }
  gdk_x11_display_error_trap_pop_ignored (display);

  theme = gtk_icon_theme_get_default ();

  for (gint i = 0; i < 2; i++)
    {
      const gchar *cls = (i == 0) ? hint.res_name : hint.res_class;
      gchar       *name;
      gboolean     changed;

      if (cls == NULL || cls[0] == '\0')
        continue;

      names[nnames++] = g_ascii_strdown (cls, -1);

      /* The same class with its role suffixes peeled off, which is what the
       * .desktop file and the theme are usually named after. */
      name = g_ascii_strdown (cls, -1);
      changed = TRUE;
      while (changed && nnames < 6)
        {
          changed = FALSE;
          for (gint k = 0; suffixes[k] != NULL; k++)
            {
              gsize len = strlen (suffixes[k]);

              if (g_str_has_suffix (name, suffixes[k]))
                {
                  gchar *cut = g_strndup (name, strlen (name) - len);

                  g_free (name);
                  name = cut;
                  names[nnames++] = g_strdup (name);
                  changed = TRUE;
                  break;
                }
            }
        }

      /* Daemons drop a trailing 'd': "xscreenletsd" -> "xscreenlets", which is
       * the directory its own artwork lives in. */
      if (nnames < 7 && strlen (name) > 3 &&
          name[strlen (name) - 1] == 'd')
        names[nnames++] = g_strndup (name, strlen (name) - 1);

      /* First token: "screenlets-daemon.py" -> "screenlets". */
      {
        gchar *cut = g_strdup (name);
        gchar *sep = strpbrk (cut, "-._");

        if (sep != NULL)
          {
            *sep = '\0';
            names[nnames++] = g_strdup (cut);
          }
        g_free (cut);
      }

      g_free (name);
    }

  for (gint i = 0; i < nnames && pixbuf == NULL; i++)
    pixbuf = icon_from_desktop (names[i], size);

  for (gint i = 0; i < nnames && pixbuf == NULL; i++)
    pixbuf = load_icon_by_name (theme, names[i], size);

  /* Two roles the theme has a clear generic name for. */
  for (gint i = 0; i < nnames && pixbuf == NULL; i++)
    {
      if (g_strstr_len (names[i], -1, "volume") != NULL)
        pixbuf = load_icon_by_name (theme, "audio-volume-high", size);
      else if (g_strstr_len (names[i], -1, "settings-daemon") != NULL)
        pixbuf = load_icon_by_name (theme, "preferences-desktop", size);
    }

  if (pixbuf == NULL)
    pixbuf = load_icon_by_name (theme, "application-x-executable", size);

  for (gint i = 0; i < nnames; i++)
    g_free (names[i]);

  if (hint.res_name != NULL)
    XFree (hint.res_name);
  if (hint.res_class != NULL)
    XFree (hint.res_class);

  return pixbuf;
}

GdkPixbuf *
na_tray_child_get_icon_pixbuf (NaTrayChild *child,
                               gint         size)
{
  GdkDisplay *display;
  GdkPixbuf  *pixbuf;
  Window      window;

  g_return_val_if_fail (NA_IS_TRAY_CHILD (child), NULL);
  g_return_val_if_fail (size > 0, NULL);

  window = child->icon_window;
  if (window == None)
    return NULL;

  display = gtk_widget_get_display (GTK_WIDGET (child));

  pixbuf = pixbuf_from_net_wm_icon (display, window, size);
  if (pixbuf == NULL)
    pixbuf = pixbuf_from_wm_class (display, window, size);

  if (pixbuf != NULL &&
      (gdk_pixbuf_get_width (pixbuf) != size ||
       gdk_pixbuf_get_height (pixbuf) != size))
    {
      GdkPixbuf *scaled;

      scaled = gdk_pixbuf_scale_simple (pixbuf, size, size, GDK_INTERP_BILINEAR);
      g_object_unref (pixbuf);
      pixbuf = scaled;
    }

  return pixbuf;
}

static const gchar *
na_tray_child_get_id (NaItem *item)
{
  NaTrayChild *child = NA_TRAY_CHILD (item);

  if (! child->id)
    {
      char *res_name = NULL;
      char *res_class = NULL;
      guint i;

      na_tray_child_get_wm_class (child, &res_name, &res_class);

      for (i = 0; i < G_N_ELEMENTS (wmclass_categories) && ! child->id; i++)
	{
	  if (g_strcmp0 (res_class, wmclass_categories[i].wm_class) == 0)
	    child->id = g_strdup (wmclass_categories[i].id);
	}

      if (! child->id)
	child->id = res_name;
      else
	g_free (res_name);

      g_free (res_class);
    }

  return child->id;
}

static NaItemCategory
na_tray_child_get_category (NaItem *item)
{
  guint i;
  NaItemCategory category = NA_ITEM_CATEGORY_APPLICATION_STATUS;
  char *res_class = NULL;

  na_tray_child_get_wm_class (NA_TRAY_CHILD (item), NULL, &res_class);

  for (i = 0; i < G_N_ELEMENTS (wmclass_categories); i++)
    {
      if (g_strcmp0 (res_class, wmclass_categories[i].wm_class) == 0)
	{
	  category = wmclass_categories[i].category;
	  break;
	}
    }

  g_free (res_class);

  return category;
}

static void
na_item_init (NaItemInterface *iface)
{
  iface->get_id = na_tray_child_get_id;
  iface->get_category = na_tray_child_get_category;

  iface->draw_on_parent = na_tray_child_draw_on_parent;
}

static void
na_tray_child_init (NaTrayChild *child)
{
  child->id = NULL;
}

static void
na_tray_child_class_init (NaTrayChildClass *klass)
{
  GObjectClass *gobject_class;
  GtkWidgetClass *widget_class;

  gobject_class = (GObjectClass *)klass;
  widget_class = (GtkWidgetClass *)klass;

  gobject_class->finalize = na_tray_child_finalize;
  gobject_class->get_property = na_tray_child_get_property;
  gobject_class->set_property = na_tray_child_set_property;

  widget_class->style_set = na_tray_child_style_set;
  widget_class->realize = na_tray_child_realize;
#if !GTK_CHECK_VERSION (3, 23, 0)
  widget_class->get_preferred_width = na_tray_child_get_preferred_width;
  widget_class->get_preferred_height = na_tray_child_get_preferred_height;
#endif
  widget_class->draw = na_tray_child_draw;

  /* we don't really care actually */
  g_object_class_override_property (gobject_class, PROP_ORIENTATION, "orientation");
}

GtkWidget *
na_tray_child_new (GdkScreen *screen,
                   Window     icon_window)
{
  XWindowAttributes window_attributes;
  Display *xdisplay;
  GdkDisplay *display;
  NaTrayChild *child;
  GdkVisual *visual;
  gboolean visual_has_alpha;
  int red_prec, green_prec, blue_prec, depth;
  int result;

  g_return_val_if_fail (GDK_IS_SCREEN (screen), NULL);
  g_return_val_if_fail (icon_window != None, NULL);

  xdisplay = GDK_SCREEN_XDISPLAY (screen);

  /* We need to determine the visual of the window we are embedding and create
   * the socket in the same visual.
   */

  display = gdk_screen_get_display (screen);
  if (!GDK_IS_X11_DISPLAY (display)) {
    g_warning ("na_tray only works on X11");
    return NULL;
  }
  gdk_x11_display_error_trap_push (display);
  result = XGetWindowAttributes (xdisplay, icon_window,
                                 &window_attributes);
  gdk_x11_display_error_trap_pop_ignored (display);

  if (!result) /* Window already gone */
    return NULL;

  visual = gdk_x11_screen_lookup_visual (screen,
                                         window_attributes.visual->visualid);
  if (!visual) /* Icon window is on another screen? */
    return NULL;

  child = g_object_new (NA_TYPE_TRAY_CHILD, NULL);
  child->icon_window = icon_window;

  gtk_widget_set_visual (GTK_WIDGET (child), visual);

  /* We have alpha if the visual has something other than red, green,
   * and blue */
  gdk_visual_get_red_pixel_details (visual, NULL, NULL, &red_prec);
  gdk_visual_get_green_pixel_details (visual, NULL, NULL, &green_prec);
  gdk_visual_get_blue_pixel_details (visual, NULL, NULL, &blue_prec);
  depth = gdk_visual_get_depth (visual);

  visual_has_alpha = red_prec + blue_prec + green_prec < depth;
  child->has_alpha = (visual_has_alpha &&
                      gdk_display_supports_composite (gdk_screen_get_display (screen)));

  child->composited = child->has_alpha;

  return GTK_WIDGET (child);
}

char *
na_tray_child_get_title (NaTrayChild *child)
{
  char *retval = NULL;
  GdkDisplay *display;
  Atom utf8_string, atom, type;
  int result;
  int format;
  gulong nitems;
  gulong bytes_after;
  gchar *val;

  g_return_val_if_fail (NA_IS_TRAY_CHILD (child), NULL);

  display = gtk_widget_get_display (GTK_WIDGET (child));

  utf8_string = gdk_x11_get_xatom_by_name_for_display (display, "UTF8_STRING");
  atom = gdk_x11_get_xatom_by_name_for_display (display, "_NET_WM_NAME");

  gdk_x11_display_error_trap_push (display);

  result = XGetWindowProperty (GDK_DISPLAY_XDISPLAY (display),
                               child->icon_window,
                               atom,
                               0, G_MAXLONG,
                               False, utf8_string,
                               &type, &format, &nitems,
                               &bytes_after, (guchar **)&val);

  if (gdk_x11_display_error_trap_pop (display) || result != Success)
    return NULL;

  if (type != utf8_string ||
      format != 8 ||
      nitems == 0)
    {
      if (val)
        XFree (val);
      return NULL;
    }

  if (!g_utf8_validate (val, nitems, NULL))
    {
      XFree (val);
      return NULL;
    }

  retval = g_strndup (val, nitems);

  XFree (val);

  return retval;
}

/**
 * na_tray_child_has_alpha;
 * @child: a #NaTrayChild
 *
 * Checks if the child has an ARGB visual and real alpha transparence.
 * (as opposed to faked alpha transparency with an parent-relative
 * background)
 *
 * Return value: %TRUE if the child has an alpha transparency
 */
gboolean
na_tray_child_has_alpha (NaTrayChild *child)
{
  g_return_val_if_fail (NA_IS_TRAY_CHILD (child), FALSE);

  return child->has_alpha;
}

/**
 * na_tray_child_set_composited;
 * @child: a #NaTrayChild
 * @composited: %TRUE if the child's window should be redirected
 *
 * Sets whether the #GdkWindow of the child should be set redirected
 * using gdk_window_set_composited(). By default this is based off of
 * na_tray_child_has_alpha(), but it may be useful to override it in
 * certain circumstances; for example, if the #NaTrayChild is added
 * to a parent window and that parent window is composited against the
 * background.
 */
void
na_tray_child_set_composited (NaTrayChild *child,
                              gboolean     composited)
{
  g_return_if_fail (NA_IS_TRAY_CHILD (child));

  if (child->composited == composited)
    return;

  child->composited = (composited != FALSE);
  if (gtk_widget_get_realized (GTK_WIDGET (child)))
    gdk_window_set_composited (gtk_widget_get_window (GTK_WIDGET (child)),
                               composited);
}

/* If we are faking transparency with a window-relative background, force a
 * redraw of the icon. This should be called if the background changes or if
 * the child is shifted with respect to the background.
 */
void
na_tray_child_force_redraw (gpointer key,
                            gpointer value,
                            gpointer user_data)
{
  (void) value;
  (void) user_data;
  NaTrayChild *child = key;
  GtkWidget *widget = GTK_WIDGET (child);

  if (gtk_widget_get_mapped (widget))
    {
    /* Hiding and showing is the safe way to do it, but can result in more
     * flickering.
     */
    gtk_widget_hide(widget);
    gtk_widget_show_all(widget);
    }
}

/* from libwnck/xutils.c, comes as LGPLv2+ */
static char *
latin1_to_utf8 (const char *latin1)
{
  GString *str;
  const char *p;

  str = g_string_new (NULL);

  p = latin1;
  while (*p)
    {
      g_string_append_unichar (str, (gunichar) *p);
      ++p;
    }

  return g_string_free (str, FALSE);
}

/* derived from libwnck/xutils.c, comes as LGPLv2+ */
static void
_get_wmclass (Display *xdisplay,
              Window   xwindow,
              char   **res_class,
              char   **res_name)
{
  GdkDisplay *display;
  XClassHint ch;

  ch.res_name = NULL;
  ch.res_class = NULL;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);
  XGetClassHint (xdisplay, xwindow, &ch);
  gdk_x11_display_error_trap_pop_ignored (display);

  if (res_class)
    *res_class = NULL;

  if (res_name)
    *res_name = NULL;

  if (ch.res_name)
    {
      if (res_name)
        *res_name = latin1_to_utf8 (ch.res_name);

      XFree (ch.res_name);
    }

  if (ch.res_class)
    {
      if (res_class)
        *res_class = latin1_to_utf8 (ch.res_class);

      XFree (ch.res_class);
    }
}

/**
 * na_tray_child_get_wm_class;
 * @child: a #NaTrayChild
 * @res_name: return location for a string containing the application name of
 * @child, or %NULL
 * @res_class: return location for a string containing the application class of
 * @child, or %NULL
 *
 * Fetches the resource associated with @child.
 */
void
na_tray_child_get_wm_class (NaTrayChild  *child,
                            char        **res_name,
                            char        **res_class)
{
  GdkDisplay *display;

  g_return_if_fail (NA_IS_TRAY_CHILD (child));

  display = gtk_widget_get_display (GTK_WIDGET (child));

  _get_wmclass (GDK_DISPLAY_XDISPLAY (display),
                child->icon_window,
                res_class,
                res_name);
}
