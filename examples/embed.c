/* examples/embed.c — embedding COSL in a C host via cosl.h.
 *
 * Build: make embed   (or: clang -std=gnu11 -O2 -pthread -I. examples/embed.c cosl.c -o embed)
 */
#include <stdio.h>
#include <string.h>
#include "cosl.h"

/* 1. Simple host function: C-side arithmetic. */
static CoslVal host_add(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  int ok = 0;
  int64_t a = argc > 0 ? cosl_to_int(argv[0], &ok) : 0;
  int64_t b = argc > 1 ? cosl_to_int(argv[1], &ok) : 0;
  return cosl_int(a + b);
}

/* 2. Host function that calls back into COSL (re-entrant cosl_call). */
static CoslVal host_twice(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)ud;
  if (argc < 2) return COSL_NIL;
  CoslVal r = cosl_call(vm, argv[0], 1, &argv[1]);
  CoslVal out[1] = { r };
  return cosl_call(vm, argv[0], 1, out);
}

/* 3. Host function using strings. */
static CoslVal host_greet(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
  (void)vm; (void)ud;
  const char *who = argc > 0 ? cosl_to_str(argv[0], 0) : 0;
  char buf[128];
  snprintf(buf, sizeof buf, "hello, %s!", who ? who : "world");
  return cosl_str(buf);
}

static int eval_ok(Cosl *vm, const char *src) {
  if (cosl_eval(vm, src, 0, "<embed>") == 0) return 1;
  fprintf(stderr, "cosl error: %s", cosl_error(vm));
  return 0;
}

int main(void) {
  CoslConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  Cosl *vm = cosl_open(&cfg);
  if (!vm) { fprintf(stderr, "cosl_open failed\n"); return 1; }

  /* Register host functions as callable COSL globals. */
  if (cosl_register(vm, "c_add", host_add, 0) != 0 ||
      cosl_register(vm, "c_twice", host_twice, 0) != 0 ||
      cosl_register(vm, "c_greet", host_greet, 0) != 0) {
    fprintf(stderr, "cosl_register failed: %s", cosl_error(vm));
    cosl_close(vm);
    return 1;
  }

  /* COSL code calling host functions (host fns are ordinary variadic callables). */
  if (!eval_ok(vm, "print \"c_add ->\" c_add(40 2)\n"
                   "print \"c_greet ->\" c_greet(\"COSL\")\n"
                   "f (x) = { x * 2 }\n"
                   "print \"c_twice ->\" c_twice(f 21)"))
    goto fail;

  /* Hot JIT loop calling a host function every iteration (native + threaded paths). */
  if (!eval_ok(vm, "hot (n acc) = { if n <= 0 { acc } else { hot n - 1 acc + c_add(1 2) } }\n"
                   "print \"hot host loop ->\" hot(20000 0)"))
    goto fail;

  /* COSL -> C values: grab a COSL closure and call it from C. */
  if (!eval_ok(vm, "make_adder (n) = { = (x) { x + n } }\n"
                   "add10 = make_adder(10)"))
    goto fail;
  CoslVal add10 = cosl_global(vm, "add10");
  CoslVal arg = cosl_int(5);
  CoslVal r = cosl_call(vm, add10, 1, &arg);
  int ok = 0;
  printf("cosl_call add10(5) -> %lld\n", (long long)cosl_to_int(r, &ok));

  /* Define a value from C and read it back from COSL. */
  if (cosl_define(vm, "from_c", cosl_str("set by C")) != 0) goto fail;
  if (!eval_ok(vm, "print \"from_c ->\" from_c")) goto fail;

  /* Errors never kill the host process: report, recover, keep going. */
  if (cosl_eval(vm, "print undefined_xyz", 0, "<bad>") == 0) { fprintf(stderr, "expected error\n"); goto fail; }
  printf("error captured: %s", cosl_error(vm));
  if (!eval_ok(vm, "print \"recovered ->\" c_add(1 1)")) goto fail;

  cosl_close(vm);

  /* A second cosl_open after cosl_close re-boots the runtime cleanly. */
  cfg.flags = COSL_CFG_NO_JIT;   /* small arena + interpreter only */
  cfg.arena_bytes = (size_t)64 << 20;
  vm = cosl_open(&cfg);
  if (!vm) { fprintf(stderr, "re-open failed\n"); return 1; }
  if (!eval_ok(vm, "print \"second vm ->\" (= (x) { x * 3 })(7)")) goto fail;
  cosl_print(cosl_global(vm, "print"));
  cosl_close(vm);
  printf("embed demo done\n");
  return 0;

fail:
  cosl_close(vm);
  return 1;
}
