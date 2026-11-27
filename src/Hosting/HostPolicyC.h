#pragma once

#include <stddef.h>

#if defined(IIWEBSERVER_STATIC)
#  define IIWEBSERVER_HOST_C_EXPORT
#elif defined(_WIN32)
#  if defined(IIWEBSERVER_BUILDING_LIBRARY)
#    define IIWEBSERVER_HOST_C_EXPORT __declspec(dllexport)
#  else
#    define IIWEBSERVER_HOST_C_EXPORT __declspec(dllimport)
#  endif
#else
#  define IIWEBSERVER_HOST_C_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif
/// Authority is supplied by trusted caller code, never taken from JSON.
enum iiwebserver_host_policy_authority {
    IIWEBSERVER_HOST_CONTROL = 0,
    IIWEBSERVER_HOST_OBSERVATION = 1,
    IIWEBSERVER_HOST_REQUEST = 2
};
/// Evaluate UTF-8 JSON objects without retaining pointers. A sizing call uses a
/// null output and zero capacity and returns 1 with the required byte count.
/// A sufficiently sized buffer returns 0; bytes are not NUL terminated. Invalid
/// arguments, invalid JSON and allocation/internal failures return -1, -2 and
/// -3 respectively. Inputs are limited to 4 MiB each. Calls are thread-safe if
/// caller-owned inputs and outputs are not concurrently modified.
IIWEBSERVER_HOST_C_EXPORT int iiwebserver_host_policy_json(
    const char *state, size_t state_size, const char *command, size_t command_size, int authority,
    char *output, size_t output_capacity, size_t *output_size);
#ifdef __cplusplus
}
#endif
