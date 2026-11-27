"""Read capacity and identity of an explicitly supplied directory root."""
import ctypes
import os


class _ProbeResult(ctypes.Structure):
    _fields_ = [("device", ctypes.c_uint64), ("file", ctypes.c_uint64),
                ("total_bytes", ctypes.c_uint64), ("available_bytes", ctypes.c_uint64)]


class VolumeProbe:
    """Perform one native read-only probe with no background polling."""

    def __init__(self, library_path):
        self._library = ctypes.CDLL(os.fspath(library_path))
        self._execute = self._library.iiwebserver_volume_probe
        self._execute.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int,
                                  ctypes.c_uint64, ctypes.c_uint64, ctypes.POINTER(_ProbeResult)]
        self._execute.restype = ctypes.c_int

    def execute(self, root, expected=None):
        """Return capacity and root identity, or a stable connection error."""
        path = os.fspath(root)
        if not isinstance(path, str):
            raise TypeError("root must be a text path")
        encoded = path.encode("utf-8")
        device = file_id = 0
        if expected is not None:
            if not isinstance(expected, dict) or set(expected) != {"device", "file"}:
                raise ValueError("expected identity requires device and file")
            device, file_id = expected["device"], expected["file"]
            if any(type(value) is not int or not 0 <= value < 2**64 for value in (device, file_id)):
                raise ValueError("identity fields must be unsigned 64-bit integers")
        output = _ProbeResult()
        status = self._execute(encoded, len(encoded), int(expected is not None),
                               device, file_id, ctypes.byref(output))
        errors = {1: "invalid_root", 2: "root_unavailable", 3: "root_changed",
                  4: "capacity_unavailable", 5: "unsupported_platform"}
        if status in errors:
            return {"connected": False, "error": errors[status]}
        if status != 0:
            raise RuntimeError("native volume probe failed")
        return {"connected": True, "identity": {"device": output.device, "file": output.file},
                "totalBytes": output.total_bytes, "availableBytes": output.available_bytes}
