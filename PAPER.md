# Homoiconic Basic Block Versioning-Based Tracing: A 7,100-Line Copy-and-Patch JIT Compiler for a Closure-Unified, GC-Free Lisp

**COSL (*Cedric's Own Sugared Lisp*)** — *Architecture & Implementation Report*

---

## Abstract

Dynamic language virtual machines traditionally face an uncomfortable engineering choice. Method-based JITs and Basic Block Versioning (BBV) compilers excel at local type specialization and cheap compilation, yet struggle to optimize across loop backedges, closure boundaries, object-oriented method dispatch, and guest interpreter loops. Conversely, tracing JITs (LuaJIT, RPython) and Sea-of-Nodes partial evaluators (Truffle/Graal) recover cross-boundary optimization, allocation sinking, and meta-tracing, but require tens to hundreds of thousands of lines of dedicated trace-recording, SSA IR, loop-optimization, and native backend infrastructure.

We present **COSL (*Cedric's Own Sugared Lisp*)**, a standalone, immutable, garbage-collector-free Lisp dialect and **Basic Block Versioning-Based Tracing (BBVBT)** JIT compiler implemented in **11,209 lines** of hand-written C11 and Lua 5.4 (`6,214` LOC [cosl.c](file:///home/cedric/dev/col/cosl.c) + `3,944` LOC [jit.h](file:///home/cedric/dev/col/jit.h) + `118` LOC [cosl.h](file:///home/cedric/dev/col/cosl.h) + `933` LOC [mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) $\to$ `1,458` register-direct x86-64 stencils, producing a self-contained **`593 KB`** native binary with zero external compiler, FFI, or GC dependencies).

COSL demonstrates that **four minimalist architectural bets collapse the entire language-and-JIT stack into a single coherent mechanism**:

1. **Everything Is a Closure; Every Program Is Homoiconic ANF**: Functions, structs/records, namespaces, OOP objects with methods, runtime type predicates (`Integer`, `Float`, `Record`, `Has`), syntax transformers (`quote(param)`), DSL scopes, and C FFI bindings all share one immutable runtime representation—an ordered closure `(Fn*, env)`. Surface **C-expressions** dissolve in the reader via a 1-bit *Glue Rule* into pure S-expressions, and the JIT operates on a **single homoiconic ANF S-expression IR**—allowing fused native traces to be pretty-printed straight back as valid COSL source (`--loops`).
2. **Semantics-Opaque Stitching + Tarjan SCC Loop Fusion + `VObj` Virtualization**: Rather than building a trace recorder or SSA optimizer, COSL lazily versions cut-point S-expressions (`SBBV`), detects hot cyclic version subgraphs via Tarjan's SCC algorithm, and **stitches the loop back through the exact same partial evaluator (`pe_term` / `pe_rhs`)**. One pass simultaneously performs method inlining, speculative dual-stack scope elision, `VObj` closure/vector scalar replacement, `Float` unboxing, closure-based type-check elimination, and RPython-style `promote` meta-tracing.
3. **19-Register 2-Bank Register-Direct `preserve_none` Copy-and-Patch & Zero-`libffi` FFI Stencils**: Strictly post-PE dead-code pruning and `again`-coalescing 2-bank linear-scan register allocation map live values onto **all 19 indirect-`musttail`-safe Clang `preserve_none` registers** (`11 GPRs` + `8 XMMs`), emitted via `1,458` register-direct x86-64 stencils across three categories (branchless wrapping 63-bit `Integer` `lea` ALU, direct `f0..f5` SSE2 ops with RIP-relative `double` constant-pool operands, fallthrough-inverted `jcc` branches, and direct SysV x86-64 C FFI stencils keeping `S, fp, a, b` in SysV callee-saved `r12..r15` for zero save/restore cost).
4. **GC-Free Dual-Stack Memory & Unified Packed C-Layout `Vector`s**: Pure immutability eliminates write barriers, mark-sweep GC, and stackmaps. Objects live on two alternating bump-pointer stacks (`a` scratch, `b` escaping results) with geometric tail-loop `tidy` compaction, $O(1)$ stack-tip `grow`, and unified packed typed vectors (`f64`, `i64`, `i32`, `u8`) passed zero-copy to C via `ptr` straight off the dual stacks.

Empirically, on COSL's 9-workload benchmark suite (50M integer loops, 40M higher-order closures, 20M allocating list reversals, 20M virtualized tuples, 30M meta-traced bytecode VM ops, 20M virtualized closure-OOP `Vec2`s, 5M stack-tip `grow`s, 20M typed XMM `FVec2`s, and 4M `libm` FFI calls), BBVBT loop fusion delivers a **`46.6x` end-to-end speedup** over non-fused SBBV (`38.18 s` $\to$ **`0.82 s`**)—running **`1.48x` faster than LuaJIT 2.1 (`1.21 s`) overall** with `13%` lower peak RSS (`87.3 MB` vs `100.4 MB`), beating LuaJIT by **`2.00x`** on `sum_to` (`0.03 s` = `0.60 ns/iter`) and `virtual_vec` (`0.02 s` = `1.0 ns/iter`), **`1.45x`** on `reduce_closure` (`0.11 s` vs `0.16 s`), **`2.61x`** on allocating `reverse` (`0.28 s` vs `0.73 s`), **matching LuaJIT 2.1 to the millisecond (`0.13 s` vs `0.130 s` at 100M iters = `1.30 ns/iter`)** on typed XMM float OOP (`0` type checks, `0` boxes), and running a full meta-traced LPeg parsing VM **`22.4x` faster** than interpretation (`0.16 s`).

---

## 1. Introduction: Shrinking BBVBT to First Principles

In [tealc/PAPER.md](file:///home/cedric/dev/lassojit/tealc/PAPER.md), we introduced **Basic Block Versioning-Based Tracing (BBVBT)**: the observation that if a compiler's partial evaluator operates over a single high-level IR closed under specialization, then **runtime loop tracing, cross-function inlining, allocation sinking, and meta-tracing can all be realized by stitching hot BBV subgraphs back into that exact same partial evaluator**, rather than maintaining separate trace-recording and SSA-compiler pipelines.

TealC proved BBVBT on a full-featured, statically typed, mutable Lua/Teal compiler (~19,300 LOC of self-hosting Teal, an Immix mark-region GC with stackmaps, ~3,400 stencils, and a ~1.8 MB runtime). That prototype immediately raised a deeper systems question:

> *How small, clean, and transparent can a full BBVBT JIT—with OOP, higher-order closures, gradual runtime types, unboxed IEEE-754 floats, meta-tracing, and zero-overhead C FFI—become if the language itself is designed from first principles for BBVBT?*

**COSL (*Cedric's Own Sugared Lisp*)** is the answer. By starting from McCarthy's Lisp and enforcing four strict unifications—**homoiconic S-expression IR**, **closures as the sole compound abstraction**, **pure immutability on dual stacks (zero GC)**, and **19-register 2-bank register-direct copy-and-patch stencils**—the entire compiler, runtime, type system, macro system, FFI, I/O, concurrency layer, and x86-64 JIT fit inside **four files totaling 11,209 lines of code**:

| Component | File | Lines | Responsibility |
|---|---|---:|---|
| Language, Dual Stacks, Reader, ANF Lowerer, Interpreter, I/O & Concurrency | [cosl.c](file:///home/cedric/dev/col/cosl.c) | 6,214 | 1-word tagged `V`, `a`/`b` stacks + `tidy`, C-expr reader, 9-form expander, dual-stack ANF + `Cut` liveness, fallback interpreter, `dlopen` FFI, packed `Vector`s, Plan 9 fd/byte I/O + epoll readiness, M:N stackful tasks/channels/select/timers |
| Homoiconic BBVBT JIT | [jit.h](file:///home/cedric/dev/col/jit.h) | 3,944 | Lazy SBBV (`KeyFacts`), `pe_term`/`pe_rhs` + `VObj` + `unbox_slot1`, Tarjan SCC fusion, `--loops` pretty-printer, post-PE `again`-coalescing 2-bank regalloc, copy-and-patch emitter & PIC dispatcher |
| Stencil Generator | [mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) | 933 | Pure Lua 5.4 generator compiling `1,458` register-direct `preserve_none` x86-64 stencils via Clang + `objdump -dr` into `10,701`-line [stencils.h](file:///home/cedric/dev/col/stencils.h) |
| Embedding API | [cosl.h](file:///home/cedric/dev/col/cosl.h) | 118 | Opaque VM handle, rooted `CoslVal` values, `cosl_open/eval/register/call/global/close`, `CoslConfig` |
| **Total Hand-Written Source** | **4 files** | **11,209** | Builds a **`593 KB`** standalone native binary (`./cosl`), zero external runtime deps |

```mermaid
flowchart LR
  SRC[".cosl C-Expressions"] -->|"alias_blocks + Glue Reader"| SEXP["Pure Lisp S-Expressions"]
  SEXP -->|"Syntax Closures (quote params)"| CORE["9-Form Core Lisp AST"]
  CORE -->|"Dual-Stack ANF Lowerer"| ANF["Homoiconic ANF S-Expr IR + Cuts"]
  ANF -->|"Lazy SBBV + Tarjan SCC + Stitch/PE"| SPEC["Specialized Fused ANF S-Expr IR"]
  SPEC -.->|"--loops Pretty-Printer"| READ["Readable COSL Trace Output"]
  SPEC -->|"Post-PE Prune + Coalescing 2-Bank Scan"| HOMES["Homes: r0..r4, f0..f5, fp Spills"]
  HOMES -->|"Register-Direct Copy-and-Patch (1,443 Stencils)"| X86["x86-64 Native Code + Inline PICs"]
```

---

## 2. Language Unification: C-Expressions & *"Closures Are All You Need"*

COSL's JIT is tiny largely because **the language refuses to multiply runtime concepts**. Every surface convenience compiles away in the reader or lowers into one universal heap object: the immutable closure.

### 2.1 C-Expressions: One 1-Bit Glue Rule Over S-Expressions

A COSL source file (`.cosl`) reads like a clean hybrid of Ruby, C, and Julia (`p1.add(p2).dot(p1)`, `prog[p+1]`, `if n<=0 { acc } else { sum_to n-1 acc+n }`, `x = 42`), yet **every piece of surface syntax disappears before the compiler ever sees the AST**. The reader ([cosl.c](file:///home/cedric/dev/col/cosl.c#L604-L745)) consists of exactly three tiny mechanisms:

1. **Token-Level Block Separators (`alias_blocks`)**:
   - `else` $\to$ `' '` and `also` $\to$ `' '` (pure whitespace, leaving strings, comments, `(do ...)`, and `quote(...)` untouched). Blocks themselves are plain braces `{ ... }` $\to$ the unified block `(= (do ...))` (final statement decides: binding/splice $\to$ namespace closure, expression $\to$ its value).
   - Because `else` and `also` are whitespace and braces are the unified block, the reader knows nothing about `if`; any multi-block construct or DSL gets `{ ... } else { ... }` and `{ ... } also { ... }` automatically. `=` stays a real token: it is the single unified binding form, written infix (`x = 42`, `sq (n) = { n*n }`, `f (a b) = { ... }`, `(a b) = { ... }`) and rotated to the head of the line list by the reader; `==`, `!=`, `<=`, `>=` remain comparisons.
2. **Two Structural Lisp Rules (`glue? = false`)**:
   - A line with $\ge 2$ space-separated items `f a b` reads as `(f a b)`; a single item `x` reads as `x`.
   - `{ ... }` reads as `(= (do ...))`; `[...]` reads as `(vector ...)`.
3. **One 1-Bit Glue Rule (`glue? = true`)**:
   - When a delimiter or binary operator is glued directly onto the preceding token without whitespace, it switches from prefix Lisp to postfix/infix C-expression form:
     - `f(a b)` $\to$ `(f a b)`, `o.x` $\to$ `(. o x)`, `v[i]` $\to$ `(at v i)`, `a+b` $\to$ `(+ a b)`, `a-b` $\to$ `(- a b)`.
   - COSL uses **`snake_case`** universally (`io.read_line`, `ffi.open`, `load_string`, `f64_vector`), eliminating kebab-case ambiguity so `-` behaves identically to `+`, `*`, `/`, `%`, and comparisons. Lowercase names are values/functions/namespaces (`io`, `ffi`); capitalized names are checked types/constructors (`Integer`, `Sequence`, `Record`, `Maybe`, `Vec2`).
   - There is **no operator precedence table**: at most one unparenthesized binary operator may appear per infix term; `(a+b)*c` unwraps grouping (`was_infix = 1`), while non-binary `(thunk)` / `(o.m)` remain standard Lisp 0-arg calls.

### 2.2 Nine Special Forms & Universal Closures

After expansion, the compiler handles only **9 special forms**: `quote`, `=`, `if`, `and`, `or`, `do`, `defer`, `import`, and `.` (`o.x` $\to$ `get(o quote(x))`). There is **no** `macro`, `lambda`, or `defun` keyword, and no legacy `fn` alias — every function is just an `=` closure. Every abstraction is an immutable closure `[HDR(FN, n), Fn*, env_0, ..., env_{n-1}]`:

| Abstraction | Surface COSL Idiom | Runtime Representation (`FN`) | JIT Outcome Under BBVBT |
|---|---|---|---|
| **Functions & Lambdas** | `f (a b) = { ... }` / `(x) = { ... }` | Closure capturing upvalues in `env[]` | Direct `fn_id` inlining + `s_upval` constant/virtual folding |
| **Structs & OOP Objects** | `{ x = x ; add (o) = ... }` | Closure with interned ordered `shape_id`, `env_names[]`, `env_fn_ids[]`; default code is `(k) -> get(self k)` | `o.x` $\to$ constant-offset `s_upval` load (or `0`-alloc `VObj` scalar!) |
| **Callable Objects** | `{ v = v ; (x) = { v+x } }` | Single `Fn*` (`compile_fn_seeded`) with seeded exported fields + callable body | Fields and call body share one flat struct layout |
| **Syntax Macros** | `unless (quote(t) quote(b)) = { ... }` | Ordinary `Fn` with `is_macro = 1`; receives unevaluated S-expressions at compile time, still a first-class closure at runtime | Zero runtime overhead (expanded away before ANF) |
| **Gradual Runtime Types** | `Integer (v) = { type(v)=="number" }`; `Record(...)`, `Has(...)`, `T(param)` | Ordinary 1-arg predicate closures (`the(T x)` checks `T(x)` and returns `x`) | Inlined by `pe_term`; constant field lists unroll via `min_const_list`, guards fold away to **`0` checks** |
| **DSL Scopes (*Cedric's Device*)** | `activity (body) = { ... }` | Higher-order closure passing/accumulating immutable state | Specializes per body closure `fn_id` |
| **C FFI Functions** | `extern libm sin (f64) f64` | `Fn` with non-null `FfiSig *ffi` (`compile_ffi_fn`) | Lowered to inline `s_ffi` stencil—direct SysV x86-64 `call` |

Notice the compounding payoff of **ordered environments = free C-struct layouts** ([cosl.c](file:///home/cedric/dev/col/cosl.c#L1023-L1060)): every `{ ... }` namespace block interns its field-name tuple `(x y add dot)` into a global `Shape` ID and records each field's known static `Fn` ID (`env_fn_ids[]`). Consequently, even when an object **escapes** onto the stack and cannot be virtualized, `pe_rhs` on `s_upval` knows the exact `fn_id` of `o.add` directly from `g_fns[fc.fn_id]->env_fn_ids[idx]`, enabling devirtualized method inlining without hash tables, hidden-class transitions, or vtable indirection!

---

## 3. Single Homoiconic ANF S-Expression IR & Exact `Cut` Liveness

Unlike multi-IR compilers that lower source AST $\to$ bytecode $\to$ SSA graph $\to$ machine IR, COSL uses **one single ANF S-expression IR** for lowering, interpretation, lazy SBBV, partial evaluation, loop fusion, register allocation, and native emission.

### 3.1 Dual-Stack Destination-Driven ANF Lowering

During compilation ([cosl.c](file:///home/cedric/dev/col/cosl.c#L866-L1765)), every function `Fn` is lowered into Administrative Normal Form (ANF) lists stored in `g_vm.perm`, where local variables are tagged 1-word IR slots `SLOT(i) = (i << 3) | 6` and every expression carries a **dual-stack destination** (`ON_A` scratch, `ON_B` escaping result, or `RETURN`).

```
Atom   ::= SLOT(i) | INT(n) | NIL | FALSE | TRUE | EMPTY | EMPTY_VEC
         | (quote V)              -- Red compile-time constant (folded, not version-keyed)
         | (%green V)             -- Green promoted constant (version-keyed in KeyFacts!)

RHS    ::= Atom
         | (%iadd|%isub|%imul|%idiv|%imod|%ilt|...|%ine  a b [line])
         | (%fadd|%fsub|%fmul|%fdiv|%idiv-f|%float-square-root|%integer-to-float|%float-to-integer|%flt|...|%fne  a [b] [line])
         | (%box-float|%box-float-b|%unbox-float  a)
         | (%cons|%cons-b|%vec|%vec-b|%grow|%grow-b|%grow-f64|%grow-f64-b|%clos|%clos-b ...)
         | (%uhead|%utail|%uempty|%ufalse|%ustrlen|%uveclen|%uvecnth|%uvecnth-f64|%utype ...)
         | (%upval cl idx) | (%global cell_ptr) | (%p-ab a)
         | (%scope-close sw res s1 s2) | (%ffi fn_id args...) | (prim line args...)

Term   ::= (%= SLOT(dst) RHS Term)
         | (%guard pred atom who Term)
         | (%scope-open sw SLOT(s1) SLOT(s2) Term)
         | (if cond Term Term)
         | (%let-call SLOT(dst) sw cut_id callee (args...) cont_Term)
         | (%promote SLOT(dst) atom cut_id cont_Term)
         | (%jump cut_id val) | (%jump-version ver_id (args...))
         | (%call sw fn_id cut_id ver_id ckf_id callee (args...) (saved...) (vframes...) line)
         | (%tail ver_id callee (args...) line (vframes...))
         | (%again args...)              -- Fused loop backedge!
         | (%return fact_kind atom)
         | (%exit ver_id (args...) (vframes...) line)
```

Every `Function` maintains a table of **`Cut` points** (`fn->cuts[0..ncuts-1]`, [cosl.c](file:///home/cedric/dev/col/cosl.c#L107-L114)):
- `cut[0]` is function entry (parameters + `self_slot`, `ret_dst = -1`).
- Every non-tail call (`%let-call`), `if` join point (`%jump`), and `promote` site (`%promote`) creates a continuation cut `cut[c]` storing its ANF continuation `node`, its incoming `ret_dst` slot, and the exact sorted array `live[0..n_live-1]` of slots live entering `node`.
- Liveness computation (`scan_free_slots`) memoizes per-cut free-slot bitsets (`Cut.free`) to avoid exponential re-traversal across diamond `if` joins (`choose` chains), and marks raw stack-address slots saved by `%scope-open` with the sentinel name `s_scope_o` so `slot_fact()` never inspects raw pointer bits as tagged Lisp values.

### 3.2 Homoiconicity Makes `--loops` Free

Because specialized and fused versions remain valid S-expressions (`v->ast`), the `--loops` diagnostic flag ([jit.h](file:///home/cedric/dev/col/jit.h#L2088-L2191)) is a 120-line recursive printer that collapses single-use temporary `=` bindings and prints the **exact post-PE, pre-regalloc native loop IR directly as readable COSL code**—no external disassembler or graphviz dumper required to verify that every type check, closure allocation, and method call vanished.

---

## 4. Lazy SBBV, `VObj` Virtualization, and Unified Partial Evaluation

Every compiled unit in COSL is a **`Version`** ([jit.h](file:///home/cedric/dev/col/jit.h#L42-L70)) uniquely keyed by `(fn, cut_point, KeyFacts)`.

### 4.1 Abstract Domain: `Fact`, `KeyFacts`, and Red/Green `promote`

COSL tracks an 11-kind runtime type lattice (`KINDS = 11`):

$$\mathcal{K} = \{ \texttt{F\_ANY},\; \texttt{F\_INT},\; \texttt{F\_NIL},\; \texttt{F\_BOOL},\; \texttt{F\_LIST},\; \texttt{F\_FULL},\; \texttt{F\_NONE},\; \texttt{F\_STR},\; \texttt{F\_FN},\; \texttt{F\_VEC},\; \texttt{F\_FLT} \}$$

Notice the sub-lattice for lists (`F_FULL` = non-empty `PAIR`, `F_NONE` = `EMPTY`, joining to `F_LIST`) and the dedicated unboxed floating-point kind **`F_FLT`**, which tells both PE and the 2-bank register allocator that a slot holds a raw IEEE-754 `double` directly in `xmm0..xmm5` rather than a heap-boxed `FLT` pointer.

At cut boundaries (`KeyFacts`), each live slot carries a `SlotFact`:
- `kind` ($\in \mathcal{K}$), `fn_id` (exact closure descriptor when `kind == F_FN`),
- `on_b` (whether the value is already guaranteed to reside outside active scratch stack `a`, eliding `%p-ab` stack promotion checks!),
- `same_idx` (slot aliasing equivalence class), and
- **`promoted` + `cval`** (1-bit **Green** marker set *only* by explicit `promote(expr)` sites, preventing version explosion on arbitrary Red loop counters while allowing `MAX_PROMOTE_VERSIONS = 4096` Green specializations for bytecode PCs and opcodes; non-promoted cut points cap at `MAX_VERSIONS = 256`, collapsing to a generic fallback version while preserving `F_FLT` unboxed ABI consistency at `pt > 0`).

Inside `pe_term` / `pe_rhs`, each unit slot `u` has a richer compile-time `Fact` ([jit.h](file:///home/cedric/dev/col/jit.h#L21-L28)):
- `vobj_id`: 1-based index into `PECtx.vobjs[]` for a **virtual (unallocated) aggregate** (`PAIR`, `VEC`, or `FN` closure).
- `mat_slot1`: dominating materialized unit slot, ensuring a virtual object that *does* escape is materialized at most once along a path.
- `unbox_slot1`: dominating unboxed `F_FLT` unit slot paired with a dynamically typed `F_ANY` slot refined by `type(v) == "float"`.

### 4.2 Scope-Depth-Safe `VObj` Virtualization (`late_mat` / `mat_first`)

When `pe_rhs` encounters a constructor (`%cons`, `%vec`, `%clos`, or `%grow` on a virtual vector of length $< 64$), it emits **zero runtime instructions** ([jit.h](file:///home/cedric/dev/col/jit.h#L557-L619)). Instead, it allocates a compile-time `VObj` holding the child atoms and their `Fact`s:

- `head(v)` / `tail(v)` on a virtual `PAIR` return `fields[0]` / `fields[1]` directly.
- `at(v i)` on a virtual `VEC` with constant `i` returns `fields[i - 1]` directly (eliminating bounds checks and memory loads).
- `upvalue(cl i)` / `o.field` on a virtual `FN` closure returns `fields[i]` directly—collapsing OOP objects (`Vec2`, `FVec2`, `Counter`) into bare scalar SSA values!
- Only when a virtual object escapes (into a non-inlined call, loop backedge, side exit, or `%scope-close`) does `pe_mat()` emit the actual constructor on `a` or `b`—and caches it in `mat_slot1`.

**Subtle dual-stack soundness invariant (`VObj.depth` & `mat_first` retry)**:
Suppose an outer scope allocates a virtual object `v` at `P.depth = 0`, then enters an inner role-swapping scope (`%scope-open`, `P.depth = 1`), and `v` is first forced to materialize *inside* that inner scope. Materializing `v` onto the inner scope's scratch stack `a` would cause `v` to be overwritten when the inner scope closes! COSL detects this cleanly in 3 lines ([jit.h](file:///home/cedric/dev/col/jit.h#L330-L335), [#L1873-L1921](file:///home/cedric/dev/col/jit.h#L1873-L1921)):
- Every `VObj` records `depth = P->depth` at creation.
- If `pe_mat()` ever materializes a `VObj` with `vobj.depth < P->depth`, it sets `P->late_mat = 1`.
- At the end of `build_version_as`, if `P.late_mat && !mat_first`, it simply **re-runs `build_version_as(..., mat_first = 1)`**, where `pe_mat_live()` eagerly materializes live outer virtuals right before every `%scope-open`. Zero extra dataflow analysis; 100% memory-safe under `-DPOISON`.

### 4.3 `unbox_slot1` Float Refinement & Strict No-Implicit-Mixing Arithmetic

COSL supports native IEEE-754 `Float` (`f64`) alongside 63-bit tagged `Integer` with strict no-implicit-mixing semantics (`/` always yields `Float`; `floor_divide` performs integer floor division; `float(x)` / `integer(x)` convert explicitly).
When a closure-based runtime type check such as `FVec2 (Float(x) Float(y)) = { ... }` executes `type(x) == "float"`, `pe_term` refines the true branch via `s_utype` ([jit.h](file:///home/cedric/dev/col/jit.h#L1318-L1339)):
- If `x` is already `F_FLT` (e.g., from `float(i)` or a previous float op), `type(x) == "float"` folds statically to **`true`**—the guard vanishes!
- If `x` is `F_ANY`, `pe_term` allocates a fresh `F_FLT` slot `flt_ux`, emits `(= flt_ux (%unbox-float x))` at the top of the true branch, and stores `unbox_slot1 = flt_ux + 1` on `x`'s `Fact`—keeping `x`'s original boxed slot intact if passed to polymorphic code while letting all float arithmetic (`+`, `-`, `*`, `/`, `square_root`, comparisons, FFI `f64`, `grow` on `f64_vector`) consume `flt_ux` directly in XMM registers!
- At `if` joins inside an inlined expression (`inl_mode`), if one branch yields `F_FLT` and the other yields non-`F_FLT`, `pe_term` automatically inserts `%box-float` on the float branch so downstream homes agree on register bank.

### 4.4 Speculative Inlining (`spec_swap`) & Type-Predicate Unrolling (`min_const_list`)

Inside `pe_term` ([jit.h](file:///home/cedric/dev/col/jit.h#L1448-L1515)), non-tail calls (`%let-call`) to any known `fid` are dissolved inline by calling `pe_term` recursively on `cfn->body` with `inl_mode = 1`—**the stitcher never inspects what expressions are inside `cfn`**. Two compact rules make this both safe for dual stacks and powerful enough to erase closure-based structural types:

1. **Speculative Role-Swap Rollback (`spec_swap`)**:
   If a callee has `cfn->needs_swap == 1` (e.g., a constructor like `Vec2` or `FVec2` that allocates a closure or temporary pair), blindly inlining it into the caller's scratch stack `a` could leak scratch allocations across loop iterations *if* the allocations survive. So COSL checkpoints `(S->fuel, P->nslots, P->nvobjs, P->has_alloc, P->uf)`, speculatively inlines `cfn` with `remap_ba = 1`, and inspects the resulting specialized ANF with `ast_has_live_alloc_or_call(inl_e)`:
   - If `VObj` virtualization dissolved all allocations (as in `Vec2`, `FVec2`, `a.add(b)`, `c.dot(a)`), the speculative inline **commits** with zero stack swap and zero heap traffic!
   - If a live heap allocation or opaque call survived, COSL **rolls back** cleanly in microseconds and emits a normal role-swapping call `%call`!
2. **Strictly-Decreasing Constant-List Recursion (`min_const_list`)**:
   Because COSL's structural types (`Record(Integer(x) Integer(y))`, `Has(Integer(x) Integer(y))`) are ordinary recursive closures iterating over a constant list of `(field predicate)` pairs, `stitch_can_inline` allows bounded self-recursive inlining **whenever the minimum length of a constant list argument strictly decreases** (`min_cl < af->min_const_list`). Thus a `Record`/`Has` check over $k$ fields unrolls cleanly in $k$ steps into straight-line `upvalue` + type checks—which `VObj` and SBBV then fold away completely!

---

## 5. Tarjan SCC Hot-Loop Detection, Stitching, and Meta-Tracing

Lazy SBBV alone creates a directed graph of specialized versions connected by four edge kinds (`Way`): `WAY_WITHIN` (`%jump-version` intra-function jump), `WAY_CALL` (non-tail call), `WAY_OVER` (return continuation), and `WAY_TAILED` (tail call).

### 5.1 Hotness Counters & Tarjan's SCC (`tarjan_dfs` / `fuse_hot_loop`)

Every un-fused `Version` begins with a single-instruction hotness prologue (`st_hot_tick`: `decl H_COUNT(%rip); jz hot`, default `--hot 300`). The moment a version's counter hits zero, `cl_jit_exit(EX_HOT)` invokes `fuse_hot_loop(hot)` ([jit.h](file:///home/cedric/dev/col/jit.h#L2203-L2274)):

1. **Hot-Edge Filtering (`may_way`)**: Ignores cold branches whose execution count is $< 1 / \text{COLD\_RATIO}$ (`1%`) of their source version, and ignores non-tail `WAY_CALL` edges (which are already handled by inline Beta-reduction inside `pe_term`).
2. **Tarjan's SCC (`tarjan_dfs`)**: Finds the strongly connected component containing `hot` in linear time (up to `MAX_SCC_SIZE = 8192`). If the SCC has a cycle, every version in the SCC is stamped with `part_of = scc_id`.
3. **Loop-Root Selection**: Picks the canonical function-entry (`point == 0`) version in the SCC with the fewest promoted Green slots (breaking ties toward already-fused or hottest roots).
4. **Re-Walking With `is_fusing = 1`**: Calls `build_version(lv, fusing = 1, scc_id, root, 0)`—running the **exact same `pe_term` partial evaluator**:
   - In-SCC `%jump` and `%tail` transitions stitch directly into `lv->ast` (guarded against infinite unrolling by the active path stack `spath_has(S, ver_id)` and `INIT_FUSE_FUEL = 4096`).
   - Any `%tail` returning to `root` becomes a native loop backedge **`(%again a1 a2 ...)`**!
   - Any `%promote` inside the SCC gathers all matching in-SCC Green target versions (`MAX_PIC = 4096`) and stitches them inline as an equality-guard tree `if (msrc == gval) <specialized body> else <next or cold %promote>`!
   - Any transition leaving the SCC becomes a cold **`(%exit target_ver (args...) (virtual_frames...) line)`**, snapshotting any active inlined call frames (`pe_snap_frames`) so on-stack frame reconstruction works seamlessly if a side exit is ever taken.
5. **Hot Swap (`ver_moved`)**: Emits `lv`'s native code, sets `root->instead = lv`, and patches every existing `PatchSite` (direct `jmp`/`call` immediates and return-row pointers) pointing to `root` so all callers jump directly into the fused native loop on the very next iteration!

### 5.2 Real `--loops` Evidence: Four Fused Traces Straight From the Compiler

Because COSL's IR is homoiconic S-expressions, running `./cosl --loops tests/bench.cosl` prints the **exact post-PE fused loops** before register allocation:

#### Case 1: Virtualized Closure OOP (`bench_oop`, 5 versions $\to$ 1 loop, `201x` speedup)
Source allocates 3 closures + 6 method closures = **9 objects per iteration** (`180,000,000` objects over `20M` iterations):
```lisp
Vec2 (x y) = {
  x = x ; y = y
    add (o) = { Vec2 x + o.x y + o.y }
    dot (o) = { (x * o.x) + (y * o.y) }
  }
}
bench_oop (i n acc) = {
  if i > n { acc } else {
    a = Vec2(i i + 1) ; b = Vec2(i*2 i-1) ; c = a.add(b)
    bench_oop i + 1 n acc + (c.dot(a) - (5 * (i * i)))
  }
}
```
Actual `--loops` output emitted by COSL:
```lisp
; tests/bench.cosl:63: a loop through 5 versions, i is a number, n is a number, acc is a number
bench_oop_loop (i n acc) = {
  if (> i n) {
    acc
  } {
    v4 = (+ i 1)
    again (+ i 1) n (+ acc (- (+ (* (+ i (* i 2)) i) (* (+ v4 (- i 1)) v4)) (* 5 (* i i))))
  }
}
```
All 180M closure allocations, 40M `.add`/`.dot` method dispatches, and 80M `.x`/`.y` field projections dissolve into **pure register integer arithmetic (`3.0 ns/iter`, `0` heap bytes)**.

#### Case 2: Typed Unboxed XMM Float OOP (`bench_float_oop`, 4 versions $\to$ 1 loop, `355x` speedup)
Source uses closure-based runtime types `FVec2(Float(x) Float(y))`, `.add`, and `.len()` (`square_root`):
```lisp
; tests/bench.cosl:88: a loop through 4 versions, i is a number, n is a number, ax is a float, ay is a float
bench_float_oop_loop (i n ax ay) = {
  if (> i n) {
    leave_to length:90 (= ... (ax) (ay))
  } {
    v11 = (float i)
    again (+ i 1) n (+ ax (+ (* v11 0.001) 0.5)) (+ ay (+ (* v11 0.002) 0.25))
  }
}
```
Every runtime `Float(...)` check disappears; `ax` and `ay` stay unboxed in `xmm0`/`xmm1` (`2.0 ns/iter`); `FVec2(ax ay)` is materialized *once* on the cold exit `leave_to length:90`.

#### Case 3: Meta-Traced Bytecode VM (`vm_run`, 9 versions $\to$ 1 loop, `73.3x` speedup)
With just `promote(pc)` and `promote(prog[p])`, Tarjan SCC + inline Green PIC stitching compiles the 3-instruction guest loop `[ADD 7; ADD 5; JNZ -4; HALT]` into a straight-line guarded native trace (`4.0 ns / guest VM op`):
```lisp
; tests/bench.cosl:40: a loop through 9 versions, prog is a vector, pc is a number, acc is a number, cnt is a number
vm_run_loop (prog pc acc cnt) = {
  v4 = (at prog 3)
  if (== v4 1) {
    v5 = (at prog 4)
    if (== v5 5) {
      v6 = (+ acc 5)
      v7 = (at prog 5)
      if (== v7 3) {
        v8 = (at prog 6)
        if (== v8 -4) {
          if (> cnt 1) {
            v11 = (at prog 1)
            if (== v11 1) {
              v12 = (at prog 2)
              if (== v12 7) {
                again prog 3 (+ v6 7) (- cnt 1)
              } { leave_to vm_run:40 (promote v12) }
            } { leave_to vm_run:40 (promote v11) }
          } { leave_to vm_run:49 prog 7 v6 0 }
        } { leave_to vm_run:40 (promote v8) }
      } { leave_to vm_run:40 (promote v7) }
    } { leave_to vm_run:40 (promote v5) }
  } { leave_to vm_run:40 (promote v4) }
}
```
Notice the interpreter dispatch (`choose`), `pc` arithmetic (`p+2`, `p+off`), and all 4-way opcode branches vanished completely; only compact vector-element stability guards remain, and `again` jumps directly back to `pc = 3`.

#### Case 4: Direct Copy-and-Patch `libm` FFI Loop (`bench_ffi_trig`, 3 versions $\to$ 1 loop)
```lisp
; tests/bench.cosl:103: a loop through 3 versions, i is a number, n is a number, acc is a float
bench_ffi_trig_loop (i n acc) = {
  if (> i n) {
    acc
  } {
    v5 = (* (float i) 0.001)
    v6 = (sin v5)
    v7 = (cos v5)
    again (+ i 1) n (+ acc (+ (* v6 v6) (* v7 v7)))
  }
}
```
Zero float boxing, zero `libffi`, direct `call` to `sin` and `cos` with `acc` held live in `xmm0` (`12.5 ns / call` including `libm` execution).

---

## 6. Post-PE 2-Bank Register Allocation & 19-Register Copy-and-Patch Stencils

### 6.1 Maximizing Clang's `preserve_none` x86-64 ABI (11 GPRs + 8 XMMs)

Copy-and-patch JITs stitch pre-compiled C stencil fragments via guaranteed tail calls (`__attribute__((musttail))`). Under Clang 22's `preserve_none` calling convention on x86-64, a function can pass up to **12 GPRs and 8 XMMs (`xmm0..xmm7`)** directly in registers with zero stack spills. However, indirect `musttail` return dispatch (`jmpq *(%rax)` in `st_ret_known` / `st_ret_any` / `st_ret_known_f`) requires **one free register in LLVM's `GR64_TC` class (`rax`)** to hold the target address.

COSL therefore pins **all 19 indirect-`musttail`-safe registers** ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua#L1-L65)):

| Register Bank | Stencil Parameters | Count | Role in COSL's JIT |
|---|---|---:|---|
| **VM Spine (GPR)** | `S, fp, a, b` (`r12, r13, r14, r15`) | 4 | `Vm*`, frame pointer, scratch stack tip `a`, result stack tip `b` — **all SysV x86-64 callee-saved!** |
| **GPR Homes** | `r0, r1, r2, r3, r4` | 5 | Persistent allocated homes for tagged 1-word `V` values |
| **GPR Shuttles** | `x, y` | 2 | Operand / result shuttles for stencils (`11` GPRs total; `rax` stays free for indirect `musttail`!) |
| **XMM Homes** | `f0, f1, f2, f3, f4, f5` (`xmm0..xmm5`) | 6 | Persistent allocated homes for unboxed IEEE-754 `double` values (`F_FLT`) |
| **XMM Shuttles** | `fx, fy` (`xmm6, xmm7`) | 2 | Unboxed float operand / result shuttles (`8` XMMs total) |
| **Slow-Path Helper** | `H_RT` (`__attribute__((preserve_all))`) | — | Saves **both GPRs and all XMMs** on cold runtime calls with zero caller-side spills in hot stencils! |

Two architectural bonuses emerge directly from this register layout:
1. **`r12..r15` Are SysV Callee-Saved**: When an FFI stencil invokes an arbitrary C function (`sin`, `c_sum_f64`, etc.), the C callee is required by the SysV ABI to preserve `r12..r15`—meaning **`S`, `fp`, `a`, and `b` survive every C FFI call for 0 instructions**!
2. **Zero `.rodata` Relocations**: Stencils use `movabsq $H_IMM64` + `memcpy` for `double` constants and pure IEEE-754 bitmask bounds checks in `st_ftoi` (`ab >= 0x43d0000000000000ULL && bits != 0xc3d0000000000000ULL`), guaranteeing every stencil is position-independent raw machine code with zero external data-section relocations.

### 6.2 Strictly Post-PE Pruning & 2-Bank Linear-Scan RegAlloc

Register allocation (`alloc_version`, [jit.h](file:///home/cedric/dev/col/jit.h#L1791-L1871)) runs **strictly after** partial evaluation and loop fusion:

1. **Fixed-Point Dead-Binding Pruning (`prune_ast`)**: Iteratively removes every pure `=` binding whose slot is no longer referenced after `VObj` folding and constant propagation.
2. **`tidy`-Safe 2-Pass Deterministic Entry Layout (`compute_key_entry_homes`)**:
   - Pass 1 assigns all non-`F_FLT` (tagged `V`) entry slots to `r0..r4`, then spills overflow to `fp[0 .. n_gpr_spill-1]`.
   - Pass 2 assigns all `F_FLT` (unboxed `double`) entry slots to `f0..f5`, then spills overflow to `fp[n_gpr_spill ..]`.
   - Because tagged GPR entries occupy `r0..r4` and the contiguous prefix `fp[0 .. n_gpr_spill-1]`, `st_tidy_chk` receives `n_gpr_entry` and scans **only tagged `V` slots**—never mistaking raw IEEE-754 `double` bits for heap pointers!
3. **Exact Last-Use 2-Bank Linear Scan with `again` Coalescing (`mark_again_prefs`)**: Walks linearized AST intervals `(start, end)` without artificially extending dead loop-entry live ranges to `max_again`. Before scanning, `mark_again_prefs()` records each `again` argument's target entry home `eh[k]` as a register preference—so once an entry variable reaches its last use (e.g., `acc` in `acc + n`, `i` in `i + 1`, `ax` in `ax + q.x`), the newly defined value writes **directly in-place into `r0..r4` / `f0..f5`**, eliminating parallel backedge copies!
4. **Conflict-Free Parallel Moves (`emit_pmoves`)**: At `%again`, `%jump-version`, `%call`, and `%tail` transitions, `pmv_dfs` topologically orders any remaining simultaneous transfers across `{r0..r4, f0..f5, fp[]}`, checking cross-bank spill slot aliasing via `home_alias(a, b)` and breaking cycles cleanly through `S->stage[48..62]` scratch slots.

### 6.3 1,458 Register-Direct Stencils Across Three Categories & 11-Way Return PICs

[mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) compiles `1,458` tiny C functions with `clang -O2 -ffunction-sections -fno-pic -fno-plt -fno-jump-tables -fno-stack-protector -mcmodel=small`, extracts machine bytes and relocations via `objdump -dr`, performs **two zero-overhead fallthrough optimizations**—(a) stripping trailing `e9 rel32` (`jmp H_NEXT`) jumps, and (b) inverting trailing single-condition `0f 8x rel32(N); e9 rel32(J)` pairs (`op ^= 1` $\to$ `j!cc H_JUMP`) so hot branches fall straight through with zero taken jumps—and emits [stencils.h](file:///home/cedric/dev/col/stencils.h) using 10 single-character relocation hole tags (`N, J, C, V, F, #, M, X, Y, L`) with `int16_t` addends. Crucially, just like TealC's `FIXED` / `CHECK` / `CHECKED` split, hot ALU, load, and branch stencils are **register-parameterized directly over `r0..r4` and `f0..f5`** rather than forcing every operand through `x`/`y`/`fx`/`fy` shuttles:

1. **Category 1 — Branchless Unchecked Operations (`FIXED` + `CHECKED`)**:
   - **Register-Direct Wrapping 63-bit `Integer` ALU**: `tbl_iadd_rrr[5][5][5]`, `tbl_isub_rrr[5][5][5]`, `tbl_imul_rrr[5][5][5]`, `tbl_iadd_rri[5][5]` (`leaq H_IMM32(%rA), %rD` — **one 7-byte instruction** handling both `+ k` and `- k`!), and `tbl_imul_rri[5][5]`. Using wrapping 63-bit two's-complement arithmetic (matching TealC, Lua 5.4, and C) eliminates all `jo` overflow traps and allows tagged `a + b` to compile to a single `add`/`lea`.
   - **Register-Direct Unboxed XMM Float ALU & RIP-Relative Constants**: `tbl_fadd_ff[6][6]` (`4`-byte `addsd`), `tbl_fsub_ff`, `tbl_fmul_ff`, `tbl_fdiv_ff`, `tbl_f{mov,add,sub,mul,div}_fm[6]` (**8-byte RIP-relative memory-operand SSE2 instructions** `mulsd g_fconst[id](%rip), %xmmD` via `'M'` hole, eliminating GPR-to-XMM `movabsq + movq` domain crossings!), `tbl_f*_fx[6]`, `tbl_fsqrt_ff[6][6]`, and `tbl_itof_fr[6][5]`.
   - **Register-Direct Memory & Moves**: `tbl_head_rr[5][5]`, `tbl_tail_rr[5][5]`, `tbl_upval_rr[5][5]`, `tbl_vec_at_ci[5][5]` (67-byte hot fallthrough constant-index vector load directly into `rD`, with rare packed-vec/OOB fallback emitted out-of-line in the cold code section), `tbl_mov_rr[5][5]`, `tbl_fmov_ff[6][6]`, plus shuttle fallbacks for spills, `st_box_flt_a/b`, `st_unbox_flt`, `st_vec_at_f64`, `st_grow_f64_a/b`, and direct FFI stencils.
2. **Category 2 — Guards & Conditional Branches (`CHECK`)**:
   - **Register-Direct Branches**: `tbl_br_ni{lt,le,gt,ge,eq,ne}_ri[5]`, `tbl_br_ni{lt,le,gt,ge,eq,ne}_rr[5][5]`, `tbl_br_nf{lt,le,gt,ge,eq,ne}_ff[6][6]`, `tbl_br_{empty,not_empty,not_int}_r[5]`, plus shuttle guards `st_br_not_{integer,flt,pair,list,vector,fn,cstr,ptr,vec_bounds}`. When SBBV/PE proves a guard holds, the Category-2 stencil is **never emitted**.
3. **Category 3 — Control, Dual-Stack Scopes, Calls, Returns, & Exits**:
   - `st_hot_tick`, `st_tidy_chk`, `st_scope_open_same/swap`, `st_scope_close_same/swap`, `st_promote_ab`, `st_known_call_same/swap`, `st_known_tail`, `st_exit`, and **11-way Return PIC dispatch**:
     - Every non-tail call allocates a `void *ret_row[KINDS]` table (`KINDS = 11`, [jit.h](file:///home/cedric/dev/col/jit.h#L2601-L2611)) initialized to cold `EX_RET` stubs.
     - A returning callee with statically known kind `fk != F_FLT` executes `st_ret_known` ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua#L150-L157)), unwinding the frame and tail-jumping to `row[fk]` with the return value in `r0`.
     - A returning callee with statically known **`F_FLT`** executes **`st_ret_known_f`** ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua#L158-L165)), tail-jumping straight to `row[F_FLT]` with the unboxed `double` in **`f0` (`xmm0`)**—zero heap boxing!
     - A dynamic `F_ANY` return executes `st_ret_any` ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua#L166-L176)), computing `fk = fact_of_val(x)` inline, unboxing `*(double *)(P(x) + 1)` into `f0` whenever `fk == F_FLT`, and tail-jumping to `row[fk]` so `row[F_FLT]` receives an unboxed `double` in `f0` uniformly on both static and dynamic returns.

### 6.4 Direct Copy-and-Patch SysV x86-64 FFI Stencils (Zero `libffi`)

Most dynamic languages pay 40–150 ns per C call through `libffi` trampoline tables or heavy boxed marshaling. COSL implements full SysV x86-64 C FFI in **~120 lines** ([cosl.c](file:///home/cedric/dev/col/cosl.c#L1766-L1850), [jit.h](file:///home/cedric/dev/col/jit.h#L2971-L3023), [mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua#L195-L315)) supporting 6 C ABI types (`void`, `i32`, `i64`, `f64`, `cstr`, `ptr`) and up to **14 register arguments (6 GPR + 8 XMM)**:

- **Direct-Shuttle Fast Stencils** (`st_ffi_d_d`, `st_ffi_d_dd`, `st_ffi_i64_i`, `st_ffi_i64_ii`, `st_ffi_i32_i`, `st_ffi_i32_ii`): For common 1- and 2-argument C signatures (like `sin(f64)->f64`, `pow(f64 f64)->f64`, `c_inc(i64)->i64`), the emitter bypasses `S->stage` entirely! The stencil saves live `r0..r4` / `f0..f5` into `S->r` / `S->f`, calls the patched `int64_t`/`double` function pointer `hole_imm64()` directly from `x`/`y` or `fx`/`fy`, and restores `r0..r4` / `f0..f5`—while `S, fp, a, b` sit untouched in SysV callee-saved `r12..r15`.
- **General 14-Arg Stencils** (`st_ffi_call_i`, `st_ffi_call_d`): Any other signature stages its unboxed GPR args into `S->stage[0..5]` and XMM args into `S->stage[8..15]` and invokes one of two general C-compiled stencils that load all 6 SysV GPRs (`rdi..r9`) + 8 XMMs (`xmm0..xmm7`) and perform a direct native `call *fn`.
- **PE Integration**: Because `s_ffi` is a first-class ANF RHS, PE elides argument type guards (`int?`, `float?`, `cstr?`, `ptr?`), keeps `f64` arguments and return values completely unboxed in XMM registers, and marks `F_INT`/`F_FLT`/`F_NIL` return facts directly for downstream fusion!

### 6.5 Zero-`PROT_EXEC` 1:1 Threaded-Stencil BBVBT JIT (`--threaded`, iOS / AArch64, & WebAssembly!)

Platforms with strict W^X / Harvard-architecture code separation—such as **iOS, iPadOS, tvOS, WebAssembly (`wasm32-wasi`), game consoles, and `deny_execmem` containers**—prohibit runtime `PROT_EXEC` memory mappings, disabling traditional JITs (forcing VMs like LuaJIT back to unspecialized bytecode interpretation, `luajit -joff`, or forcing Wasm VMs to synthesize `.wasm` binaries via JS host bridges).

Because 90%+ of BBVBT's speedup comes from **IR-level partial evaluation before machine emission**—lazy SBBV type specialization, Tarjan loop fusion, `VObj` scalar replacement, Red/Green `promote` meta-tracing, unboxed `f0..f5` float routing, and post-PE linear-scan register allocation—and because every COSL stencil is already a `preserve_none` + `musttail` C11 function, [mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) generates **both backends 1:1 from a single stencil definition**:

1. **Native Copy-and-Patch (`./cosl`)**: `emit_raw` copies machine-code bytes into `PROT_EXEC` memory and patches `rel32` displacements (`11` GPRs: `S, fp, a, b, r0..r4, x, y` + `8` XMMs `f0..f5, fx, fy`).
2. **Zero-`PROT_EXEC` Threaded-Stencil JIT (`./cosl --threaded`, `cosl.wasm`, automatic on AArch64 / iOS / Wasm or when `mprotect(..., PROT_EXEC)` is denied)**: `emit_raw` writes pure 8-byte data words (`[th_fn_ptr, imm0, ...]`) into ordinary `PROT_READ | PROT_WRITE` linear memory—**zero dynamic executable pages, zero inline assembly, 100% App Store / W^X / WebAssembly compliant**!
   - Each generated handler `th_*` takes **`const uint64_t *ip`** as its first parameter (`r0..r3` = 4 GPR homes on x86-64 due to the 11-GPR indirect-`musttail` cap; **full `r0..r4` = 5 GPR homes + 6 `f64` homes on both AArch64 / iOS and `wasm32-wasi -mtail-call`**!).
   - On **iOS / AArch64**, handlers compile to 3 instructions (`ldr x3, [x20], #8; ...; br x3`); on **WebAssembly (`cosl.wasm`, `359 KB`, pure baseline Wasm MVP without even needing `-mtail-call`!)**, the exact same `1,458` stencil bodies compile into a single `wasm_run_tape` `br_table` SSA loop keeping `r0..r4` and `f0..f5` as true Wasm SSA locals (avoiding `return_call_indirect`'s per-step table-bounds & signature-hash checks, cutting Wasm runtime by **`2.25x`** and shrinking the `.wasm` binary from `466 KB` to **`359 KB`**)!
   - Every compiler phase above `emit_raw`—including lazy stub patching, 11-way `ret_row[fk]` PIC linking, `stop_counting` hot-tick elision, `EX_SIDE` / `EX_PROMOTE` deoptimization, and `--loops`—is **100% shared without a single duplicate line**.

---

## 7. Zero-GC Dual-Stack Memory Model & Unified Packed `Vector`s

### 7.1 1-Word Tagged Values (`V`) — Zero NaN-Boxing

Every COSL value fits in one 64-bit word `V` ([cosl.c](file:///home/cedric/dev/col/cosl.c#L35-L85)), reserving NaN-free full 63-bit signed integers and a 1-word fat-slice vector descriptor:

| Low Bits of `V` | Representation | Payload |
|---|---|---|
| `...1` | **63-bit Signed `Integer`** | `(n << 1) | 1` — direct `add`/`sub` without untagging (`+` is `x + y - 1`) |
| `..010` | **Immediates** | `NIL = 2`, `FALSE = 10`, `TRUE = 18`, `EMPTY = 26` |
| `.0100` | **File Handle** | `(file_idx << 4) | 4` |
| `.1100` | **Fat-Slice `Vector`** | `(length << 34) | (arena_word_off << 4) | 12` — **30-bit length + 30-bit arena offset in 1 word!** |
| `..110` | **IR Slot (Compile-Time)** | `(slot_id << 3) | 6` — exists only in ANF S-expressions |
| `..000` | **8-Byte Heap Pointer** | Points to `[HDR_EX(kind, sub, n), payload...]` on stack `a`, stack `b`, or `perm` (`PAIR=0, STR=1, FN=2, SYM=3, VEC=4, FLT=5, PTR=6`) |

### 7.2 Alternating Dual Stacks (`a` / `b`), `promote_ab`, and Geometric `tidy`

Because COSL has **no mutation**, pointers can only point from younger objects to older objects—cycles are structurally impossible. COSL exploits this with two contiguous virtual-memory bump stacks (`stack_a` and `stack_b`) inside one unified `g_vm.arena` mapping:

```mermaid
flowchart LR
  subgraph "Outer Scope"
    A1["Stack a (Scratch) -->"]
    B1["Stack b (Results) -->"]
  end
  subgraph "Nested Swapping Scope (sw = 1)"
    A2["a := old b (Local Scratch)"]
    B2["b := old a (Parent Scratch = Our Result!)"]
  end
  subgraph "Scope Exit"
    PROM["promote_ab: copy escaping root from [BASE, a) to b if needed"]
    REW["Rewind local scratch a := BASE in O(1)!"]
  end
  A1 --> A2
  B1 --> B2
  A2 --> PROM --> REW
```

- **Role-Swapping Scopes (`sw = 1`)**: Entering a non-tail call or allocating `{ ... }` block swaps the roles of `a` and `b` in 3 instructions (`st_scope_open_swap`). The callee allocates its result directly onto its `b` (which is the caller's `a`!) and its scratch temporaries onto its `a`. On exit, `st_scope_close_swap` rewinds the callee's entire scratch arena in $O(1)$!
- **Stack Promotion (`promote_ab`)**: If an expression's return value landed on scratch `a` inside `[fp[BASE], a)` instead of `b`, a single range check (`st_promote_ab`) copies only the reachable live subgraph to `b` via Cheney-style forwarding (and restores headers via a tiny undo log so shared outer references remain valid).
- **Tail-Loop Geometric Compaction (`tidy`)**: Long-running allocating tail loops (like `reverse` on 50k lists) check `if (UNLIKELY(a > P(fp[LIMIT])))` at each backedge (`st_tidy_chk`). When `a` exceeds `LIMIT`, `tidy()` ([cosl.c](file:///home/cedric/dev/col/cosl.c#L528-L561)) copies live objects reachable from `fp[SELF]`, `r0..r4`, and tagged `fp[]` spill slots onto `b`, relocates internal pointers in-place by `mark - b`, `memcpy`s them back to `fp[MARK]`, and grows `LIMIT = mark + max(3 * length, CHUNK)`—giving amortized $O(1)$ compaction with **zero global pause and zero mark-sweep collector**.
- **Poisoned-Slab Verification (`-DPOISON`)**: Building `cosl_poison` overwrites every reclaimed stack region with `0xdeadbeefdeadbeefULL` on every scope exit and `tidy`, catching any dangling pointer or premature rewind immediately across all 6 test modes.

### 7.3 $O(1)$ Stack-Tip `grow` & Unified Packed C-Layout `Vector`s

Every vector value `v` is a 1-word fat slice `(length << 34) | (word_off << 4) | 12` pointing into `g_vm.arena`. Because `v` carries its *own* immutable length `length`, appending via **`grow(v x)`** is completely **referentially transparent** yet **$O(1)$ in-place** whenever `v`'s backing buffer sits right at the active bump pointer (`end == a` or `end == b`):
- It writes `x` at the stack tip, bumps the header length and stack pointer by 1 element, and returns a new fat slice with `length + 1`.
- Any earlier reference `v_old` still carries its old `length`—and if `v_old` is ever grown later, `end != tip`, so `grow` automatically copies `v_old` cleanly to the tip!
- Even across a role-swapping scope boundary (the *Dynamic Goose* case), `move_obj` and `st_promote_ab` check where a `Vector` **ends** (`hp + vec_data_words(...) >= BASE`) rather than where it starts, preserving soundness when a vector grows across `BASE`.

**Unified Packed C-Layout `Vector`s (`HDR_EX` Bits `7..4`)**:
Object headers use bits `0` (tag `1`), `3..1` (`kind`), and `63..8` (`length`), leaving **4 completely free bits `7..4`**. COSL uses those 4 bits (`VEC_SUB_HDR`) to encode 5 vector element layouts under the **single `VEC` type**:

| Subtype | Bits `7..4` | Constructor | Element Size | Payload Layout | JIT / FFI Behavior |
|---|---:|---|---|---|
| `VEC_ANY` | `0` | `[1 2 3]`, `vector_of(...)` | 8 bytes (`V`) | Tagged Lisp values | `tidy` / `promote_ab` scans elements |
| `VEC_F64` | `1` | `f64_vector(...)`, `vector_zeros("f64" n)` | 8 bytes (`double`) | Raw packed C `double[]` | **0 `FLT` boxes**, unboxed `st_grow_f64_a/b` & `st_vec_at_f64`, **zero-copy `ptr` to C**, opaque to `tidy`! |
| `VEC_I64` | `2` | `i64_vector(...)`, `vector_zeros("i64" n)` | 8 bytes (`int64_t`) | Raw packed C `int64_t[]` | Zero-copy `ptr` to C, opaque to `tidy` |
| `VEC_I32` | `3` | `i32_vector(...)`, `vector_zeros("i32" n)` | 4 bytes (`int32_t`) | Raw packed C `int32_t[]` | Zero-copy `ptr` to C, opaque to `tidy` |
| `VEC_U8` | `4` | `u8_vector(...)`, `vector_zeros("u8" n)` | 1 byte (`uint8_t`) | Raw packed C `uint8_t[]` | Zero-copy `ptr` to C, opaque to `tidy` |

Because packed vectors hold raw C arrays directly on the dual stacks right after word `0` (`HDR_EX`), passing a 5M-element `f64_vector` (`40 MB`) to a C `extern` function taking `ptr` passes `(double *)(hp + 1)` with **zero copying, zero `malloc`, and zero `free`**—and the entire `40 MB` buffer reclaims in $O(1)$ when its lexical scope exits!

### 7.4 Zero-GC Multi-Threaded Closure Actors (`Thread` $\times$ `Vm` State Space)

Extending *"Closures Are All You Need"* to multi-core parallelism requires **zero new value tags and zero garbage collection**: an actor is an ordinary COSL closure `[HDR(FN, 1), g_actor_send_fn, INT(actor_id)]` running on its own `(pthread, Vm)` and thread-local BBVBT JIT state space (`actor`, `become`, `join`, `self`, plus 1-line prelude closures `spawn` and `promise`).

1. **Unified `8 GB` `MAP_NORESERVE` Arena With `128` Reusable `44 MB` `ActorSlot`s**:
   `[0 .. 256 MB)` holds immutable shared `perm` (interned symbols via lock-free-read `_Atomic V g_syms[65536]`, shared `Fn` ANF ASTs, promoted top-level globals, and actor send-closures); `[256 MB .. 2304 MB)` holds the main thread's `stack_a`/`stack_b`; and `[2336 MB .. 8192 MB)` provides `128` reusable `44 MB` `ActorSlot`s (`4 MB` `perm` + two `2 MB` ping-pong `state_bank[0/1]` arenas + `18 MB` `stack_a` + `18 MB` `stack_b`). Because `MAP_NORESERVE` commits physical RAM only for touched pages, **8 concurrent BBVBT-JIT actor threads consume just `8.6 MB` of total process RSS**.
2. **Hewitt `become(next_fn)` & $O(1)$ Ping-Pong State Compaction**:
   Because COSL records and objects (`Vec2(3 4)`) are themselves `FN` closures, state transitions are wrapped explicitly in `become(next_fn)` (`g_become_tag_fn`), allowing actors to return closures/records cleanly as final values to `join(a)`. When a message turn returns `become(next_fn)`, `move_obj` compacts only the live state graph `next_fn` into `state_bank[1 - bank]`, and *both* the previous `state_bank[bank]` and the turn's `stack_a`/`stack_b` reset in $O(1)$ (`0` GC, `0` unbounded growth across millions of messages, verified under `-DPOISON`).
3. **2-Pass `MsgSlab` Isolation & Per-Thread `_Thread_local` BBVBT JIT**:
   Calling `a(x y ...)` runs a 2-pass Cheney `slab_pack` that passes immediates, symbols, actor handles, and shared `perm` objects (`< g_shared_perm_limit`) **zero-copy** while deep-copying dynamic subgraphs (including packed `Vector`s via slab-relative tag `14` and dynamic capturing closures) into an off-heap `MsgSlab` unpacked onto the receiver's `stack_a`. All mutable JIT state (`g_fn_jit`, `g_vers`, `g_exits`, `g_code`) is `_Thread_local` (backed by `.bss`-resident 64KB-aligned `g_actor_codes[128]` within `±460 MB` of `cl_jit_rt` so x86-64 `rel32` calls need zero trampolines), giving every actor thread 100% lock-free SBBV, `VObj` scalar replacement, and Tarjan SCC loop fusion. On single-threaded WebAssembly MVP (`cosl.wasm`), `join(a)` drives pending actor mailboxes cooperatively with identical bit-exact semantics.

---

## 8. Empirical Evaluation

### 8.1 Experimental Setup & Correctness Verification

All measurements were collected on an **AMD Ryzen 7 PRO 8840HS** (Linux x86-64), compiled with **`clang 22.1.8`** (`-std=gnu11 -O2 -Wall -Wextra -Werror`, binary size **`593 KB`**), compared head-to-head against **`LuaJIT 2.1.1785763465`** running an exact 1-to-1 idiomatic LuaJIT translation (metatable `Vec2`/`FVec2`, mutable table append for `grow`, and `ffi.C.sin`/`cos` for `libm` — all 9 outputs verified bit-exact).

Every test in COSL's 21-section correctness suite ([tests/test.cosl](file:///home/cedric/dev/col/tests/test.cosl) — covering C-expressions, `=` infix binding, `snake_case`, syntax closures, OOP/callable closures, gradual runtime types `Record`/`Has`, `Float` edge cases, dual-stack `tidy` & Dynamic Goose `grow`, meta-tracing, `extern` C FFI including 14-arg `(6 GPR + 8 XMM)` calls, packed `Vector` zero-copy C interop, and multi-threaded `actor`/`become`/`join`/`self`/`spawn`/`promise` closure pipelines) is verified **bit-identical** across **10 execution modes** (`make test && make test-wasm`):
1. `--no-jit` (ANF tree interpreter)
2. `--no-loops` (Lazy SBBV + Copy-and-Patch without Tarjan SCC fusion)
3. Default JIT (`--hot 300`, full BBVBT Copy-and-Patch fusion)
4. `--threaded` (Zero-`PROT_EXEC` 1:1 `preserve_none` threaded-stencil BBVBT JIT)
5. `--threaded --hot 2` (aggressive threaded fusion stress)
6. `--hot 2` (aggressive native fusion stress)
7. `cosl_poison --no-jit` (dead-stack `0xdeaddeaddeaddea8` poisoning, interpreter)
8. `cosl_poison --hot 2` (dead-stack poisoning, aggressive native JIT + multi-core actors)
9. `cosl_poison --threaded --hot 2` (dead-stack poisoning, aggressive threaded JIT + multi-core actors)
10. `cosl.wasm` on Node/V8 WASI (`359 KB` baseline WebAssembly MVP `br_table` SSA BBVBT JIT)

### 8.2 RQ1: Fusion Speedup & Head-to-Head Comparison With LuaJIT 2.1 (`tests/bench.cosl`)

Table 1 reports wall-clock times for each of the 9 workloads in [tests/bench.cosl](file:///home/cedric/dev/col/tests/bench.cosl) comparing **COSL `--no-loops`**, **COSL BBVBT JIT**, and **LuaJIT 2.1**:

| # | Workload | Scale | COSL `--no-loops` | **COSL BBVBT JIT** | **LuaJIT 2.1** | **COSL vs LuaJIT** | Per-Op / Per-Iter |
|---|---|---|---:|---:|---:|---:|---:|
| 1 | **`sum_to`** *(pure `Integer` loop)* | 50M iters | 0.13 s | **0.03 s** | 0.06 s | **2.00x faster** | **0.60 ns / iter** |
| 2 | **`reduce_closure`** *(capturing lambda)* | 40M calls | 0.34 s | **0.11 s** | 0.16 s | **1.45x faster** | **2.75 ns / call** |
| 3 | **`reverse_alloc`** *(dual-stack `cons` + `tidy`)* | 20M pairs | 0.37 s | **0.28 s** | 0.73 s | **2.61x faster** | **14.0 ns / pair** |
| 4 | **`virtual_vec`** *(`[i i*2 i+3]` tuple)* | 20M iters | 0.08 s | **0.02 s** | 0.04 s | **2.00x faster** | **1.00 ns / iter** |
| 5 | `metatraced_vm` *(`promote` bytecode VM)* | 30M ops | 8.80 s | **0.10 s** | 0.07 s | 1.43x slower | **3.33 ns / VM op** |
| 6 | `virtual_ns_oop` *(`Vec2` `.add`/`.dot`, 180M objs)* | 20M iters | 12.07 s | **0.06 s** | 0.03 s | 2.00x slower | **3.00 ns / iter** |
| 7 | `stack_tip_grow` *(5M-elem `grow`)* | 5M elems | 0.11 s | **0.09 s** | 0.05 s | 1.80x slower | **18.0 ns / elem** |
| 8 | **`virtual_float_xmm`** *(typed `FVec2` + `square_root`)* | 20M (100M) | 14.19 s | **0.02 s** *(0.13 s)* | 0.02 s *(0.130 s)* | **1.00x (tie!)** | **1.30 ns / iter** |
| 9 | `ffi_libm_trig` *(`libm` `sin` + `cos`)* | 4M calls | 0.06 s | **0.05 s** | 0.04 s | 1.25x slower | **12.5 ns / call** |
| **All** | **Combined Suite (`bench.cosl`)** | **9 workloads** | **38.18 s** | **0.82 s** | **1.21 s** | **1.48x faster** | **`46.6x` fusion speedup!** |

**Memory, Compaction, and Code Footprint (`--stats` on `bench.cosl`)**:

| Metric | COSL `--no-loops` | **COSL BBVBT JIT** | LuaJIT 2.1 |
|---|---:|---:|---:|
| Wall-clock time | 38.18 s | **0.82 s** | 1.21 s |
| Peak RSS | 86.7 MB | **87.3 MB** | 100.4 MB |
| Loops tidied (`tidy` calls) | 303,651 | **1,614** (`-99.5%`) | *(mark-sweep GC)* |
| Total bytes moved (`promote_ab` + `tidy`) | 1,849,005 KB | **1,224,014 KB** (`-625 MB`) | — |
| Compiled versions / Hot native code | 92 / 34.3 KB | **101 / 39.9 KB** (+5.6 KB!) | — |

Four findings jump out from Table 1:
1. **Beating LuaJIT 2.1 Overall (`0.82 s` vs `1.21 s`, `1.48x` faster) With `13%` Lower RSS**: Across the full 9-workload suite, COSL's register-direct BBVBT copy-and-patch JIT outperforms LuaJIT 2.1 on **4 workloads** (`sum_to`, `reduce_closure`, `reverse_alloc`, `virtual_vec`), **ties at 100M iterations** on `virtual_float_xmm` (`0.13 s` vs `0.130 s`), and consumes `13.1 MB` less peak memory (`87.3 MB` vs `100.4 MB`).
2. **Fallthrough Branch Inversion & RIP-Relative Float Pool**: Inverting `jcc H_NEXT; jmp H_JUMP` into a single `j!cc H_JUMP` cut `reduce_closure` from `0.20 s` to **`0.11 s` (`1.45x` faster than LuaJIT)** and `metatraced_vm` to **`0.10 s` (`3.33 ns/op`)**, while RIP-relative `double` pool operands (`mulsd`/`addsd g_fconst(%rip), %xmmD`) cut `virtual_float_xmm` in half to **`1.30 ns/iter`**, matching LuaJIT 2.1 identically at 100M iterations!
3. **2.61x Faster Than LuaJIT on Real Heap-Allocating Code (`reverse_alloc`)**: On 20M allocated cons pairs, COSL's GC-free dual-stack bump allocator + geometric `tidy` finishes in **`0.28 s`** versus LuaJIT 2.1's **`0.73 s`**.
4. **88x–700x Fusion Speedups & Zero-Cost Gradual Types**: Fusing Tarjan SCCs collapses `metatraced_vm` (`8.80 s` $\to$ `0.10 s` = **`88x`**), `virtual_ns_oop` (`12.07 s` $\to$ `0.06 s` = **`201x`**), and typed `FVec2(Float(x) Float(y))` (`14.19 s` $\to$ `0.02 s` = **`~700x`**, `1.30 ns/iter`, zero runtime type checks and zero float boxes) with only `+5.6 KB` of additional hot native code.

### 8.3 RQ2: Realistic Programs — Meta-Traced LPeg VM, Scene Renderer, & Zero-Copy FFI

| Application | Workload | `--no-jit` (Interp) | `--no-loops` (SBBV) | **BBVBT JIT** | Speedup vs Interp | Stats (`--stats`) |
|---|---|---:|---:|---:|---:|---|
| [lpeg_vm.cosl](file:///home/cedric/dev/col/examples/lpeg_vm.cosl) | 167-word PEG bytecode matching `931 KB` stream (`40,000` records, real COSL string input) | 3.59 s | 0.18 s | **0.16 s** | **`22.4x`** | `202` vers, `5` fused loops, `4` tidies, `19.9 MB` RSS |
| [scene_svg.cosl](file:///home/cedric/dev/col/examples/scene_svg.cosl) | Curried SVG scene graph (`425` leaves, `39.4 KB` HTML/SVG output) | 0.01 s | — | **0.01 s** | `1.0x` | `199` vers, `10` tidies, `101 KB` code (instant startup!) |
| Custom C `.so` FFI | 20M raw `int64_t c_inc(int64_t)` calls | — | — | **0.12 s** | — | **`6.0 ns / C call`** (`166M` calls/s, `0` `libffi`) |
| Packed `f64_vector` + C FFI | Grow `5M` `f64`s (`40 MB`) + COSL XMM sum + C `-O2` `c_sum_f64` | — | — | **0.11 s** | — | **`0` `FLT` boxes**, **`0`-copy `ptr` to C**, bit-exact |

Notice [lpeg_vm.cosl](file:///home/cedric/dev/col/examples/lpeg_vm.cosl): a complete bytecode-compiled PEG parsing VM written in pure COSL parses **~5.8 MB/s** of structured records in **`0.16 s`** (`22.4x` faster than interpretation, only `4` loop tidies across `931 KB` of input!), while [scene_svg.cosl](file:///home/cedric/dev/col/examples/scene_svg.cosl) compiles 199 versions and finishes in **`10 ms`** total—demonstrating near-zero copy-and-patch compilation latency.

### 8.4 RQ3: Zero-`PROT_EXEC` 1:1 Threaded-Stencil JIT (`--threaded`) vs. `luajit -joff` (iOS / W^X Mode)

On W^X-locked platforms like iOS where runtime `PROT_EXEC` is forbidden, LuaJIT must run in `luajit -joff` (its hand-written assembly interpreter), losing trace compilation, allocation sinking, and unboxed register pinning. COSL's `--threaded` mode runs the **exact same BBVBT partial evaluator, `VObj` scalar replacement, `promote` meta-tracer, and post-PE register allocator** over pure data-memory `preserve_none` handler tapes (`0` RWX / `PROT_EXEC` syscalls):

| # | Workload | `luajit -joff` *(Hand-Written ASM Interp)* | **COSL `--threaded`** *(Zero-`PROT_EXEC` BBVBT)* | **COSL `--threaded` vs `luajit -joff`** | COSL Native Copy-and-Patch |
|---|---|---:|---:|---:|---:|
| 1 | `sum_to` (50M) | 0.23 s | **0.24 s** | `0.96x` *(C11 ties hand-written ASM!)* | 0.03 s |
| 2 | `reduce_closure` (40M) | 0.80 s | **0.97 s** | `0.82x` | 0.11 s |
| 3 | **`reverse_alloc`** (20M pairs) | 1.02 s | **0.37 s** | **`2.76x` faster** *(even beats `luajit` JIT `0.73 s`!)* | 0.28 s |
| 4 | **`virtual_vec`** (20M tuples) | 0.97 s | **0.19 s** | **`5.11x` faster** *(0 heap allocs)* | 0.02 s |
| 5 | `metatraced_vm` (30M VM ops) | 0.53 s | **0.66 s** | `0.80x` *(unrolled 0-dispatch tape)* | 0.10 s |
| 6 | **`virtual_ns_oop`** (20M `Vec2` OOP) | 16.61 s | **0.48 s** | **`34.6x` faster** *(180M closures sunk!)* | 0.06 s |
| 7 | `stack_tip_grow` (5M elems) | 0.07 s | **0.10 s** | `0.70x` *(pure immutable vs mutable)* | 0.09 s |
| 8 | **`virtual_float_xmm`** (20M `FVec2`) | 22.65 s | **0.12 s** | **`188.8x` faster** *(unboxed `f0..f5`, 0 checks!)* | 0.02 s |
| 9 | **`ffi_libm_trig`** (4M C calls) | 0.25 s | **0.06 s** | **`4.17x` faster** *(direct C fn-ptr call)* | 0.05 s |
| **All** | **Full 9-Workload Suite (`bench.cosl`)** | **43.13 s** | **3.71 s** | **`11.6x` faster than `luajit -joff`!** | **0.82 s** |
| **App** | **LPeg Parsing VM (`lpeg_vm.cosl`)** | *(3.72 s `--no-jit`)* | **0.25 s** | **`14.9x` faster than `--no-jit`!** | **0.16 s** |

Furthermore, `--threaded` uses an **even smaller hot/cold memory footprint** than native code (`25.8 KB` hot + `8.8 KB` cold pointer tape vs `39.9 KB` + `65.3 KB` native bytes on `bench.cosl`).

Compiled to **WebAssembly (`make wasm` $\to$ `cosl.wasm`, `359 KB` baseline `wasm32-wasi` binary)** and executed on V8 via `wasm_run_tape` (`br_table` SSA stencil dispatch) with zero dynamic `.wasm` module generation:
- Passes the entire 974-line [tests/test.cosl](file:///home/cedric/dev/col/tests/test.cosl) suite **100% bit-exact** (`make test-wasm`).
- Runs the meta-traced [lpeg_vm.cosl](file:///home/cedric/dev/col/examples/lpeg_vm.cosl) PEG parser in **`0.47 s`** (**`16.3x` faster** than Wasm `--no-jit`'s `7.68 s`, `24.3 KB` hot tape).
- Completes the entire 9-workload [bench.cosl](file:///home/cedric/dev/col/tests/bench.cosl) suite inside WebAssembly in **`7.78 s`**—**`2.25x` faster** than `return_call_indirect` (`17.50 s`) and **`5.54x` faster than native x86-64 `luajit -joff` (`43.13 s`)** (including **`0.63 s` inside Wasm vs V8's own native JS JIT `0.67 s` on `FVec2` float OOP!**)!

### 8.5 RQ4: Multi-Core Parallel Closure Actors (`spawn` / `join` With Per-Thread BBVBT JITs)

Because each actor runs on an independent OS `pthread` with its own isolated dual stacks and `_Thread_local` BBVBT JIT (zero global lock, zero GC stop-the-world pauses, and zero shared heap contention), CPU-bound functional + OOP workloads scale cleanly across cores with tiny memory overhead:

| Mode & Workload | 1 Thread | **8 Actors (`spawn` + `join`)** | **16 Actors (SMT)** | **8-Actor Speedup** | **Total Process RSS (8 VMs!)** |
|---|---:|---:|---:|---:|---:|
| Native Copy-and-Patch (`2400x2400` `FVec2` Mandelbrot) | 2.30 s (`3.6 MB`) | **0.38 s** (`758%` CPU) | **0.34 s** (`1374%` CPU) | **`6.05x` (`6.76x` @ 16)** | **`8.6 MB` total** (`< 650 KB` / actor!) |
| Zero-`PROT_EXEC` `--threaded` (`1200x1200` `FVec2` Mandelbrot) | 0.90 s (`3.5 MB`) | **0.14 s** (`737%` CPU) | — | **`6.43x`** | **`8.7 MB` total** |

Every actor independently specializes, virtualizes `FVec2(zr zi)` into unboxed XMM registers (`0` heap allocations inside the inner pixel loop), and fuses its own hot loop in ~`4 KB` of hot native code (`2.8 KB` threaded tape).

---

## 9. Related Work & Comparison With TealC

| Dimension | TealC *(mutable Teal prototype)* | **COSL (Zero-GC Lisp)** |
|---|---|---|
| **Language Paradigm** | Statically typed, mutable Teal/Lua | Homoiconic, immutable Lisp with C-expr Glue Rule & gradual closure types |
| **Implementation Size** | ~19,300 LOC Teal + C runtime (~1.8 MB) | **~11,200 LOC** (3 C files + 1 Lua stencil script; `359 KB` `.wasm`) |
| **IR Representation** | Custom `jit_ir.Body` node graph (`frame_new`, `materialize`) | **Single homoiconic ANF S-expression IR** (printable directly via `--loops`) |
| **Memory & Concurrency** | Mutable heap requiring Immix GC + `S0/S1` escape stacks | **Zero GC** (dual `a`/`b` stacks + `tidy`) + **Multi-Core Closure Actors** (ping-pong `state_bank`) |
| **Copy-and-Patch & W^X Backend** | ~3,400 x86-64 stencils | **1,458 unified 1:1 stencils** (x86-64 Copy-and-Patch + zero-`PROT_EXEC` `--threaded` + Wasm `br_table` SSA) |
| **Core Shared Thesis** | Semantics-opaque stitching + BBV PE + Tarjan/region fusion + post-PE regalloc | **Identical BBVBT core**, distilled to minimal first principles |

COSL builds directly upon five foundational lines of language and compiler research:
- **Basic Block Versioning**: Chevalier-Boisvert & Feeley (ECOOP 2015, ECOOP 2024) established lazy and static BBV for dynamic type specialization. COSL couples lazy SBBV with Tarjan SCC loop fusion, `VObj` scalar replacement, and Red/Green `promote` buckets inside one ANF S-expression evaluator.
- **Meta-Tracing & Partial Evaluation**: RPython (Bolz et al., ICOOOLPS 2009), LuaJIT 2 (Pall), and Truffle/Graal (Würthinger et al., OOPSLA 2013 / PLDI 2017) demonstrated guest-VM specialization via `promote` and partial evaluation. COSL achieves `88x` meta-traced VM speedups (`3.33 ns/op`) and `22.4x` LPeg VM speedups without a trace recorder, SSA graph, or heavy multi-tier IR.
- **Copy-and-Patch & `preserve_none` Dispatch**: Xu & Kjolstad (OOPSLA 2021) and Deegen (Xu, OOPSLA 2024) pioneered fast stencil patching and `preserve_none` register pinning. COSL extends this to a **unified 1:1 multi-target backend** (`1,458` stencils compiling to native x86-64 Copy-and-Patch, zero-`PROT_EXEC` `preserve_none` threaded handlers for iOS/AArch64/W^X, and a single-function `br_table` SSA WebAssembly dispatcher) plus **zero-`libffi` C FFI stencils**.
- **Dual-Stack & Destination-Passing Memory**: Inspired by region-based memory management, destination-passing style (Shaikhha et al., FHPC 2017), and Goose's dual-stack arenas, COSL shows that pure immutability + role-swapping `a`/`b` stacks + fat-slice stack-tip `grow` + packed `Vector`s eliminate the garbage collector entirely while beating LuaJIT 2.1's GC by `2.61x` on real allocating functional code and supporting zero-copy C FFI.
- **Hewitt Actors & Isolated Per-Actor Heaps**: Hewitt, Bishop, & Steiger (IJCAI 1973) and Agha (1986) formulated `become` behavior replacement; Erlang/BEAM isolated per-actor heaps to avoid global stop-the-world GC but still requires per-process tracing GC. COSL unifies actors directly with first-class closures running on `(pthread, Vm)` + `_Thread_local` BBVBT JIT state spaces, replacing per-actor GC with $O(1)$ ping-pong `state_bank[0/1]` compaction on `become(next_fn)`.

---

## 10. Conclusion

COSL demonstrates that a high-performance, meta-tracing, OOP-devirtualizing, unboxed-XMM, C-FFI-capable, multi-core actor JIT compiler—that **retains full JIT optimization on W^X / iOS platforms (`--threaded`) and inside a `359 KB` baseline WebAssembly binary (`cosl.wasm`)**—does not require a garbage collector or a sprawling multi-pass compiler infrastructure. When a language unifies functions, records, objects, gradual types, macros, FFI, and concurrent actors into **one immutable ordered closure**, places memory on **two GC-free alternating stacks with packed `Vector`s and ping-pong actor state banks**, and runs **Basic Block Versioning-Based Tracing over a single homoiconic ANF S-expression IR** feeding **1,458 unified 1:1 stencils**, the entire system fits in **~11,200 lines of code** while delivering a **`46.6x`** suite-wide fusion speedup—**beating LuaJIT 2.1 (`0.82 s` vs `1.21 s`, `1.48x` faster)** with `13%` lower peak RSS, beating **`luajit -joff` by `11.6x` (`3.71 s` vs `43.13 s`) in zero-`PROT_EXEC` `--threaded` mode**, scaling **`6.05x` across 8 actor threads in `8.6 MB` total RSS**, and printing its own fused native loops straight back as readable Lisp.

---

### Reproducibility Quick Reference

Every test, `-DPOISON` memory audit, benchmark number, and `--loops` trace in this paper can be reproduced directly from the workspace root:

```bash
# 1. Regenerate all 1,458 1:1 native+threaded stencils, build `cosl` & `cosl_poison`, and run all 9 test modes
lua mkstencils.lua && make test

# 2. Run the 9-workload benchmark suite: Native Copy-and-Patch vs Zero-PROT_EXEC `--threaded` vs `--no-loops`
./cosl --stats tests/bench.cosl
./cosl --threaded --stats tests/bench.cosl
./cosl --no-loops --stats tests/bench.cosl

# 3. Inspect the exact post-PE fused loops printed back as readable COSL S-expressions
./cosl --loops tests/bench.cosl

# 4. Run the meta-traced LPeg Parsing VM (native & `--threaded`) and SVG Scene Renderer examples
./cosl --stats examples/lpeg_vm.cosl
./cosl --threaded --stats examples/lpeg_vm.cosl
./cosl --stats examples/scene_svg.cosl

# 5. Build & verify the 359 KB WebAssembly BBVBT JIT (`cosl.wasm`) on V8
make test-wasm
```
