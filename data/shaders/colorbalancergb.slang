/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    colorbalancergb: 4-ways RGB color grading in Filmlight Yrg + darktable UCS 2022 / JzAzBz.
    Exact port of darktable data/kernels/extended.cl colorbalancergb -> Khronos Slang.
*/

#include "common.slang"

static const int GAMUT_LUT_ELEM = 512;
static const float DT_UCS_L_STAR_RANGE = 2.098883786377f;
static const float DT_UCS_L_STAR_UPPER_LIMIT = 2.09885f;
static const float DT_UCS_Y_UPPER_LIMIT = 1e8f;

struct ColorBalanceRgbParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;

  float4 mat_in_0;  /* pipeline RGB -> CIE 2006 LMS D65 */
  float4 mat_in_1;
  float4 mat_in_2;

  float4 mat_out_0; /* CIE XYZ D65 -> D50 pipeline RGB */
  float4 mat_out_1;
  float4 mat_out_2;

  float shadows_weight;
  float highlights_weight;
  float midtones_weight;
  float mask_grey_fulcrum;

  float4 hue_rot; /* [m00, m01, m10, m11] */

  float chroma_global;
  float vibrance;
  float brilliance_global;
  float saturation_global;

  float4 chroma;
  float4 global_offset;
  float4 shadows;
  float4 highlights;
  float4 midtones;
  float4 brilliance;
  float4 saturation;

  float white_fulcrum;
  float midtones_Y;
  float grey_fulcrum;
  float contrast;

  float L_white;
  int saturation_formula; /* 0 = JzAzBz, 1 = dt UCS 2022 */
  int _pad0;
  int _pad1;
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorBalanceRgbParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float> gamut_lut : register(t3);

inline float4 mat3_mul(float4 v, float4 r0, float4 r1, float4 r2)
{
  return float4(dot(v.xyz, r0.xyz), dot(v.xyz, r1.xyz), dot(v.xyz, r2.xyz), v.w);
}

inline float4 gradingRGB_to_LMS(float4 RGB)
{
  return float4(
    0.95f * RGB.x + 0.38f * RGB.y,
    0.05f * RGB.x + 0.62f * RGB.y + 0.03f * RGB.z,
    0.97f * RGB.z,
    RGB.w);
}

inline float4 LMS_to_gradingRGB(float4 LMS)
{
  return float4(
    1.0877193f * LMS.x - 0.66666667f * LMS.y + 0.02061856f * LMS.z,
    -0.0877193f * LMS.x + 1.66666667f * LMS.y - 0.05154639f * LMS.z,
    1.03092784f * LMS.z,
    LMS.w);
}

inline float4 LMS_to_XYZ(float4 LMS)
{
  return float4(
    1.80794659f * LMS.x - 1.29971660f * LMS.y + 0.34785879f * LMS.z,
    0.61783960f * LMS.x + 0.39595453f * LMS.y - 0.04104687f * LMS.z,
    -0.12546960f * LMS.x + 0.20478038f * LMS.y + 1.74274183f * LMS.z,
    LMS.w);
}

inline float4 LMS_to_Yrg(float4 LMS)
{
  const float Y = 0.68990272f * LMS.x + 0.34832189f * LMS.y;
  const float a = LMS.x + LMS.y + LMS.z;
  const float4 lms = (a == 0.0f) ? float4(0.0f) : LMS / a;
  const float4 rgb = LMS_to_gradingRGB(lms);
  return float4(Y, rgb.x, rgb.y, LMS.w);
}

inline float4 Yrg_to_LMS(float4 Yrg)
{
  const float Y = Yrg.x;
  const float r = Yrg.y;
  const float g = Yrg.z;
  const float b = 1.0f - r - g;
  const float4 lms = gradingRGB_to_LMS(float4(r, g, b, 0.0f));
  const float denom = 0.68990272f * lms.x + 0.34832189f * lms.y;
  const float a = (denom == 0.0f) ? 0.0f : (Y / denom);
  return lms * a;
}

inline float4 Yrg_to_Ych(float4 Yrg)
{
  const float r = Yrg.y - 0.21902143f;
  const float g = Yrg.z - 0.54371398f;
  const float c = dt_hypot(g, r);
  const float cos_h = (c != 0.0f) ? (r / c) : 1.0f;
  const float sin_h = (c != 0.0f) ? (g / c) : 0.0f;
  return float4(Yrg.x, c, cos_h, sin_h);
}

inline float4 Ych_to_Yrg(float4 Ych)
{
  const float r = Ych.y * Ych.z + 0.21902143f;
  const float g = Ych.y * Ych.w + 0.54371398f;
  return float4(Ych.x, r, g, 0.0f);
}

inline float4 gamut_check_Yrg(float4 Ych)
{
  const float4 Yrg = Ych_to_Yrg(Ych);
  const float D65_r = 0.21902143f;
  const float D65_g = 0.54371398f;
  float max_c = Ych.y;
  if(Yrg.y < 0.0f) max_c = min(-D65_r / Ych.z, max_c);
  if(Yrg.z < 0.0f) max_c = min(-D65_g / Ych.w, max_c);
  if(Yrg.y + Yrg.z > 1.0f) max_c = min((1.0f - D65_r - D65_g) / (Ych.z + Ych.w), max_c);
  Ych.y = max_c;
  return Ych;
}

inline float4 opacity_masks(float x, float sw, float hw, float mw, float fulcrum)
{
  const float x_off = x - fulcrum;
  const float x_norm = x_off / fulcrum;
  const float alpha = 1.0f / (1.0f + exp(x_norm * sw));
  const float beta = 1.0f / (1.0f + exp(-x_norm * hw));
  const float gamma = exp(-(x_off * x_off) * mw * 0.25f) * (1.0f - alpha) * (1.0f - alpha)
                    * (1.0f - beta) * (1.0f - beta) * 8.0f;
  return float4(alpha, gamma, beta, 0.0f);
}

inline float soft_clip_val(float x, float soft_th, float hard_th)
{
  const float norm = hard_th - soft_th;
  return (x > soft_th) ? (soft_th + (1.0f - exp(-(x - soft_th) / norm)) * norm) : x;
}

inline float lookup_gamut(StructuredBuffer<float> lut, float hue_rad)
{
  const float x_test = float(GAMUT_LUT_ELEM) * (hue_rad + DT_PI) / DT_2PI;
  const float x_prev = floor(x_test);
  const float x_next = ceil(x_test);
  const int xi = ((int)x_prev) & (GAMUT_LUT_ELEM - 1);
  const int xii = ((int)x_next) & (GAMUT_LUT_ELEM - 1);
  const float y_prev = lut[xi];
  return (xi != xii) ? lerp(y_prev, lut[xii], x_test - x_prev) : y_prev;
}

inline float4 D65_XYZ_to_xyY(float4 sXYZ)
{
  float4 XYZ = max(float4(0.0f), sXYZ);
  const float sum = XYZ.x + XYZ.y + XYZ.z;
  float4 xyY;
  if(sum > 0.0f)
  {
    xyY.x = XYZ.x / sum;
    xyY.y = XYZ.y / sum;
  }
  else
  {
    xyY.x = 0.31271f;
    xyY.y = 0.32902f;
  }
  xyY.z = XYZ.y;
  xyY.w = XYZ.w;
  return xyY;
}

inline float4 xyY_to_XYZ(float4 xyY)
{
  float4 XYZ = float4(0.0f);
  if(xyY.y != 0.0f)
  {
    XYZ.x = (xyY.z * xyY.x) / xyY.y;
    XYZ.y = xyY.z;
    XYZ.z = (xyY.z * (1.0f - xyY.x - xyY.y)) / xyY.y;
  }
  XYZ.w = xyY.w;
  return XYZ;
}

inline float Y_to_dt_UCS_L_star(float Y)
{
  const float Y_hat = safe_pow(Y, 0.631651345306265f);
  return (DT_UCS_L_STAR_RANGE * Y_hat) / (Y_hat + 1.12426773749357f);
}

inline float dt_UCS_L_star_to_Y(float L_star)
{
  return safe_pow((1.12426773749357f * L_star) / (DT_UCS_L_STAR_RANGE - L_star), 1.5831518565279648f);
}

inline float4 xyY_to_dt_UCS_JCH(float4 xyY, float L_white)
{
  const float3 xf = float3(-0.783941002840055f, 0.745273540913283f, 0.318707282433486f);
  const float3 yf = float3(0.277512987809202f, -0.205375866083878f, 2.16743692732158f);
  const float3 of = float3(0.153836578598858f, -0.165478376301988f, 0.291320554395942f);

  float3 UVD = xf * xyY.x + yf * xyY.y + of;
  const float div = (UVD.z >= 0.0f) ? max(DT_FLT_MIN, UVD.z) : min(-DT_FLT_MIN, UVD.z);
  UVD.xy /= div;

  const float2 uv_star = float2(
    1.39656225667f * UVD.x / (abs(UVD.x) + 1.49217352929f),
    1.4513954287f * UVD.y / (abs(UVD.y) + 1.52488637914f));
  const float2 uvp = float2(
    -1.124983854323892f * uv_star.x - 0.980483721769325f * uv_star.y,
    1.86323315098672f * uv_star.x + 1.971853092390862f * uv_star.y);

  const float L_star = Y_to_dt_UCS_L_star(clamp(xyY.z, 0.0f, DT_UCS_Y_UPPER_LIMIT));
  const float M2 = uvp.x * uvp.x + uvp.y * uvp.y;
  return float4(
    L_star / L_white,
    (15.932993652962535f * safe_pow(L_star, 0.6523997524738018f) * safe_pow(M2, 0.6007557017508491f)) / L_white,
    atan2(uvp.y, uvp.x),
    0.0f);
}

inline float4 dt_UCS_JCH_to_xyY(float4 JCH, float L_white)
{
  const float L_star = clamp(JCH.x * L_white, 0.0f, DT_UCS_L_STAR_UPPER_LIMIT);
  const float M = (L_star != 0.0f)
    ? safe_pow((JCH.y * L_white) / (15.932993652962535f * safe_pow(L_star, 0.6523997524738018f)), 0.8322850678616855f)
    : 0.0f;
  const float uvp_x = M * cos(JCH.z);
  const float uvp_y = M * sin(JCH.z);

  const float2 uv_star = float2(
    -5.037522385190711f * uvp_x - 2.504856328185843f * uvp_y,
    4.760029407436461f * uvp_x + 2.874012963239247f * uvp_y);
  const float2 UV = float2(
    -1.49217352929f * uv_star.x / (abs(uv_star.x) - 1.39656225667f),
    -1.52488637914f * uv_star.y / (abs(uv_star.y) - 1.4513954287f));

  const float3 uf = float3(0.167171472114775f, -0.150959086409163f, 0.940254742367256f);
  const float3 vf = float3(0.141299802443708f, -0.155185060382272f, 1.000000000000000f);
  const float3 of = float3(-0.00801531300850582f, -0.00843312433578007f, -0.0256325967652889f);

  const float3 xyD = uf * UV.x + vf * UV.y + of;
  const float div = (xyD.z >= 0.0f) ? max(DT_FLT_MIN, xyD.z) : min(-DT_FLT_MIN, xyD.z);
  return float4(xyD.x / div, xyD.y / div, dt_UCS_L_star_to_Y(L_star), 0.0f);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void colorbalancergb(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const float4 pix_in = max(float4(0.0f), img_in[(uint)y * (uint)p.in_stride + (uint)x]);
  float4 LMS = mat3_mul(pix_in, p.mat_in_0, p.mat_in_1, p.mat_in_2);
  float4 Yrg = LMS_to_Yrg(LMS);
  float4 Ych = Yrg_to_Ych(Yrg);

  Ych.x = max(Ych.x, 0.0f);
  const float4 opacities = opacity_masks(safe_pow(Ych.x, 0.4101205819200422f),
                                         p.shadows_weight, p.highlights_weight,
                                         p.midtones_weight, p.mask_grey_fulcrum);
  const float4 op_comp = float4(1.0f) - opacities;

  /* Hue rotation */
  const float cos_h = Ych.z;
  const float sin_h = Ych.w;
  Ych.z = fma(p.hue_rot.x, cos_h, p.hue_rot.y * sin_h);
  Ych.w = fma(p.hue_rot.z, cos_h, p.hue_rot.w * sin_h);

  /* Chroma & vibrance */
  const float chroma_boost = p.chroma_global + dot(opacities, p.chroma);
  const float vib = p.vibrance * (1.0f - safe_pow(Ych.y, abs(p.vibrance)));
  Ych.y *= max(1.0f + chroma_boost + vib, 0.0f);
  Ych = gamut_check_Yrg(Ych);

  Yrg = Ych_to_Yrg(Ych);
  LMS = Yrg_to_LMS(Yrg);
  float4 RGB = LMS_to_gradingRGB(LMS);

  /* 4-ways grading: offset, shadows/highlights slopes, midtones power */
  RGB += p.global_offset;
  RGB *= op_comp.z * (op_comp.x + opacities.x * p.shadows) + opacities.z * p.highlights;
  RGB = sign(RGB) * safe_pow4(abs(RGB) / p.white_fulcrum, p.midtones) * p.white_fulcrum;

  LMS = gradingRGB_to_LMS(RGB);
  Yrg = LMS_to_Yrg(LMS);
  Yrg.x = safe_pow(max(Yrg.x / p.white_fulcrum, 0.0f), p.midtones_Y) * p.white_fulcrum;
  Yrg.x = p.grey_fulcrum * safe_pow(Yrg.x / p.grey_fulcrum, p.contrast);

  LMS = Yrg_to_LMS(Yrg);
  float4 XYZ_D65 = LMS_to_XYZ(LMS);

  /* Perceptual saturation & brilliance in darktable UCS 2022 */
  float4 xyY = D65_XYZ_to_xyY(XYZ_D65);
  float4 JCH = xyY_to_dt_UCS_JCH(xyY, p.L_white);
  float4 HCB = float4(JCH.z, JCH.y, JCH.x * (safe_pow(JCH.y, 1.33654221029386f) + 1.0f), 0.0f);

  const float radius = dt_hypot(HCB.y, HCB.z);
  const float sin_T = (radius > 0.0f) ? (HCB.y / radius) : 0.0f;
  const float cos_T = (radius > 0.0f) ? (HCB.z / radius) : 0.0f;
  const float P = max(DT_FLT_MIN, HCB.y);
  const float W = sin_T * HCB.y + cos_T * HCB.z;

  float a = max(1.0f + p.saturation_global + dot(opacities, p.saturation), 0.0f);
  const float b = max(1.0f + p.brilliance_global + dot(opacities, p.brilliance), 0.0f);
  const float max_a = dt_hypot(P, W) / P;
  a = soft_clip_val(a, 0.5f * max_a, max_a);

  const float P_prime = (a - 1.0f) * P;
  const float W_prime = sqrt(max(0.0f, P * P * (1.0f - a * a) + W * W)) * b;
  HCB.y = max(cos_T * P_prime + sin_T * W_prime, 0.0f);
  HCB.z = max(-sin_T * P_prime + cos_T * W_prime, 0.0f);

  JCH = float4(HCB.z / (safe_pow(HCB.y, 1.33654221029386f) + 1.0f), HCB.y, HCB.x, 0.0f);

  const float max_colorfulness = lookup_gamut(gamut_lut, JCH.z);
  const float max_chroma = (15.932993652962535f * safe_pow(JCH.x * p.L_white, 0.6523997524738018f)
                          * safe_pow(max_colorfulness, 0.6007557017508491f)) / p.L_white;
  const float hsb_g_z = JCH.x * (safe_pow(max_chroma, 1.33654221029386f) + 1.0f);
  const float hsb_g_y = (hsb_g_z > 0.0f) ? (max_chroma / hsb_g_z) : 0.0f;

  float3 HSB = float3(HCB.x, (HCB.z > 0.0f) ? (HCB.y / HCB.z) : 0.0f, HCB.z);
  HSB.y = soft_clip_val(HSB.y, 0.8f * hsb_g_y, hsb_g_y);

  const float jch_y = HSB.y * HSB.z;
  JCH = float4(HSB.z / (safe_pow(jch_y, 1.33654221029386f) + 1.0f), jch_y, HSB.x, 0.0f);
  xyY = dt_UCS_JCH_to_xyY(JCH, p.L_white);
  XYZ_D65 = xyY_to_XYZ(xyY);

  RGB = max(float4(0.0f), mat3_mul(XYZ_D65, p.mat_out_0, p.mat_out_1, p.mat_out_2));
  RGB.w = pix_in.w;
  img_out[(uint)y * (uint)p.out_stride + (uint)x] = RGB;
}
