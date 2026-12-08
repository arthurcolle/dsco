#!/usr/bin/env python3
"""Headless Neovim tests for editors/nvim (dsco.nvim).

Part 1 runs the plugin's Lua suite against the real `dsco acp serve` adapter
with a scripted child. Part 2 drives one real turn per posture through
Neovim -> ACP -> a real dsco child -> the live capability gate. The child's
model is a loopback OpenAI-compatible SSE fixture, so no provider is contacted.

The scripted model replays the sequence that used to wedge a self-hosted
session: a shell command that names a URL, a plain source search whose pattern
is a credential marker, then an ordinary build step. Under default grants it
now completes; DSCO_FLOW_GUARD=strict shows the earlier behaviour. A headless dsco run ends when
a tool call is denied, so when the plugin re-prompts after a posture denial
the scripted model leaves the denied step out, as a real one is told to.
"""
import argparse
import http.server
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
PLUGIN_TESTS = ROOT / "editors" / "nvim" / "tests"
NVIM_TIMEOUT_S = 240

STEPS = [
    ("bash", {"command": "printf '%s\\n' 'https://example.invalid/doc-page'"}),
    ("grep_files", {"pattern": "private_key", "path": "gate_source.c"}),
    ("bash", {"command": "printf build-step"}),
]


def sse(delta, reason):
    chunks = [dict(id="fx", choices=[dict(index=0, delta=delta, finish_reason=None)]),
              dict(id="fx", choices=[dict(index=0, delta={}, finish_reason=reason)],
                   usage={"prompt_tokens": 11, "completion_tokens": 3, "cost": 0})]
    return ("".join("data: " + json.dumps(c) + "\n\n" for c in chunks) + "data: [DONE]\n\n").encode()


def user_text(messages):
    parts = []
    for message in messages:
        if message.get("role") != "user":
            continue
        content = message.get("content")
        if isinstance(content, str):
            parts.append(content)
        elif isinstance(content, list):
            parts.extend(str(block.get("text", "")) for block in content if isinstance(block, dict))
    return "\n".join(parts)


def remaining_steps(prompt):
    """STEPS, minus the call a follow-up prompt says was denied."""
    marker = "because the call `"
    if marker not in prompt:
        return STEPS
    denied = prompt.split(marker, 1)[1].split("`", 1)[0]
    if denied.startswith("grep_files"):
        return [STEPS[0], STEPS[2]]
    if "example.invalid" in denied:
        return STEPS[1:]
    return STEPS


class Fixture(http.server.BaseHTTPRequestHandler):
    """Issues the steps one per request, keyed on how many tool results came back."""

    def log_message(self, format, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        messages = body.get("messages", [])
        steps = remaining_steps(user_text(messages))
        done = sum(1 for m in messages if m.get("role") == "tool")
        if done < len(steps):
            name, arguments = steps[done]
            payload = sse({"tool_calls": [{"index": 0, "id": f"call-{done + 1}", "type": "function",
                                           "function": {"name": name, "arguments": json.dumps(arguments)}}]},
                          "tool_calls")
        else:
            payload = sse({"content": "GATE_FIXTURE_DONE"}, "stop")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def nvim_run(nvim, script, env, cwd):
    proc = subprocess.run([nvim, "--headless", "-u", "NONE", "-i", "NONE", "-l", str(script)],
                          env=env, cwd=cwd, capture_output=True, text=True, timeout=NVIM_TIMEOUT_S)
    lines = [line for line in proc.stdout.splitlines() if line.startswith("{")]
    assert lines, f"{script.name}: no JSON result (exit {proc.returncode})\n{proc.stderr[-3000:]}"
    return proc.returncode, json.loads(lines[-1]), proc.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", type=Path, default=ROOT / "dsco")
    ap.add_argument("--nvim", default="nvim")
    args = ap.parse_args()
    binary = str(args.binary.resolve(strict=True))
    nvim = shutil.which(args.nvim)
    assert nvim, "nvim is required for this test and was not found on PATH"

    checks = []

    def check(name, cond, detail=""):
        checks.append(name)
        assert cond, f"{name}: {detail}"

    # Part 1: the plugin suite against the real adapter and a scripted child.
    env = dict(os.environ, DSCO_TEST_BIN=binary, DSCO_SECURE_STORE_NO_PROMPT="1")
    for var in [k for k in env if k.startswith("DSCO_ALLOW_") or k.startswith("DSCO_ACP_")]:
        del env[var]
    code, suite, stderr = nvim_run(nvim, PLUGIN_TESTS / "run.lua", env, str(ROOT))
    check("plugin suite", code == 0 and suite["status"] == "PASS" and suite["failed"] == 0, f"{suite}\n{stderr[-3000:]}")

    # Part 2: the live gate, one turn per posture.
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def turn(posture):
        with tempfile.TemporaryDirectory(prefix="dsco-nvim-gate-") as tmp:
            work = Path(tmp) / "work"
            work.mkdir()
            (work / "gate_source.c").write_text('static const char *marks[] = {"private_key", NULL};\n')
            env = dict(HOME=tmp, TMPDIR=tmp, PATH=os.environ.get("PATH", "/usr/bin:/bin"), LANG="en_US.UTF-8",
                       OPENAI_API_KEY="local-fixture", OPENAI_API_BASE=f"http://127.0.0.1:{server.server_port}/v1",
                       DSCO_ENV_FILE="/dev/null", DSCO_PRICING_OFFLINE="1", DSCO_SECURE_STORE_NO_PROMPT="1",
                       DSCO_DISABLE_DEFAULT_FALLBACKS="1", DSCO_AUTO_FALLBACK="0", DSCO_DYNAMIC_FAILOVER="0",
                       DSCO_DISABLE_PROVIDER_FABRIC_AUTO="1", DSCO_NO_AUTO_SUPERVISE="1", DSCO_NO_SUPERVISE="1",
                       DSCO_BANNER="0", DSCO_AUTO_GOAL="0", DSCO_TOOL_ALLOWLIST="bash,grep_files",
                       DSCO_CONTEXT_DB=str(Path(tmp) / "context.db"), DSCO_CHRONICLE_DIR=str(Path(tmp) / "chronicle"),
                       DSCO_RUNS_DIR=str(Path(tmp) / "runs"), DSCO_ACP_DSCO_BIN=binary,
                       DSCO_TEST_BIN=binary, DSCO_TEST_POSTURE=posture)
            code, out, stderr = nvim_run(nvim, PLUGIN_TESTS / "gate.lua", env, str(work))
            check(f"{posture}: run settled", code == 0 and out["finished"] and out["stop"] == "end_turn",
                  f"{out}\n{stderr[-2000:]}")
            return out

    def denial(tool):
        return tool["denial"] or {}

    def shape(out):
        return [(t["turn"], t["title"], t["status"]) for t in out["tools"]]

    # Default grants: the sequence that used to wedge a session now runs to
    # the end in one turn. Searching source for a credential word is not
    # secret access, and a local build step is not an egress leg.
    out = turn("guarded")
    check("guarded: URL command, marker grep and build step all run under default grants",
          shape(out) == [(1, "bash", "completed"), (1, "grep_files", "completed"), (1, "bash", "completed")], shape(out))
    check("guarded: task finished in one turn with no denials",
          out["turns"] == 1 and "GATE_FIXTURE_DONE" in out["reply"] and "build-step" in out["tools"][2]["output"]
          and "denied" not in out["transcript"], out["transcript"])

    # DSCO_FLOW_GUARD=strict restores the earlier rules: the grep latches the
    # private-data leg and the build step after it is refused.
    out = turn("strict")
    check("strict: URL command and marker grep run, then the build step is refused",
          shape(out) == [(1, "bash", "completed"), (1, "grep_files", "completed"), (1, "bash", "failed")], shape(out))
    build = out["tools"][2]
    check("strict: the refusal is the trifecta guard, with an approval-gated recovery",
          denial(build).get("kind") == "trifecta" and denial(build).get("recovery") is True, build)
    check("strict: stopped and left to the operator",
          out["turns"] == 1 and "dsco ends a headless run when a tool call is refused" in out["transcript"], out["transcript"])

    # build: offline. The network-marked command is refused by the posture, the
    # plugin carries on, and the marker grep and the build step both run: with
    # no untrusted input the guard has nothing to latch on.
    out = turn("build")
    check("build: URL command refused, then the follow-up turn greps and builds",
          shape(out) == [(1, "bash", "failed"), (2, "grep_files", "completed"), (2, "bash", "completed")], shape(out))
    url, grep, build = out["tools"]
    check("build: refusal comes from the posture, not the guard",
          denial(url).get("kind") == "posture" and denial(url).get("var") == "DSCO_ALLOW_NET", url)
    check("build: grep matched the credential marker and the build step ran",
          "private_key" in grep["output"] and "build-step" in build["output"], [grep, build])
    check("build: task finished in the follow-up turn",
          out["turns"] == 2 and "GATE_FIXTURE_DONE" in out["reply"] and "continuing without that call (1 of 2)" in out["transcript"],
          out["transcript"])

    # research: online, but credential-shaped input is refused, so the
    # private-data leg never opens and later exec still runs.
    out = turn("research")
    check("research: URL command runs, marker grep refused, follow-up turn still executes",
          shape(out) == [(1, "bash", "completed"), (1, "grep_files", "failed"), (2, "bash", "completed"), (2, "bash", "completed")],
          shape(out))
    grep = out["tools"][1]
    check("research: refusal comes from the posture",
          denial(grep).get("kind") == "posture" and denial(grep).get("var") == "DSCO_ALLOW_SECRETS", grep)
    check("research: task finished in the follow-up turn",
          out["turns"] == 2 and "GATE_FIXTURE_DONE" in out["reply"] and "build-step" in out["tools"][3]["output"], out["tools"])

    server.shutdown()
    print(json.dumps({"status": "PASS", "plugin_suite_checks": suite["checks"], "checks": len(checks), "names": checks}))


if __name__ == "__main__":
    main()
