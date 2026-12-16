#pragma once

#if defined(NKCANVAS_EXPORT_INTERNALS) && !defined(NK_STATIC)
#  if defined(_WIN32) || defined(__CYGWIN__)
#    ifdef NKCANVAS_BUILDING_LIBRARY
#      define NKCANVAS_INTERNAL_API __declspec(dllexport)
#    else
#      define NKCANVAS_INTERNAL_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define NKCANVAS_INTERNAL_API __attribute__((visibility("default")))
#  else
#    define NKCANVAS_INTERNAL_API
#  endif
#else
#  define NKCANVAS_INTERNAL_API
#endif
