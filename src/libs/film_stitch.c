/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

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

#include "bauhaus/bauhaus.h"
#include "common/darktable.h"
#include "common/film_stitch.h"
#include "common/grouping.h"
#include "common/selection.h"
#include "control/conf.h"
#include "control/control.h"
#include "control/jobs/control_jobs.h"
#include "control/signal.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "libs/lib.h"
#include "libs/lib_api.h"

#include <gtk/gtk.h>

DT_MODULE(1)

#define CONF_STITCH_ROT   "plugins/lighttable/stitch/rotation"
#define CONF_STITCH_GAIN  "plugins/lighttable/stitch/gain"
#define CONF_STITCH_HIST  "plugins/lighttable/stitch/copy_history"
#define CONF_STITCH_SCALE "plugins/lighttable/stitch/scale"

typedef struct dt_lib_film_stitch_t
{
  GtkWidget *lbl_status;
  GtkWidget *chk_rot;
  GtkWidget *chk_gain;
  GtkWidget *chk_hist;
  GtkWidget *cmb_scale;
  GtkWidget *btn_start;
  gboolean updating;
} dt_lib_film_stitch_t;

const char *name(dt_lib_module_t *self)
{
  return _("stitch large format film");
}

const char *description(dt_lib_module_t *self)
{
  return _("stitch overlapping scans of one large format sheet into a single image");
}

dt_view_type_flags_t views(dt_lib_module_t *self)
{
  return DT_VIEW_DARKROOM;
}

uint32_t container(dt_lib_module_t *self)
{
  return DT_UI_CONTAINER_PANEL_RIGHT_BOTTOM;
}

int position(const dt_lib_module_t *self)
{
  return 850;
}

gboolean expandable(dt_lib_module_t *self)
{
  return TRUE;
}

static void _sync_from_conf(dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || d->updating) return;

  const gboolean def_rot = dt_conf_key_exists(CONF_STITCH_ROT)
    ? dt_conf_get_bool(CONF_STITCH_ROT) : TRUE;
  const gboolean def_gain = dt_conf_key_exists(CONF_STITCH_GAIN)
    ? dt_conf_get_bool(CONF_STITCH_GAIN) : TRUE;
  const gboolean def_hist = dt_conf_key_exists(CONF_STITCH_HIST)
    ? dt_conf_get_bool(CONF_STITCH_HIST) : TRUE;
  const int def_scale = dt_conf_key_exists(CONF_STITCH_SCALE)
    ? CLAMP(dt_conf_get_int(CONF_STITCH_SCALE), 0, 2) : 0;

  d->updating = TRUE;
  if(d->chk_rot)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->chk_rot), def_rot);
  if(d->chk_gain)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->chk_gain), def_gain);
  if(d->chk_hist)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->chk_hist), def_hist);
  if(d->cmb_scale)
    dt_bauhaus_combobox_set(d->cmb_scale, def_scale);
  d->updating = FALSE;
}

static void _update_selection_status(dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || !d->lbl_status || !d->btn_start) return;

  GList *imgs = dt_selection_get_list(darktable.selection, FALSE, TRUE);
  int cnt = 0;
  for(GList *l = imgs; l; l = g_list_next(l))
  {
    const dt_imgid_t id = GPOINTER_TO_INT(l->data);
    if(!dt_is_valid_imgid(id)) continue;
    if(dt_grouping_is_strip_overview(id)) continue;
    cnt++;
  }
  g_list_free(imgs);

  if(cnt < 2)
  {
    gtk_label_set_text(GTK_LABEL(d->lbl_status),
                       _("select at least two scans in the filmstrip (Ctrl/Cmd+click)"));
    gtk_widget_set_sensitive(d->btn_start, FALSE);
  }
  else
  {
    gchar *txt = g_strdup_printf(_("%d scans selected, stitched in file name order"), cnt);
    gtk_label_set_text(GTK_LABEL(d->lbl_status), txt);
    g_free(txt);
    gtk_widget_set_sensitive(d->btn_start, TRUE);
  }
}

static void _rot_toggled(GtkToggleButton *btn, dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || d->updating) return;
  dt_conf_set_bool(CONF_STITCH_ROT, gtk_toggle_button_get_active(btn));
}

static void _gain_toggled(GtkToggleButton *btn, dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || d->updating) return;
  dt_conf_set_bool(CONF_STITCH_GAIN, gtk_toggle_button_get_active(btn));
}

static void _hist_toggled(GtkToggleButton *btn, dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || d->updating) return;
  dt_conf_set_bool(CONF_STITCH_HIST, gtk_toggle_button_get_active(btn));
}

static void _scale_changed(GtkWidget *widget, dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d || d->updating) return;
  const int val = CLAMP(dt_bauhaus_combobox_get(widget), 0, 2);
  dt_conf_set_int(CONF_STITCH_SCALE, val);
}

static void _start_clicked(GtkWidget *widget, dt_lib_module_t *self)
{
  (void)widget;
  dt_lib_film_stitch_t *d = self ? (dt_lib_film_stitch_t *)self->data : NULL;
  if(!d) return;

  GList *imgs = dt_selection_get_list(darktable.selection, FALSE, TRUE);
  gchar *err = NULL;
  if(!dt_film_stitch_validate(&imgs, &err))
  {
    if(err)
    {
      dt_control_log("%s", err);
      g_free(err);
    }
    g_list_free(imgs);
    return;
  }

  dt_film_stitch_params_t p = {
    .allow_rotation = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->chk_rot)),
    .gain_comp = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->chk_gain)),
    .copy_history = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->chk_hist)),
    .scale_idx = CLAMP(dt_bauhaus_combobox_get(d->cmb_scale), 0, 2)
  };
  dt_conf_set_bool(CONF_STITCH_ROT, p.allow_rotation);
  dt_conf_set_bool(CONF_STITCH_GAIN, p.gain_comp);
  dt_conf_set_bool(CONF_STITCH_HIST, p.copy_history);
  dt_conf_set_int(CONF_STITCH_SCALE, p.scale_idx);

  dt_control_stitch_images(imgs, &p);
}

static void _selection_changed_cb(gpointer instance, dt_lib_module_t *self)
{
  (void)instance;
  _update_selection_status(self);
}

static void _image_changed_cb(gpointer instance, dt_lib_module_t *self)
{
  (void)instance;
  _update_selection_status(self);
}

static void _prefs_changed_cb(gpointer instance, dt_lib_module_t *self)
{
  (void)instance;
  _sync_from_conf(self);
}

void gui_init(dt_lib_module_t *self)
{
  dt_lib_film_stitch_t *d = g_new0(dt_lib_film_stitch_t, 1);
  self->data = (void *)d;

  GtkWidget *vbox = dt_gui_vbox();
  self->widget = vbox;

  d->lbl_status = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(d->lbl_status), 0.0f);
  gtk_label_set_line_wrap(GTK_LABEL(d->lbl_status), TRUE);
  dt_gui_box_add(vbox, d->lbl_status);

  d->chk_rot = gtk_check_button_new_with_label(_("allow small rotation correction (±3°)"));
  g_signal_connect(G_OBJECT(d->chk_rot), "toggled", G_CALLBACK(_rot_toggled), self);
  dt_gui_box_add(vbox, d->chk_rot);

  d->chk_gain = gtk_check_button_new_with_label(_("match exposure and color between scans"));
  gtk_widget_set_tooltip_text(d->chk_gain, _("corrects lamp color and brightness drift between scan passes"));
  g_signal_connect(G_OBJECT(d->chk_gain), "toggled", G_CALLBACK(_gain_toggled), self);
  dt_gui_box_add(vbox, d->chk_gain);

  d->chk_hist = gtk_check_button_new_with_label(
    _("apply the reference scan's edits (without crop, rotation and dust removal)"));
  gtk_label_set_line_wrap(GTK_LABEL(gtk_bin_get_child(GTK_BIN(d->chk_hist))), TRUE);
  g_signal_connect(G_OBJECT(d->chk_hist), "toggled", G_CALLBACK(_hist_toggled), self);
  dt_gui_box_add(vbox, d->chk_hist);

  d->cmb_scale = dt_bauhaus_combobox_new_action(DT_ACTION(self));
  dt_bauhaus_widget_set_label(d->cmb_scale, NULL, N_("output size"));
  dt_bauhaus_combobox_add(d->cmb_scale, "100%");
  dt_bauhaus_combobox_add(d->cmb_scale, "75%");
  dt_bauhaus_combobox_add(d->cmb_scale, "50%");
  g_signal_connect(G_OBJECT(d->cmb_scale), "value-changed", G_CALLBACK(_scale_changed), self);
  dt_gui_box_add(vbox, d->cmb_scale);

  d->btn_start = dt_action_button_new(self, N_("start stitching"),
                                      _start_clicked, self,
                                      _("stitch overlapping scans of one large format sheet into a single image"),
                                      0, 0);
  gtk_widget_set_margin_top(d->btn_start, DT_PIXEL_APPLY_DPI(4));
  dt_gui_box_add(vbox, d->btn_start);

  _sync_from_conf(self);
  _update_selection_status(self);

  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_SELECTION_CHANGED, _selection_changed_cb);
  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_IMAGE_CHANGED, _image_changed_cb);
  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_INITIALIZE, _image_changed_cb);
  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_PREFERENCES_CHANGE, _prefs_changed_cb);
}

void gui_cleanup(dt_lib_module_t *self)
{
  g_free(self->data);
  self->data = NULL;
}

void gui_reset(dt_lib_module_t *self)
{
  dt_conf_set_bool(CONF_STITCH_ROT, TRUE);
  dt_conf_set_bool(CONF_STITCH_GAIN, TRUE);
  dt_conf_set_bool(CONF_STITCH_HIST, TRUE);
  dt_conf_set_int(CONF_STITCH_SCALE, 0);
  _sync_from_conf(self);
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_PREFERENCES_CHANGE);
}
