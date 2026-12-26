/*
 * wayland-struts.c: panel-struts.c's strut allocation for Wayland
 *
 * Copyright (C) 2003 Sun Microsystems, Inc.
 * Copyright (C) 2003,2004 Rob Adams
 * Copyright (C) 2012-2026 MATE Developers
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

 * Authors:
 *    Mark McLoughlin <mark@skynet.ie>
 */

#include <config.h>

#ifndef HAVE_WAYLAND
#error file should only be compiled when HAVE_WAYLAND is enabled
#endif

#include <gtk/gtk.h>
#include <gtk-layer-shell.h>

#include "wayland-struts.h"

#include "panel-multimonitor.h"

typedef struct {
    PanelToplevel    *toplevel;

    GdkScreen        *screen;
    int               monitor;

    PanelOrientation  orientation;
    GdkRectangle      geometry;
    int               strut_size;
    int               strut_start;
    int               strut_end;

    GdkRectangle      allocated_geometry;
    int               allocated_strut_size;
    int               allocated_strut_start;
    int               allocated_strut_end;

    gboolean          reserved;
} WaylandStrut;

static GSList *wayland_struts_list = NULL;
static GHashTable *wayland_struts_windows = NULL;

static inline WaylandStrut *
wayland_struts_find_strut (PanelToplevel *toplevel)
{
    GSList *l;

    for (l = wayland_struts_list; l; l = l->next) {
        WaylandStrut *strut = l->data;

        if (strut->toplevel == toplevel)
            break;
    }

    return l ? l->data : NULL;
}

static void
wayland_struts_get_monitor_geometry (int        monitor,
                                     int       *x,
                                     int       *y,
                                     int       *width,
                                     int       *height)
{
    *x      = panel_multimonitor_x      (monitor);
    *y      = panel_multimonitor_y      (monitor);
    *width  = panel_multimonitor_width  (monitor);
    *height = panel_multimonitor_height (monitor);
}

static WaylandStrut *
wayland_struts_intersect (GSList       *struts,
                          GdkRectangle *geometry,
                          int           skip)
{
    GSList *l;
    int     i;

    i = 0;
    for (l = struts; l; l = l->next) {
        WaylandStrut *strut = l->data;
        int         x1, y1, x2, y2;

        x1 = MAX (strut->allocated_geometry.x, geometry->x);
        y1 = MAX (strut->allocated_geometry.y, geometry->y);

        x2 = MIN (strut->allocated_geometry.x + strut->allocated_geometry.width,
              geometry->x + geometry->width);
        y2 = MIN (strut->allocated_geometry.y + strut->allocated_geometry.height,
              geometry->y + geometry->height);

        if (x2 - x1 > 0 && y2 - y1 > 0 && ++i > skip)
            break;
    }

    return l ? l->data : NULL;
}

static int
wayland_struts_allocation_overlapped (WaylandStrut   *strut,
                                      WaylandStrut   *overlap,
                                      GdkRectangle *geometry,
                                      gboolean     *moved_down,
                                      int           skip)
{
    int overlap_x1, overlap_y1, overlap_x2, overlap_y2;

    overlap_x1 = overlap->allocated_geometry.x;
    overlap_y1 = overlap->allocated_geometry.y;
    overlap_x2 = overlap->allocated_geometry.x + overlap->allocated_geometry.width;
    overlap_y2 = overlap->allocated_geometry.y + overlap->allocated_geometry.height;

    if (strut->orientation == overlap->orientation) {
        int old_x, old_y;

        old_x = geometry->x;
        old_y = geometry->y;

        switch (strut->orientation) {
        case PANEL_ORIENTATION_TOP:
            geometry->y = overlap_y2;
            strut->allocated_strut_size += geometry->y - old_y;
            break;
        case PANEL_ORIENTATION_BOTTOM:
            geometry->y = overlap_y1 - geometry->height;
            strut->allocated_strut_size += old_y - geometry->y;
            break;
        case PANEL_ORIENTATION_LEFT:
            geometry->x = overlap_x2;
            strut->allocated_strut_size += geometry->x - old_x;
            break;
        case PANEL_ORIENTATION_RIGHT:
            geometry->x = overlap_x1 - geometry->width;
            strut->allocated_strut_size += old_x - geometry->x;
            break;
        default:
            g_assert_not_reached ();
            break;
        }
    } else {
        if (strut->orientation & PANEL_HORIZONTAL_MASK ||
            overlap->orientation & PANEL_VERTICAL_MASK)
            return ++skip;

        switch (overlap->orientation) {
        case PANEL_ORIENTATION_TOP:
            geometry->y = overlap_y2;
            *moved_down = TRUE;
            break;
        case PANEL_ORIENTATION_BOTTOM:
            if (!*moved_down)
                geometry->y = overlap_y1 - geometry->height;
            else if (overlap_y1 > geometry->y)
                geometry->height = overlap_y1 - geometry->y;
            else
                return ++skip;
            break;
        default:
            g_assert_not_reached ();
            break;
        }

        strut->allocated_strut_start = geometry->y;
        strut->allocated_strut_end   = geometry->y + geometry->height - 1;
    }

    return skip;
}

static gboolean
wayland_struts_allocate_struts (PanelToplevel *toplevel,
                                GdkScreen     *screen,
                                int            monitor)
{
    GSList   *allocated = NULL;
    GSList   *l;
    gboolean  toplevel_changed = FALSE;

    for (l = wayland_struts_list; l; l = l->next) {
        WaylandStrut   *strut = l->data;
        WaylandStrut   *overlap;
        GdkRectangle  geometry;
        int           monitor_x, monitor_y;
        int           monitor_width, monitor_height;
        gboolean      moved_down;
        int           skip;

        if (strut->screen != screen || strut->monitor != monitor)
            continue;

        wayland_struts_get_monitor_geometry (strut->monitor,
                                           &monitor_x, &monitor_y,
                                           &monitor_width, &monitor_height);

        strut->allocated_strut_size  = strut->strut_size;
        strut->allocated_strut_start = strut->strut_start;
        strut->allocated_strut_end   = strut->strut_end;

        geometry = strut->geometry;

        moved_down = FALSE;
        skip = 0;
        while ((overlap = wayland_struts_intersect (allocated, &geometry, skip)))
            skip = wayland_struts_allocation_overlapped (
                strut, overlap, &geometry, &moved_down, skip);

        if (strut->orientation & PANEL_VERTICAL_MASK) {
            if (geometry.y < monitor_y) {
                geometry.height = geometry.y + geometry.height - monitor_y;
                geometry.y      = monitor_y;
            }

            if (geometry.y + geometry.height > monitor_y + monitor_height)
                geometry.height = monitor_y + monitor_height - geometry.y;
        }

        if (strut->allocated_geometry.x      != geometry.x     ||
            strut->allocated_geometry.y      != geometry.y     ||
            strut->allocated_geometry.width  != geometry.width ||
            strut->allocated_geometry.height != geometry.height) {
            strut->allocated_geometry = geometry;

            if (strut->toplevel == toplevel)
                toplevel_changed = TRUE;
            else
                gtk_widget_queue_resize (GTK_WIDGET (strut->toplevel));
        }

        allocated = g_slist_append (allocated, strut);
    }

    g_slist_free (allocated);

    return toplevel_changed;
}

static int
wayland_struts_edge_index (PanelOrientation orientation)
{
    switch (orientation) {
    case PANEL_ORIENTATION_TOP:
        return 0;
    case PANEL_ORIENTATION_BOTTOM:
        return 1;
    case PANEL_ORIENTATION_LEFT:
        return 2;
    case PANEL_ORIENTATION_RIGHT:
        return 3;
    default:
        g_assert_not_reached ();
        return 0;
    }
}

static gboolean
wayland_struts_window_draw (GtkWidget *widget,
                            cairo_t   *cr)
{
    cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint (cr);
    return TRUE;
}

static void
wayland_struts_window_realize (GtkWidget *widget)
{
    cairo_region_t *region = cairo_region_create ();

    gdk_window_input_shape_combine_region (gtk_widget_get_window (widget), region, 0, 0);
    cairo_region_destroy (region);
}

static GtkWindow *
wayland_struts_window_new (GdkMonitor *monitor,
                           int         edge_index)
{
    static const GtkLayerShellEdge edges[] = {
        GTK_LAYER_SHELL_EDGE_TOP,
        GTK_LAYER_SHELL_EDGE_BOTTOM,
        GTK_LAYER_SHELL_EDGE_LEFT,
        GTK_LAYER_SHELL_EDGE_RIGHT,
    };
    GtkWindow *window;
    GdkScreen *screen;

    window = GTK_WINDOW (gtk_window_new (GTK_WINDOW_TOPLEVEL));
    gtk_window_set_title (window, "MatePanelStrut");
    gtk_window_set_decorated (window, FALSE);
    gtk_window_set_accept_focus (window, FALSE);
    gtk_widget_set_app_paintable (GTK_WIDGET (window), TRUE);
    gtk_widget_set_size_request (GTK_WIDGET (window), 1, 1);

    screen = gtk_widget_get_screen (GTK_WIDGET (window));
    if (gdk_screen_get_rgba_visual (screen))
        gtk_widget_set_visual (GTK_WIDGET (window), gdk_screen_get_rgba_visual (screen));

    gtk_layer_init_for_window (window);
    gtk_layer_set_layer (window, GTK_LAYER_SHELL_LAYER_BOTTOM);
    gtk_layer_set_namespace (window, "panel-strut");
    gtk_layer_set_keyboard_interactivity (window, FALSE);
    gtk_layer_set_monitor (window, monitor);
    gtk_layer_set_anchor (window, edges[edge_index], TRUE);

    g_signal_connect (window, "draw", G_CALLBACK (wayland_struts_window_draw), NULL);
    g_signal_connect_after (window, "realize", G_CALLBACK (wayland_struts_window_realize), NULL);

    return window;
}

static void
wayland_struts_windows_free (gpointer data)
{
    GtkWidget **windows = data;

    for (int i = 0; i < 4; i++)
        if (windows[i] != NULL)
            gtk_widget_destroy (windows[i]);
    g_free (windows);
}

static void
wayland_struts_monitor_removed (GdkDisplay *display,
                                GdkMonitor *monitor)
{
    g_hash_table_remove (wayland_struts_windows, monitor);
}

static void
wayland_struts_sync (void)
{
    GdkDisplay *display = gdk_display_get_default ();
    int         n_monitors = gdk_display_get_n_monitors (display);
    GSList     *l;

    if (wayland_struts_windows == NULL) {
        wayland_struts_windows = g_hash_table_new_full (NULL, NULL, NULL,
                                                        wayland_struts_windows_free);
        g_signal_connect (display, "monitor-removed",
                          G_CALLBACK (wayland_struts_monitor_removed), NULL);
    }

    for (int m = 0; m < n_monitors; m++) {
        GdkMonitor *monitor = gdk_display_get_monitor (display, m);
        GtkWidget **windows;
        int         sizes[4] = { 0, 0, 0, 0 };

        for (l = wayland_struts_list; l; l = l->next) {
            WaylandStrut *strut = l->data;
            int           edge;

            if (!strut->reserved ||
                panel_multimonitor_get_gdk_monitor (strut->monitor) != monitor)
                continue;

            edge = wayland_struts_edge_index (strut->orientation);
            sizes[edge] = MAX (sizes[edge], strut->allocated_strut_size);
        }

        windows = g_hash_table_lookup (wayland_struts_windows, monitor);
        if (windows == NULL) {
            if (sizes[0] == 0 && sizes[1] == 0 && sizes[2] == 0 && sizes[3] == 0)
                continue;
            windows = g_new0 (GtkWidget *, 4);
            g_hash_table_insert (wayland_struts_windows, monitor, windows);
        }

        for (int edge = 0; edge < 4; edge++) {
            if (sizes[edge] > 0) {
                if (windows[edge] == NULL)
                    windows[edge] = GTK_WIDGET (wayland_struts_window_new (monitor, edge));
                gtk_layer_set_exclusive_zone (GTK_WINDOW (windows[edge]), sizes[edge]);
                gtk_widget_show (windows[edge]);
            } else if (windows[edge] != NULL) {
                gtk_widget_hide (windows[edge]);
            }
        }
    }
}

static inline int
orientation_to_order (PanelOrientation orientation)
{
    switch (orientation) {
    case PANEL_ORIENTATION_TOP:
        return 1;
    case PANEL_ORIENTATION_BOTTOM:
        return 2;
    case PANEL_ORIENTATION_LEFT:
        return 3;
    case PANEL_ORIENTATION_RIGHT:
        return 4;
    default:
        g_assert_not_reached ();
        return -1;
    }
}

static inline int
get_toplevel_depth (PanelToplevel *toplevel)
{
    int depth = 0;

    while ((toplevel = panel_toplevel_get_attach_toplevel (toplevel)))
        depth++;

    return depth;
}

/* Sort in order of
 *   1) monitor
 *   2) depth (for drawers)
 *   3) top, bottom, left, right
 *   4) strut_start ascending
 *   5) strut_end descending
 */
static int
wayland_struts_compare (const WaylandStrut *s1,
                        const WaylandStrut *s2)
{
    int s1_depth;
    int s2_depth;

    if (s1->monitor != s2->monitor)
        return s1->monitor - s2->monitor;

    s1_depth = get_toplevel_depth (s1->toplevel);
    s2_depth = get_toplevel_depth (s2->toplevel);
    if (s1_depth != s2_depth)
        return s2_depth - s1_depth;

    if (s1->orientation != s2->orientation)
        return orientation_to_order (s1->orientation) -
            orientation_to_order (s2->orientation);

    if (s1->strut_start != s2->strut_start)
        return s1->strut_start - s2->strut_start;

    if (s1->strut_end != s2->strut_end)
        return s2->strut_end - s1->strut_end;

    return 0;
}

gboolean
wayland_struts_register_strut (PanelToplevel    *toplevel,
                               GdkScreen        *screen,
                               int               monitor,
                               PanelOrientation  orientation,
                               int               strut_size,
                               int               strut_start,
                               int               strut_end)
{
    WaylandStrut *strut;
    gboolean      new_strut = FALSE;
    gboolean    changed;
    int         monitor_x, monitor_y, monitor_width, monitor_height;

    if (!(strut = wayland_struts_find_strut (toplevel))) {
        strut = g_new0 (WaylandStrut, 1);
        new_strut = TRUE;

    } else if (strut->toplevel    == toplevel    &&
               strut->orientation == orientation &&
               strut->screen      == screen      &&
               strut->monitor     == monitor     &&
               strut->strut_size  == strut_size  &&
               strut->strut_start == strut_start &&
               strut->strut_end   == strut_end) {
        /* The windows go with their monitor, and it can come back the same. */
        wayland_struts_sync ();
        return FALSE;
    }

    strut->toplevel    = toplevel;
    strut->orientation = orientation;
    strut->screen      = screen;
    strut->monitor     = monitor;
    strut->strut_size  = strut_size;
    strut->strut_start = strut_start;
    strut->strut_end   = strut_end;

    wayland_struts_get_monitor_geometry (monitor,
                                       &monitor_x, &monitor_y,
                                       &monitor_width, &monitor_height);

    switch (strut->orientation) {
    case PANEL_ORIENTATION_TOP:
        strut->geometry.x      = strut->strut_start;
        strut->geometry.y      = monitor_y;
        strut->geometry.width  = strut->strut_end - strut->strut_start + 1;
        strut->geometry.height = strut->strut_size;
        break;
    case PANEL_ORIENTATION_BOTTOM:
        strut->geometry.x      = strut->strut_start;
        strut->geometry.y      = monitor_y + monitor_height - strut->strut_size;
        strut->geometry.width  = strut->strut_end - strut->strut_start + 1;
        strut->geometry.height = strut->strut_size;
        break;
    case PANEL_ORIENTATION_LEFT:
        strut->geometry.x      = monitor_x;
        strut->geometry.y      = strut->strut_start;
        strut->geometry.width  = strut->strut_size;
        strut->geometry.height = strut->strut_end - strut->strut_start + 1;
        break;
    case PANEL_ORIENTATION_RIGHT:
        strut->geometry.x      = monitor_x + monitor_width - strut->strut_size;
        strut->geometry.y      = strut->strut_start;
        strut->geometry.width  = strut->strut_size;
        strut->geometry.height = strut->strut_end - strut->strut_start + 1;
        break;
    }

    if (new_strut)
        wayland_struts_list = g_slist_append (wayland_struts_list, strut);

    wayland_struts_list = g_slist_sort (wayland_struts_list,
                                      (GCompareFunc) wayland_struts_compare);

    changed = wayland_struts_allocate_struts (toplevel, screen, monitor);
    wayland_struts_sync ();

    return changed;
}

void
wayland_struts_unregister_strut (PanelToplevel *toplevel)
{
    WaylandStrut *strut;
    GdkScreen  *screen;
    int         monitor;

    if (!(strut = wayland_struts_find_strut (toplevel)))
        return;

    screen  = strut->screen;
    monitor = strut->monitor;

    wayland_struts_list = g_slist_remove (wayland_struts_list, strut);
    g_free (strut);

    wayland_struts_allocate_struts (toplevel, screen, monitor);
    wayland_struts_sync ();
}

void
wayland_struts_set_reserved (PanelToplevel *toplevel,
                             gboolean       reserved)
{
    WaylandStrut *strut;

    if (!(strut = wayland_struts_find_strut (toplevel)))
        return;

    reserved = reserved != FALSE;
    if (strut->reserved == reserved)
        return;

    strut->reserved = reserved;
    wayland_struts_sync ();
}

gboolean
wayland_struts_update_toplevel_geometry (PanelToplevel *toplevel,
                                         int           *x,
                                         int           *y,
                                         int           *width,
                                         int           *height)
{
    WaylandStrut *strut;

    g_return_val_if_fail (x != NULL, FALSE);
    g_return_val_if_fail (y != NULL, FALSE);

    if (!(strut = wayland_struts_find_strut (toplevel)))
        return FALSE;

    *x += strut->allocated_geometry.x - strut->geometry.x;
    *y += strut->allocated_geometry.y - strut->geometry.y;

    if (width != NULL && *width != -1)
        *width  += strut->allocated_geometry.width  - strut->geometry.width;
    if (height != NULL && *height != -1)
        *height += strut->allocated_geometry.height - strut->geometry.height;

    return TRUE;
}
