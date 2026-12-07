INCLUDE(vf_plugin)


SET(ColorGradingCommon_SRCS
    ADM_vidColorGrading.cpp
    cgEngine.cpp
    cgEngineSSE.cpp
)
IF(DO_QT4)
  include(admCheckThreads)
ENDIF(DO_QT4)
IF(DO_CLI)
  include(admCheckThreads)
ENDIF(DO_CLI)

# ---------- QT4 Version ----------------
INCLUDE(vf_plugin_qt4)
SET(ColorGradingQT_SRCS     qt4/Q_colorGrading.cpp)
SET(ColorGradingQT_HEADERS  qt4/Q_colorGrading.h)
SET(ColorGradingQT_UI       qt4/colorGrading)
IF(DO_QT4)
    INIT_VIDEO_FILTER_QT4(ADM_vf_colorGrading${QT_LIBRARY_EXTENSION} ${ColorGradingQT_SRCS} ${ColorGradingQT_HEADERS} ${ColorGradingQT_UI} ${ColorGradingCommon_SRCS} qt4/DIA_flyColorGrading.cpp qt4/cgWidgets.cpp qt4/cgScopes.cpp)
    ADM_LINK_THREAD(ADM_vf_colorGrading${QT_LIBRARY_EXTENSION})
ENDIF(DO_QT4)

# /QT4



#------------ Cli Version ----------------
INCLUDE(vf_plugin_cli)
SET(ColorGradingCli_SRCS cli/DIA_colorGrading.cpp)
IF(DO_CLI)
    INIT_VIDEO_FILTER_CLI(  ADM_vf_colorGradingCli ${ColorGradingCli_SRCS} ${ColorGradingCommon_SRCS})
    ADM_LINK_THREAD(ADM_vf_colorGradingCli)
ENDIF(DO_CLI)
#
