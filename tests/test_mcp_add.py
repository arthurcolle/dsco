"""Hot-add one loopback peer without restarting the first or duplicating the second."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import tempfile
import threading


def run(binary):
    with tempfile.TemporaryDirectory() as root:
        config = Path(root, '.dsco', 'mcp.json')
        config.parent.mkdir()
        starts = []

        class Peer(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                msg = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                if 'id' not in msg:
                    self.send_response(202)
                    self.end_headers()
                    return
                if msg['method'] == 'initialize':
                    starts.append(self.path)
                    # Discovery already collected the first config. Make the second
                    # peer available for an explicit add, not a global reload.
                    configure(['first', 'second'])
                    result = {'protocolVersion': '2024-11-05', 'capabilities': {'tools': {}},
                              'serverInfo': {'name': self.path[1:], 'version': '1'}}
                else:
                    result = {'tools': []}
                payload = json.dumps({'jsonrpc': '2.0', 'id': msg['id'], 'result': result}).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        with ThreadingHTTPServer(('127.0.0.1', 0), Peer) as srv:
            def configure(names):
                config.write_text(json.dumps({'mcpServers': {n: {'url': f'http://127.0.0.1:{srv.server_port}/{n}'} for n in names}}))
            configure(['first'])
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            try:
                proc = subprocess.run([str(binary), '--tui', '-i', '--profile', 'worker', '--provider', 'lmstudio', '-m', 'local'],
                    input='/mcp\n/mcp add missing\n/mcp add second\n/mcp add second\n/mcp\n/quit\n',
                    capture_output=True, text=True, cwd=root, timeout=30,
                    env=dict(HOME=root, TMPDIR=root, PATH='/usr/bin:/bin', TERM='dumb', DSCO_MCP_SYNC='1',
                             DSCO_ENV_FILE='/dev/null', DSCO_PRICING_OFFLINE='1', DSCO_DISABLE_SHARED_HOME_OAUTH='1',
                             DSCO_NO_SUPERVISE='1', DSCO_KITTY_AGENT_WINDOWS='0', DSCO_DURABLE_AUTOWAKE='0'))
            finally:
                srv.shutdown()
        output = proc.stdout + proc.stderr
        assert proc.returncode == 0 and starts == ['/first', '/second'], (starts, output[-1500:])
        for marker in ('1 connected', 'not available', 'already connected', '2 connected'):
            assert marker in output, (marker, output[-1500:])
        print('PASS: one then two connected, duplicate and absent names do not start another peer')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', type=Path, required=True)
    run(parser.parse_args().binary.resolve(strict=True))
