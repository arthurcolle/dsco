#!/usr/bin/env python3
"""Protocol smoke for `dsco acp serve` without consuming a model provider."""

import json
import argparse
import os
import stat
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=str(ROOT / "dsco"))
    args = parser.parse_args()
    binary = str(Path(args.binary).resolve())

    with tempfile.TemporaryDirectory(prefix="dsco-acp-test-") as tmp:
        fake = Path(tmp) / "fake-dsco"
        fake.write_text(
            "#!/bin/sh\n"
            "model=''\nprompt=''\n"
            "while [ \"$#\" -gt 0 ]; do\n"
            "  case \"$1\" in\n"
            "    --model) model=\"$2\"; shift 2 ;;\n"
            "    --prompt) prompt=\"$2\"; shift 2 ;;\n"
            "    *) shift ;;\n"
            "  esac\n"
            "done\n"
            "printf 'FAKE_DSCO_RESULT model=%s prompt=%s\\n' \"$model\" \"$prompt\"\n"
        )
        fake.chmod(fake.stat().st_mode | stat.S_IXUSR)

        env = os.environ.copy()
        env.update(
            {
                "DSCO_ACP_DSCO_BIN": str(fake),
                "DSCO_ROUTER_POLICY": "adaptive",
            }
        )
        proc = subprocess.Popen(
            [binary, "acp", "serve"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        assert proc.stdin and proc.stdout and proc.stderr

        def request(payload: dict) -> dict:
            proc.stdin.write(json.dumps(payload) + "\n")
            proc.stdin.flush()
            return json.loads(proc.stdout.readline())

        init = request({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        assert init["result"]["protocolVersion"] == 2
        assert init["result"]["agentInfo"]["name"] == "dsco-acp"

        created = request(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "session/new",
                "params": {"cwd": "/tmp", "systemPrompt": "system instruction"},
            }
        )
        session_id = created["result"]["sessionId"]
        assert session_id.startswith("dsco-")

        def prompt_turn(rid: int, blocks: list) -> tuple[str, dict]:
            """Send one prompt; return the fake child's echoed text and the result."""
            proc.stdin.write(
                json.dumps(
                    {
                        "jsonrpc": "2.0",
                        "id": rid,
                        "method": "session/prompt",
                        "params": {"sessionId": session_id, "prompt": blocks},
                    }
                )
                + "\n"
            )
            proc.stdin.flush()
            echoed = ""
            while True:
                row = json.loads(proc.stdout.readline())
                if row.get("id") == rid:
                    return echoed, row
                assert row["method"] == "session/update"
                text = row["params"]["update"]["content"]["text"]
                if "FAKE_DSCO_RESULT" in text:
                    echoed = text
                else:
                    assert "[DSCO router]" in text

        # The standard block key order (type before text) must deliver the
        # prompt exactly once.
        echoed, done = prompt_turn(3, [{"type": "text", "text": "format this short request"}])
        assert echoed.count("format this short request") == 1, echoed
        assert done["result"]["stopReason"] == "end_turn"

        # Blocks arrive once each and in order; json.dumps emits \uXXXX escapes
        # for the non-ASCII text, which must decode to the original characters.
        echoed, done = prompt_turn(
            4,
            [
                {"type": "text", "text": "ALPHA café"},
                {
                    "type": "resource",
                    "resource": {"uri": "file:///tmp/note.c", "mimeType": "text/x-c", "text": "BRAVO"},
                },
                {"type": "resource_link", "uri": "file:///tmp/linked.h", "name": "linked.h"},
                {"type": "text", "text": "CHARLIE"},
            ],
        )
        body = echoed.split("prompt=", 1)[1]
        assert body.count("ALPHA") == 1 and body.count("BRAVO") == 1 and body.count("CHARLIE") == 1, echoed
        assert "café" in body, echoed
        order = [body.index(mark) for mark in ("ALPHA", "file:///tmp/note.c", "BRAVO", "file:///tmp/linked.h", "CHARLIE")]
        assert order == sorted(order), echoed
        assert done["result"]["stopReason"] == "end_turn"

        # A prompt without any usable block is rejected, not run.
        proc.stdin.write(
            json.dumps(
                {
                    "jsonrpc": "2.0",
                    "id": 5,
                    "method": "session/prompt",
                    "params": {"sessionId": session_id, "prompt": [{"type": "image", "data": "", "mimeType": "image/png"}]},
                }
            )
            + "\n"
        )
        proc.stdin.close()
        rejected = json.loads(proc.stdout.readline())
        assert rejected["id"] == 5 and rejected["error"]["code"] == -32602, rejected
        stderr = proc.stderr.read()
        assert proc.wait(timeout=20) == 0, stderr

    print("dsco ACP server smoke: PASS")


if __name__ == "__main__":
    main()
