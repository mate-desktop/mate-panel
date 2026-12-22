/*
 * wayland-struts.h: panel-struts.c's strut allocation for Wayland
 *
 * Copyright (C) 2003 Sun Microsystems, Inc.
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
 */

#ifndef __WAYLAND_STRUTS_H__
#define __WAYLAND_STRUTS_H__

#ifndef HAVE_WAYLAND
#error file should only be included when HAVE_WAYLAND is enabled
#endif

#include <glib.h>
#include "panel-toplevel.h"

G_BEGIN_DECLS

gboolean wayland_struts_register_strut           (PanelToplevel    *toplevel,
                                                  GdkScreen        *screen,
                                                  int               monitor,
                                                  PanelOrientation  orientation,
                                                  int               strut_size,
                                                  int               strut_start,
                                                  int               strut_end);

void     wayland_struts_unregister_strut         (PanelToplevel    *toplevel);

void     wayland_struts_set_reserved             (PanelToplevel    *toplevel,
                                                  gboolean          reserved);

gboolean wayland_struts_update_toplevel_geometry (PanelToplevel    *toplevel,
                                                  int              *x,
                                                  int              *y,
                                                  int              *w,
                                                  int              *h);

G_END_DECLS

#endif /* __WAYLAND_STRUTS_H__ */
