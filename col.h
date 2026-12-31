/* col.h — Embedding API for COL (Cedric's Own Lisp).
 *
 * COL is a single translation unit (col.c + jit.h + stencils.h) with no
 * runtime dependencies. Embedding it is ~6 calls:
 *
 *   #include "col.h"
 *
 *   static ColVal host_add(Col *vm, void *ud, int argc, const ColVal *argv) {
 *     (void)vm; (void)ud;
 *     int ok = 0;
 *     int64_t a = argc > 0 ? col_to_int(argv[0], &ok) : 0;
 *     int64_t b = argc > 1 ? col_to_int(argv[1], &ok) : 0;
 *     return col_int(a + b);
 *   }
 *
 *   int main(void) {
 *     Col *vm = col_open(0);
 *     col_register(vm, "c_add", host_add, 0);
 *     if (col_eval(vm, "print c_add(2 3)", 0, "<embed>") != 0)
 *       fprintf(stderr, "%s\n", col_error(vm));
 *     col_close(vm);
 *     return 0;
 *   }
 *
 * Build: cc -std=gnu11 -O2 -pthread -DCOL_NO_MAIN -c col.c -o libcol.o
 *        cc -std=gnu11 -O2 -pthread -I. embed.c libcol.o -o embed
 * (or `make embed` / `make test-embed`). Defining COL_NO_MAIN omits col.c's
 * own CLI main(); the host program provides main().
 *
 * Values (`ColVal`) are immutable 64-bit tagged words. Values returned by
 * col_global(), col_call(), col_int(), col_float(), col_str() are copied into
 * the VM's permanent arena (via the same MoveCtx machinery as define_global)
 * and stay valid until col_close().
 *
 * One VM per process: col_open() boots the process-global COL runtime (symbols,
 * compiled functions, JIT cache and actors are process-wide) and col_close()
 * runs pending defers, closes files and tears it down. col_open() may be called
 * again after col_close(). API calls are for the host/main thread; actors run
 * as COL threads and use `extern` FFI for native calls.
 *
 * Errors never abort the host process while inside an API call: fail_at()
 * stores the message + traceback and longjmps to the outermost armed API entry,
 * which resets the dual-stack pointers and returns failure (-1 / COL_NIL);
 * col_error() returns the text. A host function may call col_call()/col_global()
 * re-entrantly; errors raised there unwind to the enclosing API call.
 * col_eval()/col_eval_file()/col_define()/col_register() are not re-entrant
 * from inside a host callback (they return -1 with a message).
 */
#ifndef COL_H
#define COL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Col Col;
typedef uint64_t ColVal;

/* Tagged immediates (same 1-word encoding as the runtime). */
#define COL_NIL   ((ColVal)2)
#define COL_FALSE ((ColVal)10)
#define COL_TRUE  ((ColVal)18)

/* Bit flags for ColConfig.flags (0 = defaults: JIT on, loops fused, auto). */
enum {
  COL_CFG_NO_JIT      = 1,   /* interpreter only (--no-jit) */
  COL_CFG_NO_FUSE     = 2,   /* disable Tarjan SCC loop fusion (--no-loops) */
  COL_CFG_THREADED    = 4,   /* 1:1 threaded-stencil JIT (--threaded) */
  COL_CFG_NO_THREADED = 8,   /* never use the threaded tape (force native) */
  COL_CFG_SHOW_LOOPS  = 16,  /* print fused native loops as COL (--loops) */
};

typedef struct ColConfig {
  size_t   arena_bytes;   /* 0 = default 8 GiB reservation; >= 8 MiB otherwise */
  unsigned flags;         /* COL_CFG_* bitmask */
  int      hot_threshold; /* 0 = default 300: iterations before fusion */
} ColConfig;

/* Host C function exposed to COL: receives already-evaluated arguments and
 * returns a COL value. `vm` is the handle passed to col_register()'s caller.
 * Host functions may call col_call()/col_global() re-entrantly. */
typedef ColVal (*ColHostFn)(Col *vm, void *ud, int argc, const ColVal *argv);

/* ---- Lifecycle ---- */
Col  *col_open(const ColConfig *cfg);   /* NULL => defaults */
void  col_close(Col *vm);

/* ---- Evaluation (returns 0 on success, -1 on error) ---- */
int   col_eval(Col *vm, const char *src, size_t len, const char *name);
int   col_eval_file(Col *vm, const char *path);
/* Message + traceback of the last error (empty string when none). */
const char *col_error(Col *vm);

/* ---- Globals & host functions ---- */
ColVal col_global(Col *vm, const char *name);              /* COL_NIL if undefined */
int    col_define(Col *vm, const char *name, ColVal val);  /* 0 ok, -1 error */
int    col_register(Col *vm, const char *name, ColHostFn fn, void *ud);
ColVal col_call(Col *vm, ColVal fn, int argc, const ColVal *argv); /* COL_NIL on error */

/* ---- Value helpers ---- */
ColVal     col_int(int64_t n);
ColVal     col_float(double d);
ColVal     col_bool(int b);
ColVal     col_str(const char *s);
int        col_is_nil(ColVal v);
int        col_is_int(ColVal v);
int64_t    col_to_int(ColVal v, int *ok);
const char *col_to_str(ColVal v, size_t *len);
/* Prints the COL `show` form plus newline to stdout (debug aid). */
void       col_print(ColVal v);

#ifdef __cplusplus
}
#endif
#endif /* COL_H */
