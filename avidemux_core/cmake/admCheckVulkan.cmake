########################################
# Vulkan
# Only headers are needed: the pinned Khronos Vulkan-Headers release is
# downloaded from GitHub at configure time (sha256 checked). Distro headers are
# often too old for FFmpeg (>= 1.3.277, >= 1.4.317 for AV1 encode / VP9 decode).
# libvulkan is loaded at runtime by FFmpeg, nothing links against it.
# A GLSL -> SPIR-V compiler (glslangValidator or glslc) is needed for the
# display renderer and the GPU frame conversion / HDR tone mapping only.
#
# Offline builds: download the archive below and pass
#   -DVULKAN_HEADERS_ARCHIVE=/path/to/Vulkan-Headers-1.4.369.tar.gz
#
# Updating: bump the version and the hash. Do not use v1.4.370: it removed
# VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME, which FFmpeg 9.0.2 still uses.
# Check that the bundled FFmpeg compiles with any newer tag.
########################################
SET(ADM_VULKAN_HEADERS_VERSION "1.4.369")
SET(ADM_VULKAN_HEADERS_SHA256 "a63c6efc6f611e46aa83d65947398d548a718d3a32075e7b2238a930b3a42ced")
SET(ADM_VULKAN_HEADERS_URL
    "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v${ADM_VULKAN_HEADERS_VERSION}.tar.gz")

MACRO(checkVulkan)
  IF(NOT APPLE AND (WIN32 OR UNIX))
    OPTION(VULKAN "Enable Vulkan decode/display/encode" ON)
    SET(VULKAN_HEADERS_ARCHIVE "" CACHE FILEPATH "Local copy of the Vulkan-Headers release archive (offline builds)")
    IF(VULKAN)
      MESSAGE(STATUS "Checking for Vulkan")
      MESSAGE(STATUS "*******************")
      SET(_vkName "Vulkan-Headers-${ADM_VULKAN_HEADERS_VERSION}") # top folder of the GitHub archive
      SET(_vkDst "${CMAKE_BINARY_DIR}/vulkan_headers")
      SET(_vkStamp "${_vkDst}/.version")
      SET(_vkHave "")
      IF(EXISTS "${_vkStamp}")
        FILE(READ "${_vkStamp}" _vkHave)
      ENDIF()
      IF(NOT "${_vkHave}" STREQUAL "${ADM_VULKAN_HEADERS_VERSION}" OR NOT EXISTS "${_vkDst}/${_vkName}/include/vulkan/vulkan.h")
        FILE(REMOVE_RECURSE "${_vkDst}")
        FILE(MAKE_DIRECTORY "${_vkDst}")
        SET(_vkTar "${VULKAN_HEADERS_ARCHIVE}")
        SET(_vkTarOk 0)
        IF(_vkTar)
          FILE(SHA256 "${_vkTar}" _vkSum)
          IF("${_vkSum}" STREQUAL "${ADM_VULKAN_HEADERS_SHA256}")
            SET(_vkTarOk 1)
          ELSE()
            MESSAGE(WARNING "Vulkan: ${_vkTar} does not match the expected sha256 of v${ADM_VULKAN_HEADERS_VERSION}")
          ENDIF()
        ELSE()
          SET(_vkTar "${_vkDst}/${_vkName}.tar.gz")
          MESSAGE(STATUS "Downloading ${ADM_VULKAN_HEADERS_URL}")
          FILE(DOWNLOAD "${ADM_VULKAN_HEADERS_URL}" "${_vkTar}"
               EXPECTED_HASH SHA256=${ADM_VULKAN_HEADERS_SHA256}
               TLS_VERIFY ON STATUS _vkDl)
          LIST(GET _vkDl 0 _vkDlCode)
          IF(_vkDlCode EQUAL 0)
            SET(_vkTarOk 1)
          ELSE()
            LIST(GET _vkDl 1 _vkDlMsg)
            MESSAGE(WARNING "Vulkan: cannot download the Vulkan headers (${_vkDlMsg}). "
                            "For offline builds pass -DVULKAN_HEADERS_ARCHIVE=<file>.")
          ENDIF()
        ENDIF()
        IF(_vkTarOk)
          # Only the C headers and the licenses (no C++ bindings, registry, tests)
          FILE(ARCHIVE_EXTRACT INPUT "${_vkTar}" DESTINATION "${_vkDst}"
               PATTERNS "${_vkName}/include/vulkan/*.h" "${_vkName}/include/vk_video/*.h"
                        "${_vkName}/LICENSE.md" "${_vkName}/LICENSES/*")
          IF(EXISTS "${_vkDst}/${_vkName}/include/vulkan/vulkan.h")
            FILE(WRITE "${_vkStamp}" "${ADM_VULKAN_HEADERS_VERSION}")
          ENDIF()
          IF(NOT VULKAN_HEADERS_ARCHIVE)
            FILE(REMOVE "${_vkTar}")
          ENDIF()
        ENDIF()
      ENDIF()
      # MSVC importing a prebuilt FFmpeg: it must have been built with Vulkan
      SET(_vkFFOk 1)
      IF(WIN32 AND NOT CROSS AND VS_IMPORT)
        SET(_vkImp "${IMPORT_FOLDER}")
        IF(NOT _vkImp)
          SET(_vkImp "d://import//")
        ENDIF()
        IF(NOT EXISTS "${_vkImp}/include/libavutil/hwcontext_vulkan.h")
          MESSAGE(STATUS "Vulkan: imported FFmpeg has no libavutil/hwcontext_vulkan.h, Vulkan disabled")
          SET(_vkFFOk 0)
        ENDIF()
      ENDIF()
      IF(_vkFFOk AND EXISTS "${_vkDst}/${_vkName}/include/vulkan/vulkan.h")
        SET(VULKAN_INCLUDE_DIR "${_vkDst}/${_vkName}/include")
        SET(USE_VULKAN 1)
        # Host tools, also correct for cross builds (MXE)
        FIND_PROGRAM(GLSLANG_VALIDATOR NAMES glslangValidator glslang
                     HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin" "$ENV{VCPKG_ROOT}/installed/x64-windows/tools/glslang")
        FIND_PROGRAM(GLSLC NAMES glslc HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin")
        IF(GLSLANG_VALIDATOR OR GLSLC)
          SET(USE_VULKAN_DISPLAY 1)
          IF(GLSLANG_VALIDATOR)
            MESSAGE(STATUS "Vulkan: shader compiler ${GLSLANG_VALIDATOR}")
          ELSE()
            MESSAGE(STATUS "Vulkan: shader compiler ${GLSLC}")
          ENDIF()
        ELSE()
          SET(USE_VULKAN_DISPLAY 0)
          MESSAGE(STATUS "Vulkan: no glslangValidator/glslc found, Vulkan display renderer and GPU tone mapping disabled (decode/encode still built)")
        ENDIF()
        MESSAGE(STATUS "Vulkan headers: ${VULKAN_INCLUDE_DIR}")
      ELSE()
        IF(_vkFFOk)
          MESSAGE(WARNING "Vulkan: no Vulkan headers, Vulkan disabled")
        ENDIF()
        SET(USE_VULKAN 0)
        SET(USE_VULKAN_DISPLAY 0)
      ENDIF()
      MESSAGE("")
    ELSE()
      MESSAGE("${MSG_DISABLE_OPTION}")
      SET(USE_VULKAN 0)
      SET(USE_VULKAN_DISPLAY 0)
    ENDIF()
    APPEND_SUMMARY_LIST("Miscellaneous" "Vulkan" "${USE_VULKAN}")
    APPEND_SUMMARY_LIST("Miscellaneous" "Vulkan display" "${USE_VULKAN_DISPLAY}")
  ENDIF()
ENDMACRO()
