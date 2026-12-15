INCLUDE(admVulkanShaders)
ADD_EXECUTABLE(vkFilterTest vkFilterTest.cpp)
ADM_VULKAN_SHADERS(vkFilterTest ${CMAKE_CURRENT_BINARY_DIR}/vkshaders
                   ${CMAKE_CURRENT_SOURCE_DIR}/../src/shaders/filter_template.comp)
TARGET_LINK_LIBRARIES(vkFilterTest PRIVATE ADM_coreVulkan6 ADM_coreImage6 ADM_core6 ADM_libavutil)
