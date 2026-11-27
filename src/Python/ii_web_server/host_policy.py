"""Explicit-library binding for the stateless native hosting policy."""
import ctypes
import json
import os


class HostPolicy:
    """Evaluate one policy command against a caller-owned state snapshot.

    The library path is supplied by the application. No filesystem roots,
    credentials, or identities are discovered by this wrapper. Concurrent
    calls are independent when the caller does not mutate their inputs.
    """

    def __init__(self, library_path):
        self._library = ctypes.CDLL(os.fspath(library_path))
        self._execute = self._library.iiwebserver_host_policy_json
        self._execute.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p,
                                  ctypes.c_size_t, ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
        self._execute.restype = ctypes.c_int

    def execute(self, state, command, *, authority):
        """Return ``{"state": ..., "response": ...}`` or raise on ABI errors."""
        if not isinstance(state, dict) or not isinstance(command, dict):
            raise TypeError("state and command must be JSON objects")
        authorities = {"control": 0, "observation": 1, "request": 2}
        if authority not in authorities:
            raise ValueError("authority must be control, observation, or request")
        level = authorities[authority]
        source = json.dumps(state, ensure_ascii=False, allow_nan=False).encode("utf-8")
        request = json.dumps(command, ensure_ascii=False, allow_nan=False).encode("utf-8")
        size = ctypes.c_size_t()
        status = self._execute(source, len(source), request, len(request), level, None, 0, ctypes.byref(size))
        if status != 1:
            raise ValueError(f"native host policy input failed ({status})")
        result = ctypes.create_string_buffer(size.value)
        status = self._execute(source, len(source), request, len(request), level, result, len(result), ctypes.byref(size))
        if status != 0:
            raise RuntimeError(f"native host policy execution failed ({status})")
        return json.loads(result.raw[:size.value].decode("utf-8"))
