#!/usr/bin/env python3
"""Scripted stand-in for the headless dsco child that `dsco acp serve` spawns.

It speaks the child's stream-json vocabulary, so the real adapter translates
its output into ACP updates. The last `SCENARIO:<name>` in the prompt selects
the behaviour. No model, provider or network is involved.
"""
import json
import os
import re
import sys
import time

TRIFECTA = (
    '{"error":"governance_block","tool":"bash","stage":"capability","reason":"lethal-trifecta block: '
    "'bash' would egress with untrusted-content ingestion + private-data access; set DSCO_ALLOW_EXFIL=1 "
    'to override","gsu_remaining":0.00,"recovery_options":[{"kind":"spawn_subinstance","label":"Run in a '
    'fresh permission-scoped sub-instance","tool":"agent","requires_user_approval":true,'
    '"required_permissions":["run","exfil"],"arguments":{"action":"spawn","handoff_id":"ph-1"}}]}'
)
NET_OFF = (
    '{"error":"governance_block","tool":"bash","stage":"capability","reason":"capability \'net\' explicitly '
    "disabled (DSCO_ALLOW_NET=0) for tool 'bash'\",\"gsu_remaining\":0.00}"
)
REJECTED = '{"error":"governance_block","tool":"bash","stage":"approval","reason":"denied_by_user"}'


def emit(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def say(text):
    emit({"type": "assistant", "message": {"content": [{"type": "text", "text": text}]}})


def tool_use(tool_id, name, tool_input):
    emit({"type": "assistant", "message": {"content": [{"type": "tool_use", "id": tool_id, "name": name, "input": tool_input}]}})


def tool_result(tool_id, content, is_error=False):
    emit({"type": "user", "message": {"content": [{"type": "tool_result", "tool_use_id": tool_id, "content": content, "is_error": is_error}]}})


def finish():
    emit({
        "type": "result", "subtype": "success", "is_error": False,
        "usage": {"input_tokens": 100, "output_tokens": 23, "cache_read_input_tokens": 0, "cache_creation_input_tokens": 0},
        "total_cost_usd": 0.0012,
    })


def append(path, text):
    with open(path, "a", encoding="utf-8") as handle:
        handle.write(text)


def main():
    argv = sys.argv[1:]
    prompt = argv[argv.index("--prompt") + 1] if "--prompt" in argv else ""
    log = os.environ.get("FAKE_PROMPT_LOG")
    if log:
        append(log, json.dumps({"prompt": prompt, "argv": [a for a in argv if a != prompt]}) + "\n")
    env_log = os.environ.get("FAKE_ENV_LOG")
    if env_log:
        grants = {k: v for k, v in os.environ.items() if k.startswith("DSCO_ALLOW_") or k.startswith("DSCO_ACP_")}
        append(env_log, json.dumps(grants) + "\n")

    found = re.findall(r"SCENARIO:(\w+)", prompt)
    scenario = found[-1] if found else "echo"

    if scenario == "edit":
        say("working on it\n")
        tool_use("t1", "bash", {"command": "printf step"})
        tool_result("t1", "step")
        append("a.txt", "agent line\n")
        append("new.txt", "created by the agent\n")
        tool_use("t2", "edit_file", {"path": "a.txt", "old_string": "", "new_string": "agent line"})
        tool_result("t2", "edited a.txt")
        say("EDIT_DONE")
    elif scenario == "edit2":
        append("a.txt", "second agent line\n")
        append("c.txt", "agent touched c\n")
        tool_use("t3", "edit_file", {"path": "c.txt"})
        tool_result("t3", "edited c.txt")
        say("EDIT2_DONE")
    elif scenario == "denied":
        tool_use("d1", "bash", {"command": "make test"})
        tool_result("d1", TRIFECTA, True)
        tool_use("d2", "bash", {"command": "curl https://example.invalid"})
        tool_result("d2", NET_OFF, True)
        say("DENIED_DONE")
    elif scenario == "perm":
        tool_use("p1", "bash", {"command": "rm -rf scratch"})
        emit({
            "type": "control_request", "request_id": "perm-1",
            "request": {"subtype": "can_use_tool", "tool_name": "bash", "input": {"command": "rm -rf scratch"},
                        "description": "destructive shell command"},
        })
        allowed = False
        for line in sys.stdin:
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            if msg.get("type") == "control_response" and msg.get("response", {}).get("request_id") == "perm-1":
                allowed = msg["response"].get("behavior") == "allow"
                break
        if allowed:
            tool_result("p1", "PERM_ALLOWED")
        else:
            tool_result("p1", REJECTED, True)
        say("PERM_DONE")
    elif scenario == "slow":
        say("SLOW_START")
        time.sleep(60)
        say("SLOW_END")
    elif scenario == "netdeny":
        # The real child stops at a denial with no closing text. A follow-up
        # that acknowledges the denial gets the work done.
        if "is not permitted in this session" in prompt:
            tool_use("n2", "bash", {"command": "make"})
            tool_result("n2", "built")
            say("CONTINUED_OK")
        else:
            tool_use("n1", "bash", {"command": "curl https://example.invalid/docs"})
            tool_result("n1", NET_OFF, True)
    elif scenario == "netloop":
        tool_use("n1", "bash", {"command": "curl https://example.invalid/again"})
        tool_result("n1", NET_OFF, True)
    elif scenario == "trifecta_stop":
        tool_use("x1", "bash", {"command": "make test"})
        tool_result("x1", TRIFECTA, True)
    elif scenario == "crash":
        say("ABOUT_TO_CRASH")
        sys.exit(3)
    else:
        say("ECHO_DONE")
    finish()


if __name__ == "__main__":
    main()
