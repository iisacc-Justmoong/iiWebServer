"""Verify the Python binding against a disposable native directory."""
import os
from pathlib import Path
import sys
import unittest
from ii_web_server import VolumeProbe

LIBRARY = sys.argv.pop(1)

class VolumeProbePythonTests(unittest.TestCase):
    def test_capacity_and_replaced_root(self):
        root = Path(os.environ["IIWEBSERVER_TEST_DIRECTORY"]) / "volume-python"
        root.mkdir()
        probe = VolumeProbe(LIBRARY)
        observed = probe.execute(root.as_posix())
        self.assertTrue(observed["connected"])
        self.assertGreater(observed["totalBytes"], 0)
        self.assertLessEqual(observed["availableBytes"], observed["totalBytes"])
        self.assertTrue(probe.execute(root.as_posix(), observed["identity"])["connected"])
        identity = {**observed["identity"], "file": observed["identity"]["file"] + 1}
        self.assertEqual(probe.execute(root.as_posix(), identity)["error"], "root_changed")

    def test_invalid_arguments(self):
        probe = VolumeProbe(LIBRARY)
        with self.assertRaises(ValueError):
            probe.execute("relative", {"device": -1, "file": 1})
        self.assertEqual(probe.execute("relative")["error"], "invalid_root")

if __name__ == "__main__":
    unittest.main()
