/* cosl.h — Embedding API for COSL (Cedric's Own Sugared Lisp).
 *
 * COSL is a single translation unit (cosl.c + jit.h + stencils.h) with no
 * runtime dependencies. Embedding it is ~6 calls:
 *
 *   #include "cosl.h"
 *
 *   static CoslVal host_add(Cosl *vm, void *ud, int argc, const CoslVal *argv) {
 *     (void)vm; (void)ud;
 *     int ok = 0;
 *     int64_t a = argc > 0 ? cosl_to_int(argv[0], &ok) : 0;
 *     int64_t b = argc > 1 ? cosl_to_int(argv[1], &ok) : 0;
 *     return cosl_int(a + b);
 *   }
 *
 *   int main(void) {
 *     Cosl *vm = cosl_open(0);
 *     cosl_register(vm, "c_add", host_add, 0);
 *     if (cosl_eval(vm, "print c_add(2 3)", 0, "<embed>") != 0)
 *       fprintf(stderr, "%s\n", cosl_error(vm));
 *     cosl_close(vm);
 *     return 0;
 *   }
 *
 * Build: cc -std=gnu11 -O2 -pthread -DCOSL_NO_MAIN -c cosl.c -o libcosl.o
 *        cc -std=gnu11 -O2 -pthread -I. embed.c libcosl.o -o embed
 * (or `make embed` / `make test-embed`). Defining COSL_NO_MAIN omits cosl.c's
 * own CLI main(); the host program provides main().
 *
 * Values (`CoslVal`) are immutable 64-bit tagged words. Values returned by
 * cosl_global(), cosl_call(), cosl_int(), cosl_float(), cosl_str() are copied into
 * the VM's permanent arena (via the same MoveCtx machinery as define_global)
 * and stay valid until cosl_close().
 *
 * One VM per process: cosl_open() boots the process-global COSL runtime (symbols,
 * compiled functions, JIT cache and actors are process-wide) and cosl_close()
 * runs pending defers, closes files and tears it down. cosl_open() may be called
 * again after cosl_close(). API calls are for the host/main thread; actors run
 * as COSL threads and use `extern` FFI for native calls.
 *
 * Errors never abort the host process while inside an API call: fail_at()
 * stores the message + traceback and longjmps to the outermost armed API entry,
 * which resets the dual-stack pointers and returns failure (-1 / COSL_NIL);
 * cosl_error() returns the text. A host function may call cosl_call()/cosl_global()
 * re-entrantly; errors raised there unwind to the enclosing API call.
 * cosl_eval()/cosl_eval_file()/cosl_define()/cosl_register() are not re-entrant
 * from inside a host callback (they return -1 with a message).
 */
#ifndef COSL_H
#define COSL_H

#define COSL_VERSION "0.1.0"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Cosl Cosl;
typedef uint64_t CoslVal;

/* Tagged immediates (same 1-word encoding as the runtime). */
#define COSL_NIL   ((CoslVal)2)
#define COSL_FALSE ((CoslVal)10)
#define COSL_TRUE  ((CoslVal)18)

/* Bit flags for CoslConfig.flags (0 = defaults: JIT on, loops fused, auto). */
enum {
  COSL_CFG_NO_JIT      = 1,   /* interpreter only (--no-jit) */
  COSL_CFG_NO_FUSE     = 2,   /* disable Tarjan SCC loop fusion (--no-loops) */
  COSL_CFG_THREADED    = 4,   /* 1:1 threaded-stencil JIT (--threaded) */
  COSL_CFG_NO_THREADED = 8,   /* never use the threaded tape (force native) */
  COSL_CFG_SHOW_LOOPS  = 16,  /* print fused native loops as COSL (--loops) */
};

typedef struct CoslConfig {
  size_t   arena_bytes;   /* 0 = default 8 GiB reservation; >= 8 MiB otherwise */
  unsigned flags;         /* COSL_CFG_* bitmask */
  int      hot_threshold; /* 0 = default 300: iterations before fusion */
} CoslConfig;

/* Host C function exposed to COSL: receives already-evaluated arguments and
 * returns a COSL value. `vm` is the handle passed to cosl_register()'s caller.
 * Host functions may call cosl_call()/cosl_global() re-entrantly. */
typedef CoslVal (*CoslHostFn)(Cosl *vm, void *ud, int argc, const CoslVal *argv);

/* ---- Lifecycle ---- */
Cosl  *cosl_open(const CoslConfig *cfg);   /* NULL => defaults */
void  cosl_close(Cosl *vm);

/* ---- Evaluation (returns 0 on success, -1 on error) ---- */
int   cosl_eval(Cosl *vm, const char *src, size_t len, const char *name);
int   cosl_eval_file(Cosl *vm, const char *path);
/* Message + traceback of the last error (empty string when none). */
const char *cosl_error(Cosl *vm);

/* ---- Globals & host functions ---- */
CoslVal cosl_global(Cosl *vm, const char *name);              /* COSL_NIL if undefined */
int    cosl_define(Cosl *vm, const char *name, CoslVal val);  /* 0 ok, -1 error */
int    cosl_register(Cosl *vm, const char *name, CoslHostFn fn, void *ud);
/* ---- Modules (`import "name"`) ----
 * A module name is resolved like Lua's `require`: the host's loaders first (in the order added),
 * then next to the importing file, then each directory in COSL_PATH (`dir1:dir2`) and those
 * added with cosl_add_path(); ".cosl" may be left off. A loader returns the module's source text
 * (and its length in *len), or NULL to let the next loader try; COSL copies the text at once.
 * Paths and loaders are reset by cosl_open(), like registered host functions. */
typedef const char *(*CoslLoader)(Cosl *vm, void *ud, const char *name, size_t *len);
int    cosl_add_path(Cosl *vm, const char *dir);                    /* 0 ok, -1 error */
int    cosl_add_loader(Cosl *vm, CoslLoader fn, void *ud);          /* 0 ok, -1 error */
CoslVal cosl_call(Cosl *vm, CoslVal fn, int argc, const CoslVal *argv); /* COSL_NIL on error */

/* ---- Value helpers ---- */
CoslVal     cosl_int(int64_t n);
CoslVal     cosl_float(double d);
CoslVal     cosl_bool(int b);
CoslVal     cosl_str(const char *s);
int        cosl_is_nil(CoslVal v);
int        cosl_is_int(CoslVal v);
int64_t    cosl_to_int(CoslVal v, int *ok);
const char *cosl_to_str(CoslVal v, size_t *len);
/* Prints the COSL `show` form plus newline to stdout (debug aid). */
void       cosl_print(CoslVal v);

#ifdef __cplusplus
}
#endif
#endif /* COSL_H */
