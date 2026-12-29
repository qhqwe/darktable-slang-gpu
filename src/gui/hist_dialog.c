/*
    This file is part of darktable,
    Copyright (C) 2012-2026 darktable developers.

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
#include "common/history.h"
#include "common/introspection.h"
#include "common/styles.h"
#include "control/control.h"
#include "develop/imageop.h"
#include "gui/draw.h"
#include "gui/gtk.h"
#include "gui/hist_dialog.h"
#include "gui/styles.h"

#ifdef GDK_WINDOWING_QUARTZ
#include "osx/osx.h"
#endif

typedef enum _hist_tree_columns_t
{
  DT_HIST_COL_ENABLED = 0,
  DT_HIST_COL_INC_INCONSISTENT,
  DT_HIST_COL_AUTOINIT,
  DT_HIST_COL_RST_INCONSISTENT,
  DT_HIST_COL_CAN_RESET,
  DT_HIST_COL_ISACTIVE,
  DT_HIST_COL_NAME,
  DT_HIST_COL_MASK,
  DT_HIST_COL_NUM,
  DT_HIST_COL_MULTI_PRIO,
  DT_HIST_COL_OP,
  DT_HIST_COL_KEY,
  DT_HIST_COL_SPECIAL,
  DT_HIST_COL_IS_MASK,
  DT_HIST_COL_IS_FULL_PARAM,
  DT_HIST_COL_SPANS,
  DT_HIST_NUM_COLS
} _hist_tree_columns_t;

typedef struct _subitem_def_t
{
  const char *subkey;
  const char *label;
  const char *const *fields;
} _subitem_def_t;

/* Curated sub-item definitions for key film & editing modules */

static const char *const _nega_stock[]     = { "film_stock", "engine", NULL };
static const char *const _nega_dmin[]      = { "Dmin", NULL };
static const char *const _nega_dmax[]      = { "D_max", NULL };
static const char *const _nega_offset[]    = { "offset", NULL };
static const char *const _nega_wb_low[]    = { "wb_low", NULL };
static const char *const _nega_wb_high[]   = { "wb_high", NULL };
static const char *const _nega_gamma[]     = { "gamma", "soft_clip", NULL };
static const char *const _nega_black[]     = { "black", NULL };
static const char *const _nega_exposure[]  = { "exposure", NULL };
static const char *const _nega_hidesat[]   = { "highlight_desat", NULL };
static const char *const _nega_crosstalk[] = { "scanner_profile", "crosstalk", NULL };

static const _subitem_def_t _negadoctor_defs[] = {
  { "stock",     N_("film stock & inversion engine"),           _nega_stock },
  { "dmin",      N_("film base color (Dmin)"),                  _nega_dmin },
  { "dmax",      N_("dynamic range (Dmax)"),                    _nega_dmax },
  { "offset",    N_("scan exposure bias"),                      _nega_offset },
  { "wb_low",    N_("shadows color cast"),                      _nega_wb_low },
  { "wb_high",   N_("highlights white balance"),                _nega_wb_high },
  { "gamma",     N_("contrast / paper grade"),                  _nega_gamma },
  { "black",     N_("black level / paper black"),               _nega_black },
  { "exposure",  N_("exposure adjustment"),                     _nega_exposure },
  { "hidesat",   N_("highlight clean white (anti-cyan-green)"), _nega_hidesat },
  { "crosstalk", N_("scanner light de-crosstalk"),              _nega_crosstalk },
  { NULL, NULL, NULL }
};

static const char *const _dust_spots[]   = { "num_spots", "spot", NULL };
static const char *const _dust_mode[]    = { "mode", NULL };
static const char *const _dust_feather[] = { "feather", NULL };
static const char *const _dust_opacity[] = { "opacity", NULL };

static const _subitem_def_t _dustspot_defs[] = {
  { "spots",   N_("healed dust & scratch spots"), _dust_spots },
  { "mode",    N_("healing mode (heal / clone)"), _dust_mode },
  { "feather", N_("edge feathering"),             _dust_feather },
  { "opacity", N_("opacity"),                     _dust_opacity },
  { NULL, NULL, NULL }
};

static const char *const _ir_detect[]    = { "sensitivity", "mask_expand", "max_radius", NULL };
static const char *const _ir_newton[]    = { "newton_suppression", NULL };
static const char *const _ir_shift[]     = { "shift_x", "shift_y", NULL };
static const char *const _ir_crosstalk[] = { "auto_crosstalk", "crosstalk", NULL };
static const char *const _ir_grain[]     = { "grain_restore", "shadow_protect", NULL };

static const _subitem_def_t _irdust_defs[] = {
  { "detect",    N_("dust detection sensitivity & size"),      _ir_detect },
  { "newton",    N_("anti-Newton's rings"),                    _ir_newton },
  { "shift",     N_("IR layer alignment (X / Y)"),             _ir_shift },
  { "crosstalk", N_("red-leakage crosstalk compensation"),     _ir_crosstalk },
  { "grain",     N_("grain restoration & shadow protection"),  _ir_grain },
  { NULL, NULL, NULL }
};

static const char *const _exp_exp[]      = { "exposure", "compensate_exposure_bias", "compensate_hilite_pres", NULL };
static const char *const _exp_black[]    = { "black", NULL };
static const char *const _exp_deflick[]  = { "mode", "deflicker_percentile", "deflicker_target_level", NULL };

static const _subitem_def_t _exposure_defs[] = {
  { "exposure", N_("exposure"),                   _exp_exp },
  { "black",    N_("black level correction"),     _exp_black },
  { "deflick",  N_("exposure mode & deflicker"),  _exp_deflick },
  { NULL, NULL, NULL }
};

static const char *const _cb_global_c[] = { "contrast", "grey_fulcrum", "vibrance", "chroma_global", "saturation_global", "brilliance_global", "hue_angle", "saturation_formula", NULL };
static const char *const _cb_global[]   = { "global_Y", "global_C", "global_H", NULL };
static const char *const _cb_shadows[]  = { "shadows_Y", "shadows_C", "shadows_H", "shadows_weight", NULL };
static const char *const _cb_midtones[] = { "midtones_Y", "midtones_C", "midtones_H", "mask_grey_fulcrum", NULL };
static const char *const _cb_highs[]    = { "highlights_Y", "highlights_C", "highlights_H", "highlights_weight", "white_fulcrum", NULL };
static const char *const _cb_zone[]     = { "chroma_shadows", "chroma_midtones", "chroma_highlights", "saturation_shadows", "saturation_midtones", "saturation_highlights", "brilliance_shadows", "brilliance_midtones", "brilliance_highlights", NULL };

static const _subitem_def_t _colorbalancergb_defs[] = {
  { "global_c", N_("global contrast, vibrance & saturation"),   _cb_global_c },
  { "global",   N_("4-ways grading: global offset"),            _cb_global },
  { "shadows",  N_("4-ways grading: shadows"),                  _cb_shadows },
  { "midtones", N_("4-ways grading: mid-tones"),                _cb_midtones },
  { "highs",    N_("4-ways grading: highlights"),               _cb_highs },
  { "zone",     N_("per-zone chroma, saturation & brilliance"), _cb_zone },
  { NULL, NULL, NULL }
};

static const char *const _tc_curve[] = { "tonecurve", "tonecurve_nodes", "tonecurve_type", "tonecurve_preset", NULL };
static const char *const _tc_space[] = { "tonecurve_autoscale_ab", "tonecurve_unbound_ab", "preserve_colors", NULL };

static const _subitem_def_t _tonecurve_defs[] = {
  { "curve", N_("tone curve nodes & shape"),        _tc_curve },
  { "space", N_("color space & preserve colors"),   _tc_space },
  { NULL, NULL, NULL }
};

static const char *const _ci_in[]    = { "type", "filename", "intent", NULL };
static const char *const _ci_work[]  = { "type_work", "filename_work", NULL };
static const char *const _ci_gamut[] = { "normalize", "blue_mapping", NULL };

static const _subitem_def_t _colorin_defs[] = {
  { "input",  N_("input color profile"),          _ci_in },
  { "work",   N_("working color profile"),        _ci_work },
  { "gamut",  N_("gamut clipping & blue mapping"), _ci_gamut },
  { NULL, NULL, NULL }
};

static const char *const _cm_adapt[] = { "adaptation", "illuminant", "illum_fluo", "illum_led", "x", "y", "temperature", "gamut", "clip", "version", "checker_box_set", "checker_box", NULL };
static const char *const _cm_rgb[]   = { "red", "green", "blue", "normalize_R", "normalize_G", "normalize_B", NULL };
static const char *const _cm_sat[]   = { "saturation", "lightness", "normalize_sat", "normalize_light", NULL };
static const char *const _cm_grey[]  = { "grey", "normalize_grey", NULL };

static const _subitem_def_t _channelmixerrgb_defs[] = {
  { "adapt", N_("chromatic adaptation & illuminant"), _cm_adapt },
  { "rgb",   N_("R / G / B channel mixer"),           _cm_rgb },
  { "sat",   N_("colorfulness & brightness mixer"),   _cm_sat },
  { "grey",  N_("monochrome gray mixer"),             _cm_grey },
  { NULL, NULL, NULL }
};

static const char *const _temp_gains[] = { "red", "green", "blue", "various", "preset", NULL };
static const char *const _temp_cal[]   = { "late_correction", NULL };

static const _subitem_def_t _temperature_defs[] = {
  { "gains", N_("white balance channel gains"),     _temp_gains },
  { "cal",   N_("color calibration hand-off"),      _temp_cal },
  { NULL, NULL, NULL }
};

static const char *const _sharp_rad[] = { "radius", NULL };
static const char *const _sharp_amt[] = { "amount", NULL };
static const char *const _sharp_thr[] = { "threshold", NULL };

static const _subitem_def_t _sharpen_defs[] = {
  { "radius",    N_("radius"),    _sharp_rad },
  { "amount",    N_("amount"),    _sharp_amt },
  { "threshold", N_("threshold"), _sharp_thr },
  { NULL, NULL, NULL }
};

static const char *const _filmic_scene[]   = { "grey_point_source", "white_point_source", "black_point_source", "security_factor", "auto_hardness", NULL };
static const char *const _filmic_curve[]   = { "contrast", "latitude", "balance", "shadows", "highlights", "preserve_color", "saturation", "output_power", "version", "spline_version", NULL };
static const char *const _filmic_recon[]   = { "enable_highlight_reconstruction", "reconstruct_threshold", "reconstruct_feather", "reconstruct_bloom_vs_details", "reconstruct_grey_vs_color", "reconstruct_structure_vs_texture", "high_quality_reconstruction", "noise_level", "noise_distribution", NULL };
static const char *const _filmic_display[] = { "grey_point_target", "black_point_target", "white_point_target", "custom_grey", "compensate_icc_black", NULL };

static const _subitem_def_t _filmicrgb_defs[] = {
  { "scene",   N_("scene white & black relative exposure"), _filmic_scene },
  { "curve",   N_("contrast, latitude & toe/shoulder"),     _filmic_curve },
  { "recon",   N_("highlight reconstruction"),              _filmic_recon },
  { "display", N_("display target black & white luminance"), _filmic_display },
  { NULL, NULL, NULL }
};

/* Geometry sub-items under unified "crop, rotate & split" */
static const char *const _crop_rect[]       = { "cx", "cy", "cw", "ch", NULL };
static const char *const _crop_ratio[]      = { "ratio_n", "ratio_d", NULL };
static const char *const _flip_orient[]     = { "orientation", NULL };
static const char *const _ashift_rot[]      = { "rotation", NULL };
static const char *const _ashift_v[]        = { "lensshift_v", NULL };
static const char *const _ashift_h[]        = { "lensshift_h", NULL };
static const char *const _ashift_shear[]    = { "shear", "aspect", NULL };
static const char *const _ashift_lenscrop[] = { "f_length", "crop_factor", "orthocorr", "mode", "cropmode", "cl", "cr", "ct", "cb", "last_drawn_lines", "lines_count", NULL };

static const _subitem_def_t *_find_curated_defs(const char *op)
{
  if(!op) return NULL;
  if(!g_strcmp0(op, "negadoctor"))      return _negadoctor_defs;
  if(!g_strcmp0(op, "dustspot"))        return _dustspot_defs;
  if(!g_strcmp0(op, "irdust"))          return _irdust_defs;
  if(!g_strcmp0(op, "exposure"))        return _exposure_defs;
  if(!g_strcmp0(op, "colorbalancergb")) return _colorbalancergb_defs;
  if(!g_strcmp0(op, "tonecurve"))       return _tonecurve_defs;
  if(!g_strcmp0(op, "colorin"))         return _colorin_defs;
  if(!g_strcmp0(op, "channelmixerrgb")) return _channelmixerrgb_defs;
  if(!g_strcmp0(op, "temperature"))     return _temperature_defs;
  if(!g_strcmp0(op, "sharpen"))         return _sharpen_defs;
  if(!g_strcmp0(op, "filmicrgb"))       return _filmicrgb_defs;
  return NULL;
}

static GArray *_build_spans_from_fields(const char *op, const char *const *fields)
{
  dt_iop_module_so_t *so = dt_iop_get_module_so(op);
  if(!so || !so->get_f || !fields) return NULL;

  GArray *arr = g_array_new(FALSE, TRUE, sizeof(dt_history_byte_span_t));
  for(int i = 0; fields[i]; i++)
  {
    dt_introspection_field_t *f = so->get_f(fields[i]);
    if(f && f->header.size > 0)
    {
      dt_history_byte_span_t sp = {
        .offset = (uint32_t)f->header.offset,
        .size = (uint32_t)f->header.size,
        .autoinit = FALSE
      };
      g_array_append_val(arr, sp);
    }
  }
  if(arr->len == 0)
  {
    g_array_unref(arr);
    return NULL;
  }
  return arr;
}

static gboolean _key_in_strv(char *const *strv, const char *key)
{
  if(!strv || !key) return FALSE;
  for(int i = 0; strv[i]; i++)
    if(!g_strcmp0(strv[i], key))
      return TRUE;
  return FALSE;
}

static void _check_restored_key(const dt_history_copy_item_t *hist_ctx,
                                const int num,
                                const char *op,
                                const int multi_priority,
                                const char *key,
                                const gboolean is_copy,
                                gboolean *out_enabled,
                                gboolean *out_reset)
{
  *out_enabled = FALSE;
  *out_reset = FALSE;
  if(is_copy) return;

  if(hist_ctx->selparts)
  {
    for(const GList *l = hist_ctx->selparts; l; l = g_list_next(l))
    {
      const dt_history_sel_part_t *part = (const dt_history_sel_part_t *)l->data;
      if(!part) continue;
      if(_key_in_strv(part->selected_keys, key))
      {
        *out_enabled = TRUE;
        *out_reset = _key_in_strv(part->reset_keys, key);
        return;
      }
      if(!g_strcmp0(part->op, op) && part->multi_priority == multi_priority && part->full_params)
      {
        *out_enabled = TRUE;
        *out_reset = part->full_autoinit;
        return;
      }
    }
    return;
  }

  /* Legacy fallback if only selops was populated */
  if(!hist_ctx->selops)
  {
    *out_enabled = TRUE;
    return;
  }
  if(num >= 0)
  {
    for(const GList *l = hist_ctx->selops; l; l = g_list_next(l))
    {
      const int v = GPOINTER_TO_INT(l->data);
      if(abs(v) == num)
      {
        *out_enabled = TRUE;
        *out_reset = (v < 0);
        return;
      }
    }
  }
}

static void _update_parent_tristate(GtkTreeStore *store, GtkTreeIter *parent)
{
  GtkTreeModel *model = GTK_TREE_MODEL(store);
  GtkTreeIter child;
  if(!gtk_tree_model_iter_children(model, &child, parent))
    return;

  int n_total = 0;
  int n_inc = 0;
  int n_resettable = 0;
  int n_rst = 0;

  do
  {
    gboolean inc = FALSE, rst = FALSE, can_rst = FALSE;
    gtk_tree_model_get(model, &child,
                       DT_HIST_COL_ENABLED, &inc,
                       DT_HIST_COL_AUTOINIT, &rst,
                       DT_HIST_COL_CAN_RESET, &can_rst,
                       -1);
    n_total++;
    if(inc) n_inc++;
    if(can_rst)
    {
      n_resettable++;
      if(rst) n_rst++;
    }
  } while(gtk_tree_model_iter_next(model, &child));

  const gboolean p_inc = (n_total > 0 && n_inc == n_total);
  const gboolean p_inc_inconsistent = (n_inc > 0 && n_inc < n_total);
  const gboolean p_rst = (n_resettable > 0 && n_rst == n_resettable);
  const gboolean p_rst_inconsistent = (n_rst > 0 && n_rst < n_resettable);

  gtk_tree_store_set(store, parent,
                     DT_HIST_COL_ENABLED, p_inc,
                     DT_HIST_COL_INC_INCONSISTENT, p_inc_inconsistent,
                     DT_HIST_COL_AUTOINIT, p_rst,
                     DT_HIST_COL_RST_INCONSISTENT, p_rst_inconsistent,
                     -1);
}

static void _append_child_row(GtkTreeStore *store,
                              GtkTreeIter *parent,
                              const dt_history_copy_item_t *hist_ctx,
                              const gboolean is_copy,
                              const int num,
                              const char *op,
                              const int multi_priority,
                              const char *subkey,
                              const char *label_markup,
                              const gboolean can_reset,
                              const dt_history_special_kind_t special,
                              const gboolean is_mask_child,
                              const gboolean is_full_param,
                              GArray *spans,
                              GdkPixbuf *mask_pb)
{
  char key[128];
  snprintf(key, sizeof(key), "%s#%d:%s", op ? op : "", multi_priority, subkey ? subkey : "");

  gboolean inc = FALSE, rst = FALSE;
  _check_restored_key(hist_ctx, num, op, multi_priority, key, is_copy, &inc, &rst);
  if(!can_reset) rst = FALSE;

  GtkTreeIter child;
  gtk_tree_store_append(store, &child, parent);
  gtk_tree_store_set(store, &child,
                     DT_HIST_COL_ENABLED, inc,
                     DT_HIST_COL_INC_INCONSISTENT, FALSE,
                     DT_HIST_COL_AUTOINIT, rst,
                     DT_HIST_COL_RST_INCONSISTENT, FALSE,
                     DT_HIST_COL_CAN_RESET, can_reset,
                     DT_HIST_COL_ISACTIVE, NULL,
                     DT_HIST_COL_NAME, label_markup,
                     DT_HIST_COL_MASK, mask_pb,
                     DT_HIST_COL_NUM, num,
                     DT_HIST_COL_MULTI_PRIO, multi_priority,
                     DT_HIST_COL_OP, op,
                     DT_HIST_COL_KEY, key,
                     DT_HIST_COL_SPECIAL, (gint)special,
                     DT_HIST_COL_IS_MASK, is_mask_child,
                     DT_HIST_COL_IS_FULL_PARAM, is_full_param,
                     DT_HIST_COL_SPANS, spans,
                     -1);
}

static void _populate_module_children(GtkTreeStore *store,
                                      GtkTreeIter *parent,
                                      const dt_history_copy_item_t *hist_ctx,
                                      const gboolean is_copy,
                                      const dt_history_item_t *hist_item,
                                      GdkPixbuf *mask_pb)
{
  const _subitem_def_t *defs = _find_curated_defs(hist_item->op);
  if(defs)
  {
    for(int i = 0; defs[i].subkey; i++)
    {
      GArray *spans = _build_spans_from_fields(hist_item->op, defs[i].fields);
      if(!spans) continue;
      char *lbl = g_markup_escape_text(g_dpgettext2(NULL, "hist_part", defs[i].label), -1);
      _append_child_row(store, parent, hist_ctx, is_copy,
                        (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                        defs[i].subkey, lbl, TRUE, DT_HIST_SPECIAL_NONE,
                        FALSE, FALSE, spans, NULL);
      g_free(lbl);
    }
  }
  else
  {
    /* Universal introspection fallback for all other modules */
    dt_iop_module_so_t *so = dt_iop_get_module_so(hist_item->op);
    dt_introspection_t *intro = (so && so->get_introspection) ? so->get_introspection() : NULL;
    dt_introspection_field_t *root = intro ? intro->field : NULL;

    if(root && root->header.type == DT_INTROSPECTION_TYPE_STRUCT && root->Struct.fields)
    {
      GArray *other_spans = g_array_new(FALSE, TRUE, sizeof(dt_history_byte_span_t));
      int n_described = 0;

      for(dt_introspection_field_t **fp = root->Struct.fields; *fp; fp++)
      {
        dt_introspection_field_t *f = *fp;
        if(f->header.size == 0) continue;

        const dt_introspection_type_t tp = f->header.type;
        const gboolean is_scalar =
          (tp == DT_INTROSPECTION_TYPE_FLOAT || tp == DT_INTROSPECTION_TYPE_DOUBLE
           || tp == DT_INTROSPECTION_TYPE_INT || tp == DT_INTROSPECTION_TYPE_UINT
           || tp == DT_INTROSPECTION_TYPE_SHORT || tp == DT_INTROSPECTION_TYPE_USHORT
           || tp == DT_INTROSPECTION_TYPE_INT8 || tp == DT_INTROSPECTION_TYPE_UINT8
           || tp == DT_INTROSPECTION_TYPE_CHAR || tp == DT_INTROSPECTION_TYPE_BOOL
           || tp == DT_INTROSPECTION_TYPE_ENUM);

        if(is_scalar && f->header.description && f->header.description[0])
        {
          n_described++;
        }
        else
        {
          dt_history_byte_span_t sp = {
            .offset = (uint32_t)f->header.offset,
            .size = (uint32_t)f->header.size,
            .autoinit = FALSE
          };
          g_array_append_val(other_spans, sp);
        }
      }

      if(n_described > 0)
      {
        for(dt_introspection_field_t **fp = root->Struct.fields; *fp; fp++)
        {
          dt_introspection_field_t *f = *fp;
          if(f->header.size == 0) continue;
          const dt_introspection_type_t tp = f->header.type;
          const gboolean is_scalar =
            (tp == DT_INTROSPECTION_TYPE_FLOAT || tp == DT_INTROSPECTION_TYPE_DOUBLE
             || tp == DT_INTROSPECTION_TYPE_INT || tp == DT_INTROSPECTION_TYPE_UINT
             || tp == DT_INTROSPECTION_TYPE_SHORT || tp == DT_INTROSPECTION_TYPE_USHORT
             || tp == DT_INTROSPECTION_TYPE_INT8 || tp == DT_INTROSPECTION_TYPE_UINT8
             || tp == DT_INTROSPECTION_TYPE_CHAR || tp == DT_INTROSPECTION_TYPE_BOOL
             || tp == DT_INTROSPECTION_TYPE_ENUM);

          if(is_scalar && f->header.description && f->header.description[0])
          {
            GArray *arr = g_array_new(FALSE, TRUE, sizeof(dt_history_byte_span_t));
            dt_history_byte_span_t sp = {
              .offset = (uint32_t)f->header.offset,
              .size = (uint32_t)f->header.size,
              .autoinit = FALSE
            };
            g_array_append_val(arr, sp);
            const char *tr = _(f->header.description);
            char *lbl = g_markup_escape_text(tr ? tr : f->header.field_name, -1);
            _append_child_row(store, parent, hist_ctx, is_copy,
                              (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                              f->header.field_name, lbl, TRUE, DT_HIST_SPECIAL_NONE,
                              FALSE, FALSE, arr, NULL);
            g_free(lbl);
          }
        }

        if(other_spans->len > 0)
        {
          char *lbl = g_markup_escape_text(C_("hist_part", "core parameters / curve data"), -1);
          _append_child_row(store, parent, hist_ctx, is_copy,
                            (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                            "_other", lbl, TRUE, DT_HIST_SPECIAL_NONE,
                            FALSE, FALSE, other_spans, NULL);
          g_free(lbl);
        }
        else
        {
          g_array_unref(other_spans);
        }
      }
      else
      {
        g_array_unref(other_spans);
        char *lbl = g_markup_escape_text(C_("hist_part", "all parameters"), -1);
        _append_child_row(store, parent, hist_ctx, is_copy,
                          (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                          "_all", lbl, TRUE, DT_HIST_SPECIAL_NONE,
                          FALSE, TRUE, NULL, NULL);
        g_free(lbl);
      }
    }
    else
    {
      char *lbl = g_markup_escape_text(C_("hist_part", "all parameters"), -1);
      _append_child_row(store, parent, hist_ctx, is_copy,
                        (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                        "_all", lbl, TRUE, DT_HIST_SPECIAL_NONE,
                        FALSE, TRUE, NULL, NULL);
      g_free(lbl);
    }
  }

  if(hist_item->mask_mode > 0)
  {
    char *mlbl = g_markup_escape_text(C_("hist_part", "mask & blending settings"), -1);
    _append_child_row(store, parent, hist_ctx, is_copy,
                      (int)hist_item->num, hist_item->op, hist_item->multi_priority,
                      "_mask", mlbl, FALSE, DT_HIST_SPECIAL_NONE,
                      TRUE, FALSE, NULL, mask_pb);
    g_free(mlbl);
  }
}

static void _gui_hist_iop_order_toggled(GtkToggleButton *button, gpointer data)
{
  dt_history_copy_item_t *ctx = (dt_history_copy_item_t *)data;
  ctx->copy_iop_order = gtk_toggle_button_get_active(button);
}

static void _gui_hist_set_items(dt_history_copy_item_t *ctx, const gboolean active)
{
  GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(ctx->items));
  GtkTreeStore *store = GTK_TREE_STORE(model);
  GtkTreeIter p_iter;
  if(!gtk_tree_model_get_iter_first(model, &p_iter))
    return;

  do
  {
    gtk_tree_store_set(store, &p_iter,
                       DT_HIST_COL_ENABLED, active,
                       DT_HIST_COL_INC_INCONSISTENT, FALSE,
                       -1);
    if(!active)
      gtk_tree_store_set(store, &p_iter,
                         DT_HIST_COL_AUTOINIT, FALSE,
                         DT_HIST_COL_RST_INCONSISTENT, FALSE,
                         -1);

    GtkTreeIter c_iter;
    if(gtk_tree_model_iter_children(model, &c_iter, &p_iter))
    {
      do
      {
        gtk_tree_store_set(store, &c_iter, DT_HIST_COL_ENABLED, active, -1);
        if(!active)
          gtk_tree_store_set(store, &c_iter, DT_HIST_COL_AUTOINIT, FALSE, -1);
      } while(gtk_tree_model_iter_next(model, &c_iter));
    }
  } while(gtk_tree_model_iter_next(model, &p_iter));
}

typedef struct _part_accum_t
{
  int num;
  char op[32];
  int multi_priority;
  dt_history_special_kind_t special;
  int total_param_children;
  int sel_param_children;
  int rst_param_children;
  gboolean has_mask_child;
  gboolean sel_mask_child;
  GArray *spans;
  GPtrArray *sel_keys;
  GPtrArray *rst_keys;
} _part_accum_t;

static _part_accum_t *_find_or_add_accum(GPtrArray *accums,
                                         const int num,
                                         const char *op,
                                         const int multi_priority,
                                         const dt_history_special_kind_t special)
{
  for(guint i = 0; i < accums->len; i++)
  {
    _part_accum_t *a = g_ptr_array_index(accums, i);
    if(a->special == special && a->num == num
       && a->multi_priority == multi_priority && !g_strcmp0(a->op, op))
      return a;
  }
  _part_accum_t *a = g_malloc0(sizeof(_part_accum_t));
  a->num = num;
  g_strlcpy(a->op, op ? op : "", sizeof(a->op));
  a->multi_priority = multi_priority;
  a->special = special;
  a->spans = g_array_new(FALSE, TRUE, sizeof(dt_history_byte_span_t));
  a->sel_keys = g_ptr_array_new_with_free_func(g_free);
  a->rst_keys = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(accums, a);
  return a;
}

static void _accum_free(gpointer p)
{
  _part_accum_t *a = (_part_accum_t *)p;
  if(!a) return;
  if(a->spans) g_array_unref(a->spans);
  if(a->sel_keys) g_ptr_array_unref(a->sel_keys);
  if(a->rst_keys) g_ptr_array_unref(a->rst_keys);
  g_free(a);
}

static void _gui_hist_collect_selection(dt_history_copy_item_t *ctx)
{
  GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(ctx->items));
  GPtrArray *accums = g_ptr_array_new_with_free_func(_accum_free);

  GtkTreeIter p_iter;
  if(gtk_tree_model_get_iter_first(model, &p_iter))
  {
    do
    {
      GtkTreeIter c_iter;
      if(gtk_tree_model_iter_children(model, &c_iter, &p_iter))
      {
        do
        {
          gboolean inc = FALSE, rst = FALSE, is_mask = FALSE, is_full = FALSE;
          gint c_num = 0, c_prio = 0, c_spec = 0;
          gchar *c_op = NULL, *c_key = NULL;
          GArray *c_spans = NULL;

          gtk_tree_model_get(model, &c_iter,
                             DT_HIST_COL_ENABLED, &inc,
                             DT_HIST_COL_AUTOINIT, &rst,
                             DT_HIST_COL_NUM, &c_num,
                             DT_HIST_COL_MULTI_PRIO, &c_prio,
                             DT_HIST_COL_OP, &c_op,
                             DT_HIST_COL_KEY, &c_key,
                             DT_HIST_COL_SPECIAL, &c_spec,
                             DT_HIST_COL_IS_MASK, &is_mask,
                             DT_HIST_COL_IS_FULL_PARAM, &is_full,
                             DT_HIST_COL_SPANS, &c_spans,
                             -1);

          _part_accum_t *a = _find_or_add_accum(accums, c_num, c_op, c_prio,
                                                (dt_history_special_kind_t)c_spec);
          if(is_mask)
          {
            a->has_mask_child = TRUE;
            if(inc)
            {
              a->sel_mask_child = TRUE;
              if(c_key) g_ptr_array_add(a->sel_keys, g_strdup(c_key));
            }
          }
          else
          {
            a->total_param_children++;
            if(inc)
            {
              a->sel_param_children++;
              if(rst) a->rst_param_children++;
              if(c_key) g_ptr_array_add(a->sel_keys, g_strdup(c_key));
              if(rst && c_key) g_ptr_array_add(a->rst_keys, g_strdup(c_key));
              if(!is_full && c_spans)
              {
                for(guint si = 0; si < c_spans->len; si++)
                {
                  dt_history_byte_span_t sp = g_array_index(c_spans, dt_history_byte_span_t, si);
                  sp.autoinit = rst;
                  g_array_append_val(a->spans, sp);
                }
              }
            }
          }

          g_free(c_op);
          g_free(c_key);
        } while(gtk_tree_model_iter_next(model, &c_iter));
      }
    } while(gtk_tree_model_iter_next(model, &p_iter));
  }

  GList *new_selops = NULL;
  GList *new_selparts = NULL;

  for(guint i = 0; i < accums->len; i++)
  {
    _part_accum_t *a = g_ptr_array_index(accums, i);
    if(a->sel_param_children == 0 && !a->sel_mask_child)
      continue;

    dt_history_sel_part_t *part = g_malloc0(sizeof(dt_history_sel_part_t));
    part->num = a->num;
    g_strlcpy(part->op, a->op, sizeof(part->op));
    part->multi_priority = a->multi_priority;
    part->special = a->special;

    if(a->special == DT_HIST_SPECIAL_NONE)
    {
      const gboolean all_params = (a->total_param_children > 0 && a->sel_param_children == a->total_param_children);
      const gboolean all_rst = (all_params && a->rst_param_children == a->total_param_children);
      const gboolean none_rst = (a->rst_param_children == 0);
      part->full_params = all_params && (all_rst || none_rst);
      part->full_autoinit = all_params && all_rst;
      part->include_mask = a->has_mask_child ? a->sel_mask_child : (part->full_params && !part->full_autoinit);

      if(!part->full_params && a->spans->len > 0)
      {
        part->n_spans = a->spans->len;
        part->spans = g_malloc(sizeof(dt_history_byte_span_t) * part->n_spans);
        memcpy(part->spans, a->spans->data, sizeof(dt_history_byte_span_t) * part->n_spans);
      }

      if(a->num >= 0 && a->sel_param_children > 0)
      {
        const int op_val = (a->rst_param_children == a->sel_param_children) ? -a->num : a->num;
        new_selops = g_list_prepend(new_selops, GINT_TO_POINTER(op_val));
      }
    }

    if(a->sel_keys->len > 0)
    {
      g_ptr_array_add(a->sel_keys, NULL);
      part->selected_keys = (char **)g_ptr_array_free(a->sel_keys, FALSE);
      a->sel_keys = NULL;
    }
    if(a->rst_keys->len > 0)
    {
      g_ptr_array_add(a->rst_keys, NULL);
      part->reset_keys = (char **)g_ptr_array_free(a->rst_keys, FALSE);
      a->rst_keys = NULL;
    }

    new_selparts = g_list_prepend(new_selparts, part);
  }

  g_ptr_array_unref(accums);

  g_list_free(ctx->selops);
  ctx->selops = g_list_reverse(new_selops);

  g_list_free_full(ctx->selparts, dt_history_sel_part_free);
  ctx->selparts = g_list_reverse(new_selparts);
}

static void _gui_hist_copy_response(GtkDialog *dialog,
                                    const gint response_id,
                                    dt_history_copy_item_t *ctx)
{
  switch(response_id)
  {
    case GTK_RESPONSE_CANCEL:
      break;
    case GTK_RESPONSE_YES:
      _gui_hist_set_items(ctx, TRUE);
      break;
    case GTK_RESPONSE_NONE:
      _gui_hist_set_items(ctx, FALSE);
      break;
    case GTK_RESPONSE_OK:
      _gui_hist_collect_selection(ctx);
      ctx->paste_mode = DT_HISTORY_COPY_APPEND;
      break;
    case GTK_RESPONSE_APPLY:
      _gui_hist_collect_selection(ctx);
      ctx->paste_mode = DT_HISTORY_COPY_OVERWRITE;
      break;
  }
}

static void _gui_hist_item_toggled(GtkCellRendererToggle *cell,
                                   const gchar *path_str,
                                   gpointer data)
{
  dt_history_copy_item_t *ctx = (dt_history_copy_item_t *)data;
  const _hist_tree_columns_t col =
    (_hist_tree_columns_t)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(cell), "column"));

  GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(ctx->items));
  GtkTreeStore *store = GTK_TREE_STORE(model);
  GtkTreePath *path = gtk_tree_path_new_from_string(path_str);
  GtkTreeIter row_iter;

  if(!gtk_tree_model_get_iter(model, &row_iter, path))
  {
    gtk_tree_path_free(path);
    return;
  }

  gboolean cur_val = FALSE, cur_inc = FALSE;
  if(col == DT_HIST_COL_ENABLED)
    gtk_tree_model_get(model, &row_iter, DT_HIST_COL_ENABLED, &cur_val, DT_HIST_COL_INC_INCONSISTENT, &cur_inc, -1);
  else
    gtk_tree_model_get(model, &row_iter, DT_HIST_COL_AUTOINIT, &cur_val, DT_HIST_COL_RST_INCONSISTENT, &cur_inc, -1);

  const gboolean new_val = (cur_inc || !cur_val) ? TRUE : FALSE;

  GtkTreeIter parent_iter;
  const gboolean has_parent = gtk_tree_model_iter_parent(model, &parent_iter, &row_iter);

  if(!has_parent)
  {
    /* Toggled a parent module row: propagate to all children */
    GtkTreeIter child_iter;
    if(gtk_tree_model_iter_children(model, &child_iter, &row_iter))
    {
      do
      {
        gboolean can_rst = FALSE;
        gtk_tree_model_get(model, &child_iter, DT_HIST_COL_CAN_RESET, &can_rst, -1);
        if(col == DT_HIST_COL_ENABLED)
        {
          gtk_tree_store_set(store, &child_iter, DT_HIST_COL_ENABLED, new_val, -1);
          if(!new_val)
            gtk_tree_store_set(store, &child_iter, DT_HIST_COL_AUTOINIT, FALSE, -1);
        }
        else if(can_rst)
        {
          gtk_tree_store_set(store, &child_iter, DT_HIST_COL_AUTOINIT, new_val, -1);
          if(new_val)
            gtk_tree_store_set(store, &child_iter, DT_HIST_COL_ENABLED, TRUE, -1);
        }
      } while(gtk_tree_model_iter_next(model, &child_iter));
      _update_parent_tristate(store, &row_iter);
    }
  }
  else
  {
    /* Toggled a child parameter row */
    gboolean can_rst = FALSE;
    gtk_tree_model_get(model, &row_iter, DT_HIST_COL_CAN_RESET, &can_rst, -1);
    if(col == DT_HIST_COL_ENABLED)
    {
      gtk_tree_store_set(store, &row_iter, DT_HIST_COL_ENABLED, new_val, -1);
      if(!new_val)
        gtk_tree_store_set(store, &row_iter, DT_HIST_COL_AUTOINIT, FALSE, -1);
    }
    else if(can_rst)
    {
      gtk_tree_store_set(store, &row_iter, DT_HIST_COL_AUTOINIT, new_val, -1);
      if(new_val)
        gtk_tree_store_set(store, &row_iter, DT_HIST_COL_ENABLED, TRUE, -1);
    }
    _update_parent_tristate(store, &parent_iter);
  }

  gtk_tree_path_free(path);
}

static void _tree_on_row_activated(GtkTreeView *treeview,
                                   GtkTreePath *path,
                                   GtkTreeViewColumn *col,
                                   gpointer userdata)
{
  GtkTreeModel *model = gtk_tree_view_get_model(treeview);
  GtkTreeIter row_iter;
  if(!gtk_tree_model_get_iter(model, &row_iter, path))
    return;

  if(gtk_tree_model_iter_has_child(model, &row_iter))
  {
    if(gtk_tree_view_row_expanded(treeview, path))
      gtk_tree_view_collapse_row(treeview, path);
    else
      gtk_tree_view_expand_row(treeview, path, FALSE);
  }
}

static void _expand_all_clicked(GtkButton *btn, gpointer user_data)
{
  gtk_tree_view_expand_all(GTK_TREE_VIEW(user_data));
}

static void _collapse_all_clicked(GtkButton *btn, gpointer user_data)
{
  gtk_tree_view_collapse_all(GTK_TREE_VIEW(user_data));
}

static gboolean _free_row_spans_cb(GtkTreeModel *model,
                                   GtkTreePath *path,
                                   GtkTreeIter *row_iter,
                                   gpointer data)
{
  GArray *arr = NULL;
  gtk_tree_model_get(model, row_iter, DT_HIST_COL_SPANS, &arr, -1);
  if(arr)
    g_array_unref(arr);
  return FALSE;
}

int dt_gui_hist_dialog_new(dt_history_copy_item_t *ctx,
                           const dt_imgid_t imgid,
                           const gboolean iscopy)
{
  GList *hist_items = dt_history_get_items(imgid, FALSE, TRUE, TRUE);
  const int n_split = dt_history_count_film_strip_frames(imgid);

  if(!hist_items && n_split <= 0)
  {
    dt_control_log(_("can't copy history out of unaltered image"));
    return GTK_RESPONSE_CANCEL;
  }

  GtkWidget *window = dt_ui_main_window(darktable.gui->ui);
  GtkDialog *dialog = NULL;

  if(iscopy)
  {
    dialog = GTK_DIALOG(gtk_dialog_new_with_buttons(
      _("select parts to copy"),
      GTK_WINDOW(window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
      _("select _all"),  GTK_RESPONSE_YES,
      _("select _none"), GTK_RESPONSE_NONE,
      _("_cancel"),      GTK_RESPONSE_CANCEL,
      _("_ok"),          GTK_RESPONSE_OK,
      NULL));
  }
  else
  {
    dialog = GTK_DIALOG(gtk_dialog_new_with_buttons(
      _("select parts to paste"),
      GTK_WINDOW(window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
      _("select _all"),  GTK_RESPONSE_YES,
      _("select _none"), GTK_RESPONSE_NONE,
      _("_cancel"),      GTK_RESPONSE_CANCEL,
      _("_overwrite"),   GTK_RESPONSE_APPLY,
      _("appen_d"),      GTK_RESPONSE_OK,
      NULL));
  }

  gtk_window_set_default_size(GTK_WINDOW(dialog), DT_PIXEL_APPLY_DPI(560), DT_PIXEL_APPLY_DPI(640));
  dt_gui_dialog_add_help(dialog, "copy_history");
  dt_gui_dialog_restore_size(dialog, "copy_history_v2");

#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_disallow_fullscreen(GTK_WIDGET(dialog));
#endif

  ctx->items = GTK_TREE_VIEW(gtk_tree_view_new());
  gtk_widget_set_name(GTK_WIDGET(ctx->items), "hist-copy-tree");
  gtk_tree_view_set_enable_tree_lines(ctx->items, TRUE);

  /* Top bar: Expand all / Collapse all + hint */
  GtkWidget *top_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_PIXEL_APPLY_DPI(6));
  GtkWidget *btn_expand = gtk_button_new_with_label(C_("hist_part", "expand all"));
  GtkWidget *btn_collapse = gtk_button_new_with_label(C_("hist_part", "collapse all"));
  GtkWidget *hint_lbl = gtk_label_new(C_("hist_part", "expand a module to copy or reset individual parameters"));
  gtk_widget_set_opacity(hint_lbl, 0.72);
  gtk_label_set_ellipsize(GTK_LABEL(hint_lbl), PANGO_ELLIPSIZE_END);
  gtk_box_pack_start(GTK_BOX(top_bar), btn_expand, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(top_bar), btn_collapse, FALSE, FALSE, 0);
  gtk_box_pack_end(GTK_BOX(top_bar), hint_lbl, TRUE, TRUE, 0);
  g_signal_connect(btn_expand, "clicked", G_CALLBACK(_expand_all_clicked), ctx->items);
  g_signal_connect(btn_collapse, "clicked", G_CALLBACK(_collapse_all_clicked), ctx->items);
  dt_gui_dialog_add(dialog, top_bar);

  GtkWidget *scroll = dt_gui_scroll_wrap(GTK_WIDGET(ctx->items));
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand(scroll, TRUE);
  dt_gui_dialog_add(dialog, scroll);

  GtkTreeStore *treestore = gtk_tree_store_new(
    DT_HIST_NUM_COLS,
    G_TYPE_BOOLEAN,  // ENABLED
    G_TYPE_BOOLEAN,  // INC_INCONSISTENT
    G_TYPE_BOOLEAN,  // AUTOINIT
    G_TYPE_BOOLEAN,  // RST_INCONSISTENT
    G_TYPE_BOOLEAN,  // CAN_RESET
    GDK_TYPE_PIXBUF, // ISACTIVE
    G_TYPE_STRING,   // NAME (markup)
    GDK_TYPE_PIXBUF, // MASK
    G_TYPE_INT,      // NUM
    G_TYPE_INT,      // MULTI_PRIO
    G_TYPE_STRING,   // OP
    G_TYPE_STRING,   // KEY
    G_TYPE_INT,      // SPECIAL
    G_TYPE_BOOLEAN,  // IS_MASK
    G_TYPE_BOOLEAN,  // IS_FULL_PARAM
    G_TYPE_POINTER); // SPANS (GArray *)

  /* Column 0: Include */
  GtkCellRenderer *tog_inc = gtk_cell_renderer_toggle_new();
  gtk_cell_renderer_toggle_set_activatable(GTK_CELL_RENDERER_TOGGLE(tog_inc), TRUE);
  g_object_set_data(G_OBJECT(tog_inc), "column", GINT_TO_POINTER(DT_HIST_COL_ENABLED));
  g_signal_connect(tog_inc, "toggled", G_CALLBACK(_gui_hist_item_toggled), ctx);
  gtk_tree_view_insert_column_with_attributes(
    ctx->items, -1, _("include"), tog_inc,
    "active", DT_HIST_COL_ENABLED,
    "inconsistent", DT_HIST_COL_INC_INCONSISTENT,
    NULL);

  /* Column 1: Reset */
  GtkCellRenderer *tog_rst = gtk_cell_renderer_toggle_new();
  gtk_cell_renderer_toggle_set_activatable(GTK_CELL_RENDERER_TOGGLE(tog_rst), TRUE);
  g_object_set_data(G_OBJECT(tog_rst), "column", GINT_TO_POINTER(DT_HIST_COL_AUTOINIT));
  g_signal_connect(tog_rst, "toggled", G_CALLBACK(_gui_hist_item_toggled), ctx);
  gtk_tree_view_insert_column_with_attributes(
    ctx->items, -1, _("reset"), tog_rst,
    "active", DT_HIST_COL_AUTOINIT,
    "inconsistent", DT_HIST_COL_RST_INCONSISTENT,
    "visible", DT_HIST_COL_CAN_RESET,
    NULL);

  /* Column 2: Item (expander column with power icon + markup name) */
  GtkTreeViewColumn *item_col = gtk_tree_view_column_new();
  gtk_tree_view_column_set_title(item_col, _("item"));
  gtk_tree_view_column_set_expand(item_col, TRUE);
  GtkCellRenderer *pix_act = gtk_cell_renderer_pixbuf_new();
  gtk_tree_view_column_pack_start(item_col, pix_act, FALSE);
  gtk_tree_view_column_add_attribute(item_col, pix_act, "pixbuf", DT_HIST_COL_ISACTIVE);
  GtkCellRenderer *txt_name = gtk_cell_renderer_text_new();
  g_object_set(txt_name, "xalign", 0.0, NULL);
  gtk_tree_view_column_pack_start(item_col, txt_name, TRUE);
  gtk_tree_view_column_add_attribute(item_col, txt_name, "markup", DT_HIST_COL_NAME);
  gtk_tree_view_append_column(ctx->items, item_col);
  gtk_tree_view_set_expander_column(ctx->items, item_col);

  /* Column 3: Mask indicator */
  GtkCellRenderer *pix_mask = gtk_cell_renderer_pixbuf_new();
  GtkTreeViewColumn *mask_col = gtk_tree_view_column_new_with_attributes(
    _("mask"), pix_mask, "pixbuf", DT_HIST_COL_MASK, NULL);
  gtk_tree_view_column_set_alignment(mask_col, 0.5);
  gtk_tree_view_column_set_min_width(mask_col, DT_PIXEL_APPLY_DPI(34));
  gtk_tree_view_append_column(ctx->items, mask_col);

  gtk_tree_selection_set_mode(gtk_tree_view_get_selection(ctx->items), GTK_SELECTION_SINGLE);
  gtk_tree_view_set_model(ctx->items, GTK_TREE_MODEL(treestore));

  GdkPixbuf *is_active_pb =
    dt_draw_paint_to_pixbuf(GTK_WIDGET(dialog), 10, 0, dtgtk_cairo_paint_switch);
  GdkPixbuf *is_inactive_pb =
    dt_draw_paint_to_pixbuf(GTK_WIDGET(dialog), 10, 0, dtgtk_cairo_paint_switch_inactive);
  GdkPixbuf *mask_pb =
    dt_draw_paint_to_pixbuf(GTK_WIDGET(dialog), 10, 0, dtgtk_cairo_paint_showmask);

  /* Locate geometry items (crop, flip, ashift) to unify under "裁剪、旋转与分割" */
  const dt_history_item_t *geom_crop = NULL;
  const dt_history_item_t *geom_flip = NULL;
  const dt_history_item_t *geom_ashift = NULL;
  gboolean inserted_geom = FALSE;

  for(const GList *it = hist_items; it; it = g_list_next(it))
  {
    const dt_history_item_t *hi = (const dt_history_item_t *)it->data;
    if(!g_strcmp0(hi->op, "crop"))        geom_crop = hi;
    else if(!g_strcmp0(hi->op, "flip"))   geom_flip = hi;
    else if(!g_strcmp0(hi->op, "ashift")) geom_ashift = hi;
  }

  for(const GList *it = hist_items; it; it = g_list_next(it))
  {
    const dt_history_item_t *hi = (const dt_history_item_t *)it->data;
    const int flags = dt_iop_get_module_flags(hi->op);
    if(flags & IOP_FLAGS_HIDDEN) continue;

    if(!g_strcmp0(hi->op, "crop") || !g_strcmp0(hi->op, "flip") || !g_strcmp0(hi->op, "ashift"))
    {
      if(inserted_geom) continue;
      inserted_geom = TRUE;

      const gboolean geom_active =
        (geom_crop && geom_crop->enabled)
        || (geom_flip && geom_flip->enabled)
        || (geom_ashift && geom_ashift->enabled)
        || (n_split > 0);
      const gboolean geom_mask =
        (geom_crop && geom_crop->mask_mode > 0)
        || (geom_flip && geom_flip->mask_mode > 0)
        || (geom_ashift && geom_ashift->mask_mode > 0);
      char *gtitle = g_strdup_printf("<b>%s</b>", dt_iop_get_localized_name("crop"));

      GtkTreeIter parent;
      gtk_tree_store_append(treestore, &parent, NULL);
      gtk_tree_store_set(treestore, &parent,
                         DT_HIST_COL_ENABLED, FALSE,
                         DT_HIST_COL_INC_INCONSISTENT, FALSE,
                         DT_HIST_COL_AUTOINIT, FALSE,
                         DT_HIST_COL_RST_INCONSISTENT, FALSE,
                         DT_HIST_COL_CAN_RESET, TRUE,
                         DT_HIST_COL_ISACTIVE, geom_active ? is_active_pb : is_inactive_pb,
                         DT_HIST_COL_NAME, gtitle,
                         DT_HIST_COL_MASK, geom_mask ? mask_pb : NULL,
                         DT_HIST_COL_NUM, -1,
                         DT_HIST_COL_MULTI_PRIO, 0,
                         DT_HIST_COL_OP, "crop",
                         DT_HIST_COL_KEY, "geom:root",
                         DT_HIST_COL_SPECIAL, DT_HIST_SPECIAL_NONE,
                         DT_HIST_COL_IS_MASK, FALSE,
                         DT_HIST_COL_IS_FULL_PARAM, FALSE,
                         DT_HIST_COL_SPANS, NULL,
                         -1);
      g_free(gtitle);

      if(geom_crop)
      {
        GArray *sp_rect = _build_spans_from_fields("crop", _crop_rect);
        if(sp_rect)
          _append_child_row(treestore, &parent, ctx, iscopy,
                            (int)geom_crop->num, "crop", geom_crop->multi_priority,
                            "rect", C_("hist_part", "crop area (position & size)"),
                            TRUE, DT_HIST_SPECIAL_NONE, FALSE, FALSE, sp_rect, NULL);
        GArray *sp_ratio = _build_spans_from_fields("crop", _crop_ratio);
        if(sp_ratio)
          _append_child_row(treestore, &parent, ctx, iscopy,
                            (int)geom_crop->num, "crop", geom_crop->multi_priority,
                            "ratio", C_("hist_part", "crop aspect ratio"),
                            TRUE, DT_HIST_SPECIAL_NONE, FALSE, FALSE, sp_ratio, NULL);
      }
      if(geom_flip)
      {
        GArray *sp_orient = _build_spans_from_fields("flip", _flip_orient);
        if(sp_orient)
          _append_child_row(treestore, &parent, ctx, iscopy,
                            (int)geom_flip->num, "flip", geom_flip->multi_priority,
                            "orient", C_("hist_part", "90° rotation & flip orientation"),
                            TRUE, DT_HIST_SPECIAL_NONE, FALSE, FALSE, sp_orient, NULL);
      }
      if(geom_ashift)
      {
        struct { const char *sk; const char *lbl; const char *const *flds; } ashift_rows[] = {
          { "rotation",     N_("straighten / rotation angle"),   _ashift_rot },
          { "lensshift_v",  N_("vertical perspective"),          _ashift_v },
          { "lensshift_h",  N_("horizontal perspective"),        _ashift_h },
          { "shear_aspect", N_("shear & aspect adjust"),         _ashift_shear },
          { "lens_crop",    N_("lens model & auto-crop bounds"), _ashift_lenscrop },
        };
        for(size_t ai = 0; ai < G_N_ELEMENTS(ashift_rows); ai++)
        {
          GArray *sp = _build_spans_from_fields("ashift", ashift_rows[ai].flds);
          if(sp)
            _append_child_row(treestore, &parent, ctx, iscopy,
                              (int)geom_ashift->num, "ashift", geom_ashift->multi_priority,
                              ashift_rows[ai].sk, g_dpgettext2(NULL, "hist_part", ashift_rows[ai].lbl),
                              TRUE, DT_HIST_SPECIAL_NONE, FALSE, FALSE, sp, NULL);
        }
        if(geom_ashift->mask_mode > 0)
        {
          _append_child_row(treestore, &parent, ctx, iscopy,
                            (int)geom_ashift->num, "ashift", geom_ashift->multi_priority,
                            "_mask", C_("hist_part", "mask & blending settings"),
                            FALSE, DT_HIST_SPECIAL_NONE, TRUE, FALSE, NULL, mask_pb);
        }
      }
      if(n_split > 0)
      {
        char *slbl = g_strdup_printf(C_("hist_part", "film strip split sequence (%d frames)"), n_split);
        _append_child_row(treestore, &parent, ctx, iscopy,
                          -1, "split", 0,
                          "frames", slbl, FALSE, DT_HIST_SPECIAL_FILM_SPLIT,
                          FALSE, FALSE, NULL, NULL);
        g_free(slbl);
      }

      _update_parent_tristate(treestore, &parent);
      continue;
    }

    char *ptitle = g_strdup_printf("<b>%s</b>", hi->name);
    GtkTreeIter parent;
    gtk_tree_store_append(treestore, &parent, NULL);
    gtk_tree_store_set(treestore, &parent,
                       DT_HIST_COL_ENABLED, FALSE,
                       DT_HIST_COL_INC_INCONSISTENT, FALSE,
                       DT_HIST_COL_AUTOINIT, FALSE,
                       DT_HIST_COL_RST_INCONSISTENT, FALSE,
                       DT_HIST_COL_CAN_RESET, TRUE,
                       DT_HIST_COL_ISACTIVE, hi->enabled ? is_active_pb : is_inactive_pb,
                       DT_HIST_COL_NAME, ptitle,
                       DT_HIST_COL_MASK, hi->mask_mode > 0 ? mask_pb : NULL,
                       DT_HIST_COL_NUM, (gint)hi->num,
                       DT_HIST_COL_MULTI_PRIO, hi->multi_priority,
                       DT_HIST_COL_OP, hi->op,
                       DT_HIST_COL_KEY, hi->op,
                       DT_HIST_COL_SPECIAL, DT_HIST_SPECIAL_NONE,
                       DT_HIST_COL_IS_MASK, FALSE,
                       DT_HIST_COL_IS_FULL_PARAM, FALSE,
                       DT_HIST_COL_SPANS, NULL,
                       -1);
    g_free(ptitle);

    _populate_module_children(treestore, &parent, ctx, iscopy, hi, mask_pb);
    _update_parent_tristate(treestore, &parent);
  }

  /* If image had split sequence without any crop/flip/ashift history rows, still expose it */
  if(!inserted_geom && n_split > 0)
  {
    char *gtitle = g_strdup_printf("<b>%s</b>", dt_iop_get_localized_name("crop"));
    GtkTreeIter parent;
    gtk_tree_store_append(treestore, &parent, NULL);
    gtk_tree_store_set(treestore, &parent,
                       DT_HIST_COL_ENABLED, FALSE,
                       DT_HIST_COL_INC_INCONSISTENT, FALSE,
                       DT_HIST_COL_AUTOINIT, FALSE,
                       DT_HIST_COL_RST_INCONSISTENT, FALSE,
                       DT_HIST_COL_CAN_RESET, FALSE,
                       DT_HIST_COL_ISACTIVE, is_active_pb,
                       DT_HIST_COL_NAME, gtitle,
                       DT_HIST_COL_MASK, NULL,
                       DT_HIST_COL_NUM, -1,
                       DT_HIST_COL_MULTI_PRIO, 0,
                       DT_HIST_COL_OP, "crop",
                       DT_HIST_COL_KEY, "geom:root",
                       DT_HIST_COL_SPECIAL, DT_HIST_SPECIAL_NONE,
                       DT_HIST_COL_IS_MASK, FALSE,
                       DT_HIST_COL_IS_FULL_PARAM, FALSE,
                       DT_HIST_COL_SPANS, NULL,
                       -1);
    g_free(gtitle);
    char *slbl = g_strdup_printf(C_("hist_part", "film strip split sequence (%d frames)"), n_split);
    _append_child_row(treestore, &parent, ctx, iscopy,
                      -1, "split", 0,
                      "frames", slbl, FALSE, DT_HIST_SPECIAL_FILM_SPLIT,
                      FALSE, FALSE, NULL, NULL);
    g_free(slbl);
    _update_parent_tristate(treestore, &parent);
  }

  g_list_free_full(hist_items, dt_history_item_free);

  /* Auto-expand key modules (negadoctor, crop/rotate/split) and any partially-checked parents */
  GtkTreeIter p_iter;
  if(gtk_tree_model_get_iter_first(GTK_TREE_MODEL(treestore), &p_iter))
  {
    do
    {
      gchar *p_op = NULL;
      gboolean p_inc_inconsistent = FALSE;
      gtk_tree_model_get(GTK_TREE_MODEL(treestore), &p_iter,
                         DT_HIST_COL_OP, &p_op,
                         DT_HIST_COL_INC_INCONSISTENT, &p_inc_inconsistent,
                         -1);
      if(p_inc_inconsistent || !g_strcmp0(p_op, "negadoctor") || !g_strcmp0(p_op, "crop"))
      {
        GtkTreePath *epath = gtk_tree_model_get_path(GTK_TREE_MODEL(treestore), &p_iter);
        gtk_tree_view_expand_row(ctx->items, epath, FALSE);
        gtk_tree_path_free(epath);
      }
      g_free(p_op);
    } while(gtk_tree_model_iter_next(GTK_TREE_MODEL(treestore), &p_iter));
  }

  g_signal_connect(ctx->items, "row-activated", G_CALLBACK(_tree_on_row_activated), GTK_WIDGET(dialog));
  g_object_unref(treestore);

  const dt_iop_order_t order = dt_ioppr_get_iop_order_version(imgid);
  char *order_lbl = g_strdup_printf("%s (%s)", _("module order"), dt_iop_order_string(order));
  GtkWidget *iop_order = gtk_check_button_new_with_label(order_lbl);
  g_free(order_lbl);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(iop_order), ctx->copy_iop_order);
  g_signal_connect(iop_order, "toggled", G_CALLBACK(_gui_hist_iop_order_toggled), ctx);
  dt_gui_dialog_add(dialog, iop_order);

  g_signal_connect(dialog, "response", G_CALLBACK(_gui_hist_copy_response), ctx);
  gtk_widget_show_all(GTK_WIDGET(dialog));

  int res = GTK_RESPONSE_CANCEL;
  while(1)
  {
    res = gtk_dialog_run(dialog);
    if(res == GTK_RESPONSE_CANCEL
       || res == GTK_RESPONSE_DELETE_EVENT
       || res == GTK_RESPONSE_OK
       || res == GTK_RESPONSE_APPLY)
      break;
  }

  gtk_tree_model_foreach(gtk_tree_view_get_model(ctx->items), _free_row_spans_cb, NULL);
  gtk_widget_destroy(GTK_WIDGET(dialog));

  g_object_unref(is_active_pb);
  g_object_unref(is_inactive_pb);
  g_object_unref(mask_pb);
  return res;
}

void dt_gui_hist_dialog_init(dt_history_copy_item_t *ctx)
{
  ctx->selops = NULL;
  ctx->selparts = NULL;
  ctx->copied_imageid = NO_IMGID;
  ctx->copy_iop_order = TRUE;
  ctx->full_copy = FALSE;
  ctx->paste_mode = DT_HISTORY_COPY_APPEND;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
