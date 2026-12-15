ADD_SUBDIRECTORY(src)
# Self test of the compute filter backend (not installed): -DADM_VULKAN_TESTS=ON
OPTION(ADM_VULKAN_TESTS "Build the Vulkan compute filter test program" OFF)
IF(ADM_VULKAN_TESTS AND (GLSLANG_VALIDATOR OR GLSLC))
  ADD_SUBDIRECTORY(tests)
ENDIF()
