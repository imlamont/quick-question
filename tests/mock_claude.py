#!/usr/bin/env python3
"""Stand-in for the Claude Code CLI, put first on PATH as `claude` by run.sh.

Appends {"argv": [...], "stdin": "...", "no_claude_md": <CLAUDE_CODE_DISABLE_CLAUDE_MDS
or null>} to $QQ_MOCK_CLAUDE_LOG for every run,
then behaves according to the --model it was given:
  cc-error     a JSON result with is_error set, exit 1 (what claude does for a bad model)
  cc-junk      no JSON at all, a line on stderr, exit 1
  cc-slow      sleeps past any test timeout
  cc-empty     a successful, empty result
  cc-maxturns  what claude prints when it reaches --max-turns
  cc-tool      acts as an MCP client of the server in --mcp-config (qq's tool
               server): the prompt is a list of steps separated by " ;; ",
               "LIST" to report the tools offered, or "CALL name {json}" to call
               one; the answer has one line per step
  anything else: a successful result "claude says <model>"

Like the real claude, it keeps the MCP server's stderr to itself.
"""
import json
import os
import subprocess
import sys
import time

argv = sys.argv[1:]
stdin = sys.stdin.read()
with open(os.environ["QQ_MOCK_CLAUDE_LOG"], "a") as log:
    log.write(json.dumps({"argv": argv, "stdin": stdin,
                          "no_claude_md": os.environ.get("CLAUDE_CODE_DISABLE_CLAUDE_MDS")}) + "\n")


def flag(name):
    return argv[argv.index(name) + 1] if name in argv else None


def result(text, is_error=False, code=0):
    print(json.dumps({"type": "result", "subtype": "success", "is_error": is_error,
                      "result": text}))
    sys.exit(code)


class Server:
    def __init__(self, config):
        spec = json.loads(config)["mcpServers"]["qq"]
        self.proc = subprocess.Popen([spec["command"]] + spec["args"], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                     text=True)
        self.next_id = 0

    def ask(self, method, params=None):
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            msg["params"] = params
        self.proc.stdin.write(json.dumps(msg) + "\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            return None
        return json.loads(line)

    def notify(self, method):
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "method": method}) + "\n")
        self.proc.stdin.flush()

    def close(self):
        self.proc.stdin.close()
        self.proc.wait()


model = flag("--model") or ""

if model == "cc-error":
    result("There's an issue with the selected model (cc-error).", True, 1)
if model == "cc-junk":
    print("not json")
    print("Error: something broke\nmore detail", file=sys.stderr)
    sys.exit(1)
if model == "cc-slow":
    time.sleep(30)
if model == "cc-empty":
    result("")
if model == "cc-maxturns":
    print(json.dumps({"type": "result", "subtype": "error_max_turns", "is_error": True,
                      "result": None, "errors": ["Reached maximum number of turns (21)"]}))
    sys.exit(1)
if model == "cc-tool":
    config = flag("--mcp-config")
    if not config:
        result("no tools")
    server = Server(config)
    init = server.ask("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                     "clientInfo": {"name": "mock-claude", "version": "0"}})
    if not init:
        result("the tool server did not start", True, 1)
    server.notify("notifications/initialized")
    names = [t["name"] for t in server.ask("tools/list")["result"]["tools"]]
    lines = []
    for step in stdin.split(" ;; "):
        step = step.strip()
        if step == "LIST":
            lines.append("TOOLS " + ",".join(names))
        elif step.startswith("CALL "):
            name, _, args = step[5:].partition(" ")
            r = server.ask("tools/call", {"name": name, "arguments": json.loads(args or "{}")})
            text = r["result"]["content"][0]["text"]
            lines.append(name + (" [error]" if r["result"]["isError"] else "") + ": " + text)
    server.close()
    result("\n".join(lines))
result("claude says " + model)
