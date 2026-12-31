// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_STEAM_VERSION_H
#define READY_STEAM_VERSION_H

#include <stdint.h>

#define RS_ABI_VERSION_MAJOR 1u
#define RS_ABI_VERSION_MINOR 0u
#define RS_ABI_VERSION_PATCH 0u

#define RS_ABI_VERSION_PACK(major, minor, patch) \
    ((uint32_t)((((uint32_t)(major) & 0xFFu) << 24) | \
                (((uint32_t)(minor) & 0xFFu) << 16) | \
                ((uint32_t)(patch) & 0xFFFFu)))

#define RS_ABI_VERSION_MAJOR_OF(packed) (((uint32_t)(packed) >> 24) & 0xFFu)
#define RS_ABI_VERSION_MINOR_OF(packed) (((uint32_t)(packed) >> 16) & 0xFFu)
#define RS_ABI_VERSION_PATCH_OF(packed) ((uint32_t)(packed) & 0xFFFFu)

#define RS_ABI_VERSION \
    RS_ABI_VERSION_PACK(RS_ABI_VERSION_MAJOR, RS_ABI_VERSION_MINOR, RS_ABI_VERSION_PATCH)

#define RS_VERSION_MAJOR 1u
#define RS_VERSION_MINOR 0u
#define RS_VERSION_PATCH 0u
#define RS_VERSION_STRING "1.0.0"

#ifdef __cplusplus
#  define RS_EXTERN_C_BEGIN extern "C" {
#  define RS_EXTERN_C_END }
#else
#  define RS_EXTERN_C_BEGIN
#  define RS_EXTERN_C_END
#endif

#if defined(__cplusplus)
#  define RS_STATIC_ASSERT(expr, msg) static_assert(expr, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#  define RS_STATIC_ASSERT(expr, msg) _Static_assert(expr, msg)
#else
#  define RS_STATIC_ASSERT(expr, msg) \
       typedef char rs_static_assert_##__LINE__[(expr) ? 1 : -1]
#endif

#if defined(_WIN32)
#  if defined(READYSTEAM_STATIC)
#    define RS_API
#  elif defined(READYSTEAM_BUILDING_DLL)
#    define RS_API __declspec(dllexport)
#  elif defined(READYSTEAM_USING_DLL)
#    define RS_API __declspec(dllimport)
#  else
#    define RS_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define RS_API __attribute__((visibility("default")))
#else
#  define RS_API
#endif

#if defined(__has_feature)
#  if __has_feature(nullability)
#    define RS_HAVE_NULLABILITY 1
#  endif
#endif
#ifndef RS_HAVE_NULLABILITY
#  define RS_HAVE_NULLABILITY 0
#endif

#if RS_HAVE_NULLABILITY
#  define RS_NONNULL _Nonnull
#  define RS_NULLABLE _Nullable
#  define RS_NULL_UNSPECIFIED _Null_unspecified
#  if defined(__clang__)
#    define RS_ASSUME_NONNULL_BEGIN \
         _Pragma("clang diagnostic push") \
         _Pragma("clang diagnostic ignored \"-Wnullability-extension\"") \
         _Pragma("clang assume_nonnull begin")
#    define RS_ASSUME_NONNULL_END \
         _Pragma("clang assume_nonnull end") \
         _Pragma("clang diagnostic pop")
#  else
#    define RS_ASSUME_NONNULL_BEGIN _Pragma("clang assume_nonnull begin")
#    define RS_ASSUME_NONNULL_END _Pragma("clang assume_nonnull end")
#  endif
#else
#  define RS_NONNULL
#  define RS_NULLABLE
#  define RS_NULL_UNSPECIFIED
#  define RS_ASSUME_NONNULL_BEGIN
#  define RS_ASSUME_NONNULL_END
#endif

#endif /* READY_STEAM_VERSION_H */
