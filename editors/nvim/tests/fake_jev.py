#!/usr/bin/env python3
"""Scripted stand-in for the Jev helper (`dsco mcp serve` exposing jev_decide).

Speaks just enough MCP for the plugin: initialize, then tools/call jev_decide.
Decisions come from keywords in the typed line, so tests are deterministic and
no request leaves the machine. Every call is appended to $FAKE_JEV_LOG.
"""
import json
import os
import sys
import time

RULES = [
    ("look up", "research", 0.97),
    ("what did you just", "review_changes", 0.98),
    ("throw that away", "undo_last_turn", 0.95),
    ("halt", "cancel_turn", 0.96),
    ("sure, go on", "approve_request", 0.97),
    ("not that", "reject_request", 0.94),
    ("maybe", "research", 0.52),
]


def reply(msg_id, obj):
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": msg_id, "result": obj}) + "\n")
    sys.stdout.flush()


def tool_text(msg_id, payload):
    reply(msg_id, {"content": [{"type": "text", "text": json.dumps(payload)}], "isError": not payload.get("ok", False)})


def main():
    log = os.environ.get("FAKE_JEV_LOG")
    for line in sys.stdin:
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        method, msg_id = msg.get("method"), msg.get("id")
        if method == "initialize":
            reply(msg_id, {"protocolVersion": "2024-11-05", "capabilities": {}, "serverInfo": {"name": "fake-jev", "version": "0"}})
        elif method == "tools/call":
            args = msg["params"]["arguments"]
            if log:
                grants = {k: v for k, v in os.environ.items() if k.startswith("DSCO_ALLOW_")}
                with open(log, "a", encoding="utf-8") as handle:
                    handle.write(json.dumps({"tool": msg["params"]["name"], "arguments": args, "grants": grants}) + "\n")
            typed = args["state"].split("\n", 1)[0]
            if "SLOWJEV" in typed:
                time.sleep(4)
            if "DENYJEV" in typed:
                tool_text(msg_id, {"ok": False, "kind": "choice", "choice": "", "confidence": 0.0,
                                   "receipt": {"schema": "dsco.jev_decide.v1", "status": "transport_denied", "applied": False}})
                continue
            choice, confidence = "agent_task", 0.93
            if "BADLABEL" in typed:
                choice = "rm_rf_everything"
            else:
                for needle, label, conf in RULES:
                    if needle in typed:
                        choice, confidence = label, conf
                        break
            tool_text(msg_id, {"ok": True, "kind": "choice", "choice": choice, "confidence": confidence,
                               "receipt": {"schema": "dsco.jev_decide.v1", "status": "ok", "applied": False}})
        elif msg_id is not None:
            sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": msg_id, "error": {"code": -32601, "message": "no"}}) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
