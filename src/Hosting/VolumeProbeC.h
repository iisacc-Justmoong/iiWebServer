#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(IIWEBSERVER_STATIC)
#  define IIWEBSERVER_PROBE_C_EXPORT
#elif defined(_WIN32)
#  if defined(IIWEBSERVER_BUILDING_LIBRARY)
#    define IIWEBSERVER_PROBE_C_EXPORT __declspec(dllexport)
#  else
#    define IIWEBSERVER_PROBE_C_EXPORT __declspec(dllimport)
#  endif
#else
#  define IIWEBSERVER_PROBE_C_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif
/// Result is initialized on every call with a valid output pointer. Fields are
/// meaningful only for the success return code; no pointers are retained.
struct iiwebserver_volume_probe_result {
    uint64_t device;
    uint64_t file;
    uint64_t total_bytes;
    uint64_t available_bytes;
};
/// Return 0 on success, 1 invalid root, 2 unavailable root, 3 changed root,
/// 4 unavailable capacity, 5 unsupported platform, and -1 on invalid ABI
/// arguments or an internal failure. Root is explicit UTF-8, not NUL-terminated.
IIWEBSERVER_PROBE_C_EXPORT int iiwebserver_volume_probe(
    const char *root, size_t root_size, int has_expected, uint64_t expected_device,
    uint64_t expected_file, struct iiwebserver_volume_probe_result *result);
#ifdef __cplusplus
}
#endif
