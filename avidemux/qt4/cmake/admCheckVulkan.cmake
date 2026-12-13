########################################
# Vulkan
########################################
OPTION(VULKAN "" ON)

MESSAGE(STATUS "Checking for Vulkan")
MESSAGE(STATUS "*******************")

IF(VULKAN)
        IF(QT6_FOUND OR (QT5_FOUND AND QT_VERSION_MINOR GREATER 9))
                FIND_PACKAGE(Vulkan QUIET)
                IF(Vulkan_FOUND)
                        SET(USE_VULKAN 1)
                        MESSAGE(STATUS "Found Vulkan headers: ${Vulkan_INCLUDE_DIRS}")
                ELSE()
                        MESSAGE(STATUS "Vulkan headers not found")
                ENDIF()
        ELSE()
                MESSAGE(STATUS "Vulkan requires Qt 5.10 or later")
        ENDIF()
ELSE()
        MESSAGE("${MSG_DISABLE_OPTION}")
ENDIF()

APPEND_SUMMARY_LIST("Miscellaneous" "Vulkan" "${USE_VULKAN}")

MESSAGE("")
