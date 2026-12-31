# COSL (*Cedric's Own Sugared Lisp*) — Language Reference & Deep Dive
### *Why COSL Is Lisp, and Why Closures Are All You Need*

**COSL** (**C**edric's **O**wn **S**ugared **L**isp — file extension `.cosl`, standalone native binary `./cosl` `~593 KB` & `359 KB` WebAssembly binary `./cosl.wasm`) is a functional, immutable, GC-free, multi-threaded actor Lisp dialect and BBVBT (*Basic Block Versioning Based Tracing*) JIT compiler written in ~10,300 lines of tight C11 ([cosl.c](file:///home/cedric/dev/col/cosl.c) `6,214` + [jit.h](file:///home/cedric/dev/col/jit.h) `3,944` + [cosl.h](file:///home/cedric/dev/col/cosl.h) `118`) and Lua 5.4 ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) `933`, `~11,200` total).

On the surface, COSL is written in **C-expressions** (*Cedric's expressions* — C-like glued syntax over Lisp S-expressions): `{ ... } else { ... }`, `p1.add(p2).dot(p1)`, `prog[p+1]`, `(x * o.x) + (y * o.y)`, `choose`, and indentation-friendly statement lines without outer parentheses. Underneath, **every single C-expression disappears in the reader into pure McCarthy S-expressions**. Neither syntax closures, nor the compiler, nor the JIT ever know surface sugar existed.

---

## 1. First Principles: The Four Axioms of COSL

1. **COSL Is Homoiconic S-Expression Lisp**:
   Code and data are the exact same S-expressions (`PAIR` cons lists, `SYM` symbols, 63-bit integers, strings, booleans, `nil`, and `[...]` vectors). There is **no** separate `macro` keyword, **no** `quasiquote`, **no** `unquote`, and **no** `splice` sub-language: a syntax transformer is literally an ordinary `=` closure whose parameters are marked `quote(param)` (receiving unevaluated S-expressions at compile time and building code with ordinary `list`, `cons`, `append`, and `quote`).
2. **Closures Are All You Need (`(Fn*, env)`)**:
   Functions, anonymous lambdas, structs/records, namespaces, objects with methods, callable objects, staged curried builders, runtime types (`Integer`, `Pos`, `Maybe(String)`, `Vec2T`, `Point2D`), syntax transformers (`unless`, `choose`, `for`), DSL scopes (*Cedric's device*), and **multi-threaded actors (`actor`, `spawn`, `promise`)** are **all one single runtime entity**: an immutable closure `[HDR(FN, n), Fn*, v_0, ..., v_{n-1}]`. There is no class table, no prototype chain, no hash-map object, no separate `namespace` tag, no separate `macro` or `deftype` form, and no separate `actor` / `channel` / `future` value tag.
3. **Ordered Environments = Free C-Struct Memory Layout**:
   Because every closure's `Fn*` descriptor interns its ordered captured/exported field names into a `shape_id` `(k_0 ... k_{n-1})`, every closure's environment `env` doubles as a fixed-offset C struct. Field projection `obj.x` compiles to a single constant-offset load (`UPVAL(obj, i)`) when materialized, and dissolves into **raw CPU registers (`0` heap bytes)** when unescaped (`VObj` partial evaluation).
4. **Immutability + Dual Stacks (`a` & `b`) + Stack-Tip `grow` = Zero GC**:
   Every value is immutable, so old objects can never be mutated to point to newer objects. COSL runs on two contiguous bump-pointer stacks (`a` for scratch, `b` for escaping results) that swap roles across nested scopes, paired with a 1-word fat-slice `vector` (`[...]`) whose `grow(vector item)` primitive bumps in $O(1)$ directly at the active stack tip (*"stacks on stacks"*). Scratch allocations die in $O(1)$ on return; long-running tail loops compact live roots geometrically via `tidy` with **zero mark/sweep garbage collector**.

```mermaid
flowchart LR
  SRC[".cosl C-Expressions"] -->|"alias_blocks + Glue Reader"| SEXP["Pure Lisp S-Expressions"]
  SEXP -->|"Lazy Syntax Closures (quote params)"| EXP["Core 9-Form Lisp AST"]
  EXP -->|"Dual-Stack ANF Lowerer"| ANF["Homoiconic ANF S-Expr IR + Cut Liveness"]
  ANF -->|"SBBV + Stitch/PE + VObj + Tarjan SCC"| SPEC["Fused Specialized ANF S-Expr IR"]
  SPEC -->|"Post-PE Linear-Scan RegAlloc"| ALLOC["Homes: r0..r4 + fp Spill Slots"]
  ALLOC -->|"3-Category Copy-and-Patch (1,458 Stencils)"| X86["x86-64 Native Code"]
```

---

## 2. C-Expressions $\to$ S-Expressions: The Complete Reader Laws

**C-expressions** (*Glue Rule + Lisp S-expressions*) get their name for three reasons at once: they are **C**edric's expressions, they read like everyday **C**-family calls/indexing/fields (`f(a b)`, `prog[p+1]`, `o.x`, `a + b * c`), and **C**losures are all they evaluate to. The entire C-expression reader reduces to **two block-separator aliases** (`else`/`also`), **`=` as the unified infix binding form**, **two structural Lisp line/block rules**, and **the Glue & Pratt Infix Rules**.

### 2.1 Token-Level Block Separators (`alias_blocks`)

Before reading tokens, a compact token pass ([cosl.c](file:///home/cedric/dev/col/cosl.c#L758-L824)) turns the two standalone block-separator words `else` and `also` into pure whitespace (ignoring strings, `;` comments, `.field` / `:method` names, `(do ...)`, and `quote(...)`):

| Surface Word | Token Alias | Purpose |
|---|---|---|
| `else` | *(space)* | Pure separator between brace blocks (`if c { a } else { b }`); the reader knows nothing about `if` |
| `also` | *(space)* | Identical to `else` for the reader; expresses *"and here is the next block"* for multi-block DSL headers |

So `else` is optional: `if c { a } { b }` reads exactly like `if c { a } else { b }`. One extra rule makes C-style layout safe: an `else` / `also` that **starts a line** continues the previous line when that line ends in `}` (comments in between are fine), so this is still one `if`:

```
if x < 0 {
  "neg"
}
else {
  "non-neg"
}
```

A bare `{` on a new line, without `else` / `also`, stays its own statement (a line is a statement), so write `} {` on one line or use the word. Line numbers in errors are unaffected.

`=` is **not** erased: it stays an ordinary token and is the single unified binding form (§4). Bindings are written **infix** — `x = 42`, `sq (n) = { n*n }`, `f (a b) = { ... }`, `(a b) = { ... }` — and the line reader rotates the first lone `=` to the head of the line list (`(= x 42)`, `(= f (a b) (do ...))`), so nothing downstream knows infix sugar existed. `{ ... }` blocks read as the unified block `(= (do ...))`: a block whose final statement is a binding yields its namespace closure, otherwise it delivers the last statement's value (§2.2 / §4.1). `==`, `!=`, `<=`, `>=` remain comparisons, and `quote(=)` yields the symbol `=` as data. (A consequence: glued `width=800` is no longer split into two tokens; write `width 800` or `(width 800)`.)

Because `else` and `also` are pure whitespace and every `{ ... }` block reads directly as the unified block `(= (do ...))`, the reader does **not** even know what `if` is — any function, macro, or `activity` taking two or more blocks gets `{ ... } else { ... }` and `{ ... } also { ... }` for free.

### 2.2 The Two Line & Bracket Rules (`glue? = false` $\implies$ Lisp)

1. **A line is a list**:
   - A line with two or more space-separated expressions `f a b` reads as `(f a b)`.
   - A line with a single expression `x` reads as `x` (so bare values like `acc` or `(f a b)` on their own line are **not** double-wrapped as `(acc)`).
   - Spaced infix (`a * 16 + b`) glues expressions together **within one line**. Inside `( ... )` a newline is just whitespace between elements, as in any Lisp, so a line starting with `+` begins a new element rather than continuing the sum. To spread a long computation over several lines, name its parts (`digit (i) = { ... }`, then `digit(0) * 16 + digit(1)`): an infix expression never continues onto the next line, whichever side the operator is on.
2. **Braces are unified blocks, brackets are `vector`**:
   - `{ e1 e2 ... }` reads as `(= (do e1 e2 ...))` — the one block form (pure Lisp `(do e1 e2 ...)` remains available as a raw value-only block). **The final statement decides**: if the final statement is a binding (`x = v`, `f (a) = ...`, a trailing `(a) = ...` in a block that has other bindings, or a `..t` splice) the block yields the **namespace closure** of its bindings; otherwise it behaves as a do-block and delivers the **last statement's value**. So `Vec2 (x y) = { .x .y }` is a table constructor, while `if c { a } else { b }`, `sum_to (n acc) = { if ... }`, and `f (x) = {` / `y = x+1` / `y*2` / `}` (a statement per line) remain ordinary value blocks — with no `= { ... }` or `(= ...)` wrapper anywhere (§4.1).
   - `[e1 e2 ...]` reads as `(vector e1 e2 ...)`; `[]` reads as the empty fat-slice vector `EMPTY_VEC`.
   - **Primitives can be shadowed, file-wide, and stay reachable as `%name`**: a top-level definition is visible in its whole file, before it too, as every global is, so `length (x) = ...` makes each `length` in that file yours (a function defined above it included). The primitive stays reachable as `%length` (every primitive named by a word has a `%` name that is never shadowed), so yours can extend it: `length (x) = { if Pair(x) { 2 } else { %length(x) } }`. It stays in its file: the prelude and other modules compiled their own `length`.
   - **Sugar is hygienic**: `[...]`, `v[i]` and `o.x` read as the reserved heads `%vector`, `%at` and `%get`, which always mean the primitives `vector` and `at` (`o.x` is `o[quote(x)]`). So a variable or function you name `vector` or `at` (a parameter, a global, anything) never changes what the brackets and dots mean; only an explicit call like `vector(1 2)` uses your definition. Hover and `show` print the reserved heads (`(%vector 1 2)`).

### 2.3 The Unified Glue Rule (`glue? = true` $\implies$ Infix / Postfix)

Every delimiter and operator in COSL is governed by **one single bit** — whether there is whitespace before the next token ([cosl.c](file:///home/cedric/dev/col/cosl.c#L583-L699)):

```lisp
glue? = (if next_is_space?() false true)
behaviour = (if glue? quote(INFIX) quote(LISP))
```

| Construct | Spaced (`glue? = false` $\to$ **Lisp**) | Glued (`glue? = true` $\to$ **Infix / Postfix**) | Desugared S-Expression |
|---|---|---|---|
| **Calls `(`** | `f (g x)` | `f(a b)` | `(f (g x))` vs `(f a b)` |
| **0-arg calls** | `(thunk)`, `(o.m)` | `thunk()`, `o.m()` | `(thunk)`, `((. o m))` (identical!) |
| **Chained calls** | `((make-adder 3) 4)` | `make-adder(3)(4)` | `((make-adder 3) 4)` |
| **Dot `.`** | — | `o.x`, `p1.add(p2).dot(p1)` | `(. o x)`, `((. ((. p1 add) p2) dot) p1)` |
| **Colon `:`** | — | `xs:grow(4):reverse()`, `0.0:Math.cos()` | `(reverse (grow xs 4))`, `((. Math cos) 0.0)` |
| **Index `[`** | `f [1 2]` | `prog[p+1]`, `m[i][j]` | `(f (vector 1 2))` vs `(at prog (+ p 1))` |
| **Explicit `quote`** | `(quote x)` | `quote(x)`, `quote((a b))`, or `'x`, `'(a b)`, `'f(a b)` | `(quote x)`, `(quote (a b))`, `(quote (f a b))` — `'` quotes the expression after it, binding like unary `-` (`op == '+`); inside a name it is just a character (`don't`) |
| **Unary `-`** | `(- x)` | `-x`, `-o.x`, `-(a + b)` | `(- x)`, `(- (. o x))`, `(- (+ a b))` |
| **Infix math & logic** | `+ a b`, `and a b` | `a + b * c`, `x*o.x + y*o.y`, `i + 1 <= n and n % 2 == 0` | `(+ a (* b c))`, `(+ (* x (. o x)) (* y (. o y)))`, `(and (<= (+ i 1) n) (== (% n 2) 0))` |
| **Concat/merge `..`** | — | `"a" .. "b"`, `t1..t2` | `(.. a b)` — strings concatenate, closures merge (§4.1F); precedence 5 like `+`/`-` |
| **Infix grouping** | `(thunk)` (0-arg call) | `(a + b) * c`, `(-x):string()` | `(* (+ a b) c)`, `(string (- x))` |

#### Four Exact Consequences of the Glue & Infix Rules

1. **Homoiconic 6-Level Math & Logic Precedence (Spaced *or* Glued)**:
   Postfix chains (`.field`, `:f(args...)`, `(args...)`, `[idx]`) bind tightest left-to-right, followed by unary `-x`, then standard left-associative binary precedence:
   `* / %` $>$ `+ -` $>$ `< <= > >=` $>$ `== !=` $>$ `and` $>$ `or`.
   Every binary operator works **either** glued (`a+b`, `x*o.x`) **or** symmetrically spaced on the same line (`a + b`, `x * o.x + y * o.y`), desugaring straight into pure prefix S-expressions (`quote(a + b * c)` $\to$ `(+ a (* b c))`).
   - **Asymmetric `<space>-x`** (`f(a -1)`, `[1 -2 3]`) starts the **next** argument `-1` / `(- x)`, whereas `f(a - 1)` and `f(a-1)` pass 1 argument `(- a 1)`!
   - **Leading operators keep full Lisp power**: `(+)` (`0`), `(+ 1 2 3)`, `+ a b`, `xs:reduce(+ 0)`, `map(- xs)`, and `add = +` all continue to work with zero `(op)` ceremony!
2. **Grouping `(a+b)` vs 0-Arg Calls `(thunk)` / `(o.m)`**:
   Only a **binary infix operator** inside single-element parentheses (`(a+b)`, `(n%2)`) sets `was_infix = 1` ([cosl.c](file:///home/cedric/dev/col/cosl.c#L587-L677)) and unwraps as arithmetic/comparison grouping `(+ a b)`. Any non-binary expression wrapped in `(...)` — `(thunk)`, `(o.m)`, `(f(x))`, `(v[i])` — remains a normal Lisp 0-arg call (`(thunk)`, `((. o m))`, `((f x))`, `((at v i))`), identical to `thunk()` or `o.m()`.
3. **`snake_case` Identifiers & Unambiguous `-` Subtraction**:
   COSL uses **`snake_case`** (`but_last`, `read_line`, `ffi.open`, `f64_vector`) — never kebab-case — so `-` is never visually or syntactically ambiguous with minus. **Case convention**: lowercase names for values, functions, and namespace tables (`io`, `ffi`, `load_string`); **capitalized names only for checked types and constructors** (`Integer`, `Float`, `Sequence`, `Record`, `Has`, `Maybe`, `Pos`, `Vec2`, `Point2D`). Generics cost nothing — `Maybe(String)` is just a closure call. Every binary operator (`+`, `-`, `*`, `/`, `%`, `<`, `<=`, `>`, `>=`, `==`, `!=`) follows the exact same uniform Glue Rule (`a-b` $\to$ `(- a b)`, `n-1` $\to$ `(- n 1)`, `edge.x-nc.x` $\to$ `(- (. edge x) (. nc x))`, with negative literals `-5`/`-0.5` and scientific exponents `1.5e-2` intact).
4. **Why Definitions Keep Their Lisp Space (`f (a b) = { ... }` vs `f(a b)`)**:
   Under the Glue Rule, gluing `f(a b)` *always* means `(f a b)` (*"call `f` on `a` and `b`"*). Closure definition headers are Lisp forms, not calls, so they keep the space before their parameter list, and the infix `=` rotates to the head of the line:
   - `f (a b) = { a+b }` $\to$ `(= f (a b) (= (do (+ a b))))` (named closure `f` with a value-block body)
   - `(a b) = { a+b }` $\to$ `(= (a b) (= (do (+ a b))))` (anonymous closure)
   - `y = f(a b)` $\to$ `(= y (f a b))` (call `f(a b)`, bind result to `y`!)
   *(If you accidentally glue `f(a b) = { ... }` as a definition statement, the compiler catches it immediately with `put a space before '(' in function definitions: = name (args) { ... }`.)*

### 2.4 `.` vs `:` — Closure State vs Universal Method Piping

Traditional Lisps suffer from **"inside-out parenthesis soup"** — reading `(but_last (reverse (grow (grow xs 4) 5)))` backwards from the innermost expression outward, or bolting on `->` / `->>` threading macros. Mainstream OOP languages (`Python`, `JS`, `Rust`, `Java`) read left-to-right, *but* lock methods inside classes or traits: you cannot write `"hello":my_fn()` or `16.0:my_fn()` unless `my_fn` was pre-registered on that type.

COSL solves both in ~25 lines of reader code ([cosl.c](file:///home/cedric/dev/col/cosl.c#L976-L1018)) with a razor-sharp distinction between **`.`** and **`:`**:

| Operator | Meaning | Desugars To | Use Case |
|---|---|---|---|
| **`obj.x` / `obj.m(a)`** | **Reach inside a closure's lexical state** | `(. obj x)` / `((. obj m) a)` | Struct fields & OOP methods that close over private state (`p1.x`, `p1.add(p2).dot(p1)` — **no `self` argument needed!**) |
| **`val:f(a b)` / `val:Ns.f(a)`** | **Pipe `val` as arg 1 into any callable in scope** | `(f val a b)` / `((. Ns f) val a)` | Chaining *any* primitive, unified `Sequence` (`List` + `Vector`) helper, user function, type closure, FFI/namespace function, or syntax macro |

```lisp
; Unified left-to-right pipelines on Vec, List, Str, Float, FFI namespaces, & closure objects:
[1 2 3]:grow(4):grow(5):reverse():but_last()                 ; => [5 4 3 2]
[1 -2 3 -4 5]:filter(Pos):map((x) = x * 10):reduce(+ 0)    ; => 90
list(1 2 3 4):filter((x) = x % 2 == 0):map((x) = x + 100)   ; => (102 104)
"hello-world":replace("-" "_"):length()                         ; => 11
16.0:square_root():integer():string()                                      ; => "4"
0.0:Math.cos():integer()                                         ; => 1
p1.add(p2):keys():length()                                      ; => 4   (mix `.` and `:` freely!)
[10 20 30]:reverse()[1]                                      ; => 30  (mix `:` and `[idx]`!)

; Every function or macro you write is immediately a chainable method on EVERY type:
clamp (x lo hi) = choose {
  x < lo  lo
  x > hi  hi
  x
}
score = 142:clamp(0 100):string()                             ; => "100"
```

Because `val:f(a b)` vanishes in the reader into `(f val a b)` (and `map`, `filter`, and `reduce` accept the sequence in either position, specialized at compile time by SBBV in **0 instructions**):
- **Zero runtime method lookup, zero vtables, and zero wrapper closures.**
- **100% homoiconic**: syntax macros see ordinary `(f val a b)` S-expressions, and SBBV + PE + `VObj` fuse entire `:filter(...):map(...):reduce(...)` and `:grow(...)` chains directly into CPU registers.


Because everything is a closure, "any callable" is everything: functions, primitives, **types** (`3:Integer()` is `true`, `xs:filter(Pos)`), namespace fields (`path:io.read_file()`), even macros and special forms (`(n > 0):if("yes" "no")`), which receive the ordinary form `(if (> n 0) "yes" "no")`.

**`x:E(args)` is `E(x args)` for any callee `E`**, just as `E(args)` is a call for any `E`: a name, then any fields and calls, and only the last `(args)` are the pipe's. So a type with parameters pipes too, `"hi":Maybe(String)()` is `Maybe(String)("hi")`, and so does a curried builder, `"circle":paint("red")("blue")()`. Fields after the last call apply to the result (`xs:head().uri`). And a `{ }` block is an expression like any other, so it takes postfix too: `{ 40 }:add(2)`, `{ .a .b }.b`, `{ (n) = n * 3 }(5)`.

**Pipelines go one step a line.** A line that starts with `:f(...)` continues the line before (as `else` continues a `}`), so long pipelines read top to bottom, with comments between steps if you like. Errors point at the step's own line. **Arguments can be anonymous functions written with infix `=`**, the same rule as a line's: `(x) = x * x`, `() = 42`.

```lisp
total = orders
  :filter((order) = order.paid)           ; only paid orders
  :map((order) = { order.price * order.quantity })
  :reduce(+ 0)
```

#### Style Convention: Subject First

**When a call has a subject — the thing being read, transformed or asked about — write the subject first with `:`**: `text:length()`, `line:slice(1 15)`, `items:grow(x)`, `message:json_field("id")`, `document:position(offset)`, `xs:empty?()`. Write the functions you define subject first too (`position (document offset)`), so they chain. Keep `f(a b)` where there is no subject: constructors and data (`list(a b)`, `json_object_of(...)`, `byte_string(8)`), symmetric arithmetic (`floor_divide(a b)`), and commands in statement position (`print ...`, `respond id result`, a tail call `loop i + 1 n acc`). Reach for `.` when a closure *owns* the operation (`p1.add(p2)`, `m.apply(point)`): `.` is the closure's own state, `:` is anyone's function. `tools/lsp.cosl` and `tools/json.cosl` are written this way.

#### Style Convention: Symmetric Spaces for Infix, Glue for Postfix

Because binary operators bind infix **either way**, idiomatic COSL puts a space around math/logic/comparison/concat operators — `a + b`, `x * o.x`, `i + 1 <= n and n % 2 == 0`, `"cosl" .. "lisp"` — and reserves glue for postfix/binding-like syntax: `o.x`, `p1.add(p2)`, `f(a b)`, `v[i]`, `xs:map(f)`, unary `-x`, and negative literals `-1` / `1e-5`. (Watch the one asymmetric case: `<space>-x` with no space after `-` is the *next argument* `-1`, not subtraction — `f(a - 1)` is one arg, `f(a -1)` is two.)
---

## 3. The Complete Core of COSL: 9 Special Forms

Strip away the reader and the ~65-line Lisp prelude, and the entire COSL compiler ([cosl.c](file:///home/cedric/dev/col/cosl.c)) recognizes only **9 reserved special forms** (plus `.` from `o.x` and `&` for variadic rest parameters — **`macro` is not even a keyword!**):

| Form | Syntax | Semantics |
|---|---|---|
| **`quote`** | `quote(expr)` / `(quote expr)` | Returns `expr` unevaluated as S-expression data (atom or list tree) in $O(1)$ with 0 runtime allocations; in `=` parameter lists (`quote(x)`), marks unevaluated AST parameters (syntax closures!). |
| **`=`** | *4 unified shapes (Section 4)* | Binds immutable values, named closures, anonymous closures, syntax closures (`quote(param)`), and namespace/table blocks (`{ ... }` reads as `(= (do ...))`). |
| **`if`** | `if cond then [otherwise]` | Evaluates `then` if `cond` is truthy (anything except `nil` and `false`), else `otherwise` (defaults to `nil`). |
| **`and`** | `and e1 e2 ...` | Short-circuit conjunction: returns first falsy (`nil`/`false`) value, or the last value (`true` if 0 args). |
| **`or`** | `or e1 e2 ...` | Short-circuit disjunction: returns first truthy value, or the last falsy value (`false` if 0 args). |
| **`do`** | `{ s1 s2 ... }` / `(do s1 s2 ...)` | `{ ... }` is the unified block `(= (do ...))`: final statement is a binding/splice → namespace closure of its bindings; otherwise lexical value block delivering the final statement's value. Raw `(do ...)` is always a value block. |
| **`defer`** | `defer call args...` / `defer { ... }` | Pushes a cleanup thunk executed in LIFO order when the enclosing lexical block (or top-level file, or runtime error handler!) exits. |
| **`import`** | `v = import "name"` / `import "name"` | Loads module `name` once (§4.1G): `v = import` binds its namespace, a bare `import` splices its definitions into this file. Top level only. |
| **`.`** | `obj.field` / `(. obj field)` | Projects `quote(field)` from `obj`'s closure environment: `obj.field` is `obj[quote(field)]`, i.e. `at(obj quote(field))`. |

---

## 4. Unified `=`: *"Closures Are All You Need"*

In COSL, there is no `def`, `define`, `fun`, `lambda`, `struct`, `class`, `record`, `module`, `ns`, `deftype`, or `macro` keyword. **`=` handles every single abstraction in the language**, distinguished cleanly by S-expression shape and parameter shape:

| Surface Form | S-Expression Shape | Arity & 2nd Element | Compiles To |
|---|---|---|---|
| **`{ ... }`** | `(= (do ...))` | **2 parts** | Unified block: if the final statement is a binding/splice → namespace closure exporting its bindings as ordered `.field`s (callable if it ends in an anonymous closure); else value block (last statement) |
| **`x = val`** | `(= x val...)` | **3+ parts**, symbol `x` | Eager immutable value binding (delivers `val` if last in block) |
| **`(a b) = { ... }`** | `(= (a b) body...)` | **3+ parts**, list `(a b)` | Anonymous closure (`()` for 0 args, `(a & xs)` for variadic) |
| **`f (a b) = { ... }`** | `(= f (a b) body...)` | **4+ parts**, symbol + list | Named self-recursive closure (statement, field, or expression!) |
| **`.x`** | `(= x .x)` | symbol `.x` as a statement | Binding sugar: the prefix `.` stands in for `x = x`, binding `x` to the `x` visible from here (an enclosing name, or a module next to this file: §4.1G) (self-export in `{ }` blocks, lexical alias in value blocks). Several on one line: `{ .x .y .z }` |

And inside any closure parameter list `(p_1 p_2 ...)`, **three parameter shapes** unify ordinary functions, typed functions, and compile-time syntax macros with **zero** extra syntax rules:

| Parameter Shape | Example | Semantics |
|---|---|---|
| **Bare name `x`** | `add (a b) = ...` | Ordinary evaluated runtime argument (`& xs` for variadic list). |
| **Typed `T(x)`** | `add (Integer(a) Pos(b)) = ...` | Evaluated runtime argument checked at entry via `a = the(Integer a)` (elided by SBBV + PE!). |
| **Quoted `quote(x)`** | `unless (quote(t) quote(b)) = ...` | **Syntax closure (macro!)**: receives unevaluated S-expression ASTs (`& quote(xs)` for variadic ASTs) at compile time and splices the returned S-expression; **also** remains a real first-class closure value at runtime (`type(unless) == "function"`)! |

### 4.1 How Every Closure Is Physically a Namespace (and Vice Versa)

Every closure on the heap has the **exact same physical word layout**:

```
Word 0: HDR(FN, ncaps)          ; tag = FN (2), length = number of env slots
Word 1: Function *descriptor          ; code entry + cuts + shape_id + env_names[] + env_fn_ids[]
Word 2: env[0]                  ; 1st captured variable OR 1st exported `=` field
  ...
Word 2+n-1: env[n-1]            ; nth captured variable OR nth exported `=` field
```

This single representation gives COSL five deep unifications simultaneously:

#### A. Structs & Objects with Methods (`{ ... }`)
```lisp
Vec2 (x y) = {
  x = x
  y = y
  add (o) = Vec2(x + o.x  y + o.y)
  dot (o) = x * o.x + y * o.y
}

p1 = Vec2(3 4)
p2 = Vec2(10 20)
p1.add(p2).dot(p1)        ; => 135
keys(p1)                  ; => (x y add dot)
```

Note why `x` and `y` are re-bound as `x = x` / `y = y`: only **`=` bindings written in the block are exported as ordered fields**. Enclosing names that a method *reads* (`x` inside `dot`) are captured automatically as **upvalues** — no declaration needed — but they remain *private* and are not fields of the resulting table (see §4.1E).
When `{ ... }` ends in named bindings (no trailing anonymous `(args) = ...`), its `Fn*` (`make_ns_desc`, interned by `(shape_id, env_fn_ids)`) is compiled as the 1-arg lookup function `(k) -> at(self k)`:
- `p1.x` $\equiv$ `p1[quote(x)]` $\equiv$ **`p1(quote(x))`** $\to$ `3`!
- Because `p1` *is* a 1-arg function from field names to field values, **`quote((y x)):map(p1)` returns `(4 3)`** directly!
- Structural equality `==` works uniformly on closures: two closures with the same `Fn*` (or `is_ns` `shape_id`) and `==` environment slots are `==`.

#### B. Callable Objects (`{ ... ; (args) = ... }`)
When the **last** line inside a `{ ... }` namespace block is an anonymous `(args) = ...` closure, the compiler compiles a single `Fn*` (`compile_fn_seeded`) whose code is that trailing closure and whose environment is seeded with all the exported `=` fields in declaration order:
```lisp
Counter (value) = {
  value = value
  bump (d) = Counter(value + d)
  (x) = value + x
}

c = Counter(100).bump(25)
c.value                   ; => 125  (inspectable field!)
c(7)                      ; => 132  (directly callable!)
keys(c)                   ; => (value bump)
```

#### C. Every Ordinary Closure's Lexical Environment Is Inspectable
Even a plain lambda `(= (x) { x * step + bias })` has its captured lexical variables recorded in `Fn->shape_id` and `Fn->env_names`:
```lisp
make_stepper (step bias) = {
  (x) = x * step + bias
}
st = make_stepper(7 3)
[st(5) st.step st.bias keys(st)]   ; => [38 7 3 (step bias)]
```

The same uniformity is what gives COSL **public vs private by layout** with zero access keywords: exported `=` fields form the object's public interface, captured lexicals stay private to the methods — yet remain introspectable on the closure itself (§4.1E).

#### D. `{ ... }` Chains as Inspectable Curry & Staging Boundaries
In ML or Haskell, partially applying `f(a)(b)` produces an opaque black-box thunk. In COSL, chaining `{ ... }` stages makes every curry boundary simultaneously **callable**, **inspectable as a struct**, and a **partial-evaluation staging boundary** (precomputing stage invariants once into `env`, or dissolving all stages to 0 allocations via `VObj` when called in a loop):
```lisp
Linear (m) = {
  m = m
  (c) = {
    m = m
    c = c
    (x) = m * x + c
  }
}

ray = Linear(3)(10)
[ray.m ray.c ray(4) Linear(3)(10)(4)]   ; => [3 10 22 22]
```

#### E. Public vs Private for Free: Explicit Fields, Automatic Capture

`{ ... }` draws the object's interface boundary **by layout, with no access keywords**:

| Inside `{ ... }` | Compiled to | Visibility |
|---|---|---|
| `x = expr` (declared in the block) | Ordered `env` slot in the table's `shape_id` | **Public** — `keys(obj)`, `obj.x`, `==`, `Record`/`Has`, JIT constant-offset loads |
| Free name from the enclosing scope | Lexical upvalue (`upvalue(self, i)`) on the method closure | **Private** — readable by methods, absent from `keys(obj)`, unreachable via `obj.x`, invisible to structural types and equality |

So a method closes over `x` (`norm () = { x * x }`) with **zero boilerplate**, while *choosing to expose* `x` is the single explicit `x = x` line:

```lisp
Vec2 (x y) = {
  norm () = { (x * x) + (y * y) }        ; x,y = private upvalues
  dot (o) = { x * o.x + y * o.y }
}
Vec3 (x y z) = {
  x = x                            ; explicit export -> public field
  y = y
  z = z
  norm () = { (x * x) + (y * y) + (z * z) }
  dot (o) = { x * o.x + y * o.y + z * o.z }
}

a = Vec3(3 4 0)
b = Vec2(3 4)
[keys(a) keys(b) b.dot(a)]     ; => [(x y z norm dot) (norm dot) 25]
```

This is why there is no autobind rule: auto-exporting every referenced name would make `keys(obj)`, `shape_id`, structural `==`, and `Record`/`Has` checks depend on which methods happen to mention which names — editing a method body would silently change the object's public type. **Capture is automatic; export is explicit.**

One honest nuance from §4.1C: the privacy is at the *object/record* level, not information-theoretic. Because every method is itself a closure whose `env_names` are recorded, introspection still reaches its captures — while `obj.x` keeps the interface honest:

```lisp
keys(b)         ; => (norm dot)   ; public layout only
b.x             ; error: {norm <fn norm>} has no field 'x'
keys(b.norm)    ; => (x y)        ; captures remain inspectable on the method
b.norm.x        ; => 3
```

Public from the record's point of view, transparent to the debugger — consistent with the rest of COSL's *everything is inspectable* uniformity.


#### F. `.x`, `..` Concat/Merge, `{ ..t }` Splice & the Unified Lexical Shadow Rule

Three small rules, one model (**a closure environment is an ordered lexical scope**):

- **`.x` ≡ `x = x`** — binding sugar (valid in `{ ... }` namespace blocks and value blocks): `.x` already names the field, so the prefix `.` stands in for the whole binding — self-export an enclosing `x` as field `x` with no repeated name; in a value block it is a lexical alias. A line of only `.x` names exports each one: `Vec3 (x y z) = { .x .y .z }`.
- **`..` is binary infix concat/merge** (`a .. b`, glued `a..b`, precedence 5 like `+`/`-`): on two strings it concatenates (`"a" .. "b" == "ab"`); on two closures it merges their ordered environments (`(.. t1 t2)`), producing a `{ ... }`-style namespace closure whose layout is `t1`'s fields followed by `t2`'s.
- **`{ ..t }` splices** at block level (`..t` glued, `.. t` on its own line, or `..(expr)` for arbitrary expressions): a `{ ... }` block containing splices desugars into `{ segment } .. t .. { segment } ...`, so each segment keeps the static zero-cost closure layout and segments concatenate in order at runtime. Blocks without splices are untouched (still a single static closure). Callable objects (`{ ... ; (args) = ... }`) cannot be combined with splices (the merged result is a lookup table, not a callable).

**One meaning of `.`: a slot in an environment.** A closure's environment *is* its namespace, and a namespace is just a closure whose captures have names. So reading a field, capturing a variable and exporting a field are the same operation seen from three sides — *`x` is a slot in this environment*:

| You write | It means | In the implementation |
|---|---|---|
| `o.x` | the slot `x` of `o`'s environment | `at(o quote(x))` scans `o`'s `env_names` for `x` and reads `UPVAL(o, i)` |
| `x` used inside a closure, bound outside | capture: `x` becomes a slot of the closure's environment | `resolve_ref` kind 2: `x` joins the closure's `caps`, read as an `upvalue` |
| `.x` | the slot `x` of *this* environment, filled from the enclosing `x` | `x = x`: the captured `x` lands in a slot exported through `env_names` |

```lisp
Counter (n) = {
  .n                      ; capture n, and name the slot: a field
  next () = { Counter(n + 1) }
}
c = Counter(41).next()
c.n                       ; => 42 — reading the slot from outside
```

`o.x` asks *another* environment for `x`; `.x` means *this* environment's `x` — and when nothing here is called `x`, the environment reaches further out, to the module `x.cosl` next to this file (§4.1G): a file is one more slot visible from here. The prefix `.` is not a separate feature that happens to look like field access — it is field access, pointed at the current namespace. (One practical consequence: in the language server, "go to definition" for `o.x`, for `.x` and for a captured `x` is one query — find the binding that fills slot `x`.)

**The unified lexical shadow rule**: wherever a name is bound twice in one lexical environment — `=` statements in a block, namespace fields, or `..`-merged/`..`-spliced tables — order decides: **the last binding wins**, exactly like `=` shadowing in nested scopes. There is no override/dedupe pass: `at`/`.field` scans `env_names` from the end (and PE/JIT field folding picks the last matching slot), while `keys(obj)` still reports every slot in order (a repeated name means the later slot shadows the earlier one — the shadowed binding stays inspectable, consistent with §4.1C/E).

```lisp
Vec2 (x y) = {
  .x                           ; field x <- enclosing x
  .y
  norm () = { x * x + y * y }
}
base = {
  x = 1
  y = 2
  tag = "v1"
}
point = {
  x = 5
  ..base                         ; splice: base's fields appended after x
  y = base.y + 10              ; later y shadows earlier y
}
[keys(Vec2(3 4)) point.x point.y point.tag keys(point)]
; => [(x y norm) 1 12 "v1" (x x y tag y)]
("cosl" .. " " .. "lisp" .. "!")   ; => "cosl lisp!"
```

---


#### G. Modules: Every File Is a Namespace

A file is a module, and a module is just the namespace its file evaluates to — the same "final statement decides" rule as a `{ ... }` block:

```lisp
; vec.cosl
square (x) = { x * x }                    ; private: not in the last expression
add (a b) = { [a[1] + b[1]  a[2] + b[2]] }
dot (a b) = { a[1] * b[1] + a[2] * b[2] }
{ .add .dot }                             ; the module's value: its public fields

; main.cosl
.vec                                      ; vec = the module vec.cosl next to this file
vec.add(p q)  p:vec.dot(q)                ; its fields
.mods.vec.add(p q)                        ; or a path straight to a field: mods/vec.cosl, field add
v = import "vec"                          ; the same module, spelled as a string
import "dsl"                              ; or splice every field in here (needed for macros)
```

- **`.` is the path.** In an expression, `.a.b.c` means "the `a.b.c` visible from here": if `a` is a name bound here (this block, this file, the prelude) it is just `a.b.c`, so existing code and self-exports keep their meaning; otherwise it walks modules — `a`, then `a/b`, then `a/b/c`, with the same search as `import` — and the remaining segments are that module's fields. As a statement, `.vec` binds `vec` (`.mods.vec` binds `vec` too). One `.` serves both: a library module is just one that is visible from further away. A directory alone (`.mods`) is an error that says so; `import "name"` remains for names that aren't identifiers (`import "my-lib"`).

- **Each file has its own top-level scope.** Inside a file, nothing changes: names bind late, so functions may call each other in any order (a block can't do that, which is why a file is not literally a block), and a macro works after its definition. Files see the prelude and what they import, never their importer's names, and redefining a prelude name (`range`) stays inside the file.
- **A file's value**: if its last statement is an expression (usually `{ .a .b }`), that value — everything else stays private, like Lua's `return M`. Otherwise, the namespace of all its top-level definitions, in order.
- **`v = import "name"`** binds that value; **bare `import "name"`** defines each of its fields in the importing file. Macros only come in through the bare form: a macro must be known while code is being *read*, and `v.unless` is a field fetched at run time. A module exports what it defines, not what it imports.
- **Eager and once.** A module runs when its `import` statement runs (so its errors and side effects happen there), only once per program; importing it again gives the same value. A cycle is an error: `import cycle: a.cosl -> b.cosl -> a.cosl`.
- **Finding `name`**, like Lua's `require`: the host's loaders (`cosl_add_loader`, §12), then next to the importing file, then each directory in `COSL_PATH` (`dir1:dir2`) and `cosl_add_path`. `.cosl` may be left off. Not found: an error listing every place it looked.
- **Free at run time**: `v` is a global holding a constant namespace, so the JIT folds `v.add` to the function itself and calls it directly.

How it works: globals are one cell per symbol, and compiled code keeps the cell pointers it resolved. A module runs in a fresh *world* where every symbol's cell is the prelude's, so its code binds to its own cells; then the importer's world is restored.

## 5. Syntax Closures (`quote` Parameters) & Cedric's Device (`activity`)

### 5.1 Why `macro` Disappeared: Closures *Are* Macros

In traditional Lisps, programmers reach for `defmacro` for two completely different jobs:
1. **Zero-cost staging & inlining** (type predicates, combinators, small wrappers). In COSL, **ordinary closures + SBBV/PE + `VObj` already do this at zero runtime cost**, so types and staged combinators are just normal `=` closures (Section 6).
2. **Binding new lexical names or custom clause syntax before variable resolution** (`activity`, `choose`, `for`, `unless`).

Even for job #2, a macro is physically nothing more than **a closure from S-expressions to S-expressions** (`[HDR(FN, 0), Fn*]`, `fn->is_macro = 1`). Instead of inventing a separate `macro` keyword (or `quasiquote`/`unquote`/`splice` template sub-language), COSL writes syntax closures with the **exact same `=`**, marking unevaluated AST parameters with `quote(...)` ([cosl.c](file:///home/cedric/dev/col/cosl.c#L1515-L1578)):

```lisp
unless (quote(test) quote(body)) = {
  list quote(if) test nil body
}

each (quote(items) quote(names) quote(body)) = {
  list quote(reduce) list(quote(=) cons(quote(_) names) body) nil items
}

for (quote(name) quote(in) quote(items) quote(body)) = {
  list quote(each) items list(name) body
}
```

- **In call position** (`unless cond { ... }`), `expand_form(s, e)` invokes the closure at compile time on the unevaluated argument S-expressions and compiles the returned S-expression.
- **In value position** (`type(unless)` $\to$ `"function"`, `my_unless = unless`, or passing `unless` to a higher-order function `apply2(unless quote(x) quote(y))` $\to$ `(if x nil y)`), **it is a genuine first-class closure**!
- Syntax closures work both at top level and lexically inside any `{ ... }` block.

Multi-way **`choose`** (where each line in `choose { ... }` is `test answer...` and the final line is the fallback, turning into nested `if`s at compile time with zero runtime cost) is a 10-line helper closure + 1-line syntax closure:

```lisp
collatz (n steps) = choose {
  n == 1      steps
  n % 2 == 0  collatz(floor_divide(n 2) steps + 1)
  collatz(n * 3 + 1  steps + 1)
}
```

### 5.2 Cedric's Device (`with_words` & `activity`) — The Master Idiom of COSL

**Cedric's device** ([cosl.c](file:///home/cedric/dev/col/cosl.c#L2545-L2562)) turns *any* lexical vocabulary (`words`) into a zero-pollution, multi-block DSL in **10 lines of prelude Lisp** — using nothing but `=` and `quote`:

```lisp
%take (n l) = { if (or n <= 0 empty?(l)) { list() } { cons head(l) %take(n - 1 tail(l)) } }
%drop (n l) = { if (or n <= 0 empty?(l)) { l } { %drop n - 1 tail(l) } }
with_words (names words parts) = {
  n = length(names)
  cons list(quote(=) names cons(quote(do) append(words %drop(n parts)))) %take(n parts)
}
activity (quote(name) & quote(spec)) = {
  names = (if length(spec) == 1 list() head(spec))
  words = tail(last(spec))
  list quote(=) name quote((& quote(parts))) list(quote(with_words) list(quote(quote) names) list(quote(quote) words) quote(parts))
}
```

#### How Cedric's Device Works Step by Step (Including Multi-Block `also`!)
Suppose you write an embedded DSL using `activity`:
```lisp
activity with_counter (start) {
  step (x) = { start + x }
  double_step (x) = { 2 * step(x) }
}

with_counter 10 {
  step(5) + double_step(3)
}
```
1. `activity` expands to `with_counter (& quote(parts)) = ...`, capturing header parameter list `names = (start)` and vocabulary lines `words = ((= step ...) (= double_step ...))`.
2. Calling `with_counter 10 { step(5)+double_step(3) }` passes `parts = (10 (= (do (+ (step 5) (double_step 3)))))` (the trailing `{ ... }` block form) to `with_words`.
3. `with_words` splits `parts` at `n = length(names)`: `%take(n parts)` extracts the `n` header arguments, and `%drop(n parts)` collects **all** trailing blocks (`{ ... }` or multi-block `{ ... } also { ... }`!) inside a single lexical `=` closure:
   ```lisp
   ((= (start)
      (do
        (= step (x) (do (+ start x)))
        (= double_step (x) (do (* 2 (step x))))
        (= (do (+ (step 5) (double_step 3))))))
    10)
   ```
   When called with `also` (`html_card wf "Goblin" { emit_css("h1" "green") } also { emit_h1() }`), `%drop(2 parts)` places **every** brace block inside the same `words` scope so all phases share the activity's private vocabulary and parameters!
4. **Why it is completely leak-free**: `step` and `double_step` exist *only* inside that closure's lexical scope — zero global variables, zero dynamic-scope mutation, and 100% composable when nested (or even defined locally inside another function!).
5. **Why it runs at bare-metal speed in the BBVBT JIT**:
   - The outer `((= (start) ...) 10)` call has a statically known `Fn*`, so the JIT stitcher **inlines it unconditionally**.
   - `step` and `double_step` become unescaped virtual closures (`VObj`), so **0 bytes are allocated on the heap**.
   - `step(5)+double_step(3)` constant-folds or reduces directly to raw `add` / `imul` machine instructions in registers!

---

## 6. Homoiconic Typing: Types Are Ordinary Closures, Elided by SBBV + PE

In COSL, types do **not** require a parallel static type language, a separate AST pass, `deftype` macros, or type-erasure annotations. Because **closures are all you need**, a type `T` is literally an **ordinary 1-argument predicate closure** `(= (v) { ... })` returning a boolean!

### 6.1 Zero-Syntax, First-Class Closure Typing

Every mainstream typed language bolts on a dedicated type-annotation grammar (`a: Integer`, `a :: Integer`) with a separate type parser that cannot be passed to ordinary higher-order functions at runtime.

COSL adds **zero** reader rules for types, and **zero** macros for base types or type combinators. Under the 1-bit Glue Rule, **`Integer(a)` is literally `(Integer a)`**:
- **As a first-class value**, `Integer`, `Pos`, `Maybe(String)`, `Vec2T`, and `Point2D` are ordinary closures — pass them directly to higher-order functions:
  `filter(Integer items)`, `filter(Pos items)`, `filter(Maybe(String) items)`, `map(Point2D objs)`!
- **Defining a named type is just `=`** (no `deftype` keyword needed!):
  `Pos = And(Integer (= (n) { n>0 }))`
- **Single evaluation comes for free**: because `Integer`, `Pos`, `Maybe(String)`, `Vec2T`, and `Point2D` are ordinary closures, `Maybe(String)(io.read_line(f))` evaluates `io.read_line(f)` **exactly once**.
- **In `choose`**, `Vec2T(v)` and `Point2D(v)` are ordinary pattern-match branch guards.
- **In parameter lists**, `f (Integer(a) Maybe(String name)) = ...` (or `Maybe(String)(name)`) sees `(Integer a)` and `(Maybe String name)` and desugars them directly to `a = the(Integer a)` and `name = the(Maybe(String) name)` at function entry!

### 6.2 Prelude Type Closures, Exact `Record`, Open `Has`, & `the` ([cosl.c](file:///home/cedric/dev/col/cosl.c#L2139-L2192))

| Form | Closure Definition / Meaning |
|---|---|
| **Base type closures** | `Any`, `Nil`, `Integer`, `Float`, `Number`, `Boolean`, `String`, `Symbol`, `List`, `Vector`, `Sequence` (`or List(v) Vector(v)`), `Function`, `File`, `Pointer` $\to$ 1-arg closures `= Integer (v) { type(v)=="number" }`. *(All sequence operations — `empty?`, `head`, `tail`, `length`, `xs[i]`, `last`, `but_last`, `append`, `reverse`, `reduce`, `map`, `filter`, `each`, `for` — work seamlessly on both `List` and `Vector`, preserving container kind and specializing to zero-dispatch loops via SBBV!)* |
| **`Maybe(T)`** | Staged closure returning `(= (v) { or v==nil T(v) })`. |
| **`Or(A B)` / `And(A B)`** | Staged union & intersection/refinement closures returning `(= (v) { or/and A(v) B(v) })` (`B` can be any refinement closure `(= (n) { n>0 })`). |
| **`Shape(ks)`** | Staged closure returning `(= (v) { and Function(v) keys(v)==ks })`. |
| **`Record(T1(f1) ...)`** | Returns a first-class **exact** structural type closure checking `Function(v)`, exact ordered layout `keys(v) == keys(spec)`, and each field `T1(v.f1)` (also accepts a `{ ... }` namespace block of field types). |
| **`Has(T1(f1) ...)`** | Returns a first-class **open duck-typed** structural closure checking `Function(v)` and that `v` has at least each required field `f1` satisfying `T1(v.f1)` — extra fields/methods in any order are accepted! |
| **`the(T expr)`** | Syntax closure (`the (quote(T) quote(expr)) = ...`) that evaluates `expr` once; returns its value if `T(v)` holds, or halts via `fail("type error: expected T, got " v)` with exact `file:line` and stack trace. |
| **`f (Integer(a) Maybe(String b)) = ...`** | Typed `=` parameters: any `(T param)` or `(C A param)` in a parameter list desugars to `param = the(T param)` at function entry. |

```lisp
Pos = And(Integer (= (n) n > 0))
NumOrStr = Or(Integer String)
Vec2T = Record(Integer(x) Integer(y) Function(add) Function(dot))   ; exact layout
Point2D = Has(Integer(x) Integer(y))                      ; open duck type!

[-2 0 4 "x" 9]:filter(Pos)                           ; => [4 9]
[Vec2(3 4) Vec3(3 4 5) "nope"]:filter(Point2D)       ; => [{x 3 y 4 ...} {x 3 y 4 z 5 ...}]

typed_add (Integer(a) Pos(b)) = the(Integer a + b)
typed_dot (Vec2T(u) Vec2T(v)) = the(Integer u.dot(v))
typed_manhattan (Point2D(p)) = the(Integer p.x + p.y)
```

> [!IMPORTANT]
> **`the` and Tail Calls**: Because `the(Integer recur(...))` must check the returned value *after* `recur(...)` finishes, wrapping a recursive tail call in `the(...)` makes it a non-tail call. Place `the(...)` on the base-case exit value (`if i>n { the(Integer acc) } else { recur(...) }`), which keeps the loop tail-recursive *and* lets SBBV elide the exit check to 0 instructions!

### 6.3 Why OOP and Structural Typing (`Record` + `Has`) Work Together Seamlessly

In almost every other language, **OOP** and **structural typing** fight each other:
- **Nominal OOP** (C++, Java, Rust traits) gets fixed-offset C-struct memory layout and static method devirtualization, *but* forces rigid class hierarchies, nominal tags, and explicit `implements` / `impl Trait for Type` ceremony.
- **Structural / duck typing** (TypeScript, Python, Go interfaces) lets any value with matching fields/methods satisfy a type without ceremony, *but* pays at runtime with hash tables, fat interface pointers, or polymorphic property caches.

In COSL, both fall out of **one single physical representation** — ordered `{ ... }` closures `(Fn*, env)`:

1. **Both Exact (`Record`) and Open Duck-Typed (`Has`) at the Language Level**:
   An object has no `class` tag and no inheritance tree. Use `Record(Integer(x) Integer(y) Function(add) Function(dot))` when you want exact layout equivalence, or `Has(Integer(x) Integer(y))` when any object carrying `x` and `y` (such as a `Vec2` *or* a `Vec3` with extra fields and methods) should be accepted Go/TypeScript-style without nominal `implements` declarations! Under the hood, even the schema passed to `%record` / `%has` is itself a `{ ... }` closure `{x: Integer, y: Integer}`.
2. **Nominally Fast at the Machine Level (Fixed C-Struct Offsets + Devirtualization)**:
   Every closure's `Fn*` interns its ordered field list (`shape_id` / `keys_list`) and records the exact `Fn` IDs of its method closures (`env_fn_ids`). When SBBV versions a function entry or loop header on `F_FN(fn_id)`:
   - Constant-list recursion in `%fields-ok`, `%has-key`, and `%has-fields` unrolls completely during Partial Evaluation over the constant `keys(spec)` and `keys(v)` lists, folding both `Record` and `Has` checks to **`true` (`0` machine instructions)**!
   - Field projection `u.x` resolves to a constant C-struct slot offset (`UPVAL(u, idx)`), or a raw CPU register when virtualized by `VObj`.
   - OOP method dispatch `u.dot(v)` resolves `dot`'s exact `Fn` ID from `env_fn_ids`, devirtualizes, and inlines the method body straight into the caller!

### 6.4 How SBBV + PE Turn Runtime Type Closures Into Zero-Cost Static Types (and Faster Code!)

In the JIT ([jit.h](file:///home/cedric/dev/col/jit.h)), homoiconic type closures interact with SBBV and Partial Evaluation in two ways:

1. **Complete Zero-Instruction Elision When Proven by SBBV or `VObj`**:
   - At every function entry (`cut 0`) and loop header, SBBV versions live slots by their `SlotFact` (`F_INT`, `F_VEC`, `F_STR`, `F_FN` + exact `fn_id`, etc.).
   - Inside PE, calls to `Integer`, `Pos`, `Maybe(String)`, `Vec2T` (`Record`), and `Point2D` (`Has`) inline directly; `type(v)` and `keys(v)` constant-fold; constant-list field loops unroll strictly by decreasing list length; and `if true v fail(...)` folds directly to `v`!
   - Result: parameter checks `Vector(items)`, `Integer(i)`, return checks `the(Integer acc)`, exact `Record` checks `the(Vec2T ...)`, and open `Has` checks `the(Point2D ...)` compile to **zero machine instructions**.
2. **Active Fact Refinement When Reading Untyped (`F_ANY`) Data**:
   - When `v` comes from an untyped container (`x = the(Integer items[i])`, where `items[i]` has fact `F_ANY`), inlining `Integer(v)` lowers `(== (type v) "number")` to the 1-instruction tag test `(%type? v F_INT)` (`st_br_not_int`), marks the `fail(...)` branch as diverging (`_Noreturn`), and calls `pe_refine` to narrow `v` to **`F_INT`** on the surviving path!
   - Result: writing `the(Integer items[i])` **makes downstream arithmetic faster** than untyped code — one tag check at the load unlocks completely unchecked `imul` / `add` stencils for every downstream use of `x`!

#### Verified `--loops` Proof ([tests/test.cosl](file:///home/cedric/dev/col/tests/test.cosl#L621-L629))

Source COSL loop with **7 closure type checks per iteration** (`Vector`, `Integer`, `Integer`, `Integer`, `the(Integer acc)`, exact 4-field `Record` `Vec2T`, and open duck-typed `Has` `Point2D`):
```lisp
typed_hot_loop (Vector(items) Integer(i) Integer(n) Integer(acc)) = {
  if i > n {
    the(Integer acc)
  } else {
    x = the(Integer items[i])
    v = the(Point2D the(Vec2T Vec2(x i)))
    typed_hot_loop items i + 1 n acc + ((x * 3) + v.y)
  }
}
```
Actual fused loop emitted by `./cosl --loops`:
```lisp
; tests/test.cosl:621: a loop through 9 versions, items is a vector, i is a number, n is a number, acc is a number
typed_hot_loop_loop (items i n acc) = {
  if (> i n) {
    acc
  } {
    v5 = (at items i)
    v9 = {
      if (== (type v5) "number") {
        v5
      } {
        (fail "type error: expected Int, got " v5)
      }
    }
    again items (+ i 1) n (+ acc (+ (* v9 3) i))
  }
}
```
Every known closure check (`Vector(items)`, `Integer(i)`, `Integer(n)`, `Integer(acc)`, `the(Integer acc)`) and the entire `Vec2(x i)` allocation + `Vec2T` (`Record`) + `Point2D` (`Has`) checks + `v.y` projection vanished completely, leaving **only** the single necessary tag guard on `at items i` and raw register arithmetic `(+ acc (+ (* v9 3) i))`.

---

## 7. Built-In Primitives & Standard Prelude Reference

### 7.1 Built-In Primitives (59 Total + 7 Internal `%` Forms)

| Category | Primitives | Behavior & JIT Specialization |
|---|---|---|
| **Arithmetic & Numeric Conversion** | `+`, `-`, `*`, `/`, `floor_divide`, `%`, `float`, `integer`, `square_root` | Two hardware numeric primitives with **explicit conversion** (no implicit `Integer`/`Float` mixing!): exact 63-bit signed wrapping `Integer` (`addq`/`subq`/`imulq` + inline floor `idivq`) and IEEE-754 `Float` (`f64`, unboxed in `xmm0..xmm7` `addsd`/`subsd`/`mulsd`/`divsd`/`sqrtsd`). `/` is **naturally floaty** (`Integer / Integer -> Float`, `Float / Float -> Float`); `floor_divide` and `%` perform integer floor division/modulo (`floor_divide(-17 5) = -4`, `-17 % 5 = 3`). `float(x)` converts `Integer -> Float`; `integer(x)` truncates finite in-range `Float -> Integer`; `square_root(x)` computes `sqrtsd` on `Float`. Float literals support decimal and scientific notation (`3.14`, `-0.5`, `1e5`, `2.5e-3`). |
| **Comparison & Logic** | `<`, `<=`, `>`, `>=`, `==`, `!=`, `not` | `<..>=` compare two `Integer`s, two `Float`s (`ucomisd`, IEEE-754 NaN-safe), or two `String`s (strict, no silent int/float mixing). `==` / `!=` perform deep structural equality across immediates, floats (`1 == 1.0` is `false`, `nan == nan` is `false`), pointers, strings, lists, vectors, and closures/structs. Only `nil` and `false` are falsy. |
| **Cons Lists** | `list`, `cons`, `head`, `tail`, `empty?` | Immutable linked `PAIR` lists (`()` is empty list; `head(()) = nil`, `tail(()) = ()`). Virtualized by `VObj` when non-escaping. |
| **Fat-Slice & Packed Vectors** | `vector` (`[...]`), `grow`, `vector_of`, `vector_zeros` | 1-word persistent fat-slice arrays (`[]` = `EMPTY_VEC`) unified with **packed C-layout arrays** (`any`, `f64`, `i64`, `i32`, `u8`) via the 4 sub-kind bits (`7..4`) of `HDR(VEC, n)`. `vector_of(quote(f64) ...)` / `vector_zeros(quote(u8) n)` allocate contiguous unboxed arrays right on `a`/`b` (`0` `FLT` boxing, `0` `tidy` element scanning, `0` `malloc`/`free`). `grow(vector item)` bumps in $O(1)$ at the tip of `a`/`b` (with dedicated unboxed `st_grow_f64_a/b` for `f64`), keeping older slices immutable. |
| **Sequences & Namespaces** | `length`, `empty?`, `at` (`v[i]`, `o[k]`), `slice` | `length` works on `vector` (2-instruction shift, 0 loads!), `string` ($O(1)$ header load), and `list` ($O(n)$); `empty?` works on lists, vectors, and strings. `at` is the one access: `at(seq i)` / `seq[i]` is a **1-based** position in a list, vector or string, and `at(o k)` / `o[k]` is the field named by symbol `k` of a namespace (`o.x` is `o[quote(x)]`; a key computed at run time, `o[k]`, works the same way). Positions (a string element is returned as its **byte value**, an `Integer`, via `%string-at`/`st_str_at`), returning `nil` if out of bounds (`i < 1` or `i > length`). `slice(seq start length)` copies a 1-based sub-range from a string, vector (preserving the packed sub-kind), or list; positions are clamped and a non-positive length yields an empty slice. When used in float math (`acc + v[i]`), PE fuses `at` into `st_vec_at_f64` (`movsd` straight into `xmm`, `0` boxing!). |
| **Closures / Structs** | `keys` (fields via `at` / `o.k`) | A field access with a constant name (`o.x`, `o[quote(x)]`) folds to a virtual register or a 1-instruction `UPVAL` load in PE. `keys(closure)` returns the prebuilt permanent symbol list in $O(1)$ (0 allocations). |
| **Strings, Symbols & Errors** | `string`, `slice`, `find`, `string_from_bytes`, `symbol`, `type`, `fail` | `string(a b ...)` formats values to a string; `slice(s start length)` copies a substring; `find(s sub [start])` returns the 1-based index of the first `sub` at or after `start` (default 1), or `nil` (`memmem`, no per-byte loop); `string_from_bytes(v)` is the inverse of `bytes`: it turns a packed `u8` vector into a string, so any byte sequence (UTF-8, binary protocols) can be built; `symbol(s)` interns a non-empty string; `type(v)` returns `"number"`, `"float"`, `"ptr"`, `"nil"`, `"boolean"`, `"list"`, `"string"`, `"function"`, `"symbol"`, `"file"`, or `"vector"`; `fail(a b ...)` aborts with formatted error message, exact `file:line`, stack trace, and `defer` cleanup. |
| **Metatracing** | `promote` | `promote(x)` creates a JIT cut point specializing downstream execution on the runtime constant value of `x` (*Green fact*, `MAX_PROMOTE_VERSIONS = 4096`, stitched into inline PIC `if` guards during Tarjan loop fusion!). |
| **Zero-`libffi` C FFI** | internal `%c_open`, `%c_function` → `ffi.open` / `ffi.function` + `extern` | `ffi.open(path)` calls `dlopen` (`nil` = current process / `libc`) and returns an opaque `ptr`. `ffi.function(lib "sym" quote(ret) quote((args...)))` (or `extern lib sym (args...) ret`) resolves `dlsym` and returns a **first-class COSL closure** (`FN`). Supports `void`, `i32`, `i64`, `f64`, `cstr` (zero-copy `STR` / `NULL` $\leftrightarrow$ `nil`), and `ptr` (opaque `void*`, `NULL` $\leftrightarrow$ `nil`, **or zero-copy packed `Vector` straight off `a`/`b` without `malloc`/`free`!**), up to 6 GPR + 8 XMM SysV arguments. Hot JIT loops inline the FFI stencil directly with `movabsq $addr, %rax; callq *%rax` (~6 ns/call, 0 boxing!). |
| **Actors, Tasks, Channels & Timers** | `actor`, `become`, `join`, `await`, `spawn`, `self`, `channel`, `receive`, `select`, `sleep` | `actor(fn)` creates an OS-threaded actor closure handle; `a(msg)` enqueues; `become(next_fn)` is the tail state transition; `spawn(thunk)` schedules a worker-pool stackful task closure handle; `await(x)` / `join(a)` wait for task, promise or actor completion (idempotent; failures return `nil` + `last_error()`); `channel()` makes an unbounded FIFO closure (send by calling it), `receive(ch)` pops or parks; `select(waitables...)` returns `[winner value]`; `sleep(ms)` parks the task on the timer wheel; `self()` returns the current actor/task handle. See §10 and §14. |
| **Concatenation & Merge** | `..` | Binary concat/merge (§4.1F): two `String`s concatenate; two closures merge their ordered `env` slots into an interned namespace closure (`make_ns_desc`), preserving order with lexical shadowing (last binding wins). Usable as infix `a .. b`, via `:` piping, and across interpreter/JIT/threaded paths. |
| **Data (`load_string`/`show`, no JSON)** | `load_string`, `load_strings`, `show` | `load_string(s)` loads one datum from the S-expression data syntax (strings quoted/escaped, `\|quoted\|` symbols, numbers/`nan`/`inf`, lists `( )`, vectors `[ ]`, `;` comments); `load_strings(s)` loads all datums into a list; `show(v ...)` writes values back as readable data, space-separated. Round-trips every data value — no intermediary object notation needed (see §7.3). |
| **I/O: Fds & Byte Streams** | `open`, `close`, `read`, `read_all`, `write`, `seek`, `file_info`, `read_directory`, `last_error`, `pipe` | Unix/Plan 9-style fd table (`(idx << 4) \| 4` immediate) with preopened slots `0`/`1`/`2` exposed as `io.stdin`/`io.stdout`/`io.stderr` and virtual `/dev/null`, `/dev/zero`, `/dev/cons`, `/dev/stdin\|stdout\|stderr`. `read(fd n)` / `read_all(fd)` return length-aware byte `STR`s (`""` = EOF, `nil` = error + `last_error()` string); `write(fd data)` accepts a `STR` or packed `u8` `Vector` zero-copy and returns bytes written; `open(path mode)` supports `r`, `w`, `a`, `rw`, `w+`, `a+` (optional `b` accepted) and opens non-blocking (`O_NONBLOCK`); `pipe()` returns `[read_fd write_fd]` of a non-blocking OS pipe; inside a task `read`/`write`/`io.read_line` transparently park on `EAGAIN` via the fd poller; `seek(fd off quote(set\|cur\|end))`; `file_info(path)` returns a `{name size dir?}` closure table; `read_directory(path)` returns a sorted name list; errors are Plan 9-style strings exposed by `last_error()` (cleared by the next I/O call). See §13 and §14.2. |

### 7.2 Standard Prelude ([cosl.c](file:///home/cedric/dev/col/cosl.c#L2525-L2630))

- **List & packed vector combinators**: `reduce(f acc l)`, `map(f l)`, `filter(f l)`, `reverse(l)`, `append(& ls)`, `range(a b)` (inclusive `a..b`), `last(l)`, `but_last(l)`, `f64_vector(& xs)`, `i64_vector(& xs)`, `i32_vector(& xs)`, `u8_vector(& xs)`.
- **String & console helpers (pure COSL)**: `bytes(s)` (string → packed `u8` vec via `s[i]` + `grow`), `replace(s old new)` (via `slice` + `..`), `print(v ...)` and `print_error(v ...)` (space-separated values + `\n` to stdout/stderr via `string` + `io.write_all`).
- **Control, DSL & FFI syntax closures (`quote` params)**: `unless`, `each`, `for`, `choose`, `with_words`, `activity`, `extern` (`extern libm sin (f64) f64`).
- **Homoiconic type closures**: `Any`, `Nil`, `Integer`, `Float`, `Number`, `Boolean`, `String`, `Symbol`, `List`, `Vector`, `Function`, `File`, `Pointer`, `Maybe`, `Or`, `And`, `Shape`, `Record`, `Has`, `the`.
- **Case convention**: lowercase for values, functions, and namespace tables (`io`, `ffi`, `load_string`); **capitalized for checked types and constructors** (`Integer`, `Float`, `Sequence`, `Record`, `Has`, `Maybe`, `Pos`, `Vec2`, `Point2D`). Generics are free — `Maybe(String)` is just a closure call.
- **Namespace `io`**: closure table `{ stdin stdout stderr read_line read_lines read_file write_file append_file write_all write_to with_file }` — `f:io.read_line()`, `path:io.read_file()`, `io.write_to(f "line-" 2 "\n")` (lowercase namespace name, pipes through `:`).
- **Namespace `ffi`**: closure table `{ open fn }` — `ffi.open(lib)` and `ffi.function(lib sym quote(ret) quote((args...)))` (`extern` syntax stays flat and expands to internal `%c_function`).
- **Console globals**: `print(v ...)`, `print_error(v ...)` (plain functions, not a namespace).
- **Concurrency prelude**: `promise()` — a 1-shot identity actor closure (`p(v)` resolves, `await(p)` / `join(p)` returns `v`); `spawn`, `await`, `channel`, `receive`, `select`, `sleep` are core primitives (§7.1, §14).

### 7.3 Data Without JSON: `load_string` / `load_strings` / `show`

Lisp has no need for a separate object notation: **S-expressions already are the data syntax**, so `load_string`/`load_strings`/`show` need no second parser, no schema and no dependency — the same parenthesized trees you write in code are the wire/format data:

```lisp
load_string("(1 \"two\" sym [3 4.5] ())")   ; => (1 "two" sym [3 4.5] ())
load_string("|a b|")                        ; => symbol named "a b"
load_strings("; config\n port 8080\n host \"localhost\"")   ; => (port 8080 host "localhost")
show((list 1 "two" (symbol "a b") [3 4.5] quote(())))   ; => "(1 \"two\" |a b| [3 4.5] ())"
[1 2 3]:show()                          ; => "[1 2 3]"   (universal `:` piping works too)
```

- **The data grammar** (`;` line comments allowed): `datum := "(" datum* ")" | "[" datum* "]" | "string" | |symbol| | number | atom`. Atoms are `nil`/`true`/`false`, integers, floats (including `nan`/`inf`/`-inf`), or symbols. Strings use the same `\n \t \r \" \\` escapes as COSL source. Symbols that look numeric/reserved or contain whitespace/delimiters round-trip via `|pipe|` quoting (`\|` and `\\` escapes inside).
- **`show` is the readable twin of `string`/`print`**: `string` prints top-level strings raw for humans; `show` always quotes/escapes strings and pipe-quotes awkward symbols, so `load_string(show(x)) == x` and `show(load_string(s))` is canonical for every data value (integers, floats, strings, symbols, `nil`/`true`/`false`, lists, vectors — packed `f64`/`i64`/`i32`/`u8` vectors included, since equality is element-wise). Functions, files and ptrs are not data: `show` fails with `show: cannot serialize <type>`.
- **Zero GC trade-off**: parsed pairs, strings, floats and interned symbols live in the permanent arena (like `symbol`), so `load_string` results are immutable values that survive arbitrarily; repeated `load_string` in a hot loop grows the arena (no collector) — parse once into globals/`{ ... }` tables, or parse around the boundary instead of per iteration. `load_string`/`show` are ordinary primitives, so they work through `:`, `map`/`reduce`, the interpreter, and JIT-compiled/fused loops alike.

---

## 8. Memory Architecture: Dual Stacks (`a` & `b`) + Fat-Slice `grow` (Zero GC)

### 8.1 Single-Word 64-Bit Tagged Value `V`

Every COSL value fits in **one 64-bit register** (`typedef uint64_t V`) with zero NaN-boxing tricks:

```
Bit pattern (low bits)    Meaning
----------------------    ---------------------------------------------------------------
...xxxx1  (bit 0 == 1)    63-bit signed integer: (n << 1) | 1
...xx010  (low 3 == 2)    Immediates: nil (2), false (10), true (18), () EMPTY (26)
...x0100  (low 4 == 4)    Open file handle: (file_idx << 4) | 4
...x1100  (low 4 == 12)   Fat-slice vector: (len_30b << 34) | (arena_word_off_30b << 4) | 12
...xx110  (low 3 == 6)    Internal ANF IR slot variable: (slot_id << 3) | 6
...xx000  (low 3 == 0)    8-byte-aligned pointer into perm, stack_a, or stack_b
```

Heap objects start with a 64-bit header `HDR(kind, length) = (length << 8) | (kind << 1) | 1` (low bit `1` so `move_obj` can distinguish an unforwarded header from an 8B-aligned forwarding pointer during `promote_ab` / `tidy`!):
- `PAIR (0)`: `[HDR(PAIR, line), head, tail]` (3 words; reader line number stored for free in `HDR`!)
- `STR  (1)`: `[HDR(STR, byte_len), utf8_bytes_nul_padded...]`
- `FN   (2)`: `[HDR(FN, ncaps), Fn*, env_0 .. env_{ncaps-1}]`
- `SYM  (3)`: permanent interned symbol in `perm`
- `VEC  (4)`: `[HDR_EX(VEC, sub, backing_len), raw_or_tagged_data...]` referenced via fat-slice tag `12`; bits `7..4` select element layout (`0 = any V`, `1 = f64`, `2 = i64`, `3 = i32`, `4 = u8`; empty typed vectors encode `sub` in bits `7..4` with `length = 0` at 0 heap cost!)
- `FLT  (5)`: `[HDR(FLT, 0), f64_bits]` (2-word immutable IEEE-754 `double` box used *only* at polymorphic `F_ANY` boundaries; inside SBBV/PE JIT versions, `F_FLT` values live **100% unboxed** in `xmm0..xmm7` / raw `fp[slot]` with zero heap allocation!)
- `PTR  (6)`: `[HDR(PTR, 0), raw_c_ptr]` (2-word opaque C `void*` handle for FFI; `NULL` maps to `nil`)

### 8.2 Dual Stacks (`a` Scratch, `b` Result) & *"Stacks on Stacks"* `grow`

COSL reserves a single 8 GB `MAP_NORESERVE` virtual arena (costing physical RAM only for touched pages, guarded by `PROT_NONE` redzones):

```mermaid
flowchart LR
  subgraph Arena["8 GB MAP_NORESERVE Unified Arena (30-bit word offsets)"]
    PERM["0..256 MB: shared perm\n(symbols, code ASTs, top-level globals, actor send closures)"]
    STKA["256..1280 MB: main stack_a\n(scratch bump pointer a)"]
    STKB["1280..2304 MB: main stack_b\n(result bump pointer b)"]
    POOL["2336..8192 MB: 128 ActorSlots (44 MB each)\n(perm + state_bank[0/1] + stack_a + stack_b)"]
  end
```

1. **Destination-Driven Compilation (`ON_A`, `ON_B`, `RETURN`)**:
   - Intermediate expressions evaluate `ON_A` (allocating on `a`).
   - Tail/escaping expressions allocate directly `ON_B` (`cons-b`, `vector-b`, `closure-b`, `grow-b`), or copy live graphs from `[fp[BASE] .. a)` to `b` via `promote-ab` if they came from a local variable or `head`/`at`/`get`.
   - Returning from any function resets `a = fp[SA]` in **one instruction** (validated under `-DPOISON`, which overwrites dead `[fp[SA] .. a)` words with `0xdeaddeaddeaddea8` on every single return and scope close!).
2. **Role-Swapping Scopes (*"Stacks on Stacks"*)**:
   When a non-tail call (`sw = 1`) or multi-statement `{ ... }` block runs `ON_A`, the VM **swaps `a` and `b`**! The inner computation uses the outer `b` tip as its scratch `a`, writes its surviving result onto the outer `a` tip, and restores the outer `b` tip on exit — so arbitrarily deep scratch churn vanishes in $O(1)$ without moving the outer spine.
3. **Referentially Transparent $O(1)$ `grow(vector item)` Across Role Swaps (Dynamic Goose Property)**:
   Because a `vector` value encodes **both** its own slice length (`bits 63..34`) and its backing arena offset (`bits 33..4`), `st_grow_a` / `st_grow_b` checks in ~10 inline instructions whether `p[0] == HDR(VEC, n)` and `vector` sits at the tip of **`a` (`p + 1 + n == a`) OR `b` (`p + 1 + n == b`**, when `item` is not in scratch `[fp[BASE]..a)`):
   - **Yes (linear tip growth — even across `sw = 1` helper calls!)**: when a caller passes a growing vector sitting at the tip of `outer a` into a helper (`sw = 1`), the role swap places that vector alone at the tip of `inner b` while `inner a` absorbs all scratch allocations. `st_grow_a` bumps `*b++ = item` directly in place on `inner b` (0 copies on entry, 0 copies on `promote-ab` return!), while older slices `v_old` keep length `n` in their own 64-bit value!
   - **No (branched off an older slice)**: copy the `n` elements once to the current stack tip as a fresh `n + 1` backing spine, leaving the older branch 100% immutable!

---

## 9. The 2-File BBVBT JIT Architecture ([cosl.c](file:///home/cedric/dev/col/cosl.c) + [jit.h](file:///home/cedric/dev/col/jit.h))

COSL strictly separates every compiler concern across a **single homoiconic S-expression IR**:

1. **ANF Lowering + Exact Lexical `Cut` Liveness ([cosl.c](file:///home/cedric/dev/col/cosl.c#L1035-L1500))**:
   Lowers surface Lisp to ANF S-expressions (`=`, `if`, `%let-call`, `%tail-call`, `%promote`, `%jump`, `%return`) and computes exact free-slot liveness (`Cut.live[]`) at function entry (`cut 0`), call return continuations, `if` joins, and `promote` cuts.
2. **SBBV (`KeyFacts` Basic Block Versioning, [jit.h](file:///home/cedric/dev/col/jit.h#L155-L275))**:
   Versions `(Fn*, cut_point)` by runtime `SlotFact`s (`F_ANY`, `F_INT`, `F_NIL`, `F_BOOL`, `F_LIST`, `F_FULL`, `F_NONE`, `F_STR`, `F_FN` + exact `Fn` ID, `F_VEC`, `F_FLT`, alias equivalence `same_idx`, and `promoted` Green constants), with `MAX_VERSIONS = 256` (`MAX_PROMOTE_VERSIONS = 4096` at `promote` cuts).
3. **Stitcher + Partial Evaluator + `VObj` + Tarjan SCC Loop Fusion ([jit.h](file:///home/cedric/dev/col/jit.h#L400-L1950))**:
   - **Stitcher stays 100% ignorant of expression semantics**: it only Beta-reduces known `F_FN` calls and tail edges across the live version graph (found via Tarjan SCC when any counter/side-exit crosses `--hot`, default `300`), handing the stitched ANF tree to the **exact same PE walk**.
   - **PE & `VObj` Virtualization**: folds constants, eliminates redundant type guards, devirtualizes method `Fn` IDs via `env_fn_ids`, keeps `F_FLT` values unboxed in XMM slots across loops, known calls, and known returns (`st_ret_known_f` passes `f0` directly in `xmm0`), and keeps `cons`, `vector`, and `closure` (`{ ... }` structs + lambdas!) completely unmaterialized in virtual `VObj` descriptors unless they escape to memory or a cold exit.
   - **Inline caches are lazy versions**: a call whose function is only known at run time (a closure passed in, captured, or returned: Church numerals, combinators, `map(f)`) goes through its call site's inline cache (`CallIC`, stencil `st_call_ic`). The cache starts empty; its miss exits once, and the exit adds an entry for the function it found: the call compiled with that function known, into the version keyed on what the site knows statically (so it is right for every later call), exactly as BBV builds any block lazily the first time it is needed. Up to `CALL_IC_WAYS = 4` functions per site; beyond that the site is megamorphic and keeps exiting.
   - **Metatracing**: when `fuse_hot_loop` hits a `promote(x)` cut inside a hot SCC, it stitches observed Green target versions inline as guarded `if (x == K)` dispatch branches, compiling guest bytecode interpreters written in COSL straight into fused native trace loops!
4. **Strictly Post-PE 2-Bank Register Allocation ([jit.h](file:///home/cedric/dev/col/jit.h#L1545-L1660))**:
   Only *after* PE, dead-binding elimination (`prune_ast`), and loop fusion finish does linear-scan register allocation assign SSA-like ANF slots across **two independent hardware banks** maximizing all 19 indirect-`musttail`-safe x86-64 `preserve_none` registers:
   - **11 GPRs**: 4 VM spine (`S, fp, a, b`) + 5 persistent GPR homes (`r0..r4`) + 2 GPR shuttles (`x, y`), leaving `rax` free for indirect `musttail` return dispatch (`jmp *%rax`).
   - **8 XMMs**: 6 persistent IEEE-754 `double` homes (`f0..f5`) + 2 XMM shuttles (`fx, fy`), preserved across slow calls for free by `preserve_all` on `H_RT`.
   Spilled GPR entries occupy `fp[0 .. ng_spill-1]` (scanned by `tidy`) and spilled float entries occupy `fp[ng_spill ..]` (never scanned as pointers); parallel moves (`again` / calls / returns) break cycles cleanly via `S->stage` across both banks.
5. **3-Category Unified 1:1 Dual-Mode & WebAssembly Stencil Backend ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) $\to$ `1,458` stencils)**:
   Every stencil definition compiles simultaneously into **native x86-64 Copy-and-Patch bytes**, **zero-`PROT_EXEC` `preserve_none` + `musttail` threaded C11 handlers (`--threaded` for iOS/AArch64/W^X)**, and a **single-function WebAssembly `br_table` SSA dispatcher (`cosl.wasm`, `359 KB`)**, split into **3 orthogonal categories**:
   - **Category 1 (Unchecked raw kernels, 2-bank data moves & direct SysV FFI)**: branchless integer ALU (wrapping 63-bit `addq`/`subq`/`imulq` and inline floor `idivq`), unboxed XMM float ALU (`addsd`/`subsd`/`mulsd`/`divsd`/`sqrtsd`, `cvtsi2sd`, range-checked `cvttsd2si`, `box`/`unbox`), direct patched SysV FFI call stencils (`st_ffi_d_d`, `st_ffi_d_dd`, `st_ffi_i*_i*`, and 2 general 14-arg `st_ffi_call_i/d` stencils where `S, fp, a, b` = `r12..r15` are SysV callee-saved for free!), raw `head`/`tail`/`upvalue`/`vector` loads, inline `cons`/`grow` bump allocations.
   - **Category 2 (Guards & conditional branches)**: emitted *only* when a type or comparison is not statically proven by SBBV or PE (including `ucomisd` NaN-safe float branches and `st_br_not_flt`); deoptimizing guards jump out-of-line to the cold exit zone.
   - **Category 3 (Control, calls, PIC returns, plain `tidy`)**: direct patched `jmp`/`call` transfers, 11-way return-fact PIC rows (with unboxed `f0` fast return `st_ret_known_f`), and hotness counters.

---

## 10. Zero-GC Multi-Threaded Closure Actors (`Thread` $\times$ `Vm` State Space)

Concurrency in COSL introduces **zero new value types and zero garbage collection**: **an actor *is* an ordinary COSL closure running on its own `(pthread, Vm)` + per-thread BBVBT JIT state space**.

### 10.1 Actor Primitives, Task `await` & Prelude One-Liners

| Form | Semantics |
|---|---|
| `a = actor(init_fn)` | Spawns a detached OS `pthread` with its own isolated `Vm`, dual `a`/`b` stacks, and thread-local BBVBT JIT (`_Thread_local`), initialized with closure `init_fn`, and returns an ordinary first-class COSL `FN` send-closure (`type(a) == "function"`, `Function(a) == true`). |
| `a(x y ...)` | Calling an actor closure packs `(x y ...)` into an immutable `MsgSlab`, enqueues it onto `a`'s MPSC mailbox, wakes `a`'s thread, and returns `a` itself for clean chaining (`a(msg1)(msg2)`). |
| `become(next_fn)` | Inside an actor message turn, returning `become(next_fn)` transitions the actor's behavior to `next_fn` for the next message while compacting `next_fn` across ping-pong `state_bank[0/1]` and reclaiming 100% of the turn's `stack_a`/`stack_b` in $O(1)$ (`0` GC, `0` memory growth!). Returning **any non-`become` value** (including a `Vec2` closure-object!) halts the actor with that final value. |
| `join(a)` / `await(x)` | Waits until the target (actor, promise or spawned task) completes and returns its final value (unpacked onto the caller's stack); both clear `last_error()` and are idempotent. A failed task/actor returns `nil` and sets `last_error()` to its traceback string instead of aborting the process. `join` is the actor-centric alias for `await`. |
| `self()` | Returns the running actor's own send-closure (`nil` on the main top-level thread). |
| `spawn(thunk)` | Core primitive: schedules a zero-arg closure as a **worker-pool stackful task** and returns an ordinary awaitable COSL closure handle. Tasks are pinned to `min(CPU,4)` pthread workers with full BBVBT JIT, own `TaskSlot` (`perm`/dual stacks/defers/fds) and a pooled 512 KiB C `ucontext` stack; `await`/`receive`/`select`/`sleep` park the task stackfully and wake it via wait queues. See §14. |
| `promise()` | Prelude one-liner `promise () = { actor((= (v) v)) }`: a single-assignment value/future is a 1-shot identity actor; `p(v)` resolves it and `await(p)`/`join(p)` returns `v` (idempotent). |

```lisp
act_counter (n hist) = (= (op x) choose {
  op == quote(add)  become(act_counter(n + x  hist:grow(n + x)))
  op == quote(get)  {
    x([n hist:length() self()])
    become(act_counter(n hist))
  }
  op == quote(stop) [n hist:length() hist[1] hist:last()]
  nil
})

ac = actor(act_counter(0 i64_vector()))
p = promise()
ac(quote(add) 10)(quote(add) 32)(quote(get) p)(quote(stop) 0)
p:join()    ; => [42 2 <fn actor>]
ac:join()   ; => [42 2 10 42]
```

### 10.2 Zero-GC Memory & Per-Thread JIT Isolation

1. **Shared `perm` + Reusable `44 MB` `ActorSlot`s Inside One `8 GB` Arena**:
   All `Vector` fat slices use 30-bit word offsets relative to `g_arena`, so slicing out `[2336 MB .. 8192 MB)` into `128` reusable `44 MB` `ActorSlot`s keeps every `MAKE_VEC`/`VEC_PTR` valid everywhere while `MAP_NORESERVE` touches physical RAM *only* for active pages (**8 concurrent JIT actors use just `8.6 MB` total process RSS!**).
2. **Zero-GC `state_bank[0/1]` Ping-Pong on `become(next_fn)`**:
   Each `ActorSlot` owns two `2 MB` state banks (`state_bank[0]` and `state_bank[1]`) plus `18 MB` `stack_a` and `18 MB` `stack_b`. After each message turn returning `become(next_fn)`, `move_obj` copies only the reachable live state closure `next_fn` into `state_bank[1 - bank]`, and *both* `state_bank[bank]` and `stack_a`/`stack_b` reset in $O(1)$ (verified under `-DPOISON`!).
3. **2-Pass `MsgSlab` Zero-Copy / Deep-Copy Message Passing**:
   Immediates (`Integer`, `Boolean`, `nil`, `()`), interned `SYM`s, `Fn*` code descriptors, actor handles, and top-level `perm` constants (`< g_shared_perm_limit`) cross threads **zero-copy**. Dynamic heap subgraphs (including packed `f64_vector`/`i64_vector` buffers and capturing closures!) are serialized into a self-contained `MsgSlab` on send and unpacked onto the receiver's `stack_a` on turn entry (`FILE` and raw FFI `PTR` are rejected cleanly at send time).
4. **Lock-Free Per-Thread BBVBT JIT & Portable Wasm Fallback**:
   Shared `Function` ASTs are immutable after compilation; all JIT tables (`g_fn_jit`, `g_vers`, `g_exits`, `g_code`) are `_Thread_local` (using `.bss`-resident 64KB-aligned `g_actor_codes` within `±460 MB` of `cl_jit_rt` for direct `rel32` calls and `0 KB` untouched RSS). On single-threaded WebAssembly MVP (`cosl.wasm`), the exact same `actor`/`become`/`join`/`self` semantics execute cooperatively on `join(a)` (`100%` bit-exact), ready for WASI `-pthread` shared linear memory with zero language changes.

---

## 11. CLI Usage & Benchmark Results

```bash
# Regenerate x86-64 stencils (only needed after editing mkstencils.lua)
lua mkstencils.lua

# Build cosl + cosl_poison and run all 9 native/threaded/poison verification modes
make test

# Build & verify the 359 KB WebAssembly BBVBT JIT (cosl.wasm) on V8
make test-wasm

# Inspect fused native loops printed back as readable COSL code!
./cosl --loops tests/bench.cosl

# Run full benchmark suite (native Copy-and-Patch or zero-PROT_EXEC --threaded)
./cosl --stats tests/bench.cosl
./cosl --threaded --stats tests/bench.cosl
```

| Flag | Effect |
|---|---|
| *(default)* | Full SBBV + PE + `VObj` + Tarjan SCC Loop/Call/Metatrace Fusion (`--hot 300`, native Copy-and-Patch on x86-64) |
| `--threaded` | Zero-`PROT_EXEC` 1:1 `preserve_none` threaded-stencil BBVBT JIT (for iOS / AArch64 / strict W^X; `11.6x` faster than `luajit -joff`) |
| `--loops` | Prints every fused loop back to `stderr` as valid, human-readable COSL code |
| `--stats` | Prints peak RSS, moved KB, `tidy` count, version count, hot/cold native bytes, and fused loop count |
| `--hot N` | Sets hotness threshold before Tarjan SCC loop fusion triggers (e.g. `--hot 2` for stress testing) |
| `--no-loops` | Runs SBBV + single-block PE + Copy-and-Patch native JIT without loop/call fusion |
| `--no-jit` | Runs the ground-truth ANF S-expression interpreter (`interp_call`) |

### Representative Performance ([tests/bench.cosl](file:///home/cedric/dev/col/tests/bench.cosl) — All 9 Workloads in **1.20 s** Total)

- **`sum-to` (50M tail-recursive iterations)**: `0` allocations, pure 2-register tight native loop (**0.12 s**).
- **`reduce-closure` (40M higher-order capturing closure calls)**: `reduce` + capturing `(= (a x) ...)` lambda fuse into a single allocation-free inner loop.
- **`reverse-alloc` (20M cons pairs)**: dual-stack `a`/`b` allocation + geometric `tidy` compaction without GC (**0.28 s**).
- **`virtual-vec` (20M `[i i*2 i+3]` tuples)**: `VObj` elides 100% of vector allocations to `0` bytes moved (**0.06 s**).
- **`metatraced-vm` (30M guest bytecode VM ops via `promote(pc)` + `promote(prog[p])`)**: guest bytecode loop fuses into straight-line native x86-64 arithmetic with **0 dispatch loop overhead** (**0.11 s**).
- **`virtual-ns-oop` (20M `Vec2` `{ ... }` + `.add` + `.dot` iterations = 180M logical objects/closures)**: dissolves 100% of struct & method closures into registers (**0.12 s**, `0 KB` moved).
- **`stack-tip-grow` (5M `grow(acc i*3)` appends)**: contiguous $O(1)$ in-place bump on dual stacks without GC (**0.11 s**).
- **`virtual-float-xmm` (20M typed `FVec2(Float(x) Float(y))` + `.add` + `square_root` iterations = 60M virtual float structs + 120M `Float` checks)**: 100% unboxed in `xmm0..xmm7`, `0` heap allocations, **0.06 s** (**3.0 ns/iter**).
- **`ffi-libm-trig` (4M direct `libm` `sin`/`cos` FFI stencil calls)**: inlined straight into the fused XMM loop with **0 boxing** (**0.15 s** total for 4M `sin`/`cos`; trivial `i64 -> i64` C FFI call runs at **6.0 ns/call = 166M calls/s**).

### Larger Showcase Programs (`examples/`)

- **[lpeg_vm.cosl](file:///home/cedric/dev/col/examples/lpeg_vm.cosl)** (~280 lines): Full Ierusalimschy LPEG pattern compiler (`activity peg` combinator DSL + Composite `{ ... }` nodes + head-byte `OP-TCHAR`/`OP-TRANGE` peephole loops) + metatraced backtracking VM (`promote(code)` + `promote(pc)`), parsing a ~931 KB structured telemetry stream (a real COSL string scanned byte-by-byte with `s[i]`) in **0.13 s** with zero runtime bytecode fetches or opcode dispatch.
- **[scene_svg.cosl](file:///home/cedric/dev/col/examples/scene_svg.cosl)** (~220 lines): Fixed-point 2D affine matrix algebra (`Vec2`, `Mat2`, `BBox`), curried `Paint(fill)(stroke)(width)` `{ ... }` style stages, 425-node hierarchical Composite scene graph (`Circle`, `Rect`, `Group` with `grow`), and an `activity report_page` HTML+CSS+SVG document generator (**0.01 s**).
- **[embed.c](file:///home/cedric/dev/col/examples/embed.c)** (~90 lines): C host program using `cosl.h` — registers C host functions (`c_add`, `c_twice`, `c_greet`), runs COSL code + a hot JIT loop calling a C host fn, pulls a COSL closure into C with `cosl_global`/`cosl_call`, catches an error with `cosl_error`, and re-opens the VM with a 64 MiB arena.

---

## 12. Embedding COSL in C (`cosl.h`)

Because the whole runtime is one dependency-free translation unit, embedding COSL is ~6 calls — the same playbook as Lua. [cosl.h](file:///home/cedric/dev/col/cosl.h) exposes an opaque `Cosl *` VM handle and immutable 64-bit `CoslVal` values:

```c
#include "cosl.h"

/* C host function: evaluated COSL values in, a COSL value out. */
static CoslVal host_add(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  int ok = 0;
  int64_t a = argc > 0 ? cosl_to_int(argv[0], &ok) : 0;
  int64_t b = argc > 1 ? cosl_to_int(argv[1], &ok) : 0;
  return cosl_int(a + b);
}

int main(void) {
  CoslConfig cfg = {0};              /* 0 => 8 GiB virtual arena, JIT + loop fusion on */
  Cosl *vm = cosl_open(&cfg);
  cosl_register(vm, "c_add", host_add, 0);
  if (cosl_eval(vm, "hot (n acc) = { if n<=0 { acc } else { hot n-1 acc+c_add(1 2) } }\nprint hot(20000 0)", 0, "<demo>")) {
    fputs(cosl_error(vm), stderr);   /* errors return -1, never exit(1) */
  }
  cosl_close(vm);
  return 0;
}
```

| API | Purpose |
|---|---|
| `cosl_open(cfg)` / `cosl_close(vm)` | Boot / tear down the process-global runtime (running pending `defer`s & closing files; re-openable). `cfg == NULL` = defaults. |
| `cosl_eval(vm, src, length, name)` | Evaluate source text (`length == 0` = NUL-terminated); `0` ok, `-1` error. |
| `cosl_eval_file(vm, path)` | Evaluate a file into the main program's scope, once (deduped by `realpath`). |
| `cosl_add_path(vm, dir)` | Append a directory to the module search path (after `COSL_PATH`). |
| `cosl_add_loader(vm, fn, ud)` | Add a module loader: `fn(vm, ud, name, &length)` returns a module's source text or `NULL` (Lua's `package.searchers`; serve modules from memory or packed assets). |
| `cosl_error(vm)` | Message + COSL traceback of the last error (empty string when none). |
| `cosl_global(vm, name)` / `cosl_define(vm, name, val)` | Read a global (primitives included, `COSL_NIL` if undefined) / define one from C. |
| `cosl_register(vm, name, fn, ud)` | Expose a C `CoslHostFn` as a global COSL function. |
| `cosl_call(vm, fn, argc, argv)` | Call any COSL value (closure, callable object, macro-closure as fn) with `CoslVal` arguments. |
| `cosl_int` / `cosl_float` / `cosl_bool` / `cosl_str` / `cosl_to_int` / `cosl_to_str` / `cosl_is_int` / `cosl_is_nil` / `cosl_print` | Value construction, extraction and debug printing (`COSL_NIL`/`COSL_TRUE`/`COSL_FALSE` are immediates). |

**How it maps to the runtime (no parallel API, no marshaling layer):**

- **Host functions are ordinary COSL closures.** `cosl_register` builds one immutable variadic `(Fn*, env)` (`<host>`) whose ANF body is `(= r (%host-call <fid> xs) (ret r))` — a single new internal node consumed by `eval_rhs` (interpreter) and `RT_HOST_CALL` in `cl_jit_rt` (JIT/threaded: the same generic `st_rt_call` path as `%prim`/`%apply-many`). So `c_add` is first-class everywhere: stored in `{ ... }` tables, piped with `:`, passed to `reduce`, and called from hot fused native loops (only the host call itself crosses into C).
- **Errors never kill the host.** `fail_at` formats the message (+ traceback) into `Cosl.err` and `longjmp`s to the outermost armed API entry, which resets the dual-stack pointers (`cosl_recover`) and returns `-1`/`COSL_NIL`. A re-entrant `cosl_call` inside a host callback shares that boundary (an error there unwinds the enclosing `cosl_eval`); `cosl_eval`/`cosl_define`/`cosl_register` are rejected from inside a host callback, and the API refuses to run on actor threads (one VM per process; actors own per-slot state).
- **Values returned to C are rooted.** `root_perm()` reuses the `MoveCtx`/`move_obj` forwarding machinery of `define_global` to copy a result graph off the dual stacks (`a`/`b`) into the permanent arena — valid until `cosl_close`, with no GC, handles, or rooting macros.
- **One knob for footprint.** `CoslConfig.arena_bytes` (0 = default `8 GiB` virtual reservation) proportionally scales the perm/shared/stack/spare regions and all 128 actor slots (minimum `8 MiB`); flags select `COSL_CFG_NO_JIT`, `COSL_CFG_NO_FUSE`, `COSL_CFG_THREADED`, `COSL_CFG_NO_THREADED`, `COSL_CFG_SHOW_LOOPS`, plus `hot_threshold`.

**Building an embedder:** `make libcosl.o` compiles `cosl.c` with `-DCOSL_NO_MAIN`; link it with your host (`clang -I. host.c libcosl.o`). `make embed` builds [examples/embed.c](file:///home/cedric/dev/col/examples/embed.c), and `make test-embed` (also step `[7/7]` of `make test`) runs [tests/embed_test.c](file:///home/cedric/dev/col/tests/embed_test.c) across default / `--threaded` / `--no-jit` / 32–64 MiB-arena / re-open cycles.

---

## 13. The I/O Layer: Fds, Byte Streams & Plan 9 Error Strings

COSL's OS interface follows **Unix/Plan 9** rather than C stdio: the core is a per-VM table of **fds** and **byte streams**, and all text/line/formatting helpers sit above it. Three layers stay cleanly separated:

- **OS layer** (this section): `open`/`read`/`write`/`seek`/`close`/`file_info`/`read_directory` on fds — bytes only, no newline or formatting semantics (console `print`/`print_error` are prelude functions over `string` + `io.write_all`).
- **Text layer** (prelude): namespace table `io` (`stdin`, `stdout`, `stderr`, `read_line`, `read_lines`, `read_file`, `write_file`, `append_file`, `write_all`, `write_to`, `with_file`) plus global console `print`/`print_error`.
- **Data layer**: `load_string` / `load_strings` / `show` — S-expression trees on strings, independent of streams.

### 13.1 Fd Table & Handle Encoding

A file handle is a **one-word immediate** `(idx << 4) | 4` (type `"file"`), indexing `Vm.fds[]`. There is no GC, no finalizer, and no pointer exposed to the language:

```c
enum { FD_OS = 0, FD_NULL, FD_ZERO, FD_CONS };
typedef struct Fd {
  int in_use, kind, os_fd, close_os, rw;   /* rw: 1 = read, 2 = write */
  char *rbuf; size_t rcap, rpos, rlen;     /* 4 KiB read-ahead buffer for lines */
} Fd;
```

Slots `0`, `1`, `2` are preopened as `stdin`, `stdout`, `stderr` (exposed as `io.stdin`, `io.stdout`, `io.stderr`), mirroring Unix fd numbers. Allocation finds the **lowest free slot** (standard Unix fd semantics), so closing a handle lets a later `open` reuse its number. Standard slots are marked `close_os = 0`: the interpreter never closes the embedding host's fd 0/1/2 during teardown; explicitly closing a std handle detaches the slot without touching the host fd.

Each `Vm` owns its own Fd table: the main thread has one, and **each actor thread has an isolated one** (created lazily on first I/O, persisted across message turns, closed and freed when the actor halts). File handles are rejected when sent to an actor (`cannot send an open file across actors`), matching a Plan 9 process fd table — a capability, not a global resource. In single-threaded Wasm cooperative actors the table is saved/restored per turn in the `ActorSlot`.

### 13.2 Byte Primitives & Error Convention

All byte primitives are ordinary built-ins (no new JIT stencils needed — they take the generic primitive call path, and prelude wrappers are inlined by SBBV/PE when hot). Every I/O primitive except `last_error()` **clears `last_error()` at entry** and sets a Plan 9-style string on failure. In-band returns:

| Operation | Success | EOF / no-error | Failure |
|---|---|---|---|
| `read(fd n)` | `STR` of ≤ `n` bytes (binary-safe, may contain NUL) | `""` at EOF | `nil` + `last_error()` |
| `read_all(fd)` | `STR` until EOF | `""` on empty | `nil` + `last_error()` |
| `write(fd data)` | `Integer` bytes written (short writes possible) | `0` for empty data | `nil` + `last_error()` |
| `open(path mode)` | fd immediate | — | `nil` + `last_error()` |
| `seek(fd off whence)` | `Integer` new absolute offset | — | `nil` + `last_error()` |
| `close(fd)` | `true` | — | `nil` + `last_error()` |
| `file_info(path)` | closure table `{name size dir?}` | — | `nil` + `last_error()` |
| `read_directory(path)` | sorted list of name `STR`s | `()` on empty dir | `nil` + `last_error()` |
| `last_error()` | last I/O or task-failure error string (`""` if none) | — | never fails |

**Programming errors** (wrong argument type, unknown mode, non-integer count) still `fail(...)` with a traceback — they are compiler/usage bugs, not OS conditions. **OS and task conditions** (missing file, permission denied, closed/bad fd, broken pipe, failed `spawn` task) return `nil` and set `last_error()`, letting COSL code either inspect `last_error()` or `fail("open: " last_error())` deliberately. A failed actor/task captures its traceback in its `last_error` field (native `setjmp` boundary); `await`/`join` copy it into `last_error()` and return `nil`. Example:

```lisp
f = open("data.bin" "r")
if f == nil {
  fail "cannot open: " last_error()
} else {
  defer close f
  chunk = read(f 4096)          ; "" means EOF, nil means error
  ; read(f 4096) returns "" at EOF, nil on error — loop with tail recursion
}
```

**End of file is not an error**: a read that finds no more data returns its end value (`""` for `read` and `read_all`, `nil` for `io.read_line`) and leaves `last_error()` at `""`. Every function of this convention clears `last_error()` when nothing went wrong, so a message is always the current call's: `x == nil and last_error() == ""` means "no more", and a message means a condition.

When a condition should simply stop the program, **`or_fail`** (prelude) turns it into a failure that names it: `value:or_fail(context)` is `value`, unless it is `nil` with a condition in `last_error()`, and then it fails with `context: last_error()`. At end of file there is no condition, so `nil` passes through, and a read loop can use `or_fail` on every line:

```lisp
f = open("data.bin" "r"):or_fail("open data.bin")   ; program.cosl:1: open data.bin: open: No such file or directory
lines (file seen) = {
  line = file:io.read_line():or_fail("read")      ; a read error stops here; end of file is nil
  if line == nil { seen:reverse() } else { lines file cons(line seen) }
}
```

A failure raised inside the prelude (`or_fail`, `replace`, `map`, ...) is reported where the program called it, not at the prelude's own line.

Why `nil` and `""` are different: COSL strings are length-aware byte arrays, so a zero-length string is a legitimate value (`""` = EOF), while `nil` is falsey and reserved for errors. Combined with `last_error()`, this reproduces Plan 9's `-1`/EOF/`errstr` split without exceptions or a `Result` type.

### 13.3 Modes, Byte-Exactness & Virtual /dev Files

`open(path mode)` accepts `"r"`, `"w"`, `"a"`, `"rw"`, `"w+"`, `"a+"` (an optional `b` is accepted and ignored — POSIX/WASI descriptors are byte-exact, no text translation). `write` accepts either a `STR` or a **packed `u8` vector** (`bytes(s)` or `read` results indexed with `s[i]`); for a packed vec it passes `VEC_PTR+1` and `length` straight to the OS with **zero copy**. `read` returns a `STR`, so binary data can be inspected directly with `s[i]` (byte values as `Integer`) and `slice`/`bytes`.

On top of the host filesystem, the core intercepts a small **Plan 9-style /dev namespace** before calling the OS:

- `/dev/null` — read gives EOF (`""`), write discards and reports length.
- `/dev/zero` — read returns `n` zero bytes; `read_all`/`io.read_line` refuse it (infinite) with `last_error()`.
- `/dev/cons` — bidirectional console: reads from OS fd 0, writes to OS fd 1.
- `/dev/stdin`, `/dev/stdout`, `/dev/stderr` — non-owning handles duplicating OS fd 0/1/2 (opening and closing does not close the host fd).

The mode's `rw` bits are enforced for virtual files too (reading a write-only handle gives `nil` + `last_error()`). Paths containing an embedded NUL are rejected. `file_info(path)` builds a closure table at runtime (using the same ordered-layout namespace descriptor as `{ ... }`), so `st.name`, `st.size`, `st.dir?` and `keys(st)` work with the normal object machinery.

### 13.4 Read-Ahead Buffering & Coherence

`read(fd n)` is unbuffered on a fresh fd (one `read(2)` call, returning a short count when that is all the kernel gave). Line reads need buffering for speed; the internal `%read_line_raw(fd)` primitive keeps a **4 KiB `rbuf` inside the Fd slot**. The buffer is shared coherently with all other operations:

- `read(fd n)` drains buffered bytes first, then calls the OS for the remainder.
- `seek(fd ...)` discards `rbuf`; for `SEEK_CUR` it subtracts the unread buffered count from the offset so the logical position is exact.
- `write(fd data)` on a seekable fd rewinds the OS descriptor by the unread count (`lseek(-unread, SEEK_CUR)`) before writing, so mixed read/write on an `rw`/`w+` fd stays ordered; on pipes where `lseek` fails it leaves the buffer untouched.
- `close`/teardown frees `rbuf`; `/dev/zero`/`/dev/null`/console all go through the same paths.

This is why the prelude `io.read_line` can sit on fast chunked reads without corrupting a program that mixes `io.read_line` and `read` on the same fd.

### 13.5 Prelude Wrappers (`io` Namespace) & Pure-COSL Console

```lisp
print("formatted" 42)                  ; space-separated + \n to fd 1 (pure COSL)
print_error("warn:" msg)                   ; same shape to fd 2 (pure COSL)
l = io.read_line(f)                    ; stripped line, nil at EOF, fails on I/O error
ls = io.read_lines("file.txt")         ; list of stripped lines
s = io.read_file("file.txt")          ; whole file as STR
io.write_file("out.txt" "hello\n")     ; returns bytes written
io.append_file("out.txt" "more\n")
io.write_to(f "line-" 2 "\n")          ; formatted concat — uses io.write_all
io.write_all(f big_str)               ; loops partial writes, returns bytes or nil
io.with_file("out.txt" "w" (= (f) { io.write_all(f "hi\n") }))
```

- **`io.read_line(fd)`** — prelude over `%read_line_raw`: strips one trailing `\n` (leaves `\r` on CRLF byte streams; byte access stays exact), returns `nil` at EOF, and fails with `read_line: <last_error>` on an actual I/O error. Raw `read(fd n)` is the low-level alternative when you need the `nil` vs `""` distinction.
- **`io.write_all(fd data)`** — uses `write(fd data)` + `slice` to finish short writes; returns total bytes or `nil` on error.
- **`io.write_to(fd v ...)`** — formatted concatenation using `string` + `io.write_all` (legacy console-style writing).
- **`io.with_file(path mode handler)`** — opens, checks `nil`, and runs `handler(fd)` inside a `defer close` block; the handler can be a lambda or any callable closure.
- **`io.read_file` / `io.write_file` / `io.append_file` / `io.read_lines`** — file-level convenience wrappers over open + read/write + defer close.
- **Console globals `print` / `print_error`** — pure-COSL functions (not primitives, not a namespace): each formats space-separated arguments via `string` and writes them plus `\n` through `io.write_all` to `io.stdout` / `io.stderr`.
- **`io.stdin` / `io.stdout` / `io.stderr`** — the preopened fd handles `0`/`1`/`2` (lowercase namespace fields).
- **`bytes(s)` / `replace(s old new)`** — pure-COSL prelude string helpers built on kernel `s[i]`, `slice`, `grow`, and `..`.

### 13.6 Namespaces, Actors & the Road to bind/mount

The core already gives each actor an isolated fd table, so **per-actor namespaces** are a natural next slice in the Plan 9 sense (`rfork(RFNAMEG)`): a namespace is itself just a closure table / ordered list mapping path prefixes to host-provided backends (`open`/`read`/`write`/`file_info`/`read_directory` callbacks registered via `cosl.h`, or a built-in POSIX/WASI backend). `bind(src dst)` and `mount` would then resolve paths in the actor's namespace before falling through to the host, with the existing `/dev/*` files as the first built-in namespace entries. Until then `open` resolves `/dev/*` virtually and everything else through the host OS (cwd-relative on POSIX, WASI preopens on Wasm).

The FFI escape hatch (`ffi.open`/`ffi.function`, plus `extern` syntax, backed by internal `%c_open`/`%c_function`) remains for anything not yet covered (sockets, terminals, ioctl-less Plan 9 control files, mmap, process control). The design goal is that ordinary file/byte/console work never needs FFI, while exotic OS work can be layered as files or host functions without growing the core.

Not yet in this slice: `fstat(fd)`, `readdir` streaming fds, `bind`/`mount`, signals/termios, and socket primitives (sockets are reachable via `ffi`); all are additive on top of the same Fd table.

### 13.7 Surface Organization: Kernel Primitives, Prelude & Namespaces

The flat language surface is deliberately split into three tiers:

1. **Kernel primitives (60 public, flat, no namespace)** — operators (`+ - * / % floor_divide == != < <= > >= not ..`), numeric conversions (`float integer square_root`), hot data/sequence/closure primops (`list vector cons grow vector_of vector_zeros head tail empty? length at keys type symbol string fail promote slice`), flat data trio (`load_string load_strings show`), OS byte syscalls (`open close read read_all write seek file_info read_directory last_error pipe`), and actors/tasks/channels (`actor become join await spawn self channel receive select sleep`). These stay flat because the reader/desugarer (`o.x` and `v[i]` → `at`, `[...]` → `vector`), `:` piping (`xs:length()`, `s:show()`), and SBBV/PE specialization depend on them being direct names.
2. **Prelude functions & namespace closure tables (COSL code, zero extra primitives)** — `print`/`print_error`, `bytes`, `replace`, the existing seq/combinator/type prelude, and two lowercase closure-table namespaces: `io = { stdin stdout stderr read_line read_lines read_file write_file append_file write_all write_to with_file }` and `ffi = { open fn }`. Namespace fields are ordinary closures, so `f:io.read_line()` and `"file":io.read_file()` pipe through `:`, and users can extend or shadow a namespace with `..` (`io = io .. { my_helper = ... }`).
3. **Internal `%` forms (7 entries)** — never part of the public surface: `%append`, `%like`, `%read_line_raw`, `%c_open`, `%c_function`, `%actor-send`, `%actor-send-list`. Prelude helpers (`%io_*`, `%print_parts`, `%bytes_loop`, `%replace_loop`, `%read_lines_loop`, `%take`, `%drop`, …) also use `%` names and are hidden implementation details.

**Case convention**: lowercase identifies values/functions/namespaces (`io`, `ffi`, `load_string`, `io.read_file`); **Capitalized identifiers are checked types / constructors** (`Integer`, `Float`, `Number`, `Sequence`, `Record`, `Has`, `Maybe`, `Pos`, `Vec2`, `Point2D`) — predicates and staged type constructors are ordinary closures, so `Maybe(String)` is free and needs no dedicated type grammar.

**Admission rule for new primitives**: add one only if (a) reader/desugaring needs it, (b) the JIT/PE/stencils must statically recognize it, (c) it cannot be expressed in COSL without circularity or asymptotically wrong behavior, or (d) it is required to bootstrap the prelude. Everything else is a prelude function or a field in a lowercase namespace table. Data does not get a namespace: `load_string`, `load_strings`, and `show` are three short flat verbs that read beautifully with `:` (`"(1 2)":load_string():show()`).

---

## 14. Concurrency: Unified Tasks, Workers, Channels & `await`

COSL's concurrency model unifies **actors, promises, spawned tasks, channels, timers and `await`** under one idea: **a task is a closure with an owned `Vm` slice; every wait parks the task closure on a wait queue until its target wakes it.** No colored `async`/`await` syntax, no new value tags, no garbage collector.

### 14.1 Shapes of One Task Core

- **Actor (`actor(init_fn)`)** — a task with an OS thread, isolated `Vm`/fd table, a mailbox, and a send-closure handle `a(msg)`. `become(next_fn)` is the zero-copy **tail transition** (state-bank ping-pong O(1), stacks reclaimed).
- **Spawned task (`spawn(thunk)`)** — a lightweight task closure with the same awaitable handle shape (`[HDR(FN,1), actor_send_fn, id]`, `type == "function"`). It runs on the **worker pool**, gets a full BBVBT JIT and its own `TaskSlot`, and suspends stackfully at `await`/`receive`/`select`/`sleep` (no OS thread per task).
- **Promise (`promise()`)** — the 1-shot identity task/actor: `p(v)` resolves, `await(p)` / `join(p)` returns `v`; completion uses the exact same actor result/`MsgSlab` path and wakes parked tasks.
- **Channel (`channel()`, `receive(ch)`, `ch(v)`)** — a thread-safe unbounded FIFO backed by the same handle/id table as actors. Sending is just calling the channel closure (`ch(v)`); `receive(ch)` pops a value or parks the task until one arrives. Channels are not awaits; use `receive` or `select`.

Every awaitable value is an ordinary closure handle: `type(x) == "function"`, `Function(x) == true`, it can be stored in `{ ... }` tables, piped (`t:await()`), or passed as an argument.

### 14.2 What Slices 1–2 Implement

1. **M:N Worker Pool & Stackful Task Switch**:
   - `task_workers_start()` lazily spawns `min(CPU,4)` pthread workers (`g_worker_count ≤ TASK_WORKERS = 4`), each with its own JIT code buffer (`g_worker_codes[w]`) and persistent JIT counters (native/rare bytes, versions, fused counters, moved/tidied words).
   - `spawn(thunk)` packs the closure into a `MsgSlab`, allocates an `Actor` shell marked `is_task`, assigns it round-robin to a worker (`ac->worker`), enqueues it on that worker's FIFO and returns its send-closure handle. Tasks are **pinned to their worker** so per-thread JIT version/exit tables stay consistent while suspended/resumed.
   - Each live task owns a `TaskLive` context (`ucontext_t` + 512 KiB C stack, pooled/reused) and an `ActorSlot` (`perm`, dual `stack_a/b`, `vm_stack`, `defers`, isolated Fd table). Before each context switch the task's `Vm` is saved into its slot; on resume it is restored to the worker TLS `g_vm`. `swapcontext` suspends only the task's C stack — workers immediately run other runnable tasks.
   - **Parking/wait queues**: every task/actor has a linked list of stack-allocated `Waiter` nodes. `await(x)` checks completion under `g_task_mu`; if pending it appends a waiter, marks the task `parked`, saves its `Vm` and swaps to the worker scheduler. Task/actor completion calls `wake_waiters`, moving parked tasks onto their pinned worker's run queue and broadcasting `g_task_cv`.
   - **Fast inline path**: when main/actor awaits a task that is still `TASK_QUEUED`, it claims the task (removing it from the worker queue) and executes it inline without creating a C context, keeping sequential `spawn`+`await` low-overhead while tasks spawned in batches still parallelize on workers.
   - **Full BBVBT JIT inside tasks**: task thunks execute via `jit_run_closure` (or `interp_call` with `--no-jit`); loop fusion works (20M tail-recursive iterations inside a task run at full JIT speed).
2. **Unified Results & Failures**: results move through `MsgSlab` pack/unpack before slot release and re-unpack idempotently on `await`; native POSIX setjmp boundaries capture task/actor failures into `last_error` (strdup), mark the task failed/done, release its slot/fds and wake waiters. `await`/`join` return `nil` + `last_error()` error string instead of exiting; normal task completion runs `defer`s. Top-level `fail` still aborts / embed returns `-1`.
3. **Channels**: `channel()` creates an unbounded FIFO handle; `ch(v)` packs a value with `slab_pack` and appends it, signaling the channel condvar and waking parked task waiters; `receive(ch)` pops buffer or parks the current task on the channel waiter list (blocking condvar outside tasks).
4. **`select(waitables...)`**: takes up to 64 awaitable handles (actors, promises, tasks, channels). Returns `[winner_handle value]` (consumes channel values). In tasks it registers a waiter on every target, parks, and unregisters losers on wake; outside tasks it polls with 1 ms sleeps. Failed actor/task winners return `[handle nil]` with `last_error()` set.
5. **`sleep(ms)`**: outside tasks uses `nanosleep`; inside tasks registers a timer node in a global sorted list serviced by a dedicated timer pthread (`pthread_cond_timedwait`) which wakes the task onto its pinned worker's queue — no worker is blocked.
6. **Async fd readiness (pipes & non-blocking files)**: `open` sets `O_NONBLOCK` (where defined) and `pipe()` creates a non-blocking OS pipe pair. `read`/`read_all`/`io.read_line`/`write` treat `EAGAIN`/`EWOULDBLOCK` as a park point rather than an error: inside a task `fd_wait_fd` appends a stack `FdWait` node to a global wait list under `g_task_mu`, arms an `epoll` poller thread (`epoll_create1` + `eventfd` wakeup, `CL_HAS_EPOLL` on Linux; blocking `poll()` fallback elsewhere) and `swapcontext`s; readiness events move parked tasks to their pinned worker queue. Outside tasks it falls back to blocking `poll(2)`. Spawned tasks get a **snapshot Fd table** at spawn time (owned fds `dup()`ed, read-ahead buffers copied, std slots shared without close), so local captured file handles and pipe ends resolve in the task; task thunk packing allows `FILE` immediates (`slab_pack_opt(..., allow_files=1)`) while actor message packing still rejects them. `pipe()` is unsupported on Wasm; std fds stay blocking.
7. **Wasm fallback**: `CL_STACKFUL_TASKS` is compiled only for POSIX pthread builds. Single-threaded Wasm keeps the slice-1 cooperative inline task queue (no worker threads/ucontext); `receive` fails if it would block on single-threaded Wasm, `select` polls, `pipe`/async fd waits are unsupported, and failure capture stays fail-fast. `make test` (9 native/threaded/poison runs + 5 embed cycles) covers the stackful matrix.

### 14.3 Limitations & Roadmap

| Piece | Slices 1–2 (now) | Next |
|---|---|---|
| `spawn`/tasks | worker-pool M:N parallel, stackful suspension, full JIT, pinned workers, max 4 workers & 128 live slots | work stealing/migration, dynamic worker count, task struct/result recycling beyond ~360 B retained per completed task |
| Suspension | stackful park/wake at `await`, `receive`, `select`, `sleep` | preemption/fairness, cancellation (`cancel(task)`), defer execution on failure unwinding |
| Channels/select | unbounded FIFO channels, `select` up to 64 targets, timer thread `sleep` | bounded channels, `close(ch)`, channel send blocking, richer select tags |
| I/O | non-blocking fds + Linux `epoll` poller (blocking `poll()` fallback) with stackful park/wake for `read`/`write`/`io.read_line`/`read_all`; `pipe()` non-blocking OS pipe pair; task Fd-table snapshot with `dup()`; std fds remain blocking; sockets only via `ffi` | `kqueue`/`poll_oneoff` native backends, socket/`net` file layer, non-blocking `open`, per-task namespace integration |
| Failures | native/threaded setjmp -> `nil` + `last_error()`; Wasm fail-fast; no defer on failure unwind | defer-on-failure, structured task error propagation, Wasm error capture |
| Namespaces | per-actor fd table; no per-task namespace yet | per-task Plan 9 `bind`/`mount` namespace trees (host backends via `cosl.h`) |

**Performance snapshot** (local build): `spawn` + `await`, 100k fixed thunks ≈ **0.39 s (~3.9 µs/task)** under the worker handoff (sequential awaits often race worker claim; inline fast path + std-only Fd-snapshot skip keep it cheap); 50k capturing closures ≈0.21 s. **True parallelism**: 4 spawned tasks each running a 20M tail-recursive JIT loop finish in **~0.02 s** versus ~0.06 s for the same work split sequentially (~3× speedup). Idempotent `await(promise)` ×1M is **~30 ns** in JIT (~150 ns `--no-jit`). 20M loop iterations inside one task: **0.06 s total** (task + direct) vs 3.52 s `--no-jit` (58×, fused loops). Channel throughput: 50k values producer task → `receive` ≈ **0.08 s (~1.6 µs/message)**. Async pipe ping-pong (two pipes, task ↔ main via `EAGAIN` park + epoll wake) 10k round-trips ≈ **0.19 s (~19 µs/round-trip** including 2 pipe writes, 2 reads, 2 context switches and 2 epoll wakeups). Completed `Actor` shells + result slabs retain ~360 B/task until teardown (100k ≈36 MB RSS); `TaskLive` C stacks/contexts are pooled and reused (512 KiB virtual per live slot, low RSS).

### 14.4 Example

```lisp
p = promise()
a = spawn((= () { = x await(p); x * 2 }))
p(21)
print await(a)                            ; => 42

ch = channel()
prod = spawn((= () { ch(1) ch(2) ch(3) 0 }))
print [receive(ch) receive(ch) receive(ch)]        ; => [1 2 3]
await(prod)

p1 = promise()
t1 = spawn((= () { sleep(10); 7 }))
print await(select(p1 t1))                ; => [<handle> 7] (one ready winner)

workers = map((= (i) spawn((= () work(20000000 0)))) [1 2 3 4])
print reduce((= (acc t) acc + await(t)) 0 workers)  ; parallel JIT loops
```

**Design invariant**: every asynchronous construct is a closure handle with the same shape `(Fn*, env)` / immediate id, every wait is a park/wake on a wait queue, and task state lives in reusable arena slices (zero GC). That keeps the language surface small while making actors, promises, tasks, channels, timers and file-descriptor readiness one system.

## 15. Tooling: `--check` and the Language Server

In most languages a language server is a second compiler front end that drifts from the real one. In COSL the reader, the macro expander and the scope resolver are part of the runtime, so **the language is its own language server**: the tooling asks COSL itself, through one primitive, and the server is an ordinary COSL program.

### 15.1 `cosl --check file.cosl`

Reads, macro-expands and compiles a file **without running any of it**, and prints every problem as `file:line:col: message` (exit status 1 if there are any):

```
tests/check_bad.cosl:3:13: unexpected ')'
tests/check_bad.cosl:5:1: 'h' is already defined
tests/check_bad.cosl:2:15: undefined name 'y'
```

- **Nothing runs, except what macros need.** Functions compile; `x = expr` compiles `expr` but doesn't run it, so `x` is *lazy*; imports are checked recursively. Macro expansion does run, because expanding *is* the meaning of a macro use, and a macro may use values defined before it (`table = ...`, then a macro that reads `table`). So before a macro runs, the checker computes the lazy values its code can reach (the globals it and the functions it calls read, the closures it holds), dependencies first, each once, **with effects forbidden**: it runs them interpreted, where every effect passes through one of three places (a primitive marked as an effect, such as `print`, `fail`, `spawn` or `await`; an FFI call; a host function), and the first effect, or any error, stops it and leaves the value to the run. So `table = list(1 2 3):map((x) = x * 10)` is computed, and `x = await(task)` never is (it can't hang the checker), and a macro that needs it says so: `'x' is computed only when the program runs`. A value no macro reaches is never computed at all. A consequence: a macro that only exists after running code (`m = make_macro()`) is unknown to the checker.
- **The command line**: `cosl [options] program.cosl [arguments...]`, `cosl -e code [-e code...]` (several `-e` are lines of one program; errors say `-e:line`), `cosl -` (the program from standard input); `--check` works with each. The program's arguments are the global `arguments`, a list of strings (the prelude's is empty, so the checker and the editor know the name). `cosl --help` lists the options.
- **Undefined names** are found statically: the lowerer binds globals late, so the checker collects every global reference and reports the ones no definition, import or prelude provides.
- **Recovery**: a reader error skips to the next line that starts in column 0 (where top-level definitions begin), so one broken brace does not hide the rest of the file. Unclosed `(`, `[`, `{` and `"` point at the opener.
- Native builds only (recovering from one problem to report the next needs `setjmp`).

### 15.2 Spans: where every form came from

The reader is lossy on purpose (infix, `.field`, `{ }`, `else` all vanish into S-expressions), so the checker records **spans** while reading, only when checking (normal runs pay nothing):

- **Atoms have no identity** — symbols are interned, numbers are immediates — so a span lives on the cons cell that *holds* an element: **span(cell) = byte range of `HEAD(cell)`**. That gives a distinct range to each occurrence of `x`, and to every nested form through the cell holding it.
- `alias_blocks` keeps the text's length byte for byte (`else` becomes 4 spaces; a folded line break becomes a soft newline that counts as a line but does not end one), so **every reader offset is a source-file offset**.

### 15.3 `analyze(text path at fuel)`

The one primitive the tooling needs. It checks `text` as if it were the file at `path` and returns plain data:

```
(diagnostics symbols hover definition references completions tokens)
  diagnostic = (start end line "message" "file")   byte offsets into text
  symbol     = ("name" start end kind)              top-level bindings; kind is function / variable
  hover      = the desugared S-expression at byte offset `at` and its residual (15.5), or nil (pass -1 to skip)
  definition = ("file" start end) of the name at `at`: in this text or in another file, or nil
  references = ((start end) ...)                    every use of that name in this text
  completions = (("label" kind) ...)                for the text just before `at`; kind = function variable field module folder
  tokens      = ((start end role) ...)              every colored span; role = function variable parameter captured keyword macro
                                                    call primitive operator namespace string number constant comment
```

It runs the check in a **forked child process**, which starts from exactly the prelude's definitions. So nothing the checked file defines reaches the caller, nothing it allocates outlives the call (compiling never frees `Fn` ids or perm space), and a checker crash on half-typed code comes back as one diagnostic instead of killing the editor's server.

**Fuel.** `fuel` is what the whole analysis may spend, in milliseconds of CPU time, so a busy machine gives the same answers as an idle one (time spent waiting, in `sleep` or `receive`, burns it ten times slower). It is one tank for everything the analysis runs: the check (macros, values computed while compiling), then for a hover the file's run, which may use half of what is left, and the residual, which gets the rest. Out of fuel, the check is one diagnostic (`out of fuel: checking took more than N ms`), the run stops where it is with what it defined so far, and the residual is left out. The server sets it once (`fuel` in `tools/lsp.cosl`).

### 15.4 The server: `tools/lsp.cosl`

```bash
./cosl tools/lsp.cosl     # LSP over stdin/stdout
make test-lsp           # end-to-end protocol test (python3)
```

Written in COSL (~300 lines plus `tools/json.cosl`): `Content-Length` framing, JSON in and out, and translation between `analyze`'s byte offsets and LSP positions (UTF-8 when the client offers it, UTF-16 otherwise). It supports full-document sync, diagnostics, document symbols, **go to definition** (into other files too: `.mods.vec.add`, or `v.add` with `v` bound to a module, opens that module at `add`), **find references** and **rename** within a file, **semantic coloring by role** (below), **completion** (names in scope; after `.` or `x.` the fields of a module or `{ ... }` namespace, respecting a module's private names; after a leading `.` the modules and folders next to the file and on `COSL_PATH`; after `x:` the functions to pipe into), and **hover that teaches**: what the name under the cursor is, then the desugared form and what is left of it once the file has run — hover `x == 0` and see `(== x 0)`, hover a `+` and see the whole `(+ (sq 3) w)` (a way to learn the reader laws while editing), and under it its residual (15.5).

**What hover says about a name** comes from one source per kind of name, so it can't drift from the code:
- **a function or value written in COSL** — yours, a module's, or the prelude's: **the comment lines right above its definition**, under its signature line. That is the whole convention for documenting COSL code: write the comment where the definition is. A module's documentation is the comment its file starts with, shown when you hover a name bound to the module.
- **a primitive** (`+`, `head`, `open`, `spawn`...): its entry in `g_prim_docs`, next to the primitive table (usage, then a sentence).
- **a special form** (`=`, `if`, `{ }`, `quote` / `'`, `.`, `and`, `or`, `import`, `defer`, `&`): `special_doc`.
- **a local**: what the compiler knows — a parameter, a local of this function, a value captured from an outer function, or the function itself — and the line it is bound on.

```
; Count from n, `step` at a time.        hover `counter` anywhere:
counter (n) = { ... }                       counter (n)
                                            Count from n, `step` at a time.
```

Point your editor at it as a stdio language server for `*.cosl` files. For Neovim, `tools/cosl.lua` does it all (filetype, server, colors):

```lua
dofile(vim.fn.expand("~/dev/col/tools/cosl.lua")).setup({ root = "~/dev/col" })
```

**Colors by role, colorForth-style.** The way colorForth colors a word by what happens to it, COSL colors a word by the role the compiler gave it while lowering: **where names are born** (definitions and parameters), **what a closure captures** from an outer function (closures are all you need, and capture is otherwise invisible), the **special forms** (`if`, `quote`, `import`, …) and **macros** that shape code, what gets **called** (your functions, the built-in **primitives**, **operators**), **modules**, **literals** and `nil true false`, and readable **comments**. A plain use of a value gets no color at all, and the brackets `( ) [ ] { }` are a little faint (indentation already shows the structure). These are a Lisp's own categories — head position, special form or macro or function, bound here or captured — so nothing is guessed from the text. The server sends them as LSP semantic tokens (types `function variable parameter namespace macro string number comment keyword operator enumMember`, modifiers `declaration captured defaultLibrary`), so Neovim shows them as `@lsp.mod.declaration.cosl`, `@lsp.type.keyword.cosl`, `@lsp.typemod.function.defaultLibrary.cosl`, ….

**Themes for free.** Each role takes its color from the standard highlight group whose *meaning* matches, so every colorscheme works, and base16 themes, which assign their 16 slots by meaning, work by design:

| Role | Group | base16 slot |
|---|---|---|
| definition (+ bold) | `Identifier` | base08 red: colorForth's red for definitions |
| captured (+ italic) | `Identifier` | base08 red, slanted: a name born elsewhere |
| special form | `Keyword` | base0E purple |
| macro | `PreProc` | base0A yellow: colorForth's yellow for compile time |
| call | `Function` | base0D blue |
| primitive call | `Special` | base0C cyan |
| operator | `Operator` | |
| module | `Include` | base0F brown |
| string / number / constant | `String` / `Number` / `Constant` | base0B / base09 / base09 |
| comment | `Comment` | base03 |
| brackets (a little faint) | `NonText` | base03 |

Links can't add bold or italic, so `tools/cosl.lua` copies the group's colors and adds the attribute, again on every `:colorscheme`. Each color is also held to a minimum contrast against the background (4.5:1 for the roles, 3.5:1 for the brackets so they stay faint but visible), moving toward the theme's text color when a theme is too pale. Override any role with `setup({ colors = { macro = { from = "Keyword" } } })` or a fixed color (`{ fg = "#87af5f" }`). Classic Vim themes often give several of these groups one color (`Include` a shade of `PreProc`, say), so two roles can share a hue there; base16 keeps them apart.

JSON `\uXXXX` escapes decode to UTF-8 (surrogate pairs included) via `string_from_bytes`, so clients that escape non-ASCII text get the same positions as clients that send raw UTF-8.

**How names resolve: the compiler says.** There is no second resolver. While checking, the lowerer records a fact on each source cell it resolves (`NameFact` in cosl.c): this `x` is a local, a capture, a global, a primitive, a macro, a special form, a field, a module path; this one is where a name is born, with a declaration id shared by every use of it. Definition, references, rename, completion and coloring are all readers of those facts, so they agree with what the program means by construction, macro expansion included: a use inside a macro's expansion is found among the cells the macro was given. Rename edits just the name, including the `x` inside `.x` and `.x.f`. References and rename cover the current file, not the other files that import it.

### 15.5 Hover runs the code: the residual under the cursor

Static answers say what a form *is*; hover also says what it *does*. When the file checks clean, `analyze` forks once more and that process **runs the file for real**, in a fresh world, with stdin and stdout on `/dev/null`. Then it takes the form under the cursor and replaces every subform whose names are all globals by its value, leaving code that depends on parameters or locals as code — the residual, what partial evaluation leaves once the known parts are known:

```
step = 2 * 3
f (n) = { n + step * 2 }      hover the +:   (+ n (* step 2))
                                             ; => (+ n 12)
```

Calls in head position stay names, function values stay names, and a form whose own effect is a primitive's (`fail`, `write`, …) is not re-run. A file that runs on and on (a server, a game loop) is stopped where it is when it has burnt half the fuel left (15.3), with what it defined so far; a residual that runs on and on, or a crash, costs only the residual. `--check` never runs anything.

Next: diagnostics for fields a namespace doesn't have (`v.square` on a module that keeps `square` private).

## 16. Ahead-of-Time Compilation to C

```bash
make libcosl_aot.o                              # the runtime, once
./cosl --emit-c program.c program.cosl          # the program's whole version graph, as C
cc -O2 program.c libcosl_aot.o -o program -lm -ldl -pthread
./program arguments...
```

The version graph is static: a version's key is the partial evaluator's facts, so `--emit-c` compiles every version reachable from the top-level statements without running the program, then the continuation of every known call for each kind its callee can return (a closure, with the one function its returns agree on), then fuses every loop of the graph (with no run to measure, every compiled version counts as hot), until nothing new appears (`aot_compile_graph`). The partial evaluator folds top-level values into code, as the JIT does in a run, so `--emit-c` computes the values each version reads first, with effects forbidden (§15.1). No top-level statement runs.

Each version is then written as one C function, a **superinstruction**: its threaded handlers' C bodies (`mkstencils.lua` records them) glued in order, the registers locals across the whole version, a step to the next handler a `goto`, and so is a branch inside the version; a jump to another version stays a jump through the tape, since the runtime re-patches those (to a fused loop, say). Operands stay in the tape, so the runtime fills them in as always: other versions' addresses, exits, counters, constants. Versions of the same shape (the same handlers, the same branches inside) share one function. The file is plain C written against the stencils' own prelude and linked with the runtime (`libcosl_aot.o`): the program has the two stacks, the primitives, the dispatcher, the JIT's fusion. It runs in the threaded mode; each version it builds whose shape is in the file gets that C at its entries (`aot_attach`), and any other (a `promote`d loop, a callee known only at run time) runs as a threaded tape, so a program compiled ahead of time is always correct.

Linking rather than including the runtime matters: in one file with the generated code, the runtime's small helpers get hundreds of new callers, lose inlining in the runtime's own hot paths, and threaded dispatch slows down by a third.

What it buys (`tests/bench.cosl`, one benchmark a program, best of 5): sum-to 0.03 s (threaded 0.20, native JIT 0.05), reduce 0.12 (0.91, 0.14), reverse 0.28 (0.36, 0.29), virtual tuples 0.03 (0.17, 0.02), closure OOP 0.07 (0.46, 0.06): clang optimizing whole fused loops matches or beats copy-and-patch, and with no `PROT_EXEC` at all, so this is native speed where the JIT can't run. Still threaded: the metatraced VM (its loop's shape depends on `promote`d values) and the float OOP loop. `make test` compiles all of `tests/test.cosl` this way and checks it bit-exact.

