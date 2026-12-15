#ifndef ADM_COREVULKAN6_EXPORT_H
#define ADM_COREVULKAN6_EXPORT_H

#ifdef ADM_COREVULKAN6_STATIC_DEFINE
#  define ADM_COREVULKAN6_EXPORT
#else
#  ifndef ADM_COREVULKAN6_EXPORT
#    ifdef ADM_coreVulkan6_EXPORTS
        /* We are building this library */
#      ifdef _WIN32
#        define ADM_COREVULKAN6_EXPORT __declspec(dllexport)
#      else
#        define ADM_COREVULKAN6_EXPORT __attribute__((visibility("default")))
#      endif
#    else
        /* We are using this library */
#      ifdef _WIN32
#        define ADM_COREVULKAN6_EXPORT __declspec(dllimport)
#      else
#        define ADM_COREVULKAN6_EXPORT __attribute__((visibility("default")))
#      endif
#    endif
#  endif
#endif

#endif
