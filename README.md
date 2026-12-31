# COSL (**C**edric's **O**wn **S**ugared **L**isp)

*Say "coseul", as in French.*

A minimal, homoiconic, immutable, **GC-free** Lisp dialect (`.cosl`) and **Basic Block Versioning-Based Tracing (BBVBT)** x86-64 Copy-and-Patch JIT compiler written in **~11,200 lines** of C11 and Lua 5.4 (`6,214` cosl.c + `3,944` jit.h + `118` cosl.h + `933` mkstencils.lua; `593 KB` standalone binary, zero external runtime dependencies).

## Highlights

- **C-Expressions Over Lisp S-Expressions**: Natural spaced *or* glued infix math & boolean logic (`x * o.x + y * o.y`, `i + 1 <= n and n % 2 == 0`, `-x`), postfix `.field` / `:f(...)` / `f(a b)` / `v[i]`, `{ ... }` unified blocks (`else`/`also` separators; **the final statement decides** — binding ⇒ namespace table, expression ⇒ its value), `snake_case`, and `=` as the single unified binding form, written infix (`x = 42`, `f (a b) = { ... }`, `(a b) = { ... }`) — all disappearing in the reader into 100% homoiconic prefix S-expressions.
- **Universal `:` Method Piping + `.` Closure OOP**: `.` reaches inside a closure's lexical state (`p1.add(p2).dot(p1)`), while `:` pipes *any* value as the 1st argument into *any* function, primitive, unified `Sequence` helper (`List` + `Vector`), namespace function, or macro in scope (`[1 -2 3]:filter(Pos):map(sq):reduce(+ 0)`, `"a-b":replace("-" "_"):length()`). Every function you write is instantly a chainable method on every type — with zero threading macros, zero classes/traits, and zero runtime dispatch.
- **Closures Are All You Need**: Functions, ordered-layout `{ ... }` structs/OOP objects, callable objects, `quote(param)` syntax macros, closure-based gradual types (`Integer`, `Float`, `Sequence`, `Record`, `Has`), DSL scopes, actors (`actor`, `become`, `join`), and `extern` C FFI functions share one immutable `(Fn*, env)` representation. Because `{ ... }` exports only its explicit `=` bindings while enclosing names are captured as upvalues, OOP gets **public vs private by layout for free**.
- **Homoiconic Single-IR BBVBT JIT**: Lazy SBBV + Tarjan SCC loop fusion + `VObj` scalar replacement + RPython-style `promote` meta-tracing over one ANF S-expression IR. Pass `--loops` to inspect fused native loops printed straight back as readable COSL code.
- **19-Register 2-Bank Copy-and-Patch & Zero-`libffi` FFI**: Maximizes all 11 GPRs + 8 XMMs under Clang `preserve_none` (`1,458` register-direct stencils), with direct SysV x86-64 FFI stencils (`~6 ns` raw C calls, `~12.5 ns` `libm` `sin`/`cos`).
- **Zero-GC Dual-Stack Memory & Packed `Vector`s**: Alternating scratch/result stacks (`a`/`b`), geometric tail-loop `tidy` compaction, $O(1)$ stack-tip `grow`, and unified packed C-layout `Vector`s (`f64`, `i64`, `i32`, `u8`) passed zero-copy to C via `ptr`.
- **QoL: `.x`, `..` Concat/Merge, `{ ..t }` Splicing, Lexical Shadowing**: `.x` self-exports an enclosing binding as field `x` (the `.` stands in for `x = x`; `{ .x .y .z }` exports all three); `..` concatenates strings (`"a" .. "b"`) and merges namespace tables (`t1 .. t2`) in order; `{ ..t }` splices a table's fields into a `{ ... }` block; and one unified shadow rule makes the **last binding win** across blocks, fields, merges and splices (`get`/`.field` scan from the end, `keys` preserves every slot).
- **S-Expressions Instead of JSON (`load_string` / `show`)**: Code and data are the same trees, so there is no separate object notation: `load_string("(1 \"two\" sym [3 4.5] ())")` loads the S-expression data syntax (with `|quoted|` symbols, `;` comments, `nan`/`inf`) and `show(v)` writes it back canonically — every data value round-trips with zero parser dependencies.
- **Unix/Plan 9 I/O Layer**: Per-VM `Fd` table with preopened slots exposed as `io.stdin`/`io.stdout`/`io.stderr`, byte-exact `read`/`write` (string or zero-copy packed `u8` vec) that distinguish EOF (`""`) from error (`nil` + Plan 9-style `last_error()` strings), `seek`/`file_info`/`read_directory`, virtual `/dev/null|zero|cons|std*`, isolated per-actor fd tables, lowercase namespace tables (`io.read_line`, `io.read_file`, `io.with_file`, `ffi.open`, `ffi.function`), and pure-COSL console `print`/`print_error`/`bytes`/`replace`.
- **Unified Tasks, Worker Pool, Channels, Async Fds & `await`**: actors, promises, channels and `spawn(thunk)` stackful tasks share one awaitable closure handle shape. `spawn` runs tasks on a stackful M:N worker pool (`min(CPU,4)` pthread workers, full BBVBT JIT, 512 KiB pooled `ucontext` C stacks, pinned tasks) with wait-queue parking at `await`/`receive`/`select`/`sleep`; `channel()` creates unbounded FIFO channels, `select(waitables...)` returns `[winner value]`, `sleep(ms)` uses a timer pthread, `pipe()` makes non-blocking OS pipes, and `read`/`write`/`io.read_line` transparently park on `EAGAIN` via the epoll fd poller; failed tasks/actors return `nil` + Plan 9-style `last_error()` traceback instead of killing the process. See COSL.md §14.
- **Modules: Every File Is a Namespace**: `.vec` binds the module next to this file and `.mods.vec.add` reaches straight into one (the same `.` as field access: "the name visible from here"); `v = import "vec"` is the string spelling and bare `import` splices it in; each file has its own top-level scope, its last expression (`{ .add .dot }`) chooses what's public, modules run once, cycles are errors, and names resolve like Lua's `require` (host loaders, then next to the file, then `COSL_PATH`). See COSL.md §4.1G.
- **Embeddable in C Like Lua (`cosl.h`)**: The entire engine is one dependency-free translation unit — `cosl_open/eval/register/call/global/close` with returnable error + traceback (no `exit`), configurable arena size, C host functions as first-class variadic closures (interpreted *and* JIT-compiled via `%host-call`), and values rooted off the dual stacks so they stay valid across calls.

## Quick Start

Requires `clang` (x86-64 with `preserve_none` for JIT; falls back cleanly to the interpreter elsewhere) and `lua` 5.4 (only needed to regenerate `stencils.h`).

```bash
# Build ./cosl and run all 7 test modes (including -DPOISON dead-stack audit + cosl.h embedding test)
make test

# Embed COSL in a C host via cosl.h (see examples/embed.c)
make embed && ./embed

# Run the 9-workload benchmark suite (0.82 s vs 1.21 s LuaJIT 2.1 on Ryzen 7 8840HS)
make bench

# Run a file, a one-liner, or standard input; the program's arguments are `arguments`
./cosl program.cosl one two
./cosl -e 'print [1 2 3]:map((x) = x * x)'
echo 'print arguments' | ./cosl - a b
./cosl --help

# Compile a program ahead of time to C (no PROT_EXEC needed; see COSL.md §16)
make libcosl_aot.o && ./cosl --emit-c program.c program.cosl && cc -O2 program.c libcosl_aot.o -o program -lm -ldl -pthread

# The Futamura projections: compile with an interpreter, generate a compiler, a compiler generator
./cosl examples/futamura.cosl
./cosl examples/cogen.cosl        # the big one: about half a minute

# Inspect fused native loops printed back as COSL S-expressions
./cosl --loops tests/bench.cosl

# Run realistic examples (meta-traced LPeg parsing VM & SVG scene renderer)
./cosl --stats examples/lpeg_vm.cosl
./cosl --stats examples/scene_svg.cosl

# Check a file without running it: every problem as file:line:col (exit 1 if any)
./cosl --check program.cosl

# Language server for your editor (LSP over stdio; see COSL.md §15)
./cosl tools/lsp.cosl
```

## Documentation

- **[COSL.md](COSL.md)** — Language reference & deep dive (C-expressions, Glue Rule, 9 special forms, closures, gradual types, FFI, dual stacks, C embedding API).
- **[PAPER.md](PAPER.md)** — Full JIT architecture & evaluation paper (ANF IR, SBBV, `VObj`, Tarjan SCC fusion, 19-register stencils, dual stacks, and head-to-head LuaJIT 2.1 benchmarks).
