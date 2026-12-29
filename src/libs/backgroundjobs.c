/*
    This file is part of darktable,
    Copyright (C) 2011-2021 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "common/darktable.h"
#include "common/debug.h"
#include "common/image_cache.h"
#include "control/conf.h"
#include "control/control.h"
#include "control/progress.h"
#include "develop/develop.h"
#include "dtgtk/button.h"
#include "gui/draw.h"
#include "gui/gtk.h"
#include "libs/lib.h"
#include "libs/lib_api.h"

DT_MODULE(1)

typedef struct dt_lib_backgroundjob_element_t
{
  GtkWidget *widget;
  GtkWidget *hbox;
  GtkWidget *dot;
  GtkWidget *label;
  GtkWidget *pct_label;
  GtkWidget *pill_area;
  GtkWidget *cancel_btn;
  gboolean has_progress_bar;
  gboolean is_export;
  gboolean destroyed;
  double fraction;
  char *initial_message;
} dt_lib_backgroundjob_element_t;

/* proxy functions */
static void *_lib_backgroundjobs_added(dt_lib_module_t *self, gboolean has_progress_bar, const gchar *message);
static void _lib_backgroundjobs_destroyed(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance);
static void _lib_backgroundjobs_cancellable(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                            dt_progress_t *progress);
static void _lib_backgroundjobs_updated(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                        double value);
static void _lib_backgroundjobs_message_updated(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                                const gchar *message);


const char *name(dt_lib_module_t *self)
{
  return _("background jobs");
}

dt_view_type_flags_t views(dt_lib_module_t *self)
{
  return DT_VIEW_ALL;
}

uint32_t container(dt_lib_module_t *self)
{
  return DT_UI_CONTAINER_PANEL_LEFT_BOTTOM;
}

int position(const dt_lib_module_t *self)
{
  return 1;
}

gboolean expandable(dt_lib_module_t *self)
{
  return FALSE;
}

void gui_init(dt_lib_module_t *self)
{
  /* initialize base */
  self->widget = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_no_show_all(self->widget, TRUE);

  /* setup proxy */
  dt_pthread_mutex_lock(&darktable.control->progress_system.mutex);

  darktable.control->progress_system.proxy.module = self;
  darktable.control->progress_system.proxy.added = _lib_backgroundjobs_added;
  darktable.control->progress_system.proxy.destroyed = _lib_backgroundjobs_destroyed;
  darktable.control->progress_system.proxy.cancellable = _lib_backgroundjobs_cancellable;
  darktable.control->progress_system.proxy.updated = _lib_backgroundjobs_updated;
  darktable.control->progress_system.proxy.message_updated = _lib_backgroundjobs_message_updated;

  // iterate over darktable.control->progress_system.list and add everything that is already there and update
  // its gui_data!
  for(const GList *iter = darktable.control->progress_system.list; iter; iter = g_list_next(iter))
  {
    dt_progress_t *progress = iter->data;
    void *gui_data = dt_control_progress_get_gui_data(progress);
    free(gui_data);
    gui_data = _lib_backgroundjobs_added(self, dt_control_progress_has_progress_bar(progress),
                                         dt_control_progress_get_message(progress));
    dt_control_progress_set_gui_data(progress, gui_data);
    if(dt_control_progress_cancellable(progress)) _lib_backgroundjobs_cancellable(self, gui_data, progress);
    _lib_backgroundjobs_updated(self, gui_data, dt_control_progress_get_progress(progress));
  }

  dt_pthread_mutex_unlock(&darktable.control->progress_system.mutex);
}

void gui_cleanup(dt_lib_module_t *self)
{
  /* lets kill proxy */
  dt_pthread_mutex_lock(&darktable.control->progress_system.mutex);
  darktable.control->progress_system.proxy.module = NULL;
  darktable.control->progress_system.proxy.added = NULL;
  darktable.control->progress_system.proxy.destroyed = NULL;
  darktable.control->progress_system.proxy.cancellable = NULL;
  darktable.control->progress_system.proxy.updated = NULL;
  dt_pthread_mutex_unlock(&darktable.control->progress_system.mutex);

  if(darktable.gui && darktable.gui->ui)
  {
    GtkWidget *host = dt_ui_progress_box(darktable.gui->ui);
    if(host && !dt_gui_container_has_children(GTK_CONTAINER(host)))
      gtk_widget_hide(host);
  }
}

/** the proxy functions */

static gboolean _is_export_job_message(const char *msg)
{
  if(!msg || !msg[0]) return FALSE;
  return !g_strcmp0(msg, _("export images"))
         || g_strstr_len(msg, -1, "export") != NULL
         || g_strstr_len(msg, -1, "Export") != NULL
         || g_strstr_len(msg, -1, "导出") != NULL;
}

static GtkWidget *_get_progress_host(dt_lib_module_t *self)
{
  GtkWidget *host = darktable.gui && darktable.gui->ui
    ? dt_ui_progress_box(darktable.gui->ui)
    : NULL;
  return host ? host : self->widget;
}

static gboolean _job_card_draw_cb(GtkWidget *w, cairo_t *cr, gpointer user_data)
{
  const dt_lib_backgroundjob_element_t *inst = (const dt_lib_backgroundjob_element_t *)user_data;
  if(!inst || inst->destroyed) return FALSE;

  GtkAllocation alloc;
  gtk_widget_get_allocation(w, &alloc);
  const double width = alloc.width;
  const double height = alloc.height;
  if(width <= 2.0 || height <= 2.0) return FALSE;

  const double r = DT_PIXEL_APPLY_DPI(10);
  const double pad = 1.0;
  const double x0 = pad;
  const double y0 = pad;
  const double x1 = width - pad;
  const double y1 = height - pad;

  cairo_save(cr);
  cairo_new_sub_path(cr);
  cairo_arc(cr, x1 - r, y0 + r, r, -M_PI * 0.5, 0.0);
  cairo_arc(cr, x1 - r, y1 - r, r, 0.0, M_PI * 0.5);
  cairo_arc(cr, x0 + r, y1 - r, r, M_PI * 0.5, M_PI);
  cairo_arc(cr, x0 + r, y0 + r, r, M_PI, M_PI * 1.5);
  cairo_close_path(cr);

  cairo_set_source_rgba(cr, 0.10, 0.11, 0.12, 0.92);
  cairo_fill_preserve(cr);
  cairo_set_line_width(cr, 1.2);
  if(inst->is_export)
    cairo_set_source_rgba(cr, 0.96, 0.63, 0.18, 0.60);
  else
    cairo_set_source_rgba(cr, 0.32, 0.75, 0.98, 0.55);
  cairo_stroke(cr);
  cairo_restore(cr);

  return FALSE;
}

static gboolean _job_dot_draw_cb(GtkWidget *w, cairo_t *cr, gpointer user_data)
{
  const dt_lib_backgroundjob_element_t *inst = (const dt_lib_backgroundjob_element_t *)user_data;
  if(!inst || inst->destroyed) return FALSE;

  GtkAllocation alloc;
  gtk_widget_get_allocation(w, &alloc);
  const double cx = alloc.width * 0.5;
  const double cy = alloc.height * 0.5;
  const double rad = fmin(alloc.width, alloc.height) * 0.42;

  cairo_save(cr);
  cairo_arc(cr, cx, cy, rad, 0.0, 2.0 * M_PI);
  if(inst->is_export)
    cairo_set_source_rgba(cr, 0.98, 0.68, 0.20, 0.98);
  else
    cairo_set_source_rgba(cr, 0.38, 0.78, 1.00, 0.98);
  cairo_fill(cr);
  cairo_restore(cr);
  return FALSE;
}

static gboolean _job_pill_draw_cb(GtkWidget *w, cairo_t *cr, gpointer user_data)
{
  const dt_lib_backgroundjob_element_t *inst = (const dt_lib_backgroundjob_element_t *)user_data;
  if(!inst || inst->destroyed) return FALSE;

  GtkAllocation alloc;
  gtk_widget_get_allocation(w, &alloc);
  const double bar_w = alloc.width - 2.0;
  const double bar_h = DT_PIXEL_APPLY_DPI(9);
  if(bar_w <= bar_h) return FALSE;

  const double bar_x = 1.0;
  const double bar_y = (alloc.height - bar_h) * 0.5;
  const double r = bar_h * 0.5;

  cairo_save(cr);
  /* Track background (matching loading pill geometry) */
  cairo_new_sub_path(cr);
  cairo_arc(cr, bar_x + bar_w - r, bar_y + r, r, -M_PI * 0.5, M_PI * 0.5);
  cairo_arc(cr, bar_x + r, bar_y + r, r, M_PI * 0.5, M_PI * 1.5);
  cairo_close_path(cr);
  cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.68);
  cairo_fill_preserve(cr);
  cairo_set_line_width(cr, 1.0);
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.28);
  cairo_stroke(cr);

  /* Progress fill with distinct accent gradient */
  const double fill_w = fmax(bar_h, bar_w * CLAMP(inst->fraction, 0.03, 1.0));
  cairo_new_sub_path(cr);
  cairo_arc(cr, bar_x + fill_w - r, bar_y + r, r, -M_PI * 0.5, M_PI * 0.5);
  cairo_arc(cr, bar_x + r, bar_y + r, r, M_PI * 0.5, M_PI * 1.5);
  cairo_close_path(cr);

  cairo_pattern_t *pat = cairo_pattern_create_linear(bar_x, 0.0, bar_x + fill_w, 0.0);
  if(inst->is_export)
  {
    cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.91, 0.51, 0.10, 0.98);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, 1.00, 0.73, 0.30, 0.98);
  }
  else
  {
    cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.18, 0.55, 0.78, 0.98);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.38, 0.78, 1.00, 0.98);
  }
  cairo_set_source(cr, pat);
  cairo_fill(cr);
  cairo_pattern_destroy(pat);
  cairo_restore(cr);

  return FALSE;
}

typedef struct _added_gui_thread_t
{
  dt_lib_module_t *self;
  dt_lib_backgroundjob_element_t *instance;
} _added_gui_thread_t;

static gboolean _added_gui_thread(gpointer user_data)
{
  _added_gui_thread_t *params = (_added_gui_thread_t *)user_data;
  dt_lib_backgroundjob_element_t *inst = params->instance;
  dt_lib_module_t *self = params->self;
  free(params);

  if(!inst || inst->destroyed) return G_SOURCE_REMOVE;

  inst->widget = gtk_event_box_new();
  gtk_event_box_set_visible_window(GTK_EVENT_BOX(inst->widget), FALSE);
  gtk_widget_set_name(GTK_WIDGET(inst->widget), "export-progress-card");
  gtk_widget_set_halign(inst->widget, GTK_ALIGN_CENTER);
  g_signal_connect(inst->widget, "draw", G_CALLBACK(_job_card_draw_cb), inst);

  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(8));
  gtk_widget_set_margin_top(vbox, DT_PIXEL_APPLY_DPI(10));
  gtk_widget_set_margin_bottom(vbox, DT_PIXEL_APPLY_DPI(12));
  gtk_widget_set_margin_start(vbox, DT_PIXEL_APPLY_DPI(16));
  gtk_widget_set_margin_end(vbox, DT_PIXEL_APPLY_DPI(14));
  gtk_widget_set_size_request(vbox, DT_PIXEL_APPLY_DPI(390), -1);
  gtk_container_add(GTK_CONTAINER(inst->widget), vbox);

  inst->hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(10));
  gtk_box_pack_start(GTK_BOX(vbox), inst->hbox, FALSE, FALSE, 0);

  inst->dot = gtk_drawing_area_new();
  gtk_widget_set_size_request(inst->dot, DT_PIXEL_APPLY_DPI(10), DT_PIXEL_APPLY_DPI(10));
  gtk_widget_set_valign(inst->dot, GTK_ALIGN_CENTER);
  g_signal_connect(inst->dot, "draw", G_CALLBACK(_job_dot_draw_cb), inst);
  gtk_box_pack_start(GTK_BOX(inst->hbox), inst->dot, FALSE, FALSE, 0);

  inst->label = gtk_label_new(inst->initial_message ? inst->initial_message : "");
  dt_gui_add_class(inst->label, "dt_export_prog_title");
  gtk_widget_set_halign(inst->label, GTK_ALIGN_START);
  gtk_label_set_xalign(GTK_LABEL(inst->label), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(inst->label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_max_width_chars(GTK_LABEL(inst->label), 48);
  gtk_box_pack_start(GTK_BOX(inst->hbox), inst->label, TRUE, TRUE, 0);

  if(inst->has_progress_bar)
  {
    inst->pct_label = gtk_label_new("0%");
    PangoAttrList *attrlist = pango_attr_list_new();
    pango_attr_list_insert(attrlist, pango_attr_font_features_new("tnum"));
    gtk_label_set_attributes(GTK_LABEL(inst->pct_label), attrlist);
    pango_attr_list_unref(attrlist);
    dt_gui_add_class(inst->pct_label, inst->is_export ? "dt_export_prog_pct" : "dt_task_prog_pct");
    gtk_box_pack_start(GTK_BOX(inst->hbox), inst->pct_label, FALSE, FALSE, 0);

    inst->pill_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(inst->pill_area, DT_PIXEL_APPLY_DPI(390), DT_PIXEL_APPLY_DPI(10));
    g_signal_connect(inst->pill_area, "draw", G_CALLBACK(_job_pill_draw_cb), inst);
    gtk_box_pack_start(GTK_BOX(vbox), inst->pill_area, FALSE, FALSE, 0);
  }

  GtkWidget *host = _get_progress_host(self);
  gtk_box_pack_start(GTK_BOX(host), inst->widget, FALSE, FALSE, 0);
  gtk_widget_show_all(inst->widget);
  gtk_widget_show(host);
  if(darktable.gui && darktable.gui->ui && host == dt_ui_progress_box(darktable.gui->ui))
  {
    GtkWidget *center_base = dt_ui_center_base(darktable.gui->ui);
    GtkWidget *prog_eb = gtk_widget_get_parent(host);
    if(center_base && prog_eb && GTK_IS_OVERLAY(center_base))
    {
      gtk_overlay_reorder_overlay(GTK_OVERLAY(center_base), prog_eb, -1);
      GdkWindow *win = gtk_widget_get_window(prog_eb);
      if(win) gdk_window_raise(win);
    }
  }

  // instance cursor to tell user that, if this is a blocking job with
  // a global busy cursor, the cancel box in this widget can stop it
  dt_gui_cursor_set(inst->widget, "default", "background-job/instance");

  return G_SOURCE_REMOVE;
}

static void *_lib_backgroundjobs_added(dt_lib_module_t *self, gboolean has_progress_bar, const gchar *message)
{
  dt_lib_backgroundjob_element_t *instance = calloc(1, sizeof(dt_lib_backgroundjob_element_t));
  if(!instance) return NULL;
  _added_gui_thread_t *params = malloc(sizeof(_added_gui_thread_t));
  if(!params)
  {
    free(instance);
    return NULL;
  }

  instance->has_progress_bar = has_progress_bar;
  instance->is_export = _is_export_job_message(message);
  instance->initial_message = g_strdup(message ? message : "");
  instance->fraction = 0.0;

  params->self = self;
  params->instance = instance;
  g_main_context_invoke(NULL, _added_gui_thread, params);

  return instance;
}

typedef struct _destroyed_gui_thread_t
{
  dt_lib_module_t *self;
  dt_lib_backgroundjob_element_t *instance;
} _destroyed_gui_thread_t;

static gboolean _destroyed_gui_thread(gpointer user_data)
{
  _destroyed_gui_thread_t *params = (_destroyed_gui_thread_t *)user_data;
  dt_lib_backgroundjob_element_t *inst = params->instance;
  dt_lib_module_t *self = params->self;
  free(params);

  if(inst)
  {
    inst->destroyed = TRUE;
    GtkWidget *host = _get_progress_host(self);
    if(inst->widget && GTK_IS_WIDGET(inst->widget))
    {
      GtkWidget *parent = gtk_widget_get_parent(inst->widget);
      gtk_widget_destroy(inst->widget);
      if(parent && GTK_IS_CONTAINER(parent) && !dt_gui_container_has_children(GTK_CONTAINER(parent)))
        gtk_widget_hide(parent);
    }
    inst->widget = NULL;
    if(host && GTK_IS_CONTAINER(host) && !dt_gui_container_has_children(GTK_CONTAINER(host)))
      gtk_widget_hide(host);
    g_free(inst->initial_message);
    free(inst);
  }
  return G_SOURCE_REMOVE;
}

// remove the gui that is pointed to in instance
static void _lib_backgroundjobs_destroyed(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance)
{
  _destroyed_gui_thread_t *params = malloc(sizeof(_destroyed_gui_thread_t));
  if(!params) return;
  params->self = self;
  params->instance = instance;
  g_main_context_invoke(NULL, _destroyed_gui_thread, params);
}

static void _lib_backgroundjobs_cancel_callback_new(GtkWidget *w, gpointer user_data)
{
  (void)w;
  dt_progress_t *progress = (dt_progress_t *)user_data;
  dt_control_progress_cancel(progress);
}

typedef struct _cancellable_gui_thread_t
{
  dt_lib_backgroundjob_element_t *instance;
  dt_progress_t *progress;
} _cancellable_gui_thread_t;

static gboolean _cancellable_gui_thread(gpointer user_data)
{
  _cancellable_gui_thread_t *params = (_cancellable_gui_thread_t *)user_data;
  dt_lib_backgroundjob_element_t *inst = params->instance;

  if(inst && !inst->destroyed && inst->hbox && !inst->cancel_btn)
  {
    GtkWidget *button = dtgtk_button_new_full(dtgtk_cairo_paint_cancel, 0, NULL,
        &(dtgtk_button_config_t){
          .tooltip = _("cancel"),
          .clicked_cb = G_CALLBACK(_lib_backgroundjobs_cancel_callback_new),
          .clicked_data = params->progress,
        });
    gtk_widget_set_size_request(button, DT_PIXEL_APPLY_DPI(20), DT_PIXEL_APPLY_DPI(20));
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    inst->cancel_btn = button;
    gtk_box_pack_end(GTK_BOX(inst->hbox), GTK_WIDGET(button), FALSE, FALSE, 0);
    gtk_widget_show_all(button);
  }

  free(params);
  return G_SOURCE_REMOVE;
}

static void _lib_backgroundjobs_cancellable(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                            dt_progress_t *progress)
{
  (void)self;
  if(!dt_control_running()) return;

  _cancellable_gui_thread_t *params = malloc(sizeof(_cancellable_gui_thread_t));
  if(!params) return;
  params->instance = instance;
  params->progress = progress;
  g_main_context_invoke(NULL, _cancellable_gui_thread, params);
}

typedef struct _update_gui_thread_t
{
  dt_lib_backgroundjob_element_t *instance;
  double value;
} _update_gui_thread_t;

static gboolean _update_gui_thread(gpointer user_data)
{
  _update_gui_thread_t *params = (_update_gui_thread_t *)user_data;
  dt_lib_backgroundjob_element_t *inst = params->instance;

  if(inst && !inst->destroyed)
  {
    inst->fraction = CLAMP(params->value, 0.0, 1.0);
    if(inst->pct_label)
    {
      const int pct = (int)(inst->fraction * 100.0 + 0.5);
      gchar *txt = g_strdup_printf("%d%%", pct);
      gtk_label_set_text(GTK_LABEL(inst->pct_label), txt);
      g_free(txt);
    }
    if(inst->pill_area)
      gtk_widget_queue_draw(inst->pill_area);
  }

  free(params);
  return G_SOURCE_REMOVE;
}

static void _lib_backgroundjobs_updated(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                        double value)
{
  (void)self;
  if(!dt_control_running()) return;

  _update_gui_thread_t *params = malloc(sizeof(_update_gui_thread_t));
  if(!params) return;
  params->instance = instance;
  params->value = value;
  g_main_context_invoke(NULL, _update_gui_thread, params);
}

typedef struct _update_label_gui_thread_t
{
  dt_lib_backgroundjob_element_t *instance;
  char *message;
} _update_label_gui_thread_t;

static gboolean _update_message_gui_thread(gpointer user_data)
{
  _update_label_gui_thread_t *params = (_update_label_gui_thread_t *)user_data;
  dt_lib_backgroundjob_element_t *inst = params->instance;

  if(inst && !inst->destroyed)
  {
    if(inst->label)
      gtk_label_set_text(GTK_LABEL(inst->label), params->message ? params->message : "");
    if(!inst->is_export && _is_export_job_message(params->message))
    {
      inst->is_export = TRUE;
      if(inst->pct_label)
      {
        dt_gui_remove_class(inst->pct_label, "dt_task_prog_pct");
        dt_gui_add_class(inst->pct_label, "dt_export_prog_pct");
      }
      if(inst->widget) gtk_widget_queue_draw(inst->widget);
      if(inst->dot) gtk_widget_queue_draw(inst->dot);
      if(inst->pill_area) gtk_widget_queue_draw(inst->pill_area);
    }
  }

  g_free(params->message);
  free(params);
  return G_SOURCE_REMOVE;
}

static void _lib_backgroundjobs_message_updated(dt_lib_module_t *self, dt_lib_backgroundjob_element_t *instance,
                                                const char *message)
{
  (void)self;
  if(!dt_control_running()) return;

  _update_label_gui_thread_t *params = malloc(sizeof(_update_label_gui_thread_t));
  if(!params) return;
  params->instance = instance;
  params->message = g_strdup(message);
  g_main_context_invoke(NULL, _update_message_gui_thread, params);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
