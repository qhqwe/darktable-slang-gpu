# Build & install single-source Khronos Slang shaders for Metal (macOS) and Vulkan SPIR-V (Windows/Linux)

find_program(SLANGC_EXECUTABLE
  NAMES slangc
  HINTS
    "${CMAKE_SOURCE_DIR}/third_party/slang/bin"
    "$ENV{SLANG_ROOT}/bin"
    "$ENV{VULKAN_SDK}/Bin"
    "$ENV{VULKAN_SDK}/bin"
)

set(DT_SLANG_ENTRY_POINTS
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

if(SLANGC_EXECUTABLE)
  message(STATUS "Found Khronos Slang compiler: ${SLANGC_EXECUTABLE}")
  set(DT_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
  set(DT_COMPILED_SHADERS)

  set(DT_HAS_OFFLINE_METAL FALSE)
  set(DT_METAL_MIN_OS "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  if(NOT DT_METAL_MIN_OS)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
      set(DT_METAL_MIN_OS "13.0")
    else()
      set(DT_METAL_MIN_OS "10.15")
    endif()
  endif()
  if(APPLE)
    find_program(XCRUN_EXECUTABLE xcrun)
    if(XCRUN_EXECUTABLE)
      set(_dt_metal_probe_src "${DT_SHADER_OUT_DIR}/_dt_metal_probe.metal")
      set(_dt_metal_probe_air "${DT_SHADER_OUT_DIR}/_dt_metal_probe.air")
      file(WRITE "${_dt_metal_probe_src}" "#include <metal_stdlib>\nusing namespace metal;\nkernel void _dt_probe() {}\n")
      execute_process(
        COMMAND "${XCRUN_EXECUTABLE}" -sdk macosx metal "-mmacosx-version-min=${DT_METAL_MIN_OS}" -fno-fast-math -c "${_dt_metal_probe_src}" -o "${_dt_metal_probe_air}"
        RESULT_VARIABLE _metal_res
        OUTPUT_QUIET ERROR_QUIET
      )
      file(REMOVE "${_dt_metal_probe_src}" "${_dt_metal_probe_air}")
      if(_metal_res EQUAL 0)
        set(DT_HAS_OFFLINE_METAL TRUE)
        message(STATUS "Found working offline Apple Metal compiler (min macOS ${DT_METAL_MIN_OS}); will precompile .metallib")
      else()
        message(STATUS "Offline xcrun metal compiler unavailable for min macOS ${DT_METAL_MIN_OS}; shipping Slang-generated .metal for runtime Metal compilation")
      endif()
    endif()
  endif()

  foreach(entry_pair ${DT_SLANG_ENTRY_POINTS})
    string(REPLACE ":" ";" pair_list "${entry_pair}")
    list(GET pair_list 0 shader_name)
    list(GET pair_list 1 entry_name)
    set(src_file "${CMAKE_CURRENT_SOURCE_DIR}/${shader_name}.slang")
    set(out_base "${DT_SHADER_OUT_DIR}/${shader_name}.${entry_name}")

    if(APPLE)
      # Rewrite Slang's Metal 2.3+ [[kernel]] attribute to classic `kernel` so shaders compile
      # on macOS 10.15 Catalina (Metal 2.2) as well as all newer macOS versions.
      add_custom_command(
        OUTPUT "${out_base}.metal"
        COMMAND "${SLANGC_EXECUTABLE}" "${src_file}"
                -I "${CMAKE_CURRENT_SOURCE_DIR}"
                -target metal -entry "${entry_name}" -stage compute
                -o "${out_base}.metal"
        COMMAND /usr/bin/sed -i.bak "s/\\[\\[kernel\\]\\]/kernel/g" "${out_base}.metal"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${out_base}.metal.bak"
        DEPENDS "${src_file}" "${CMAKE_CURRENT_SOURCE_DIR}/common.slang"
        COMMENT "Slang -> Metal: ${shader_name}::${entry_name}"
        VERBATIM
      )
      list(APPEND DT_COMPILED_SHADERS "${out_base}.metal")

      if(DT_HAS_OFFLINE_METAL)
        add_custom_command(
          OUTPUT "${out_base}.metallib"
          COMMAND "${XCRUN_EXECUTABLE}" -sdk macosx metal
                  "-mmacosx-version-min=${DT_METAL_MIN_OS}" -fno-fast-math
                  -c "${out_base}.metal" -o "${out_base}.air"
          COMMAND "${XCRUN_EXECUTABLE}" -sdk macosx metallib
                  "${out_base}.air" -o "${out_base}.metallib"
          COMMAND "${CMAKE_COMMAND}" -E rm -f "${out_base}.air"
          DEPENDS "${out_base}.metal"
          COMMENT "Metal -> metallib (macOS ${DT_METAL_MIN_OS}+): ${shader_name}::${entry_name}"
        )
        list(APPEND DT_COMPILED_SHADERS "${out_base}.metallib")
      endif()
    endif()
    if(NOT APPLE OR DT_GPU_VULKAN_ON_APPLE)
      add_custom_command(
        OUTPUT "${out_base}.spv"
        COMMAND "${SLANGC_EXECUTABLE}" "${src_file}"
                -I "${CMAKE_CURRENT_SOURCE_DIR}"
                -target spirv -profile spirv_1_4 -emit-spirv-directly
                -fvk-use-entrypoint-name
                -entry "${entry_name}" -stage compute
                -o "${out_base}.spv"
        DEPENDS "${src_file}" "${CMAKE_CURRENT_SOURCE_DIR}/common.slang"
        COMMENT "Slang -> SPIR-V: ${shader_name}::${entry_name}"
      )
      list(APPEND DT_COMPILED_SHADERS "${out_base}.spv")
    endif()
  endforeach()

  add_custom_target(dt_slang_shaders ALL DEPENDS ${DT_COMPILED_SHADERS})
  install(FILES ${DT_COMPILED_SHADERS}
          DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/darktable/shaders"
          COMPONENT DTApplication)
else()
  message(WARNING "slangc not found; install Khronos Slang or place precompiled .metal/.metallib/.spv shaders in share/darktable/shaders")
endif()
