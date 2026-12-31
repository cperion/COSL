/* aot.h — ahead-of-time compilation of COSL to C, from the threaded stencils
 *
 *   cosl --emit-c program.c program.cosl
 *   cc -O2 program.c <cosl dir>/libcosl_aot.o -o program -lm -ldl -pthread      (make libcosl_aot.o)
 *
 * In --threaded mode a version is a tape: [handler, operands..., handler, operands..., ...],
 * each handler a C function that does one step and tail-calls the next. Gluing a version's
 * handler bodies (the same C text mkstencils.lua builds them from) into one C function makes
 * a superinstruction: the registers become locals across the whole version, a step to the next
 * handler becomes a goto, so does a jump that lands inside the version, and clang optimizes
 * across what were stencil boundaries. Operands stay in the tape (T[k]): the runtime fills
 * them in as it always does (other versions' addresses, exits, counters, constants).
 *
 * The version graph is static (see aot_compile_graph), so --emit-c compiles it without running
 * the program and writes one function per distinct version shape. The generated file is plain
 * C, written against the stencils' own prelude, and is linked with the runtime (libcosl_aot.o),
 * so the program gets all of it: the two stacks, the primitives, the JIT's dispatcher. (Linked,
 * not included: compiled into one file with the generated code, the runtime's own helpers lose
 * inlining to their new callers, and its threaded dispatch slows down.) When the program runs, each version the runtime builds is read back the same
 * way; if its shape is in the file, its tape's entry words become the C functions. A version
 * the file doesn't have (a fused loop, a promote, a callee known only at run time) runs as a
 * threaded tape, as it would without the file. Both sides fold the same globals into code:
 * --emit-c computes, before compiling a version, the top-level values its code can read (as
 * --check does for macros: see force_reachable), and runs no top-level statement. */
#if !defined(__wasm__) && CL_HAS_JIT

/* A superinstruction in the generated file: the shape it was written for, and its entries. */
typedef struct { uint64_t hash; int32_t nsig; const int32_t *sig; ThFn main_fn, ret_fn; } AotFunction;
static const AotFunction *g_aot_functions;  /* set by cosl_aot_main */
static int g_naot_functions;

/* ---- reading a tape back: its ops, and where its jumps land */
typedef struct {
  int n, cap;
  int16_t *stencil;   /* each op's stencil (index in g_stencil_sources) */
  int32_t *word;      /* ... and its handler word's offset in the tape */
  int32_t entry_main, entry_ret;  /* the ops the version is entered at */
  int32_t *sig, nsig; /* what makes two tapes the same C: see aot_shape */
  uint64_t hash;
} AotShape;

static int16_t *g_stencil_of;  /* open addressing: handler address -> stencil index */
static size_t g_stencil_of_cap;
static size_t handler_slot(uint64_t fn) { return (size_t)((fn >> 4) * 0x9E3779B97F4A7C15ULL >> 20) & (g_stencil_of_cap - 1); }
static int stencil_index(uint64_t fn) {
  if (!g_stencil_of) {
    int n = (int)(sizeof g_stencil_sources / sizeof *g_stencil_sources);
    g_stencil_of_cap = 4096;
    g_stencil_of = malloc(g_stencil_of_cap * sizeof *g_stencil_of);
    for (size_t i = 0; i < g_stencil_of_cap; i++) g_stencil_of[i] = -1;
    for (int i = 0; i < n; i++) {
      if (!g_stencil_sources[i].st->th) continue;
      size_t k = handler_slot((uint64_t)(uintptr_t)g_stencil_sources[i].st->th);
      while (g_stencil_of[k] >= 0) k = (k + 1) & (g_stencil_of_cap - 1);
      g_stencil_of[k] = (int16_t)i;
    }
  }
  for (size_t k = handler_slot(fn); g_stencil_of[k] >= 0; k = (k + 1) & (g_stencil_of_cap - 1))
    if ((uint64_t)(uintptr_t)g_stencil_sources[g_stencil_of[k]].st->th == fn) return g_stencil_of[k];
  return -1;
}
static const uint64_t *tape_start(const Version *v) { return (const uint64_t *)(uintptr_t)v->ret_native; }
static int32_t op_at_word(const AotShape *s, int32_t word) {
  for (int i = 0; i < s->n; i++) if (s->word[i] == word) return i;
  return -1;
}
/* Where operand `w` (a tape word) jumps: the op it lands on inside the tape, or -1 outside. */
static int32_t jump_target(const AotShape *s, const uint64_t *tape, int32_t nwords, uint64_t w) {
  const uint64_t *to = (const uint64_t *)(uintptr_t)w;
  if (to < tape || to >= tape + nwords) return -1;
  return op_at_word(s, (int32_t)(to - tape));
}
static void shape_push(AotShape *s, int32_t x) {
  if (s->nsig == s->cap) { s->cap = s->cap ? 2 * s->cap : 64; s->sig = realloc(s->sig, (size_t)s->cap * sizeof *s->sig); }
  s->sig[s->nsig++] = x;
}
/* The shape of a version's tape, or 0 if some word isn't a known handler. Two tapes with the
 * same shape run the same C: the same handlers in the same order, with the same jumps inside. */
static int aot_shape(const Version *v, AotShape *s) {
  memset(s, 0, sizeof *s);
  const uint64_t *tape = tape_start(v);
  int32_t nwords = (int32_t)((const uint64_t *)(uintptr_t)v->native_end - tape);
  int cap = 0;
  for (int32_t w = 0; w < nwords;) {
    int idx = stencil_index(tape[w]);
    if (idx < 0) return 0;
    if (s->n == cap) {
      cap = cap ? 2 * cap : 64;
      s->stencil = realloc(s->stencil, (size_t)cap * sizeof *s->stencil);
      s->word = realloc(s->word, (size_t)cap * sizeof *s->word);
    }
    s->stencil[s->n] = (int16_t)idx; s->word[s->n] = w; s->n++;
    w += 1 + g_stencil_sources[idx].st->nth_ops;
  }
  s->entry_ret = 0;
  s->entry_main = op_at_word(s, (int32_t)((const uint64_t *)(uintptr_t)v->native - tape));
  if (s->entry_main < 0) return 0;
  shape_push(s, s->n); shape_push(s, s->entry_main);
  for (int i = 0; i < s->n; i++) {
    const Stencil *st = g_stencil_sources[s->stencil[i]].st;
    shape_push(s, s->stencil[i]);
    for (int k = 0; k < st->nth_ops; k++)  /* (a V operand is another version: always a real jump, see put_op) */
      if (st->th_ops[k] == 'J') shape_push(s, jump_target(s, tape, nwords, tape[s->word[i] + 1 + k]));
  }
  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < s->nsig; i++) { h ^= (uint64_t)(uint32_t)s->sig[i]; h *= 1099511628211ULL; }
  s->hash = h;
  return 1;
}
static void shape_free(AotShape *s) { free(s->stencil); free(s->word); free(s->sig); }

/* Called on every version the runtime builds, in a program compiled ahead of time: a tape whose
 * shape the file has gets that C at its entries (its operands stay, and stay patchable). */
static void aot_attach(Version *v) {
  if (!g_naot_functions || !v->native_end) return;
  AotShape s;
  if (aot_shape(v, &s))
    for (int k = 0; k < g_naot_functions; k++) {
      const AotFunction *f = &g_aot_functions[k];
      if (f->hash != s.hash || f->nsig != s.nsig || memcmp(f->sig, s.sig, (size_t)s.nsig * sizeof *s.sig)) continue;
      uint64_t *tape = (uint64_t *)(uintptr_t)tape_start(v);
      tape[s.word[s.entry_main]] = (uint64_t)(uintptr_t)f->main_fn;
      if (f->ret_fn) tape[s.word[s.entry_ret]] = (uint64_t)(uintptr_t)f->ret_fn;
      g_ts.aot_hits++;
      break;
    }
  shape_free(&s);
}

/* ---- writing C: one function per entry of a shape */
static void put_c_string(FILE *out, const char *text, size_t n) {
  fputc('"', out);
  for (size_t i = 0; i < n; i++) {
    unsigned char ch = (unsigned char)text[i];
    if (ch == '\\' || ch == '"') fprintf(out, "\\%c", ch);
    else if (ch == '\n') fputs("\\n\"\n\"", out);
    else if (ch < 32 || ch >= 127) fprintf(out, "\\%03o", ch);
    else fputc(ch, out);
  }
  fputc('"', out);
}
static int read_int(const char **p) { int x = 0; while (isdigit((unsigned char)**p)) x = x * 10 + *(*p)++ - '0'; return x; }
/* One op's handler body, rewritten for the superinstruction: operand ip[k] is T[word + 1 + k],
 * TH_NEXT goes to the next op, and a branch (a J operand) to an op of this tape becomes a goto
 * (where it lands is part of the shape, so the same in every tape of it). A V operand is a
 * version's address, which the runtime re-patches (to a fused loop, say), so a jump to it is
 * always a jump through the tape, even to this version itself. */
static void put_op(FILE *out, const AotShape *s, int i, const uint64_t *tape, int32_t nwords) {
  const char *b = g_stencil_sources[s->stencil[i]].body;
  int32_t base = s->word[i] + 1;
  fprintf(out, "L_%d: {", i);
  for (const char *p = b; *p;) {
    if (!strncmp(p, "TH_GOTO(ip[", 11)) {
      const char *q = p + 11; int k = read_int(&q);
      if (!strncmp(q, "])", 2)) {
        const Stencil *st = g_stencil_sources[s->stencil[i]].st;
        int32_t to = st->th_ops[k] == 'J' ? jump_target(s, tape, nwords, tape[base + k]) : -1;
        if (to >= 0) fprintf(out, "goto L_%d", to); else fprintf(out, "TH_GOTO(T[%d])", base + k);
        p = q + 2; continue;
      }
    }
    if (!strncmp(p, "TH_NEXT(", 8)) {
      const char *q = p + 8; int k = read_int(&q);
      if (*q == ')') {
        int32_t next = op_at_word(s, base + k);
        if (next >= 0) fprintf(out, "goto L_%d", next);
        else fprintf(out, "TH_GOTO((uint64_t)(uintptr_t)(T + %d))", base + k);
        p = q + 1; continue;
      }
    }
    if (!strncmp(p, "ip[", 3) && (p == b || !(isalnum((unsigned char)p[-1]) || p[-1] == '_'))) {
      const char *q = p + 3; int k = read_int(&q);
      if (*q == ']') { fprintf(out, "T[%d]", base + k); p = q + 1; continue; }
    }
    fputc(*p++, out);
  }
  fputs("}\n", out);
}
static void put_shape(FILE *out, const AotShape *s, const Version *v, int id) {
  const uint64_t *tape = tape_start(v);
  int32_t nwords = (int32_t)((const uint64_t *)(uintptr_t)v->native_end - tape);
  int entries[2] = { s->entry_main, s->entry_ret };
  for (int e = 0; e < (s->entry_ret == s->entry_main ? 1 : 2); e++) {
    fprintf(out, "static CL_CC uint64_t aot_%d_%d(TH_PARAMS) {\n  const uint64_t *T = ip - 1 - %d;\n  goto L_%d;\n",
            id, e, s->word[entries[e]], entries[e]);
    for (int i = 0; i < s->n; i++) put_op(out, s, i, tape, nwords);
    fputs("}\n", out);
  }
}

/* cosl --emit-c: the program's whole version graph (compiled by aot_compile_graph, in the
 * threaded mode), written as C. Returns the number of shapes written, or -1. */
static SOME_BUILDS int aot_emit_c(FILE *out, const char *text, size_t n, const char *path) {
  int nshapes = 0, cap = 0;
  AotShape *shapes = 0;
  int *first = 0;  /* the version each shape was first seen in */
  for (uint32_t i = 1; i <= g_ts.nversions; i++) {
    Version *v = g_vers[i];
    if (!v->compiled || v->instead || !v->native_end) continue;
    AotShape s;
    if (!aot_shape(v, &s)) { shape_free(&s); continue; }
    int seen = 0;
    for (int k = 0; k < nshapes && !seen; k++)
      seen = shapes[k].hash == s.hash && shapes[k].nsig == s.nsig && !memcmp(shapes[k].sig, s.sig, (size_t)s.nsig * sizeof *s.sig);
    if (seen) { shape_free(&s); continue; }
    if (nshapes == cap) { cap = cap ? 2 * cap : 64; shapes = realloc(shapes, (size_t)cap * sizeof *shapes); first = realloc(first, (size_t)cap * sizeof *first); }
    shapes[nshapes] = s; first[nshapes++] = (int)i;
  }
  fprintf(out, "/* Generated by cosl --emit-c from %s: compile with\n", path);
  fputs(" *   cc -O2 this.c <cosl dir>/libcosl_aot.o -lm -ldl -pthread */\n", out);
  fprintf(out, "#define CL_TH_NREGS %d\n", CL_TH_NREGS);
  fputs(g_stencil_prelude, out);
  fputs("typedef struct { uint64_t hash; int32_t nsig; const int32_t *sig; ThFn main_fn, ret_fn; } AotFunction;\n", out);
  fputs("int cosl_aot_main(int argc, char **argv, const AotFunction *functions, int nfunctions,\n"
        "                  const char *source, size_t n, const char *path);\n", out);
  fputs("#pragma clang diagnostic ignored \"-Wunused-label\"\n#pragma clang diagnostic ignored \"-Wunused-variable\"\n", out);
  fputs("#pragma clang diagnostic ignored \"-Wunused-parameter\"\n#pragma clang diagnostic ignored \"-Wunreachable-code\"\n\n", out);
  for (int k = 0; k < nshapes; k++) put_shape(out, &shapes[k], g_vers[first[k]], k);
  for (int k = 0; k < nshapes; k++) {
    fprintf(out, "static const int32_t aot_sig_%d[%d] = {", k, shapes[k].nsig);
    for (int j = 0; j < shapes[k].nsig; j++) fprintf(out, "%s%d", j ? "," : "", shapes[k].sig[j]);
    fputs("};\n", out);
  }
  fprintf(out, "static const AotFunction aot_functions[%d] = {\n", nshapes ? nshapes : 1);
  for (int k = 0; k < nshapes; k++) {  /* a second entry: a call's return prologue */
    char ret[32] = "0";
    if (shapes[k].entry_ret != shapes[k].entry_main) snprintf(ret, sizeof ret, "aot_%d_1", k);
    fprintf(out, "  { %lluULL, %d, aot_sig_%d, aot_%d_0, %s },\n", (unsigned long long)shapes[k].hash, shapes[k].nsig, k, k, ret);
  }
  if (!nshapes) fputs("  { 0, 0, 0, 0, 0 },\n", out);
  fputs("};\n", out);
  fprintf(out, "static const char aot_source[] =\n");
  put_c_string(out, text, n);
  fputs(";\nint main(int argc, char **argv) {\n", out);
  fprintf(out, "  return cosl_aot_main(argc, argv, aot_functions, %d, aot_source, sizeof aot_source - 1, ", nshapes);
  put_c_string(out, path, strlen(path));
  fputs(");\n}\n", out);
  for (int k = 0; k < nshapes; k++) shape_free(&shapes[k]);
  free(shapes); free(first);
  return nshapes;
}
#endif /* !__wasm__ && CL_HAS_JIT */
