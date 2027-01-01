/*
    This file is part of darktable,
    Copyright (C) 2020-2026 darktable developers.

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
#include "common/color_picker.h"
#include "common/darktable.h"
#include "common/opencl.h"
#ifdef HAVE_DT_GPU
#include "common/gpu/gpu_ops.h"
#endif
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_math.h"
#include "develop/imageop_gui.h"
#include "develop/openmp_maths.h"
#include "dtgtk/button.h"
#include "dtgtk/resetlabel.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "gui/presets.h"
#include "gui/color_picker_proxy.h"
#include "iop/iop_api.h"

#include <glib.h>
#include <math.h>
#include <stdlib.h>

#define THRESHOLD 2.3283064365386963e-10f // -32 EV
/* Classic negadoctor uses 6% Dmin toe clip to compensate its steep (1 - 10^-u) toe slope;
   Cineon mode already has a dedicated Hurter-Driffield shadow toe, so it uses a gentle 2%
   rebate-grain clip (0.98f) that keeps film borders black without crushing dark tree shadows. */
#define DT_NEGADOCTOR_DMIN_CLIP_CLASSIC 0.94f
#define DT_NEGADOCTOR_DMIN_CLIP_CINEON  0.98f
/* Robust percentile histogram constants for dust- and border-immune Dmax / offset picking */
#define DT_NEGADOCTOR_HIST_BINS 4096
#define DT_NEGADOCTOR_HIST_MIN  2.0e-4f
#define DT_NEGADOCTOR_HIST_MAX  4.0f
#define DT_NEGADOCTOR_LOW_PCT   0.005
#define DT_NEGADOCTOR_HIGH_PCT  0.995


DT_MODULE_INTROSPECTION(4, dt_iop_negadoctor_params_t)


typedef enum dt_iop_negadoctor_filmstock_t
{
  DT_FILMSTOCK_NB = 0,   // $DESCRIPTION: "black and white film"
  DT_FILMSTOCK_COLOR = 1 // $DESCRIPTION: "color film"
} dt_iop_negadoctor_filmstock_t;


typedef enum dt_iop_negadoctor_engine_t
{
  DT_NEGADOCTOR_ENGINE_CLASSIC = 0, // $DESCRIPTION: "classic paper simulation"
  DT_NEGADOCTOR_ENGINE_CINEON  = 1  // $DESCRIPTION: "Kodak Cineon (direct contrast + exposure)"
} dt_iop_negadoctor_engine_t;


typedef enum dt_iop_negadoctor_scanner_t
{
  DT_NEGADOCTOR_SCANNER_AUTO = 0, // $DESCRIPTION: "auto-detect (EXIF)"
  DT_NEGADOCTOR_SCANNER_OFF  = 1, // $DESCRIPTION: "off (other scanners)"
  DT_NEGADOCTOR_SCANNER_V700 = 2, // $DESCRIPTION: "Epson V700 / V750 (CCFL)"
  DT_NEGADOCTOR_SCANNER_V800 = 3  // $DESCRIPTION: "Epson V800 / V850 (LED)"
} dt_iop_negadoctor_scanner_t;


typedef struct dt_iop_negadoctor_params_t
{
  dt_iop_negadoctor_filmstock_t film_stock; /* $DEFAULT: DT_FILMSTOCK_COLOR $DESCRIPTION: "film stock" */
  float Dmin[4];                            /* color of film substrate
                                               $MIN: 0.00001 $MAX: 1.5 $DEFAULT: 1.0 */
  float wb_high[4];                         /* white balance RGB coeffs (illuminant)
                                               $MIN: 0.25 $MAX: 2 $DEFAULT: 1.0 */
  float wb_low[4];                          /* white balance RGB offsets (base light)
                                               $MIN: 0.25 $MAX: 2 $DEFAULT: 1.0 */
  float D_max;                              /* max density of film
                                               $MIN: 0.1 $MAX: 6 $DEFAULT: 1.60 */
  float offset;                             /* inversion offset
                                               $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "scan exposure bias" */
  float black;                              /* display black level
                                               $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "paper black (density correction)" */
  float gamma;                              /* display gamma / contrast
                                               $MIN: 1.0 $MAX: 8.0 $DEFAULT: 4.0 $DESCRIPTION: "paper grade (gamma)" */
  float soft_clip;                          /* highlights roll-off
                                               $MIN: 0.0001 $MAX: 1.0 $DEFAULT: 0.75 $DESCRIPTION: "paper gloss (specular highlights)" */
  float exposure;                           /* extra exposure
                                               $MIN: 0.25 $MAX: 4.0 $DEFAULT: 1.0 $DESCRIPTION: "print exposure adjustment" */
  dt_iop_negadoctor_engine_t engine;        /* inversion & mask removal engine
                                               $DEFAULT: DT_NEGADOCTOR_ENGINE_CINEON $DESCRIPTION: "inversion engine" */
  float crosstalk;                          /* Epson single-light RGB de-crosstalk strength
                                               $MIN: 0.0 $MAX: 1.5 $DEFAULT: 1.0 $DESCRIPTION: "Epson light RGB de-crosstalk" */
  float highlight_desat;                    /* highlight roll-off clean white desaturation
                                               $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.50 $DESCRIPTION: "highlight clean white (anti-cyan-green)" */
  dt_iop_negadoctor_scanner_t scanner_profile; /* EXIF scanner light source profile
                                                  $DEFAULT: DT_NEGADOCTOR_SCANNER_AUTO $DESCRIPTION: "scanner light source" */
} dt_iop_negadoctor_params_t;


typedef struct dt_iop_negadoctor_data_t
{
  dt_aligned_pixel_t Dmin;                // color of film substrate
  dt_aligned_pixel_t wb_high;             // white balance RGB coeffs / Dmax
  dt_aligned_pixel_t offset;              // inversion offset
  dt_aligned_pixel_t mat_r0;              // 3x3 Epson RGB de-crosstalk row 0
  dt_aligned_pixel_t mat_r1;              // 3x3 Epson RGB de-crosstalk row 1
  dt_aligned_pixel_t mat_r2;              // 3x3 Epson RGB de-crosstalk row 2
  float black;                            // Classic FMA term or Cineon shadow toe fine-tune
  float gamma;                            // Classic gamma or Cineon mid-gray contrast exponent (gamma/4)
  float soft_clip;                        // highlights roll-off
  float soft_clip_comp;                   // 1 - softclip, complement to 1
  float exposure;                         // print exposure factor
  float red_tail_eps;                     // >705nm Cyan-transparent deep-red leakage compensation
  float highlight_desat;                  // 0..1 specular highlight clean-white roll-off
  int engine;                             // 0 = Classic negadoctor, 1 = Kodak Cineon (direct contrast + exposure)
  int is_color;                           // 1 for DT_FILMSTOCK_COLOR, 0 for DT_FILMSTOCK_NB
} dt_iop_negadoctor_data_t;


typedef struct dt_iop_negadoctor_gui_data_t
{
  GtkNotebook *notebook;
  GtkWidget *page_corrections;
  GtkWidget *page_print;
  GtkWidget *print_section_paper;
  GtkWidget *print_section_printer;
  GtkWidget *film_stock;
  GtkWidget *engine;
  GtkWidget *Dmin_R, *Dmin_G, *Dmin_B;
  GtkWidget *crosstalk_section;
  GtkWidget *scanner_profile;
  GtkWidget *crosstalk;
  GtkWidget *highlight_desat;
  GtkWidget *wb_high_R, *wb_high_G, *wb_high_B;
  GtkWidget *wb_low_R, *wb_low_G, *wb_low_B;
  GtkWidget *D_max;
  GtkWidget *offset;
  GtkWidget *black, *gamma, *soft_clip, *exposure;
  GtkWidget *Dmin_picker, *Dmin_sampler;
  GtkWidget *WB_high_picker, *WB_high_sampler;
  GtkWidget *WB_low_picker, *WB_low_sampler;
  /* Robust percentile stats computed from the active picker box on the preview pipe */
  float robust_min[4];
  float robust_max[4];
  float robust_hi_density[4];
  float robust_lo_density[4];
  gboolean has_robust_stats;
  gboolean has_robust_hi_density;
  gboolean has_robust_lo_density;
  /* Full-strip preview input buffer captured while crop/split is focused */
  float *preview_strip_buf;
  size_t preview_strip_cap;
  int preview_strip_w;
  int preview_strip_h;
  dt_imgid_t preview_strip_imgid;
} dt_iop_negadoctor_gui_data_t;


typedef struct dt_iop_negadoctor_global_data_t
{
  int kernel_negadoctor;
} dt_iop_negadoctor_global_data_t;


const char *name()
{
  return _("negadoctor");
}

const char *aliases()
{
  return _("film|invert|negative|scan");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self, _("invert film negative scans and simulate printing on paper"),
                                      _("corrective and creative"),
                                      _("linear, RGB, display-referred"),
                                      _("non-linear, RGB"),
                                      _("non-linear, RGB, display-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ALLOW_TILING | IOP_FLAGS_ONE_INSTANCE;
}


int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}


dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

static inline float _negadoctor_eff_offset(const float offset)
{
  return (fabsf(offset) >= 0.015f) ? offset : -0.04f;
}

/* Physical Hurter-Driffield / Kodak Cineon S-curve carrier with non-zero linear shadow toe:
   w(u) = u^3.55 + 0.038 * u  (w(0) = 0, w(1) = 1.038)
   L0(u) = (1.6936416f * w) / (w + 0.720f) */
static inline float _cineon_hd_base(const float u)
{
  if(u <= 0.0f) return 0.0f;
  const float uc = fminf(u, 2.2f);
  const float w = powf(uc, 3.55f) + 0.038f * uc;
  return (1.6936416f * w) / (w + 0.720f);
}

static dt_iop_negadoctor_scanner_t _negadoctor_detect_scanner_from_image(const dt_image_t *const img)
{
  if(!img) return DT_NEGADOCTOR_SCANNER_OFF;

  char combined[512];
  g_snprintf(combined, sizeof(combined), "%s %s %s %s",
             img->exif_maker, img->exif_model, img->camera_maker, img->camera_model);
  gchar *low = g_ascii_strdown(combined, -1);
  if(!low) return DT_NEGADOCTOR_SCANNER_OFF;

  dt_iop_negadoctor_scanner_t detected = DT_NEGADOCTOR_SCANNER_OFF;
  if(strstr(low, "v800") || strstr(low, "v850") || strstr(low, "gt-x980") || strstr(low, "gtx980"))
    detected = DT_NEGADOCTOR_SCANNER_V800;
  else if(strstr(low, "v700") || strstr(low, "v750")
          || strstr(low, "gt-x900") || strstr(low, "gtx900")
          || strstr(low, "gt-x970") || strstr(low, "gtx970"))
    detected = DT_NEGADOCTOR_SCANNER_V700;

  g_free(low);
  return detected;
}

static inline dt_iop_negadoctor_scanner_t _negadoctor_resolve_scanner(const dt_iop_negadoctor_params_t *const p,
                                                                      const dt_image_t *const img)
{
  if(!p) return DT_NEGADOCTOR_SCANNER_OFF;
  if(!dt_conf_get_bool("plugins/darkroom/negadoctor/epson_decrosstalk"))
    return DT_NEGADOCTOR_SCANNER_OFF;
  if(p->scanner_profile == DT_NEGADOCTOR_SCANNER_AUTO)
    return _negadoctor_detect_scanner_from_image(img);
  return p->scanner_profile;
}

/* Spectral-physics-informed RGB de-crosstalk models differentiated by scanner light source:
   - V700/V750 (Tri-band Rare-Earth CCFL: 436nm Blue / 546nm narrow Tb3+ Green / 611nm Eu3+ Red):
     Narrow 546nm green peak with spectral valleys -> lower G crosstalk; shorter 611nm red peak
     overlaps Magenta tail -> stronger R<-G unmixing but gentler Red slope boost (no >685nm tail).
   - V800/V850 (Blue-pumped Broadband White Phosphor LED: 450nm Blue + 500-720nm continuous dome):
     Broad 80-100nm effective G/R bands without valleys -> stronger G unmixing & stronger Red
     slope recovery against >685nm Cyan-transparent phosphor tail.
   - Other scanners (OFF): strict identity matrix M = I3. */
static inline void _build_epson_crosstalk_model(const float Dmin[4],
                                                const dt_iop_negadoctor_filmstock_t film_stock,
                                                const dt_iop_negadoctor_scanner_t scanner,
                                                const float crosstalk,
                                                dt_aligned_pixel_t r0,
                                                dt_aligned_pixel_t r1,
                                                dt_aligned_pixel_t r2,
                                                float *const out_red_tail_eps)
{
  if(film_stock != DT_FILMSTOCK_COLOR
     || scanner == DT_NEGADOCTOR_SCANNER_OFF
     || scanner == DT_NEGADOCTOR_SCANNER_AUTO
     || crosstalk <= 1e-5f)
  {
    r0[0] = 1.0f; r0[1] = 0.0f; r0[2] = 0.0f; r0[3] = 0.0f;
    r1[0] = 0.0f; r1[1] = 1.0f; r1[2] = 0.0f; r1[3] = 0.0f;
    r2[0] = 0.0f; r2[1] = 0.0f; r2[2] = 1.0f; r2[3] = 0.0f;
    *out_red_tail_eps = 0.0f;
    return;
  }

  const float dR_min = fmaxf(Dmin[0], 1e-5f);
  const float dG_min = fmaxf(Dmin[1], 1e-5f);
  const float dB_min = fmaxf(Dmin[2], 1e-5f);
  const float mask_RG = CLAMP(log10f(dR_min / dG_min), 0.0f, 0.75f);
  const float mask_dB = CLAMP(log10f(dR_min / dB_min), 0.0f, 1.05f);
  const float mask_GB = fmaxf(0.0f, mask_dB - mask_RG);

  const float mask_gate = CLAMP(mask_dB / 0.20f, 0.0f, 1.0f);
  const float a = crosstalk * mask_gate;
  const float s = CLAMP((mask_dB - 0.45f) / 0.18f, 0.0f, 1.15f);
  const float dense_base = CLAMP((0.45f - dR_min) / 0.19f, 0.0f, 1.0f);

  float r_boost, g_cut, b_cut;
  float u00, u01, u02, u10, u11, u12, u20, u21, u22;

  if(scanner == DT_NEGADOCTOR_SCANNER_V700)
  {
    /* V700 / V750 (Tri-band Rare-Earth CCFL: 436 / 546 / 611 nm) */
    r_boost = CLAMP(0.038f + 0.056f * s + 0.056f * dense_base + 0.018f * fmaxf(0.0f, mask_RG - 0.36f), 0.0f, 0.170f);
    g_cut   = CLAMP(0.013f + 0.018f * s + 0.014f * dense_base, 0.0f, 0.052f);
    b_cut   = CLAMP(0.012f + 0.018f * s + 0.014f * dense_base - 0.006f * fmaxf(0.0f, 0.14f - mask_GB), 0.0f, 0.052f);

    u00 = 1.0f + 0.088f * a; u01 =       -0.088f * a; u02 =        0.000f * a;
    u10 =       -0.052f * a; u11 = 1.0f + 0.088f * a; u12 =       -0.036f * a;
    u20 =       -0.008f * a; u21 =       -0.072f * a; u22 = 1.0f + 0.080f * a;
  }
  else
  {
    /* V800 / V850 (Broadband White Phosphor LED: 450 nm + 500-720 nm continuous dome) */
    r_boost = CLAMP(0.058f + 0.078f * s + 0.075f * dense_base + 0.025f * fmaxf(0.0f, mask_RG - 0.36f), 0.0f, 0.220f);
    g_cut   = CLAMP(0.020f + 0.026f * s + 0.020f * dense_base, 0.0f, 0.075f);
    b_cut   = CLAMP(0.018f + 0.024f * s + 0.018f * dense_base - 0.008f * fmaxf(0.0f, 0.14f - mask_GB), 0.0f, 0.075f);

    u00 = 1.0f + 0.068f * a; u01 =       -0.068f * a; u02 =        0.000f * a;
    u10 =       -0.092f * a; u11 = 1.0f + 0.160f * a; u12 =       -0.068f * a;
    u20 =       -0.015f * a; u21 =       -0.105f * a; u22 = 1.0f + 0.120f * a;
  }

  const float gR = 1.0f + a * r_boost;
  const float gG = 1.0f - a * g_cut;
  const float gB = 1.0f - a * b_cut;

  r0[0] = u00 * gR; r0[1] = u01 * gG; r0[2] = u02 * gB; r0[3] = 0.0f;
  r1[0] = u10 * gR; r1[1] = u11 * gG; r1[2] = u12 * gB; r1[3] = 0.0f;
  r2[0] = u20 * gR; r2[1] = u21 * gG; r2[2] = u22 * gB; r2[3] = 0.0f;

  *out_red_tail_eps = 0.0f;
}

static inline void _negadoctor_compute_density(const dt_iop_negadoctor_params_t *const p,
                                               const dt_iop_negadoctor_scanner_t scanner,
                                               const float sample_rgb[4],
                                               dt_aligned_pixel_t corr_d)
{
  if(p->film_stock == DT_FILMSTOCK_NB)
  {
    const float Y = fmaxf(0.2126f * sample_rgb[0] + 0.7152f * sample_rgb[1] + 0.0722f * sample_rgb[2], THRESHOLD);
    const float dm = log10f(fmaxf(p->Dmin[0] / Y, 1e-20f));
    corr_d[0] = corr_d[1] = corr_d[2] = dm;
    corr_d[3] = 0.0f;
    return;
  }

  dt_aligned_pixel_t r0, r1, r2;
  float red_tail_eps = 0.0f;
  _build_epson_crosstalk_model(p->Dmin, p->film_stock, scanner, p->crosstalk, r0, r1, r2, &red_tail_eps);

  dt_aligned_pixel_t d_raw = { 0 };
  for(int c = 0; c < 3; c++)
  {
    const float cl = fmaxf(sample_rgb[c], THRESHOLD);
    float ratio = p->Dmin[c] / cl;
    if(c == 0 && red_tail_eps > 0.0f)
    {
      const float tR = cl / fmaxf(p->Dmin[0], 1e-5f);
      if(tR < 1.0f)
      {
        const float om = 1.0f - tR;
        const float pull = (red_tail_eps * om * om) / (tR + 0.035f);
        ratio /= fmaxf(0.35f, 1.0f - pull);
      }
    }
    d_raw[c] = log10f(fmaxf(ratio, 1e-20f));
  }

  corr_d[0] = r0[0] * d_raw[0] + r0[1] * d_raw[1] + r0[2] * d_raw[2];
  corr_d[1] = r1[0] * d_raw[0] + r1[1] * d_raw[1] + r1[2] * d_raw[2];
  corr_d[2] = r2[0] * d_raw[0] + r2[1] * d_raw[1] + r2[2] * d_raw[2];
  corr_d[3] = 0.0f;
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  typedef struct dt_iop_negadoctor_params_v2_t
  {
    dt_iop_negadoctor_filmstock_t film_stock;
    float Dmin[4];
    float wb_high[4];
    float wb_low[4];
    float D_max;
    float offset;
    float black;
    float gamma;
    float soft_clip;
    float exposure;
  } dt_iop_negadoctor_params_v2_t;

  if(old_version == 1 || old_version == 2)
  {
    dt_iop_negadoctor_params_v2_t v2 = { 0 };
    if(old_version == 1)
    {
      typedef struct dt_iop_negadoctor_params_v1_t
      {
        dt_iop_negadoctor_filmstock_t film_stock;
        dt_aligned_pixel_t Dmin;
        dt_aligned_pixel_t wb_high;
        dt_aligned_pixel_t wb_low;
        float D_max;
        float offset;
        float black;
        float gamma;
        float soft_clip;
        float exposure;
      } dt_iop_negadoctor_params_v1_t;

      const dt_iop_negadoctor_params_v1_t *o = (const dt_iop_negadoctor_params_v1_t *)old_params;
      v2.film_stock = o->film_stock;
      for(int c = 0; c < 4; c++)
      {
        v2.Dmin[c] = o->Dmin[c];
        v2.wb_high[c] = o->wb_high[c];
        v2.wb_low[c] = o->wb_low[c];
      }
      v2.D_max = o->D_max;
      v2.offset = o->offset;
      v2.black = o->black;
      v2.gamma = o->gamma;
      v2.soft_clip = o->soft_clip;
      v2.exposure = o->exposure;
    }
    else
    {
      memcpy(&v2, old_params, sizeof(dt_iop_negadoctor_params_v2_t));
    }

    dt_iop_negadoctor_params_t *n = malloc(sizeof(dt_iop_negadoctor_params_t));

    const gboolean is_untouched_v2_color_default =
      (v2.film_stock == DT_FILMSTOCK_COLOR
       && fabsf(v2.Dmin[0] - 1.00f) < 1e-3f
       && fabsf(v2.Dmin[1] - 0.45f) < 1e-3f
       && fabsf(v2.Dmin[2] - 0.25f) < 1e-3f
       && fabsf(v2.wb_high[0] - 1.0f) < 1e-3f
       && fabsf(v2.wb_high[1] - 1.0f) < 1e-3f
       && fabsf(v2.wb_high[2] - 1.0f) < 1e-3f
       && fabsf(v2.wb_low[0] - 1.0f) < 1e-3f
       && fabsf(v2.wb_low[1] - 1.0f) < 1e-3f
       && fabsf(v2.wb_low[2] - 1.0f) < 1e-3f
       && fabsf(v2.D_max - 2.046f) < 2e-3f
       && fabsf(v2.offset - (-0.05f)) < 1e-3f
       && fabsf(v2.black - 0.0755f) < 1e-3f
       && fabsf(v2.gamma - 4.0f) < 1e-3f
       && fabsf(v2.soft_clip - 0.75f) < 1e-3f
       && fabsf(v2.exposure - 0.9245f) < 2e-3f);

    n->film_stock = v2.film_stock;
    for(int c = 0; c < 4; c++)
    {
      n->Dmin[c] = v2.Dmin[c];
      n->wb_high[c] = v2.wb_high[c];
      n->wb_low[c] = v2.wb_low[c];
    }

    if(is_untouched_v2_color_default)
    {
      n->D_max = 1.60f;
      n->offset = 0.0f;
      n->black = 0.0f;
      n->gamma = 4.0f;
      n->soft_clip = 0.75f;
      n->exposure = 1.0f;
      n->engine = DT_NEGADOCTOR_ENGINE_CINEON;
      n->crosstalk = 1.0f;
      n->highlight_desat = 0.50f;
      n->scanner_profile = DT_NEGADOCTOR_SCANNER_AUTO;
    }
    else
    {
      n->D_max = v2.D_max;
      n->offset = v2.offset;
      n->black = v2.black;
      n->gamma = v2.gamma;
      n->soft_clip = v2.soft_clip;
      n->exposure = v2.exposure;
      n->engine = DT_NEGADOCTOR_ENGINE_CLASSIC;
      n->crosstalk = 0.0f;
      n->highlight_desat = 0.0f;
      n->scanner_profile = DT_NEGADOCTOR_SCANNER_OFF;
    }

    *new_params = n;
    *new_params_size = sizeof(dt_iop_negadoctor_params_t);
    *new_version = 4;
    return 0;
  }
  else if(old_version == 3)
  {
    typedef struct dt_iop_negadoctor_params_v3_t
    {
      dt_iop_negadoctor_filmstock_t film_stock;
      float Dmin[4];
      float wb_high[4];
      float wb_low[4];
      float D_max;
      float offset;
      float black;
      float gamma;
      float soft_clip;
      float exposure;
      dt_iop_negadoctor_engine_t engine;
      float crosstalk;
      float highlight_desat;
    } dt_iop_negadoctor_params_v3_t;

    const dt_iop_negadoctor_params_v3_t *o = (const dt_iop_negadoctor_params_v3_t *)old_params;
    dt_iop_negadoctor_params_t *n = malloc(sizeof(dt_iop_negadoctor_params_t));
    memcpy(n, o, sizeof(dt_iop_negadoctor_params_v3_t));
    n->scanner_profile = (n->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
                           ? DT_NEGADOCTOR_SCANNER_AUTO
                           : DT_NEGADOCTOR_SCANNER_OFF;

    *new_params = n;
    *new_params_size = sizeof(dt_iop_negadoctor_params_t);
    *new_version = 4;
    return 0;
  }
  return 1;
}

void commit_params(dt_iop_module_t *self, dt_iop_params_t *p1, dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_negadoctor_params_t *const p = (dt_iop_negadoctor_params_t *)p1;
  dt_iop_negadoctor_data_t *const d = piece->data;

  if(p->film_stock == DT_FILMSTOCK_COLOR)
  {
    for(size_t c = 0; c < 4; c++)
    {
      d->Dmin[c] = p->Dmin[c];
      d->wb_high[c] = p->wb_high[c] / p->D_max;
    }
    d->is_color = 1;
  }
  else
  {
    /* Pure monochrome B&W mode: ignore any RGB wb_high / wb_low color tinting */
    for(size_t c = 0; c < 4; c++)
    {
      d->Dmin[c] = p->Dmin[0];
      d->wb_high[c] = 1.0f / p->D_max;
    }
    d->is_color = 0;
  }

  const dt_image_t *const img = pipe ? &pipe->image : (self->dev ? &self->dev->image_storage : NULL);
  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, img);
  _build_epson_crosstalk_model(d->Dmin, p->film_stock, eff_scanner, p->crosstalk,
                               d->mat_r0, d->mat_r1, d->mat_r2, &d->red_tail_eps);

  /* Treat any non-zero engine value (including earlier test value 2) as Cineon direct Contrast+Exposure */
  d->engine = (p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC) ? 1 : 0;
  /* In Cineon mode, bypass the 75% matte-paper white clamp so highlights reach crisp pure white
     on screen, keeping only a subtle 92% top-end knee against harsh digital RGB clipping. */
  d->soft_clip = (d->engine != 0) ? 0.92f : p->soft_clip;
  d->soft_clip_comp = fmaxf(1.0f - d->soft_clip, 1e-4f);
  const gboolean epson_active = (d->is_color != 0 && d->engine != 0
                                 && (eff_scanner == DT_NEGADOCTOR_SCANNER_V700
                                     || eff_scanner == DT_NEGADOCTOR_SCANNER_V800));
  d->highlight_desat = epson_active ? CLAMP(p->highlight_desat, 0.0f, 1.0f) : 0.0f;

  const float eff_off = _negadoctor_eff_offset(p->offset);

  if(d->engine != 0)
  {
    /* Kodak Cineon + Direct Contrast & Exposure grading */
    if(d->is_color != 0)
    {
      for(size_t c = 0; c < 4; c++)
        d->offset[c] = p->wb_high[c] * (p->offset + eff_off * (p->wb_low[c] - 1.0f));
    }
    else
    {
      for(size_t c = 0; c < 4; c++)
        d->offset[c] = p->offset;
    }
    d->black = p->black;
    d->gamma = fmaxf(0.20f, p->gamma * 0.25f); /* contrast exponent around 0.200 mid-gray (1.0 at gamma=4.0) */
    d->exposure = powf(fmaxf(p->exposure, 0.05f), 1.5f);
  }
  else
  {
    /* Classic negadoctor paper simulation */
    if(d->is_color != 0)
    {
      for(size_t c = 0; c < 4; c++)
        d->offset[c] = p->wb_high[c] * p->offset * p->wb_low[c];
    }
    else
    {
      for(size_t c = 0; c < 4; c++)
        d->offset[c] = p->offset;
    }
    d->black = -p->exposure * (1.0f + p->black);
    d->exposure = p->exposure;
    d->gamma = p->gamma;
  }

  piece->extra_hash = dt_hash(DT_INITHASH, d, sizeof(*d));
}

static inline void _process_pixel(const dt_aligned_pixel_t pix_in,
                                  dt_aligned_pixel_t pix_out,
                                  const dt_iop_negadoctor_data_t *const restrict d)
{
  dt_aligned_pixel_t clamped;
  if(d->is_color == 0)
  {
    /* True monochrome luminance transmittance for B&W film scans (immune to stained/colored bases) */
    const float Y_in = MAX(0.2126f * pix_in[0] + 0.7152f * pix_in[1] + 0.0722f * pix_in[2], THRESHOLD);
    clamped[0] = clamped[1] = clamped[2] = Y_in;
    clamped[3] = MAX(pix_in[3], THRESHOLD);
  }
  else
  {
    for_each_channel(c)
      clamped[c] = MAX(pix_in[c], THRESHOLD);
  }

  dt_aligned_pixel_t ratio;
  for_each_channel(c)
    ratio[c] = d->Dmin[c] / clamped[c];

  /* Epson >705nm deep-red Cyan-transparent spectral leakage compensation for overexposed highlights */
  if(d->is_color != 0 && d->red_tail_eps > 0.0f)
  {
    const float tR = clamped[0] / fmaxf(d->Dmin[0], 1e-5f);
    if(tR < 1.0f)
    {
      const float om = 1.0f - tR;
      const float pull = (d->red_tail_eps * om * om) / (tR + 0.035f);
      ratio[0] /= fmaxf(0.35f, 1.0f - pull);
    }
  }

  dt_aligned_pixel_t d_raw;
  dt_vector_log2(ratio, d_raw);
  #define LOG2_to_LOG10 0.3010299956f
  for_each_channel(c)
    d_raw[c] *= LOG2_to_LOG10;

  dt_aligned_pixel_t d_corr;
  d_corr[0] = d->mat_r0[0] * d_raw[0] + d->mat_r0[1] * d_raw[1] + d->mat_r0[2] * d_raw[2];
  d_corr[1] = d->mat_r1[0] * d_raw[0] + d->mat_r1[1] * d_raw[1] + d->mat_r1[2] * d_raw[2];
  d_corr[2] = d->mat_r2[0] * d_raw[0] + d->mat_r2[1] * d_raw[1] + d->mat_r2[2] * d_raw[2];
  d_corr[3] = d_raw[3];

  dt_aligned_pixel_t print_val = { 0 };
  if(d->engine != 0)
  {
    for(int c = 0; c < 3; c++)
    {
      float u = d->wb_high[c] * d_corr[c] - d->offset[c];
      if(d->black < 0.0f) u = fmaxf(u + 0.22f * d->black, 0.0f);
      float L = _cineon_hd_base(u);
      L = (L > 0.0f) ? (0.200f * powf(L * 5.0f, d->gamma)) : 0.0f;
      if(d->black > 0.0f)
        L *= (1.0f + 1.8f * d->black * fmaxf(1.0f - L, 0.0f));
      print_val[c] = fmaxf(L * d->exposure, 0.0f);
    }
  }
  else
  {
    dt_aligned_pixel_t corrected_de;
    for_each_channel(c)
      corrected_de[c] = -d->wb_high[c] * d_corr[c] + d->offset[c];

    dt_aligned_pixel_t ten_to_x;
    dt_vector_exp10(corrected_de, ten_to_x);

    dt_aligned_pixel_t print_linear;
    dt_aligned_pixel_t gamma_vec;
    for_each_channel(c)
    {
      print_linear[c] = MAX(-(d->exposure * ten_to_x[c] + d->black), 0.0f);
      gamma_vec[c] = d->gamma;
    }
    dt_vector_powf(print_linear, gamma_vec, print_val);
  }

  /* Highlight compression (65% hue-preserving max-norm + 35% per-channel in Cineon mode) */
  const float sc = d->soft_clip;
  const float scc = d->soft_clip_comp;
  dt_aligned_pixel_t clipped_arg;
  dt_aligned_pixel_t e_to_arg;
  for_each_channel(c)
    clipped_arg[c] = -(print_val[c] - sc) / scc * 1.44269504f;
  dt_vector_exp2(clipped_arg, e_to_arg);

  dt_aligned_pixel_t comp_ch;
  for_each_channel(c)
  {
    comp_ch[c] = (print_val[c] > sc)
      ? sc + (1.0f - e_to_arg[c]) * scc
      : print_val[c];
  }

  if(d->engine != 0)
  {
    const float peak = fmaxf(print_val[0], fmaxf(print_val[1], print_val[2]));
    float norm_scale = 1.0f;
    if(peak > sc)
    {
      const float peak_c = sc + (1.0f - expf(-(peak - sc) / scc)) * scc;
      norm_scale = peak_c / fmaxf(peak, 1e-6f);
    }
    for(int c = 0; c < 3; c++)
      pix_out[c] = 0.65f * (print_val[c] * norm_scale) + 0.35f * comp_ch[c];
  }
  else
  {
    for(int c = 0; c < 3; c++)
      pix_out[c] = comp_ch[c];
  }

  /* C^2-smooth Hermite highlight clean-white roll-off (decoupled from 0.92 soft_clip in Cineon) */
  if(d->highlight_desat > 0.0f)
  {
    const float Y = 0.2126f * pix_out[0] + 0.7152f * pix_out[1] + 0.0722f * pix_out[2];
    const float hi_start = (d->engine != 0) ? 0.45f : (0.62f * sc);
    if(Y > hi_start)
    {
      const float hi_end = (d->engine != 0) ? 0.93f : (sc + 0.72f * scc);
      const float hi_span = fmaxf(hi_end - hi_start, 1e-4f);
      const float uh = CLAMP((Y - hi_start) / hi_span, 0.0f, 1.0f);
      const float t = uh * uh * (3.0f - 2.0f * uh) * d->highlight_desat;
      const float omt = 1.0f - t;
      pix_out[0] = omt * pix_out[0] + t * Y;
      pix_out[1] = omt * pix_out[1] + t * Y;
      pix_out[2] = omt * pix_out[2] + t * Y;
    }
  }

  if(d->is_color == 0)
  {
    pix_out[1] = pix_out[0];
    pix_out[2] = pix_out[0];
  }
  pix_out[3] = pix_in[3];
}

static void _negadoctor_sample_robust_picker(dt_iop_module_t *const self,
                                             dt_dev_pixelpipe_iop_t *const piece,
                                             const float *const in,
                                             const dt_iop_roi_t *const roi_in)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  if(!g || !self->dev || !self->dev->gui_attached
     || piece->pipe != self->dev->preview_pipe
     || self->request_color_pick == DT_REQUEST_COLORPICK_OFF
     || !darktable.lib->proxy.colorpicker.primary_sample)
    return;

  int box[4] = { 0 };
  if(dt_color_picker_box(self, roi_in,
                         darktable.lib->proxy.colorpicker.primary_sample,
                         PIXELPIPE_PICKER_INPUT, box))
  {
    g->has_robust_stats = FALSE;
    g->has_robust_hi_density = FALSE;
    return;
  }

  const int x0 = CLAMP(box[0], 0, roi_in->width);
  const int y0 = CLAMP(box[1], 0, roi_in->height);
  const int x1 = CLAMP(box[2], 0, roi_in->width);
  const int y1 = CLAMP(box[3], 0, roi_in->height);
  if(x1 <= x0 || y1 <= y0)
  {
    g->has_robust_stats = FALSE;
    g->has_robust_hi_density = FALSE;
    return;
  }

  uint32_t *hist = (uint32_t *)calloc(3 * DT_NEGADOCTOR_HIST_BINS, sizeof(uint32_t));
  if(!hist)
  {
    g->has_robust_stats = FALSE;
    g->has_robust_hi_density = FALSE;
    return;
  }

  const float log_min = log10f(DT_NEGADOCTOR_HIST_MIN);
  const float log_max = log10f(DT_NEGADOCTOR_HIST_MAX);
  const float inv_span = (float)(DT_NEGADOCTOR_HIST_BINS - 1) / (log_max - log_min);
  size_t valid_count[3] = { 0, 0, 0 };

  for(int y = y0; y < y1; y++)
  {
    const float *row = in + ((size_t)y * roi_in->width + x0) * 4;
    for(int x = x0; x < x1; x++, row += 4)
    {
      for(int c = 0; c < 3; c++)
      {
        const float v = row[c];
        if(!(v > DT_NEGADOCTOR_HIST_MIN) || !isfinite(v))
          continue;
        float lv = (v >= DT_NEGADOCTOR_HIST_MAX) ? log_max : log10f(v);
        int bin = (int)((lv - log_min) * inv_span + 0.5f);
        bin = CLAMP(bin, 0, DT_NEGADOCTOR_HIST_BINS - 1);
        hist[c * DT_NEGADOCTOR_HIST_BINS + bin]++;
        valid_count[c]++;
      }
    }
  }

  gboolean ok = TRUE;
  const float bin_step = (log_max - log_min) / (float)(DT_NEGADOCTOR_HIST_BINS - 1);
  float hi_zone_trans[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  float lo_zone_trans[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  for(int c = 0; c < 3; c++)
  {
    if(valid_count[c] == 0)
    {
      ok = FALSE;
      break;
    }
    const size_t target_low     = (size_t)((double)valid_count[c] * DT_NEGADOCTOR_LOW_PCT);
    const size_t target_hi_zone = (size_t)((double)valid_count[c] * 0.06);
    const size_t target_lo_zone = (size_t)((double)valid_count[c] * 0.78);
    const size_t target_high    = (size_t)((double)valid_count[c] * DT_NEGADOCTOR_HIGH_PCT);
    const uint32_t *ch = hist + c * DT_NEGADOCTOR_HIST_BINS;

    size_t acc = 0;
    int low_bin = 0;
    int hi_zone_bin = 0;
    int lo_zone_bin = DT_NEGADOCTOR_HIST_BINS - 1;
    int high_bin = DT_NEGADOCTOR_HIST_BINS - 1;
    gboolean found_low = FALSE;
    gboolean found_hi_zone = FALSE;
    gboolean found_lo_zone = FALSE;
    for(int b = 0; b < DT_NEGADOCTOR_HIST_BINS; b++)
    {
      acc += ch[b];
      if(!found_low && acc > target_low)
      {
        low_bin = b;
        found_low = TRUE;
      }
      if(!found_hi_zone && acc > target_hi_zone)
      {
        hi_zone_bin = b;
        found_hi_zone = TRUE;
      }
      if(!found_lo_zone && acc > target_lo_zone)
      {
        lo_zone_bin = b;
        found_lo_zone = TRUE;
      }
      if(acc > target_high)
      {
        high_bin = b;
        break;
      }
    }
    g->robust_min[c] = powf(10.0f, log_min + (float)low_bin * bin_step);
    hi_zone_trans[c] = powf(10.0f, log_min + (float)hi_zone_bin * bin_step);
    lo_zone_trans[c] = powf(10.0f, log_min + (float)lo_zone_bin * bin_step);
    g->robust_max[c] = powf(10.0f, log_min + (float)high_bin * bin_step);
  }
  g->robust_min[3] = 0.0f;
  g->robust_max[3] = 1.0f;
  g->has_robust_stats = ok;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;

  /* Sample actual HIGHLIGHT pixels (top 16% optical density) AND SHADOW pixels (bottom 22%
     exposed shadow density above unexposed rebate) so full-frame WB_high / WB_low picking
     measures real highlights and shadows instead of whole-image scene average. */
  if(ok && self->params)
  {
    const dt_iop_negadoctor_params_t *const p = (const dt_iop_negadoctor_params_t *)self->params;
    const dt_image_t *const img = piece && piece->pipe ? &piece->pipe->image : (self->dev ? &self->dev->image_storage : NULL);
    const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, img);
    dt_aligned_pixel_t cd_hi_top = { 0 };
    dt_aligned_pixel_t cd_hi_lo  = { 0 };
    dt_aligned_pixel_t cd_sh_hi  = { 0 };
    dt_aligned_pixel_t cd_sh_lo  = { 0 };
    _negadoctor_compute_density(p, eff_scanner, g->robust_min, cd_hi_top);
    _negadoctor_compute_density(p, eff_scanner, hi_zone_trans, cd_hi_lo);
    _negadoctor_compute_density(p, eff_scanner, lo_zone_trans, cd_sh_hi);
    _negadoctor_compute_density(p, eff_scanner, g->robust_max, cd_sh_lo);
    const float m_top = (cd_hi_top[0] + cd_hi_top[1] + cd_hi_top[2]) * (1.0f / 3.0f);
    const float m_lo  = fmaxf(0.05f, (cd_hi_lo[0] + cd_hi_lo[1] + cd_hi_lo[2]) * (1.0f / 3.0f) - 0.02f);
    const float m_hi  = m_top + 0.02f;
    const float base_br = fmaxf(0.0f, cd_hi_top[2] - cd_hi_top[0]);

    const float s_lo = fmaxf(0.015f, (cd_sh_lo[0] + cd_sh_lo[1] + cd_sh_lo[2]) * (1.0f / 3.0f) + 0.008f);
    const float s_hi = fmaxf(s_lo + 0.06f, (cd_sh_hi[0] + cd_sh_hi[1] + cd_sh_hi[2]) * (1.0f / 3.0f) + 0.02f);

    const int step_x = MAX(1, (x1 - x0) / 320);
    const int step_y = MAX(1, (y1 - y0) / 320);
    double wsum_hi[3] = { 0.0, 0.0, 0.0 };
    double tw_hi = 0.0;
    double wsum_lo[3] = { 0.0, 0.0, 0.0 };
    double tw_lo = 0.0;

    for(int y = y0; y < y1; y += step_y)
    {
      const float *row_base = in + (size_t)y * roi_in->width * 4;
      for(int x = x0; x < x1; x += step_x)
      {
        const float *px = row_base + (size_t)x * 4;
        if(!(px[0] > DT_NEGADOCTOR_HIST_MIN) || !(px[1] > DT_NEGADOCTOR_HIST_MIN) || !(px[2] > DT_NEGADOCTOR_HIST_MIN)
           || px[0] >= 0.94f || px[1] >= 0.94f || px[2] >= 0.94f)
          continue;

        dt_aligned_pixel_t cd = { 0 };
        _negadoctor_compute_density(p, eff_scanner, px, cd);
        const float m = (cd[0] + cd[1] + cd[2]) * (1.0f / 3.0f);
        const float cmax = fmaxf(cd[0], fmaxf(cd[1], cd[2]));
        const float cmin = fminf(cd[0], fminf(cd[1], cd[2]));

        if(m >= m_lo && m <= m_hi)
        {
          /* Tight achromatic weighting + relative blue-sky guard:
             Subtract 80% of the frame's top-highlight B-R baseline so global blue casts
             (e.g. Nikon narrowband RGB LED or deep open shade) do not suppress neutral white walls,
             while outdoor blue sky on already-balanced scans is still down-weighted. */
          const float rel_ch = (cmax - cmin) / fmaxf(m, 0.15f);
          const float q = rel_ch / 0.12f;
          const double q2 = (double)(q * q);
          const float sky_excess = fmaxf(0.0f, ((cd[2] - cd[0]) - 0.80f * base_br) / fmaxf(m, 0.15f));
          const float sq = sky_excess / 0.08f;
          const double w = 1.0 / ((1.0 + q2) * (1.0 + q2) * (1.0 + (double)(sq * sq)));
          wsum_hi[0] += w * (double)cd[0];
          wsum_hi[1] += w * (double)cd[1];
          wsum_hi[2] += w * (double)cd[2];
          tw_hi += w;
        }
        if(m >= s_lo && m <= s_hi)
        {
          const float rel_ch = (cmax - cmin) / fmaxf(m, 0.08f);
          const float q = rel_ch / 0.30f;
          const double w = 1.0 / (1.0 + (double)(q * q));
          wsum_lo[0] += w * (double)cd[0];
          wsum_lo[1] += w * (double)cd[1];
          wsum_lo[2] += w * (double)cd[2];
          tw_lo += w;
        }
      }
    }

    if(tw_hi > 1e-6)
    {
      g->robust_hi_density[0] = (float)(wsum_hi[0] / tw_hi);
      g->robust_hi_density[1] = (float)(wsum_hi[1] / tw_hi);
      g->robust_hi_density[2] = (float)(wsum_hi[2] / tw_hi);
      g->robust_hi_density[3] = 0.0f;
      g->has_robust_hi_density = TRUE;
    }
    if(tw_lo > 1e-6)
    {
      g->robust_lo_density[0] = (float)(wsum_lo[0] / tw_lo);
      g->robust_lo_density[1] = (float)(wsum_lo[1] / tw_lo);
      g->robust_lo_density[2] = (float)(wsum_lo[2] / tw_lo);
      g->robust_lo_density[3] = 0.0f;
      g->has_robust_lo_density = TRUE;
    }
  }

  free(hist);
}

static void _negadoctor_capture_strip_preview(dt_iop_module_t *const self,
                                            dt_dev_pixelpipe_iop_t *const piece,
                                            const float *const in,
                                            const dt_iop_roi_t *const roi_in)
{
  dt_iop_negadoctor_gui_data_t *const g = self ? self->gui_data : NULL;
  if(!g || !self->dev || !self->dev->gui_attached
     || !piece || piece->pipe != self->dev->preview_pipe
     || !in || roi_in->x != 0 || roi_in->y != 0
     || roi_in->width < 16 || roi_in->height < 16)
    return;

  const size_t nfloats = (size_t)roi_in->width * roi_in->height * 4;
  dt_iop_gui_enter_critical_section(self);
  if(g->preview_strip_cap < nfloats)
  {
    float *nb = (float *)dt_alloc_align_float(nfloats);
    if(nb)
    {
      dt_free_align(g->preview_strip_buf);
      g->preview_strip_buf = nb;
      g->preview_strip_cap = nfloats;
    }
  }
  if(g->preview_strip_buf && g->preview_strip_cap >= nfloats)
  {
    memcpy(g->preview_strip_buf, in, nfloats * sizeof(float));
    g->preview_strip_w = roi_in->width;
    g->preview_strip_h = roi_in->height;
    g->preview_strip_imgid = piece->pipe->image.id;
  }
  dt_iop_gui_leave_critical_section(self);
}

void process(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece,
             const void *const restrict ivoid, void *const restrict ovoid,
             const dt_iop_roi_t *const restrict roi_in, const dt_iop_roi_t *const restrict roi_out)
{
  const dt_iop_negadoctor_data_t *const d = piece->data;
  assert(piece->colors == 4);

  const float *const restrict in = (float *)ivoid;
  float *const restrict out = (float *)ovoid;

  _negadoctor_capture_strip_preview(self, piece, in, roi_in);
  _negadoctor_sample_robust_picker(self, piece, in, roi_in);

  DT_OMP_FOR()
  for(size_t k = 0; k < (size_t)roi_out->height * roi_out->width * 4; k += 4)
  {
    const float *const restrict pix_in = in + k;
    float *const restrict pix_out = out + k;
    _process_pixel(pix_in, pix_out, d);
  }
}


#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece, cl_mem dev_in, cl_mem dev_out,
               const dt_iop_roi_t *const restrict roi_in, const dt_iop_roi_t *const restrict roi_out)
{
  const dt_iop_negadoctor_data_t *const d = piece->data;
  const dt_iop_negadoctor_global_data_t *const gd = self->global_data;

  const int devid = piece->pipe->devid;
  const int width = roi_in->width;
  const int height = roi_in->height;
  const float zero_f = 0.0f;

  if(self->gui_data && self->dev && self->dev->gui_attached
     && piece->pipe == self->dev->preview_pipe
     && roi_in->x == 0 && roi_in->y == 0
     && width >= 16 && height >= 16)
  {
    const size_t nfloats = (size_t)width * height * 4;
    float *tmp = (float *)dt_alloc_align_float(nfloats);
    if(tmp)
    {
      if(dt_opencl_copy_image_to_host(devid, tmp, dev_in, width, height, sizeof(float) * 4) == CL_SUCCESS)
      {
        _negadoctor_capture_strip_preview(self, piece, tmp, roi_in);
        _negadoctor_sample_robust_picker(self, piece, tmp, roi_in);
      }
      dt_free_align(tmp);
    }
  }

  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_negadoctor, width, height,
    CLARG(dev_in), CLARG(dev_out), CLARG(width), CLARG(height),
    CLARG(d->Dmin), CLARG(d->wb_high), CLARG(d->offset),
    CLARG(d->mat_r0), CLARG(d->mat_r1), CLARG(d->mat_r2),
    CLARG(d->exposure), CLARG(d->black), CLARG(d->gamma),
    CLARG(d->soft_clip), CLARG(d->soft_clip_comp),
    CLARG(d->red_tail_eps), CLARG(zero_f),
    CLARG(d->highlight_desat), CLARG(d->engine), CLARG(d->is_color));
}
#endif

#ifdef HAVE_DT_GPU
static dt_gpu_status_t _negadoctor_gpu_tile(dt_gpu_ctx_t *ctx,
                                            dt_gpu_image_t *tile_in,
                                            dt_gpu_image_t *tile_out,
                                            const dt_gpu_tile_rect_t *rect,
                                            void *user_data)
{
  (void)rect;
  const dt_iop_negadoctor_data_t *const d = (const dt_iop_negadoctor_data_t *)user_data;
  dt_gpu_negadoctor_params_t p = { 0 };
  p.engine = d->engine;
  p.is_color = d->is_color;
  for(int k = 0; k < 4; k++)
  {
    p.Dmin[k] = d->Dmin[k];
    p.wb_high[k] = d->wb_high[k];
    p.offset[k] = d->offset[k];
    p.mat_r0[k] = d->mat_r0[k];
    p.mat_r1[k] = d->mat_r1[k];
    p.mat_r2[k] = d->mat_r2[k];
  }
  p.exposure = d->exposure;
  p.black = d->black;
  p.gamma = d->gamma;
  p.soft_clip = d->soft_clip;
  p.soft_clip_comp = d->soft_clip_comp;
  p.red_tail_eps = d->red_tail_eps;
  p._reserved0 = 0.0f;
  p.highlight_desat = d->highlight_desat;
  return dt_gpu_op_negadoctor(ctx, tile_in, tile_out, &p);
}

int process_gpu(dt_iop_module_t *const self,
                dt_dev_pixelpipe_iop_t *const piece,
                const void *const i,
                void *const o,
                const dt_iop_roi_t *const roi_in,
                const dt_iop_roi_t *const roi_out)
{
  _negadoctor_capture_strip_preview(self, piece, (const float *)i, roi_in);
  _negadoctor_sample_robust_picker(self, piece, (const float *)i, roi_in);
  const dt_iop_negadoctor_data_t *const d = piece->data;
  const size_t row_bytes = (size_t)roi_in->width * 4 * sizeof(float);
  dt_gpu_tile_config_t cfg = { 0 };
  cfg.img_width = (uint32_t)roi_out->width;
  cfg.img_height = (uint32_t)roi_out->height;
  cfg.in_bpp = 4 * sizeof(float);
  cfg.out_bpp = 4 * sizeof(float);
  cfg.buffer_factor = 2.5f;
  cfg.align = 16;
  return (int)dt_gpu_run_tiled_2d(darktable.gpu, &cfg, i, row_bytes, o, row_bytes,
                                  _negadoctor_gpu_tile, (void *)d, NULL);
}
#endif


void init(dt_iop_module_t *self)
{
  dt_iop_default_init(self);

  dt_iop_negadoctor_params_t *d = self->default_params;

  d->Dmin[0] = 1.00f;
  d->Dmin[1] = 0.45f;
  d->Dmin[2] = 0.25f;
  d->Dmin[3] = 1.00f;
}

void init_presets(dt_iop_module_so_t *self)
{
  /* 1. Default Cineon + Epson universal color negative (direct Contrast + Exposure) */
  dt_iop_negadoctor_params_t cineon_color = (dt_iop_negadoctor_params_t){
    .film_stock = DT_FILMSTOCK_COLOR,
    .Dmin = { 0.42f, 0.20f, 0.11f, 1.0f },
    .wb_high = { 1.0f, 1.0f, 1.0f, 1.0f },
    .wb_low = { 1.0f, 1.0f, 1.0f, 1.0f },
    .D_max = 1.45f,
    .offset = 0.0f,
    .black = 0.0f,
    .gamma = 4.0f,
    .soft_clip = 0.75f,
    .exposure = 1.0f,
    .engine = DT_NEGADOCTOR_ENGINE_CINEON,
    .crosstalk = 1.0f,
    .highlight_desat = 0.50f,
    .scanner_profile = DT_NEGADOCTOR_SCANNER_AUTO
  };
  dt_gui_presets_add_generic(_("color film (Cineon + Epson)"), self->op,
                             self->version(), &cineon_color, sizeof(cineon_color), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 2. Kodak consumer & pro C-41 (Gold 200 / UltraMax 400 / Portra 160/400/800) */
  dt_iop_negadoctor_params_t kodak_c41 = cineon_color;
  kodak_c41.Dmin[0] = 0.38f;
  kodak_c41.Dmin[1] = 0.17f;
  kodak_c41.Dmin[2] = 0.09f;
  kodak_c41.crosstalk = 1.00f;
  kodak_c41.gamma = 4.0f;
  dt_gui_presets_add_generic(_("Kodak C-41 (Gold / UltraMax / Portra · Cineon)"), self->op,
                             self->version(), &kodak_c41, sizeof(kodak_c41), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 3. Kodak Vision3 ECN-2 motion-picture negative (5201 / 5203 / 5207 / 5219) */
  dt_iop_negadoctor_params_t kodak_ecn2 = cineon_color;
  kodak_ecn2.Dmin[0] = 0.44f;
  kodak_ecn2.Dmin[1] = 0.22f;
  kodak_ecn2.Dmin[2] = 0.12f;
  kodak_ecn2.D_max = 1.25f;
  kodak_ecn2.crosstalk = 1.05f;
  kodak_ecn2.gamma = 3.90f;
  dt_gui_presets_add_generic(_("Kodak Vision3 ECN-2 (5203 / 5207 / 5219 · Cineon)"), self->op,
                             self->version(), &kodak_ecn2, sizeof(kodak_ecn2), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 4. Fujifilm consumer & pro C-41 (Pro 160NS / C200 / Superia / 400) */
  dt_iop_negadoctor_params_t fuji_c41 = cineon_color;
  fuji_c41.Dmin[0] = 0.28f;
  fuji_c41.Dmin[1] = 0.11f;
  fuji_c41.Dmin[2] = 0.08f;
  fuji_c41.crosstalk = 1.05f;
  fuji_c41.gamma = 4.05f;
  fuji_c41.highlight_desat = 0.55f;
  dt_gui_presets_add_generic(_("Fujifilm C-41 (Pro 160NS / C200 / 400 · Cineon)"), self->op,
                             self->version(), &fuji_c41, sizeof(fuji_c41), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 5. Fujifilm Eterna ECN-2 motion-picture negative (8592 / 8573) */
  dt_iop_negadoctor_params_t fuji_ecn2 = cineon_color;
  fuji_ecn2.Dmin[0] = 0.30f;
  fuji_ecn2.Dmin[1] = 0.15f;
  fuji_ecn2.Dmin[2] = 0.06f;
  fuji_ecn2.D_max = 1.20f;
  fuji_ecn2.crosstalk = 1.00f;
  fuji_ecn2.gamma = 3.90f;
  dt_gui_presets_add_generic(_("Fujifilm Eterna ECN-2 (8592 · Cineon)"), self->op,
                             self->version(), &fuji_ecn2, sizeof(fuji_ecn2), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 6. Domestic / light-mask C-41 (Lucky C200 / C400) */
  dt_iop_negadoctor_params_t lucky_c41 = cineon_color;
  lucky_c41.Dmin[0] = 0.51f;
  lucky_c41.Dmin[1] = 0.24f;
  lucky_c41.Dmin[2] = 0.16f;
  lucky_c41.crosstalk = 0.90f;
  lucky_c41.gamma = 4.05f;
  lucky_c41.highlight_desat = 0.45f;
  dt_gui_presets_add_generic(_("light-mask C-41 (Lucky 200 / 400 · Cineon)"), self->op,
                             self->version(), &lucky_c41, sizeof(lucky_c41), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 7. Legacy classic paper simulation preset */
  dt_iop_negadoctor_params_t classic_color = (dt_iop_negadoctor_params_t){
    .film_stock = DT_FILMSTOCK_COLOR,
    .Dmin = { 1.13f, 0.49f, 0.27f, 1.0f },
    .wb_high = { 1.0f, 1.0f, 1.0f, 1.0f },
    .wb_low = { 1.0f, 1.0f, 1.0f, 1.0f },
    .D_max = 1.6f,
    .offset = -0.05f,
    .black = 0.0755f,
    .gamma = 4.0f,
    .soft_clip = 0.75f,
    .exposure = 0.9245f,
    .engine = DT_NEGADOCTOR_ENGINE_CLASSIC,
    .crosstalk = 0.0f,
    .highlight_desat = 0.0f,
    .scanner_profile = DT_NEGADOCTOR_SCANNER_OFF
  };
  dt_gui_presets_add_generic(_("color film (classic)"), self->op,
                             self->version(), &classic_color, sizeof(classic_color), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);

  /* 8. Black and white negative film */
  dt_iop_negadoctor_params_t bw_film = (dt_iop_negadoctor_params_t){
    .film_stock = DT_FILMSTOCK_NB,
    .Dmin = { 1.0f, 1.0f, 1.0f, 1.0f },
    .wb_high = { 1.0f, 1.0f, 1.0f, 1.0f },
    .wb_low = { 1.0f, 1.0f, 1.0f, 1.0f },
    .D_max = 2.2f,
    .offset = -0.05f,
    .black = 0.0755f,
    .gamma = 5.0f,
    .soft_clip = 0.75f,
    .exposure = 1.0f,
    .engine = DT_NEGADOCTOR_ENGINE_CLASSIC,
    .crosstalk = 0.0f,
    .highlight_desat = 0.0f,
    .scanner_profile = DT_NEGADOCTOR_SCANNER_OFF
  };
  dt_gui_presets_add_generic(_("black and white film"), self->op,
                             self->version(), &bw_film, sizeof(bw_film), TRUE, DEVELOP_BLEND_CS_RGB_DISPLAY);
}

void init_global(dt_iop_module_so_t *self)
{
  dt_iop_negadoctor_global_data_t *gd = malloc(sizeof(dt_iop_negadoctor_global_data_t));

  self->data = gd;
  const int program = 30; // negadoctor.cl, from programs.conf
  gd->kernel_negadoctor = dt_opencl_create_kernel(program, "negadoctor");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_negadoctor_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_negadoctor);
  free(self->data);
  self->data = NULL;
}

void init_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = g_malloc0(sizeof(dt_iop_negadoctor_data_t));
}

void cleanup_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece)
{
  g_free(piece->data);
  piece->data = NULL;
}


/* Global GUI stuff */

static void setup_color_variables(dt_iop_negadoctor_gui_data_t *const g, const gint state)
{
  /* If hiding the "corrections" tab while it is currently active, switch back to tab 0 ("film properties") first */
  if(!state && g->notebook && gtk_notebook_get_current_page(g->notebook) == 1)
    gtk_notebook_set_current_page(g->notebook, 0);

  if(g->page_corrections)
    gtk_widget_set_visible(g->page_corrections, state);

  gtk_widget_set_visible(g->Dmin_G, state);
  gtk_widget_set_visible(g->Dmin_B, state);
}

static void _update_scanner_status(dt_iop_module_t *const self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;
  if(!g || !p) return;

  const dt_image_t *const img = self->dev ? &self->dev->image_storage : NULL;
  const dt_iop_negadoctor_scanner_t eff = _negadoctor_resolve_scanner(p, img);
  const gboolean show_epson = (p->film_stock == DT_FILMSTOCK_COLOR
                               && p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC
                               && (eff == DT_NEGADOCTOR_SCANNER_V700
                                   || eff == DT_NEGADOCTOR_SCANNER_V800));

  /* Keep scanner_profile combobox permanently hidden; master toggle lives in Preferences -> Darkroom */
  if(g->scanner_profile)
  {
    gtk_widget_set_no_show_all(g->scanner_profile, TRUE);
    gtk_widget_set_visible(g->scanner_profile, FALSE);
  }

  if(g->crosstalk_section)
  {
    gtk_widget_set_no_show_all(g->crosstalk_section, TRUE);
    gtk_widget_set_visible(g->crosstalk_section, show_epson);
  }
  if(g->crosstalk)
  {
    gtk_widget_set_no_show_all(g->crosstalk, TRUE);
    gtk_widget_set_visible(g->crosstalk, show_epson);
    gtk_widget_set_sensitive(g->crosstalk, show_epson);
  }
  if(g->highlight_desat)
  {
    gtk_widget_set_no_show_all(g->highlight_desat, TRUE);
    gtk_widget_set_visible(g->highlight_desat, show_epson);
    gtk_widget_set_sensitive(g->highlight_desat, show_epson);
  }
}

static void _prefs_changed_callback(gpointer instance, gpointer user_data)
{
  dt_iop_module_t *self = (dt_iop_module_t *)user_data;
  if(!self || !self->gui_data) return;
  _update_scanner_status(self);
  if(self->dev && self->dev->gui_attached && self->enabled)
  {
    dt_develop_t *dev = self->dev;
    dt_dev_pixelpipe_screen_cache_clear(NO_IMGID);
    if(dev->full.pipe)
      dt_dev_pixelpipe_cache_flush(dev->full.pipe);
    if(dev->preview_pipe)
      dt_dev_pixelpipe_cache_flush(dev->preview_pipe);
    if(dev->preview2.pipe)
      dt_dev_pixelpipe_cache_flush(dev->preview2.pipe);
    dt_dev_pixelpipe_rebuild(dev);
    dt_dev_invalidate_all(dev);
    dt_control_queue_redraw_center();
  }
}


static void _update_print_tab_labels(dt_iop_module_t *const self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;
  if(!g) return;

  DT_ENTER_GUI_UPDATE();
  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    if(g->notebook && g->page_print)
    {
      GtkWidget *tab_lbl = gtk_notebook_get_tab_label(g->notebook, g->page_print);
      if(GTK_IS_LABEL(tab_lbl)) gtk_label_set_text(GTK_LABEL(tab_lbl), _("tone grading"));
    }
    if(GTK_IS_LABEL(g->print_section_paper))
      gtk_label_set_text(GTK_LABEL(g->print_section_paper), C_("section", "basic tone"));
    if(g->print_section_printer)
      gtk_widget_set_visible(g->print_section_printer, FALSE);
    if(g->soft_clip)
      gtk_widget_set_visible(g->soft_clip, FALSE);

    /* Display Exposure -> Contrast (0-centered stops) -> Shadows & Black (0-centered %) */
    if(g->page_print)
    {
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->print_section_paper, 0);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->exposure, 1);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->gamma, 2);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->black, 3);
    }

    dt_bauhaus_widget_set_label(g->exposure, NULL, N_("overall exposure"));
    gtk_widget_set_tooltip_text(g->exposure,
                                _("adjust overall image brightness in EV stops around 0.00 EV."));

    dt_bauhaus_widget_set_label(g->gamma, NULL, N_("print contrast"));
    dt_bauhaus_slider_set_offset(g->gamma, -4.0f);
    dt_bauhaus_slider_set_soft_range(g->gamma, 1.0f, 7.0f);
    dt_bauhaus_slider_set_format(g->gamma, _(" stops"));
    dt_bauhaus_slider_set_digits(g->gamma, 2);
    gtk_widget_set_tooltip_text(g->gamma,
                                _("adjust midtone contrast around 0.00 stops (+ increases punch, - softens contrast)."));

    dt_bauhaus_widget_set_label(g->black, NULL, N_("shadow & black offset"));
    dt_bauhaus_slider_set_digits(g->black, 1);
    gtk_widget_set_tooltip_text(g->black,
                                _("negative values deepen blacks and remove shadow haze;\n"
                                  "positive values lift dark shadow detail while keeping film borders pure black."));
  }
  else
  {
    if(g->notebook && g->page_print)
    {
      GtkWidget *tab_lbl = gtk_notebook_get_tab_label(g->notebook, g->page_print);
      if(GTK_IS_LABEL(tab_lbl)) gtk_label_set_text(GTK_LABEL(tab_lbl), _("print properties"));
    }
    if(GTK_IS_LABEL(g->print_section_paper))
      gtk_label_set_text(GTK_LABEL(g->print_section_paper), C_("section", "virtual paper properties"));
    if(g->print_section_printer)
      gtk_widget_set_visible(g->print_section_printer, TRUE);
    if(g->soft_clip)
      gtk_widget_set_visible(g->soft_clip, TRUE);

    if(g->page_print)
    {
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->print_section_paper, 0);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->black, 1);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->gamma, 2);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->soft_clip, 3);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->print_section_printer, 4);
      gtk_box_reorder_child(GTK_BOX(g->page_print), g->exposure, 5);
    }

    dt_bauhaus_widget_set_label(g->black, NULL, N_("paper black (density correction)"));
    dt_bauhaus_slider_set_digits(g->black, 2);
    gtk_widget_set_tooltip_text(g->black, _("correct the density of black after the inversion,\n"
                                            "to adjust the global contrast while avoiding clipping shadows."));

    dt_bauhaus_widget_set_label(g->gamma, NULL, N_("paper grade (gamma)"));
    dt_bauhaus_slider_set_offset(g->gamma, 0.0f);
    dt_bauhaus_slider_set_soft_range(g->gamma, 1.0f, 8.0f);
    dt_bauhaus_slider_set_format(g->gamma, "");
    dt_bauhaus_slider_set_digits(g->gamma, 2);
    gtk_widget_set_tooltip_text(g->gamma, _("select the grade of the virtual paper, which is actually\n"
                                            "equivalent to applying a gamma. it compensates the film D max\n"
                                            "and recovers the contrast. use a high grade for high D max."));

    dt_bauhaus_widget_set_label(g->exposure, NULL, N_("print exposure adjustment"));
    gtk_widget_set_tooltip_text(g->exposure, _("correct the printing exposure after inversion to adjust\n"
                                               "the global contrast and avoid clipping highlights."));
  }
  DT_LEAVE_GUI_UPDATE();
}


static void toggle_stock_controls(dt_iop_module_t *const self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;

  if(p->film_stock == DT_FILMSTOCK_NB)
  {
    setup_color_variables(g, FALSE);
    dt_bauhaus_widget_set_label(g->Dmin_R, NULL, N_("D min"));
  }
  else if(p->film_stock == DT_FILMSTOCK_COLOR)
  {
    setup_color_variables(g, TRUE);
    dt_bauhaus_widget_set_label(g->Dmin_R, NULL, N_("D min red component"));
  }
  else
  {
    dt_print(DT_DEBUG_ALWAYS, "negadoctor film stock: undefined behavior");
  }
}


static void Dmin_picker_update(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;

  GdkRGBA color;
  color.alpha = 1.0f;

  if(p->film_stock == DT_FILMSTOCK_COLOR)
  {
    color.red = p->Dmin[0];
    color.green = p->Dmin[1];
    color.blue = p->Dmin[2];
  }
  else if(p->film_stock == DT_FILMSTOCK_NB)
  {
    color.red = color.green = color.blue = p->Dmin[0];
  }

  gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(g->Dmin_picker), &color);
}

static void Dmin_picker_callback(GtkColorButton *widget, dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;

  GdkRGBA c;
  gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(widget), &c);
  if(p->film_stock == DT_FILMSTOCK_NB)
  {
    const float Y = 0.2126f * c.red + 0.7152f * c.green + 0.0722f * c.blue;
    p->Dmin[0] = p->Dmin[1] = p->Dmin[2] = Y;
  }
  else
  {
    p->Dmin[0] = c.red;
    p->Dmin[1] = c.green;
    p->Dmin[2] = c.blue;
  }

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->Dmin_R, p->Dmin[0]);
  dt_bauhaus_slider_set(g->Dmin_G, p->Dmin[1]);
  dt_bauhaus_slider_set(g->Dmin_B, p->Dmin[2]);
  DT_LEAVE_GUI_UPDATE();

  Dmin_picker_update(self);
  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void WB_low_picker_update(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;

  GdkRGBA color;
  color.alpha = 1.0f;

  dt_aligned_pixel_t WB_low_invert;
  for(size_t c = 0; c < 3; ++c) WB_low_invert[c] = 2.0f - p->wb_low[c];
  const float WB_low_max = v_maxf(WB_low_invert);
  for(size_t c = 0; c < 3; ++c) WB_low_invert[c] /= WB_low_max;

  color.red = WB_low_invert[0];
  color.green = WB_low_invert[1];
  color.blue = WB_low_invert[2];

  gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(g->WB_low_picker), &color);
}

static void WB_low_picker_callback(GtkColorButton *widget, dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;

  GdkRGBA c;
  gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(widget), &c);

  dt_aligned_pixel_t RGB = { 2.0f - c.red, 2.0f - c.green, 2.0f - c.blue };

  float RGB_min = v_minf(RGB);
  for(size_t k = 0; k < 3; k++) p->wb_low[k] = RGB[k] / RGB_min;
  p->wb_low[3] = 1.0f;

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->wb_low_R, p->wb_low[0]);
  dt_bauhaus_slider_set(g->wb_low_G, p->wb_low[1]);
  dt_bauhaus_slider_set(g->wb_low_B, p->wb_low[2]);
  DT_LEAVE_GUI_UPDATE();

  WB_low_picker_update(self);
  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}


static void WB_high_picker_update(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  const dt_iop_negadoctor_params_t *const p = self->params;

  GdkRGBA color;
  color.alpha = 1.0f;

  dt_aligned_pixel_t WB_high_invert;
  for(size_t c = 0; c < 3; ++c) WB_high_invert[c] = 2.0f - p->wb_high[c];
  const float WB_high_max = v_maxf(WB_high_invert);
  for(size_t c = 0; c < 3; ++c) WB_high_invert[c] /= WB_high_max;

  color.red = WB_high_invert[0];
  color.green = WB_high_invert[1];
  color.blue = WB_high_invert[2];

  gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(g->WB_high_picker), &color);
}

static void WB_high_picker_callback(GtkColorButton *widget, dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;

  GdkRGBA c;
  gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(widget), &c);

  dt_aligned_pixel_t RGB = { 2.0f - c.red, 2.0f - c.green, 2.0f - c.blue };
  float RGB_min = v_minf(RGB);
  for(size_t k = 0; k < 3; k++) p->wb_high[k] = RGB[k] / RGB_min;
  p->wb_high[3] = 1.0f;

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->wb_high_R, p->wb_high[0]);
  dt_bauhaus_slider_set(g->wb_high_G, p->wb_high[1]);
  dt_bauhaus_slider_set(g->wb_high_B, p->wb_high[2]);
  DT_LEAVE_GUI_UPDATE();

  WB_high_picker_update(self);
  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}


/* Color pickers auto-tuners */

static void apply_auto_Dmin(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  const float clip = (p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
                       ? DT_NEGADOCTOR_DMIN_CLIP_CINEON
                       : DT_NEGADOCTOR_DMIN_CLIP_CLASSIC;

  if(p->film_stock == DT_FILMSTOCK_NB)
  {
    const float Y = 0.2126f * self->picked_color[0]
                  + 0.7152f * self->picked_color[1]
                  + 0.0722f * self->picked_color[2];
    const float dm = CLAMP(Y * clip, 0.00001f, 1.5f);
    p->Dmin[0] = p->Dmin[1] = p->Dmin[2] = dm;
  }
  else
  {
    for(int k = 0; k < 3; k++)
      p->Dmin[k] = CLAMP(self->picked_color[k] * clip, 0.00001f, 1.5f);
  }
  p->Dmin[3] = self->picked_color[3];

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->Dmin_R, p->Dmin[0]);
  dt_bauhaus_slider_set(g->Dmin_G, p->Dmin[1]);
  dt_bauhaus_slider_set(g->Dmin_B, p->Dmin[2]);
  DT_LEAVE_GUI_UPDATE();

  Dmin_picker_update(self);
  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_Dmax(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  const float *min_src = g->has_robust_stats ? g->robust_min : self->picked_color_min;
  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
  dt_aligned_pixel_t RGB = { 0 };
  _negadoctor_compute_density(p, eff_scanner, min_src, RGB);

  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    /* Preserve ~8.7% optical density headroom (mapping 99.5th-percentile peak density to
       u_target = 0.92 -> L0 ~= 0.87 linear, avoiding both u=1.00 overexposure and u=0.84
       underexposure), while staying idempotent across wb_high gains and negative offsets. */
    const float eff_off = _negadoctor_eff_offset(p->offset);
    for(int c = 0; c < 3; c++)
    {
      const float wbh = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_high[c];
      const float wbl = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_low[c];
      const float off_term = wbh * (p->offset + eff_off * (wbl - 1.0f));
      const float denom = CLAMP(0.92f + fminf(off_term, 0.0f), 0.55f, 1.0f);
      RGB[c] = (wbh * RGB[c]) / denom;
    }
  }

  p->D_max = CLAMP(v_maxf(RGB), 0.1f, 6.0f);

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->D_max, p->D_max);
  DT_LEAVE_GUI_UPDATE();

  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_offset(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  const float *max_src = g->has_robust_stats ? g->robust_max : self->picked_color_max;
  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
  dt_aligned_pixel_t RGB = { 0 };
  _negadoctor_compute_density(p, eff_scanner, max_src, RGB);
  for(int c = 0; c < 3; c++) RGB[c] /= p->D_max;

  p->offset = CLAMP(v_minf(RGB), -1.0f, 1.0f);

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->offset, p->offset);
  DT_LEAVE_GUI_UPDATE();

  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_WB_low(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  dt_aligned_pixel_t corr_d = { 0 };
  if(g && g->has_robust_lo_density)
  {
    for(int c = 0; c < 4; c++) corr_d[c] = g->robust_lo_density[c];
  }
  else
  {
    const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
    _negadoctor_compute_density(p, eff_scanner, self->picked_color, corr_d);
  }

  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    /* Solve exact Cineon additive shadow balance on actual shadow-zone density, pinning ONE
       reference channel at 1.00 and clamping gently so warm scene midtones never pull Red down. */
    dt_aligned_pixel_t s = { 0 };
    for(int c = 0; c < 3; c++) s[c] = fmaxf(corr_d[c] / p->D_max, 0.0f);
    const float eff_off = _negadoctor_eff_offset(p->offset);
    if(eff_off < 0.0f)
    {
      const float target = v_minf(s);
      for(int c = 0; c < 3; c++)
        p->wb_low[c] = CLAMP(1.0f + 0.75f * (s[c] - target) / eff_off, 0.68f, 1.00f);
    }
    else
    {
      const float target = v_maxf(s);
      for(int c = 0; c < 3; c++)
        p->wb_low[c] = CLAMP(1.0f + 0.75f * (s[c] - target) / fmaxf(eff_off, 0.02f), 0.68f, 1.00f);
    }
    p->wb_low[3] = 1.0f;
  }
  else
  {
    dt_aligned_pixel_t RGB_min = { 0 };
    for(int c = 0; c < 3; c++) RGB_min[c] = corr_d[c] / p->D_max;
    const float RGB_v_min = v_minf(RGB_min);
    for(int c = 0; c < 3; c++)
      p->wb_low[c] = (fabsf(RGB_min[c]) > 1e-4f) ? CLAMP(RGB_v_min / RGB_min[c], 0.25f, 2.0f) : 1.0f;
    p->wb_low[3] = 1.0f;
  }

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->wb_low_R, p->wb_low[0]);
  dt_bauhaus_slider_set(g->wb_low_G, p->wb_low[1]);
  dt_bauhaus_slider_set(g->wb_low_B, p->wb_low[2]);
  DT_LEAVE_GUI_UPDATE();

  WB_low_picker_update(self);
  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_WB_high(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  dt_aligned_pixel_t corr_d = { 0 };
  if(g && g->has_robust_hi_density)
  {
    for(int c = 0; c < 4; c++) corr_d[c] = g->robust_hi_density[c];
  }
  else
  {
    const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
    _negadoctor_compute_density(p, eff_scanner, self->picked_color, corr_d);
  }

  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    /* Decompose highlight gain in log domain into Green-Magenta tint vs Warm-Cool (R/B) tilt:
       - Keep strong 0.85 Green-Magenta correction so green/magenta casts are cleanly removed.
       - Damp warming shifts (R > B, typically caused by outdoor blue-sky highlights) gently (0.45)
         while preserving 0.78 cooling correction (B > R) for tungsten/amber scenes.
       - Normalize by minimum channel so ONE reference channel always stays at exact 1.00. */
    const float eff_off = _negadoctor_eff_offset(p->offset);
    dt_aligned_pixel_t inv_net = { 0 };
    for(int c = 0; c < 3; c++)
    {
      const float net = corr_d[c] / p->D_max - (p->offset + eff_off * (p->wb_low[c] - 1.0f));
      inv_net[c] = 1.0f / fmaxf(net, 0.15f);
    }
    const float log_r = logf(inv_net[0]);
    const float log_g = logf(inv_net[1]);
    const float log_b = logf(inv_net[2]);
    const float gm = 0.5f * (log_r + log_b) - log_g;
    const float rb = 0.5f * (log_r - log_b);
    const float gm_corr = 0.85f * gm;
    /* Soft-knee warm-vs-cool damping:
       - Small warming shifts (0..0.11, R/B <= ~1.25) use gentle 0.45 damping to protect
         outdoor blue-sky highlights from turning yellow.
       - Large systematic blue casts (rb > 0.11, e.g. Nikon Coolscan narrowband RGB LED
         channel-slope mismatch, deep open shade, or tungsten film in daylight) apply 0.85
         correction to the excess cast so highlights converge cleanly to neutral white. */
    float rb_corr;
    if(rb > 0.0f)
    {
      const float knee = 0.11f;
      rb_corr = 0.45f * fminf(rb, knee) + 0.62f * fmaxf(0.0f, rb - knee);
    }
    else
    {
      rb_corr = 0.78f * rb;
    }
    dt_aligned_pixel_t adj = { expf(gm_corr + rb_corr), 1.0f, expf(gm_corr - rb_corr), 1.0f };
    const float amin = fmaxf(v_minf(adj), 1e-5f);
    for(int c = 0; c < 3; c++)
      p->wb_high[c] = CLAMP(adj[c] / amin, 0.25f, 2.0f);
    p->wb_high[3] = 1.0f;
  }
  else
  {
    dt_aligned_pixel_t RGB_min = { 0 };
    for(int c = 0; c < 3; c++)
      RGB_min[c] = fabsf(-1.0f / (p->offset * p->wb_low[c] - corr_d[c] / p->D_max));
    const float RGB_v_min = fmaxf(v_minf(RGB_min), 1e-5f);
    for(int c = 0; c < 3; c++) p->wb_high[c] = CLAMP(RGB_min[c] / RGB_v_min, 0.25f, 2.0f);
    p->wb_high[3] = 1.0f;
  }

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->wb_high_R, p->wb_high[0]);
  dt_bauhaus_slider_set(g->wb_high_G, p->wb_high[1]);
  dt_bauhaus_slider_set(g->wb_high_B, p->wb_high[2]);
  DT_LEAVE_GUI_UPDATE();

  WB_high_picker_update(self);
  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_black(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  const float *max_src = g->has_robust_stats ? g->robust_max : self->picked_color_max;
  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
  dt_aligned_pixel_t corr_d = { 0 };
  _negadoctor_compute_density(p, eff_scanner, max_src, corr_d);

  const float eff_off = _negadoctor_eff_offset(p->offset);

  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    dt_aligned_pixel_t u = { 0 };
    for(int c = 0; c < 3; c++)
    {
      const float wbh = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_high[c];
      const float wbl = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_low[c];
      u[c] = wbh * (corr_d[c] / p->D_max - (p->offset + eff_off * (wbl - 1.0f)));
    }
    const float u_min = v_minf(u);
    p->black = CLAMP(-u_min / 0.22f, -0.5f, 0.5f);
  }
  else
  {
    dt_aligned_pixel_t RGB = { 0 };
    for(int c = 0; c < 3; c++)
    {
      const float wbh = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_high[c];
      const float wbl = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_low[c];
      RGB[c] = -corr_d[c] * (wbh / p->D_max) + wbl * p->offset * wbh;
      RGB[c] = 0.1f - (1.0f - fast_exp10f(RGB[c]));
    }
    p->black = CLAMP(v_maxf(RGB), -0.5f, 0.5f);
  }

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->black, p->black);
  DT_LEAVE_GUI_UPDATE();

  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

static void apply_auto_exposure(dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  dt_iop_negadoctor_params_t *p = self->params;

  const float *min_src = g->has_robust_stats ? g->robust_min : self->picked_color_min;
  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, self->dev ? &self->dev->image_storage : NULL);
  dt_aligned_pixel_t corr_d = { 0 };
  _negadoctor_compute_density(p, eff_scanner, min_src, corr_d);

  const float eff_off = _negadoctor_eff_offset(p->offset);

  if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
  {
    dt_aligned_pixel_t u = { 0 };
    for(int c = 0; c < 3; c++)
    {
      const float wbh = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_high[c];
      const float wbl = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_low[c];
      u[c] = wbh * (corr_d[c] / p->D_max - (p->offset + eff_off * (wbl - 1.0f)));
    }
    float u_hi = v_maxf(u);
    if(p->black < 0.0f) u_hi = fmaxf(u_hi + 0.22f * p->black, 0.0f);
    float L = _cineon_hd_base(u_hi);
    const float c_exp = fmaxf(0.20f, p->gamma * 0.25f);
    L = (L > 0.0f) ? (0.200f * powf(L * 5.0f, c_exp)) : 0.05f;
    if(p->black > 0.0f) L *= (1.0f + 1.8f * p->black * fmaxf(1.0f - L, 0.0f));
    p->exposure = CLAMP(powf(0.87f / fmaxf(0.05f, L), 1.0f / 1.5f), 0.25f, 4.0f);
  }
  else
  {
    dt_aligned_pixel_t RGB = { 0 };
    for(int c = 0; c < 3; c++)
    {
      const float wbh = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_high[c];
      const float wbl = (p->film_stock == DT_FILMSTOCK_NB) ? 1.0f : p->wb_low[c];
      RGB[c] = -corr_d[c] * (wbh / p->D_max) + wbl * p->offset;
      RGB[c] = 0.96f / fmaxf(1e-4f, (1.0f - fast_exp10f(RGB[c]) + p->black));
    }
    p->exposure = CLAMP(v_minf(RGB), 0.25f, 4.0f);
  }

  DT_ENTER_GUI_UPDATE();
  dt_bauhaus_slider_set(g->exposure, log2f(p->exposure));
  DT_LEAVE_GUI_UPDATE();

  dt_control_queue_redraw_widget(self->widget);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}


void color_picker_apply(dt_iop_module_t *self, GtkWidget *picker,
                        dt_dev_pixelpipe_t *pipe)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;

  if(!g->has_robust_stats
     && (!isfinite(self->picked_color_min[0]) || self->picked_color_min[0] > 1e6f
         || !isfinite(self->picked_color_max[0]) || self->picked_color_max[0] <= 0.0f))
    return;

  if     (picker == g->Dmin_sampler)
    apply_auto_Dmin(self);
  else if(picker == g->WB_high_sampler)
    apply_auto_WB_high(self);
  else if(picker == g->offset)
    apply_auto_offset(self);
  else if(picker == g->D_max)
    apply_auto_Dmax(self);
  else if(picker == g->WB_low_sampler)
    apply_auto_WB_low(self);
  else if(picker == g->exposure)
    apply_auto_exposure(self);
  else if(picker == g->black)
    apply_auto_black(self);
  else
    dt_print(DT_DEBUG_ALWAYS, "[negadoctor] unknown color picker");
}

/* Shared per-frame auto D_max + highlight/shadow WB estimator for Film-Strip Splitter
 * Samples strictly inside an 8% safe inner margin of each frame box to exclude black borders. */
static gboolean _negadoctor_auto_box_proxy(const dt_image_t *img,
                                           const float *linear_rgba,
                                           const int buf_w,
                                           const int buf_h,
                                           const float x0_norm,
                                           const float y0_norm,
                                           const float x1_norm,
                                           const float y1_norm,
                                           void *inout_neg_params,
                                           const int32_t neg_params_size,
                                           const uint32_t auto_flags)
{
  if(!inout_neg_params || neg_params_size != (int32_t)sizeof(dt_iop_negadoctor_params_t))
    return FALSE;
  if(auto_flags == DT_SPLIT_AUTO_NONE)
    return FALSE;

  const gboolean do_dmax    = (auto_flags & DT_SPLIT_AUTO_DMAX) != 0;
  const gboolean do_wb_high = (auto_flags & DT_SPLIT_AUTO_WB_HIGH) != 0;
  const gboolean do_offset  = (auto_flags & DT_SPLIT_AUTO_OFFSET) != 0;

  /* Prefer negadoctor's own pre-inversion preview buffer (matching exact colorin space),
     falling back to crop's linear_rgba snapshot when unavailable. */
  float *owned_buf = NULL;
  const float *src_rgba = linear_rgba;
  int src_w = buf_w;
  int src_h = buf_h;
  if(img && darktable.develop && darktable.develop->gui_attached)
  {
    for(GList *iter = darktable.develop->iop; iter; iter = g_list_next(iter))
    {
      dt_iop_module_t *mod = (dt_iop_module_t *)iter->data;
      if(dt_iop_module_is(mod, "negadoctor") && mod->gui_data)
      {
        dt_iop_negadoctor_gui_data_t *ng = (dt_iop_negadoctor_gui_data_t *)mod->gui_data;
        dt_iop_gui_enter_critical_section(mod);
        if(ng->preview_strip_buf && ng->preview_strip_imgid == img->id
           && ng->preview_strip_w >= 16 && ng->preview_strip_h >= 16)
        {
          const size_t nf = (size_t)ng->preview_strip_w * ng->preview_strip_h * 4;
          owned_buf = (float *)malloc(nf * sizeof(float));
          if(owned_buf)
          {
            memcpy(owned_buf, ng->preview_strip_buf, nf * sizeof(float));
            src_rgba = owned_buf;
            src_w = ng->preview_strip_w;
            src_h = ng->preview_strip_h;
          }
        }
        dt_iop_gui_leave_critical_section(mod);
        break;
      }
    }
  }

  if(!src_rgba || src_w < 8 || src_h < 8)
  {
    free(owned_buf);
    return FALSE;
  }

  const dt_iop_negadoctor_params_t orig_params = *(const dt_iop_negadoctor_params_t *)inout_neg_params;
  dt_iop_negadoctor_params_t work = orig_params;
  dt_iop_negadoctor_params_t *const p = &work;

  /* Inset 8% safe margin on all 4 sides to exclude black film borders, sprockets & edge text */
  const float bw = fmaxf(0.02f, x1_norm - x0_norm);
  const float bh = fmaxf(0.02f, y1_norm - y0_norm);
  const float ix0 = CLAMP(x0_norm + 0.08f * bw, 0.0f, 1.0f);
  const float iy0 = CLAMP(y0_norm + 0.08f * bh, 0.0f, 1.0f);
  const float ix1 = CLAMP(x1_norm - 0.08f * bw, ix0 + 0.01f, 1.0f);
  const float iy1 = CLAMP(y1_norm - 0.08f * bh, iy0 + 0.01f, 1.0f);

  const int x0 = CLAMP((int)floorf(ix0 * src_w), 0, src_w - 1);
  const int y0 = CLAMP((int)floorf(iy0 * src_h), 0, src_h - 1);
  const int x1 = CLAMP((int)ceilf(ix1 * src_w), x0 + 1, src_w);
  const int y1 = CLAMP((int)ceilf(iy1 * src_h), y0 + 1, src_h);

  uint32_t *hist = (uint32_t *)calloc(3 * DT_NEGADOCTOR_HIST_BINS, sizeof(uint32_t));
  if(!hist)
  {
    free(owned_buf);
    return FALSE;
  }

  const float log_min = log10f(DT_NEGADOCTOR_HIST_MIN);
  const float log_max = log10f(DT_NEGADOCTOR_HIST_MAX);
  const float inv_span = (float)(DT_NEGADOCTOR_HIST_BINS - 1) / (log_max - log_min);
  size_t valid_count[3] = { 0, 0, 0 };

  const int step_x = MAX(1, (x1 - x0) / 240);
  const int step_y = MAX(1, (y1 - y0) / 240);
  for(int y = y0; y < y1; y += step_y)
  {
    const float *row = src_rgba + (size_t)y * src_w * 4;
    for(int x = x0; x < x1; x += step_x)
    {
      const float *px = row + (size_t)x * 4;
      for(int c = 0; c < 3; c++)
      {
        const float v = px[c];
        if(!(v > DT_NEGADOCTOR_HIST_MIN) || !isfinite(v)) continue;
        const float lv = (v >= DT_NEGADOCTOR_HIST_MAX) ? log_max : log10f(v);
        const int bin = CLAMP((int)((lv - log_min) * inv_span + 0.5f), 0, DT_NEGADOCTOR_HIST_BINS - 1);
        hist[c * DT_NEGADOCTOR_HIST_BINS + bin]++;
        valid_count[c]++;
      }
    }
  }

  gboolean ok = TRUE;
  const float bin_step = (log_max - log_min) / (float)(DT_NEGADOCTOR_HIST_BINS - 1);
  float robust_min[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  float hi_zone_trans[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  float lo_zone_trans[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  float robust_max[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
  for(int c = 0; c < 3; c++)
  {
    if(valid_count[c] < 16)
    {
      ok = FALSE;
      break;
    }
    const size_t target_low     = (size_t)((double)valid_count[c] * DT_NEGADOCTOR_LOW_PCT);
    const size_t target_hi_zone = (size_t)((double)valid_count[c] * 0.06);
    const size_t target_lo_zone = (size_t)((double)valid_count[c] * 0.78);
    const size_t target_high    = (size_t)((double)valid_count[c] * DT_NEGADOCTOR_HIGH_PCT);
    const uint32_t *ch = hist + c * DT_NEGADOCTOR_HIST_BINS;
    size_t acc = 0;
    int low_bin = 0, hi_zone_bin = 0, lo_zone_bin = DT_NEGADOCTOR_HIST_BINS - 1, high_bin = DT_NEGADOCTOR_HIST_BINS - 1;
    gboolean found_low = FALSE, found_hi_zone = FALSE, found_lo_zone = FALSE;
    for(int b = 0; b < DT_NEGADOCTOR_HIST_BINS; b++)
    {
      acc += ch[b];
      if(!found_low && acc > target_low)         { low_bin = b;     found_low = TRUE; }
      if(!found_hi_zone && acc > target_hi_zone) { hi_zone_bin = b; found_hi_zone = TRUE; }
      if(!found_lo_zone && acc > target_lo_zone) { lo_zone_bin = b; found_lo_zone = TRUE; }
      if(acc > target_high)                      { high_bin = b;    break; }
    }
    robust_min[c]    = powf(10.0f, log_min + (float)low_bin * bin_step);
    hi_zone_trans[c] = powf(10.0f, log_min + (float)hi_zone_bin * bin_step);
    lo_zone_trans[c] = powf(10.0f, log_min + (float)lo_zone_bin * bin_step);
    robust_max[c]    = powf(10.0f, log_min + (float)high_bin * bin_step);
  }
  free(hist);
  if(!ok)
  {
    free(owned_buf);
    return FALSE;
  }

  const dt_iop_negadoctor_scanner_t eff_scanner = _negadoctor_resolve_scanner(p, img);

  /* Sample highlight-zone and shadow-zone densities inside the 8% safe area */
  gboolean have_hi_d = FALSE, have_lo_d = FALSE;
  dt_aligned_pixel_t corr_d_hi = { 0 }, corr_d_lo = { 0 };
  if(p->film_stock == DT_FILMSTOCK_COLOR)
  {
    dt_aligned_pixel_t cd_hi_top = { 0 }, cd_hi_lo = { 0 }, cd_sh_hi = { 0 }, cd_sh_lo = { 0 };
    _negadoctor_compute_density(p, eff_scanner, robust_min, cd_hi_top);
    _negadoctor_compute_density(p, eff_scanner, hi_zone_trans, cd_hi_lo);
    _negadoctor_compute_density(p, eff_scanner, lo_zone_trans, cd_sh_hi);
    _negadoctor_compute_density(p, eff_scanner, robust_max, cd_sh_lo);

    const float m_top = (cd_hi_top[0] + cd_hi_top[1] + cd_hi_top[2]) * (1.0f / 3.0f);
    const float m_lo  = fmaxf(0.05f, (cd_hi_lo[0] + cd_hi_lo[1] + cd_hi_lo[2]) * (1.0f / 3.0f) - 0.02f);
    const float m_hi  = m_top + 0.02f;
    const float base_br = fmaxf(0.0f, cd_hi_top[2] - cd_hi_top[0]);

    const float s_lo = fmaxf(0.015f, (cd_sh_lo[0] + cd_sh_lo[1] + cd_sh_lo[2]) * (1.0f / 3.0f) + 0.008f);
    const float s_hi = fmaxf(s_lo + 0.06f, (cd_sh_hi[0] + cd_sh_hi[1] + cd_sh_hi[2]) * (1.0f / 3.0f) + 0.02f);

    double wsum_hi[3] = { 0.0, 0.0, 0.0 }, tw_hi = 0.0;
    double wsum_lo[3] = { 0.0, 0.0, 0.0 }, tw_lo = 0.0;
    for(int y = y0; y < y1; y += step_y)
    {
      const float *row_base = src_rgba + (size_t)y * src_w * 4;
      for(int x = x0; x < x1; x += step_x)
      {
        const float *px = row_base + (size_t)x * 4;
        if(!(px[0] > DT_NEGADOCTOR_HIST_MIN) || !(px[1] > DT_NEGADOCTOR_HIST_MIN) || !(px[2] > DT_NEGADOCTOR_HIST_MIN)
           || px[0] >= 0.94f || px[1] >= 0.94f || px[2] >= 0.94f)
          continue;

        dt_aligned_pixel_t cd = { 0 };
        _negadoctor_compute_density(p, eff_scanner, px, cd);
        const float m = (cd[0] + cd[1] + cd[2]) * (1.0f / 3.0f);
        const float cmax = fmaxf(cd[0], fmaxf(cd[1], cd[2]));
        const float cmin = fminf(cd[0], fminf(cd[1], cd[2]));

        if(m >= m_lo && m <= m_hi)
        {
          const float rel_ch = (cmax - cmin) / fmaxf(m, 0.15f);
          const float q = rel_ch / 0.12f;
          const double q2 = (double)(q * q);
          const float sky_excess = fmaxf(0.0f, ((cd[2] - cd[0]) - 0.80f * base_br) / fmaxf(m, 0.15f));
          const float sq = sky_excess / 0.08f;
          const double w = 1.0 / ((1.0 + q2) * (1.0 + q2) * (1.0 + (double)(sq * sq)));
          wsum_hi[0] += w * (double)cd[0];
          wsum_hi[1] += w * (double)cd[1];
          wsum_hi[2] += w * (double)cd[2];
          tw_hi += w;
        }
        if(m >= s_lo && m <= s_hi)
        {
          const float rel_ch = (cmax - cmin) / fmaxf(m, 0.08f);
          const float q = rel_ch / 0.30f;
          const double w = 1.0 / (1.0 + (double)(q * q));
          wsum_lo[0] += w * (double)cd[0];
          wsum_lo[1] += w * (double)cd[1];
          wsum_lo[2] += w * (double)cd[2];
          tw_lo += w;
        }
      }
    }
    if(tw_hi > 1e-6)
    {
      corr_d_hi[0] = (float)(wsum_hi[0] / tw_hi);
      corr_d_hi[1] = (float)(wsum_hi[1] / tw_hi);
      corr_d_hi[2] = (float)(wsum_hi[2] / tw_hi);
      have_hi_d = TRUE;
    }
    if(tw_lo > 1e-6)
    {
      corr_d_lo[0] = (float)(wsum_lo[0] / tw_lo);
      corr_d_lo[1] = (float)(wsum_lo[1] / tw_lo);
      corr_d_lo[2] = (float)(wsum_lo[2] / tw_lo);
      have_lo_d = TRUE;
    }
  }
  free(owned_buf);

  dt_aligned_pixel_t d_peak = { 0 };
  _negadoctor_compute_density(p, eff_scanner, robust_min, d_peak);

  if(p->film_stock != DT_FILMSTOCK_COLOR)
  {
    if(!do_dmax || !(v_maxf(d_peak) > 0.03f))
      return FALSE;
    dt_iop_negadoctor_params_t *const out_p = (dt_iop_negadoctor_params_t *)inout_neg_params;
    *out_p = orig_params;
    out_p->D_max = CLAMP(v_maxf(d_peak), 0.15f, 6.0f);
    return TRUE;
  }

  const gboolean valid_d_peak = (v_maxf(d_peak) > 0.03f);
  const gboolean valid_hi_d   = have_hi_d && (v_maxf(corr_d_hi) > 0.03f);
  const gboolean valid_lo_d   = have_lo_d && (v_maxf(corr_d_lo) > 0.015f);
  if((!do_dmax || !valid_d_peak)
     && (!do_wb_high || !valid_hi_d)
     && (!do_offset || !valid_lo_d))
    return FALSE;

  const float base_dmax = p->D_max;
  float base_wb_low[4], base_wb_high[4];
  memcpy(base_wb_low, p->wb_low, sizeof(base_wb_low));
  memcpy(base_wb_high, p->wb_high, sizeof(base_wb_high));
  if(do_offset && valid_lo_d)
    for(int c = 0; c < 4; c++) p->wb_low[c] = 1.0f;
  if(do_wb_high && valid_hi_d)
    for(int c = 0; c < 4; c++) p->wb_high[c] = 1.0f;

  const float eff_off = _negadoctor_eff_offset(p->offset);
  for(int pass = 0; pass < 2; pass++)
  {
    /* 1. D_max */
    if(do_dmax && valid_d_peak)
    {
      dt_aligned_pixel_t dm_rgb = { d_peak[0], d_peak[1], d_peak[2], 0.0f };
      if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
      {
        for(int c = 0; c < 3; c++)
        {
          const float off_term = p->wb_high[c] * (p->offset + eff_off * (p->wb_low[c] - 1.0f));
          const float denom = CLAMP(0.92f + fminf(off_term, 0.0f), 0.55f, 1.0f);
          dm_rgb[c] = (p->wb_high[c] * dm_rgb[c]) / denom;
        }
      }
      p->D_max = CLAMP(v_maxf(dm_rgb), 0.15f, 6.0f);
    }
    else
    {
      p->D_max = base_dmax;
    }

    /* 2. Shadow color offset (wb_low) */
    if(do_offset && valid_lo_d)
    {
      if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
      {
        dt_aligned_pixel_t s = { 0 };
        for(int c = 0; c < 3; c++) s[c] = fmaxf(corr_d_lo[c] / p->D_max, 0.0f);
        if(eff_off < 0.0f)
        {
          const float target = v_minf(s);
          for(int c = 0; c < 3; c++)
            p->wb_low[c] = CLAMP(1.0f + 0.75f * (s[c] - target) / eff_off, 0.68f, 1.00f);
        }
        else
        {
          const float target = v_maxf(s);
          for(int c = 0; c < 3; c++)
            p->wb_low[c] = CLAMP(1.0f + 0.75f * (s[c] - target) / fmaxf(eff_off, 0.02f), 0.68f, 1.00f);
        }
        p->wb_low[3] = 1.0f;
      }
      else
      {
        dt_aligned_pixel_t RGB_min = { 0 };
        for(int c = 0; c < 3; c++) RGB_min[c] = corr_d_lo[c] / p->D_max;
        const float RGB_v_min = v_minf(RGB_min);
        for(int c = 0; c < 3; c++)
          p->wb_low[c] = (fabsf(RGB_min[c]) > 1e-4f) ? CLAMP(RGB_v_min / RGB_min[c], 0.25f, 2.0f) : 1.0f;
        p->wb_low[3] = 1.0f;
      }
    }
    else
    {
      memcpy(p->wb_low, base_wb_low, sizeof(base_wb_low));
    }

    /* 3. Highlights white balance (wb_high) */
    if(do_wb_high && valid_hi_d)
    {
      if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
      {
        dt_aligned_pixel_t inv_net = { 0 };
        for(int c = 0; c < 3; c++)
        {
          const float net = corr_d_hi[c] / p->D_max - (p->offset + eff_off * (p->wb_low[c] - 1.0f));
          inv_net[c] = 1.0f / fmaxf(net, 0.15f);
        }
        const float log_r = logf(inv_net[0]);
        const float log_g = logf(inv_net[1]);
        const float log_b = logf(inv_net[2]);
        const float gm = 0.5f * (log_r + log_b) - log_g;
        const float rb = 0.5f * (log_r - log_b);
        const float gm_corr = 0.85f * gm;
        float rb_corr;
        if(rb > 0.0f)
        {
          const float knee = 0.11f;
          rb_corr = 0.45f * fminf(rb, knee) + 0.62f * fmaxf(0.0f, rb - knee);
        }
        else
        {
          rb_corr = 0.78f * rb;
        }
        dt_aligned_pixel_t adj = { expf(gm_corr + rb_corr), 1.0f, expf(gm_corr - rb_corr), 1.0f };
        const float amin = fmaxf(v_minf(adj), 1e-5f);
        for(int c = 0; c < 3; c++)
          p->wb_high[c] = CLAMP(adj[c] / amin, 0.25f, 2.0f);
        p->wb_high[3] = 1.0f;
      }
      else
      {
        dt_aligned_pixel_t RGB_min = { 0 };
        for(int c = 0; c < 3; c++)
          RGB_min[c] = fabsf(-1.0f / (p->offset * p->wb_low[c] - corr_d_hi[c] / p->D_max));
        const float RGB_v_min = fmaxf(v_minf(RGB_min), 1e-5f);
        for(int c = 0; c < 3; c++) p->wb_high[c] = CLAMP(RGB_min[c] / RGB_v_min, 0.25f, 2.0f);
        p->wb_high[3] = 1.0f;
      }
    }
    else
    {
      memcpy(p->wb_high, base_wb_high, sizeof(base_wb_high));
    }
  }

  /* Final D_max headroom pass synchronized with solved wb_low & wb_high */
  if(do_dmax && valid_d_peak)
  {
    dt_aligned_pixel_t dm_final = { d_peak[0], d_peak[1], d_peak[2], 0.0f };
    if(p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC)
    {
      for(int c = 0; c < 3; c++)
      {
        const float off_term = p->wb_high[c] * (p->offset + eff_off * (p->wb_low[c] - 1.0f));
        const float denom = CLAMP(0.92f + fminf(off_term, 0.0f), 0.55f, 1.0f);
        dm_final[c] = (p->wb_high[c] * dm_final[c]) / denom;
      }
    }
    p->D_max = CLAMP(v_maxf(dm_final), 0.15f, 6.0f);
  }

  dt_iop_negadoctor_params_t *const out_p = (dt_iop_negadoctor_params_t *)inout_neg_params;
  *out_p = orig_params;
  if(do_dmax && valid_d_peak)
    out_p->D_max = work.D_max;
  if(do_wb_high && valid_hi_d)
    memcpy(out_p->wb_high, work.wb_high, sizeof(out_p->wb_high));
  if(do_offset && valid_lo_d)
    memcpy(out_p->wb_low, work.wb_low, sizeof(out_p->wb_low));
  return TRUE;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *g = IOP_GUI_ALLOC(negadoctor);

  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);

  // Page FILM PROPERTIES
  GtkWidget *page1 = self->widget = dt_ui_notebook_page(g->notebook, N_("film properties"), NULL);

  g->Dmin_picker = gtk_color_button_new();
  gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(g->Dmin_picker), FALSE);
  gtk_color_button_set_title(GTK_COLOR_BUTTON(g->Dmin_picker), _("select color of film material from a swatch"));
  g_signal_connect(G_OBJECT(g->Dmin_picker), "color-set", G_CALLBACK(Dmin_picker_callback), self);

  g->Dmin_sampler = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, NULL);
  gtk_widget_set_tooltip_text(g->Dmin_sampler , _("pick color of film material from image"));
  dt_action_define_iop(self, N_("pickers"), N_("film material"), g->Dmin_sampler, &dt_action_def_color_picker);

  dt_gui_box_add(page1, dt_ui_section_label_new(C_("section", "color of the film base")),
                        dt_gui_hbox(dt_gui_expand(g->Dmin_picker), g->Dmin_sampler));

  g->Dmin_R = dt_bauhaus_slider_from_params(self, "Dmin[0]");
  dt_bauhaus_slider_set_digits(g->Dmin_R, 4);
  dt_bauhaus_slider_set_format(g->Dmin_R, "%");
  dt_bauhaus_slider_set_factor(g->Dmin_R, 100);
  dt_bauhaus_widget_set_label(g->Dmin_R, NULL, N_("D min red component"));
  gtk_widget_set_tooltip_text(g->Dmin_R, _("adjust the color and shade of the film transparent base.\n"
                                           "this value depends on the film material, \n"
                                           "the chemical fog produced while developing the film,\n"
                                           "and the scanner white balance."));

  g->Dmin_G = dt_bauhaus_slider_from_params(self, "Dmin[1]");
  dt_bauhaus_slider_set_digits(g->Dmin_G, 4);
  dt_bauhaus_slider_set_format(g->Dmin_G, "%");
  dt_bauhaus_slider_set_factor(g->Dmin_G, 100);
  dt_bauhaus_widget_set_label(g->Dmin_G, NULL, N_("D min green component"));
  gtk_widget_set_tooltip_text(g->Dmin_G, _("adjust the color and shade of the film transparent base.\n"
                                           "this value depends on the film material, \n"
                                           "the chemical fog produced while developing the film,\n"
                                           "and the scanner white balance."));

  g->Dmin_B = dt_bauhaus_slider_from_params(self, "Dmin[2]");
  dt_bauhaus_slider_set_digits(g->Dmin_B, 4);
  dt_bauhaus_slider_set_format(g->Dmin_B, "%");
  dt_bauhaus_slider_set_factor(g->Dmin_B, 100);
  dt_bauhaus_widget_set_label(g->Dmin_B, NULL, N_("D min blue component"));
  gtk_widget_set_tooltip_text(g->Dmin_B, _("adjust the color and shade of the film transparent base.\n"
                                           "this value depends on the film material, \n"
                                           "the chemical fog produced while developing the film,\n"
                                           "and the scanner white balance."));

  // Epson V700/V800 EXIF-aware RGB de-crosstalk & highlight clean-white controls
  g->crosstalk_section = dt_ui_section_label_new(C_("section", "scanner light & dye de-crosstalk"));
  dt_gui_box_add(page1, g->crosstalk_section);

  g->scanner_profile = dt_bauhaus_combobox_from_params(self, "scanner_profile");
  gtk_widget_set_tooltip_text(g->scanner_profile,
                              _("automatically detect Epson V700/V750 (tri-band CCFL) or V800/V850 (white LED)\n"
                                "from image EXIF and apply its dedicated de-crosstalk model; disabled for other scanners."));

  g->crosstalk = dt_bauhaus_slider_from_params(self, "crosstalk");
  dt_bauhaus_slider_set_format(g->crosstalk, "%");
  dt_bauhaus_slider_set_digits(g->crosstalk, 0);
  dt_bauhaus_slider_set_step(g->crosstalk, 0.05f);
  gtk_widget_set_tooltip_text(g->crosstalk,
                              _("compensate RGB spectral crosstalk, green phosphor dome inflation, and >705nm\n"
                                "cyan-transparent deep-red leakage caused by Epson single broadband white-LED / CCFL\n"
                                "scanner light sources on C-41 and ECN-2 color negatives."));

  g->highlight_desat = dt_bauhaus_slider_from_params(self, "highlight_desat");
  dt_bauhaus_slider_set_format(g->highlight_desat, "%");
  dt_bauhaus_slider_set_digits(g->highlight_desat, 0);
  dt_bauhaus_slider_set_step(g->highlight_desat, 0.05f);
  gtk_widget_set_tooltip_text(g->highlight_desat,
                              _("smoothly converge specular highlights above the paper gloss threshold\n"
                                "toward pure neutral paper white, eliminating residual cyan-green veil."));

  // D max and scanner bias
  dt_gui_box_add(page1, dt_ui_section_label_new(C_("section", "dynamic range of the film")));

  g->D_max = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, dt_bauhaus_slider_from_params(self, "D_max"));
  dt_bauhaus_slider_set_format(g->D_max, " dB");
  gtk_widget_set_tooltip_text(g->D_max, _("maximum density of the film, corresponding to white after inversion.\n"
                                          "this value depends on the film specifications, the developing process,\n"
                                          "the dynamic range of the scene and the scanner exposure settings."));

  dt_gui_box_add(page1, dt_ui_section_label_new(C_("section", "scanner exposure settings")));

  g->offset = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, dt_bauhaus_slider_from_params(self, "offset"));
  dt_bauhaus_slider_set_format(g->offset, " dB");
  gtk_widget_set_tooltip_text(g->offset, _("correct the exposure of the scanner, for all RGB channels,\n"
                                           "before the inversion, so blacks are neither clipped or too pale."));

  // Page CORRECTIONS (automatically hidden in B&W film mode!)
  GtkWidget *page2 = self->widget = dt_ui_notebook_page(g->notebook, N_("corrections"), NULL);
  g->page_corrections = page2;

  g->WB_low_picker = gtk_color_button_new();
  gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(g->WB_low_picker), FALSE);
  gtk_color_button_set_title(GTK_COLOR_BUTTON(g->WB_low_picker), _("select color of shadows from a swatch"));
  g_signal_connect(G_OBJECT(g->WB_low_picker), "color-set", G_CALLBACK(WB_low_picker_callback), self);

  g->WB_low_sampler = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, NULL);
  gtk_widget_set_tooltip_text(g->WB_low_sampler, _("pick shadows color from image"));
  dt_action_define_iop(self, N_("pickers"), N_("shadows"), g->WB_low_sampler, &dt_action_def_color_picker);

  dt_gui_box_add(page2, dt_ui_section_label_new(C_("section", "shadows color cast")),
                        dt_gui_hbox(dt_gui_expand(g->WB_low_picker), g->WB_low_sampler));

  g->wb_low_R = dt_bauhaus_slider_from_params(self, "wb_low[0]");
  dt_bauhaus_widget_set_label(g->wb_low_R, NULL, N_("shadows red offset"));
  gtk_widget_set_tooltip_text(g->wb_low_R, _("correct the color cast in shadows so blacks are\n"
                                             "truly achromatic. Setting this value before\n"
                                             "the highlights illuminant white balance will help\n"
                                             "recovering the global white balance in difficult cases."));

  g->wb_low_G = dt_bauhaus_slider_from_params(self, "wb_low[1]");
  dt_bauhaus_widget_set_label(g->wb_low_G, NULL, N_("shadows green offset"));
  gtk_widget_set_tooltip_text(g->wb_low_G, _("correct the color cast in shadows so blacks are\n"
                                             "truly achromatic. Setting this value before\n"
                                             "the highlights illuminant white balance will help\n"
                                             "recovering the global white balance in difficult cases."));

  g->wb_low_B = dt_bauhaus_slider_from_params(self, "wb_low[2]");
  dt_bauhaus_widget_set_label(g->wb_low_B, NULL, N_("shadows blue offset"));
  gtk_widget_set_tooltip_text(g->wb_low_B, _("correct the color cast in shadows so blacks are\n"
                                             "truly achromatic. Setting this value before\n"
                                             "the highlights illuminant white balance will help\n"
                                             "recovering the global white balance in difficult cases."));

  g->WB_high_picker = gtk_color_button_new();
  gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(g->WB_high_picker), FALSE);
  gtk_color_button_set_title(GTK_COLOR_BUTTON(g->WB_high_picker), _("select color of illuminant from a swatch"));
  g_signal_connect(G_OBJECT(g->WB_high_picker), "color-set", G_CALLBACK(WB_high_picker_callback), self);

  g->WB_high_sampler = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, NULL);
  gtk_widget_set_tooltip_text(g->WB_high_sampler , _("pick illuminant color from image"));
  dt_action_define_iop(self, N_("pickers"), N_("illuminant"), g->WB_high_sampler, &dt_action_def_color_picker);

  dt_gui_box_add(page2, dt_ui_section_label_new(C_("section", "highlights white balance")),
                        dt_gui_hbox(dt_gui_expand(g->WB_high_picker), g->WB_high_sampler));

  g->wb_high_R = dt_bauhaus_slider_from_params(self, "wb_high[0]");
  dt_bauhaus_widget_set_label(g->wb_high_R, NULL, N_("illuminant red gain"));
  gtk_widget_set_tooltip_text(g->wb_high_R, _("correct the color of the illuminant so whites are\n"
                                              "truly achromatic. Setting this value after\n"
                                              "the shadows color cast will help\n"
                                              "recovering the global white balance in difficult cases."));

  g->wb_high_G = dt_bauhaus_slider_from_params(self, "wb_high[1]");
  dt_bauhaus_widget_set_label(g->wb_high_G, NULL, N_("illuminant green gain"));
  gtk_widget_set_tooltip_text(g->wb_high_G, _("correct the color of the illuminant so whites are\n"
                                              "truly achromatic. Setting this value after\n"
                                              "the shadows color cast will help\n"
                                              "recovering the global white balance in difficult cases."));

  g->wb_high_B = dt_bauhaus_slider_from_params(self, "wb_high[2]");
  dt_bauhaus_widget_set_label(g->wb_high_B, NULL, N_("illuminant blue gain"));
  gtk_widget_set_tooltip_text(g->wb_high_B, _("correct the color of the illuminant so whites are\n"
                                              "truly achromatic. Setting this value after\n"
                                              "the shadows color cast will help\n"
                                              "recovering the global white balance in difficult cases."));

  // Page PRINT PROPERTIES / TONE GRADING
  GtkWidget *page3 = self->widget = dt_ui_notebook_page(g->notebook, N_("print properties"), NULL);
  g->page_print = page3;

  g->print_section_paper = dt_ui_section_label_new(C_("section", "virtual paper properties"));
  dt_gui_box_add(page3, g->print_section_paper);

  g->black = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, dt_bauhaus_slider_from_params(self, "black"));
  dt_bauhaus_slider_set_digits(g->black, 4);
  dt_bauhaus_slider_set_factor(g->black, 100);
  dt_bauhaus_slider_set_format(g->black, "%");
  gtk_widget_set_tooltip_text(g->black, _("correct the density of black after the inversion,\n"
                                          "to adjust the global contrast while avoiding clipping shadows."));

  g->gamma = dt_bauhaus_slider_from_params(self, "gamma");
  gtk_widget_set_tooltip_text(g->gamma, _("select the grade of the virtual paper, which is actually\n"
                                          "equivalent to applying a gamma. it compensates the film D max\n"
                                          "and recovers the contrast. use a high grade for high D max."));

  g->soft_clip = dt_bauhaus_slider_from_params(self, "soft_clip");
  dt_bauhaus_slider_set_digits(g->soft_clip, 4);
  dt_bauhaus_slider_set_format(g->soft_clip, "%");
  dt_bauhaus_slider_set_factor(g->soft_clip, 100);
  gtk_widget_set_tooltip_text(g->soft_clip, _("gradually compress specular highlights past this value\n"
                                              "to avoid clipping while pushing the exposure for mid-tones.\n"
                                              "this somewhat reproduces the behavior of matte paper."));

  g->print_section_printer = dt_ui_section_label_new(C_("section", "virtual print emulation"));
  dt_gui_box_add(page3, g->print_section_printer);

  g->exposure = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, dt_bauhaus_slider_from_params(self, "exposure"));
  dt_bauhaus_slider_set_hard_min(g->exposure, -2.0);
  dt_bauhaus_slider_set_soft_min(g->exposure, -1.5);
  dt_bauhaus_slider_set_soft_max(g->exposure, 1.5);
  dt_bauhaus_slider_set_hard_max(g->exposure, 2.0);
  dt_bauhaus_slider_set_format(g->exposure, _(" EV"));
  gtk_widget_set_tooltip_text(g->exposure, _("correct the printing exposure after inversion to adjust\n"
                                             "the global contrast and avoid clipping highlights."));

  // start building top level widget
  self->widget = dt_gui_vbox();

  g->film_stock = dt_bauhaus_combobox_from_params(self, "film_stock");
  gtk_widget_set_tooltip_text(g->film_stock, _("toggle on or off the color controls"));

  g->engine = dt_bauhaus_combobox_from_params(self, "engine");
  gtk_widget_set_tooltip_text(g->engine,
                              _("choose between Kodak Cineon printing density with direct single-slider\n"
                                "Contrast + Exposure grading, or legacy negadoctor paper simulation."));

  dt_gui_box_add(self->widget, g->notebook);

  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_PREFERENCES_CHANGE, _prefs_changed_callback);

  if(self->dev)
    self->dev->cropping_ext.negadoctor_auto_box = _negadoctor_auto_box_proxy;
}


void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_negadoctor_params_t *p = self->params;
  dt_iop_negadoctor_gui_data_t *g = self->gui_data;
  if(!w || w == g->film_stock)
  {
    toggle_stock_controls(self);
    Dmin_picker_update(self);
  }
  else if(w == g->Dmin_R && p->film_stock == DT_FILMSTOCK_NB)
  {
    dt_bauhaus_slider_set(g->Dmin_G, p->Dmin[0]);
    dt_bauhaus_slider_set(g->Dmin_B, p->Dmin[0]);
  }
  else if(w == g->Dmin_R || w == g->Dmin_G || w == g->Dmin_B)
  {
    Dmin_picker_update(self);
  }
  else if(w == g->exposure)
  {
    p->exposure = powf(2.0f, p->exposure);
  }

  if(!w || w == g->engine)
  {
    if(w == g->engine && p->engine != DT_NEGADOCTOR_ENGINE_CLASSIC
       && p->film_stock == DT_FILMSTOCK_COLOR
       && p->crosstalk <= 1e-4f && p->highlight_desat <= 1e-4f)
    {
      /* Switching an old Classic XMP to Cineon: enable EXIF auto scanner de-crosstalk & clean-white defaults */
      p->scanner_profile = DT_NEGADOCTOR_SCANNER_AUTO;
      p->crosstalk = 1.0f;
      p->highlight_desat = 0.50f;
      DT_ENTER_GUI_UPDATE();
      dt_bauhaus_combobox_set(g->scanner_profile, p->scanner_profile);
      dt_bauhaus_slider_set(g->crosstalk, p->crosstalk);
      dt_bauhaus_slider_set(g->highlight_desat, p->highlight_desat);
      DT_LEAVE_GUI_UPDATE();
    }
    _update_print_tab_labels(self);
  }

  if(!w || w == g->scanner_profile || w == g->engine || w == g->film_stock)
  {
    _update_scanner_status(self);
  }

  if(!w || w == g->wb_high_R || w == g->wb_high_G || w == g->wb_high_B)
  {
    WB_high_picker_update(self);
  }

  if(!w || w == g->wb_low_R || w == g->wb_low_G || w == g->wb_low_B)
  {
    WB_low_picker_update(self);
  }
}


void gui_update(dt_iop_module_t *const self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  dt_iop_negadoctor_params_t *const p = self->params;

  /* Normalize any earlier test enum value 2 cleanly to DT_NEGADOCTOR_ENGINE_CINEON (1) */
  if((int)p->engine > (int)DT_NEGADOCTOR_ENGINE_CINEON)
  {
    p->engine = DT_NEGADOCTOR_ENGINE_CINEON;
    dt_bauhaus_combobox_set(g->engine, DT_NEGADOCTOR_ENGINE_CINEON);
  }

  dt_iop_color_picker_reset(self, TRUE);
  g->has_robust_stats = FALSE;
  g->has_robust_hi_density = FALSE;
  g->has_robust_lo_density = FALSE;

  dt_bauhaus_slider_set(g->exposure, log2f(p->exposure));
  dt_bauhaus_slider_set_default(g->exposure, log2f(1.0f));

  gui_changed(self, NULL, NULL);
}

void gui_reset(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *const g = self->gui_data;
  dt_iop_color_picker_reset(self, TRUE);
  if(g) g->has_robust_stats = FALSE;
}

void gui_cleanup(dt_iop_module_t *self)
{
  dt_iop_negadoctor_gui_data_t *const g = self ? self->gui_data : NULL;
  if(self && self->dev && self->dev->cropping_ext.negadoctor_auto_box == _negadoctor_auto_box_proxy)
    self->dev->cropping_ext.negadoctor_auto_box = NULL;
  if(g)
  {
    dt_free_align(g->preview_strip_buf);
    g->preview_strip_buf = NULL;
    g->preview_strip_cap = 0;
  }
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
