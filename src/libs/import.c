/*
    This file is part of darktable,
    Copyright (C) 2011-2026 darktable developers.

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

#include "common/collection.h"
#include "common/darktable.h"
#include "common/file_location.h"
#include "common/exif.h"
#include "common/metadata.h"
#include "common/datetime.h"
#include "control/conf.h"
#include "control/control.h"

#ifdef HAVE_GPHOTO2
#include "control/jobs/camera_jobs.h"
#endif

#include "dtgtk/button.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "gui/draw.h"
#include "gui/import_metadata.h"
#include "gui/preferences.h"
#include "imageio/imageio_common.h"  // for dt_imageio_is_raw_by_extension()
#include "libs/lib.h"
#include "libs/lib_api.h"

#ifdef GDK_WINDOWING_QUARTZ
#include "osx/osx.h"
#endif

#include <glib/gstdio.h>
#include <math.h>
#include <strings.h>
#include <tiffio.h>
#include <librsvg/rsvg.h>

// ugh, ugly hack. why do people break stuff all the time?
#ifndef RSVG_CAIRO_H
#include <librsvg/rsvg-cairo.h>
#endif

#ifdef USE_LUA
#include "lua/widget/widget.h"
#endif

DT_MODULE(1)

static void _import_from_dialog_new(dt_lib_module_t* self);
static void _import_from_dialog_run(dt_lib_module_t* self);
static void _import_from_dialog_free(dt_lib_module_t* self);
static void _do_select_all(dt_lib_module_t* self);
static void _do_select_none(dt_lib_module_t* self);
static uint32_t _do_select_new(dt_lib_module_t* self);
static gboolean _update_files_list(dt_lib_module_t* self);
static gboolean _update_files_list_ex(dt_lib_module_t* self, const gboolean preserve_checks);
static void _update_folders_list(dt_lib_module_t* self);
static void _update_images_number(dt_lib_module_t* self,
                                  const guint nb_sel);
static void _lib_import_select_folder(GtkWidget *widget,
                                      dt_lib_module_t *self);

typedef enum dt_import_cols_t
{
  DT_IMPORT_SEL_THUMB = 0,      // active / inactive thumbnails
  DT_IMPORT_THUMB,              // thumbnail
  DT_IMPORT_UI_FILENAME,        // displayed filename
  DT_IMPORT_FILENAME,           // filename
  DT_IMPORT_UI_DATETIME,        // displayed datetime
  DT_IMPORT_UI_EXISTS,          // whether the image is already imported
  DT_IMPORT_DATETIME,           // file datetime
  DT_IMPORT_NUM_COLS
} dt_import_cols_t;

typedef enum dt_folder_cols_t
{
  DT_FOLDER_PATH = 0,
  DT_FOLDER_NAME,
  DT_FOLDER_EXPANDED,
  DT_FOLDER_ROOT_ORDER,
  DT_FOLDER_NUM_COLS
} dt_folder_cols_t;

typedef enum dt_import_case_t
{
  DT_IMPORT_INPLACE = 0,
  DT_IMPORT_COPY,
  DT_IMPORT_CAMERA,
  DT_IMPORT_TETHER
} dt_import_case_t;

static const char *const _import_text[] =
{
  [DT_IMPORT_INPLACE] = N_("add to library"),
  [DT_IMPORT_COPY   ] = N_("copy & import"),
  [DT_IMPORT_CAMERA ] = N_("copy & import from camera"),
  [DT_IMPORT_TETHER ] = N_("tethered shoot"),
};

typedef struct dt_import_grid_item_t
{
  char *fullname;
  char *relname;
  char *basename;
  char *disp_multi;
  char *sort_key;
  time_t mtime;
  gboolean checked;
  gboolean exists_inplace;
  gboolean exists_copy;
  GdkPixbuf *pixbuf;
  gboolean thumb_queued;
} dt_import_grid_item_t;

typedef struct _import_cached_item_t
{
  GdkPixbuf *pixbuf;
  gboolean checked;
  gboolean has_checked;
} _import_cached_item_t;

typedef struct _import_scan_ctx_t
{
  dt_lib_module_t *self;
  GCancellable *cancellable;
  gint gen;
  gint refs;
} _import_scan_ctx_t;

typedef struct dt_lib_import_t
{
#ifdef HAVE_GPHOTO2
  dt_camera_t *camera;
#endif
  GtkButton *import_inplace;
  GCancellable *cancel_iter;

  GtkWidget *ignore_exif, *rating, *apply_metadata, *recursive;
  GtkWidget *import_new;
  dt_import_metadata_t metadata;
  GtkBox *devices;
  dt_import_case_t import_case;
  struct
  {
    GtkWidget *dialog;
    GtkListStore *store;
    GtkWidget *w;
    GtkTreeView *treeview;
    GtkWidget *thumbs;
    GtkTreeView *folderview;
    GtkTreeViewColumn *foldercol;
    GtkTreeIter iter;
    guint event;
    guint nb;
    GdkPixbuf *eye;
    GtkTreeViewColumn *pixcol;
    GtkWidget *img_nb;
    GtkGrid *patterns;
    GtkWidget *datetime;
    dt_gui_collapsible_section_t cs;
    guint fn_line;
    GtkWidget *info;

    GPtrArray *grid_items;
    GtkWidget *grid_area;
    GtkWidget *grid_scroll;
    GtkWidget *mode_add_btn;
    GtkWidget *mode_copy_btn;
    GtkWidget *mode_desc_lbl;
    GtkWidget *dest_bar;
    GtkWidget *dest_entry;
    GtkWidget *thumb_scale;
    int thumb_px;
    int last_clicked_idx;
    int hover_idx;
    GThreadPool *thumb_pool;
    volatile gint thumb_gen;
    guint idle_feed_id;
    gboolean updating_mode;
    cairo_surface_t *folder_surface;

    GPtrArray *selected_folders;
    GHashTable *seen_files;
    GHashTable *seen_dirs;
    GHashTable *prev_grid_cache;
    GtkTreePath *folder_anchor_path;
    GtkWidget *folder_sel_lbl;
    gboolean multi_dir_items;
    gchar *first_item_dir;
    gint scan_gen;
  } from;
  GtkWidget *hidden_params_box;
  GtkWidget *select_all;
  GtkWidget *select_new;
  GtkWidget *select_none;
  GtkWidget *do_select_none;

  dt_gui_collapsible_section_t cs;

  gboolean is_importing;
  GList *to_be_visited;

#ifdef USE_LUA
  GtkWidget *extra_lua_widgets;
#endif
} dt_lib_import_t;

const char *name(dt_lib_module_t *self)
{
  return _("import");
}

gboolean has_preset_label(dt_lib_module_t *self)
{
  return TRUE;
}

dt_view_type_flags_t views(dt_lib_module_t *self)
{
  return DT_VIEW_LIGHTTABLE;
}

uint32_t container(dt_lib_module_t *self)
{
  return DT_UI_CONTAINER_PANEL_LEFT_CENTER;
}

int position(const dt_lib_module_t *self)
{
  return 999;
}

#ifdef HAVE_GPHOTO2

/* show import from camera dialog */
static void _lib_import_from_camera_callback(GtkButton *button,
                                             dt_lib_module_t *self)
{
  dt_camctl_t *camctl = (dt_camctl_t *)darktable.camctl;
  camctl->import_ui = TRUE;

  dt_lib_import_t *d = self->data;
  d->import_case = DT_IMPORT_CAMERA;
  _import_from_dialog_new(self);
  _import_from_dialog_run(self);
  _import_from_dialog_free(self);
  camctl->import_ui = FALSE;
}

/* enter tethering mode for camera */
static void _lib_import_tethered_callback(GtkToggleButton *button,
                                          gpointer data)
{
  /* select camera to work with before switching mode */
  dt_camctl_select_camera(darktable.camctl, (dt_camera_t *)data);
  dt_ctl_switch_mode_to("tethering");
}

static void _lib_import_mount_callback(GtkToggleButton *button,
                                       gpointer data)
{
  dt_camera_unused_t *camera = (dt_camera_unused_t *)data;
  camera->trymount = TRUE;
  dt_camctl_t *camctl = (dt_camctl_t *)darktable.camctl;
  camctl->tickmask = 3;
}

static void _lib_import_unmount_callback(GtkToggleButton *button,
                                         gpointer data)
{
  dt_camera_t *camera = (dt_camera_t *)data;
  camera->unmount = TRUE;
  dt_camctl_t *camctl = (dt_camctl_t *)darktable.camctl;
  camctl->tickmask = 3;
}

/** update the device list */
void gui_update(dt_lib_module_t *self)
{
  // TODO the (shortcuts to) the buttons directly pass a pointer to camera
  // which might already be deleted in a race with the polling thread.
  // Also shortcuts always refer to the last camera in the list.
  // This should really be changed to have a fixed set of (un)hidden buttons
  // that work on the "selected" camera (in a, resizable, treeview).
  dt_camctl_t *camctl = (dt_camctl_t *)darktable.camctl;
  dt_pthread_mutex_lock(&camctl->lock);

  if(camctl->changed_camera)
  {
    dt_lib_import_t *d = self->data;

    /* cleanup of widgets in devices container*/
    dt_gui_container_remove_children(GTK_CONTAINER(d->devices));
    GtkWidget *button = NULL;

    // Add detected supported devices
    char buffer[512] = { 0 };
    for(GList *citem = camctl->cameras; citem; citem = g_list_next(citem))
    {
      dt_camera_t *camera = citem->data;

      /* add camera label */
      GtkWidget *label = dt_ui_section_label_new(_(camera->model));
      gtk_box_pack_start(GTK_BOX(d->devices), label, TRUE, TRUE, 0);

      /* set camera summary if available */
      if(*camera->summary.text)
      {
        gtk_widget_set_tooltip_text(label, camera->summary.text);
      }
      else
      {
        snprintf(buffer, sizeof(buffer),
                 _("device \"%s\" connected on port \"%s\"."),
                 camera->model,
                 camera->port);
        gtk_widget_set_tooltip_text(label, buffer);
      }

      /* add camera actions buttons */
      GtkWidget *vbx = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
      if(camera->can_import)
      {
        button = dt_action_button_new(self, _import_text[DT_IMPORT_CAMERA],
                                      _lib_import_from_camera_callback, self, NULL, 0, 0);
        gtk_box_pack_start(GTK_BOX(vbx), button, FALSE, FALSE, 0);
        d->camera = camera;
        gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(button)), GTK_ALIGN_CENTER);
        dt_gui_add_help_link(button, "import_camera");
      }
      if(camera->can_tether)
      {
        button = dt_action_button_new(self, _import_text[DT_IMPORT_TETHER],
                                      _lib_import_tethered_callback, camera, NULL, 0, 0);
        gtk_box_pack_start(GTK_BOX(vbx), button, FALSE, FALSE, 0);
        gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(button)), GTK_ALIGN_CENTER);
        dt_gui_add_help_link(button, "import_camera");
      }

      button = dt_action_button_new(self, N_("unmount camera"),
                                    _lib_import_unmount_callback, camera, NULL, 0, 0);
      gtk_box_pack_start(GTK_BOX(vbx), button, FALSE, FALSE, 0);
      gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(button)), GTK_ALIGN_CENTER);
      dt_gui_add_help_link(button, "mount_camera");

      gtk_box_pack_start(GTK_BOX(d->devices), vbx, FALSE, FALSE, 0);
    }

    // Add list of locked cameras
    for(GList *citem = camctl->unused_cameras; citem; citem = g_list_next(citem))
    {
      dt_camera_unused_t *camera = citem->data;
      GtkWidget *label = dt_ui_section_label_new(_(camera->model));
      gtk_box_pack_start(GTK_BOX(d->devices), label, FALSE, FALSE, 0);

      if(camera->used)
        gtk_widget_set_tooltip_text
          (label,
           _("camera is locked by another application\n"
             "make sure it is no longer mounted\nor quit the locking application"));
      else if(camera->boring)
        gtk_widget_set_tooltip_text
          (label,
           _("tethering and importing is disabled for this camera"));

      button = dt_action_button_new(self, N_("mount camera"),
                                    _lib_import_mount_callback, camera, NULL, 0, 0);
      gtk_box_pack_start(GTK_BOX(d->devices), button, FALSE, FALSE, 0);
      gtk_widget_set_halign(gtk_bin_get_child(GTK_BIN(button)), GTK_ALIGN_CENTER);
      dt_gui_add_help_link(button, "mount_camera");
    }
    gtk_widget_show_all(GTK_WIDGET(d->devices));

    camctl->changed_camera = FALSE;
  }
  camctl->import_ui = FALSE;
  dt_pthread_mutex_unlock(&camctl->lock);
}

static void _free_camera_files(gpointer data)
{
  dt_camera_files_t *file = (dt_camera_files_t *)data;
  g_free(file->filename);
  g_free(file);
}

static guint _import_from_camera_set_file_list(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;

  GList *imgs = dt_camctl_get_images_list(darktable.camctl, d->camera);
  int nb = 0;
  const gboolean include_nonraws = !dt_conf_get_bool("ui_last/import_ignore_nonraws");
  for(GList *img = imgs; img; img = g_list_next(img))
  {
    dt_camera_files_t *file = img->data;
    const char *ext = g_strrstr(file->filename, ".");
    // Either we are not rejecting non-raw, or the file extension
    // belongs to the raw format
    if(include_nonraws ||
       (ext && ((dt_imageio_is_raw_by_extension(ext)) ||
                !g_ascii_strncasecmp(ext, ".dng", sizeof(".dng")))))
    {
      const time_t datetime = file->timestamp;
      GDateTime *dt_datetime = g_date_time_new_from_unix_local(datetime);
      gchar *dt_txt = g_date_time_format(dt_datetime, "%x %X");
      gchar *basename = g_path_get_basename(file->filename);
      char dtid[DT_DATETIME_EXIF_LENGTH];
      dt_datetime_unix_to_exif(dtid, sizeof(dtid), &datetime);
      const gboolean already_imported = dt_metadata_already_imported(basename, dtid);
      g_free(basename);
      gtk_list_store_insert_with_values(d->from.store, NULL, -1,
                         DT_IMPORT_UI_EXISTS, already_imported ? "✔" : " ",
                         DT_IMPORT_UI_FILENAME, file->filename,
                         DT_IMPORT_FILENAME, file->filename,
                         DT_IMPORT_UI_DATETIME, dt_txt,
                         DT_IMPORT_DATETIME, datetime,
                         DT_IMPORT_THUMB, d->from.eye, -1);
      nb++;
      g_free(dt_txt);
      g_date_time_unref(dt_datetime);
    }
  }
  g_list_free_full(imgs, _free_camera_files);
  return nb;
}

#endif // HAVE_GPHOTO2

#ifdef USE_LUA
static void reset_child(GtkWidget* child, gpointer user_data)
{
  dt_lua_async_call_alien(dt_lua_widget_trigger_callback,
      0,NULL,NULL,
      LUA_ASYNC_TYPENAME,"lua_widget",child, // the GtkWidget is an alias for the lua_widget
      LUA_ASYNC_TYPENAME,"const char*","reset",
      LUA_ASYNC_DONE);
}

// remove the extra portion from the filechooser before destroying it
static void detach_lua_widgets(GtkWidget *extra_lua_widgets)
{
  GtkWidget *parent = gtk_widget_get_parent(extra_lua_widgets);
  gtk_container_remove(GTK_CONTAINER(parent), extra_lua_widgets);
}
#endif

static GMutex _import_thumb_mutex;

static gboolean _tiff_seek64(FILE *fp, const uint64_t off)
{
#ifdef _WIN32
  return _fseeki64(fp, (int64_t)off, SEEK_SET) == 0;
#else
  return fseeko(fp, (off_t)off, SEEK_SET) == 0;
#endif
}

static uint16_t _tiff_u16(const uint8_t *p, const gboolean le)
{
  return le ? (uint16_t)(p[0] | ((uint16_t)p[1] << 8))
            : (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t _tiff_u32(const uint8_t *p, const gboolean le)
{
  return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
            : (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

static uint64_t _tiff_u64(const uint8_t *p, const gboolean le)
{
  if(le)
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24)
           | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
  else
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32)
           | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static float _tiff_f32(const uint8_t *p, const gboolean le)
{
  const uint32_t u = _tiff_u32(p, le);
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

static size_t _tiff_type_size(const uint16_t typ)
{
  switch(typ)
  {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: case 13: return 4;
    case 5: case 10: case 12: case 16: case 17: case 18: return 8;
    default: return 0;
  }
}

typedef struct _tiff_ifd_cand_t
{
  uint32_t iw;
  uint32_t ih;
  uint32_t rows_per_strip;
  uint16_t bps;
  uint16_t spp;
  uint16_t compression;
  uint16_t planar;
  uint16_t photometric;
  uint16_t sample_format;
  gboolean is_tiled;
  gboolean has_strips;
  uint16_t strip_off_type;
  uint64_t strip_off_count;
  uint64_t strip_off_val;
  uint8_t strip_off_inline[8];
  float black[4];
  float white[4];
  gboolean has_black;
  gboolean has_white;
} _tiff_ifd_cand_t;

static gboolean _tiff_read_numeric_array(FILE *fp, const gboolean le, const gboolean bigtiff,
                                         const uint16_t typ, const uint64_t cnt,
                                         const uint64_t val_off, const uint8_t *inline_bytes,
                                         double *out_vals, const size_t max_vals)
{
  const size_t tsz = _tiff_type_size(typ);
  if(tsz == 0 || cnt == 0 || max_vals == 0) return FALSE;
  const size_t n = (size_t)MIN(cnt, (uint64_t)max_vals);
  const size_t inline_max = bigtiff ? 8 : 4;
  uint8_t buf[64];
  const size_t need = n * tsz;
  if(need > sizeof(buf)) return FALSE;
  const uint8_t *src = buf;
  if(cnt * tsz <= inline_max)
  {
    src = inline_bytes;
  }
  else
  {
    if(!_tiff_seek64(fp, val_off)) return FALSE;
    if(fread(buf, 1, need, fp) != need) return FALSE;
  }
  for(size_t i = 0; i < n; i++)
  {
    const uint8_t *p = src + i * tsz;
    if(typ == 1 || typ == 6) out_vals[i] = (double)p[0];
    else if(typ == 3) out_vals[i] = (double)_tiff_u16(p, le);
    else if(typ == 4 || typ == 13) out_vals[i] = (double)_tiff_u32(p, le);
    else if(typ == 16 || typ == 18) out_vals[i] = (double)_tiff_u64(p, le);
    else if(typ == 5)
    {
      const uint32_t num = _tiff_u32(p, le);
      const uint32_t den = _tiff_u32(p + 4, le);
      out_vals[i] = den ? ((double)num / (double)den) : 0.0;
    }
    else if(typ == 10)
    {
      const int32_t num = (int32_t)_tiff_u32(p, le);
      const int32_t den = (int32_t)_tiff_u32(p + 4, le);
      out_vals[i] = den ? ((double)num / (double)den) : 0.0;
    }
    else if(typ == 11)
    {
      out_vals[i] = (double)_tiff_f32(p, le);
    }
    else
      return FALSE;
  }
  return TRUE;
}

static void _tiff_scan_ifd(FILE *fp, const gboolean le, const gboolean bigtiff,
                           const uint64_t ifd_off, const int depth, int *ifd_budget,
                           const float parent_black[4], const gboolean parent_has_black,
                           const float parent_white[4], const gboolean parent_has_white,
                           _tiff_ifd_cand_t *best)
{
  if(!ifd_off || depth > 4 || *ifd_budget <= 0) return;
  (*ifd_budget)--;
  if(!_tiff_seek64(fp, ifd_off)) return;

  uint64_t n_entries = 0;
  if(bigtiff)
  {
    uint8_t cnt_buf[8];
    if(fread(cnt_buf, 1, 8, fp) != 8) return;
    n_entries = _tiff_u64(cnt_buf, le);
  }
  else
  {
    uint8_t cnt_buf[2];
    if(fread(cnt_buf, 1, 2, fp) != 2) return;
    n_entries = _tiff_u16(cnt_buf, le);
  }
  if(n_entries == 0 || n_entries > 4096) return;

  const size_t entry_sz = bigtiff ? 20 : 12;
  uint8_t *entries = g_malloc((size_t)n_entries * entry_sz);
  if(!entries) return;
  if(fread(entries, 1, (size_t)n_entries * entry_sz, fp) != (size_t)n_entries * entry_sz)
  {
    g_free(entries);
    return;
  }

  uint64_t next_ifd = 0;
  if(bigtiff)
  {
    uint8_t nb[8];
    if(fread(nb, 1, 8, fp) == 8) next_ifd = _tiff_u64(nb, le);
  }
  else
  {
    uint8_t nb[4];
    if(fread(nb, 1, 4, fp) == 4) next_ifd = _tiff_u32(nb, le);
  }

  _tiff_ifd_cand_t cur = { 0 };
  cur.bps = 1;
  cur.spp = 1;
  cur.compression = 1;
  cur.planar = 1;
  cur.photometric = 2;
  cur.sample_format = 1;
  cur.has_black = parent_has_black;
  cur.has_white = parent_has_white;
  for(int c = 0; c < 4; c++)
  {
    cur.black[c] = parent_has_black ? parent_black[c] : 0.0f;
    cur.white[c] = parent_has_white ? parent_white[c] : 0.0f;
  }

  uint64_t sub_offs[8] = { 0 };
  int n_subs = 0;

  for(uint64_t i = 0; i < n_entries; i++)
  {
    const uint8_t *e = entries + i * entry_sz;
    const uint16_t tag = _tiff_u16(e, le);
    const uint16_t typ = _tiff_u16(e + 2, le);
    const uint64_t cnt = bigtiff ? _tiff_u64(e + 4, le) : (uint64_t)_tiff_u32(e + 4, le);
    const uint8_t *inline_bytes = bigtiff ? (e + 12) : (e + 8);
    const uint64_t val_off = bigtiff ? _tiff_u64(inline_bytes, le) : (uint64_t)_tiff_u32(inline_bytes, le);
    double tmp[4];

    switch(tag)
    {
      case 256: // ImageWidth
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.iw = (uint32_t)tmp[0];
        break;
      case 257: // ImageLength
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.ih = (uint32_t)tmp[0];
        break;
      case 258: // BitsPerSample
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.bps = (uint16_t)tmp[0];
        break;
      case 259: // Compression
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.compression = (uint16_t)tmp[0];
        break;
      case 262: // PhotometricInterpretation
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.photometric = (uint16_t)tmp[0];
        break;
      case 273: // StripOffsets
        cur.has_strips = (cnt > 0);
        cur.strip_off_type = typ;
        cur.strip_off_count = cnt;
        cur.strip_off_val = val_off;
        memcpy(cur.strip_off_inline, inline_bytes, bigtiff ? 8 : 4);
        break;
      case 277: // SamplesPerPixel
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.spp = (uint16_t)tmp[0];
        break;
      case 278: // RowsPerStrip
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.rows_per_strip = (uint32_t)tmp[0];
        break;
      case 284: // PlanarConfiguration
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.planar = (uint16_t)tmp[0];
        break;
      case 322: // TileWidth
        cur.is_tiled = TRUE;
        break;
      case 330: // SubIFDs
      {
        double sarr[8];
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, sarr, 8))
        {
          n_subs = (int)MIN(cnt, 8ULL);
          for(int s = 0; s < n_subs; s++) sub_offs[s] = (uint64_t)sarr[s];
        }
        break;
      }
      case 339: // SampleFormat
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 1))
          cur.sample_format = (uint16_t)tmp[0];
        break;
      case 50714: // BlackLevel
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 4))
        {
          cur.has_black = TRUE;
          const int nc = (int)MIN(cnt, 4ULL);
          for(int c = 0; c < 4; c++) cur.black[c] = (float)tmp[c < nc ? c : 0];
        }
        break;
      case 50717: // WhiteLevel
        if(_tiff_read_numeric_array(fp, le, bigtiff, typ, cnt, val_off, inline_bytes, tmp, 4))
        {
          cur.has_white = TRUE;
          const int nc = (int)MIN(cnt, 4ULL);
          for(int c = 0; c < 4; c++) cur.white[c] = (float)tmp[c < nc ? c : 0];
        }
        break;
      default:
        break;
    }
  }
  g_free(entries);

  const gboolean photo_ok = (cur.photometric == 0 || cur.photometric == 1
                             || cur.photometric == 2 || cur.photometric == 34892);
  const gboolean fmt_ok = (cur.sample_format == 1 || (cur.bps == 32 && cur.sample_format == 3));
  const gboolean bps_ok = (cur.bps == 8 || cur.bps == 16 || cur.bps == 32);
  if(cur.iw > 0 && cur.ih > 0 && cur.iw <= 131072 && !cur.is_tiled && cur.has_strips
     && cur.compression == 1 && cur.planar == 1 && photo_ok && fmt_ok && bps_ok
     && cur.spp >= 1 && cur.spp <= 4)
  {
    if((uint64_t)cur.iw * cur.ih > (uint64_t)best->iw * best->ih)
      *best = cur;
  }

  for(int s = 0; s < n_subs; s++)
    _tiff_scan_ifd(fp, le, bigtiff, sub_offs[s], depth + 1, ifd_budget,
                   cur.black, cur.has_black, cur.white, cur.has_white, best);

  if(next_ifd)
    _tiff_scan_ifd(fp, le, bigtiff, next_ifd, depth, ifd_budget,
                   parent_black, parent_has_black, parent_white, parent_has_white, best);
}

static inline float _tiff_sample_chan(const uint8_t *px_ptr, const int c, const uint16_t bps,
                                      const uint16_t sample_format, const gboolean le)
{
  if(bps == 8)
    return (float)px_ptr[c];
  if(bps == 16)
    return (float)_tiff_u16(px_ptr + (size_t)c * 2, le);
  if(sample_format == 3)
    return _tiff_f32(px_ptr + (size_t)c * 4, le);
  return (float)_tiff_u32(px_ptr + (size_t)c * 4, le) / 4294967295.0f;
}

static GdkPixbuf *_import_decode_tiff_dng_fast(const char *filename, const int target_px)
{
  FILE *fp = g_fopen(filename, "rb");
  if(!fp) return NULL;

  uint8_t hdr[16];
  if(fread(hdr, 1, 8, fp) != 8)
  {
    fclose(fp);
    return NULL;
  }
  const gboolean le = (hdr[0] == 'I' && hdr[1] == 'I');
  const gboolean be = (hdr[0] == 'M' && hdr[1] == 'M');
  if(!le && !be)
  {
    fclose(fp);
    return NULL;
  }
  const uint16_t magic = _tiff_u16(hdr + 2, le);
  const gboolean bigtiff = (magic == 43);
  if(magic != 42 && !bigtiff)
  {
    fclose(fp);
    return NULL;
  }
  uint64_t ifd0_off = 0;
  if(bigtiff)
  {
    if(fread(hdr + 8, 1, 8, fp) != 8)
    {
      fclose(fp);
      return NULL;
    }
    ifd0_off = _tiff_u64(hdr + 8, le);
  }
  else
  {
    ifd0_off = (uint64_t)_tiff_u32(hdr + 4, le);
  }

  _tiff_ifd_cand_t best = { 0 };
  const float def_zero[4] = { 0 };
  int budget = 16;
  _tiff_scan_ifd(fp, le, bigtiff, ifd0_off, 0, &budget, def_zero, FALSE, def_zero, FALSE, &best);

  if(best.iw == 0 || best.ih == 0 || best.strip_off_count == 0)
  {
    fclose(fp);
    return NULL;
  }

  const uint32_t rps = (best.rows_per_strip > 0) ? best.rows_per_strip : best.ih;
  const uint64_t n_strips = ((uint64_t)best.ih + rps - 1) / rps;
  const size_t tsz = _tiff_type_size(best.strip_off_type);
  if(tsz == 0 || best.strip_off_count < n_strips || n_strips > 1000000ULL)
  {
    fclose(fp);
    return NULL;
  }

  uint64_t *strip_offs = g_new(uint64_t, (size_t)n_strips);
  const size_t inline_max = bigtiff ? 8 : 4;
  if(best.strip_off_count * tsz <= inline_max)
  {
    for(uint64_t s = 0; s < n_strips; s++)
    {
      const uint8_t *p = best.strip_off_inline + s * tsz;
      strip_offs[s] = (tsz == 2) ? (uint64_t)_tiff_u16(p, le)
                                 : ((tsz == 4) ? (uint64_t)_tiff_u32(p, le) : _tiff_u64(p, le));
    }
  }
  else
  {
    uint8_t *raw_offs = g_malloc((size_t)n_strips * tsz);
    if(!raw_offs || !_tiff_seek64(fp, best.strip_off_val)
       || fread(raw_offs, 1, (size_t)n_strips * tsz, fp) != (size_t)n_strips * tsz)
    {
      g_free(raw_offs);
      g_free(strip_offs);
      fclose(fp);
      return NULL;
    }
    for(uint64_t s = 0; s < n_strips; s++)
    {
      const uint8_t *p = raw_offs + s * tsz;
      strip_offs[s] = (tsz == 2) ? (uint64_t)_tiff_u16(p, le)
                                 : ((tsz == 4) ? (uint64_t)_tiff_u32(p, le) : _tiff_u64(p, le));
    }
    g_free(raw_offs);
  }

  const int tw = (best.iw >= best.ih) ? target_px : MAX(1, (int)lround((double)target_px * best.iw / best.ih));
  const int th = (best.ih >= best.iw) ? target_px : MAX(1, (int)lround((double)target_px * best.ih / best.iw));
  const size_t px_bytes = (size_t)best.spp * (best.bps / 8);
  const size_t row_bytes = (size_t)best.iw * px_bytes;
  uint8_t *row_buf = g_malloc(row_bytes);
  GdkPixbuf *pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, tw, th);
  if(!row_buf || !pb)
  {
    g_free(row_buf);
    if(pb) g_object_unref(pb);
    g_free(strip_offs);
    fclose(fp);
    return NULL;
  }

  float denom[4];
  const float def_white = (best.bps == 16) ? 65535.0f : ((best.bps == 8) ? 255.0f : 1.0f);
  for(int c = 0; c < 4; c++)
  {
    const float blk = best.has_black ? best.black[c] : 0.0f;
    const float wht = (best.has_white && best.white[c] > blk) ? best.white[c] : def_white;
    denom[c] = (best.bps == 32 && best.sample_format == 3) ? 1.0f : fmaxf(1e-6f, wht - blk);
  }

  const gboolean linear_raw = (best.photometric == 34892);
  const gboolean white_zero = (best.photometric == 0);
  const gboolean two_tap = (best.iw >= (uint32_t)tw * 2);
  uint8_t *dst_base = gdk_pixbuf_get_pixels(pb);
  const int dst_stride = gdk_pixbuf_get_rowstride(pb);
  gboolean ok = TRUE;

  for(int y = 0; y < th; y++)
  {
    const uint32_t sy = (uint32_t)((uint64_t)y * best.ih / th);
    const uint32_t sidx = sy / rps;
    const uint32_t srow = sy % rps;
    const uint64_t foff = strip_offs[sidx] + (uint64_t)srow * row_bytes;
    if(!_tiff_seek64(fp, foff) || fread(row_buf, 1, row_bytes, fp) != row_bytes)
    {
      ok = FALSE;
      break;
    }

    uint8_t *dp = dst_base + (size_t)y * dst_stride;
    for(int x = 0; x < tw; x++)
    {
      const uint32_t sx = (uint32_t)((uint64_t)x * best.iw / tw);
      const uint8_t *p0 = row_buf + (size_t)sx * px_bytes;
      const uint8_t *p1 = (two_tap && sx + 1 < best.iw) ? (p0 + px_bytes) : NULL;
      const int nchan = (best.spp >= 3) ? 3 : 1;
      uint8_t out_rgb[3];
      for(int c = 0; c < nchan; c++)
      {
        float val = _tiff_sample_chan(p0, c, best.bps, best.sample_format, le);
        if(p1)
          val = 0.5f * (val + _tiff_sample_chan(p1, c, best.bps, best.sample_format, le));
        float v = (val - (best.has_black ? best.black[c] : 0.0f)) / denom[c];
        v = CLAMP(v, 0.0f, 1.0f);
        if(linear_raw)
          v = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * powf(v, 1.0f / 2.4f) - 0.055f);
        else if(white_zero)
          v = 1.0f - v;
        v = CLAMP(v, 0.0f, 1.0f);
        out_rgb[c] = (uint8_t)lroundf(v * 255.0f);
      }
      if(nchan == 1)
        out_rgb[1] = out_rgb[2] = out_rgb[0];
      dp[0] = out_rgb[0];
      dp[1] = out_rgb[1];
      dp[2] = out_rgb[2];
      dp += 3;
    }
  }

  g_free(row_buf);
  g_free(strip_offs);
  fclose(fp);
  if(!ok)
  {
    g_object_unref(pb);
    return NULL;
  }
  return pb;
}

// maybe this should be (partly) in imageio/imageio.[c|h]?
static GdkPixbuf *_import_get_thumbnail(const gchar *filename)
{
  GdkPixbuf *pixbuf = NULL;
  gboolean have_preview = FALSE, no_preview_fallback = FALSE;
  const int target_px = 256;

  if(!filename || !g_file_test(filename, G_FILE_TEST_IS_REGULAR))
  {
    no_preview_fallback = TRUE;
  }

  const char *ext = filename ? strrchr(filename, '.') : NULL;
  const gboolean is_tiff_dng = ext && (!g_ascii_strcasecmp(ext, ".tif")
                                       || !g_ascii_strcasecmp(ext, ".tiff")
                                       || !g_ascii_strcasecmp(ext, ".dng"));

  // Step 0: fast thread-safe direct SubIFD/IFD0 reader for uncompressed scanner DNG/TIFF files.
  // Bypasses tiny/stale IFD0 thumbnails and handles single-strip 1.2GB+ files in < 10 ms.
  if(!no_preview_fallback && is_tiff_dng)
  {
    pixbuf = _import_decode_tiff_dng_fast(filename, target_px);
    if(pixbuf) have_preview = TRUE;
  }

  // Step 1: try to check whether the image contains embedded thumbnail
  // In case it has, we'll use that thumbnail to show on the dialog
  if(!have_preview && !no_preview_fallback)
  {
    uint8_t *buffer = NULL;
    size_t size = 0;
    char *mime_type = NULL;
    if(!dt_exif_get_thumbnail(filename, &buffer, &size, &mime_type))
    {
      const gboolean is_jpeg = (mime_type && !strcmp(mime_type, "image/jpeg"));
      if(!is_jpeg) g_mutex_lock(&_import_thumb_mutex);
      GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
      gboolean closed = FALSE;
      if(gdk_pixbuf_loader_write(loader, buffer, size, NULL))
      {
        closed = TRUE;
        if(gdk_pixbuf_loader_close(loader, NULL))
        {
          GdkPixbuf *tmp = gdk_pixbuf_loader_get_pixbuf(loader);
          if(tmp)
          {
            const int pw = gdk_pixbuf_get_width(tmp);
            const int ph = gdk_pixbuf_get_height(tmp);
            if(pw > 0 && ph > 0)
            {
              const int width = (pw >= ph) ? target_px : MAX(1, (int)lround((double)target_px * pw / ph));
              const int height = (ph >= pw) ? target_px : MAX(1, (int)lround((double)target_px * ph / pw));
              pixbuf = gdk_pixbuf_scale_simple(tmp, width, height, GDK_INTERP_BILINEAR);
              have_preview = (pixbuf != NULL);
            }
          }
        }
      }
      if(!closed) gdk_pixbuf_loader_close(loader, NULL);
      g_object_unref(loader);
      if(!is_jpeg) g_mutex_unlock(&_import_thumb_mutex);
      free(mime_type);
      free(buffer);
    }
  }

  // Step 1b: if raw/large embedded thumbnail exists via libraw/imageio, use it
  // Note: dt_imageio_large_thumbnail returns 4-byte RGBX with alpha=0 pad, so copy 3 RGB channels directly.
  if(!have_preview && !no_preview_fallback)
  {
    uint8_t *buf = NULL;
    int32_t w = 0, h = 0;
    dt_colorspaces_color_profile_type_t cs = DT_COLORSPACE_NONE;
    g_mutex_lock(&_import_thumb_mutex);
    const gboolean fail = dt_imageio_large_thumbnail(filename, &buf, &w, &h, &cs);
    g_mutex_unlock(&_import_thumb_mutex);
    if(!fail && buf && w > 0 && h > 0)
    {
      const int tw = (w >= h) ? target_px : MAX(1, (int)lround((double)target_px * w / h));
      const int th = (h >= w) ? target_px : MAX(1, (int)lround((double)target_px * h / w));
      GdkPixbuf *tpb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, tw, th);
      if(tpb)
      {
        uint8_t *dst_base = gdk_pixbuf_get_pixels(tpb);
        const int dst_stride = gdk_pixbuf_get_rowstride(tpb);
        for(int y = 0; y < th; y++)
        {
          const int sy = (int)((int64_t)y * h / th);
          const uint8_t *src_row = buf + (size_t)sy * w * 4;
          uint8_t *dp = dst_base + (size_t)y * dst_stride;
          for(int x = 0; x < tw; x++)
          {
            const int sx = (int)((int64_t)x * w / tw);
            const uint8_t *sp = src_row + (size_t)sx * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp += 3;
          }
        }
        pixbuf = tpb;
        have_preview = TRUE;
      }
      dt_free_align(buf);
    }
  }

  // Step 1c: sequential libtiff fallback for compressed/tiled TIFFs without embedded preview
  if(!have_preview && !no_preview_fallback && is_tiff_dng)
  {
    g_mutex_lock(&_import_thumb_mutex);
    TIFF *tif = TIFFOpen(filename, "r");
    if(tif)
    {
      uint32_t iw = 0, ih = 0;
      uint16_t bps = 0, spp = 0, planar = 0;
      TIFFGetFieldDefaulted(tif, TIFFTAG_IMAGEWIDTH, &iw);
      TIFFGetFieldDefaulted(tif, TIFFTAG_IMAGELENGTH, &ih);
      TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
      TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
      TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
      if(!TIFFIsTiled(tif) && iw > 0 && ih > 0 && (bps == 8 || bps == 16)
         && spp >= 1 && planar == PLANARCONFIG_CONTIG)
      {
        const int tw = (iw >= ih) ? target_px : MAX(1, (int)lround((double)target_px * iw / ih));
        const int th = (ih >= iw) ? target_px : MAX(1, (int)lround((double)target_px * ih / iw));
        const tmsize_t sl_sz = TIFFScanlineSize(tif);
        uint8_t *line = (sl_sz > 0) ? (uint8_t *)g_malloc((size_t)sl_sz) : NULL;
        GdkPixbuf *tpb = line ? gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, tw, th) : NULL;
        if(line && tpb)
        {
          uint8_t *dst_base = gdk_pixbuf_get_pixels(tpb);
          const int dst_stride = gdk_pixbuf_get_rowstride(tpb);
          gboolean ok = TRUE;
          int next_y = 0;
          uint32_t next_sy = 0;
          for(uint32_t row = 0; row < ih && next_y < th; row++)
          {
            if(TIFFReadScanline(tif, line, row, 0) < 0)
            {
              ok = FALSE;
              break;
            }
            while(next_y < th && row == next_sy)
            {
              uint8_t *dp = dst_base + (size_t)next_y * dst_stride;
              for(int x = 0; x < tw; x++)
              {
                const uint32_t sx = (uint32_t)((uint64_t)x * iw / tw);
                if(bps == 16)
                {
                  const uint16_t *p16 = ((const uint16_t *)line) + (size_t)sx * spp;
                  if(spp >= 3)
                  {
                    dp[0] = (uint8_t)(p16[0] >> 8);
                    dp[1] = (uint8_t)(p16[1] >> 8);
                    dp[2] = (uint8_t)(p16[2] >> 8);
                  }
                  else
                  {
                    const uint8_t v = (uint8_t)(p16[0] >> 8);
                    dp[0] = dp[1] = dp[2] = v;
                  }
                }
                else
                {
                  const uint8_t *p8 = line + (size_t)sx * spp;
                  if(spp >= 3)
                  {
                    dp[0] = p8[0];
                    dp[1] = p8[1];
                    dp[2] = p8[2];
                  }
                  else
                  {
                    dp[0] = dp[1] = dp[2] = p8[0];
                  }
                }
                dp += 3;
              }
              next_y++;
              next_sy = (next_y < th) ? (uint32_t)((uint64_t)next_y * ih / th) : ih;
            }
          }
          if(ok)
          {
            pixbuf = tpb;
            have_preview = TRUE;
          }
          else
            g_object_unref(tpb);
        }
        g_free(line);
      }
      TIFFClose(tif);
    }
    g_mutex_unlock(&_import_thumb_mutex);
  }

  // Step 2: if we were not able to get a thumbnail at step 1,
  // read the whole file to get a small size thumbnail (skip huge TIFF/DNG)
  if(!have_preview && !no_preview_fallback && !is_tiff_dng)
  {
    pixbuf = gdk_pixbuf_new_from_file_at_size(filename, target_px, target_px, NULL);
    if(pixbuf != NULL) have_preview = TRUE;
  }

  // If we got a thumbnail (either embedded or reading the file directly)
  // we need to find out the rotation as well
  if(have_preview && !no_preview_fallback)
  {
    // get image orientation
    dt_image_t img = { 0 };
    (void)dt_exif_read(&img, filename);

    // Rotate the image to the correct orientation
    GdkPixbuf *tmp = pixbuf;
    if(img.orientation & ORIENTATION_SWAP_XY)
    {
      // Note: GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE == 90° CCW, CLOCKWISE == 90° CW
      if(img.orientation == ORIENTATION_ROTATE_CCW_90_DEG)
        tmp = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE);
      else if(img.orientation == ORIENTATION_ROTATE_CW_90_DEG)
        tmp = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_CLOCKWISE);
      else
      {
        GdkPixbuf *rot = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_CLOCKWISE);
        if(rot)
        {
          tmp = gdk_pixbuf_flip(rot, (img.orientation == ORIENTATION_TRANSPOSE));
          g_object_unref(rot);
        }
      }
    }
    else if(img.orientation == ORIENTATION_ROTATE_180_DEG)
    {
      tmp = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_UPSIDEDOWN);
    }
    else if(img.orientation == ORIENTATION_FLIP_HORIZONTALLY)
    {
      tmp = gdk_pixbuf_flip(pixbuf, TRUE);
    }
    else if(img.orientation == ORIENTATION_FLIP_VERTICALLY)
    {
      tmp = gdk_pixbuf_flip(pixbuf, FALSE);
    }

    if(tmp && pixbuf != tmp)
    {
      g_object_unref(pixbuf);
      pixbuf = tmp;
    }
  }

  // if no thumbanail found or read failed for whatever reason
  // just display the default darktable logo
  if(!have_preview || no_preview_fallback)
  {
    /* load the dt logo as a background */
    cairo_surface_t *surface = dt_util_get_logo(128.0);
    if(surface)
    {
      guint8 *image_buffer = cairo_image_surface_get_data(surface);
      const int image_width = cairo_image_surface_get_width(surface);
      const int image_height = cairo_image_surface_get_height(surface);

      pixbuf = gdk_pixbuf_get_from_surface(surface, 0, 0, image_width, image_height);

      cairo_surface_destroy(surface);
      free(image_buffer);

      have_preview = TRUE;
    }
  }

return pixbuf;
}

static void _grid_item_free(gpointer data)
{
  dt_import_grid_item_t *it = (dt_import_grid_item_t *)data;
  if(!it) return;
  g_free(it->fullname);
  g_free(it->relname);
  g_free(it->basename);
  g_free(it->disp_multi);
  g_free(it->sort_key);
  if(it->pixbuf) g_object_unref(it->pixbuf);
  g_free(it);
}

static void _cached_item_free(gpointer data)
{
  _import_cached_item_t *ci = (_import_cached_item_t *)data;
  if(!ci) return;
  if(ci->pixbuf) g_object_unref(ci->pixbuf);
  g_free(ci);
}

static void _scan_ctx_unref(_import_scan_ctx_t *ctx)
{
  if(!ctx) return;
  if(g_atomic_int_dec_and_test(&ctx->refs))
  {
    g_clear_object(&ctx->cancellable);
    g_free(ctx);
  }
}

static char *_normalize_dir_path(const char *raw_path)
{
  if(!raw_path || !raw_path[0]) return NULL;
  char *path = g_strdup(raw_path);
  size_t len = strlen(path);
  while(len > 1 && G_IS_DIR_SEPARATOR(path[len - 1])
#ifdef _WIN32
        && !(len == 3 && path[1] == ':')
#endif
        )
    path[--len] = '\0';
  return path;
}

static gboolean _import_has_folder(const GPtrArray *arr, const char *path)
{
  if(!arr || !path) return FALSE;
  for(guint i = 0; i < arr->len; i++)
  {
    if(!g_strcmp0((const char *)g_ptr_array_index(arr, i), path))
      return TRUE;
  }
  return FALSE;
}

static void _import_add_selected_folder(GPtrArray *arr, const char *raw_path)
{
  char *norm = _normalize_dir_path(raw_path);
  if(!norm || !norm[0] || !g_file_test(norm, G_FILE_TEST_IS_DIR) || _import_has_folder(arr, norm))
  {
    g_free(norm);
    return;
  }
  g_ptr_array_add(arr, norm);
}

static guint _grid_checked_count(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.grid_items) return 0;
  guint cnt = 0;
  for(guint i = 0; i < d->from.grid_items->len; i++)
  {
    const dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
    if(it->checked) cnt++;
  }
  return cnt;
}

static gboolean _item_exists_in_mode(const dt_import_grid_item_t *it, const dt_import_case_t mode)
{
  return (mode == DT_IMPORT_INPLACE) ? it->exists_inplace : it->exists_copy;
}

static void _grid_recompute_layout(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.grid_area || !d->from.grid_items) return;
  GtkAllocation alloc;
  gtk_widget_get_allocation(d->from.grid_scroll, &alloc);
  const int avail_w = MAX(alloc.width - DT_PIXEL_APPLY_DPI(20), DT_PIXEL_APPLY_DPI(200));
  const int gap = DT_PIXEL_APPLY_DPI(10);
  const int card_w = DT_PIXEL_APPLY_DPI(d->from.thumb_px);
  const int card_h = card_w + DT_PIXEL_APPLY_DPI(26);
  const int cols = MAX(1, (avail_w + gap) / (card_w + gap));
  const int n = (int)d->from.grid_items->len;
  const int rows = (n > 0) ? ((n + cols - 1) / cols) : 1;
  const int total_h = MAX(DT_PIXEL_APPLY_DPI(200), rows * (card_h + gap) + gap);
  gtk_widget_set_size_request(d->from.grid_area, cols * (card_w + gap) + gap, total_h);
}

typedef struct _thumb_job_t
{
  dt_lib_module_t *self;
  gint gen;
  char *filename;
} _thumb_job_t;

typedef struct _thumb_res_t
{
  dt_lib_module_t *self;
  gint gen;
  char *filename;
  GdkPixbuf *pixbuf;
} _thumb_res_t;

static gboolean _thumb_result_idle(gpointer user_data)
{
  _thumb_res_t *res = (_thumb_res_t *)user_data;
  dt_lib_import_t *d = res->self ? res->self->data : NULL;
  if(d && d->from.dialog && g_atomic_int_get(&d->from.thumb_gen) == res->gen
     && d->from.grid_items && res->filename)
  {
    for(guint i = 0; i < d->from.grid_items->len; i++)
    {
      dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
      if(g_strcmp0(it->fullname, res->filename) == 0)
      {
        if(it->pixbuf) g_object_unref(it->pixbuf);
        it->pixbuf = res->pixbuf;
        res->pixbuf = NULL;
        if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
        break;
      }
    }
  }
  if(res->pixbuf) g_object_unref(res->pixbuf);
  g_free(res->filename);
  g_free(res);
  return G_SOURCE_REMOVE;
}

static void _thumb_worker(gpointer data, gpointer user_data)
{
  (void)user_data;
  _thumb_job_t *job = (_thumb_job_t *)data;
  dt_lib_import_t *d = job->self ? job->self->data : NULL;
  if(d && g_atomic_int_get(&d->from.thumb_gen) == job->gen)
  {
    GdkPixbuf *pb = _import_get_thumbnail(job->filename);
    if(pb)
    {
      if(g_atomic_int_get(&d->from.thumb_gen) == job->gen)
      {
        _thumb_res_t *res = g_new0(_thumb_res_t, 1);
        res->self = job->self;
        res->gen = job->gen;
        res->filename = job->filename;
        job->filename = NULL;
        res->pixbuf = pb;
        g_idle_add(_thumb_result_idle, res);
      }
      else
      {
        g_object_unref(pb);
      }
    }
  }
  g_free(job->filename);
  g_free(job);
}

static void _queue_thumb_item(dt_lib_module_t *self, const guint idx)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.thumb_pool || !d->from.grid_items || idx >= d->from.grid_items->len) return;
  dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, idx);
  if(it->thumb_queued || it->pixbuf) return;
  it->thumb_queued = TRUE;
  _thumb_job_t *job = g_new0(_thumb_job_t, 1);
  job->self = self;
  job->gen = g_atomic_int_get(&d->from.thumb_gen);
  job->filename = g_strdup(it->fullname);
  g_thread_pool_push(d->from.thumb_pool, job, NULL);
}

static gboolean _queue_visible_grid_thumbs(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.grid_area || !d->from.grid_scroll || !d->from.grid_items || !d->from.thumb_pool)
    return G_SOURCE_REMOVE;
  GtkAllocation alloc;
  gtk_widget_get_allocation(d->from.grid_scroll, &alloc);
  const int avail_w = MAX(alloc.width - DT_PIXEL_APPLY_DPI(20), DT_PIXEL_APPLY_DPI(200));
  const int gap = DT_PIXEL_APPLY_DPI(10);
  const int card_w = DT_PIXEL_APPLY_DPI(d->from.thumb_px);
  const int card_h = card_w + DT_PIXEL_APPLY_DPI(26);
  const int cols = MAX(1, (avail_w + gap) / (card_w + gap));

  GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(d->from.grid_scroll));
  const double vy = vadj ? gtk_adjustment_get_value(vadj) : 0.0;
  const double vh = (alloc.height > 0) ? alloc.height : DT_PIXEL_APPLY_DPI(500);
  const int r0 = MAX(0, (int)floor((vy - gap) / (card_h + gap)) - 1);
  const int r1 = MAX(r0, (int)ceil((vy + vh) / (card_h + gap)) + 1);
  const guint i0 = (guint)(r0 * cols);
  const guint i1 = MIN(d->from.grid_items->len, (guint)((r1 + 1) * cols));
  for(guint i = i0; i < i1; i++)
    _queue_thumb_item(self, i);

  int queued_extra = 0;
  for(guint i = 0; i < d->from.grid_items->len && queued_extra < 8; i++)
  {
    const dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
    if(!it->thumb_queued && !it->pixbuf)
    {
      _queue_thumb_item(self, i);
      queued_extra++;
    }
  }
  if(queued_extra == 0)
  {
    d->from.idle_feed_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static void _kick_thumb_loader(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  _queue_visible_grid_thumbs(self);
  if(!d->from.idle_feed_id)
    d->from.idle_feed_id = g_timeout_add_full(G_PRIORITY_LOW, 80,
                                              (GSourceFunc)_queue_visible_grid_thumbs, self, NULL);
}

static gboolean _grid_draw_cb(GtkWidget *widget, cairo_t *cr, dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  GtkAllocation alloc;
  gtk_widget_get_allocation(widget, &alloc);
  cairo_set_source_rgb(cr, 0.14, 0.14, 0.14);
  cairo_paint(cr);

  if(!d->from.grid_items || d->from.grid_items->len == 0)
  {
    const char *msg = _("no supported photos in this folder");
    if(d->is_importing)
      msg = _("scanning folder...");
    else if(d->from.selected_folders && d->from.selected_folders->len == 0)
      msg = _("select a folder to see the content");
    else if(d->from.selected_folders && d->from.selected_folders->len > 1)
      msg = _("no supported photos in selected folders");
    PangoLayout *empty_layout = gtk_widget_create_pango_layout(widget, msg);
    PangoFontDescription *efd = pango_font_description_copy(
        pango_context_get_font_description(gtk_widget_get_pango_context(widget)));
    pango_font_description_set_absolute_size(efd, DT_PIXEL_APPLY_DPI(14) * PANGO_SCALE);
    pango_layout_set_font_description(empty_layout, efd);
    pango_font_description_free(efd);
    int mw = 0, mh = 0;
    pango_layout_get_pixel_size(empty_layout, &mw, &mh);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.55);
    cairo_move_to(cr, MAX(20.0, (alloc.width - mw) * 0.5),
                  MAX(40.0, alloc.height * 0.35));
    pango_cairo_show_layout(cr, empty_layout);
    g_object_unref(empty_layout);
    return TRUE;
  }

  GtkAllocation salloc;
  gtk_widget_get_allocation(d->from.grid_scroll, &salloc);
  const int avail_w = MAX(salloc.width - DT_PIXEL_APPLY_DPI(20), DT_PIXEL_APPLY_DPI(200));
  const int gap = DT_PIXEL_APPLY_DPI(10);
  const int card_w = DT_PIXEL_APPLY_DPI(d->from.thumb_px);
  const int img_h = card_w - DT_PIXEL_APPLY_DPI(4);
  const int card_h = card_w + DT_PIXEL_APPLY_DPI(26);
  const int cols = MAX(1, (avail_w + gap) / (card_w + gap));

  double cx0 = 0, cy0 = 0, cx1 = alloc.width, cy1 = alloc.height;
  cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
  const int r0 = MAX(0, (int)floor((cy0 - gap) / (card_h + gap)));
  const int r1 = MAX(r0, (int)ceil((cy1) / (card_h + gap)));
  const guint i0 = (guint)(r0 * cols);
  const guint i1 = MIN(d->from.grid_items->len, (guint)((r1 + 1) * cols));

  PangoLayout *layout = gtk_widget_create_pango_layout(widget, NULL);
  pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_MIDDLE);
  pango_layout_set_width(layout, (card_w - DT_PIXEL_APPLY_DPI(12)) * PANGO_SCALE);
  pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);

  PangoLayout *badge_layout = gtk_widget_create_pango_layout(widget, _("imported"));
  PangoFontDescription *bfd = pango_font_description_copy(
      pango_context_get_font_description(gtk_widget_get_pango_context(widget)));
  pango_font_description_set_weight(bfd, PANGO_WEIGHT_BOLD);
  pango_font_description_set_absolute_size(bfd, DT_PIXEL_APPLY_DPI(10.5) * PANGO_SCALE);
  pango_layout_set_font_description(badge_layout, bfd);
  pango_font_description_free(bfd);
  int badge_tw = 0, badge_th = 0;
  pango_layout_get_pixel_size(badge_layout, &badge_tw, &badge_th);

  for(guint i = i0; i < i1; i++)
  {
    const dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
    const int row = (int)(i / cols);
    const int col = (int)(i % cols);
    const double x = gap + col * (card_w + gap);
    const double y = gap + row * (card_h + gap);
    const gboolean exists = _item_exists_in_mode(it, d->import_case);
    const gboolean hovered = ((int)i == d->from.hover_idx);

    cairo_rectangle(cr, x, y, card_w, card_h);
    if(it->checked)
      cairo_set_source_rgb(cr, 0.25, 0.25, 0.25);
    else
      cairo_set_source_rgb(cr, 0.17, 0.17, 0.17);
    cairo_fill_preserve(cr);
    if(it->checked)
    {
      cairo_set_source_rgb(cr, 0.90, 0.56, 0.18);
      cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(2.0));
    }
    else
    {
      cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hovered ? 0.35 : 0.12);
      cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1.0));
    }
    cairo_stroke(cr);

    const double pad = DT_PIXEL_APPLY_DPI(6);
    const double bw = card_w - 2.0 * pad;
    const double bh = img_h - 2.0 * pad;
    if(it->pixbuf)
    {
      const int pw = gdk_pixbuf_get_width(it->pixbuf);
      const int ph = gdk_pixbuf_get_height(it->pixbuf);
      if(pw > 0 && ph > 0)
      {
        const double sc = fmin(bw / pw, bh / ph);
        const double dw = pw * sc, dh = ph * sc;
        const double dx = x + pad + (bw - dw) * 0.5;
        const double dy = y + pad + (bh - dh) * 0.5;
        cairo_save(cr);
        cairo_translate(cr, dx, dy);
        cairo_scale(cr, sc, sc);
        gdk_cairo_set_source_pixbuf(cr, it->pixbuf, 0, 0);
        if(!it->checked)
          cairo_paint_with_alpha(cr, 0.45);
        else
          cairo_paint(cr);
        cairo_restore(cr);
      }
    }
    else
    {
      cairo_rectangle(cr, x + pad, y + pad, bw, bh);
      cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.05);
      cairo_fill(cr);
    }

    const double cb_sz = DT_PIXEL_APPLY_DPI(18);
    const double cb_x = x + DT_PIXEL_APPLY_DPI(8);
    const double cb_y = y + DT_PIXEL_APPLY_DPI(8);
    cairo_rectangle(cr, cb_x, cb_y, cb_sz, cb_sz);
    if(it->checked)
      cairo_set_source_rgb(cr, 0.90, 0.56, 0.18);
    else
      cairo_set_source_rgba(cr, 0.1, 0.1, 0.1, 0.78);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, it->checked ? 0.95 : 0.65);
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1.3));
    cairo_stroke(cr);
    if(it->checked)
    {
      cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
      cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(2.0));
      cairo_move_to(cr, cb_x + cb_sz * 0.22, cb_y + cb_sz * 0.52);
      cairo_line_to(cr, cb_x + cb_sz * 0.44, cb_y + cb_sz * 0.74);
      cairo_line_to(cr, cb_x + cb_sz * 0.80, cb_y + cb_sz * 0.28);
      cairo_stroke(cr);
    }

    if(exists)
    {
      const double bw_pill = badge_tw + DT_PIXEL_APPLY_DPI(12);
      const double bh_pill = MAX(DT_PIXEL_APPLY_DPI(18), badge_th + DT_PIXEL_APPLY_DPI(4));
      const double bx = x + card_w - bw_pill - DT_PIXEL_APPLY_DPI(8);
      const double by = y + DT_PIXEL_APPLY_DPI(8);
      const double rad = DT_PIXEL_APPLY_DPI(3.0);
      cairo_new_sub_path(cr);
      cairo_arc(cr, bx + bw_pill - rad, by + rad, rad, -M_PI_2, 0);
      cairo_arc(cr, bx + bw_pill - rad, by + bh_pill - rad, rad, 0, M_PI_2);
      cairo_arc(cr, bx + rad, by + bh_pill - rad, rad, M_PI_2, M_PI);
      cairo_arc(cr, bx + rad, by + rad, rad, M_PI, 1.5 * M_PI);
      cairo_close_path(cr);
      cairo_set_source_rgba(cr, 0.12, 0.55, 0.28, 0.92);
      cairo_fill(cr);
      cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
      cairo_move_to(cr, bx + (bw_pill - badge_tw) * 0.5, by + (bh_pill - badge_th) * 0.5);
      pango_cairo_show_layout(cr, badge_layout);
    }

    const char *lbl = (d->from.multi_dir_items && it->disp_multi)
      ? it->disp_multi
      : (it->basename ? it->basename : it->fullname);
    pango_layout_set_text(layout, lbl, -1);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, it->checked ? 0.92 : 0.55);
    cairo_move_to(cr, x + DT_PIXEL_APPLY_DPI(6), y + card_h - DT_PIXEL_APPLY_DPI(22));
    pango_cairo_show_layout(cr, layout);
  }
  g_object_unref(badge_layout);
  g_object_unref(layout);
  return TRUE;
}

static int _grid_index_at(dt_lib_module_t *self, const double x, const double y)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.grid_items || d->from.grid_items->len == 0) return -1;
  GtkAllocation salloc;
  gtk_widget_get_allocation(d->from.grid_scroll, &salloc);
  const int avail_w = MAX(salloc.width - DT_PIXEL_APPLY_DPI(20), DT_PIXEL_APPLY_DPI(200));
  const int gap = DT_PIXEL_APPLY_DPI(10);
  const int card_w = DT_PIXEL_APPLY_DPI(d->from.thumb_px);
  const int card_h = card_w + DT_PIXEL_APPLY_DPI(26);
  const int cols = MAX(1, (avail_w + gap) / (card_w + gap));

  const int col = (int)floor((x - gap) / (card_w + gap));
  const int row = (int)floor((y - gap) / (card_h + gap));
  if(col < 0 || col >= cols || row < 0) return -1;
  const double lx = x - (gap + col * (card_w + gap));
  const double ly = y - (gap + row * (card_h + gap));
  if(lx < 0 || lx > card_w || ly < 0 || ly > card_h) return -1;
  const guint idx = (guint)(row * cols + col);
  return (idx < d->from.grid_items->len) ? (int)idx : -1;
}

static void _grid_button_press_cb(GtkGestureSingle *gesture, int n_press,
                                  double x, double y, dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;
  const int idx = _grid_index_at(self, x, y);
  if(idx < 0 || !d->from.grid_items || (guint)idx >= d->from.grid_items->len) return;
  dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, (guint)idx);

  if(n_press >= 2)
  {
    for(guint i = 0; i < d->from.grid_items->len; i++)
      ((dt_import_grid_item_t *)g_ptr_array_index(d->from.grid_items, i))->checked = (i == (guint)idx);
    _update_images_number(self, 1);
    gtk_dialog_response(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT);
    return;
  }

  const GdkModifierType state = dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
  if((state & GDK_SHIFT_MASK) && d->from.last_clicked_idx >= 0
     && (guint)d->from.last_clicked_idx < d->from.grid_items->len)
  {
    const gboolean val = !it->checked;
    const int i0 = MIN(idx, d->from.last_clicked_idx);
    const int i1 = MAX(idx, d->from.last_clicked_idx);
    for(int i = i0; i <= i1; i++)
      ((dt_import_grid_item_t *)g_ptr_array_index(d->from.grid_items, (guint)i))->checked = val;
  }
  else
  {
    it->checked = !it->checked;
    d->from.last_clicked_idx = idx;
  }
  const guint nb_sel = _grid_checked_count(self);
  _update_images_number(self, nb_sel);
  if(!d->is_importing)
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, nb_sel > 0);
  gtk_widget_queue_draw(d->from.grid_area);
}

static void _grid_motion_cb(GtkEventControllerMotion *ctrl, double x, double y, dt_lib_module_t *self)
{
  (void)ctrl;
  dt_lib_import_t *d = self->data;
  const int idx = _grid_index_at(self, x, y);
  if(idx != d->from.hover_idx)
  {
    d->from.hover_idx = idx;
    gtk_widget_queue_draw(d->from.grid_area);
  }
}

static void _grid_scroll_changed_cb(GtkAdjustment *adj, dt_lib_module_t *self)
{
  (void)adj;
  _queue_visible_grid_thumbs(self);
}

static void _grid_size_allocate_cb(GtkWidget *widget, GtkAllocation *alloc, dt_lib_module_t *self)
{
  (void)widget;
  (void)alloc;
  _grid_recompute_layout(self);
  _queue_visible_grid_thumbs(self);
}

static void _thumb_size_changed_cb(GtkRange *range, dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  d->from.thumb_px = CLAMP((int)round(gtk_range_get_value(range)), 100, 260);
  dt_conf_set_int("ui_last/import_thumb_size", d->from.thumb_px);
  _grid_recompute_layout(self);
  _queue_visible_grid_thumbs(self);
  if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
}

static gint _grid_item_cmp(gconstpointer a, gconstpointer b)
{
  const dt_import_grid_item_t *ia = *(const dt_import_grid_item_t *const *)a;
  const dt_import_grid_item_t *ib = *(const dt_import_grid_item_t *const *)b;
  if(ia->sort_key && ib->sort_key)
  {
    const gint c = g_strcmp0(ia->sort_key, ib->sort_key);
    if(c != 0) return c;
  }
  return g_strcmp0(ia->fullname, ib->fullname);
}

static void _import_mode_toggled_cb(GtkToggleButton *btn, dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if(d->from.updating_mode) return;
  if(!gtk_toggle_button_get_active(btn))
  {
    d->from.updating_mode = TRUE;
    gtk_toggle_button_set_active(btn, TRUE);
    d->from.updating_mode = FALSE;
    return;
  }
  d->from.updating_mode = TRUE;
  const gboolean is_copy = (GTK_WIDGET(btn) == d->from.mode_copy_btn);
  d->import_case = is_copy ? DT_IMPORT_COPY : DT_IMPORT_INPLACE;
  dt_conf_set_bool("ui_last/import_mode_copy", is_copy);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->from.mode_add_btn), !is_copy);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->from.mode_copy_btn), is_copy);
  d->from.updating_mode = FALSE;

  if(d->from.mode_desc_lbl)
    gtk_label_set_text(GTK_LABEL(d->from.mode_desc_lbl),
                       is_copy ? _("copy files to destination folder and add to catalog")
                               : _("add to catalog in place without moving original files"));
  if(d->from.dest_bar)
    gtk_widget_set_visible(d->from.dest_bar, is_copy);
  if(dt_conf_get_bool("ui_last/import_select_new"))
  {
    const guint nb_sel = _do_select_new(self);
    _update_images_number(self, nb_sel);
    if(!d->is_importing)
      gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, nb_sel > 0);
  }
  if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
}

static gboolean _import_dialog_key_pressed(GtkEventControllerKey *ctrl,
                                           const guint keyval,
                                           const guint keycode,
                                           const GdkModifierType state,
                                           dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  if((keyval == GDK_KEY_a || keyval == GDK_KEY_A) && dt_modifier_is(state, GDK_CONTROL_MASK))
  {
    GtkWidget *fw = gtk_window_get_focus(GTK_WINDOW(d->from.dialog));
    if(fw && GTK_IS_ENTRY(fw)) return FALSE;
    _do_select_all(self);
    return TRUE;
  }
  return dt_handle_dialog_enter(ctrl, keyval, keycode, state, self);
}

static void _thumb_set_in_listview(GtkTreeModel *model,
                                   GtkTreeIter *iter,
                                   const gboolean thumb_sel,
                                   dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  gchar *filename;
  gchar *fullname;
  gtk_tree_model_get(model, iter,
                     DT_IMPORT_UI_FILENAME, &filename,
                     DT_IMPORT_FILENAME, &fullname,
                     -1);
  GdkPixbuf *pixbuf = NULL;
#ifdef HAVE_GPHOTO2
  if(d->import_case == DT_IMPORT_CAMERA)
    pixbuf = thumb_sel ?
      dt_camctl_get_thumbnail(darktable.camctl, d->camera, filename)
      : d->from.eye;
  else
#endif
  {
    pixbuf = thumb_sel ? _import_get_thumbnail(fullname) : d->from.eye;
  }
  gtk_list_store_set(d->from.store, iter, DT_IMPORT_SEL_THUMB, thumb_sel,
                                          DT_IMPORT_THUMB, pixbuf, -1);

  if(pixbuf)
    g_object_ref(pixbuf);

  g_free(filename);
  g_free(fullname);
}

#ifdef HAVE_GPHOTO2
static void _files_button_press_cb(GtkGestureSingle *gesture, int n_press,
                                       double x, double y,
                                       dt_lib_module_t *self)
{
  GtkWidget *view = dt_gui_get_widget(gesture);
  dt_lib_import_t *d = self->data;
  /* gesture coordinates are relative to the widget allocation, while the
   * treeview coordinate APIs expect bin-window coordinates */
  gint bin_x, bin_y;
  gtk_tree_view_convert_widget_to_bin_window_coords(GTK_TREE_VIEW(view),
                                                    (gint)x, (gint)y, &bin_x, &bin_y);
  if(n_press == 1)
  {
    GtkTreePath *path = NULL;
    GtkTreeViewColumn *column = NULL;
    // Get tree path for row that was clicked
    if(gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view),
                                     bin_x, bin_y,
                                     &path, &column, NULL, NULL))
    {
      if(column == d->from.pixcol)
      {
        GtkTreeIter iter;
        GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
        gtk_tree_model_get_iter(model, &iter, path);
        gboolean thumb_sel;
        gtk_tree_model_get(model, &iter, DT_IMPORT_SEL_THUMB, &thumb_sel, -1);
        _thumb_set_in_listview(model, &iter, !thumb_sel, self);
        gtk_tree_path_free(path);
        return;
      }
    }
    gtk_tree_path_free(path);
  }
  else if(n_press >= 2)
  {
    GtkTreePath *path = NULL;
    // Get tree path for row that was clicked
    if(gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view),
                                     bin_x, bin_y,
                                     &path, NULL, NULL, NULL))
    {
      GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
      gtk_tree_selection_unselect_all(selection);
      gtk_tree_selection_select_path(selection, path);
      gtk_dialog_response(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT);
      gtk_tree_path_free(path);
      return;
    }
  }
}
#endif

static gboolean _thumb_set(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;

  if(d->from.event)
  {
    GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
    gboolean thumb_sel;
    gtk_tree_model_get(model, &d->from.iter, DT_IMPORT_SEL_THUMB, &thumb_sel, -1);
    if(!thumb_sel)
      _thumb_set_in_listview(model, &d->from.iter, TRUE, self);
    if(d->from.event && gtk_tree_model_iter_next(model, &d->from.iter))
      return TRUE;
  }
  d->from.event = 0;
  return FALSE;
}

#ifdef HAVE_GPHOTO2
static void _all_thumb_toggled(GtkTreeViewColumn *column,
                               dt_lib_module_t *self)
{
  GtkWidget *toggle = gtk_tree_view_column_get_widget(column);
  const gboolean thumb_sel = !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(toggle), thumb_sel);

  dt_lib_import_t *d = self->data;
  if(!thumb_sel)
  {
    // remove the thumbnails
    d->from.event = 0;
    GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
    GtkTreeIter iter;
    for(gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
        valid;
        valid = gtk_tree_model_iter_next(model, &iter))
    {
      _thumb_set_in_listview(model, &iter, FALSE, self);
    }
  }
  else if(!d->from.event)
  {
    // if the display is not yet started, start it
    GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
    if(gtk_tree_model_get_iter_first(model, &d->from.iter))
      d->from.event = g_timeout_add_full(G_PRIORITY_LOW, 100, (GSourceFunc)_thumb_set, self, NULL);
  }
}
#endif

static void _show_all_thumbs(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.thumbs) return;
  const gboolean thumb_sel =
    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->from.thumbs));
  if(!d->from.event && thumb_sel)
  {
    // if the display is not yet started, start it
    GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
    if(gtk_tree_model_get_iter_first(model, &d->from.iter))
      d->from.event = g_timeout_add_full(G_PRIORITY_LOW, 100, (GSourceFunc)_thumb_set, self, NULL);
  }
}

#define FILE_REQUEST_BLOCK 50

static void _import_set_file_list(const gchar *folder,
                                  _import_scan_ctx_t *ctx);

static void _import_cancel(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  d->from.scan_gen++;
  if(d->cancel_iter)
  {
    g_cancellable_cancel(d->cancel_iter);
    g_clear_object(&d->cancel_iter);
  }
  g_list_free_full(d->to_be_visited, g_free);
  d->to_be_visited = NULL;
  g_clear_pointer(&d->from.first_item_dir, g_free);

  d->from.nb = 0;
  _update_images_number(self, 0);
}

static void _import_active(dt_lib_module_t *self,
                           const gboolean active,
                           const uint32_t nb_sel)
{
  dt_lib_import_t *d = self->data;

  if(!d->from.dialog) return;
  gtk_widget_set_sensitive(d->select_all, active);
  gtk_widget_set_sensitive(d->select_none, active);
  gtk_widget_set_sensitive(d->select_new, active);

  if(!active || nb_sel > 0)
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog),
                                      GTK_RESPONSE_ACCEPT, active);
}

static void _import_advance_or_finish_scan(_import_scan_ctx_t *ctx)
{
  dt_lib_module_t *self = ctx->self;
  dt_lib_import_t *d = self->data;

  while(d->to_be_visited)
  {
    GList *l = g_list_first(d->to_be_visited);
    char *raw_dir = (char *)l->data;
    d->to_be_visited = g_list_remove_link(d->to_be_visited, l);
    g_list_free_1(l);

    char *norm = _normalize_dir_path(raw_dir);
    g_free(raw_dir);
    if(norm && (!d->from.seen_dirs || g_hash_table_add(d->from.seen_dirs, g_strdup(norm))))
    {
      _import_set_file_list(norm, ctx);
      g_free(norm);
      return;
    }
    g_free(norm);
  }

  // Nothing more to parse, sort and finalize selection
  if(d->from.prev_grid_cache)
    g_hash_table_remove_all(d->from.prev_grid_cache);

  if(d->from.grid_items)
  {
    g_ptr_array_sort(d->from.grid_items, _grid_item_cmp);
    _grid_recompute_layout(self);
  }

  uint32_t count_sel = 0;
  if(d->from.grid_items)
  {
    count_sel = _grid_checked_count(self);
  }
  else if(dt_conf_get_bool("ui_last/import_select_new"))
  {
    count_sel = _do_select_new(self);
  }
  else
  {
    _do_select_all(self);
    count_sel = d->from.nb;
  }

  d->is_importing = FALSE;
  _import_active(self, TRUE, count_sel);
  _update_images_number(self, count_sel);

  if(d->from.grid_area)
  {
    _kick_thumb_loader(self);
    gtk_widget_queue_draw(d->from.grid_area);
  }
  else if(d->from.store)
  {
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(d->from.store),
                                         DT_IMPORT_DATETIME, GTK_SORT_ASCENDING);
  }
  _scan_ctx_unref(ctx);
}

static void _import_add_file_callback(GObject *direnum,
                                      GAsyncResult *result,
                                      gpointer user_data)
{
  _import_scan_ctx_t *ctx = (_import_scan_ctx_t *)user_data;
  dt_lib_module_t *self = ctx->self;
  dt_lib_import_t *d = self->data;

  GError *error = NULL;
  GFileEnumerator *dir_files = G_FILE_ENUMERATOR(direnum);

  GList *file_list = g_file_enumerator_next_files_finish(dir_files, result, &error);
  GFile *gfolder = g_file_enumerator_get_container(dir_files);

  const gboolean stale = !d->from.dialog
    || g_cancellable_is_cancelled(ctx->cancellable)
    || ctx->gen != d->from.scan_gen;

  if(stale)
  {
    g_clear_error(&error);
    g_list_free_full(file_list, g_object_unref);
    g_file_enumerator_close(dir_files, NULL, NULL);
    g_object_unref(gfolder);
    g_object_unref(direnum);
    _scan_ctx_unref(ctx);
    return;
  }

  if(error)
  {
    g_file_enumerator_close(dir_files, NULL, NULL);
    g_object_unref(gfolder);
    g_object_unref(direnum);
    g_list_free_full(file_list, g_object_unref);
    if(error->code != G_IO_ERROR_CANCELLED)
      dt_print(DT_DEBUG_ALWAYS,
               "[_import_add_file_callback] error: %s", error->message);
    g_error_free(error);
    _import_advance_or_finish_scan(ctx);
    return;
  }
  else if(file_list == NULL)
  {
    // Done listing on this iterator
    g_object_unref(gfolder);
    g_file_enumerator_close(dir_files, NULL, NULL);
    g_object_unref(direnum);

    _update_images_number(self, d->from.grid_items ? _grid_checked_count(self) : 0);
    _import_advance_or_finish_scan(ctx);
    return;
  }
  else
  {
    g_file_enumerator_next_files_async(G_FILE_ENUMERATOR(direnum),
                                       FILE_REQUEST_BLOCK,
                                       G_PRIORITY_LOW,
                                       ctx->cancellable,
                                       _import_add_file_callback,
                                       ctx);

    const gboolean recursive = dt_conf_get_bool("ui_last/import_recursive");
    const gboolean include_nonraws = !dt_conf_get_bool("ui_last/import_ignore_nonraws");

    char *folder = g_file_get_path(gfolder);

    // if folder is root, consider one folder separator less
    const int offset = g_path_skip_root(folder)[0]
#ifdef WIN32
      // .. but for Windows UNC there will be a folder separator anyway
      || dt_util_path_is_UNC(folder)
#endif
      ? strlen(folder) + 1
      : strlen(folder);

    const dt_filmid_t filmroll_id = dt_film_get_id(folder);
    for(GList *node = file_list;
        node;
        node = node->next)
    {
      GFileInfo *info = node->data;

      const char *filename = g_file_info_get_display_name(info);

      if(!filename)
      {
        g_object_unref(info);
        continue;
      }

      const GFileType filetype = g_file_info_get_file_type(info);
      const time_t datetime =
        g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);

      /* g_file_info_get_is_hidden() always returns 0 on macOS, so we
         check if the filename starts with a '.' */
      const gboolean is_hidden = g_file_info_get_is_hidden(info) || filename[0] ==  '.';
      if(is_hidden)
      {
        g_object_unref(info);
        continue;
      }

      gchar *fullname = g_build_filename(folder, filename, NULL);

      if(recursive && filetype == G_FILE_TYPE_DIRECTORY)
      {
        if(g_file_test(fullname, G_FILE_TEST_IS_SYMLINK))
        {
          dt_print(DT_DEBUG_CONTROL, "[import] skip symlink %s", fullname);
        }
        else
        {
          d->to_be_visited = g_list_prepend(d->to_be_visited, g_strdup(fullname));
        }
        g_free(fullname);
      }
      // Before adding to the import list, check that the format is
      // supported by this build of dt
      else if(filetype != G_FILE_TYPE_DIRECTORY && dt_supported_image(filename))
      {
        const char *ext = g_strrstr(filename, ".");
        // Either we are not rejecting non-raw, or the file extension
        // belongs to the raw format
        if(include_nonraws ||
           (ext && ((dt_imageio_is_raw_by_extension(ext)) ||
                    !g_ascii_strncasecmp(ext, ".dng", sizeof(".dng")))))
        {
          if(d->from.seen_files
             && !g_hash_table_add(d->from.seen_files, g_strdup(fullname)))
          {
            g_free(fullname);
            g_object_unref(info);
            continue;
          }

          gboolean exists_inplace = FALSE;
          if(filmroll_id != -1)
            exists_inplace = dt_image_get_id(filmroll_id, filename) != NO_IMGID;

          gchar *basename = g_path_get_basename(filename);
          char dtid[DT_DATETIME_EXIF_LENGTH];
          dt_datetime_unix_to_exif(dtid, sizeof(dtid), &datetime);
          const gboolean exists_copy = dt_metadata_already_imported(basename, dtid);
          g_free(basename);

          if(d->from.grid_items)
          {
            if(!d->from.multi_dir_items)
            {
              if(!d->from.first_item_dir)
                d->from.first_item_dir = g_strdup(folder);
              else if(g_strcmp0(d->from.first_item_dir, folder) != 0)
                d->from.multi_dir_items = TRUE;
            }

            dt_import_grid_item_t *item = g_new0(dt_import_grid_item_t, 1);
            item->fullname = g_strdup(fullname);
            item->relname = g_strdup(&fullname[offset]);
            item->basename = g_path_get_basename(fullname);
            gchar *parent_base = g_path_get_basename(folder);
            item->disp_multi = g_strdup_printf("%s/%s", parent_base, item->basename);
            g_free(parent_base);
            item->sort_key = g_utf8_collate_key_for_filename(fullname, -1);
            item->mtime = datetime;
            item->exists_inplace = exists_inplace;
            item->exists_copy = exists_copy;
            const gboolean already = _item_exists_in_mode(item, d->import_case);
            item->checked = dt_conf_get_bool("ui_last/import_select_new") ? !already : TRUE;

            if(d->from.prev_grid_cache)
            {
              const _import_cached_item_t *cached =
                g_hash_table_lookup(d->from.prev_grid_cache, fullname);
              if(cached)
              {
                if(cached->pixbuf)
                {
                  item->pixbuf = g_object_ref(cached->pixbuf);
                  item->thumb_queued = TRUE;
                }
                if(cached->has_checked)
                  item->checked = cached->checked;
              }
            }

            g_ptr_array_add(d->from.grid_items, item);
            d->from.nb++;
          }
          else
          {
            const gboolean already_imported = (d->import_case == DT_IMPORT_INPLACE) ? exists_inplace : exists_copy;
            GDateTime *dt_datetime = g_date_time_new_from_unix_local(datetime);
            gchar *dt_txt = g_date_time_format(dt_datetime, "%x %X");

            gtk_list_store_insert_with_values(d->from.store, NULL, -1,
                               DT_IMPORT_UI_EXISTS, already_imported ? "✔" : " ",
                               DT_IMPORT_UI_FILENAME, &fullname[offset],
                               DT_IMPORT_FILENAME, fullname,
                               DT_IMPORT_UI_DATETIME, dt_txt,
                               DT_IMPORT_DATETIME, datetime,
                               DT_IMPORT_THUMB, d->from.eye,
                               -1);
            d->from.nb++;
            g_free(dt_txt);
            g_date_time_unref(dt_datetime);
          }
        }

        g_free(fullname);
      }
      else
      {
        g_free(fullname);
      }
      g_object_unref(info);
    }

    g_free(folder);
  }
  if(d->from.grid_items && d->from.grid_items->len > 0)
  {
    g_ptr_array_sort(d->from.grid_items, _grid_item_cmp);
    _grid_recompute_layout(self);
    _kick_thumb_loader(self);
    gtk_widget_queue_draw(d->from.grid_area);
  }
  g_list_free(file_list);
}

static void _import_enum_callback(GObject* source_object,
                                  GAsyncResult* res,
                                  gpointer user_data)
{
  _import_scan_ctx_t *ctx = (_import_scan_ctx_t *)user_data;
  dt_lib_module_t *self = ctx->self;
  dt_lib_import_t *d = self->data;

  GError *error = NULL;
  GFile *file = G_FILE(source_object);
  GFileEnumerator *dir_files = g_file_enumerate_children_finish(file, res, &error);

  const gboolean stale = !d->from.dialog
    || g_cancellable_is_cancelled(ctx->cancellable)
    || ctx->gen != d->from.scan_gen;

  if(stale)
  {
    g_clear_error(&error);
    if(dir_files)
    {
      g_file_enumerator_close(dir_files, NULL, NULL);
      g_object_unref(dir_files);
    }
    g_object_unref(file);
    _scan_ctx_unref(ctx);
    return;
  }

  if(error)
  {
    if(error->code != G_IO_ERROR_CANCELLED)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[_import_enum_callback] unable to create iterator,"
               " code: %d, error: %s\n", error->code, error->message);
    }
    g_error_free(error);
    g_object_unref(file);
    _import_advance_or_finish_scan(ctx);
    return;
  }

  g_file_enumerator_next_files_async(dir_files,
                                     FILE_REQUEST_BLOCK,
                                     G_PRIORITY_LOW,
                                     ctx->cancellable,
                                     _import_add_file_callback,
                                     ctx);
}

static void _import_set_file_list(const gchar *folder,
                                  _import_scan_ctx_t *ctx)
{
  GFile *gfolder = g_file_new_for_path(folder);

  g_file_enumerate_children_async(gfolder,
                                  G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                  G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                                  G_FILE_ATTRIBUTE_TIME_MODIFIED ","
                                  G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                                  G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                  G_PRIORITY_LOW,
                                  ctx->cancellable,
                                  _import_enum_callback,
                                  ctx);
}

static void _import_set_file_list_start(GPtrArray *folders,
                                        dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;

  _import_cancel(self);
  if(!folders || folders->len == 0)
  {
    d->is_importing = FALSE;
    _import_active(self, FALSE, 0);
    if(d->from.dialog)
      gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, FALSE);
    return;
  }

  d->cancel_iter = g_cancellable_new();
  d->from.nb = 0;
  d->is_importing = TRUE;

  // new selected folder, disable the thumb display button
  if(d->from.thumbs)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->from.thumbs), FALSE);

  const gboolean recursive = dt_conf_get_bool("ui_last/import_recursive");

  if(recursive && d->from.store)
  {
    // disable sorting as it is very costly for large set of files
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(d->from.store),
                                         GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID,
                                         GTK_SORT_ASCENDING);
  }

  _import_active(self, FALSE, 0);

  for(guint i = 0; i < folders->len; i++)
  {
    const char *dir = (const char *)g_ptr_array_index(folders, i);
    if(dir && dir[0])
      d->to_be_visited = g_list_append(d->to_be_visited, g_strdup(dir));
  }

  _import_scan_ctx_t *ctx = g_new0(_import_scan_ctx_t, 1);
  ctx->self = self;
  ctx->cancellable = g_object_ref(d->cancel_iter);
  ctx->gen = d->from.scan_gen;
  ctx->refs = 1;
  _import_advance_or_finish_scan(ctx);
}

static void _update_images_number(dt_lib_module_t* self,
                                  const guint nb_sel)
{
  dt_lib_import_t *d = self->data;
  GtkWidget *label = d->from.img_nb;
  if(!label) return;
  char text[256] = { 0 };
  snprintf(text, sizeof(text),
           ngettext("%d image out of %d selected", "%d images out of %d selected",
                    nb_sel), nb_sel, d->from.nb);
  gtk_label_set_text(GTK_LABEL(label), text);
}

#ifdef HAVE_GPHOTO2
static void _import_from_selection_changed(GtkTreeSelection *selection,
                                           dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  const guint nb_sel = gtk_tree_selection_count_selected_rows(selection);
  _update_images_number(self, nb_sel);
  if(!d->is_importing)
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog),
                                      GTK_RESPONSE_ACCEPT, nb_sel ? TRUE : FALSE);
}

static void _update_layout(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  const gboolean usefn = dt_conf_get_bool("session/use_filename");
  for(int j = 0; j < 2 ; j++)
  {
    GtkWidget *w = gtk_grid_get_child_at(GTK_GRID(d->from.patterns), j, d->from.fn_line);
    if(GTK_IS_WIDGET(w))
      gtk_widget_set_sensitive(w, !usefn);
  }
}

static void _usefn_toggled(GtkWidget *widget,
                           dt_lib_module_t* self)
{
  _update_layout(self);
}
#endif

static gboolean _update_files_list_ex(dt_lib_module_t *self, const gboolean preserve_checks)
{
  dt_lib_import_t *d = self->data;
  // clear parallel thumb refresh
  d->from.event = 0;
  g_atomic_int_inc(&d->from.thumb_gen);
  if(d->from.idle_feed_id)
  {
    g_source_remove(d->from.idle_feed_id);
    d->from.idle_feed_id = 0;
  }

  if(d->from.grid_items)
  {
    if(d->from.prev_grid_cache)
    {
      g_hash_table_remove_all(d->from.prev_grid_cache);
      for(guint i = 0; i < d->from.grid_items->len; i++)
      {
        const dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
        if(it->fullname && (it->pixbuf || preserve_checks))
        {
          _import_cached_item_t *ci = g_new0(_import_cached_item_t, 1);
          ci->pixbuf = it->pixbuf ? g_object_ref(it->pixbuf) : NULL;
          ci->checked = it->checked;
          ci->has_checked = preserve_checks;
          g_hash_table_replace(d->from.prev_grid_cache, g_strdup(it->fullname), ci);
        }
      }
    }

    g_ptr_array_set_size(d->from.grid_items, 0);
    if(d->from.seen_files) g_hash_table_remove_all(d->from.seen_files);
    if(d->from.seen_dirs) g_hash_table_remove_all(d->from.seen_dirs);
    d->from.last_clicked_idx = -1;
    d->from.hover_idx = -1;

    const guint n_folders = d->from.selected_folders ? d->from.selected_folders->len : 0;
    d->from.multi_dir_items = (n_folders > 1);
    if(d->from.folder_sel_lbl)
    {
      if(n_folders > 1)
      {
        gchar *lbl = g_strdup_printf(C_("import_folders", "%d selected"), (int)n_folders);
        gtk_label_set_text(GTK_LABEL(d->from.folder_sel_lbl), lbl);
        g_free(lbl);
      }
      else
      {
        gtk_label_set_text(GTK_LABEL(d->from.folder_sel_lbl), "");
      }
    }

    if(n_folders > 0)
    {
      _import_set_file_list_start(d->from.selected_folders, self);
    }
    else
    {
      _import_cancel(self);
      if(d->from.prev_grid_cache) g_hash_table_remove_all(d->from.prev_grid_cache);
      d->is_importing = FALSE;
      _import_active(self, FALSE, 0);
      if(d->from.dialog)
        gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, FALSE);
      _update_images_number(self, 0);
    }
    _grid_recompute_layout(self);
    if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
    return FALSE;
  }

  GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
  g_object_ref(model);
  gtk_tree_view_set_model(d->from.treeview, NULL);
  gtk_list_store_clear(d->from.store);
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                       GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);
#ifdef HAVE_GPHOTO2
  if(d->import_case == DT_IMPORT_CAMERA)
  {
    d->from.nb = _import_from_camera_set_file_list(self);
    gtk_widget_hide(d->from.info);
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                         DT_IMPORT_FILENAME, GTK_SORT_ASCENDING);
  }
  else
#endif
  {
    char *folder = dt_conf_get_path("ui_last/import_last_directory");
    if(folder[0])
    {
      GPtrArray *tmp = g_ptr_array_new_with_free_func(g_free);
      g_ptr_array_add(tmp, g_strdup(folder));
      _import_set_file_list_start(tmp, self);
      g_ptr_array_free(tmp, TRUE);
    }
    g_free(folder);
  }
  gtk_tree_view_set_model(d->from.treeview, model);
  g_object_unref(model);

  if(dt_conf_get_bool("ui_last/import_select_new"))
    _do_select_new(self);
  else
    _do_select_all(self);

  return FALSE;
}

static gboolean _update_files_list(dt_lib_module_t *self)
{
  return _update_files_list_ex(self, FALSE);
}

static void _import_new_toggled(GtkWidget *widget,
                                dt_lib_module_t* self)
{
  if(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget)))
    _do_select_new(self);
}

static void _ignore_nonraws_toggled(GtkWidget *widget,
                                    dt_lib_module_t* self)
{
  _update_files_list(self);
  _show_all_thumbs(self);
}

static void _recursive_toggled(GtkWidget *widget,
                               dt_lib_module_t* self)
{
  _update_files_list(self);
  _show_all_thumbs(self);
}

static void _do_select_all_clicked(GtkWidget *widget,
                                   dt_lib_module_t* self)
{
  _do_select_all(self);
}
static void _do_select_none_clicked(GtkWidget *widget,
                                    dt_lib_module_t* self)
{
  _do_select_none(self);
}

static void _do_select_new_clicked(GtkWidget *widget,
                                   dt_lib_module_t* self)
{
  _do_select_new(self);
}

static void _expander_create(dt_gui_collapsible_section_t *cs,
                             GtkBox *parent,
                             const char *label,
                             const char *pref_key,
                             dt_lib_module_t *self)
{
  dt_gui_new_collapsible_section
    (cs,
     pref_key,
     label,
     parent,
     DT_ACTION(self));
}

static gboolean _find_iter_folder(GtkTreeModel *model,
                                  GtkTreeIter *iter,
                                  const char *folder)
{
  gboolean found = FALSE;
  if(!folder) return found;
  char *path;
  do
  {
  gtk_tree_model_get(model, iter, DT_FOLDER_PATH, &path, -1);
    found = !g_strcmp0(folder, path);
    g_free(path);
    if(found) return found;
    GtkTreeIter child, parent = *iter;
    if(gtk_tree_model_iter_children(model, &child, &parent))
    {
      found = _find_iter_folder(model, &child, folder);
      if(found)
      {
        *iter = child;
        return found;
      }
    }
  } while(gtk_tree_model_iter_next(model, iter));
  return found;
}

static cairo_surface_t *_create_folder_icon_surface(GtkWidget *widget, const int logical_px)
{
  const int scale = widget ? MAX(1, gtk_widget_get_scale_factor(widget)) : 1;
  const int dim = MAX(12, (int)DT_PIXEL_APPLY_DPI(logical_px));
  cairo_surface_t *cst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dim * scale, dim * scale);
  cairo_surface_set_device_scale(cst, scale, scale);
  cairo_t *cr = cairo_create(cst);

  const double w = dim;
  const double h = dim;
  const double pad = w * 0.08;
  const double top = h * 0.18;
  const double bot = h * 0.84;
  const double r = w * 0.08;

  cairo_set_source_rgba(cr, 0.90, 0.74, 0.40, 0.92);
  cairo_new_sub_path(cr);
  cairo_move_to(cr, pad, top + r);
  cairo_arc(cr, pad + r, top + r, r, G_PI, 1.5 * G_PI);
  cairo_line_to(cr, w * 0.42, top);
  cairo_line_to(cr, w * 0.52, top + h * 0.11);
  cairo_line_to(cr, w - pad - r, top + h * 0.11);
  cairo_arc(cr, w - pad - r, top + h * 0.11 + r, r, 1.5 * G_PI, 0.0);
  cairo_line_to(cr, w - pad, bot - r);
  cairo_arc(cr, w - pad - r, bot - r, r, 0.0, 0.5 * G_PI);
  cairo_line_to(cr, pad + r, bot);
  cairo_arc(cr, pad + r, bot - r, r, 0.5 * G_PI, G_PI);
  cairo_close_path(cr);
  cairo_fill(cr);

  cairo_destroy(cr);
  return cst;
}

static gboolean _path_is_same_or_descendant(const char *path, const char *prefix)
{
  if(!path || !path[0] || !prefix || !prefix[0]) return FALSE;
  const size_t plen = strlen(prefix);
  if(strncmp(path, prefix, plen) != 0) return FALSE;
  return path[plen] == '\0'
         || G_IS_DIR_SEPARATOR(prefix[plen - 1])
         || G_IS_DIR_SEPARATOR(path[plen]);
}

static gint _folder_sort_func(GtkTreeModel *model,
                              GtkTreeIter *a,
                              GtkTreeIter *b,
                              gpointer user_data)
{
  (void)user_data;
  gint oa = 0, ob = 0;
  gchar *na = NULL, *nb = NULL;
  gtk_tree_model_get(model, a, DT_FOLDER_ROOT_ORDER, &oa, DT_FOLDER_NAME, &na, -1);
  gtk_tree_model_get(model, b, DT_FOLDER_ROOT_ORDER, &ob, DT_FOLDER_NAME, &nb, -1);

  if(oa > 0 || ob > 0)
  {
    g_free(na);
    g_free(nb);
    if(oa > 0 && ob > 0) return oa - ob;
    return oa > 0 ? -1 : 1;
  }

  gchar *ka = g_utf8_collate_key_for_filename(na ? na : "", -1);
  gchar *kb = g_utf8_collate_key_for_filename(nb ? nb : "", -1);
  const gint cmp = g_strcmp0(ka, kb);
  g_free(ka);
  g_free(kb);
  g_free(na);
  g_free(nb);
  return cmp;
}

static void _get_folders_list(GtkTreeStore *store,
                              GtkTreeIter *parent,
                              const gchar *folder,
                              const gchar *root_display_name,
                              const gint root_order,
                              const char *selected)
{
  if(!folder || !folder[0])
    return;

  // each time a new folder is added, it is set as not expanded and
  // assigned a fake child when expanded, the children are added and
  // the fake child is reused
  GError *error = NULL;
  GFile *gfolder = g_file_new_for_path(folder);
  GFileEnumerator *dir_files = g_file_enumerate_children(gfolder,
                                  G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                  G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                                  G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                  G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                                  G_FILE_ATTRIBUTE_ACCESS_CAN_READ,
                                  G_FILE_QUERY_INFO_NONE, NULL, &error);
  g_clear_error(&error);
  g_object_unref(gfolder);

  gboolean expanded = FALSE;
  GtkTreeIter iter;
  GtkTreeIter parent2;
  if(!parent)
  {
    gchar *fallback = NULL;
    const gchar *disp = root_display_name;
    if(!disp || !disp[0])
    {
      fallback = g_path_get_basename(folder);
      disp = fallback;
    }
    gtk_tree_store_insert_with_values(store, &parent2, NULL, -1,
                                      DT_FOLDER_NAME, disp,
                                      DT_FOLDER_PATH, folder,
                                      DT_FOLDER_EXPANDED, FALSE,
                                      DT_FOLDER_ROOT_ORDER, root_order, -1);
    // fake child
    gtk_tree_store_insert_with_values(store, &iter, &parent2, -1,
                                      DT_FOLDER_EXPANDED, FALSE,
                                      DT_FOLDER_ROOT_ORDER, 0, -1);
    g_free(fallback);
  }
  else
  {
    parent2 = *parent;
    gtk_tree_model_get(GTK_TREE_MODEL(store), &parent2, DT_FOLDER_EXPANDED, &expanded, -1);
  }
  GFileInfo *info = NULL;
  gint i = 0;
  if(dir_files)
  {
    while((info = g_file_enumerator_next_file(dir_files, NULL, &error)))
    {
      const char *filename = g_file_info_get_name(info);
      if(!filename)
      {
        g_object_unref(info);
        continue;
      }
      const gboolean ishidden =
        g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN);
      const gboolean canread =
        g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_ACCESS_CAN_READ);
      const GFileType filetype = g_file_info_get_file_type(info);
      if(filetype == G_FILE_TYPE_DIRECTORY && !ishidden && canread)
      {
        gchar *fullname = g_build_filename(folder, filename, NULL);
        if(!expanded)
        {
          GtkTreeIter child;
          const char *uifilename = g_file_info_get_display_name(info);
          gchar *uifullname = g_build_filename(folder, uifilename, NULL);
          gchar *basename = g_path_get_basename(uifullname);
          if(!i)
            gtk_tree_model_iter_children(GTK_TREE_MODEL(store), &iter, &parent2);
          else
            gtk_tree_store_append(store, &iter, &parent2);
          gtk_tree_store_set(store, &iter, DT_FOLDER_NAME, basename,
                                           DT_FOLDER_PATH, fullname,
                                           DT_FOLDER_EXPANDED, FALSE,
                                           DT_FOLDER_ROOT_ORDER, 0, -1);
          // fake child
          gtk_tree_store_append(store, &child, &iter);
          gtk_tree_store_set(store, &child, DT_FOLDER_EXPANDED, FALSE,
                                           DT_FOLDER_ROOT_ORDER, 0, -1);
          g_free(uifullname);
          g_free(basename);
        }
        else
        {
          iter = parent2;
          if(!_find_iter_folder(GTK_TREE_MODEL(store), &iter, fullname))
          {
            g_free(fullname);
            g_object_unref(info);
            break;
          }
        }
        if(selected && selected[0] && _path_is_same_or_descendant(selected, fullname))
          _get_folders_list(store, &iter, fullname, NULL, 0, selected);
        g_free(fullname);
        i++;
      }
      gtk_tree_store_set(store, &parent2, DT_FOLDER_EXPANDED, TRUE, -1);
      g_object_unref(info);
    }
    g_clear_error(&error);
    g_file_enumerator_close(dir_files, NULL, NULL);
    g_object_unref(dir_files);
  }
  if(!i)
  {
    // remove the fake child as there is no child
    if(gtk_tree_model_iter_children(GTK_TREE_MODEL(store), &iter, &parent2))
      gtk_tree_store_remove(store, &iter);
  }
}

static void _select_visible_folder_range(GtkTreeView *view,
                                         GtkTreeSelection *selection,
                                         GtkTreePath *p1,
                                         GtkTreePath *p2)
{
  if(!view || !selection || !p1 || !p2) return;
  GtkTreeModel *model = gtk_tree_view_get_model(view);
  if(!model) return;

  GtkTreePath *start = (gtk_tree_path_compare(p1, p2) <= 0) ? p1 : p2;
  GtkTreePath *end = (start == p1) ? p2 : p1;
  GtkTreePath *cur = gtk_tree_path_copy(start);

  while(cur && gtk_tree_path_compare(cur, end) <= 0)
  {
    GtkTreeIter iter;
    if(gtk_tree_model_get_iter(model, &iter, cur))
    {
      char *folder = NULL;
      gtk_tree_model_get(model, &iter, DT_FOLDER_PATH, &folder, -1);
      if(folder && folder[0])
        gtk_tree_selection_select_path(selection, cur);
      g_free(folder);
    }

    if(gtk_tree_view_row_expanded(view, cur))
    {
      GtkTreePath *child = gtk_tree_path_copy(cur);
      gtk_tree_path_down(child);
      if(gtk_tree_model_get_iter(model, &iter, child))
      {
        gtk_tree_path_free(cur);
        cur = child;
        continue;
      }
      gtk_tree_path_free(child);
    }

    if(!gtk_tree_model_get_iter(model, &iter, cur))
      break;
    if(gtk_tree_model_iter_next(model, &iter))
    {
      gtk_tree_path_free(cur);
      cur = gtk_tree_model_get_path(model, &iter);
      continue;
    }

    gboolean moved = FALSE;
    while(gtk_tree_path_get_depth(cur) > 1 && gtk_tree_path_up(cur))
    {
      if(gtk_tree_model_get_iter(model, &iter, cur) && gtk_tree_model_iter_next(model, &iter))
      {
        gtk_tree_path_free(cur);
        cur = gtk_tree_model_get_path(model, &iter);
        moved = TRUE;
        break;
      }
    }
    if(!moved) break;
  }
  if(cur) gtk_tree_path_free(cur);
}

static gboolean _sync_selected_folders_from_tree(dt_lib_module_t *self,
                                                 GtkTreePath *preferred_last_dir_path)
{
  dt_lib_import_t *d = self->data;
  if(!d->from.folderview || !d->from.selected_folders) return FALSE;

  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.folderview);
  GtkTreeModel *model = NULL;
  GList *rows = gtk_tree_selection_get_selected_rows(selection, &model);

  GPtrArray *next = g_ptr_array_new_with_free_func(g_free);
  for(GList *l = rows; l; l = g_list_next(l))
  {
    GtkTreeIter iter;
    if(model && gtk_tree_model_get_iter(model, &iter, (GtkTreePath *)l->data))
    {
      char *raw_folder = NULL;
      gtk_tree_model_get(model, &iter, DT_FOLDER_PATH, &raw_folder, -1);
      if(raw_folder && raw_folder[0])
        _import_add_selected_folder(next, raw_folder);
      g_free(raw_folder);
    }
  }
  g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);

  gboolean changed = (next->len != d->from.selected_folders->len);
  if(!changed)
  {
    for(guint i = 0; i < next->len; i++)
    {
      if(g_strcmp0((const char *)g_ptr_array_index(next, i),
                   (const char *)g_ptr_array_index(d->from.selected_folders, i)) != 0)
      {
        changed = TRUE;
        break;
      }
    }
  }

  g_ptr_array_free(d->from.selected_folders, TRUE);
  d->from.selected_folders = next;

  char *pref_dir = NULL;
  if(preferred_last_dir_path && model
     && gtk_tree_selection_path_is_selected(selection, preferred_last_dir_path))
  {
    GtkTreeIter iter;
    if(gtk_tree_model_get_iter(model, &iter, preferred_last_dir_path))
    {
      char *raw = NULL;
      gtk_tree_model_get(model, &iter, DT_FOLDER_PATH, &raw, -1);
      pref_dir = _normalize_dir_path(raw);
      g_free(raw);
    }
  }
  if(pref_dir && pref_dir[0])
    dt_conf_set_string("ui_last/import_last_directory", pref_dir);
  else if(d->from.selected_folders->len > 0)
    dt_conf_set_string("ui_last/import_last_directory",
                       (const char *)g_ptr_array_index(d->from.selected_folders, 0));
  g_free(pref_dir);

  return changed;
}

static void _folders_button_press_cb(GtkGestureSingle *gesture, int n_press,
                                         double x, double y,
                                         dt_lib_module_t *self)
{
  GtkWidget *view = dt_gui_get_widget(gesture);
  dt_lib_import_t *d = self->data;
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY)
    return;

  /* gesture coordinates are relative to the widget allocation, while the
   * treeview coordinate APIs expect bin-window coordinates */
  gint bin_x, bin_y;
  gtk_tree_view_convert_widget_to_bin_window_coords(GTK_TREE_VIEW(view),
                                                    (gint)x, (gint)y, &bin_x, &bin_y);

  GtkTreePath *path = NULL;
  if(!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view),
                                    bin_x, bin_y, &path, NULL, NULL, NULL)
     || !path)
  {
    return;
  }

  GtkTreeModel *model = gtk_tree_view_get_model(d->from.folderview);
  GtkTreeIter iter;
  const gboolean has_child = model && gtk_tree_model_get_iter(model, &iter, path)
                             && gtk_tree_model_iter_has_child(model, &iter);
  GdkRectangle rect;
  gtk_tree_view_get_cell_area(d->from.folderview, path, d->from.foldercol, &rect);
  gint expander_size = 14;
  gtk_widget_style_get(GTK_WIDGET(d->from.folderview), "expander-size", &expander_size, NULL);
  const gboolean over_arrow = has_child
    && bin_x < rect.x
    && bin_x >= MAX(0, rect.x - expander_size - DT_PIXEL_APPLY_DPI(8));

  if(over_arrow)
  {
    if(n_press == 1)
    {
      if(gtk_tree_view_row_expanded(d->from.folderview, path))
        gtk_tree_view_collapse_row(d->from.folderview, path);
      else
        gtk_tree_view_expand_row(d->from.folderview, path, FALSE);
      if(_sync_selected_folders_from_tree(self, NULL))
        _update_files_list_ex(self, TRUE);
    }
    gtk_tree_path_free(path);
    return;
  }

  const GdkModifierType state =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
#ifdef __APPLE__
  const gboolean is_toggle = (state & (GDK_MOD2_MASK | GDK_META_MASK | GDK_CONTROL_MASK)) != 0;
#else
  const gboolean is_toggle = (state & GDK_CONTROL_MASK) != 0;
#endif
  const gboolean is_range = (state & GDK_SHIFT_MASK) != 0;

  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.folderview);

  if(n_press == 1)
  {
    if(is_range)
    {
      GtkTreeIter anchor_iter;
      GtkTreePath *anchor = NULL;
      if(d->from.folder_anchor_path
         && model && gtk_tree_model_get_iter(model, &anchor_iter, d->from.folder_anchor_path))
      {
        anchor = gtk_tree_path_copy(d->from.folder_anchor_path);
      }
      else
      {
        GList *sels = gtk_tree_selection_get_selected_rows(selection, NULL);
        if(sels)
          anchor = gtk_tree_path_copy((GtkTreePath *)sels->data);
        else
          anchor = gtk_tree_path_copy(path);
        g_list_free_full(sels, (GDestroyNotify)gtk_tree_path_free);
      }

      if(!is_toggle)
        gtk_tree_selection_unselect_all(selection);
      _select_visible_folder_range(d->from.folderview, selection, anchor, path);
      if(!d->from.folder_anchor_path)
        d->from.folder_anchor_path = gtk_tree_path_copy(anchor);
      gtk_tree_path_free(anchor);

      if(_sync_selected_folders_from_tree(self, path))
        _update_files_list_ex(self, TRUE);
    }
    else if(is_toggle)
    {
      if(gtk_tree_selection_path_is_selected(selection, path))
        gtk_tree_selection_unselect_path(selection, path);
      else
        gtk_tree_selection_select_path(selection, path);

      if(d->from.folder_anchor_path) gtk_tree_path_free(d->from.folder_anchor_path);
      d->from.folder_anchor_path = gtk_tree_path_copy(path);

      if(_sync_selected_folders_from_tree(self, path))
        _update_files_list_ex(self, TRUE);
    }
    else
    {
      if(d->from.folder_anchor_path) gtk_tree_path_free(d->from.folder_anchor_path);
      d->from.folder_anchor_path = gtk_tree_path_copy(path);

      gtk_tree_selection_unselect_all(selection);
      gtk_tree_selection_select_path(selection, path);
      if(_sync_selected_folders_from_tree(self, path))
        _update_files_list_ex(self, FALSE);
    }
  }
  else if(n_press == 2 && !is_range && !is_toggle)
  {
    if(gtk_tree_view_row_expanded(d->from.folderview, path))
      gtk_tree_view_collapse_row(d->from.folderview, path);
    else
      gtk_tree_view_expand_row(d->from.folderview, path, FALSE);
  }

  gtk_tree_path_free(path);
}

static void _row_expanded(GtkTreeView *view,
                          GtkTreeIter *iter,
                          GtkTreePath *path,
                          dt_lib_module_t *self)
{
  (void)path;
  (void)self;
  GtkTreeModel *model = gtk_tree_view_get_model(view);
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                       GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);
  char *fullname;
  gtk_tree_model_get(model, iter, DT_FOLDER_PATH, &fullname, -1);
  _get_folders_list(GTK_TREE_STORE(model), iter, fullname, NULL, 0, "");
  g_free(fullname);
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                       GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);
}

static void _paned_position_changed(GtkWidget *widget, GParamSpec *pspec, gpointer user_data)
{
  (void)pspec;
  (void)user_data;
  const gint position = gtk_paned_get_position(GTK_PANED(widget));
  dt_conf_set_int("ui_last/import_dialog_paned_pos", position);
}

static void _set_folders_list(GtkWidget *lbox, dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  GtkTreeStore *store = gtk_tree_store_new(DT_FOLDER_NUM_COLS,
                                           G_TYPE_STRING,
                                           G_TYPE_STRING,
                                           G_TYPE_BOOLEAN,
                                           G_TYPE_INT);
  gtk_tree_sortable_set_default_sort_func(GTK_TREE_SORTABLE(store),
                                          _folder_sort_func, NULL, NULL);
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(store),
                                       GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);

  d->from.folderview = GTK_TREE_VIEW(gtk_tree_view_new());
  gtk_widget_set_name(GTK_WIDGET(d->from.folderview), "import-folder-view");
  gtk_tree_view_set_headers_visible(d->from.folderview, FALSE);
  gtk_tree_view_set_tooltip_column(d->from.folderview, DT_FOLDER_PATH);

  GtkWidget *w = dt_gui_scroll_wrap(GTK_WIDGET(d->from.folderview));
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(w),
                                 GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_tooltip_text(GTK_WIDGET(d->from.folderview),
                              _("select one or more folders (Cmd/Ctrl+click or Shift+click for multiple)"));

  GtkTreeSelection *folder_sel = gtk_tree_view_get_selection(d->from.folderview);
  gtk_tree_selection_set_mode(folder_sel, GTK_SELECTION_MULTIPLE);

  d->from.folder_surface = _create_folder_icon_surface(d->from.dialog, 14);
  GtkTreeViewColumn *column = gtk_tree_view_column_new();
  GtkCellRenderer *icon_renderer = gtk_cell_renderer_pixbuf_new();
  if(d->from.folder_surface)
    g_object_set(icon_renderer, "surface", d->from.folder_surface, NULL);
  gtk_cell_renderer_set_padding(icon_renderer,
                                (gint)DT_PIXEL_APPLY_DPI(4),
                                (gint)DT_PIXEL_APPLY_DPI(2));
  gtk_tree_view_column_pack_start(column, icon_renderer, FALSE);

  GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
  gtk_cell_renderer_set_padding(renderer,
                                (gint)DT_PIXEL_APPLY_DPI(4),
                                (gint)DT_PIXEL_APPLY_DPI(4));
  gtk_tree_view_column_pack_start(column, renderer, TRUE);
  gtk_tree_view_column_add_attribute(column, renderer, "text", DT_FOLDER_NAME);

  gtk_tree_view_append_column(d->from.folderview, column);
  gtk_tree_view_column_set_expand(column, TRUE);
  gtk_tree_view_column_set_resizable(column, TRUE);
  gtk_tree_view_set_expander_column(d->from.folderview, column);
  g_signal_connect(d->from.folderview, "row-expanded", G_CALLBACK(_row_expanded), self);

  GtkGesture *folder_gesture = gtk_gesture_multi_press_new(GTK_WIDGET(d->from.folderview));
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(folder_gesture),
                                             GTK_PHASE_CAPTURE);
  dt_gui_add_controller(GTK_WIDGET(d->from.folderview), folder_gesture);
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(folder_gesture), GDK_BUTTON_PRIMARY);
  g_signal_connect(folder_gesture, "begin", G_CALLBACK(dt_gui_gesture_claim), NULL);
  g_signal_connect(folder_gesture, "pressed", G_CALLBACK(_folders_button_press_cb), self);

  gtk_tree_view_column_set_min_width(column, DT_PIXEL_APPLY_DPI(190));
  d->from.foldercol = column;
  gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(w),
                                            DT_PIXEL_APPLY_DPI(190));
  gtk_tree_view_set_model(d->from.folderview, GTK_TREE_MODEL(store));

  GtkWidget *folder_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(4));
  GtkWidget *hdr_lbl = gtk_label_new(NULL);
  gchar *markup = g_strdup_printf("<b>%s</b>", _("folders"));
  gtk_label_set_markup(GTK_LABEL(hdr_lbl), markup);
  g_free(markup);
  gtk_label_set_xalign(GTK_LABEL(hdr_lbl), 0.0f);
  gtk_widget_set_valign(hdr_lbl, GTK_ALIGN_CENTER);

  GtkWidget *browse_btn = gtk_button_new_with_label(_("other folder..."));
  gtk_widget_set_tooltip_text(browse_btn, _("browse and select one or more folders on disk"));
  gtk_widget_set_valign(browse_btn, GTK_ALIGN_CENTER);
  g_signal_connect(browse_btn, "clicked", G_CALLBACK(_lib_import_select_folder), self);

  d->from.folder_sel_lbl = gtk_label_new("");
  gtk_widget_set_valign(d->from.folder_sel_lbl, GTK_ALIGN_CENTER);
  gtk_widget_set_opacity(d->from.folder_sel_lbl, 0.75);

  gtk_box_pack_start(GTK_BOX(folder_hdr), hdr_lbl, FALSE, FALSE, DT_PIXEL_APPLY_DPI(2));
  gtk_box_pack_start(GTK_BOX(folder_hdr), browse_btn, FALSE, FALSE, DT_PIXEL_APPLY_DPI(6));
  gtk_box_pack_end(GTK_BOX(folder_hdr), d->from.folder_sel_lbl, FALSE, FALSE, DT_PIXEL_APPLY_DPI(4));

  gtk_box_pack_start(GTK_BOX(lbox), folder_hdr, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(lbox), w, TRUE, TRUE, 0);
}

static void _ensure_and_select_folder_in_tree(dt_lib_module_t *self,
                                              const char *target_folder,
                                              const gboolean scroll_to)
{
  dt_lib_import_t *d = self->data;
  if(!target_folder || !target_folder[0] || !d->from.folderview) return;
  GtkTreeModel *model = gtk_tree_view_get_model(d->from.folderview);
  if(!model) return;

  GtkTreeIter iter;
  if(!gtk_tree_model_get_iter_first(model, &iter)) return;

  GtkTreeIter best_root = iter;
  gboolean have_root = FALSE;
  size_t best_len = 0;
  do
  {
    char *rpath = NULL;
    gtk_tree_model_get(model, &iter, DT_FOLDER_PATH, &rpath, -1);
    if(rpath && _path_is_same_or_descendant(target_folder, rpath))
    {
      const size_t l = strlen(rpath);
      if(!have_root || l > best_len)
      {
        best_root = iter;
        best_len = l;
        have_root = TRUE;
      }
    }
    g_free(rpath);
  } while(gtk_tree_model_iter_next(model, &iter));

  if(!have_root) return;

  GtkTreeIter cur = best_root;
  for(int depth_guard = 0; depth_guard < 64; depth_guard++)
  {
    char *cur_path_str = NULL;
    gtk_tree_model_get(model, &cur, DT_FOLDER_PATH, &cur_path_str, -1);
    const gboolean exact = (g_strcmp0(cur_path_str, target_folder) == 0);
    g_free(cur_path_str);

    if(exact)
    {
      GtkTreePath *tpath = gtk_tree_model_get_path(model, &cur);
      GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.folderview);
      gtk_tree_selection_select_path(selection, tpath);
      if(scroll_to)
      {
        gtk_tree_view_scroll_to_cell(d->from.folderview, tpath, NULL, TRUE, 0.5, 0.5);
        if(d->from.folder_anchor_path) gtk_tree_path_free(d->from.folder_anchor_path);
        d->from.folder_anchor_path = gtk_tree_path_copy(tpath);
      }
      gtk_tree_path_free(tpath);
      return;
    }

    GtkTreePath *cpath = gtk_tree_model_get_path(model, &cur);
    if(!gtk_tree_view_row_expanded(d->from.folderview, cpath))
      gtk_tree_view_expand_row(d->from.folderview, cpath, FALSE);
    gtk_tree_path_free(cpath);

    GtkTreeIter child;
    if(!gtk_tree_model_iter_children(model, &child, &cur))
      return;

    gboolean found_child = FALSE;
    do
    {
      char *ch_path = NULL;
      gtk_tree_model_get(model, &child, DT_FOLDER_PATH, &ch_path, -1);
      if(ch_path && _path_is_same_or_descendant(target_folder, ch_path))
      {
        cur = child;
        found_child = TRUE;
        g_free(ch_path);
        break;
      }
      g_free(ch_path);
    } while(gtk_tree_model_iter_next(model, &child));

    if(!found_child) return;
  }
}

typedef struct dt_import_root_entry_t
{
  char *name;
  char *path;
} dt_import_root_entry_t;

static void _import_root_entry_free(gpointer data)
{
  dt_import_root_entry_t *e = (dt_import_root_entry_t *)data;
  if(!e) return;
  g_free(e->name);
  g_free(e->path);
  g_free(e);
}

static void _append_import_root(GPtrArray *roots, const char *name, const char *raw_path)
{
  if(!raw_path || !raw_path[0] || !g_file_test(raw_path, G_FILE_TEST_IS_DIR))
    return;

  char *path = g_strdup(raw_path);
  size_t len = strlen(path);
  while(len > 1 && G_IS_DIR_SEPARATOR(path[len - 1])
#ifdef _WIN32
        && !(len == 3 && path[1] == ':')
#endif
        )
    path[--len] = '\0';

  for(guint i = 0; i < roots->len; i++)
  {
    const dt_import_root_entry_t *existing = g_ptr_array_index(roots, i);
    if(!g_strcmp0(existing->path, path))
    {
      g_free(path);
      return;
    }
  }

  dt_import_root_entry_t *e = g_new0(dt_import_root_entry_t, 1);
  e->name = (name && name[0]) ? g_strdup(name) : g_path_get_basename(path);
  e->path = path;
  g_ptr_array_add(roots, e);
}

static void _update_folders_list(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
  GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(d->from.folderview));
  g_object_ref(model);
  gtk_tree_view_set_model(d->from.folderview, NULL);
  gtk_tree_store_clear(GTK_TREE_STORE(model));

  GPtrArray *roots = g_ptr_array_new_with_free_func(_import_root_entry_free);
  _append_import_root(roots, _("desktop"), g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP));
  _append_import_root(roots, _("downloads"), g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD));
  _append_import_root(roots, _("pictures"), g_get_user_special_dir(G_USER_DIRECTORY_PICTURES));

  gchar *homedir = dt_loc_get_home_dir(NULL);
  _append_import_root(roots, _("home folder"), homedir);
  g_free(homedir);

#ifdef _WIN32
  for(char drv = 'A'; drv <= 'Z'; drv++)
  {
    char dpath[4] = { drv, ':', '\\', '\0' };
    if(g_file_test(dpath, G_FILE_TEST_IS_DIR))
      _append_import_root(roots, dpath, dpath);
  }
#else
#ifdef __APPLE__
  GDir *vdir = g_dir_open("/Volumes", 0, NULL);
  if(vdir)
  {
    const char *entry = NULL;
    while((entry = g_dir_read_name(vdir)))
    {
      if(entry[0] == '.') continue;
      gchar *vpath = g_build_filename("/Volumes", entry, NULL);
      char *resolved = realpath(vpath, NULL);
      const gboolean is_root = resolved && !g_strcmp0(resolved, "/");
      free(resolved);
      if(!is_root && g_file_test(vpath, G_FILE_TEST_IS_DIR))
        _append_import_root(roots, entry, vpath);
      g_free(vpath);
    }
    g_dir_close(vdir);
  }
#endif
  GVolumeMonitor *vm = g_volume_monitor_get();
  if(vm)
  {
    GList *mounts = g_volume_monitor_get_mounts(vm);
    for(GList *m = mounts; m; m = g_list_next(m))
    {
      GMount *mount = G_MOUNT(m->data);
      GFile *root = g_mount_get_root(mount);
      if(root)
      {
        gchar *mp = g_file_get_path(root);
        gchar *mname = g_mount_get_name(mount);
        if(mp && g_strcmp0(mp, "/") != 0 && g_file_test(mp, G_FILE_TEST_IS_DIR))
          _append_import_root(roots, mname, mp);
        g_free(mname);
        g_free(mp);
        g_object_unref(root);
      }
    }
    g_list_free_full(mounts, g_object_unref);
    g_object_unref(vm);
  }
  _append_import_root(roots, _("system disk"), "/");
#endif

  char *folder = dt_conf_get_path("ui_last/import_last_directory");
  if(!folder[0] || !g_file_test(folder, G_FILE_TEST_IS_DIR))
  {
    g_free(folder);
    folder = dt_conf_get_path("ui_last/import_last_place");
  }
  if((!folder[0] || !g_file_test(folder, G_FILE_TEST_IS_DIR)) && roots->len > 0)
  {
    g_free(folder);
    folder = g_strdup(((const dt_import_root_entry_t *)g_ptr_array_index(roots, 0))->path);
  }
  if(folder[0] && g_file_test(folder, G_FILE_TEST_IS_DIR))
    dt_conf_set_string("ui_last/import_last_directory", folder);

  if(d->from.selected_folders && d->from.selected_folders->len == 0 && folder[0])
    _import_add_selected_folder(d->from.selected_folders, folder);

  if(d->from.selected_folders)
  {
    for(guint s = 0; s < d->from.selected_folders->len; s++)
    {
      const char *sf = (const char *)g_ptr_array_index(d->from.selected_folders, s);
      gboolean covered = FALSE;
      for(guint i = 0; i < roots->len; i++)
      {
        const dt_import_root_entry_t *e = g_ptr_array_index(roots, i);
        if(_path_is_same_or_descendant(sf, e->path))
        {
          covered = TRUE;
          break;
        }
      }
      if(!covered)
        _append_import_root(roots, NULL, sf);
    }
  }

  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                       GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);

  for(guint i = 0; i < roots->len; i++)
  {
    const dt_import_root_entry_t *e = g_ptr_array_index(roots, i);
    _get_folders_list(GTK_TREE_STORE(model),
                      NULL,
                      e->path,
                      e->name,
                      (gint)(i + 1),
                      "");
  }

  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                       GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID,
                                       GTK_SORT_ASCENDING);
  gtk_tree_view_set_model(d->from.folderview, model);
  g_object_unref(model);

  if(d->from.selected_folders && d->from.selected_folders->len > 0)
  {
    for(guint s = 0; s < d->from.selected_folders->len; s++)
    {
      const char *sf = (const char *)g_ptr_array_index(d->from.selected_folders, s);
      _ensure_and_select_folder_in_tree(self, sf, s == 0);
    }
  }
  else if(folder[0])
  {
    _ensure_and_select_folder_in_tree(self, folder, TRUE);
  }

  g_ptr_array_free(roots, TRUE);
  g_free(folder);
}

static void _lib_import_select_folder(GtkWidget *widget,
                                      dt_lib_module_t *self)
{
  (void)widget;
  dt_lib_import_t *d = self->data;
  GtkWidget *win = dt_ui_main_window(darktable.gui->ui);

  GtkFileChooserNative *filechooser = gtk_file_chooser_native_new(
      _("select directory"), GTK_WINDOW(win),
      GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, _("_open"), _("_cancel"));
  gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(filechooser), TRUE);

  // run the native dialog
  const char *last_dir = dt_conf_get_string_const("ui_last/import_last_directory");
  dt_conf_get_folder_to_file_chooser((last_dir && last_dir[0])
                                     ? "ui_last/import_last_directory"
                                     : "ui_last/import_last_place",
                                     GTK_FILE_CHOOSER(filechooser));
  if(gtk_native_dialog_run(GTK_NATIVE_DIALOG(filechooser)) == GTK_RESPONSE_ACCEPT)
  {
    GSList *dirs = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(filechooser));
    if(dirs)
    {
      if(d->from.selected_folders)
        g_ptr_array_set_size(d->from.selected_folders, 0);
      else
        d->from.selected_folders = g_ptr_array_new_with_free_func(g_free);

      for(GSList *l = dirs; l; l = g_slist_next(l))
        _import_add_selected_folder(d->from.selected_folders, (const char *)l->data);
      g_slist_free_full(dirs, g_free);

      if(d->from.selected_folders->len > 0)
      {
        dt_conf_set_string("ui_last/import_last_directory",
                           (const char *)g_ptr_array_index(d->from.selected_folders, 0));
        _import_cancel(self);
        _update_folders_list(self);
        _update_files_list_ex(self, FALSE);
      }
    }
  }
  g_object_unref(filechooser);
}

#ifdef HAVE_GPHOTO2
static void _set_files_list(GtkWidget *rbox, dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  d->from.store = gtk_list_store_new(DT_IMPORT_NUM_COLS, G_TYPE_BOOLEAN, GDK_TYPE_PIXBUF,
                                     G_TYPE_STRING, G_TYPE_STRING,
                                     G_TYPE_STRING, G_TYPE_STRING,
                                     G_TYPE_UINT64);
  d->from.eye = dt_draw_paint_to_pixbuf(GTK_WIDGET(d->from.dialog), 13, 0,
                                        dtgtk_cairo_paint_eye);

  // Create the treview with list model data store
  d->from.treeview = GTK_TREE_VIEW(gtk_tree_view_new());
  d->from.w = dt_gui_scroll_wrap(GTK_WIDGET(d->from.treeview));
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(d->from.w), GTK_POLICY_NEVER,
                                 GTK_POLICY_ALWAYS);

  GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
  GtkTreeViewColumn *column =
    gtk_tree_view_column_new_with_attributes("✔", renderer, "text",
                                             DT_IMPORT_UI_EXISTS, NULL);
  g_object_set(renderer, "xalign", 0.5, NULL);
  gtk_tree_view_append_column(d->from.treeview, column);
  gtk_tree_view_column_set_alignment(column, 0.5);
  gtk_tree_view_column_set_min_width(column, DT_PIXEL_APPLY_DPI(25));
  GtkWidget *header = gtk_tree_view_column_get_button(column);
  gtk_widget_set_tooltip_text(header, _("mark already imported images"));

  renderer = gtk_cell_renderer_text_new();
  column = gtk_tree_view_column_new_with_attributes(_("name"), renderer, "text",
                                                    DT_IMPORT_UI_FILENAME, NULL);
  gtk_tree_view_append_column(d->from.treeview, column);

  gtk_tree_view_column_set_expand(column, TRUE);
  gtk_tree_view_column_set_resizable(column, TRUE);
  gtk_tree_view_column_set_min_width(column, DT_PIXEL_APPLY_DPI(200));
  g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
  gtk_tree_view_column_set_sort_column_id(column, DT_IMPORT_FILENAME);

  renderer = gtk_cell_renderer_text_new();
  column = gtk_tree_view_column_new_with_attributes(_("modified"), renderer, "text",
                                                    DT_IMPORT_UI_DATETIME, NULL);
  gtk_tree_view_append_column(d->from.treeview, column);
  gtk_tree_view_column_set_sort_column_id(column, DT_IMPORT_DATETIME);
  header = gtk_tree_view_column_get_button(column);
  gtk_widget_set_tooltip_text
    (header,
     _("file 'modified date/time', may be different from 'Exif date/time'"));
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(d->from.store),
                                       DT_IMPORT_DATETIME, GTK_SORT_ASCENDING);

  renderer = gtk_cell_renderer_pixbuf_new();
  column = gtk_tree_view_column_new_with_attributes("", renderer, "pixbuf",
                                                    DT_IMPORT_THUMB, NULL);
  gtk_tree_view_append_column(d->from.treeview, column);
  GtkWidget *button = dtgtk_togglebutton_new(dtgtk_cairo_paint_eye, 0, NULL);
  dt_gui_add_class(button, "dt_transparent_background");
  gtk_widget_show(button);
  header = gtk_tree_view_column_get_button(column);
  gtk_widget_set_tooltip_text(header, _("show/hide thumbnails"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), FALSE);
  gtk_tree_view_column_set_widget(column, button);
  g_signal_connect(column, "clicked", G_CALLBACK(_all_thumb_toggled), self);
  d->from.thumbs = button;
  gtk_tree_view_column_set_alignment(column, 0.5);
  gtk_tree_view_column_set_clickable(column, TRUE);
  gtk_tree_view_column_set_min_width(column, DT_PIXEL_APPLY_DPI(128));
  d->from.pixcol = column;
  dt_gui_connect_click(d->from.treeview, _files_button_press_cb, NULL, self);

  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.treeview);
  gtk_tree_selection_set_mode(selection, GTK_SELECTION_MULTIPLE);
  g_signal_connect(G_OBJECT(selection), "changed",
                   G_CALLBACK(_import_from_selection_changed), self);

  gtk_tree_view_set_model(d->from.treeview, GTK_TREE_MODEL(d->from.store));
  gtk_tree_view_set_headers_visible(d->from.treeview, TRUE);

  gtk_box_pack_start(GTK_BOX(rbox), GTK_WIDGET(d->from.w), TRUE, TRUE, 0);
}
#endif

static void _browse_basedir_clicked(GtkWidget *widget,
                                    GtkEntry *basedir)
{
  GtkWidget *topwindow = gtk_widget_get_toplevel(widget);
  if(!GTK_IS_WINDOW(topwindow))
  {
    topwindow = dt_ui_main_window(darktable.gui->ui);
  }

  GtkFileChooserNative *filechooser = gtk_file_chooser_native_new(
      _("select directory"), GTK_WINDOW(topwindow),
      GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, _("_open"), _("_cancel"));

  gchar *old = g_strdup(gtk_entry_get_text(basedir));
  char *c = g_strstr_len(old, -1, "$");
  if(c) *c = '\0';
  gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(filechooser), old);
  g_free(old);
  if(gtk_native_dialog_run(GTK_NATIVE_DIALOG(filechooser)) == GTK_RESPONSE_ACCEPT)
  {
    gchar *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(filechooser));

    // dir can now contain '\': on Windows it's the path separator,
    // on other platforms it can be part of a regular folder name.
    // This would later clash with variable substitution, so we have to escape them
    gchar *escaped = dt_util_str_replace(dir, "\\", "\\\\");

    gtk_entry_set_text(basedir, escaped); // the signal handler will write this to conf
    gtk_editable_set_position(GTK_EDITABLE(basedir), strlen(escaped));
    g_free(dir);
    g_free(escaped);
  }
  g_object_unref(filechooser);
}

#ifdef HAVE_GPHOTO2
static void _set_expander_content(GtkWidget *rbox,
                                  dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  // separator
  dt_gui_add_class(GTK_WIDGET(d->from.w), "dt_section_label");
  // job code
  GtkWidget *import_patterns = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  GtkGrid *grid = GTK_GRID(gtk_grid_new());
  gtk_grid_set_column_spacing(grid, DT_PIXEL_APPLY_DPI(5));
  gint line = 0;
  dt_gui_preferences_string(grid, "ui_last/import_jobcode", 0, line++);
  gtk_box_pack_start(GTK_BOX(import_patterns), GTK_WIDGET(grid), FALSE, FALSE, 0);

  // collapsible section
  _expander_create(&d->from.cs, GTK_BOX(import_patterns),
                   _("naming rules"), "ui_last/session_expander_import", NULL);

  // import patterns
  grid = GTK_GRID(gtk_grid_new());
  gtk_grid_set_column_spacing(grid, DT_PIXEL_APPLY_DPI(5));
  d->from.datetime = dt_gui_preferences_string
    (grid, "ui_last/import_datetime_override", 0, line++);
  GtkWidget *basedir = dt_gui_preferences_string
    (grid, "session/base_directory_pattern", 0, line++);

  GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  g_object_ref(basedir);
  gtk_container_remove(GTK_CONTAINER(grid), basedir);
  gtk_box_pack_start(GTK_BOX(hbox), basedir, TRUE, TRUE, 0);
  g_object_unref(basedir);
  GtkWidget *browsedir = dtgtk_button_new_full(dtgtk_cairo_paint_directory, CPF_NONE, NULL,
      &(dtgtk_button_config_t){
        .tooltip = _("select directory"),
        .clicked_cb = G_CALLBACK(_browse_basedir_clicked),
        .clicked_data = basedir,
      });
  gtk_widget_set_name(browsedir, "non-flat");

  gtk_box_pack_start(GTK_BOX(hbox), browsedir, FALSE, FALSE, 0);
  gtk_grid_attach_next_to(grid, hbox, gtk_grid_get_child_at(grid, 0, line - 1),
                          GTK_POS_RIGHT, 1, 1);

  dt_gui_preferences_string(grid, "session/sub_directory_pattern", 0, line++);
  GtkWidget *usefn = dt_gui_preferences_bool(grid, "session/use_filename", 0,
                                             line++, FALSE);
  d->from.fn_line = line;
  dt_gui_preferences_string(grid, "session/filename_pattern", 0, line++);
  gtk_box_pack_start(GTK_BOX(d->from.cs.container), GTK_WIDGET(grid), FALSE, FALSE, 0);
  d->from.patterns = grid;
  _update_layout(self);
  g_signal_connect(usefn, "toggled", G_CALLBACK(_usefn_toggled), self);
  gtk_box_pack_start(GTK_BOX(rbox), import_patterns, FALSE, FALSE, 0);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  grid = GTK_GRID(gtk_grid_new());
  gtk_grid_set_column_spacing(grid, DT_PIXEL_APPLY_DPI(5));
  dt_gui_preferences_bool(grid, "ui_last/import_keep_open", 0, 0, TRUE);
  gtk_box_pack_end(GTK_BOX(box), GTK_WIDGET(grid), FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(rbox), GTK_WIDGET(box), FALSE, FALSE, 0);
}
#endif

static void _import_from_dialog_new(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  GtkWidget *win = dt_ui_main_window(darktable.gui->ui);

  d->from.dialog = gtk_dialog_new_with_buttons
    (d->import_case == DT_IMPORT_CAMERA ? _(_import_text[DT_IMPORT_CAMERA]) : _("import photos"),
     NULL,
     GTK_DIALOG_MODAL,
     _("_cancel"), GTK_RESPONSE_CANCEL,
     _("import"), GTK_RESPONSE_ACCEPT,
     NULL);
  gtk_dialog_set_default_response(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT);
  dt_gui_dialog_add_help(GTK_DIALOG(d->from.dialog), "import_dialog");

#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_disallow_fullscreen(d->from.dialog);
#endif
  gtk_window_set_default_size(GTK_WINDOW(d->from.dialog),
                              DT_PIXEL_APPLY_DPI(1120), DT_PIXEL_APPLY_DPI(720));
  dt_gui_dialog_restore_size(GTK_DIALOG(d->from.dialog), "import");
  gtk_window_set_transient_for(GTK_WINDOW(d->from.dialog), GTK_WINDOW(win));
  dt_gui_connect_key(d->from.dialog, _import_dialog_key_pressed, self);

  if(d->import_case != DT_IMPORT_CAMERA)
  {
    d->from.grid_items = g_ptr_array_new_with_free_func(_grid_item_free);
    d->from.selected_folders = g_ptr_array_new_with_free_func(g_free);
    d->from.seen_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    d->from.seen_dirs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    d->from.prev_grid_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, _cached_item_free);
    d->from.thumb_px = dt_conf_get_int("ui_last/import_thumb_size");
    if(d->from.thumb_px < 100 || d->from.thumb_px > 260) d->from.thumb_px = 160;
    d->from.last_clicked_idx = -1;
    d->from.hover_idx = -1;
    d->from.thumb_pool = g_thread_pool_new(_thumb_worker, NULL, 4, FALSE, NULL);
    g_atomic_int_set(&d->from.thumb_gen, 1);

    // Top Lightroom-style mode bar: centered long [添加] [复制] buttons + description below
    GtkWidget *top_bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(6));
    gtk_widget_set_margin_top(top_bar, DT_PIXEL_APPLY_DPI(8));
    gtk_widget_set_margin_bottom(top_bar, DT_PIXEL_APPLY_DPI(6));
    gtk_widget_set_margin_start(top_bar, DT_PIXEL_APPLY_DPI(12));
    gtk_widget_set_margin_end(top_bar, DT_PIXEL_APPLY_DPI(12));

    GtkWidget *seg_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_name(seg_box, "import-mode-switch");
    dt_gui_add_class(seg_box, "linked");
    gtk_box_set_homogeneous(GTK_BOX(seg_box), TRUE);
    gtk_widget_set_halign(seg_box, GTK_ALIGN_CENTER);
    d->from.mode_add_btn = gtk_toggle_button_new_with_label(_("add"));
    d->from.mode_copy_btn = gtk_toggle_button_new_with_label(_("copy"));
    gtk_widget_set_size_request(d->from.mode_add_btn, DT_PIXEL_APPLY_DPI(190), DT_PIXEL_APPLY_DPI(32));
    gtk_widget_set_size_request(d->from.mode_copy_btn, DT_PIXEL_APPLY_DPI(190), DT_PIXEL_APPLY_DPI(32));
    d->from.updating_mode = TRUE;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->from.mode_add_btn), d->import_case == DT_IMPORT_INPLACE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->from.mode_copy_btn), d->import_case == DT_IMPORT_COPY);
    d->from.updating_mode = FALSE;
    g_signal_connect(d->from.mode_add_btn, "toggled", G_CALLBACK(_import_mode_toggled_cb), self);
    g_signal_connect(d->from.mode_copy_btn, "toggled", G_CALLBACK(_import_mode_toggled_cb), self);
    gtk_box_pack_start(GTK_BOX(seg_box), d->from.mode_add_btn, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(seg_box), d->from.mode_copy_btn, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(top_bar), seg_box, FALSE, FALSE, 0);

    d->from.mode_desc_lbl = gtk_label_new(
        d->import_case == DT_IMPORT_COPY
            ? _("copy files to destination folder and add to catalog")
            : _("add to catalog in place without moving original files"));
    gtk_widget_set_name(d->from.mode_desc_lbl, "import-mode-desc");
    gtk_label_set_xalign(GTK_LABEL(d->from.mode_desc_lbl), 0.5f);
    gtk_widget_set_halign(d->from.mode_desc_lbl, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(top_bar), d->from.mode_desc_lbl, FALSE, FALSE, 0);

    // Destination bar (only shown in Copy mode)
    d->from.dest_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(6));
    const char *cur_base = dt_conf_get_string_const("session/base_directory_pattern");
    if(!cur_base || !cur_base[0])
      dt_conf_set_string("session/base_directory_pattern", "$(PICTURES_FOLDER)/Darktable");
    GtkGrid *dgrid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_column_spacing(dgrid, DT_PIXEL_APPLY_DPI(6));
    GtkWidget *dest_lbl = gtk_label_new(_("destination:"));
    d->from.dest_entry = dt_gui_preferences_string(dgrid, "session/base_directory_pattern", 0, 0);
    g_object_ref(d->from.dest_entry);
    gtk_container_remove(GTK_CONTAINER(dgrid), d->from.dest_entry);
    gtk_widget_set_hexpand(d->from.dest_entry, TRUE);
    GtkWidget *browsedir = gtk_button_new_with_label(_("choose folder..."));
    g_signal_connect(browsedir, "clicked", G_CALLBACK(_browse_basedir_clicked), d->from.dest_entry);
    GtkWidget *sub_lbl = gtk_label_new(_("subfolder:"));
    GtkWidget *sub_entry = dt_gui_preferences_string(dgrid, "session/sub_directory_pattern", 0, 1);
    g_object_ref(sub_entry);
    gtk_container_remove(GTK_CONTAINER(dgrid), sub_entry);
    gtk_widget_set_size_request(sub_entry, DT_PIXEL_APPLY_DPI(170), -1);

    gtk_box_pack_start(GTK_BOX(d->from.dest_bar), dest_lbl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(d->from.dest_bar), d->from.dest_entry, TRUE, TRUE, 0);
    g_object_unref(d->from.dest_entry);
    gtk_box_pack_start(GTK_BOX(d->from.dest_bar), browsedir, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(d->from.dest_bar), sub_lbl, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(d->from.dest_bar), sub_entry, FALSE, FALSE, 0);
    g_object_unref(sub_entry);
    gtk_box_pack_start(GTK_BOX(top_bar), d->from.dest_bar, FALSE, FALSE, 0);
    gtk_widget_set_no_show_all(d->from.dest_bar, TRUE);
    gtk_widget_set_visible(d->from.dest_bar, d->import_case == DT_IMPORT_COPY);

    dt_gui_dialog_add(GTK_DIALOG(d->from.dialog), top_bar);
    GtkWidget *hdr_sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_name(hdr_sep, "import-header-sep");
    dt_gui_dialog_add(GTK_DIALOG(d->from.dialog), hdr_sep);
  }

  GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_name(paned, "import-main-paned");
  int paned_pos = dt_conf_get_int("ui_last/import_dialog_paned_pos");
  if(paned_pos < DT_PIXEL_APPLY_DPI(200)) paned_pos = DT_PIXEL_APPLY_DPI(280);
  gtk_paned_set_position(GTK_PANED(paned), paned_pos);

  // right pane
  GtkWidget *rbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(6));
  gtk_widget_set_margin_top(rbox, DT_PIXEL_APPLY_DPI(6));
  gtk_widget_set_margin_bottom(rbox, DT_PIXEL_APPLY_DPI(6));
  gtk_widget_set_margin_start(rbox, DT_PIXEL_APPLY_DPI(12));
  gtk_widget_set_margin_end(rbox, DT_PIXEL_APPLY_DPI(10));
  gtk_paned_pack2(GTK_PANED(paned), rbox, TRUE, FALSE);
  dt_gui_dialog_add(GTK_DIALOG(d->from.dialog), paned);

  if(d->import_case != DT_IMPORT_CAMERA)
  {
    // Right toolbar: Select All / None / New + count + Thumbnail size slider
    GtkWidget *rbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(6));
    d->select_all = gtk_button_new_with_label(_("select all"));
    g_signal_connect(d->select_all, "clicked", G_CALLBACK(_do_select_all_clicked), self);
    d->select_none = gtk_button_new_with_label(_("select none"));
    g_signal_connect(d->select_none, "clicked", G_CALLBACK(_do_select_none_clicked), self);
    d->select_new = gtk_button_new_with_label(_("select new"));
    g_signal_connect(d->select_new, "clicked", G_CALLBACK(_do_select_new_clicked), self);
    d->from.img_nb = gtk_label_new("");
    gtk_widget_set_margin_start(d->from.img_nb, DT_PIXEL_APPLY_DPI(8));

    GtkWidget *sz_lbl = gtk_label_new(_("thumbnail size"));
    d->from.thumb_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 100, 260, 10);
    gtk_scale_set_draw_value(GTK_SCALE(d->from.thumb_scale), FALSE);
    gtk_range_set_value(GTK_RANGE(d->from.thumb_scale), d->from.thumb_px);
    gtk_widget_set_size_request(d->from.thumb_scale, DT_PIXEL_APPLY_DPI(120), -1);
    g_signal_connect(d->from.thumb_scale, "value-changed", G_CALLBACK(_thumb_size_changed_cb), self);

    gtk_box_pack_start(GTK_BOX(rbar), d->select_all, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rbar), d->select_none, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rbar), d->select_new, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rbar), d->from.img_nb, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(rbar), d->from.thumb_scale, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(rbar), sz_lbl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rbox), rbar, FALSE, FALSE, 0);

    // Virtualized Cairo photo preview grid
    d->from.grid_area = gtk_drawing_area_new();
    gtk_widget_add_events(d->from.grid_area,
                          GDK_BUTTON_PRESS_MASK | GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(d->from.grid_area, "draw", G_CALLBACK(_grid_draw_cb), self);
    dt_gui_connect_click(d->from.grid_area, _grid_button_press_cb, NULL, self);
    dt_gui_connect_motion(d->from.grid_area, _grid_motion_cb, NULL, NULL, self);

    d->from.grid_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(d->from.grid_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(d->from.grid_scroll), d->from.grid_area);
    g_signal_connect(d->from.grid_scroll, "size-allocate", G_CALLBACK(_grid_size_allocate_cb), self);
    GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(d->from.grid_scroll));
    g_signal_connect(vadj, "value-changed", G_CALLBACK(_grid_scroll_changed_cb), self);
    gtk_box_pack_start(GTK_BOX(rbox), d->from.grid_scroll, TRUE, TRUE, 0);

    // Left pane: unified folder tree + options
    g_signal_connect(paned, "notify::position", G_CALLBACK(_paned_position_changed), self);
    GtkWidget *lbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(6));
    gtk_widget_set_margin_top(lbox, DT_PIXEL_APPLY_DPI(6));
    gtk_widget_set_margin_bottom(lbox, DT_PIXEL_APPLY_DPI(6));
    gtk_widget_set_margin_start(lbox, DT_PIXEL_APPLY_DPI(10));
    gtk_widget_set_margin_end(lbox, DT_PIXEL_APPLY_DPI(12));
    gtk_paned_pack1(GTK_PANED(paned), lbox, TRUE, FALSE);

    _set_folders_list(lbox, self);

    GtkGrid *opt_grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_column_spacing(opt_grid, DT_PIXEL_APPLY_DPI(5));
    d->recursive = dt_gui_preferences_bool(opt_grid, "ui_last/import_recursive", 0, 0, FALSE);
    g_signal_connect(G_OBJECT(d->recursive), "toggled", G_CALLBACK(_recursive_toggled), self);
    d->import_new = dt_gui_preferences_bool(opt_grid, "ui_last/import_select_new", 0, 1, FALSE);
    g_signal_connect(G_OBJECT(d->import_new), "toggled", G_CALLBACK(_import_new_toggled), self);
    GtkWidget *ignore_nonraws =
      dt_gui_preferences_bool(opt_grid, "ui_last/import_ignore_nonraws", 0, 2, FALSE);
    g_signal_connect(G_OBJECT(ignore_nonraws), "toggled", G_CALLBACK(_ignore_nonraws_toggled), self);
    gtk_box_pack_start(GTK_BOX(lbox), GTK_WIDGET(opt_grid), FALSE, FALSE, 4);

    _update_folders_list(self);
    _update_files_list(self);
    gtk_widget_show_all(d->from.dialog);
    gtk_widget_set_visible(d->from.dest_bar, d->import_case == DT_IMPORT_COPY);
  }
#ifdef HAVE_GPHOTO2
  else
  {
    GtkWidget *box = dt_gui_container_first_child(GTK_CONTAINER(d->from.dialog));
    box = dt_gui_container_first_child(GTK_CONTAINER(box));
    d->select_all = gtk_button_new_with_label(_("select all"));
    gtk_box_pack_start(GTK_BOX(box), d->select_all, FALSE, FALSE, 2);
    g_signal_connect(d->select_all, "clicked", G_CALLBACK(_do_select_all_clicked), self);
    d->select_none = gtk_button_new_with_label(_("select none"));
    gtk_box_pack_start(GTK_BOX(box), d->select_none, FALSE, FALSE, 2);
    g_signal_connect(d->select_none, "clicked", G_CALLBACK(_do_select_none_clicked), self);
    d->select_new = gtk_button_new_with_label(_("select new"));
    gtk_box_pack_start(GTK_BOX(box), d->select_new, FALSE, FALSE, 2);
    g_signal_connect(d->select_new, "clicked", G_CALLBACK(_do_select_new_clicked), self);
    d->from.img_nb = gtk_label_new("");
    gtk_widget_set_halign(d->from.img_nb, GTK_ALIGN_END);
    gtk_box_pack_start(GTK_BOX(box), GTK_WIDGET(d->from.img_nb), TRUE, TRUE, 0);

    GtkGrid *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_column_spacing(grid, DT_PIXEL_APPLY_DPI(5));
    d->import_new = dt_gui_preferences_bool(grid, "ui_last/import_select_new", 0, 0, TRUE);
    g_signal_connect(G_OBJECT(d->import_new), "toggled", G_CALLBACK(_import_new_toggled), self);
    GtkWidget *ignore_nonraws =
      dt_gui_preferences_bool(grid, "ui_last/import_ignore_nonraws", 2, 0, TRUE);
    g_signal_connect(G_OBJECT(ignore_nonraws), "toggled", G_CALLBACK(_ignore_nonraws_toggled), self);
    gtk_box_pack_start(GTK_BOX(rbox), GTK_WIDGET(grid), FALSE, FALSE, 8);
    _set_files_list(rbox, self);
    g_timeout_add_full(G_PRIORITY_LOW, 100, (GSourceFunc)_update_files_list, self, NULL);
    d->from.info = dt_ui_label_new
      (_("please wait while prefetching the list of images from camera..."));
    gtk_label_set_single_line_mode(GTK_LABEL(d->from.info), FALSE);
    gtk_box_pack_start(GTK_BOX(rbox), d->from.info, FALSE, FALSE, 0);
    _set_expander_content(rbox, self);
    gtk_widget_show_all(d->from.dialog);
    dt_gui_update_collapsible_section(&d->from.cs);
  }
#endif

  // make sure no buttons focused, so default button is marked
  gtk_window_set_focus(GTK_WINDOW(d->from.dialog), NULL);
}

static void _import_set_collection(const char *dirname)
{
  if(dirname)
  {
    dt_collection_properties_t property =
      dt_conf_get_int("plugins/lighttable/collect/item0");

    if(property != DT_COLLECTION_PROP_FOLDERS
       && property != DT_COLLECTION_PROP_FILMROLL)
    {
      // the current collection is not based on filmrolls or folders
      // fallback to DT_COLLECTION_PROP_FILMROLL. Otherwise we keep
      // the current property of the collection.
      property = DT_COLLECTION_PROP_FILMROLL;
    }
    dt_conf_set_int("plugins/lighttable/collect/num_rules", 1);
    dt_conf_set_int("plugins/lighttable/collect/item0", property);
    dt_conf_set_string("plugins/lighttable/collect/string0", dirname);
    dt_collection_update_query(darktable.collection,
                               DT_COLLECTION_CHANGE_NEW_QUERY, DT_COLLECTION_PROP_UNDEF,
                               NULL);
  }
}

static void _do_select_all(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  if(d->from.grid_items)
  {
    for(guint i = 0; i < d->from.grid_items->len; i++)
      ((dt_import_grid_item_t *)g_ptr_array_index(d->from.grid_items, i))->checked = TRUE;
    const guint nb = d->from.grid_items->len;
    _update_images_number(self, nb);
    if(!d->is_importing && d->from.dialog)
      gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, nb > 0);
    if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
    return;
  }

  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.treeview);
  gtk_tree_selection_select_all(selection);
}

static void _do_select_none(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  if(d->from.grid_items)
  {
    for(guint i = 0; i < d->from.grid_items->len; i++)
      ((dt_import_grid_item_t *)g_ptr_array_index(d->from.grid_items, i))->checked = FALSE;
    _update_images_number(self, 0);
    if(!d->is_importing && d->from.dialog)
      gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, FALSE);
    if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
    return;
  }

  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.treeview);
  gtk_tree_selection_unselect_all(selection);
}

static uint32_t _do_select_new(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  if(d->from.grid_items)
  {
    uint32_t count = 0;
    for(guint i = 0; i < d->from.grid_items->len; i++)
    {
      dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
      it->checked = !_item_exists_in_mode(it, d->import_case);
      if(it->checked) count++;
    }
    _update_images_number(self, count);
    if(!d->is_importing && d->from.dialog)
      gtk_dialog_set_response_sensitive(GTK_DIALOG(d->from.dialog), GTK_RESPONSE_ACCEPT, count > 0);
    if(d->from.grid_area) gtk_widget_queue_draw(d->from.grid_area);
    return count;
  }

  GtkTreeIter iter;
  GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(d->from.treeview));
  GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.treeview);
  uint32_t count = 0;

  gtk_tree_selection_unselect_all(selection);

  if(gtk_tree_model_get_iter_first(model, &iter))
  {
    do
    {
      gchar *sel = NULL;
      gtk_tree_model_get(model, &iter, DT_IMPORT_UI_EXISTS, &sel, -1);
      if(sel && !strcmp(sel, " "))
      {
        gtk_tree_selection_select_iter(selection, &iter);
        count++;
      }
    }
    while(gtk_tree_model_iter_next(model, &iter));
  }

  return count;
}

static void _import_from_dialog_run(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;

  while(gtk_dialog_run(GTK_DIALOG(d->from.dialog)) == GTK_RESPONSE_ACCEPT)
  {
    // reset filter so that view isn't empty
    dt_view_filtering_reset(darktable.view_manager, TRUE);
    GList *imgs = NULL;
    char *folder = (d->import_case == DT_IMPORT_CAMERA)
      ? g_strdup("")
      : dt_conf_get_path("ui_last/import_last_directory");

    if(d->from.grid_items)
    {
      for(guint i = 0; i < d->from.grid_items->len; i++)
      {
        const dt_import_grid_item_t *it = g_ptr_array_index(d->from.grid_items, i);
        if(it->checked) imgs = g_list_prepend(imgs, g_strdup(it->fullname));
      }
    }
    else
    {
      GtkTreeModel *model = GTK_TREE_MODEL(d->from.store);
      GtkTreeSelection *selection = gtk_tree_view_get_selection(d->from.treeview);
      GList *paths = gtk_tree_selection_get_selected_rows(selection, &model);
      for(GList *path = paths; path; path = g_list_next(path))
      {
        GtkTreeIter iter;
        gtk_tree_model_get_iter(model, &iter, (GtkTreePath *)path->data);
        char *fullname;
        gtk_tree_model_get(model, &iter, DT_IMPORT_FILENAME, &fullname, -1);
        imgs = g_list_prepend(imgs, fullname);
      }
      g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    }

    if(imgs)
    {
      const gboolean unique = !imgs->next;
      imgs = g_list_reverse(imgs);
      char datetime_override[DT_DATETIME_LENGTH] = {0};
      if(d->import_case == DT_IMPORT_CAMERA && d->from.datetime)
      {
        const char *entry = gtk_entry_get_text(GTK_ENTRY(d->from.datetime));
        if(entry[0]
           && !dt_datetime_entry_to_exif(datetime_override,
                                         sizeof(datetime_override), entry))
        {
          dt_control_log(_("invalid override date/time format"));
          g_list_free_full(imgs, g_free);
          g_free(folder);
          break;
        }
        dt_gui_preferences_string_reset(d->from.datetime);
      }

      /* Collect parent directories BEFORE handing ownership of `imgs` to
         dt_control_import() / dt_camera_import_job_create(), because
         dt_control_import() sorts/mutates `imgs` and for single-image
         in-place imports frees `imgs` synchronously before returning. */
      GPtrArray *dirs = NULL;
      if(d->import_case == DT_IMPORT_INPLACE)
      {
        dirs = g_ptr_array_new_with_free_func(g_free);
        for(GList *l = imgs; l; l = g_list_next(l))
        {
          char *dir = dt_util_path_get_dirname((const char *)l->data);
          _import_add_selected_folder(dirs, dir);
          g_free(dir);
        }
      }

#ifdef HAVE_GPHOTO2
      if(d->import_case == DT_IMPORT_CAMERA)
      {
        dt_control_add_job(DT_JOB_QUEUE_USER_BG,
                           dt_camera_import_job_create(imgs, d->camera, datetime_override));
      }
      else
#endif
        dt_control_import(imgs, datetime_override, d->import_case == DT_IMPORT_INPLACE);
      imgs = NULL;

      if(d->import_case == DT_IMPORT_INPLACE)
      {
        const gboolean recursive = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->recursive));
        if(dirs && dirs->len > 0)
        {
          GString *coll = g_string_new(NULL);
          for(guint i = 0; i < dirs->len; i++)
          {
            if(i > 0) g_string_append(coll, "||");
            g_string_append(coll, (const char *)g_ptr_array_index(dirs, i));
            if(recursive && dirs->len == 1)
              g_string_append(coll, "%%");
          }
          _import_set_collection(coll->str);
          g_string_free(coll, TRUE);
        }
        else
        {
          if(recursive)
            dt_util_str_cat(&folder, "%%");
          _import_set_collection(folder);
        }
        if(dirs) g_ptr_array_free(dirs, TRUE);
        const dt_imgid_t imgid = dt_conf_get_int("ui_last/import_last_image");
        if(unique && dt_is_valid_imgid(imgid))
        {
          dt_control_set_mouse_over_id(imgid);
          if(dt_conf_get_bool("import/open_single_in_darkroom"))
            dt_ctl_switch_mode_to("darkroom");
        }
      }
      else if(dirs)
      {
        g_ptr_array_free(dirs, TRUE);
      }
    }
    g_free(folder);
    break;
  }

  _import_cancel(self);
}

static void _import_from_dialog_free(dt_lib_module_t* self)
{
  dt_lib_import_t *d = self->data;
  d->from.event = 0;
  g_atomic_int_inc(&d->from.thumb_gen);
  if(d->from.idle_feed_id)
  {
    g_source_remove(d->from.idle_feed_id);
    d->from.idle_feed_id = 0;
  }
  if(d->from.thumb_pool)
  {
    g_thread_pool_free(d->from.thumb_pool, FALSE, TRUE);
    d->from.thumb_pool = NULL;
  }
  if(d->from.grid_items)
  {
    g_ptr_array_free(d->from.grid_items, TRUE);
    d->from.grid_items = NULL;
  }
  if(d->from.selected_folders)
  {
    g_ptr_array_free(d->from.selected_folders, TRUE);
    d->from.selected_folders = NULL;
  }
  if(d->from.seen_files)
  {
    g_hash_table_destroy(d->from.seen_files);
    d->from.seen_files = NULL;
  }
  if(d->from.seen_dirs)
  {
    g_hash_table_destroy(d->from.seen_dirs);
    d->from.seen_dirs = NULL;
  }
  if(d->from.prev_grid_cache)
  {
    g_hash_table_destroy(d->from.prev_grid_cache);
    d->from.prev_grid_cache = NULL;
  }
  if(d->from.folder_anchor_path)
  {
    gtk_tree_path_free(d->from.folder_anchor_path);
    d->from.folder_anchor_path = NULL;
  }
  g_clear_pointer(&d->from.first_item_dir, g_free);
  g_clear_object(&d->cancel_iter);
  g_list_free_full(d->to_be_visited, g_free);
  d->to_be_visited = NULL;
  d->from.folder_sel_lbl = NULL;
  d->from.grid_area = NULL;
  d->from.grid_scroll = NULL;
  d->from.mode_add_btn = NULL;
  d->from.mode_copy_btn = NULL;
  d->from.mode_desc_lbl = NULL;
  d->from.dest_bar = NULL;
  d->from.dest_entry = NULL;
  d->from.thumb_scale = NULL;
  d->from.img_nb = NULL;
  d->from.thumbs = NULL;
  d->from.treeview = NULL;

  if(d->from.eye)
  {
    g_object_unref(d->from.eye);
    d->from.eye = NULL;
  }
  if(d->from.folder_surface)
  {
    cairo_surface_destroy(d->from.folder_surface);
    d->from.folder_surface = NULL;
  }
  if(d->from.store)
  {
    g_object_unref(d->from.store);
    d->from.store = NULL;
  }
  if(d->from.folderview)
  {
    GtkTreeModel *model = gtk_tree_view_get_model(d->from.folderview);
    if(model) g_object_unref(GTK_TREE_STORE(model));
    d->from.folderview = NULL;
  }
  // Destroy and quit
  gtk_widget_destroy(d->from.dialog);
  d->from.dialog = NULL;
}

static void _lib_import_from_callback(GtkWidget *widget, dt_lib_module_t* self)
{
  (void)widget;
  dt_lib_import_t *d = self->data;
  d->import_case = dt_conf_get_bool("ui_last/import_mode_copy")
    ? DT_IMPORT_COPY : DT_IMPORT_INPLACE;

#ifdef HAVE_GPHOTO2
  // on some systems, GPhoto2 is somewhat prone to crashing while
  // scanning for new devices; this manifests as a crash during long
  // import sessions.  So disable the scan while we're importing, even
  // though we aren't using GPhoto2 to do the importing
  struct dt_camctl_t *camctl = (dt_camctl_t *)darktable.camctl;
  camctl->import_ui = TRUE;
#endif
  _import_from_dialog_new(self);
  _import_from_dialog_run(self);
  _import_from_dialog_free(self);
#ifdef HAVE_GPHOTO2
  // OK to resume periodic scans for new GPhoto2 devices
  camctl->import_ui = FALSE;
#endif
}

#ifdef HAVE_GPHOTO2
static void _camera_detected(gpointer instance, gpointer self)
{
  /* update gui with detected devices */
  dt_lib_gui_queue_update(self);
}
#endif
#ifdef USE_LUA
static int lua_register_widget(lua_State *L)
{
  dt_lib_module_t *self = lua_touserdata(L, lua_upvalueindex(1));
  dt_lib_import_t *d = self->data;
  lua_widget widget;
  luaA_to(L,lua_widget,&widget,1);
  dt_lua_widget_bind(L,widget);
  gtk_box_pack_start(GTK_BOX(d->extra_lua_widgets),widget->widget, TRUE, TRUE, 0);
  return 0;
}

void init(dt_lib_module_t *self)
{
  lua_State *L = darktable.lua_state.state;
  int my_type = dt_lua_module_entry_get_type(L, "lib", self->plugin_name);
  lua_pushlightuserdata(L,self);
  lua_pushcclosure(L, lua_register_widget,1);
  dt_lua_gtk_wrap(L);
  lua_pushcclosure(L, dt_lua_type_member_common, 1);
  dt_lua_type_register_const_type(L, my_type, "register_widget");
}
#endif

void gui_init(dt_lib_module_t *self)
{
  /* initialize ui widgets */
  dt_lib_import_t *d = g_malloc0(sizeof(dt_lib_import_t));
  self->data = (void *)d;

  // Single Lightroom-style import button
  GtkWidget *import_btn = dt_action_button_new(
      self, N_("import..."),
      _lib_import_from_callback, self,
      _("open import window to add photos in place or copy them into a folder"),
      GDK_KEY_i, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
  d->import_inplace = GTK_BUTTON(import_btn);
  gtk_widget_set_size_request(import_btn, -1, DT_PIXEL_APPLY_DPI(30));
  gtk_widget_set_can_focus(import_btn, TRUE);
  gtk_widget_set_receives_default(import_btn, TRUE);

  self->widget = dt_gui_vbox(import_btn);
  
#ifdef HAVE_GPHOTO2
  /* add devices container for cameras */
  d->devices = GTK_BOX(dt_gui_vbox());
  dt_gui_box_add(self->widget, d->devices);

  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_CAMERA_DETECTED, _camera_detected);
  dt_action_define(DT_ACTION(self), NULL, _import_text[DT_IMPORT_CAMERA], NULL, &dt_action_def_button);
  dt_action_define(DT_ACTION(self), NULL, _import_text[DT_IMPORT_TETHER], NULL, &dt_action_def_button);
  dt_action_define(DT_ACTION(self), NULL, N_("mount camera"), NULL, &dt_action_def_button);
  dt_action_define(DT_ACTION(self), NULL, N_("unmount camera"), NULL, &dt_action_def_button);
#endif

  // Keep parameter widgets off-screen for preset/Lua compatibility
  d->hidden_params_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  g_object_ref_sink(d->hidden_params_box);

  _expander_create(&d->cs, GTK_BOX(d->hidden_params_box),
                   _("parameters"), "ui_last/expander_import", self);

  GtkGrid *grid = GTK_GRID(gtk_grid_new());
  gtk_grid_set_column_spacing(grid, DT_PIXEL_APPLY_DPI(5));
  guint line = 0;
  d->ignore_exif = dt_gui_preferences_bool(grid, "ui_last/ignore_exif_rating", 0,
                                           line++, FALSE);
  d->rating = dt_gui_preferences_int(grid, "ui_last/import_initial_rating", 0, line++);
  d->apply_metadata = dt_gui_preferences_bool(grid, "ui_last/import_apply_metadata", 0,
                                              line++, FALSE);
  d->metadata.apply_metadata = d->apply_metadata;
  dt_gui_box_add(d->cs.container, grid);
  d->metadata.box = GTK_WIDGET(d->cs.container);
  dt_import_metadata_init(&d->metadata);

#ifdef USE_LUA
  /* initialize the lua area and make sure it survives its parent's destruction*/
  d->extra_lua_widgets = gtk_box_new(GTK_ORIENTATION_VERTICAL,5);
  g_object_ref_sink(d->extra_lua_widgets);
  dt_gui_box_add(d->cs.container, d->extra_lua_widgets);
  gtk_container_foreach(GTK_CONTAINER(d->extra_lua_widgets), reset_child, NULL);
#endif

  gtk_widget_show_all(self->widget);
  gtk_widget_set_no_show_all(self->widget, TRUE);
}

void gui_cleanup(dt_lib_module_t *self)
{
  dt_lib_import_t *d = self->data;
#ifdef USE_LUA
  detach_lua_widgets(d->extra_lua_widgets);
#endif
  dt_import_metadata_cleanup(&d->metadata);
  if(d->hidden_params_box)
  {
    gtk_widget_destroy(d->hidden_params_box);
    g_object_unref(d->hidden_params_box);
    d->hidden_params_box = NULL;
  }
  /* cleanup mem */
  g_free(self->data);
  self->data = NULL;
}

const struct
{
  char *key;
  char *name;
  int type;
} _pref[] = {
  {"ui_last/import_ignore_nonraws",     "ignore_nonraws",     DT_BOOL},
  {"ui_last/import_apply_metadata",     "apply_metadata",     DT_BOOL},
  {"ui_last/import_recursive",          "recursive",          DT_BOOL},
  {"ui_last/ignore_exif_rating",        "ignore_exif_rating", DT_BOOL},
  {"session/use_filename",              "use_filename",       DT_BOOL},
  {"session/base_directory_pattern",    "base_pattern",       DT_STRING},
  {"session/sub_directory_pattern",     "sub_pattern",        DT_STRING},
  {"session/filename_pattern",          "filename_pattern",   DT_STRING},
  {"ui_last/import_initial_rating",     "rating",             DT_INT}
};
static const guint pref_n = G_N_ELEMENTS(_pref);

static int _get_key_index(const char *name)
{
  if(!name || !name[0]) return -1;
  for(int i = 0; i < pref_n; i++)
    if(!g_strcmp0(name, _pref[i].name))
      return i;
  return -1;
}

static void _set_default_preferences(dt_lib_module_t *self)
{
  for(int i = 0; i < pref_n; i++)
  {
    switch(_pref[i].type)
    {
      case DT_BOOL:
      {
        const gboolean default_bool = dt_confgen_get_bool(_pref[i].key, DT_DEFAULT);
        dt_conf_set_bool(_pref[i].key, default_bool);
        break;
      }
      case DT_INT:
      {
        const int default_int = dt_confgen_get_int(_pref[i].key, DT_DEFAULT);
        dt_conf_set_int(_pref[i].key, default_int);
        break;
      }
      case DT_STRING:
      {
        const char *default_char = dt_confgen_get(_pref[i].key, DT_DEFAULT);
        dt_conf_set_string(_pref[i].key, default_char);
        break;
      }
    }
  }
  // metadata
  dt_pthread_mutex_lock(&darktable.metadata_threadsafe);
  for(GList *iter = dt_metadata_get_list(); iter; iter = iter->next)
  {
    dt_metadata_t *metadata = iter->data;
    if(!metadata->internal)
    {
      const char *metadata_name = dt_metadata_get_tag_subkey(metadata->tagname);
      char *setting = g_strdup_printf("plugins/lighttable/metadata/%s_flag", metadata_name);
      const uint32_t flag = (dt_conf_get_int(setting) | DT_METADATA_FLAG_IMPORTED);
      dt_conf_set_int(setting, flag);
      g_free(setting);
      setting = g_strdup_printf("ui_last/import_last_%s", metadata_name);
      dt_conf_set_string(setting, "");
      g_free(setting);
    }
  }
  dt_pthread_mutex_unlock(&darktable.metadata_threadsafe);

  // tags
  {
    dt_conf_set_bool("ui_last/import_last_tags_imported", TRUE);
    dt_conf_set_string("ui_last/import_last_tags", "");
  }
}

static char *_get_current_configuration(dt_lib_module_t *self)
{
  char *pref = NULL;
  for(int i = 0; i < pref_n; i++)
  {
    if(_pref[i].type == DT_BOOL)
    {
      dt_util_str_cat(&pref, "%s=%d,", _pref[i].name,
                             dt_conf_get_bool(_pref[i].key) ? 1 : 0);
    }
    else if(_pref[i].type == DT_INT)
    {
      dt_util_str_cat(&pref, "%s=%d,", _pref[i].name,
                             dt_conf_get_int(_pref[i].key));
    }
    else if(_pref[i].type == DT_STRING)
    {
      const char *s = dt_conf_get_string_const(_pref[i].key);
      dt_util_str_cat(&pref, "%s=%s,", _pref[i].name, s);
    }
  }

  dt_pthread_mutex_lock(&darktable.metadata_threadsafe);
  for(GList *iter = dt_metadata_get_list(); iter; iter = iter->next)
  {
    dt_metadata_t *metadata = iter->data;

    if(!metadata->internal)
    {
      const char *metadata_name = dt_metadata_get_tag_subkey(metadata->tagname);
      gchar *setting = g_strdup_printf("plugins/lighttable/metadata/%s_flag",
                                       metadata_name);
      const gboolean imported = dt_conf_get_int(setting) & DT_METADATA_FLAG_IMPORTED;
      g_free(setting);

      setting = g_strdup_printf("ui_last/import_last_%s", metadata_name);
      const char *metadata_value = dt_conf_get_string_const(setting);
      dt_util_str_cat(&pref, "%s=%d%s,", metadata_name,
                             imported ? 1 : 0, metadata_value);
      g_free(setting);
    }
  }
  dt_pthread_mutex_unlock(&darktable.metadata_threadsafe);

  // must be the last (comma separated list)
  const gboolean imported = dt_conf_get_bool("ui_last/import_last_tags_imported");
  const char *tags_value = dt_conf_get_string_const("ui_last/import_last_tags");
  dt_util_str_cat(&pref, "%s=%d%s,", "tags", imported ? 1 : 0, tags_value);
  if(pref && *pref)
    pref[strlen(pref) - 1] = '\0';

  return pref;
}

static void _apply_preferences(const char *pref,
                               dt_lib_module_t *self)
{
  if(!pref || !pref[0]) return;
  _set_default_preferences(self);

  // set the presets
  // TODO: splitting on "," fails if the user has entered a metadata value with a comma!
  GList *prefs = dt_util_str_to_glist(",", pref);
  for(GList *iter = prefs; iter; iter = g_list_next(iter))
  {
    char *value = g_strstr_len(iter->data, -1, "=");
    if(!value) continue;
    value[0] = '\0';
    value++;
    char *metadata_name = (char *)iter->data;
    const int i = _get_key_index(metadata_name);
    if(i != -1)
    {
      // standard preferences
      if(_pref[i].type == DT_BOOL)
      {
        dt_conf_set_bool(_pref[i].key, (value[0] == '1') ? TRUE : FALSE);
      }
      else if(_pref[i].type == DT_INT)
      {
        dt_conf_set_int(_pref[i].key, (int)atol(value));
      }
      else if(_pref[i].type == DT_STRING)
      {
        dt_conf_set_string(_pref[i].key, value);
      }
    }
    else if(g_strcmp0(metadata_name, "tags"))
    {
      // metadata
      gchar *setting = g_strdup_printf("plugins/lighttable/metadata/%s_flag",
                                       metadata_name);
      const uint32_t flag = (dt_conf_get_int(setting) & ~DT_METADATA_FLAG_IMPORTED) |
                            ((value[0] == '1') ? DT_METADATA_FLAG_IMPORTED : 0);
      dt_conf_set_int(setting, flag);
      g_free(setting);
      value++;
      setting = g_strdup_printf("ui_last/import_last_%s", metadata_name);
      dt_conf_set_string(setting, value);
      g_free(setting);
    }
    else
    {
      // tags
      if(value[0] == '0' || value[0] == '1')
      {
        dt_conf_set_bool("ui_last/import_last_tags_imported", (value[0] == '1'));
        value++;
      }
      else
        dt_conf_set_bool("ui_last/import_last_tags_imported", TRUE);
      // get all the tags back - ugly but allow to keep readable presets
      char *tags = g_strdup(value);
      for(GList *iter2 = g_list_next(iter); iter2; iter2 = g_list_next(iter2))
      {
        if(strlen((char *)iter2->data))
          dt_util_str_cat(&tags, ",%s", (char *)iter2->data);
      }
      dt_conf_set_string("ui_last/import_last_tags", tags);
      g_free(tags);
      break;  // must be the last setting
    }
  }
  g_list_free_full(prefs, g_free);

  dt_lib_import_t *d = self->data;
  dt_gui_preferences_bool_update(d->ignore_exif);
  dt_gui_preferences_int_update(d->rating);
  dt_gui_preferences_bool_update(d->apply_metadata);
  dt_import_metadata_update(&d->metadata);
}

void init_presets(dt_lib_module_t *self)
{
}

void *get_params(dt_lib_module_t *self,
                 int *size)
{
  *size = 0;
  char *params = _get_current_configuration(self);
  if(params)
    *size =strlen(params) + 1;
  return params;
}

int set_params(dt_lib_module_t *self,
               const void *params,
               int size)
{
  if(!params) return 1;
  _apply_preferences(params, self);
  return 0;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
