/*
    This file is part of darktable,
    Copyright (C) 2010-2026 darktable developers.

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

#include "common/dtdata.h"
#include "common/history.h"
#include "common/collection.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/exif.h"
#include "common/grouping.h"
#include "common/history_snapshot.h"
#include "common/image_cache.h"
#include "common/metadata.h"
#include "common/mipmap_cache.h"
#include "common/overlay.h"
#include "common/tags.h"
#include "common/undo.h"
#include "common/utility.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/develop.h"
#include "develop/masks.h"
#include "gui/hist_dialog.h"
#include "imageio/imageio_common.h"
#include <glib/gstdio.h>

void dt_history_sel_part_free(gpointer data)
{
  dt_history_sel_part_t *part = (dt_history_sel_part_t *)data;
  if(!part) return;
  g_free(part->spans);
  g_strfreev(part->selected_keys);
  g_strfreev(part->reset_keys);
  g_free(part);
}

void dt_history_item_free(gpointer data)
{
  dt_history_item_t *item = (dt_history_item_t *)data;
  g_free(item->op);
  g_free(item->name);
  item->op = NULL;
  item->name = NULL;
  g_free(item);
}

static void _remove_preset_flag(const dt_imgid_t imgid)
{
  dt_image_t *image = dt_image_cache_get(imgid, 'w');

  // clear flag
  if(image)
    image->flags &= ~DT_IMAGE_AUTO_PRESETS_APPLIED;

  // write through to sql+xmp
  dt_image_cache_write_release_info(image,
                                    DT_IMAGE_CACHE_SAFE,
                                    "_remove_preset_flag");
}

void dt_history_delete_on_image_ext(const dt_imgid_t imgid,
                                    const gboolean undo,
                                    const gboolean init_history)
{
  if(!dt_is_valid_imgid(imgid))
    return;
  dt_undo_lt_history_t *hist = undo ? dt_history_snapshot_item_init() : NULL;

  if(undo)
  {
    hist->imgid = imgid;
    dt_history_snapshot_undo_create(hist->imgid, &hist->before, &hist->before_history_end);
  }

  dt_lock_image(imgid);

  sqlite3_stmt *stmt;

  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.history WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.module_order WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "UPDATE main.images"
                              " SET history_end = 0, aspect_ratio = 0.0, thumb_timestamp = -1, thumb_maxmip = 0"
                              " WHERE id = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.masks_history WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.history_hash WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // remove all overlays for this image
  dt_overlays_remove(imgid);

  // we do not init history for the darkroom snapshots as the whole history
  // (module, masks, module order) will be replaced later.
  if(init_history)
  {
    _remove_preset_flag(imgid);

    /* if current image in develop reload history */
    if(dt_dev_is_current_image(darktable.develop, imgid))
      dt_dev_reload_history_items(darktable.develop);
  }

  /* make sure mipmaps are recomputed */
  dt_mipmap_cache_remove(imgid);
  dt_image_update_final_size(imgid);

  /* remove darktable|style|* tags */
  dt_tag_detach_by_string("darktable|style|%", imgid, FALSE, FALSE);
  dt_tag_detach_by_string("darktable|changed", imgid, FALSE, FALSE);
  /* We leave the signal that the tags may have changed to callers */

  /* unset change timestamp */
  dt_image_cache_unset_change_timestamp(imgid);

  // update history hash
  dt_history_hash_write_from_history(imgid, DT_HISTORY_HASH_CURRENT);

  dt_unlock_image(imgid);

  // signal that the mipmap need to be updated
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, imgid);

  if(undo)
  {
    dt_history_snapshot_undo_create(hist->imgid, &hist->after, &hist->after_history_end);

    dt_undo_start_group(darktable.undo, DT_UNDO_LT_HISTORY);
    dt_undo_record(darktable.undo, NULL, DT_UNDO_LT_HISTORY,
                   (dt_undo_data_t)hist,
                   dt_history_snapshot_undo_pop,
                   dt_history_snapshot_undo_lt_history_data_free);
    dt_undo_end_group(darktable.undo);
  }
}

void dt_history_delete_on_image(const dt_imgid_t imgid)
{
  if(dt_is_valid_imgid(imgid))
  {
    dt_history_delete_on_image_ext(imgid, TRUE, TRUE);
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_TAG_CHANGED);
  }
}

gboolean dt_history_load_and_apply(const dt_imgid_t imgid,
                                   gchar *filename,
                                   const gboolean history_only)
{
  if(!dt_is_valid_imgid(imgid))
    return FALSE;

  dt_lock_image(imgid);
  dt_image_t *img = dt_image_cache_get(imgid, 'w');
  if(img)
  {
    dt_undo_lt_history_t *hist = dt_history_snapshot_item_init();
    hist->imgid = imgid;
    dt_history_snapshot_undo_create(hist->imgid, &hist->before, &hist->before_history_end);

    if(dt_exif_xmp_read(img, filename, history_only))
    {
      dt_image_cache_write_release_info(img,
         // ugly but if not history_only => called from crawler - do not write the xmp
         history_only ? DT_IMAGE_CACHE_SAFE : DT_IMAGE_CACHE_RELAXED,
         "dt_history_load_and_apply");
      dt_unlock_image(imgid);
      return TRUE;
    }
    dt_history_snapshot_undo_create(hist->imgid, &hist->after, &hist->after_history_end);
    dt_undo_start_group(darktable.undo, DT_UNDO_LT_HISTORY);
    dt_undo_record(darktable.undo, NULL, DT_UNDO_LT_HISTORY, (dt_undo_data_t)hist,
                   dt_history_snapshot_undo_pop,
                   dt_history_snapshot_undo_lt_history_data_free);
    dt_undo_end_group(darktable.undo);

    dt_image_cache_write_release_info(img,
       // ugly but if not history_only => called from crawler - do not write the xmp
       history_only ? DT_IMAGE_CACHE_SAFE : DT_IMAGE_CACHE_RELAXED,
       "dt_history_load_and_apply");
    dt_mipmap_cache_remove(imgid);
    dt_image_update_final_size(imgid);
    dt_image_cache_set_change_timestamp(imgid);

    /* if current image in develop reload history. this must happen only
       after the image cache write lock taken above has been released:
       reloading re-enters dt_image_cache_get() for the same image (e.g. from
       a module's reload_defaults) and would otherwise deadlock. */
    if(dt_dev_is_current_image(darktable.develop, imgid))
      dt_dev_reload_history_items(darktable.develop);
  }
  dt_unlock_image(imgid);
  // signal that the mipmap need to be updated
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, imgid);
  return FALSE;
}

gboolean dt_history_load_and_apply_on_list(gchar *filename,
                                           const GList *list)
{
  dt_stop_backthumbs_crawler(FALSE);
  gboolean res = FALSE;
  dt_undo_start_group(darktable.undo, DT_UNDO_LT_HISTORY);
  for(GList *l = (GList *)list; l; l = g_list_next(l))
  {
    const dt_imgid_t imgid = GPOINTER_TO_INT(l->data);
    if(dt_history_load_and_apply(imgid, filename, TRUE))
      res = TRUE;
  }
  dt_undo_end_group(darktable.undo);
  dt_start_backthumbs_crawler();
  return res;
}

// returns the first history item with hist->module == module
static dt_dev_history_item_t *_search_history_by_module(dt_develop_t *dev,
                                                        const dt_iop_module_t *module)
{
  dt_dev_history_item_t *hist_mod = NULL;
  for(GList *history = dev->history; history; history = g_list_next(history))
  {
    dt_dev_history_item_t *hist = history->data;

    if(hist->module == module)
    {
      hist_mod = hist;
      break;
    }
  }
  return hist_mod;
}

// returns the module on modules_list that is equal to module
// used to check if module exists on the list
static dt_iop_module_t *_search_list_iop_by_module(GList *modules_list,
                                                   const dt_iop_module_t *module)
{
  dt_iop_module_t *mod_ret = NULL;
  for(GList *modules = modules_list; modules; modules = g_list_next(modules))
  {
    dt_iop_module_t *mod = modules->data;

    if(mod == module)
    {
      mod_ret = mod;
      break;
    }
  }
  return mod_ret;
}

// fills used with formid, if it is a group it recurs and fill all sub-forms
static void _fill_used_forms(GList *forms_list,
                             const dt_mask_id_t formid,
                             int *used,
                             const int nb,
                             const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return;
  // first, we search for the formid in used table
  for(int i = 0; i < nb; i++)
  {
    if(used[i] == NO_MASKID)
    {
      // we store the formid
      used[i] = formid;
      break;
    }
    if(used[i] == formid) break;
  }

  // if the form is a group, we iterate through the sub-forms
  dt_masks_form_t *form = dt_masks_get_from_id_ext(forms_list, formid);
  if(form && (form->type & DT_MASKS_GROUP))
  {
    for(GList *grpts = form->points; grpts; grpts = g_list_next(grpts))
    {
      dt_masks_point_group_t *grpt = grpts->data;
      // a marker's id names no form, and `used` has room for one id per form
      if(dt_masks_point_is_marker(grpt)) continue;
      _fill_used_forms(forms_list, grpt->formid, used, nb, depth + 1);
    }
  }
}

// dev_src is used only to copy masks, if no mask will be copied it can be null
// the module of dev_dest that merging mod_src replaces, NULL for a new
// instance. *searched tells whether it was found among the modules not yet
// used, which the merge then marks used; *missing that mod_src allows a single
// instance and dev_dest has none
static dt_iop_module_t *_merge_target(dt_develop_t *dev_dest,
                                      const dt_iop_module_t *mod_src,
                                      GList *modules_used,
                                      const gboolean append,
                                      gboolean *searched,
                                      gboolean *missing)
{
  *searched = FALSE;
  *missing = FALSE;

  // one-instance modules always replace the existing one
  if(mod_src->flags() & IOP_FLAGS_ONE_INSTANCE)
  {
    dt_iop_module_t *mod_replace =
      dt_iop_get_module_by_op_priority(dev_dest->iop, mod_src->op, -1);
    *missing = mod_replace == NULL;
    return mod_replace;
  }

  if(append && mod_src->enabled) return NULL;

  dt_iop_module_t *mod_same_name = NULL;
  dt_iop_module_t *mod_same_prio = NULL;
  dt_iop_module_t *mod_unused = NULL;
  dt_iop_module_t *mod_default = NULL;

  // we haven't found a module to replace check if there's a module
  // with the same (operation, multi_name) on dev->iop

  for(GList *modules_dest = dev_dest->iop;
      modules_dest;
      modules_dest = g_list_next(modules_dest))
  {
    dt_iop_module_t *mod_dest = modules_dest->data;

    // look for not yet used module
    if(strcmp(mod_src->op, mod_dest->op) == 0
       && _search_list_iop_by_module(modules_used, mod_dest) == NULL)
    {
      if(strcmp(mod_src->multi_name, mod_dest->multi_name) == 0)
      {
        mod_same_name = mod_dest;
      }
      else if(!mod_dest->multi_name_hand_edited
              && mod_src->multi_priority == mod_dest->multi_priority)
      {
        mod_same_prio = mod_dest;
      }
      else if(!mod_dest->enabled)
      {
        mod_unused = mod_dest;
      }
      else if(memcmp(mod_dest->params,
                     mod_dest->default_params,
                     mod_dest->params_size) == 0
              && memcmp(mod_dest->blend_params,
                        mod_dest->default_blendop_params,
                        sizeof(dt_develop_blend_params_t)) == 0)
      {
        mod_default = mod_dest;
      }
    }
  }

  // now select the destination module by order of preference:
  // - same name
  // - not enabled
  // - enabled but has default params
  // - same prio
  dt_iop_module_t *mod_dest =
    mod_same_name ? mod_same_name
    : (mod_unused ? mod_unused
       : (mod_default ? mod_default
          : (mod_same_prio ? mod_same_prio
             : NULL)));

  *searched = mod_dest != NULL;
  return mod_dest;
}

dt_iop_module_t *dt_history_merge_target(dt_develop_t *dev_dest,
                                         const dt_iop_module_t *mod_src,
                                         GList *modules_used,
                                         const gboolean append)
{
  gboolean searched, missing;
  return _merge_target(dev_dest, mod_src, modules_used, append, &searched, &missing);
}

gboolean dt_history_merge_module_into_history(dt_develop_t *dev_dest,
                                              dt_develop_t *dev_src,
                                              dt_iop_module_t *mod_src,
                                              GList **_modules_used,
                                              const gboolean append,
                                              const gboolean auto_init)
{
  gboolean module_added = TRUE;
  GList *modules_used = *_modules_used;
  dt_iop_module_t *module = NULL;

  char modsrc_multi_name[128] = { 0 };

  // use multi-name for match copied instance only for hand-edited names
  // for the multi-priority = 0 (first instance).

  g_strlcpy(modsrc_multi_name,
            dt_iop_get_instance_name(mod_src), sizeof(modsrc_multi_name));

  gboolean searched, missing;
  dt_iop_module_t *mod_replace =
    _merge_target(dev_dest, mod_src, modules_used, append, &searched, &missing);
  if(missing)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[dt_history_merge_module_into_history]"
             " can't find single instance module %s",
             mod_src->op);
    module_added = FALSE;
  }
  // we will replace this module
  if(searched) modules_used = g_list_append(modules_used, mod_replace);

  if(module_added)
  {
    // if we are creating a new instance, create a new module
    if(mod_replace == NULL)
    {
      dt_iop_module_t *base =
        dt_iop_get_module_by_op_priority(dev_dest->iop, mod_src->op, -1);

      module = dt_dev_module_duplicate_ext(dev_dest, base, FALSE);

      if(!module)
      {
        dt_print(DT_DEBUG_ALWAYS,
                 "[dt_history_merge_module_into_history]"
                 " can't load module %s", mod_src->op);
        module_added = FALSE;
      }
      else
      {
        dt_ioppr_resync_modules_order(dev_dest);

        // and record this module as we don't want to reuse it later
        modules_used = g_list_append(modules_used, module);
      }
    }
    else
    {
      module = mod_replace;
    }

    module->enabled = mod_src->enabled;

    if(!module->multi_name_hand_edited)
    {
      g_strlcpy(module->multi_name, mod_src->multi_name, sizeof(module->multi_name));
      module->multi_name_hand_edited = mod_src->multi_name_hand_edited;
    }

    if(auto_init)
    {
      module->params = NULL;
      module->params_size = 0;
    }
    else
      memcpy(module->params, mod_src->params, module->params_size);

    if(module->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
    {
      // a new instance starts from defaults, so only a replaced one can be locked
      const dt_develop_blend_params_t replaced = *module->blend_params;
      memcpy(module->blend_params, mod_src->blend_params,
             sizeof(dt_develop_blend_params_t));
      module->blend_params->mask_id = mod_src->blend_params->mask_id;
      dt_develop_blend_keep_locked_mask(module, module->blend_params, &replaced);
    }
  }

  // we have the module, we will use the source module iop_order
  // unless there's already a module with that order
  if(module_added && mod_replace == NULL)
  {
    dt_iop_module_t *module_duplicate = NULL;
    // check if there's a module with the same iop_order
    for(GList *modules_dest = dev_dest->iop;
        modules_dest;
        modules_dest = g_list_next(modules_dest))
    {
      dt_iop_module_t *mod = modules_dest->data;

      if(module_duplicate != NULL)
      {
        module_duplicate = mod;
        break;
      }
      if(mod->iop_order == mod_src->iop_order && mod != module)
      {
        module_duplicate = mod;
      }
    }

    // do some checking...
    if(mod_src->iop_order <= 0 || mod_src->iop_order == INT_MAX)
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_history_merge_module_into_history]"
               " invalid source module %s %s(%d)(%i)",
               mod_src->op, mod_src->multi_name,
               mod_src->iop_order, mod_src->multi_priority);

    if(module_duplicate
       && (module_duplicate->iop_order <= 0
           || module_duplicate->iop_order == INT_MAX))
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_history_merge_module_into_history]"
               " invalid duplicate module module %s %s(%d)(%i)",
               module_duplicate->op, module_duplicate->multi_name,
               module_duplicate->iop_order, module_duplicate->multi_priority);

    if(module->iop_order <= 0 || module->iop_order == INT_MAX)
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_history_merge_module_into_history]"
               " invalid iop_order for module %s %s(%d)(%i)",
               module->op, module->multi_name, module->iop_order,
               module->multi_priority);

    if(mod_replace != NULL)
      dev_dest->iop = g_list_sort(dev_dest->iop, dt_sort_iop_by_order);
  }

  // and we add it to history
  if(module_added)
  {
    // copy masks
    guint nbf = 0;
    int *forms_used_replace = NULL;

    // a locked mask kept its own group above, so the source's forms have no
    // use here, and one sharing an id with a locked form would replace it. A
    // NO_MASKS module's own shapes (mask_id) are not its mask, and always come
    const gboolean locked = dt_develop_blend_mask_locked(module->blend_params);
    if(dev_src && (mod_src->flags() & IOP_FLAGS_SUPPORTS_BLENDING))
    {
      const gboolean own_shapes = mod_src->flags() & IOP_FLAGS_NO_MASKS;
      const dt_mask_id_t roots[] = {
        !locked || own_shapes ? mod_src->blend_params->mask_id : NO_MASKID,
        !locked ? mod_src->blend_params->blend_mask_id : NO_MASKID };
      // we will copy only used forms
      // record the masks used by this module
      if(dt_is_valid_maskid(roots[0]) || dt_is_valid_maskid(roots[1]))
      {
        nbf = g_list_length(dev_src->forms);
        forms_used_replace = calloc(nbf, sizeof(int));
        for(size_t r = 0; r < G_N_ELEMENTS(roots) && forms_used_replace; r++)
          if(dt_is_valid_maskid(roots[r]))
            _fill_used_forms(dev_src->forms, roots[r], forms_used_replace, nbf, 0);

        // now copy masks
        for(int i = 0; i < nbf && forms_used_replace && forms_used_replace[i] > 0; i++)
        {
          dt_masks_form_t *form =
            dt_masks_get_from_id_ext(dev_src->forms, forms_used_replace[i]);
          if(form)
          {
            // check if the form already exists in dest image
            // if so we'll remove it, so it is replaced
            dt_masks_form_t *form_dest =
              dt_masks_get_from_id_ext(dev_dest->forms, forms_used_replace[i]);
            if(form_dest)
            {
              dev_dest->forms = g_list_remove(dev_dest->forms, form_dest);
              // and add it to allforms to cleanup
              dev_dest->allforms = g_list_append(dev_dest->allforms, form_dest);
            }

            // and add it to dest image
            dt_masks_form_t *form_new = dt_masks_dup_masks_form(form);
            dev_dest->forms = g_list_append(dev_dest->forms, form_new);
          }
          else
            dt_print(DT_DEBUG_ALWAYS,
                     "[dt_history_merge_module_into_history]"
                     " form %i not found in source image",
                     forms_used_replace[i]);
        }
      }
    }

    /* only the masks variant snapshots dev_dest->forms into the item, and
       only such an item writes forms (dt_dev_write_history_ext()). `nbf`
       counts forms copied from a source image, and a style has none
       (dev_src == NULL); yet dt_styles_apply_style_item() adds the forms a
       style item carries to dev_dest->forms, or migrates its blend_params
       (dt_develop_blend_params_read()), which synthesizes a form for a
       parametric or raster mask. So the masks variant is also
       taken when the module's mask_id resolves in dev_dest->forms, or the
       mask would be lost on the next load: the destination's forms, as the
       form may have been made here */
    const gboolean module_owns_a_form =
      dt_masks_module_mask_in_forms(module, dev_dest->forms);

    if((nbf > 0 && forms_used_replace[0] > 0) || module_owns_a_form)
      dt_dev_add_masks_history_item_ext(dev_dest, module, FALSE, TRUE);
    else
      dt_dev_add_history_item_ext(dev_dest, module, FALSE, TRUE);

    if(mod_replace == NULL)
    {
      dt_ioppr_resync_modules_order(dev_dest);
    }

    dt_dev_pop_history_items_ext(dev_dest, dev_dest->history_end);

    if(forms_used_replace) free(forms_used_replace);
  }

  *_modules_used = modules_used;

  return module_added;
}

// can any module of the image end up with a locked mask? Read straight from
// the stored blend params of the history items up to history_end, which is
// where a lock can come from: only the current blend version carries one
// (dt_develop_blend_legacy_params_ext clears it on every conversion). A
// superset of the locked modules, as an item can be overridden by a later
// unlocked one, so it only decides whether the full load below is needed
static gboolean _history_may_hold_locked_mask(const dt_imgid_t imgid)
{
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT blendop_params"
                              " FROM main.history"
                              " WHERE imgid = ?1"
                              "   AND blendop_version = ?2"
                              "   AND num < (SELECT history_end FROM main.images WHERE id = ?1)",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dt_develop_blend_version());

  gboolean locked = FALSE;
  while(!locked && sqlite3_step(stmt) == SQLITE_ROW)
  {
    const char *blob = sqlite3_column_blob(stmt, 0);
    if(!blob || sqlite3_column_bytes(stmt, 0) != sizeof(dt_develop_blend_params_t))
      continue;
    uint32_t mask_lock = 0;
    memcpy(&mask_lock, blob + offsetof(dt_develop_blend_params_t, mask_lock),
           sizeof(mask_lock));
    locked = mask_lock != 0;
  }
  sqlite3_finalize(stmt);
  return locked;
}

// overwrite paste deletes the destination's whole history before pasting, so
// the lock is gone before dt_history_merge_module_into_history could honor it.
// Loaded here beforehand, NULL when nothing on the image is locked
static dt_develop_t *_locked_masks_load(const dt_imgid_t imgid)
{
  // loading every module and replaying the history is what a paste of many
  // images cannot afford per image, and almost none of them has a lock
  if(!_history_may_hold_locked_mask(imgid)) return NULL;

  dt_develop_t *dev = g_malloc0(sizeof(dt_develop_t));
  dt_dev_init(dev, FALSE);
  dev->iop = dt_iop_load_modules_ext(dev, TRUE);
  dev->image_storage.id = imgid;
  dt_dev_read_history_ext(dev, imgid, TRUE);
  dt_dev_pop_history_items_ext(dev, dev->history_end);

  for(const GList *l = dev->iop; l; l = g_list_next(l))
  {
    const dt_iop_module_t *mod = l->data;
    if((mod->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
       && dt_develop_blend_mask_locked(mod->blend_params))
      return dev;
  }

  dt_dev_cleanup(dev);
  g_free(dev);
  return NULL;
}

// puts the locked masks of dev_locked back onto dev_dest after an overwrite
// paste, with the same outcome as pasting onto a locked module in merge mode:
// a pasted module keeps its pasted params, blend mode and opacity, one that was
// not pasted is reset (see _commit_reset_blend_params in imageop.c), and
// either way the mask and its shapes are the ones it had before
static void _locked_masks_restore(dt_develop_t *dev_dest,
                                  dt_develop_t *dev_locked,
                                  GList *pasted)
{
  GList *locked = NULL;
  for(GList *l = dev_locked->iop; l; l = g_list_next(l))
  {
    dt_iop_module_t *mod = l->data;
    if((mod->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
       && dt_develop_blend_mask_locked(mod->blend_params))
      locked = g_list_append(locked, mod);
  }

  dt_ioppr_update_for_modules(dev_dest, locked, FALSE);

  // its own list: every pasted module is in `pasted`, and the merge would
  // then pass over the very instance it has to land on
  GList *used = NULL;
  for(GList *l = locked; l; l = g_list_next(l))
  {
    dt_iop_module_t *mod = l->data;
    dt_iop_module_t *dest =
      dt_iop_get_module_by_op_priority(dev_dest->iop, mod->op, mod->multi_priority);
    const gboolean was_pasted = dest && g_list_find(pasted, dest);

    dt_develop_blend_params_t blend = was_pasted
      ? *dest->blend_params : *mod->default_blendop_params;
    if(mod->params && mod->params_size)
      memcpy(mod->params, was_pasted ? dest->params : mod->default_params,
             mod->params_size);
    if(was_pasted) mod->enabled = dest->enabled;
    // the merge looks for its target by name first: a name the paste brought
    // along would otherwise send it off to create another instance
    if(dest)
    {
      dt_strlcpy_fixed_to_fixed(mod->multi_name, sizeof(mod->multi_name),
                                dest->multi_name, sizeof(dest->multi_name));
      mod->multi_name_hand_edited = dest->multi_name_hand_edited;
    }
    dt_develop_blend_keep_locked_mask(mod, &blend, mod->blend_params);
    // merged unlocked, so the merge copies its shapes over; locked below
    blend.mask_lock = 0;
    *mod->blend_params = blend;

    dt_history_merge_module_into_history(dev_dest, dev_locked, mod, &used, FALSE, FALSE);

    dt_dev_history_item_t *hist =
      g_list_nth_data(dev_dest->history, dev_dest->history_end - 1);
    if(hist && hist->module && dt_iop_module_is(hist->module, mod->op))
    {
      hist->blend_params->mask_lock = 1;
      hist->module->blend_params->mask_lock = 1;
    }
  }

  dt_ioppr_update_for_modules(dev_dest, locked, FALSE);

  g_list_free(used);
  g_list_free(locked);
}

// until an image is decoded, its type comes from its extension
// (dt_imageio_get_type_from_extension()), which leaves a DNG untyped and
// marks a GoPro raw as LDR; EXIF only adds HDR for a float raw DNG
static gboolean _is_raw(const int flags, const char *filename)
{
  const char *ext = filename ? strrchr(filename, '.') : NULL;
  const gboolean dng = ext && !g_ascii_strcasecmp(ext, ".dng");
  const gboolean gpr = ext && !g_ascii_strcasecmp(ext, ".gpr");
  return (flags & (DT_IMAGE_RAW | DT_IMAGE_S_RAW))
    || (dng && !(flags & DT_IMAGE_LDR))
    || gpr;
}

// raw multipliers, as white balance stores them, are only valid for the
// sensor they were set on; on non-raws they are plain RGB gains. Read from
// the database rather than the image cache: the copied source may have been
// removed since, and the cache leaves a removed image's entry locked.
// Images without camera maker and model share a camera_id, so they never
// match.
static gboolean _input_specific_copy_allowed(const dt_imgid_t imgid,
                                             const dt_imgid_t dest_imgid)
{
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT src.flags, src.filename, dest.flags, dest.filename,"
                              "       src.camera_id = dest.camera_id"
                              "       AND cm.maker != '' AND cm.model != ''"
                              " FROM main.images AS src"
                              " JOIN main.images AS dest ON dest.id = ?2"
                              " LEFT JOIN main.cameras AS cm ON cm.id = src.camera_id"
                              " WHERE src.id = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dest_imgid);

  gboolean is_allowed = FALSE;
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const gboolean src_is_raw = _is_raw(sqlite3_column_int(stmt, 0),
                                        (const char *)sqlite3_column_text(stmt, 1));
    const gboolean dest_is_raw = _is_raw(sqlite3_column_int(stmt, 2),
                                         (const char *)sqlite3_column_text(stmt, 3));
    const gboolean is_same_camera_model = sqlite3_column_int(stmt, 4);
    is_allowed = src_is_raw == dest_is_raw && (!src_is_raw || is_same_camera_model);
  }
  sqlite3_finalize(stmt);
  return is_allowed;
}

static gboolean _is_geometry_reset_on_copy(const char *op)
{
  return op
         && (g_strcmp0(op, "crop") == 0
             || g_strcmp0(op, "clipping") == 0
             || g_strcmp0(op, "ashift") == 0
             || g_strcmp0(op, "flip") == 0);
}

typedef enum _geom_slot_t
{
  GEOM_SLOT_CROP = 0,
  GEOM_SLOT_FLIP = 1,
  GEOM_SLOT_ASHIFT = 2,
  GEOM_SLOT_CLIPPING = 3,
  GEOM_SLOT_COUNT = 4
} _geom_slot_t;

typedef struct _geom_saved_item_t
{
  gboolean present;
  int module_version;
  int enabled;
  void *params;
  int params_size;
  void *blendop_params;
  int blendop_params_size;
  int blendop_version;
} _geom_saved_item_t;

typedef struct _geom_snapshot_t
{
  _geom_saved_item_t items[GEOM_SLOT_COUNT];
  gboolean has_any;
} _geom_snapshot_t;

static int _geom_slot_index(const char *op)
{
  if(!op) return -1;
  if(g_strcmp0(op, "crop") == 0)     return GEOM_SLOT_CROP;
  if(g_strcmp0(op, "flip") == 0)     return GEOM_SLOT_FLIP;
  if(g_strcmp0(op, "ashift") == 0)   return GEOM_SLOT_ASHIFT;
  if(g_strcmp0(op, "clipping") == 0) return GEOM_SLOT_CLIPPING;
  return -1;
}

static void _free_geom_snapshot(_geom_snapshot_t *snap)
{
  if(!snap) return;
  for(int i = 0; i < GEOM_SLOT_COUNT; i++)
  {
    g_free(snap->items[i].params);
    g_free(snap->items[i].blendop_params);
  }
  memset(snap, 0, sizeof(*snap));
}

static void _snapshot_dest_custom_geometry(const dt_imgid_t src_imgid,
                                           const dt_imgid_t dest_imgid,
                                           _geom_snapshot_t *snap)
{
  memset(snap, 0, sizeof(*snap));
  if(!dt_is_valid_imgid(dest_imgid)) return;

  sqlite3_stmt *stmt = NULL;
  gboolean same_source_file = FALSE;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT 1 FROM main.images AS s JOIN main.images AS d ON s.film_id = d.film_id AND s.filename = d.filename "
     "WHERE s.id = ?1 AND d.id = ?2 LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, src_imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dest_imgid);
  same_source_file = (sqlite3_step(stmt) == SQLITE_ROW);
  sqlite3_finalize(stmt);

  const dt_image_t *dimg = dt_image_cache_get(dest_imgid, 'r');
  const dt_image_orientation_t base_orient = dimg ? dt_image_orientation(dimg) : ORIENTATION_NONE;
  dt_image_cache_read_release(dimg);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT h.module, h.operation, h.op_params, h.enabled, h.blendop_params, h.blendop_version "
     "FROM main.history AS h JOIN main.images AS i ON i.id = h.imgid "
     "WHERE h.imgid = ?1 AND h.num < IFNULL(i.history_end, 0) "
     "  AND h.operation IN ('crop', 'clipping', 'ashift', 'flip') "
     "ORDER BY h.num ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);

  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const int mod_ver = sqlite3_column_int(stmt, 0);
    const char *op = (const char *)sqlite3_column_text(stmt, 1);
    const void *pblob = sqlite3_column_blob(stmt, 2);
    const int pbytes = sqlite3_column_bytes(stmt, 2);
    const int enabled = sqlite3_column_int(stmt, 3);
    const void *bblob = sqlite3_column_blob(stmt, 4);
    const int bbytes = sqlite3_column_bytes(stmt, 4);
    const int bver = sqlite3_column_int(stmt, 5);

    const int slot = _geom_slot_index(op);
    if(slot < 0 || !pblob || pbytes <= 0) continue;

    gboolean is_custom = FALSE;
    if(slot == GEOM_SLOT_CROP && enabled && pbytes >= (int)(4 * sizeof(float)))
    {
      const float *f = (const float *)pblob;
      is_custom = (f[0] > 1e-4f || f[1] > 1e-4f || f[2] < 0.9999f || f[3] < 0.9999f);
    }
    else if(slot == GEOM_SLOT_FLIP && enabled && pbytes >= (int)sizeof(dt_image_orientation_t))
    {
      const dt_image_orientation_t fo = *(const dt_image_orientation_t *)pblob;
      is_custom = same_source_file || (fo != ORIENTATION_NULL && fo != base_orient);
    }
    else if(slot == GEOM_SLOT_ASHIFT && enabled && pbytes >= (int)(4 * sizeof(float)))
    {
      const float *f = (const float *)pblob;
      is_custom = (fabsf(f[0]) > 1e-4f || fabsf(f[1]) > 1e-4f
                   || fabsf(f[2]) > 1e-4f || fabsf(f[3]) > 1e-4f);
    }
    else if(slot == GEOM_SLOT_CLIPPING && enabled && same_source_file)
    {
      is_custom = TRUE;
    }

    _geom_saved_item_t *it = &snap->items[slot];
    g_free(it->params);
    g_free(it->blendop_params);
    memset(it, 0, sizeof(*it));
    if(is_custom)
    {
      it->present = TRUE;
      it->module_version = mod_ver;
      it->enabled = enabled;
      it->params_size = pbytes;
      it->params = g_malloc((gsize)pbytes);
      memcpy(it->params, pblob, (size_t)pbytes);
      if(bblob && bbytes > 0)
      {
        it->blendop_params_size = bbytes;
        it->blendop_params = g_malloc((gsize)bbytes);
        memcpy(it->blendop_params, bblob, (size_t)bbytes);
        it->blendop_version = bver;
      }
      snap->has_any = TRUE;
    }
  }
  sqlite3_finalize(stmt);
}

static void _apply_geom_item_to_history_entry(dt_dev_history_item_t *hist,
                                              const _geom_saved_item_t *it)
{
  if(!hist || !hist->module || !it || !it->present) return;
  if(hist->module->params_size == it->params_size && hist->params && it->params)
    memcpy(hist->params, it->params, (size_t)it->params_size);
  if(hist->blend_params && it->blendop_params
     && it->blendop_params_size == (int)sizeof(dt_develop_blend_params_t))
    memcpy(hist->blend_params, it->blendop_params, sizeof(dt_develop_blend_params_t));
  hist->enabled = it->enabled;
}

static void _append_geom_snapshot_to_dev(dt_develop_t *dev_dest,
                                         const _geom_snapshot_t *snap,
                                         const gboolean touched[GEOM_SLOT_COUNT])
{
  if(!dev_dest || !snap || !snap->has_any) return;
  static const char *slot_ops[GEOM_SLOT_COUNT] = { "crop", "flip", "ashift", "clipping" };
  for(int s = 0; s < GEOM_SLOT_COUNT; s++)
  {
    if(!snap->items[s].present || (touched && touched[s])) continue;
    dt_iop_module_t *mod = dt_iop_get_module_from_list(dev_dest->iop, slot_ops[s]);
    if(!mod) continue;
    const _geom_saved_item_t *it = &snap->items[s];
    if(mod->params_size != it->params_size) continue;

    dt_dev_history_item_t *hist = malloc(sizeof(dt_dev_history_item_t));
    if(!hist) continue;
    hist->module = mod;
    hist->enabled = it->enabled;
    hist->iop_order = mod->iop_order;
    hist->multi_priority = mod->multi_priority;
    g_strlcpy(hist->op_name, mod->op, sizeof(hist->op_name));
    g_strlcpy(hist->multi_name, mod->multi_name, sizeof(hist->multi_name));
    hist->multi_name_hand_edited = mod->multi_name_hand_edited;
    hist->forms = NULL;
    hist->num = dev_dest->history_end;
    hist->params = malloc((size_t)mod->params_size);
    memcpy(hist->params, it->params, (size_t)mod->params_size);
    hist->blend_params = malloc(sizeof(dt_develop_blend_params_t));
    if(it->blendop_params && it->blendop_params_size == (int)sizeof(dt_develop_blend_params_t))
      memcpy(hist->blend_params, it->blendop_params, sizeof(dt_develop_blend_params_t));
    else if(mod->default_blendop_params)
      memcpy(hist->blend_params, mod->default_blendop_params, sizeof(dt_develop_blend_params_t));
    else
      memset(hist->blend_params, 0, sizeof(dt_develop_blend_params_t));

    dev_dest->history = g_list_append(dev_dest->history, hist);
    dev_dest->history_end++;
  }
}

static void _reset_geometry_params_to_default(dt_iop_module_t *mod,
                                              void *params,
                                              dt_develop_blend_params_t *blend_params)
{
  if(!mod) return;
  /* Ensure usercrop is full-frame [0,0,1,1] before reload_defaults(), since
   * temporary dt_develop_t instances in history copy do not load the full image cache. */
  if(mod->dev
     && (mod->dev->image_storage.usercrop[2] <= mod->dev->image_storage.usercrop[0]
         || mod->dev->image_storage.usercrop[3] <= mod->dev->image_storage.usercrop[1]))
  {
    mod->dev->image_storage.usercrop[0] = 0.0f;
    mod->dev->image_storage.usercrop[1] = 0.0f;
    mod->dev->image_storage.usercrop[2] = 1.0f;
    mod->dev->image_storage.usercrop[3] = 1.0f;
  }
  if(mod->reload_defaults)
    mod->reload_defaults(mod);
  if(params && mod->default_params && mod->params_size > 0)
    memcpy(params, mod->default_params, mod->params_size);
  if(blend_params && mod->default_blendop_params)
    memcpy(blend_params, mod->default_blendop_params, sizeof(dt_develop_blend_params_t));
}

static gboolean _skip_copy(const int flags,
                           const dt_imgid_t imgid,
                           const dt_imgid_t dest_imgid)
{
  return dt_history_module_skip_copy(flags)
    || ((flags & IOP_FLAGS_INPUT_SPECIFIC_COPY)
        && !_input_specific_copy_allowed(imgid, dest_imgid));
}

static gboolean _history_copy_and_paste_on_image_merge(const dt_imgid_t imgid,
                                                       const dt_imgid_t dest_imgid,
                                                       GList *ops,
                                                       const GList *selparts,
                                                       const gboolean copy_iop_order,
                                                       const gboolean copy_full,
                                                       dt_develop_t *dev_locked,
                                                       const _geom_snapshot_t *ext_geom_snap)
{
  GList *modules_used = NULL;

  _geom_snapshot_t local_snap = { 0 };
  const _geom_snapshot_t *geom_snap = ext_geom_snap;
  if(!geom_snap && imgid != dest_imgid && !copy_full)
  {
    _snapshot_dest_custom_geometry(imgid, dest_imgid, &local_snap);
    geom_snap = &local_snap;
  }

  dt_develop_t _dev_src = { 0 };
  dt_develop_t _dev_dest = { 0 };

  dt_develop_t *dev_src = &_dev_src;
  dt_develop_t *dev_dest = &_dev_dest;

  // we will do the copy/paste on memory so we can deal with masks
  dt_dev_init(dev_src, FALSE);
  dt_dev_init(dev_dest, FALSE);

  dev_src->iop = dt_iop_load_modules_ext(dev_src, TRUE);
  dev_dest->iop = dt_iop_load_modules_ext(dev_dest, TRUE);

  dt_dev_read_history_ext(dev_src, imgid, TRUE);

  // This prepends the default modules and converts just in case it's an empty history
  dt_dev_read_history_ext(dev_dest, dest_imgid, TRUE);

  dt_ioppr_check_iop_order(dev_src, imgid,
                           "_history_copy_and_paste_on_image_merge ");
  dt_ioppr_check_iop_order(dev_dest, dest_imgid,
                           "_history_copy_and_paste_on_image_merge ");

  dt_dev_pop_history_items_ext(dev_src, dev_src->history_end);
  dt_dev_pop_history_items_ext(dev_dest, dev_dest->history_end);

  dt_ioppr_check_iop_order(dev_src, imgid,
                           "_history_copy_and_paste_on_image_merge 1");
  dt_ioppr_check_iop_order(dev_dest, dest_imgid,
                           "_history_copy_and_paste_on_image_merge 1");

  GList *mod_list = NULL;
  GList *autoinit_list = NULL;
  GList *selpart_list = NULL;
  gboolean has_selparts = FALSE;

  for(const GList *sp = selparts; sp; sp = g_list_next(sp))
  {
    const dt_history_sel_part_t *part = (const dt_history_sel_part_t *)sp->data;
    if(part && part->special == DT_HIST_SPECIAL_NONE)
    {
      has_selparts = TRUE;
      break;
    }
  }

  if(has_selparts)
  {
    for(const GList *sp = selparts; sp; sp = g_list_next(sp))
    {
      const dt_history_sel_part_t *part = (const dt_history_sel_part_t *)sp->data;
      if(!part || part->special != DT_HIST_SPECIAL_NONE)
        continue;

      const dt_dev_history_item_t *hist = NULL;
      if(part->num >= 0)
      {
        const dt_dev_history_item_t *cand = g_list_nth_data(dev_src->history, part->num);
        if(cand && cand->module && g_strcmp0(cand->module->op, part->op) == 0)
          hist = cand;
      }
      if(!hist)
      {
        const int end = MIN(dev_src->history_end, (int)g_list_length(dev_src->history));
        for(int idx = end - 1; idx >= 0; idx--)
        {
          const dt_dev_history_item_t *cand = g_list_nth_data(dev_src->history, idx);
          if(cand && cand->module
             && g_strcmp0(cand->module->op, part->op) == 0
             && cand->module->multi_priority == part->multi_priority)
          {
            hist = cand;
            break;
          }
        }
      }

      if(hist && hist->module && !dt_iop_is_hidden(hist->module))
      {
        mod_list = g_list_append(mod_list, hist->module);
        autoinit_list = g_list_append(autoinit_list, (gpointer)hist);
        selpart_list = g_list_append(selpart_list, (gpointer)part);
      }
    }
  }
  else if(ops)
  {
    dt_print(DT_DEBUG_IOPORDER,
             "[history_copy_and_paste_on_image_merge] selected modules");
    // copy only selected history entries
    for(const GList *l = g_list_last(ops); l; l = g_list_previous(l))
    {
      const int num = GPOINTER_TO_INT(l->data);
      const gboolean autoinit = (num < 0);

      const dt_dev_history_item_t *hist = g_list_nth_data(dev_src->history, abs(num));

      // check if we have a change for the same module & same instance in the
      // following of the list. If so, we want to skip this history as we will
      // apply another history for the same module but with possibly different
      // parameters.

      gboolean same_instance_following = FALSE;

      for(const GList *p = ops; p && p != l; p = g_list_next(p))
      {
        const int pnum = GPOINTER_TO_INT(p->data);
        const dt_dev_history_item_t *phist = g_list_nth_data(dev_src->history, abs(pnum));

        if(!phist || !phist->module)
          continue;
        if(!strcmp(hist->module->op, phist->module->op)
           && hist->module->multi_priority == phist->module->multi_priority)
        {
          same_instance_following = TRUE;
          break;
        }
      }

      if(hist && !same_instance_following)
      {
        if(!dt_iop_is_hidden(hist->module))
        {
          dt_print(DT_DEBUG_IOPORDER, "  module %20s, multiprio %i, num %d",
                   hist->module->op, hist->module->multi_priority, num);

          // make sure we use the proper params/blend as the module is set with the
          // last version of this module.
          memcpy(hist->module->params, hist->params,
                 hist->module->params_size);
          memcpy(hist->module->blend_params, hist->blend_params,
                 sizeof(dt_develop_blend_params_t));

          mod_list = g_list_prepend(mod_list, hist->module);
          autoinit_list = g_list_prepend(autoinit_list, GINT_TO_POINTER(autoinit));
        }
      }
    }
  }
  else
  {
    dt_print(DT_DEBUG_IOPORDER, "[history_copy_and_paste_on_image_merge] all modules");
    // we will copy all modules
    for(GList *modules_src = dev_src->iop;
        modules_src;
        modules_src = g_list_next(modules_src))
    {
      dt_iop_module_t *mod_src = modules_src->data;

      // copy from history only if
      if((_search_history_by_module(dev_src, mod_src) != NULL)
         // module is in history of source image
         && !(mod_src->default_enabled && mod_src->enabled
              && !memcmp(mod_src->params, mod_src->default_params, mod_src->params_size)
              // it's not a enabled by default module with unmodified settings
              && !dt_iop_is_hidden(mod_src))
         && (copy_full || !_skip_copy(mod_src->flags(), imgid, dest_imgid))
        )
      {
        const gboolean autoinit = FALSE;

        mod_list = g_list_prepend(mod_list, mod_src);
        autoinit_list = g_list_prepend(autoinit_list, GINT_TO_POINTER(autoinit));
      }
    }
  }

  // list were built in reverse order when using ops/full-copy, so un-reverse them
  if(!has_selparts)
  {
    mod_list = g_list_reverse(mod_list);
    autoinit_list = g_list_reverse(autoinit_list);
  }

  // update iop-order list to have entries for the new modules
  if(!copy_iop_order)
    dt_ioppr_update_for_modules(dev_dest, mod_list, FALSE);

  GList *ai = autoinit_list;
  GList *spl = selpart_list;
  gboolean touched_geom[GEOM_SLOT_COUNT] = { FALSE, FALSE, FALSE, FALSE };

  for(GList *l = mod_list; l; l = g_list_next(l))
  {
    dt_iop_module_t *mod = l->data;

    if(has_selparts)
    {
      const dt_dev_history_item_t *hist = (const dt_dev_history_item_t *)ai->data;
      const dt_history_sel_part_t *part = (const dt_history_sel_part_t *)spl->data;
      const int slot = _geom_slot_index(mod->op);
      if(slot >= 0) touched_geom[slot] = TRUE;

      dt_iop_module_t *dest_mod = dt_history_merge_target(dev_dest, mod, modules_used, FALSE);
      if(!dest_mod)
        dest_mod = dt_iop_get_module_by_op_priority(dev_dest->iop, mod->op, -1);

      const size_t psize = (size_t)mod->params_size;
      uint8_t *default_buf = psize > 0 ? g_malloc0(psize) : NULL;
      uint8_t *merged_buf  = psize > 0 ? g_malloc0(psize) : NULL;

      if(psize > 0)
      {
        if(_is_geometry_reset_on_copy(mod->op))
          _reset_geometry_params_to_default(mod, default_buf, NULL);
        else if(mod->default_params)
          memcpy(default_buf, mod->default_params, psize);

        if(dest_mod && dest_mod->params && (size_t)dest_mod->params_size == psize)
          memcpy(merged_buf, dest_mod->params, psize);
        else
          memcpy(merged_buf, default_buf, psize);

        if(part->full_params && part->n_spans == 0)
        {
          memcpy(merged_buf, part->full_autoinit ? default_buf : hist->params, psize);
          mod->enabled = part->full_autoinit ? TRUE : hist->enabled;
        }
        else
        {
          gboolean any_copy_span = FALSE;
          for(guint s = 0; s < part->n_spans; s++)
          {
            const dt_history_byte_span_t sp = part->spans[s];
            if((size_t)sp.offset >= psize || sp.size == 0) continue;
            const size_t copy_len = MIN((size_t)sp.size, psize - (size_t)sp.offset);
            const uint8_t *src_ptr = (const uint8_t *)(sp.autoinit ? default_buf : hist->params);
            memcpy(merged_buf + sp.offset, src_ptr + sp.offset, copy_len);
            if(!sp.autoinit) any_copy_span = TRUE;
          }
          if(any_copy_span)
            mod->enabled = hist->enabled || (dest_mod && dest_mod->enabled) || !part->full_params;
          else
            mod->enabled = dest_mod ? dest_mod->enabled : TRUE;
        }
        memcpy(mod->params, merged_buf, psize);
      }
      g_free(default_buf);
      g_free(merged_buf);

      if(part->include_mask)
      {
        if(mod->blend_params && hist->blend_params)
          memcpy(mod->blend_params, hist->blend_params, sizeof(dt_develop_blend_params_t));
        dt_history_merge_module_into_history
          (dev_dest, dev_src, mod, &modules_used, FALSE, FALSE);
      }
      else
      {
        if(mod->blend_params)
        {
          if(dest_mod && dest_mod->blend_params)
            memcpy(mod->blend_params, dest_mod->blend_params, sizeof(dt_develop_blend_params_t));
          else if(mod->default_blendop_params)
            memcpy(mod->blend_params, mod->default_blendop_params, sizeof(dt_develop_blend_params_t));
        }
        dt_history_merge_module_into_history
          (dev_dest, NULL, mod, &modules_used, FALSE, FALSE);
      }

      ai = g_list_next(ai);
      spl = g_list_next(spl);
      continue;
    }

    const gboolean autoinit = GPOINTER_TO_INT(ai->data);

    /* Preserve destination image's custom framing/rotation/perspective (e.g. film-strip split frames)
     * when pasting edits from another frame; otherwise reset geometry tools to blank defaults. */
    if(imgid != dest_imgid && !copy_full && _is_geometry_reset_on_copy(mod->op))
    {
      const int slot = _geom_slot_index(mod->op);
      if(geom_snap && slot >= 0 && geom_snap->items[slot].present)
      {
        if(!ext_geom_snap)
        {
          touched_geom[slot] = TRUE;
          ai = g_list_next(ai);
          continue;
        }
        /* In overwrite-with-ops mode, dest history was deleted before merge, so restore dest's saved item */
        const _geom_saved_item_t *it = &geom_snap->items[slot];
        if(it->params && mod->params_size == it->params_size)
        {
          memcpy(mod->params, it->params, (size_t)it->params_size);
          mod->enabled = it->enabled;
          if(mod->blend_params && it->blendop_params
             && it->blendop_params_size == (int)sizeof(dt_develop_blend_params_t))
            memcpy(mod->blend_params, it->blendop_params, sizeof(dt_develop_blend_params_t));
          touched_geom[slot] = TRUE;
        }
        else
          _reset_geometry_params_to_default(mod, mod->params, mod->blend_params);
      }
      else
      {
        _reset_geometry_params_to_default(mod, mod->params, mod->blend_params);
      }
    }

    dt_history_merge_module_into_history
      (dev_dest, dev_src, mod, &modules_used, FALSE, autoinit);
    ai = g_list_next(ai);
  }

  if(ext_geom_snap && ext_geom_snap->has_any)
    _append_geom_snapshot_to_dev(dev_dest, ext_geom_snap, touched_geom);

  // update iop-order list to have entries for the new modules
  if(!copy_iop_order)
    dt_ioppr_update_for_modules(dev_dest, mod_list, FALSE);

  dt_ioppr_check_iop_order(dev_dest, dest_imgid,
                           "_history_copy_and_paste_on_image_merge 2");

  if(dev_locked) _locked_masks_restore(dev_dest, dev_locked, modules_used);

  // write history and forms to db
  dt_dev_write_history_ext(dev_dest, dest_imgid);

  dt_dev_cleanup(dev_src);
  dt_dev_cleanup(dev_dest);

  _free_geom_snapshot(&local_snap);
  g_list_free(mod_list);
  g_list_free(modules_used);
  g_list_free(autoinit_list);
  g_list_free(selpart_list);

  return FALSE;
}

static gboolean _history_copy_and_paste_on_image_overwrite(const dt_imgid_t imgid,
                                                           const dt_imgid_t dest_imgid,
                                                           GList *ops,
                                                           const GList *selparts,
                                                           const gboolean copy_iop_order,
                                                           const gboolean copy_full)
{
  sqlite3_stmt *stmt;

  dt_develop_t *dev_locked = _locked_masks_load(dest_imgid);

  _geom_snapshot_t geom_snap = { 0 };
  if(imgid != dest_imgid && !copy_full)
    _snapshot_dest_custom_geometry(imgid, dest_imgid, &geom_snap);

  // replace history stack
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.history WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // and shapes
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.masks_history WHERE imgid = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "UPDATE main.images"
                              " SET history_end = 0, aspect_ratio = 0.0"
                              " WHERE id = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // the user wants an exact duplicate of the history, so just copy the db
  if(!ops && !selparts)
  {
    // let's build the list of IOP to not copy
    gchar *skip_modules = NULL;

    if(!copy_full)
    {
      for(GList *modules = darktable.iop; modules; modules = g_list_next(modules))
      {
        dt_iop_module_so_t *module = modules->data;

        if(_skip_copy(module->flags(), imgid, dest_imgid))
        {
          if(skip_modules)
            dt_util_str_cat(&skip_modules, ",");

          dt_util_str_cat(&skip_modules, "'%s'", module->op);
        }
      }
    }

    if(!skip_modules)
      skip_modules = g_strdup("'@'");

    // clang-format off
    gchar *query = g_strdup_printf
      ("INSERT INTO main.history "
       "            (imgid, num, module, operation, op_params, enabled, blendop_params,"
       "             blendop_version, multi_priority, multi_name, multi_name_hand_edited)"
       " SELECT ?1, num, module, operation, op_params, enabled, blendop_params,"
       "        blendop_version, multi_priority, multi_name, multi_name_hand_edited"
       " FROM main.history"
       " WHERE imgid=?2"
       "       AND operation NOT IN (%s)"
       " ORDER BY num", skip_modules);
    // clang-format on

    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db), query, -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    g_free(query);

    // clang-format off
    query = g_strdup_printf
      ("INSERT INTO main.masks_history "
       "           (imgid, num, formid, form, name, version, points, points_count, source)"
       " SELECT ?1, num, formid, form, name, version, points, points_count, source "
       "  FROM main.masks_history"
       "  WHERE imgid = ?2"
       "    AND num NOT IN (SELECT num FROM history WHERE imgid=?2 AND OPERATION IN (%s))",
       skip_modules);
    // clang-format on

    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db), query, -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    g_free(skip_modules);

    int history_end = 0;
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "SELECT history_end FROM main.images WHERE id = ?1",
                                -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW)
    {
      if(sqlite3_column_type(stmt, 0) != SQLITE_NULL)
        history_end = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);

    dt_image_set_history_end(dest_imgid, history_end);

    // copy the module order

    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "INSERT OR REPLACE INTO main.module_order (imgid, iop_list, version)"
       " SELECT ?2, iop_list, version"
       "   FROM main.module_order"
       "   WHERE imgid = ?1",
       -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dest_imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    // it is possible the source image has no hash yet. make sure this is copied too

    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "DELETE FROM main.history_hash WHERE imgid = ?1",
                                -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    // and finally copy the history hash, except mipmap hash

    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "INSERT INTO main.history_hash"
                                "    (imgid, basic_hash, auto_hash, current_hash)"
                                " SELECT ?2, basic_hash, auto_hash, current_hash"
                                "   FROM main.history_hash "
                                "   WHERE imgid = ?1",
                                -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dest_imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    gboolean has_geom_reset = FALSE;
    if(imgid != dest_imgid && !copy_full)
    {
      DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                  "SELECT 1 FROM main.history"
                                  " WHERE imgid = ?1"
                                  "   AND operation IN ('crop', 'clipping', 'ashift', 'flip')"
                                  " LIMIT 1",
                                  -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
      has_geom_reset = (sqlite3_step(stmt) == SQLITE_ROW);
      sqlite3_finalize(stmt);
    }

    if(dev_locked || has_geom_reset || geom_snap.has_any)
    {
      // Load copied history so we can preserve destination split crop/flip/perspective
      // or reset geometry module parameters to blank defaults (keeping them enabled).
      dt_develop_t _dev_dest = { 0 };
      dt_develop_t *dev_dest = &_dev_dest;
      dt_dev_init(dev_dest, FALSE);
      dev_dest->iop = dt_iop_load_modules_ext(dev_dest, TRUE);
      dev_dest->image_storage.id = dest_imgid;
      dt_dev_read_history_ext(dev_dest, dest_imgid, TRUE);
      dt_dev_pop_history_items_ext(dev_dest, dev_dest->history_end);

      if(has_geom_reset || geom_snap.has_any)
      {
        gboolean touched[GEOM_SLOT_COUNT] = { FALSE, FALSE, FALSE, FALSE };
        for(const GList *h = dev_dest->history; h; h = g_list_next(h))
        {
          dt_dev_history_item_t *hist = h->data;
          if(hist && hist->module && _is_geometry_reset_on_copy(hist->module->op))
          {
            const int slot = _geom_slot_index(hist->module->op);
            if(slot >= 0 && geom_snap.items[slot].present)
            {
              _apply_geom_item_to_history_entry(hist, &geom_snap.items[slot]);
              touched[slot] = TRUE;
            }
            else
            {
              _reset_geometry_params_to_default(hist->module, hist->params, hist->blend_params);
            }
          }
        }
        _append_geom_snapshot_to_dev(dev_dest, &geom_snap, touched);
      }

      if(dev_locked)
      {
        GList *pasted = NULL;
        for(const GList *h = dev_dest->history; h; h = g_list_next(h))
        {
          const dt_dev_history_item_t *hist = h->data;
          if(hist->module && !g_list_find(pasted, hist->module))
            pasted = g_list_append(pasted, hist->module);
        }
        _locked_masks_restore(dev_dest, dev_locked, pasted);
        g_list_free(pasted);
      }

      dt_dev_write_history_ext(dev_dest, dest_imgid);

      dt_dev_cleanup(dev_dest);
      if(dev_locked)
      {
        dt_dev_cleanup(dev_locked);
        g_free(dev_locked);
      }
    }
    _free_geom_snapshot(&geom_snap);
    return FALSE;
  }
  else
  {
    // since the history and masks where deleted we can do a merge
    const gboolean ret = _history_copy_and_paste_on_image_merge
      (imgid, dest_imgid, ops, selparts, copy_iop_order, copy_full, dev_locked, &geom_snap);
    _free_geom_snapshot(&geom_snap);
    if(dev_locked)
    {
      dt_dev_cleanup(dev_locked);
      g_free(dev_locked);
    }
    return ret;
  }
}

typedef struct _hist_split_box_t
{
  float x, y, w, h;
  int rot_steps;
} _hist_split_box_t;

static dt_image_orientation_t _hist_rotate_orient_cw(dt_image_orientation_t orient, const int steps_cw)
{
  for(int s = 0; s < (steps_cw & 3); s++)
  {
    if(orient & ORIENTATION_SWAP_XY) orient ^= ORIENTATION_FLIP_X;
    else                             orient ^= ORIENTATION_FLIP_Y;
    orient ^= ORIENTATION_SWAP_XY;
  }
  return orient;
}

static int _hist_orient_steps_cw(const dt_image_orientation_t base_orient,
                                 const dt_image_orientation_t target_orient)
{
  for(int s = 0; s < 4; s++)
    if(_hist_rotate_orient_cw(base_orient, s) == target_orient)
      return s;
  return 0;
}

static int _cmp_hist_box_horiz(const void *a, const void *b)
{
  const _hist_split_box_t *ba = (const _hist_split_box_t *)a;
  const _hist_split_box_t *bb = (const _hist_split_box_t *)b;
  const float ca = ba->x + 0.5f * ba->w, cb = bb->x + 0.5f * bb->w;
  return (ca < cb) ? -1 : (ca > cb ? 1 : 0);
}

static int _cmp_hist_box_vert(const void *a, const void *b)
{
  const _hist_split_box_t *ba = (const _hist_split_box_t *)a;
  const _hist_split_box_t *bb = (const _hist_split_box_t *)b;
  const float ca = ba->y + 0.5f * ba->h, cb = bb->y + 0.5f * bb->h;
  return (ca < cb) ? -1 : (ca > cb ? 1 : 0);
}

static int _read_film_strip_split_boxes(const dt_imgid_t src_imgid,
                                        _hist_split_box_t *out_boxes,
                                        const int max_boxes)
{
  if(!dt_is_valid_imgid(src_imgid) || max_boxes <= 0)
    return 0;

  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  dt_imgid_t film_id = -1;
  char fname[PATH_MAX] = { 0 };

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db, "SELECT film_id, filename FROM main.images WHERE id = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, src_imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    film_id = sqlite3_column_int(stmt, 0);
    const char *fn = (const char *)sqlite3_column_text(stmt, 1);
    if(fn) g_strlcpy(fname, fn, sizeof(fname));
  }
  sqlite3_finalize(stmt);

  if(film_id < 0 || !fname[0])
    return 0;

  dt_imgid_t pool[64];
  int total_same_file = 0;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);
  while(sqlite3_step(stmt) == SQLITE_ROW && total_same_file < 64)
    pool[total_same_file++] = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  if(total_same_file < 2)
    return 0;

  const dt_imgid_t ov_id = pool[0];
  const dt_image_t *ov_img = dt_image_cache_get(ov_id, 'r');
  dt_image_orientation_t base_orient = ov_img ? dt_image_orientation(ov_img) : ORIENTATION_NONE;
  int raw_w = ov_img ? ov_img->width : 1000;
  int raw_h = ov_img ? ov_img->height : 300;
  dt_image_cache_read_release(ov_img);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT h.op_params FROM main.history h JOIN main.images i ON i.id = h.imgid "
     "WHERE h.imgid = ?1 AND h.num < IFNULL(i.history_end, 0) AND h.enabled = 1 AND h.operation = 'flip' "
     "ORDER BY h.num DESC LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, ov_id);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const void *blob = sqlite3_column_blob(stmt, 0);
    const int bytes = sqlite3_column_bytes(stmt, 0);
    if(blob && bytes >= (int)sizeof(dt_image_orientation_t))
    {
      const dt_image_orientation_t fo = *(const dt_image_orientation_t *)blob;
      if(fo != ORIENTATION_NULL) base_orient = fo;
    }
  }
  sqlite3_finalize(stmt);

  int cnt = 0;
  for(int p = 0; p < total_same_file && cnt < max_boxes; p++)
  {
    const dt_imgid_t id = pool[p];
    float cp[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    gboolean has_crop = FALSE;
    dt_image_orientation_t fo = base_orient;

    sqlite3_stmt *hs = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "SELECT h.operation, h.op_params, h.enabled FROM main.history h "
       "JOIN main.images i ON i.id = h.imgid "
       "WHERE h.imgid = ?1 AND h.num < IFNULL(i.history_end, 0) ORDER BY h.num ASC",
       -1, &hs, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(hs, 1, id);
    while(sqlite3_step(hs) == SQLITE_ROW)
    {
      const char *op = (const char *)sqlite3_column_text(hs, 0);
      const void *blob = sqlite3_column_blob(hs, 1);
      const int bytes = sqlite3_column_bytes(hs, 1);
      const int en = sqlite3_column_int(hs, 2);
      if(en && g_strcmp0(op, "crop") == 0 && blob && bytes >= (int)(4 * sizeof(float)))
      {
        memcpy(cp, blob, sizeof(cp));
        has_crop = (cp[0] > 0.001f || cp[1] > 0.001f || cp[2] < 0.999f || cp[3] < 0.999f);
      }
      else if(en && g_strcmp0(op, "flip") == 0 && blob && bytes >= (int)sizeof(dt_image_orientation_t))
      {
        const dt_image_orientation_t o = *(const dt_image_orientation_t *)blob;
        if(o != ORIENTATION_NULL) fo = o;
      }
    }
    sqlite3_finalize(hs);

    if(has_crop)
    {
      const int steps = _hist_orient_steps_cw(base_orient, fo);
      float x0 = cp[0], y0 = cp[1], x1 = cp[2], y1 = cp[3];
      for(int s = 0; s < ((4 - steps) & 3); s++)
      {
        const float nx0 = 1.0f - y1, ny0 = x0, nx1 = 1.0f - y0, ny1 = x1;
        x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
      }
      out_boxes[cnt].x = CLAMP(x0, 0.0f, 0.99f);
      out_boxes[cnt].y = CLAMP(y0, 0.0f, 0.99f);
      out_boxes[cnt].w = CLAMP(x1 - x0, 0.01f, 1.0f - out_boxes[cnt].x);
      out_boxes[cnt].h = CLAMP(y1 - y0, 0.01f, 1.0f - out_boxes[cnt].y);
      out_boxes[cnt].rot_steps = steps;
      cnt++;
    }
  }

  if(cnt > 1)
  {
    const float wd = (base_orient & ORIENTATION_SWAP_XY) ? (float)raw_h : (float)raw_w;
    const float ht = (base_orient & ORIENTATION_SWAP_XY) ? (float)raw_w : (float)raw_h;
    qsort(out_boxes, (size_t)cnt, sizeof(_hist_split_box_t),
          (wd >= ht) ? _cmp_hist_box_horiz : _cmp_hist_box_vert);
  }
  return cnt;
}

int dt_history_count_film_strip_frames(const dt_imgid_t imgid)
{
  _hist_split_box_t boxes[64];
  return _read_film_strip_split_boxes(imgid, boxes, 64);
}

static void _hist_upsert_op(const dt_imgid_t imgid,
                            const char *op,
                            const int modversion,
                            const void *params,
                            const int params_size,
                            const int enabled)
{
  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  int existing_num = -1;

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "DELETE FROM main.history WHERE imgid = ?1 "
     "AND num >= (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT num FROM main.history WHERE imgid = ?1 AND operation = ?2 "
     "AND num < (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1) "
     "ORDER BY num DESC LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, op, -1, SQLITE_TRANSIENT);
  if(sqlite3_step(stmt) == SQLITE_ROW)
    existing_num = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  if(existing_num >= 0)
  {
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db, "UPDATE main.history SET module = ?1, op_params = ?2, enabled = ?3 WHERE imgid = ?4 AND num = ?5",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, modversion);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 2, params, params_size, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, enabled);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 4, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 5, existing_num);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  else
  {
    int max_num = -1;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db, "SELECT IFNULL(MAX(num), -1) FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW)
      max_num = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    const int new_num = max_num + 1;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
       "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
       "VALUES (?1, ?2, ?3, ?4, ?5, ?6, NULL, 13, 0, '0', 0)",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, new_num);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, modversion);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 4, op, -1, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 5, params, params_size, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 6, enabled);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2
      (db, "UPDATE main.images SET history_end = MAX(IFNULL(history_end, 0), ?1) WHERE id = ?2",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, new_num + 1);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
}

static gboolean _hist_split_ui_refresh_idle(gpointer user_data)
{
  const dt_imgid_t overview_id = GPOINTER_TO_INT(user_data);
  if(dt_is_valid_imgid(overview_id))
    dt_grouping_set_group_expanded(overview_id, TRUE);
  if(darktable.collection)
    dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD,
                               DT_COLLECTION_PROP_UNDEF, NULL);
  dt_control_queue_redraw_center();
  return G_SOURCE_REMOVE;
}

static void _apply_copied_film_strip_split(const dt_imgid_t src_imgid,
                                           const dt_imgid_t dest_imgid)
{
  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;

  gboolean same_source_file = FALSE;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT 1 FROM main.images AS s JOIN main.images AS d ON s.film_id = d.film_id AND s.filename = d.filename "
     "WHERE s.id = ?1 AND d.id = ?2 LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, src_imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dest_imgid);
  same_source_file = (sqlite3_step(stmt) == SQLITE_ROW);
  sqlite3_finalize(stmt);
  if(same_source_file) return;

  _hist_split_box_t boxes[64];
  const int N = _read_film_strip_split_boxes(src_imgid, boxes, 64);
  if(N < 1) return;

  dt_imgid_t dest_film_id = -1;
  char dest_fname[PATH_MAX] = { 0 };
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db, "SELECT film_id, filename FROM main.images WHERE id = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    dest_film_id = sqlite3_column_int(stmt, 0);
    const char *fn = (const char *)sqlite3_column_text(stmt, 1);
    if(fn) g_strlcpy(dest_fname, fn, sizeof(dest_fname));
  }
  sqlite3_finalize(stmt);
  if(dest_film_id < 0 || !dest_fname[0]) return;

  dt_imgid_t pool[64];
  int K = 0;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db, "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dest_film_id);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, dest_fname, -1, SQLITE_TRANSIENT);
  while(sqlite3_step(stmt) == SQLITE_ROW && K < 64)
    pool[K++] = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  if(K == 0) return;

  const dt_imgid_t overview_id = pool[0];
  if(dest_imgid != overview_id)
    dt_history_copy_and_paste_on_image(dest_imgid, overview_id, FALSE, NULL, TRUE, TRUE, FALSE);

  const dt_image_t *ov_img = dt_image_cache_get(overview_id, 'r');
  dt_image_orientation_t dest_base_orient = ov_img ? dt_image_orientation(ov_img) : ORIENTATION_NONE;
  dt_image_cache_read_release(ov_img);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT h.op_params FROM main.history h JOIN main.images i ON i.id = h.imgid "
     "WHERE h.imgid = ?1 AND h.num < IFNULL(i.history_end, 0) AND h.enabled = 1 AND h.operation = 'flip' "
     "ORDER BY h.num DESC LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const void *blob = sqlite3_column_blob(stmt, 0);
    const int bytes = sqlite3_column_bytes(stmt, 0);
    if(blob && bytes >= (int)sizeof(dt_image_orientation_t))
    {
      const dt_image_orientation_t fo = *(const dt_image_orientation_t *)blob;
      if(fo != ORIENTATION_NULL) dest_base_orient = fo;
    }
  }
  sqlite3_finalize(stmt);

  int M = K;
  for(int i = K; i < N + 1 && M < 64; i++)
  {
    const dt_imgid_t nid = dt_image_duplicate(overview_id);
    if(!dt_is_valid_imgid(nid)) break;
    pool[M++] = nid;
  }

  for(int i = 0; i < N && (i + 1) < M; i++)
  {
    const dt_imgid_t tid = pool[i + 1];
    if(i + 1 < K)
      dt_history_copy_and_paste_on_image(overview_id, tid, FALSE, NULL, TRUE, TRUE, FALSE);

    float cx0 = boxes[i].x, cy0 = boxes[i].y, cx1 = boxes[i].x + boxes[i].w, cy1 = boxes[i].y + boxes[i].h;
    const int rot_steps = boxes[i].rot_steps & 3;
    if(rot_steps != 0)
    {
      const dt_image_orientation_t fo = _hist_rotate_orient_cw(dest_base_orient, rot_steps);
      _hist_upsert_op(tid, "flip", 2, &fo, (int)sizeof(fo), 1);
      for(int s = 0; s < rot_steps; s++)
      {
        const float nx0 = 1.0f - cy1, ny0 = cx0, nx1 = 1.0f - cy0, ny1 = cx1;
        cx0 = nx0; cy0 = ny0; cx1 = nx1; cy1 = ny1;
      }
    }
    else
    {
      _hist_upsert_op(tid, "flip", 2, &dest_base_orient, (int)sizeof(dest_base_orient), 1);
    }

    struct { float cx, cy, cw, ch; int ratio_n, ratio_d; } cp = {
      CLAMP(cx0, 0.0f, 0.99f),
      CLAMP(cy0, 0.0f, 0.99f),
      CLAMP(cx1, 0.01f, 1.0f),
      CLAMP(cy1, 0.01f, 1.0f),
      0, 0
    };
    _hist_upsert_op(tid, "crop", 3, &cp, (int)sizeof(cp), 1);

    DT_DEBUG_SQLITE3_PREPARE_V2
      (db, "UPDATE main.images SET aspect_ratio = 0.0, flags = flags | 512 | 1024 WHERE id = ?1",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    dt_image_t *timg = dt_image_cache_get(tid, 'w');
    if(timg)
    {
      timg->aspect_ratio = 0.0f;
      timg->flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
      dt_image_cache_write_release(timg, DT_IMAGE_CACHE_RELAXED);
    }

    char vname[64];
    snprintf(vname, sizeof(vname), _("frame %d"), i + 1);
    dt_metadata_set(tid, "Xmp.darktable.version_name", vname, FALSE);
    dt_history_hash_write_from_history(tid, DT_HISTORY_HASH_CURRENT);
    dt_mipmap_cache_remove(tid);
    dt_image_update_final_size(tid);
    dt_image_cache_unset_change_timestamp(tid);
    dt_image_synch_xmp(tid);
  }

  for(int j = N + 1; j < K; j++)
  {
    const dt_imgid_t rem_id = pool[j];
    if(rem_id == overview_id) continue;
    char ver_path[PATH_MAX] = { 0 }, datafile[PATH_MAX] = { 0 };
    dt_image_full_path(rem_id, ver_path, sizeof(ver_path), NULL);
    if(ver_path[0])
    {
      dt_image_path_append_version(rem_id, ver_path, sizeof(ver_path));
      dt_dtdata_path_for_image(ver_path, datafile, sizeof(datafile));
      g_strlcat(ver_path, ".xmp", sizeof(ver_path));
    }
    dt_image_remove(rem_id);
    if(ver_path[0] && g_file_test(ver_path, G_FILE_TEST_EXISTS)) g_unlink(ver_path);
    if(datafile[0] && g_file_test(datafile, G_FILE_TEST_EXISTS)) g_unlink(datafile);
  }

  _hist_upsert_op(overview_id, "flip", 2, &dest_base_orient, (int)sizeof(dest_base_orient), 1);
  struct { float cx, cy, cw, ch; int ratio_n, ratio_d; } uncrop = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
  _hist_upsert_op(overview_id, "crop", 3, &uncrop, (int)sizeof(uncrop), 0);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db, "UPDATE main.images SET aspect_ratio = 0.0, flags = flags | 512 | 1024 WHERE id = ?1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  dt_image_t *ov_w = dt_image_cache_get(overview_id, 'w');
  if(ov_w)
  {
    ov_w->aspect_ratio = 0.0f;
    ov_w->flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
    dt_image_cache_write_release(ov_w, DT_IMAGE_CACHE_RELAXED);
  }

  dt_metadata_set(overview_id, "Xmp.darktable.version_name", _("strip overview"), FALSE);
  dt_history_hash_write_from_history(overview_id, DT_HISTORY_HASH_CURRENT);
  dt_mipmap_cache_remove(overview_id);
  dt_image_update_final_size(overview_id);
  dt_image_cache_unset_change_timestamp(overview_id);
  dt_image_synch_xmp(overview_id);

  dt_grouping_add_to_group(overview_id, overview_id);
  for(int i = 0; i < N && (i + 1) < M; i++)
    dt_grouping_add_to_group(overview_id, pool[i + 1]);
  dt_grouping_change_representative(overview_id);

  g_idle_add(_hist_split_ui_refresh_idle, GINT_TO_POINTER(overview_id));
}

gboolean dt_history_copy_and_paste_on_image_ext(const dt_imgid_t imgid,
                                                const dt_imgid_t dest_imgid,
                                                const gboolean merge,
                                                GList *ops,
                                                const GList *selparts,
                                                const gboolean copy_iop_order,
                                                const gboolean copy_full,
                                                const gboolean sync)
{
  if(imgid == dest_imgid) return FALSE; // not pasted

  if(!dt_is_valid_imgid(imgid))
  {
    dt_control_log(_("you need to copy history from an"
                     " image before you paste it onto another"));
    return FALSE; // not pasted
  }

  dt_lock_image_pair(imgid, dest_imgid);

  // be sure the current history is written before pasting some other history data
  if(dt_view_get_current() == DT_VIEW_DARKROOM)
    dt_dev_write_history(darktable.develop);

  dt_undo_lt_history_t *hist = dt_history_snapshot_item_init();
  hist->imgid = dest_imgid;
  dt_history_snapshot_undo_create(hist->imgid, &hist->before, &hist->before_history_end);

  GList *iop_list = NULL;

  if(copy_iop_order)
  {
    iop_list = dt_ioppr_get_iop_order_list(imgid, FALSE);

    // but we also want to keep the multi-instance on the destination if merge is active
    if(merge)
    {
      GList *dest_iop_list = dt_ioppr_get_iop_order_list(dest_imgid, FALSE);
      GList *mi_iop_list = dt_ioppr_extract_multi_instances_list(dest_iop_list);

      if(mi_iop_list)
        dt_ioppr_merge_multi_instance_iop_order_list(iop_list, mi_iop_list);

      g_list_free_full(dest_iop_list, g_free);
      g_list_free_full(mi_iop_list, g_free);
    }
    dt_ioppr_write_iop_order_list(iop_list, dest_imgid);
  }

  const gboolean ret_val = merge
    ? _history_copy_and_paste_on_image_merge(imgid, dest_imgid, ops, selparts, copy_iop_order,
                                             copy_full, NULL, NULL)
    : _history_copy_and_paste_on_image_overwrite(imgid, dest_imgid, ops, selparts, copy_iop_order, copy_full);

  // params travel verbatim, so raster entries they reference must too;
  // a failure is reported, not unwound: the masks just render empty
  if(!dt_dtdata_merge(imgid, dest_imgid))
  {
    dt_print(DT_DEBUG_ALWAYS, "[dt_history_copy_and_paste_on_image] raster masks of image %d"
             " could not be copied to image %d", imgid, dest_imgid);
    dt_control_log(_("raster masks could not be copied to the pasted history"));
  }

  if(iop_list)
  {
    dt_ioppr_write_iop_order_list(iop_list, dest_imgid);
    g_list_free_full(iop_list, g_free);
  }

  dt_history_snapshot_undo_create(hist->imgid, &hist->after, &hist->after_history_end);
  dt_undo_start_group(darktable.undo, DT_UNDO_LT_HISTORY);
  dt_undo_record(darktable.undo, NULL, DT_UNDO_LT_HISTORY, (dt_undo_data_t)hist,
                 dt_history_snapshot_undo_pop,
                 dt_history_snapshot_undo_lt_history_data_free);
  dt_undo_end_group(darktable.undo);

  /* add possibly new overlay module reference */
  dt_overlay_add_from_history(dest_imgid);

  /* attach changed tag reflecting actual change */
  guint tagid = 0;
  dt_tag_new("darktable|changed", &tagid);
  dt_tag_attach(tagid, dest_imgid, FALSE, FALSE);
  /* set change_timestamp */
  dt_image_cache_set_change_timestamp(dest_imgid);

  /* if current image in develop reload history */
  if(dt_dev_is_current_image(darktable.develop, dest_imgid))
  {
    dt_dev_reload_history_items(darktable.develop);
    dt_dev_modulegroups_set(darktable.develop, dt_dev_modulegroups_get(darktable.develop));
  }

  dt_mipmap_cache_remove(dest_imgid);
  dt_image_update_final_size(imgid);

  /* update the aspect ratio. recompute only if really needed for
   * performance reasons */
  if(darktable.collection->params.sorts[DT_COLLECTION_SORT_ASPECT_RATIO])
    dt_image_set_aspect_ratio(dest_imgid, FALSE);
  else
    dt_image_reset_aspect_ratio(dest_imgid, FALSE);

  /* update xmp file */
  if(sync)
    dt_image_synch_xmp(dest_imgid);

  // signal that the mipmap need to be updated
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, dest_imgid);

  dt_unlock_image_pair(imgid, dest_imgid);

  for(const GList *sp = selparts; sp; sp = g_list_next(sp))
  {
    const dt_history_sel_part_t *part = (const dt_history_sel_part_t *)sp->data;
    if(part && part->special == DT_HIST_SPECIAL_FILM_SPLIT)
    {
      _apply_copied_film_strip_split(imgid, dest_imgid);
      break;
    }
  }

  return !ret_val;
}

gboolean dt_history_copy_and_paste_on_image(const dt_imgid_t imgid,
                                            const dt_imgid_t dest_imgid,
                                            const gboolean merge,
                                            GList *ops,
                                            const gboolean copy_iop_order,
                                            const gboolean copy_full,
                                            const gboolean sync)
{
  return dt_history_copy_and_paste_on_image_ext(imgid, dest_imgid, merge, ops, NULL,
                                                copy_iop_order, copy_full, sync);
}

static char *_history_item_as_string(const char *name, const gboolean enabled)
{
  return g_strconcat(enabled ? "●" : "○", "  ", name, NULL);
}

char *dt_history_get_name_label(const char *name,
                                const char *label,
                                const gboolean markup,
                                const gboolean hand_edited)
{
  char *result = NULL;

  if(!label
     || strlen(label) == 0
     || strcmp(label, "0") == 0)
  {
    result = g_markup_escape_text(name, -1);
  }
  else
  {
    char *l_label = hand_edited
      ? g_strdup (label)
      : dt_util_localize_segmented_name(label, FALSE);

    result = markup
      ? g_markup_printf_escaped("%s • <small>%s</small>", name, l_label)
      : g_markup_printf_escaped("%s • %s", name, l_label);

    g_free(l_label);
  }

  return result;
}

GList *dt_history_get_items(const dt_imgid_t imgid,
                            const gboolean enabled,
                            const gboolean multi_priority_order,
                            const gboolean markup)
{
  if(!dt_is_valid_imgid(imgid))
    return NULL;

  GList *result = NULL;
  sqlite3_stmt *stmt;

  gchar *query = g_strdup_printf
    ("SELECT num, operation, enabled, multi_name, blendop_params,"
     "       multi_name_hand_edited, multi_priority"
     " FROM main.history"
     " WHERE imgid=?1"
     "   AND num < (SELECT IFNULL(history_end, 0) FROM main.images WHERE id=?1)"
     "   AND enabled in (1, ?2)"
     " GROUP BY operation, multi_priority"
     " HAVING num = MAX(num)"
     " ORDER BY %s DESC, %s DESC",
     multi_priority_order ? "multi_priority" : "num",
     multi_priority_order ? "num" : "multi_priority");

  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              query,
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, enabled ? 1 : 0);

  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    if(strcmp((const char*)sqlite3_column_text(stmt, 1), "mask_manager") == 0)
      continue;

    dt_history_item_t *item = g_malloc(sizeof(dt_history_item_t));
    const char *op = (char *)sqlite3_column_text(stmt, 1);
    // first uint32_t of blend_params is the mode
    const uint32_t *blend_params = (uint32_t *)sqlite3_column_blob(stmt, 4);
    const int blend_params_len = sqlite3_column_bytes(stmt, 4);
    const int hand_edited = sqlite3_column_int(stmt, 5);
    item->num = sqlite3_column_int(stmt, 0);
    item->enabled = sqlite3_column_int(stmt, 2);
    item->mask_mode = blend_params_len > 0 ? blend_params[0] : DEVELOP_MASK_DISABLED;
    item->multi_priority = sqlite3_column_int(stmt, 6);

    const char *mname = (char *)sqlite3_column_text(stmt, 3);

    item->name = dt_history_get_name_label(dt_iop_get_localized_name(op),
                                           mname, markup, hand_edited);
    item->op = g_strdup(op);
    result = g_list_prepend(result, item);
  }
  sqlite3_finalize(stmt);
  g_free(query);

  return g_list_reverse(result);   // list was built in reverse order, so un-reverse it
}

char *dt_history_get_items_as_string(const dt_imgid_t imgid,
                                     const int max_items)
{
  if(!dt_is_valid_imgid(imgid))
    return NULL;

  GList *items = NULL;
  int kept = 0;
  int skipped = 0;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "SELECT operation, enabled, multi_name"
      " FROM main.history"
      " WHERE imgid=?1 ORDER BY num DESC", -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);

  // collect the entries in the history from the db, newest first
  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    if(max_items > 0 && kept >= max_items)
    {
      skipped++;
      continue;
    }
    kept++;

    char *multi_name = NULL;
    const char *mn = (char *)sqlite3_column_text(stmt, 2);

    if(mn && *mn && g_strcmp0(mn, " ") != 0 && g_strcmp0(mn, "0") != 0)
      multi_name = g_strconcat(" ", sqlite3_column_text(stmt, 2), NULL);

    char *iname = _history_item_as_string
      (dt_iop_get_localized_name((char *)sqlite3_column_text(stmt, 0)),
       sqlite3_column_int(stmt, 1));

    char *name = g_strconcat(iname, multi_name ? multi_name : "", NULL);
    items = g_list_prepend(items, name);

    g_free(iname);
    g_free(multi_name);
  }
  sqlite3_finalize(stmt);
  items = g_list_reverse(items); // list was built in reverse order, so un-reverse it
  if(skipped > 0)
    items = g_list_append(items,
                          g_strdup_printf(ngettext("... and %d more item",
                                                   "... and %d more items",
                                                   skipped),
                                          skipped));
  char *result = dt_util_glist_to_str("\n", items);
  g_list_free_full(items, g_free);
  return result;
}

static int _history_end_attop(const dt_imgid_t imgid)
{
  int size=0;
  int end=0;
  sqlite3_stmt *stmt;

  // get highest num in history
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "SELECT MAX(num) FROM main.history WHERE imgid=?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);

  if(sqlite3_step(stmt) == SQLITE_ROW)
    size = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  // get history_end
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "SELECT history_end FROM main.images WHERE id=?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
    end = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  // dt_print(DT_DEBUG_ALWAYS,"\ndt_history_end_attop"
  //          "for image %i: size %i, end %i",imgid,size,end);

  // a special case right after removing all history
  // It must be absolutely fresh and untouched so history_end is always on top
  if((size==0) && (end==0)) return -1;

  // return 1 if end is larger than size
  if(end > size) return 1;

  // no compression as history_end is right in the middle of stack
  return 0;
}


/* Please note: dt_history_compress_on_image
  - is used in lighttable and darkroom mode
  - It compresses history *exclusively* in the database and does
    *not* touch anything on the history stack
*/
void dt_history_compress_on_image(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid))
    return;
  dt_lock_image(imgid);
  sqlite3_stmt *stmt;

  // get history_end for image
  int my_history_end = 0;
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "SELECT history_end"
    " FROM main.images"
    " WHERE id=?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);

  if(sqlite3_step(stmt) == SQLITE_ROW)
    my_history_end = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  if(my_history_end == 0)
  {
    dt_history_delete_on_image(imgid);
    dt_unlock_image(imgid);
    return;
  }

  int masks_count = 0;
  const char *op_mask_manager = "mask_manager";
  gboolean manager_position = FALSE;

  dt_database_start_transaction(darktable.db);

  // We must know for sure whether there is a mask manager at slot 0
  // in history because only if this is **not** true history nums and
  // history_end must be increased

  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "SELECT COUNT(*)"
    " FROM main.history"
    " WHERE imgid = ?1 AND operation = ?2 AND num = 0", -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, op_mask_manager, -1, SQLITE_TRANSIENT);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    if(sqlite3_column_int(stmt, 0) == 1)
      manager_position = TRUE;
  }
  sqlite3_finalize(stmt);

  // compress history, keep disabled modules as documented
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.history"
                              " WHERE imgid = ?1 AND num NOT IN"
                              "   (SELECT MAX(num) FROM main.history"
                              "     WHERE imgid = ?1 AND num < ?2"
                              "     GROUP BY operation, multi_priority)",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, my_history_end);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // delete all mask_manager entries
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "DELETE FROM main.history"
    " WHERE imgid = ?1 AND operation = ?2", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, op_mask_manager, -1, SQLITE_TRANSIENT);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // compress masks history
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "DELETE FROM main.masks_history"
     " WHERE imgid = ?1 "
     "   AND num NOT IN (SELECT MAX(num)"
     "                   FROM main.masks_history"
     "                   WHERE imgid = ?1 AND num < ?2)", -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, my_history_end);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // if there are masks create a mask manager entry, so we need to count them
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
    "SELECT COUNT(*) FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
    masks_count = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  if(masks_count > 0)
  {
    // Set num in masks history to make sure they are owned by the
    // manager at slot 0.
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
      "UPDATE main.masks_history SET num = 0 WHERE imgid = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if(!manager_position)
    {
      // make room for mask manager history entry
      DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
        "UPDATE main.history SET num=num+1 WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      // update history end
      DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                  "UPDATE main.images"
                                  " SET history_end = history_end+1"
                                  " WHERE id = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);
    }

    // create a mask manager entry in history as first entry
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "INSERT INTO main.history"
       " (imgid, num, operation, op_params, module, enabled,"
       "  blendop_params, blendop_version, multi_priority, multi_name)"
       " VALUES(?1, 0, ?2, NULL, 1, 0, NULL, 0, 0, '')",
       -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, op_mask_manager, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  dt_unlock_image(imgid);
  dt_history_hash_write_from_history(imgid, DT_HISTORY_HASH_CURRENT);

  dt_database_release_transaction(darktable.db);

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, imgid);
}

/* Please note: dt_history_truncate_on_image
  - can be used in lighttable and darkroom mode
  - It truncates history *exclusively* in the database and does
    *not* touch anything on the history stack
*/
void dt_history_truncate_on_image(const dt_imgid_t imgid,
                                  const int32_t history_end)
{
  if(!dt_is_valid_imgid(imgid))
    return;

  dt_lock_image(imgid);
  sqlite3_stmt *stmt;

  if(history_end == 0)
  {
    dt_history_delete_on_image(imgid);
    dt_unlock_image(imgid);
    return;
  }

  dt_database_start_transaction(darktable.db);

  // delete end of history
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.history"
                              " WHERE imgid = ?1 "
                              "   AND num >= ?2", -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, history_end);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // delete end of masks history
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "DELETE FROM main.masks_history"
                              " WHERE imgid = ?1 "
                              "   AND num >= ?2", -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, history_end);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  // update history end
  dt_image_set_history_end(imgid, history_end);

  dt_unlock_image(imgid);
  dt_history_hash_write_from_history(imgid, DT_HISTORY_HASH_CURRENT);

  dt_database_release_transaction(darktable.db);

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, imgid);
}

gboolean dt_history_compress(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid))
    return FALSE;

  dt_lock_image(imgid);
  const int test = _history_end_attop(imgid);
  if(test == 1) // we do a compression and we know for sure history_end is at the top!
  {
    dt_history_compress_on_image(imgid);

    // now the modules are in right order but need renumbering to remove leaks
    int max=0;    // the maximum num in main_history for an image
    int size=0;   // the number of items in main_history for an image
    int done=0;   // used for renumbering index

    sqlite3_stmt *stmt2;

    // get highest num in history
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "SELECT MAX(num) FROM main.history WHERE imgid=?1", -1, &stmt2, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt2, 1, imgid);
    if(sqlite3_step(stmt2) == SQLITE_ROW)
      max = sqlite3_column_int(stmt2, 0);
    sqlite3_finalize(stmt2);

    // get number of items in main.history
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "SELECT COUNT(*) FROM main.history WHERE imgid = ?1", -1, &stmt2, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt2, 1, imgid);
    if(sqlite3_step(stmt2) == SQLITE_ROW)
      size = sqlite3_column_int(stmt2, 0);
    sqlite3_finalize(stmt2);

    if((size>0) && (max>0))
    {
      for(int index = 0;index < (max+1); index++)
      {
        sqlite3_stmt *stmt3;
        DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                    "SELECT num FROM main.history WHERE imgid=?1 AND num=?2", -1, &stmt3, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt3, 1, imgid);
        DT_DEBUG_SQLITE3_BIND_INT(stmt3, 2, index);
        if(sqlite3_step(stmt3) == SQLITE_ROW)
        {
          sqlite3_stmt *stmt4;
          // step by step set the correct num
          DT_DEBUG_SQLITE3_PREPARE_V2
            (dt_database_get(darktable.db),
             "UPDATE main.history"
             " SET num = ?3"
             " WHERE imgid = ?1 AND num = ?2",
             -1, &stmt4, NULL);
          DT_DEBUG_SQLITE3_BIND_INT(stmt4, 1, imgid);
          DT_DEBUG_SQLITE3_BIND_INT(stmt4, 2, index);
          DT_DEBUG_SQLITE3_BIND_INT(stmt4, 3, done);
          sqlite3_step(stmt4);
          sqlite3_finalize(stmt4);

          done++;
        }
        sqlite3_finalize(stmt3);
      }
    }
    // update history end
    dt_image_set_history_end(imgid, done);

    dt_image_write_sidecar_file(imgid);
    // no undo on this path, so entries the compressed history dropped are final
    dt_dtdata_sweep(imgid);
  }
  dt_unlock_image(imgid);
  dt_history_hash_write_from_history(imgid, DT_HISTORY_HASH_CURRENT);
  return (test == 1);
}

gboolean dt_history_check_module_exists(const dt_imgid_t imgid,
                                        const char *operation,
                                        const gboolean enabled)
{
  if(!dt_is_valid_imgid(imgid))
    return FALSE;

  gboolean result = FALSE;
  sqlite3_stmt *stmt;

  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(
    dt_database_get(darktable.db),
    "SELECT imgid"
    " FROM main.history"
    " WHERE imgid= ?1 AND operation = ?2 AND enabled IN (1, ?3)",
    -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, operation, -1, SQLITE_TRANSIENT);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, enabled);
  if(sqlite3_step(stmt) == SQLITE_ROW) result = TRUE;
  sqlite3_finalize(stmt);

  return result;
}

gboolean dt_history_check_module_exists_list(GList *hist,
                                             const char *operation,
                                             const gboolean enabled)
{
  for(GList *h = hist; h; h = g_list_next(h))
  {
    const dt_history_item_t *item = h->data;

    if(!g_strcmp0(item->op, operation) && (item->enabled || !enabled))
      return TRUE;
  }
  return FALSE;
}

GList *dt_history_duplicate(GList *hist)
{
  GList *result = NULL;

  for(GList *h = hist; h; h = g_list_next(h))
  {
    const dt_dev_history_item_t *old = h->data;

    dt_dev_history_item_t *new = malloc(sizeof(dt_dev_history_item_t));

    memcpy(new, old, sizeof(dt_dev_history_item_t));

    int32_t params_size = 0;
    if(old->module)
    {
      params_size = old->module->params_size;
    }
    else
    {
      dt_iop_module_t *base = dt_iop_get_module(old->op_name);
      if(base)
      {
        params_size = base->params_size;
      }
      else
      {
        // nothing else to do
        dt_print(DT_DEBUG_ALWAYS, "[_duplicate_history]"
                 " can't find base module for %s", old->op_name);
      }
    }

    if(params_size > 0)
    {
      new->params = malloc(params_size);
      if(new->params)
        memcpy(new->params, old->params, params_size);
    }

    new->blend_params = malloc(sizeof(dt_develop_blend_params_t));
    if(new->blend_params)
      memcpy(new->blend_params, old->blend_params, sizeof(dt_develop_blend_params_t));

    if(old->forms)
      new->forms = dt_masks_dup_forms_deep(old->forms, NULL);

    result = g_list_prepend(result, new);
  }
  return g_list_reverse(result);  // list was built in reverse order, so un-reverse it
}

// if the image has no history return 0
static gsize _history_hash_compute_from_db(const dt_imgid_t imgid,
                                           guint8 **hash)
{
  if(!dt_is_valid_imgid(imgid)) return 0;

  GChecksum *checksum = g_checksum_new(G_CHECKSUM_MD5);
  gsize hash_len = 0;

  sqlite3_stmt *stmt;

  // get history end
  int history_end = 0;
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT history_end FROM main.images WHERE id = ?1",
                              -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    if(sqlite3_column_type(stmt, 0) != SQLITE_NULL)
      history_end = sqlite3_column_int(stmt, 0);
  }
  sqlite3_finalize(stmt);

  // get history. the active history for an image are all the latest
  // operations (MAX(num)) which are enabled. this is important here
  // as we want the hash to represent the actual developement of the
  // image.
  gboolean history_on = FALSE;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT operation, op_params, blendop_params, enabled, MAX(num)"
     " FROM main.history"
     " WHERE imgid = ?1 AND num <= ?2"
     " GROUP BY operation, multi_priority"
     " ORDER BY num",
     -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, history_end);

  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const int enabled = sqlite3_column_int(stmt, 3);
    if(enabled)
    {
      // operation
      char *buf = (char *)sqlite3_column_text(stmt, 0);
      if(buf) g_checksum_update(checksum, (const guchar *)buf, -1);
      // op_params
      buf = (char *)sqlite3_column_blob(stmt, 1);
      int params_len = sqlite3_column_bytes(stmt, 1);
      if(buf) g_checksum_update(checksum, (const guchar *)buf, params_len);
      // blendop_params
      buf = (char *)sqlite3_column_blob(stmt, 2);
      params_len = sqlite3_column_bytes(stmt, 2);
      if(buf) g_checksum_update(checksum, (const guchar *)buf, params_len);
      history_on = TRUE;
    }
  }
  sqlite3_finalize(stmt);

  if(history_on)
  {
    // get module order
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "SELECT version, iop_list"
                                " FROM main.module_order"
                                " WHERE imgid = ?1",
                                -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW)
    {
      const int version = sqlite3_column_int(stmt, 0);
      g_checksum_update(checksum, (const guchar *)&version, sizeof(version));
      if(version == DT_IOP_ORDER_CUSTOM)
      {
        // iop_list
        const char *buf = (char *)sqlite3_column_text(stmt, 1);
        if(buf) g_checksum_update(checksum, (const guchar *)buf, -1);
      }
    }
    sqlite3_finalize(stmt);

    // masks (main.masks_history): shape/group state -- points, the inversion
    // bit, refinements, ... -- lives here, not in blendop_params, so it must
    // be hashed too or a mask-only edit (move/resize/invert a shape, change
    // a group's operator, ...) leaves this hash unchanged and the stale
    // lighttable thumbnail is never regenerated (see
    // dt_history_hash_is_mipmap_synced). Same "latest row per formid, up to
    // history_end" read dt_masks_read_masks_history uses, so this tracks
    // exactly what darkroom would actually render.
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "SELECT form, points, points_count, source, MAX(num)"
       " FROM main.masks_history"
       " WHERE imgid = ?1 AND num < ?2"
       " GROUP BY formid"
       " ORDER BY formid",
       -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, history_end);
    while(sqlite3_step(stmt) == SQLITE_ROW)
    {
      const int form_type = sqlite3_column_int(stmt, 0);
      g_checksum_update(checksum, (const guchar *)&form_type, sizeof(form_type));
      const guchar *buf = sqlite3_column_blob(stmt, 1);
      int len = sqlite3_column_bytes(stmt, 1);
      if(buf) g_checksum_update(checksum, buf, len);
      const int points_count = sqlite3_column_int(stmt, 2);
      g_checksum_update(checksum, (const guchar *)&points_count, sizeof(points_count));
      buf = sqlite3_column_blob(stmt, 3);
      len = sqlite3_column_bytes(stmt, 3);
      if(buf) g_checksum_update(checksum, buf, len);
    }
    sqlite3_finalize(stmt);

    const gsize checksum_len = g_checksum_type_get_length(G_CHECKSUM_MD5);
    *hash = g_malloc(checksum_len);
    hash_len = checksum_len;
    g_checksum_get_digest(checksum, *hash, &hash_len);
  }
  g_checksum_free(checksum);

  return hash_len;
}

void dt_history_hash_write_from_history(const dt_imgid_t imgid,
                                        const dt_history_hash_t type)
{
  if(!dt_is_valid_imgid(imgid)) return;

  guint8 *hash = NULL;
  gsize hash_len = _history_hash_compute_from_db(imgid, &hash);
  if(hash_len)
  {
    char *fields = NULL;
    char *values = NULL;
    char *conflict = NULL;
    if(type & DT_HISTORY_HASH_BASIC)
    {
      fields = g_strdup_printf("%s,", "basic_hash");
      values = g_strdup("?2,");
      conflict = g_strdup("basic_hash=?2,");
    }
    if(type & DT_HISTORY_HASH_AUTO)
    {
      dt_util_str_cat(&fields, "%s,", "auto_hash");
      dt_util_str_cat(&values, "?2,");
      dt_util_str_cat(&conflict, "auto_hash=?2,");
    }
    if(type & DT_HISTORY_HASH_CURRENT)
    {
      dt_util_str_cat(&fields, "%s,", "current_hash");
      dt_util_str_cat(&values, "?2,");
      dt_util_str_cat(&conflict, "current_hash=?2,");
    }
    // remove the useless last comma
    if(fields) fields[strlen(fields) - 1] = '\0';
    if(values) values[strlen(values) - 1] = '\0';
    if(conflict) conflict[strlen(conflict) - 1] = '\0';

    if(fields)
    {
      sqlite3_stmt *stmt;
      // clang-format off
      char *query = g_strdup_printf("INSERT INTO main.history_hash"
                                    " (imgid, %s) VALUES (?1, %s)"
                                    " ON CONFLICT (imgid)"
                                    " DO UPDATE SET %s",
                                    fields, values, conflict);
      // clang-format on
      DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db), query, -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 2, hash, hash_len, SQLITE_TRANSIENT);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);
      g_free(query);
      g_free(fields);
      g_free(values);
      g_free(conflict);
    }
    g_free(hash);
  }
}

void dt_history_hash_write(const dt_imgid_t imgid,
                           const dt_history_hash_values_t *const hash)
{
  if(!dt_is_valid_imgid(imgid))
    return;
  if(hash->basic || hash->auto_apply || hash->current)
  {
    sqlite3_stmt *stmt;
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "INSERT OR REPLACE INTO main.history_hash"
                                " (imgid, basic_hash, auto_hash, current_hash)"
                                " VALUES (?1, ?2, ?3, ?4)",
                                -1, &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 2, hash->basic,
                               hash->basic_len, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 3, hash->auto_apply,
                               hash->auto_apply_len, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 4, hash->current,
                               hash->current_len, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    g_free(hash->basic);
    g_free(hash->auto_apply);
    g_free(hash->current);
  }
}

void dt_history_hash_read(const dt_imgid_t imgid,
                          dt_history_hash_values_t *hash)
{
  hash->basic = hash->auto_apply = hash->current = NULL;
  hash->basic_len = hash->auto_apply_len = hash->current_len = 0;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT basic_hash, auto_hash, current_hash"
                              " FROM main.history_hash"
                              " WHERE imgid = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    void *buf = (void *)sqlite3_column_blob(stmt, 0);
    hash->basic_len = sqlite3_column_bytes(stmt, 0);
    if(buf)
    {
      hash->basic = g_malloc(hash->basic_len);
      memcpy(hash->basic, buf, hash->basic_len);
    }
    buf = (void *)sqlite3_column_blob(stmt, 1);
    hash->auto_apply_len = sqlite3_column_bytes(stmt, 1);
    if(buf)
    {
      hash->auto_apply = g_malloc(hash->auto_apply_len);
      memcpy(hash->auto_apply, buf, hash->auto_apply_len);
    }
    buf = (void *)sqlite3_column_blob(stmt, 2);
    hash->current_len = sqlite3_column_bytes(stmt, 2);
    if(buf)
    {
      hash->current = g_malloc(hash->current_len);
      memcpy(hash->current, buf, hash->current_len);
    }
  }
  sqlite3_finalize(stmt);
}

void dt_history_hash_free(dt_history_hash_values_t *hash)
{
  g_free(hash->basic);
  hash->basic = NULL;
  hash->basic_len = 0;

  g_free(hash->auto_apply);
  hash->auto_apply = NULL;
  hash->auto_apply_len = 0;

  g_free(hash->current);
  hash->current = NULL;
  hash->current_len = 0;
}

gboolean dt_history_hash_is_mipmap_synced(const dt_imgid_t imgid)
{
  gboolean status = FALSE;
  if(!dt_is_valid_imgid(imgid)) return status;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT CASE"
                              "  WHEN mipmap_hash == current_hash THEN 1"
                              "  ELSE 0 END AS status"
                              " FROM main.history_hash"
                              " WHERE imgid = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    status = sqlite3_column_int(stmt, 0);
  }
  sqlite3_finalize(stmt);
  return status;
}

void dt_history_hash_set_mipmap(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid)) return;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "UPDATE main.history_hash"
                              " SET mipmap_hash = current_hash"
                              " WHERE imgid = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

void dt_history_hash_unset_mipmap(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid)) return;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "UPDATE main.history_hash"
                              " SET mipmap_hash = 0"
                              " WHERE imgid = ?1",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

dt_history_hash_t dt_history_hash_get_status(const dt_imgid_t imgid)
{
  dt_history_hash_t status = DT_HISTORY_HASH_NONE;
  if(!dt_is_valid_imgid(imgid)) return status;
  sqlite3_stmt *stmt;
  // clang-format off
  char *query =
    g_strdup_printf("SELECT CASE"
                    "  WHEN basic_hash == current_hash THEN %d"
                    "  WHEN auto_hash == current_hash THEN %d"
                    "  WHEN (basic_hash IS NULL OR current_hash != basic_hash) AND"
                    "       (auto_hash IS NULL OR current_hash != auto_hash) THEN %d"
                    "  ELSE %d END AS status"
                    " FROM main.history_hash"
                    " WHERE imgid = %d",
                    DT_HISTORY_HASH_BASIC, DT_HISTORY_HASH_AUTO,
                    DT_HISTORY_HASH_CURRENT, DT_HISTORY_HASH_BASIC, imgid);
  // clang-format on
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              query, -1, &stmt, NULL);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    status = sqlite3_column_int(stmt, 0);
  }
  // if no history_hash basic status
  else status = DT_HISTORY_HASH_BASIC;
  sqlite3_finalize(stmt);
  g_free(query);
  return status;
}

gboolean dt_history_copy(const dt_imgid_t imgid)
{
  // note that this routine does not copy anything, it just setup the
  // copy_paste proxy with the needed information that will be used
  // while pasting.

  if(!dt_is_valid_imgid(imgid)) return FALSE;

  darktable.view_manager->copy_paste.copied_imageid = imgid;
  // a plain copy of the whole stack still skips some modules, see
  // _skip_copy(). Only a duplicate of the same image, where copy_full is
  // passed explicitly, copies everything.
  darktable.view_manager->copy_paste.full_copy = FALSE;

  // in full copy mode, we also copy the module iop order
  darktable.view_manager->copy_paste.copy_iop_order = TRUE;

  if(darktable.view_manager->copy_paste.selops)
  {
    g_list_free(darktable.view_manager->copy_paste.selops);
    darktable.view_manager->copy_paste.selops = NULL;
  }

  if(darktable.view_manager->copy_paste.selparts)
  {
    g_list_free_full(darktable.view_manager->copy_paste.selparts, dt_history_sel_part_free);
    darktable.view_manager->copy_paste.selparts = NULL;
  }

  // check if images is currently loaded in darkroom
  if(dt_dev_is_current_image(darktable.develop, imgid))
    dt_dev_write_history(darktable.develop);

  return TRUE;
}

gboolean dt_history_copy_parts(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid))
    return FALSE;

  if(dt_dev_is_current_image(darktable.develop, imgid))
    dt_dev_write_history(darktable.develop);

  const int res = dt_gui_hist_dialog_new(&(darktable.view_manager->copy_paste), imgid, TRUE);
  if(res != GTK_RESPONSE_OK && res != GTK_RESPONSE_APPLY)
    return FALSE;

  darktable.view_manager->copy_paste.copied_imageid = imgid;
  darktable.view_manager->copy_paste.full_copy = TRUE;
  return TRUE;
}

gboolean dt_history_paste(const dt_imgid_t imgid,
                          const gboolean merge,
                          const gboolean sync)
{
  gboolean res =
    dt_history_copy_and_paste_on_image_ext(darktable.view_manager->copy_paste.copied_imageid,
                                           imgid, merge,
                                           darktable.view_manager->copy_paste.selops,
                                           darktable.view_manager->copy_paste.selparts,
                                           darktable.view_manager->copy_paste.copy_iop_order,
                                           darktable.view_manager->copy_paste.full_copy,
                                           sync);
  // indicate whether caller needs to ensure that the sidecar is synched
  return !sync && res;
}

gboolean dt_history_delete(const dt_imgid_t imgid,
                           const gboolean undo)
{
  if(!dt_is_valid_imgid(imgid))
    return TRUE;
  if(undo)
  {
    dt_undo_lt_history_t *hist = dt_history_snapshot_item_init();

    hist->imgid = imgid;
    dt_history_snapshot_undo_create(hist->imgid,
                                    &hist->before, &hist->before_history_end);

    dt_history_delete_on_image_ext(imgid, FALSE, TRUE);

    dt_history_snapshot_undo_create(hist->imgid, &hist->after, &hist->after_history_end);
    dt_undo_record(darktable.undo, NULL, DT_UNDO_LT_HISTORY,
                   (dt_undo_data_t)hist, dt_history_snapshot_undo_pop,
                   dt_history_snapshot_undo_lt_history_data_free);
  }
  else
  {
    dt_history_delete_on_image_ext(imgid, FALSE, TRUE);
  }

  /* update the aspect ratio if the current sorting is based on
     aspect ratio, otherwise the aspect ratio will be recalculated
     when the mimpap will be recreated */
  if(darktable.collection->params.sorts[DT_COLLECTION_SORT_ASPECT_RATIO])
    dt_image_set_aspect_ratio(imgid, FALSE);
  return TRUE;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
