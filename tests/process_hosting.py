"""Exercise the installed-style relay/host executables with a real HTTP authority."""
import base64
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading

relay_exe, host_exe, build = sys.argv[1:]


class Authority(BaseHTTPRequestHandler):
    def do_POST(self):
        document = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert self.path == '/Account/GraphQL'
        cookie = self.headers.get('Cookie', '')
        if document['query'] == 'query AccountSession { accountSession { account { sub } } }':
            account = {'sub': 'alice'} if cookie == 'account=alice' else {'sub': 'bob'} if cookie == 'account=bob' else None
            result = {'accountSession': {'account': account}}
        else:
            assert document['query'] == 'mutation RelaySession { appSession(input: {intent: relay}) { account { sub } device } }'
            identity = {
                'session=host': ('alice', 'registered-host'),
                'session=client': ('alice', 'registered-client'),
                'session=other': ('bob', 'registered-other'),
            }.get(cookie)
            result = {'appSession': {'account': {'sub': identity[0]}, 'device': {'id': identity[1]}}} if identity else {'appSession': None}
        body = json.dumps({'data': result}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def stop(process):
    process.terminate()
    try:
        process.wait(3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(3)


def line(process):
    ready = queue.Queue()
    threading.Thread(target=lambda: ready.put(process.stdout.readline()), daemon=True).start()
    try:
        value = ready.get(timeout=10)
    except queue.Empty as error:
        raise AssertionError('Process did not become ready') from error
    assert value, 'Process exited before reporting readiness'
    return value.strip()


with tempfile.TemporaryDirectory(dir=build, prefix='process-hosting-') as directory, ExitStack() as cleanup:
    root = Path(directory)
    share = root / 'files'
    share.mkdir()
    payload = b'iiWebServer cross-process file bytes\0\xff'
    (share / 'sample.bin').write_bytes(payload)
    for account in ('alice', 'bob'):
        path = root / (account + '.cookie')
        path.write_text('account=' + account)
        path.chmod(0o600)
    for device in ('host', 'client', 'other'):
        path = root / (device + '.session')
        path.write_text('session=' + device)
        path.chmod(0o600)
    authority = ThreadingHTTPServer(('127.0.0.1', 0), Authority)
    cleanup.callback(authority.server_close)
    cleanup.callback(authority.shutdown)
    threading.Thread(target=authority.serve_forever, daemon=True).start()
    relay = subprocess.Popen([relay_exe, '--port', '0', '--session-url', f'http://127.0.0.1:{authority.server_port}/Account/GraphQL'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    cleanup.callback(stop, relay)
    port = int(line(relay).rsplit(':', 1)[1])
    common = [host_exe, '--relay', f'ws://127.0.0.1:{port}', '--credential-file', str(root / 'alice.cookie')]
    # A CA option must not imply protection for a plaintext relay URL.
    plain_with_ca = subprocess.run(common + ['--id', 'client', '--relay-ca', str(root / 'unused-ca.pem')],
                                   capture_output=True, text=True, timeout=12)
    assert plain_with_ca.returncode == 2 and 'requires a WSS URL' in plain_with_ca.stderr
    for remote in (False, True):
        flags = ['--no-local'] if remote else []
        host = subprocess.Popen(common + ['--id', 'host', '--root', str(share)] + flags, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert json.loads(line(host))['ready']
            client = subprocess.run(common + ['--id', 'client', '--peer', 'host', '--read', '--path', 'sample.bin'] + flags, capture_output=True, text=True, timeout=12)
            assert client.returncode == 0, client.stderr + client.stdout
            result = json.loads(client.stdout)
            assert result['transport'] == ('remote' if remote else 'local'), result
            assert base64.b64decode(result['result']['data']) == payload
            print('PASS independent processes:', result['transport'])
        finally:
            stop(host)
    print('PASS HTTP authority -> relay -> two independent peers -> exact file bytes')

    # Exercise the executable's managed mode across processes. The authority,
    # not the registering peer, determines the session's account and device.
    bound_relay = subprocess.Popen([relay_exe, '--device-bound', '--port', '0', '--session-url',
                                    f'http://127.0.0.1:{authority.server_port}/Account/GraphQL'],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    cleanup.callback(stop, bound_relay)
    bound_port = int(line(bound_relay).rsplit(':', 1)[1])
    common = [host_exe, '--relay', f'ws://127.0.0.1:{bound_port}', '--device-bound', '--no-local']
    host = subprocess.Popen(common + ['--credential-file', str(root / 'host.session'),
                            '--id', 'registered-host', '--root', str(share)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert json.loads(line(host))['ready']
        def read_as(device, claimed_id):
            return subprocess.run(common + ['--credential-file', str(root / (device + '.session')),
                                  '--id', claimed_id, '--peer', 'registered-host', '--read',
                                  '--path', 'sample.bin'], capture_output=True, text=True, timeout=12)
        client = read_as('client', 'registered-client')
        assert client.returncode == 0, client.stderr + client.stdout
        result = json.loads(client.stdout)
        assert result['transport'] == 'remote' and base64.b64decode(result['result']['data']) == payload
        spoofed = read_as('client', 'forged-device')
        assert spoofed.returncode != 0 and json.loads(spoofed.stdout).get('error') == 'host_unavailable_or_timeout', spoofed.stdout
        other = read_as('other', 'registered-other')
        assert other.returncode != 0 and json.loads(other.stdout).get('error') == 'host_unavailable_or_timeout', other.stdout
        print('PASS device-bound relay: account isolation and forged device rejection')
    finally:
        stop(host)
