# COL (*Cedric's Own Lisp*, nicknamed *Jules*) — Language Reference & Deep Dive
### *Why COL Is Lisp, and Why Closures Are All You Need*

**COL** (**C**edric's **O**wn **L**isp — nicknamed **Jules**, *Julia's son*, file extension `.jul`, standalone native binary `./jules` & `359 KB` WebAssembly binary `./jules.wasm`) is a functional, immutable, GC-free, multi-threaded actor Lisp dialect and BBVBT (*Basic Block Versioning Based Tracing*) JIT compiler written in ~7,500 lines of tight C11 ([lisp.c](file:///home/cedric/dev/col/lisp.c) + [jit.h](file:///home/cedric/dev/col/jit.h)) and Lua 5.4 ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua)).

On the surface, COL is written in **C-expressions** (*Cedric's expressions* — C-like glued syntax over Lisp S-expressions): `do ... else ... end`, `p1.add(p2).dot(p1)`, `prog[p+1]`, `(x*o.x)+(y*o.y)`, `choose`, and indentation-friendly statement lines without outer parentheses. Underneath, **every single C-expression disappears in the reader into pure McCarthy S-expressions**. Neither syntax closures, nor the compiler, nor the JIT ever know surface sugar existed.

---

## 1. First Principles: The Four Axioms of COL

1. **COL Is Homoiconic S-Expression Lisp**:
   Code and data are the exact same S-expressions (`PAIR` cons lists, `SYM` symbols, 63-bit integers, strings, booleans, `nil`, and `[...]` vectors). There is **no** separate `macro` keyword, **no** `quasiquote`, **no** `unquote`, and **no** `splice` sub-language: a syntax transformer is literally an ordinary `let` closure whose parameters are marked `quote(param)` (receiving unevaluated S-expressions at compile time and building code with ordinary `list`, `cons`, `append`, and `quote`).
2. **Closures Are All You Need (`(fn, env)`)**:
   Functions, anonymous lambdas, structs/records, namespaces, objects with methods, callable objects, staged curried builders, runtime types (`Int`, `Pos`, `Maybe(Str)`, `Vec2T`, `Point2D`), syntax transformers (`unless`, `choose`, `for`), DSL scopes (*Cedric's device*), and **multi-threaded actors (`actor`, `spawn`, `promise`)** are **all one single runtime entity**: an immutable closure `[HDR(FN, n), Fn*, v_0, ..., v_{n-1}]`. There is no class table, no prototype chain, no hash-map object, no separate `namespace` tag, no separate `macro` or `deftype` form, and no separate `actor` / `channel` / `future` value tag.
3. **Ordered Environments = Free C-Struct Memory Layout**:
   Because every closure's `Fn*` descriptor interns its ordered captured/exported field names into a `shape_id` `(k_0 ... k_{n-1})`, every closure's environment `env` doubles as a fixed-offset C struct. Field projection `obj.x` compiles to a single constant-offset load (`UPVAL(obj, i)`) when materialized, and dissolves into **raw CPU registers (`0` heap bytes)** when unescaped (`VObj` partial evaluation).
4. **Immutability + Dual Stacks (`a` & `b`) + Stack-Tip `grow` = Zero GC**:
   Every value is immutable, so old objects can never be mutated to point to newer objects. COL runs on two contiguous bump-pointer stacks (`a` for scratch, `b` for escaping results) that swap roles across nested scopes, paired with a 1-word fat-slice `vec` (`[...]`) whose `grow(vec item)` primitive bumps in $O(1)$ directly at the active stack tip (*"stacks on stacks"*). Scratch allocations die in $O(1)$ on return; long-running tail loops compact live roots geometrically via `tidy` with **zero mark/sweep garbage collector**.

```mermaid
flowchart LR
  SRC[".jul C-Expressions"] -->|"alias_blocks + Glue Reader"| SEXP["Pure Lisp S-Expressions"]
  SEXP -->|"Lazy Syntax Closures (quote params)"| EXP["Core 9-Form Lisp AST"]
  EXP -->|"Dual-Stack ANF Lowerer"| ANF["Homoiconic ANF S-Expr IR + Cut Liveness"]
  ANF -->|"SBBV + Stitch/PE + VObj + Tarjan SCC"| SPEC["Fused Specialized ANF S-Expr IR"]
  SPEC -->|"Post-PE Linear-Scan RegAlloc"| ALLOC["Homes: r0..r4 + fp Spill Slots"]
  ALLOC -->|"3-Category Copy-and-Patch (143 Stencils)"| X86["x86-64 Native Code"]
```

---

## 2. C-Expressions $\to$ S-Expressions: The Complete Reader Laws

**C-expressions** (*Glue Rule + Lisp S-expressions*) get their name for three reasons at once: they are **C**edric's expressions, they read like everyday **C**-family calls/indexing/fields (`f(a b)`, `prog[p+1]`, `o.x`, `a + b * c`), and **C**losures are all they evaluate to. The entire C-expression reader reduces to **four block-word aliases**, **two structural Lisp line/block rules**, and **the Glue & Pratt Infix Rules**.

### 2.1 Token-Level Block Aliases (`alias_blocks`)

Before reading tokens, a compact token pass ([lisp.c](file:///home/cedric/dev/col/lisp.c#L758-L824)) swaps four standalone block words plus lone `=` (ignoring strings, `;` comments, `.field` / `:method` names, `(do ...)`, and `quote(...)`):

| Surface Word | Token Alias | Purpose |
|---|---|---|
| `do` | `{` | Opens a `(do ...)` block (unless preceded by `(`, `.`, `:`, or `quote`) |
| `end` | `}` | Closes a `(do ...)` block |
| `else` | `} {` | Closes the current block and opens the alternate block |
| `also` | `} {` | Identical to `else` for the reader; expresses *"and here is the next block"* for multi-block DSL headers |
| lone `=` | *(space)* | **Pure whitespace** (leaving `==`, `!=`, `<=`, `>=`, strings, and `quote(=)` untouched!): unlocks `let x = 42`, `let x=42`, `let sq (n) = n*n`, `let p = Vec2(1 2)`, and keyword-style `tag width=800 height=600` $\to$ `(tag width 800 height 600)` with zero extra syntax rules! |

Because `else` and `also` are pure token aliases for `} {`, the reader does **not** even know what `if` is — any function, macro, or `activity` taking two or more blocks gets `do ... else ... end` and `do ... also ... end` for free, and `{ ... }` and `do ... end` can be mixed freely.

### 2.2 The Two Line & Bracket Rules (`glue? = false` $\implies$ Lisp)

1. **A line is a list**:
   - A line with two or more space-separated expressions `f a b` reads as `(f a b)`.
   - A line with a single expression `x` reads as `x` (so bare values like `acc` or `(f a b)` on their own line are **not** double-wrapped as `(acc)`).
2. **Braces are `do`, brackets are `vec`**:
   - `{ e1 e2 ... }` (and `do e1 e2 ... end`) reads as `(do e1 e2 ...)`.
   - `[e1 e2 ...]` reads as `(vec e1 e2 ...)`; `[]` reads as the empty fat-slice vector `EMPTY_VEC`.

### 2.3 The Unified Glue Rule (`glue? = true` $\implies$ Infix / Postfix)

Every delimiter and operator in COL is governed by **one single bit** — whether there is whitespace before the next token ([lisp.c](file:///home/cedric/dev/col/lisp.c#L583-L699)):

```lisp
let glue? = (if next_is_space?() false true)
let behaviour = (if glue? quote(INFIX) quote(LISP))
```

| Construct | Spaced (`glue? = false` $\to$ **Lisp**) | Glued (`glue? = true` $\to$ **Infix / Postfix**) | Desugared S-Expression |
|---|---|---|---|
| **Calls `(`** | `f (g x)` | `f(a b)` | `(f (g x))` vs `(f a b)` |
| **0-arg calls** | `(thunk)`, `(o.m)` | `thunk()`, `o.m()` | `(thunk)`, `((. o m))` (identical!) |
| **Chained calls** | `((make-adder 3) 4)` | `make-adder(3)(4)` | `((make-adder 3) 4)` |
| **Dot `.`** | — | `o.x`, `p1.add(p2).dot(p1)` | `(. o x)`, `((. ((. p1 add) p2) dot) p1)` |
| **Colon `:`** | — | `xs:grow(4):reverse()`, `0.0:Math.cos()` | `(reverse (grow xs 4))`, `((. Math cos) 0.0)` |
| **Index `[`** | `f [1 2]` | `prog[p+1]`, `m[i][j]` | `(f (vec 1 2))` vs `(nth prog (+ p 1))` |
| **Explicit `quote`** | `(quote x)` | `quote(x)`, `quote((a b))` | `(quote x)`, `(quote (a b))` |
| **Unary `-`** | `(- x)` | `-x`, `-o.x`, `-(a + b)` | `(- x)`, `(- (. o x))`, `(- (+ a b))` |
| **Infix math & logic** | `+ a b`, `and a b` | `a + b * c`, `x*o.x + y*o.y`, `i + 1 <= n and n % 2 == 0` | `(+ a (* b c))`, `(+ (* x (. o x)) (* y (. o y)))`, `(and (<= (+ i 1) n) (== (% n 2) 0))` |
| **Infix grouping** | `(thunk)` (0-arg call) | `(a + b) * c`, `(-x):str()` | `(* (+ a b) c)`, `(str (- x))` |

#### Four Exact Consequences of the Glue & Infix Rules

1. **Homoiconic 6-Level Math & Logic Precedence (Spaced *or* Glued)**:
   Postfix chains (`.field`, `:fn(args...)`, `(args...)`, `[idx]`) bind tightest left-to-right, followed by unary `-x`, then standard left-associative binary precedence:
   `* / %` $>$ `+ -` $>$ `< <= > >=` $>$ `== !=` $>$ `and` $>$ `or`.
   Every binary operator works **either** glued (`a+b`, `x*o.x`) **or** symmetrically spaced on the same line (`a + b`, `x * o.x + y * o.y`), desugaring straight into pure prefix S-expressions (`quote(a + b * c)` $\to$ `(+ a (* b c))`).
   - **Asymmetric `<space>-x`** (`f(a -1)`, `[1 -2 3]`) starts the **next** argument `-1` / `(- x)`, whereas `f(a - 1)` and `f(a-1)` pass 1 argument `(- a 1)`!
   - **Leading operators keep full Lisp power**: `(+)` (`0`), `(+ 1 2 3)`, `+ a b`, `xs:reduce(+ 0)`, `map(- xs)`, and `let add = +` all continue to work with zero `(op)` ceremony!
2. **Grouping `(a+b)` vs 0-Arg Calls `(thunk)` / `(o.m)`**:
   Only a **binary infix operator** inside single-element parentheses (`(a+b)`, `(n%2)`) sets `was_infix = 1` ([lisp.c](file:///home/cedric/dev/col/lisp.c#L587-L677)) and unwraps as arithmetic/comparison grouping `(+ a b)`. Any non-binary expression wrapped in `(...)` — `(thunk)`, `(o.m)`, `(f(x))`, `(v[i])` — remains a normal Lisp 0-arg call (`(thunk)`, `((. o m))`, `((f x))`, `((nth v i))`), identical to `thunk()` or `o.m()`.
3. **`snake_case` Identifiers & Unambiguous `-` Subtraction**:
   COL uses **`snake_case`** (`but_last`, `read_line`, `c_open`, `f64_vec`) — never kebab-case — so `-` is never visually or syntactically ambiguous with minus. Every binary operator (`+`, `-`, `*`, `/`, `%`, `<`, `<=`, `>`, `>=`, `==`, `!=`) follows the exact same uniform Glue Rule (`a-b` $\to$ `(- a b)`, `n-1` $\to$ `(- n 1)`, `edge.x-nc.x` $\to$ `(- (. edge x) (. nc x))`, with negative literals `-5`/`-0.5` and scientific exponents `1.5e-2` intact).
4. **Why Definitions Keep Their Lisp Space (`let f (a b)` vs `f(a b)`)**:
   Under the Glue Rule, gluing `f(a b)` *always* means `(f a b)` (*"call `f` on `a` and `b`"*). Closure definition headers are Lisp forms, not calls, so they keep the space before their parameter list:
   - `let f (a b) do a+b end` $\to$ `(let f (a b) (do (+ a b)))` (4 parts: named closure `f`)
   - `let (a b) do a+b end` $\to$ `(let (a b) (do (+ a b)))` (3 parts: anonymous closure)
   - `let y f(a b)` $\to$ `(let y (f a b))` (3 parts: call `f(a b)`, bind result to `y`!)
   *(If you accidentally glue `let f(a b) do ... end` as a definition statement, the compiler catches it immediately with `put a space before '(' in function definitions: let name (args) do ... end`.)*

### 2.4 `.` vs `:` — Closure State vs Universal Method Piping

Traditional Lisps suffer from **"inside-out parenthesis soup"** — reading `(but_last (reverse (grow (grow xs 4) 5)))` backwards from the innermost expression outward, or bolting on `->` / `->>` threading macros. Mainstream OOP languages (`Python`, `JS`, `Rust`, `Java`) read left-to-right, *but* lock methods inside classes or traits: you cannot write `"hello":my_fn()` or `16.0:my_fn()` unless `my_fn` was pre-registered on that type.

COL solves both in ~25 lines of reader code ([lisp.c](file:///home/cedric/dev/col/lisp.c#L976-L1018)) with a razor-sharp distinction between **`.`** and **`:`**:

| Operator | Meaning | Desugars To | Use Case |
|---|---|---|---|
| **`obj.x` / `obj.m(a)`** | **Reach inside a closure's lexical state** | `(. obj x)` / `((. obj m) a)` | Struct fields & OOP methods that close over private state (`p1.x`, `p1.add(p2).dot(p1)` — **no `self` argument needed!**) |
| **`val:fn(a b)` / `val:Ns.fn(a)`** | **Pipe `val` as arg 1 into any callable in scope** | `(fn val a b)` / `((. Ns fn) val a)` | Chaining *any* primitive, unified `Seq` (`List` + `Vec`) helper, user function, type closure, FFI/namespace fn, or syntax macro |

```lisp
; Unified left-to-right pipelines on Vec, List, Str, Float, FFI namespaces, & closure objects:
[1 2 3]:grow(4):grow(5):reverse():but_last()                 ; => [5 4 3 2]
[1 -2 3 -4 5]:filter(Pos):map((let (x) x * 10)):reduce(+ 0)  ; => 90
list(1 2 3 4):filter((let (x) x % 2 == 0)):map((let (x) x + 100)) ; => (102 104)
"hello-world":replace("-" "_"):len()                         ; => 11
16.0:sqrt():int():str()                                      ; => "4"
0.0:Math.cos():int()                                         ; => 1
p1.add(p2):keys():len()                                      ; => 4   (mix `.` and `:` freely!)
[10 20 30]:reverse()[1]                                      ; => 30  (mix `:` and `[idx]`!)

; Every function or macro you write is immediately a chainable method on EVERY type:
let clamp (x lo hi) choose {
  x < lo  lo
  x > hi  hi
  x
}
let score 142:clamp(0 100):str()                             ; => "100"
```

Because `val:fn(a b)` vanishes in the reader into `(fn val a b)` (and `map`, `filter`, and `reduce` accept the sequence in either position, specialized at compile time by SBBV in **0 instructions**):
- **Zero runtime method lookup, zero vtables, and zero wrapper closures.**
- **100% homoiconic**: syntax macros see ordinary `(fn val a b)` S-expressions, and SBBV + PE + `VObj` fuse entire `:filter(...):map(...):reduce(...)` and `:grow(...)` chains directly into CPU registers.

---

## 3. The Complete Core of COL: 9 Special Forms

Strip away the reader and the ~65-line Lisp prelude, and the entire COL compiler ([lisp.c](file:///home/cedric/dev/col/lisp.c)) recognizes only **9 reserved special forms** (plus `.` from `o.x`, `&` for variadic rest parameters, and legacy `fn` as an alias for closure `let` — **`macro` is not even a keyword!**):

| Form | Syntax | Semantics |
|---|---|---|
| **`quote`** | `quote(expr)` / `(quote expr)` | Returns `expr` unevaluated as S-expression data (atom or list tree) in $O(1)$ with 0 runtime allocations; in `let` parameter lists (`quote(x)`), marks unevaluated AST parameters (syntax closures!). |
| **`let`** | *4 unified shapes (Section 4)* | Binds immutable values, named closures, anonymous closures, syntax closures (`quote(param)`), and field-exporting namespace/object closures. |
| **`if`** | `if cond then [otherwise]` | Evaluates `then` if `cond` is truthy (anything except `nil` and `false`), else `otherwise` (defaults to `nil`). |
| **`and`** | `and e1 e2 ...` | Short-circuit conjunction: returns first falsy (`nil`/`false`) value, or the last value (`true` if 0 args). |
| **`or`** | `or e1 e2 ...` | Short-circuit disjunction: returns first truthy value, or the last falsy value (`false` if 0 args). |
| **`do`** | `do s1 s2 ... end` / `{ ... }` | Lexical block: evaluates statements sequentially in a nested dual-stack scope and returns the final statement's value (even if the final statement is `let x val` or `let f (a) ...`). |
| **`defer`** | `defer call args...` / `defer do ... end` | Pushes a cleanup thunk executed in LIFO order when the enclosing lexical block (or top-level file, or runtime error handler!) exits. |
| **`import`** | `import "file.jul"` | Idempotently loads `"file.jul"` (resolved relative to the importing file's directory via `realpath`) once at top level. |
| **`.`** | `obj.field` / `(. obj field)` | Projects `quote(field)` from `obj`'s closure environment: lowers directly to `get(obj quote(field))`. |

---

## 4. Unified `let`: *"Closures Are All You Need"*

In COL, there is no `def`, `define`, `fun`, `lambda`, `struct`, `class`, `record`, `module`, `ns`, `deftype`, or `macro` keyword. **`let` handles every single abstraction in the language**, distinguished cleanly by S-expression shape and parameter shape:

| Surface Form | S-Expression Shape | Arity & 2nd Element | Compiles To |
|---|---|---|---|
| **`let { ... }`** | `(let (do ...))` | **2 parts** | Closure exporting its `let` bindings as ordered `.field`s |
| **`let x val`** | `(let x val...)` | **3+ parts**, symbol `x` | Eager immutable value binding (delivers `val` if last in block) |
| **`let (a b) { ... }`** | `(let (a b) body...)` | **3+ parts**, list `(a b)` | Anonymous closure (`()` for 0 args, `(a & xs)` for variadic) |
| **`let f (a b) { ... }`** | `(let f (a b) body...)` | **4+ parts**, symbol + list | Named self-recursive closure (statement, field, or expression!) |

And inside any closure parameter list `(p_1 p_2 ...)`, **three parameter shapes** unify ordinary functions, typed functions, and compile-time syntax macros with **zero** extra syntax rules:

| Parameter Shape | Example | Semantics |
|---|---|---|
| **Bare name `x`** | `let add (a b) ...` | Ordinary evaluated runtime argument (`& xs` for variadic list). |
| **Typed `T(x)`** | `let add (Int(a) Pos(b)) ...` | Evaluated runtime argument checked at entry via `let a the(Int a)` (elided by SBBV + PE!). |
| **Quoted `quote(x)`** | `let unless (quote(t) quote(b)) ...` | **Syntax closure (macro!)**: receives unevaluated S-expression ASTs (`& quote(xs)` for variadic ASTs) at compile time and splices the returned S-expression; **also** remains a real first-class closure value at runtime (`type(unless) == "function"`)! |

### 4.1 How Every Closure Is Physically a Namespace (and Vice Versa)

Every closure on the heap has the **exact same physical word layout**:

```
Word 0: HDR(FN, ncaps)          ; tag = FN (2), length = number of env slots
Word 1: Fn *descriptor          ; code entry + cuts + shape_id + env_names[] + env_fn_ids[]
Word 2: env[0]                  ; 1st captured variable OR 1st exported `let` field
  ...
Word 2+n-1: env[n-1]            ; nth captured variable OR nth exported `let` field
```

This single representation gives COL four deep unifications simultaneously:

#### A. Structs & Objects with Methods (`let { ... }`)
```lisp
let Vec2 (x y) let {
  let x x
  let y y
  let add (o) Vec2(x + o.x  y + o.y)
  let dot (o) x * o.x + y * o.y
}

let p1 Vec2(3 4)
let p2 Vec2(10 20)
p1.add(p2).dot(p1)        ; => 135
keys(p1)                  ; => (x y add dot)
```
When `let { ... }` has no trailing anonymous `let (...)`, its `Fn*` (`make_ns_desc`, interned by `(shape_id, env_fn_ids)`) is compiled as the 1-arg lookup function `(k) -> get(self k)`:
- `p1.x` $\equiv$ `get(p1 quote(x))` $\equiv$ **`p1(quote(x))`** $\to$ `3`!
- Because `p1` *is* a 1-arg function from field names to field values, **`quote((y x)):map(p1)` returns `(4 3)`** directly!
- Structural equality `==` works uniformly on closures: two closures with the same `Fn*` (or `is_ns` `shape_id`) and `==` environment slots are `==`.

#### B. Callable Objects (`let { ... let (args) ... }`)
When the **last** line inside `let { ... }` is an anonymous `let (args) ...`, the compiler compiles a single `Fn*` (`compile_fn_seeded`) whose code is that trailing closure and whose environment is seeded with all the exported `let` fields in declaration order:
```lisp
let Counter (value) let {
  let value value
  let bump (d) Counter(value + d)
  let (x) value + x
}

let c Counter(100).bump(25)
c.value                   ; => 125  (inspectable field!)
c(7)                      ; => 132  (directly callable!)
keys(c)                   ; => (value bump)
```

#### C. Every Ordinary Closure's Lexical Environment Is Inspectable
Even a plain lambda `let (x) x * step + bias` has its captured lexical variables recorded in `Fn->shape_id` and `Fn->env_names`:
```lisp
let make_stepper (step bias) {
  let (x) x * step + bias
}
let st make_stepper(7 3)
[st(5) st.step st.bias keys(st)]   ; => [38 7 3 (step bias)]
```

#### D. `let { ... }` Chains as Inspectable Curry & Staging Boundaries
In ML or Haskell, partially applying `f(a)(b)` produces an opaque black-box thunk. In COL, chaining `let { ... }` stages makes every curry boundary simultaneously **callable**, **inspectable as a struct**, and a **partial-evaluation staging boundary** (precomputing stage invariants once into `env`, or dissolving all stages to 0 allocations via `VObj` when called in a loop):
```lisp
let Linear (m) let {
  let m m
  let (c) let {
    let m m
    let c c
    let (x) m * x + c
  }
}

let ray Linear(3)(10)
[ray.m ray.c ray(4) Linear(3)(10)(4)]   ; => [3 10 22 22]
```

---

## 5. Syntax Closures (`quote` Parameters) & Cedric's Device (`activity`)

### 5.1 Why `macro` Disappeared: Closures *Are* Macros

In traditional Lisps, programmers reach for `defmacro` for two completely different jobs:
1. **Zero-cost staging & inlining** (type predicates, combinators, small wrappers). In COL, **ordinary closures + SBBV/PE + `VObj` already do this at zero runtime cost**, so types and staged combinators are just normal `let` closures (Section 6).
2. **Binding new lexical names or custom clause syntax before variable resolution** (`activity`, `choose`, `for`, `unless`).

Even for job #2, a macro is physically nothing more than **a closure from S-expressions to S-expressions** (`[HDR(FN, 0), Fn*]`, `fn->is_macro = 1`). Instead of inventing a separate `macro` keyword (or `quasiquote`/`unquote`/`splice` template sub-language), COL writes syntax closures with the **exact same `let`**, marking unevaluated AST parameters with `quote(...)` ([lisp.c](file:///home/cedric/dev/col/lisp.c#L1515-L1578)):

```lisp
let unless (quote(test) quote(body)) {
  list quote(if) test nil body
}

let each (quote(items) quote(names) quote(body)) {
  list quote(reduce) list(quote(let) cons(quote(_) names) body) nil items
}

let for (quote(name) quote(in) quote(items) quote(body)) {
  list quote(each) items list(name) body
}
```

- **In call position** (`unless cond { ... }`), `expand_form(s, e)` invokes the closure at compile time on the unevaluated argument S-expressions and compiles the returned S-expression.
- **In value position** (`type(unless)` $\to$ `"function"`, `let my_unless unless`, or passing `unless` to a higher-order function `apply2(unless quote(x) quote(y))` $\to$ `(if x nil y)`), **it is a genuine first-class closure**!
- Syntax closures work both at top level and lexically inside any `{ ... }` or `let { ... }` block.

Multi-way **`choose`** (where each line in `choose { ... }` is `test answer...` and the final line is the fallback, turning into nested `if`s at compile time with zero runtime cost) is a 10-line helper closure + 1-line syntax closure:

```lisp
let collatz (n steps) choose {
  n == 1      steps
  n % 2 == 0  collatz(div(n 2) steps + 1)
  collatz(n * 3 + 1  steps + 1)
}
```

### 5.2 Cedric's Device (`with_words` & `activity`) — The Master Idiom of COL

**Cedric's device** ([lisp.c](file:///home/cedric/dev/col/lisp.c#L2545-L2562)) turns *any* lexical vocabulary (`words`) into a zero-pollution, multi-block DSL in **10 lines of prelude Lisp** — using nothing but `let` and `quote`:

```lisp
let %take (n l) { if (or n<=0 empty?(l)) { list() } { cons head(l) %take(n-1 tail(l)) } }
let %drop (n l) { if (or n<=0 empty?(l)) { l } { %drop n-1 tail(l) } }
let with_words (names words parts) {
  let n len(names)
  cons list(quote(let) names cons(quote(do) append(words %drop(n parts)))) %take(n parts)
}
let activity (quote(name) & quote(spec)) {
  let names (if len(spec)==1 list() head(spec))
  let words tail(last(spec))
  list quote(let) name quote((& quote(parts))) list(quote(with_words) list(quote(quote) names) list(quote(quote) words) quote(parts))
}
```

#### How Cedric's Device Works Step by Step (Including Multi-Block `also`!)
Suppose you write an embedded DSL using `activity`:
```lisp
activity with_counter (start) do
  let step (x) do start+x end
  let double_step (x) do 2*step(x) end
end

with_counter 10 do
  step(5)+double_step(3)
end
```
1. `activity` expands to `let with_counter (& quote(parts)) ...`, capturing header parameter list `names = (start)` and vocabulary lines `words = ((let step ...) (let double_step ...))`.
2. Calling `with_counter 10 do step(5)+double_step(3) end` passes `parts = (10 (do (+ (step 5) (double_step 3))))` to `with_words`.
3. `with_words` splits `parts` at `n = len(names)`: `%take(n parts)` extracts the `n` header arguments, and `%drop(n parts)` collects **all** trailing blocks (`do ... end` or multi-block `do ... also ... end`!) inside a single lexical `let` closure:
   ```lisp
   ((let (start)
      (do
        (let step (x) (do (+ start x)))
        (let double_step (x) (do (* 2 (step x))))
        (do (+ (step 5) (double_step 3)))))
    10)
   ```
   When called with `also` (`html_card wf "Goblin" do emit_css("h1" "green") also emit_h1() end`), `%drop(2 parts)` places **every** `do` / `also` block inside the same `words` scope so all phases share the activity's private vocabulary and parameters!
4. **Why it is completely leak-free**: `step` and `double_step` exist *only* inside that closure's lexical scope — zero global variables, zero dynamic-scope mutation, and 100% composable when nested (or even defined locally inside another function!).
5. **Why it runs at bare-metal speed in the BBVBT JIT**:
   - The outer `((let (start) ...) 10)` call has a statically known `Fn*`, so the JIT stitcher **inlines it unconditionally**.
   - `step` and `double_step` become unescaped virtual closures (`VObj`), so **0 bytes are allocated on the heap**.
   - `step(5)+double_step(3)` constant-folds or reduces directly to raw `add` / `imul` machine instructions in registers!

---

## 6. Homoiconic Typing: Types Are Ordinary Closures, Elided by SBBV + PE

In COL, types do **not** require a parallel static type language, a separate AST pass, `deftype` macros, or type-erasure annotations. Because **closures are all you need**, a type `T` is literally an **ordinary 1-argument predicate closure** `let (v) ...` returning a boolean!

### 6.1 Zero-Syntax, First-Class Closure Typing

Every mainstream typed language bolts on a dedicated type-annotation grammar (`a: Int`, `a :: Int`) with a separate type parser that cannot be passed to ordinary higher-order functions at runtime.

COL adds **zero** reader rules for types, and **zero** macros for base types or type combinators. Under the 1-bit Glue Rule, **`Int(a)` is literally `(Int a)`**:
- **As a first-class value**, `Int`, `Pos`, `Maybe(Str)`, `Vec2T`, and `Point2D` are ordinary closures — pass them directly to higher-order functions:
  `filter(Int items)`, `filter(Pos items)`, `filter(Maybe(Str) items)`, `map(Point2D objs)`!
- **Defining a named type is just `let`** (no `deftype` keyword needed!):
  `let Pos And(Int (let (n) do n>0 end))`
- **Single evaluation comes for free**: because `Int`, `Pos`, `Maybe(Str)`, `Vec2T`, and `Point2D` are ordinary closures, `Maybe(Str)(read_line(f))` evaluates `read_line(f)` **exactly once**.
- **In `choose`**, `Vec2T(v)` and `Point2D(v)` are ordinary pattern-match branch guards.
- **In `let` parameter lists**, `let f (Int(a) Maybe(Str name))` (or `Maybe(Str)(name)`) sees `(Int a)` and `(Maybe Str name)` and desugars them directly to `let a the(Int a)` and `let name the(Maybe(Str) name)` at function entry!

### 6.2 Prelude Type Closures, Exact `Record`, Open `Has`, & `the` ([lisp.c](file:///home/cedric/dev/col/lisp.c#L2139-L2192))

| Form | Closure Definition / Meaning |
|---|---|
| **Base type closures** | `Any`, `Nil`, `Int`, `Float`, `Num`, `Bool`, `Str`, `Sym`, `List`, `Vec`, `Seq` (`or List(v) Vec(v)`), `Fn`, `File`, `Ptr` $\to$ 1-arg closures `let Int (v) do type(v)=="number" end`. *(All sequence operations — `empty?`, `head`, `tail`, `len`, `xs[i]`, `last`, `but_last`, `append`, `reverse`, `reduce`, `map`, `filter`, `each`, `for` — work seamlessly on both `List` and `Vec`, preserving container kind and specializing to zero-dispatch loops via SBBV!)* |
| **`Maybe(T)`** | Staged closure returning `let (v) do or v==nil T(v) end`. |
| **`Or(A B)` / `And(A B)`** | Staged union & intersection/refinement closures returning `let (v) do or/and A(v) B(v) end` (`B` can be any refinement closure `(let (n) do n>0 end)`!). |
| **`Shape(ks)`** | Staged closure returning `let (v) do and Fn(v) keys(v)==ks end`. |
| **`Record(T1(f1) ...)`** | Returns a first-class **exact** structural type closure checking `Fn(v)`, exact ordered layout `keys(v) == keys(spec)`, and each field `T1(v.f1)` (also accepts `Record((let do let f1 T1 ... end))`). |
| **`Has(T1(f1) ...)`** | Returns a first-class **open duck-typed** structural closure checking `Fn(v)` and that `v` has at least each required field `f1` satisfying `T1(v.f1)` — extra fields/methods in any order are accepted! |
| **`the(T expr)`** | Syntax closure (`let the (quote(T) quote(expr))`) that evaluates `expr` once; returns its value if `T(v)` holds, or halts via `fail("type error: expected T, got " v)` with exact `file:line` and stack trace. |
| **`let f (Int(a) Maybe(Str b))`** | Typed `let` parameters: any `(T param)` or `(C A param)` in a `let` parameter list desugars to `let param the(T param)` at function entry. |

```lisp
let Pos      And(Int (let (n) n > 0))
let NumOrStr Or(Int Str)
let Vec2T    Record(Int(x) Int(y) Fn(add) Fn(dot))   ; exact layout
let Point2D  Has(Int(x) Int(y))                      ; open duck type!

[-2 0 4 "x" 9]:filter(Pos)                           ; => [4 9]
[Vec2(3 4) Vec3(3 4 5) "nope"]:filter(Point2D)       ; => [{x 3 y 4 ...} {x 3 y 4 z 5 ...}]

let typed_add       (Int(a) Pos(b))  the(Int a + b)
let typed_dot       (Vec2T(u) Vec2T(v)) the(Int u.dot(v))
let typed_manhattan (Point2D(p))     the(Int p.x + p.y)
```

> [!IMPORTANT]
> **`the` and Tail Calls**: Because `the(Int recur(...))` must check the returned value *after* `recur(...)` finishes, wrapping a recursive tail call in `the(...)` makes it a non-tail call. Place `the(...)` on the base-case exit value (`if i>n do the(Int acc) else recur(...) end`), which keeps the loop tail-recursive *and* lets SBBV elide the exit check to 0 instructions!

### 6.3 Why OOP and Structural Typing (`Record` + `Has`) Work Together Seamlessly

In almost every other language, **OOP** and **structural typing** fight each other:
- **Nominal OOP** (C++, Java, Rust traits) gets fixed-offset C-struct memory layout and static method devirtualization, *but* forces rigid class hierarchies, nominal tags, and explicit `implements` / `impl Trait for Type` ceremony.
- **Structural / duck typing** (TypeScript, Python, Go interfaces) lets any value with matching fields/methods satisfy a type without ceremony, *but* pays at runtime with hash tables, fat interface pointers, or polymorphic property caches.

In COL, both fall out of **one single physical representation** — ordered `let do ... end` closures `(Fn*, env)`:

1. **Both Exact (`Record`) and Open Duck-Typed (`Has`) at the Language Level**:
   An object has no `class` tag and no inheritance tree. Use `Record(Int(x) Int(y) Fn(add) Fn(dot))` when you want exact layout equivalence, or `Has(Int(x) Int(y))` when any object carrying `x` and `y` (such as a `Vec2` *or* a `Vec3` with extra fields and methods) should be accepted Go/TypeScript-style without nominal `implements` declarations! Under the hood, even the schema passed to `%record` / `%has` is itself a `let do` closure `{x: Int, y: Int}`.
2. **Nominally Fast at the Machine Level (Fixed C-Struct Offsets + Devirtualization)**:
   Every closure's `Fn*` interns its ordered field list (`shape_id` / `keys_list`) and records the exact `Fn` IDs of its method closures (`env_fn_ids`). When SBBV versions a function entry or loop header on `F_FN(fn_id)`:
   - Constant-list recursion in `%fields-ok`, `%has-key`, and `%has-fields` unrolls completely during Partial Evaluation over the constant `keys(spec)` and `keys(v)` lists, folding both `Record` and `Has` checks to **`true` (`0` machine instructions)**!
   - Field projection `u.x` resolves to a constant C-struct slot offset (`UPVAL(u, idx)`), or a raw CPU register when virtualized by `VObj`.
   - OOP method dispatch `u.dot(v)` resolves `dot`'s exact `Fn` ID from `env_fn_ids`, devirtualizes, and inlines the method body straight into the caller!

### 6.4 How SBBV + PE Turn Runtime Type Closures Into Zero-Cost Static Types (and Faster Code!)

In the JIT ([jit.h](file:///home/cedric/dev/col/jit.h)), homoiconic type closures interact with SBBV and Partial Evaluation in two ways:

1. **Complete Zero-Instruction Elision When Proven by SBBV or `VObj`**:
   - At every function entry (`cut 0`) and loop header, SBBV versions live slots by their `SlotFact` (`F_INT`, `F_VEC`, `F_STR`, `F_FN` + exact `fn_id`, etc.).
   - Inside PE, calls to `Int`, `Pos`, `Maybe(Str)`, `Vec2T` (`Record`), and `Point2D` (`Has`) inline directly; `type(v)` and `keys(v)` constant-fold; constant-list field loops unroll strictly by decreasing list length; and `if true v fail(...)` folds directly to `v`!
   - Result: parameter checks `Vec(items)`, `Int(i)`, return checks `the(Int acc)`, exact `Record` checks `the(Vec2T ...)`, and open `Has` checks `the(Point2D ...)` compile to **zero machine instructions**.
2. **Active Fact Refinement When Reading Untyped (`F_ANY`) Data**:
   - When `v` comes from an untyped container (`let x the(Int items[i])`, where `items[i]` has fact `F_ANY`), inlining `Int(v)` lowers `(== (type v) "number")` to the 1-instruction tag test `(%type? v F_INT)` (`st_br_not_int`), marks the `fail(...)` branch as diverging (`_Noreturn`), and calls `pe_refine` to narrow `v` to **`F_INT`** on the surviving path!
   - Result: writing `the(Int items[i])` **makes downstream arithmetic faster** than untyped code — one tag check at the load unlocks completely unchecked `imul` / `add` stencils for every downstream use of `x`!

#### Verified `--loops` Proof ([tests/test.jul](file:///home/cedric/dev/col/tests/test.jul#L621-L629))

Source COL loop with **7 closure type checks per iteration** (`Vec`, `Int`, `Int`, `Int`, `the(Int acc)`, exact 4-field `Record` `Vec2T`, and open duck-typed `Has` `Point2D`):
```lisp
let typed_hot_loop (Vec(items) Int(i) Int(n) Int(acc)) do
  if i>n do
    the(Int acc)
  else
    let x the(Int items[i])
    let v the(Point2D the(Vec2T Vec2(x i)))
    typed_hot_loop items i+1 n acc+((x*3)+v.y)
  end
end
```
Actual fused loop emitted by `./jules --loops`:
```lisp
; tests/test.jul:621: a loop through 9 versions, items is a vector, i is a number, n is a number, acc is a number
let typed_hot_loop_loop (items i n acc) {
  if (> i n) {
    acc
  } {
    let v5 (nth items i)
    let v9 {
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
Every known closure check (`Vec(items)`, `Int(i)`, `Int(n)`, `Int(acc)`, `the(Int acc)`) and the entire `Vec2(x i)` allocation + `Vec2T` (`Record`) + `Point2D` (`Has`) checks + `v.y` projection vanished completely, leaving **only** the single necessary tag guard on `nth items i` and raw register arithmetic `(+ acc (+ (* v9 3) i))`.

---

## 7. Built-In Primitives & Standard Prelude Reference

### 7.1 Built-In Primitives (37 Total)

| Category | Primitives | Behavior & JIT Specialization |
|---|---|---|
| **Arithmetic & Numeric Conversion** | `+`, `-`, `*`, `/`, `div`, `%`, `float`, `int`, `sqrt` | Two hardware numeric primitives with **explicit conversion** (no implicit `Int`/`Float` mixing!): exact 63-bit signed wrapping `Int` (`addq`/`subq`/`imulq` + inline floor `idivq`) and IEEE-754 `Float` (`f64`, unboxed in `xmm0..xmm7` `addsd`/`subsd`/`mulsd`/`divsd`/`sqrtsd`). `/` is **naturally floaty** (`Int / Int -> Float`, `Float / Float -> Float`); `div` and `%` perform integer floor division/modulo (`div(-17 5) = -4`, `-17 % 5 = 3`). `float(x)` converts `Int -> Float`; `int(x)` truncates finite in-range `Float -> Int`; `sqrt(x)` computes `sqrtsd` on `Float`. Float literals support decimal and scientific notation (`3.14`, `-0.5`, `1e5`, `2.5e-3`). |
| **Comparison & Logic** | `<`, `<=`, `>`, `>=`, `==`, `!=`, `not` | `<..>=` compare two `Int`s, two `Float`s (`ucomisd`, IEEE-754 NaN-safe), or two `Str`s (strict, no silent int/float mixing). `==` / `!=` perform deep structural equality across immediates, floats (`1 == 1.0` is `false`, `nan == nan` is `false`), pointers, strings, lists, vectors, and closures/structs. Only `nil` and `false` are falsy. |
| **Cons Lists** | `list`, `cons`, `head`, `tail`, `empty?` | Immutable linked `PAIR` lists (`()` is empty list; `head(()) = nil`, `tail(()) = ()`). Virtualized by `VObj` when non-escaping. |
| **Fat-Slice & Packed Vectors** | `vec` (`[...]`), `grow`, `vec_of`, `vec_zeros` | 1-word persistent fat-slice arrays (`[]` = `EMPTY_VEC`) unified with **packed C-layout arrays** (`any`, `f64`, `i64`, `i32`, `u8`) via the 4 sub-kind bits (`7..4`) of `HDR(VEC, n)`. `vec_of(quote(f64) ...)` / `vec_zeros(quote(u8) n)` allocate contiguous unboxed arrays right on `a`/`b` (`0` `FLT` boxing, `0` `tidy` element scanning, `0` `malloc`/`free`). `grow(vec item)` bumps in $O(1)$ at the tip of `a`/`b` (with dedicated unboxed `st_grow_f64_a/b` for `f64`), keeping older slices immutable. |
| **Sequences** | `len`, `nth` (`v[i]`) | `len` works on `vec` (2-instruction shift, 0 loads!), `str` ($O(1)$ header load), and `list` ($O(n)$). `nth(seq i)` / `seq[i]` is **1-based**, returning `nil` if out of bounds (`i < 1` or `i > len`). When used in float math (`acc + v[i]`), PE fuses `nth` into `st_vec_at_f64` (`movsd` straight into `xmm`, `0` boxing!). |
| **Closures / Structs** | `get` (`o.k`), `keys` | `get(fn sym)` loads named slot `sym` from any closure (`FN`); folds to a virtual register or 1-instruction `UPVAL` load in PE. `keys(fn)` returns the prebuilt permanent symbol list in $O(1)$ (0 allocations). |
| **Strings, Symbols & Errors** | `str`, `replace`, `symbol`, `type`, `fail` | `str(a b ...)` formats values to a string; `replace(s old new)` replaces substrings; `symbol(s)` interns a non-empty string; `type(v)` returns `"number"`, `"float"`, `"ptr"`, `"nil"`, `"boolean"`, `"list"`, `"string"`, `"function"`, `"symbol"`, `"file"`, or `"vector"`; `fail(a b ...)` aborts with formatted error message, exact `file:line`, stack trace, and `defer` cleanup. |
| **Metatracing** | `promote` | `promote(x)` creates a JIT cut point specializing downstream execution on the runtime constant value of `x` (*Green fact*, `MAX_PROMOTE_VERSIONS = 4096`, stitched into inline PIC `if` guards during Tarjan loop fusion!). |
| **Zero-`libffi` C FFI** | `c_open`, `c_fn` | `c_open(path)` calls `dlopen` (`nil` = current process / `libc`) and returns an opaque `ptr`. `c_fn(lib "sym" quote(ret) quote((args...)))` resolves `dlsym` and returns a **first-class COL closure** (`FN`). Supports `void`, `i32`, `i64`, `f64`, `cstr` (zero-copy `STR` / `NULL` $\leftrightarrow$ `nil`), and `ptr` (opaque `void*`, `NULL` $\leftrightarrow$ `nil`, **or zero-copy packed `Vec` straight off `a`/`b` without `malloc`/`free`!**), up to 6 GPR + 8 XMM SysV arguments. Hot JIT loops inline the FFI stencil directly with `movabsq $addr, %rax; callq *%rax` (~6 ns/call, 0 boxing!). |
| **I/O** | `print`, `write`, `open`, `close`, `read_line`, `write_to` | `print` writes space-separated args + `\n`; `write` writes concatenated args without `\n`; `open(path "r"\|"w"\|"a")` returns an unboxed file handle (pair with `defer close f`). |

### 7.2 Standard Prelude ([lisp.c](file:///home/cedric/dev/col/lisp.c#L2525-L2630))

- **List & packed vector combinators**: `reduce(f acc l)`, `map(f l)`, `filter(f l)`, `reverse(l)`, `append(& ls)`, `range(a b)` (inclusive `a..b`), `last(l)`, `but_last(l)`, `f64_vec(& xs)`, `i64_vec(& xs)`, `i32_vec(& xs)`, `u8_vec(& xs)`.
- **Control, DSL & FFI syntax closures (`quote` params)**: `unless`, `each`, `for`, `choose`, `with_words`, `activity`, `extern` (`extern libm sin (f64) f64`).
- **Homoiconic type closures**: `Any`, `Nil`, `Int`, `Float`, `Num`, `Bool`, `Str`, `Sym`, `List`, `Vec`, `Fn`, `File`, `Ptr`, `Maybe`, `Or`, `And`, `Shape`, `Record`, `Has`, `the`.

---

## 8. Memory Architecture: Dual Stacks (`a` & `b`) + Fat-Slice `grow` (Zero GC)

### 8.1 Single-Word 64-Bit Tagged Value `V`

Every COL value fits in **one 64-bit register** (`typedef uint64_t V`) with zero NaN-boxing tricks:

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

Heap objects start with a 64-bit header `HDR(kind, len) = (len << 8) | (kind << 1) | 1` (low bit `1` so `move_obj` can distinguish an unforwarded header from an 8B-aligned forwarding pointer during `promote_ab` / `tidy`!):
- `PAIR (0)`: `[HDR(PAIR, line), head, tail]` (3 words; reader line number stored for free in `HDR`!)
- `STR  (1)`: `[HDR(STR, byte_len), utf8_bytes_nul_padded...]`
- `FN   (2)`: `[HDR(FN, ncaps), Fn*, env_0 .. env_{ncaps-1}]`
- `SYM  (3)`: permanent interned symbol in `perm`
- `VEC  (4)`: `[HDR_EX(VEC, sub, backing_len), raw_or_tagged_data...]` referenced via fat-slice tag `12`; bits `7..4` select element layout (`0 = any V`, `1 = f64`, `2 = i64`, `3 = i32`, `4 = u8`; empty typed vectors encode `sub` in bits `7..4` with `len = 0` at 0 heap cost!)
- `FLT  (5)`: `[HDR(FLT, 0), f64_bits]` (2-word immutable IEEE-754 `double` box used *only* at polymorphic `F_ANY` boundaries; inside SBBV/PE JIT versions, `F_FLT` values live **100% unboxed** in `xmm0..xmm7` / raw `fp[slot]` with zero heap allocation!)
- `PTR  (6)`: `[HDR(PTR, 0), raw_c_ptr]` (2-word opaque C `void*` handle for FFI; `NULL` maps to `nil`)

### 8.2 Dual Stacks (`a` Scratch, `b` Result) & *"Stacks on Stacks"* `grow`

COL reserves a single 8 GB `MAP_NORESERVE` virtual arena (costing physical RAM only for touched pages, guarded by `PROT_NONE` redzones):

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
   - Tail/escaping expressions allocate directly `ON_B` (`cons-b`, `vec-b`, `clos-b`, `grow-b`), or copy live graphs from `[fp[BASE] .. a)` to `b` via `promote-ab` if they came from a local variable or `head`/`nth`/`get`.
   - Returning from any function resets `a = fp[SA]` in **one instruction** (validated under `-DPOISON`, which overwrites dead `[fp[SA] .. a)` words with `0xdeaddeaddeaddea8` on every single return and scope close!).
2. **Role-Swapping Scopes (*"Stacks on Stacks"*)**:
   When a non-tail call (`sw = 1`) or multi-statement `{ ... }` block runs `ON_A`, the VM **swaps `a` and `b`**! The inner computation uses the outer `b` tip as its scratch `a`, writes its surviving result onto the outer `a` tip, and restores the outer `b` tip on exit — so arbitrarily deep scratch churn vanishes in $O(1)$ without moving the outer spine.
3. **Referentially Transparent $O(1)$ `grow(vec item)` Across Role Swaps (Dynamic Goose Property)**:
   Because a `vec` value encodes **both** its own slice length (`bits 63..34`) and its backing arena offset (`bits 33..4`), `st_grow_a` / `st_grow_b` checks in ~10 inline instructions whether `p[0] == HDR(VEC, n)` and `vec` sits at the tip of **`a` (`p + 1 + n == a`) OR `b` (`p + 1 + n == b`**, when `item` is not in scratch `[fp[BASE]..a)`):
   - **Yes (linear tip growth — even across `sw = 1` helper calls!)**: when a caller passes a growing vector sitting at the tip of `outer a` into a helper (`sw = 1`), the role swap places that vector alone at the tip of `inner b` while `inner a` absorbs all scratch allocations. `st_grow_a` bumps `*b++ = item` directly in place on `inner b` (0 copies on entry, 0 copies on `promote-ab` return!), while older slices `v_old` keep length `n` in their own 64-bit value!
   - **No (branched off an older slice)**: copy the `n` elements once to the current stack tip as a fresh `n + 1` backing spine, leaving the older branch 100% immutable!

---

## 9. The 2-File BBVBT JIT Architecture ([lisp.c](file:///home/cedric/dev/col/lisp.c) + [jit.h](file:///home/cedric/dev/col/jit.h))

COL strictly separates every compiler concern across a **single homoiconic S-expression IR**:

1. **ANF Lowering + Exact Lexical `Cut` Liveness ([lisp.c](file:///home/cedric/dev/col/lisp.c#L1035-L1500))**:
   Lowers surface Lisp to ANF S-expressions (`let`, `if`, `%let-call`, `%tail-call`, `%promote`, `%jump`, `%ret`) and computes exact free-slot liveness (`Cut.live[]`) at function entry (`cut 0`), call return continuations, `if` joins, and `promote` cuts.
2. **SBBV (`KeyFacts` Basic Block Versioning, [jit.h](file:///home/cedric/dev/col/jit.h#L155-L275))**:
   Versions `(Fn*, cut_point)` by runtime `SlotFact`s (`F_ANY`, `F_INT`, `F_NIL`, `F_BOOL`, `F_LIST`, `F_FULL`, `F_NONE`, `F_STR`, `F_FN` + exact `Fn` ID, `F_VEC`, `F_FLT`, alias equivalence `same_idx`, and `promoted` Green constants), with `MAX_VERSIONS = 256` (`MAX_PROMOTE_VERSIONS = 4096` at `promote` cuts).
3. **Stitcher + Partial Evaluator + `VObj` + Tarjan SCC Loop Fusion ([jit.h](file:///home/cedric/dev/col/jit.h#L400-L1950))**:
   - **Stitcher stays 100% ignorant of expression semantics**: it only Beta-reduces known `F_FN` calls and tail edges across the live version graph (found via Tarjan SCC when any counter/side-exit crosses `--hot`, default `300`), handing the stitched ANF tree to the **exact same PE walk**.
   - **PE & `VObj` Virtualization**: folds constants, eliminates redundant type guards, devirtualizes method `Fn` IDs via `env_fn_ids`, keeps `F_FLT` values unboxed in XMM slots across loops, known calls, and known returns (`st_ret_known_f` passes `f0` directly in `xmm0`), and keeps `cons`, `vec`, and `clos` (`let do` structs + lambdas!) completely unmaterialized in virtual `VObj` descriptors unless they escape to memory or a cold exit.
   - **Metatracing**: when `fuse_hot_loop` hits a `promote(x)` cut inside a hot SCC, it stitches observed Green target versions inline as guarded `if (x == K)` dispatch branches, compiling guest bytecode interpreters written in COL straight into fused native trace loops!
4. **Strictly Post-PE 2-Bank Register Allocation ([jit.h](file:///home/cedric/dev/col/jit.h#L1545-L1660))**:
   Only *after* PE, dead-binding elimination (`prune_ast`), and loop fusion finish does linear-scan register allocation assign SSA-like ANF slots across **two independent hardware banks** maximizing all 19 indirect-`musttail`-safe x86-64 `preserve_none` registers:
   - **11 GPRs**: 4 VM spine (`S, fp, a, b`) + 5 persistent GPR homes (`r0..r4`) + 2 GPR shuttles (`x, y`), leaving `rax` free for indirect `musttail` return dispatch (`jmp *%rax`).
   - **8 XMMs**: 6 persistent IEEE-754 `double` homes (`f0..f5`) + 2 XMM shuttles (`fx, fy`), preserved across slow calls for free by `preserve_all` on `H_RT`.
   Spilled GPR entries occupy `fp[0 .. ng_spill-1]` (scanned by `tidy`) and spilled float entries occupy `fp[ng_spill ..]` (never scanned as pointers); parallel moves (`again` / calls / returns) break cycles cleanly via `S->stage` across both banks.
5. **3-Category Unified 1:1 Dual-Mode & WebAssembly Stencil Backend ([mkstencils.lua](file:///home/cedric/dev/col/mkstencils.lua) $\to$ `1,457` stencils)**:
   Every stencil definition compiles simultaneously into **native x86-64 Copy-and-Patch bytes**, **zero-`PROT_EXEC` `preserve_none` + `musttail` threaded C11 handlers (`--threaded` for iOS/AArch64/W^X)**, and a **single-function WebAssembly `br_table` SSA dispatcher (`jules.wasm`, `359 KB`)**, split into **3 orthogonal categories**:
   - **Category 1 (Unchecked raw kernels, 2-bank data moves & direct SysV FFI)**: branchless integer ALU (wrapping 63-bit `addq`/`subq`/`imulq` and inline floor `idivq`), unboxed XMM float ALU (`addsd`/`subsd`/`mulsd`/`divsd`/`sqrtsd`, `cvtsi2sd`, range-checked `cvttsd2si`, `box`/`unbox`), direct patched SysV FFI call stencils (`st_ffi_d_d`, `st_ffi_d_dd`, `st_ffi_i*_i*`, and 2 general 14-arg `st_ffi_call_i/d` stencils where `S, fp, a, b` = `r12..r15` are SysV callee-saved for free!), raw `head`/`tail`/`upval`/`vec` loads, inline `cons`/`grow` bump allocations.
   - **Category 2 (Guards & conditional branches)**: emitted *only* when a type or comparison is not statically proven by SBBV or PE (including `ucomisd` NaN-safe float branches and `st_br_not_flt`); deoptimizing guards jump out-of-line to the cold exit zone.
   - **Category 3 (Control, calls, PIC returns, plain `tidy`)**: direct patched `jmp`/`call` transfers, 11-way return-fact PIC rows (with unboxed `f0` fast return `st_ret_known_f`), and hotness counters.

---

## 10. Zero-GC Multi-Threaded Closure Actors (`Thread` $\times$ `Vm` State Space)

Concurrency in COL introduces **zero new value types and zero garbage collection**: **an actor *is* an ordinary COL closure running on its own `(pthread, Vm)` + per-thread BBVBT JIT state space**.

### 10.1 The Four Actor Primitives & Two Prelude One-Liners

| Form | Semantics |
|---|---|
| `let a = actor(init_fn)` | Spawns a detached OS `pthread` with its own isolated `Vm`, dual `a`/`b` stacks, and thread-local BBVBT JIT (`_Thread_local`), initialized with closure `init_fn`, and returns an ordinary first-class COL `FN` send-closure (`type(a) == "function"`, `Fn(a) == true`). |
| `a(x y ...)` | Calling an actor closure packs `(x y ...)` into an immutable `MsgSlab`, enqueues it onto `a`'s MPSC mailbox, wakes `a`'s thread, and returns `a` itself for clean chaining (`a(msg1)(msg2)`). |
| `become(next_fn)` | Inside an actor message turn, returning `become(next_fn)` transitions the actor's behavior to `next_fn` for the next message while compacting `next_fn` across ping-pong `state_bank[0/1]` and reclaiming 100% of the turn's `stack_a`/`stack_b` in $O(1)$ (`0` GC, `0` memory growth!). Returning **any non-`become` value** (including a `Vec2` closure-object!) halts the actor with that final value. |
| `join(a)` | Blocks until `a` halts and unpacks its final return value onto the caller's stack. `join(a)` is idempotent (`join(a) == join(a)`). |
| `self()` | Returns the running actor's own send-closure (`nil` on the main top-level thread). |
| `spawn(thunk)` | Prelude one-liner `let spawn (f) { actor(f)() }`: spawns a parallel worker closure and immediately triggers it with `()`. |
| `promise()` | Prelude one-liner `let promise () { actor((let (v) v)) }`: a single-assignment reply channel / future is literally a 1-shot identity actor! |

```lisp
let act_counter (n hist) (let (op x) choose {
  op == quote(add)  become(act_counter(n + x  hist:grow(n + x)))
  op == quote(get)  {
    x([n hist:len() self()])
    become(act_counter(n hist))
  }
  op == quote(stop) [n hist:len() hist[1] hist:last()]
  nil
})

let ac actor(act_counter(0 i64_vec()))
let p  promise()
ac(quote(add) 10)(quote(add) 32)(quote(get) p)(quote(stop) 0)
p:join()    ; => [42 2 <fn actor>]
ac:join()   ; => [42 2 10 42]
```

### 10.2 Zero-GC Memory & Per-Thread JIT Isolation

1. **Shared `perm` + Reusable `44 MB` `ActorSlot`s Inside One `8 GB` Arena**:
   All `Vec` fat slices use 30-bit word offsets relative to `g_arena`, so slicing out `[2336 MB .. 8192 MB)` into `128` reusable `44 MB` `ActorSlot`s keeps every `MAKE_VEC`/`VEC_PTR` valid everywhere while `MAP_NORESERVE` touches physical RAM *only* for active pages (**8 concurrent JIT actors use just `8.6 MB` total process RSS!**).
2. **Zero-GC `state_bank[0/1]` Ping-Pong on `become(next_fn)`**:
   Each `ActorSlot` owns two `2 MB` state banks (`state_bank[0]` and `state_bank[1]`) plus `18 MB` `stack_a` and `18 MB` `stack_b`. After each message turn returning `become(next_fn)`, `move_obj` copies only the reachable live state closure `next_fn` into `state_bank[1 - bank]`, and *both* `state_bank[bank]` and `stack_a`/`stack_b` reset in $O(1)$ (verified under `-DPOISON`!).
3. **2-Pass `MsgSlab` Zero-Copy / Deep-Copy Message Passing**:
   Immediates (`Int`, `Bool`, `nil`, `()`), interned `SYM`s, `Fn*` code descriptors, actor handles, and top-level `perm` constants (`< g_shared_perm_limit`) cross threads **zero-copy**. Dynamic heap subgraphs (including packed `f64_vec`/`i64_vec` buffers and capturing closures!) are serialized into a self-contained `MsgSlab` on send and unpacked onto the receiver's `stack_a` on turn entry (`FILE` and raw FFI `PTR` are rejected cleanly at send time).
4. **Lock-Free Per-Thread BBVBT JIT & Portable Wasm Fallback**:
   Shared `Fn` ASTs are immutable after compilation; all JIT tables (`g_fn_jit`, `g_vers`, `g_exits`, `g_code`) are `_Thread_local` (using `.bss`-resident 64KB-aligned `g_actor_codes` within `±460 MB` of `cl_jit_rt` for direct `rel32` calls and `0 KB` untouched RSS). On single-threaded WebAssembly MVP (`jules.wasm`), the exact same `actor`/`become`/`join`/`self` semantics execute cooperatively on `join(a)` (`100%` bit-exact), ready for WASI `-pthread` shared linear memory with zero language changes.

---

## 11. CLI Usage & Benchmark Results

```bash
# Regenerate x86-64 stencils (only needed after editing mkstencils.lua)
lua mkstencils.lua

# Build jules + jules_poison and run all 9 native/threaded/poison verification modes
make test

# Build & verify the 359 KB WebAssembly BBVBT JIT (jules.wasm) on V8
make test-wasm

# Inspect fused native loops printed back as readable COL code!
./jules --loops tests/bench.jul

# Run full benchmark suite (native Copy-and-Patch or zero-PROT_EXEC --threaded)
./jules --stats tests/bench.jul
./jules --threaded --stats tests/bench.jul
```

| Flag | Effect |
|---|---|
| *(default)* | Full SBBV + PE + `VObj` + Tarjan SCC Loop/Call/Metatrace Fusion (`--hot 300`, native Copy-and-Patch on x86-64) |
| `--threaded` | Zero-`PROT_EXEC` 1:1 `preserve_none` threaded-stencil BBVBT JIT (for iOS / AArch64 / strict W^X; `11.6x` faster than `luajit -joff`) |
| `--loops` | Prints every fused loop back to `stderr` as valid, human-readable COL code |
| `--stats` | Prints peak RSS, moved KB, `tidy` count, version count, hot/cold native bytes, and fused loop count |
| `--hot N` | Sets hotness threshold before Tarjan SCC loop fusion triggers (e.g. `--hot 2` for stress testing) |
| `--no-loops` | Runs SBBV + single-block PE + Copy-and-Patch native JIT without loop/call fusion |
| `--no-jit` | Runs the ground-truth ANF S-expression interpreter (`interp_call`) |

### Representative Performance ([tests/bench.jul](file:///home/cedric/dev/col/tests/bench.jul) — All 9 Workloads in **1.20 s** Total)

- **`sum-to` (50M tail-recursive iterations)**: `0` allocations, pure 2-register tight native loop (**0.12 s**).
- **`reduce-closure` (40M higher-order capturing closure calls)**: `reduce` + capturing `let (a x)` lambda fuse into a single allocation-free inner loop.
- **`reverse-alloc` (20M cons pairs)**: dual-stack `a`/`b` allocation + geometric `tidy` compaction without GC (**0.28 s**).
- **`virtual-vec` (20M `[i i*2 i+3]` tuples)**: `VObj` elides 100% of vector allocations to `0` bytes moved (**0.06 s**).
- **`metatraced-vm` (30M guest bytecode VM ops via `promote(pc)` + `promote(prog[p])`)**: guest bytecode loop fuses into straight-line native x86-64 arithmetic with **0 dispatch loop overhead** (**0.11 s**).
- **`virtual-ns-oop` (20M `Vec2` `let do` + `.add` + `.dot` iterations = 180M logical objects/closures)**: dissolves 100% of struct & method closures into registers (**0.12 s**, `0 KB` moved).
- **`stack-tip-grow` (5M `grow(acc i*3)` appends)**: contiguous $O(1)$ in-place bump on dual stacks without GC (**0.11 s**).
- **`virtual-float-xmm` (20M typed `FVec2(Float(x) Float(y))` + `.add` + `sqrt` iterations = 60M virtual float structs + 120M `Float` checks)**: 100% unboxed in `xmm0..xmm7`, `0` heap allocations, **0.06 s** (**3.0 ns/iter**).
- **`ffi-libm-trig` (4M direct `libm` `sin`/`cos` FFI stencil calls)**: inlined straight into the fused XMM loop with **0 boxing** (**0.15 s** total for 4M `sin`/`cos`; trivial `i64 -> i64` C FFI call runs at **6.0 ns/call = 166M calls/s**).

### Larger Showcase Programs (`examples/`)

- **[lpeg_vm.jul](file:///home/cedric/dev/col/examples/lpeg_vm.jul)** (~280 lines): Full Ierusalimschy LPEG pattern compiler (`activity peg` combinator DSL + Composite `let do` nodes + head-byte `OP-TCHAR`/`OP-TRANGE` peephole loops) + metatraced backtracking VM (`promote(code)` + `promote(pc)`), parsing a ~931 KB structured telemetry stream in **0.13 s** with zero runtime bytecode fetches or opcode dispatch.
- **[scene_svg.jul](file:///home/cedric/dev/col/examples/scene_svg.jul)** (~220 lines): Fixed-point 2D affine matrix algebra (`Vec2`, `Mat2`, `BBox`), curried `Paint(fill)(stroke)(width)` `let do` style stages, 425-node hierarchical Composite scene graph (`Circle`, `Rect`, `Group` with `grow`), and an `activity report_page` HTML+CSS+SVG document generator (**0.01 s**).
