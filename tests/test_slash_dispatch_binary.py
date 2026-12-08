"""Offline regression for slash-command dispatch. Run with python3 FILE ./dsco."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check(binary):
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(HOME=tmp, TMPDIR=tmp, PATH='/usr/bin:/bin', TERM='dumb',
                   DSCO_ENV_FILE='/dev/null', DSCO_SECURE_STORE_NO_PROMPT='1',
                   DSCO_NO_SUPERVISE='1', DSCO_PRICING_OFFLINE='1',
                   DSCO_DISABLE_PROVIDER_FABRIC_AUTO='1', DSCO_KITTY_AGENT_WINDOWS='0',
                   OPENAI_API_BASE='http://127.0.0.1:1/v1', OPENAI_API_KEY='test-only')
        commands = ['/ask', '/modelx', '/model', '/notebook unexpected', '/cost',
                    '/branch audit', '/quit']
        result = subprocess.run([str(binary), '--tui', '-i', '--profile', 'worker',
                                 '--provider', 'openai', '-m', 'fixture-model'],
                                env=env, cwd=tmp, input='\n'.join(commands) + '\n',
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors='replace', timeout=30, check=True)
        text = re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]', '', result.stdout)

        def reply(cmd):
            return text.split('\n  ' + cmd + '\n', 1)[1].split('▌ user', 1)[0]

        assert 'usage: /ask <model> <question>' in reply('/ask')
        assert 'unknown command' in reply('/modelx')
        assert 'model: fixture-model' in reply('/model')
        assert 'unknown command' in reply('/notebook unexpected')
        assert '0 response attempts' in reply('/cost')
        branch = Path(tmp, '.dsco/sessions/_branch_audit.json')
        assert 'unexpected' not in json.dumps(json.loads(branch.read_text()))
    print('PASS: bare ask, prefix collisions, unchanged model, zero attempts, fresh branch')


if __name__ == '__main__':
    check(Path(sys.argv[1]).resolve(strict=True))
