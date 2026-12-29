
SET(ADM_LIB ADM_coreSubtitles6)
ADM_ADD_SHARED_LIBRARY(${ADM_LIB})
TARGET_SOURCES(${ADM_LIB} PRIVATE  ADM_coreSubtitles.cpp ADM_subLoader.cpp ADM_subConvert.cpp
    ADM_textTrack.cpp ADM_textProject.cpp ADM_textParse.cpp ADM_textConvert.cpp
    ADM_textFile.cpp ADM_textRead.cpp)

TARGET_LINK_LIBRARIES(${ADM_LIB} PUBLIC ADM_core6)
TARGET_INCLUDE_DIRECTORIES(${ADM_LIB} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)

ADM_INSTALL_LIB(${ADM_LIB})

