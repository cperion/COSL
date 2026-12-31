/* tests/embed_test.c — exercise the cosl.h embedding API end to end.
 * Runs several cosl_open/cosl_close cycles (default, threaded, no-jit, small
 * arena, reopen) covering host functions, re-entrant cosl_call, JIT/tiered
 * calls into C, COSL->C->COSL values, errors + recovery, eval_file, actors.
 */
#include <stdio.h>
#include <string.h>
#include "cosl.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

static CoslVal h_add(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  int ok = 0;
  int64_t a = argc > 0 ? cosl_to_int(argv[0], &ok) : 0;
  int64_t b = argc > 1 ? cosl_to_int(argv[1], &ok) : 0;
  return cosl_int(a + b);
}
static CoslVal h_echo(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  return argc > 0 ? argv[0] : COSL_NIL;
}
static CoslVal h_bad(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)ud;
  /* call something non-callable -> COSL error unwinds to the outer API entry */
  return argc > 0 ? cosl_call(vm, argv[0], 0, 0) : COSL_NIL;
}
static CoslVal h_apply(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)ud;
  if (argc < 1) return COSL_NIL;
  return cosl_call(vm, argv[0], argc - 1, argv + 1);
}
static CoslVal h_sum_args(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  int64_t s = 0; int ok;
  for (int i = 0; i < argc; i++) s += cosl_to_int(argv[i], &ok);
  return cosl_int(s);
}

/* A host loader serving modules from memory (like a game engine's packed assets). */
static const char *mem_loader(Cosl *vm, void *ud, const char *name, size_t *len) {
  (void)vm; (void)ud;
  static const char greet[] = "hello (n) = { \"hi \" .. n }\n";
  static const char uses[]  = "g = import \"mem/greet\"\nshout (n) = { g.hello(n) .. \"!\" }\n";
  const char *src = !strcmp(name, "mem/greet") ? greet : !strcmp(name, "mem/uses") ? uses : 0;
  if (src) *len = strlen(src);
  return src;
}

static void run_cycle(unsigned flags, size_t arena, const char *label) {
  CoslConfig cfg; memset(&cfg, 0, sizeof cfg);
  cfg.flags = flags; cfg.arena_bytes = arena;
  Cosl *vm = cosl_open(&cfg);
  if (!vm) { printf("FAIL: cosl_open (%s)\n", label); fails++; return; }
  CHECK(cosl_register(vm, "c_add", h_add, 0) == 0, "register c_add");
  CHECK(cosl_register(vm, "c_echo", h_echo, 0) == 0, "register c_echo");
  CHECK(cosl_register(vm, "c_bad", h_bad, 0) == 0, "register c_bad");
  CHECK(cosl_register(vm, "c_apply", h_apply, 0) == 0, "register c_apply");
  CHECK(cosl_register(vm, "c_sum", h_sum_args, 0) == 0, "register c_sum");
  CHECK(cosl_register(vm, "c_add", h_add, 0) == -1, "duplicate register fails");
  CHECK(cosl_error(vm)[0] != 0, "error message set on duplicate register");

  /* hot JIT loop calling a host function every iteration (native & threaded) */
  CHECK(cosl_eval(vm, "hot (n acc) = { if n <= 0 { acc } else { hot n - 1 acc + c_add(1 2) } }\n"
                     "r1 = hot(30000 0)", 0, "<t>") == 0, "eval hot");
  CHECK(cosl_to_int(cosl_global(vm, "r1"), 0) == 90000, "hot result");
  /* re-entrant cosl_call from inside a host function */
  CHECK(cosl_eval(vm, "g (x) = { c_add(x 10) }\n"
                     "r2 = (= (f n) { c_apply(f n) })(g 5)", 0, "<t>") == 0, "eval reentrant");
  CHECK(cosl_to_int(cosl_global(vm, "r2"), 0) == 15, "reentrant result");
  /* variadic host function */
  CHECK(cosl_eval(vm, "r3 = c_sum(1 2 3 4 5 6 7 8 9 10)", 0, "<t>") == 0, "eval variadic host");
  CHECK(cosl_to_int(cosl_global(vm, "r3"), 0) == 55, "variadic host result");
  /* values round-tripping COSL -> host -> COSL */
  CHECK(cosl_eval(vm, "r4 = c_echo(123)", 0, "<t>") == 0, "eval echo");
  CHECK(cosl_to_int(cosl_global(vm, "r4"), 0) == 123, "echo int");
  CHECK(cosl_eval(vm, "big = c_echo([1 2 3])", 0, "<t>") == 0, "eval echo vec");
  CHECK(cosl_eval(vm, "dump = 0", 0, "<t>") == 0, "eval after echo");
  /* host-triggered error unwinds cleanly and the VM recovers */
  CHECK(cosl_eval(vm, "rbad = c_bad(42)", 0, "<t>") == -1, "host error propagates");
  CHECK(strstr(cosl_error(vm), "cannot call") != 0, "host error message");
  CHECK(cosl_eval(vm, "r5 = c_add(3 4)", 0, "<t>") == 0, "recover after host error");
  CHECK(cosl_to_int(cosl_global(vm, "r5"), 0) == 7, "recovered value");
  /* modules: a host loader (modules from memory, importing each other) and cosl_add_path */
  CHECK(cosl_add_loader(vm, mem_loader, 0) == 0, "add loader");
  CHECK(cosl_eval(vm, "mu = import \"mem/uses\"\nr_mod = mu.shout(\"you\")", 0, "<t>") == 0, "import from loader");
  size_t ml = 0; const char *ms = cosl_to_str(cosl_global(vm, "r_mod"), &ml);
  CHECK(ms && ml == 7 && !memcmp(ms, "hi you!", 7), "loader module result");
  CHECK(cosl_add_path(vm, "tests/mods") == 0, "add path");
  CHECK(cosl_eval(vm, "par = import \"parity\"\nr_par = par.even?(6)", 0, "<t>") == 0, "import from added path");
  CHECK(cosl_global(vm, "r_par") == COSL_TRUE, "path module result");
  CHECK(cosl_eval(vm, "nope = import \"no_such_module\"", 0, "<t>") == -1, "missing module fails");
  CHECK(strstr(cosl_error(vm), "can't find module") != 0, "missing module message");
  /* eval_file + idempotence + import fixture */
  CHECK(cosl_eval_file(vm, "tests/helper_mod.cosl") == 0, "eval_file");
  CHECK(cosl_to_int(cosl_global(vm, "imported_magic"), 0) == 42, "file global");
  CHECK(cosl_eval_file(vm, "tests/helper_mod.cosl") == 0, "eval_file idempotent");
  CHECK(cosl_eval(vm, "r6 = imported_triple(5)", 0, "<t>") == 0, "use imported fn");
  CHECK(cosl_to_int(cosl_global(vm, "r6"), 0) == 15, "imported fn result");
  /* runtime data reader/writer primitives across JIT/threaded paths */
  CHECK(cosl_eval(vm, "rs = show(load_string(\"(1 [2 3] \\\"x\\\")\"))", 0, "<t>") == 0, "eval load_string/show");
  {
    size_t sl = 0;
    const char *sv = cosl_to_str(cosl_global(vm, "rs"), &sl);
    const char *exp = "(1 [2 3] \"x\")";
    size_t el = strlen(exp);
    CHECK(sv && sl == el && !memcmp(sv, exp, el), "read/show result");
  }
  CHECK(cosl_eval(vm, "bad_read = load_string(\"(1\")", 0, "<t>") == -1, "load_string error propagates");
  CHECK(strstr(cosl_error(vm), "load_string:") != 0, "load_string error message");
  /* actors still work under this arena/flags (host fn inside an actor) */
  CHECK(cosl_eval(vm, "pa = spawn((= () { c_add(20 22) }))\n"
                     "r7 = join(pa)", 0, "<t>") == 0, "actor eval");
  CHECK(cosl_to_int(cosl_global(vm, "r7"), 0) == 42, "actor result");
  cosl_close(vm);
  printf("embed cycle %-10s ok\n", label);
}

int main(void) {
  cosl_close(0);
  run_cycle(0, 0, "default");
  run_cycle(COSL_CFG_THREADED, (size_t)64 << 20, "threaded");
  run_cycle(COSL_CFG_NO_JIT, (size_t)32 << 20, "nojit32m");
  run_cycle(0, (size_t)64 << 20, "jit64m");
  run_cycle(0, 0, "again");
  Cosl *last = cosl_open(0);
  CHECK(last != 0, "final open");
  CHECK(cosl_open(0) == 0, "double open returns NULL");
  cosl_close(last);
  printf(fails ? "EMBED TEST FAILED (%d)\n" : "EMBED TEST PASSED (all cycles)\n", fails);
  return fails != 0;
}
