/* tests/embed_test.c — exercise the col.h embedding API end to end.
 * Runs several col_open/col_close cycles (default, threaded, no-jit, small
 * arena, reopen) covering host functions, re-entrant col_call, JIT/tiered
 * calls into C, COL->C->COL values, errors + recovery, eval_file, actors.
 */
#include <stdio.h>
#include <string.h>
#include "col.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

static ColVal h_add(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)vm; (void)ud;
  int ok = 0;
  int64_t a = argc > 0 ? col_to_int(argv[0], &ok) : 0;
  int64_t b = argc > 1 ? col_to_int(argv[1], &ok) : 0;
  return col_int(a + b);
}
static ColVal h_echo(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)vm; (void)ud;
  return argc > 0 ? argv[0] : COL_NIL;
}
static ColVal h_bad(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)ud;
  /* call something non-callable -> COL error unwinds to the outer API entry */
  return argc > 0 ? col_call(vm, argv[0], 0, 0) : COL_NIL;
}
static ColVal h_apply(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)ud;
  if (argc < 1) return COL_NIL;
  return col_call(vm, argv[0], argc - 1, argv + 1);
}
static ColVal h_sum_args(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)vm; (void)ud;
  int64_t s = 0; int ok;
  for (int i = 0; i < argc; i++) s += col_to_int(argv[i], &ok);
  return col_int(s);
}

static void run_cycle(unsigned flags, size_t arena, const char *label) {
  ColConfig cfg; memset(&cfg, 0, sizeof cfg);
  cfg.flags = flags; cfg.arena_bytes = arena;
  Col *vm = col_open(&cfg);
  if (!vm) { printf("FAIL: col_open (%s)\n", label); fails++; return; }
  CHECK(col_register(vm, "c_add", h_add, 0) == 0, "register c_add");
  CHECK(col_register(vm, "c_echo", h_echo, 0) == 0, "register c_echo");
  CHECK(col_register(vm, "c_bad", h_bad, 0) == 0, "register c_bad");
  CHECK(col_register(vm, "c_apply", h_apply, 0) == 0, "register c_apply");
  CHECK(col_register(vm, "c_sum", h_sum_args, 0) == 0, "register c_sum");
  CHECK(col_register(vm, "c_add", h_add, 0) == -1, "duplicate register fails");
  CHECK(col_error(vm)[0] != 0, "error message set on duplicate register");

  /* hot JIT loop calling a host function every iteration (native & threaded) */
  CHECK(col_eval(vm, "hot (n acc) = { if n <= 0 { acc } else { hot n - 1 acc + c_add(1 2) } }\n"
                     "r1 = hot(30000 0)", 0, "<t>") == 0, "eval hot");
  CHECK(col_to_int(col_global(vm, "r1"), 0) == 90000, "hot result");
  /* re-entrant col_call from inside a host function */
  CHECK(col_eval(vm, "g (x) = { c_add(x 10) }\n"
                     "r2 = (= (f n) { c_apply(f n) })(g 5)", 0, "<t>") == 0, "eval reentrant");
  CHECK(col_to_int(col_global(vm, "r2"), 0) == 15, "reentrant result");
  /* variadic host function */
  CHECK(col_eval(vm, "r3 = c_sum(1 2 3 4 5 6 7 8 9 10)", 0, "<t>") == 0, "eval variadic host");
  CHECK(col_to_int(col_global(vm, "r3"), 0) == 55, "variadic host result");
  /* values round-tripping COL -> host -> COL */
  CHECK(col_eval(vm, "r4 = c_echo(123)", 0, "<t>") == 0, "eval echo");
  CHECK(col_to_int(col_global(vm, "r4"), 0) == 123, "echo int");
  CHECK(col_eval(vm, "big = c_echo([1 2 3])", 0, "<t>") == 0, "eval echo vec");
  CHECK(col_eval(vm, "dump = 0", 0, "<t>") == 0, "eval after echo");
  /* host-triggered error unwinds cleanly and the VM recovers */
  CHECK(col_eval(vm, "rbad = c_bad(42)", 0, "<t>") == -1, "host error propagates");
  CHECK(strstr(col_error(vm), "cannot call") != 0, "host error message");
  CHECK(col_eval(vm, "r5 = c_add(3 4)", 0, "<t>") == 0, "recover after host error");
  CHECK(col_to_int(col_global(vm, "r5"), 0) == 7, "recovered value");
  /* eval_file + idempotence + import fixture */
  CHECK(col_eval_file(vm, "tests/helper_mod.col") == 0, "eval_file");
  CHECK(col_to_int(col_global(vm, "imported_magic"), 0) == 42, "file global");
  CHECK(col_eval_file(vm, "tests/helper_mod.col") == 0, "eval_file idempotent");
  CHECK(col_eval(vm, "r6 = imported_triple(5)", 0, "<t>") == 0, "use imported fn");
  CHECK(col_to_int(col_global(vm, "r6"), 0) == 15, "imported fn result");
  /* runtime data reader/writer primitives across JIT/threaded paths */
  CHECK(col_eval(vm, "rs = show(load_string(\"(1 [2 3] \\\"x\\\")\"))", 0, "<t>") == 0, "eval load_string/show");
  {
    size_t sl = 0;
    const char *sv = col_to_str(col_global(vm, "rs"), &sl);
    const char *exp = "(1 [2 3] \"x\")";
    size_t el = strlen(exp);
    CHECK(sv && sl == el && !memcmp(sv, exp, el), "read/show result");
  }
  CHECK(col_eval(vm, "bad_read = load_string(\"(1\")", 0, "<t>") == -1, "load_string error propagates");
  CHECK(strstr(col_error(vm), "load_string:") != 0, "load_string error message");
  /* actors still work under this arena/flags (host fn inside an actor) */
  CHECK(col_eval(vm, "pa = spawn((= () { c_add(20 22) }))\n"
                     "r7 = join(pa)", 0, "<t>") == 0, "actor eval");
  CHECK(col_to_int(col_global(vm, "r7"), 0) == 42, "actor result");
  col_close(vm);
  printf("embed cycle %-10s ok\n", label);
}

int main(void) {
  col_close(0);
  run_cycle(0, 0, "default");
  run_cycle(COL_CFG_THREADED, (size_t)64 << 20, "threaded");
  run_cycle(COL_CFG_NO_JIT, (size_t)32 << 20, "nojit32m");
  run_cycle(0, (size_t)64 << 20, "jit64m");
  run_cycle(0, 0, "again");
  Col *last = col_open(0);
  CHECK(last != 0, "final open");
  CHECK(col_open(0) == 0, "double open returns NULL");
  col_close(last);
  printf(fails ? "EMBED TEST FAILED (%d)\n" : "EMBED TEST PASSED (all cycles)\n", fails);
  return fails != 0;
}
