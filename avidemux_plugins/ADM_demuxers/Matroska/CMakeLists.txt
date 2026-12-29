include(dm_plugin)
SET(ADM_matroska_SRCS
    ADM_mkv_audio.cpp
    ADM_mkv.cpp
    ADM_mkvEntries.cpp
    ADM_mkvIndexer.cpp
    ADM_mkvTrackType.cpp
    ADM_mkvText.cpp
    ADM_mkvChapters.cpp
    ADM_mkvPlugin.cpp
    ebml.cpp
    mkv_tags.cpp
    ADM_mkvDeviation.cpp
    ADM_mkvAccessBuffered.cpp
    ADM_mkvAccessLatm.cpp
)
ADD_DEMUXER(ADM_dm_matroska ${ADM_matroska_SRCS})

FIND_PACKAGE(ZLIB REQUIRED)
TARGET_LINK_LIBRARIES(ADM_dm_matroska PRIVATE ADM_libavutil ADM_audioParser6 ADM_coreSubtitles6 ZLIB::ZLIB)

INIT_DEMUXER(ADM_dm_matroska)
INSTALL_DEMUXER(ADM_dm_matroska)

