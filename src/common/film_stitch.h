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

#pragma once

#include <glib.h>
#include <stdint.h>

struct _dt_job_t;

typedef struct dt_film_stitch_params_t
{
  gboolean allow_rotation;
  gboolean gain_comp;
  gboolean copy_history;
  int scale_idx; /* 0 = 100%, 1 = 75%, 2 = 50% */
} dt_film_stitch_params_t;

gboolean dt_film_stitch_validate(GList **imgs, gchar **err_msg);

int32_t dt_film_stitch_execute(struct _dt_job_t *job,
                               GList *imgs,
                               const dt_film_stitch_params_t *p);
