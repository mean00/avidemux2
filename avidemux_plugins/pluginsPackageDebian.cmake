##############################
# DEBIAN
##############################
include(admDebianUtils)
SET(PLUGIN_EXT ${PLUGIN_UI})
IF(${PLUGIN_UI} MATCHES "QT4")
  SET(PLUGIN_EXT ${QT_EXTENSION})
ENDIF()
IF(${PLUGIN_UI} MATCHES "CLI")
  SET(PLUGIN_EXT "cli")
ENDIF()
IF(${PLUGIN_UI} MATCHES "COMMON")
  SET(PLUGIN_EXT "common")
ENDIF()
#
IF(DO_SETTINGS)
  SET(CPACK_COMPONENTS_ALL settings)
  SET(CPACK_DEBIAN_PACKAGE_NAME "avidemux3-settings")
  SET(CPACK_DEBIAN_PACKAGE_DESCRIPTION "Simple video editor, settings")
ELSE(DO_SETTINGS)
  SET(CPACK_COMPONENTS_ALL plugins)
  SET(CPACK_DEBIAN_PACKAGE_NAME "avidemux3-plugins-${PLUGIN_EXT}")
  SET(CPACK_DEBIAN_PACKAGE_DESCRIPTION "Simple video editor, plugins (${PLUGIN_EXT})")
ENDIF()
#
# Build our deps list
#
SET(DEPS "avidemux3-core-runtime (>=${AVIDEMUX_VERSION})")
IF(${PLUGIN_UI} MATCHES "COMMON")
  # Audio decoder
  SETDEBIANDEPS(USE_FAAD libfaad2 DEPS)
  SETDEBIANDEPS(USE_VORBIS "libvorbis0a, libvorbisenc2, libogg0" DEPS)
  SETDEBIANDEPS(USE_LIBOPUS libopus0 DEPS)
  # Audio encoder
  SETDEBIANDEPS(USE_LAME libmp3lame0 DEPS)
  SETDEBIANDEPS(USE_FAAC libfaac0 DEPS)
  # Audio device
  SETDEBIANDEPS(USE_AFTEN libpulse0 DEPS)
  # Demuxer
  # Muxer
  # Video Encode
  SETDEBIANDEPS(USE_XVID libxvidcore4 DEPS)
ENDIF()
#
#
IF("${PLUGIN_UI}" MATCHES "QT4")
  # Misc
  SETDEBIANDEPS(USE_SDL3 libsdl3-0 DEPS)
ENDIF()
#
# Add optional DEPS here
SET(CPACK_DEBIAN_PACKAGE_DEPENDS "${DEPS}")
#
include(admCPack)
