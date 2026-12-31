#!/usr/bin/env python3
"""End-to-end test of the COSL language server (tools/lsp.cosl): `make test-lsp`."""
import json, subprocess, sys

def frame(o, ascii=False):
    b = json.dumps(o, ensure_ascii=ascii).encode()  # raw UTF-8, as editors send it (ascii: \uXXXX escapes)
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

def session(encodings, opens, requests, ascii=False):
    msgs = [{"jsonrpc": "2.0", "id": 1, "method": "initialize",
             "params": {"capabilities": {"general": {"positionEncodings": encodings}}}},
            {"jsonrpc": "2.0", "method": "initialized", "params": {}}]
    for uri, text in opens:
        msgs.append({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                     "params": {"textDocument": {"uri": uri, "languageId": "cosl", "version": 1, "text": text}}})
    msgs += requests + [{"jsonrpc": "2.0", "id": 99, "method": "shutdown"}, {"jsonrpc": "2.0", "method": "exit"}]
    p = subprocess.run(["./cosl", "tools/lsp.cosl"], input=b"".join(frame(m, ascii) for m in msgs),
                       capture_output=True, timeout=120)
    assert p.returncode == 0, p.stderr.decode()
    out, res = p.stdout, []
    while out:
        head, _, rest = out.partition(b"\r\n\r\n")
        n = int(head.split(b":")[1])
        res.append(json.loads(rest[:n])); out = rest[n:]
    return res

def by_id(res, i): return next(r for r in res if r.get("id") == i)
def diags(res): return [r["params"]["diagnostics"] for r in res if r.get("method") == "textDocument/publishDiagnostics"]
def span(d): s, e = d["range"]["start"], d["range"]["end"]; return (s["line"], s["character"], e["character"], d["message"])

uri = "file:///tmp/cosl%20lsp%20test.cosl"
bad = 'sq (n) = { n * n }\nv = sq(3) + w\nprint "héllo" nope\n'

# 1. diagnostics, hover, symbols, unknown method, fixed document -> diagnostics cleared (UTF-8 positions)
res = session(["utf-8"], [(uri, bad)], [
    {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
     "params": {"textDocument": {"uri": uri}, "position": {"line": 1, "character": 10}}},
    {"jsonrpc": "2.0", "id": 3, "method": "textDocument/documentSymbol", "params": {"textDocument": {"uri": uri}}},
    {"jsonrpc": "2.0", "id": 4, "method": "textDocument/definition", "params": {}},
    {"jsonrpc": "2.0", "method": "textDocument/didChange",
     "params": {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": 'v = 1\n'}]}}])
assert by_id(res, 1)["result"]["capabilities"]["positionEncoding"] == "utf-8"
d = diags(res)
assert [span(x) for x in d[0]] == [(1, 12, 13, "undefined name 'w'"), (2, 15, 19, "undefined name 'nope'")], d[0]
assert d[1] == [], d[1]
assert by_id(res, 2)["result"]["contents"]["value"] == "```lisp\n(+ (sq 3) w)\n```", by_id(res, 2)
assert [(s["name"], s["kind"]) for s in by_id(res, 3)["result"]] == [("sq", 12), ("v", 13)]
assert by_id(res, 4)["error"]["code"] == -32601

# 2. UTF-16 positions (the default): "é" is 2 bytes but 1 UTF-16 unit
res = session([], [(uri, bad)], [])
assert by_id(res, 1)["result"]["capabilities"]["positionEncoding"] == "utf-16"
assert span(diags(res)[0][1]) == (2, 14, 18, "undefined name 'nope'"), diags(res)[0]

# 2b. the same document with non-ASCII sent as \u escapes decodes to the same text and positions
res = session([], [(uri, bad)], [], ascii=True)
assert span(diags(res)[0][1]) == (2, 14, 18, "undefined name 'nope'"), diags(res)[0]

# 3. a real 1500-line file checks clean, and the server's own names don't leak into the check
text = open("tests/test.cosl").read()
res = session(["utf-8"], [("file://" + __import__("os").path.abspath("tests/test.cosl"), text)], [])
assert diags(res)[0] == [], diags(res)[0]

print("LSP TEST PASSED")
