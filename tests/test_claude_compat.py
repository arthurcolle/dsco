#!/usr/bin/env python3
"""Offline unit & integration tests for DSCO's --claude-compat CLI/hook/transcript layer."""

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DSCO_BIN = ROOT / "dsco"


class ClaudeCompatTests(unittest.TestCase):
    def test_flags_hooks_and_transcript_on_tool_exec(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dsco-cc-test-") as td:
            td_path = Path(td)
            compat_dir = td_path / "compat"
            hooks_log = td_path / "hooks.jsonl"
            plugin_dir = td_path / "plugin"
            (plugin_dir / "hooks").mkdir(parents=True)
            sys_file = td_path / "append-sys.txt"
            sys_file.write_text("Follow repository coding standards.", encoding="utf-8")

            log_cmd = (
                lambda ev: f'input=$(cat); printf \'{{"event":"{ev}","payload":%s}}\\n\' "$input" >> {hooks_log}'
            )

            settings = {
                "hooks": {
                    "PreToolUse": [
                        {
                            "matcher": "^cwd$",
                            "hooks": [{"type": "command", "command": log_cmd("PreToolUse")}],
                        }
                    ],
                    "PostToolUse": [
                        {
                            "matcher": "^cwd$",
                            "hooks": [{"type": "command", "command": log_cmd("PostToolUse")}],
                        }
                    ],
                    "SessionEnd": [
                        {"hooks": [{"type": "command", "command": log_cmd("SessionEnd")}]}
                    ],
                },
                "permissions": {"allow": ["mcp__demo"]},
            }

            (plugin_dir / "hooks" / "hooks.json").write_text(
                json.dumps(
                    {
                        "hooks": {
                            "SessionEnd": [
                                {
                                    "hooks": [
                                        {"type": "command", "command": log_cmd("PluginSessionEnd")}
                                    ]
                                }
                            ]
                        }
                    }
                ),
                encoding="utf-8",
            )

            env = {
                **os.environ,
                "DSCO_CLAUDE_COMPAT_DIR": str(compat_dir),
                "DSCO_MCP_SERVER": "none",
                "DSCO_NO_SUPERVISE": "1",
            }
            res = subprocess.run(
                [
                    str(DSCO_BIN),
                    "--claude-compat",
                    "--plugin-dir",
                    str(plugin_dir),
                    "--permission-mode",
                    "bypassPermissions",
                    "--session-id",
                    "compat-unit-1",
                    "--name",
                    "Unit Test Compat Session",
                    "--settings",
                    json.dumps(settings),
                    "--append-system-prompt-file",
                    str(sys_file),
                    "--tool-exec",
                    "cwd",
                    "{}",
                ],
                env=env,
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn('"ok":true', res.stdout.replace(" ", ""))

            # Transcript exists and starts with ai-title
            transcript = compat_dir / "transcripts" / "compat-unit-1.jsonl"
            self.assertTrue(transcript.is_file())
            lines = [json.loads(l) for l in transcript.read_text(encoding="utf-8").splitlines() if l.strip()]
            self.assertTrue(any(x.get("type") == "ai-title" and x.get("aiTitle") == "Unit Test Compat Session" for x in lines))

            # Both --settings and --plugin-dir hooks fired with valid session_id + transcript_path
            events = [json.loads(l) for l in hooks_log.read_text(encoding="utf-8").splitlines() if l.strip()]
            names = [e["event"] for e in events]
            self.assertIn("SessionEnd", names)
            self.assertIn("PluginSessionEnd", names)
            for ev in events:
                self.assertEqual(ev["payload"]["session_id"], "compat-unit-1")
                self.assertEqual(ev["payload"]["transcript_path"], str(transcript))

    def test_pre_tool_use_exit_2_blocks_tool_execution(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dsco-cc-block-") as td:
            td_path = Path(td)
            compat_dir = td_path / "compat"
            marker = td_path / "blocked.txt"

            settings = {
                "hooks": {
                    "PreToolUse": [
                        {
                            "matcher": "bash|run_command",
                            "hooks": [
                                {
                                    "type": "command",
                                    "command": 'cat >/dev/null; printf "Blocked by policy"; exit 2',
                                }
                            ],
                        }
                    ]
                }
            }
            env = {
                **os.environ,
                "DSCO_CLAUDE_COMPAT_DIR": str(compat_dir),
                "DSCO_MCP_SERVER": "none",
                "DSCO_NO_SUPERVISE": "1",
            }
            res = subprocess.run(
                [
                    str(DSCO_BIN),
                    "--claude-compat",
                    "--session-id",
                    "compat-block-1",
                    "--permission-mode",
                    "bypassPermissions",
                    "--settings",
                    json.dumps(settings),
                    "--tool-exec",
                    "bash",
                    json.dumps({"command": f"touch {marker}"}),
                ],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertFalse(marker.exists(), "PreToolUse exit 2 must block bash execution")
            combined = f"{res.stdout}\n{res.stderr}"
            self.assertIn("Blocked by policy", combined)


if __name__ == "__main__":
    unittest.main()
