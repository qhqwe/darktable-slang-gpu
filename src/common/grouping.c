/*
    This file is part of darktable,
    Copyright (C) 2011-2024 darktable developers.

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

#include "common/grouping.h"
#include "common/collection.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/history.h"
#include "common/image.h"
#include "common/image_cache.h"
#include "common/metadata.h"
#include "common/mipmap_cache.h"
#include "common/selection.h"
#include "common/undo.h"
#include "control/signal.h"
#include "gui/gtk.h"

#ifdef USE_LUA
#include "lua/call.h"
#include "lua/events.h"
#include "lua/image.h"
#endif

/** add an image to a group */
void dt_grouping_add_to_group(const dt_imgid_t group_id,
                              const dt_imgid_t image_id)
{
  // remove from old group
  dt_grouping_remove_from_group(image_id);

  dt_image_t *img = dt_image_cache_get(image_id, 'w');
  if(!img) return;
  img->group_id = group_id;
  dt_image_cache_write_release_info(img, DT_IMAGE_CACHE_SAFE, "dt_grouping_add_to_group");
  GList *imgs = NULL;
  imgs = g_list_prepend(imgs, GINT_TO_POINTER(image_id));
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_IMAGE_INFO_CHANGED, imgs);

#ifdef USE_LUA
  dt_lua_async_call_alien(dt_lua_event_trigger_wrapper,
      0, NULL, NULL,
      LUA_ASYNC_TYPENAME, "const char*", "image-group-information-changed",
      LUA_ASYNC_TYPENAME, "const char*", "add",
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(image_id),
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(group_id),
      LUA_ASYNC_DONE);
#endif
}

/** remove an image from a group */
dt_imgid_t dt_grouping_remove_from_group(const dt_imgid_t image_id)
{
  sqlite3_stmt *stmt;
  dt_imgid_t new_group_id = NO_IMGID;
  GList *imgs = NULL;

  const dt_image_t *img = dt_image_cache_get(image_id, 'r');
  const dt_imgid_t img_group_id = img ? img->group_id : NO_IMGID;
  dt_image_cache_read_release(img);
  if(img_group_id == image_id)
  {
    // get a new group_id for all the others in the group. also write
    // it to the dt_image_t struct.
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                "SELECT id"
                                " FROM main.images"
                                " WHERE group_id = ?1 AND id != ?2",
                                -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, img_group_id);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, image_id);
    while(sqlite3_step(stmt) == SQLITE_ROW)
    {
      dt_imgid_t other_id = sqlite3_column_int(stmt, 0);
      if(!dt_is_valid_imgid(new_group_id))
        new_group_id = other_id;
      dt_image_t *other_img = dt_image_cache_get(other_id, 'w');
      if(other_img)
      {
        other_img->group_id = new_group_id;
        dt_image_cache_write_release_info(other_img, DT_IMAGE_CACHE_SAFE, "dt_grouping_add_to_group");
        imgs = g_list_prepend(imgs, GINT_TO_POINTER(other_id));
      }
    }
    sqlite3_finalize(stmt);
    if(dt_is_valid_imgid(new_group_id))
    {
      DT_DEBUG_SQLITE3_PREPARE_V2
        (dt_database_get(darktable.db),
         "UPDATE main.images SET group_id = ?1 WHERE group_id = ?2 AND id != ?3",
         -1, &stmt,
         NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, new_group_id);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, img_group_id);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, image_id);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);
#ifdef USE_LUA
      dt_lua_async_call_alien(dt_lua_event_trigger_wrapper,
          0, NULL, NULL,
          LUA_ASYNC_TYPENAME, "const char*", "image-group-information-changed",
          LUA_ASYNC_TYPENAME, "const char*", "remove-leader",
          LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(image_id),
          LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(new_group_id),
          LUA_ASYNC_DONE);
#endif
    }
    else
    {
      // no change was made, no point in raising signal, bailing early
      return -1;
    }
  }
  else
  {
    // change the group_id for this image.
    dt_image_t *wimg = dt_image_cache_get(image_id, 'w');
    if(wimg)
    {
      new_group_id = wimg->group_id;
      wimg->group_id = image_id;
      dt_image_cache_write_release_info(wimg, DT_IMAGE_CACHE_SAFE, "dt_grouping_add_to_group");

      imgs = g_list_prepend(imgs, GINT_TO_POINTER(image_id));
      // refresh also the group leader which may be alone now
      imgs = g_list_prepend(imgs, GINT_TO_POINTER(img_group_id));
#ifdef USE_LUA
    dt_lua_async_call_alien(dt_lua_event_trigger_wrapper,
      0, NULL, NULL,
      LUA_ASYNC_TYPENAME, "const char*", "image-group-information-changed",
      LUA_ASYNC_TYPENAME, "const char*", "remove",
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(image_id),
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(img_group_id),
      LUA_ASYNC_DONE);
#endif
    }
  }
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_IMAGE_INFO_CHANGED, imgs);

  return new_group_id;
}

/** make an image the representative of the group it is in */
dt_imgid_t dt_grouping_change_representative(const dt_imgid_t image_id)
{
  sqlite3_stmt *stmt;

  dt_image_t *img = dt_image_cache_get(image_id, 'r');
  const dt_imgid_t group_id = img ? img->group_id : NO_IMGID;
  dt_image_cache_read_release(img);

  if(!dt_is_valid_imgid(group_id))
    return group_id;

  const gboolean was_expanded = dt_grouping_is_group_expanded(group_id);

  GList *imgs = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT id FROM main.images WHERE group_id = ?1", -1,
                              &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);
  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const dt_imgid_t other_id = sqlite3_column_int(stmt, 0);
    dt_image_t *other_img = dt_image_cache_get(other_id, 'w');
    if(other_img)
    {
      other_img->group_id = image_id;
      dt_image_cache_write_release_info(other_img, DT_IMAGE_CACHE_SAFE,
        "dt_grouping_change_representative");
      imgs = g_list_prepend(imgs, GINT_TO_POINTER(other_id));
    }
  }
  sqlite3_finalize(stmt);

  if(was_expanded)
  {
    dt_grouping_set_group_expanded(group_id, FALSE);
    dt_grouping_set_group_expanded(image_id, TRUE);
  }
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_IMAGE_INFO_CHANGED, imgs);

#ifdef USE_LUA
  dt_lua_async_call_alien(dt_lua_event_trigger_wrapper,
      0, NULL, NULL,
      LUA_ASYNC_TYPENAME, "const char*", "image-group-information-changed",
      LUA_ASYNC_TYPENAME, "const char*", "leader-change",
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(image_id),
      LUA_ASYNC_TYPENAME, "dt_lua_image_t", GINT_TO_POINTER(image_id),
      LUA_ASYNC_DONE);
#endif

  return image_id;
}

/** get images of the group */
GList *dt_grouping_get_group_images(const dt_imgid_t imgid)
{
  GList *imgs = NULL;
  const dt_image_t *image = dt_image_cache_get(imgid, 'r');
  if(image)
  {
    const dt_imgid_t img_group_id = image->group_id;
    dt_image_cache_read_release(image);
    if(darktable.gui && !dt_grouping_is_group_expanded(img_group_id))
    {
      sqlite3_stmt *stmt;
      DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                                  "SELECT id FROM main.images WHERE group_id = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, img_group_id);

      while(sqlite3_step(stmt) == SQLITE_ROW)
      {
        const dt_imgid_t image_id = sqlite3_column_int(stmt, 0);
        imgs = g_list_prepend(imgs, GINT_TO_POINTER(image_id));
      }
      sqlite3_finalize(stmt);
    }
    else imgs = g_list_prepend(imgs, GINT_TO_POINTER(imgid));
  }
  return g_list_reverse(imgs);
}

GList *dt_grouping_get_members(const dt_imgid_t group_id)
{
  GList *imgs = NULL;
  sqlite3_stmt *stmt;
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT id FROM main.images WHERE group_id = ?1", -1,
                              &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);
  while(sqlite3_step(stmt) == SQLITE_ROW)
    imgs = g_list_prepend(imgs, GINT_TO_POINTER(sqlite3_column_int(stmt, 0)));
  sqlite3_finalize(stmt);
  return g_list_reverse(imgs);
}

/** add grouped images to images list */
void dt_grouping_add_grouped_images(GList **images)
{
  if(!*images) return;
  GList *gimgs = NULL;
  for(GList *imgs = *images; imgs; imgs = g_list_next(imgs))
  {
    const dt_image_t *image = dt_image_cache_get(GPOINTER_TO_INT(imgs->data), 'r');
    if(image)
    {
      const dt_imgid_t img_group_id = image->group_id;
      dt_image_cache_read_release(image);
      if(darktable.gui && !dt_grouping_is_group_expanded(img_group_id)
         && dt_selection_get_collection(darktable.selection))
      {
        sqlite3_stmt *stmt;
        // clang-format off
        gchar *query = g_strdup_printf(
            "SELECT id"
            "  FROM main.images"
            "  WHERE group_id = %d AND id IN (%s)",
            img_group_id, dt_collection_get_query_no_group(dt_selection_get_collection(darktable.selection)));
        // clang-format on
        DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db), query, -1, &stmt, NULL);

        while(sqlite3_step(stmt) == SQLITE_ROW)
        {
          const dt_imgid_t image_id = sqlite3_column_int(stmt, 0);
          if(image_id != GPOINTER_TO_INT(imgs->data))
            gimgs = g_list_prepend(gimgs, GINT_TO_POINTER(image_id));
        }
        sqlite3_finalize(stmt);
        g_free(query);
      }
    }
  }

  if(gimgs)
    *images = g_list_concat(*images, g_list_reverse(gimgs));
}

GList *dt_grouping_get_members_info(const dt_imgid_t group_id)
{
  GList *members = NULL;
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT id, version, filename"
                              " FROM main.images"
                              " WHERE group_id = ?1", -1, &stmt,
                              NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);
  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    dt_grouping_member_t *m = g_malloc0(sizeof(dt_grouping_member_t));
    m->id = sqlite3_column_int(stmt, 0);
    m->version = sqlite3_column_int(stmt, 1);
    m->filename = g_strdup((const char *)sqlite3_column_text(stmt, 2));
    members = g_list_prepend(members, m);
  }
  sqlite3_finalize(stmt);
  return g_list_reverse(members);
}

void dt_grouping_member_free(gpointer member)
{
  dt_grouping_member_t *m = member;
  g_free(m->filename);
  g_free(m);
}

void dt_grouping_select_members(const dt_imgid_t group_id)
{
  sqlite3_stmt *stmt;
  DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "INSERT OR IGNORE INTO main.selected_images (imgid)"
      " SELECT id FROM main.images WHERE group_id = ?1", -1, &stmt,
      NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

int dt_grouping_count_others(const dt_imgid_t group_id, const dt_imgid_t imgid)
{
  int count = 0;
  sqlite3_stmt *stmt;
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT COUNT(id)"
                              " FROM main.images"
                              " WHERE group_id = ?1 AND id != ?2", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
  if(stmt != NULL && sqlite3_step(stmt) == SQLITE_ROW)
    count = sqlite3_column_int(stmt, 0);
  if(stmt) sqlite3_finalize(stmt);
  return count;
}

gboolean dt_grouping_has_others(const dt_imgid_t imgid)
{
  sqlite3_stmt *stmt;
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db),
                              "SELECT id"
                              " FROM main.images"
                              " WHERE group_id = (SELECT group_id"
                              "                   FROM main.images"
                              "                   WHERE id=?1)"
                              "   AND id != ?2",
                              -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
  const gboolean others = (sqlite3_step(stmt) == SQLITE_ROW);
  sqlite3_finalize(stmt);
  return others;
}

gboolean dt_grouping_is_group_expanded(const dt_imgid_t group_id)
{
  if(!darktable.gui)
    return TRUE;
  if(!dt_is_valid_imgid(group_id))
    return !darktable.gui->grouping;
  if(darktable.gui->grouping)
  {
    if(!darktable.gui->expanded_groups) return FALSE;
    return g_hash_table_contains(darktable.gui->expanded_groups, GINT_TO_POINTER(group_id));
  }
  else
  {
    if(!darktable.gui->collapsed_groups) return TRUE;
    return !g_hash_table_contains(darktable.gui->collapsed_groups, GINT_TO_POINTER(group_id));
  }
}

void dt_grouping_set_group_expanded(const dt_imgid_t group_id, const gboolean expanded)
{
  if(!dt_is_valid_imgid(group_id) || !darktable.gui)
    return;
  if(!darktable.gui->expanded_groups)
    darktable.gui->expanded_groups = g_hash_table_new(g_direct_hash, g_direct_equal);
  if(!darktable.gui->collapsed_groups)
    darktable.gui->collapsed_groups = g_hash_table_new(g_direct_hash, g_direct_equal);

  if(darktable.gui->grouping)
  {
    if(expanded)
      g_hash_table_add(darktable.gui->expanded_groups, GINT_TO_POINTER(group_id));
    else
      g_hash_table_remove(darktable.gui->expanded_groups, GINT_TO_POINTER(group_id));
  }
  else
  {
    if(expanded)
      g_hash_table_remove(darktable.gui->collapsed_groups, GINT_TO_POINTER(group_id));
    else
      g_hash_table_add(darktable.gui->collapsed_groups, GINT_TO_POINTER(group_id));
  }
}

void dt_grouping_clear_expanded_groups(void)
{
  if(darktable.gui && darktable.gui->expanded_groups)
    g_hash_table_remove_all(darktable.gui->expanded_groups);
  if(darktable.gui && darktable.gui->collapsed_groups)
    g_hash_table_remove_all(darktable.gui->collapsed_groups);
}

static gchar *_id_set_to_sql_list(GHashTable *set)
{
  if(!set || g_hash_table_size(set) == 0)
    return NULL;

  GString *sb = g_string_new(NULL);
  GHashTableIter iter;
  gpointer key = NULL;
  g_hash_table_iter_init(&iter, set);
  while(g_hash_table_iter_next(&iter, &key, NULL))
  {
    const dt_imgid_t gid = GPOINTER_TO_INT(key);
    if(!dt_is_valid_imgid(gid)) continue;
    if(sb->len > 0) g_string_append_c(sb, ',');
    g_string_append_printf(sb, "%d", gid);
  }
  if(sb->len == 0)
  {
    g_string_free(sb, TRUE);
    return NULL;
  }
  return g_string_free(sb, FALSE);
}

gchar *dt_grouping_get_expanded_sql_list(void)
{
  return darktable.gui ? _id_set_to_sql_list(darktable.gui->expanded_groups) : NULL;
}

gchar *dt_grouping_get_collapsed_sql_list(void)
{
  return darktable.gui ? _id_set_to_sql_list(darktable.gui->collapsed_groups) : NULL;
}

dt_imgid_t dt_grouping_get_single_expanded_group(void)
{
  if(!darktable.gui || !darktable.gui->expanded_groups
     || g_hash_table_size(darktable.gui->expanded_groups) != 1)
    return NO_IMGID;

  GHashTableIter iter;
  gpointer key = NULL;
  g_hash_table_iter_init(&iter, darktable.gui->expanded_groups);
  if(g_hash_table_iter_next(&iter, &key, NULL))
    return GPOINTER_TO_INT(key);
  return NO_IMGID;
}

gboolean dt_grouping_image_has_subframe_crop(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid) || !darktable.db)
    return FALSE;

  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT h.op_params, h.enabled FROM main.history h "
     "JOIN main.images i ON i.id = h.imgid "
     "WHERE h.imgid = ?1 AND h.operation = 'crop' AND h.num < IFNULL(i.history_end, 0) "
     "ORDER BY h.num DESC LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  gboolean has_crop = FALSE;
  if(stmt && sqlite3_step(stmt) == SQLITE_ROW)
  {
    const void *blob = sqlite3_column_blob(stmt, 0);
    const int bytes = sqlite3_column_bytes(stmt, 0);
    const int enabled = sqlite3_column_int(stmt, 1);
    if(enabled && blob && bytes >= 16)
    {
      float coords[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
      memcpy(coords, blob, sizeof(coords));
      has_crop = (coords[0] > 0.001f || coords[1] > 0.001f
                  || coords[2] < 0.999f || coords[3] < 0.999f);
    }
  }
  if(stmt) sqlite3_finalize(stmt);
  return has_crop;
}

gboolean dt_grouping_get_strip_info(const dt_imgid_t group_id,
                                    dt_imgid_t *out_overview_id,
                                    int *out_frame_count)
{
  if(out_overview_id) *out_overview_id = NO_IMGID;
  if(out_frame_count) *out_frame_count = 0;
  if(!dt_is_valid_imgid(group_id) || !darktable.db)
    return FALSE;

  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT id, film_id, filename FROM main.images "
     "WHERE group_id = ?1 ORDER BY version ASC, id ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, group_id);

  dt_imgid_t ids[64];
  int cnt = 0;
  int ref_film = -1;
  gchar *ref_fname = NULL;
  gboolean same_file = TRUE;

  while(stmt && sqlite3_step(stmt) == SQLITE_ROW && cnt < 64)
  {
    const dt_imgid_t id = sqlite3_column_int(stmt, 0);
    const int fid = sqlite3_column_int(stmt, 1);
    const char *fn = (const char *)sqlite3_column_text(stmt, 2);
    if(cnt == 0)
    {
      ref_film = fid;
      ref_fname = g_strdup(fn ? fn : "");
    }
    else if(fid != ref_film || g_strcmp0(ref_fname, fn ? fn : "") != 0)
    {
      same_file = FALSE;
    }
    ids[cnt++] = id;
  }
  if(stmt) sqlite3_finalize(stmt);
  g_free(ref_fname);

  if(!same_file || cnt < 2)
    return FALSE;

  dt_imgid_t overview_id = NO_IMGID;
  int frame_count = 0;
  for(int i = 0; i < cnt; i++)
  {
    if(dt_grouping_image_has_subframe_crop(ids[i]))
      frame_count++;
    else if(!dt_is_valid_imgid(overview_id) || ids[i] == group_id)
      overview_id = ids[i];
  }

  if(dt_is_valid_imgid(overview_id) && frame_count >= 1)
  {
    if(out_overview_id) *out_overview_id = overview_id;
    if(out_frame_count) *out_frame_count = frame_count;
    return TRUE;
  }
  return FALSE;
}

gboolean dt_grouping_is_strip_overview(const dt_imgid_t imgid)
{
  if(!dt_is_valid_imgid(imgid)) return FALSE;
  const dt_image_t *img = dt_image_cache_get(imgid, 'r');
  const dt_imgid_t gid = img ? img->group_id : NO_IMGID;
  dt_image_cache_read_release(img);
  if(!dt_is_valid_imgid(gid)) return FALSE;

  dt_imgid_t ov_id = NO_IMGID;
  if(!dt_grouping_get_strip_info(gid, &ov_id, NULL))
    return FALSE;
  return (ov_id == imgid);
}

void dt_grouping_migrate_legacy_split_groups(void)
{
  static gboolean migrating = FALSE;
  if(migrating || !darktable.db || !darktable.iop || !darktable.undo) return;
  migrating = TRUE;
  gboolean any_migrated = FALSE;

  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  GList *candidates = NULL;

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT group_id FROM main.images "
     "GROUP BY group_id "
     "HAVING COUNT(*) >= 2 AND MIN(film_id) = MAX(film_id) AND MIN(filename) = MAX(filename)",
     -1, &stmt, NULL);
  while(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    candidates = g_list_prepend(candidates, GINT_TO_POINTER(sqlite3_column_int(stmt, 0)));
  if(stmt) sqlite3_finalize(stmt);

  for(GList *l = candidates; l; l = g_list_next(l))
  {
    const dt_imgid_t gid = GPOINTER_TO_INT(l->data);
    dt_imgid_t pool[64];
    int K = 0;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "SELECT id FROM main.images WHERE group_id = ?1 ORDER BY version ASC, id ASC",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, gid);
    while(stmt && sqlite3_step(stmt) == SQLITE_ROW && K < 63)
      pool[K++] = sqlite3_column_int(stmt, 0);
    if(stmt) sqlite3_finalize(stmt);

    if(K < 2) continue;

    gboolean all_cropped = TRUE;
    for(int i = 0; i < K; i++)
    {
      if(!dt_grouping_image_has_subframe_crop(pool[i]))
      {
        all_cropped = FALSE;
        break;
      }
    }
    if(!all_cropped) continue;

    const gboolean was_expanded = dt_grouping_is_group_expanded(gid);
    const dt_imgid_t tail_id = dt_image_duplicate_with_version(pool[K - 1], -1);
    if(!dt_is_valid_imgid(tail_id)) continue;

    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_hist", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_masks", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_modord", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_clabel", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_img", NULL, NULL, NULL);

    DT_DEBUG_SQLITE3_EXEC(db, "CREATE TEMP TABLE dt_mig_hist AS SELECT * FROM main.history WHERE 0", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "CREATE TEMP TABLE dt_mig_masks AS SELECT * FROM main.masks_history WHERE 0", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "CREATE TEMP TABLE dt_mig_modord AS SELECT * FROM main.module_order WHERE 0", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "CREATE TEMP TABLE dt_mig_clabel AS SELECT * FROM main.color_labels WHERE 0", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "CREATE TEMP TABLE dt_mig_img AS SELECT id, history_end, flags FROM main.images WHERE 0", NULL, NULL, NULL);

    for(int i = 0; i < K; i++)
    {
      const dt_imgid_t sid = pool[i];
      DT_DEBUG_SQLITE3_PREPARE_V2(db, "INSERT INTO temp.dt_mig_hist SELECT * FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "INSERT INTO temp.dt_mig_masks SELECT * FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "INSERT INTO temp.dt_mig_modord SELECT * FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "INSERT INTO temp.dt_mig_clabel SELECT * FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "INSERT INTO temp.dt_mig_img SELECT id, history_end, flags FROM main.images WHERE id = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
      sqlite3_step(stmt); sqlite3_finalize(stmt);
    }

    dt_imgid_t slots[64];
    for(int i = 0; i < K; i++) slots[i] = pool[i];
    slots[K] = tail_id;

    /* Shift frames 0..K-1 -> slots[1..K] */
    for(int i = K; i >= 1; i--)
    {
      const dt_imgid_t dst = slots[i];
      const dt_imgid_t src = pool[i - 1];

      dt_database_start_transaction(darktable.db);
      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
        "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
        "SELECT ?1, num, module, operation, op_params, enabled, "
        "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited "
        "FROM temp.dt_mig_hist WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, src);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.masks_history (imgid, num, formid, form, name, version, points, points_count, source) "
        "SELECT ?1, num, formid, form, name, version, points, points_count, source "
        "FROM temp.dt_mig_masks WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, src);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.module_order (imgid, version, iop_list) "
        "SELECT ?1, version, iop_list FROM temp.dt_mig_modord WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, src);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT OR IGNORE INTO main.color_labels (imgid, color) "
        "SELECT ?1, color FROM temp.dt_mig_clabel WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, src);
      sqlite3_step(stmt); sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "UPDATE main.images SET "
        "history_end = IFNULL((SELECT history_end FROM temp.dt_mig_img WHERE id = ?2), history_end), "
        "flags = IFNULL((SELECT flags | 512 | 2048 FROM temp.dt_mig_img WHERE id = ?2), flags | 512 | 2048), "
        "aspect_ratio = 0.0 "
        "WHERE id = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dst);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, src);
      sqlite3_step(stmt); sqlite3_finalize(stmt);
      dt_database_release_transaction(darktable.db);

      char vname[64];
      snprintf(vname, sizeof(vname), _("frame %d"), i);
      dt_metadata_set(dst, "Xmp.darktable.version_name", vname, FALSE);
      dt_history_hash_write_from_history(dst, DT_HISTORY_HASH_CURRENT);
      dt_mipmap_cache_remove(dst);
      dt_image_update_final_size(dst);
      dt_image_cache_unset_change_timestamp(dst);
      dt_image_synch_xmp(dst);
    }

    /* Convert slots[0] (version 0) into uncropped strip overview representative */
    const dt_imgid_t ov_id = slots[0];
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "UPDATE main.history SET enabled = 0 WHERE imgid = ?1 AND operation = 'crop'", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, ov_id);
    sqlite3_step(stmt); sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "UPDATE main.images SET aspect_ratio = 0.0, flags = flags | 512 | 2048 WHERE id = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, ov_id);
    sqlite3_step(stmt); sqlite3_finalize(stmt);

    dt_image_t *ov_img = dt_image_cache_get(ov_id, 'w');
    if(ov_img)
    {
      ov_img->aspect_ratio = 0.0f;
      ov_img->flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
      dt_image_cache_write_release(ov_img, DT_IMAGE_CACHE_RELAXED);
    }

    dt_metadata_set(ov_id, "Xmp.darktable.version_name", _("strip overview"), FALSE);
    dt_history_hash_write_from_history(ov_id, DT_HISTORY_HASH_CURRENT);
    dt_mipmap_cache_remove(ov_id);
    dt_image_update_final_size(ov_id);
    dt_image_cache_unset_change_timestamp(ov_id);
    dt_image_synch_xmp(ov_id);

    for(int i = 0; i <= K; i++)
      dt_grouping_add_to_group(ov_id, slots[i]);
    dt_grouping_change_representative(ov_id);
    dt_grouping_set_group_expanded(gid, FALSE);
    dt_grouping_set_group_expanded(ov_id, was_expanded);

    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_hist", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_masks", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_modord", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_clabel", NULL, NULL, NULL);
    DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_mig_img", NULL, NULL, NULL);
    any_migrated = TRUE;
  }

  g_list_free(candidates);
  if(any_migrated)
  {
    dt_undo_clear(darktable.undo, DT_UNDO_DUPLICATE);
    if(darktable.collection)
      dt_collection_update_query(darktable.collection,
                                 DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
  }
  migrating = FALSE;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
