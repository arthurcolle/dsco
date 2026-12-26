#!/usr/bin/env python3
"""Scripted ACP client over stdio against `dsco acp serve` with a real dsco child.

The child talks to a local OpenAI-compatible SSE fixture, so no provider is
contacted. Verifies session/update streaming (agent_message_chunk, tool_call,
tool_call_update, usage_update), session/request_permission bridging for a
gate ask that headless would otherwise deny (allow and reject), and
session/cancel returning stopReason "cancelled".
"""
import argparse
import http.server
import json
import os
from pathlib import Path
import select
import subprocess
import tempfile
import threading
import time


def sse(delta, reason):
    chunks = [dict(id='fx', choices=[dict(index=0, delta=delta, finish_reason=None)]),
              dict(id='fx', choices=[dict(index=0, delta={}, finish_reason=reason)],
                   usage={'prompt_tokens': 11, 'completion_tokens': 3, 'cost': 0})]
    return (''.join('data: ' + json.dumps(c) + '\n\n' for c in chunks) + 'data: [DONE]\n\n').encode()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary', type=Path, default=Path('./dsco'))
    args = ap.parse_args()
    binary = str(args.binary.resolve(strict=True))
    state = {'n': 0, 'command': 'echo ACP_TOOL_OK', 'slow': False}

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            state['n'] += 1
            if state['slow']:
                time.sleep(30)
            has_result = any(m.get('role') == 'tool' for m in body.get('messages', []))
            if not has_result:
                payload = sse({'tool_calls': [{'index': 0, 'id': f'call-{state["n"]}', 'type': 'function',
                              'function': {'name': 'bash', 'arguments': json.dumps({'command': state['command']})}}]},
                              'tool_calls')
            else:
                payload = sse({'content': 'ACP_FIXTURE_DONE'}, 'stop')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    checks = []

    def check(name, cond, detail=''):
        checks.append(name)
        assert cond, f'{name}: {detail}'

    with tempfile.TemporaryDirectory(prefix='dsco-acp-stream-') as tmp:
        env = dict(HOME=tmp, TMPDIR=tmp, PATH='/usr/bin:/bin:/usr/sbin:/sbin', LANG='en_US.UTF-8',
            OPENAI_API_KEY='local-fixture', OPENAI_API_BASE=f'http://127.0.0.1:{server.server_port}/v1',
            DSCO_ENV_FILE='/dev/null', DSCO_PRICING_OFFLINE='1', DSCO_SECURE_STORE_NO_PROMPT='1',
            DSCO_DISABLE_DEFAULT_FALLBACKS='1', DSCO_AUTO_FALLBACK='0', DSCO_DYNAMIC_FAILOVER='0',
            DSCO_DISABLE_PROVIDER_FABRIC_AUTO='1', DSCO_NO_AUTO_SUPERVISE='1', DSCO_NO_SUPERVISE='1',
            DSCO_BANNER='0', DSCO_AUTO_GOAL='0', DSCO_TOOL_ALLOWLIST='bash',
            DSCO_CONTEXT_DB=str(Path(tmp) / 'context.db'), DSCO_CHRONICLE_DIR=str(Path(tmp) / 'chronicle'),
            DSCO_ACP_DSCO_BIN=binary, DSCO_ACP_PROVIDER='openai', DSCO_ACP_MODEL='fixture-model',
            DSCO_ROUTER_POLICY='adaptive', DSCO_PERMISSION_BRIDGE_TIMEOUT_S='60',
            # Approval asks exist only under an enforcing governance model (the
            # shipped default is DSCO_GOV_MODEL=none, which never asks).
            DSCO_GOV_MODEL='standard')
        proc = subprocess.Popen([binary, 'acp', 'serve'], cwd=tmp, env=env, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)

        def send(obj):
            proc.stdin.write(json.dumps(obj) + '\n')
            proc.stdin.flush()

        def recv(timeout=60):
            r, _, _ = select.select([proc.stdout], [], [], timeout)
            assert r, 'timeout waiting for agent output'
            line = proc.stdout.readline()
            assert line, 'agent closed stdout'
            return json.loads(line)

        def turn(rid, sid, text, on_permission=None, cancel_after=None):
            send({'jsonrpc': '2.0', 'id': rid, 'method': 'session/prompt',
                  'params': {'sessionId': sid, 'prompt': [{'type': 'text', 'text': text}]}})
            updates, perms = [], []
            started = time.time()
            cancelled = False
            while True:
                msg = recv()
                if msg.get('id') == rid and ('result' in msg or 'error' in msg):
                    return msg, updates, perms
                if msg.get('method') == 'session/update':
                    updates.append(msg['params']['update'])
                    if cancel_after and not cancelled and len(updates) >= cancel_after:
                        send({'jsonrpc': '2.0', 'method': 'session/cancel', 'params': {'sessionId': sid}})
                        cancelled = True
                elif msg.get('method') == 'session/request_permission':
                    perms.append(msg)
                    assert on_permission, ('unexpected permission request', rid, msg)
                    send({'jsonrpc': '2.0', 'id': msg['id'], 'result': on_permission(msg)})
                assert time.time() - started < 120

        send({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {'protocolVersion': 1}})
        check('initialize', recv()['result']['agentInfo']['name'] == 'dsco-acp')
        send({'jsonrpc': '2.0', 'id': 2, 'method': 'session/new', 'params': {'cwd': tmp, 'mcpServers': []}})
        sid = recv()['result']['sessionId']

        # A. Streaming updates for a tool turn.
        res, ups, _ = turn(3, sid, 'Run the fixture command.')
        kinds = [u['sessionUpdate'] for u in ups]
        check('stopReason end_turn', res['result']['stopReason'] == 'end_turn', res)
        calls = [u for u in ups if u['sessionUpdate'] == 'tool_call']
        check('tool_call update', calls and calls[0]['kind'] == 'execute' and calls[0]['rawInput']['command'] == 'echo ACP_TOOL_OK', ups)
        done = [u for u in ups if u['sessionUpdate'] == 'tool_call_update']
        check('tool_call_update completed', done and done[0]['status'] == 'completed' and done[0]['toolCallId'] == calls[0]['toolCallId']
              and 'ACP_TOOL_OK' in done[0]['content'][0]['content']['text'], done)
        check('agent_message_chunk final text', any(u['sessionUpdate'] == 'agent_message_chunk' and 'ACP_FIXTURE_DONE' in u['content']['text'] for u in ups), kinds)
        usage = [u for u in ups if u['sessionUpdate'] == 'usage_update']
        check('usage_update', usage and usage[-1]['used'] >= 28 and usage[-1]['cost']['currency'] == 'USD', usage)

        # B. Gate ask (critical destructive shell, headless would deny) → request_permission.
        state['command'] = 'mkdir -p scratch_dir && rm -rf scratch_dir && echo PERM_RAN'
        allow = lambda m: {'outcome': {'outcome': 'selected', 'optionId': 'allow_once'}}
        res, ups, perms = turn(4, sid, 'Clean scratch.', on_permission=allow)
        check('request_permission sent', len(perms) == 1 and perms[0]['params']['toolCall']['title'] == 'bash'
              and {o['kind'] for o in perms[0]['params']['options']} == {'allow_once', 'reject_once'}, perms)
        upd = [u for u in ups if u['sessionUpdate'] == 'tool_call_update']
        check('allowed tool ran', upd and upd[0]['status'] == 'completed' and 'PERM_RAN' in upd[0]['content'][0]['content']['text'], upd)
        reject = lambda m: {'outcome': {'outcome': 'selected', 'optionId': 'reject_once'}}
        res, ups, perms = turn(5, sid, 'Clean scratch again.', on_permission=reject)
        upd = [u for u in ups if u['sessionUpdate'] == 'tool_call_update']
        check('rejected tool failed', perms and upd and upd[0]['status'] == 'failed' and 'PERM_RAN' not in upd[0]['content'][0]['content']['text'], upd)

        # C. Cancel mid-turn → stopReason cancelled.
        state['command'] = 'echo SLOW_TOOL'
        state['slow'] = True
        t0 = time.time()
        res, ups, _ = turn(6, sid, 'Slow request.', cancel_after=1)
        check('cancel → cancelled', res['result']['stopReason'] == 'cancelled' and time.time() - t0 < 20, res)
        state['slow'] = False

        proc.stdin.close()
        check('server exits cleanly', proc.wait(timeout=20) == 0)
    server.shutdown()
    print(json.dumps({'status': 'PASS', 'checks': len(checks), 'names': checks}))


if __name__ == '__main__':
    main()
