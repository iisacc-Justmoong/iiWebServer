"""Exercise two independent transfer completions with no stderr reader."""
import os
import subprocess
import sys


def main(executable):
    """Only the child inherits the write end. Restore the default SIGPIPE
    disposition that Python normally ignores. The existing fixture raises in
    the first receiver and checks that the second operation still finishes.
    """
    reader, writer = os.pipe()
    os.close(reader)
    try:
        result = subprocess.run(
            [executable, "failedReceiverDoesNotStopTransfers"],
            env=dict(os.environ, QT_FORCE_STDERR_LOGGING="1"),
            stderr=writer, restore_signals=True, timeout=30, check=False,
        )
    finally:
        os.close(writer)
    if result.returncode:
        raise SystemExit(f"Transfer receiver stopped with exit code {result.returncode}")


if __name__ == "__main__":
    main(sys.argv[1])
