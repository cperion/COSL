/* examples/embed.c — embedding COL in a C host via col.h.
 *
 * Build: make embed   (or: clang -std=gnu11 -O2 -pthread -I. examples/embed.c col.c -o embed)
 */
#include <stdio.h>
#include <string.h>
#include "col.h"

/* 1. Simple host function: C-side arithmetic. */
static ColVal host_add(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)vm; (void)ud;
  int ok = 0;
  int64_t a = argc > 0 ? col_to_int(argv[0], &ok) : 0;
  int64_t b = argc > 1 ? col_to_int(argv[1], &ok) : 0;
  return col_int(a + b);
}

/* 2. Host function that calls back into COL (re-entrant col_call). */
static ColVal host_twice(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)ud;
  if (argc < 2) return COL_NIL;
  ColVal r = col_call(vm, argv[0], 1, &argv[1]);
  ColVal out[1] = { r };
  return col_call(vm, argv[0], 1, out);
}

/* 3. Host function using strings. */
static ColVal host_greet(Col *vm, void *ud, int argc, const ColVal *argv) {
  (void)vm; (void)ud;
  const char *who = argc > 0 ? col_to_str(argv[0], 0) : 0;
  char buf[128];
  snprintf(buf, sizeof buf, "hello, %s!", who ? who : "world");
  return col_str(buf);
}

static int eval_ok(Col *vm, const char *src) {
  if (col_eval(vm, src, 0, "<embed>") == 0) return 1;
  fprintf(stderr, "col error: %s", col_error(vm));
  return 0;
}

int main(void) {
  ColConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  Col *vm = col_open(&cfg);
  if (!vm) { fprintf(stderr, "col_open failed\n"); return 1; }

  /* Register host functions as callable COL globals. */
  if (col_register(vm, "c_add", host_add, 0) != 0 ||
      col_register(vm, "c_twice", host_twice, 0) != 0 ||
      col_register(vm, "c_greet", host_greet, 0) != 0) {
    fprintf(stderr, "col_register failed: %s", col_error(vm));
    col_close(vm);
    return 1;
  }

  /* COL code calling host functions (host fns are ordinary variadic callables). */
  if (!eval_ok(vm, "print \"c_add ->\" c_add(40 2)\n"
                   "print \"c_greet ->\" c_greet(\"COL\")\n"
                   "f (x) = { x * 2 }\n"
                   "print \"c_twice ->\" c_twice(f 21)"))
    goto fail;

  /* Hot JIT loop calling a host function every iteration (native + threaded paths). */
  if (!eval_ok(vm, "hot (n acc) = { if n <= 0 { acc } else { hot n - 1 acc + c_add(1 2) } }\n"
                   "print \"hot host loop ->\" hot(20000 0)"))
    goto fail;

  /* COL -> C values: grab a COL closure and call it from C. */
  if (!eval_ok(vm, "make_adder (n) = { = (x) { x + n } }\n"
                   "add10 = make_adder(10)"))
    goto fail;
  ColVal add10 = col_global(vm, "add10");
  ColVal arg = col_int(5);
  ColVal r = col_call(vm, add10, 1, &arg);
  int ok = 0;
  printf("col_call add10(5) -> %lld\n", (long long)col_to_int(r, &ok));

  /* Define a value from C and read it back from COL. */
  if (col_define(vm, "from_c", col_str("set by C")) != 0) goto fail;
  if (!eval_ok(vm, "print \"from_c ->\" from_c")) goto fail;

  /* Errors never kill the host process: report, recover, keep going. */
  if (col_eval(vm, "print undefined_xyz", 0, "<bad>") == 0) { fprintf(stderr, "expected error\n"); goto fail; }
  printf("error captured: %s", col_error(vm));
  if (!eval_ok(vm, "print \"recovered ->\" c_add(1 1)")) goto fail;

  col_close(vm);

  /* A second col_open after col_close re-boots the runtime cleanly. */
  cfg.flags = COL_CFG_NO_JIT;   /* small arena + interpreter only */
  cfg.arena_bytes = (size_t)64 << 20;
  vm = col_open(&cfg);
  if (!vm) { fprintf(stderr, "re-open failed\n"); return 1; }
  if (!eval_ok(vm, "print \"second vm ->\" (= (x) { x * 3 })(7)")) goto fail;
  col_print(col_global(vm, "print"));
  col_close(vm);
  printf("embed demo done\n");
  return 0;

fail:
  col_close(vm);
  return 1;
}
