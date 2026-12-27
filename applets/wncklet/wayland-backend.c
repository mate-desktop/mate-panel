/* Wncklet applet Wayland backend */

/*
 * Copyright (C) 2019 William Wold
 * Copyright (C) 2026 Aleksey Samoilov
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

#ifndef HAVE_WAYLAND
#error file should only be compiled when HAVE_WAYLAND is enabled
#endif

#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <gdk/gdkwayland.h>
#include <libxfce4windowing/libxfce4windowing.h>

#include "wayland-backend.h"
#ifdef HAVE_WAYLAND_PREVIEWS
#include "wayland-preview.h"
#endif

/*shorter than wnck-tasklist due to common use of larger fonts*/
#define TASKLIST_TEXT_MAX_WIDTH 16

/* hovering a foreign drag over a button activates its window after this
 * delay, same as libwnck */
#define TASKLIST_DRAG_ACTIVATE_TIMEOUT 1000

/* On Wayland there is no window XID, the XfwWindow pointer is used to
 * identify a window in the drag-and-drop payload */
#define wayland_task_window_get_wid(window) ((gulong) (window))

#define TASKLIST_MAX_BUTTON_SIZE 32
#define TASKLIST_ICON_PADDING 4
#define TASKLIST_MIN_LIST_SIZE 20

/*In the future this could be changable from the panel-prefs dialog*/
static const int max_button_width = 180;
static const int icon_size = 16;
int full_button_width;
static guint buttons, tasklist_width;

typedef struct
{
	GtkWidget *menu;
	GtkWidget *minimize;
	GtkWidget *maximize;
	GtkWidget *shade;
	GtkWidget *move;
	GtkWidget *resize;
	GtkWidget *on_top;
	GtkWidget *stick;
	GtkWidget *unstick;
	GtkWidget *move_left;
	GtkWidget *move_right;
	GtkWidget *move_up;
	GtkWidget *move_down;
	GtkWidget *move_other;
	GtkWidget *close;
	GtkWidget *close_all;
} ContextMenu;

typedef struct _GroupTask GroupTask;

typedef struct
{
	GtkWidget *list;
	GtkWidget *outer_box;
	ContextMenu *context_menu;
	XfwScreen *screen;
	GList *tasks;
	gboolean scroll_enabled;
	gboolean middle_click_close;
	gboolean show_labels;
	WaylandTasklistGroupingType grouping;
	gboolean auto_grouping;
	gboolean auto_grouping_applied;
	guint auto_grouping_idle;
	gboolean rebuilding;
	GHashTable *apps;
	GHashTable *window_to_group;
#ifdef HAVE_WAYLAND_PREVIEWS
	WaylandPreview *preview;
#endif
} TasklistManager;

typedef struct
{
	GtkWidget *button;
	GtkWidget *icon;
	GtkWidget *label;
	XfwWindow *window;
	gulong state_changed_id;
	gulong name_changed_id;
	gulong icon_changed_id;
	gboolean active;
	gboolean maximized;
	gboolean minimized;
	gboolean fullscreen;
	gboolean urgent;
	TasklistManager *tasklist;
	GroupTask *group;
	gulong application_changed_id;
	gint natural_width;
	guint drag_activate_timeout;
	guint32 drag_activate_time;
} ToplevelTask;

struct _GroupTask
{
	TasklistManager *tasklist;
	XfwApplication *app;
	GtkWidget *button;
	GtkWidget *box;
	GtkWidget *icon;
	GtkWidget *label;
	GtkWidget *counter_label;
	GList *members;
	guint n_windows;
	gboolean active;
	gboolean minimized;
	gboolean urgent;
};

static const char *tasklist_manager_key = "tasklist_manager";
static const char *toplevel_task_key = "toplevel_task";
static const char *group_task_key = "group_task";

static GtkTargetEntry source_targets[] =
{
	{ "application/x-wnck-window-id", 0, 0 }
};

static ToplevelTask *toplevel_task_new (TasklistManager *tasklist, XfwWindow *window);
static void tasklist_watch_button (TasklistManager *tasklist, GtkWidget *button);
static gboolean tasklist_scroll_event (GtkWidget *widget, GdkEventScroll *event, TasklistManager *tasklist);
static void group_task_update (GroupTask *group);
static void group_task_update_name (GroupTask *group);
static void group_task_update_name_for (GroupTask *group, ToplevelTask *task);
static void group_task_add_window (GroupTask *group, ToplevelTask *task);
static void group_task_remove_window (GroupTask *group, ToplevelTask *task);
static void tasklist_assign_to_group (TasklistManager *tasklist, ToplevelTask *task);
static void group_task_child_state_changed (GroupTask *group);
static void tasklist_rebuild (TasklistManager *tasklist);

static void
update_task_state (ToplevelTask *task)
{
	XfwWindowState state;

	if (!task || !task->window)
		return;

	state = xfw_window_get_state (task->window);
	task->active = (state & XFW_WINDOW_STATE_ACTIVE) != 0;
	task->maximized = (state & XFW_WINDOW_STATE_MAXIMIZED) != 0;
	task->minimized = (state & XFW_WINDOW_STATE_MINIMIZED) != 0;
	task->fullscreen = (state & XFW_WINDOW_STATE_FULLSCREEN) != 0;
	task->urgent = (state & XFW_WINDOW_STATE_URGENT) != 0;

	if (task->button)
	{
		if (task->urgent)
			gtk_style_context_add_class (gtk_widget_get_style_context (task->button), "urgent");
		else
			gtk_style_context_remove_class (gtk_widget_get_style_context (task->button), "urgent");

		gtk_button_set_relief (GTK_BUTTON (task->button),
				       task->active ? GTK_RELIEF_NORMAL : GTK_RELIEF_NONE);
	}

	if (task->group)
		group_task_child_state_changed (task->group);
}

typedef struct
{
	GtkBox parent;
	int    n_rows;
	int    n_cols;
	guint  relayout_idle;
} WaylandTasklistBox;

typedef struct
{
	GtkBoxClass parent_class;
} WaylandTasklistBoxClass;

static GType wayland_tasklist_box_get_type (void);

G_DEFINE_TYPE (WaylandTasklistBox, wayland_tasklist_box, GTK_TYPE_BOX)

#define WAYLAND_TASKLIST_BOX(obj) (G_TYPE_CHECK_INSTANCE_CAST ((obj), wayland_tasklist_box_get_type (), WaylandTasklistBox))

static gboolean
wayland_tasklist_box_is_horizontal (GtkWidget *widget)
{
	return gtk_orientable_get_orientation (GTK_ORIENTABLE (widget)) == GTK_ORIENTATION_HORIZONTAL;
}

static int
wayland_tasklist_box_measure (GtkWidget *widget,
			      int       *max_min_width,
			      int       *max_width,
			      int       *max_height)
{
	GList *children, *l;
	int n_buttons = 0;

	*max_min_width = 1;
	*max_width = 1;
	*max_height = 1;

	children = gtk_container_get_children (GTK_CONTAINER (widget));
	for (l = children; l != NULL; l = l->next)
	{
		GtkRequisition min_req, nat_req;

		if (!gtk_widget_get_visible (l->data))
			continue;

		gtk_widget_get_preferred_size (l->data, &min_req, &nat_req);
		*max_min_width = MAX (*max_min_width, min_req.width);
		*max_width = MAX (*max_width, nat_req.width);
		*max_height = MAX (*max_height, min_req.height);
		n_buttons++;
	}
	g_list_free (children);

	return n_buttons;
}

/* libwnck's get_layout () */
static void
wayland_tasklist_box_get_layout (GtkOrientation  orientation,
				 int             for_size,
				 int             max_size,
				 int             n_buttons,
				 int            *n_cols_out,
				 int            *n_rows_out)
{
	int n_cols, n_rows;

	if (orientation == GTK_ORIENTATION_HORIZONTAL)
	{
		n_rows = for_size / max_size;
		n_rows = MIN (n_rows, n_buttons);
		n_rows = MAX (n_rows, 1);
		n_cols = (n_buttons + n_rows - 1) / n_rows;
		n_cols = MAX (n_cols, 1);
	}
	else
	{
		n_cols = for_size / max_size;
		n_cols = MIN (n_cols, n_buttons);
		n_cols = MAX (n_cols, 1);
		n_rows = (n_buttons + n_cols - 1) / n_cols;
		n_rows = MAX (n_rows, 1);
	}

	*n_cols_out = n_cols;
	*n_rows_out = n_rows;
}

static int
wayland_tasklist_box_layout (GtkWidget *widget,
			     int        width,
			     int        height,
			     int       *max_min_width,
			     int       *max_width,
			     int       *max_height,
			     int       *n_cols,
			     int       *n_rows)
{
	int n_buttons;

	n_buttons = wayland_tasklist_box_measure (widget, max_min_width, max_width, max_height);

	if (wayland_tasklist_box_is_horizontal (widget))
		wayland_tasklist_box_get_layout (GTK_ORIENTATION_HORIZONTAL, height, *max_height,
						 n_buttons, n_cols, n_rows);
	else
		wayland_tasklist_box_get_layout (GTK_ORIENTATION_VERTICAL, width, *max_width,
						 n_buttons, n_cols, n_rows);

	return n_buttons;
}

static gboolean
wayland_tasklist_box_is_grid (GtkWidget *widget,
			      int       *max_min_width,
			      int       *max_width,
			      int       *max_height,
			      int       *n_cols,
			      int       *n_rows)
{
	int n_buttons;

	n_buttons = wayland_tasklist_box_layout (widget,
						 gtk_widget_get_allocated_width (widget),
						 gtk_widget_get_allocated_height (widget),
						 max_min_width, max_width, max_height,
						 n_cols, n_rows);

	return n_buttons > 0 &&
	       (wayland_tasklist_box_is_horizontal (widget) ? *n_rows > 1 : *n_cols > 1);
}

static void
wayland_tasklist_box_get_preferred_width (GtkWidget *widget,
					  int       *minimum,
					  int       *natural)
{
	int max_min_width, max_width, max_height, n_cols, n_rows;

	if (wayland_tasklist_box_is_horizontal (widget) &&
	    wayland_tasklist_box_is_grid (widget, &max_min_width, &max_width, &max_height, &n_cols, &n_rows)) {
		*minimum = MIN (n_cols * max_min_width, TASKLIST_MIN_LIST_SIZE);
		*natural = n_cols * max_width;
		return;
	}

	GTK_WIDGET_CLASS (wayland_tasklist_box_parent_class)->get_preferred_width (widget, minimum, natural);
	*minimum = MIN (*minimum, TASKLIST_MIN_LIST_SIZE);
}

static void
wayland_tasklist_box_get_preferred_width_for_height (GtkWidget *widget,
						     int        height,
						     int       *minimum,
						     int       *natural)
{
	wayland_tasklist_box_get_preferred_width (widget, minimum, natural);
}

static void
wayland_tasklist_box_get_preferred_height (GtkWidget *widget,
					   int       *minimum,
					   int       *natural)
{
	int max_min_width, max_width, max_height, n_cols, n_rows;

	if (!wayland_tasklist_box_is_horizontal (widget) &&
	    wayland_tasklist_box_is_grid (widget, &max_min_width, &max_width, &max_height, &n_cols, &n_rows)) {
		*minimum = MIN (max_height, TASKLIST_MIN_LIST_SIZE);
		*natural = n_rows * max_height;
		return;
	}

	GTK_WIDGET_CLASS (wayland_tasklist_box_parent_class)->get_preferred_height (widget, minimum, natural);
	*minimum = MIN (*minimum, TASKLIST_MIN_LIST_SIZE);
}

static void
wayland_tasklist_box_get_preferred_height_for_width (GtkWidget *widget,
						     int        width,
						     int       *minimum,
						     int       *natural)
{
	wayland_tasklist_box_get_preferred_height (widget, minimum, natural);
}

static gboolean
wayland_tasklist_box_relayout (gpointer data)
{
	WaylandTasklistBox *box = data;

	box->relayout_idle = 0;
	gtk_widget_queue_resize (GTK_WIDGET (box));

	return G_SOURCE_REMOVE;
}

/* libwnck's wnck_tasklist_size_allocate (): column-major grid */
static void
wayland_tasklist_box_size_allocate (GtkWidget     *widget,
				    GtkAllocation *allocation)
{
	WaylandTasklistBox *box = WAYLAND_TASKLIST_BOX (widget);
	int max_min_width, max_width, max_height, n_cols, n_rows;
	GList *children, *l;
	int i;

	GTK_WIDGET_CLASS (wayland_tasklist_box_parent_class)->size_allocate (widget, allocation);

	wayland_tasklist_box_layout (widget, allocation->width, allocation->height,
				     &max_min_width, &max_width, &max_height, &n_cols, &n_rows);

	if ((n_cols != box->n_cols || n_rows != box->n_rows) && box->relayout_idle == 0)
		box->relayout_idle = g_idle_add (wayland_tasklist_box_relayout, box);
	box->n_cols = n_cols;
	box->n_rows = n_rows;

	if ((wayland_tasklist_box_is_horizontal (widget) ? n_rows : n_cols) <= 1)
		return;

	i = 0;
	children = gtk_container_get_children (GTK_CONTAINER (widget));
	for (l = children; l != NULL; l = l->next)
	{
		GtkAllocation child_allocation;
		int row = i % n_rows;
		int col = i / n_rows;

		if (!gtk_widget_get_visible (l->data))
			continue;

		if (gtk_widget_get_direction (widget) == GTK_TEXT_DIR_RTL)
			col = n_cols - col - 1;

		child_allocation.x = allocation->width * col / n_cols;
		child_allocation.y = allocation->height * row / n_rows;
		child_allocation.width = allocation->width * (col + 1) / n_cols - child_allocation.x;
		child_allocation.height = allocation->height * (row + 1) / n_rows - child_allocation.y;
		child_allocation.x += allocation->x;
		child_allocation.y += allocation->y;

		gtk_widget_size_allocate (l->data, &child_allocation);
		i++;
	}
	g_list_free (children);

	gtk_widget_set_clip (widget, allocation);
}

static void
wayland_tasklist_box_finalize (GObject *object)
{
	WaylandTasklistBox *box = WAYLAND_TASKLIST_BOX (object);

	if (box->relayout_idle != 0)
		g_source_remove (box->relayout_idle);

	G_OBJECT_CLASS (wayland_tasklist_box_parent_class)->finalize (object);
}

static void
wayland_tasklist_box_class_init (WaylandTasklistBoxClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->finalize = wayland_tasklist_box_finalize;
	widget_class->get_preferred_width = wayland_tasklist_box_get_preferred_width;
	widget_class->get_preferred_width_for_height = wayland_tasklist_box_get_preferred_width_for_height;
	widget_class->get_preferred_height = wayland_tasklist_box_get_preferred_height;
	widget_class->get_preferred_height_for_width = wayland_tasklist_box_get_preferred_height_for_width;
	widget_class->size_allocate = wayland_tasklist_box_size_allocate;
}

static void
wayland_tasklist_box_init (WaylandTasklistBox *box)
{
	box->n_rows = 1;
	box->n_cols = 1;
}

/* the buttons a row of the list has to hold */
static int
wayland_tasklist_box_columns (GtkWidget *widget,
			      int        n_buttons)
{
	WaylandTasklistBox *box = WAYLAND_TASKLIST_BOX (widget);

	if (!wayland_tasklist_box_is_horizontal (widget) || box->n_rows <= 1)
		return n_buttons;

	return MAX (1, (n_buttons + box->n_rows - 1) / box->n_rows);
}

static gint
tasklist_button_size (TasklistManager *tasklist)
{
	gboolean vertical = gtk_orientable_get_orientation (GTK_ORIENTABLE (tasklist->outer_box)) == GTK_ORIENTATION_VERTICAL;

	return MAX (1, vertical ? gtk_widget_get_allocated_width (tasklist->list)
				 : gtk_widget_get_allocated_height (tasklist->list));
}

static gint
tasklist_icon_pixel_size (TasklistManager *tasklist)
{
	gint size = tasklist_button_size (tasklist);
	gint rows = 1, menu_icon_size, icon_size;

	gtk_icon_size_lookup (GTK_ICON_SIZE_MENU, &menu_icon_size, NULL);
	if (tasklist->show_labels)
		rows = MAX (1, size / TASKLIST_MAX_BUTTON_SIZE);
	icon_size = MAX (menu_icon_size, 1);
	icon_size = MIN (icon_size, size / rows - TASKLIST_ICON_PADDING);

	return MAX (icon_size, 1);
}

static void
tasklist_update_icon_sizes (TasklistManager *tasklist)
{
	GHashTableIter iter;
	gpointer key, value;
	gint size = tasklist_icon_pixel_size (tasklist);
	GList *l;

	for (l = tasklist->tasks; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (task && task->icon &&
		    gtk_image_get_pixel_size (GTK_IMAGE (task->icon)) != size)
			gtk_image_set_pixel_size (GTK_IMAGE (task->icon), size);
	}

	g_hash_table_iter_init (&iter, tasklist->apps);
	while (g_hash_table_iter_next (&iter, &key, &value))
	{
		GroupTask *group = value;

		if (group && group->icon &&
		    gtk_image_get_pixel_size (GTK_IMAGE (group->icon)) != size)
			gtk_image_set_pixel_size (GTK_IMAGE (group->icon), size);
	}
}

static void
adjust_buttons (GtkContainer *tasklist_list, int button_space, int buttons, ToplevelTask *task)
{
	GtkWidget *button;
	TasklistManager *tasklist;
	GList *children, *first, *l;
	GroupTask *group;
	ToplevelTask *child_task;
	gboolean show_labels;
	gint labeled_width;

	tasklist = task ? task->tasklist : NULL;
	if (!tasklist)
	{
		first = gtk_container_get_children (tasklist_list);
		if (first != NULL)
		{
			child_task = g_object_get_data (G_OBJECT (first->data), toplevel_task_key);
			group = g_object_get_data (G_OBJECT (first->data), group_task_key);
			if (child_task)
				tasklist = child_task->tasklist;
			else if (group)
				tasklist = group->tasklist;
			g_list_free (first);
		}
	}

	show_labels = tasklist == NULL || tasklist->show_labels;

	if (!show_labels)
	{
		if (task)
		{
			gtk_widget_set_size_request (task->button, tasklist_button_size (tasklist), -1);
			gtk_widget_show (task->icon);
			gtk_widget_hide (task->label);
		}

		children = gtk_container_get_children (tasklist_list);
		while (children != NULL)
		{
			button = GTK_WIDGET (children->data);
			group = g_object_get_data (G_OBJECT (button), group_task_key);
			child_task = g_object_get_data (G_OBJECT (button), toplevel_task_key);

			if (!gtk_widget_get_visible (button) && (group || (child_task && child_task->group)))
			{
				children = children->next;
				continue;
			}

			gtk_widget_set_size_request (button, tasklist_button_size (tasklist), -1);
			if (child_task)
			{
				gtk_widget_show (child_task->icon);
				gtk_widget_hide (child_task->label);
			}
			if (group)
			{
				gtk_widget_show (group->icon);
				gtk_widget_hide (group->label);
				gtk_widget_show (group->counter_label);
			}
			children = children->next;
		}
		g_list_free (children);
		return;
	}

	children = gtk_container_get_children (tasklist_list);
	labeled_width = 1;
	for (l = children; l != NULL; l = l->next)
	{
		GtkRequisition min_req, nat_req;

		if (!gtk_widget_get_visible (l->data))
			continue;

		gtk_widget_set_size_request (l->data, -1, -1);
		gtk_widget_get_preferred_size (l->data, &min_req, &nat_req);
		labeled_width = MIN (nat_req.width, max_button_width);
		break;
	}
	g_list_free (children);

	if (task)
	{
		gtk_widget_set_size_request (task->button, labeled_width, -1);
		gtk_widget_show (task->icon);
		gtk_widget_show (task->label);
	}

	children = gtk_container_get_children (tasklist_list);
	while (children != NULL)
	{
		button = GTK_WIDGET (children->data);
		group = g_object_get_data (G_OBJECT (button), group_task_key);
		child_task = g_object_get_data (G_OBJECT (button), toplevel_task_key);

		if (!gtk_widget_get_visible (button) && (group || (child_task && child_task->group)))
		{
			children = children->next;
			continue;
		}

		gtk_widget_set_size_request (button, labeled_width, -1);
		if (child_task)
		{
			gtk_widget_show (child_task->icon);
			gtk_widget_show (child_task->label);
		}
		if (group)
		{
			gtk_widget_show (group->icon);
			gtk_widget_show (group->label);
			gtk_widget_show (group->counter_label);
		}
		children = children->next;
	}
	g_list_free (children);
}

static void
window_state_changed (XfwWindow *window, XfwWindowState changed_mask, XfwWindowState new_state, gpointer user_data)
{
	ToplevelTask *task = user_data;
	update_task_state (task);
}

static void
window_name_changed (XfwWindow *window, ToplevelTask *task)
{
	if (task->label)
		gtk_label_set_label (GTK_LABEL (task->label), xfw_window_get_name (window));

	/* keep the group button (showing the active window's title) in sync */
	if (task->group)
		group_task_update_name (task->group);
}

static void
update_task_icon (ToplevelTask *task)
{
	GIcon *icon = NULL;
	XfwApplication *app;
	gint width;

	if (!task || !task->window || !task->icon)
		return;

	app = xfw_window_get_application (task->window);
	if (app != NULL)
		icon = xfw_application_get_gicon (app);
	if (icon == NULL)
		icon = xfw_window_get_gicon (task->window);

	if (icon != NULL)
		gtk_image_set_from_gicon (GTK_IMAGE (task->icon), icon, GTK_ICON_SIZE_MENU);
	else
		gtk_image_set_from_icon_name (GTK_IMAGE (task->icon), "unknown", GTK_ICON_SIZE_MENU);

	width = tasklist_icon_pixel_size (task->tasklist);
	gtk_image_set_pixel_size (GTK_IMAGE (task->icon), width);
}

static void
window_icon_changed (XfwWindow *window, ToplevelTask *task)
{
	update_task_icon (task);
}

static GIcon *
window_gicon (XfwWindow *window)
{
	GIcon *icon = NULL;
	XfwApplication *app;

	if (!window)
		return NULL;

	app = xfw_window_get_application (window);
	if (app != NULL)
		icon = xfw_application_get_gicon (app);
	if (icon == NULL)
		icon = xfw_window_get_gicon (window);

	return icon;
}

static void
group_menu_window_activate (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = user_data;

	if (task && task->window)
		xfw_window_activate (task->window, NULL, 0, NULL);
}

static void
group_task_update_name (GroupTask *group)
{
	XfwWindow *active;
	GList *l;
	const gchar *name = NULL;

	if (!group || !group->label)
		return;

	active = NULL;
	if (group->tasklist && group->tasklist->screen)
		active = xfw_screen_get_active_window (group->tasklist->screen);

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (!task || !task->window)
			continue;

		if (name == NULL)
			name = xfw_window_get_name (task->window);
		if (active != NULL && task->window == active)
		{
			name = xfw_window_get_name (task->window);
			break;
		}
	}

	if (name == NULL)
		name = xfw_application_get_name (group->app);

	gtk_label_set_label (GTK_LABEL (group->label), name ? name : "");
}

static void
group_task_update_name_for (GroupTask *group, ToplevelTask *task)
{
	const gchar *name;

	if (!group || !group->label || !task || !task->window)
		return;

	name = xfw_window_get_name (task->window);
	gtk_label_set_label (GTK_LABEL (group->label), name ? name : "");
}

static void
group_task_update_icon (GroupTask *group)
{
	GIcon *icon;
	gint width;

	if (!group || !group->icon)
		return;

	icon = xfw_application_get_gicon (group->app);
	if (icon != NULL)
		gtk_image_set_from_gicon (GTK_IMAGE (group->icon), icon, GTK_ICON_SIZE_MENU);
	else
		gtk_image_set_from_icon_name (GTK_IMAGE (group->icon), "unknown", GTK_ICON_SIZE_MENU);

	/* Same reason as update_task_icon(): the group button must not inherit
	 * the minimum width of whatever the icon theme decides to hand back. */
	width = tasklist_icon_pixel_size (group->tasklist);
	gtk_image_set_pixel_size (GTK_IMAGE (group->icon), width);
}

static gboolean
tasklist_should_group (TasklistManager *tasklist, guint n_windows)
{
	if (tasklist->grouping == WAYLAND_TASKLIST_NEVER_GROUP)
		return FALSE;
	if (tasklist->grouping == WAYLAND_TASKLIST_ALWAYS_GROUP)
		return n_windows >= 2;
	return tasklist->auto_grouping_applied && n_windows >= 2;
}

static gboolean
tasklist_apply_auto_grouping (gpointer data)
{
	TasklistManager *tasklist = data;

	tasklist->auto_grouping_idle = 0;

	if (tasklist->auto_grouping == tasklist->auto_grouping_applied)
		return G_SOURCE_REMOVE;

	tasklist->auto_grouping_applied = tasklist->auto_grouping;
	tasklist_rebuild (tasklist);

	return G_SOURCE_REMOVE;
}

static void
tasklist_update_auto_grouping (TasklistManager *tasklist)
{
	GtkWidget *sample = NULL;
	GtkRequisition min_req, nat_req;
	gboolean vertical, crowded;
	gint parent_width, available, n_buttons, button_size, needed;
	gint natural_length = 0;
	GList *l;

	if (tasklist->grouping != WAYLAND_TASKLIST_AUTO_GROUP)
	{
		tasklist->auto_grouping = FALSE;
		return;
	}

	if (tasklist->rebuilding)
		return;

	n_buttons = g_list_length (tasklist->tasks);
	if (n_buttons == 0)
	{
		tasklist->auto_grouping = FALSE;
		return;
	}

	vertical = gtk_orientable_get_orientation (GTK_ORIENTABLE (tasklist->outer_box)) == GTK_ORIENTATION_VERTICAL;
	parent_width = vertical ? gtk_widget_get_allocated_height (tasklist->outer_box)
			        : gtk_widget_get_allocated_width (tasklist->outer_box);

	for (l = tasklist->tasks; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;
		GtkRequisition req;

		if (task == NULL || task->button == NULL)
			continue;

		if (sample == NULL)
			sample = task->button;
		if (gtk_widget_get_visible (task->button))
		{
			gtk_widget_get_preferred_size (task->button, &min_req, &req);
			if (vertical)
			{
				if (req.height > 0)
					task->natural_width = req.height;
			}
			else
			{
				if (req.width > 0)
					task->natural_width = req.width;
			}
		}

		if (task->natural_width > natural_length)
			natural_length = task->natural_width;
	}

	if (sample == NULL)
		return;

	if (parent_width <= 0)
		return;

	if (!vertical)
		full_button_width = MIN (max_button_width, parent_width / 3);

	gtk_widget_get_preferred_size (sample, &min_req, &nat_req);
	if (natural_length <= 0)
		natural_length = vertical ? nat_req.height : nat_req.width;
	if (natural_length <= 0)
		natural_length = icon_size + 32;

	if (vertical)
	{
		available = parent_width;
		button_size = MAX (min_req.height, natural_length);
		needed = n_buttons * button_size;
	}
	else
	{
		gint size = tasklist_button_size (tasklist);
		gint urows = tasklist->show_labels ? MAX (1, size / TASKLIST_MAX_BUTTON_SIZE) : 1;
		gint ucols = (n_buttons + urows - 1) / urows;
		gint min_button_length = tasklist->show_labels
					 ? MIN (natural_length, max_button_width)
					 : MAX (size, min_req.width);

		needed = min_button_length * ucols;
		available = parent_width;
	}

	crowded = needed > available;
	tasklist->auto_grouping = crowded;

	if (crowded != tasklist->auto_grouping_applied && tasklist->auto_grouping_idle == 0)
		tasklist->auto_grouping_idle = g_idle_add (tasklist_apply_auto_grouping, tasklist);
}

static void
tasklist_list_size_allocate (GtkWidget *widget, GdkRectangle *allocation, TasklistManager *tasklist)
{
	(void) widget;
	(void) allocation;

	tasklist_update_icon_sizes (tasklist);
	tasklist_update_auto_grouping (tasklist);
}

static void
group_task_update_member_buttons (GroupTask *group)
{
	GList *l;
	gboolean grouped;

	if (!group)
		return;

	grouped = tasklist_should_group (group->tasklist, group->n_windows);

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (task && task->button)
		{
			if (grouped)
				gtk_widget_hide (task->button);
			else if (!gtk_widget_get_visible (task->button))
				gtk_widget_show (task->button);
		}
	}
}

static void
group_task_update (GroupTask *group)
{
	gboolean grouped;

	if (!group)
		return;

	grouped = tasklist_should_group (group->tasklist, group->n_windows);

	group_task_update_name (group);
	group_task_update_icon (group);

	if (group->counter_label)
	{
		if (grouped)
		{
			gchar *text = g_strdup_printf ("%u", group->n_windows);
			gtk_label_set_label (GTK_LABEL (group->counter_label), text);
			g_free (text);
			gtk_widget_show (group->counter_label);
		}
		else
		{
			gtk_widget_hide (group->counter_label);
		}
	}

	if (grouped)
		gtk_widget_show (group->button);
	else
		gtk_widget_hide (group->button);
}

static void
group_task_child_state_changed (GroupTask *group)
{
	GList *l;
	gboolean active = FALSE;
	gboolean urgent = FALSE;
	gboolean minimized = TRUE;

	if (!group || !group->button)
		return;

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (!task)
			continue;
		if (task->active)
			active = TRUE;
		if (task->urgent)
			urgent = TRUE;
		if (!task->minimized)
			minimized = FALSE;
	}

	group->active = active;
	group->urgent = urgent;
	group->minimized = minimized;

	if (urgent)
		gtk_style_context_add_class (gtk_widget_get_style_context (group->button), "urgent");
	else
		gtk_style_context_remove_class (gtk_widget_get_style_context (group->button), "urgent");

	gtk_button_set_relief (GTK_BUTTON (group->button),
			       active ? GTK_RELIEF_NORMAL : GTK_RELIEF_NONE);

	/* the group button shows the active window's title */
	group_task_update_name (group);
}

static void
group_task_icon_changed (XfwApplication *app, GroupTask *group)
{
	group_task_update_icon (group);
}

static void
group_task_name_changed (XfwApplication *app, GParamSpec *pspec, GroupTask *group)
{
	group_task_update_name (group);
}

static void
group_menu_close_all (GtkMenuItem *item, gpointer user_data)
{
	GroupTask *group = user_data;
	GList *l;

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (task && task->window)
			xfw_window_close (task->window, 0, NULL);
	}
}

static void
group_task_menu_show (GroupTask *group, GdkEventButton *event, gboolean right_click)
{
	GtkWidget *menu;
	GList *l;

	if (!group || !group->button)
		return;

	(void) right_click;

	menu = gtk_menu_new ();

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;
		GtkWidget *item, *box, *icon, *label;
		GIcon *gicon;

		if (!task || !task->window)
			continue;

		item = gtk_menu_item_new ();
		box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
		icon = gtk_image_new ();
		gicon = window_gicon (task->window);
		gint width;

		if (gicon != NULL)
			gtk_image_set_from_gicon (GTK_IMAGE (icon), gicon, GTK_ICON_SIZE_MENU);
		else
			gtk_image_set_from_icon_name (GTK_IMAGE (icon), "unknown", GTK_ICON_SIZE_MENU);

		gtk_icon_size_lookup (GTK_ICON_SIZE_MENU, &width, NULL);
		gtk_image_set_pixel_size (GTK_IMAGE (icon), width);

		label = gtk_label_new (xfw_window_get_name (task->window));
		gtk_label_set_xalign (GTK_LABEL (label), 0.0);
		gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars (GTK_LABEL (label), 24);

		gtk_box_pack_start (GTK_BOX (box), icon, FALSE, FALSE, 0);
		gtk_box_pack_start (GTK_BOX (box), label, TRUE, TRUE, 0);
		gtk_container_add (GTK_CONTAINER (item), box);

		g_signal_connect (item, "activate",
				  G_CALLBACK (group_menu_window_activate), task);

		gtk_menu_shell_append (GTK_MENU_SHELL (menu), item);
		gtk_widget_show_all (item);
	}

	/* a visible group button always represents two or more windows, so
	 * "Close All Windows" is offered whether the menu was opened by left
	 * click (picker) or right click (context menu) */
	{
		GtkWidget *item;

		gtk_menu_shell_append (GTK_MENU_SHELL (menu), gtk_separator_menu_item_new ());
		item = gtk_menu_item_new_with_label ("Close All Windows");
		g_signal_connect (item, "activate", G_CALLBACK (group_menu_close_all), group);
		gtk_menu_shell_append (GTK_MENU_SHELL (menu), item);
		gtk_widget_show_all (item);
	}

	gtk_widget_show (menu);
	gtk_menu_popup_at_widget (GTK_MENU (menu), group->button,
				  GDK_GRAVITY_NORTH_WEST, GDK_GRAVITY_SOUTH_WEST, (GdkEvent *) event);
}

static void
group_task_clicked (GtkButton *button, GroupTask *group)
{
	group_task_menu_show (group, NULL, FALSE);
}

static gboolean
on_group_button_press (GtkWidget *button, GdkEvent *event, GroupTask *group)
{
	if (((GdkEventButton*)event)->button == GDK_BUTTON_MIDDLE &&
	    group->tasklist->middle_click_close)
	{
		GList *l;

		for (l = group->members; l != NULL; l = l->next)
		{
			ToplevelTask *task = l->data;

			if (task && task->window)
				xfw_window_close (task->window, ((GdkEventButton*)event)->time, NULL);
		}
		return TRUE;
	}

	if (((GdkEventButton*)event)->button == GDK_BUTTON_SECONDARY)
	{
		group_task_menu_show (group, (GdkEventButton*)event, TRUE);
		return TRUE;
	}

	return FALSE;
}

static void
send_button_rectangle (GtkWidget *button, XfwWindow *xfw_window)
{
	GtkWidget *toplevel_widget;
	GdkWindow *window;
	GdkRectangle rect;
	int x, y;

	if (!xfw_window || !gtk_widget_get_realized (button))
		return;

	toplevel_widget = gtk_widget_get_toplevel (button);
	window = gtk_widget_get_window (toplevel_widget);
	if (!window || !gtk_widget_translate_coordinates (button, toplevel_widget, 0, 0, &x, &y))
		return;

	rect.x = x;
	rect.y = y;
	rect.width = gtk_widget_get_allocated_width (button);
	rect.height = gtk_widget_get_allocated_height (button);
	xfw_window_set_button_geometry (xfw_window, window, &rect, NULL);
}

/* A grouped window's own button is hidden and never allocated, so it never
 * reports a rectangle and the compositor has nowhere to minimize it to: give
 * every window of the group the group button's rectangle instead. */
static void
group_task_send_rectangles (GroupTask *group)
{
	GList *l;

	if (!group->button || !gtk_widget_get_visible (group->button) ||
	    !tasklist_should_group (group->tasklist, group->n_windows))
		return;

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;

		if (task)
			send_button_rectangle (group->button, task->window);
	}
}

static void
group_task_size_allocate (GtkWidget *button, GdkRectangle *allocation, GroupTask *group)
{
	group_task_send_rectangles (group);
}

static GroupTask *
group_task_new (TasklistManager *tasklist, XfwApplication *app)
{
	GroupTask *group;

	group = g_new0 (GroupTask, 1);
	group->tasklist = tasklist;
	group->app = g_object_ref (app);

	group->button = gtk_button_new ();
	tasklist_watch_button (tasklist, group->button);
	group->box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	group->icon = gtk_image_new_from_icon_name ("unknown", icon_size);
	group->label = gtk_label_new ("");
	group->counter_label = gtk_label_new ("");

	gtk_label_set_max_width_chars (GTK_LABEL (group->label), TASKLIST_TEXT_MAX_WIDTH);
	gtk_label_set_ellipsize (GTK_LABEL (group->label), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign (GTK_LABEL (group->label), 0.0);

	gtk_box_pack_start (GTK_BOX (group->box), group->icon, !tasklist->show_labels, !tasklist->show_labels, tasklist->show_labels ? 6 : 0);
	gtk_box_pack_start (GTK_BOX (group->box), group->label, TRUE, TRUE, 2);
	gtk_box_pack_start (GTK_BOX (group->box), group->counter_label, FALSE, FALSE, tasklist->show_labels ? 4 : 0);

	gtk_container_add (GTK_CONTAINER (group->button), group->box);
	gtk_widget_set_name (group->button, "tasklist-button");
	gtk_widget_show_all (group->button);
	if (!tasklist->show_labels)
		gtk_widget_hide (group->label);

	g_object_set_data (G_OBJECT (group->button), group_task_key, group);

	g_signal_connect (group->button, "clicked",
			  G_CALLBACK (group_task_clicked), group);
	g_signal_connect (group->button, "button-press-event",
			  G_CALLBACK (on_group_button_press), group);
	g_signal_connect (group->button, "scroll-event",
			  G_CALLBACK (tasklist_scroll_event), tasklist);
	g_signal_connect (group->button, "size-allocate",
			  G_CALLBACK (group_task_size_allocate), group);

	g_signal_connect (app, "icon-changed",
			  G_CALLBACK (group_task_icon_changed), group);
	g_signal_connect (app, "notify::name",
			  G_CALLBACK (group_task_name_changed), group);

	group_task_update_icon (group);
	group_task_update_name (group);

	gtk_box_pack_start (GTK_BOX (tasklist->list), group->button, TRUE, TRUE, 0);
	/* hidden until it has more than one window */
	gtk_widget_hide (group->button);

	return group;
}

static void
group_task_free (gpointer data)
{
	GroupTask *group = data;

	if (!group)
		return;

	if (group->app)
	{
		g_signal_handlers_disconnect_by_data (group->app, group);
		g_object_unref (group->app);
	}

	group->button = NULL;

	g_list_free (group->members);
	g_free (group);
}

static void
group_task_add_window (GroupTask *group, ToplevelTask *task)
{
	if (!group || !task || !task->window)
		return;

	if (g_list_find (group->members, task) != NULL)
		return;

	task->group = group;
	group->members = g_list_append (group->members, task);
	group->n_windows++;

	g_hash_table_insert (group->tasklist->window_to_group, task->window, group);

	group_task_update (group);
	group_task_update_member_buttons (group);
	group_task_child_state_changed (group);
	group_task_update_name_for (group, task);
	/* the group button often keeps its size, so no size-allocate follows */
	group_task_send_rectangles (group);
}

static void
group_task_remove_window (GroupTask *group, ToplevelTask *task)
{
	if (!group || !task)
		return;

	group->members = g_list_remove (group->members, task);
	if (task->window &&
	    g_hash_table_lookup (group->tasklist->window_to_group, task->window) == group)
		g_hash_table_remove (group->tasklist->window_to_group, task->window);

	task->group = NULL;
	group->n_windows--;

	if (group->n_windows == 0)
	{
		if (group->button)
		{
			GtkWidget *parent = gtk_widget_get_parent (group->button);
			if (parent)
				gtk_container_remove (GTK_CONTAINER (parent), group->button);
			group->button = NULL;
		}

		g_hash_table_remove (group->tasklist->apps, group->app);
		return;
	}

	group_task_update (group);
	group_task_update_member_buttons (group);
	group_task_child_state_changed (group);
}

static void
tasklist_assign_to_group (TasklistManager *tasklist, ToplevelTask *task)
{
	XfwApplication *app;
	GroupTask *group;

	if (tasklist->grouping == WAYLAND_TASKLIST_NEVER_GROUP)
		return;

	app = xfw_window_get_application (task->window);
	if (app == NULL)
		return;

	group = g_hash_table_lookup (tasklist->apps, app);
	if (group == NULL)
	{
		group = group_task_new (tasklist, app);
		g_hash_table_insert (tasklist->apps, app, group);
	}

	group_task_add_window (group, task);
}

static void
window_application_changed (XfwWindow *window, GParamSpec *pspec, ToplevelTask *task)
{
	TasklistManager *tasklist;

	if (!task)
		return;

	tasklist = task->tasklist;

	if (task->group)
		group_task_remove_window (task->group, task);

	if (tasklist && tasklist->grouping != WAYLAND_TASKLIST_NEVER_GROUP)
		tasklist_assign_to_group (tasklist, task);
}

static ToplevelTask *
menu_item_get_task (GtkMenuItem *item)
{
	ToplevelTask *task = g_object_get_data (G_OBJECT (item), toplevel_task_key);

	return (task && task->window) ? task : NULL;
}

static void
menu_on_maximize (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_set_maximized (task->window, !task->maximized, NULL);
}

static void
menu_on_minimize (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_set_minimized (task->window, !task->minimized, NULL);
}

static void
menu_on_shade (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_set_shaded (task->window, !xfw_window_is_shaded (task->window), NULL);
}

static void
menu_on_move (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_start_move (task->window, NULL);
}

static void
menu_on_resize (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_start_resize (task->window, NULL);
}

static void
menu_on_above (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_set_above (task->window, !xfw_window_is_above (task->window), NULL);
}

static void
menu_on_stick (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	if (task)
		xfw_window_set_pinned (task->window, GPOINTER_TO_INT (user_data), NULL);
}

static void
menu_on_move_to_workspace (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = menu_item_get_task (item);
	XfwWorkspace *ws = g_object_get_data (G_OBJECT (item), "target_workspace");

	if (task && ws)
		xfw_window_move_to_workspace (task->window, ws, NULL);
}

static void
menu_on_close (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = g_object_get_data (G_OBJECT (item), toplevel_task_key);
	if (task && task->window)
		xfw_window_close (task->window, 0, NULL);
}

static void
menu_on_close_all (GtkMenuItem *item, gpointer user_data)
{
	ToplevelTask *task = g_object_get_data (G_OBJECT (item), toplevel_task_key);
	GroupTask *group;
	GList *l;

	if (!task)
		return;

	group = task->group;
	if (!group)
	{
		if (task->window)
			xfw_window_close (task->window, 0, NULL);
		return;
	}

	for (l = group->members; l != NULL; l = l->next)
	{
		ToplevelTask *member = l->data;

		if (member && member->window)
			xfw_window_close (member->window, 0, NULL);
	}
}

static GtkWidget *
context_menu_append (GtkWidget *shell, GtkWidget *item, GCallback cb, gpointer data)
{
	gtk_menu_shell_append (GTK_MENU_SHELL (shell), item);
	if (cb)
		g_signal_connect (item, "activate", cb, data);
	return item;
}

/* Wording follows Marco's window menu, so the same msgids apply */
static ContextMenu *
context_menu_new ()
{
	ContextMenu *menu = g_new0 (ContextMenu, 1);
	GtkWidget *shell;
	GSList *group = NULL;

	menu->menu = shell = gtk_menu_new ();

	menu->minimize = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Mi_nimize")),
					      G_CALLBACK (menu_on_minimize), NULL);
	menu->maximize = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Ma_ximize")),
					      G_CALLBACK (menu_on_maximize), NULL);
	menu->shade = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Roll _Up")),
					   G_CALLBACK (menu_on_shade), NULL);
	menu->move = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("_Move")),
					  G_CALLBACK (menu_on_move), NULL);
	menu->resize = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("_Resize")),
					    G_CALLBACK (menu_on_resize), NULL);
	gtk_menu_shell_append (GTK_MENU_SHELL (shell), gtk_separator_menu_item_new ());

	menu->on_top = context_menu_append (shell, gtk_check_menu_item_new_with_mnemonic (_("Always on _Top")),
					    G_CALLBACK (menu_on_above), NULL);

	menu->stick = gtk_radio_menu_item_new_with_mnemonic (group, _("_Always on Visible Workspace"));
	group = gtk_radio_menu_item_get_group (GTK_RADIO_MENU_ITEM (menu->stick));
	context_menu_append (shell, menu->stick, G_CALLBACK (menu_on_stick), GINT_TO_POINTER (TRUE));

	menu->unstick = gtk_radio_menu_item_new_with_mnemonic (group, _("_Only on This Workspace"));
	context_menu_append (shell, menu->unstick, G_CALLBACK (menu_on_stick), GINT_TO_POINTER (FALSE));

	menu->move_left = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Move to Workspace _Left")),
					       G_CALLBACK (menu_on_move_to_workspace), NULL);
	menu->move_right = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Move to Workspace R_ight")),
						G_CALLBACK (menu_on_move_to_workspace), NULL);
	menu->move_up = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Move to Workspace _Up")),
					     G_CALLBACK (menu_on_move_to_workspace), NULL);
	menu->move_down = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Move to Workspace _Down")),
					       G_CALLBACK (menu_on_move_to_workspace), NULL);
	menu->move_other = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Move to Another _Workspace")),
						NULL, NULL);
	gtk_menu_shell_append (GTK_MENU_SHELL (shell), gtk_separator_menu_item_new ());

	menu->close = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("_Close")),
					   G_CALLBACK (menu_on_close), NULL);
	menu->close_all = context_menu_append (shell, gtk_menu_item_new_with_mnemonic (_("Close All Windows")),
					       G_CALLBACK (menu_on_close_all), NULL);

	gtk_widget_show_all (menu->menu);
	return menu;
}

static XfwWorkspace *
context_menu_current_workspace (XfwScreen *screen, XfwWindow *window)
{
	XfwWorkspaceManager *manager;
	GList *l;
	XfwWorkspace *ws = xfw_window_get_workspace (window);

	if (ws)
		return ws;

	/* pinned windows have no workspace: use the active one */
	manager = screen ? xfw_screen_get_workspace_manager (screen) : NULL;
	if (!manager)
		return NULL;
	for (l = xfw_workspace_manager_list_workspaces (manager); l != NULL; l = l->next)
		if (xfw_workspace_get_state (l->data) & XFW_WORKSPACE_STATE_ACTIVE)
			return l->data;
	return NULL;
}

static void
context_menu_update (ContextMenu *menu, TasklistManager *tasklist, ToplevelTask *task)
{
	XfwWindow *window = task->window;
	XfwWindowCapabilities caps = xfw_window_get_capabilities (window);
	XfwWorkspaceManager *manager = tasklist->screen ?
		xfw_screen_get_workspace_manager (tasklist->screen) : NULL;
	XfwWorkspace *current = context_menu_current_workspace (tasklist->screen, window);
	gboolean pinned = xfw_window_is_pinned (window);
	gboolean shaded = xfw_window_is_shaded (window);
	gboolean above = xfw_window_is_above (window);
	gboolean can_change_ws = (caps & XFW_WINDOW_CAPABILITIES_CAN_CHANGE_WORKSPACE) != 0;
	GtkWidget *items[] = {
		menu->minimize, menu->maximize, menu->shade, menu->move, menu->resize,
		menu->on_top, menu->stick, menu->unstick, menu->move_left, menu->move_right,
		menu->move_up, menu->move_down, menu->close, menu->close_all
	};
	struct { GtkWidget *item; XfwDirection dir; } dirs[] = {
		{ menu->move_left, XFW_DIRECTION_LEFT }, { menu->move_right, XFW_DIRECTION_RIGHT },
		{ menu->move_up, XFW_DIRECTION_UP }, { menu->move_down, XFW_DIRECTION_DOWN }
	};
	GtkWidget *submenu;
	GList *l;
	guint i;

	for (i = 0; i < G_N_ELEMENTS (items); i++)
		g_object_set_data (G_OBJECT (items[i]), toplevel_task_key, task);

	gtk_menu_item_set_label (GTK_MENU_ITEM (menu->minimize),
				 task->minimized ? _("Unminimize") : _("Mi_nimize"));
	gtk_menu_item_set_label (GTK_MENU_ITEM (menu->maximize),
				 task->maximized ? _("Unma_ximize") : _("Ma_ximize"));
	gtk_menu_item_set_label (GTK_MENU_ITEM (menu->shade),
				 shaded ? _("_Unroll") : _("Roll _Up"));

	gtk_widget_set_sensitive (menu->minimize, (caps & (task->minimized ?
		XFW_WINDOW_CAPABILITIES_CAN_UNMINIMIZE : XFW_WINDOW_CAPABILITIES_CAN_MINIMIZE)) != 0);
	gtk_widget_set_sensitive (menu->maximize, (caps & (task->maximized ?
		XFW_WINDOW_CAPABILITIES_CAN_UNMAXIMIZE : XFW_WINDOW_CAPABILITIES_CAN_MAXIMIZE)) != 0);
	gtk_widget_set_sensitive (menu->shade, (caps & (shaded ?
		XFW_WINDOW_CAPABILITIES_CAN_UNSHADE : XFW_WINDOW_CAPABILITIES_CAN_SHADE)) != 0);
	gtk_widget_set_sensitive (menu->move, (caps & XFW_WINDOW_CAPABILITIES_CAN_MOVE) != 0);
	gtk_widget_set_sensitive (menu->resize, (caps & XFW_WINDOW_CAPABILITIES_CAN_RESIZE) != 0);

	/* set_active emits "toggled" only, not "activate", so no handler runs */
	gtk_check_menu_item_set_active (GTK_CHECK_MENU_ITEM (menu->on_top), above);
	gtk_widget_set_sensitive (menu->on_top, (caps & (above ?
		XFW_WINDOW_CAPABILITIES_CAN_UNPLACE_ABOVE : XFW_WINDOW_CAPABILITIES_CAN_PLACE_ABOVE)) != 0);

	gtk_check_menu_item_set_active (GTK_CHECK_MENU_ITEM (pinned ? menu->stick : menu->unstick), TRUE);
	gtk_widget_set_sensitive (menu->stick, can_change_ws);
	gtk_widget_set_sensitive (menu->unstick, can_change_ws);

	for (i = 0; i < G_N_ELEMENTS (dirs); i++)
	{
		XfwWorkspace *target = current ? xfw_workspace_get_neighbor (current, dirs[i].dir) : NULL;

		g_object_set_data (G_OBJECT (dirs[i].item), "target_workspace", target);
		gtk_widget_set_sensitive (dirs[i].item, can_change_ws && target != NULL);
	}

	/* rebuild the "Move to Another Workspace" submenu */
	submenu = gtk_menu_new ();
	for (l = manager ? xfw_workspace_manager_list_workspaces (manager) : NULL; l != NULL; l = l->next)
	{
		XfwWorkspace *ws = l->data;
		const char *name;
		GtkWidget *item;

		if (xfw_workspace_get_state (ws) & XFW_WORKSPACE_STATE_HIDDEN)
			continue;

		name = xfw_workspace_get_name (ws);
		if (!name)
			name = xfw_workspace_get_id (ws);
		item = gtk_menu_item_new_with_label (name ? name : "");
		g_object_set_data (G_OBJECT (item), toplevel_task_key, task);
		g_object_set_data (G_OBJECT (item), "target_workspace", ws);
		gtk_widget_set_sensitive (item, can_change_ws && ws != current);
		g_signal_connect (item, "activate", G_CALLBACK (menu_on_move_to_workspace), NULL);
		gtk_menu_shell_append (GTK_MENU_SHELL (submenu), item);
	}
	gtk_widget_show_all (submenu);
	gtk_menu_item_set_submenu (GTK_MENU_ITEM (menu->move_other), submenu);
	gtk_widget_set_sensitive (menu->move_other, can_change_ws &&
				  gtk_container_get_children (GTK_CONTAINER (submenu)) != NULL);

	/* offer "Close All Windows" whenever grouping is enabled */
	gtk_widget_set_visible (menu->close_all, tasklist->grouping != WAYLAND_TASKLIST_NEVER_GROUP);
}

static gboolean
tasklist_has_window (TasklistManager *tasklist, XfwWindow *window)
{
	GList *l;

	for (l = tasklist->tasks; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;
		if (task->window == window)
			return TRUE;
	}
	return FALSE;
}

static void
tasklist_add_window (TasklistManager *tasklist, XfwWindow *window)
{
	ToplevelTask *task;

	if (!window || tasklist_has_window (tasklist, window) || xfw_window_is_skip_tasklist (window))
		return;

	task = toplevel_task_new (tasklist, window);
	if (task != NULL)
		gtk_box_pack_start (GTK_BOX (tasklist->list), task->button, TRUE, TRUE, 0);
}

static void
tasklist_remove_window (TasklistManager *tasklist, XfwWindow *window)
{
	GList *l;

	for (l = tasklist->tasks; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;
		if (task->window == window)
		{
			GtkOrientation orient;
			GtkWidget *outer_box, *parent_box;
			int button_space, columns;

			buttons = buttons -1;

			/* remove the window from its group (if any) before destroying the button */
			if (task->group)
				group_task_remove_window (task->group, task);

			outer_box = tasklist->outer_box;
			/* removes the task from tasklist->tasks and destroys the button */
			tasklist->tasks = g_list_remove (tasklist->tasks, task);
			gtk_widget_destroy (task->button);

			tasklist_update_auto_grouping (tasklist);

			if (buttons == 0)
				return;

		/* We don't need to modify button size on a vertical panel*/
			orient = gtk_orientable_get_orientation (GTK_ORIENTABLE (outer_box));
			if (orient == GTK_ORIENTATION_VERTICAL)
				return;

			/*Get the box the tasklist outer box sits in
			 *and leave a little space so the buttons don't push other applets off the panel
			 */
			parent_box = gtk_widget_get_ancestor ((outer_box), GTK_TYPE_BOX);
			tasklist_width = MAX(gtk_widget_get_allocated_width (parent_box), tasklist_width) ;
			columns = wayland_tasklist_box_columns (tasklist->list, buttons);
			button_space = (tasklist_width / columns) * 0.75;
			button_space = MIN(button_space, full_button_width);
			adjust_buttons (GTK_CONTAINER (tasklist->list), button_space, columns, NULL);

			return;
		}
	}
}

static void
window_skip_tasklist_changed (XfwWindow *window, XfwWindowState changed_mask, XfwWindowState new_state, TasklistManager *tasklist)
{
	if (!(changed_mask & XFW_WINDOW_STATE_SKIP_TASKLIST))
		return;

	if (new_state & XFW_WINDOW_STATE_SKIP_TASKLIST)
		tasklist_remove_window (tasklist, window);
	else
		tasklist_add_window (tasklist, window);
}

static void
tasklist_watch_window (TasklistManager *tasklist, XfwWindow *window)
{
	if (g_signal_handler_find (window, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA, 0, 0, NULL,
				   window_skip_tasklist_changed, tasklist) == 0)
		g_signal_connect (window, "state-changed", G_CALLBACK (window_skip_tasklist_changed), tasklist);
}

static void
screen_window_opened (XfwScreen *screen, XfwWindow *window, TasklistManager *tasklist)
{
	if (!window)
		return;

	tasklist_watch_window (tasklist, window);
	tasklist_add_window (tasklist, window);
}

static void
screen_window_closed (XfwScreen *screen, XfwWindow *window, TasklistManager *tasklist)
{
	g_signal_handlers_disconnect_by_func (window, window_skip_tasklist_changed, tasklist);
	tasklist_remove_window (tasklist, window);
}

static void
screen_active_window_changed (XfwScreen *screen, XfwWindow *previous_window, gpointer user_data)
{
	TasklistManager *tasklist = user_data;
	GList *l;

	for (l = tasklist->tasks; l != NULL; l = l->next)
		update_task_state (l->data);
}

static void
tasklist_manager_disconnected_from_widget (TasklistManager *tasklist)
{
#ifdef HAVE_WAYLAND_PREVIEWS
	wayland_preview_free (tasklist->preview);
	tasklist->preview = NULL;
#endif

	if (tasklist->auto_grouping_idle != 0)
	{
		g_source_remove (tasklist->auto_grouping_idle);
		tasklist->auto_grouping_idle = 0;
	}

	if (tasklist->list)
	{
		GList *children = gtk_container_get_children (GTK_CONTAINER (tasklist->list));
		for (GList *iter = children; iter != NULL; iter = g_list_next (iter))
			gtk_widget_destroy (GTK_WIDGET (iter->data));
		g_list_free (children);
		tasklist->list = NULL;
	}

	/* free any remaining tasks not removed by window-closed;
	 * toplevel_task_disconnected_from_widget (GDestroyNotify) handles freeing
	 * as buttons finalize, so just disconnect signal handlers here for safety */
	{
		GList *t;
		for (t = tasklist->tasks; t != NULL; t = t->next)
		{
			ToplevelTask *task = t->data;
			if (task->window)
			{
				g_signal_handlers_disconnect_by_data (task->window, task);
				g_object_unref (task->window);
			}
		}
	}

	if (tasklist->apps)
	{
		GHashTableIter iter;
		gpointer key, value;

		g_hash_table_iter_init (&iter, tasklist->apps);
		while (g_hash_table_iter_next (&iter, &key, &value))
		{
			GroupTask *g = value;
			if (g && g->app)
				g_signal_handlers_disconnect_by_data (g->app, g);
		}

		g_hash_table_destroy (tasklist->apps);
		tasklist->apps = NULL;
	}

	if (tasklist->window_to_group)
	{
		g_hash_table_destroy (tasklist->window_to_group);
		tasklist->window_to_group = NULL;
	}

	if (tasklist->outer_box)
		tasklist->outer_box = NULL;

	if (tasklist->screen)
	{
		GList *w;

		for (w = xfw_screen_get_windows (tasklist->screen); w != NULL; w = w->next)
			g_signal_handlers_disconnect_by_data (w->data, tasklist);
		g_signal_handlers_disconnect_by_data (tasklist->screen, tasklist);
		g_object_unref (tasklist->screen);
		tasklist->screen = NULL;
	}

	if (tasklist->context_menu)
	{
		gtk_widget_destroy (tasklist->context_menu->menu);
		g_free (tasklist->context_menu);
		tasklist->context_menu = NULL;
	}

	g_free (tasklist);
}

#ifdef HAVE_WAYLAND_PREVIEWS
static gboolean
task_button_enter (GtkWidget *button, GdkEventCrossing *event, TasklistManager *tasklist)
{
	ToplevelTask *task = g_object_get_data (G_OBJECT (button), toplevel_task_key);
	GroupTask *group = g_object_get_data (G_OBJECT (button), group_task_key);
	GList *windows = NULL;
	GList *l;

	if (!tasklist->preview)
		return FALSE;

	if (group)
	{
		for (l = group->members; l != NULL; l = l->next)
		{
			ToplevelTask *member = l->data;

			if (member && member->window)
				windows = g_list_append (windows, member->window);
		}
	}
	else if (task && task->window)
	{
		windows = g_list_append (windows, task->window);
	}

	wayland_preview_hover (tasklist->preview, button, windows);
	g_list_free (windows);
	return FALSE;
}

static gboolean
task_button_leave (GtkWidget *button, GdkEventCrossing *event, TasklistManager *tasklist)
{
	if (tasklist->preview)
		wayland_preview_leave (tasklist->preview);
	return FALSE;
}

static gboolean
task_button_hide_preview (GtkWidget *button, GdkEvent *event, TasklistManager *tasklist)
{
	if (tasklist->preview)
		wayland_preview_hide (tasklist->preview);
	return FALSE;
}

static void
task_button_drag_begin (GtkWidget *button, GdkDragContext *context, TasklistManager *tasklist)
{
	if (tasklist->preview)
		wayland_preview_hide (tasklist->preview);
}
#endif

static void
tasklist_watch_button (TasklistManager *tasklist, GtkWidget *button)
{
#ifdef HAVE_WAYLAND_PREVIEWS
	gtk_widget_add_events (button, GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
	g_signal_connect (button, "enter-notify-event", G_CALLBACK (task_button_enter), tasklist);
	g_signal_connect (button, "leave-notify-event", G_CALLBACK (task_button_leave), tasklist);
	g_signal_connect (button, "button-press-event", G_CALLBACK (task_button_hide_preview), tasklist);
	g_signal_connect (button, "scroll-event", G_CALLBACK (task_button_hide_preview), tasklist);
	g_signal_connect (button, "drag-begin", G_CALLBACK (task_button_drag_begin), tasklist);
#endif
}

static TasklistManager *
tasklist_manager_new (void)
{
	TasklistManager *tasklist;
	GList *windows, *l;
	XfwScreen *screen = xfw_screen_get_default ();

	if (screen == NULL)
		return NULL;

	tasklist = g_new0 (TasklistManager, 1);
	tasklist->screen = screen;
	tasklist->show_labels = TRUE;
#ifdef HAVE_WAYLAND_PREVIEWS
	tasklist->preview = wayland_preview_new ();
#endif
	tasklist->list = g_object_new (wayland_tasklist_box_get_type (),
				       "orientation", GTK_ORIENTATION_HORIZONTAL, NULL);
	gtk_box_set_homogeneous (GTK_BOX (tasklist->list), TRUE);
	tasklist->outer_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_pack_start (GTK_BOX (tasklist->outer_box), tasklist->list, FALSE, FALSE, 0);
	gtk_widget_show (tasklist->list);
	g_object_set_data_full (G_OBJECT (tasklist->outer_box),
				tasklist_manager_key,
				tasklist,
				(GDestroyNotify)tasklist_manager_disconnected_from_widget);
	tasklist->context_menu = context_menu_new ();

	tasklist->apps = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
						(GDestroyNotify) group_task_free);
	tasklist->window_to_group = g_hash_table_new (g_direct_hash, g_direct_equal);

	/* mouse scroll to switch windows */
	gtk_widget_add_events (tasklist->list, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
	g_signal_connect (tasklist->list, "scroll-event",
			  G_CALLBACK (tasklist_scroll_event), tasklist);
	/* space-based auto-grouping */
	g_signal_connect (tasklist->list, "size-allocate",
			  G_CALLBACK (tasklist_list_size_allocate), tasklist);

	/* add all existing windows on this screen */
	windows = xfw_screen_get_windows (screen);
	for (l = windows; l != NULL; l = l->next)
	{
		XfwWindow *window = l->data;
		tasklist_watch_window (tasklist, window);
		tasklist_add_window (tasklist, window);
	}

	/* monitor window changes */
	g_signal_connect (screen, "window-opened",
			  G_CALLBACK (screen_window_opened), tasklist);
	g_signal_connect (screen, "window-closed",
			  G_CALLBACK (screen_window_closed), tasklist);
	g_signal_connect (screen, "active-window-changed",
			  G_CALLBACK (screen_active_window_changed), tasklist);

	return tasklist;
}

static void
toplevel_task_disconnected_from_widget (ToplevelTask *task)
{
	if (task->window)
	{
		if (task->state_changed_id)
			g_signal_handler_disconnect (task->window, task->state_changed_id);
		if (task->name_changed_id)
			g_signal_handler_disconnect (task->window, task->name_changed_id);
		if (task->icon_changed_id)
			g_signal_handler_disconnect (task->window, task->icon_changed_id);
		if (task->application_changed_id)
			g_signal_handler_disconnect (task->window, task->application_changed_id);
		g_object_unref (task->window);
	}

	if (task->drag_activate_timeout)
		g_source_remove (task->drag_activate_timeout);

	if (task->tasklist)
		task->tasklist->tasks = g_list_remove (task->tasklist->tasks, task);

	task->button = NULL;
	task->icon = NULL;
	task->label = NULL;
	task->window = NULL;

	g_free (task);
}

static gboolean
tasklist_horizontal (TasklistManager *tasklist)
{
	return gtk_orientable_get_orientation (GTK_ORIENTABLE (tasklist->list)) == GTK_ORIENTATION_HORIZONTAL;
}

static void
tasklist_button_drag_data_get (GtkWidget *widget,
			       GdkDragContext *context,
			       GtkSelectionData *selection_data,
			       guint info,
			       guint time,
			       ToplevelTask *task)
{
	gulong wid = wayland_task_window_get_wid (task->window);
	gtk_selection_data_set (selection_data, gtk_selection_data_get_target (selection_data),
				8, (guchar *) &wid, sizeof (wid));
}

static void
tasklist_button_drag_begin (GtkWidget *widget,
			    GdkDragContext *context,
			    ToplevelTask *task)
{
	GdkPixbuf *icon;
	gint scale, panel_icon_size;

	if (task->window)
	{
		scale = gtk_widget_get_scale_factor (widget);
		gtk_icon_size_lookup (GTK_ICON_SIZE_MENU, &panel_icon_size, NULL);
		icon = xfw_window_get_icon (task->window, panel_icon_size, scale);
		if (icon != NULL)
			gtk_drag_set_icon_pixbuf (context, icon, 0, 0);
	}
}

static gboolean
tasklist_button_drag_activate_timeout (gpointer user_data)
{
	ToplevelTask *task = user_data;

	task->drag_activate_timeout = 0;

	if (task->window)
		xfw_window_activate (task->window, NULL, task->drag_activate_time, NULL);

	return G_SOURCE_REMOVE;
}

/* returns the dragged task if the drag comes from one of our own buttons */
static ToplevelTask *
tasklist_drag_get_own_source (GdkDragContext *context,
			      TasklistManager *tasklist)
{
	GtkWidget *source_widget;

	source_widget = gtk_drag_get_source_widget (context);
	if (source_widget == NULL ||
	    gtk_widget_get_parent (source_widget) != GTK_WIDGET (tasklist->list))
		return NULL;

	return g_object_get_data (G_OBJECT (source_widget), toplevel_task_key);
}

static gboolean
tasklist_button_drag_motion (GtkWidget *widget,
			     GdkDragContext *context,
			     gint x, gint y, guint time,
			     TasklistManager *tasklist)
{
	ToplevelTask *source, *target;
	GList *source_node, *target_node;
	GtkAllocation allocation;
	gboolean second_half;

	target = g_object_get_data (G_OBJECT (widget), toplevel_task_key);
	if (target == NULL)
		return FALSE;

	source = tasklist_drag_get_own_source (context, tasklist);
	if (source == NULL)
	{
		/* activate the window under the pointer after a short hover so
		 * the user can drop into it */
		target->drag_activate_time = time;
		if (target->drag_activate_timeout == 0)
			target->drag_activate_timeout =
				g_timeout_add (TASKLIST_DRAG_ACTIVATE_TIMEOUT,
					       tasklist_button_drag_activate_timeout,
					       target);
		gdk_drag_status (context, 0, time);
		return TRUE;
	}

	if (source == target)
		return FALSE;

	/* drop on the right/bottom half -> insert after the target button */
	gtk_widget_get_allocation (widget, &allocation);
	second_half = tasklist_horizontal (tasklist)
		? x >= allocation.width / 2
		: y >= allocation.height / 2;

	source_node = g_list_find (tasklist->tasks, source);
	target_node = g_list_find (tasklist->tasks, target);
	if (source_node == NULL || target_node == NULL)
		return FALSE;
	if (second_half)
		target_node = g_list_next (target_node);

	/* no change needed if already at the insertion point */
	if (source_node == target_node || g_list_next (source_node) == target_node)
	{
		gdk_drag_status (context, GDK_ACTION_MOVE, time);
		return TRUE;
	}

	/* live-reorder the list and the widgets */
	tasklist->tasks = g_list_remove (tasklist->tasks, source);
	tasklist->tasks = g_list_insert_before (tasklist->tasks, target_node, source);
	gtk_box_reorder_child (GTK_BOX (tasklist->list), source->button,
			       g_list_index (tasklist->tasks, source));
	gtk_widget_queue_resize (tasklist->list);

	gdk_drag_status (context, GDK_ACTION_MOVE, time);
	return TRUE;
}

static void
tasklist_button_drag_leave (GtkWidget *widget,
			    GdkDragContext *context,
			    guint time,
			    TasklistManager *tasklist)
{
	ToplevelTask *task = g_object_get_data (G_OBJECT (widget), toplevel_task_key);

	if (task && task->drag_activate_timeout)
	{
		g_source_remove (task->drag_activate_timeout);
		task->drag_activate_timeout = 0;
	}
}

static gboolean
tasklist_button_drag_drop (GtkWidget *widget,
			   GdkDragContext *context,
			   gint x, gint y,
			   guint time,
			   TasklistManager *tasklist)
{
	/* foreign drags are not accepted on task buttons */
	if (tasklist_drag_get_own_source (context, tasklist) == NULL)
		return FALSE;

	/* the list has already been reordered live by drag-motion, so
	 * there is no data to transfer */
	gtk_drag_finish (context, TRUE, FALSE, time);
	return TRUE;
}

static void
toplevel_task_handle_clicked (GtkButton *button, ToplevelTask *task)
{
	if (task->window)
	{
		if (task->active)
		{
			xfw_window_set_minimized (task->window, TRUE, NULL);
		}
		else
		{
			xfw_window_activate (task->window, NULL, 0, NULL);
		}
	}
}

static gboolean on_toplevel_button_press (GtkWidget *button, GdkEvent *event, TasklistManager *tasklist)
{
	/* Assume event is a button press */

	if (((GdkEventButton*)event)->button == GDK_BUTTON_MIDDLE &&
	    tasklist->middle_click_close)
	{
		ToplevelTask *task = g_object_get_data (G_OBJECT (button), toplevel_task_key);
		if (task && task->window)
			xfw_window_close (task->window, ((GdkEventButton*)event)->time, NULL);
		return TRUE;
	}

	if (((GdkEventButton*)event)->button == GDK_BUTTON_SECONDARY)
	{
		ContextMenu *menu = tasklist->context_menu;
		ToplevelTask *task = g_object_get_data (G_OBJECT (button), toplevel_task_key);

		if (!task)
			return TRUE;

		context_menu_update (menu, tasklist, task);

		gtk_menu_popup_at_widget (GTK_MENU (menu->menu), button,
				GDK_GRAVITY_NORTH_WEST, GDK_GRAVITY_SOUTH_WEST, event);
		return TRUE;
	}
	else
	{
		return FALSE;
	}
}

static gboolean
tasklist_scroll_event (GtkWidget *widget, GdkEventScroll *event, TasklistManager *tasklist)
{
	ToplevelTask *child;
	GList *li, *lnew = NULL;
	GdkScrollDirection direction;
	gboolean wrap_windows = TRUE;

	if (!tasklist->scroll_enabled)
		return TRUE;

	/* get the current active window button */
	for (li = tasklist->tasks; li != NULL; li = li->next)
	{
		child = li->data;
		if (child->window && !child->group && xfw_window_is_active (child->window))
			break;
	}

	if (li == NULL)
		return TRUE;

	if (event->direction != GDK_SCROLL_SMOOTH)
		direction = event->direction;
	else if (event->delta_y < 0)
		direction = GDK_SCROLL_UP;
	else if (event->delta_y > 0)
		direction = GDK_SCROLL_DOWN;
	else if (event->delta_x < 0)
		direction = GDK_SCROLL_LEFT;
	else if (event->delta_x > 0)
		direction = GDK_SCROLL_RIGHT;
	else
		return TRUE;

	switch (direction)
	{
		case GDK_SCROLL_UP:
			/* find the previous button on the tasklist */
			for (lnew = g_list_previous (li);; lnew = lnew->prev)
			{
				if (lnew == NULL)
				{
					if (wrap_windows)
					{
						lnew = g_list_last (li);
						wrap_windows = FALSE;
						if (lnew == NULL)
							break;
					}
					else
						break;
				}

				child = lnew->data;
				if (child->window != NULL && !child->group)
					break;
			}
			break;

		case GDK_SCROLL_DOWN:
			/* find the next button on the tasklist */
			for (lnew = g_list_next (li);; lnew = lnew->next)
			{
				if (lnew == NULL)
				{
					if (wrap_windows)
					{
						lnew = g_list_first (li);
						wrap_windows = FALSE;
						if (lnew == NULL)
							break;
					}
					else
						break;
				}

				child = lnew->data;
				if (child->window != NULL && !child->group)
					break;
			}
			break;

		case GDK_SCROLL_LEFT:
		case GDK_SCROLL_RIGHT:
		default:
			return TRUE;
	}

	if (lnew != NULL)
	{
		child = lnew->data;
		xfw_window_activate (child->window, NULL, event->time, NULL);
	}

	return TRUE;
}

static void
toplevel_task_send_rectangle (GtkWidget *button, GdkRectangle *allocation, ToplevelTask *task)
{
	send_button_rectangle (button, task->window);
}

static ToplevelTask *
toplevel_task_new (TasklistManager *tasklist, XfwWindow *window)
{
	ToplevelTask *task = g_new0 (ToplevelTask, 1);
	GtkOrientation orient;
	GtkWidget *whole_panel_box, *parent_box;
	int button_space, panel_width, columns;

	if (window == NULL)
	{
		g_free (task);
		return NULL;
	}

	buttons = buttons + 1;
	orient = gtk_orientable_get_orientation (GTK_ORIENTABLE (tasklist->outer_box));
	task->window = g_object_ref (window);
	task->tasklist = tasklist;
	task->button = gtk_button_new ();
	tasklist_watch_button (tasklist, task->button);
	g_signal_connect (task->button, "clicked", G_CALLBACK (toplevel_task_handle_clicked), task);
	g_signal_connect (task->button, "size-allocate", G_CALLBACK (toplevel_task_send_rectangle), task);

	task->icon = gtk_image_new_from_icon_name ("unknown", icon_size);

	task->label = gtk_label_new ("");
	gtk_label_set_max_width_chars (GTK_LABEL (task->label), TASKLIST_TEXT_MAX_WIDTH);
	gtk_label_set_ellipsize (GTK_LABEL (task->label), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign (GTK_LABEL (task->label), 0.0);

	GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_pack_start (GTK_BOX (box), task->icon, !tasklist->show_labels, !tasklist->show_labels, tasklist->show_labels ? 6 : 0);
	gtk_box_pack_start (GTK_BOX (box), task->label, TRUE, TRUE, 2);

	gtk_container_add (GTK_CONTAINER (task->button), box);
	gtk_widget_set_name (task->button , "tasklist-button");
	gtk_widget_show_all (task->button);
	if (!tasklist->show_labels)
		gtk_widget_hide (task->label);

	g_object_set_data_full (G_OBJECT (task->button),
				toplevel_task_key,
				task,
				(GDestroyNotify)toplevel_task_disconnected_from_widget);

	g_signal_connect (task->button, "button-press-event",
			  G_CALLBACK (on_toplevel_button_press),
			  tasklist);

	/* mouse scroll to switch windows */
	gtk_widget_add_events (task->button, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
	g_signal_connect (task->button, "scroll-event",
			  G_CALLBACK (tasklist_scroll_event), tasklist);

	/* drag-and-drop to reorder task buttons */
	gtk_drag_source_set (task->button, GDK_BUTTON1_MASK,
			     source_targets, G_N_ELEMENTS (source_targets),
			     GDK_ACTION_MOVE);
	/* drag-motion must also see foreign drags (files, text, ...) so hovering them 
	 * over a button can activate its window */
	gtk_drag_dest_set (task->button, 0,
			   source_targets, G_N_ELEMENTS (source_targets),
			   GDK_ACTION_MOVE);
	g_signal_connect (task->button, "drag-data-get",
			  G_CALLBACK (tasklist_button_drag_data_get), task);
	g_signal_connect (task->button, "drag-motion",
			  G_CALLBACK (tasklist_button_drag_motion), tasklist);
	g_signal_connect (task->button, "drag-leave",
			  G_CALLBACK (tasklist_button_drag_leave), tasklist);
	g_signal_connect (task->button, "drag-drop",
			  G_CALLBACK (tasklist_button_drag_drop), tasklist);
	g_signal_connect (task->button, "drag-begin",
			  G_CALLBACK (tasklist_button_drag_begin), task);

	/* monitor window changes */
	task->state_changed_id = g_signal_connect (window, "state-changed",
						   G_CALLBACK (window_state_changed), task);
	task->name_changed_id = g_signal_connect (window, "name-changed",
						  G_CALLBACK (window_name_changed), task);
	task->icon_changed_id = g_signal_connect (window, "icon-changed",
						  G_CALLBACK (window_icon_changed), task);
	task->application_changed_id = g_signal_connect (window, "notify::application",
							 G_CALLBACK (window_application_changed), task);

	/* set initial contents */
	gtk_label_set_label (GTK_LABEL (task->label), xfw_window_get_name (window));
	update_task_icon (task);
	update_task_state (task);

	tasklist->tasks = g_list_append (tasklist->tasks, task);

	/* assign to an application group if grouping is enabled */
	tasklist_assign_to_group (tasklist, task);

	/* Buttons on a vertical panel are not affected by how many are needed
	 * GTK handles compressing contents as needed as the window width tells
	 * GTK how much space to allocate the label and icon. Buttons will use
	 * the full width of a vertical panel without any special attention
	 * so break out here instead of breaking the vertical panel case
	 */

	if (orient == GTK_ORIENTATION_VERTICAL)
		return task;

	/* On horizontal panels, GTK does not by default limit the width of the tasklist
	 * as it does not run out of space in the window until the entire panel is used,
	 * leaving buttons at full width until then and overflowing all other applets
	 *
	 * Thus we must get the tasklist's allocated width when extra space remains,
	 * which will be most of the distance between the handle and the next applet
	 * From there, we can expand buttons and/or hide elements as needed
	 * For some reason this function always gets called twice, so use half the value of buttons
	 * but do not attempt to adjust the global value as it would get adjusted twice
	 * Since we are adding a button here the true value cannot be zero
	 */
	whole_panel_box = gtk_widget_get_toplevel(GTK_WIDGET (tasklist->outer_box));
	parent_box = gtk_widget_get_ancestor(GTK_WIDGET (tasklist->outer_box), GTK_TYPE_BOX);
	if (gtk_widget_get_allocated_width (parent_box) > 1)
	{
		tasklist_width = gtk_widget_get_allocated_width (parent_box);
	}
	else
	{
		tasklist_width = MAX(gtk_widget_get_allocated_width (parent_box), tasklist_width);
	}

	panel_width = gtk_widget_get_allocated_width (whole_panel_box);

	/*on startup we get an allocated with of zero, so start with 1/3 the panel width
	 *as a sane default
	 *This may overflow on very crowded panels where the tasklist is less than 1/3ed the
	 *panel witth but will self-correct on opening or closing a few windows
	 */

	if (tasklist_width <= 2)
		tasklist_width = panel_width / 3;

	/*Do not allow buttons to equal zero or the division below is a crasher*/
	buttons = MAX ((buttons), 1);

	/*always allow at least three buttons to fit without adjustment
	 *so short window lists don't overflow
	 */
	if (tasklist_width > 0)
	{
		full_button_width = MIN(max_button_width, tasklist_width / 3);
	}

	/*Leave a little space so the buttons don't push other applets off the panel*/
	columns = wayland_tasklist_box_columns (tasklist->list, buttons);
	button_space = (tasklist_width / columns) * 0.75;
	button_space = MIN(button_space, full_button_width);

	/* iterate over all the buttons*/
	adjust_buttons (GTK_CONTAINER (tasklist->list), button_space, columns, task);

	/*Reset the tasklist width after button adjustments*/
	if (gtk_widget_get_allocated_width (parent_box) > 1)
	{
		tasklist_width = gtk_widget_get_allocated_width (parent_box);
	}
	else
	{
		tasklist_width = MAX(gtk_widget_get_allocated_width (parent_box), tasklist_width);
	}

	tasklist_update_auto_grouping (tasklist);
	return task;
}

static gboolean
wayland_tasklist_init_if_needed (void)
{
	GdkDisplay *gdk_display;

	gdk_display = gdk_display_get_default ();
	g_return_val_if_fail (gdk_display, FALSE);
	g_return_val_if_fail (GDK_IS_WAYLAND_DISPLAY (gdk_display), FALSE);

	xfw_set_client_type (XFW_CLIENT_TYPE_PAGER);

	return TRUE;
}

GtkWidget*
wayland_tasklist_new ()
{
	if (!wayland_tasklist_init_if_needed ())
		return gtk_label_new ("Shell does not support WLR Foreign Toplevel Control");

	TasklistManager *tasklist = tasklist_manager_new ();

	if (!tasklist)
		return gtk_label_new ("Shell does not support WLR Foreign Toplevel Control");
	return tasklist->outer_box;
}

static TasklistManager *
tasklist_widget_get_tasklist (GtkWidget* tasklist_widget)
{
	return g_object_get_data (G_OBJECT (tasklist_widget), tasklist_manager_key);
}

void
wayland_tasklist_set_orientation (GtkWidget* tasklist_widget, GtkOrientation orient)
{
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	g_return_if_fail(tasklist);
	gtk_orientable_set_orientation (GTK_ORIENTABLE (tasklist->list), orient);
	gtk_orientable_set_orientation (GTK_ORIENTABLE (tasklist->outer_box), orient);
}

void
wayland_tasklist_set_middle_click_close (GtkWidget *tasklist_widget, gboolean enabled)
{
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	g_return_if_fail (tasklist);
	tasklist->middle_click_close = enabled;
}

void
wayland_tasklist_set_previews (GtkWidget *tasklist_widget, gboolean enabled, gint size)
{
#ifdef HAVE_WAYLAND_PREVIEWS
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	g_return_if_fail (tasklist);
	wayland_preview_set_size (tasklist->preview, size);
	wayland_preview_set_enabled (tasklist->preview, enabled);
#endif
}

void
wayland_tasklist_set_scroll_enabled (GtkWidget *tasklist_widget, gboolean enabled)
{
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	g_return_if_fail (tasklist);
	tasklist->scroll_enabled = enabled;
}

void
wayland_tasklist_set_show_labels (GtkWidget *tasklist_widget, gboolean show_labels)
{
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	GList *l;
	g_return_if_fail (tasklist);

	if (tasklist->show_labels == show_labels)
		return;

	tasklist->show_labels = show_labels;
	for (l = tasklist->tasks; l != NULL; l = l->next)
	{
		ToplevelTask *task = l->data;
		if (task->label)
			gtk_widget_set_visible (task->label, show_labels);
	}
	tasklist_rebuild (tasklist);
}

static void
tasklist_rebuild (TasklistManager *tasklist)
{
	GHashTableIter iter;
	gpointer key, value;
	GList *t, *l;
	GList *to_destroy = NULL;

	/* stop tracking window changes while rebuilding */
	if (tasklist->screen)
		g_signal_handlers_disconnect_by_data (tasklist->screen, tasklist);

	/* guard against re-entrant rebuilds: the show/hide of buttons during
	 * the rebuild triggers size-allocate, which would otherwise schedule
	 * another rebuild based on a half-updated grouping state */
	tasklist->rebuilding = TRUE;

	/* 1. Disconnect groups from their applications and collect every group
	 *    button so we can destroy them in one pass below. The individual
	 *    task buttons are kept alive to avoid freeing XfwWindow objects
	 *    that libxfce4windowing may not hold a strong reference to. */
	if (tasklist->apps)
	{
		g_hash_table_iter_init (&iter, tasklist->apps);
		while (g_hash_table_iter_next (&iter, &key, &value))
		{
			GroupTask *group = value;

			if (group == NULL)
				continue;

			if (group->app)
				g_signal_handlers_disconnect_by_data (group->app, group);

			if (group->button)
				to_destroy = g_list_prepend (to_destroy, group->button);

			group->members = NULL;
		}

		for (l = to_destroy; l != NULL; l = l->next)
		{
			GtkWidget *btn = GTK_WIDGET (l->data);
			if (gtk_widget_get_parent (btn))
				gtk_widget_destroy (btn);
		}
		g_list_free (to_destroy);

		g_hash_table_remove_all (tasklist->apps);
	}

	if (tasklist->window_to_group)
		g_hash_table_remove_all (tasklist->window_to_group);

	/* 2. Clear each task's grouping state. */
	for (t = tasklist->tasks; t != NULL; t = t->next)
	{
		ToplevelTask *task = t->data;

		if (task)
			task->group = NULL;
	}

	/* 3. Show every individual task button again and assign it according to
	 *    the current grouping mode. */
	for (t = tasklist->tasks; t != NULL; t = t->next)
	{
		ToplevelTask *task = t->data;

		if (task == NULL || task->button == NULL)
			continue;

		gtk_widget_show (task->button);

		if (gtk_widget_get_parent (task->button) == NULL)
			gtk_box_pack_start (GTK_BOX (tasklist->list), task->button, TRUE, TRUE, 0);

		tasklist_assign_to_group (tasklist, task);
	}

	/* 4. Re-enable screen event tracking */
	g_signal_connect (tasklist->screen, "window-opened",
			  G_CALLBACK (screen_window_opened), tasklist);
	g_signal_connect (tasklist->screen, "window-closed",
			  G_CALLBACK (screen_window_closed), tasklist);
	g_signal_connect (tasklist->screen, "active-window-changed",
			  G_CALLBACK (screen_active_window_changed), tasklist);

	tasklist->rebuilding = FALSE;

	if (gtk_orientable_get_orientation (GTK_ORIENTABLE (tasklist->outer_box)) != GTK_ORIENTATION_VERTICAL)
	{
		GList *children = gtk_container_get_children (GTK_CONTAINER (tasklist->list));
		guint visible = 0;

		for (GList *c = children; c != NULL; c = c->next)
			if (gtk_widget_get_visible (c->data))
				visible++;
		g_list_free (children);

		if (visible > 0)
		{
			GtkWidget *parent_box;
			int button_space, columns;

			parent_box = gtk_widget_get_ancestor (tasklist->outer_box, GTK_TYPE_BOX);
			tasklist_width = MAX (gtk_widget_get_allocated_width (parent_box),
					      tasklist_width);
			columns = wayland_tasklist_box_columns (tasklist->list, visible);
			button_space = (tasklist_width / columns) * 0.75;
			button_space = MIN (button_space, full_button_width);
			adjust_buttons (GTK_CONTAINER (tasklist->list), button_space, columns, NULL);
		}
	}

	gtk_widget_queue_resize (tasklist->list);
	tasklist_update_auto_grouping (tasklist);
}

void
wayland_tasklist_set_grouping (GtkWidget *tasklist_widget, WaylandTasklistGroupingType grouping)
{
	TasklistManager *tasklist = tasklist_widget_get_tasklist (tasklist_widget);
	g_return_if_fail (tasklist);

	if (tasklist->grouping == grouping)
		return;

	tasklist->grouping = grouping;

	/* when switching away from auto-grouping, stop the space-based
	 * regrouping so it doesn't fight with the new mode */
	if (grouping != WAYLAND_TASKLIST_AUTO_GROUP)
	{
		if (tasklist->auto_grouping_idle != 0)
		{
			g_source_remove (tasklist->auto_grouping_idle);
			tasklist->auto_grouping_idle = 0;
		}
		tasklist->auto_grouping = FALSE;
		tasklist->auto_grouping_applied = FALSE;
	}

	tasklist_rebuild (tasklist);
}
