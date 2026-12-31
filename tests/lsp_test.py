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
    {"jsonrpc": "2.0", "id": 4, "method": "textDocument/formatting", "params": {}},
    {"jsonrpc": "2.0", "method": "textDocument/didChange",
     "params": {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": 'v = 1\n'}]}}])
assert by_id(res, 1)["result"]["capabilities"]["positionEncoding"] == "utf-8"
d = diags(res)
assert [span(x) for x in d[0]] == [(1, 12, 13, "undefined name 'w'"), (2, 15, 19, "undefined name 'nope'")], d[0]
assert d[1] == [], d[1]
hover = by_id(res, 2)["result"]["contents"]["value"]  # the doc of `+`, then the form under the cursor
assert hover.startswith("```lisp\na + b\n```\nSum of two numbers") and hover.endswith("```lisp\n(+ (sq 3) w)\n```"), hover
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

# 4. go to definition (also into a module file), references, rename
import os
demo_path = os.path.abspath("tests/defs_demo.cosl")
demo_uri, demo = "file://" + demo_path, open(demo_path).read()
def pos(needle, skip=0):
    i = demo.index(needle) + skip
    return {"line": demo.count("\n", 0, i), "character": i - (demo.rfind("\n", 0, i) + 1)}
def req(i, method, needle, skip=0, **extra):
    params = {"textDocument": {"uri": demo_uri}, "position": pos(needle, skip)}; params.update(extra)
    return {"jsonrpc": "2.0", "id": i, "method": method, "params": params}
res = session(["utf-8"], [(demo_uri, demo)], [
    req(10, "textDocument/definition", "helper(items"),
    req(11, "textDocument/definition", "add([1 2]"),
    req(13, "textDocument/references", "+ sum", 2),
    req(14, "textDocument/rename", "doubled +", 0, newName="twice")])
d = by_id(res, 10)["result"]
assert d["uri"] == demo_uri and d["range"]["start"] == {"line": 0, "character": 0} and d["range"]["end"]["character"] == 6, d
d = by_id(res, 11)["result"]
assert d["uri"].endswith("/tests/mods/vec.cosl") and d["range"]["start"] == {"line": 2, "character": 0}, d
refs = by_id(res, 13)["result"]
assert sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in refs) == [(2, 2), (4, 12)], refs
edits = by_id(res, 14)["result"]["changes"][demo_uri]
assert sorted((e["range"]["start"]["line"], e["range"]["start"]["character"], e["newText"]) for e in edits) == [(3, 2, "twice"), (4, 2, "twice")], edits
caps = by_id(res, 1)["result"]["capabilities"]
assert caps["definitionProvider"] and caps["referencesProvider"] and caps["renameProvider"]

# 5. completion: names in scope, a module's public fields (not its private helpers), modules next to the file
typed = 'helper (n) = { n * 2 }\ntotal (items) = {\n  it\n}\nv = import "mods/vec"\nw = v.\nm = .mods.pa\n'
def at_end_of(needle):
    i = typed.index(needle) + len(needle)
    return {"line": typed.count("\n", 0, i), "character": i - (typed.rfind("\n", 0, i) + 1)}
def complete(i, needle):
    return {"jsonrpc": "2.0", "id": i, "method": "textDocument/completion",
            "params": {"textDocument": {"uri": demo_uri}, "position": at_end_of(needle)}}
res = session(["utf-8"], [(demo_uri, typed)], [complete(20, "  it"), complete(21, "w = v."), complete(22, ".mods.pa")])
labels = lambda i: {item["label"]: item["kind"] for item in by_id(res, i)["result"]["items"]}
assert labels(20) == {"items": 6}, labels(20)
assert labels(21) == {"add": 3, "dot": 3, "norm2": 3}, labels(21)
assert labels(22) == {"parity": 9}, labels(22)
assert by_id(res, 1)["result"]["capabilities"]["completionProvider"]["triggerCharacters"] == [".", ":"]

# 6. semantic tokens: color by role (definitions, parameters, captured, modules, compile time, literals)
color_path = os.path.abspath("tests/color_demo.cosl")
color_uri, color_text = "file://" + color_path, open(color_path).read()
res = session(["utf-8"], [(color_uri, color_text)], [
    {"jsonrpc": "2.0", "id": 30, "method": "textDocument/semanticTokens/full", "params": {"textDocument": {"uri": color_uri}}}])
legend = by_id(res, 1)["result"]["capabilities"]["semanticTokensProvider"]["legend"]
data, lines, decoded, line, char = by_id(res, 30)["result"]["data"], color_text.split("\n"), [], 0, 0
for k in range(0, len(data), 5):
    dl, dc, length, kind, mods = data[k:k + 5]
    line += dl; char = char + dc if dl == 0 else dc
    names = [m for bit, m in enumerate(legend["tokenModifiers"]) if mods & (1 << bit)]
    decoded.append((lines[line][char:char + length], legend["tokenTypes"][kind]) + tuple(names))
expected = [("; a counter that captures its step", "comment"), ("make_counter", "function", "declaration"),
            ("step", "parameter", "declaration"), ("next", "function", "declaration"), ("n", "parameter", "declaration"),
            ("+", "operator"), ("step", "variable", "captured"), ("next", "variable", "declaration"),
            ("v", "variable", "declaration"), ("import", "keyword"), ('"mods/vec"', "string"),
            ("label", "function", "declaration"), ("x", "parameter", "declaration"), ("choose", "macro"),
            ("<", "operator"), ("0", "number"), ('"negative"', "string"), ("quote", "keyword"),
            ("sum", "variable", "declaration"), ("v", "namespace"), ("1", "number"), ("2", "number"), ("3", "number"),
            ("4", "number"), (".mods", "namespace"), ("parity", "variable", "declaration")]
assert decoded == expected, decoded

# 7. hover runs the file: what the cursor's form leaves once the globals are known (its residual)
run_uri = "file:///tmp/cosl%20residual.cosl"
run_text = 'step = 2 * 3\nf (n) = { n + step * 2 }\nforever (n) = { forever(n) }\nstuck = forever(0)\n'
res = session(["utf-8"], [(run_uri, run_text)], [
    {"jsonrpc": "2.0", "id": 30, "method": "textDocument/hover",
     "params": {"textDocument": {"uri": run_uri}, "position": {"line": 1, "character": 12}}}])
assert by_id(res, 30)["result"]["contents"]["value"].endswith("```lisp\n(+ n (* step 2))\n; => (+ n 12)\n```"), by_id(res, 30)

# 8. hover documents the name under the cursor: a function by the comment lines above it, a
#    local by where it is bound, a prelude function, a special form
doc_uri = "file:///tmp/cosl%20doc.cosl"
doc_text = '; How far each step goes.\nstep = 2\n; Count from n, `step` at a time.\ncounter (n) = {\n  next = n + step\n  next\n}\nfirst = [1 2]:map(counter)\nlabel = quote(done)\n'
def hover_at(line, character, i):
    return {"jsonrpc": "2.0", "id": i, "method": "textDocument/hover",
            "params": {"textDocument": {"uri": doc_uri}, "position": {"line": line, "character": character}}}
res = session(["utf-8"], [(doc_uri, doc_text)], [hover_at(7, 19, 40), hover_at(5, 3, 41), hover_at(7, 15, 42), hover_at(8, 9, 43), hover_at(4, 13, 44)])
text_of = lambda i: by_id(res, i)["result"]["contents"]["value"]
assert text_of(40).startswith("```lisp\ncounter (n)\n```\nCount from n, `step` at a time."), text_of(40)
assert text_of(41).startswith("`next`: a local of this function.\nbound on line 5: `next = n + step`"), text_of(41)
assert text_of(42).startswith("```lisp\nxs:map(f)\n```"), text_of(42)
assert text_of(43).startswith("```lisp\nquote(e)   'e\n```"), text_of(43)
assert text_of(44).startswith("```lisp\nstep = 2\n```\nHow far each step goes."), text_of(44)

# 9. the dot sugar: `.x` in a block exports the x around it (definition, references and hover
#    follow that x); `.step` in an expression is the step visible there
dot_uri = "file:///tmp/cosl%20dot.cosl"
dot_text = 'point (x y) = {\n  norm () = { x * x + y * y }\n  { .x .y .norm }\n}\nstep = 3\nshifted (n) = { n + .step }\n'
def dot_req(i, method, line, character):
    return {"jsonrpc": "2.0", "id": i, "method": method,
            "params": {"textDocument": {"uri": dot_uri}, "position": {"line": line, "character": character},
                       "context": {"includeDeclaration": True}}}
res = session(["utf-8"], [(dot_uri, dot_text)], [dot_req(50, "textDocument/definition", 2, 5),
    dot_req(51, "textDocument/references", 1, 14), dot_req(52, "textDocument/definition", 5, 21),
    dot_req(53, "textDocument/hover", 2, 5)])
start = lambda loc: (loc["range"]["start"]["line"], loc["range"]["start"]["character"])
assert start(by_id(res, 50)["result"]) == (0, 7), by_id(res, 50)          # .x  -> the parameter x
assert (2, 5) in [start(r) for r in by_id(res, 51)["result"]], by_id(res, 51)  # x's references include .x
assert start(by_id(res, 52)["result"]) == (4, 0), by_id(res, 52)          # .step -> step = 3
assert by_id(res, 53)["result"]["contents"]["value"].startswith("`.x`: `x = x`, so `x` is a field of this block; the `x` it takes is a parameter."), by_id(res, 53)
# renaming the parameter x keeps the field x: `.x` becomes `x = width` (and `.y .norm` its own line)
res = session(["utf-8"], [(dot_uri, dot_text)], [{"jsonrpc": "2.0", "id": 54, "method": "textDocument/rename",
    "params": {"textDocument": {"uri": dot_uri}, "position": {"line": 0, "character": 7}, "newName": "width"}}])
texts = sorted(edit["newText"] for edit in by_id(res, 54)["result"]["changes"][dot_uri])
assert texts == ["width", "width", "width", "x = width\n  "], texts

# 10. fuel: a macro that computes on and on costs one diagnostic, not a hung server
fuel_uri = "file:///tmp/cosl%20fuel.cosl"
fuel_text = 'spin (n) = { spin(n) }\nstuck (quote(form)) = { spin(0) }\ny = stuck(a)\n'
res = session(["utf-8"], [(fuel_uri, fuel_text)], [])
assert [d["message"] for d in diags(res)[0]] == ["out of fuel: checking took more than 3000 ms"], diags(res)

print("LSP TEST PASSED")
