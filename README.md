# COL (*Cedric's Own Lisp*, nicknamed *Jules*)

A minimal, homoiconic, immutable, **GC-free** Lisp dialect (`.jul`) and **Basic Block Versioning-Based Tracing (BBVBT)** x86-64 Copy-and-Patch JIT compiler written in **~7,150 lines** of C11 and Lua 5.4 (`365 KB` standalone binary, zero external runtime dependencies).

## Highlights

- **C-Expressions Over Lisp S-Expressions**: Natural spaced *or* glued infix math & boolean logic (`x * o.x + y * o.y`, `i + 1 <= n and n % 2 == 0`, `-x`), postfix `.field` / `:fn(...)` / `f(a b)` / `v[i]`, `do ... else/also ... end` block aliases, `snake_case`, and lone `=` as pure whitespace — all disappearing in the reader into 100% homoiconic prefix S-expressions.
- **Universal `:` Method Piping + `.` Closure OOP**: `.` reaches inside a closure's lexical state (`p1.add(p2).dot(p1)`), while `:` pipes *any* value as the 1st argument into *any* function, primitive, unified `Seq` helper (`List` + `Vec`), namespace fn, or macro in scope (`[1 -2 3]:filter(Pos):map(sq):reduce(+ 0)`, `"a-b":replace("-" "_"):len()`). Every function you write is instantly a chainable method on every type — with zero threading macros, zero classes/traits, and zero runtime dispatch.
- **Closures Are All You Need**: Functions, ordered-layout `let { ... }` structs/OOP objects, callable objects, `quote(param)` syntax macros, closure-based gradual types (`Int`, `Float`, `Seq`, `Record`, `Has`), DSL scopes, actors (`actor`, `become`, `join`), and `extern` C FFI functions share one immutable `(Fn*, env)` representation.
- **Homoiconic Single-IR BBVBT JIT**: Lazy SBBV + Tarjan SCC loop fusion + `VObj` scalar replacement + RPython-style `promote` meta-tracing over one ANF S-expression IR. Pass `--loops` to inspect fused native loops printed straight back as readable COL code.
- **19-Register 2-Bank Copy-and-Patch & Zero-`libffi` FFI**: Maximizes all 11 GPRs + 8 XMMs under Clang `preserve_none` (`1,457` register-direct stencils), with direct SysV x86-64 FFI stencils (`~6 ns` raw C calls, `~12.5 ns` `libm` `sin`/`cos`).
- **Zero-GC Dual-Stack Memory & Packed `Vec`s**: Alternating scratch/result stacks (`a`/`b`), geometric tail-loop `tidy` compaction, $O(1)$ stack-tip `grow`, and unified packed C-layout `Vec`s (`f64`, `i64`, `i32`, `u8`) passed zero-copy to C via `ptr`.

## Quick Start

Requires `clang` (x86-64 with `preserve_none` for JIT; falls back cleanly to the interpreter elsewhere) and `lua` 5.4 (only needed to regenerate `stencils.h`).

```bash
# Build ./jules and run all 6 test modes (including -DPOISON dead-stack audit)
make test

# Run the 9-workload benchmark suite (0.82 s vs 1.21 s LuaJIT 2.1 on Ryzen 7 8840HS)
make bench

# Inspect fused native loops printed back as COL S-expressions
./jules --loops tests/bench.jul

# Run realistic examples (meta-traced LPeg parsing VM & SVG scene renderer)
./jules --stats examples/lpeg_vm.jul
./jules --stats examples/scene_svg.jul
```

## Documentation

- **[COL.md](COL.md)** — Language reference & deep dive (C-expressions, Glue Rule, 9 special forms, closures, gradual types, FFI, dual stacks).
- **[PAPER.md](PAPER.md)** — Full JIT architecture & evaluation paper (ANF IR, SBBV, `VObj`, Tarjan SCC fusion, 19-register stencils, dual stacks, and head-to-head LuaJIT 2.1 benchmarks).
