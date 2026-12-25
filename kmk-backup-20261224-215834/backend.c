/*
 * backend.c - compile-time backend selector.
 *
 * The four core modules include only backend.h. Builds compile this file
 * (not backend_win32.c directly), and the selected backend implementation
 * is included below. Override with -DKMK_BACKEND=1 (Win32) or
 * -DKMK_BACKEND=2 (POSIX, interface prepared but not implemented yet).
 */
#include "backend.h"

#if defined(KMK_BACKEND) && KMK_BACKEND == KMK_BACKEND_WIN32
#define KMK_BACKEND_SELECTED KMK_BACKEND_WIN32
#elif defined(KMK_BACKEND) && KMK_BACKEND == KMK_BACKEND_POSIX
#define KMK_BACKEND_SELECTED KMK_BACKEND_POSIX
#elif defined(_WIN32)
#define KMK_BACKEND_SELECTED KMK_BACKEND_WIN32
#elif defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#define KMK_BACKEND_SELECTED KMK_BACKEND_POSIX
#else
#error "kmk: unknown platform; define KMK_BACKEND=1 (Win32) or KMK_BACKEND=2 (POSIX)"
#endif

#if KMK_BACKEND_SELECTED == KMK_BACKEND_WIN32
#include "backend_win32.c"
#elif KMK_BACKEND_SELECTED == KMK_BACKEND_POSIX
#error "kmk: POSIX backend is prepared in docs/POSIX_BACKEND_PLAN.md but backend_posix.c is not implemented yet"
#endif
