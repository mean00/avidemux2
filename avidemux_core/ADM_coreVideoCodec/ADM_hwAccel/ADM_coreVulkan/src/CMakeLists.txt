SET(ADM_LIB ADM_coreVulkan6)
ADM_ADD_SHARED_LIBRARY(${ADM_LIB})
TARGET_SOURCES(${ADM_LIB} PRIVATE
  ADM_coreVulkan.cpp
  ADM_coreVulkanFrame.cpp
  ADM_coreVulkanFuncs.cpp
  ADM_coreVulkanToneMap.cpp
  ADM_coreVulkanUtil.cpp
  ADM_coreVulkanFilter.cpp
  ADM_coreVulkanEncPrep.cpp
)
# GPU frame conversion / HDR tone mapping and the encoder feed need their compute shaders
IF(GLSLANG_VALIDATOR OR GLSLC)
  INCLUDE(admVulkanShaders)
  TARGET_SOURCES(${ADM_LIB} PRIVATE ADM_coreVulkanToneMapCore.cpp)
  ADM_VULKAN_SHADERS(${ADM_LIB} ${CMAKE_CURRENT_BINARY_DIR}/vkshaders ${CMAKE_CURRENT_SOURCE_DIR}/shaders/tm.comp
                     ${CMAKE_CURRENT_SOURCE_DIR}/shaders/encprep.comp)
  TARGET_COMPILE_DEFINITIONS(${ADM_LIB} PRIVATE ADM_VK_FRAME_CONVERTER)
ENDIF()
# libvulkan is never linked: every entry point comes from FFmpeg's get_proc_addr
TARGET_COMPILE_DEFINITIONS(${ADM_LIB} PUBLIC VK_NO_PROTOTYPES)
TARGET_INCLUDE_DIRECTORIES(${ADM_LIB} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include ${VULKAN_INCLUDE_DIR})
TARGET_LINK_LIBRARIES(${ADM_LIB} PUBLIC ADM_core6 ADM_coreImage6 ADM_coreUI6 ADM_coreUtils6 ADM_libavutil ADM_libavcodec)
ADM_INSTALL_LIB(${ADM_LIB})
