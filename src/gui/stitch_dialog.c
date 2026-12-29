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

#include "gui/stitch_dialog.h"
#include "common/darktable.h"
#include "common/film_stitch.h"
#include "control/conf.h"
#include "control/control.h"
#include "control/jobs/control_jobs.h"
#include "control/signal.h"
#include "gui/gtk.h"

#ifdef GDK_WINDOWING_QUARTZ
#include "osx/osx.h"
#endif

#include <gtk/gtk.h>

void dt_gui_stitch_dialog_run(GList *imgs)
{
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

  const int count = (int)g_list_length(imgs);

  GtkWidget *dialog = gtk_dialog_new_with_buttons
    (_("stitch large format film"),
     GTK_WINDOW(dt_ui_main_window(darktable.gui->ui)),
     GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
     _("_cancel"), GTK_RESPONSE_CANCEL,
     _("start stitching"), GTK_RESPONSE_ACCEPT,
     NULL);
  gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);

#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_disallow_fullscreen(dialog);
#endif

  GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(8));
  gtk_widget_set_margin_start(vbox, DT_PIXEL_APPLY_DPI(12));
  gtk_widget_set_margin_end(vbox, DT_PIXEL_APPLY_DPI(12));
  gtk_widget_set_margin_top(vbox, DT_PIXEL_APPLY_DPI(12));
  gtk_widget_set_margin_bottom(vbox, DT_PIXEL_APPLY_DPI(12));
  gtk_container_add(GTK_CONTAINER(content), vbox);

  gchar *summary = g_strdup_printf(_("%d scans selected, stitched in file name order"), count);
  GtkWidget *lbl_sum = gtk_label_new(summary);
  g_free(summary);
  gtk_label_set_xalign(GTK_LABEL(lbl_sum), 0.0f);
  gtk_box_pack_start(GTK_BOX(vbox), lbl_sum, FALSE, FALSE, 0);

  const gboolean def_rot = dt_conf_key_exists("plugins/lighttable/stitch/rotation")
    ? dt_conf_get_bool("plugins/lighttable/stitch/rotation") : TRUE;
  const gboolean def_gain = dt_conf_key_exists("plugins/lighttable/stitch/gain")
    ? dt_conf_get_bool("plugins/lighttable/stitch/gain") : TRUE;
  const gboolean def_hist = dt_conf_key_exists("plugins/lighttable/stitch/copy_history")
    ? dt_conf_get_bool("plugins/lighttable/stitch/copy_history") : TRUE;
  const int def_scale = dt_conf_key_exists("plugins/lighttable/stitch/scale")
    ? CLAMP(dt_conf_get_int("plugins/lighttable/stitch/scale"), 0, 2) : 0;

  GtkWidget *chk_rot = gtk_check_button_new_with_label(_("allow small rotation correction (±3°)"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk_rot), def_rot);
  gtk_box_pack_start(GTK_BOX(vbox), chk_rot, FALSE, FALSE, 0);

  GtkWidget *chk_gain = gtk_check_button_new_with_label(_("match exposure and color between scans"));
  gtk_widget_set_tooltip_text(chk_gain, _("corrects lamp color and brightness drift between scan passes"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk_gain), def_gain);
  gtk_box_pack_start(GTK_BOX(vbox), chk_gain, FALSE, FALSE, 0);

  GtkWidget *chk_hist = gtk_check_button_new_with_label(
    _("apply the reference scan's edits (without crop, rotation and dust removal)"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk_hist), def_hist);
  gtk_box_pack_start(GTK_BOX(vbox), chk_hist, FALSE, FALSE, 0);

  GtkWidget *scale_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(8));
  GtkWidget *lbl_scale = gtk_label_new(_("output size"));
  gtk_label_set_xalign(GTK_LABEL(lbl_scale), 0.0f);
  GtkWidget *cmb_scale = gtk_combo_box_text_new();
  gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cmb_scale), "100%");
  gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cmb_scale), "75%");
  gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cmb_scale), "50%");
  gtk_combo_box_set_active(GTK_COMBO_BOX(cmb_scale), def_scale);
  gtk_box_pack_start(GTK_BOX(scale_row), lbl_scale, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(scale_row), cmb_scale, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(vbox), scale_row, FALSE, FALSE, 0);

  gtk_widget_show_all(dialog);
  const gint resp = gtk_dialog_run(GTK_DIALOG(dialog));

  dt_film_stitch_params_t p = {
    .allow_rotation = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(chk_rot)),
    .gain_comp = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(chk_gain)),
    .copy_history = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(chk_hist)),
    .scale_idx = CLAMP(gtk_combo_box_get_active(GTK_COMBO_BOX(cmb_scale)), 0, 2)
  };
  gtk_widget_destroy(dialog);

  if(resp == GTK_RESPONSE_ACCEPT)
  {
    dt_conf_set_bool("plugins/lighttable/stitch/rotation", p.allow_rotation);
    dt_conf_set_bool("plugins/lighttable/stitch/gain", p.gain_comp);
    dt_conf_set_bool("plugins/lighttable/stitch/copy_history", p.copy_history);
    dt_conf_set_int("plugins/lighttable/stitch/scale", p.scale_idx);
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_PREFERENCES_CHANGE);
    dt_control_stitch_images(imgs, &p);
  }
  else
  {
    g_list_free(imgs);
  }
}
