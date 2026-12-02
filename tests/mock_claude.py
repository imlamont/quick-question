#!/usr/bin/env python3
"""Stand-in for the Claude Code CLI, put first on PATH as `claude` by run.sh.

Appends {"argv": [...], "stdin": "..."} to $QQ_MOCK_CLAUDE_LOG for every run,
then behaves according to the --model it was given:
  cc-error  a JSON result with is_error set, exit 1 (what claude does for a bad model)
  cc-junk   no JSON at all, a line on stderr, exit 1
  cc-slow   sleeps past any test timeout
  cc-empty  a successful, empty result
  anything else: a successful result "claude says <model>"
"""
import json
import os
import sys
import time

argv = sys.argv[1:]
stdin = sys.stdin.read()
with open(os.environ["QQ_MOCK_CLAUDE_LOG"], "a") as log:
    log.write(json.dumps({"argv": argv, "stdin": stdin}) + "\n")

model = argv[argv.index("--model") + 1] if "--model" in argv else ""


def result(text, is_error=False):
    print(json.dumps({"type": "result", "subtype": "success", "is_error": is_error,
                      "result": text}))


if model == "cc-error":
    result("There's an issue with the selected model (cc-error).", True)
    sys.exit(1)
if model == "cc-junk":
    print("not json")
    print("Error: something broke\nmore detail", file=sys.stderr)
    sys.exit(1)
if model == "cc-slow":
    time.sleep(30)
if model == "cc-empty":
    result("")
    sys.exit(0)
result("claude says " + model)
