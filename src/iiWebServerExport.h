#pragma once
#if defined(IIWEBSERVER_STATIC)
#  define IIWEBSERVER_EXPORT
#elif defined(_WIN32)
#  if defined(IIWEBSERVER_BUILDING_LIBRARY)
#    define IIWEBSERVER_EXPORT __declspec(dllexport)
#  else
#    define IIWEBSERVER_EXPORT __declspec(dllimport)
#  endif
#else
#  define IIWEBSERVER_EXPORT __attribute__((visibility("default")))
#endif
