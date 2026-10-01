#!/usr/bin/env python3
"""E2E for `nexus-agent --mcp-serve` (Stage 1 outbound MCP server).

Spawns the real binary with pipes, drives one full session over ndjson
JSON-RPC, and asserts the responses. Exits non-zero on any failure.
Run from the repo root (tools/tools.json + tools/lib are CWD-relative):
    python3 scripts/loadtest/mcp_e2e.py
"""
import json
import subprocess
import sys
import time

BIN = "./build/nexus-agent"
REQ_TIMEOUT_S = 30  # per-request read budget


def read_response(proc, deadline):
    """Read one ndjson response line before the deadline."""
    while time.time() < deadline:
        line = proc.stdout.readline()
        if line:
            return json.loads(line)
        if proc.poll() is not None:
            raise AssertionError(f"server exited early rc={proc.returncode}")
        time.sleep(0.05)
    raise AssertionError("timed out waiting for a response")


def send(proc, obj):
    proc.stdin.write(json.dumps(obj) + "\n")
    proc.stdin.flush()


def main():
    failures = []

    def check(cond, what):
        print(("PASS " if cond else "FAIL ") + what)
        if not cond:
            failures.append(what)

    proc = subprocess.Popen(
        [BIN, "--mcp-serve"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1,
    )
    try:
        # 1. initialize -> capabilities + serverInfo
        send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                    "params": {"protocolVersion": "2025-06-18",
                               "capabilities": {},
                               "clientInfo": {"name": "e2e", "version": "0"}}})
        r = read_response(proc, time.time() + REQ_TIMEOUT_S)
        check(r.get("id") == 1, "initialize echoes id")
        check(r["result"]["protocolVersion"] == "2025-06-18",
              "initialize negotiates 2025-06-18")
        check("tools" in r["result"]["capabilities"],
              "capabilities.tools present")

        # 2. notifications/initialized -> NO output line (a fast tools/list
        #    whose response arrives on the first read proves the silence)
        send(proc, {"jsonrpc": "2.0", "method": "notifications/initialized"})
        send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
        r = read_response(proc, time.time() + REQ_TIMEOUT_S)
        check(r.get("id") == 2,
              "notifications/initialized produced no response line")

        # 3. tools/list -> curated 13, shell present
        names = [t["name"] for t in r["result"]["tools"]]
        check(len(names) == 13, f"tools/list has 13 tools (got {len(names)})")
        check("shell" in names, "shell exposed")
        check("ask_user" not in names, "ask_user not exposed")

        # 4. tools/call read_file on the spec -> content
        send(proc, {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                    "params": {"name": "read_file",
                               "arguments": {"path":
                                   "plans/2026-09-30-mcp-bridge-stage1-design.md"}}})
        r = read_response(proc, time.time() + REQ_TIMEOUT_S)
        check(r["result"]["content"][0]["type"] == "text",
              "tools/call returns text content")
        check("Outbound stdio MCP server" in r["result"]["content"][0]["text"],
              "read_file returns the spec body")
        check(not r["result"]["isError"], "read_file not an error")

        # 5. stdin close -> exit 0 within 5s
        proc.stdin.close()
        rc = proc.wait(timeout=5)
        check(rc == 0, f"clean exit on EOF (rc={rc})")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    if failures:
        print(f"\nmcp_e2e: {len(failures)} failure(s)")
        return 1
    print("mcp_e2e: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
