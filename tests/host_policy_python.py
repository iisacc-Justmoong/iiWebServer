"""Exercise the installed-shape Python binding and native C ABI together."""
import ctypes
import sys
import tempfile
from pathlib import Path
import unittest
from ii_web_server import HostPolicy

LIBRARY = sys.argv.pop(1)

class HostPolicyPythonTests(unittest.TestCase):
    def test_registration_grant_and_agent_isolation(self):
        policy = HostPolicy(LIBRARY)
        volume = {"id": "photos", "name": "Photos", "root": (Path(tempfile.gettempdir()) / "iiwebserver-policy" / "photos").as_posix(), "kind": "directory", "diskId": ""}
        state = policy.execute({}, {"op": "register", "volume": volume}, authority="control")["state"]
        user = {"authenticated": True, "userId": "alice", "deviceId": "laptop", "agentId": ""}
        state = policy.execute(state, {"op": "grant", "volumeId": "photos", "identity": user, "permissions": ["read"]}, authority="control")["state"]
        request = {"op": "authorize", "volumeId": "photos", "identity": user, "fileOperation": "read"}
        self.assertTrue(policy.execute(state, request, authority="request")["response"]["ok"])
        request["identity"] = {**user, "agentId": "agent"}
        self.assertFalse(policy.execute(state, request, authority="request")["response"]["ok"])
        self.assertNotIn("root", policy.execute(state, {"op": "list", "identity": user}, authority="request")["response"]["volumes"][0])

    def test_invalid_types_and_invalid_json_fail(self):
        policy = HostPolicy(LIBRARY)
        with self.assertRaises(TypeError):
            policy.execute([], {}, authority="request")
        raw = ctypes.CDLL(LIBRARY).iiwebserver_host_policy_json
        raw.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
                        ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
        raw.restype = ctypes.c_int
        size = ctypes.c_size_t(999)
        self.assertEqual(raw(b"{", 1, b"{}", 2, 2, None, 0, ctypes.byref(size)), -2)
        self.assertEqual(size.value, 0)

if __name__ == "__main__":
    unittest.main()
