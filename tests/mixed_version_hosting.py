"""Check a preserved macOS peer against a newer device-bound relay on loopback.

The caller supplies the two builds and their libraries explicitly. All account
sessions and file contents are synthetic, and each child process is owned and
stopped by this test. A dyld trace verifies which library each process loaded.
"""

import base64
from contextlib import ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading


class Authority(BaseHTTPRequestHandler):
    """Return only the fixed test identities; never consult a real account."""

    def do_POST(self):
        """Answer the relay's device query from in-memory test identities only."""
        document = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert self.path == '/Account/GraphQL'
        assert document['query'] == 'mutation RelaySession { appSession(input: {intent: relay}) { account { sub } device } }'
        identity = {
            'session=host': ('alice', 'registered-host'),
            'session=client': ('alice', 'registered-client'),
        }.get(self.headers.get('Cookie', ''))
        session = {'account': {'sub': identity[0]}, 'device': {'id': identity[1]}} if identity else None
        body = json.dumps({'data': {'appSession': session}}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        """Keep HTTP headers and synthetic credentials out of the test log."""
        pass


def sha256(path):
    """Read an immutable test input so the caller can detect replacement."""
    return hashlib.sha256(path.read_bytes()).hexdigest()


def child_environment(library):
    """Select one build's library without inheriting a caller's dyld overrides."""
    env = {key: value for key, value in os.environ.items() if not key.startswith('DYLD_')}
    env['DYLD_LIBRARY_PATH'] = str(library.parent)
    env['DYLD_PRINT_LIBRARIES'] = '1'
    return env


def verify_library(trace, expected):
    """Require the process to have loaded exactly the requested library file."""
    lines = [line for line in trace.splitlines() if '/libiiWebServer.' in line]
    assert len(lines) == 1 and str(expected.parent) + '/libiiWebServer.' in lines[0], (expected, lines)
    loaded = Path(lines[0][lines[0].index(str(expected.parent) + '/libiiWebServer.'):]).resolve(strict=True)
    assert loaded == expected, (expected, loaded)
    print('LOADED', loaded, flush=True)


def stop(process):
    """Stop only the test-owned child, escalating if its graceful exit stalls."""
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def ready_line(process, stderr_path):
    """Read one child readiness line with a bounded wait and failure context."""
    result = queue.Queue()
    threading.Thread(target=lambda: result.put(process.stdout.readline()), daemon=True).start()
    try:
        line = result.get(timeout=10)
    except queue.Empty as error:
        raise AssertionError('Process did not become ready: ' + stderr_path.read_text(errors='replace')) from error
    assert line, 'Process exited before readiness: ' + stderr_path.read_text(errors='replace')
    return line.strip()


def main(arguments):
    """Own the synthetic authority, peers, relay and temporary resource tree."""
    if sys.platform != 'darwin' or len(arguments) != 7:
        raise SystemExit('Expected macOS legacy peer, current peer, relay, their three libraries, and a resource workspace')
    legacy, current, relay, legacy_lib, current_lib, relay_lib, workspace = map(Path, arguments)
    artifacts = [path.resolve(strict=True) for path in (legacy, current, relay, legacy_lib, current_lib, relay_lib)]
    legacy, current, relay, legacy_lib, current_lib, relay_lib = artifacts
    original = {str(path): sha256(path) for path in artifacts}
    assert original[str(legacy)] != original[str(current)]
    assert original[str(legacy_lib)] != original[str(current_lib)]
    for path, digest in original.items():
        print('ARTIFACT', digest, path, flush=True)

    with tempfile.TemporaryDirectory(dir=workspace, prefix='mixed-relay-') as directory, ExitStack() as cleanup:
        root = Path(directory)
        share = root / 'files'
        share.mkdir()
        payload = b'iiWebServer mixed-version test\0\xff'
        (share / 'sample.bin').write_bytes(payload)
        for device in ('host', 'client'):
            credential = root / (device + '.session')
            credential.write_text('session=' + device)
            credential.chmod(0o600)

        authority = ThreadingHTTPServer(('127.0.0.1', 0), Authority)
        cleanup.callback(authority.server_close)
        cleanup.callback(authority.shutdown)
        threading.Thread(target=authority.serve_forever, daemon=True).start()

        def launch(name, executable, library, args):
            """Start and register a child for cleanup, then verify its library."""
            stderr_path = root / (name + '.stderr')
            stderr = cleanup.enter_context(stderr_path.open('w'))
            process = subprocess.Popen([str(executable), *args], stdout=subprocess.PIPE, stderr=stderr,
                                       text=True, env=child_environment(library))
            cleanup.callback(stop, process)
            line = ready_line(process, stderr_path)
            verify_library(stderr_path.read_text(errors='replace'), library)
            return process, line

        relay_process, line = launch('relay', relay, relay_lib,
            ['--device-bound', '--address', '127.0.0.1', '--port', '0', '--session-url',
             f'http://127.0.0.1:{authority.server_port}/Account/GraphQL'])
        port = int(line.rsplit(':', 1)[1])

        def peer_args(device, bound):
            """Address the local test relay with one synthetic device session."""
            return ['--relay', f'ws://127.0.0.1:{port}', '--no-local',
                    '--credential-file', str(root / (device + '.session')),
                    '--id', 'registered-' + device] + (['--device-bound'] if bound else [])

        def host(name, executable, library, bound):
            """Start a test host which exposes only the synthetic fixture root."""
            process, line = launch(name, executable, library, peer_args('host', bound) + ['--root', str(share)])
            assert json.loads(line)['ready']
            return process

        def read(name, executable, library, bound):
            """Verify a remote read returned the fixture bytes from this build."""
            result = subprocess.run([str(executable), *peer_args('client', bound), '--peer', 'registered-host',
                                     '--read', '--path', 'sample.bin'], capture_output=True, text=True,
                                    timeout=12, env=child_environment(library))
            verify_library(result.stderr, library)
            diagnostic = '\n'.join(line for line in result.stderr.splitlines() if not line.startswith('dyld['))
            assert result.returncode == 0, (name, result.stdout, diagnostic)
            response = json.loads(result.stdout)
            assert response['transport'] == 'remote' and base64.b64decode(response['result']['data']) == payload

        old_host = host('old-host', legacy, legacy_lib, False)
        read('current-client-to-old-host', current, current_lib, True)
        stop(old_host)
        print('PASS current client reads from preserved legacy host', flush=True)

        new_host = host('new-host', current, current_lib, True)
        read('old-client-to-current-host', legacy, legacy_lib, False)
        print('PASS preserved legacy client reads from current host', flush=True)

        old_client, line = launch('old-client-idle', legacy, legacy_lib, peer_args('client', False))
        assert json.loads(line)['ready']
        read('concurrent-current-client', current, current_lib, True)
        assert old_client.poll() is None and new_host.poll() is None and relay_process.poll() is None
        print('PASS old and current non-host sessions share the verified device without disconnecting', flush=True)

    assert original == {str(path): sha256(path) for path in artifacts}, 'A tested artifact changed during the test'
    print('PASS all tested executables and libraries remained unchanged', flush=True)


if __name__ == '__main__':
    main(sys.argv[1:])
