/**
 * @file export.h
 * @brief Symbol visibility and version macros of the nvecd client library
 *
 * Plain C: included by both public headers. The library is built with hidden
 * visibility, so only declarations marked NVECDCLIENT_API are exported.
 */

#ifndef NVECD_CLIENT_EXPORT_H
#define NVECD_CLIENT_EXPORT_H

#if defined(__GNUC__) || defined(__clang__)
#define NVECDCLIENT_API __attribute__((visibility("default")))
#define NVECDCLIENT_LOCAL __attribute__((visibility("hidden")))
#else
#define NVECDCLIENT_API
#define NVECDCLIENT_LOCAL
#endif

/** Library version as 0xMMmmpp (major, minor, patch). */
#define NVECDCLIENT_VERSION_NUMBER 0x000901

/** Library version as text, the same release as NVECDCLIENT_VERSION_NUMBER. */
#define NVECDCLIENT_VERSION_STRING "0.9.1"

#endif /* NVECD_CLIENT_EXPORT_H */
