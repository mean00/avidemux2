# ADM_VULKAN_SHADERS(<target> <out_header_dir> <shader files...>)
# Compiles GLSL shaders to SPIR-V at build time (glslangValidator or glslc)
# and turns each one into <out_header_dir>/<name_ext>.spv.h, e.g.
# yuv_2plane.frag -> yuv_2plane_frag.spv.h holding "static const uint32_t yuv_2plane_frag[]".
FUNCTION(ADM_VULKAN_SHADERS target outdir)
  FILE(MAKE_DIRECTORY ${outdir})
  SET(hdrs)
  FOREACH(src ${ARGN})
    GET_FILENAME_COMPONENT(name ${src} NAME)
    STRING(MAKE_C_IDENTIFIER ${name} ident)
    SET(spv ${outdir}/${name}.spv)
    SET(hdr ${outdir}/${ident}.spv.h)
    IF(GLSLANG_VALIDATOR)
      SET(cmd ${GLSLANG_VALIDATOR} -V --target-env vulkan1.1 -o ${spv} ${src})
    ELSE()
      SET(cmd ${GLSLC} --target-env=vulkan1.1 -O -o ${spv} ${src})
    ENDIF()
    ADD_CUSTOM_COMMAND(OUTPUT ${hdr}
      COMMAND ${cmd}
      COMMAND ${CMAKE_COMMAND} -DIN=${spv} -DOUT=${hdr} -DNAME=${ident} -P ${ADM_VULKAN_CMAKE_DIR}/admBin2Header.cmake
      DEPENDS ${src}
      COMMENT "Compiling Vulkan shader ${name}"
      VERBATIM)
    LIST(APPEND hdrs ${hdr})
  ENDFOREACH()
  TARGET_SOURCES(${target} PRIVATE ${hdrs})
  TARGET_INCLUDE_DIRECTORIES(${target} PRIVATE ${outdir})
ENDFUNCTION()
# Directory of this file, so admBin2Header.cmake is found both in-tree and installed
SET(ADM_VULKAN_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}")
