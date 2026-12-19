#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
OUT_DIR="${1:-${ROOT_DIR}/build_shaders}"
SLANGC="${SLANGC:-${ROOT_DIR}/third_party/slang/bin/slangc}"

if [[ ! -x "${SLANGC}" ]]; then
  if command -v slangc >/dev/null 2>&1; then
    SLANGC="$(command -v slangc)"
  else
    echo "ERROR: slangc not found at ${SLANGC}" >&2
    exit 1
  fi
fi

mkdir -p "${OUT_DIR}"

HAS_APPLE_METAL=0
METAL_CMD=""
METALLIB_CMD=""
if [[ "$(uname -s)" == "Darwin" ]]; then
  if DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun -sdk macosx metal --version >/dev/null 2>&1; then
    HAS_APPLE_METAL=1
    METAL_CMD="DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun -sdk macosx metal"
    METALLIB_CMD="DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun -sdk macosx metallib"
  elif xcrun -sdk macosx metal --version >/dev/null 2>&1; then
    HAS_APPLE_METAL=1
    METAL_CMD="xcrun -sdk macosx metal"
    METALLIB_CMD="xcrun -sdk macosx metallib"
  fi
fi

# List of "shader_file:entry_point" pairs
SHADERS=(
  "rawprepare:rawprepare_4f"
  "rawprepare:rawprepare_4u16"
  "exposure:exposure"
  "colorin:colorin_clut"
  "colorin:colorin_matrix"
  "colorout:colorout_clut"
  "colorout:colorout_matrix"
  "negadoctor:negadoctor"
  "sharpen:sharpen_hblur"
  "sharpen:sharpen_vblur"
  "sharpen:sharpen_mix"
  "diffuse:blur_2D_Bspline_horizontal"
  "diffuse:blur_2D_Bspline_vertical"
  "diffuse:blur_2D_Bspline_vertical_detail"
  "diffuse:diffuse_pde"
  "diffuse:build_mask"
  "geometry:crop_flip"
  "geometry:ashift_warp"
  "colorbalancergb:colorbalancergb"
  "rgbcurve:rgbcurve"
  "colorspaces:rgb_to_lab"
  "colorspaces:lab_to_rgb"
  "gaussian:gaussian_column_4c"
  "gaussian:gaussian_transpose_4c"
  "gaussian:bilinear_resize_4c"
  "cacorrectrgb:cacorrectrgb_manifolds"
  "cacorrectrgb:cacorrectrgb_normalize"
  "cacorrectrgb:cacorrectrgb_refine"
  "cacorrectrgb:cacorrectrgb_apply"
  "cacorrectrgb:cacorrectrgb_artifacts_prepare"
  "cacorrectrgb:cacorrectrgb_artifacts"
  "irdust:irdust_prepare"
  "irdust:irdust_newton_prep"
  "irdust:irdust_mask_seed"
  "irdust:irdust_hysteresis"
  "irdust:irdust_dilate"
  "irdust:irdust_inpaint_rays"
  "irdust:irdust_harmonic_smooth"
  "irdust:irdust_finalize"
)

echo "Compiling ${#SHADERS[@]} Slang compute entry points using ${SLANGC} -> ${OUT_DIR}"

for item in "${SHADERS[@]}"; do
  shader="${item%%:*}"
  entry="${item##*:}"
  src="${SCRIPT_DIR}/${shader}.slang"
  base="${OUT_DIR}/${shader}.${entry}"

  # 1) Compile to Metal Shading Language (.metal)
  "${SLANGC}" "${src}" -I "${SCRIPT_DIR}" -target metal -entry "${entry}" -stage compute -o "${base}.metal"

  # 2) Compile to Apple binary .metallib if Xcode metal compiler is available
  if [[ "${HAS_APPLE_METAL}" -eq 1 ]]; then
    eval ${METAL_CMD} -fno-fast-math -c "${base}.metal" -o "${base}.air"
    eval ${METALLIB_CMD} "${base}.air" -o "${base}.metallib"
    rm -f "${base}.air"
  fi

  # 3) Compile to Vulkan SPIR-V 1.4 (.spv) for Windows / Linux
  "${SLANGC}" "${src}" -I "${SCRIPT_DIR}" -target spirv -profile spirv_1_4 -emit-spirv-directly -fvk-use-entrypoint-name -entry "${entry}" -stage compute -o "${base}.spv"

  echo "  [OK] ${shader}::${entry} -> .metal${HAS_APPLE_METAL:+, .metallib}, .spv"
done

echo "All ${#SHADERS[@]} Slang kernels compiled cleanly!"
