/* cosl.c: COSL (Cedric's Own Sugared Lisp) — Homoiconic Single-IR SBBV + BBVBT Fusion JIT
 *         on Dual GC-Free Stacks (`a` scratch, `b` results).
 *
 *   lua mkstencils.lua
 *   clang -std=gnu11 -O2 -Wall -Wextra -Werror -o cosl cosl.c
 *   ./cosl [--stats] [--loops] [--no-loops] [--threaded] [--no-jit] [--hot N] program.cosl
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include "cosl.h"
/* Two concurrency builds. Native: actors on their own pthreads, tasks on a pool of stackful
 * (ucontext) worker threads. Wasm: one thread; tasks run inline when awaited. */
#ifndef __wasm__
#include <pthread.h>
#include <ucontext.h>
#include <poll.h>
#define CL_HAS_THREADS  1
#define CL_TLS          _Thread_local
#define MAX_ACTOR_SLOTS 128
#define TASK_WORKERS    4
#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#define CL_HAS_EPOLL 1
#else
#define CL_HAS_EPOLL 0
#endif
#else
#define CL_HAS_THREADS  0
#define CL_TLS
#define MAX_ACTOR_SLOTS 32  /* nested awaited tasks run inline, one slot per level */
#define CL_HAS_EPOLL    0
#endif
#ifdef __wasm__
#include <math.h>
#else
#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#endif

#if defined(__clang__) && defined(__wasm__)
#define CL_HAS_JIT        1
#define CL_HAS_NATIVE_JIT 0
#define CL_TH_NREGS       5
#define CL_CC
#define CL_SLOW_CC
#define CL_TAIL           __attribute__((musttail)) return
#elif defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && __has_attribute(preserve_none)
#define CL_HAS_JIT        1
#define CL_CC             __attribute__((preserve_none))
#define CL_SLOW_CC        __attribute__((preserve_all))
#define CL_TAIL           __attribute__((musttail)) return
#if defined(__x86_64__) && !defined(CL_NO_NATIVE_JIT)
#define CL_HAS_NATIVE_JIT 1
#else
#define CL_HAS_NATIVE_JIT 0
#endif
#if defined(__aarch64__)
#define CL_TH_NREGS       5
#else
#define CL_TH_NREGS       4
#endif
#else
#define CL_HAS_JIT        0
#define CL_HAS_NATIVE_JIT 0
#define CL_TH_NREGS       4
#define CL_CC
#define CL_SLOW_CC
#define CL_TAIL           return
#endif
#define SLOW        __attribute__((noinline, cold))
#define SOME_BUILDS __attribute__((unused))  /* used only by some build variants (e.g. not wasm) */
#define LIKELY(e)   __builtin_expect(!!(e), 1)
#define UNLIKELY(e) __builtin_expect(!!(e), 0)

/* ------------------------------------------------------------- 1-word tagged V
 *   ...1   63-bit signed integer: (n << 1) | 1
 *   .010   immediates: nil (2), false (10), true (18), () (26)
 *   0100   file handle: (idx << 4) | 4
 *   1100   fat-slice vector: (len << 34) | (arena_word_off << 4) | 12
 *   .110   IR slot variable: (slot_id << 3) | 6
 *   .000   8B-aligned pointer to immutable object on stack a, stack b, or perm */
typedef uint64_t V;
enum { PAIR = 0, STR = 1, FN = 2, SYM = 3, VEC = 4, FLT = 5, PTR = 6 };
enum { VEC_ANY = 0, VEC_F64 = 1, VEC_I64 = 2, VEC_I32 = 3, VEC_U8 = 4 };
enum { FFI_VOID = 0, FFI_I32 = 1, FFI_I64 = 2, FFI_F64 = 3, FFI_CSTR = 4, FFI_PTR = 5 };
enum {
  F_ANY = 0, F_INT = 1, F_NIL = 2, F_BOOL = 3, F_LIST = 4,
  F_FULL = 5, F_NONE = 6, F_STR = 7, F_FN = 8, F_VEC = 9, F_FLT = 10, KINDS = 11
};
enum {
  SELF = -1, RIP = -2, RFP = -3, SA = -4, SB = -5,
  SWAP = -6, BASE = -7, MARK = -8, LIMIT = -9, FRAME = 9
};
enum { ON_A = 0, ON_B = 1, RETURN = 2 };
enum {
  RT_PRIM = 0, RT_GLOBAL = 1, RT_VEC = 2, RT_CLOS = 3, RT_TIDY = 4,
  RT_DEFER_PUSH = 5, RT_DEFER_POP = 6, RT_APPLY_MANY = 7,
  RT_GROW = 8, RT_CSTR = 9, RT_GROW_F64 = 10, RT_VEC_AT = 11, RT_PROMOTE_AB = 12, RT_HOST_CALL = 13
};

#define CHUNK       8192
#define CL_NREGS    5
#define CL_NFREGS   6
#define MAX_FNS     16384
#define NIL         ((V)2)
#define FALSE       ((V)10)
#define TRUE        ((V)18)
#define EMPTY       ((V)26)
#define EMPTY_VEC   ((V)12)
#define EMPTY_VEC_SUB(s) (((V)(s) << 4) | 12ULL)
#define IS_INT(v)   (((v) & 1) != 0)
#define IS_FILE(v)  (((v) & 15) == 4)
#define IS_VEC(v)   (((v) & 15) == 12)
#define IS_SLOT(v)  (((v) & 7) == 6)
#define IS_PTR(v)   ((v) != 0 && ((v) & 7) == 0)
#define INT(n)      (((V)(uint64_t)(int64_t)(n) << 1) | 1ULL)
#define NUM(v)      ((int64_t)(v) >> 1)
#define SLOT(i)     (((V)(uint32_t)(i) << 3) | 6ULL)
#define SLOT_ID(v)  ((int)((v) >> 3))
#define P(v)        ((V *)(uintptr_t)(v))
#define HDR(k, n)        (((V)(n) << 8) | ((V)(k) << 1) | 1ULL)
#define HDR_EX(k, s, n)  (((V)(n) << 8) | ((V)(s) << 4) | ((V)(k) << 1) | 1ULL)
#define KIND(v)          ((int)((P(v)[0] >> 1) & 7))
#define VEC_SUB_HDR(h)   ((int)(((h) >> 4) & 15))
#define LEN(v)           ((size_t)(P(v)[0] >> 8))
#define VEC_LEN(v)  ((size_t)((v) >> 34))
#define VEC_PTR(v)  (g_vm.arena + (((v) >> 4) & 0x3fffffffULL))
#define MAKE_VEC(p,n) ((((V)(size_t)(n)) << 34) | (((V)((p) - g_vm.arena)) << 4) | 12ULL)
#define IS(v, k)    (IS_PTR(v) && KIND(v) == (k))
#define HEAD(v)     (P(v)[1])
#define TAIL(v)     (P(v)[2])
#define SECOND(v)   HEAD(TAIL(v))
#define THIRD(v)    HEAD(TAIL(TAIL(v)))
#define FOURTH(v)   HEAD(TAIL(TAIL(TAIL(v))))
#define VEC_AT(v,i) (VEC_PTR(v)[1 + (i)])
#define UPVAL(v,i)  (P(v)[2 + (i)])
#define TEXT(v)     ((char *)(P(v) + 1))
#define TRUTHY(v)   ((v) != NIL && (v) != FALSE)
#define BOOL(e)     ((e) ? TRUE : FALSE)
#define STR_WORDS(n)(1 + ((n) + 8) / 8)
#define PACK_SWAP(sw, fid, ln) (((V)((sw) & 1)) | ((V)(uint16_t)(fid) << 16) | ((V)(uint32_t)(ln) << 32))

struct Fn;
struct Version;
typedef struct Cell { V value, sym; int macro, prelude; V lazy; int early; } Cell;  /* lazy, early: see force_value */
typedef struct { V hdr; Cell *cell; int prim; unsigned hash; char text[]; } Sym;
typedef struct { V first, last; } List;
#define S_SYM(v) ((Sym *)(uintptr_t)(v))
#define FN_OF(f) ((struct Fn *)(uintptr_t)P(f)[1])

typedef struct {
  V node;            /* ANF S-expression at this cut point */
  int16_t ret_dst;   /* slot bound by call/promote (-1 at entry point 0) */
  int16_t n_live;
  int16_t *live;     /* sorted live slot IDs entering `node` */
  uint8_t *free;     /* slots free in `node`, precomputed at compile time */
} Cut;

typedef struct {
  void *addr;
  uint8_t ret, nargs, n_gpr, n_xmm;
  uint8_t args[14];
} FfiSig;

enum { FD_OS = 0, FD_NULL, FD_ZERO, FD_CONS };
typedef struct Fd {
  int in_use, kind, os_fd, close_os, rw;   /* rw: 1 = read, 2 = write */
  char *rbuf;
  size_t rcap, rpos, rlen;
} Fd;

typedef struct Fn {
  uint16_t id, shape_id;
  V name, params, body, closure_perm, keys_list_perm;
  const char *file;
  int arity, rest, ncaps, n_fields, nslots, self_slot, line;
  int64_t exact;
  V *slot_names;
  V *env_names;
  uint16_t *env_fn_ids;
  Cut *cuts;
  int16_t ncuts, cap_cuts;
  uint8_t is_opaque, can_alloc, needs_swap, is_ns, is_macro;
  FfiSig *ffi;
  CoslHostFn host_cb;   /* non-NULL: C host function (cosl_register); body is `%host-call` */
  void *host_ud;
  struct Cell **reads;  /* while checking: the globals this function reads ... */
  struct Fn **inner;    /* ... and the functions it makes closures of (see force_reachable) */
  int nreads, ninner;
  uint32_t walked;
} Fn;

typedef struct Vm {
  V *fp, *a, *b, *arena;
  uint64_t r[8];     /* r[0..4] persistent GPRs, r[5]=x, r[6]=y */
  double   f[8];     /* f[0..5] persistent XMMs, f[6]=fx, f[7]=fy */
  uint64_t stage[256];

  V *stack, *stack_a, *stack_b, *top_b, *out_b, *perm, *perm_base, *perm_limit, *spare_a;
  V *defers;
  size_t ndefers;
  Fd *fds;
  size_t nfds, cap_fds;
  char io_err[256];
  char *buf;
  size_t blen, bcap;
  const char *file;
  int line, number_lines, busy;
  V type_names[11];

  int use_jit, threaded, nregs, fuse_loops, show_loops, hot_threshold;
} Vm;

/* Per-OS-thread counters. They live outside `Vm` on purpose: a task's Vm is swapped in and
 * out of a worker thread, but the JIT code buffer and version table these index into belong
 * to the thread itself (see jit_thread_init). */
typedef struct {
  uint64_t moved_words, tidies;     /* --stats: dual-stack traffic */
  unsigned nversions, nfused;       /* JIT version ids (index g_vers) and fused loops */
  unsigned aot_hits;                /* versions running C compiled ahead of time (aot.h) */
  size_t native_bytes, rare_bytes;  /* fill of this thread's hot / cold code buffer */
} ThreadStats;

#if CL_HAS_THREADS
typedef pthread_mutex_t ClMu;
typedef pthread_cond_t  ClCv;
#define CL_MU_INIT PTHREAD_MUTEX_INITIALIZER
static inline void mu_init(ClMu *m)   { pthread_mutex_init(m, 0); }
static inline void cv_init(ClCv *c)   { pthread_cond_init(c, 0); }
static inline void mu_lock(ClMu *m)   { pthread_mutex_lock(m); }
static inline void mu_unlock(ClMu *m) { pthread_mutex_unlock(m); }
static inline void cv_wait(ClCv *c, ClMu *m) { pthread_cond_wait(c, m); }
static inline void cv_signal(ClCv *c) { pthread_cond_signal(c); }
static inline void cv_bcast(ClCv *c)  { pthread_cond_broadcast(c); }
static inline int cv_timedwait(ClCv *c, ClMu *m, const struct timespec *ts) { return pthread_cond_timedwait(c, m, ts); }
#else
typedef int ClMu;
typedef int ClCv;
#define CL_MU_INIT 0
static inline void mu_init(ClMu *m)   { *m = 0; }
static inline void cv_init(ClCv *c)   { *c = 0; }
static inline void mu_lock(ClMu *m)   { (void)m; }
static inline void mu_unlock(ClMu *m) { (void)m; }
static inline __attribute__((unused)) void cv_wait(ClCv *c, ClMu *m) { (void)c; (void)m; }
static inline void cv_signal(ClCv *c) { (void)c; }
static inline void cv_bcast(ClCv *c)  { (void)c; }
static inline SOME_BUILDS int cv_timedwait(ClCv *c, ClMu *m, const struct timespec *ts) { (void)c; (void)m; (void)ts; return 0; }
#endif

static CL_TLS Vm g_vm;
static CL_TLS int g_cur_actor_id;
static CL_TLS int g_cur_actor_slot = -1;
static CL_TLS int g_actor_thread_slot = -1; /* slot owned by this dedicated actor thread */
static CL_TLS ThreadStats g_ts;
#ifndef __wasm__
/* Where a failing task body or actor turn unwinds to. It lives on that task's own C stack
 * and is swapped in and out with the task (task_worker_run), so a parked task never unwinds
 * into whatever ran on this worker after it. Being innermost, it wins over the cosl.h catch. */
typedef struct TaskCatch {
  jmp_buf jb;
  char err[1024];                     /* "file:line: message" + traceback */
  char msg[512]; const char *file;    /* the bare message and where it was raised (for --check) */
  int line, off;                      /* off: reader byte offset, or -1 when not reading */
} TaskCatch;
static CL_TLS int g_reading;          /* inside the reader: errors carry a byte offset */
static CL_TLS TaskCatch *g_task_catch;
#endif
static Vm g_boot_vm;
static V *g_arena, *g_shared_perm_limit, *g_actor_perm, *g_actor_perm_hi;
static Fn *g_fns[MAX_FNS];
static _Atomic uint16_t g_nfns;
static uint16_t g_actor_send_fid, g_become_tag_fid;
static Fn *g_actor_send_fn, *g_become_tag_fn;
static ClMu g_sym_mu = CL_MU_INIT, g_actor_mu = CL_MU_INIT, g_compile_mu = CL_MU_INIT;

/* ---------------- Embedding state (cosl.h) ---------------- */
struct Cosl {
  CoslConfig cfg;
  int open, has_err;
  char err[1024];
  void *arena_map; size_t arena_map_len;   /* main arena (mmap) */
  V *stack_map, *defers_map;               /* reserve_mem() blocks */
};
static struct Cosl g_cosl;
static CL_TLS V *g_host_fp;   /* caller frame while a CoslHostFn runs (re-entrant cosl_call) */
static CL_TLS int g_host_room;
#ifndef __wasm__
static CL_TLS jmp_buf g_err_jmp;
static CL_TLS int g_err_active;
#endif
static CL_TLS int g_api_depth;
static _Atomic uint64_t g_agg_moved, g_agg_tidies, g_agg_vers, g_agg_fused;
/* A finishing thread adds its --stats counters to the process totals. */
static SOME_BUILDS void ts_flush(void) {
  atomic_fetch_add(&g_agg_moved, g_ts.moved_words); atomic_fetch_add(&g_agg_tidies, g_ts.tidies);
  atomic_fetch_add(&g_agg_vers, g_ts.nversions);    atomic_fetch_add(&g_agg_fused, g_ts.nfused);
}
#ifndef __wasm__
static CL_TLS sigjmp_buf g_overflowed;
static CL_TLS int g_has_jmpbuf;
#endif

/* The reader's position in the text being read; offsets are measured from g_src_base and
 * equal source-file offsets (alias_blocks preserves length). */
static CL_TLS const char *g_src, *g_end, *g_src_base;
static inline uint32_t src_off(void) { return (uint32_t)(g_src - g_src_base); }

/* ------------------------------------------------------------- objects, symbols & printing */
static SLOW void fail_at(const char *file, int line, V *fp, const char *fmt, ...);
#define FAIL(...) fail_at(g_vm.file, g_vm.line, 0, __VA_ARGS__)
/* In runtime helpers that carry the usual `(f, ln, fp)` call-site triple: */
#define BAD(...) fail_at(f, ln, fp, __VA_ARGS__)
#define NEED(ok, ...) do { if (!(ok)) BAD(__VA_ARGS__); } while (0)

static inline V *perm_alloc(size_t w) {
  if (UNLIKELY(g_vm.perm_limit && g_vm.perm + w > g_vm.perm_limit)) FAIL("permanent arena exhausted");
  V *p = g_vm.perm; g_vm.perm += w; return p;
}
static inline V pair_at(V *p, V h, V t) {
  p[0] = HDR(PAIR, 0); p[1] = h; p[2] = t; return (V)(uintptr_t)p;
}
static inline V str_at(V *p, const char *s, size_t n) {
  p[0] = HDR(STR, n); p[STR_WORDS(n) - 1] = 0;
  if (n) memcpy(p + 1, s, n);
  return (V)(uintptr_t)p;
}
static inline V pcons(V h, V t) { return pair_at(perm_alloc(3), h, t); }
static inline V plist_arr(const V *a, size_t n) {
  V r = EMPTY;
  while (n--) r = pcons(a[n], r);
  return r;
}
#define PLIST(...) plist_arr((const V[]){ __VA_ARGS__ }, sizeof((const V[]){ __VA_ARGS__ }) / sizeof(V))
static inline V plist1(V a)                { return PLIST(a); }
static inline V plist2(V a, V b)           { return PLIST(a, b); }
static inline V plist3(V a, V b, V c)      { return PLIST(a, b, c); }
static inline V plist4(V a, V b, V c, V d) { return PLIST(a, b, c, d); }
static inline V plist5(V a, V b, V c, V d, V e) { return PLIST(a, b, c, d, e); }
static inline void plist_add(List *l, V x) {
  V p = pcons(x, EMPTY);
  l->last = (l->first == EMPTY) ? (l->first = p) : (TAIL(l->last) = p);
}
static inline V cons_a(V h, V t) { V r = pair_at(g_vm.a, h, t); g_vm.a += 3; return r; }
static inline void list_add_a(List *l, V x) {
  V p = cons_a(x, EMPTY);
  l->last = (l->first == EMPTY) ? (l->first = p) : (TAIL(l->last) = p);
}
static inline V perm_str(const char *s, size_t n) { return str_at(perm_alloc(STR_WORDS(n)), s, n); }
static inline V flt_at(V *p, double d) {
  p[0] = HDR(FLT, 0); memcpy(p + 1, &d, 8); return (V)(uintptr_t)p;
}
static inline double flt_val(V v) { double d; memcpy(&d, P(v) + 1, 8); return d; }
static inline V perm_flt(double d) { return flt_at(perm_alloc(2), d); }
static inline V flt_a(double d)    { V r = flt_at(g_vm.a, d); g_vm.a += 2; return r; }
static inline V flt_b(double d)    { V r = flt_at(g_vm.b, d); g_vm.b += 2; return r; }
static inline V ptr_at(V *p, void *ptr) { p[0] = HDR(PTR, 0); p[1] = (V)(uintptr_t)ptr; return (V)(uintptr_t)p; }
static inline void *ptr_val(V v) { return (void *)(uintptr_t)P(v)[1]; }
static inline V ptr_a(void *ptr) { if (!ptr) return NIL; V r = ptr_at(g_vm.a, ptr); g_vm.a += 2; return r; }
static inline V str_a(const char *s, size_t n) { V r = str_at(g_vm.a, s, n); g_vm.a += STR_WORDS(n); return r; }
static inline int vec_elem_sz(int sub) { return sub == VEC_I32 ? 4 : sub == VEC_U8 ? 1 : 8; }
static inline size_t vec_data_words(int sub, size_t n) { return (n * (size_t)vec_elem_sz(sub) + 7) >> 3; }
static inline size_t vec_total_words(int sub, size_t n) { return 1 + vec_data_words(sub, n); }
static inline int vec_sub(V v) { return VEC_LEN(v) == 0 ? (int)((v >> 4) & 15) : VEC_SUB_HDR(VEC_PTR(v)[0]); }
static inline V vec_peek_elem(V v, int sub, size_t idx, V fbox[2]) {
  V *p = VEC_PTR(v);
  if (sub == VEC_ANY) return p[1 + idx];
  if (sub == VEC_F64) { fbox[0] = HDR(FLT, 0); fbox[1] = p[1 + idx]; return (V)(uintptr_t)fbox; }
  if (sub == VEC_I64) return INT((int64_t)p[1 + idx]);
  if (sub == VEC_I32) { int32_t x; memcpy(&x, (const char *)(p + 1) + idx * 4, 4); return INT((int64_t)x); }
  return INT((int64_t)((const uint8_t *)(p + 1))[idx]);
}
static inline V vec_read_elem(V v, size_t idx) {
  _Alignas(8) V fb[2];
  V r = vec_peek_elem(v, VEC_SUB_HDR(VEC_PTR(v)[0]), idx, fb);
  return r == (V)(uintptr_t)fb ? flt_a(flt_val(r)) : r;
}
static inline int in_scratch(V y, V *arena, V *base, V *a) {
  if (IS_PTR(y)) return P(y) >= base && P(y) < a;
  if (IS_VEC(y) && VEC_LEN(y) > 0) {
    V *hy = arena + ((y >> 4) & 0x3fffffffULL);
    return hy < a && hy + 1 + vec_data_words(VEC_SUB_HDR(hy[0]), VEC_LEN(y)) > base;
  }
  return 0;
}
static inline double cl_sqrt(double d) {
#if defined(__x86_64__)
  double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(d)); return r;
#else
  return __builtin_sqrt(d);
#endif
}
static inline int flt_fits_i63(double d) {
  uint64_t bits; memcpy(&bits, &d, 8);
  uint64_t ab = bits & 0x7fffffffffffffffULL;
  return ab < 0x43d0000000000000ULL || bits == 0xc3d0000000000000ULL;
}
static inline int is_list(V v) { return v == EMPTY || IS(v, PAIR); }
static inline int is_seq_fact(int fk) { return fk == F_LIST || fk == F_FULL || fk == F_NONE; }
static inline int is_imm_fact(int fk) { return fk == F_INT || fk == F_NIL || fk == F_BOOL || fk == F_NONE; }
static inline int is_unboxed_fact(int fk) { return is_imm_fact(fk) || fk == F_FLT; }

static inline V *heap_ptr(V v) {
  if (IS_PTR(v)) return P(v);
  if (IS_VEC(v) && VEC_LEN(v) > 0) return VEC_PTR(v);
  return 0;
}

static inline int fact_of_val(V v) {
  if (!v) return F_NIL;
  if (v & 1) return F_INT;
  if (v == NIL) return F_NIL;
  if (v == TRUE || v == FALSE) return F_BOOL;
  if (v == EMPTY) return F_NONE;
  if (IS_VEC(v)) return F_VEC;
  if (IS_FILE(v) || IS_SLOT(v)) return F_ANY;
  switch (KIND(v)) {
    case PAIR: return F_FULL; case STR: return F_STR;
    case FN: return F_FN; case FLT: return F_FLT; default: return F_ANY;
  }
}

static inline void poison_mem(V *lo, V *hi) {
#ifdef POISON
  while (lo < hi) *lo++ = 0xdeaddeaddeaddea8ULL;
#else
  (void)lo; (void)hi;
#endif
}

static V *reserve_mem(size_t bytes);
static V run_closure(V f, V args, int keep);

static void fd_close_all(Fd *fds, size_t nfds);

static SLOW _Noreturn void vm_quit(void) {
  g_vm.busy = 1;
  if (g_cur_actor_id == 0 && g_vm.ndefers) {
    static V *spare_stk;
    const size_t each = (size_t)1 << 22;
    if (!spare_stk) spare_stk = reserve_mem(each);
    g_vm.stack = spare_stk;
    g_vm.stack_a = g_vm.spare_a;
    g_vm.top_b = g_vm.stack_a + (each / 8);
    while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  }
  fd_close_all(g_vm.fds, g_vm.nfds);
  g_vm.fds = 0; g_vm.nfds = g_vm.cap_fds = 0;
  exit(1);
}

static void buf_appendf(char *buf, size_t cap, size_t *off, const char *fmt, ...) {
  if (*off >= cap) return;
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
  va_end(ap);
  if (n > 0) { *off += (size_t)n; if (*off >= cap) *off = cap - 1; }
}

static void fail_trace(char *buf, size_t cap, size_t *off, V *fp) {
  for (int d = 0; fp && fp[RFP] && d < 20; fp = P(fp[RFP]), d++) {
    uint16_t fid = (uint16_t)((fp[SWAP] >> 16) & 0xffff);
    int ln = (int)(fp[SWAP] >> 32);
    uint16_t nfns = atomic_load_explicit(&g_nfns, memory_order_acquire);
    Fn *fn = (fid && fid <= nfns) ? g_fns[fid] : 0;
    if (fn && (fn->name || ln)) {
      buf_appendf(buf, cap, off, "  in %s", fn->name ? S_SYM(fn->name)->text : "fn");
      if (fn->file && ln) buf_appendf(buf, cap, off, " (%s:%d)", fn->file, ln);
      buf_appendf(buf, cap, off, "\n");
    }
  }
}

static SLOW void fail_at(const char *file, int line, V *fp, const char *fmt, ...) {
  char msg[1200];
  size_t off = 0; msg[0] = 0;
  if (file && !strcmp(file, "?")) {  /* raised in the prelude: say where the program called it */
    file = g_vm.file; line = g_vm.line;  /* the statement running, unless a frame knows better */
    for (V *f = fp; f && f[RFP]; f = P(f[RFP])) {
      uint16_t fid = (uint16_t)((f[SWAP] >> 16) & 0xffff);
      Fn *caller = (fid && fid <= atomic_load_explicit(&g_nfns, memory_order_acquire)) ? g_fns[fid] : 0;
      if (caller && caller->file && strcmp(caller->file, "?") && (f[SWAP] >> 32)) { file = caller->file; line = (int)(f[SWAP] >> 32); break; }
    }
  }
  if (file) {
    buf_appendf(msg, sizeof msg, &off, "%s:", file);
    if (line) buf_appendf(msg, sizeof msg, &off, "%d:", line);
    buf_appendf(msg, sizeof msg, &off, " ");
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg + off, sizeof msg - off, fmt, ap);
  va_end(ap);
#ifndef __wasm__
  if (g_task_catch) {
    TaskCatch *tc = g_task_catch;
    snprintf(tc->msg, sizeof tc->msg, "%s", msg + off);
    tc->file = file; tc->line = line; tc->off = g_reading ? (int)src_off() : -1;
    size_t eo = (size_t)snprintf(tc->err, sizeof tc->err, "%s\n", msg);
    if (eo >= sizeof tc->err) eo = sizeof tc->err - 1;
    fail_trace(tc->err, sizeof tc->err, &eo, fp);
    longjmp(tc->jb, 1);
  }
  if (g_err_active) {
    size_t eo = (size_t)snprintf(g_cosl.err, sizeof g_cosl.err, "%s\n", msg);
    if (eo >= sizeof g_cosl.err) eo = sizeof g_cosl.err - 1;
    fail_trace(g_cosl.err, sizeof g_cosl.err, &eo, fp);
    g_cosl.has_err = 1;
    longjmp(g_err_jmp, 1);
  }
#endif
  fflush(stdout);
  fputs(msg, stderr);
  fputc('\n', stderr);
  char tb[1024]; size_t to = 0; tb[0] = 0;
  fail_trace(tb, sizeof tb, &to, fp);
  if (to) fputs(tb, stderr);
  vm_quit();
}

static _Atomic V g_syms[65536];
static size_t g_nsyms;

static V *alloc_shared_perm(size_t words) {
  if (!g_actor_perm) return perm_alloc(words);
  if (g_actor_perm + words > g_actor_perm_hi) { mu_unlock(&g_sym_mu); FAIL("shared actor perm exhausted"); }
  V *p = g_actor_perm; g_actor_perm += words; return p;
}
static V shared_perm_ptr(void *ptr) {
  if (!ptr) return NIL;
  mu_lock(&g_sym_mu);
  V *p = alloc_shared_perm(2);
  mu_unlock(&g_sym_mu);
  return ptr_at(p, ptr);
}
static uint16_t register_fn(Fn *fn) {
  uint16_t id = atomic_load_explicit(&g_nfns, memory_order_relaxed) + 1;
  if (id >= MAX_FNS) FAIL("too many functions");
  fn->id = id;
  g_fns[id] = fn;
  atomic_store_explicit(&g_nfns, id, memory_order_release);
  return id;
}

static V intern(const char *s, size_t n) {
  unsigned h = 2166136261u;
  for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
  for (unsigned i = h;; i++) {
    V v = atomic_load_explicit(&g_syms[i & 65535], memory_order_acquire);
    if (!v) break;
    if (S_SYM(v)->hash == h && LEN(v) == n && !memcmp(S_SYM(v)->text, s, n)) return v;
  }
  mu_lock(&g_sym_mu);
  for (unsigned i = h;; i++) {
    V v = atomic_load_explicit(&g_syms[i & 65535], memory_order_relaxed);
    if (!v) {
      if (g_nsyms >= 49152) { mu_unlock(&g_sym_mu); FAIL("too many symbols"); }
      size_t w = (sizeof(Sym) + n + 8) / 8;
      Sym *y = (Sym *)(uintptr_t)alloc_shared_perm(w);
      y->hdr = HDR(SYM, n); y->cell = 0; y->prim = -1; y->hash = h;
      memcpy(y->text, s, n); y->text[n] = 0;
      g_nsyms++;
      V nv = (V)(uintptr_t)y;
      atomic_store_explicit(&g_syms[i & 65535], nv, memory_order_release);
      mu_unlock(&g_sym_mu);
      return nv;
    }
    if (S_SYM(v)->hash == h && LEN(v) == n && !memcmp(S_SYM(v)->text, s, n)) {
      mu_unlock(&g_sym_mu);
      return v;
    }
  }
}
static inline V sym(const char *s) { return intern(s, strlen(s)); }

static Cell *cell_of(V name) {
  Sym *y = S_SYM(name);
  if (!y->cell) {
    y->cell = (Cell *)(uintptr_t)perm_alloc((sizeof(Cell) + 7) / 8);
    *y->cell = (Cell){ 0, name, 0, 0, 0, 0 };
  }
  return y->cell;
}

static inline const char *buf_text(void) { return g_vm.buf ? g_vm.buf : ""; }
static void buf_put(const char *s, size_t n) {
  if (g_vm.blen + n + 1 > g_vm.bcap) {
    while (g_vm.blen + n + 1 > (g_vm.bcap = g_vm.bcap ? 2 * g_vm.bcap : 4096)) {}
    g_vm.buf = realloc(g_vm.buf, g_vm.bcap);
  }
  if (n) memcpy(g_vm.buf + g_vm.blen, s, n);
  g_vm.blen += n;
}
#define PUTS(s) buf_put((s), strlen(s))

static void show_val(V v, int quoted) {
  char tmp[32];
  if (IS_INT(v))         PUTS((snprintf(tmp, sizeof tmp, "%lld", (long long)NUM(v)), tmp));
  else if (v == NIL)     PUTS("nil");
  else if (v == TRUE)    PUTS("true");
  else if (v == FALSE)   PUTS("false");
  else if (v == EMPTY)   PUTS("()");
  else if (IS_VEC(v)) {
    PUTS("[");
    int sub = vec_sub(v);
    for (size_t i = 0, n = VEC_LEN(v); i < n; i++) {
      if (i) PUTS(" ");
      _Alignas(8) V fb[2]; show_val(vec_peek_elem(v, sub, i, fb), 1);
    }
    PUTS("]");
  }
  else if (IS_FILE(v))   PUTS("<file>");
  else if (IS_SLOT(v))   PUTS((snprintf(tmp, sizeof tmp, "s%d", SLOT_ID(v)), tmp));
  else if (KIND(v) == FLT) {
    double d = flt_val(v);
    if (d != d) { PUTS("nan"); return; }
    if (d == 1.0 / 0.0) { PUTS("inf"); return; }
    if (d == -1.0 / 0.0) { PUTS("-inf"); return; }
    char fbuf[64];
    int n = snprintf(fbuf, sizeof fbuf, "%.15g", d);
    if (n > 0 && !strchr(fbuf, '.') && !strchr(fbuf, 'e') && !strchr(fbuf, 'E')) {
      fbuf[n++] = '.'; fbuf[n++] = '0'; fbuf[n] = 0;
    }
    buf_put(fbuf, (size_t)n);
  }
  else if (KIND(v) == PTR) PUTS((snprintf(tmp, sizeof tmp, "<ptr 0x%lx>", (unsigned long)P(v)[1]), tmp));
  else if (KIND(v) == SYM) buf_put(S_SYM(v)->text, LEN(v));
  else if (KIND(v) == FN) {
    Fn *fn = FN_OF(v);
    if (fn->is_ns) {
      PUTS("{");
      for (int i = 0; i < fn->n_fields; i++) {
        if (i) PUTS(" ");
        buf_put(S_SYM(fn->env_names[i])->text, LEN(fn->env_names[i]));
        PUTS(" ");
        show_val(UPVAL(v, i), 1);
      }
      PUTS("}");
    } else {
      PUTS("<fn");
      if (fn->name) { PUTS(" "); PUTS(S_SYM(fn->name)->text); }
      PUTS(">");
    }
  } else if (KIND(v) == STR) {
    if (!quoted) { buf_put(TEXT(v), LEN(v)); return; }
    PUTS("\"");
    for (size_t i = 0; i < LEN(v); i++) {
      char c = TEXT(v)[i];
      if (c == '\n') PUTS("\\n"); else if (c == '\t') PUTS("\\t"); else if (c == '\r') PUTS("\\r");
      else { if (c == '"' || c == '\\') PUTS("\\"); buf_put(&c, 1); }
    }
    PUTS("\"");
  } else {
    PUTS("(");
    for (V l = v; l != EMPTY; l = TAIL(l)) { if (l != v) PUTS(" "); show_val(HEAD(l), 1); }
    PUTS(")");
  }
}

static const char *shown(V v) {
  static CL_TLS char *ring[4];
  static CL_TLS int idx;
  g_vm.blen = 0; show_val(v, 1); buf_put("", 1);
  int k = idx++ & 3;
  free(ring[k]);
  return ring[k] = strdup(buf_text());
}

static int equal_val(V x, V y) {
  for (;;) {
    if (IS(x, FLT)) return IS(y, FLT) && flt_val(x) == flt_val(y);
    if (x == y) return 1;
    if (IS_VEC(x) || IS_VEC(y)) {
      if (!IS_VEC(x) || !IS_VEC(y) || VEC_LEN(x) != VEC_LEN(y)) return 0;
      size_t n = VEC_LEN(x);
      if (n == 0) return 1;
      int sx = vec_sub(x), sy = vec_sub(y);
      if (sx == sy && (sx == VEC_I64 || sx == VEC_I32 || sx == VEC_U8))
        return !memcmp(VEC_PTR(x) + 1, VEC_PTR(y) + 1, n * (size_t)vec_elem_sz(sx));
      for (size_t i = 0; i < n; i++) {
        _Alignas(8) V fx[2], fy[2];
        if (!equal_val(vec_peek_elem(x, sx, i, fx), vec_peek_elem(y, sy, i, fy))) return 0;
      }
      return 1;
    }
    if (!IS_PTR(x) || !IS_PTR(y) || KIND(x) != KIND(y)) return 0;
    int k = KIND(x);
    if (k == STR) return LEN(x) == LEN(y) && !memcmp(TEXT(x), TEXT(y), LEN(x));
    if (k == PTR) return P(x)[1] == P(y)[1];
    if (k == FN) {
      if (FN_OF(x) != FN_OF(y) &&
          (!FN_OF(x)->is_ns || !FN_OF(y)->is_ns || FN_OF(x)->shape_id != FN_OF(y)->shape_id))
        return 0;
      for (size_t i = 0, n = LEN(x); i < n; i++)
        if (!equal_val(UPVAL(x, i), UPVAL(y, i))) return 0;
      return 1;
    }
    if (k != PAIR || !equal_val(HEAD(x), HEAD(y))) return 0;
    x = TAIL(x); y = TAIL(y);
  }
}

/* ------------------------------------------------------------- dual-stack promote & plain tidy */
typedef struct { V *lo, *hi, *to, *log, *to_limit, *vec_base; } MoveCtx;

static inline V make_rel_vec(const MoveCtx *m, V *p, size_t len) {
  return m->vec_base ? ((((V)len) << 34) | (((V)(p - m->vec_base)) << 4) | 14ULL) : MAKE_VEC(p, len);
}

static inline size_t obj_words(V *o) {
  switch ((o[0] >> 1) & 7) {
    case PAIR: return 3;
    case STR:  return STR_WORDS(o[0] >> 8);
    case VEC:  return vec_total_words(VEC_SUB_HDR(o[0]), (size_t)(o[0] >> 8));
    case FLT: case PTR: return 2;
    default:   return 2 + (size_t)(o[0] >> 8);
  }
}

static V move_obj(MoveCtx *m, V v) {
  V *o = heap_ptr(v);
  if (!o || o >= m->hi) return v;
  /* A vec grown in place can start below `lo` and end above it: go by where it ends */
  if (o < m->lo && (!IS_VEC(v) || o + vec_total_words(VEC_SUB_HDR(o[0]), VEC_LEN(v)) <= m->lo)) return v;
  V *n = m->to;
  int own = o >= m->lo; /* we may leave a forwarding pointer */
  if (own && !(o[0] & 1)) return IS_VEC(v) ? make_rel_vec(m, P(o[0]), VEC_LEN(v)) : o[0];
  /* A shorter slice copies only its own items: those after may be long gone */
  int sub = IS_VEC(v) ? VEC_SUB_HDR(o[0]) : 0;
  if (IS_VEC(v) && o[0] != HDR_EX(VEC, sub, VEC_LEN(v))) own = 0;
  size_t w = IS_VEC(v) ? vec_total_words(sub, VEC_LEN(v)) : obj_words(o);
  if (UNLIKELY(m->to_limit && n + w > m->to_limit)) FAIL("arena bank exhausted");
  memcpy(n, o, w * sizeof(V));
  if (IS_VEC(v)) n[0] = HDR_EX(VEC, sub, VEC_LEN(v));
  m->to += w;
  if (own) {
    if (m->log) { *m->log++ = (V)(uintptr_t)o; *m->log++ = o[0]; }
    o[0] = (V)(uintptr_t)n;
  }
  for (V *s = n; s < m->to; s += w) {
    w = obj_words(s);
    int k = (int)((s[0] >> 1) & 7);
    if (k == PAIR) {
      s[1] = move_obj(m, s[1]);
      if (IS_PTR(s[2]) && P(s[2]) >= m->lo && P(s[2]) < m->hi && (P(s[2])[0] & 1) && ((P(s[2])[0] >> 1) & 7) == PAIR) {
        V *t = P(s[2]), *tn = m->to;
        if (UNLIKELY(m->to_limit && tn + 3 > m->to_limit)) FAIL("arena bank exhausted");
        memcpy(tn, t, 3 * sizeof(V)); m->to += 3;
        if (m->log) { *m->log++ = (V)(uintptr_t)t; *m->log++ = t[0]; }
        s[2] = t[0] = (V)(uintptr_t)tn;
      } else s[2] = move_obj(m, s[2]);
    } else if (k == FN) {
      for (size_t i = 0, c = s[0] >> 8; i < c; i++) s[2 + i] = move_obj(m, s[2 + i]);
    } else if (k == VEC && VEC_SUB_HDR(s[0]) == VEC_ANY) {
      for (size_t i = 0, c = s[0] >> 8; i < c; i++) s[1 + i] = move_obj(m, s[1 + i]);
    }
  }
  return IS_VEC(v) ? make_rel_vec(m, n, VEC_LEN(v)) : (V)(uintptr_t)n;
}

static SLOW V promote_ab(V v, V *base, V *a, V *b, V *log_buf) {
  if (!in_scratch(v, g_vm.arena, base, a)) { g_vm.out_b = b; return v; }
  MoveCtx m = { base, a, b, log_buf, 0, 0 };
  v = move_obj(&m, v);
  while (m.log > log_buf) { V h = *--m.log; *P(*--m.log) = h; }
  g_ts.moved_words += (uint64_t)(m.to - b);
  g_vm.out_b = m.to;
  return v;
}

/* Plain `tidy`: slides live objects in `[fp[MARK], a)` reachable from `fp[SELF]` + live args */
static SLOW void tidy(Vm *S, int n_keep) {
  V *fp = S->fp, *mark = P(fp[MARK]), *a = S->a, *b = S->b;
  MoveCtx m = { mark, a, b, 0, 0, 0 };
  fp[SELF] = move_obj(&m, fp[SELF]);
  int nregs = S->nregs;
  int nr = n_keep < nregs ? n_keep : nregs;
  for (int i = 0; i < nr; i++) S->r[i] = move_obj(&m, S->r[i]);
  for (int i = nregs; i < n_keep; i++) fp[i - nregs] = move_obj(&m, fp[i - nregs]);
  size_t len = (size_t)(m.to - b);
  intptr_t wshift = mark - b;
  #define RELOC(u) do { \
    if (IS_PTR(u) && P(u) >= b && P(u) < m.to) (u) = (V)(uintptr_t)(P(u) + wshift); \
    else if (IS_VEC(u) && VEC_LEN(u) > 0 && VEC_PTR(u) >= b && VEC_PTR(u) < m.to) \
      (u) = MAKE_VEC(VEC_PTR(u) + wshift, VEC_LEN(u)); \
  } while (0)
  for (V *s = b; s < m.to;) {
    size_t w = obj_words(s);
    int k = (int)((s[0] >> 1) & 7);
    if (k == PAIR)            { RELOC(s[1]); RELOC(s[2]); }
    else if (k == FN)         { for (size_t i = 0; i < (s[0] >> 8); i++) RELOC(s[2 + i]); }
    else if (k == VEC && VEC_SUB_HDR(s[0]) == VEC_ANY) { for (size_t i = 0; i < (s[0] >> 8); i++) RELOC(s[1 + i]); }
    s += w;
  }
  RELOC(fp[SELF]);
  for (int i = 0; i < nr; i++) RELOC(S->r[i]);
  for (int i = nregs; i < n_keep; i++) RELOC(fp[i - nregs]);
  #undef RELOC
  memcpy(mark, b, len * sizeof(V));
  poison_mem(b, m.to);
  poison_mem(mark + len, a);
  g_ts.moved_words += 2 * len;
  g_ts.tidies++;
  S->a = mark + len;
  fp[LIMIT] = (V)(uintptr_t)(mark + (3 * len > CHUNK ? 3 * len : CHUNK));
}

/* ------------------------------------------------------------- reader */
static V s_do, s_if, s_let, s_dot, s_quote;
static V s_and, s_or, s_amp, s_defer, s_import, s_cons, s_vec, s_grow, s_promote;
static V s_green, s_guard, s_scope_o, s_scope_c, s_jump, s_jver, s_if_cut;
static V s_let_call, s_call, s_tail, s_again, s_ret, s_exit;
static V s_p_ab, s_upval, s_global, s_cons_b, s_vec_b, s_grow_b, s_grow_f64, s_grow_f64_b, s_clos, s_clos_b;
static V s_iadd, s_isub, s_imul, s_idiv, s_imod, s_ilt, s_ile, s_igt, s_ige, s_ieq, s_ine;
static V s_fadd, s_fsub, s_fmul, s_fdiv, s_idiv_f, s_fsqrt, s_itof, s_ftoi;
static V s_flt, s_fle, s_fgt, s_fge, s_feq, s_fne, s_box_flt, s_box_flt_b, s_unbox_flt, s_ffi;
static V s_uhead, s_utail, s_uempty, s_ufalse, s_ustrlen, s_uveclen, s_uvecnth, s_uvecnth_f64, s_utype, s_ustrnth;
static V s_do_raw, s_cons_chk, s_cons_chk_b, s_neg, s_apply_many, s_defer_push, s_defer_pop;
static V s_g_int, s_g_flt, s_g_cstr, s_g_ptr, s_g_list, s_g_vec;
static V s_sugar_vec, s_sugar_nth, s_sugar_get;  /* what [..], v[i], o.x read as: never shadowed (lower_anf) */
static V s_nth, s_get, s_the, s_fail, s_type, s_not, s_p_grow, s_p_sub, s_actor_send, s_c_fn, s_host_call, s_cat;

enum { P_LIST = 0, P_VEC, P_CONS, P_GROW, P_FOLD, P_PLAIN, P_MANY, P_PROMOTE };
enum { PF_ALLOC = 1, PF_MAY_A = 2, PF_OPAQUE = 4, PF_EFFECT = 8 };
enum {
  PR_LIST = 0, PR_VEC, PR_CONS, PR_GROW, PR_VEC_OF, PR_VEC_ZEROS, PR_APPEND,
  PR_ADD, PR_SUB, PR_MUL, PR_DIV_F, PR_MOD, PR_DIV, PR_FLOAT, PR_INT, PR_SQRT,
  PR_LT, PR_GT, PR_LE, PR_GE, PR_EQ, PR_NE, PR_NOT,
  PR_HEAD, PR_TAIL, PR_EMPTY_P, PR_LEN, PR_NTH, PR_GET, PR_KEYS,
  PR_TYPE, PR_PROMOTE, PR_SYMBOL, PR_LIKE,
  PR_WRITE, PR_STR, PR_FAIL,
  PR_OPEN, PR_CLOSE, PR_READ, PR_READ_ALL, PR_READ_LINE, PR_SEEK, PR_STAT, PR_READ_DIR, PR_ERR,
  PR_C_OPEN, PR_C_FN,
  PR_ACTOR, PR_BECOME, PR_JOIN, PR_AWAIT, PR_SPAWN, PR_SELF, PR_CHAN, PR_RECV, PR_SELECT, PR_SLEEP, PR_PIPE, PR_ACTOR_SEND, PR_ACTOR_SEND_LIST,
  PR_LOAD_STRING, PR_LOAD_STRINGS, PR_SHOW, PR_ANALYZE, PR_STR_FROM_BYTES, PR_FIND,
  PR_SLICE,
  PR_CAT
};
static const struct { const char *name; int8_t args, kind; uint8_t flags, ret_fact; } g_prims[] = {
  [PR_LIST] = { "list", 0, P_LIST, PF_ALLOC|PF_MAY_A, F_LIST },   [PR_VEC]       = { "vector",       0, P_VEC,   PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_CONS] = { "cons", 2, P_CONS, PF_ALLOC|PF_MAY_A, F_FULL },   [PR_GROW]      = { "grow",      2, P_GROW,  PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_VEC_OF] = { "vector_of", 0, P_MANY, PF_ALLOC|PF_MAY_A, F_VEC },[PR_VEC_ZEROS] = { "vector_zeros", 2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_APPEND] = { "%append", 2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY  },
  [PR_ADD]  = { "+",    2, P_FOLD,  0, F_ANY  }, [PR_SUB]   = { "-",     2, P_FOLD,  0, F_ANY  },
  [PR_MUL]  = { "*",    2, P_FOLD,  0, F_ANY  }, [PR_DIV_F] = { "/",     2, P_FOLD,  0, F_FLT  },
  [PR_MOD]  = { "%",    2, P_FOLD,  0, F_INT  }, [PR_DIV]   = { "floor_divide",   2, P_PLAIN, 0, F_INT  },
  [PR_FLOAT]= { "float",1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FLT }, [PR_INT] = { "integer", 1, P_PLAIN, 0, F_INT },
  [PR_SQRT] = { "square_root", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FLT },
  [PR_LT]   = { "<",    2, P_PLAIN, 0, F_BOOL }, [PR_GT]    = { ">",     2, P_PLAIN, 0, F_BOOL },
  [PR_LE]   = { "<=",   2, P_PLAIN, 0, F_BOOL }, [PR_GE]    = { ">=",    2, P_PLAIN, 0, F_BOOL },
  [PR_EQ]   = { "==",   2, P_PLAIN, 0, F_BOOL }, [PR_NE]    = { "!=",    2, P_PLAIN, 0, F_BOOL },
  [PR_NOT]  = { "not",  1, P_PLAIN, 0, F_BOOL }, [PR_EMPTY_P]={ "empty?",1, P_PLAIN, 0, F_BOOL },
  [PR_HEAD] = { "head", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY }, [PR_TAIL] = { "tail", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_LEN]  = { "length",  1, P_PLAIN, 0,                 F_INT }, [PR_NTH]  = { "at",  2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_GET]  = { "%get", 2, P_PLAIN, PF_MAY_A, F_ANY  }, [PR_KEYS] = { "keys", 1, P_PLAIN, 0,        F_LIST },
  [PR_TYPE] = { "type", 1, P_PLAIN, 0,        F_STR  }, [PR_PROMOTE]={ "promote", 1, P_PROMOTE, 0, F_ANY },
  [PR_SYMBOL]  = { "symbol",  1, P_PLAIN, 0,                 F_ANY },
  [PR_LIKE]    = { "%like",   2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_WRITE]   = { "write",   2, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_STR]     = { "string",     0, P_MANY,  PF_ALLOC|PF_MAY_A, F_STR },
  [PR_FAIL]    = { "fail",    0, P_MANY,  PF_EFFECT,         F_ANY },
  [PR_OPEN]    = { "open",    2, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_CLOSE]   = { "close",   1, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_READ]    = { "read",    2, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_READ_ALL]= { "read_all",1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_READ_LINE]={ "%read_line_raw", 1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_SEEK]    = { "seek",    3, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_STAT]    = { "file_info",    1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_READ_DIR]= { "read_directory",1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_ERR]     = { "last_error",     0, P_PLAIN, PF_ALLOC|PF_MAY_A, F_STR  },
  [PR_C_OPEN]  = { "%c_open",  1, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY }, [PR_C_FN] = { "%c_function", 4, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_FN },
  [PR_ACTOR]   = { "actor",   1, P_PLAIN, PF_EFFECT,           F_FN  }, [PR_BECOME]={ "become",1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FN },
  [PR_JOIN]    = { "join",    1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY }, [PR_SELF] = { "self", 0, P_PLAIN, 0, F_ANY },
  [PR_AWAIT]   = { "await",    1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_SPAWN]   = { "spawn",    1, P_PLAIN, PF_EFFECT, F_FN },
  [PR_CHAN]    = { "channel",     0, P_PLAIN, PF_EFFECT, F_FN },
  [PR_RECV]    = { "receive",     1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_SELECT]  = { "select",   0, P_MANY,  PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_SLEEP]   = { "sleep",    1, P_PLAIN, PF_EFFECT, F_NIL },
  [PR_PIPE]    = { "pipe",     0, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_ACTOR_SEND] = { "%actor-send", 0, P_MANY, PF_EFFECT, F_FN }, [PR_ACTOR_SEND_LIST] = { "%actor-send-list", 2, P_PLAIN, PF_EFFECT, F_FN },
  [PR_LOAD_STRING]  = { "load_string",  1, P_PLAIN, PF_ALLOC,          F_ANY  },
  [PR_LOAD_STRINGS] = { "load_strings", 1, P_PLAIN, PF_ALLOC,          F_LIST },
  [PR_SHOW]     = { "show",     0, P_MANY,  PF_ALLOC|PF_MAY_A, F_STR  },
  [PR_ANALYZE]  = { "analyze",  4, P_PLAIN, PF_ALLOC,          F_LIST },
  [PR_STR_FROM_BYTES] = { "string_from_bytes", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_STR },
  [PR_FIND]     = { "find",     0, P_MANY,  0,                 F_ANY  },
  [PR_SLICE]    = { "slice",    3, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY  },
  [PR_CAT]      = { "..",       2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY  },
};
#define NPRIMS ((int)(sizeof g_prims / sizeof *g_prims))

static V with_line(V p, int ln) { if (g_vm.number_lines && IS(p, PAIR)) P(p)[0] = HDR(PAIR, ln); return p; }
static int list_len(V l) { int n = 0; for (; l != EMPTY; l = TAIL(l)) n++; return n; }
/* `.x`: a symbol written with a leading `.` before a name (not `..t`, the splice). */
static inline int is_dot_name(V v) {
  if (!IS(v, SYM) || LEN(v) < 2) return 0;
  const char *t = S_SYM(v)->text;
  return t[0] == '.' && (isalpha((unsigned char)t[1]) || t[1] == '_');
}

/* ---- Source spans: recorded only while g_spans is on (`--check` and the language server) ----
 * Atoms have no identity (symbols are interned, ints are immediates), so a span is kept on the
 * cons cell that *holds* an element: span(cell) = byte range of HEAD(cell) in the source text. */
typedef struct { V cell; uint32_t start, end; } Span;
static Span *g_span_tab;
static size_t g_span_cap, g_span_n;
static int g_spans;
static inline size_t span_slot(V cell, size_t cap) { return (size_t)((cell >> 3) * 0x9E3779B97F4A7C15ULL >> 20) & (cap - 1); }
static void span_put(V cell, uint32_t start, uint32_t end) {
  if (!g_spans || !IS(cell, PAIR)) return;
  if (2 * (g_span_n + 1) > g_span_cap) {
    Span *old = g_span_tab; size_t oc = g_span_cap;
    g_span_cap = oc ? 2 * oc : 4096; g_span_tab = calloc(g_span_cap, sizeof *g_span_tab); g_span_n = 0;
    for (size_t k = 0; k < oc; k++) if (old[k].cell) span_put(old[k].cell, old[k].start, old[k].end);
    free(old);
  }
  size_t i = span_slot(cell, g_span_cap);
  while (g_span_tab[i].cell && g_span_tab[i].cell != cell) i = (i + 1) & (g_span_cap - 1);
  if (!g_span_tab[i].cell) g_span_n++;
  g_span_tab[i] = (Span){ cell, start, end };
}
static int span_get(V cell, uint32_t *start, uint32_t *end) {
  if (!g_span_cap || !IS(cell, PAIR)) return 0;
  for (size_t i = span_slot(cell, g_span_cap); g_span_tab[i].cell; i = (i + 1) & (g_span_cap - 1))
    if (g_span_tab[i].cell == cell) { *start = g_span_tab[i].start; *end = g_span_tab[i].end; return 1; }
  return 0;
}
/* --check: every global the lowerer binds late, so the ones nothing defines can be reported. */
typedef struct { Cell *cell; V name; const char *file; int line; } GlobalRef;
static GlobalRef *g_refs;
static size_t g_nrefs, g_cap_refs;
static int g_checking;
/* What reading a global without a value says. */
static const char *undefined_message(Cell *c) {
  static char msg[300];
  if (c->lazy) snprintf(msg, sizeof msg, "'%s' is computed only when the program runs (computing it needs an effect, or fails)", S_SYM(c->sym)->text);
  else snprintf(msg, sizeof msg, "undefined name '%s'", S_SYM(c->sym)->text);
  return msg;
}
static void fn_note_read(Fn *fn, Cell *cell) {
  for (int i = 0; i < fn->nreads; i++) if (fn->reads[i] == cell) return;
  fn->reads = realloc(fn->reads, (size_t)(fn->nreads + 1) * sizeof *fn->reads);
  fn->reads[fn->nreads++] = cell;
}
static void note_global_ref(Cell *cell, V name) {
  if (g_nrefs == g_cap_refs) { g_cap_refs = g_cap_refs ? 2 * g_cap_refs : 256; g_refs = realloc(g_refs, g_cap_refs * sizeof *g_refs); }
  g_refs[g_nrefs++] = (GlobalRef){ cell, name, g_vm.file, g_vm.line };
}
/* Spans for the 2 or 3 cells of a freshly built (head a) / (head a b) sugar form. */
static void span_cells(V l, int n, const uint32_t *r) { for (int i = 0; i < n && l != EMPTY; i++, l = TAIL(l)) span_put(l, r[2 * i], r[2 * i + 1]); }
static V list_at(V l, int i) { while (i--) l = TAIL(l); return HEAD(l); }
static inline int in_set(char c, const char *set) { return c != 0 && strchr(set, c) != 0; }

/* Rules:
 *   1. Spaced = Lisp: a line is (...), { ... } is (do ...), else / also separate adjacent blocks, [...] is (%vector ...).
 *      An else / also that starts a line continues the previous line when that line ends in `}`,
 *      so `}` + newline + `else {` still reads as one `if`. A bare `{` on a new line stays its own line.
 *      Likewise a line starting with `:f(..)` continues the previous one: a pipeline can go one step a line.
 *   The output has the input's length, byte for byte, so reader offsets are source offsets (spans).
 *   A folded line break becomes SOFT_NL: skip_ws counts it as a line but it does not end a line.
 *   2. Glued (no space) = Infix/Postfix: o.x is (. o x), f(a b) is (f a b), v[i] is (%at v i), a+b is (+ a b),
 *      and parenthesized glued infix (a+b)*c groups (+ a b) as a value rather than a 0-arg call.              */
#define SOFT_NL '\v'  /* literal \v in source is read as a plain space */
static inline int is_dot_field_char(char c);
static char *alias_blocks(const char *in, size_t n, size_t *out_n) {
  char *out = malloc(n + 1);
  size_t o = 0, i = 0;
  size_t code_end = 0;                /* end of the last real token (not whitespace or comment) in `out` */
  int prev = 0, qwait = 0, qdep = 0;
  if (n > 1 && in[0] == '#' && in[1] == '!') {
    while (i < n && in[i] != '\n') out[o++] = in[i++];
  }
  while (i < n) {
    char c = in[i];
    int code = 1;
    if (c == ';') {
      while (i < n && in[i] != '\n') out[o++] = in[i++];
      code = 0;
    } else if (c == '"') {
      out[o++] = in[i++];
      while (i < n) {
        char sc = in[i++];
        out[o++] = sc;
        if (sc == '\\' && i < n) out[o++] = in[i++];
        else if (sc == '"') break;
      }
      prev = 0; qwait = 0;
    } else if (in_set(c, " \t\r\f\v\n")) {
      out[o++] = c == SOFT_NL ? ' ' : c; i++;
      code = 0;
    } else if (in_set(c, "()[]{}.:")) {
      if (c == ':' && i + 1 < n && is_dot_field_char(in[i + 1]) &&
          code_end && memchr(out + code_end, '\n', o - code_end))  /* `:f(..)` starting a line continues the one before */
        for (size_t t = code_end; t < o; t++) out[t] = out[t] == '\n' ? SOFT_NL : ' ';
      out[o++] = in[i++];
      if (qdep > 0) {
        if (c == '(' || c == '[' || c == '{') qdep++;
        else if (c == ')' || c == ']' || c == '}') qdep--;
        prev = 0;
      } else if (qwait && (c == '(' || c == '[' || c == '{')) {
        qwait = 0; qdep = 1; prev = 0;
      } else {
        qwait = 0;
        prev = (c == '(') ? '(' : (c == '.' || c == ':') ? '.' : 0;
      }
    } else if ((c == '=' || c == '!' || c == '<' || c == '>') && i + 1 < n && in[i + 1] == '=') {
      out[o++] = in[i++]; out[o++] = in[i++];
      prev = 0; qwait = 0;
    } else if (c == '=') {
      out[o++] = '=';
      i++; prev = 0; qwait = 0;
    } else {
      size_t j = i;
      while (j < n && in[j] && !in_set(in[j], " \t\r\f\v\n(){}[];\".=:") &&
             !((in[j] == '!' || in[j] == '<' || in[j] == '>') && j + 1 < n && in[j + 1] == '=')) j++;
      size_t wl = j - i;
      if (qdep == 0 && !qwait && prev != '.') {
        if (wl == 4 && (!memcmp(in + i, "else", 4) || !memcmp(in + i, "also", 4))) {
          /* Starting a line after a `}`: soften the line break(s), blank any comments in between. */
          if (code_end && out[code_end - 1] == '}' && memchr(out + code_end, '\n', o - code_end))
            for (size_t t = code_end; t < o; t++) out[t] = out[t] == '\n' ? SOFT_NL : ' ';
          memset(out + o, ' ', wl); o += wl; i = j; prev = 0; continue;
        }
        if (wl == 5 && !memcmp(in + i, "quote", 5)) {
          memcpy(out + o, in + i, wl); o += wl;
          if (prev == '(' && (j >= n || in[j] != '(')) qdep = 1;
          else qwait = 1;
          prev = 0; i = j; code_end = o; continue;
        }
        if (in[i] == '\'' && wl == 1) {  /* '(...) quotes like quote(...): the bracket that follows */
          out[o++] = in[i++]; qwait = 1; prev = 0; code_end = o; continue;
        }
      }
      memcpy(out + o, in + i, wl); o += wl;
      prev = 0; qwait = 0; i = j;
    }
    if (code) code_end = o;
  }
  out[o] = 0;
  *out_n = o;
  return out;
}

static void skip_ws(int nl) {
  for (; g_src < g_end; g_src++) {
    if (*g_src == ';') { while (g_src < g_end && *g_src != '\n') g_src++; if (g_src == g_end) return; }
    if (*g_src == '\n') { if (!nl) return; g_vm.line++; }
    else if (*g_src == SOFT_NL) g_vm.line++;
    else if (!in_set(*g_src, " \t\r\f")) return;
  }
}

static int infix_prec_str(const char *s, size_t n) {
  if (n == 3) return !memcmp(s, "and", 3) ? 2 : 0;
  if (n == 2) {
    if (!memcmp(s, "or", 2)) return 1;
    if (s[0] == '.' && s[1] == '.') return 5;
    if ((s[0] == '=' || s[0] == '!') && s[1] == '=') return 3;
    if ((s[0] == '<' || s[0] == '>') && s[1] == '=') return 4;
    return 0;
  }
  if (n == 1) {
    if (s[0] == '<' || s[0] == '>') return 4;
    if (s[0] == '+' || s[0] == '-') return 5;
    if (s[0] == '*' || s[0] == '/' || s[0] == '%') return 6;
  }
  return 0;
}

static inline int is_infix_sym(V v) {
  return IS(v, SYM) && infix_prec_str(S_SYM(v)->text, LEN(v)) > 0;
}

static inline int is_dot_field_char(char c) {
  return c != 0 && c != '.' && c != ':' && !in_set(c, " \t\r\f\v\n(){}[];\"");
}

static inline int is_unary_minus_rhs(char c) {
  return c != 0 && !isdigit((unsigned char)c) && !in_set(c, " \t\r\f\v\n)}];:\"=><!+*/%");
}

static inline int is_infix_rhs_start(const char *p, const char *end) {
  if (p >= end || !*p) return 0;
  if (*p == '(' || *p == '[' || *p == '"') return 1;
  if (*p == '-') return p + 1 < end && (isdigit((unsigned char)p[1]) || is_unary_minus_rhs(p[1]));
  return !in_set(*p, " \t\r\f\v\n(){}[];\":+-*/%<>=!");
}

static size_t infix_op_at(const char *p, const char *end) {
  if (p >= end || !*p) return 0;
  if ((p[0] == '<' || p[0] == '>' || p[0] == '!' || p[0] == '=') && p + 2 < end && p[1] == '=')
    return is_infix_rhs_start(p + 2, end) ? 2 : 0;
  if (p[0] == '.' && p + 1 < end && p[1] == '.')
    return is_infix_rhs_start(p + 2, end) ? 2 : 0;
  if (in_set(p[0], "+-*/%<>") && p + 1 < end)
    return is_infix_rhs_start(p + 1, end) ? 1 : 0;
  return 0;
}

static size_t peek_infix_op(const char *p, const char *end, size_t *out_oplen, int *out_prec) {
  const char *q = p;
  while (q < end && in_set(*q, " \t\r\f\v")) q++;
  int had_ws = (q > p);
  if (q >= end || !*q) return 0;
  size_t oplen = 0;
  if (had_ws && q + 4 <= end && !memcmp(q, "and", 3) && in_set(q[3], " \t\r\f\v")) oplen = 3;
  else if (had_ws && q + 3 <= end && !memcmp(q, "or", 2) && in_set(q[2], " \t\r\f\v")) oplen = 2;
  else if ((q[0] == '<' || q[0] == '>' || q[0] == '!' || q[0] == '=') && q + 2 <= end && q[1] == '=') oplen = 2;
  else if (q[0] == '.' && q + 1 < end && q[1] == '.') oplen = 2;
  else if (in_set(q[0], "+-*/%<>")) oplen = 1;
  if (!oplen) return 0;
  const char *r = q + oplen;
  if (had_ws) {
    if (r >= end || !in_set(*r, " \t\r\f\v")) return 0;
    while (r < end && in_set(*r, " \t\r\f\v")) r++;
  }
  if (!is_infix_rhs_start(r, end)) return 0;
  *out_oplen = oplen;
  *out_prec = infix_prec_str(q, oplen);
  return (size_t)((q - p) + oplen);
}

static V read_block(char stop);
static V read_expr(void);
static V read_argument(uint32_t es);
static V read_expr_ex(int *was_infix);

static V read_base_expr(int *out_kind) { /* *out_kind: 0 = expr/num/str, 1 = sym, 2 = block */
  skip_ws(1);
  if (g_src == g_end) FAIL("unexpected end of file");
  char c = *g_src;
  int start = g_vm.line;
  uint32_t s0 = src_off();
  if (c == ')' || c == '}' || c == ']') FAIL("unexpected '%c'", c);
  if (c == ':') FAIL("unexpected ':' (remove space before ':' to chain obj:fn(...))");
  if (c == '{') {
    g_src++; *out_kind = 2;
    V b = with_line(plist2(s_let, read_block('}')), start);
    span_cells(b, 2, (uint32_t[]){ s0, s0 + 1, s0, src_off() });
    return b;
  }
  if (c == '(' || c == '[') {
    char cl = (c == '(') ? ')' : ']';
    List l = { EMPTY, EMPTY };
    if (c == '[') { plist_add(&l, s_sugar_vec); span_put(l.last, s0, s0 + 1); }
    int count = 0, first_inf = 0;
    for (g_src++;;) {
      skip_ws(1);
      if (g_src == g_end) { g_vm.line = start; g_src = g_src_base + s0; FAIL("unclosed '%c'", c); }
      if (*g_src == cl) {
        g_src++;
        *out_kind = 0;
        if (c == '(' && count == 1 && first_inf) return HEAD(l.first);
        return with_line(l.first, start);
      }
      int wi = 0;
      uint32_t es = src_off();
      plist_add(&l, read_expr_ex(&wi));
      span_put(l.last, es, src_off());
      if (++count == 1) first_inf = wi;
    }
  }
  if (c == '"') {
    g_vm.blen = 0;
    for (g_src++;; g_src++) {
      if (g_src >= g_end) { g_vm.line = start; g_src = g_src_base + s0; FAIL("unclosed string"); }
      char ch = *g_src;
      if (ch == '"') break;
      if (ch == '\n') g_vm.line++;
      if (ch == '\\' && g_src + 1 < g_end) {
        const char *from = "ntr\"\\", *k = strchr(from, *++g_src);
        if (!k || !*k) FAIL("unknown escape '\\%c'", *g_src);
        ch = "\n\t\r\"\\"[k - from];
      }
      buf_put(&ch, 1);
    }
    g_src++;
    *out_kind = 0;
    return perm_str(buf_text(), g_vm.blen);
  }
  const char *s = g_src;
  int neg_num = (s[0] == '-' && g_src + 1 < g_end && isdigit((unsigned char)s[1]));
  int num_or_dot = isdigit((unsigned char)s[0]) || s[0] == '.' || neg_num;
  int lhs_ok = !in_set(s[0], "+*/%<>=!") && (s[0] != '-' || neg_num);
  while (g_src < g_end && *g_src && !in_set(*g_src, " \t\r\f\v\n(){}[];\":")) {
    if (!num_or_dot && *g_src == '.' && g_src + 1 < g_end && is_dot_field_char(g_src[1])) break;
    if (num_or_dot && g_src > s && (g_src[-1] == 'e' || g_src[-1] == 'E') && (*g_src == '+' || *g_src == '-')) { g_src++; continue; }
    if (lhs_ok && g_src > s + neg_num && infix_op_at(g_src, g_end)) break;
    g_src++;
  }
  size_t n = (size_t)(g_src - s);
  if (!n) FAIL("unexpected character");
  size_t i = (s[0] == '-' && n > 1), digits = 0;
  while (i + digits < n && s[i + digits] >= '0' && s[i + digits] <= '9') digits++;
  if (digits && i + digits == n) {
    int64_t x = 0;
    for (; i < n; i++)
      if (__builtin_mul_overflow(x, 10, &x) || __builtin_add_overflow(x, s[i] - '0', &x) || (x >> 62))
        FAIL("number too big");
    *out_kind = 0;
    return INT(s[0] == '-' ? -x : x);
  }
  if (digits && i + digits < n && (s[i + digits] == '.' || s[i + digits] == 'e' || s[i + digits] == 'E')) {
    size_t j = i + digits;
    int ok = 1;
    if (s[j] == '.') {
      j++;
      size_t fd = 0;
      while (j + fd < n && s[j + fd] >= '0' && s[j + fd] <= '9') fd++;
      if (!fd) ok = 0;
      j += fd;
    }
    if (ok && j < n && (s[j] == 'e' || s[j] == 'E')) {
      j++;
      if (j < n && (s[j] == '+' || s[j] == '-')) j++;
      size_t ed = 0;
      while (j + ed < n && s[j + ed] >= '0' && s[j + ed] <= '9') ed++;
      if (!ed) ok = 0;
      j += ed;
    }
    if (ok && j == n && n < 120) {
      char fbuf[128], *ep = 0;
      memcpy(fbuf, s, n); fbuf[n] = 0;
      double d = strtod(fbuf, &ep);
      if (ep == fbuf + n) { *out_kind = 0; return perm_flt(d); }
    }
  }
  *out_kind = 1;
  if (n == 3 && !memcmp(s, "nil", 3))   return NIL;
  if (n == 4 && !memcmp(s, "true", 4))  return TRUE;
  if (n == 5 && !memcmp(s, "false", 5)) return FALSE;
  return intern(s, n);
}

/* A glued name after `.` or `:`. */
static V read_field_name(void) {
  const char *fs = g_src;
  while (g_src < g_end && is_dot_field_char(*g_src)) {
    if (g_src > fs && infix_op_at(g_src, g_end)) break;
    g_src++;
  }
  return intern(fs, (size_t)(g_src - fs));
}
/* A call's arguments, from the `(` at offset `open` to its `)`, added to `cl`. */
static void read_arguments(List *cl, uint32_t open) {
  int pstart = g_vm.line;
  for (g_src++;;) {
    skip_ws(1);
    if (g_src == g_end) { g_vm.line = pstart; g_src = g_src_base + open; FAIL("unclosed '('"); }
    if (*g_src == ')') { g_src++; return; }
    uint32_t es = src_off();
    plist_add(cl, read_argument(es)); span_put(cl->last, es, src_off());
  }
}
static V read_postfix_expr(int *out_kind, int *was_unary, int start) {
  skip_ws(1);
  uint32_t s0 = src_off();
  if (g_src + 1 < g_end && g_src[0] == '-' && is_unary_minus_rhs(g_src[1])) {
    g_src++;
    int sk = 0, su = 0;
    V sub = read_postfix_expr(&sk, &su, start);
    *out_kind = 0;
    *was_unary = 1;
    V r = with_line(plist2(s_p_sub, sub), start);
    span_cells(r, 2, (uint32_t[]){ s0, s0 + 1, s0 + 1, src_off() });
    return r;
  }
  if (g_src + 1 < g_end && g_src[0] == '\'' && !in_set(g_src[1], " \t\r\f\v\n)]}")) {  /* 'E is quote(E) */
    g_src++;
    int sk = 0, su = 0;
    V quoted = read_postfix_expr(&sk, &su, start);
    *out_kind = 0;
    *was_unary = 1;  /* a value, even '+ */
    V r = with_line(plist2(s_quote, quoted), start);
    span_cells(r, 2, (uint32_t[]){ s0, s0 + 1, s0 + 1, src_off() });
    return r;
  }
  V e = read_base_expr(out_kind);  /* a block too: { .a .b }.a, { ... }:f() */
  for (;;) {
    uint32_t at = src_off();  /* `e` spans [s0, at) */
    const char *p = g_src; int folded = 0;  /* a pipeline step on the next line (see alias_blocks) */
    while (p < g_end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == SOFT_NL)) folded += *p++ == SOFT_NL;
    if (folded && p + 1 < g_end && p[0] == ':' && is_dot_field_char(p[1])) { g_vm.line += folded; g_src = p; }
    if (g_src + 1 < g_end && g_src[0] == '.' && is_dot_field_char(g_src[1])) {
      g_src++;
      const char *fs = g_src;
      while (g_src < g_end && is_dot_field_char(*g_src)) {
        if (g_src > fs && infix_op_at(g_src, g_end)) break;
        g_src++;
      }
      e = with_line(plist3(s_dot, e, intern(fs, (size_t)(g_src - fs))), start);
      span_cells(e, 3, (uint32_t[]){ at, at + 1, s0, at, at + 1, src_off() });
      *out_kind = 1;
    } else if (g_src + 1 < g_end && g_src[0] == ':' && is_dot_field_char(g_src[1])) {
      /* x:E(args) is E(x args) for any callee E: a name, then any fields and calls; only the
       * last (args) are the pipe's, so x:Maybe(String)() is Maybe(String)(x). Fields after them
       * apply to the result (x:f().y), so they are read again by this loop. */
      int pstart = g_vm.line;
      g_src++;
      uint32_t cs = src_off();
      V callee = read_field_name(), call = 0;
      const char *after = 0; int after_line = 0;
      for (;;) {
        uint32_t d = src_off();
        if (g_src + 1 < g_end && g_src[0] == '.' && is_dot_field_char(g_src[1])) {
          g_src++;
          callee = with_line(plist3(s_dot, callee, read_field_name()), pstart);
          span_cells(callee, 3, (uint32_t[]){ d, d + 1, cs, d, d + 1, src_off() });
        } else if (g_src < g_end && *g_src == '(') {
          List cl = { EMPTY, EMPTY };
          plist_add(&cl, callee); span_put(cl.last, cs, d);
          read_arguments(&cl, d);
          call = callee = with_line(cl.first, pstart);
          after = g_src; after_line = g_vm.line;
        } else break;
      }
      if (!call) FAIL("expected '(' after ':' and the function (write x:f(...))");
      g_src = after; g_vm.line = after_line;
      List pl = { EMPTY, EMPTY };  /* the last call, with x as its first argument */
      uint32_t s, se;
      for (V l = call; l != EMPTY; l = TAIL(l)) {
        plist_add(&pl, HEAD(l)); if (span_get(l, &s, &se)) span_put(pl.last, s, se);
        if (l == call) { plist_add(&pl, e); span_put(pl.last, s0, at); }
      }
      e = with_line(pl.first, pstart);  /* a pipeline step is on its own line */
      *out_kind = 0;
    } else if (g_src < g_end && *g_src == '(') {
      List cl = { EMPTY, EMPTY };
      plist_add(&cl, e); span_put(cl.last, s0, at);
      read_arguments(&cl, at);
      e = with_line(cl.first, start);
      *out_kind = 0;
    } else if (g_src < g_end && *g_src == '[') {
      int bstart = g_vm.line;
      g_src++;
      skip_ws(1);
      if (g_src == g_end) { g_vm.line = bstart; g_src = g_src_base + at; FAIL("unclosed '['"); }
      if (*g_src == ']') FAIL("empty index []");
      uint32_t is = src_off();
      V idx = read_expr();
      uint32_t ie = src_off();
      skip_ws(1);
      if (g_src == g_end || *g_src != ']') { g_vm.line = bstart; g_src = g_src_base + at; FAIL("unclosed '['"); }
      g_src++;
      e = with_line(plist3(s_sugar_nth, e, idx), start);
      span_cells(e, 3, (uint32_t[]){ at, at + 1, s0, at, is, ie });
      *out_kind = 0;
    } else break;
  }
  return e;
}

static V read_infix_rhs(V lhs, uint32_t ls, int min_prec, int *was_infix, int start) {
  for (;;) {
    size_t oplen = 0; int prec = 0;
    uint32_t le = src_off();  /* `lhs` spans [ls, le) */
    size_t adv = peek_infix_op(g_src, g_end, &oplen, &prec);
    if (!adv || prec < min_prec) break;
    V op = intern(g_src + adv - oplen, oplen);
    uint32_t os = le + (uint32_t)(adv - oplen);
    g_src += adv;
    skip_ws(1);
    uint32_t rs = src_off();
    int k2 = 0, u2 = 0;
    V rhs = read_postfix_expr(&k2, &u2, start);
    if (k2 != 2 && (u2 || !is_infix_sym(rhs))) {
      int dummy = 0;
      rhs = read_infix_rhs(rhs, rs, prec + 1, &dummy, start);
    }
    lhs = with_line(plist3(op, lhs, rhs), start);
    span_cells(lhs, 3, (uint32_t[]){ os, os + (uint32_t)oplen, ls, le, rs, src_off() });
    *was_infix = 1;
  }
  return lhs;
}

static V read_expr_ex(int *was_infix) {
  skip_ws(1);
  int start = g_vm.line, k1 = 0, u1 = 0;
  uint32_t ls = src_off();
  V lhs = read_postfix_expr(&k1, &u1, start);
  *was_infix = u1;
  if (k1 == 2 || (!u1 && is_infix_sym(lhs))) return lhs;
  return read_infix_rhs(lhs, ls, 1, was_infix, start);
}

static V read_expr(void) { int wi = 0; return read_expr_ex(&wi); }

/* One argument of a call, starting at `es`: an expression, or an anonymous function
 * `(x) = body` / `() = body`, the line-level `=` rule applied to one argument. */
static V read_argument(uint32_t es) {
  V e = read_expr();
  uint32_t pe = src_off();
  const char *after = g_src; int line = g_vm.line;
  skip_ws(1);
  if (!(g_src + 1 < g_end && g_src[0] == '=' && g_src[1] != '=' && (IS(e, PAIR) || e == EMPTY))) {
    g_src = after; g_vm.line = line;
    return e;
  }
  uint32_t qs = src_off();
  g_src++;
  skip_ws(1);
  uint32_t bs = src_off();
  V f = with_line(plist3(s_let, e, read_expr()), g_vm.line);
  span_cells(f, 3, (uint32_t[]){ qs, qs + 1, es, pe, bs, src_off() });
  return f;
}

/* Infix binding sugar at line level: `x = 42`, `f (a b) = ...`, `(a b) = ...`
 * rotate the first lone `=` token to the head of the line list (`(= x 42)` etc).
 * Lines already starting with `=` (e.g. `= .x` self-export, or raw prefix
 * `(= ...)` spellings) are left untouched. */
static V line_rotate_eq(V line) {
  int i = 0;
  V eq = EMPTY;
  for (V l = line; l != EMPTY; l = TAIL(l), i++)
    if (HEAD(l) == s_let) { eq = l; break; }
  if (eq == EMPTY || i == 0) return line;
  List out = { EMPTY, EMPTY };
  uint32_t s, e;
#define KEEP_SPAN(from) if (span_get(from, &s, &e)) span_put(out.last, s, e)
  plist_add(&out, s_let); KEEP_SPAN(eq);
  for (V l = line; l != eq; l = TAIL(l)) { plist_add(&out, HEAD(l)); KEEP_SPAN(l); }
  for (V l = TAIL(eq); l != EMPTY; l = TAIL(l)) { plist_add(&out, HEAD(l)); KEEP_SPAN(l); }
#undef KEEP_SPAN
  return out.first;
}

/* One statement: the expressions up to the end of the line (or the block's `stop`). */
static V read_stmt(char stop, uint32_t *end) {
  List st = { EMPTY, EMPTY };
  int ln = g_vm.line;
  do {
    uint32_t es = src_off();
    plist_add(&st, read_expr());
    span_put(st.last, es, *end = src_off());
    skip_ws(0);
  } while (g_src < g_end && *g_src != '\n' && !(stop && *g_src == stop));
  if (TAIL(st.first) != EMPTY) st.first = line_rotate_eq(st.first);
  return TAIL(st.first) == EMPTY ? HEAD(st.first) : with_line(st.first, ln);
}

static V read_block(char stop) {
  int start = g_vm.line;
  const char *open = g_src - 1;  /* the `{` when stop is set */
  List blk = { EMPTY, EMPTY };
  plist_add(&blk, s_do);
  with_line(blk.first, start);
  for (;;) {
    skip_ws(1);
    if (g_src == g_end) { if (stop) { g_vm.line = start; g_src = open; FAIL("unclosed '{'"); } return blk.first; }
    if (stop && *g_src == stop) { g_src++; return blk.first; }
    uint32_t ss = src_off(), se = ss;
    V st = read_stmt(stop, &se);
    int all_dots = IS(st, PAIR);  /* `.a .b .c` on one line: one self-export each */
    for (V l = st; all_dots && l != EMPTY; l = TAIL(l)) all_dots = is_dot_name(HEAD(l));
    if (!all_dots) { plist_add(&blk, st); span_put(blk.last, ss, se); continue; }
    for (V l = st; l != EMPTY; l = TAIL(l)) {
      uint32_t s, e;
      plist_add(&blk, HEAD(l));
      if (span_get(l, &s, &e)) span_put(blk.last, s, e);
    }
  }
}

/* ------------------------------------------------------------- Homoiconic ANF S-Expr Lowerer */
typedef struct AScope {
  struct AScope *up;
  Fn *fn;
  V self;
  int self_slot;
  V names[256], macros[256];
  int slots[256], n;
  int decls[256];  /* while analyzing: each name's declaration id (see NameFact) */
  V caps[256];
  int ncaps;
} AScope;

/* ---- What the compiler knows about each source name (only while analyzing: g_spans on) ----
 * The lowerer records, on the cells it compiles, what each name *is* (a local, captured from an
 * outer function, a global, a macro, a primitive, a special form, a definition, a parameter, a
 * module path, a field) and which declaration it means. The editor's answers (definition,
 * references, rename, coloring, completion) are lookups here: exactly the compiler's own
 * resolution, after macro expansion, with nothing re-derived. */
enum { NAME_LOCAL = 1, NAME_CAPTURED, NAME_SELF, NAME_GLOBAL, NAME_MACRO, NAME_PRIMITIVE,
       NAME_SPECIAL, NAME_DEFINITION, NAME_PARAMETER, NAME_MODULE, NAME_FIELD };
typedef struct {
  V cell; uint8_t kind, call; int decl; Cell *global; uint16_t fn_id; V base, module;
  /* a definition that re-binds a name it also uses (`.x` in a block is x = x): what it uses */
  uint8_t of_kind; int of_decl; Cell *of_global; uint16_t of_fn_id;
} NameFact;
static NameFact *g_facts;
static size_t g_facts_cap, g_nfacts;
static V *g_decl_cells;            /* declaration id -> the cell that declares it */
static int g_ndecls, g_cap_decls;
static V g_form_stack[4096];       /* the forms being lowered, innermost last */
static int g_form_depth;
static V g_naming_cell;            /* the name cell of the function definition being compiled */
static V *g_fn_cells;              /* function id -> the cell naming it (self references) */

static size_t fact_slot(V cell, size_t cap) { return (size_t)((cell >> 3) * 0x9E3779B97F4A7C15ULL >> 21) & (cap - 1); }
static NameFact *fact_get(V cell) {
  if (!g_facts_cap) return 0;
  for (size_t i = fact_slot(cell, g_facts_cap); g_facts[i].cell; i = (i + 1) & (g_facts_cap - 1))
    if (g_facts[i].cell == cell) return &g_facts[i];
  return 0;
}
static int is_use_of_binding(int kind) {
  return kind == NAME_LOCAL || kind == NAME_CAPTURED || kind == NAME_SELF || kind == NAME_GLOBAL;
}
static void fact_put(NameFact f) {
  uint32_t s, e;
  if (!g_spans || !span_get(f.cell, &s, &e)) return;  /* only cells that come from the source */
  NameFact *old = fact_get(f.cell);
  if (old) {  /* one cell, two facts: `.x` in a block both defines x and uses the x around it */
    V module = old->module;  /* `.mods.parity` binds parity from a module path: keep the path */
    int old_defines = old->kind == NAME_DEFINITION || old->kind == NAME_PARAMETER;
    int new_defines = f.kind == NAME_DEFINITION || f.kind == NAME_PARAMETER;
    NameFact use = old_defines ? f : *old;
    if (!old_defines) *old = f;
    if (old_defines != new_defines && is_use_of_binding(use.kind)) {  /* the definition keeps what it uses */
      old->of_kind = use.kind; old->of_decl = use.decl; old->of_global = use.global; old->of_fn_id = use.fn_id;
    }
    if (!old->module) old->module = module ? module : f.module;
    return;
  }
  if (2 * (g_nfacts + 1) > g_facts_cap) {
    NameFact *o = g_facts; size_t oc = g_facts_cap;
    g_facts_cap = oc ? 2 * oc : 4096; g_facts = calloc(g_facts_cap, sizeof *g_facts); g_nfacts = 0;
    for (size_t k = 0; k < oc; k++) if (o[k].cell) { size_t i = fact_slot(o[k].cell, g_facts_cap); while (g_facts[i].cell) i = (i + 1) & (g_facts_cap - 1); g_facts[i] = o[k]; g_nfacts++; }
    free(o);
  }
  size_t i = fact_slot(f.cell, g_facts_cap);
  while (g_facts[i].cell) i = (i + 1) & (g_facts_cap - 1);
  g_facts[i] = f; g_nfacts++;
}
static int new_decl(V cell) {
  if (!g_spans) return 0;
  if (g_ndecls == g_cap_decls) { g_cap_decls = g_cap_decls ? 2 * g_cap_decls : 1024; g_decl_cells = realloc(g_decl_cells, (size_t)g_cap_decls * sizeof(V)); }
  g_decl_cells[g_ndecls] = cell;
  fact_put((NameFact){ .cell = cell, .kind = NAME_DEFINITION, .decl = g_ndecls });
  return g_ndecls++;
}
static int64_t g_complete_at = -1;    /* completion: the cursor, and the scope seen nearest before it */
static uint32_t g_scope_seen_at;
static V g_scope_names;
static void note_scope(AScope *s, uint32_t start) {
  if (g_complete_at < 0 || start > g_complete_at || (g_scope_names && start < g_scope_seen_at)) return;
  List names = { EMPTY, EMPTY };
  for (; s; s = s->up) for (int i = s->n - 1; i >= 0; i--) plist_add(&names, s->names[i]);
  g_scope_names = names.first ? names.first : EMPTY; g_scope_seen_at = start;
}
/* A use of `name`: the cells holding it in the innermost form being lowered that comes from the
 * source. Forms the lowerer builds itself (o.x becomes (%get o 'x)) have no spans, so the search
 * goes outward to the source form they were built from. */
static V g_dot_path;  /* while compiling what `.x` stands for: the path, whose cell holds the uses */
static void note_use(AScope *scope, V name, NameFact f) {
  if (!g_spans) return;
  uint32_t s, e;
  for (int d = g_form_depth - 1; d >= 0; d--) {
    V form = g_form_stack[d];
    int found = 0;
    for (V c = form; IS(c, PAIR); c = TAIL(c))
      if ((HEAD(c) == name || (g_dot_path && HEAD(c) == g_dot_path)) && span_get(c, &s, &e)) {
        f.cell = c; f.call = (c == form); fact_put(f); found = 1;
        if (scope) note_scope(scope, s);
      }
    if (found) return;
  }
}
static int decl_of(AScope *s, V name) {
  for (; s; s = s->up) {
    for (int i = s->n - 1; i >= 0; i--) if (s->names[i] == name) return s->decls[i];
    if (s->self == name) return -1;
  }
  return -1;
}

/* ---- what each primitive does, for hover (see hover_doc): its use, then a sentence or two ---- */
static SOME_BUILDS const char *const g_prim_docs[NPRIMS] = {
  [PR_LIST] = "list(a b ...)\nA list of the arguments: `list(1 2 3)`. `list()` is the empty list.",
  [PR_VEC] = "vector(a b ...)   [a b ...]\nA vector of the arguments; `[1 2 3]` is the same.",
  [PR_CONS] = "cons(x xs)\nThe list `xs` with `x` in front: `cons(1 list(2 3))` is `(1 2 3)`.",
  [PR_GROW] = "v:grow(x)\nThe vector `v` with `x` added at the end (a new value; `v` is unchanged).",
  [PR_VEC_OF] = "vector_of(quote(u8) a b ...)\nA packed vector of one numeric kind: u8, i32, i64 or f64.",
  [PR_VEC_ZEROS] = "vector_zeros(quote(f64) n)\nA packed vector of `n` zeros of one numeric kind.",
  [PR_ADD] = "a + b\nSum of two numbers (integers stay integers; with a float, a float).",
  [PR_SUB] = "a - b   -a\nDifference, or negation.",
  [PR_MUL] = "a * b\nProduct.",
  [PR_DIV_F] = "a / b\nQuotient, as a float: `7 / 2` is `3.5`. For integers see `floor_divide`.",
  [PR_MOD] = "a % b\nRemainder of integer division.",
  [PR_DIV] = "floor_divide(a b)\nInteger quotient, rounded down: `floor_divide(7 2)` is `3`.",
  [PR_FLOAT] = "float(n)\nThe number `n` as a float.",
  [PR_INT] = "integer(x)\nThe float `x` as an integer, rounded toward zero.",
  [PR_SQRT] = "square_root(x)\nThe square root, as a float.",
  [PR_LT] = "a < b\nTrue when `a` is less than `b` (numbers or strings).",
  [PR_GT] = "a > b\nTrue when `a` is greater than `b`.",
  [PR_LE] = "a <= b\nTrue when `a` is at most `b`.",
  [PR_GE] = "a >= b\nTrue when `a` is at least `b`.",
  [PR_EQ] = "a == b\nStructural equality: lists, vectors and strings compare by content.",
  [PR_NE] = "a != b\nNot equal (structurally): `not(a == b)`.",
  [PR_NOT] = "not(x)\nTrue when `x` is `nil` or `false`.",
  [PR_EMPTY_P] = "xs:empty?()\nTrue for an empty list, vector or string.",
  [PR_HEAD] = "xs:head()\nThe first element of a list.",
  [PR_TAIL] = "xs:tail()\nThe list without its first element.",
  [PR_LEN] = "xs:length()\nThe number of elements of a list or vector, or of bytes of a string.",
  [PR_NTH] = "xs[i]   at(xs i)   o[quote(x)]\nElement `i` of a list, vector or string, counting from 1; or field `x` of a namespace.",
  [PR_KEYS] = "o:keys()\nThe field names of a namespace (or closure), in order.",
  [PR_TYPE] = "type(x)\nThe kind of value, as a string: \"number\", \"float\", \"string\", \"symbol\", \"list\", \"vector\", \"function\", \"boolean\", \"nil\", \"file\".",
  [PR_PROMOTE] = "promote(x)\nTell the JIT to specialize what follows on the run-time value of `x` (for interpreters written in COSL: their program counter, their code).",
  [PR_SYMBOL] = "symbol(s)\nThe symbol named by the string `s`: `symbol(\"a_\" .. string(3))` is `a_3`. For a literal symbol, write `quote(a)` or `'a`.",
  [PR_WRITE] = "f:write(data)\nWrite a string or u8 vector to file `f`; the number of bytes written, or nil and `last_error()`.",
  [PR_STR] = "string(a b ...)\nThe arguments as text, joined: `string(1 \"a\" 2.5)` is `\"1a2.5\"`.",
  [PR_FAIL] = "fail(\"message\" values ...)\nStop with an error (and a traceback): for bugs. A task's failure comes back to `await` as nil and `last_error()`.",
  [PR_OPEN] = "open(path mode)\nOpen a file: mode \"r\", \"w\", \"a\", \"rw\", \"w+\" or \"a+\". The file, or nil and `last_error()`: `open(p \"r\"):or_fail(\"open\")`.",
  [PR_CLOSE] = "f:close()\nClose a file.",
  [PR_READ] = "f:read(n)\nUp to `n` bytes as a string; \"\" at end of file; nil and `last_error()` on an error.",
  [PR_READ_ALL] = "f:read_all()\nThe rest of the file as a string; \"\" at end of file.",
  [PR_SEEK] = "f:seek(offset quote(set))\nMove in a file: from its start (set), the current position (cur) or its end (end).",
  [PR_STAT] = "file_info(path)\nA namespace `{ name size dir? }` about a file, or nil and `last_error()`.",
  [PR_READ_DIR] = "read_directory(path)\nThe names in a directory, sorted.",
  [PR_ERR] = "last_error()\nThe message of the last condition (a failed open, read, await...), or \"\" when nothing went wrong.",
  [PR_ACTOR] = "actor(handler)\nAn actor on its own thread: `a(message)` sends it a message, which `handler(message)` handles.",
  [PR_BECOME] = "become(next_handler)\nInside an actor: handle the next messages with `next_handler`.",
  [PR_JOIN] = "join(actor)\nWait until the actor finishes; its last value, or nil and `last_error()` if it failed.",
  [PR_SELF] = "self()\nThe actor or task running this code.",
  [PR_AWAIT] = "await(task)\nWait for a task or promise; its value, or nil and `last_error()` if it failed.",
  [PR_SPAWN] = "spawn(() = work)\nRun a function as a task on the worker pool; `await` its result.",
  [PR_CHAN] = "channel()\nA FIFO channel: `ch(value)` sends, `receive(ch)` takes (waiting if empty).",
  [PR_RECV] = "receive(ch)\nTake the next value from a channel, waiting if there is none.",
  [PR_SELECT] = "select(a b ...)\nWait for the first of several tasks, promises or channels: `[winner value]`.",
  [PR_SLEEP] = "sleep(ms)\nPause this task for `ms` milliseconds.",
  [PR_PIPE] = "pipe()\nAn OS pipe: `[read_end write_end]`.",
  [PR_LOAD_STRING] = "s:load_string()\nThe data written in `s` (numbers, strings, symbols, lists, vectors): `\"(1 2)\":load_string()`.",
  [PR_LOAD_STRINGS] = "s:load_strings()\nAll the data written in `s`, as a list.",
  [PR_SHOW] = "show(x)\nThe text that `load_string` reads back as `x`: strings quoted, symbols escaped when needed.",
  [PR_ANALYZE] = "analyze(text path at fuel)\nWhat the editor asks: diagnostics, symbols, hover, definition, references, completions and colors for `text`, checked as the file `path`, spending at most `fuel` milliseconds of CPU (see tools/lsp.cosl).",
  [PR_STR_FROM_BYTES] = "bytes:string_from_bytes()\nThe string of a u8 vector's bytes.",
  [PR_FIND] = "s:find(part)\nThe position (from 1) of `part` in string `s`, or nil.",
  [PR_SLICE] = "s:slice(start count)\n`count` bytes of string `s` from position `start` (from 1): `\"hello\":slice(2 3)` is `\"ell\"`.",
  [PR_CAT] = "a .. b\nTwo strings joined; or two namespaces merged (the right one wins).",
  [PR_C_OPEN] = "ffi.open(\"libm.so.6\")\nLoad a C library, for `extern` or `ffi.function`.",
  [PR_C_FN] = "ffi.function(library \"name\" (argument_types) return_type)\nA COSL function that calls a C function directly (types f64, i64, i32, ptr, cstr, void).",
};

static V make_closed_fn(V name, V params, V body);

static int is_reserved(V v) {
  return v==s_do || v==s_if || v==s_let || v==s_dot ||
         v==s_quote || v==s_and || v==s_or || v==s_amp || v==s_defer || v==s_import;
}

static V check_name(V v) {
  if (!IS(v, SYM)) FAIL("expected a name, got %s", shown(v));
  if (is_reserved(v)) FAIL("'%s' is reserved", S_SYM(v)->text);
  return v;
}

static inline V let_val_rhs(V e) {
  return TAIL(TAIL(TAIL(e))) == EMPTY ? THIRD(e) : with_line(TAIL(TAIL(e)), (int)LEN(e));
}

/* (let name? (args) body...), also for fn */
static void split_fn_form(V e, V *name, V *params, V *body) {
  int n = list_len(e), named = n > 1 && IS(SECOND(e), SYM);
  if (n < 3 + named || !is_list(list_at(e, 1 + named))) {
    if (HEAD(e) == s_let)
      FAIL("usage: = name value or = name (args) { body }");
    FAIL("usage: %s name (args) { body }", S_SYM(HEAD(e))->text);
  }
  *name = named ? check_name(SECOND(e)) : 0;
  *params = list_at(e, 1 + named);
  V rest = named ? TAIL(TAIL(TAIL(e))) : TAIL(TAIL(e));
  *body = TAIL(rest) == EMPTY ? HEAD(rest) : with_line(rest, (int)LEN(e));
}

/* defer call x   |   defer { ... } */
static V deferred(V e) {
  int n = list_len(e);
  if (n < 2) FAIL("usage: defer { ... }");
  return n == 2 ? SECOND(e) : TAIL(e);
}

static void ascope_declare(AScope *s, V name, int slot, V macro, V cell) {
  if (s->n == 256) FAIL("too many names in one function");
  s->names[s->n] = name;
  s->slots[s->n] = slot;
  s->macros[s->n] = macro;
  uint32_t sp0, sp1;
  int inherited = -1;  /* a synthetic rebinding (typed parameters: x = the(Float x)) keeps the source one */
  if (g_spans && cell && !span_get(cell, &sp0, &sp1))
    for (int i = s->n - 1; i >= 0 && inherited < 0; i--) if (s->names[i] == name) inherited = s->decls[i];
  s->decls[s->n] = inherited >= 0 ? inherited : cell ? new_decl(cell) : -1;
  s->n++;
}

static int fn_new_slot(Fn *fn, V name) {
  int s = fn->nslots++;
  fn->slot_names = realloc(fn->slot_names, (size_t)fn->nslots * sizeof(V));
  fn->slot_names[s] = name;
  return s;
}

static int16_t fn_add_cut(Fn *fn, V node, int16_t ret_dst) {
  if (fn->ncuts == fn->cap_cuts) {
    fn->cap_cuts = fn->cap_cuts ? (int16_t)(2 * fn->cap_cuts) : 8;
    fn->cuts = realloc(fn->cuts, (size_t)fn->cap_cuts * sizeof(Cut));
  }
  int16_t id = fn->ncuts++;
  fn->cuts[id] = (Cut){ node, ret_dst, 0, 0, 0 };
  return id;
}

/* Wraps `rhs` binding into an ANF prefix list `( (SLOT rhs) ... )` */
typedef struct { List binds; } Anf;
static inline V anf_bind(Fn *fn, Anf *A, V rhs, V name) {
  int s = fn_new_slot(fn, name);
  plist_add(&A->binds, plist2(SLOT(s), rhs));
  return SLOT(s);
}
static int has_cut_ast(V e) {
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return 0;
  V h = HEAD(e);
  if (h == s_let_call || h == s_promote || h == s_jump) return 1;
  for (V l = IS(HEAD(e), SYM) ? TAIL(e) : e; l != EMPTY; l = TAIL(l)) if (has_cut_ast(HEAD(l))) return 1;
  return 0;
}

static V plug_jump(Fn *fn, V e, int16_t jcid, uint8_t *patched) {
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return plist3(s_jump, INT(jcid), e);
  V h = HEAD(e);
  if (h == s_let) return plist4(s_let, SECOND(e), THIRD(e), plug_jump(fn, FOURTH(e), jcid, patched));
  if (h == s_scope_o) return plist5(s_scope_o, SECOND(e), THIRD(e), FOURTH(e), plug_jump(fn, list_at(e, 4), jcid, patched));
  if (h == s_if) return plist4(s_if, SECOND(e), plug_jump(fn, THIRD(e), jcid, patched), plug_jump(fn, FOURTH(e), jcid, patched));
  if (h == s_let_call) {
    int16_t cid = (int16_t)NUM(FOURTH(e));
    V nb = plug_jump(fn, list_at(e, 6), jcid, patched);
    fn->cuts[cid].node = nb;
    return PLIST(s_let_call, SECOND(e), THIRD(e), FOURTH(e), list_at(e, 4), list_at(e, 5), nb);
  }
  if (h == s_promote) {
    int16_t cid = (int16_t)NUM(FOURTH(e));
    V nb = plug_jump(fn, list_at(e, 4), jcid, patched);
    fn->cuts[cid].node = nb;
    return PLIST(s_promote, SECOND(e), THIRD(e), FOURTH(e), nb);
  }
  if (h == s_jump) {
    int16_t ic = (int16_t)NUM(SECOND(e));
    if (!patched[ic]) { patched[ic] = 1; fn->cuts[ic].node = plug_jump(fn, fn->cuts[ic].node, jcid, patched); }
    return e;
  }
  int ts = fn_new_slot(fn, 0);
  return plist4(s_let, SLOT(ts), e, plist3(s_jump, INT(jcid), SLOT(ts)));
}

static V anf_flush(Anf *A, V tail) {
  int n = list_len(A->binds.first);
  for (int i = n - 1; i >= 0; i--) {
    V b = list_at(A->binds.first, i);
    if (HEAD(b) == s_let_call) {
      int16_t cid = (int16_t)NUM(FOURTH(b));
      Fn *fn = (Fn *)(uintptr_t)list_at(b, 6);
      fn->cuts[cid].node = tail;
      tail = PLIST(s_let_call, SECOND(b), THIRD(b), FOURTH(b), list_at(b, 4), list_at(b, 5), tail);
    } else if (HEAD(b) == s_promote) {
      int16_t cid = (int16_t)NUM(FOURTH(b));
      Fn *fn = (Fn *)(uintptr_t)list_at(b, 4);
      fn->cuts[cid].node = tail;
      tail = PLIST(s_promote, SECOND(b), THIRD(b), FOURTH(b), tail);
    } else if (HEAD(b) == s_scope_o) {
      tail = plist5(s_scope_o, SECOND(b), THIRD(b), FOURTH(b), tail);
    } else if (HEAD(b) == s_if_cut) {
      int16_t jcid = (int16_t)NUM(THIRD(b));
      Fn *fn = (Fn *)(uintptr_t)list_at(b, 6);
      fn->cuts[jcid].node = tail;
      uint8_t *patched = calloc((size_t)(fn->ncuts + 1), 1);
      V pte = plug_jump(fn, list_at(b, 4), jcid, patched);
      V pfe = plug_jump(fn, list_at(b, 5), jcid, patched);
      free(patched);
      tail = plist4(s_if, FOURTH(b), pte, pfe);
    } else {
      tail = plist4(s_let, HEAD(b), SECOND(b), tail);
    }
  }
  A->binds.first = A->binds.last = EMPTY;
  return tail;
}

static inline V wrap_const(V v) {
  if (IS_INT(v) || v == NIL || v == FALSE || v == TRUE || v == EMPTY || IS_VEC(v) || IS(v, STR)) return v;
  return plist2(s_quote, v);
}
static inline V deliver_anf(Fn *fn, Anf *A, V atom, int dest, int may_a) {
  if ((dest == ON_B || dest == RETURN) && may_a && IS_SLOT(atom))
    atom = anf_bind(fn, A, plist2(s_p_ab, atom), 0);
  if (dest == RETURN) return anf_flush(A, plist3(s_ret, INT(F_ANY), atom));
  return atom;
}

typedef struct { int n; V *names; } Shape;
static Shape g_shapes[4096];
static uint16_t g_nshapes;

static uint16_t intern_shape(const V *names, int n) {
  for (uint16_t id = 1; id <= g_nshapes; id++)
    if (g_shapes[id].n == n && (!n || !memcmp(g_shapes[id].names, names, (size_t)n * sizeof(V)))) return id;
  if (g_nshapes >= 4095) FAIL("too many namespace shapes");
  uint16_t id = ++g_nshapes;
  g_shapes[id].n = n;
  if (n > 0) {
    g_shapes[id].names = malloc((size_t)n * sizeof(V));
    memcpy(g_shapes[id].names, names, (size_t)n * sizeof(V));
  }
  return id;
}

static void set_fn_shape(Fn *fn, const V *names, const uint16_t *fn_ids, int n) {
  fn->n_fields = n;
  fn->shape_id = intern_shape(names, n);
  if (n > 0) {
    fn->env_names = malloc((size_t)n * sizeof(V));
    memcpy(fn->env_names, names, (size_t)n * sizeof(V));
    fn->env_fn_ids = calloc((size_t)n, sizeof(uint16_t));
    if (fn_ids) memcpy(fn->env_fn_ids, fn_ids, (size_t)n * sizeof(uint16_t));
  }
  V kl = EMPTY;
  for (int i = n - 1; i >= 0; i--) kl = pcons(names[i], kl);
  fn->keys_list_perm = kl;
}

static void compute_fn_cuts(Fn *fn);
static Fn *g_ns_fns[4096];
static int g_n_ns_fns;

/* Default `ns` closure `(k) -> get self k`, interned by `(shape_id, env_fn_ids)` */
static Fn *make_ns_desc(const V *names, const uint16_t *fn_ids, int n) {
  uint16_t sh = intern_shape(names, n);
  for (int i = 0; i < g_n_ns_fns; i++) {
    Fn *e = g_ns_fns[i];
    if (e->shape_id != sh) continue;
    int same = 1;
    for (int k = 0; k < n; k++) if (e->env_fn_ids[k] != (fn_ids ? fn_ids[k] : 0)) { same = 0; break; }
    if (same) return e;
  }
  Fn *fn = calloc(1, sizeof(Fn));
  register_fn(fn);
  fn->is_ns = 1; fn->ncaps = n; fn->arity = 1; fn->exact = 1;
  fn->file = g_vm.number_lines ? g_vm.file : "?";
  fn->line = g_vm.number_lines ? g_vm.line : 0;
  set_fn_shape(fn, names, fn_ids, n);
  int ks = fn_new_slot(fn, sym("k"));
  fn->self_slot = fn_new_slot(fn, 0);
  int rs = fn_new_slot(fn, 0);
  fn_add_cut(fn, NIL, -1);
  fn->body = fn->cuts[0].node = plist4(s_let, SLOT(rs),
    plist4(s_get, INT(fn->line), SLOT(fn->self_slot), SLOT(ks)),
    plist3(s_ret, INT(F_ANY), SLOT(rs)));
  compute_fn_cuts(fn);
  if (n == 0) {
    V *o = perm_alloc(2);
    o[0] = HDR(FN, 0); o[1] = (V)(uintptr_t)fn;
    fn->closure_perm = (V)(uintptr_t)o;
  }
  if (g_n_ns_fns < 4096) g_ns_fns[g_n_ns_fns++] = fn;
  return fn;
}

/* Runtime namespace merge descriptor: interned like make_ns_desc, but its body/keys
 * are allocated in shared perm so a merge created on an actor thread stays valid. */
static Fn *make_ns_desc_runtime(const V *names, const uint16_t *fn_ids, int n) {
  size_t need = 64 + 3 * (size_t)n;
  mu_lock(&g_compile_mu);
  mu_lock(&g_sym_mu);
  V *blk = alloc_shared_perm(need);
  mu_unlock(&g_sym_mu);
  V *saved_p = g_vm.perm, *saved_lim = g_vm.perm_limit;
  g_vm.perm = blk; g_vm.perm_limit = blk + need;
  Fn *d = make_ns_desc(names, fn_ids, n);
  g_vm.perm = saved_p; g_vm.perm_limit = saved_lim;
  mu_unlock(&g_compile_mu);
  return d;
}

static Fn *compile_fn_seeded(AScope *up, V name, V params, V body,
                             const V *seed_names, const uint16_t *seed_fids, int nseed,
                             V *out_caps, int *out_ncaps);
static Fn *compile_fn(AScope *up, V name, V params, V body, V *out_caps, int *out_ncaps);
static V g_prim_wrappers[NPRIMS];
static V g_prim_sym[NPRIMS];  /* each primitive's own name, e.g. `vec` for both `vec(..)` and `[..]` */

static V prim_wrapper(int p) {
  if (g_prim_wrappers[p]) return g_prim_wrappers[p];
  V nm = sym(g_prims[p].name), ps = EMPTY, call = EMPTY;
  int na = g_prims[p].args;
  if (na > 0) {
    List pl = { EMPTY, EMPTY }, cl = { EMPTY, EMPTY };
    plist_add(&cl, nm);
    for (int i = 0; i < na; i++) {
      char buf[8]; snprintf(buf, sizeof buf, "a%d", i);
      V a = sym(buf); plist_add(&pl, a); plist_add(&cl, a);
    }
    ps = pl.first; call = cl.first;
  } else {
    V xs = sym("xs");
    ps = plist2(s_amp, xs);
    call = (p == 0) ? xs : plist3(s_apply_many, INT(p), xs);
  }
  V w = make_closed_fn(0, ps, call);
  FN_OF(w)->name = nm;
  return g_prim_wrappers[p] = w;
}

/* 0 = global, 1 = local slot, 2 = captured upvalue, 3 = local macro, 4 = self */
static int resolve_ref(AScope *s, V name, int *out_idx, V *out_macro) {
  if (!s) return 0;
  for (int i = s->n - 1; i >= 0; i--) {
    if (s->names[i] == name) {
      if (s->macros[i]) { *out_macro = s->macros[i]; return 3; }
      *out_idx = s->slots[i];
      return 1;
    }
  }
  if (s->self == name) {
    if (!s->up && s->fn->closure_perm) { *out_idx = s->self_slot; return 4; }
    *out_idx = s->self_slot;
    return 4;
  }
  for (int i = 0; i < s->ncaps; i++) if (s->caps[i] == name) { *out_idx = i; return 2; }
  int dummy = 0;
  int rk = resolve_ref(s->up, name, &dummy, out_macro);
  if (rk == 0 || rk == 3 || rk == 5) return rk;
  if (rk == 4 && !s->up->up && s->up->fn->closure_perm) return 5;
  if (s->ncaps == 256) FAIL("a function uses too many outer names");
  s->caps[s->ncaps] = name;
  *out_idx = s->ncaps++;
  return 2;
}

static V macro_for(AScope *s, V head) {
  if (!IS(head, SYM)) return 0;
  for (AScope *c = s; c; c = c->up) {
    for (int i = c->n - 1; i >= 0; i--)
      if (c->names[i] == head) return c->macros[i];
    if (c->self == head) return 0;
  }
  Cell *gc = S_SYM(head)->cell;
  return (gc && gc->macro) ? gc->value : 0;
}

/* --check compiles `x = expr` without running it: x is lazy, its compiled expr kept in
 * cell->lazy. Macros run while compiling, though, and may use such values, so before a macro
 * runs, the lazy values its code can reach (through the globals it reads, the functions it
 * makes, the closures it holds) are computed, needs first, each once, with effects forbidden
 * (see force_value). Nothing else runs. */
static uint32_t g_walk;
static V permanent(V val);
static void walk_value(V v);
static void force_value(Cell *c);

/* Compile time computes a value (for a macro, or for --emit-c) by running its code with effects
 * forbidden: a primitive marked PF_EFFECT (writes, fail, actors, channels, ...), an FFI call or
 * a host call stops it, and so does any error, and the value is left to the run. It runs
 * interpreted, where every effect goes through rt_prim, rt_ffi_call or rt_host_call.
 * cell->early: 0 not tried yet, 1 being computed, 2 left to the run. */
static int g_effects_forbidden;
#ifndef __wasm__  /* --check and --emit-c only */
static int try_body(void (*body)(void *), void *arg, int report);
static void compute_early(void *p) { Cell *c = p; c->value = permanent(run_closure(c->lazy, EMPTY, 1)); }
#endif
static void force_value(Cell *c) {
  if (c->early) return;
  c->early = 1;
  walk_value(c->lazy);  /* what it needs, first */
  int line = g_vm.line, jit = g_vm.use_jit, forbidden = g_effects_forbidden;
  g_effects_forbidden = 1; g_vm.use_jit = 0;
#ifndef __wasm__
  int computed = try_body(compute_early, c, 0);
#else
  int computed = 0;
#endif
  g_effects_forbidden = forbidden; g_vm.use_jit = jit; g_vm.line = line;
  if (computed) c->lazy = 0; else { c->value = 0; c->early = 2; }
}
static void walk_fn(Fn *f) {
  if (f->walked == g_walk) return;
  f->walked = g_walk;
  for (int i = 0; i < f->nreads; i++) {
    if (f->reads[i]->lazy) force_value(f->reads[i]);
    walk_value(f->reads[i]->value);
  }
  for (int i = 0; i < f->ninner; i++) walk_fn(f->inner[i]);
}
static void walk_value(V v) {
  if (!IS(v, FN)) return;
  Fn *f = FN_OF(v);
  int walked = f->walked == g_walk;
  walk_fn(f);
  if (!walked) for (size_t i = 0; i < LEN(v); i++) walk_value(UPVAL(v, i));
}
static void force_reachable(V macro) { g_walk++; walk_value(macro); }

static V expand_form(AScope *s, V e) {
  for (V m; IS(e, PAIR) && (m = macro_for(s, HEAD(e)));) {
    if (LEN(e)) g_vm.line = (int)LEN(e);
    int here = g_vm.line;
    if (UNLIKELY(g_checking)) force_reachable(m);
    g_vm.busy++;
    e = run_closure(m, TAIL(e), 1);
    g_vm.busy--;
    g_vm.line = here;
  }
  return e;
}

static int expr_allocs_a(V e) {
  if (!IS(e, PAIR)) return 0;
  return HEAD(e) != s_quote;
}

static V lower_anf(AScope *s, Anf *A, V e, int dest);

static inline int is_anon_let_expr(V e) {
  if (!IS(e, PAIR) || HEAD(e) != s_let) return 0;
  int n = list_len(e);
  return n == 2 || (n >= 3 && is_list(SECOND(e)));
}

enum { ST_OTHER = 0, ST_LET_VAL = 1, ST_LET_FN = 2 };
static int classify_let_stmt(V st, int is_last) {
  if (!IS(st, PAIR)) return ST_OTHER;
  V sh = HEAD(st);
  if (sh != s_let) return ST_OTHER;
  int n = list_len(st);
  if (!is_last && sh == s_let && n >= 3 && IS(SECOND(st), PAIR))
    FAIL("put a space before '(' in function definitions: = name (args) { ... }");
  if (sh == s_let && n >= 3 && !is_list(SECOND(st)) && (n == 3 || !is_list(THIRD(st)))) return ST_LET_VAL;
  if (sh == s_let && n >= 4 && !is_anon_let_expr(st)) return ST_LET_FN;
  return ST_OTHER;
}

static inline V quoted_macro_of(V val) {
  return (IS(val, PAIR) && HEAD(val) == s_quote && IS(SECOND(val), FN) && FN_OF(SECOND(val))->is_macro)
         ? SECOND(val) : 0;
}

/* Binding sugar: `.x` => `x = .x` (self-export / lexical alias, or import when `x` is a module
 * next to this file): the prefix `.` already names the field, so it stands in for the binding. */
static inline V let_self_sugar(V st) {
  if (!is_dot_name(st)) return st;
  const char *last = strrchr(S_SYM(st)->text, '.') + 1;  /* `.mods.vec` binds `vec` */
  V plain = intern(last, strlen(last));
  V f = plist3(s_let, plain, st);  /* the right side is the path itself: see dot_path_expr */
  if (LEN(st)) f = with_line(f, (int)LEN(st));
  return f;
}

/* Statement kinds for the unified block `{ ... }` == `(= (do ...))` rule:
 * 0 = value statement, 1 = named binding / self-export / splice, 2 = anonymous closure binding. */
static int block_stmt_kind(V st, AScope *s) {
  if (IS(st, SYM)) {
    const char *t = S_SYM(st)->text;
    return (LEN(st) > 2 && t[0] == '.' && t[1] == '.') || is_dot_name(st) ? 1 : 0;  /* ..t or .x */
  }
  if (!IS(st, PAIR)) return 0;
  if (HEAD(st) == s_cat && list_len(st) == 2) return 1;
  V h = HEAD(st);
  if (h == s_let) {
    V r = let_self_sugar(st);
    int n = list_len(r);
    if (n < 3) return 0;
    V second = SECOND(r);
    if (IS(second, SYM)) return 1;
    if (is_list(second)) return 2;
    return 0;
  }
  if (IS(h, SYM) && macro_for(s, h)) {
    V ex = let_self_sugar(expand_form(s, st));
    if (ex != st && IS(ex, PAIR)) return block_stmt_kind(ex, s);
  }
  return 0;
}

static V lower_stmts(AScope *s, Anf *A, V items, int dest) {
  Fn *fn = s->fn;
  if (items == EMPTY) return deliver_anf(fn, A, NIL, dest, 0);
  for (V l = items; l != EMPTY; l = TAIL(l)) {
    V st = let_self_sugar(expand_form(s, HEAD(l)));
    int last = (TAIL(l) == EMPTY);
    V sh = IS(st, PAIR) ? HEAD(st) : 0;
    if (sh && LEN(st)) g_vm.line = (int)LEN(st);
    int lk = classify_let_stmt(st, last);
    if (lk == ST_LET_VAL || lk == ST_LET_FN) {
      V nm, ps, bd;
      if (lk == ST_LET_VAL) nm = check_name(SECOND(st));
      else split_fn_form(st, &nm, &ps, &bd);
      V name_cell = is_dot_name(HEAD(l)) ? l : TAIL(st);
      if (g_spans && is_dot_name(HEAD(l))) g_form_stack[g_form_depth++] = l;  /* `.x` uses the outer x */
      if (lk == ST_LET_FN) g_naming_cell = name_cell;
      V val = lower_anf(s, A, lk == ST_LET_VAL ? let_val_rhs(st) : st, ON_A);
      if (g_spans && is_dot_name(HEAD(l))) g_form_depth--;
      V mval = quoted_macro_of(val);
      if (mval) {
        ascope_declare(s, nm, -1, mval, name_cell);
        if (last) return deliver_anf(fn, A, val, dest, 0);
      } else {
        int sl = IS_SLOT(val) ? SLOT_ID(val) : SLOT_ID(anf_bind(fn, A, val, nm));
        if (!fn->slot_names[sl]) fn->slot_names[sl] = nm;
        ascope_declare(s, nm, sl, 0, name_cell);
        if (last) return deliver_anf(fn, A, SLOT(sl), dest, 1);
      }
    } else if (sh == s_defer) {
      int here = g_vm.line;
      fn->is_opaque = 1;
      V dfn = lower_anf(s, A, plist3(s_let, EMPTY, deferred(st)), ON_A);
      anf_bind(fn, A, plist2(s_defer_push, dfn), 0);
      V rest_res = lower_stmts(s, A, TAIL(l), dest == RETURN ? ON_B : dest);
      g_vm.line = here;
      anf_bind(fn, A, plist2(s_defer_pop, INT(1)), 0);
      if (dest == RETURN) return anf_flush(A, plist3(s_ret, INT(F_ANY), rest_res));
      return rest_res;
    } else if (!last) {
      lower_anf(s, A, st, ON_A);
    } else {
      return lower_anf(s, A, st, dest);
    }
  }
  return deliver_anf(fn, A, NIL, dest, 0);
}

static V import_module_named(const char *name, int required);
static int module_directory_exists(const char *name, const char *from);

/* `.a.b.c` in an expression means "the a.b.c visible from here":
 *   1. if `a` is bound here (this block, this file, the prelude), it is `a.b.c`: so `.x` is just `x`;
 *   2. else the first module found walking `a`, `a/b`, `a/b/c` (the same search as `import`),
 *      with the remaining segments as its fields: `.mods.vec.add` is field `add` of mods/vec.cosl;
 *   3. else a plain late-bound global `a.b.c` (an error only if nothing ever defines `a`).
 * Modules load here, when the enclosing statement compiles, and become constants. */
static V dot_path_expr(AScope *s, V path) {
  const char *t = S_SYM(path)->text + 1;
  const char *seg[64]; size_t len[64]; int n = 0;
  for (const char *p = t;; p++)
    if (!*p || *p == '.') { if (n == 64) FAIL("path too long: %s", S_SYM(path)->text); seg[n] = t; len[n++] = (size_t)(p - t); t = p + 1; if (!*p) break; }
  V first = intern(seg[0], len[0]), expr = 0;
  int idx = 0, k = 1; V mac = 0;
  int visible = resolve_ref(s, first, &idx, &mac) != 0 || S_SYM(first)->prim >= 0 ||
                (S_SYM(first)->cell && (S_SYM(first)->cell->value || S_SYM(first)->cell->lazy));
  if (visible) expr = first;
  else {
    char name[1024]; size_t o = 0; name[0] = 0;
    for (k = 1; k <= n && !expr; k++) {
      buf_appendf(name, sizeof name, &o, "%s%.*s", k > 1 ? "/" : "", (int)len[k - 1], seg[k - 1]);
      expr = import_module_named(name, 0);
    }
    if (expr && g_spans) note_use(s, path, (NameFact){ .kind = NAME_MODULE, .decl = -1, .module = perm_str(name, strlen(name)) });
    k--;
    if (!expr) {
      if (module_directory_exists(name, g_vm.file) || (n > 1 && module_directory_exists(S_SYM(first)->text, g_vm.file)))
        FAIL("'%s': no module %s; '%s' is a directory, so name a module inside it", S_SYM(path)->text, name, S_SYM(first)->text);
      expr = first; k = 1;
    }
  }
  for (; k < n; k++) expr = plist3(s_dot, expr, intern(seg[k], len[k]));
  return expr;
}

static V lower_form(AScope *s, Anf *A, V e, int dest);
/* Lowers one form. While analyzing, keeps the stack of forms being lowered (a name's use is
 * found among the cells of the innermost one) and records macro calls and special forms. */
static V lower_anf(AScope *s, Anf *A, V e, int dest) {
  if (!g_spans || !IS(e, PAIR)) return lower_form(s, A, e, dest);
  V head = HEAD(e);
  if (IS(head, SYM) && head != s_let && head != s_dot) {
    if (is_reserved(head)) fact_put((NameFact){ .cell = e, .kind = NAME_SPECIAL, .call = 1, .decl = -1 });  /* its head is its first cell */
    else if (macro_for(s, head)) { g_form_stack[g_form_depth++] = e; note_use(s, head, (NameFact){ .kind = NAME_MACRO, .decl = -1 }); g_form_depth--; }
    else {  /* a primitive call lowers straight to its op: record it here */
      int idx = 0; V mac = 0;
      if (S_SYM(head)->prim >= 0 && !S_SYM(head)->cell && !resolve_ref(s, head, &idx, &mac))
        fact_put((NameFact){ .cell = e, .kind = NAME_PRIMITIVE, .call = 1, .decl = -1 });
    }
  }
  if (g_form_depth == (int)(sizeof g_form_stack / sizeof *g_form_stack)) return lower_form(s, A, e, dest);
  g_form_stack[g_form_depth++] = e;
  V r = lower_form(s, A, e, dest);
  g_form_depth--;
  return r;
}

static V lower_form(AScope *s, Anf *A, V e, int dest) {
  Fn *fn = s->fn;
  e = expand_form(s, e);
  if (!IS(e, PAIR)) {
    if (e == EMPTY) FAIL("empty call ()");
    if (IS(e, SYM)) {
      if (is_reserved(e)) FAIL("'%s' is reserved", S_SYM(e)->text);
      if (is_dot_name(e)) {  /* .x, .mods.vec: compiled as what it stands for, its uses on its own cell */
        V meaning = dot_path_expr(s, e), outer = g_dot_path;
        g_dot_path = e;
        V r = lower_anf(s, A, meaning, dest);
        g_dot_path = outer;
        return r;
      }
      const char *t = S_SYM(e)->text; t += (*t == '-');
      if (*t >= '0' && *t <= '9') FAIL("malformed number: %s", S_SYM(e)->text);
      int idx = 0; V mac = 0;
      int rk = resolve_ref(s, e, &idx, &mac);
      if (g_spans) {
        int pr0 = S_SYM(e)->prim;
        Cell *gc = rk == 0 && !(pr0 >= 0 && !S_SYM(e)->cell) ? cell_of(e) : 0;
        uint8_t kind = rk == 1 ? NAME_LOCAL : rk == 2 ? NAME_CAPTURED : rk == 3 ? NAME_MACRO : (rk == 4 || rk == 5) ? NAME_SELF
                     : (pr0 >= 0 && !S_SYM(e)->cell) ? NAME_PRIMITIVE : (gc && gc->macro) ? NAME_MACRO : NAME_GLOBAL;
        note_use(s, e, (NameFact){ .kind = kind, .decl = (rk == 1 || rk == 2 || rk == 3) ? decl_of(s, e) : -1, .global = gc,
                                   .fn_id = (rk == 4 || rk == 5) ? s->fn->id : 0 });
      }
      if (rk == 3) return deliver_anf(fn, A, wrap_const(mac), dest, 0);
      if (rk == 5) {
        AScope *top = s; while (top->up) top = top->up;
        return deliver_anf(fn, A, wrap_const(top->fn->closure_perm), dest, 0);
      }
      if (rk == 4) return fn->closure_perm ? deliver_anf(fn, A, wrap_const(fn->closure_perm), dest, 0)
                                           : deliver_anf(fn, A, SLOT(idx), dest, 1);
      if (rk == 1) return deliver_anf(fn, A, SLOT(idx), dest, 1);
      if (rk == 2) {
        V u = anf_bind(fn, A, plist3(s_upval, SLOT(fn->self_slot), INT(idx)), e);
        return deliver_anf(fn, A, u, dest, 1);
      }
      int pr = S_SYM(e)->prim;
      if (pr >= 0 && !S_SYM(e)->cell) return deliver_anf(fn, A, wrap_const(prim_wrapper(pr)), dest, 0);
      Cell *c = cell_of(e);
      if (c->macro && c->value) return deliver_anf(fn, A, wrap_const(c->value), dest, 0);
      if (UNLIKELY(g_checking)) { note_global_ref(c, e); fn_note_read(fn, c); }
      V g = anf_bind(fn, A, plist3(s_global, INT((int64_t)(uintptr_t)c), INT(g_vm.line)), e);
      return deliver_anf(fn, A, g, dest, 0);
    }
    return deliver_anf(fn, A, wrap_const(e), dest, 0);
  }

  int ln = (int)LEN(e);
  if (ln) g_vm.line = ln;
  V h = HEAD(e);

  if (h == s_quote) {
    if (list_len(e) != 2) FAIL("usage: (quote value)");
    return deliver_anf(fn, A, wrap_const(SECOND(e)), dest, 0);
  }
  if (h == s_dot) {
    if (list_len(e) != 3 || !IS(THIRD(e), SYM)) FAIL("usage: obj.field or (. obj field)");
    if (g_spans) fact_put((NameFact){ .cell = TAIL(TAIL(e)), .kind = NAME_FIELD, .decl = -1, .base = TAIL(e) });
    return lower_anf(s, A, plist3(s_sugar_get, SECOND(e), plist2(s_quote, THIRD(e))), dest);
  }
  if (h == s_defer)
    FAIL("'%s' only works as a statement in a block", S_SYM(h)->text);
  if (h == s_import)
    FAIL("'import' only works at the top of a file, outside any block");

  if (h == s_if) {
    int n = list_len(e);
    if (n != 3 && n != 4) FAIL("usage: if condition { then } { otherwise }");
    V cv = lower_anf(s, A, SECOND(e), ON_A);
    Anf at = { {EMPTY, EMPTY} }, af = { {EMPTY, EMPTY} };
    V tv = lower_anf(s, &at, THIRD(e), dest);
    V fv = (n == 4) ? lower_anf(s, &af, FOURTH(e), dest) : deliver_anf(fn, &af, NIL, dest, 0);
    V te = anf_flush(&at, tv), fe = anf_flush(&af, fv);
    if (dest == RETURN) return anf_flush(A, plist4(s_if, cv, te, fe));
    if (has_cut_ast(te) || has_cut_ast(fe)) {
      int dst = fn_new_slot(fn, 0);
      int16_t jcid = fn_add_cut(fn, NIL, (int16_t)dst);
      plist_add(&A->binds, PLIST(s_if_cut, SLOT(dst), INT(jcid), cv, te, fe, (V)(uintptr_t)fn));
      return SLOT(dst);
    }
    return anf_bind(fn, A, plist4(s_if, cv, te, fe), 0);
  }

  if (h == s_and || h == s_or) {
    int is_and = (h == s_and), n = list_len(e) - 1;
    if (n == 0) return deliver_anf(fn, A, BOOL(is_and), dest, 0);
    if (n == 1) return lower_anf(s, A, SECOND(e), dest);
    V first = lower_anf(s, A, SECOND(e), dest == ON_B ? ON_B : ON_A);
    V rest = pcons(h, TAIL(TAIL(e)));
    Anf ar = { {EMPTY, EMPTY} };
    V rv = lower_anf(s, &ar, rest, dest);
    V re = anf_flush(&ar, rv);
    if (dest == RETURN) {
      V sc = plist3(s_ret, INT(F_ANY), first);
      return anf_flush(A, is_and ? plist4(s_if, first, re, sc) : plist4(s_if, first, sc, re));
    }
    if (has_cut_ast(re)) {
      int dst = fn_new_slot(fn, 0);
      int16_t jcid = fn_add_cut(fn, NIL, (int16_t)dst);
      plist_add(&A->binds, PLIST(s_if_cut, SLOT(dst), INT(jcid), first,
                                 is_and ? re : first, is_and ? first : re, (V)(uintptr_t)fn));
      return SLOT(dst);
    }
    return anf_bind(fn, A, is_and ? plist4(s_if, first, re, first) : plist4(s_if, first, first, re), 0);
  }

  if (h == s_do || h == s_do_raw) {
    V items = TAIL(e);
    if (items == EMPTY) return deliver_anf(fn, A, NIL, dest, 0);
    int saved_n = s->n;
    int need_scope = (h == s_do) && (dest != RETURN) && (TAIL(items) != EMPTY) && expr_allocs_a(e);
    int sc_s1 = -1, sc_s2 = -1;
    if (need_scope) {
      fn->needs_swap = 1;
      sc_s1 = fn_new_slot(fn, s_scope_o); /* the name says: a raw address, not a value */
      sc_s2 = (dest == ON_A) ? fn_new_slot(fn, s_scope_o) : -1;
      plist_add(&A->binds, plist4(s_scope_o, INT(dest == ON_A), SLOT(sc_s1), INT(sc_s2)));
    }
    V res = lower_stmts(s, A, items, need_scope ? ON_B : dest);
    s->n = saved_n;
    if (need_scope) return anf_bind(fn, A, plist5(s_scope_c, INT(dest == ON_A), res, SLOT(sc_s1), INT(sc_s2)), 0);
    return res;
  }

  if (h == s_let && list_len(e) == 2) {
    /* Unified block `{ ... }` == `(= (do ...))`: if the final statement is a binding
     * (or splice, or a trailing anonymous closure in a block with other bindings)
     * the block's value is the namespace closure of its bindings; otherwise it is
     * an ordinary do-block delivering the last statement's value. */
    V raw_body = SECOND(e);
    V raw_items = (IS(raw_body, PAIR) && HEAD(raw_body) == s_do) ? TAIL(raw_body) : plist1(raw_body);
    V last_raw = EMPTY; int prior_binding = 0;
    for (V l = raw_items; l != EMPTY; l = TAIL(l)) {
      if (TAIL(l) == EMPTY) { last_raw = HEAD(l); break; }
      if (block_stmt_kind(HEAD(l), s)) prior_binding = 1;
    }
    int last_kind = last_raw != EMPTY ? block_stmt_kind(last_raw, s) : 0;
    if (!(last_kind == 1 || (last_kind == 2 && prior_binding)))
      return lower_anf(s, A, raw_body, dest);
    V body = expand_form(s, SECOND(e));
    V items = (IS(body, PAIR) && HEAD(body) == s_do) ? TAIL(body) : plist1(body);

    /* `..name` / `.. expr` splice inside `let { ... }`: merge segments in order with `..`
     * (later fields lexically shadow earlier ones on lookup). */
    {
      int has_splice = 0;
      for (V l = items; l != EMPTY; l = TAIL(l)) {
        V raw = HEAD(l);
        if (IS(raw, SYM)) {
          const char *t = S_SYM(raw)->text;
          if (LEN(raw) > 2 && t[0] == '.' && t[1] == '.') { has_splice = 1; break; }
        } else if (IS(raw, PAIR) && HEAD(raw) == s_cat && list_len(raw) == 2) { has_splice = 1; break; }
      }
      if (has_splice) {
        V ops[256]; int nops = 0;
        List run = { EMPTY, EMPTY }; int has_run = 0;
        for (V l = items; l != EMPTY; l = TAIL(l)) {
          V raw = HEAD(l), sp = 0;
          if (IS(raw, SYM)) {
            const char *t = S_SYM(raw)->text;
            if (LEN(raw) > 2 && t[0] == '.' && t[1] == '.') sp = intern(t + 2, LEN(raw) - 2);
          } else if (IS(raw, PAIR) && HEAD(raw) == s_cat && list_len(raw) == 2) sp = SECOND(raw);
          if (sp) {
            if (has_run) {
              V seg = plist2(s_let, pcons(s_do, run.first));
              if (LEN(e)) seg = with_line(seg, (int)LEN(e));
              if (nops == 256) FAIL("too many splices in a `{ ... }` block");
              ops[nops++] = seg;
              run.first = run.last = EMPTY; has_run = 0;
            }
            if (nops == 256) FAIL("too many splices in a `{ ... }` block");
            ops[nops++] = sp;
          } else {
            if (IS(raw, PAIR) && is_anon_let_expr(raw))
              FAIL("cannot combine a `..` splice with a callable `(args) = ...` in a `{ ... }` block");
            plist_add(&run, raw); has_run = 1;
          }
        }
        if (has_run) {
          V seg = plist2(s_let, pcons(s_do, run.first));
          if (LEN(e)) seg = with_line(seg, (int)LEN(e));
          if (nops == 256) FAIL("too many splices in a `{ ... }` block");
          ops[nops++] = seg;
        }
        V acc = ops[0];
        for (int i = 1; i < nops; i++) acc = plist3(s_cat, acc, ops[i]);
        return lower_anf(s, A, acc, dest);
      }
    }
    int sub_d = (dest == ON_A) ? ON_A : ON_B;
    int saved_n = s->n, nexp = 0;
    V exp_names[256], exp_atoms[256], call_fn_form = 0;
    uint16_t exp_fids[256];

    for (V l = items; l != EMPTY; l = TAIL(l)) {
      V st = let_self_sugar(expand_form(s, HEAD(l)));
      int last = (TAIL(l) == EMPTY);
      V sh = IS(st, PAIR) ? HEAD(st) : 0;
      if (sh && LEN(st)) g_vm.line = (int)LEN(st);
      if (last && sh == s_let && list_len(st) >= 3 && is_list(SECOND(st))) {
        call_fn_form = st;
        continue;
      }
      int lk = classify_let_stmt(st, last);
      if (lk == ST_LET_VAL || lk == ST_LET_FN) {
        V nm, ps, bd;
        if (lk == ST_LET_VAL) nm = check_name(SECOND(st));
        else split_fn_form(st, &nm, &ps, &bd);
        if (g_spans && is_dot_name(HEAD(l))) g_form_stack[g_form_depth++] = l;
        if (lk == ST_LET_FN) g_naming_cell = TAIL(st);
        V val = lower_anf(s, A, lk == ST_LET_VAL ? let_val_rhs(st) : st, sub_d);
        if (g_spans && is_dot_name(HEAD(l))) g_form_depth--;
        uint16_t fid = (IS(val, PAIR) && HEAD(val) == s_quote && IS(SECOND(val), FN)) ? FN_OF(SECOND(val))->id : 0;
        if (!fid && IS_SLOT(val)) {
          for (V b = A->binds.first; b != EMPTY; b = TAIL(b))
            if (HEAD(HEAD(b)) == val && IS(SECOND(HEAD(b)), PAIR) &&
                (HEAD(SECOND(HEAD(b))) == s_clos || HEAD(SECOND(HEAD(b))) == s_clos_b))
              fid = (uint16_t)NUM(SECOND(SECOND(HEAD(b))));
        }
        int sl = IS_SLOT(val) ? SLOT_ID(val) : SLOT_ID(anf_bind(fn, A, val, nm));
        if (!fn->slot_names[sl]) fn->slot_names[sl] = nm;
        ascope_declare(s, nm, sl, quoted_macro_of(val), is_dot_name(HEAD(l)) ? l : TAIL(st));
        exp_names[nexp] = nm; exp_atoms[nexp] = SLOT(sl); exp_fids[nexp++] = fid;
      } else if (st != NIL || items != plist1(body)) {
        if (sh == s_defer) FAIL("'defer' cannot be used inside a namespace '{ ... }' block");
        if (body != plist2(s_do, EMPTY) && items != EMPTY) lower_anf(s, A, st, ON_A);
      }
    }

    if (call_fn_form) {
      V nm_u, ps, bd, caps[256]; int ncaps = 0;
      split_fn_form(call_fn_form, &nm_u, &ps, &bd);
      Fn *cfn = compile_fn_seeded(s, 0, ps, bd, exp_names, exp_fids, nexp, caps, &ncaps);
      if (ncaps == 0) { s->n = saved_n; return deliver_anf(fn, A, wrap_const(cfn->closure_perm), dest, 0); }
      if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
      List cl = { EMPTY, EMPTY };
      plist_add(&cl, sub_d == ON_A ? s_clos : s_clos_b);
      plist_add(&cl, INT(cfn->id));
      for (int i = 0; i < nexp; i++) plist_add(&cl, exp_atoms[i]);
      for (int i = nexp; i < ncaps; i++) plist_add(&cl, lower_anf(s, A, caps[i], sub_d));
      s->n = saved_n;
      return deliver_anf(fn, A, anf_bind(fn, A, cl.first, 0), dest, 0);
    }

    s->n = saved_n;
    Fn *desc = make_ns_desc(exp_names, exp_fids, nexp);
    if (nexp == 0) return deliver_anf(fn, A, wrap_const(desc->closure_perm), dest, 0);
    if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
    List nl = { EMPTY, EMPTY };
    plist_add(&nl, sub_d == ON_A ? s_clos : s_clos_b);
    plist_add(&nl, INT(desc->id));
    for (int i = 0; i < nexp; i++) plist_add(&nl, exp_atoms[i]);
    return deliver_anf(fn, A, anf_bind(fn, A, nl.first, 0), dest, 0);
  }

  if (h == s_let) {
    if (h == s_let && list_len(e) >= 3 && !is_list(SECOND(e)) && (list_len(e) == 3 || !is_list(THIRD(e))))
      FAIL("'=' only works as a statement in a block");
    V nm, ps, bd, caps[256];
    int ncaps = 0;
    split_fn_form(e, &nm, &ps, &bd);
    Fn *cfn = compile_fn(s, nm, ps, bd, caps, &ncaps);
    if (ncaps == 0) return deliver_anf(fn, A, wrap_const(cfn->closure_perm), dest, 0);
    int sub_d = (dest == ON_A) ? ON_A : ON_B;
    if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
    List cl = { EMPTY, EMPTY };
    plist_add(&cl, sub_d == ON_A ? s_clos : s_clos_b);
    plist_add(&cl, INT(cfn->id));
    for (int i = 0; i < ncaps; i++) plist_add(&cl, lower_anf(s, A, caps[i], sub_d));
    return deliver_anf(fn, A, anf_bind(fn, A, cl.first, nm), dest, 0);
  }

  if (list_len(e) > 255) FAIL("too many items in one call or vector (at most 254)");

  /* Builtin primitive call, unless shadowed by a local or global of that name. What the sugar reads
   * as ([..] -> %vector, v[i] -> %at, o.x -> %get) is never shadowed: it always means the primitive. */
  int shadow_idx = 0; V shadow_mac = 0;
  int sugar = (h == s_sugar_vec || h == s_sugar_nth || h == s_sugar_get);
  if (IS(h, SYM) && S_SYM(h)->prim >= 0 && (sugar || (!resolve_ref(s, h, &shadow_idx, &shadow_mac) && !S_SYM(h)->cell))) {
    int p = S_SYM(h)->prim, k = g_prims[p].kind, na = list_len(e) - 1;
    V args = TAIL(e);
    const char *nm = g_prims[p].name;
    h = g_prim_sym[p];  /* sugar (%vector, %at, %get) lowers as the primitive itself */

    if (k == P_PROMOTE) {
      if (na != 1) FAIL("promote expects 1 argument(s), got %d", na);
      V v = lower_anf(s, A, HEAD(args), ON_A);
      int dst = fn_new_slot(fn, 0);
      int16_t cid = fn_add_cut(fn, NIL, (int16_t)dst);
      plist_add(&A->binds, plist5(s_promote, SLOT(dst), v, INT(cid), (V)(uintptr_t)fn));
      return deliver_anf(fn, A, SLOT(dst), dest, 1);
    }
    if (k == P_LIST) {
      int sub_d = (dest == ON_A) ? ON_A : ON_B;
      if (na == 0) return deliver_anf(fn, A, EMPTY, dest, 0);
      if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
      V items[256];
      if (na > 256) FAIL("too many items in list");
      int i = 0;
      for (V l = args; l != EMPTY; l = TAIL(l)) items[i++] = lower_anf(s, A, HEAD(l), sub_d);
      V acc = EMPTY;
      for (i = na - 1; i >= 0; i--)
        acc = anf_bind(fn, A, plist3(sub_d == ON_A ? s_cons : s_cons_b, items[i], acc), 0);
      return deliver_anf(fn, A, acc, dest, 0);
    }
    if (k == P_VEC) {
      if (na == 0) return deliver_anf(fn, A, EMPTY_VEC, dest, 0);
      int sub_d = (dest == ON_A) ? ON_A : ON_B;
      if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
      List vl = { EMPTY, EMPTY };
      plist_add(&vl, sub_d == ON_A ? s_vec : s_vec_b);
      for (V l = args; l != EMPTY; l = TAIL(l)) plist_add(&vl, lower_anf(s, A, HEAD(l), sub_d));
      return deliver_anf(fn, A, anf_bind(fn, A, vl.first, 0), dest, 0);
    }
    if (k == P_GROW) {
      if (na != 2) FAIL("grow expects 2 argument(s), got %d", na);
      int sub_d = (dest == ON_A) ? ON_A : ON_B;
      if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
      V a1 = lower_anf(s, A, HEAD(args), sub_d);
      V a2 = lower_anf(s, A, SECOND(args), sub_d);
      return deliver_anf(fn, A, anf_bind(fn, A, plist4(sub_d == ON_A ? s_grow : s_grow_b, a1, a2, INT(g_vm.line)), 0), dest, 0);
    }
    if (k == P_CONS) {
      if (na != 2) FAIL("cons expects 2 argument(s), got %d", na);
      int sub_d = (dest == ON_A) ? ON_A : ON_B;
      if (sub_d == ON_A) fn->can_alloc = fn->needs_swap = 1;
      V a1 = lower_anf(s, A, HEAD(args), sub_d);
      V a2 = lower_anf(s, A, SECOND(args), sub_d);
      V op = (sub_d == ON_A) ? s_cons_chk : s_cons_chk_b;
      return deliver_anf(fn, A, anf_bind(fn, A, plist4(op, a1, a2, INT(g_vm.line)), 0), dest, 0);
    }
    if (k == P_FOLD) {
      int flt_op = (*nm == '+' || *nm == '-' || *nm == '*' || *nm == '/');
      if (flt_op) fn->can_alloc = fn->needs_swap = 1;
      if (na < 2) {
        if (!na && *nm != '+' && *nm != '*') FAIL("%s needs at least one number", nm);
        if (!na) return deliver_anf(fn, A, INT(*nm == '*'), dest, 0);
        V x = lower_anf(s, A, HEAD(args), ON_A);
        if (*nm == '-') {
          V r = anf_bind(fn, A, plist3(s_neg, INT(g_vm.line), x), 0);
          return deliver_anf(fn, A, r, dest, 1);
        }
        return deliver_anf(fn, A, x, dest, 1);
      }
      V acc = lower_anf(s, A, HEAD(args), ON_A);
      for (V l = TAIL(args); l != EMPTY; l = TAIL(l)) {
        V rhs = lower_anf(s, A, HEAD(l), ON_A);
        acc = anf_bind(fn, A, plist4(h, acc, rhs, INT(g_vm.line)), 0);
      }
      return deliver_anf(fn, A, acc, dest, flt_op);
    }
    /* P_MANY or P_PLAIN */
    if (k == P_PLAIN && na != g_prims[p].args) FAIL("%s expects %d argument(s), got %d", nm, g_prims[p].args, na);
    uint8_t fl = g_prims[p].flags;
    if (fl & PF_OPAQUE) fn->is_opaque = 1;
    if (fl & PF_ALLOC)  fn->can_alloc = fn->needs_swap = 1;
    List pl = { EMPTY, EMPTY };
    plist_add(&pl, h); plist_add(&pl, INT(g_vm.line));
    for (V l = args; l != EMPTY; l = TAIL(l)) plist_add(&pl, lower_anf(s, A, HEAD(l), ON_A));
    return deliver_anf(fn, A, anf_bind(fn, A, pl.first, 0), dest, (fl & PF_MAY_A) != 0);
  }

  if (IS(h, SYM) && h == s_apply_many) {
    int p = (int)NUM(SECOND(e));
    V xs = lower_anf(s, A, THIRD(e), ON_A);
    return deliver_anf(fn, A, anf_bind(fn, A, plist4(h, INT(p), xs, INT(g_vm.line)), 0), dest, 1);
  }

  /* General function / closure call */
  V callee = lower_anf(s, A, h, ON_A);
  List al = { EMPTY, EMPTY };
  for (V l = TAIL(e); l != EMPTY; l = TAIL(l)) plist_add(&al, lower_anf(s, A, HEAD(l), ON_A));
  if (dest == RETURN)
    return anf_flush(A, plist5(s_tail, INT(0), callee, al.first, INT(g_vm.line)));
  fn->can_alloc = fn->needs_swap = 1;
  int dst = fn_new_slot(fn, 0);
  int16_t cid = fn_add_cut(fn, NIL, (int16_t)dst);
  plist_add(&A->binds, PLIST(s_let_call, SLOT(dst), INT(dest == ON_A), INT(cid), callee, al.first, (V)(uintptr_t)fn));
  return SLOT(dst);
}

/* Lexical tree liveness: `s` is live entering `e` iff `SLOT(s)` occurs free in `e`! */
static void scan_free_slots(const Fn *fn, V e, uint8_t *used, uint8_t *bound) {
  if (IS_SLOT(e)) { int id = SLOT_ID(e); if (!bound[id]) used[id] = 1; return; }
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return;
  V h = HEAD(e);
  if (h == s_let) {
    scan_free_slots(fn, THIRD(e), used, bound);
    int dst = SLOT_ID(SECOND(e));
    uint8_t prev = bound[dst]; bound[dst] = 1;
    scan_free_slots(fn, FOURTH(e), used, bound);
    bound[dst] = prev;
    return;
  }
  if (h == s_let_call) {
    scan_free_slots(fn, list_at(e, 4), used, bound);
    for (V l = list_at(e, 5); l != EMPTY; l = TAIL(l)) scan_free_slots(fn, HEAD(l), used, bound);
    int dst = SLOT_ID(SECOND(e));
    uint8_t prev = bound[dst]; bound[dst] = 1;
    scan_free_slots(fn, list_at(e, 6), used, bound);
    bound[dst] = prev;
    return;
  }
  if (h == s_promote) {
    scan_free_slots(fn, THIRD(e), used, bound);
    int dst = SLOT_ID(SECOND(e));
    uint8_t prev = bound[dst]; bound[dst] = 1;
    scan_free_slots(fn, list_at(e, 4), used, bound);
    bound[dst] = prev;
    return;
  }
  if (h == s_scope_o) {
    int s1 = SLOT_ID(THIRD(e)), s2 = (int)NUM(FOURTH(e));
    uint8_t p1 = bound[s1], p2 = (s2 >= 0) ? bound[s2] : 0;
    bound[s1] = 1; if (s2 >= 0) bound[s2] = 1;
    scan_free_slots(fn, list_at(e, 4), used, bound);
    bound[s1] = p1; if (s2 >= 0) bound[s2] = p2;
    return;
  }
  if (h == s_scope_c) {
    scan_free_slots(fn, THIRD(e), used, bound);
    scan_free_slots(fn, FOURTH(e), used, bound);
    int s2 = (int)NUM(list_at(e, 4));
    if (s2 >= 0 && !bound[s2]) used[s2] = 1;
    return;
  }
  if (h == s_jump) {
    scan_free_slots(fn, THIRD(e), used, bound);
    int16_t jc = (int16_t)NUM(SECOND(e));
    Cut *jp = &fn->cuts[jc];
    if (!jp->free) {
      uint8_t *nb = calloc((size_t)(fn->nslots + 1), 1);
      jp->free = calloc((size_t)(fn->nslots + 1), 1);
      scan_free_slots(fn, jp->node, jp->free, nb);
      free(nb);
    }
    for (int i = 0; i < fn->nslots; i++) if (jp->free[i] && i != jp->ret_dst && !bound[i]) used[i] = 1;
    return;
  }
  for (V l = IS(HEAD(e), SYM) ? TAIL(e) : e; l != EMPTY; l = TAIL(l)) scan_free_slots(fn, HEAD(l), used, bound);
}

static void compute_fn_cuts(Fn *fn) {
  int ns = fn->nslots;
  uint8_t *used = calloc((size_t)(ns + 1), 1), *bound = calloc((size_t)(ns + 1), 1);
  for (int16_t c = 0; c < fn->ncuts; c++) {
    Cut *cp = &fn->cuts[c];
    memset(used, 0, (size_t)ns); memset(bound, 0, (size_t)ns);
    scan_free_slots(fn, cp->node, used, bound);
    if (!cp->free) {
      cp->free = calloc((size_t)(ns + 1), 1);
      if (ns > 0) memcpy(cp->free, used, (size_t)ns);
    }
    cp->live = malloc((size_t)(ns + 1) * sizeof(int16_t));
    int16_t cnt = 0;
    if (c == 0) {
      int np = fn->arity + fn->rest;
      for (int i = 0; i < np; i++) cp->live[cnt++] = (int16_t)i;
      if (used[fn->self_slot]) cp->live[cnt++] = (int16_t)fn->self_slot;
    } else {
      for (int i = 0; i < ns; i++) if (used[i] || i == cp->ret_dst) cp->live[cnt++] = (int16_t)i;
    }
    cp->n_live = cnt;
  }
  free(used); free(bound);
}

static int is_quote_param(V hp, V *out_sym) {
  if (IS(hp, PAIR) && HEAD(hp) == s_quote && list_len(hp) == 2) {
    *out_sym = check_name(SECOND(hp));
    return 1;
  }
  return 0;
}

static Fn *compile_fn_seeded(AScope *up, V name, V params, V body,
                             const V *seed_names, const uint16_t *seed_fids, int nseed,
                             V *out_caps, int *out_ncaps) {
  Fn *fn = calloc(1, sizeof(Fn));
  if (UNLIKELY(g_checking) && up && up->fn) {
    Fn *outer = up->fn;
    outer->inner = realloc(outer->inner, (size_t)(outer->ninner + 1) * sizeof *outer->inner);
    outer->inner[outer->ninner++] = fn;
  }
  register_fn(fn);
  fn->name = name; fn->params = params;
  fn->file = g_vm.number_lines ? g_vm.file : "?";
  fn->line = g_vm.number_lines ? g_vm.line : 0;

  int n_quoted = 0, n_eval = 0;
  for (V p = params; p != EMPTY; p = TAIL(p)) {
    V dm;
    if (HEAD(p) == s_amp) {
      if (list_len(p) != 2) FAIL("'&' must be followed by one last name");
      if (is_quote_param(SECOND(p), &dm)) n_quoted++; else n_eval++;
      break;
    }
    if (is_quote_param(HEAD(p), &dm)) n_quoted++; else n_eval++;
  }
  if (n_quoted && n_eval) FAIL("cannot mix quoted and evaluated parameters in = or fn");
  if (n_quoted) fn->is_macro = 1;

  AScope sc; memset(&sc, 0, sizeof sc);
  sc.up = up; sc.fn = fn; sc.self = name;
  if (g_spans && g_naming_cell) {  /* self references point at the definition's name */
    if (!g_fn_cells) g_fn_cells = calloc(MAX_FNS, sizeof *g_fn_cells);
    g_fn_cells[fn->id] = g_naming_cell; g_naming_cell = 0;
  }
  if (nseed > 0) {
    memcpy(sc.caps, seed_names, (size_t)nseed * sizeof(V));
    sc.ncaps = nseed;
  }
  List tchecks = { EMPTY, EMPTY };
  for (V p = params; p != EMPTY; p = TAIL(p)) {
    if (HEAD(p) == s_amp) {
      fn->rest = 1; fn->is_opaque = 1;
      V rn;
      if (fn->is_macro) is_quote_param(SECOND(p), &rn);
      else rn = check_name(SECOND(p));
      sc.decls[sc.n] = g_spans ? new_decl(TAIL(p)) : -1;
      sc.names[sc.n] = rn; sc.slots[sc.n++] = fn_new_slot(fn, rn);
      break;
    }
    V hp = HEAD(p), pn;
    if (fn->is_macro) {
      is_quote_param(hp, &pn);
    } else if (IS(hp, PAIR)) {
      int hl = list_len(hp);
      if (hl < 2) FAIL("expected Type(param), got %s", shown(hp));
      pn = check_name(list_at(hp, hl - 1));
      V texpr = (hl == 2) ? HEAD(hp) : NIL;
      if (hl > 2) {
        List tl = { EMPTY, EMPTY };
        for (int k = 0; k < hl - 1; k++) plist_add(&tl, list_at(hp, k));
        texpr = tl.first;
      }
      plist_add(&tchecks, with_line(plist3(s_let, pn, with_line(plist3(s_the, texpr, pn), fn->line)), fn->line));
    } else {
      pn = check_name(hp);
    }
    if (g_spans) {  /* the parameter's own cell: x, or the x inside T(x) / quote(x) */
      V pc = p;
      if (IS(hp, PAIR)) for (pc = hp; TAIL(pc) != EMPTY; pc = TAIL(pc)) {}
      sc.decls[sc.n] = new_decl(pc);
      NameFact *pf = fact_get(pc); if (pf) pf->kind = NAME_PARAMETER;
    } else sc.decls[sc.n] = -1;
    sc.names[sc.n] = pn; sc.slots[sc.n++] = fn_new_slot(fn, pn);
    fn->arity++;
  }
  if (tchecks.first != EMPTY) {
    plist_add(&tchecks, body);
    body = with_line(pcons(s_do_raw, tchecks.first), fn->line);
  }
  fn->exact = fn->rest ? -1 : fn->arity;
  fn->self_slot = sc.self_slot = fn_new_slot(fn, name);
  fn_add_cut(fn, NIL, -1);
  if (!up && nseed == 0) {
    V *cl = perm_alloc(2);
    cl[0] = HDR(FN, 0); cl[1] = (V)(uintptr_t)fn;
    fn->closure_perm = (V)(uintptr_t)cl;
  }

  Anf A = { {EMPTY, EMPTY} };
  V rv = lower_anf(&sc, &A, body, RETURN);
  if (fn->is_macro && sc.ncaps > 0)
    FAIL("syntax closure '%s' cannot capture runtime local variables", name ? S_SYM(name)->text : "=");
  fn->body = fn->cuts[0].node = anf_flush(&A, rv);
  fn->ncaps = sc.ncaps;
  if (seed_names) set_fn_shape(fn, seed_names, seed_fids, nseed);
  else set_fn_shape(fn, sc.caps, 0, sc.ncaps);
  if (out_caps) memcpy(out_caps, sc.caps, (size_t)sc.ncaps * sizeof(V));
  if (out_ncaps) *out_ncaps = sc.ncaps;
  if (!fn->closure_perm && sc.ncaps == 0) {
    V *cl = perm_alloc(2);
    cl[0] = HDR(FN, 0); cl[1] = (V)(uintptr_t)fn;
    fn->closure_perm = (V)(uintptr_t)cl;
  }
  compute_fn_cuts(fn);
  return fn;
}

static Fn *compile_fn(AScope *up, V name, V params, V body, V *out_caps, int *out_ncaps) {
  return compile_fn_seeded(up, name, params, body, 0, 0, 0, out_caps, out_ncaps);
}

static V make_closed_fn(V name, V params, V body) {
  return compile_fn(0, name, params, body, 0, 0)->closure_perm;
}

static int parse_ffi_type(V sym_v, int allow_void) {
  if (!IS(sym_v, SYM)) return -1;
  const char *t = S_SYM(sym_v)->text;
  if (allow_void && !strcmp(t, "void")) return FFI_VOID;
  if (!strcmp(t, "i32"))  return FFI_I32;
  if (!strcmp(t, "i64"))  return FFI_I64;
  if (!strcmp(t, "f64"))  return FFI_F64;
  if (!strcmp(t, "cstr")) return FFI_CSTR;
  if (!strcmp(t, "ptr"))  return FFI_PTR;
  return -1;
}

static V compile_ffi_fn(V name_str, FfiSig sig, const char *file, int ln) {
  V fn_name = intern(TEXT(name_str), LEN(name_str));
  mu_lock(&g_compile_mu);
  uint16_t next_id = atomic_load_explicit(&g_nfns, memory_order_relaxed) + 1;
  if (next_id >= MAX_FNS) { mu_unlock(&g_compile_mu); FAIL("too many functions"); }
  Fn *fn = calloc(1, sizeof(Fn));
  fn->id = next_id;
  fn->name = fn_name;
  fn->file = file ? file : "?"; fn->line = ln;
  fn->arity = sig.nargs; fn->exact = sig.nargs; fn->rest = 0;
  fn->ffi = malloc(sizeof(FfiSig)); *fn->ffi = sig;
  for (int i = 0; i < sig.nargs; i++) fn_new_slot(fn, 0);
  fn->self_slot = fn_new_slot(fn, fn->name);
  int alloc_ret = (sig.ret == FFI_CSTR || sig.ret == FFI_PTR || sig.ret == FFI_F64);
  fn->can_alloc = fn->needs_swap = (uint8_t)alloc_ret;

  /* Allocate `fn->body` and `closure_perm` in shared perm so `fn` outlives any calling actor slot */
  size_t need_w = 3 * (size_t)sig.nargs + (alloc_ret ? 47 : 29);
  mu_lock(&g_sym_mu);
  V *sh = alloc_shared_perm(need_w);
  mu_unlock(&g_sym_mu);
  V *saved_p = g_vm.perm, *saved_lim = g_vm.perm_limit;
  g_vm.perm = sh; g_vm.perm_limit = sh + need_w;

  List call = { EMPTY, EMPTY };
  plist_add(&call, s_ffi); plist_add(&call, INT(fn->id));
  for (int i = 0; i < sig.nargs; i++) plist_add(&call, SLOT(i));
  int rs = fn_new_slot(fn, 0);
  if (alloc_ret) {
    int ps = fn_new_slot(fn, 0);
    fn->body = plist4(s_let, SLOT(rs), call.first,
                      plist4(s_let, SLOT(ps), plist2(s_p_ab, SLOT(rs)),
                             plist3(s_ret, INT(F_ANY), SLOT(ps))));
  } else {
    fn->body = plist4(s_let, SLOT(rs), call.first, plist3(s_ret, INT(F_ANY), SLOT(rs)));
  }
  V *cl = perm_alloc(2);
  g_vm.perm = saved_p; g_vm.perm_limit = saved_lim;

  fn_add_cut(fn, fn->body, -1);
  compute_fn_cuts(fn);
  cl[0] = HDR(FN, 0); cl[1] = (V)(uintptr_t)fn;
  fn->closure_perm = (V)(uintptr_t)cl;
  fn->keys_list_perm = EMPTY;
  g_fns[next_id] = fn;
  atomic_store_explicit(&g_nfns, next_id, memory_order_release);
  mu_unlock(&g_compile_mu);
  return fn->closure_perm;
}

static V rt_ffi_call(const Fn *cfn, const V *av, const char *f, int ln, V *fp) {
  const FfiSig *sig = cfn->ffi;
  const char *who = cfn->name ? S_SYM(cfn->name)->text : "c_fn";
  if (UNLIKELY(g_effects_forbidden)) BAD("%s: a C call, while compiling", who);
  uint64_t g[6] = {0}; double d[8] = {0};
  int gi = 0, di = 0;
  for (int i = 0; i < sig->nargs; i++) {
    V v = av[i];
    switch (sig->args[i]) {
      case FFI_I32: case FFI_I64:
        NEED(IS_INT(v), "%s expects an integer for arg %d, got %s", who, i + 1, shown(v));
        g[gi++] = (uint64_t)NUM(v);
        break;
      case FFI_F64:
        NEED(IS(v, FLT), "%s expects float for arg %d, got %s", who, i + 1, shown(v));
        d[di++] = flt_val(v);
        break;
      case FFI_CSTR:
        if (v == NIL) g[gi++] = 0;
        else if (IS(v, STR)) g[gi++] = (uint64_t)(uintptr_t)TEXT(v);
        else BAD("%s expects string or nil for arg %d, got %s", who, i + 1, shown(v));
        break;
      case FFI_PTR:
        if (v == NIL) g[gi++] = 0;
        else if (IS(v, PTR)) g[gi++] = (uint64_t)(uintptr_t)ptr_val(v);
        else if (IS_VEC(v) && vec_sub(v) != VEC_ANY)
          g[gi++] = VEC_LEN(v) ? (uint64_t)(uintptr_t)(VEC_PTR(v) + 1) : 0;
        else BAD("%s expects ptr, packed vector, or nil for arg %d, got %s", who, i + 1, shown(v));
        break;
    }
  }
  if (sig->ret == FFI_F64 && sig->nargs == 1 && sig->args[0] == FFI_F64)
    return flt_a(((double (*)(double))(uintptr_t)sig->addr)(d[0]));
  if (sig->ret == FFI_F64 && sig->nargs == 2 && sig->args[0] == FFI_F64 && sig->args[1] == FFI_F64)
    return flt_a(((double (*)(double, double))(uintptr_t)sig->addr)(d[0], d[1]));
  if ((sig->ret == FFI_I32 || sig->ret == FFI_I64) && sig->nargs == 1 &&
      (sig->args[0] == FFI_I32 || sig->args[0] == FFI_I64)) {
    if (sig->ret == FFI_I32) return INT((int64_t)((int32_t (*)(int64_t))(uintptr_t)sig->addr)((int64_t)g[0]));
    return INT(((int64_t (*)(int64_t))(uintptr_t)sig->addr)((int64_t)g[0]));
  }
  if ((sig->ret == FFI_I32 || sig->ret == FFI_I64) && sig->nargs == 2 &&
      (sig->args[0] == FFI_I32 || sig->args[0] == FFI_I64) &&
      (sig->args[1] == FFI_I32 || sig->args[1] == FFI_I64)) {
    if (sig->ret == FFI_I32) return INT((int64_t)((int32_t (*)(int64_t, int64_t))(uintptr_t)sig->addr)((int64_t)g[0], (int64_t)g[1]));
    return INT(((int64_t (*)(int64_t, int64_t))(uintptr_t)sig->addr)((int64_t)g[0], (int64_t)g[1]));
  }
  if (sig->ret == FFI_F64) {
    typedef double (*FnD)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                          double, double, double, double, double, double, double, double);
    double r = ((FnD)(uintptr_t)sig->addr)(g[0], g[1], g[2], g[3], g[4], g[5],
                                           d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    return flt_a(r);
  }
  typedef uint64_t (*FnI)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                          double, double, double, double, double, double, double, double);
  uint64_t r = ((FnI)(uintptr_t)sig->addr)(g[0], g[1], g[2], g[3], g[4], g[5],
                                           d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
  switch (sig->ret) {
    case FFI_VOID: return NIL;
    case FFI_I32:  return INT((int64_t)(int32_t)r);
    case FFI_I64:  return INT((int64_t)r);
    case FFI_CSTR: return r ? str_a((const char *)(uintptr_t)r, strlen((const char *)(uintptr_t)r)) : NIL;
    case FFI_PTR:  return ptr_a((void *)(uintptr_t)r);
    default:       return NIL;
  }
}

#ifdef __wasm__
unsigned __int128 __multi3(unsigned __int128 a, unsigned __int128 b);
unsigned __int128 __multi3(unsigned __int128 a, unsigned __int128 b) {
  uint64_t al = (uint64_t)a, ah = (uint64_t)(a >> 64), bl = (uint64_t)b, bh = (uint64_t)(b >> 64);
  uint64_t a0 = al & 0xffffffffULL, a1 = al >> 32, b0 = bl & 0xffffffffULL, b1 = bl >> 32;
  uint64_t p0 = a0 * b0, p1 = a0 * b1, p2 = a1 * b0, p3 = a1 * b1;
  uint64_t mid = (p0 >> 32) + (p1 & 0xffffffffULL) + (p2 & 0xffffffffULL);
  uint64_t lo = (p0 & 0xffffffffULL) | (mid << 32);
  uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32) + al * bh + ah * bl;
  return ((unsigned __int128)hi << 64) | lo;
}
/* Signed 128-bit multiply with overflow flag (wasi-libc's clock_nanosleep needs it and this
 * toolchain ships no wasm compiler-rt). Works on magnitudes, from 64-bit limbs. */
__int128 __muloti4(__int128 a, __int128 b, int *overflow);
__int128 __muloti4(__int128 a, __int128 b, int *overflow) {
  int neg = (a < 0) != (b < 0);
  unsigned __int128 ua = a < 0 ? -(unsigned __int128)a : (unsigned __int128)a;
  unsigned __int128 ub = b < 0 ? -(unsigned __int128)b : (unsigned __int128)b;
  uint64_t a1 = (uint64_t)(ua >> 64), a0 = (uint64_t)ua, b1 = (uint64_t)(ub >> 64), b0 = (uint64_t)ub;
  unsigned __int128 lim = (unsigned __int128)1 << 127, r = (unsigned __int128)a0 * b0;
  *overflow = 0;
  if (a1 && b1) *overflow = 1;
  else {
    unsigned __int128 cross = (unsigned __int128)(a1 ? a1 : b1) * (a1 ? b0 : a0);
    unsigned __int128 sum = r + (cross << 64);
    if ((cross >> 64) || sum < r) *overflow = 1;
    r = sum;
  }
  if (!*overflow && (neg ? r > lim : r >= lim)) *overflow = 1;
  return neg ? (__int128)-r : (__int128)r;
}
#define W_GEN_I(nm, body) static uint64_t nm(uint64_t g0, uint64_t g1, uint64_t g2, uint64_t g3, uint64_t g4, uint64_t g5, \
  double d0, double d1, double d2, double d3, double d4, double d5, double d6, double d7) { \
  (void)g0;(void)g1;(void)g2;(void)g3;(void)g4;(void)g5;(void)d0;(void)d1;(void)d2;(void)d3;(void)d4;(void)d5;(void)d6;(void)d7; body }
#define W_GEN_D(nm, body) static double nm(uint64_t g0, uint64_t g1, uint64_t g2, uint64_t g3, uint64_t g4, uint64_t g5, \
  double d0, double d1, double d2, double d3, double d4, double d5, double d6, double d7) { \
  (void)g0;(void)g1;(void)g2;(void)g3;(void)g4;(void)g5;(void)d0;(void)d1;(void)d2;(void)d3;(void)d4;(void)d5;(void)d6;(void)d7; body }
static int32_t w_abs(int64_t x) { return x < 0 ? (int32_t)(-x) : (int32_t)x; }
W_GEN_D(w_fma,     return fma(d0, d1, d2);)
W_GEN_I(w_strlen,  return (uint64_t)strlen((const char *)(uintptr_t)g0);)
W_GEN_I(w_strncmp, return (uint64_t)(uint32_t)strncmp((const char *)(uintptr_t)g0, (const char *)(uintptr_t)g1, (size_t)g2);)
W_GEN_I(w_memcmp,  return (uint64_t)(uint32_t)memcmp((const void *)(uintptr_t)g0, (const void *)(uintptr_t)g1, (size_t)g2);)
W_GEN_I(w_memset,  return (uint64_t)(uintptr_t)memset((void *)(uintptr_t)g0, (int)g1, (size_t)g2);)
W_GEN_I(w_malloc,  return (uint64_t)(uintptr_t)malloc((size_t)g0);)
W_GEN_I(w_free,    free((void *)(uintptr_t)g0); return 0;)
W_GEN_I(w_getenv,  const char *r = getenv((const char *)(uintptr_t)g0); return (uint64_t)(uintptr_t)r;)
static void *wasm_dlsym(const char *nm) {
  static const struct { const char *k; void *f; } tbl[] = {
    {"sin", (void *)&sin}, {"cos", (void *)&cos}, {"tan", (void *)&tan}, {"sqrt", (void *)&sqrt},
    {"exp", (void *)&exp}, {"log", (void *)&log}, {"floor", (void *)&floor}, {"ceil", (void *)&ceil},
    {"fabs", (void *)&fabs}, {"pow", (void *)&pow}, {"atan2", (void *)&atan2}, {"fma", (void *)&w_fma},
    {"abs", (void *)&w_abs}, {"strlen", (void *)&w_strlen}, {"strncmp", (void *)&w_strncmp},
    {"memcmp", (void *)&w_memcmp}, {"memset", (void *)&w_memset},
    {"malloc", (void *)&w_malloc}, {"free", (void *)&w_free}, {"getenv", (void *)&w_getenv},
  };
  for (size_t i = 0; i < sizeof tbl / sizeof *tbl; i++) if (!strcmp(nm, tbl[i].k)) return tbl[i].f;
  return 0;
}
#endif
static int parse_vec_sub(V sym_v) {
  if (!IS(sym_v, SYM)) return -1;
  const char *t = S_SYM(sym_v)->text;
  if (!strcmp(t, "any")) return VEC_ANY;
  if (!strcmp(t, "f64")) return VEC_F64;
  if (!strcmp(t, "i64")) return VEC_I64;
  if (!strcmp(t, "i32")) return VEC_I32;
  if (!strcmp(t, "u8"))  return VEC_U8;
  return -1;
}

static void vec_write_elem(V *p, int sub, size_t idx, V item, const char *f, int ln, V *fp) {
  if (sub == VEC_ANY) { p[1 + idx] = item; return; }
  if (sub == VEC_F64) {
    NEED(IS(item, FLT), "f64 vector expects a float, got %s", shown(item));
    double d = flt_val(item); memcpy(p + 1 + idx, &d, 8); return;
  }
  NEED(IS_INT(item), "packed int vector expects an integer, got %s", shown(item));
  int64_t iv = NUM(item);
  if (sub == VEC_I64) { memcpy(p + 1 + idx, &iv, 8); return; }
  if (sub == VEC_I32) {
    if (iv < INT32_MIN || iv > INT32_MAX) BAD("i32 value out of range: %lld", (long long)iv);
    int32_t v32 = (int32_t)iv; memcpy((char *)(p + 1) + idx * 4, &v32, 4); return;
  }
  if (iv < 0 || iv > 255) BAD("u8 value out of range: %lld", (long long)iv);
  ((uint8_t *)(p + 1))[idx] = (uint8_t)iv;
}

static V rt_grow(V vec, V item, int on_b, V *fp) {
  size_t n = VEC_LEN(vec);
  int sub = vec_sub(vec);
  V **top = on_b ? &g_vm.b : &g_vm.a;
  size_t old_w = n ? vec_total_words(sub, n) : 0;
  size_t new_w = vec_total_words(sub, n + 1);
  if (sub != VEC_ANY) { /* validate item before mutating tip */
    V dummy[2]; vec_write_elem(dummy, sub, 0, item, g_vm.file, g_vm.line, fp);
  }
  if (n > 0) {
    V *p = VEC_PTR(vec);
    if (p[0] == HDR_EX(VEC, sub, n)) {
      size_t delta = new_w - old_w;
      if (p + old_w == *top) {
        if (delta) { *(*top)++ = 0; }
        p[0] = HDR_EX(VEC, sub, n + 1);
        vec_write_elem(p, sub, n, item, g_vm.file, g_vm.line, fp);
        return vec + (1ULL << 34);
      }
      if (!on_b && p + old_w == g_vm.b &&
          (sub != VEC_ANY || !fp || !in_scratch(item, g_vm.arena, P(fp[BASE]), g_vm.a))) {
        if (delta) { *g_vm.b++ = 0; }
        p[0] = HDR_EX(VEC, sub, n + 1);
        vec_write_elem(p, sub, n, item, g_vm.file, g_vm.line, fp);
        return vec + (1ULL << 34);
      }
    }
  }
  V *dst = *top;
  *top += new_w;
  dst[new_w - 1] = 0;
  dst[0] = HDR_EX(VEC, sub, n + 1);
  if (n > 0) memcpy(dst + 1, VEC_PTR(vec) + 1, (old_w - 1) * sizeof(V));
  vec_write_elem(dst, sub, n, item, g_vm.file, g_vm.line, fp);
  return MAKE_VEC(dst, n + 1);
}

static V rt_grow_f64(V vec, double d, int on_b, V *fp) {
  _Alignas(8) V fbox[2];
  return rt_grow(vec, vec_sub(vec) == VEC_F64 ? flt_at(fbox, d) : (on_b ? flt_b(d) : flt_a(d)), on_b, fp);
}

static V rt_actor_create(V init_fn, const char *f, int ln, V *fp);
static V rt_actor_become(V next_fn, const char *f, int ln, V *fp);
static V rt_await_actor(V act_v, const char *who, const char *f, int ln, V *fp);
static V rt_task_spawn(V thunk, const char *f, int ln, V *fp);
static V rt_actor_self(void);
static V rt_actor_send(V self_v, const V *args, int nargs, const char *f, int ln, V *fp);
static V rt_chan_create(const char *f, int ln, V *fp);
static V rt_chan_recv(V ch, const char *f, int ln, V *fp);
static V rt_select_prim(const V *a, int n, const char *f, int ln, V *fp);
static V rt_sleep_prim(V ms, const char *f, int ln, V *fp);
static V rt_pipe_prim(const char *f, int ln, V *fp);
static int fd_wait_fd(int os_fd, int want_write, const char *f, int ln, V *fp);

/* ------------------------------------------------------------- Unix / Plan 9 I/O layer: Fd table & byte streams */
#define MAKE_FILE(i) (((V)(i) << 4) | 4ULL)
static Fn *g_stat_desc;

static void io_clear(void) { g_vm.io_err[0] = 0; }

static void io_fail(const char *who, int errnum) {
  snprintf(g_vm.io_err, sizeof g_vm.io_err, "%s: %s", who, strerror(errnum ? errnum : errno));
}

static void io_fail_msg(const char *msg) {
  snprintf(g_vm.io_err, sizeof g_vm.io_err, "%s", msg);
}

static void fd_table_init(void) {
  if (g_vm.fds) return;
  g_vm.cap_fds = 8;
  g_vm.fds = calloc(g_vm.cap_fds, sizeof *g_vm.fds);
  g_vm.nfds = 3;
  static const int stdrw[3] = { 1, 2, 2 };
  for (int i = 0; i < 3; i++) {
    Fd *f = &g_vm.fds[i];
    f->in_use = 1; f->kind = FD_OS; f->os_fd = i; f->close_os = 0; f->rw = stdrw[i];
  }
  g_vm.io_err[0] = 0;
}

static V fd_alloc_slot(void) {
  fd_table_init();
  size_t i;
  for (i = 0; i < g_vm.nfds; i++) if (!g_vm.fds[i].in_use) break;
  if (i == g_vm.nfds) {
    if (g_vm.nfds >= g_vm.cap_fds) {
      size_t nc = g_vm.cap_fds ? g_vm.cap_fds * 2 : 8;
      g_vm.fds = realloc(g_vm.fds, nc * sizeof *g_vm.fds);
      memset(g_vm.fds + g_vm.cap_fds, 0, (nc - g_vm.cap_fds) * sizeof *g_vm.fds);
      g_vm.cap_fds = nc;
    }
    i = g_vm.nfds++;
  }
  Fd *f = &g_vm.fds[i];
  memset(f, 0, sizeof *f);
  f->in_use = 1; f->os_fd = -1;
  return MAKE_FILE(i);
}
static Fd *fd_snapshot(size_t *out_nfds, size_t *out_cap) {
  fd_table_init();
  errno = 0;
  static const int stdrw[3] = { 1, 2, 2 };
  int need = 0;
  for (size_t i = 0; i < g_vm.nfds; i++) {
    Fd *src = &g_vm.fds[i];
    if (!src->in_use) continue;
    if (i < 3 && src->kind == FD_OS && src->os_fd == (int)i && src->close_os == 0 && src->rw == stdrw[i] && !src->rbuf) continue;
    need = 1; break;
  }
  if (!need) { *out_nfds = 0; *out_cap = 0; return 0; }
  size_t n = g_vm.nfds, cap = n < 8 ? 8 : n;
  Fd *arr = calloc(cap, sizeof *arr);
  if (!arr) { errno = ENOMEM; return 0; }
  for (size_t i = 0; i < n; i++) {
    Fd *src = &g_vm.fds[i];
    if (!src->in_use) continue;
    Fd *dst = &arr[i];
    dst->in_use = 1; dst->kind = src->kind; dst->rw = src->rw; dst->os_fd = -1;
    if (src->kind == FD_OS && src->os_fd >= 0) {
#ifndef __wasm__  /* no dup() on WASI: there inline tasks share the fd and only its owner closes it */
      if (src->close_os) {
        int nd = dup(src->os_fd);
        if (nd < 0) { int e = errno; fd_close_all(arr, n); errno = e; return 0; }
        dst->os_fd = nd; dst->close_os = 1;
      } else
#endif
      { dst->os_fd = src->os_fd; dst->close_os = 0; }
    }
    if (src->rbuf && src->rcap) {
      dst->rbuf = malloc(src->rcap);
      if (!dst->rbuf) { int e = errno; fd_close_all(arr, n); errno = e; return 0; }
      dst->rcap = src->rcap; dst->rpos = src->rpos; dst->rlen = src->rlen;
      if (src->rlen) memcpy(dst->rbuf, src->rbuf, src->rlen);
    }
  }
  *out_nfds = n; *out_cap = cap;
  return arr;
}

static Fd *fd_slot_of(V v, const char *who, const char *file, int ln, V *fp) {
  if (!IS_FILE(v)) fail_at(file, ln, fp, "%s expects an open file, got %s", who, shown(v));
  fd_table_init();
  size_t i = v >> 4;
  if (i >= g_vm.nfds || !g_vm.fds[i].in_use) { io_fail_msg("bad file descriptor"); return 0; }
  return &g_vm.fds[i];
}

static void fd_free_buf(Fd *f) { free(f->rbuf); f->rbuf = 0; f->rcap = f->rpos = f->rlen = 0; }

static void fd_close_all(Fd *fds, size_t nfds) {
  if (!fds) return;
  for (size_t i = 0; i < nfds; i++) {
    Fd *f = &fds[i];
    if (!f->in_use) continue;
    if (f->kind == FD_OS && f->os_fd >= 0 && f->close_os) close(f->os_fd);
    fd_free_buf(f);
  }
  free(fds);
}

static ssize_t fd_read_once(Fd *fd, char *dst, size_t cap, const char *who) {
  size_t got = 0;
  if (fd->rpos < fd->rlen) {
    size_t take = fd->rlen - fd->rpos;
    if (take > cap) take = cap;
    memcpy(dst, fd->rbuf + fd->rpos, take);
    fd->rpos += take; got = take;
    if (got == cap) return (ssize_t)got;
  }
  int osfd = fd->kind == FD_CONS ? 0 : fd->os_fd;
  ssize_t r;
  do { r = read(osfd, dst + got, cap - got); } while (r < 0 && errno == EINTR);
  if (r < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return -2; io_fail(who, errno); return -1; }
  return (ssize_t)got + r;
}

static void io_buf_reserve(size_t need) {
  if (need + 1 <= g_vm.bcap) return;
  size_t c = g_vm.bcap ? g_vm.bcap : 4096;
  while (c <= need) c *= 2;
  g_vm.buf = realloc(g_vm.buf, c);
  g_vm.bcap = c;
}

static void parse_open_mode(V mode, int *flags_out, int *rw_out, const char *f, int ln, V *fp) {
  if (!IS(mode, STR) || !LEN(mode)) BAD("open expects a mode string (r, w, a, rw, w+, a+), got %s", shown(mode));
  size_t n = LEN(mode);
  const char *s = TEXT(mode);
  char m[8]; size_t j = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == 'b') continue;
    if (j + 1 >= sizeof m) BAD("open: invalid mode %s", shown(mode));
    m[j++] = s[i];
  }
  m[j] = 0;
  int fl = 0, rw = 0;
  if (!strcmp(m, "r"))       { fl = O_RDONLY; rw = 1; }
  else if (!strcmp(m, "w"))  { fl = O_WRONLY | O_CREAT | O_TRUNC; rw = 2; }
  else if (!strcmp(m, "a"))  { fl = O_WRONLY | O_CREAT | O_APPEND; rw = 2; }
  else if (!strcmp(m, "rw")) { fl = O_RDWR; rw = 3; }
  else if (!strcmp(m, "w+")) { fl = O_RDWR | O_CREAT | O_TRUNC; rw = 3; }
  else if (!strcmp(m, "a+")) { fl = O_RDWR | O_CREAT | O_APPEND; rw = 3; }
  else BAD("open: unknown mode %s (expected r, w, a, rw, w+, a+)", shown(mode));
#ifdef O_CLOEXEC
  fl |= O_CLOEXEC;
#endif
#ifdef O_NONBLOCK
  fl |= O_NONBLOCK;
#endif
  *flags_out = fl; *rw_out = rw;
}

static void parse_whence(V w, int *out, const char *f, int ln, V *fp) {
  const char *s = 0;
  if (IS(w, SYM)) s = S_SYM(w)->text;
  else if (IS(w, STR)) s = TEXT(w);
  if (s) {
    if (!strcmp(s, "set")) { *out = SEEK_SET; return; }
    if (!strcmp(s, "cur")) { *out = SEEK_CUR; return; }
    if (!strcmp(s, "end")) { *out = SEEK_END; return; }
  }
  BAD("seek expects whence set, cur, or end, got %s", shown(w));
}

static int cmp_str_ptr(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}


/* ------------------------------------------------------------- Runtime data reader & writer
 * `load_string`/`load_strings` parse the S-expression data syntax:
 *   datum := "(" datum* ")" | "[" datum* "]" | "string" | |symbol| | number | atom
 * `;` starts a line comment. `show` writes data back in the same syntax; strings are
 * quoted/escaped and symbols are |quoted| when they look numeric/reserved or contain
 * delimiters. read/show round-trip every data value (numbers, strings, symbols, lists,
 * vectors, nil/true/false) with no JSON layer needed.
 */
static int data_num_val(const char *s, size_t n, int *is_flt, int64_t *iv, double *dv) {
  if (n == 3 && !memcmp(s, "nan", 3))  { *is_flt = 1; *dv = 0.0 / 0.0; return 1; }
  if (n == 3 && !memcmp(s, "inf", 3))  { *is_flt = 1; *dv = 1.0 / 0.0; return 1; }
  if (n == 4 && !memcmp(s, "-inf", 4)) { *is_flt = 1; *dv = -1.0 / 0.0; return 1; }
  if (!n) return 0;
  size_t i = (s[0] == '-' && n > 1), digits = 0;
  while (i + digits < n && s[i + digits] >= '0' && s[i + digits] <= '9') digits++;
  if (!digits) return 0;
  if (i + digits == n) {
    int64_t x = 0;
    for (size_t k = i; k < n; k++)
      if (__builtin_mul_overflow(x, 10, &x) || __builtin_add_overflow(x, s[k] - '0', &x) || (x >> 62)) return 0;
    *is_flt = 0; *iv = s[0] == '-' ? -x : x;
    return 1;
  }
  if (s[i + digits] != '.' && s[i + digits] != 'e' && s[i + digits] != 'E') return 0;
  size_t j = i + digits;
  int ok = 1;
  if (s[j] == '.') {
    j++;
    size_t fd = 0;
    while (j + fd < n && s[j + fd] >= '0' && s[j + fd] <= '9') fd++;
    if (!fd) ok = 0;
    j += fd;
  }
  if (ok && j < n && (s[j] == 'e' || s[j] == 'E')) {
    j++;
    if (j < n && (s[j] == '+' || s[j] == '-')) j++;
    size_t ed = 0;
    while (j + ed < n && s[j + ed] >= '0' && s[j + ed] <= '9') ed++;
    if (!ed) ok = 0;
    j += ed;
  }
  if (ok && j == n && n < 120) {
    char fbuf[128], *ep = 0;
    memcpy(fbuf, s, n); fbuf[n] = 0;
    double d = strtod(fbuf, &ep);
    if (ep == fbuf + n) { *is_flt = 1; *dv = d; return 1; }
  }
  return 0;
}

static int data_sym_plain(const char *s, size_t n) {
  if (!n) return 0;
  if ((n == 3 && !memcmp(s, "nil", 3)) || (n == 4 && !memcmp(s, "true", 4)) || (n == 5 && !memcmp(s, "false", 5))) return 0;
  int isf = 0; int64_t iv = 0; double dv = 0;
  if (data_num_val(s, n, &isf, &iv, &dv)) return 0;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') return 0;
    if (c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == ';' || c == '|') return 0;
  }
  return 1;
}

static void show_data(V v, const char *f, int ln, V *fp) {
  char tmp[64];
  if (IS_INT(v)) { PUTS((snprintf(tmp, sizeof tmp, "%lld", (long long)NUM(v)), tmp)); return; }
  if (v == NIL) { PUTS("nil"); return; }
  if (v == TRUE) { PUTS("true"); return; }
  if (v == FALSE) { PUTS("false"); return; }
  if (v == EMPTY) { PUTS("()"); return; }
  if (IS_VEC(v)) {
    PUTS("[");
    int sub = vec_sub(v);
    for (size_t i = 0, n = VEC_LEN(v); i < n; i++) {
      if (i) PUTS(" ");
      _Alignas(8) V fb[2];
      show_data(vec_peek_elem(v, sub, i, fb), f, ln, fp);
    }
    PUTS("]");
    return;
  }
  NEED(IS_PTR(v), "show: cannot serialize %s", shown(v));
  int k = KIND(v);
  if (k == FLT) {
    double d = flt_val(v);
    if (d != d) { PUTS("nan"); return; }
    if (d == 1.0 / 0.0) { PUTS("inf"); return; }
    if (d == -1.0 / 0.0) { PUTS("-inf"); return; }
    int n = snprintf(tmp, sizeof tmp, "%.15g", d);
    if (n > 0 && !strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'E') && n + 2 < (int)sizeof tmp) {
      tmp[n++] = '.'; tmp[n++] = '0'; tmp[n] = 0;
    }
    buf_put(tmp, (size_t)n);
    return;
  }
  if (k == STR) {
    PUTS("\"");
    for (size_t i = 0; i < LEN(v); i++) {
      char c = TEXT(v)[i];
      if (c == '\n') PUTS("\\n");
      else if (c == '\t') PUTS("\\t");
      else if (c == '\r') PUTS("\\r");
      else { if (c == '"' || c == '\\') PUTS("\\"); buf_put(&c, 1); }
    }
    PUTS("\"");
    return;
  }
  if (k == SYM) {
    const char *s = S_SYM(v)->text; size_t n = LEN(v);
    if (data_sym_plain(s, n)) { buf_put(s, n); return; }
    PUTS("|");
    for (size_t i = 0; i < n; i++) {
      char c = s[i];
      if (c == '|' || c == '\\') PUTS("\\");
      buf_put(&c, 1);
    }
    PUTS("|");
    return;
  }
  if (k == PAIR) {
    PUTS("(");
    int first = 1;
    for (V l = v; l != EMPTY; l = TAIL(l)) {
      NEED(IS(l, PAIR), "show: cannot serialize improper list");
      if (!first) PUTS(" ");
      first = 0;
      show_data(HEAD(l), f, ln, fp);
    }
    PUTS(")");
    return;
  }
  BAD("show: cannot serialize %s", shown(v));
}

typedef struct { const char *base, *p, *end; } DReader;

static void dr_ws(DReader *r) {
  for (;;) {
    while (r->p < r->end && in_set(*r->p, " \t\n\r\f\v")) r->p++;
    if (r->p < r->end && *r->p == ';') { while (r->p < r->end && *r->p != '\n') r->p++; continue; }
    return;
  }
}

static V dr_datum(DReader *r, const char *f, int ln, V *fp);

static V dr_vector(DReader *r, const char *f, int ln, V *fp, size_t start) {
  V *items = 0; size_t n = 0, cap = 0;
  for (;;) {
    dr_ws(r);
    if (r->p >= r->end) { free(items); BAD("load_string: unclosed '[' at byte %zu", start); }
    if (*r->p == ']') { r->p++; break; }
    if (n == cap) {
      cap = cap ? 2 * cap : 8;
      items = realloc(items, cap * sizeof(V));
      NEED(items, "out of memory");
    }
    items[n++] = dr_datum(r, f, ln, fp);
  }
  V res = EMPTY_VEC;
  if (n) {
    V *p = perm_alloc(1 + n);
    p[0] = HDR(VEC, n);
    for (size_t i = 0; i < n; i++) p[1 + i] = items[i];
    res = MAKE_VEC(p, n);
  }
  free(items);
  return res;
}

static V dr_list(DReader *r, const char *f, int ln, V *fp, size_t start) {
  List l = { EMPTY, EMPTY };
  for (;;) {
    dr_ws(r);
    if (r->p >= r->end) BAD("load_string: unclosed '(' at byte %zu", start);
    if (*r->p == ')') { r->p++; break; }
    plist_add(&l, dr_datum(r, f, ln, fp));
  }
  return l.first;
}

static V dr_datum(DReader *r, const char *f, int ln, V *fp) {
  dr_ws(r);
  if (r->p >= r->end) BAD("load_string: unexpected end of input");
  char c = *r->p;
  size_t at = (size_t)(r->p - r->base);
  if (c == '(') { r->p++; return dr_list(r, f, ln, fp, at); }
  if (c == '[') { r->p++; return dr_vector(r, f, ln, fp, at); }
  if (c == ')' || c == ']') BAD("load_string: unexpected '%c' at byte %zu", c, at);
  if (c == '"') {
    g_vm.blen = 0;
    for (r->p++;; r->p++) {
      if (r->p >= r->end) BAD("load_string: unclosed string at byte %zu", at);
      char ch = *r->p;
      if (ch == '"') break;
      if (ch == '\\' && r->p + 1 < r->end) {
        const char *from = "ntr\"\\", *k = strchr(from, *++r->p);
        if (!k || !*k) BAD("load_string: unknown escape '\\%c'", *r->p);
        ch = "\n\t\r\"\\"[k - from];
      }
      buf_put(&ch, 1);
    }
    r->p++;
    return perm_str(buf_text(), g_vm.blen);
  }
  if (c == '|') {
    g_vm.blen = 0;
    for (r->p++;; r->p++) {
      if (r->p >= r->end) BAD("load_string: unclosed '|' symbol at byte %zu", at);
      char ch = *r->p;
      if (ch == '|') break;
      if (ch == '\\' && r->p + 1 < r->end) {
        char nx = *++r->p;
        if (nx != '|' && nx != '\\') BAD("load_string: unknown escape '\\%c' in symbol", nx);
        ch = nx;
      }
      buf_put(&ch, 1);
    }
    r->p++;
    NEED(g_vm.blen, "load_string: empty symbol name at byte %zu", at);
    return intern(buf_text(), g_vm.blen);
  }
  const char *s = r->p;
  while (r->p < r->end && !in_set(*r->p, " \t\n\r\f\v()[]\";|")) r->p++;
  size_t n = (size_t)(r->p - s);
  NEED(n, "load_string: unexpected character '%c' at byte %zu", c, at);
  int isf = 0; int64_t iv = 0; double dv = 0;
  if (data_num_val(s, n, &isf, &iv, &dv)) return isf ? perm_flt(dv) : INT(iv);
  if (n == 3 && !memcmp(s, "nil", 3)) return NIL;
  if (n == 4 && !memcmp(s, "true", 4)) return TRUE;
  if (n == 5 && !memcmp(s, "false", 5)) return FALSE;
  return intern(s, n);
}

static V rt_analyze(const V *a, const char *f, int ln, V *fp);

/* ---- small helpers that keep each primitive down to its own logic ---- */
/* The field `key` of namespace `ns`: `o.x`, `o[quote(x)]`, `o[k]` (the last binding wins). */
static V namespace_field(V ns, V key, const char *f, int ln, V *fp) {
  NEED(IS(key, SYM), "at: a namespace's fields have names, like o[quote(x)]; got %s", shown(key));
  NEED(IS(ns, FN), "can't take field '%s' of %s", S_SYM(key)->text, shown(ns));
  Fn *ofn = FN_OF(ns);
  for (int i = ofn->n_fields - 1; i >= 0; i--) if (ofn->env_names[i] == key) return UPVAL(ns, i);
  BAD("%s has no field '%s'", shown(ns), S_SYM(key)->text);
  return NIL;
}
/* Fresh `cnt`-element vector of kind `sub` on the a-stack; the caller fills in the data. */
static inline V *vec_new_a(int sub, size_t cnt) {
  size_t w = vec_total_words(sub, cnt);
  V *dst = g_vm.a; g_vm.a += w;
  dst[w - 1] = 0; dst[0] = HDR_EX(VEC, sub, cnt);
  return dst;
}
/* The text built up in g_vm.buf (by show_val, buf_put, ...), as an a-stack string. */
static inline V buf_str_a(void) { return str_a(buf_text(), g_vm.blen); }
/* A path argument: a string with no NUL byte inside, since it goes to the OS as a C string. */
static const char *want_path(V v, const char *who, const char *f, int ln, V *fp) {
  NEED(IS(v, STR), "%s expects a path string, got %s", who, shown(v));
  NEED(strlen(TEXT(v)) == LEN(v), "%s: path contains NUL byte", who);
  return TEXT(v);
}
/* A file argument opened for `rw` (1 = read, 2 = write, 0 = either). Clears err(); returns
 * NULL with err() set if the file is closed or was opened in the other mode. */
static Fd *want_fd(V v, const char *who, int rw, const char *f, int ln, V *fp) {
  io_clear();
  Fd *fd = fd_slot_of(v, who, f, ln, fp);
  if (fd && rw && !(fd->rw & rw)) {
    snprintf(g_vm.io_err, sizeof g_vm.io_err, "%s: file not open for %s", who, rw == 1 ? "reading" : "writing");
    return 0;
  }
  return fd;
}

static V rt_prim(V op, const V *a, int n, const char *f, int ln, V *fp) {
  const char *nm = S_SYM(op)->text;
  if (op == s_neg) {
    if (IS_INT(a[0])) return (V)(2ULL - (uint64_t)a[0]);
    if (IS(a[0], FLT)) return flt_a(-flt_val(a[0]));
    BAD("- expects a number, got %s", shown(a[0]));
  }
  int pr = S_SYM(op)->prim;
  if (UNLIKELY(g_effects_forbidden) && pr >= 0 && (g_prims[pr].flags & PF_EFFECT)) BAD("%s: an effect, while compiling", nm);
  switch (pr) {
    case PR_ADD: case PR_SUB: case PR_MUL: case PR_DIV_F:
      if (IS(a[0], FLT) && IS(a[1], FLT)) {
        double x = flt_val(a[0]), y = flt_val(a[1]);
        return flt_a(pr == PR_ADD ? x + y : pr == PR_SUB ? x - y : pr == PR_MUL ? x * y : x / y);
      }
      if (IS_INT(a[0]) && IS_INT(a[1])) {
        if (pr == PR_DIV_F) return flt_a((double)NUM(a[0]) / (double)NUM(a[1]));
        if (pr == PR_ADD)   return (V)((uint64_t)a[0] + (uint64_t)a[1] - 1ULL);
        if (pr == PR_SUB)   return (V)((uint64_t)a[0] - (uint64_t)a[1] + 1ULL);
        return (V)((uint64_t)((int64_t)a[0] >> 1) * ((uint64_t)a[1] - 1ULL) + 1ULL);
      }
      BAD("%s expects two integers or two floats, got %s and %s", nm, shown(a[0]), shown(a[1]));
    case PR_DIV: case PR_MOD: {
      if (!IS_INT(a[0]) || !IS_INT(a[1]))
        BAD("%s expects two integers, got %s and %s", nm, shown(a[0]), shown(a[1]));
      int64_t x = NUM(a[0]), y = NUM(a[1]), r = 0;
      NEED(y, "division by zero");
      if (pr == PR_DIV) r = (x == -(1LL<<62) && y == -1) ? -(1LL<<62) : (x / y - (x % y && (x < 0) != (y < 0)));
      else { r = x % y; if (r && (r < 0) != (y < 0)) r += y; }
      return INT(r);
    }
    case PR_FLOAT:
      if (IS(a[0], FLT)) return a[0];
      if (IS_INT(a[0]))  return flt_a((double)NUM(a[0]));
      BAD("float expects a number, got %s", shown(a[0]));
    case PR_INT:
      if (IS_INT(a[0])) return a[0];
      if (IS(a[0], FLT)) {
        double d = flt_val(a[0]);
        NEED(flt_fits_i63(d), "float out of integer range: %s", shown(a[0]));
        return INT((int64_t)d);
      }
      BAD("integer expects a number, got %s", shown(a[0]));
    case PR_SQRT:
      NEED(IS(a[0], FLT), "square_root expects a float, got %s", shown(a[0]));
      return flt_a(cl_sqrt(flt_val(a[0])));
    case PR_LT: case PR_LE: case PR_GT: case PR_GE: {
      if (IS(a[0], FLT) && IS(a[1], FLT)) {
        double x = flt_val(a[0]), y = flt_val(a[1]);
        return BOOL(pr == PR_LT ? x < y : pr == PR_LE ? x <= y : pr == PR_GT ? x > y : x >= y);
      }
      int c;
      if (IS_INT(a[0]) && IS_INT(a[1])) c = (NUM(a[0]) > NUM(a[1])) - (NUM(a[0]) < NUM(a[1]));
      else if (IS(a[0], STR) && IS(a[1], STR)) {
        size_t m = LEN(a[0]) < LEN(a[1]) ? LEN(a[0]) : LEN(a[1]);
        c = memcmp(TEXT(a[0]), TEXT(a[1]), m);
        if (!c) c = (LEN(a[0]) > LEN(a[1])) - (LEN(a[0]) < LEN(a[1]));
      } else BAD("%s expects two integers, two floats or two strings, got %s and %s", nm, shown(a[0]), shown(a[1]));
      return BOOL(pr == PR_LT ? c < 0 : pr == PR_LE ? c <= 0 : pr == PR_GT ? c > 0 : c >= 0);
    }
    case PR_EQ: return BOOL(equal_val(a[0], a[1]));
    case PR_NE: return BOOL(!equal_val(a[0], a[1]));
    case PR_NOT: return BOOL(!TRUTHY(a[0]));
    case PR_EMPTY_P:
      if (IS_VEC(a[0])) return BOOL(VEC_LEN(a[0]) == 0);
      if (IS(a[0], STR)) return BOOL(LEN(a[0]) == 0);
      NEED(is_list(a[0]), "empty? expects a list, vector or string, got %s", shown(a[0]));
      return BOOL(a[0] == EMPTY);
    case PR_HEAD:
      if (IS_VEC(a[0])) return VEC_LEN(a[0]) ? vec_read_elem(a[0], 0) : NIL;
      if (a[0] == EMPTY) return NIL;
      NEED(IS(a[0], PAIR), "head expects a list or vector, got %s", shown(a[0]));
      return HEAD(a[0]);
    case PR_TAIL:
      if (IS_VEC(a[0])) {
        int sub = vec_sub(a[0]);
        size_t vl = VEC_LEN(a[0]);
        if (vl <= 1) return EMPTY_VEC_SUB(sub);
        size_t cnt = vl - 1, esz = (size_t)vec_elem_sz(sub);
        V *dst = vec_new_a(sub, cnt);
        memcpy(dst + 1, (const char *)(VEC_PTR(a[0]) + 1) + esz, cnt * esz);
        return MAKE_VEC(dst, cnt);
      }
      if (a[0] == EMPTY) return EMPTY;
      NEED(IS(a[0], PAIR), "tail expects a list or vector, got %s", shown(a[0]));
      return TAIL(a[0]);
    case PR_LEN: {
      if (IS_VEC(a[0]))  return INT((int64_t)VEC_LEN(a[0]));
      if (IS(a[0], STR)) return INT((int64_t)LEN(a[0]));
      NEED(is_list(a[0]), "length expects a list, vector or string, got %s", shown(a[0]));
      int64_t c = 0; for (V l = a[0]; l != EMPTY; l = TAIL(l)) c++; return INT(c);
    }
    case PR_VEC_OF: {
      if (n < 1) BAD("vector_of expects a type symbol (any/f64/i64/i32/u8)");
      int sub = parse_vec_sub(a[0]);
      if (sub < 0) BAD("vector_of unknown element type %s (expected any/f64/i64/i32/u8)", shown(a[0]));
      size_t cnt = (size_t)(n - 1);
      if (cnt == 0) return EMPTY_VEC_SUB(sub);
      V *dst = vec_new_a(sub, cnt);
      for (size_t i = 0; i < cnt; i++) vec_write_elem(dst, sub, i, a[1 + i], f, ln, fp);
      return MAKE_VEC(dst, cnt);
    }
    case PR_VEC_ZEROS: {
      int sub = parse_vec_sub(a[0]);
      if (sub < 0) BAD("vector_zeros unknown element type %s (expected any/f64/i64/i32/u8)", shown(a[0]));
      if (!IS_INT(a[1]) || NUM(a[1]) < 0) BAD("vector_zeros expects a non-negative integer length, got %s", shown(a[1]));
      size_t cnt = (size_t)NUM(a[1]);
      if (cnt == 0) return EMPTY_VEC_SUB(sub);
      V *dst = vec_new_a(sub, cnt);
      if (sub == VEC_ANY) { for (size_t i = 0; i < cnt; i++) dst[1 + i] = NIL; }
      else memset(dst + 1, 0, vec_data_words(sub, cnt) * sizeof(V));
      return MAKE_VEC(dst, cnt);
    }
    case PR_NTH: {  /* at(container key): a position in a sequence, or a name in a namespace */
      if (IS(a[1], SYM) || IS(a[0], FN)) return namespace_field(a[0], a[1], f, ln, fp);
      NEED(IS_INT(a[1]), "at expects an integer, got %s", shown(a[1]));
      int64_t i = NUM(a[1]);
      if (IS_VEC(a[0])) return (i >= 1 && (size_t)i <= VEC_LEN(a[0])) ? vec_read_elem(a[0], (size_t)(i - 1)) : NIL;
      if (IS(a[0], STR)) return (i >= 1 && (size_t)i <= LEN(a[0])) ? INT((int64_t)(unsigned char)TEXT(a[0])[i - 1]) : NIL;
      NEED(is_list(a[0]), "at expects a list, vector or string, got %s", shown(a[0]));
      if (i < 1) return NIL;
      V l = a[0]; while (l != EMPTY && --i > 0) l = TAIL(l);
      return l == EMPTY ? NIL : HEAD(l);
    }
    case PR_SLICE: {
      if (!IS_INT(a[1]) || !IS_INT(a[2])) BAD("slice expects integer start and length");
      int64_t st = NUM(a[1]), cnt = NUM(a[2]);
      if (cnt <= 0) {
        if (IS_VEC(a[0])) return EMPTY_VEC_SUB(vec_sub(a[0]));
        if (IS(a[0], STR)) return str_a("", 0);
        if (is_list(a[0])) return EMPTY;
        BAD("slice expects a string, vector or list, got %s", shown(a[0]));
      }
      if (st < 1) st = 1;
      if (IS(a[0], STR)) {
        size_t n = LEN(a[0]), off = (size_t)(st - 1);
        if (off >= n) return str_a("", 0);
        size_t k = (size_t)cnt;
        if (k > n - off) k = n - off;
        return str_a(TEXT(a[0]) + off, k);
      }
      if (IS_VEC(a[0])) {
        size_t n = VEC_LEN(a[0]), off = (size_t)(st - 1);
        int sub = vec_sub(a[0]);
        if (off >= n) return EMPTY_VEC_SUB(sub);
        size_t k = (size_t)cnt;
        if (k > n - off) k = n - off;
        size_t esz = (size_t)vec_elem_sz(sub);
        V *dst = vec_new_a(sub, k);
        memcpy((char *)(dst + 1), (const char *)(VEC_PTR(a[0]) + 1) + off * esz, k * esz);
        return MAKE_VEC(dst, k);
      }
      if (is_list(a[0])) {
        V l = a[0];
        while (l != EMPTY && st > 1) { l = TAIL(l); st--; }
        List out = { EMPTY, EMPTY };
        for (int64_t i = 0; i < cnt && l != EMPTY; i++, l = TAIL(l)) list_add_a(&out, HEAD(l));
        return out.first;
      }
      BAD("slice expects a string, vector or list, got %s", shown(a[0]));
      return NIL;
    }
    case PR_GET: return namespace_field(a[0], a[1], f, ln, fp);  /* o.x, and at() with a name key */
    case PR_KEYS:
      NEED(IS(a[0], FN), "keys expects a function, got %s", shown(a[0]));
      return FN_OF(a[0])->keys_list_perm;
    case PR_TYPE: {
      V v = a[0];
      int ti = IS_INT(v) ? 0 : v == NIL ? 1 : (v == TRUE || v == FALSE) ? 2
             : is_list(v) ? 3 : IS_VEC(v) ? 8 : IS_FILE(v) ? 7 : KIND(v) == STR ? 4
             : KIND(v) == FN ? 5 : KIND(v) == FLT ? 9 : KIND(v) == PTR ? 10 : 6;
      return g_vm.type_names[ti];
    }
    case PR_APPEND: {
      if (is_list(a[0])) {
        if (!is_list(a[1]) && !IS_VEC(a[1]))
          BAD("append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
        if (is_list(a[1])) {
          if (a[0] == EMPTY) return a[1];
          List out = { EMPTY, EMPTY };
          for (V l = a[0]; l != EMPTY; l = TAIL(l)) list_add_a(&out, HEAD(l));
          TAIL(out.last) = a[1];
          return out.first;
        }
        size_t nb = VEC_LEN(a[1]);
        if (nb == 0) return a[0];
        List out = { EMPTY, EMPTY };
        for (V l = a[0]; l != EMPTY; l = TAIL(l)) list_add_a(&out, HEAD(l));
        for (size_t i = 0; i < nb; i++) list_add_a(&out, vec_read_elem(a[1], i));
        return out.first;
      }
      if (IS_VEC(a[0])) {
        if (!IS_VEC(a[1]) && !is_list(a[1]))
          BAD("append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
        int sub = vec_sub(a[0]);
        size_t na = VEC_LEN(a[0]), nb = IS_VEC(a[1]) ? VEC_LEN(a[1]) : (size_t)list_len(a[1]);
        if (nb == 0) return a[0];
        if (na == 0 && IS_VEC(a[1]) && vec_sub(a[1]) == sub) return a[1];
        size_t cnt = na + nb, esz = (size_t)vec_elem_sz(sub);
        V *dst = vec_new_a(sub, cnt);
        if (na) memcpy(dst + 1, VEC_PTR(a[0]) + 1, na * esz);
        if (IS_VEC(a[1]) && vec_sub(a[1]) == sub) {
          memcpy((char *)(dst + 1) + na * esz, VEC_PTR(a[1]) + 1, nb * esz);
        } else if (IS_VEC(a[1])) {
          for (size_t i = 0; i < nb; i++) {
            _Alignas(8) V fb[2];
            vec_write_elem(dst, sub, na + i, vec_peek_elem(a[1], vec_sub(a[1]), i, fb), f, ln, fp);
          }
        } else {
          size_t i = 0;
          for (V l = a[1]; l != EMPTY; l = TAIL(l), i++) vec_write_elem(dst, sub, na + i, HEAD(l), f, ln, fp);
        }
        return MAKE_VEC(dst, cnt);
      }
      BAD("append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
      return NIL;
    }
    case PR_SYMBOL:
      if (!IS(a[0], STR) || !LEN(a[0])) BAD("symbol expects a string, got %s", shown(a[0]));
      return intern(TEXT(a[0]), LEN(a[0]));
    case PR_LIKE:
      if (IS(a[1], PAIR) && IS(a[0], PAIR)) { V r = cons_a(HEAD(a[1]), TAIL(a[1])); P(r)[0] = P(a[0])[0]; return r; }
      return a[1];
    case PR_OPEN: {
      const char *path = want_path(a[0], "open", f, ln, fp);
      int flags, rw;
      parse_open_mode(a[1], &flags, &rw, f, ln, fp);
      io_clear();
      /* Plan 9-style virtual devices first; anything else is a real file we own and close. */
      int kind = FD_OS, osfd = -1, own = 0;
      if (!strcmp(path, "/dev/null"))        kind = FD_NULL;
      else if (!strcmp(path, "/dev/zero"))   kind = FD_ZERO;
      else if (!strcmp(path, "/dev/cons"))   kind = FD_CONS;
      else if (!strcmp(path, "/dev/stdin"))  osfd = 0;
      else if (!strcmp(path, "/dev/stdout")) osfd = 1;
      else if (!strcmp(path, "/dev/stderr")) osfd = 2;
      else {
        if ((osfd = open(path, flags, 0666)) < 0) { io_fail("open", errno); return NIL; }
        own = 1;
      }
      V h = fd_alloc_slot();
      Fd *fd = &g_vm.fds[h >> 4];
      fd->kind = kind; fd->os_fd = osfd; fd->close_os = own; fd->rw = rw;
      return h;
    }
    case PR_CLOSE: {
      Fd *fd = want_fd(a[0], "close", 0, f, ln, fp);
      if (!fd) return NIL;
      int bad = 0, e = 0;
      if (fd->kind == FD_OS && fd->os_fd >= 0 && fd->close_os) {
        if (close(fd->os_fd) < 0) { bad = 1; e = errno; }
      }
      fd_free_buf(fd);
      memset(fd, 0, sizeof *fd);
      if (bad) { io_fail("close", e); return NIL; }
      return TRUE;
    }
    case PR_READ: {
      NEED(IS_INT(a[1]), "read expects a byte count, got %s", shown(a[1]));
      int64_t want = NUM(a[1]);
      if (want < 0) BAD("read expects a non-negative count, got %lld", (long long)want);
      Fd *fd = want_fd(a[0], "read", 1, f, ln, fp);
      if (!fd) return NIL;
      if (want == 0) return str_a("", 0);
      if (fd->kind == FD_NULL) return str_a("", 0);
      size_t wn = (size_t)want;
      if (fd->kind == FD_ZERO) { io_buf_reserve(wn); memset(g_vm.buf, 0, wn); return str_a(g_vm.buf, wn); }
      io_buf_reserve(wn);
      for (;;) {
        ssize_t r = fd_read_once(fd, g_vm.buf, wn, "read");
        if (r == -2) {
          if (!fd_wait_fd(fd->kind == FD_CONS ? 0 : fd->os_fd, 0, f, ln, fp)) return NIL;
          continue;
        }
        if (r < 0) return NIL;
        if (r == 0) return str_a("", 0);
        return str_a(g_vm.buf, (size_t)r);
      }
    }
    case PR_READ_ALL: {
      Fd *fd = want_fd(a[0], "read_all", 1, f, ln, fp);
      if (!fd) return NIL;
      if (fd->kind == FD_NULL) return str_a("", 0);
      if (fd->kind == FD_ZERO) { io_fail_msg("read_all: /dev/zero is infinite"); return NIL; }
      char *out = 0; size_t len = 0, cap = 0;
      for (;;) {
        if (len + 65537 > cap) {
          size_t nc = cap ? cap * 2 : 65536;
          while (nc < len + 65537) nc *= 2;
          char *no = realloc(out, nc);
          if (!no) { free(out); io_fail_msg("read_all: out of memory"); return NIL; }
          out = no; cap = nc;
        }
        ssize_t r = fd_read_once(fd, out + len, 65536, "read_all");
        if (r == -2) {
          if (!fd_wait_fd(fd->kind == FD_CONS ? 0 : fd->os_fd, 0, f, ln, fp)) { free(out); return NIL; }
          continue;
        }
        if (r < 0) { free(out); return NIL; }
        if (r == 0) break;
        len += (size_t)r;
      }
      V res = str_a(out ? out : "", len);
      free(out);
      return res;
    }
    case PR_WRITE: {
      if (!IS(a[1], STR) && !(IS_VEC(a[1]) && vec_sub(a[1]) == VEC_U8))
        BAD("write expects a string or u8 vector, got %s", shown(a[1]));
      Fd *fd = want_fd(a[0], "write", 2, f, ln, fp);
      if (!fd) return NIL;
      const char *ptr; size_t len;
      if (IS(a[1], STR)) { ptr = TEXT(a[1]); len = LEN(a[1]); }
      else { len = VEC_LEN(a[1]); ptr = len ? (const char *)(VEC_PTR(a[1]) + 1) : ""; }
      if (fd->kind == FD_NULL || fd->kind == FD_ZERO) return INT((int64_t)len);
      if (fd->kind == FD_OS && fd->rpos < fd->rlen) {
        size_t unread = fd->rlen - fd->rpos;
        if (lseek(fd->os_fd, -(off_t)unread, SEEK_CUR) != (off_t)-1) fd->rpos = fd->rlen = 0;
      }
      int osfd = fd->kind == FD_CONS ? 1 : fd->os_fd;
      ssize_t r;
      for (;;) {
        do { r = write(osfd, ptr, len); } while (r < 0 && errno == EINTR);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          if (!fd_wait_fd(osfd, 1, f, ln, fp)) return NIL;
          continue;
        }
        break;
      }
      if (r < 0) { io_fail("write", errno); return NIL; }
      return INT((int64_t)r);
    }
    case PR_READ_LINE: {
      Fd *fd = want_fd(a[0], "read_line", 1, f, ln, fp);
      if (!fd) return NIL;
      if (fd->kind == FD_NULL) return str_a("", 0);
      if (fd->kind == FD_ZERO) { io_fail_msg("read_line: /dev/zero is infinite"); return NIL; }
      int osfd = fd->kind == FD_CONS ? 0 : fd->os_fd;
      g_vm.blen = 0;
      for (;;) {
        while (fd->rpos < fd->rlen) {
          char ch = fd->rbuf[fd->rpos++];
          buf_put(&ch, 1);
          if (ch == '\n') return buf_str_a();
        }
        if (!fd->rbuf) { fd->rcap = 4096; fd->rbuf = malloc(fd->rcap); }
        ssize_t r;
        do { r = read(osfd, fd->rbuf, fd->rcap); } while (r < 0 && errno == EINTR);
        if (r < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (!fd_wait_fd(osfd, 0, f, ln, fp)) return NIL;
            continue;
          }
          io_fail("read_line", errno); return NIL;
        }
        if (r == 0) {
          if (g_vm.blen == 0) return str_a("", 0);
          return buf_str_a();
        }
        fd->rpos = 0; fd->rlen = (size_t)r;
      }
    }
    case PR_SEEK: {
      NEED(IS_INT(a[1]), "seek expects an integer offset, got %s", shown(a[1]));
      int whence;
      parse_whence(a[2], &whence, f, ln, fp);
      Fd *fd = want_fd(a[0], "seek", 0, f, ln, fp);
      if (!fd) return NIL;
      if (fd->kind != FD_OS || fd->os_fd < 0) { io_fail_msg("seek: not seekable"); return NIL; }
      off_t off = (off_t)NUM(a[1]);
      if (fd->rpos < fd->rlen) {
        size_t unread = fd->rlen - fd->rpos;
        if (whence == SEEK_CUR) off -= (off_t)unread;
        fd->rpos = fd->rlen = 0;
      }
      off_t r = lseek(fd->os_fd, off, whence);
      if (r == (off_t)-1) { io_fail("seek", errno); return NIL; }
      return INT((int64_t)r);
    }
    case PR_STAT: {
      const char *path = want_path(a[0], "stat", f, ln, fp);
      io_clear();
      struct stat st;
      if (stat(path, &st) != 0) { io_fail("stat", errno); return NIL; }
      const char *base = strrchr(path, '/');
      base = base ? base + 1 : path;
      if (!*base) base = path;
      V name = str_a(base, strlen(base));
      if (!g_stat_desc) {
        V sn[3] = { sym("name"), sym("size"), sym("dir?") };
        uint16_t sf[3] = { 0, 0, 0 };
        g_stat_desc = make_ns_desc_runtime(sn, sf, 3);
      }
      V *o = g_vm.a; g_vm.a += 5;
      o[0] = HDR(FN, 3); o[1] = (V)(uintptr_t)g_stat_desc;
      o[2] = name; o[3] = INT((int64_t)st.st_size); o[4] = BOOL(S_ISDIR(st.st_mode));
      return (V)(uintptr_t)o;
    }
    case PR_READ_DIR: {
      const char *path = want_path(a[0], "read_dir", f, ln, fp);
      io_clear();
      DIR *d = opendir(path);
      if (!d) { io_fail("read_dir", errno); return NIL; }
      char **names = 0; size_t nn = 0, cap = 0;
      errno = 0;
      struct dirent *e;
      while ((e = readdir(d)) != 0) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) { errno = 0; continue; }
        if (nn == cap) { cap = cap ? cap * 2 : 16; names = realloc(names, cap * sizeof *names); }
        names[nn++] = strdup(e->d_name);
        errno = 0;
      }
      int saved = errno;
      closedir(d);
      if (saved) {
        for (size_t i = 0; i < nn; i++) free(names[i]);
        free(names);
        io_fail("read_dir", saved);
        return NIL;
      }
      if (nn > 1) qsort(names, nn, sizeof *names, cmp_str_ptr);
      V acc = EMPTY;
      for (size_t i = nn; i-- > 0;) {
        V sv = str_a(names[i], strlen(names[i]));
        acc = cons_a(sv, acc);
      }
      for (size_t i = 0; i < nn; i++) free(names[i]);
      free(names);
      return acc;
    }
    case PR_ERR:
      return str_a(g_vm.io_err, strlen(g_vm.io_err));
    case PR_FAIL: {
      g_vm.blen = 0;
      for (int i = 0; i < n; i++) show_val(a[i], 0);
      buf_put("", 1);
      BAD("%s", strdup(g_vm.buf ? g_vm.buf : "failed"));
      return NIL;
    }
    case PR_STR:
      g_vm.blen = 0;
      for (int i = 0; i < n; i++) show_val(a[i], 0);
      return buf_str_a();
    case PR_C_OPEN: {
      if (a[0] != NIL && !IS(a[0], STR))
        BAD("ffi.open expects a string or nil, got %s", shown(a[0]));
#ifdef __wasm__
      return shared_perm_ptr((void *)(uintptr_t)16);
#else
      void *h = dlopen(a[0] == NIL ? 0 : TEXT(a[0]), RTLD_LAZY);
      NEED(h, "ffi.open failed: %s", dlerror());
      return shared_perm_ptr(h);
#endif
    }
    case PR_C_FN: {
#ifndef __wasm__
      void *h = RTLD_DEFAULT;
#endif
      if (a[0] != NIL) {
        NEED(IS(a[0], PTR), "ffi.fn expects a library ptr or nil, got %s", shown(a[0]));
#ifndef __wasm__
        h = ptr_val(a[0]);
#endif
      }
      if (!IS(a[1], STR) || !LEN(a[1])) BAD("ffi.fn expects a symbol name string, got %s", shown(a[1]));
      int rt = parse_ffi_type(a[2], 1);
      if (rt < 0) BAD("ffi.fn unknown return type %s (expected void/i32/i64/f64/cstr/ptr)", shown(a[2]));
      NEED(is_list(a[3]), "ffi.fn expects a list of argument types, got %s", shown(a[3]));
      FfiSig sig; memset(&sig, 0, sizeof sig);
      sig.ret = (uint8_t)rt;
      for (V l = a[3]; l != EMPTY; l = TAIL(l)) {
        int at = parse_ffi_type(HEAD(l), 0);
        if (at < 0) BAD("ffi.fn unknown arg type %s (expected i32/i64/f64/cstr/ptr)", shown(HEAD(l)));
        if (at == FFI_F64) { if (++sig.n_xmm > 8) BAD("ffi.fn supports at most 8 f64 arguments"); }
        else { if (++sig.n_gpr > 6) BAD("ffi.fn supports at most 6 int/ptr/cstr arguments"); }
        sig.args[sig.nargs++] = (uint8_t)at;
      }
#ifdef __wasm__
      sig.addr = wasm_dlsym(TEXT(a[1]));
      NEED(sig.addr, "ffi.fn cannot find '%s' in wasm builtin table", TEXT(a[1]));
#else
      dlerror();
      sig.addr = dlsym(h, TEXT(a[1]));
      const char *err = dlerror();
      if (err || !sig.addr) BAD("ffi.fn cannot find '%s': %s", TEXT(a[1]), err ? err : "not found");
#endif
      return compile_ffi_fn(a[1], sig, f, ln);
    }
    case PR_ACTOR:  return rt_actor_create(a[0], f, ln, fp);
    case PR_BECOME: return rt_actor_become(a[0], f, ln, fp);
    case PR_JOIN:   return rt_await_actor(a[0], "join", f, ln, fp);
    case PR_AWAIT:  return rt_await_actor(a[0], "await", f, ln, fp);
    case PR_SPAWN:  return rt_task_spawn(a[0], f, ln, fp);
    case PR_CHAN:   return rt_chan_create(f, ln, fp);
    case PR_RECV:   return rt_chan_recv(a[0], f, ln, fp);
    case PR_SELECT: return rt_select_prim(a, n, f, ln, fp);
    case PR_SLEEP:  return rt_sleep_prim(a[0], f, ln, fp);
    case PR_PIPE:   return rt_pipe_prim(f, ln, fp);
    case PR_SELF:   return rt_actor_self();
    case PR_ACTOR_SEND:
      if (n < 1) BAD("internal %%actor-send missing target");
      return rt_actor_send(a[0], a + 1, n - 1, f, ln, fp);
    case PR_ACTOR_SEND_LIST: {
      V av[256]; int na = 0;
      for (V l = a[1]; l != EMPTY; l = TAIL(l)) {
        if (na >= 255) BAD("too many arguments to actor (at most 254)");
        av[na++] = HEAD(l);
      }
      return rt_actor_send(a[0], av, na, f, ln, fp);
    }
    case PR_CAT: {
      if (IS(a[0], STR) && IS(a[1], STR)) {
        size_t la = LEN(a[0]), lb = LEN(a[1]);
        g_vm.blen = 0;
        if (la) buf_put(TEXT(a[0]), la);
        if (lb) buf_put(TEXT(a[1]), lb);
        return buf_str_a();
      }
      if (IS(a[0], FN) && IS(a[1], FN)) {
        Fn *f0 = FN_OF(a[0]), *f1 = FN_OF(a[1]);
        int n0 = f0->n_fields, n1 = f1->n_fields;
        if (n0 + n1 > 250) BAD(".. merge has too many fields (max 250)");
        V names[256]; uint16_t fids[256];
        for (int i = 0; i < n0; i++) { names[i] = f0->env_names[i]; fids[i] = f0->env_fn_ids ? f0->env_fn_ids[i] : 0; }
        for (int i = 0; i < n1; i++) { names[n0 + i] = f1->env_names[i]; fids[n0 + i] = f1->env_fn_ids ? f1->env_fn_ids[i] : 0; }
        Fn *desc = make_ns_desc_runtime(names, fids, n0 + n1);
        int tot = n0 + n1;
        V *p = g_vm.a; g_vm.a += 2 + (size_t)tot;
        p[0] = HDR(FN, (size_t)tot);
        p[1] = (V)(uintptr_t)desc;
        for (int i = 0; i < n0; i++) p[2 + i] = UPVAL(a[0], (size_t)i);
        for (int i = 0; i < n1; i++) p[2 + n0 + i] = UPVAL(a[1], (size_t)i);
        return (V)(uintptr_t)p;
      }
      BAD(".. expects two strings or two tables, got %s and %s", shown(a[0]), shown(a[1]));
    }
    case PR_LOAD_STRING: {
      if (n != 1) BAD("load_string expects 1 argument, got %d", n);
      NEED(IS(a[0], STR), "load_string expects a string, got %s", shown(a[0]));
      DReader r = { TEXT(a[0]), TEXT(a[0]), TEXT(a[0]) + LEN(a[0]) };
      dr_ws(&r);
      if (r.p >= r.end) BAD("load_string: empty input");
      V v = dr_datum(&r, f, ln, fp);
      dr_ws(&r);
      if (r.p < r.end) BAD("load_string: trailing input at byte %zu", (size_t)(r.p - r.base));
      return v;
    }
    case PR_LOAD_STRINGS: {
      if (n != 1) BAD("load_strings expects 1 argument, got %d", n);
      NEED(IS(a[0], STR), "load_strings expects a string, got %s", shown(a[0]));
      DReader r = { TEXT(a[0]), TEXT(a[0]), TEXT(a[0]) + LEN(a[0]) };
      List l = { EMPTY, EMPTY };
      for (;;) {
        dr_ws(&r);
        if (r.p >= r.end) break;
        plist_add(&l, dr_datum(&r, f, ln, fp));
      }
      return l.first;
    }
    case PR_ANALYZE: return rt_analyze(a, f, ln, fp);
    case PR_STR_FROM_BYTES: {  /* the inverse of `bytes`: a u8 vector (or an empty vector) to a string */
      NEED(IS_VEC(a[0]) && (VEC_LEN(a[0]) == 0 || vec_sub(a[0]) == VEC_U8),
           "string_from_bytes expects a u8 vector, got %s", shown(a[0]));
      size_t len = VEC_LEN(a[0]);
      return str_a(len ? (const char *)(VEC_PTR(a[0]) + 1) : "", len);
    }
    case PR_FIND: {  /* find(s sub [start]): 1-based index of the first `sub` at or after `start`, or nil */
      NEED(n == 2 || n == 3, "find expects (s sub) or (s sub start), got %d arguments", n);
      NEED(IS(a[0], STR) && IS(a[1], STR), "find expects two strings, got %s and %s", shown(a[0]), shown(a[1]));
      NEED(n == 2 || IS_INT(a[2]), "find expects an integer start, got %s", shown(a[2]));
      int64_t st = n == 3 ? NUM(a[2]) : 1;
      size_t hl = LEN(a[0]), nl = LEN(a[1]);
      if (st < 1) st = 1;
      if ((size_t)st > hl + 1) return NIL;
      const char *h = TEXT(a[0]) + st - 1, *hit = memmem(h, hl - (size_t)(st - 1), TEXT(a[1]), nl);
      return hit ? INT((int64_t)(hit - TEXT(a[0])) + 1) : NIL;
    }
    case PR_SHOW: {
      g_vm.blen = 0;
      for (int i = 0; i < n; i++) { if (i) PUTS(" "); show_data(a[i], f, ln, fp); }
      return buf_str_a();
    }
    default: return NIL;
  }
}

static Fn *prepare_call_args(V closure, const V *args, int nargs, const char *ef, int el, V *fp, V *out_slots) {
  if (!IS(closure, FN)) fail_at(ef ? ef : g_vm.file, el ? el : g_vm.line, fp, "cannot call %s", shown(closure));
  Fn *fn = FN_OF(closure);
  if (fn->exact != nargs && !(fn->rest && nargs >= fn->arity))
    fail_at(ef ? ef : fn->file, el ? el : fn->line, fp, "wrong argument count to %s", shown(closure));
  for (int i = 0; i < fn->arity; i++) out_slots[i] = args[i];
  if (fn->rest) {
    V l = EMPTY;
    for (int i = nargs - 1; i >= fn->arity; i--) l = cons_a(args[i], l);
    out_slots[fn->arity] = l;
  }
  return fn;
}

/* Direct ANF S-expression interpreter (`--no-jit` oracle & `%defer-pop` helper) */
static V interp_call(V closure, const V *init_args, int nargs, V *caller_fp, int min_room);
static V eval_atom(const V *env, V a) {
  if (IS_SLOT(a)) return env[SLOT_ID(a)];
  if (IS(a, PAIR) && (HEAD(a) == s_quote || HEAD(a) == s_green)) return SECOND(a);
  return a;
}

static V rt_host_call(Fn *hf, V xs, V *fp, int room) {
  if (!hf || !hf->host_cb) fail_at(hf ? hf->file : 0, hf ? hf->line : 0, fp, "invalid host function");
  if (UNLIKELY(g_effects_forbidden)) fail_at(hf->file, hf->line, fp, "a host function, while compiling");
  V av[256]; int n = 0;
  for (V l = xs; l != EMPTY; l = TAIL(l)) {
    if (n == 256) fail_at(hf->file, hf->line, fp, "too many arguments to host function");
    av[n++] = HEAD(l);
  }
  V *ofp = g_host_fp; int oroom = g_host_room;
  g_host_fp = fp; g_host_room = room;
  V rv = hf->host_cb(&g_cosl, hf->host_ud, n, av);
  g_host_fp = ofp; g_host_room = oroom;
  return rv;
}

static V eval_rhs(Fn *fn, V *fp, V *env, V rhs) {
  if (!IS(rhs, PAIR) || HEAD(rhs) == s_quote || HEAD(rhs) == s_green) return eval_atom(env, rhs);
  V h = HEAD(rhs);
  if (h == s_if) return TRUTHY(eval_rhs(fn, fp, env, SECOND(rhs)))
                      ? eval_rhs(fn, fp, env, THIRD(rhs))
                      : eval_rhs(fn, fp, env, FOURTH(rhs));
  if (h == s_let) { env[SLOT_ID(SECOND(rhs))] = eval_rhs(fn, fp, env, THIRD(rhs)); return eval_rhs(fn, fp, env, FOURTH(rhs)); }
  if (h == s_ret) return eval_atom(env, THIRD(rhs));
  if (h == s_scope_o) {
    int s1 = SLOT_ID(THIRD(rhs)), s2 = (int)NUM(FOURTH(rhs));
    if (NUM(SECOND(rhs))) {
      V *sa = g_vm.a, *sb = g_vm.b;
      env[s1] = fp[BASE]; env[s2] = (V)(uintptr_t)sb;
      g_vm.a = sb; g_vm.b = sa; fp[BASE] = (V)(uintptr_t)g_vm.a;
    } else env[s1] = (V)(uintptr_t)g_vm.a;
    return eval_rhs(fn, fp, env, list_at(rhs, 4));
  }
  if (h == s_scope_c) {
    int sw = (int)NUM(SECOND(rhs));
    V res = eval_atom(env, THIRD(rhs)), s1 = eval_atom(env, FOURTH(rhs));
    if (sw) {
      V *sb = P(env[(int)NUM(list_at(rhs, 4))]), *nb = g_vm.b;
      poison_mem(sb, g_vm.a); g_vm.b = sb; g_vm.a = nb; fp[BASE] = s1;
    } else {
      poison_mem(P(s1), g_vm.a); g_vm.a = P(s1);
    }
    return res;
  }
  if (h == s_p_ab) {
    V v = eval_atom(env, SECOND(rhs));
    v = promote_ab(v, P(fp[BASE]), g_vm.a, g_vm.b, fp + fn->nslots + 8);
    g_vm.b = g_vm.out_b;
    return v;
  }
  if (h == s_upval) return UPVAL(eval_atom(env, SECOND(rhs)), NUM(THIRD(rhs)));
  if (h == s_global) {
    Cell *c = (Cell *)(uintptr_t)NUM(SECOND(rhs));
    if (!c->value || c->macro) fail_at(fn->file, (int)NUM(THIRD(rhs)), fp, "%s", undefined_message(c));
    return c->value;
  }
  if (h == s_cons || h == s_cons_b) {
    V a1 = eval_atom(env, SECOND(rhs)), a2 = eval_atom(env, THIRD(rhs));
    V *p = (h == s_cons) ? g_vm.a : g_vm.b;
    if (h == s_cons) g_vm.a += 3; else g_vm.b += 3;
    return pair_at(p, a1, a2);
  }
  if (h == s_cons_chk || h == s_cons_chk_b) {
    V a1 = eval_atom(env, SECOND(rhs)), a2 = eval_atom(env, THIRD(rhs));
    if (!is_list(a2)) fail_at(fn->file, (int)NUM(FOURTH(rhs)), fp, "cons expects a list, got %s", shown(a2));
    V *p = (h == s_cons_chk) ? g_vm.a : g_vm.b;
    if (h == s_cons_chk) g_vm.a += 3; else g_vm.b += 3;
    return pair_at(p, a1, a2);
  }
  if (h == s_vec || h == s_vec_b) {
    int n = list_len(rhs) - 1, on_a = (h == s_vec);
    if (n == 0) return EMPTY_VEC;
    V *p = on_a ? g_vm.a : g_vm.b;
    if (on_a) g_vm.a += 1 + n; else g_vm.b += 1 + n;
    p[0] = HDR(VEC, (size_t)n);
    int i = 0; for (V l = TAIL(rhs); l != EMPTY; l = TAIL(l)) p[1 + i++] = eval_atom(env, HEAD(l));
    return MAKE_VEC(p, (size_t)n);
  }
  if (h == s_grow || h == s_grow_b) {
    V a1 = eval_atom(env, SECOND(rhs)), a2 = eval_atom(env, THIRD(rhs));
    if (!IS_VEC(a1)) fail_at(fn->file, (int)NUM(FOURTH(rhs)), fp, "grow expects a vector, got %s", shown(a1));
    return rt_grow(a1, a2, h == s_grow_b, fp);
  }
  if (h == s_clos || h == s_clos_b) {
    int n = list_len(rhs) - 2, on_a = (h == s_clos);
    Fn *cf = g_fns[NUM(SECOND(rhs))];
    V *p = on_a ? g_vm.a : g_vm.b;
    if (on_a) g_vm.a += 2 + n; else g_vm.b += 2 + n;
    p[0] = HDR(FN, (size_t)n); p[1] = (V)(uintptr_t)cf;
    int i = 0; for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l)) p[2 + i++] = eval_atom(env, HEAD(l));
    return (V)(uintptr_t)p;
  }
  if (h == s_defer_push) { g_vm.defers[g_vm.ndefers++] = eval_atom(env, SECOND(rhs)); return NIL; }
  if (h == s_defer_pop) {
    int cnt = (int)NUM(SECOND(rhs));
    while (cnt-- > 0 && g_vm.ndefers > 0) {
      V df = g_vm.defers[--g_vm.ndefers], *sa = g_vm.a, *sb = g_vm.b;
      interp_call(df, 0, 0, fp, 256);
      poison_mem(sa, g_vm.a); poison_mem(sb, g_vm.b);
      g_vm.a = sa; g_vm.b = sb;
    }
    return NIL;
  }
  if (h == s_ffi) {
    Fn *cfn = g_fns[NUM(SECOND(rhs))];
    V av[16]; int i = 0;
    for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l)) av[i++] = eval_atom(env, HEAD(l));
    return rt_ffi_call(cfn, av, fn->file, fn->line, fp);
  }
  if (h == s_host_call) {
    Fn *hf = g_fns[NUM(SECOND(rhs))];
    return rt_host_call(hf, eval_atom(env, THIRD(rhs)), fp, 256);
  }
  if (h == s_apply_many) {
    int p = (int)NUM(SECOND(rhs)), ln = (int)NUM(FOURTH(rhs)), n = 0;
    V xs = eval_atom(env, THIRD(rhs)), av[256];
    for (V l = xs; l != EMPTY; l = TAIL(l)) av[n++] = HEAD(l);
    return rt_prim(sym(g_prims[p].name), av, n, fn->file, ln, fp);
  }
  /* Arithmetic fold `(op a b line)` vs `(op line a1 a2 ...)` */
  if (S_SYM(h)->prim >= 0 && g_prims[S_SYM(h)->prim].kind == P_FOLD) {
    V av[2] = { eval_atom(env, SECOND(rhs)), eval_atom(env, THIRD(rhs)) };
    return rt_prim(h, av, 2, fn->file, (int)NUM(FOURTH(rhs)), fp);
  }
  int ln = (int)NUM(SECOND(rhs)), n = 0;
  V av[256];
  for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l)) av[n++] = eval_atom(env, HEAD(l));
  return rt_prim(h, av, n, fn->file, ln, fp);
}

static V interp_call(V closure, const V *init_args, int nargs, V *caller_fp, int min_room) {
  int room = min_room > 256 ? min_room : 256;
  if (caller_fp && FN_OF(caller_fp[SELF])->nslots > room) room = FN_OF(caller_fp[SELF])->nslots;
  V *fp = caller_fp ? (caller_fp + room + FRAME) : (g_vm.stack + FRAME);
  V args[256];
  if (nargs) memcpy(args, init_args, (size_t)nargs * sizeof(V));
  int first_entry = 1;

  for (;;) {
    if (!IS(closure, FN)) fail_at(g_vm.file, g_vm.line, caller_fp, "cannot call %s", shown(closure));
    Fn *fn = FN_OF(closure);
    if (fn->exact != nargs && !(fn->rest && nargs >= fn->arity))
      fail_at(fn->file, fn->line, caller_fp, "wrong argument count to %s", shown(closure));

    if (first_entry) {
      fp[SELF] = closure; fp[RFP] = (V)(uintptr_t)caller_fp;
      fp[SA] = (V)(uintptr_t)g_vm.a; fp[SB] = (V)(uintptr_t)g_vm.b; fp[SWAP] = 0;
      fp[BASE] = (caller_fp && !(caller_fp[SWAP] & 1)) ? caller_fp[BASE] : (V)(uintptr_t)g_vm.a;
      fp[MARK] = (V)(uintptr_t)g_vm.a; fp[LIMIT] = (V)(uintptr_t)(g_vm.a + CHUNK);
      first_entry = 0;
    } else {
      fp[SELF] = closure;
      if (UNLIKELY(g_vm.a > P(fp[LIMIT]))) {
        g_vm.fp = fp;
        int nr = g_vm.nregs;
        for (int i = 0; i < nargs; i++) { if (i < nr) g_vm.r[i] = args[i]; else fp[i - nr] = args[i]; }
        tidy(&g_vm, nargs);
        for (int i = 0; i < nargs; i++) args[i] = (i < nr) ? g_vm.r[i] : fp[i - nr];
        closure = fp[SELF];
      }
    }
    prepare_call_args(closure, args, nargs, 0, 0, caller_fp, fp);
    fp[fn->self_slot] = closure;

    V e = fn->body;
    for (;;) {
      if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) {
        V rv = eval_atom(fp, e);
        poison_mem(P(fp[SA]), g_vm.a); g_vm.a = P(fp[SA]); g_vm.out_b = g_vm.b;
        return rv;
      }
      V h = HEAD(e);
      if (h == s_let) { fp[SLOT_ID(SECOND(e))] = eval_rhs(fn, fp, fp, THIRD(e)); e = FOURTH(e); continue; }
      if (h == s_if)  { e = TRUTHY(eval_rhs(fn, fp, fp, SECOND(e))) ? THIRD(e) : FOURTH(e); continue; }
      if (h == s_scope_o) {
        int sw = (int)NUM(SECOND(e)), s1 = SLOT_ID(THIRD(e)), s2 = (int)NUM(FOURTH(e));
        if (sw) {
          V *sa = g_vm.a, *sb = g_vm.b;
          fp[s1] = fp[BASE]; fp[s2] = (V)(uintptr_t)sb;
          g_vm.a = sb; g_vm.b = sa; fp[BASE] = (V)(uintptr_t)g_vm.a;
        } else fp[s1] = (V)(uintptr_t)g_vm.a;
        e = list_at(e, 4); continue;
      }
      if (h == s_jump) {
        int16_t jc = (int16_t)NUM(SECOND(e));
        fp[fn->cuts[jc].ret_dst] = eval_atom(fp, THIRD(e));
        e = fn->cuts[jc].node; continue;
      }
      if (h == s_promote) {
        V v = eval_atom(fp, THIRD(e));
        fp[SLOT_ID(SECOND(e))] = v; e = list_at(e, 4); continue;
      }
      if (h == s_let_call) {
        int dst = SLOT_ID(SECOND(e)), sw = (int)NUM(THIRD(e));
        V cal = eval_atom(fp, list_at(e, 4)), ca[256];
        int na = 0;
        for (V l = list_at(e, 5); l != EMPTY; l = TAIL(l)) ca[na++] = eval_atom(fp, HEAD(l));
        V *sa = g_vm.a, *sb = g_vm.b;
        if (sw) { g_vm.a = sb; g_vm.b = sa; }
        fp[SWAP] = PACK_SWAP(sw, fn->id, fn->line);
        V rv = interp_call(cal, ca, na, fp, 256);
        if (sw) { g_vm.a = g_vm.out_b; g_vm.b = sb; } else { g_vm.b = g_vm.out_b; }
        fp[dst] = rv;
        e = list_at(e, 6);
        continue;
      }
      if (h == s_tail) {
        V cal = eval_atom(fp, THIRD(e)), ca[256];
        int na = 0;
        for (V l = FOURTH(e); l != EMPTY; l = TAIL(l)) ca[na++] = eval_atom(fp, HEAD(l));
        closure = cal; nargs = na;
        if (na) memcpy(args, ca, (size_t)na * sizeof(V));
        break;
      }
      if (h == s_ret) {
        V rv = eval_atom(fp, THIRD(e));
        poison_mem(P(fp[SA]), g_vm.a); g_vm.a = P(fp[SA]); g_vm.out_b = g_vm.b;
        return rv;
      }
      V rv = eval_rhs(fn, fp, fp, e);
      poison_mem(P(fp[SA]), g_vm.a); g_vm.a = P(fp[SA]); g_vm.out_b = g_vm.b;
      return rv;
    }
  }
}

#include "jit.h"
#if !defined(__wasm__) && CL_HAS_JIT
#include "aot.h"
#endif

/* ------------------------------------------------------------- Zero-GC Closure Actors (Thread x Vm State Space) */
typedef struct {
  int nroots;
  size_t nwords;
  V *buf;
  V roots[];
} MsgSlab;

typedef struct Msg {
  struct Msg *next;
  MsgSlab *slab;
} Msg;

typedef struct {
  V *perm_base, *state_bank[2], *stack_a, *stack_b, *end;
  V *vm_stack, *vm_defers;
  Fd *fds; size_t nfds, cap_fds; char io_err[256];
  Vm vm; int has_vm;
} ActorSlot;

struct Actor;
typedef struct Waiter { struct Waiter *next; struct Actor *task; struct Actor *target; int fired; } Waiter;
struct TaskLive;
typedef struct Actor {
  int id, slot_idx, bank;
  int is_channel;
  _Atomic int done, failed;
  int is_task, task_state;
  struct Waiter *wait_head, *wait_tail;
  struct TaskLive *live;
  int worker, in_runq, parked;
  struct Actor *task_next;
  V send_clos, cur_fn;
  V *state_hi;
  Msg *q_head, *q_tail;
  MsgSlab *init_slab, *result_slab;
  Fd *task_fds; size_t task_nfds, task_cap_fds;
  char *err;
  struct TaskCatch *catch;  /* this task's armed catch while it is parked */
  ClMu mu;
  ClCv q_cv, done_cv;
} Actor;

static ActorSlot g_actor_slots[MAX_ACTOR_SLOTS];
static int       g_free_slots[MAX_ACTOR_SLOTS];
static int       g_nfree_slots;
static ClCv      g_slot_cv;
static Actor   **g_actors;
static int       g_nactors, g_cap_actors;
enum { TASK_QUEUED = 0, TASK_RUNNING = 1, TASK_DONE = 2 };
#if !CL_HAS_THREADS
static Actor *g_task_head, *g_task_tail;
#endif
static ClMu g_task_mu;
static int g_task_active;  /* spawned tasks not yet done (under g_task_mu) */
static ClCv g_task_cv;
#if CL_HAS_THREADS
#define TASK_CSTACK (512 << 10)
typedef struct TaskLive {
  ucontext_t ctx;
  char *cstack;
  struct TaskLive *free_next;
} TaskLive;
typedef struct TaskWorker {
  ucontext_t sched;
  int idx;
  pthread_t th;
  Actor *q_head, *q_tail;
  TaskLive *live_free;  /* this worker's pool of task C stacks (tasks never change workers) */
  /* The worker's own perm arena, lent to every task it runs: JIT IR and promoted constants
   * outlive any one task, so they must not live in the task's (reusable) actor slot. */
  int perm_slot;
  V *perm, *perm_limit;
} TaskWorker;
static TaskWorker g_workers[TASK_WORKERS];
static int g_worker_count, g_workers_started, g_next_worker;
static _Atomic int g_worker_shutdown;
static CL_TLS TaskWorker *g_cur_worker;
static CL_TLS Actor *g_current_task;
typedef struct TaskTimer { struct TaskTimer *next; uint64_t deadline_ms; Actor *task; } TaskTimer;
static TaskTimer *g_timers;
static ClMu g_timer_mu;
static ClCv g_timer_cv;
static pthread_t g_timer_th;
static int g_timer_started;
static _Atomic int g_timer_stop;
typedef struct FdWait { struct FdWait *next; Actor *task; int os_fd; int want_write; int fired; } FdWait;
static FdWait *g_fd_waits;
#if CL_HAS_EPOLL
static int g_epoll_fd = -1, g_poll_event_fd = -1;
static pthread_t g_poll_th;
static int g_poller_started;
static _Atomic int g_poller_stop;
#endif
#endif

typedef struct {
  V *log; size_t nlog, cap_log;
  size_t total_words;
  const char *err;
  int allow_files;
} PackCtx;

static void pack_log_add(PackCtx *P, V *o) {
  if (P->nlog + 2 > P->cap_log) {
    P->cap_log = P->cap_log ? 2 * P->cap_log : 128;
    P->log = realloc(P->log, P->cap_log * sizeof(V));
  }
  P->log[P->nlog++] = (V)(uintptr_t)o;
  P->log[P->nlog++] = o[0];
}
static void pack_unroll(PackCtx *P) {
  while (P->nlog > 0) { V h = P->log[--P->nlog]; *P(P->log[--P->nlog]) = h; }
}

static void pack_measure(PackCtx *P, V v) {
  if (P->err) return;
  if (IS_FILE(v)) { if (P->allow_files) return; P->err = "cannot send an open file across actors"; return; }
  V *o = heap_ptr(v);
  if (!o) return;
  if (IS(v, PTR)) { P->err = "cannot send raw FFI ptr across actors (use a packed vector instead)"; return; }
  if (IS(v, FN) && FN_OF(v)->id == g_become_tag_fid) { P->err = "cannot send become(...) value across actors"; return; }
  if (o < g_shared_perm_limit) return;
  int sub = IS_VEC(v) ? VEC_SUB_HDR(o[0]) : 0;
  int own = !(IS_VEC(v) && o[0] != HDR_EX(VEC, sub, VEC_LEN(v)));
  if (own && !(o[0] & 1)) return;
  size_t w = IS_VEC(v) ? vec_total_words(sub, VEC_LEN(v)) : obj_words(o);
  P->total_words += w;
  V hdr = o[0];
  if (own) { pack_log_add(P, o); o[0] = 0; }
  int k = IS_VEC(v) ? VEC : (int)((hdr >> 1) & 7);
  if (k == PAIR) {
    pack_measure(P, o[1]);
    V tl = o[2];
    while (IS_PTR(tl) && P(tl) >= g_shared_perm_limit && (P(tl)[0] & 1)) {
      V *to = P(tl);
      if (((to[0] >> 1) & 7) != PAIR) break;
      P->total_words += 3;
      pack_log_add(P, to); to[0] = 0;
      pack_measure(P, to[1]);
      tl = to[2];
    }
    pack_measure(P, tl);
  } else if (k == FN) {
    size_t nc = (size_t)(hdr >> 8);
    for (size_t i = 0; i < nc; i++) pack_measure(P, o[2 + i]);
  } else if (k == VEC && sub == VEC_ANY) {
    size_t nv = VEC_LEN(v);
    for (size_t i = 0; i < nv; i++) pack_measure(P, o[1 + i]);
  }
}

static MsgSlab *slab_pack_opt(const V *roots, int nroots, const char *f, int ln, V *fp, int allow_files) {
  PackCtx P; memset(&P, 0, sizeof P); P.allow_files = allow_files;
  for (int i = 0; i < nroots; i++) pack_measure(&P, roots[i]);
  pack_unroll(&P);
  if (P.err) { free(P.log); BAD("%s", P.err); }
  MsgSlab *s = malloc(sizeof(MsgSlab) + (size_t)nroots * sizeof(V));
  s->nroots = nroots; s->nwords = P.total_words;
  if (!P.total_words) {
    s->buf = 0;
    for (int i = 0; i < nroots; i++) s->roots[i] = roots[i];
    free(P.log);
    return s;
  }
  s->buf = malloc(P.total_words * sizeof(V));
  MoveCtx m = { g_shared_perm_limit, (V *)~(uintptr_t)0, s->buf, P.log, s->buf + P.total_words, s->buf };
  for (int i = 0; i < nroots; i++) s->roots[i] = move_obj(&m, roots[i]);
  while (m.log > P.log) { V h = *--m.log; *P(*--m.log) = h; }
  free(P.log);
  return s;
}
static MsgSlab *slab_pack(const V *roots, int nroots, const char *f, int ln, V *fp) {
  return slab_pack_opt(roots, nroots, f, ln, fp, 0);
}

static void slab_unpack(const MsgSlab *s, V *out_roots, V **dst_top) {
  if (!s->nwords) {
    for (int i = 0; i < s->nroots; i++) out_roots[i] = s->roots[i];
    return;
  }
  V *src = s->buf, *src_hi = src + s->nwords;
  V *dst = *dst_top; *dst_top += s->nwords;
  memcpy(dst, src, s->nwords * sizeof(V));
  intptr_t wshift = dst - src;
  #define UNPACK_REL(u) do { \
    if (((u) & 15ULL) == 14ULL) (u) = MAKE_VEC(dst + (((u) >> 4) & 0x3fffffffULL), (size_t)((u) >> 34)); \
    else if (IS_PTR(u) && P(u) >= src && P(u) < src_hi) (u) = (V)(uintptr_t)(P(u) + wshift); \
  } while (0)
  for (V *p = dst; p < dst + s->nwords;) {
    size_t w = obj_words(p);
    int k = (int)((p[0] >> 1) & 7);
    if (k == PAIR) { UNPACK_REL(p[1]); UNPACK_REL(p[2]); }
    else if (k == FN) { for (size_t i = 0; i < (p[0] >> 8); i++) UNPACK_REL(p[2 + i]); }
    else if (k == VEC && VEC_SUB_HDR(p[0]) == VEC_ANY) { for (size_t i = 0; i < (p[0] >> 8); i++) UNPACK_REL(p[1 + i]); }
    p += w;
  }
  for (int i = 0; i < s->nroots; i++) { V r = s->roots[i]; UNPACK_REL(r); out_roots[i] = r; }
  #undef UNPACK_REL
}

static void slab_free(MsgSlab *s) { if (s) { free(s->buf); free(s); } }

static int acquire_actor_slot(void) {
  mu_lock(&g_actor_mu);
  while (g_nfree_slots == 0) {
#if CL_HAS_THREADS
    cv_wait(&g_slot_cv, &g_actor_mu);
#else
    mu_unlock(&g_actor_mu);
    FAIL("too many simultaneously active actors on single-threaded Wasm (max %d)", MAX_ACTOR_SLOTS);
#endif
  }
  int idx = g_free_slots[--g_nfree_slots];
  ActorSlot *sl = &g_actor_slots[idx];
  if (!sl->vm_stack) {
#ifdef __wasm__
    sl->vm_stack  = reserve_mem((size_t)512 << 10);
    sl->vm_defers = reserve_mem((size_t)64 << 10);
#else
    sl->vm_stack  = reserve_mem((size_t)16 << 20);
    sl->vm_defers = reserve_mem((size_t)1 << 20);
#endif
  }
  mu_unlock(&g_actor_mu);
  return idx;
}

static void release_actor_slot(int idx) {
  if (idx < 0) return;
  mu_lock(&g_actor_mu);
  g_free_slots[g_nfree_slots++] = idx;
  cv_signal(&g_slot_cv);
  mu_unlock(&g_actor_mu);
}
#if CL_HAS_THREADS
static void task_enqueue_locked(Actor *t) {
  TaskWorker *w = &g_workers[t->worker];
  t->task_next = 0;
  if (w->q_tail) w->q_tail->task_next = t; else w->q_head = t;
  w->q_tail = t;
  t->in_runq = 1;
}
static void wake_waiters_locked(Actor *target) {
  Waiter *w = target->wait_head;
  target->wait_head = target->wait_tail = 0;
  while (w) {
    Waiter *nx = w->next;
    w->next = 0; w->fired = 1; w->target = 0;
    Actor *t = w->task;
    if (t && t->parked) {
      t->parked = 0;
      if (!t->in_runq) task_enqueue_locked(t);
    }
    w = nx;
  }
}
static void wake_waiters(Actor *target) {
  mu_lock(&g_task_mu);
  wake_waiters_locked(target);
  cv_bcast(&g_task_cv);
  mu_unlock(&g_task_mu);
}
#else
static void wake_waiters_locked(Actor *target) { (void)target; }
static void wake_waiters(Actor *target) { (void)target; }
#endif

static void actor_bind_vm(Actor *ac) {
  ActorSlot *sl = &g_actor_slots[ac->slot_idx];
#if CL_HAS_THREADS
  g_vm.perm = g_vm.perm_base = sl->perm_base;
  g_vm.perm_limit = sl->state_bank[0];
#endif
  g_vm.stack_a = sl->stack_a;
  g_vm.stack_b = g_vm.top_b = sl->stack_b;
  g_vm.stack   = sl->vm_stack;
  g_vm.defers  = sl->vm_defers;
  g_vm.ndefers = 0;
  g_vm.fds = sl->fds; g_vm.nfds = sl->nfds; g_vm.cap_fds = sl->cap_fds;
  memcpy(g_vm.io_err, sl->io_err, sizeof g_vm.io_err);
  g_vm.ndefers = 0;
  g_cur_actor_id = ac->id;
  g_cur_actor_slot = ac->slot_idx;
}

/* Executes one message turn on `ac` (with `g_vm` already bound to `ac->slot_idx`). Returns 1 if halted! */
static int actor_step_msg(Actor *ac, Msg *msg) {
  ActorSlot *sl = &g_actor_slots[ac->slot_idx];
  g_vm.a = sl->stack_a;
  g_vm.b = sl->stack_b;
  V av[256];
  int nargs = msg->slab->nroots;
  slab_unpack(msg->slab, av, &g_vm.a);
  slab_free(msg->slab); free(msg);

  V res = (g_vm.use_jit && CL_HAS_JIT) ? jit_run_closure(ac->cur_fn, av, nargs) : interp_call(ac->cur_fn, av, nargs, 0, 0);
  V *a_hi = g_vm.a, *b_hi = g_vm.out_b;
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);

  if (IS(res, FN) && FN_OF(res)->id == g_become_tag_fid) {
    V next_fn = UPVAL(res, 0);
    int nb = 1 - ac->bank;
    V *bank_hi = (nb == 0) ? sl->state_bank[1] : sl->stack_a;
    MoveCtx m = { sl->state_bank[0], sl->end, sl->state_bank[nb], 0, bank_hi, 0 };
    ac->cur_fn = move_obj(&m, next_fn);
    g_ts.moved_words += (uint64_t)(m.to - sl->state_bank[nb]);
    poison_mem(sl->state_bank[ac->bank], ac->state_hi);
    poison_mem(sl->stack_a, a_hi > sl->stack_a ? a_hi : sl->stack_a);
    poison_mem(sl->stack_b, b_hi > sl->stack_b ? b_hi : sl->stack_b);
    ac->bank = nb;
    ac->state_hi = m.to;
    return 0;
  }

  MsgSlab *rslab = slab_pack(&res, 1, g_vm.file, g_vm.line, 0);
  poison_mem(sl->state_bank[ac->bank], ac->state_hi);
  poison_mem(sl->stack_a, a_hi > sl->stack_a ? a_hi : sl->stack_a);
  poison_mem(sl->stack_b, b_hi > sl->stack_b ? b_hi : sl->stack_b);

  mu_lock(&ac->mu);
  ac->result_slab = rslab;
  ac->done = 1;
  Msg *rem = ac->q_head; ac->q_head = ac->q_tail = 0;
  cv_bcast(&ac->done_cv);
  mu_unlock(&ac->mu);
  while (rem) { Msg *nx = rem->next; slab_free(rem->slab); free(rem); rem = nx; }
  wake_waiters(ac);
  return 1;
}

static SOME_BUILDS void actor_fail_finish(Actor *ac) {
  ac->failed = 1;
  mu_lock(&ac->mu);
  ac->done = 1;
  Msg *rem = ac->q_head; ac->q_head = ac->q_tail = 0;
  cv_bcast(&ac->done_cv);
  mu_unlock(&ac->mu);
  while (rem) { Msg *nx = rem->next; slab_free(rem->slab); free(rem); rem = nx; }
  wake_waiters(ac);
}

/* Runs `body(arg)` with a TaskCatch armed. Returns 1 on success; on `fail` returns 0 with
 * the message + traceback strdup'd into *err. The previous catch is restored either way. */
static int catch_run(void (*body)(void *), void *arg, char **err) {
#ifndef __wasm__
  TaskCatch tc, *outer = g_task_catch;
  tc.err[0] = 0; g_task_catch = &tc;
  if (setjmp(tc.jb)) { g_task_catch = outer; *err = strdup(tc.err); return 0; }
  body(arg);
  g_task_catch = outer;
#else
  (void)err; body(arg);
#endif
  return 1;
}

typedef struct { Actor *ac; Msg *msg; V res; int halted; } TaskRun;
static SOME_BUILDS void actor_turn_body(void *p) { TaskRun *r = p; r->halted = actor_step_msg(r->ac, r->msg); }
static void task_thunk_body(void *p) {
  TaskRun *r = p;
  r->res = (g_vm.use_jit && CL_HAS_JIT) ? jit_run_closure(r->ac->cur_fn, 0, 0) : interp_call(r->ac->cur_fn, 0, 0, 0, 0);
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
}
/* Runs a task's thunk to completion: packs its result into ac->result_slab, or on `fail`
 * sets ac->failed and ac->err (message + traceback). */
static void task_run_body(Actor *ac) {
  TaskRun r = { ac, 0, NIL, 0 };
  if (!catch_run(task_thunk_body, &r, &ac->err)) { ac->failed = 1; return; }
  Fn *cf = IS(ac->cur_fn, FN) ? FN_OF(ac->cur_fn) : 0;
  ac->result_slab = slab_pack(&r.res, 1, cf && cf->file ? cf->file : g_vm.file, cf ? cf->line : 0, 0);
}

#if CL_HAS_THREADS
static void *actor_thread_main(void *arg) {
  Actor *ac = (Actor *)arg;
  g_vm = g_boot_vm;
  g_cur_actor_id = ac->id;
  ac->slot_idx = g_actor_thread_slot = acquire_actor_slot();
  actor_bind_vm(ac);
  ActorSlot *sl = &g_actor_slots[ac->slot_idx];
  ac->bank = 0;
  ac->state_hi = sl->state_bank[0];
  slab_unpack(ac->init_slab, &ac->cur_fn, &ac->state_hi);
  slab_free(ac->init_slab); ac->init_slab = 0;

  for (;;) {
    mu_lock(&ac->mu);
    while (!ac->q_head) cv_wait(&ac->q_cv, &ac->mu);
    Msg *msg = ac->q_head;
    ac->q_head = msg->next;
    if (!ac->q_head) ac->q_tail = 0;
    mu_unlock(&ac->mu);
    TaskRun r = { ac, msg, NIL, 0 };
    char *err = 0;
    if (!catch_run(actor_turn_body, &r, &err)) {
      free(ac->err); ac->err = err;
      actor_fail_finish(ac);
      break;
    }
    if (r.halted) break;
  }

  ts_flush();
  free(g_vm.buf); g_vm.buf = 0;
  fd_close_all(g_vm.fds, g_vm.nfds); g_vm.fds = 0; g_vm.nfds = g_vm.cap_fds = 0;
  jit_free_thread();
  int sidx = ac->slot_idx; ac->slot_idx = -1;
  release_actor_slot(sidx);
  return 0;
}
#endif

/* g_actors is realloc'd as it grows, so every lookup must hold g_actor_mu. */
static Actor *actor_by_id(int id) {
  mu_lock(&g_actor_mu);
  Actor *ac = (id > 0 && id <= g_nactors) ? g_actors[id] : 0;
  mu_unlock(&g_actor_mu);
  return ac;
}

static Actor *actor_of_val(V v, const char *who, const char *f, int ln, V *fp) {
  if (!IS(v, FN) || FN_OF(v)->id != g_actor_send_fid)
    BAD("%s expects an actor closure, got %s", who, shown(v));
  Actor *ac = actor_by_id((int)NUM(UPVAL(v, 0)));
  NEED(ac, "invalid actor handle");
  return ac;
}

static Actor *actor_new_shell(void) {
  Actor *ac = calloc(1, sizeof(Actor));
  ac->slot_idx = -1;
  mu_init(&ac->mu); cv_init(&ac->q_cv); cv_init(&ac->done_cv);
  mu_lock(&g_actor_mu);
  int id = ++g_nactors;
  if (id >= g_cap_actors) {
    g_cap_actors = g_cap_actors ? 2 * g_cap_actors : 64;
    g_actors = realloc(g_actors, (size_t)g_cap_actors * sizeof(Actor *));
  }
  g_actors[id] = ac;
  ac->id = id;
  mu_lock(&g_sym_mu);
  V *cl = alloc_shared_perm(3);
  mu_unlock(&g_sym_mu);
  cl[0] = HDR(FN, 1); cl[1] = (V)(uintptr_t)g_actor_send_fn; cl[2] = INT(id);
  ac->send_clos = (V)(uintptr_t)cl;
  mu_unlock(&g_actor_mu);
  return ac;
}

/* ---- One task lifecycle, shared by worker threads, inline runs on main, and wasm ---- */
/* First run: take a slot, bind its stacks and the spawner's fd snapshot, unpack the thunk. */
static ActorSlot *task_slot_start(Actor *ac) {
  ac->slot_idx = acquire_actor_slot();
  actor_bind_vm(ac);
  g_vm.fds = ac->task_fds; g_vm.nfds = ac->task_nfds; g_vm.cap_fds = ac->task_cap_fds;
  ac->task_fds = 0; ac->task_nfds = ac->task_cap_fds = 0;
  ActorSlot *sl = &g_actor_slots[ac->slot_idx];
  g_vm.a = sl->stack_a; g_vm.b = sl->stack_b;
  g_vm.buf = 0; g_vm.blen = g_vm.bcap = 0;
  slab_unpack(ac->init_slab, &ac->cur_fn, &g_vm.a);
  slab_free(ac->init_slab); ac->init_slab = 0;
  ac->failed = 0; ac->err = 0;
  return sl;
}
/* Finished: poison its dead stacks (-DPOISON), close its fds, free its buffers, give the slot back. */
static void task_slot_finish(Actor *ac) {
  ActorSlot *sl = &g_actor_slots[ac->slot_idx];
  V *a_hi = g_vm.a, *b_hi = g_vm.out_b;
  poison_mem(sl->stack_a, a_hi > sl->stack_a ? a_hi : sl->stack_a);
  poison_mem(sl->stack_b, b_hi > sl->stack_b ? b_hi : sl->stack_b);
  fd_close_all(g_vm.fds, g_vm.nfds);
  g_vm.fds = 0; g_vm.nfds = g_vm.cap_fds = 0;
  sl->fds = 0; sl->nfds = sl->cap_fds = 0; sl->io_err[0] = 0; sl->has_vm = 0;
  free(g_vm.buf); g_vm.buf = 0;
  int si = ac->slot_idx; ac->slot_idx = -1; release_actor_slot(si);
}
/* Mark done and wake everyone awaiting it: parked tasks via wait queues, threads via g_task_cv. */
static void task_mark_done(Actor *ac) {
  mu_lock(&g_task_mu);
  ac->task_state = TASK_DONE;
  g_task_active--;
  wake_waiters_locked(ac);
  cv_bcast(&g_task_cv);
  mu_unlock(&g_task_mu);
}
/* Runs a not-yet-started task to completion right here, then restores the caller's Vm: used
 * when the main thread awaits a queued task, and for every task on wasm. The task borrows the
 * caller's perm arena, since JIT IR made while it runs outlives its slot (see TaskWorker.perm). */
static void task_run_here(Actor *ac) {
  Vm saved_vm = g_vm;
  int saved_id = g_cur_actor_id, saved_sl = g_cur_actor_slot;
  task_slot_start(ac);
  g_vm.perm = saved_vm.perm; g_vm.perm_base = saved_vm.perm_base; g_vm.perm_limit = saved_vm.perm_limit;
  task_run_body(ac);
  saved_vm.perm = g_vm.perm;
  task_slot_finish(ac);
  g_vm = saved_vm; g_cur_actor_id = saved_id; g_cur_actor_slot = saved_sl;
  task_mark_done(ac);
}

#if CL_HAS_THREADS
static void *task_worker_main(void *arg);
static void task_workers_start(void) {
  mu_lock(&g_task_mu);
  if (g_workers_started) { mu_unlock(&g_task_mu); return; }
  long nc = sysconf(_SC_NPROCESSORS_ONLN);
  if (nc < 1) nc = 1;
  if (nc > TASK_WORKERS) nc = TASK_WORKERS;
  g_worker_count = (int)nc;
  atomic_store(&g_worker_shutdown, 0);
  for (int i = 0; i < g_worker_count; i++) {
    g_workers[i].idx = i;
    g_workers[i].q_head = g_workers[i].q_tail = 0;
    int ps = g_workers[i].perm_slot = acquire_actor_slot();
    g_workers[i].perm = g_actor_slots[ps].perm_base;
    g_workers[i].perm_limit = g_actor_slots[ps].state_bank[0];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)2 << 20);
    if (pthread_create(&g_workers[i].th, &attr, task_worker_main, &g_workers[i]) != 0) {
      pthread_attr_destroy(&attr);
      mu_unlock(&g_task_mu);
      fail_at(0, 0, 0, "failed to spawn task worker thread");
    }
    pthread_attr_destroy(&attr);
  }
  g_workers_started = 1;
  mu_unlock(&g_task_mu);
}
static TaskLive *task_live_get(TaskWorker *w) {
  TaskLive *lv = w->live_free;
  if (lv) { w->live_free = lv->free_next; memset(&lv->ctx, 0, sizeof lv->ctx); return lv; }
  lv = calloc(1, sizeof *lv);
  lv->cstack = malloc(TASK_CSTACK);
  if (!lv->cstack) fail_at(0, 0, 0, "out of memory allocating task C stack");
  return lv;
}
static void task_live_put(TaskWorker *w, TaskLive *lv) { lv->free_next = w->live_free; w->live_free = lv; }
static void task_trampoline(void) {
  Actor *t = g_current_task;
  task_run_body(t);
  task_mark_done(t);
  swapcontext(&t->live->ctx, &g_cur_worker->sched);
}
static void task_worker_run(TaskWorker *w, Actor *t) {
  ActorSlot *sl;
  g_worker_idx = w->idx;
  g_cur_worker = w;
  g_current_task = t;
  if (!t->live) {
    t->live = task_live_get(w);
    sl = task_slot_start(t);
    sl->vm = g_vm; sl->has_vm = 1;
    getcontext(&t->live->ctx);
    t->live->ctx.uc_stack.ss_sp = t->live->cstack;
    t->live->ctx.uc_stack.ss_size = TASK_CSTACK;
    t->live->ctx.uc_link = 0;
    makecontext(&t->live->ctx, task_trampoline, 0);
  } else {
    sl = &g_actor_slots[t->slot_idx];
    g_vm = sl->vm;
    g_cur_actor_id = t->id; g_cur_actor_slot = t->slot_idx;
  }
  g_vm.perm = g_vm.perm_base = w->perm; g_vm.perm_limit = w->perm_limit;
  TaskCatch *own = g_task_catch;
  g_task_catch = t->catch;
  swapcontext(&w->sched, &t->live->ctx);
  t->catch = g_task_catch; g_task_catch = own;
  w->perm = g_vm.perm;
  sl = &g_actor_slots[t->slot_idx];
  sl->vm = g_vm; sl->has_vm = 1;
  if (t->task_state == TASK_DONE) {
    task_slot_finish(t);
    TaskLive *lv = t->live; t->live = 0; task_live_put(w, lv);
  }
  g_vm = g_boot_vm;
  g_cur_actor_id = 0; g_cur_actor_slot = -1;
  g_current_task = 0;
}
static void *task_worker_main(void *arg) {
  TaskWorker *w = (TaskWorker *)arg;
  g_worker_idx = w->idx;
  g_cur_worker = w;
  g_vm = g_boot_vm;
  getcontext(&w->sched);
  for (;;) {
    mu_lock(&g_task_mu);
    while (!w->q_head && !atomic_load(&g_worker_shutdown)) cv_wait(&g_task_cv, &g_task_mu);
    if (atomic_load(&g_worker_shutdown) && !w->q_head) { mu_unlock(&g_task_mu); break; }
    Actor *t = w->q_head;
    w->q_head = t->task_next;
    if (!w->q_head) w->q_tail = 0;
    t->task_next = 0; t->in_runq = 0;
    if (t->task_state == TASK_QUEUED) t->task_state = TASK_RUNNING;
    mu_unlock(&g_task_mu);
    if (t->task_state == TASK_DONE) continue;
    task_worker_run(w, t);
  }
  ts_flush();
  g_current_task = 0; g_cur_worker = 0;
  jit_free_thread();
  return 0;
}
static void task_workers_stop(void) {
  if (!g_workers_started) return;
  mu_lock(&g_task_mu);
  while (g_task_active > 0) cv_wait(&g_task_cv, &g_task_mu);
  atomic_store(&g_worker_shutdown, 1);
  cv_bcast(&g_task_cv);
  mu_unlock(&g_task_mu);
  for (int i = 0; i < g_worker_count; i++) {
    TaskWorker *w = &g_workers[i];
    pthread_join(w->th, 0);
    while (w->live_free) { TaskLive *lv = w->live_free; w->live_free = lv->free_next; free(lv->cstack); free(lv); }
    release_actor_slot(w->perm_slot); w->perm_slot = -1;
  }
  g_workers_started = 0; g_worker_count = 0; g_next_worker = 0;
}
static void task_drain(void) {
  mu_lock(&g_task_mu);
  while (g_task_active > 0) cv_wait(&g_task_cv, &g_task_mu);
  mu_unlock(&g_task_mu);
}
static V rt_task_spawn(V thunk, const char *f, int ln, V *fp) {
  if (!IS(thunk, FN) || FN_OF(thunk)->id == g_become_tag_fid)
    BAD("spawn expects a closure, got %s", shown(thunk));
  MsgSlab *islab = slab_pack_opt(&thunk, 1, f, ln, fp, 1);
  size_t snap_n = 0, snap_cap = 0;
  Fd *snap = fd_snapshot(&snap_n, &snap_cap);
  if (!snap && errno) { slab_free(islab); BAD("spawn: cannot snapshot file descriptors: %s", strerror(errno)); }
  task_workers_start();
  Actor *ac = actor_new_shell();
  ac->is_task = 1;
  ac->task_state = TASK_QUEUED;
  ac->init_slab = islab;
  ac->task_fds = snap; ac->task_nfds = snap_n; ac->task_cap_fds = snap_cap;
  mu_lock(&g_task_mu);
  ac->worker = g_next_worker; /* round-robin; spawns race from many threads, so under the lock */
  g_next_worker = (g_next_worker + 1) % g_worker_count;
  ac->wait_head = ac->wait_tail = 0;
  ac->in_runq = 0; ac->parked = 0;
  task_enqueue_locked(ac);
  g_task_active++;
  cv_bcast(&g_task_cv);
  mu_unlock(&g_task_mu);
  return ac->send_clos;
}
static void task_unlink_worker_locked(Actor *ac) {
  if (!ac->in_runq) return;
  TaskWorker *w = &g_workers[ac->worker];
  Actor **pp = &w->q_head, *prev = 0;
  while (*pp) {
    if (*pp == ac) {
      *pp = ac->task_next;
      if (w->q_tail == ac) w->q_tail = prev;
      ac->task_next = 0; ac->in_runq = 0;
      return;
    }
    prev = *pp; pp = &(*pp)->task_next;
  }
  ac->in_runq = 0;
}
static void task_wait_on(Actor *target) {
  Actor *self = g_current_task;
  for (;;) {
    mu_lock(&g_task_mu);
    int done = target->is_task ? (target->task_state == TASK_DONE) : (int)atomic_load(&target->done);
    if (done) { mu_unlock(&g_task_mu); return; }
    Waiter w; w.next = 0; w.task = self; w.target = target; w.fired = 0;
    if (target->wait_tail) target->wait_tail->next = &w; else target->wait_head = &w;
    target->wait_tail = &w;
    self->parked = 1;
    mu_unlock(&g_task_mu);
    ActorSlot *sl = &g_actor_slots[self->slot_idx];
    sl->vm = g_vm; sl->has_vm = 1;
    swapcontext(&self->live->ctx, &g_cur_worker->sched);
  }
}
#else
static void task_unlink_locked(Actor *ac) {
  Actor **pp = &g_task_head, *prev = 0;
  while (*pp) {
    if (*pp == ac) {
      *pp = ac->task_next;
      if (g_task_tail == ac) g_task_tail = prev;
      ac->task_next = 0;
      return;
    }
    prev = *pp;
    pp = &(*pp)->task_next;
  }
}

static void task_run_inline(Actor *ac) {
  for (;;) {
    mu_lock(&g_task_mu);
    if (ac->task_state == TASK_DONE) { mu_unlock(&g_task_mu); return; }
    if (ac->task_state == TASK_QUEUED) {
      task_unlink_locked(ac);
      ac->task_state = TASK_RUNNING;
      mu_unlock(&g_task_mu);
      task_run_here(ac);
      return;
    }
    if (ac->id == g_cur_actor_id) {
      mu_unlock(&g_task_mu);
      fail_at(g_vm.file, g_vm.line, 0, "task cannot await itself");
    }
    cv_wait(&g_task_cv, &g_task_mu);
    mu_unlock(&g_task_mu);
  }
}

static void task_drain(void) {
  for (;;) {
    mu_lock(&g_task_mu);
    Actor *t = g_task_head;
    if (!t) { mu_unlock(&g_task_mu); return; }
    g_task_head = t->task_next;
    if (!g_task_head) g_task_tail = 0;
    t->task_next = 0;
    t->task_state = TASK_RUNNING;
    mu_unlock(&g_task_mu);
    task_run_here(t);
  }
}

static V rt_task_spawn(V thunk, const char *f, int ln, V *fp) {
  if (!IS(thunk, FN) || FN_OF(thunk)->id == g_become_tag_fid)
    BAD("spawn expects a closure, got %s", shown(thunk));
  MsgSlab *islab = slab_pack_opt(&thunk, 1, f, ln, fp, 1);
  size_t snap_n = 0, snap_cap = 0;
  Fd *snap = fd_snapshot(&snap_n, &snap_cap);
  if (!snap && errno) { slab_free(islab); BAD("spawn: cannot snapshot file descriptors: %s", strerror(errno)); }
  Actor *ac = actor_new_shell();
  ac->task_fds = snap; ac->task_nfds = snap_n; ac->task_cap_fds = snap_cap;
  ac->is_task = 1;
  ac->task_state = TASK_QUEUED;
  ac->init_slab = islab;
  mu_lock(&g_task_mu);
  ac->task_next = 0;
  if (g_task_tail) g_task_tail->task_next = ac; else g_task_head = ac;
  g_task_tail = ac;
  g_task_active++;
  mu_unlock(&g_task_mu);
  return ac->send_clos;
}

static void task_workers_stop(void) { }
#endif
static V rt_actor_create(V init_fn, const char *f, int ln, V *fp) {
  if (!IS(init_fn, FN) || FN_OF(init_fn)->id == g_become_tag_fid)
    BAD("actor expects a closure, got %s", shown(init_fn));
  MsgSlab *islab = slab_pack(&init_fn, 1, f, ln, fp);
  Actor *ac = actor_new_shell();
  ac->init_slab = islab;

#if CL_HAS_THREADS
  pthread_t th;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, (size_t)2 << 20);
  if (pthread_create(&th, &attr, actor_thread_main, ac) != 0) {
    pthread_attr_destroy(&attr);
    BAD("actor failed to spawn OS thread");
  }
  pthread_attr_destroy(&attr);
#endif
  return ac->send_clos;
}

static V rt_actor_become(V next_fn, const char *f, int ln, V *fp) {
  if (!IS(next_fn, FN) || FN_OF(next_fn)->id == g_become_tag_fid)
    BAD("become expects a closure, got %s", shown(next_fn));
  V *p = g_vm.a; g_vm.a += 3;
  p[0] = HDR(FN, 1); p[1] = (V)(uintptr_t)g_become_tag_fn; p[2] = next_fn;
  return (V)(uintptr_t)p;
}

static V rt_actor_self(void) {
  if (g_cur_actor_id <= 0) return NIL;
  return actor_by_id(g_cur_actor_id)->send_clos;
}

static V rt_actor_send(V self_v, const V *args, int nargs, const char *f, int ln, V *fp) {
  Actor *ac = actor_of_val(self_v, "actor send", f, ln, fp);
  if (ac->is_task) return self_v;
  MsgSlab *ms = slab_pack(args, nargs, f, ln, fp);
  Msg *m = malloc(sizeof(Msg));
  m->next = 0; m->slab = ms;
  mu_lock(&ac->mu);
  if (ac->done) {
    mu_unlock(&ac->mu);
    slab_free(ms); free(m);
    return self_v;
  }
  if (ac->q_tail) ac->q_tail->next = m; else ac->q_head = m;
  ac->q_tail = m;
  cv_signal(&ac->q_cv);
  mu_unlock(&ac->mu);
  if (ac->is_channel) wake_waiters(ac);
  return self_v;
}

static V rt_await_actor(V act_v, const char *who, const char *f, int ln, V *fp) {
  io_clear();
  Actor *ac = actor_of_val(act_v, who, f, ln, fp);
  if (ac->id == g_cur_actor_id) BAD("%s cannot await itself", who);
  if (ac->is_channel) BAD("%s cannot await a channel (use receive/select)", who);
#if CL_HAS_THREADS
  if (g_current_task) {
    task_wait_on(ac);
  } else if (ac->is_task) {
    int claimed = 0;
    mu_lock(&g_task_mu);
    if (ac->task_state == TASK_QUEUED) {
      task_unlink_worker_locked(ac);
      ac->task_state = TASK_RUNNING;
      claimed = 1;
    } else while (ac->task_state != TASK_DONE) cv_wait(&g_task_cv, &g_task_mu);
    mu_unlock(&g_task_mu);
    if (claimed) task_run_here(ac);
  } else {
    mu_lock(&ac->mu);
    while (!ac->done) cv_wait(&ac->done_cv, &ac->mu);
    mu_unlock(&ac->mu);
  }
#else
  if (ac->is_task) {
    task_run_inline(ac);
  } else {
    task_drain();
    while (!ac->done) {
      int progressed = 0;
      task_drain();
      for (int i = 1; i <= g_nactors; i++) {
        Actor * cur = g_actors[i];
        if (!cur || cur->is_task || cur->done || !cur->q_head) continue;
        progressed = 1;
        Msg *msg = cur->q_head;
        cur->q_head = msg->next;
        if (!cur->q_head) cur->q_tail = 0;
        Vm saved_vm = g_vm;
        int saved_id = g_cur_actor_id, saved_sl = g_cur_actor_slot;
        if (cur->slot_idx < 0) {
          cur->slot_idx = acquire_actor_slot();
          actor_bind_vm(cur);
          cur->bank = 0;
          cur->state_hi = g_actor_slots[cur->slot_idx].state_bank[0];
          slab_unpack(cur->init_slab, &cur->cur_fn, &cur->state_hi);
          slab_free(cur->init_slab); cur->init_slab = 0;
        } else {
          actor_bind_vm(cur);
        }
        int halted = actor_step_msg(cur, msg);
        saved_vm.perm        = g_vm.perm;
        {
          ActorSlot *asl = &g_actor_slots[cur->slot_idx];
          asl->fds = g_vm.fds; asl->nfds = g_vm.nfds; asl->cap_fds = g_vm.cap_fds;
          memcpy(asl->io_err, g_vm.io_err, sizeof asl->io_err);
          if (halted) {
            int si = cur->slot_idx; cur->slot_idx = -1;
            fd_close_all(asl->fds, asl->nfds);
            asl->fds = 0; asl->nfds = asl->cap_fds = 0; asl->io_err[0] = 0;
            release_actor_slot(si);
          }
        }
        g_vm = saved_vm; g_cur_actor_id = saved_id; g_cur_actor_slot = saved_sl;
        if (ac->done) break;
      }
      if (!progressed && !ac->done) BAD("await deadlocked: actor has no queued messages");
    }
  }
#endif
  if (ac->failed) {
    snprintf(g_vm.io_err, sizeof g_vm.io_err, "%s", ac->err ? ac->err : "");
    return NIL;
  }
  if (!ac->result_slab) { io_fail_msg("await: task completed with no result"); return NIL; }
  V rv = NIL;
  slab_unpack(ac->result_slab, &rv, &g_vm.a);
  return rv;
}

static V select_pair(V handle, V value, V *fp) {
  V v = EMPTY_VEC;
  v = rt_grow(v, handle, 0, fp);
  v = rt_grow(v, value, 0, fp);
  return v;
}
static V select_take_actor(Actor *ac, V handle, V *fp) {
  V val = NIL;
  if (ac->failed) snprintf(g_vm.io_err, sizeof g_vm.io_err, "%s", ac->err ? ac->err : "");
  else if (ac->result_slab) slab_unpack(ac->result_slab, &val, &g_vm.a);
  return select_pair(handle, val, fp);
}
#if CL_HAS_THREADS
static void waiter_remove_locked(Actor *target, Waiter *w) {
  if (w->target != target) return;
  Waiter **pp = &target->wait_head, *prev = 0;
  while (*pp) {
    if (*pp == w) {
      *pp = w->next;
      if (target->wait_tail == w) target->wait_tail = prev;
      w->next = 0; w->target = 0;
      return;
    }
    prev = *pp; pp = &(*pp)->next;
  }
  w->target = 0;
}
#endif
static V rt_chan_create(const char *f, int ln, V *fp) {
  (void)f; (void)ln; (void)fp;
  Actor *ac = actor_new_shell();
  ac->is_channel = 1;
  return ac->send_clos;
}
static V rt_chan_recv(V ch, const char *f, int ln, V *fp) {
  io_clear();
  Actor *ac = actor_of_val(ch, "recv", f, ln, fp);
  NEED(ac->is_channel, "receive expects a channel, got %s", shown(ch));
#if CL_HAS_THREADS
  if (g_current_task) {
    Actor *self = g_current_task;
    for (;;) {
      mu_lock(&g_task_mu);
      mu_lock(&ac->mu);
      Msg *m = ac->q_head;
      if (m) {
        ac->q_head = m->next; if (!ac->q_head) ac->q_tail = 0;
        mu_unlock(&ac->mu); mu_unlock(&g_task_mu);
        V rv = NIL; slab_unpack(m->slab, &rv, &g_vm.a);
        slab_free(m->slab); free(m);
        return rv;
      }
      Waiter w; w.next = 0; w.task = self; w.target = ac; w.fired = 0;
      if (ac->wait_tail) ac->wait_tail->next = &w; else ac->wait_head = &w;
      ac->wait_tail = &w;
      self->parked = 1;
      mu_unlock(&ac->mu); mu_unlock(&g_task_mu);
      ActorSlot *sl = &g_actor_slots[self->slot_idx];
      sl->vm = g_vm; sl->has_vm = 1;
      swapcontext(&self->live->ctx, &g_cur_worker->sched);
    }
  }
  mu_lock(&ac->mu);
  while (!ac->q_head) cv_wait(&ac->q_cv, &ac->mu);
  Msg *m = ac->q_head; ac->q_head = m->next; if (!ac->q_head) ac->q_tail = 0;
  mu_unlock(&ac->mu);
  V rv = NIL; slab_unpack(m->slab, &rv, &g_vm.a);
  slab_free(m->slab); free(m);
  return rv;
#else
  mu_lock(&ac->mu);
  if (!ac->q_head) { mu_unlock(&ac->mu); BAD("receive would block on single-threaded Wasm"); }
  Msg *m = ac->q_head; ac->q_head = m->next; if (!ac->q_head) ac->q_tail = 0;
  mu_unlock(&ac->mu);
  V rv = NIL; slab_unpack(m->slab, &rv, &g_vm.a);
  slab_free(m->slab); free(m);
  return rv;
#endif
}
static V rt_select_prim(const V *a, int n, const char *f, int ln, V *fp) {
  io_clear();
  if (n < 1) BAD("select expects at least one awaitable handle");
  if (n > 64) BAD("select supports at most 64 handles");
  Actor *ts[64];
  for (int i = 0; i < n; i++) ts[i] = actor_of_val(a[i], "select", f, ln, fp);
  for (;;) {
    mu_lock(&g_task_mu);
    for (int i = 0; i < n; i++) {
      Actor *ac = ts[i];
      if (ac->is_channel) {
        mu_lock(&ac->mu);
        Msg *m = ac->q_head;
        if (m) {
          ac->q_head = m->next; if (!ac->q_head) ac->q_tail = 0;
          mu_unlock(&ac->mu); mu_unlock(&g_task_mu);
          V rv = NIL; slab_unpack(m->slab, &rv, &g_vm.a);
          slab_free(m->slab); free(m);
          return select_pair(a[i], rv, fp);
        }
        mu_unlock(&ac->mu);
      } else {
        int done = ac->is_task ? (ac->task_state == TASK_DONE) : (int)atomic_load(&ac->done);
        if (done) { mu_unlock(&g_task_mu); return select_take_actor(ac, a[i], fp); }
      }
    }
#if CL_HAS_THREADS
    if (g_current_task) {
      Actor *self = g_current_task;
      Waiter ws[64];
      for (int i = 0; i < n; i++) {
        ws[i].next = 0; ws[i].task = self; ws[i].target = ts[i]; ws[i].fired = 0;
        if (ts[i]->wait_tail) ts[i]->wait_tail->next = &ws[i]; else ts[i]->wait_head = &ws[i];
        ts[i]->wait_tail = &ws[i];
      }
      self->parked = 1;
      mu_unlock(&g_task_mu);
      ActorSlot *sl = &g_actor_slots[self->slot_idx];
      sl->vm = g_vm; sl->has_vm = 1;
      swapcontext(&self->live->ctx, &g_cur_worker->sched);
      mu_lock(&g_task_mu);
      for (int i = 0; i < n; i++) waiter_remove_locked(ts[i], &ws[i]);
      mu_unlock(&g_task_mu);
      continue;
    }
#endif
    mu_unlock(&g_task_mu);
    struct timespec poll_ts = { 0, 1000000L };
    nanosleep(&poll_ts, 0);
  }
}
#if CL_HAS_THREADS
static uint64_t task_now_ms(void) {
  struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}
static void *timer_thread_main(void *arg) {
  (void)arg;
  mu_lock(&g_timer_mu);
  for (;;) {
    if (atomic_load(&g_timer_stop) && !g_timers) break;
    if (!g_timers) {
      if (atomic_load(&g_timer_stop)) break;
      cv_wait(&g_timer_cv, &g_timer_mu);
      continue;
    }
    uint64_t now = task_now_ms();
    if (g_timers->deadline_ms > now) {
      uint64_t wait = g_timers->deadline_ms - now;
      struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
      uint64_t ns = (uint64_t)ts.tv_nsec + (wait % 1000ULL) * 1000000ULL;
      uint64_t sec = (uint64_t)ts.tv_sec + wait / 1000ULL + ns / 1000000000ULL;
      ts.tv_sec = (time_t)sec; ts.tv_nsec = (long)(ns % 1000000000ULL);
      cv_timedwait(&g_timer_cv, &g_timer_mu, &ts);
      continue;
    }
    TaskTimer *exp = 0;
    while (g_timers && g_timers->deadline_ms <= now) {
      TaskTimer *t = g_timers; g_timers = t->next; t->next = exp; exp = t;
    }
    mu_unlock(&g_timer_mu);
    mu_lock(&g_task_mu);
    for (TaskTimer *t = exp; t;) {
      TaskTimer *nx = t->next;
      Actor *task = t->task;
      if (task && task->parked) {
        task->parked = 0;
        if (!task->in_runq) task_enqueue_locked(task);
      }
      free(t); t = nx;
    }
    cv_bcast(&g_task_cv);
    mu_unlock(&g_task_mu);
    mu_lock(&g_timer_mu);
  }
  mu_unlock(&g_timer_mu);
  return 0;
}
static void timer_start_locked(void) {  /* under g_timer_mu: many workers may sleep at once */
  if (g_timer_started) return;
  g_timer_started = 1; atomic_store(&g_timer_stop, 0);
  pthread_attr_t attr; pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, (size_t)256 << 10);
  pthread_create(&g_timer_th, &attr, timer_thread_main, 0);
  pthread_attr_destroy(&attr);
}
static void timer_stop(void) {
  if (!g_timer_started) return;
  mu_lock(&g_timer_mu); atomic_store(&g_timer_stop, 1); cv_bcast(&g_timer_cv); mu_unlock(&g_timer_mu);
  pthread_join(g_timer_th, 0); g_timer_started = 0;
  while (g_timers) { TaskTimer *t = g_timers; g_timers = t->next; free(t); }
}
#endif
static V rt_sleep_prim(V ms_v, const char *f, int ln, V *fp) {
  NEED(IS_INT(ms_v), "sleep expects an integer millisecond count, got %s", shown(ms_v));
  int64_t ms = NUM(ms_v);
  if (ms < 0) BAD("sleep expects a non-negative count");
  if (ms == 0) return NIL;
#if CL_HAS_THREADS
  if (g_current_task) {
    Actor *self = g_current_task;
    mu_lock(&g_task_mu); self->parked = 1; mu_unlock(&g_task_mu);
    TaskTimer *tm = calloc(1, sizeof *tm);
    tm->deadline_ms = task_now_ms() + (uint64_t)ms; tm->task = self;
    mu_lock(&g_timer_mu);
    timer_start_locked();
    TaskTimer **pp = &g_timers;
    while (*pp && (*pp)->deadline_ms <= tm->deadline_ms) pp = &(*pp)->next;
    tm->next = *pp; *pp = tm;
    cv_signal(&g_timer_cv);
    mu_unlock(&g_timer_mu);
    ActorSlot *sl = &g_actor_slots[self->slot_idx];
    sl->vm = g_vm; sl->has_vm = 1;
    swapcontext(&self->live->ctx, &g_cur_worker->sched);
    return NIL;
  }
#endif
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000); ts.tv_nsec = (long)((ms % 1000) * 1000000L);
  while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
  return NIL;
}

static V rt_pipe_prim(const char *f, int ln, V *fp) {
  (void)f; (void)ln;
  io_clear();
#ifdef __wasm__
  BAD("pipe is not supported on WebAssembly"); return NIL;
#else
  int pfd[2];
  if (pipe(pfd) != 0) { io_fail("pipe", errno); return NIL; }
  for (int i = 0; i < 2; i++) {
    int fl = fcntl(pfd[i], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[i], F_SETFL, fl | O_NONBLOCK);
  }
  V hr = fd_alloc_slot(); Fd *fr = &g_vm.fds[hr >> 4];
  fr->kind = FD_OS; fr->os_fd = pfd[0]; fr->close_os = 1; fr->rw = 1;
  V hw = fd_alloc_slot(); Fd *fw = &g_vm.fds[hw >> 4];
  fw->kind = FD_OS; fw->os_fd = pfd[1]; fw->close_os = 1; fw->rw = 2;
  V v = EMPTY_VEC;
  v = rt_grow(v, hr, 0, fp);
  v = rt_grow(v, hw, 0, fp);
  return v;
#endif
}
#if CL_HAS_THREADS
#if CL_HAS_EPOLL
static void fd_poller_sync_locked(int os_fd) {
  int ev = 0;
  for (FdWait *w = g_fd_waits; w; w = w->next)
    if (w->os_fd == os_fd && !w->fired) ev |= (w->want_write ? EPOLLOUT : EPOLLIN);
  if (!ev) { epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, os_fd, 0); return; }
  struct epoll_event e; memset(&e, 0, sizeof e);
  e.events = (uint32_t)(ev | EPOLLERR | EPOLLHUP); e.data.fd = os_fd;
  if (epoll_ctl(g_epoll_fd, EPOLL_CTL_MOD, os_fd, &e) < 0)
    epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, os_fd, &e);
}
static void *fd_poller_main(void *arg) {
  (void)arg;
  struct epoll_event evs[64];
  for (;;) {
    int n = epoll_wait(g_epoll_fd, evs, 64, -1);
    if (n < 0) { if (errno == EINTR) continue; break; }
    int stop = 0;
    for (int i = 0; i < n; i++) {
      if (evs[i].data.fd == g_poll_event_fd) {
        uint64_t d; while (read(g_poll_event_fd, &d, 8) > 0) {}
        if (atomic_load(&g_poller_stop)) stop = 1;
        continue;
      }
      int fd = evs[i].data.fd; uint32_t ee = evs[i].events;
      mu_lock(&g_task_mu);
      if (atomic_load(&g_poller_stop)) { mu_unlock(&g_task_mu); stop = 1; break; }
      for (FdWait **pp = &g_fd_waits; *pp;) {
        FdWait *w = *pp;
        if (w->os_fd == fd && !w->fired) {
          uint32_t mask = w->want_write ? (EPOLLOUT | EPOLLERR | EPOLLHUP) : (EPOLLIN | EPOLLERR | EPOLLHUP);
          if (ee & mask) {
            *pp = w->next; w->next = 0; w->fired = 1;
            Actor *task = w->task;
            if (task && task->parked) {
              task->parked = 0;
              if (!task->in_runq) task_enqueue_locked(task);
            }
            continue;
          }
        }
        pp = &(*pp)->next;
      }
      fd_poller_sync_locked(fd);
      cv_bcast(&g_task_cv);
      mu_unlock(&g_task_mu);
    }
    if (stop) break;
  }
  return 0;
}
static void fd_poller_start_locked(void) {
  if (g_poller_started) return;
  g_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  g_poll_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (g_epoll_fd < 0 || g_poll_event_fd < 0) {
    if (g_epoll_fd >= 0) close(g_epoll_fd);
    if (g_poll_event_fd >= 0) close(g_poll_event_fd);
    g_epoll_fd = g_poll_event_fd = -1;
    return;
  }
  struct epoll_event ev; memset(&ev, 0, sizeof ev);
  ev.events = EPOLLIN; ev.data.fd = g_poll_event_fd;
  epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_poll_event_fd, &ev);
  atomic_store(&g_poller_stop, 0);
  pthread_attr_t attr; pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, (size_t)256 << 10);
  pthread_create(&g_poll_th, &attr, fd_poller_main, 0);
  pthread_attr_destroy(&attr);
  g_poller_started = 1;
}
static void fd_poller_stop(void) {
  if (!g_poller_started) return;
  atomic_store(&g_poller_stop, 1);
  uint64_t one = 1; write(g_poll_event_fd, &one, 8);
  pthread_join(g_poll_th, 0);
  close(g_poll_event_fd); close(g_epoll_fd);
  g_poll_event_fd = g_epoll_fd = -1; g_poller_started = 0;
  g_fd_waits = 0;
}
#else
static void fd_poller_start_locked(void) { }
static void fd_poller_stop(void) { }
#endif
static int fd_wait_fd(int os_fd, int want_write, const char *f, int ln, V *fp) {
  (void)f; (void)ln; (void)fp;
  Actor *self = g_current_task;
  if (self) {
    mu_lock(&g_task_mu);
#if CL_HAS_EPOLL
    fd_poller_start_locked();
    if (!g_poller_started) { mu_unlock(&g_task_mu); io_fail_msg("fd wait: epoll unavailable"); return 0; }
#else
    mu_unlock(&g_task_mu);
#endif
#if CL_HAS_EPOLL
    FdWait w; w.next = g_fd_waits; w.task = self; w.os_fd = os_fd; w.want_write = want_write; w.fired = 0;
    g_fd_waits = &w;
    fd_poller_sync_locked(os_fd);
    self->parked = 1;
    mu_unlock(&g_task_mu);
    ActorSlot *sl = &g_actor_slots[self->slot_idx];
    sl->vm = g_vm; sl->has_vm = 1;
    swapcontext(&self->live->ctx, &g_cur_worker->sched);
    mu_lock(&g_task_mu);
    if (!w.fired) {
      FdWait **pp = &g_fd_waits;
      while (*pp) { if (*pp == &w) { *pp = w.next; break; } pp = &(*pp)->next; }
      fd_poller_sync_locked(os_fd);
    }
    mu_unlock(&g_task_mu);
    return 1;
#else
    mu_unlock(&g_task_mu);
    return 0;
#endif
  }
  struct pollfd pfd; pfd.fd = os_fd; pfd.events = want_write ? POLLOUT : POLLIN; pfd.revents = 0;
  for (;;) {
    int r = poll(&pfd, 1, -1);
    if (r > 0) return 1;
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) { io_fail("poll", errno); return 0; }
  }
}
#else
static int fd_wait_fd(int os_fd, int want_write, const char *f, int ln, V *fp) {
  (void)os_fd; (void)want_write; (void)f; (void)ln; (void)fp;
  io_fail_msg("fd wait unsupported"); return 0;
}
#endif

/* ------------------------------------------------------------- Top-level, Prelude & CLI */
static V *reserve_mem(size_t bytes) {
#ifdef __wasm__
  void *p = malloc(bytes + 64);
  if (!p) { fputs("out of wasm linear memory\n", stderr); exit(1); }
  return (V *)(((uintptr_t)p + 63u) & ~(uintptr_t)63u);
#else
  char *p = mmap(0, bytes + 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) { perror("mmap"); exit(1); }
  mprotect(p + bytes, 65536, PROT_NONE);
  return (V *)(uintptr_t)p;
#endif
}

static V run_closure(V f, V args, int keep) {
  V av[256]; int n = 0;
  for (V l = args; l != EMPTY; l = TAIL(l)) { if (n == 256) FAIL("too many arguments"); av[n++] = HEAD(l); }
  g_vm.a = g_vm.stack_a; g_vm.b = g_vm.top_b;
  V r = (g_vm.use_jit && CL_HAS_JIT) ? jit_run_closure(f, av, n) : interp_call(f, av, n, 0, 0);
  if (keep) g_vm.top_b = g_vm.out_b;
  else poison_mem(g_vm.top_b, g_vm.out_b);
  return r;
}

static List *g_mod_defs;  /* while a module runs: the names it defines, in order */
static V g_mod_value;     /* ... and the value of its last statement, if that is an expression */
static Cell **g_prelude_cells;  /* each symbol's cell right after the prelude (by g_syms slot) */
typedef struct { char *key, *path; V value; int loading; } Module;
static Module *g_mods;          /* every imported (or running) file, by realpath or loader name */
static size_t g_nmods, g_cap_mods;
static char **g_load_path;      /* COSL_PATH, then cosl_add_path directories */
static size_t g_nload_path;
static V module_namespace(V names_list);

/* `val`, moved where it lives as long as the program (globals outlive every stack). */
static V permanent(V val) {
  V *hp = heap_ptr(val);
  if (hp && hp >= g_shared_perm_limit) {
    size_t log_cap = (size_t)(g_vm.top_b - g_vm.stack_b) * 2 + 64;
    V *lbuf = malloc(log_cap * sizeof(V));
    MoveCtx m = { g_shared_perm_limit, g_vm.top_b, g_vm.perm, lbuf, g_vm.perm_limit, 0 };
    val = move_obj(&m, val);
    while (m.log > lbuf) { V h = *--m.log; *P(*--m.log) = h; }
    free(lbuf);
    g_vm.perm = m.to;
  }
  return val;
}
static void define_global(V name, V val, int macro, int prel) {
  val = permanent(val);
  Cell *c = cell_of(name);
  if (c->value || c->lazy) {
    if (!c->prelude) FAIL("'%s' is already defined", S_SYM(name)->text);
    S_SYM(name)->cell = 0; c = cell_of(name);
  }
  c->value = val; c->macro = macro; c->prelude = prel;
  if (g_mod_defs && !prel) plist_add(g_mod_defs, name);
}

static char *slurp_file(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  char *t = 0; *n = 0; size_t got;
  do { t = realloc(t, *n + 65536); *n += got = fread(t + *n, 1, 65536, f); } while (got);
  if (ferror(f)) { free(t); t = 0; }
  fclose(f);
  return t;
}

static void load_source(const char *text, size_t n, int prel);
static V import_module(V form);
static V import_module_named(const char *name, int required);
static void import_splice(V ns);
static int module_root(const char *path);
static V root_perm(V v);
static inline int is_import_form(V e) { return IS(e, PAIR) && HEAD(e) == s_import; }
/* A file's top-level definitions are visible in the whole file, before them too, as with any
 * global: a top-level `length (x) = ...` makes every `length` in the file yours, the primitive
 * included (which stays `%length`). So each name a statement defines gets the file's own cell
 * before anything compiles (a prelude name too: the prelude's stays the prelude's). */
static void declare_global(V name) {
  if (!IS(name, SYM)) return;
  Cell *c = S_SYM(name)->cell;
  if (c && !c->prelude) return;
  S_SYM(name)->cell = 0;
  cell_of(name);
}
static void declare_statement(V st) {
  if (IS(st, PAIR) && HEAD(st) == s_let && TAIL(st) != EMPTY && IS(SECOND(st), SYM)) declare_global(SECOND(st));
}
static void exec_top(V prog, int prel) {
  for (V l = TAIL(prog); l != EMPTY; l = TAIL(l)) declare_statement(HEAD(l));
  for (V l = TAIL(prog); l != EMPTY; l = TAIL(l)) {
    V e = let_self_sugar(expand_form(0, HEAD(l)));
    V h = IS(e, PAIR) ? HEAD(e) : 0;
    if (h && LEN(e)) g_vm.line = (int)LEN(e);
    int lk = classify_let_stmt(e, 0);
    if (lk == ST_LET_VAL && is_import_form(let_val_rhs(e))) {   /* v = import "name" */
      V nm = check_name(SECOND(e)); int ln = g_vm.line;
      V v = import_module(let_val_rhs(e));
      g_vm.line = ln; define_global(nm, v, 0, prel);
    } else if (lk == ST_LET_VAL) {
      V nm = check_name(SECOND(e)); int ln = g_vm.line;
      V v = run_closure(make_closed_fn(0, EMPTY, let_val_rhs(e)), EMPTY, 1);
      g_vm.line = ln; define_global(nm, v, IS(v, FN) && FN_OF(v)->is_macro, prel);
    } else if (lk == ST_LET_FN) {
      V nm, ps, bd; split_fn_form(e, &nm, &ps, &bd); int ln = g_vm.line;
      V f = make_closed_fn(nm, ps, bd);
      g_vm.line = ln; define_global(nm, f, FN_OF(f)->is_macro, prel);
    } else if (h == s_import) {                                   /* import "name": splice it in */
      import_splice(import_module(e));
    } else if (h == s_defer) {
      g_vm.defers[g_vm.ndefers++] = make_closed_fn(0, EMPTY, deferred(e));
    } else if (TAIL(l) == EMPTY && g_mod_defs) {  /* a module's last expression is its value; (do e): */
      /* a function whose body is a namespace block *is* that namespace, so wrap `{ .a .b }` in a value block */
      g_mod_value = root_perm(run_closure(make_closed_fn(0, EMPTY, plist2(s_do, e)), EMPTY, 1));
    } else {
      run_closure(make_closed_fn(0, EMPTY, e), EMPTY, 0);
    }
  }
}

static void load_source(const char *text, size_t n, int prel) {
  const char *os = g_src, *oe = g_end, *ob = g_src_base; int onl = g_vm.number_lines;
  size_t an = 0;
  char *aliased = alias_blocks(text, n, &an);
  g_src = g_src_base = aliased; g_end = aliased + an; g_vm.line = 1; g_vm.number_lines = !prel;
  if (an > 1 && aliased[0] == '#' && aliased[1] == '!') while (g_src < g_end && *g_src != '\n') g_src++;
  V blk = read_block(0);
  free(aliased);
  g_src = os; g_end = oe; g_src_base = ob;
  exec_top(blk, prel);
  g_vm.number_lines = onl;
}

#ifndef __wasm__  /* needs setjmp to recover from one problem and report the next */
/* ------------------------------------------------------------- Static check (`--check`, language server)
 * Reads, macro-expands and compiles a file without running any of it: `x = expr` compiles `expr`
 * and binds `x` to that unrun closure. Reader errors resync at the next line starting in column 0.
 * The result is COSL data: (diagnostics symbols hover definition references completions tokens) with
 *   diagnostic = (start end line "message" "file")  byte range in the checked file; 0 0 elsewhere
 *   symbol     = ("name" start end kind)            top-level bindings; kind is function/variable
 *   definition = ("file" start end) of the name at `at`, or nil;  references = ((start end) ...)
 *   completions = (("label" kind) ...) for the text just before `at` (see completion_answer)
 *   tokens     = ((start end role) ...), for coloring by role (see semantic_tokens)
 *   hover      = the desugared S-expression at byte offset `at` as a string, or nil (on the head
 *                of a form, the whole form), with its residual once the file has run (see hover_answer)
 * Every answer but hover reads the facts the compiler recorded while lowering (see NameFact). */
static const char *g_check_text, *g_check_path;
static size_t g_check_len;
static List g_diags, g_syms_out;
static List g_main_stmts;  /* the checked file's top-level statements; each holder cell's span covers one */
static V g_last_statement; /* the last top-level statement check_text read (a module's value, statically) */

static int is_name_char(char ch) { return isalnum((unsigned char)ch) || (ch && strchr("_?!%", ch)); }
/* Byte range of line `line` (1-based) of the checked file, or of `name` as a whole word on it. */
static void line_range(int line, const char *name, uint32_t *s, uint32_t *e) {
  const char *t = g_check_text, *end = t + g_check_len, *p = t;
  for (int l = 1; l < line && p < end; p++) if (*p == '\n') l++;
  const char *q = p; while (q < end && *q != '\n') q++;
  *s = (uint32_t)(p - t); *e = (uint32_t)(q - t);
  size_t nl = name ? strlen(name) : 0;
  for (const char *r = p; nl && r + nl <= q; r++)
    if (!memcmp(r, name, nl) && (r == p || !is_name_char(r[-1])) && (r + nl == q || !is_name_char(r[nl]))) {
      *s = (uint32_t)(r - t); *e = (uint32_t)(r - t + nl); return;
    }
}
static void add_diag(uint32_t s, uint32_t e, int line, const char *msg, const char *file) {
  for (V l = g_diags.first; l != EMPTY; l = TAIL(l)) {  /* one report per problem */
    V o = HEAD(l);
    if (NUM(list_at(o, 0)) == s && NUM(list_at(o, 1)) == e && !strcmp(TEXT(list_at(o, 3)), msg)) return;
  }
  V d[5] = { INT(s), INT(e), INT(line), perm_str(msg, strlen(msg)), perm_str(file, strlen(file)) };
  plist_add(&g_diags, plist_arr(d, 5));
}
static void diag_from_catch(const TaskCatch *tc) {
  const char *file = tc->file ? tc->file : g_check_path;
  uint32_t s = 0, e = 0;
  if (!strcmp(file, g_check_path)) {
    line_range(tc->line, 0, &s, &e);
    if (tc->off >= 0 && (uint32_t)tc->off >= s && (uint32_t)tc->off <= e) { s = (uint32_t)tc->off; e = s + 1; }
  }
  add_diag(s, e, tc->line, tc->msg, file);
}
/* Runs `body(arg)`; a `fail` inside becomes a diagnostic if `report`. Returns 0 if it failed. */
static int try_body(void (*body)(void *), void *arg, int report) {
  TaskCatch tc, *outer = g_task_catch;
  tc.err[0] = tc.msg[0] = 0; tc.file = 0; tc.line = 0; tc.off = -1;
  g_task_catch = &tc;
  if (setjmp(tc.jb)) { g_task_catch = outer; g_reading = 0; if (report) diag_from_catch(&tc); return 0; }
  body(arg);
  g_task_catch = outer;
  return 1;
}
static int check_try(void (*body)(void *), void *arg) { return try_body(body, arg, 1); }

static void check_text(const char *text, size_t n, const char *path, int is_main);
typedef struct { V stmt; uint32_t end; } ReadStmt;
static void read_stmt_body(void *p) { ReadStmt *r = p; g_reading = 1; r->stmt = read_stmt(0, &r->end); g_reading = 0; }
/* One top-level statement, compiled but never run (exec_top's twin). */
static struct { Cell *global; V name_cell; } *g_global_defs;  /* where each top-level name is born */
static size_t g_nglobal_defs;
static V global_definition(Cell *c) {
  for (size_t i = 0; i < g_nglobal_defs; i++) if (g_global_defs[i].global == c) return g_global_defs[i].name_cell;
  return 0;
}
static void note_global_definition(V nm, V name_cell) {
  if (!g_spans) return;
  g_global_defs = realloc(g_global_defs, (g_nglobal_defs + 1) * sizeof *g_global_defs);
  g_global_defs[g_nglobal_defs++].global = cell_of(nm); g_global_defs[g_nglobal_defs - 1].name_cell = name_cell;
  new_decl(name_cell);
}
/* Ahead-of-time compilation: the top-level statements, compiled as --check compiles them (not
 * run), are the roots of the version graph; see aot_compile_graph. */
static int g_aot;
static V *g_aot_roots;
static size_t g_naot_roots;
static void aot_root(V closure) {
  if (!g_aot) return;
  g_aot_roots = realloc(g_aot_roots, (g_naot_roots + 1) * sizeof *g_aot_roots);
  g_aot_roots[g_naot_roots++] = closure;
}
/* `p` is the holder cell of a top-level statement (its span covers the statement). */
static void check_stmt_body(void *p) {
  V holder = *(V *)p, source = HEAD(holder);
  V name_cell = is_dot_name(source) ? holder : (IS(source, PAIR) && TAIL(source) != EMPTY) ? TAIL(source) : 0;
  int depth = g_form_depth;
  if (g_spans) { g_form_stack[g_form_depth++] = holder; if (IS(source, PAIR)) g_form_stack[g_form_depth++] = source; }
  V e = let_self_sugar(expand_form(0, source));
  V h = IS(e, PAIR) ? HEAD(e) : 0;
  if (h && LEN(e)) g_vm.line = (int)LEN(e);
  int lk = classify_let_stmt(e, 0);
  if (lk == ST_LET_VAL && is_import_form(let_val_rhs(e))) {
    V nm = check_name(SECOND(e)); int ln = g_vm.line;
    fact_put((NameFact){ .cell = let_val_rhs(e), .kind = NAME_SPECIAL, .call = 1, .decl = -1 });
    V v = import_module(let_val_rhs(e));
    g_vm.line = ln; define_global(nm, v, 0, 0);
    if (name_cell) note_global_definition(nm, name_cell);
  } else if (lk == ST_LET_VAL) {
    V nm = check_name(SECOND(e)); int ln = g_vm.line;
    V f = make_closed_fn(0, EMPTY, let_val_rhs(e));
    aot_root(f);
    g_vm.line = ln; define_global(nm, f, 0, 0);
    Cell *cell = S_SYM(nm)->cell;
    cell->lazy = cell->value; cell->value = 0;  /* computed only if compile-time code needs it (see force_reachable) */
    if (name_cell) note_global_definition(nm, name_cell);
  } else if (lk == ST_LET_FN) {
    V nm, ps, bd; split_fn_form(e, &nm, &ps, &bd); int ln = g_vm.line;
    g_naming_cell = name_cell;
    V f = make_closed_fn(nm, ps, bd);
    g_vm.line = ln; define_global(nm, f, FN_OF(f)->is_macro, 0);
    if (name_cell) note_global_definition(nm, name_cell);
  } else if (h == s_import) {
    import_splice(import_module(e));
  } else {
    aot_root(make_closed_fn(0, EMPTY, h == s_defer ? deferred(e) : e));
  }
  g_form_depth = depth;
}
/* Byte offset of the next line after `from` that starts a new top-level statement. */
static const char *resync_point(const char *from) {
  for (const char *p = from; p < g_end; p++)
    if ((*p == '\n' || *p == SOFT_NL) && p + 1 < g_end && !in_set(p[1], " \t\r\f\v\n;}")) return p + 1;
  return g_end;
}
static void check_text(const char *text, size_t n, const char *path, int is_main) {
  const char *os = g_src, *oe = g_end, *ob = g_src_base, *of = g_vm.file;
  int form_depth = g_form_depth; V naming_cell = g_naming_cell;  /* an import checks its module mid-statement */
  int ol = g_vm.line, osp = g_spans;
  size_t an = 0; char *al = alias_blocks(text, n, &an);
  g_src = g_src_base = al; g_end = al + an; g_vm.line = 1; g_vm.file = path; g_spans = is_main;
  g_last_statement = 0;
  g_spans = 0;  /* a first read, for the names the file defines (see declare_global) */
  for (;;) {
    skip_ws(1);
    if (g_src >= g_end) break;
    const char *start = g_src;
    ReadStmt r = { 0, src_off() };
    if (try_body(read_stmt_body, &r, 0)) declare_statement(r.stmt); else g_src = resync_point(start);
  }
  g_src = al; g_vm.line = 1; g_spans = is_main;
  for (;;) {
    skip_ws(1);
    if (g_src >= g_end) break;
    const char *start = g_src;
    ReadStmt r = { 0, src_off() };
    uint32_t ss = r.end;
    if (!check_try(read_stmt_body, &r)) {
      g_src = resync_point(start);
      g_vm.line = 1; for (const char *p = g_src_base; p < g_src; p++) if (*p == '\n' || *p == SOFT_NL) g_vm.line++;
      continue;
    }
    List one = { EMPTY, EMPTY };  /* `.a .b .c` on one line: one statement each, as read_block does */
    int all_dots = IS(r.stmt, PAIR);
    for (V l = r.stmt; all_dots && l != EMPTY; l = TAIL(l)) all_dots = is_dot_name(HEAD(l));
    if (all_dots) for (V l = r.stmt; l != EMPTY; l = TAIL(l)) {
      uint32_t s, e; plist_add(&one, HEAD(l)); if (span_get(l, &s, &e)) span_put(one.last, s, e);
    } else { plist_add(&one, r.stmt); span_put(one.last, ss, r.end); }
    for (V h = one.first; h != EMPTY; h = TAIL(h)) {
      V st = HEAD(h);
      g_last_statement = st;
      uint32_t s = ss, e = r.end; span_get(h, &s, &e);
      if (is_main) {
        plist_add(&g_main_stmts, st); span_put(g_main_stmts.last, s, e);
        if (IS(st, PAIR) && HEAD(st) == s_let && TAIL(st) != EMPTY && IS(SECOND(st), SYM)) {
          int lk = classify_let_stmt(st, 0);
          if (lk == ST_LET_VAL || lk == ST_LET_FN) {
            V nm = SECOND(st);
            V sy[4] = { perm_str(S_SYM(nm)->text, LEN(nm)), INT(s), INT(e), sym(lk == ST_LET_FN ? "function" : "variable") };
            plist_add(&g_syms_out, plist_arr(sy, 4));
          }
        }
      }
      int ln = g_vm.line;
      g_form_depth = form_depth; g_naming_cell = 0;  /* a failed statement leaves nothing behind */
      check_try(check_stmt_body, &h);
      g_vm.line = ln;
    }
  }
  free(al);
  g_src = os; g_end = oe; g_src_base = ob; g_vm.file = of; g_vm.line = ol; g_spans = osp;
  g_form_depth = form_depth; g_naming_cell = naming_cell;
}
/* The name a top-level statement binds, used to read a module's public fields statically. */
static V last_segment(V path_sym) { const char *t = strrchr(S_SYM(path_sym)->text, '.') + 1; return intern(t, strlen(t)); }
/* The cell holding the name a statement binds, or 0: `x = ..`, `f (..) = ..`, `.x`. */
static V statement_binding(V holder) {
  V st = HEAD(holder);
  if (is_dot_name(st)) return holder;
  if (IS(st, PAIR) && HEAD(st) == s_let && TAIL(st) != EMPTY && IS(SECOND(st), SYM) && list_len(st) >= 3) return TAIL(st);
  return 0;
}
static V bound_name(V binding) { V v = HEAD(binding); return is_dot_name(v) ? last_segment(v) : v; }

/* ---- The editor's answers: lookups in the compiler's NameFacts ---- */
static char *module_source(const char *name, const char *from, size_t *n, char **key, char **path, int required);
static V binding_of(NameFact *f) {  /* the cell that declares what `f` means, in this file, or 0 */
  if (!f) return 0;
  switch (f->kind) {
    case NAME_DEFINITION: case NAME_PARAMETER: return f->cell;
    case NAME_LOCAL: case NAME_CAPTURED: case NAME_MACRO:
      if (f->decl >= 0 && f->decl < g_ndecls) return g_decl_cells[f->decl];
      return f->global ? global_definition(f->global) : 0;
    case NAME_SELF: return g_fn_cells ? g_fn_cells[f->fn_id] : 0;
    case NAME_GLOBAL: return f->global ? global_definition(f->global) : 0;
    default: return 0;
  }
}
/* What a definition re-binds (`.x` in a block is x = x: the x around it), or 0. */
static V of_binding(NameFact *f) {
  if (!f || !f->of_kind) return 0;
  NameFact use = { .kind = f->of_kind, .decl = f->of_decl, .global = f->of_global, .fn_id = f->of_fn_id };
  return binding_of(&use);
}
/* Where module `name` lives, and the span of its top-level definition of `field` (if any). */
static int module_location(const char *name, V field, char **file, uint32_t *s, uint32_t *e) {
  size_t n = 0; char *key = 0, *path = 0;
  char *text = module_source(name, g_check_path, &n, &key, &path, 0);
  if (!text) return 0;
  free(path);
  if (!strncmp(key, "loader:", 7)) { free(text); free(key); return 0; }
  *file = key; *s = *e = 0;
  if (field) {
    const char *os = g_src, *oe = g_end, *ob = g_src_base; int osp = g_spans, ol = g_vm.line;
    size_t an = 0; char *al = alias_blocks(text, n, &an);
    g_src = g_src_base = al; g_end = al + an; g_spans = 1;
    for (int found = 0; !found;) {
      skip_ws(1);
      if (g_src >= g_end) break;
      const char *start = g_src;
      ReadStmt r = { 0, src_off() };
      if (!check_try(read_stmt_body, &r)) { g_src = resync_point(start); continue; }
      List holder = { EMPTY, EMPTY }; plist_add(&holder, r.stmt);
      V b = statement_binding(holder.first);
      if (b && bound_name(b) == field) {
        if (b == holder.first) { *s = (uint32_t)(start - al); *e = r.end; } else span_get(b, s, e);
        found = 1;
      }
    }
    free(al);
    g_src = os; g_end = oe; g_src_base = ob; g_spans = osp; g_vm.line = ol;
  }
  free(text);
  return 1;
}
static const char *module_of_value(V v) {  /* the imported module whose value is `v` */
  for (size_t i = 0; i < g_nmods; i++) if (g_mods[i].value == v && !g_mods[i].loading) return g_mods[i].path;
  return 0;
}
/* The span of just the name in a cell: `x`, or the x of `.x` / `.mods.x`. */
static int name_span(V cell, uint32_t *s, uint32_t *e) {
  if (!span_get(cell, s, e)) return 0;
  V v = HEAD(cell);
  if (IS(v, SYM) && is_dot_name(v)) { *s = *e - (uint32_t)LEN(bound_name(cell)); }
  return 1;
}
static V location(const char *file, uint32_t s, uint32_t e) {
  V r[3] = { perm_str(file, strlen(file)), INT(s), INT(e) };
  return plist_arr(r, 3);
}
/* Definition of the name at `cell`: ("file" start end), or nil. */
static V definition_answer(V cell) {
  NameFact *f = fact_get(cell);
  if (!f) return NIL;
  uint32_t s, e; char *file = 0;
  V b = of_binding(f) ? of_binding(f) : binding_of(f);  /* `.x`: the x it exports */
  if (b && name_span(b, &s, &e)) return location(g_check_path, s, e);
  if (f->kind == NAME_MODULE) {
    const char *rest = S_SYM(HEAD(cell))->text + 1 + LEN(f->module);  /* .mods.vec.add: after "mods/vec" */
    V field = 0;
    if (*rest == '.') { const char *q = strchr(rest + 1, '.'); field = intern(rest + 1, q ? (size_t)(q - rest - 1) : strlen(rest + 1)); }
    if (module_location(TEXT(f->module), field, &file, &s, &e)) { V r = location(file, s, e); free(file); return r; }
  }
  if (f->kind == NAME_FIELD) {  /* v.field: v's value, when it is a module */
    NameFact *base = fact_get(f->base);
    V value = base && base->global ? base->global->value : 0;
    const char *module = value ? module_of_value(value) : 0;
    if (module && module_location(module, HEAD(cell), &file, &s, &e)) { V r = location(file, s, e); free(file); return r; }
  }
  return NIL;
}
/* An export `.x` among the references of the x it takes: (start end before after edit_start
 * edit_end). start end is the name, as for any reference; a rename writes before + new name +
 * after over edit_start..edit_end (the whole `.x`) and keeps the field named x: `x = width`.
 * Other statements after it on the same line (`{ .x .y }`) move to a line of their own. */
static V export_reference(V name, uint32_t name_s, uint32_t name_e, uint32_t s, uint32_t e) {
  const char *t = g_check_text;
  size_t ls = s; while (ls > 0 && t[ls - 1] != '\n') ls--;
  size_t indent = ls; while (indent < s && (t[indent] == ' ' || t[indent] == '\t')) indent++;
  size_t k = e; while (k < g_check_len && (t[k] == ' ' || t[k] == '\t')) k++;
  int more = k < g_check_len && t[k] != '\n' && t[k] != '}' && t[k] != ';';
  char before[256], after[256];
  snprintf(before, sizeof before, "%s = ", S_SYM(name)->text);
  after[0] = 0;
  if (more) snprintf(after, sizeof after, "\n%.*s", (int)(indent - ls), t + ls);
  V r[6] = { INT(name_s), INT(name_e), perm_str(before, strlen(before)), perm_str(after, strlen(after)),
             INT(s), INT(more ? k : e) };
  return plist_arr(r, 6);
}
/* Every place in this file that means the same declaration as `cell`: ((start end) ...), an
 * export with how a rename rewrites it (see export_reference). */
static V references_answer(V cell) {
  NameFact *at = fact_get(cell);
  V target = of_binding(at) ? of_binding(at) : binding_of(at);
  List out = { EMPTY, EMPTY };
  if (!target) return EMPTY;
  for (size_t i = 0; i < g_facts_cap; i++) {
    NameFact *f = &g_facts[i];
    uint32_t s, e;
    if (!f->cell || (binding_of(f) != target && of_binding(f) != target) || !name_span(f->cell, &s, &e)) continue;
    V export_name = binding_of(f) != target ? bound_name(f->cell) : 0;
    uint32_t ts, te;
    if (export_name && is_dot_name(HEAD(f->cell)) && span_get(f->cell, &ts, &te)) {
      plist_add(&out, export_reference(export_name, s, e, ts, te));
      continue;
    }
    V r[2] = { INT(s), INT(e) };
    plist_add(&out, plist_arr(r, 2));
  }
  return out.first;
}

/* ---- Coloring: each fact's kind as a role; literals by value; comments from the text ---- */
static int span_text_is(V cell, const char *text) {  /* sugar ([ -> %vector, { -> =) isn't the name */
  uint32_t s, e;
  return span_get(cell, &s, &e) && e - s == strlen(text) && !memcmp(g_check_text + s, text, e - s);
}
static int is_operator_name(const char *t) { return !isalnum((unsigned char)t[0]) && t[0] != '_' && t[0] != '.'; }
static const char *fact_role(NameFact *f) {
  V v = HEAD(f->cell);
  if (!IS(v, SYM) || !span_text_is(f->cell, S_SYM(v)->text)) {
    if (f->kind == NAME_DEFINITION && IS(v, SYM) && is_dot_name(v)) return "variable";  /* `.x` binds x */
    if (f->kind == NAME_SPECIAL && v == s_quote && span_text_is(f->cell, "'")) return "keyword";  /* 'x */
    return 0;
  }
  switch (f->kind) {
    case NAME_DEFINITION: {
      if (g_fn_cells) for (int i = 0; i < MAX_FNS; i++) if (g_fn_cells[i] == f->cell) return "function";
      return "variable";
    }
    case NAME_PARAMETER: return "parameter";
    case NAME_CAPTURED:  return "captured";
    case NAME_SPECIAL:   return "keyword";
    case NAME_MACRO:     return "macro";
    case NAME_MODULE:    return "namespace";
    case NAME_PRIMITIVE: return is_operator_name(S_SYM(v)->text) ? "operator" : f->call ? "primitive" : 0;
    case NAME_GLOBAL: case NAME_LOCAL: case NAME_SELF:
      if (f->call) return "call";
      return f->global && f->global->value && module_of_value(f->global->value) ? "namespace" : 0;
    default: return 0;
  }
}
typedef struct { uint32_t s, e; const char *role; } Token;
static int token_order(const void *a, const void *b) { const Token *x = a, *y = b; return (x->s > y->s) - (x->s < y->s); }
/* Every colored span: ((start end role) ...), sorted, one line each (as LSP wants). */
static V semantic_tokens(void) {
  size_t n = 0, cap = 1024; Token *t = malloc(cap * sizeof *t);
#define ADD(S, E, R) do { if (n == cap) t = realloc(t, (cap *= 2) * sizeof *t); t[n++] = (Token){ (S), (E), (R) }; } while (0)
  for (size_t i = 0; i < g_facts_cap; i++) {
    NameFact *f = &g_facts[i]; uint32_t s, e;
    const char *role = f->cell ? fact_role(f) : 0;
    if (role && name_span(f->cell, &s, &e)) ADD(s, e, role);
    uint32_t ps, pe;  /* `.mods.parity`: the module path in front of the name it binds */
    if (role && f->kind == NAME_DEFINITION && f->module && span_get(f->cell, &ps, &pe) && s > ps + 1) ADD(ps, s - 1, "namespace");
  }
  for (size_t i = 0; i < g_span_cap; i++) {  /* literals: the value says what it is */
    Span *sp = &g_span_tab[i];
    if (!sp->cell || fact_get(sp->cell)) continue;
    V v = HEAD(sp->cell);
    const char *role = IS(v, STR) ? "string" : (IS_INT(v) || IS(v, FLT)) ? "number"
                     : (v == NIL && span_text_is(sp->cell, "nil")) || (v == TRUE && span_text_is(sp->cell, "true"))
                       || (v == FALSE && span_text_is(sp->cell, "false")) ? "constant" : 0;
    if (role) ADD(sp->start, sp->end, role);
  }
  const char *x = g_check_text; size_t len = g_check_len;  /* comments: `;` to end of line, outside strings */
  for (size_t i = 0; i < len; i++) {
    if (x[i] == '"') { for (i++; i < len && x[i] != '"'; i++) if (x[i] == '\\') i++; continue; }
    if (x[i] == ';') { size_t j = i; while (j < len && x[j] != '\n') j++; ADD((uint32_t)i, (uint32_t)j, "comment"); i = j; }
  }
#undef ADD
  qsort(t, n, sizeof *t, token_order);
  List out = { EMPTY, EMPTY };
  uint32_t last_end = 0;
  for (size_t k = 0; k < n; k++) {
    uint32_t s = t[k].s, e = t[k].e;
    if (s < last_end) continue;  /* never overlap */
    last_end = e;
    for (uint32_t i = s; i <= e; i++)
      if (i == e || x[i] == '\n') {
        if (i > s) { V r[3] = { INT(s), INT(i), sym(t[k].role) }; plist_add(&out, plist_arr(r, 3)); }
        s = i + 1;
      }
  }
  free(t);
  return out.first;
}

/* ---- Completion: the scope the compiler saw at the cursor, and real values for `x.` ---- */
static int is_path_char(char ch) { return isalnum((unsigned char)ch) || (ch && strchr("_?!.", ch)); }
static void add_completion(List *out, const char *label, size_t n, const char *kind, const char *partial) {
  size_t pl = strlen(partial);
  if (!n || label[0] == '%' || n < pl || memcmp(label, partial, pl)) return;
  for (V l = out->first; l != EMPTY; l = TAIL(l)) if (LEN(HEAD(HEAD(l))) == n && !memcmp(TEXT(HEAD(HEAD(l))), label, n)) return;
  V item[2] = { perm_str(label, n), sym(kind) };
  plist_add(out, plist_arr(item, 2));
}
static void complete_fields(List *out, V value, const char *partial) {
  if (!IS(value, FN)) return;
  Fn *f = FN_OF(value);
  for (int i = 0; i < f->n_fields; i++)
    add_completion(out, S_SYM(f->env_names[i])->text, LEN(f->env_names[i]), IS(UPVAL(value, (size_t)i), FN) ? "function" : "field", partial);
}
static void complete_modules(List *out, const char *sub, const char *partial) {  /* *.cosl and folders */
#ifndef __wasm__
  const char *slash = strrchr(g_check_path, '/');
  char here[4096], dir[4096];
  snprintf(here, sizeof here, "%.*s", slash ? (int)(slash - g_check_path) : 1, slash ? g_check_path : ".");
  for (size_t d = 0; d < 1 + g_nload_path; d++) {
    snprintf(dir, sizeof dir, "%s%s%s", d == 0 ? here : g_load_path[d - 1], *sub ? "/" : "", sub);
    DIR *dh = opendir(dir);
    if (!dh) continue;
    for (struct dirent *e; (e = readdir(dh));) {
      size_t n = strlen(e->d_name); char full[8192]; struct stat st;
      if (e->d_name[0] == '.') continue;
      if (n > 5 && !strcmp(e->d_name + n - 5, ".cosl")) { add_completion(out, e->d_name, n - 5, "module", partial); continue; }
      snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
      if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) add_completion(out, e->d_name, n, "folder", partial);
    }
    closedir(dh);
  }
#else
  (void)out; (void)sub; (void)partial;
#endif
}
/* (("label" kind) ...) for the text just before `at`. */
static V completion_answer(int64_t at) {
  List out = { EMPTY, EMPTY };
  const char *t = g_check_text;
  int64_t start = at;
  while (start > 0 && is_path_char(t[start - 1])) start--;
  char token[1024]; size_t tn = (size_t)(at - start) < sizeof token - 1 ? (size_t)(at - start) : sizeof token - 1;
  memcpy(token, t + start, tn); token[tn] = 0;
  int piped = start > 0 && t[start - 1] == ':';
  char *dot = strrchr(token, '.');
  const char *partial = dot ? dot + 1 : token;
  if (dot && dot != token) {                         /* base.partial: the fields of base's value */
    *dot = 0;
    if (token[0] == '.') {
      char name[1024]; snprintf(name, sizeof name, "%s", token + 1);
      for (char *p = name; *p; p++) if (*p == '.') *p = '/';
      V ns = import_module_named(name, 0);
      if (ns) complete_fields(&out, ns, partial); else complete_modules(&out, name, partial);
    } else {
      V base = intern(token, strlen(token));
      if (S_SYM(base)->cell && S_SYM(base)->cell->value) complete_fields(&out, S_SYM(base)->cell->value, partial);
    }
    return out.first;
  }
  if (!piped) for (V l = g_scope_names ? g_scope_names : EMPTY; l != EMPTY; l = TAIL(l))
    add_completion(&out, S_SYM(HEAD(l))->text, LEN(HEAD(l)), "variable", partial);
  for (int i = 0; i < 65536; i++) {
    V v = atomic_load(&g_syms[i]);
    if (!v || !S_SYM(v)->cell || !(S_SYM(v)->cell->value || S_SYM(v)->cell->lazy)) continue;
    int is_function = IS(S_SYM(v)->cell->value, FN);
    if (!piped || is_function) add_completion(&out, S_SYM(v)->text, LEN(v), is_function ? "function" : "variable", partial);
  }
  for (int p = 0; p < NPRIMS; p++) add_completion(&out, g_prims[p].name, strlen(g_prims[p].name), "function", partial);
  if (dot == token) complete_modules(&out, "", partial);  /* .partial: also modules next to this file */
  return out.first;
}

/* ---- hover documentation: the name under the cursor, in words ----
 * One source per kind of name: a function written in COSL (the prelude, a module, this file)
 * is documented by the comment lines just above its definition; a primitive by g_prim_docs; a
 * special form by special_doc; a local by what the compiler knows of it (see hover_doc). */
static const char *special_doc(V head) {
  if (head == s_let) return "name = value   name (params) = body   (params) = body\n"
    "Binds a name: to a value, to a function, or (with no name) makes a function. In a block it is a local. "
    "`.x` alone is `x = x` from the enclosing scope, and in a `{ }` block exports `x` as a field.";
  if (head == s_if) return "if test { then } else { otherwise }\n"
    "`then` when `test` is neither nil nor false, else `otherwise` (nil when there is none).";
  if (head == s_do) return "{ statement ... }\n"
    "A block: its statements run in order, and its value is the last one's. When it ends with bindings it is a namespace: "
    "`{ .x .y }`, whose fields `o.x` reads.";
  if (head == s_quote) return "quote(e)   'e\n"
    "The code `e` itself, as data, not run: a name, a list, a whole block. A macro's parameter written `quote(p)` "
    "receives its argument this way: this is COSL's metaprogramming.";
  if (head == s_dot) return "o.x   .x   .mods.vec\n"
    "Field `x` of the namespace `o` (a `{ }` block, a module, a closure). `.x` alone is the `x` the enclosing scope sees; "
    "`.mods.vec` is the module mods/vec, found next to this file or on COSL_PATH.";
  if (head == s_and) return "a and b\n`b`, if `a` is true (neither nil nor false); else `a`, without evaluating `b`.";
  if (head == s_or) return "a or b\n`a`, if it is true; else `b` (evaluated only then).";
  if (head == s_import) return "v = import \"name\"   import \"name\"\n"
    "Loads a module once: binds its value, or puts its fields here. Found by the host's loaders, then next to this file, "
    "then on COSL_PATH; the module's last expression is its value, else all its definitions.";
  if (head == s_defer) return "defer expression\n"
    "Runs `expression` when the enclosing function returns (at top level: when the program ends). For cleanup: `defer close(f)`.";
  if (head == s_amp) return "(a & rest) = ...\nIn parameters: `rest` takes all the remaining arguments, as a list.";
  return 0;
}
/* "first line\nrest": the first line as code, the rest as text. */
static void put_usage_doc(FILE *out, const char *doc) {
  const char *nl = strchr(doc, '\n');
  fprintf(out, "```lisp\n%.*s\n```\n%s", (int)(nl ? nl - doc : (ptrdiff_t)strlen(doc)), doc, nl ? nl + 1 : "");
}
/* The comment lines just above the line at `at` in `text`, and that line: a definition's doc.
 * In the prelude (`prelude`), the first comment line is the usage, the rest the explanation. */
static void put_definition_doc(FILE *out, const char *text, size_t n, size_t at, int prelude) {
  size_t ls = at; while (ls > 0 && text[ls - 1] != '\n') ls--;
  size_t le = at; while (le < n && text[le] != '\n') le++;
  size_t top = ls;  /* the comment block starts here */
  for (;;) {
    if (top == 0) break;
    size_t ps = top - 1; while (ps > 0 && text[ps - 1] != '\n') ps--;
    size_t k = ps; while (k < top && (text[k] == ' ' || text[k] == '\t')) k++;
    if (k >= top - 1 || text[k] != ';') break;
    top = ps;
  }
  int first = 1;
  if (!prelude) {
    size_t se = le;  /* the definition line, to its body */
    for (size_t k = ls; k + 1 < le; k++) if (text[k] == ' ' && text[k + 1] == '{') { se = k; break; }
    while (se > ls && (text[se - 1] == ' ' || text[se - 1] == '=')) se--;
    if (se - ls > 120) se = ls + 120;
    fprintf(out, "```lisp\n%.*s\n```\n", (int)(se - ls), text + ls);
    first = 0;
  }
  for (size_t l = top; l < ls;) {
    size_t e = l; while (e < ls && text[e] != '\n') e++;
    size_t k = l; while (k < e && (text[k] == ' ' || text[k] == '\t')) k++;
    k++; if (k < e && text[k] == ' ') k++;  /* past "; " */
    if (first) { fprintf(out, "```lisp\n%.*s\n```\n", (int)(e - k), text + k); first = 0; }
    else fprintf(out, "%.*s\n", (int)(e - k), text + k);
    l = e + 1;
  }
}
/* The doc of a prelude definition named `name`: its comment lines (0 if it has none). */
static const char *prelude_text(void);
static int prelude_doc(FILE *out, const char *name) {
  const char *prelude = prelude_text();
  size_t len = strlen(name);
  for (const char *p = prelude; (p = strstr(p, "\n= ")); p++)
    if (!strncmp(p + 3, name, len) && (p[3 + len] == ' ' || p[3 + len] == '(')) {
      size_t at = (size_t)(p + 1 - prelude), above = at - 1;
      while (above > 0 && prelude[above - 1] != '\n') above--;
      if (prelude[above] != ';') return 0;
      put_definition_doc(out, prelude, strlen(prelude), at, 1);
      return 1;
    }
  return 0;
}
/* Where a name in this file is bound: "bound on line 12: `x = f(y)`". */
static void put_binding_line(FILE *out, V decl) {
  uint32_t s, e;
  if (!decl || !span_get(decl, &s, &e)) return;
  int line = 1; for (uint32_t k = 0; k < s && k < g_check_len; k++) line += g_check_text[k] == '\n';
  size_t ls = s; while (ls > 0 && g_check_text[ls - 1] != '\n') ls--;
  size_t le = s; while (le < g_check_len && g_check_text[le] != '\n') le++;
  while (ls < le && (g_check_text[ls] == ' ' || g_check_text[ls] == '\t')) ls++;
  fprintf(out, "bound on line %d: `%.*s`\n", line, (int)(le - ls > 100 ? 100 : le - ls), g_check_text + ls);
}
/* A doc at a ("file" start end) location: this file, or another one read from disk. */
static int put_location_doc(FILE *out, V loc) {
  if (!IS(loc, PAIR)) return 0;
  const char *file = TEXT(HEAD(loc));
  size_t at = (size_t)NUM(SECOND(loc));
  if (!strcmp(file, g_check_path)) { put_definition_doc(out, g_check_text, g_check_len, at, 0); return 1; }
  size_t n; char *text = slurp_file(file, &n);
  if (!text) return 0;
  if (at <= n) put_definition_doc(out, text, n, at, 0);
  free(text);
  return 1;
}
/* A module's doc: the comment lines its file starts with. */
static void put_module_doc(FILE *out, V value) {
  const char *module = value ? module_of_value(value) : 0;
  char *file = 0; uint32_t s, e;
  if (!module || !module_location(module, 0, &file, &s, &e)) return;
  size_t n; char *text = slurp_file(file, &n);
  free(file);
  if (!text) return;
  size_t k = 0;
  if (k < n && text[k] == ';') fputs("\n", out);
  while (k < n && text[k] == ';') {
    size_t e2 = k; while (e2 < n && text[e2] != '\n') e2++;
    size_t b = k + 1; if (b < e2 && text[b] == ' ') b++;
    fprintf(out, "%.*s\n", (int)(e2 - b), text + b);
    k = e2 + 1;
  }
  free(text);
}
/* What hover says about the name in `cell` (markdown, malloc'd), or 0. */
static char *hover_doc(V cell) {
  NameFact *f = fact_get(cell);
  if (!f) return 0;
  char *buf = 0; size_t len = 0;
  FILE *out = open_memstream(&buf, &len);
  V name = HEAD(cell);
  const char *text = IS(name, SYM) ? S_SYM(name)->text : "";
  int said = 1;
  switch (f->kind) {
    case NAME_PRIMITIVE: {
      int p = IS(name, SYM) ? S_SYM(name)->prim : -1;
      if (p >= 0 && g_prim_docs[p]) put_usage_doc(out, g_prim_docs[p]); else said = 0;
      break;
    }
    case NAME_SPECIAL: {
      const char *d = special_doc(name);
      if (d) put_usage_doc(out, d); else said = 0;
      break;
    }
    case NAME_PARAMETER: fprintf(out, "`%s`: a parameter of this function.\n", text); break;
    case NAME_LOCAL: fprintf(out, "`%s`: a local of this function.\n", text); put_binding_line(out, binding_of(f)); break;
    case NAME_CAPTURED: fprintf(out, "`%s`: captured from an outer function (closures keep what they use).\n", text); put_binding_line(out, binding_of(f)); break;
    case NAME_SELF: fprintf(out, "`%s`: this function itself (a recursive call).\n", text); break;
    case NAME_DEFINITION:
      if (f->of_kind) {  /* `.x`: defines the field x, from the x around it */
        static const char *const what[] = { [NAME_LOCAL] = "a local", [NAME_CAPTURED] = "captured from an outer function",
                                            [NAME_SELF] = "this function", [NAME_GLOBAL] = "the top-level" };
        V x = bound_name(cell);
        NameFact *bound = fact_get(of_binding(f));
        const char *it = (bound && bound->kind == NAME_PARAMETER) ? "a parameter" : what[f->of_kind];
        fprintf(out, "`.%s`: `%s = %s`, so `%s` is a field of this block; the `%s` it takes is %s%s.\n",
                S_SYM(x)->text, S_SYM(x)->text, S_SYM(x)->text, S_SYM(x)->text, S_SYM(x)->text,
                it, f->of_kind == NAME_GLOBAL ? " definition" : "");
        put_binding_line(out, of_binding(f));
      } else if (IS(name, SYM) && global_definition(cell_of(bound_name(cell))) == cell) {
        said = put_location_doc(out, definition_answer(cell));
        if (said) put_module_doc(out, cell_of(bound_name(cell))->value);
      }
      else fprintf(out, "`%s`: a local, bound here.\n", text);
      break;
    default: {  /* a global, a macro, a field, a module path: wherever it is defined */
      V loc = definition_answer(cell);
      said = put_location_doc(out, loc);
      if (said && f->global) put_module_doc(out, f->global->value);
      if (!said && IS(name, SYM)) said = prelude_doc(out, text);
      if (!said) {  /* a field of a prelude namespace (io.read_line), or a value: its function's own doc */
        V v = 0;
        if (f->kind == NAME_FIELD) {
          NameFact *base = fact_get(f->base);
          V ns = base && base->global ? base->global->value : 0;
          if (IS(ns, FN)) for (int i = FN_OF(ns)->n_fields - 1; i >= 0 && !v; i--) if (FN_OF(ns)->env_names[i] == name) v = UPVAL(ns, i);
        } else if (f->global) v = f->global->value;
        if (IS(v, FN) && FN_OF(v)->name) {
          V fn_name = FN_OF(v)->name;
          int p = S_SYM(fn_name)->prim;
          if (p >= 0 && g_prim_docs[p]) { put_usage_doc(out, g_prim_docs[p]); said = 1; }
          else said = prelude_doc(out, S_SYM(fn_name)->text);
        }
      }
    }
  }
  fclose(out);
  if (!said || !len) { free(buf); return 0; }
  return buf;
}

/* ---- hover: the form under the cursor, and its residual once the file has run.
 * The file runs for real, in a fresh world, in a process of its own (stdin and stdout on
 * /dev/null): out of fuel it stops where it is, and a crash costs only the hover.
 * Then every subform whose names are all globals (and that has no side effect of its own) is
 * replaced by its value; code that depends on parameters or locals stays code. */
static void fresh_world(void) {  /* exactly the prelude's definitions; imports load anew */
  for (int i = 0; i < 65536; i++) {
    V v = atomic_load(&g_syms[i]);
    if (v) S_SYM(v)->cell = g_prelude_cells ? g_prelude_cells[i] : 0;
  }
  g_nmods = 0;
}
typedef struct { const char *text; size_t n; } Source;
static void run_source_body(void *p) { Source *s = p; load_source(s->text, s->n, 0); }
static sigjmp_buf g_run_stopped;
static void stop_running(int sig) { (void)sig; siglongjmp(g_run_stopped, 1); }
/* Fuel: what the language server lets one analysis spend, in milliseconds of CPU time
 * (ITIMER_PROF), so a busy machine gives the same answers as an idle one. Time spent waiting
 * (sleep, receive) burns it ten times slower. An empty tank raises SIGPROF, or SIGALRM. */
static void fill_fuel(int64_t ms) {
  if (ms < 1) ms = 1;
  struct itimerval t = { { 0, 0 }, { (time_t)(ms / 1000), (suseconds_t)(ms % 1000 * 1000) } };
  setitimer(ITIMER_PROF, &t, 0);
  alarm((unsigned)((ms * 10 + 999) / 1000));
}
static int64_t fuel_left(void) {
  struct itimerval t;
  getitimer(ITIMER_PROF, &t);
  return (int64_t)t.it_value.tv_sec * 1000 + t.it_value.tv_usec / 1000;
}
static int out_of_fuel(int status) { return WIFSIGNALED(status) && (WTERMSIG(status) == SIGPROF || WTERMSIG(status) == SIGALRM); }
static int is_known_cell(V cell);
static int is_known_form(V form) {  /* every name in it means a global, and running it has no effect */
  V head = HEAD(form);
  NameFact *f = fact_get(form);
  if (f && f->kind == NAME_PRIMITIVE && (g_prims[S_SYM(head)->prim].flags & PF_EFFECT)) return 0;
  for (V c = form; IS(c, PAIR); c = TAIL(c)) if (!is_known_cell(c)) return 0;
  return 1;
}
static int is_known_cell(V cell) {
  V v = HEAD(cell);
  if (IS(v, PAIR)) return is_known_form(v);
  NameFact *f = IS(v, SYM) ? fact_get(cell) : 0;
  if (!f) return 1;
  int k = f->kind;
  return k != NAME_LOCAL && k != NAME_CAPTURED && k != NAME_SELF && k != NAME_DEFINITION && k != NAME_PARAMETER;
}
typedef struct { V form, value; } Evaluation;
static void evaluate_body(void *p) {
  Evaluation *ev = p;
  ev->value = run_closure(make_closed_fn(0, EMPTY, expand_form(0, ev->form)), EMPTY, 1);
}
static void show_into(FILE *out, V v) { g_vm.blen = 0; show_val(v, 1); fwrite(buf_text(), 1, g_vm.blen, out); }
/* Writes the residual of `x` (the form or atom held by `cell`; `head` = it sits in call position). */
static void residual(FILE *out, V x, V cell, int head) {
  int known = IS(x, PAIR) ? is_known_form(x) : is_known_cell(cell);
  Evaluation ev = { x, 0 };
  if (!head && known && (IS(x, PAIR) || IS(x, SYM)) && try_body(evaluate_body, &ev, 0) && !IS(ev.value, FN)) {
    if (IS(ev.value, SYM) || IS(ev.value, PAIR)) fputc('\'', out);  /* data, not code */
    show_into(out, ev.value);
    return;
  }
  if (!IS(x, PAIR)) { show_into(out, x); return; }
  fputc('(', out);
  for (V c = x; IS(c, PAIR); c = TAIL(c)) { if (c != x) fputc(' ', out); residual(out, HEAD(c), c, c == x); }
  fputc(')', out);
}
static V hover_answer(const char *text, size_t n, const char *path, V shown, V cell) {
  g_vm.blen = 0; show_val(shown, 1);
  V form_text = perm_str(buf_text(), g_vm.blen);
  int pfd[2];
  if (g_diags.first != EMPTY || pipe(pfd) < 0) return form_text;  /* a file with problems doesn't run */
  int64_t fuel = fuel_left();
  alarm(0);  /* waiting for the run below is not this process's fuel */
  fflush(stdout); fflush(stderr);
  pid_t pid = fork();
  if (pid < 0) { close(pfd[0]); close(pfd[1]); return form_text; }
  if (pid == 0) {
    close(pfd[0]);
    int null = open("/dev/null", O_RDWR);
    dup2(null, 0); dup2(null, 1); dup2(null, 2);
    fresh_world();
    g_checking = 0; g_spans = 0;
    g_vm.file = path;
    TaskCatch *catch = g_task_catch;
    signal(SIGPROF, stop_running); signal(SIGALRM, stop_running);  /* a file that runs on and on: */
    fill_fuel(fuel / 2);                                             /* what it defined so far */
    if (!sigsetjmp(g_run_stopped, 1)) try_body(run_source_body, &(Source){ text, n }, 0);
    g_task_catch = catch;
    signal(SIGPROF, SIG_DFL); signal(SIGALRM, SIG_DFL);  /* and a residual that runs on and on: */
    fill_fuel(fuel - fuel / 2 + fuel_left());            /* no answer */
    char *r = 0; size_t rl = 0;
    FILE *out = open_memstream(&r, &rl);
    residual(out, shown, cell, 0);
    fclose(out);
    for (size_t o = 0; o < rl;) { ssize_t w = write(pfd[1], r + o, rl - o); if (w <= 0) break; o += (size_t)w; }
    _exit(0);
  }
  close(pfd[1]);
  char buf[4096]; size_t len = 0; ssize_t r;
  while ((r = read(pfd[0], buf + len, sizeof buf - 1 - len)) > 0 || (r < 0 && errno == EINTR)) if (r > 0) len += (size_t)r;
  close(pfd[0]);
  int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  buf[len] = 0;
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || !len || !strcmp(buf, TEXT(form_text))) return form_text;
  g_vm.blen = 0; show_val(shown, 1); PUTS("\n; => "); PUTS(buf);
  return perm_str(buf_text(), g_vm.blen);
}

/* The whole version graph of a program, compiled without running it: each top-level statement's
 * entry version, then every version those compile into existence, until none is left. Version
 * keys are static facts (the partial evaluator's), so nothing here needs a run; what a run adds
 * later is fusion (hot loops) and promote. Returns the number of diagnostics (0: compiled). */
static V check_source(const char *text, size_t n, const char *path, int64_t at);
static SOME_BUILDS int aot_compile_graph(const char *text, size_t n, const char *path) {
  g_aot = 1;
  V res = check_source(text, n, path, -1);
  g_aot = 0;
  int problems = 0;
  for (V l = HEAD(res); l != EMPTY; l = TAIL(l)) problems++;
  if (problems) return problems;
  for (size_t i = 0; i < g_naot_roots; i++) {
    V root = g_aot_roots[i]; V none[1] = { 0 };
    KeyFacts kf = entry_kf_for(FN_OF(root), root, none, 1);
    version_for(FN_OF(root), 0, &kf);
  }
  for (uint32_t fused = 0;;) {
    do {  /* compile every version, then the continuations its known calls return to; again */
      for (uint32_t i = 1; i <= g_ts.nversions; i++) {
        /* The partial evaluator folds the globals a version reads into its code, as the JIT
         * does in a run: so first compute the lazy values it can reach (force_reachable). */
        if (!g_vers[i]->compiled) { g_walk++; walk_fn(g_vers[i]->fn); }
        ensure_compiled(g_vers[i]);
      }
    } while (link_static_returns());
    /* Fuse every loop, as a run fuses the hot ones: with no run to measure, every compiled
     * version counts as hot (g_static_profile), so the loops are the cycles of the graph.
     * Fusing makes new versions (side exits), so compile again. */
    g_static_profile = 1;
    for (uint32_t i = 1; i <= g_ts.nversions; i++) {
      Version *v = g_vers[i];
      if (v->compiled && !v->is_loop && !v->instead) fuse_hot_loop(v);
    }
    g_static_profile = 0;
    if (g_ts.nfused == fused) break;
    fused = g_ts.nfused;
  }
  return 0;
}
/* What the static graph leaves to a run: returns whose kind or callee isn't known. */
static SOME_BUILDS void aot_report(void) {
  int linked = 0, unknown_kind = 0, closure_kind = 0, unknown_callee = 0;
  for (int32_t eid = 0; eid < g_nexits; eid++) {
    ExitDesc *ed = &g_exits[eid];
    if (ed->kind != EX_RET || ed->err_or_arity != F_ANY) continue;  /* one per call site */
    if (!ed->callee) { unknown_callee++; continue; }
    int fn = 0;
    g_kinds_walk++;
    uint32_t kinds = return_kinds_of(ed->callee, &fn);
    if (kinds & (1u << F_ANY)) unknown_kind++;
    if (kinds & (1u << F_FN)) closure_kind++;
    for (int fk = F_ANY + 1; fk < KINDS; fk++) if (ed->ret_row[fk] != g_exits[eid - F_ANY + fk].ret_row_exit) linked++;
  }
  printf("%zu roots, %u versions compiled without running; %d continuations linked ahead of time\n",
         g_naot_roots, g_ts.nversions, linked);
  printf("left to a run: %d call sites whose callee returns a kind not known statically, %d returning closures, %d calls to functions known only at run time\n",
         unknown_kind, closure_kind, unknown_callee);
}

/* Checks one file's text; see the comment above for the shape of the result. */
static V check_source(const char *text, size_t n, const char *path, int64_t at) {
  g_check_text = text; g_check_len = n; g_check_path = path;
  g_diags = g_syms_out = g_main_stmts = (List){ EMPTY, EMPTY };
  g_checking = 1; g_vm.number_lines = 1;
  g_vm.file = path;
  g_complete_at = at; g_scope_names = 0;  /* queries below (completion, `.path` modules) search next to this file */
  module_root(path);
  check_text(text, n, path, 1);
  for (size_t i = 0; i < g_nrefs; i++) {
    GlobalRef *r = &g_refs[i];
    if (r->cell->value || r->cell->lazy) continue;
    int dup = 0;
    for (size_t k = 0; k < i && !dup; k++) dup = g_refs[k].name == r->name && g_refs[k].line == r->line && g_refs[k].file == r->file;
    if (dup) continue;
    char msg[600]; snprintf(msg, sizeof msg, "undefined name '%s'", S_SYM(r->name)->text);
    uint32_t s = 0, e = 0;
    if (r->file && !strcmp(r->file, path)) line_range(r->line, S_SYM(r->name)->text, &s, &e);
    add_diag(s, e, r->line, msg, r->file ? r->file : path);
  }
  g_checking = 0;
  V hover = NIL, definition = NIL, references = EMPTY, completions = EMPTY, hover_cell = 0, hover_shown = 0, name_cell = 0;
  if (at >= 0) {
    uint32_t best = UINT32_MAX, best_name = UINT32_MAX; V cell = 0;
    for (size_t i = 0; i < g_span_cap; i++) {
      Span *sp = &g_span_tab[i];
      if (!sp->cell || sp->start > at || at >= sp->end) continue;
      if (sp->end - sp->start < best) { best = sp->end - sp->start; cell = sp->cell; }
      if (fact_get(sp->cell) && sp->end - sp->start < best_name) { best_name = sp->end - sp->start; name_cell = sp->cell; }
    }
    if (name_cell) { definition = definition_answer(name_cell); references = references_answer(name_cell); }
    if (at <= (int64_t)g_check_len) completions = completion_answer(at);
    if (cell) {
      /* A form's first cell *is* the form: hovering its head (an operator, `.`, `[`, a called
       * name) shows the whole desugared form rather than just the head symbol. */
      V shown_v = HEAD(cell), holder = cell;
      for (size_t i = 0; i < g_span_cap; i++)
        if (g_span_tab[i].cell && HEAD(g_span_tab[i].cell) == cell) { shown_v = cell; holder = g_span_tab[i].cell; break; }
      hover_cell = holder; hover_shown = shown_v;
    }
  }
  V tokens = semantic_tokens();
  if (hover_cell) {  /* markdown: what the name is (if anything is known), then the form and its residual */
    char *doc = name_cell ? hover_doc(name_cell) : 0;
    V form = hover_answer(text, n, path, hover_shown, hover_cell);
    g_vm.blen = 0;
    int just_the_name = doc && IS(HEAD(name_cell), SYM) && LEN(form) == LEN(HEAD(name_cell)) &&
                        !memcmp(TEXT(form), S_SYM(HEAD(name_cell))->text, LEN(form));
    if (doc) { PUTS(doc); free(doc); }
    if (!just_the_name) { PUTS(g_vm.blen ? "\n```lisp\n" : "```lisp\n"); buf_put(TEXT(form), LEN(form)); PUTS("\n```"); }
    hover = perm_str(buf_text(), g_vm.blen);
  }
  V res[7] = { g_diags.first, g_syms_out.first, hover, definition, references, completions, tokens };
  return plist_arr(res, 7);
}
#endif
/* analyze(text path at fuel): check_source in a forked child, so neither its definitions nor its
 * memory (Fn ids, perm space) reach the caller, a checker crash is only a diagnostic, and so is
 * an analysis that runs out of fuel (macros and checked values that compute on and on). */
static V rt_analyze(const V *a, const char *f, int ln, V *fp) {
  NEED(IS(a[0], STR), "analyze expects source text, got %s", shown(a[0]));
  NEED(IS(a[1], STR), "analyze expects a path string, got %s", shown(a[1]));
  NEED(IS_INT(a[2]), "analyze expects a byte offset (or -1), got %s", shown(a[2]));
  NEED(IS_INT(a[3]) && NUM(a[3]) > 0, "analyze expects fuel in milliseconds, got %s", shown(a[3]));
#ifdef __wasm__
  BAD("analyze is not available on wasm");
  return NIL;
#else
  int pfd[2];
  if (pipe(pfd) < 0) BAD("analyze: pipe: %s", strerror(errno));
  fflush(stdout); fflush(stderr);
  pid_t pid = fork();
  if (pid < 0) BAD("analyze: fork: %s", strerror(errno));
  if (pid == 0) {
    close(pfd[0]);
    fresh_world();
    fill_fuel(NUM(a[3]));
    V res = check_source(TEXT(a[0]), LEN(a[0]), strdup(TEXT(a[1])), NUM(a[2]));
    g_vm.blen = 0; show_data(res, f, ln, fp);
    for (size_t o = 0; o < g_vm.blen;) { ssize_t w = write(pfd[1], g_vm.buf + o, g_vm.blen - o); if (w <= 0) break; o += (size_t)w; }
    _exit(0);
  }
  close(pfd[1]);
  char *out = 0; size_t len = 0, cap = 0;
  for (;;) {
    if (len + 4096 > cap) { cap = cap ? 2 * cap : 65536; out = realloc(out, cap); }
    ssize_t r = read(pfd[0], out + len, cap - len);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    len += (size_t)r;
  }
  close(pfd[0]);
  int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || !len) {
    free(out);
    char msg[128];
    if (out_of_fuel(st)) snprintf(msg, sizeof msg, "out of fuel: checking took more than %lld ms", (long long)NUM(a[3]));
    else snprintf(msg, sizeof msg, "checker crashed (%s %d)", WIFSIGNALED(st) ? "signal" : "status", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    V d[5] = { INT(0), INT(0), INT(1), perm_str(msg, strlen(msg)), a[1] };  /* permanent, as dr_datum's */
    V answer[3] = { pcons(plist_arr(d, 5), EMPTY), EMPTY, NIL };
    return plist_arr(answer, 3);
  }
  DReader dr = { out, out, out + len };
  V v = dr_datum(&dr, f, ln, fp);
  free(out);
  return v;
#endif
}

/* ------------------------------------------------------------- Modules (`import`)
 * Every file runs in its own top-level scope. Globals are one cell per symbol (Sym.cell), so a module
 * runs in a fresh "world" where each symbol's cell is the prelude's; compiled code keeps the Cell
 * pointers it resolved, so the module's functions keep seeing their own globals once the importer's
 * world is restored. A file's value follows the block rule: if its last statement is an expression,
 * that value (e.g. `{ .add .dot }`, keeping other definitions private); otherwise the namespace of
 * all its top-level definitions, in order.
 *   v = import "vec"     binds the module's value        import "vec"   splices its fields in here
 * "vec" is looked up like Lua's `require`: the host's loaders (cosl_add_loader) first, then next to
 * the importing file, then each COSL_PATH / cosl_add_path directory; ".cosl" may be left off.
 * Each module runs once; importing it again gives the same value. A cycle is an error. */
typedef struct { CoslLoader fn; void *ud; } HostLoader;
static HostLoader *g_loaders;
static size_t g_nloaders;

static Module *module_find(const char *key) {
  for (size_t i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].key, key)) return &g_mods[i];
  return 0;
}
static Module *module_add(char *key, char *path) {
  if (g_nmods == g_cap_mods) { g_cap_mods = g_cap_mods ? 2 * g_cap_mods : 16; g_mods = realloc(g_mods, g_cap_mods * sizeof *g_mods); }
  g_mods[g_nmods] = (Module){ key, path, 0, 1 };
  return &g_mods[g_nmods++];
}
static char *real_path(const char *path) {
#ifdef __wasm__
  return strdup(path);
#else
  char *r = realpath(path, 0);
  return r ? r : strdup(path);
#endif
}
/* The program's own file is a module that is always "loading": importing it is a cycle.
 * Returns 0 if this file is already registered (cosl_eval_file runs a file once). */
static int module_root(const char *path) {
  char *key = real_path(path);
  if (module_find(key)) { free(key); return 0; }
  module_add(key, strdup(path));
  return 1;
}
static void load_path_add(const char *dir, size_t n) {
  if (!n) return;
  g_load_path = realloc(g_load_path, (g_nload_path + 1) * sizeof *g_load_path);
  g_load_path[g_nload_path++] = strndup(dir, n);
}
static void load_path_init(void) {  /* COSL_PATH=dir1:dir2 */
  const char *p = getenv("COSL_PATH");
  for (const char *q; p && *p; p = *q ? q + 1 : q) { q = strchr(p, ':'); if (!q) q = p + strlen(p); load_path_add(p, (size_t)(q - p)); }
}

/* Finds module `name` imported from file `from`: returns its source text (malloc'd), a unique key,
 * and the path its errors should name. */
static char *module_source(const char *name, const char *from, size_t *n, char **key, char **path, int required) {
  for (size_t i = 0; i < g_nloaders; i++) {
    size_t len = 0;
    const char *t = g_loaders[i].fn(&g_cosl, g_loaders[i].ud, name, &len);
    if (!t) continue;
    char *text = malloc(len + 1); memcpy(text, t, len); text[len] = 0;
    *n = len; *path = strdup(name);
    *key = malloc(strlen(name) + 10); sprintf(*key, "loader:%s", name);
    return text;
  }
  size_t nl = strlen(name);
  const char *ext = (nl > 5 && !strcmp(name + nl - 5, ".cosl")) ? "" : ".cosl";
  const char *slash = from ? strrchr(from, '/') : 0;
  char here[4096], cand[4096], tried[2048] = "";
  size_t to = 0;
  snprintf(here, sizeof here, "%.*s", slash ? (int)(slash - from) : 1, slash ? from : ".");
  size_t ndirs = name[0] == '/' ? 1 : 1 + g_nload_path;
  for (size_t d = 0; d < ndirs; d++) {
    const char *dir = name[0] == '/' ? "" : d == 0 ? here : g_load_path[d - 1];
    for (int with_ext = 1; with_ext >= 0; with_ext--) {
      if (!with_ext && !*ext) continue;
      snprintf(cand, sizeof cand, "%s%s%s%s", dir, *dir ? "/" : "", name, with_ext ? ext : "");
      char *text = slurp_file(cand, n);
      if (text) { *key = real_path(cand); *path = strdup(cand); return text; }
      if (with_ext) buf_appendf(tried, sizeof tried, &to, "\n  %s", cand);
    }
  }
  if (required) FAIL("can't find module \"%s\"; looked for:%s", name, tried);
  return 0;
}

/* Is `name` a directory next to `from` or on the load path? (for a clear `.dir` error) */
static int module_directory_exists(const char *name, const char *from) {
  const char *slash = from ? strrchr(from, '/') : 0;
  char here[4096], cand[4096];
  snprintf(here, sizeof here, "%.*s", slash ? (int)(slash - from) : 1, slash ? from : ".");
  for (size_t d = 0; d < 1 + g_nload_path; d++) {
    struct stat st;
    snprintf(cand, sizeof cand, "%s/%s", d == 0 ? here : g_load_path[d - 1], name);
    if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
  }
  return 0;
}

/* Runs module source in a fresh world and returns its value (see above). */
static V module_run(const char *text, size_t n, const char *path) {
  Cell **saved = malloc(65536 * sizeof *saved);
  for (int i = 0; i < 65536; i++) {
    V v = atomic_load(&g_syms[i]);
    saved[i] = v ? S_SYM(v)->cell : 0;
    if (v) S_SYM(v)->cell = g_prelude_cells ? g_prelude_cells[i] : 0;
  }
  List defs = { EMPTY, EMPTY }, *odefs = g_mod_defs;
  V ovalue = g_mod_value, value = 0;
  const char *of = g_vm.file; int ol = g_vm.line;
  g_mod_defs = &defs; g_mod_value = 0; g_vm.file = path;
#ifndef __wasm__
  TaskCatch tc, *outer = g_task_catch;  /* a failing module must not leave its world behind */
  tc.err[0] = tc.msg[0] = 0; tc.file = 0; tc.line = 0; tc.off = -1;
  g_task_catch = &tc;
  int failed = setjmp(tc.jb);
  if (!failed) {
    if (g_checking) check_text(text, n, path, 0); else load_source(text, n, 0);
  }
  g_task_catch = outer;
#else
  int failed = 0;
  load_source(text, n, 0);
#endif
#ifndef __wasm__
  if (!failed && g_checking) {  /* nothing runs, but a final literal { .a .b } names the public fields */
    V last = g_last_statement;
    if (IS(last, PAIR) && HEAD(last) == s_let && list_len(last) == 2 && IS(SECOND(last), PAIR) && HEAD(SECOND(last)) == s_do) {
      List names = { EMPTY, EMPTY };
      for (V c = TAIL(SECOND(last)); IS(c, PAIR); c = TAIL(c)) {
        V b = statement_binding(c); V nm = b ? bound_name(b) : 0;
        if (nm && S_SYM(nm)->cell && (S_SYM(nm)->cell->value || S_SYM(nm)->cell->lazy)) plist_add(&names, nm);
      }
      if (names.first != EMPTY) g_mod_value = module_namespace(names.first);
    }
  }
#endif
  if (!failed) value = g_mod_value ? g_mod_value : module_namespace(defs.first);
  for (int i = 0; i < 65536; i++) { V v = atomic_load(&g_syms[i]); if (v) S_SYM(v)->cell = saved[i]; }
  free(saved);
  g_mod_defs = odefs; g_mod_value = ovalue; g_vm.file = of; g_vm.line = ol;
#ifndef __wasm__
  if (failed) fail_at(tc.file, tc.line, 0, "%s", tc.msg);  /* re-raised in the importer's world */
#endif
  return value;
}

/* A namespace closure of the given global names, read from the current world. */
static V module_namespace(V names_list) {
  int n = list_len(names_list);
  V *names = malloc((size_t)(n + 1) * sizeof(V)), *vals = malloc((size_t)(n + 1) * sizeof(V));
  uint16_t *fids = malloc((size_t)(n + 1) * sizeof(uint16_t));
  int i = 0;
  for (V l = names_list; l != EMPTY; l = TAIL(l), i++) {
    Cell *cell = S_SYM(HEAD(l))->cell;
    names[i] = HEAD(l); vals[i] = cell->value ? cell->value : cell->lazy;  /* a checked module: its unrun values */
    fids[i] = IS(vals[i], FN) ? FN_OF(vals[i])->id : 0;  /* fields never change: calls devirtualize */
  }
  Fn *desc = make_ns_desc_runtime(names, fids, n);
  V *p = perm_alloc(2 + (size_t)n);
  p[0] = HDR(FN, (size_t)n); p[1] = (V)(uintptr_t)desc;
  for (i = 0; i < n; i++) p[2 + i] = vals[i];
  free(names); free(vals); free(fids);
  return (V)(uintptr_t)p;
}

static V import_module(V form) {
  if (list_len(form) != 2 || !IS(SECOND(form), STR)) FAIL("usage: import \"name\"  or  v = import \"name\"");
  return import_module_named(TEXT(SECOND(form)), 1);
}

/* The value of module `name` (loading it the first time); 0 if it doesn't exist and !required. */
static V import_module_named(const char *name, int required) {
  size_t n = 0; char *key = 0, *path = 0;
  char *text = module_source(name, g_vm.file, &n, &key, &path, required);
  if (!text) return 0;
  Module *m = module_find(key);
  if (m) {
    free(text); free(key); free(path);
    if (m->loading) {
      char chain[2048]; size_t o = 0; chain[0] = 0;
      for (size_t i = 0; i < g_nmods; i++) if (g_mods[i].loading) buf_appendf(chain, sizeof chain, &o, "%s -> ", g_mods[i].path);
      FAIL("import cycle: %s%s", chain, m->path);
    }
    return m->value;
  }
  size_t idx = (size_t)(module_add(key, path) - g_mods);
  V v = module_run(text, n, S_SYM(sym(path))->text);
  free(text);
  g_mods[idx].value = v; g_mods[idx].loading = 0;
  return v;
}

/* `import "name"` as a statement: define each field of the module here (macros keep working). */
static void import_splice(V ns) {
  if (!(IS(ns, FN) && FN_OF(ns)->is_ns)) FAIL("import: this module's value is not a namespace, so it can't be spliced in (write v = import \"...\")");
  Fn *f = FN_OF(ns);
  List *odefs = g_mod_defs; g_mod_defs = 0;  /* a module exports what it defines, not what it imports */
  for (int i = 0; i < f->n_fields; i++) {
    V v = UPVAL(ns, (size_t)i), nm = f->env_names[i];
    if (S_SYM(nm)->cell && S_SYM(nm)->cell->value == v) continue;  /* the same import again */
    define_global(nm, v, IS(v, FN) && FN_OF(v)->is_macro, 0);
  }
  g_mod_defs = odefs;
}

static const char g_prelude[] =
"; arguments\n"
"; The program's command-line arguments, a list of strings.\n"
"= arguments list()\n"  /* the program's command-line arguments; main sets them */
"; Any(x)\n"
"; A type that every value has: true.\n"
"= Any   (v) { true }\n"
"; Nil(x)\n"
"; The type of nil: true when `x` is nil.\n"
"= Nil   (v) { v==nil }\n"
"; x:Integer()\n"
"; The type of integers. Types are functions: `Integer(3)` is true, `xs:filter(Integer)` keeps the integers.\n"
"= Integer   (v) { type(v)==\"number\" }\n"
"; x:Float()\n"
"; The type of floats.\n"
"= Float (v) { type(v)==\"float\" }\n"
"; x:Number()\n"
"; An integer or a float.\n"
"= Number   (v) { or Integer(v) Float(v) }\n"
"; x:Boolean()\n"
"; true or false.\n"
"= Boolean  (v) { type(v)==\"boolean\" }\n"
"; x:String()\n"
"; The type of strings.\n"
"= String   (v) { type(v)==\"string\" }\n"
"; x:Symbol()\n"
"; The type of symbols (names as data: `quote(a)`, `'a`).\n"
"= Symbol   (v) { type(v)==\"symbol\" }\n"
"; x:List()\n"
"; The type of lists.\n"
"= List  (v) { type(v)==\"list\" }\n"
"; x:Vector()\n"
"; The type of vectors.\n"
"= Vector   (v) { type(v)==\"vector\" }\n"
"; x:Sequence()\n"
"; A list or a vector.\n"
"= Sequence   (v) { or List(v) Vector(v) }\n"
"; x:Function()\n"
"; The type of functions, which in COSL is every closure: namespaces, types, actors too.\n"
"= Function    (v) { type(v)==\"function\" }\n"
"; x:File()\n"
"; The type of open files.\n"
"= File  (v) { type(v)==\"file\" }\n"
"; x:Pointer()\n"
"; The type of C pointers (from ffi).\n"
"= Pointer   (v) { type(v)==\"ptr\" }\n"
"= %reduce_vec (f acc v i n) { if i>n { acc } { %reduce_vec f f(acc v[i]) v i+1 n } }\n"
"= %reduce_list (f acc l) { if empty?(l) { acc } { %reduce_list f f(acc head(l)) tail(l) } }\n"
"= %reduce_seq (f acc l) { if Vector(l) { %reduce_vec f acc l 1 length(l) } { %reduce_list f acc l } }\n"
"; xs:reduce(f start)\n"
"; Combine the elements from the left: `[1 2 3]:reduce(+ 0)` is 6, `f(f(f(0 1) 2) 3)`.\n"
"= reduce (a b c) {\n"
"  if Sequence(a) {\n"
"    if Function(b) { %reduce_seq b c a } { %reduce_seq c b a }\n"
"  } { %reduce_seq a b c }\n"
"}\n"
"= %map_vec (f v i n acc) { if i>n { acc } { %map_vec f v i+1 n grow(acc f(v[i])) } }\n"
"= %map_list (f l) { if empty?(l) { list() } { cons f(head(l)) %map_list(f tail(l)) } }\n"
"; xs:map(f)\n"
"; f applied to each element, in a list or vector like xs: `[1 2 3]:map((x) = x * x)`.\n"
"= map (a b) {\n"
"  if Sequence(a) {\n"
"    if Vector(a) { %map_vec b a 1 length(a) [] } { %map_list b a }\n"
"  } {\n"
"    if Vector(b) { %map_vec a b 1 length(b) [] } { %map_list a b }\n"
"  }\n"
"}\n"
"= %filter_vec (f v i n acc) {\n"
"  if i>n { acc } {\n"
"    = x v[i]\n"
"    %filter_vec f v i+1 n (if f(x) grow(acc x) acc)\n"
"  }\n"
"}\n"
"= %filter_list (f l) {\n"
"  if empty?(l) { list() } { if f(head(l)) { cons head(l) %filter_list(f tail(l)) } { %filter_list f tail(l) } }\n"
"}\n"
"; xs:filter(test)\n"
"; The elements for which `test` is true: `xs:filter(Integer)`, `xs:filter((x) = x > 0)`.\n"
"= filter (a b) {\n"
"  if Sequence(a) {\n"
"    if Vector(a) { %filter_vec b a 1 length(a) [] } { %filter_list b a }\n"
"  } {\n"
"    if Vector(b) { %filter_vec a b 1 length(b) [] } { %filter_list a b }\n"
"  }\n"
"}\n"
"= %rev_vec (v i acc) { if i<1 { acc } { %rev_vec v i-1 grow(acc v[i]) } }\n"
"; xs:reverse()\n"
"; The elements in the opposite order.\n"
"= reverse (l) { if Vector(l) { %rev_vec l length(l) [] } { %reduce_list (= (acc x) cons(x acc)) list() l } }\n"
"; append(xs ys ...)\n"
"; The lists (or vectors) one after the other.\n"
"= append (& ls) {\n"
"  if empty?(ls) { list() } {\n"
"    = h head(ls)\n"
"    if empty?(tail(ls)) { %append h (if Vector(h) [] list()) } { %reduce_list %append h tail(ls) }\n"
"  }\n"
"}\n"
"; range(from to)\n"
"; The list of integers `from`, ..., `to`: `range(1 3)` is `(1 2 3)`.\n"
"= range (a b) {\n"
"  = down (b acc) { if b<a { acc } { down b-1 cons(b acc) } }\n"
"  down b list()\n"
"}\n"
"= %last_list (l) { if empty?(tail(l)) { head l } { %last_list tail(l) } }\n"
"; xs:last()\n"
"; The last element.\n"
"= last (l) { if Vector(l) { l[length(l)] } { %last_list l } }\n"
"= %take_vec (v i n acc) { if i>n { acc } { %take_vec v i+1 n grow(acc v[i]) } }\n"
"= %but_last_list (l) { if empty?(tail(l)) { list() } { cons head(l) %but_last_list(tail(l)) } }\n"
"; xs:but_last()\n"
"; All the elements but the last.\n"
"= but_last (l) { if Vector(l) { %take_vec l 1 length(l)-1 [] } { %but_last_list l } }\n"
"; unless test { body }\n"
"; The body, unless the test is true (a macro: `if test { nil } else { body }`).\n"
"= unless (quote(test) quote(body)) { list quote(if) test nil body }\n"
"; items:each(names { body })\n"
"; Run the body for each item, `names` bound to it (a macro over `reduce`).\n"
"= each (quote(items) quote(names) quote(body)) {\n"
"  list quote(reduce) list(quote(=) cons(quote(_) names) body) nil items\n"
"}\n"
"; for x in items { body }\n"
"; Run the body for each item, with `x` bound to it.\n"
"= for (quote(name) quote(in) quote(items) quote(body)) { list quote(each) items list(name) body }\n"
"= %choose (lines) {\n"
"  if empty?(lines) { nil } {\n"
"    if empty?(tail(lines)) { head lines } {\n"
"      = c head(lines)\n"
"      = ans (if empty?(tail(tail(c))) c[2] tail(c))\n"
"      list quote(if) head(c) ans %choose(tail(lines))\n"
"    }\n"
"  }\n"
"}\n"
"; choose { test answer ... otherwise }\n"
"; The answer of the first true test (one `test answer` a line), else the last line: a macro, so nested `if`s, no cost at run time.\n"
"= choose (quote(body)) {\n"
"  = blk (if head(body)==quote(=) head(tail(body)) body)\n"
"  %choose tail(blk)\n"
"}\n"
"; Cedric's device (supports multi-block braces separated by `else` / `also`)\n"
"= %take (n l) { if (or n<=0 empty?(l)) { list() } { cons head(l) %take(n-1 tail(l)) } }\n"
"= %drop (n l) { if (or n<=0 empty?(l)) { l } { %drop n-1 tail(l) } }\n"
"; with_words(names words parts)\n"
"; The engine of `activity` (Cedric's device): builds the block that binds `names` to `parts`.\n"
"= with_words (names words parts) {\n"
"  = n length(names)\n"
"  cons list(quote(=) names cons(quote(do) append(words %drop(n parts)))) %take(n parts)\n"
"}\n"
"; activity name (params) { words }\n"
"; Cedric's device: a function whose calls are written as a block of `word value` lines.\n"
"= activity (quote(name) & quote(spec)) {\n"
"  = names (if length(spec)==1 list() head(spec))\n"
"  = b last(spec)\n"
"  = inner (if head(b)==quote(=) head(tail(b)) b)\n"
"  = words tail(inner)\n"
"  list quote(=) name quote((& quote(parts))) list(quote(with_words) list(quote(quote) names) list(quote(quote) words) quote(parts))\n"
"}\n"
"; Homoiconic types & packed numeric vectors\n"
"; f64_vector(a b ...)\n"
"; A packed vector of floats (8 bytes each, no boxing).\n"
"= f64_vector (& xs) { %reduce_list grow vector_of(quote(f64)) xs }\n"
"; i64_vector(a b ...)\n"
"; A packed vector of 64-bit integers.\n"
"= i64_vector (& xs) { %reduce_list grow vector_of(quote(i64)) xs }\n"
"; i32_vector(a b ...)\n"
"; A packed vector of 32-bit integers.\n"
"= i32_vector (& xs) { %reduce_list grow vector_of(quote(i32)) xs }\n"
"; u8_vector(a b ...)\n"
"; A packed vector of bytes.\n"
"= u8_vector  (& xs) { %reduce_list grow vector_of(quote(u8))  xs }\n"
"; extern library name (argument_types) return_type\n"
"; Bind a C function: `extern libm sin (f64) f64` makes `sin` callable, with no boxing.\n"
"= extern (quote(lib) quote(name) quote(args) quote(ret)) {\n"
"  list quote(=) name list(quote(%c_function) lib string(name) list(quote(quote) ret) list(quote(quote) args))\n"
"}\n"
"; x:Maybe(T)()\n"
"; A type: nil, or a value of type T: `Maybe(String)(name)`.\n"
"= Maybe (T)   { = (v) { or v==nil T(v) } }\n"
"; Or(A B)\n"
"; A type: a value of type A or of type B.\n"
"= Or    (A B) { = (v) { or A(v) B(v) } }\n"
"; And(A B)\n"
"; A type: a value of both types A and B.\n"
"= And   (A B) { = (v) { and A(v) B(v) } }\n"
"; Shape(quote((x y)))\n"
"; A type: a namespace with exactly these fields, in this order.\n"
"= Shape (ks)  { = (v) { and Function(v) keys(v)==ks } }\n"
"= %fields_ok (spec ks v) {\n"
"  if empty?(ks) { true } {\n"
"    = k head(ks)\n"
"    and at(spec k)(at(v k)) %fields_ok(spec tail(ks) v)\n"
"  }\n"
"}\n"
"= %has_key (ks k) {\n"
"  if empty?(ks) { false } { or head(ks)==k %has_key(tail(ks) k) }\n"
"}\n"
"= %has_fields (spec ks vks v) {\n"
"  if empty?(ks) { true } {\n"
"    = k head(ks)\n"
"    and %has_key(vks k) at(spec k)(at(v k)) %has_fields(spec tail(ks) vks v)\n"
"  }\n"
"}\n"
"= %record (spec) {\n"
"  = ks keys(spec)\n"
"  = T (v) { and Function(v) keys(v)==ks %fields_ok(spec ks v) }\n"
"  T\n"
"}\n"
"= %has (spec) {\n"
"  = ks keys(spec)\n"
"  = T (v) { and Function(v) %has_fields(spec ks keys(v) v) }\n"
"  T\n"
"}\n"
"= %spec_field (s) {\n"
"  if type(s)==\"list\" {\n"
"    list quote(=) last(s) (if length(s)==2 head(s) but_last(s))\n"
"  } { list quote(=) s quote(Any) }\n"
"}\n"
"= %spec_ns (specs) {\n"
"  if (and length(specs)==1 type(head(specs))==\"list\" head(head(specs))==quote(=)) {\n"
"    head specs\n"
"  } { list quote(=) cons(quote(do) map(%spec_field specs)) }\n"
"}\n"
"; Record(Integer(x) String(name))\n"
"; A type: a namespace with exactly these fields, each of its type.\n"
"= Record (& quote(specs)) { list quote(%record) %spec_ns(specs) }\n"
"; Has(Integer(x))\n"
"; A type: a namespace with at least these fields, each of its type.\n"
"= Has    (& quote(specs)) { list quote(%has)    %spec_ns(specs) }\n"
"; the(T x)\n"
"; x, after checking that it has type T (else a failure that says so). In parameter lists, `f (Integer(n)) = ...` does it for you.\n"
"= the (quote(T) quote(expr)) {\n"
"  = msg string(\"type error: expected \" T \", got \")\n"
"  if type(expr)==\"symbol\" {\n"
"    list(quote(if) list(T expr) expr list(quote(fail) msg expr))\n"
"  } {\n"
"    list(quote(%do) list(quote(=) quote(%tv) expr) list(quote(if) list(T quote(%tv)) quote(%tv) list(quote(fail) msg quote(%tv))))\n"
"  }\n"
"}\n"
"; promise()\n"
"; A promise: `p(value)` fulfills it, `await(p)` waits for it.\n"
"= promise () { actor((= (v) v)) }\n"
"; --- I/O helpers, demoted pure-COSL functions & namespace tables ---\n"
"= %bytes_loop (s i n acc) {\n"
"  if i > n { acc } { %bytes_loop s i + 1 n grow(acc s[i]) }\n"
"}\n"
"; s:bytes()\n"
"; The bytes of a string, as a u8 vector.\n"
"= bytes (s) {\n"
"  if type(s) != \"string\" { fail \"bytes expects a string\" }\n"
"  %bytes_loop s 1 length(s) vector_of(quote(u8))\n"
"}\n"
"= %replace_loop (s old new i n m acc) {\n"
"  if i > n { acc } {\n"
"    if i + m - 1 <= n and slice(s i m) == old {\n"
"      %replace_loop s old new i + m n m acc .. new\n"
"    } {\n"
"      %replace_loop s old new i + 1 n m acc .. slice(s i 1)\n"
"    }\n"
"  }\n"
"}\n"
"; s:replace(old new)\n"
"; The string `s` with every `old` replaced by `new`.\n"
"= replace (s old new) {\n"
"  if type(s) != \"string\" { fail \"replace expects three strings\" }\n"
"  if type(old) != \"string\" { fail \"replace expects three strings\" }\n"
"  if type(new) != \"string\" { fail \"replace expects three strings\" }\n"
"  = m length(old)\n"
"  if m == 0 { fail \"replace can't search for an empty string\" }\n"
"  %replace_loop s old new 1 length(s) m \"\"\n"
"}\n"
"; value:or_fail(context)\n"
"; value, unless it is nil with a condition in `last_error()`: then a failure that names it, `open(p \"r\"):or_fail(\"open\")`. At end of file (nil, no condition) nil passes through.\n"
"= or_fail (value context) {\n"  /* open(p \"r\"):or_fail(\"open\"): a condition becomes a failure */
"  if value == nil and last_error() != \"\" { fail context \": \" last_error() } else { value }\n"  /* (nil, \"\": end of file) */
"}\n"
"; f:io.write_all(data)\n"
"; Write all of `data` to file f, however many writes it takes.\n"
"= %io_write_all (f d) {\n"
"  = n write(f d)\n"
"  if n == nil { nil } {\n"
"    = total length(d)\n"
"    if n >= total { n } {\n"
"      if n > 0 {\n"
"        = r %io_write_all(f slice(d n + 1 total - n))\n"
"        if r == nil { nil } { n + r }\n"
"      } { nil }\n"
"    }\n"
"  }\n"
"}\n"
"; f:io.read_line()\n"
"; The next line of file f, without its newline; nil at end of file.\n"
"= %io_read_line (f) {\n"
"  = l %read_line_raw(f)\n"
"  if l == nil {\n"
"    fail \"read_line: \" last_error()\n"
"  } {\n"
"    if l == \"\" { nil } {\n"
"      if l[length(l)] == 10 { slice(l 1 length(l) - 1) } { l }\n"
"    }\n"
"  }\n"
"}\n"
"= %io_write_vals (f xs) {\n"
"  if empty?(xs) { true } {\n"
"    = r %io_write_all(f string(head(xs)))\n"
"    if r == nil { fail \"write_to: \" last_error() } { %io_write_vals f tail(xs) }\n"
"  }\n"
"}\n"
"; io.write_to(f a b ...)\n"
"; Write the arguments, as text, to file f.\n"
"= %io_write_to (& xs) {\n"
"  if empty?(xs) { fail \"write_to expects a file\" } {\n"
"    %io_write_vals head(xs) tail(xs)\n"
"  }\n"
"}\n"
"; io.with_file(path mode (f) = { ... })\n"
"; Open a file, run the function with it, and close it afterwards (also on a failure).\n"
"= %io_with_file (p m body) {\n"
"  = f open(p m)\n"
"  if f == nil { fail \"with_file: \" last_error() } {\n"
"    {\n"
"      defer close f\n"
"      body(f)\n"
"    }\n"
"  }\n"
"}\n"
"; io.read_file(path)\n"
"; The whole file, as a string.\n"
"= %io_read_file (p) {\n"
"  = f open(p \"r\")\n"
"  if f == nil { fail \"read_file: \" last_error() } {\n"
"    {\n"
"      defer close f\n"
"      = d read_all(f)\n"
"      if d == nil { fail \"read_all: \" last_error() } { d }\n"
"    }\n"
"  }\n"
"}\n"
"; io.write_file(path data)\n"
"; Write a file (replacing it) with the string or bytes `data`.\n"
"= %io_write_file (p d) {\n"
"  = f open(p \"w\")\n"
"  if f == nil { fail \"write_file: \" last_error() } {\n"
"    {\n"
"      defer close f\n"
"      = n %io_write_all(f d)\n"
"      if n == nil { fail \"write_file: \" last_error() } { n }\n"
"    }\n"
"  }\n"
"}\n"
"; io.append_file(path data)\n"
"; Add `data` at the end of a file.\n"
"= %io_append_file (p d) {\n"
"  = f open(p \"a\")\n"
"  if f == nil { fail \"append_file: \" last_error() } {\n"
"    {\n"
"      defer close f\n"
"      = n %io_write_all(f d)\n"
"      if n == nil { fail \"append_file: \" last_error() } { n }\n"
"    }\n"
"  }\n"
"}\n"
"= %io_read_lines_loop (f acc) {\n"
"  = l %io_read_line(f)\n"
"  if l == nil { acc } { %io_read_lines_loop f cons(l acc) }\n"
"}\n"
"; io.read_lines(path)\n"
"; All the lines of a file, as a list.\n"
"= %io_read_lines (p) {\n"
"  = f open(p \"r\")\n"
"  if f == nil { fail \"read_lines: \" last_error() } {\n"
"    {\n"
"      defer close f\n"
"      = ls %io_read_lines_loop(f list())\n"
"      reverse(ls)\n"
"    }\n"
"  }\n"
"}\n"
"; io.read_line(f)  io.read_file(path)  io.write_file(path data) ...\n"
"; Files and the standard streams: stdin stdout stderr read_line read_lines read_file write_file append_file write_all write_to with_file.\n"
"= io {\n"
"  stdin = %stdin\n"
"  stdout = %stdout\n"
"  stderr = %stderr\n"
"  read_line = %io_read_line\n"
"  read_lines = %io_read_lines\n"
"  read_file = %io_read_file\n"
"  write_file = %io_write_file\n"
"  append_file = %io_append_file\n"
"  write_all = %io_write_all\n"
"  write_to = %io_write_to\n"
"  with_file = %io_with_file\n"
"}\n"
"= %print_parts (xs acc) {\n"
"  if empty?(xs) { acc } {\n"
"    if empty?(tail(xs)) { acc .. string(head(xs)) } {\n"
"      %print_parts tail(xs) acc .. string(head(xs)) .. \" \"\n"
"    }\n"
"  }\n"
"}\n"
"; print(a b ...)\n"
"; Write the arguments to standard output, separated by spaces, then a new line.\n"
"= print (& xs) {\n"
"  = s %print_parts(xs \"\")\n"
"  = line s .. \"\\n\"\n"
"  = r %io_write_all(%stdout line)\n"
"  if r == nil { fail \"print: \" last_error() } { nil }\n"
"}\n"
"; print_error(a b ...)\n"
"; Like print, to standard error.\n"
"= print_error (& xs) {\n"
"  = s %print_parts(xs \"\")\n"
"  = line s .. \"\\n\"\n"
"  = r %io_write_all(%stderr line)\n"
"  if r == nil { fail \"print_error: \" last_error() } { nil }\n"
"}\n"
"; ffi.open(library)  ffi.function(library name argument_types return_type)\n"
"; Load C libraries and bind their functions (see also extern).\n"
"= ffi {\n"
"  open = %c_open\n"
"  function = %c_function\n"
"}\n";

static SOME_BUILDS const char *prelude_text(void) { return g_prelude; }

#ifndef __wasm__
static void on_stack_overflow(int sig) { (void)sig; if (g_has_jmpbuf) siglongjmp(g_overflowed, 1); _exit(139); }
#endif

/* ------------------------------------------------------------- Embedding Runtime (cosl.h) */
static void run_pending_defers_safe(void) {
  if (g_cur_actor_slot >= 0 || g_cur_actor_id != 0 || !g_vm.ndefers || !g_vm.defers) return;
  const size_t each = (size_t)1 << 22;
  static V *spare_stk;
  if (!spare_stk) spare_stk = reserve_mem(each);
  V *ss = g_vm.stack, *sa = g_vm.stack_a, *tb = g_vm.top_b;
  g_vm.stack = spare_stk;
  g_vm.stack_a = g_vm.spare_a;
  g_vm.top_b = g_vm.stack_a + (each / 8);
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  g_vm.stack = ss; g_vm.stack_a = sa; g_vm.top_b = tb;
}

/* Reset every process-global runtime table so a fresh cosl_open() can re-boot. */
static void reset_global_runtime(void) {
  for (size_t i = 0; i < g_nmods; i++) { free(g_mods[i].key); free(g_mods[i].path); }
  g_nmods = 0;
  for (size_t i = 0; i < g_nload_path; i++) free(g_load_path[i]);
  g_nload_path = 0; g_nloaders = 0;
  memset(&g_vm, 0, sizeof g_vm);
  memset(&g_boot_vm, 0, sizeof g_boot_vm);
  g_cur_actor_id = 0; g_cur_actor_slot = -1;
  g_arena = g_shared_perm_limit = g_actor_perm = g_actor_perm_hi = 0;
  for (int i = 0; i < MAX_FNS; i++) g_fns[i] = 0;
  atomic_store_explicit(&g_nfns, 0, memory_order_relaxed);
  g_actor_send_fid = g_become_tag_fid = 0;
  g_actor_send_fn = g_become_tag_fn = 0;
  atomic_store(&g_agg_moved, 0); atomic_store(&g_agg_tidies, 0);
  atomic_store(&g_agg_vers, 0); atomic_store(&g_agg_fused, 0);
  g_ts = (ThreadStats){ 0 };
  for (int i = 0; i < 65536; i++) atomic_store_explicit(&g_syms[i], 0, memory_order_relaxed);
  g_nsyms = 0;
  for (uint16_t i = 1; i <= g_nshapes; i++) free(g_shapes[i].names);
  memset(g_shapes, 0, sizeof g_shapes); g_nshapes = 0;
  memset(g_ns_fns, 0, sizeof g_ns_fns); g_n_ns_fns = 0;
  g_stat_desc = 0;
  memset(g_prim_wrappers, 0, sizeof g_prim_wrappers);
  free(g_actors); g_actors = 0; g_nactors = g_cap_actors = 0;
  g_nfree_slots = 0;
  memset(g_actor_slots, 0, sizeof g_actor_slots);
  mu_init(&g_sym_mu); mu_init(&g_actor_mu); mu_init(&g_compile_mu);
#if !CL_HAS_THREADS
  g_task_head = g_task_tail = 0;
#else
  g_workers_started = 0; g_worker_count = 0; g_next_worker = 0; g_task_active = 0;
  atomic_store(&g_worker_shutdown, 0);
  g_timers = 0; g_timer_started = 0; atomic_store(&g_timer_stop, 0); mu_init(&g_timer_mu); cv_init(&g_timer_cv);
  g_fd_waits = 0;
#if CL_HAS_EPOLL
  g_epoll_fd = g_poll_event_fd = -1; g_poller_started = 0; atomic_store(&g_poller_stop, 0);
#endif
#endif
  mu_init(&g_task_mu); cv_init(&g_task_cv);
#if CL_HAS_JIT
  memset(g_main_counters, 0, sizeof g_main_counters);
  memset(g_main_fconst, 0, sizeof g_main_fconst);
  g_main_code_prot = 0;
#if CL_HAS_THREADS
  for (int i = 0; i < MAX_ACTOR_SLOTS; i++) g_actor_homes[i].prot = 0;
#endif
#endif
}

typedef struct {
  size_t sh_perm_sz, act_perm_sz, redzone, ab_sz, sp_sz;
  size_t sl_perm, sl_st, sl_ab, sl_total;
  size_t stk_sz, def_sz, total;
} CoslLayout;

static void cosl_layout(size_t arena_bytes, CoslLayout *L) {
#ifdef __wasm__
  (void)arena_bytes;
  L->sh_perm_sz = (size_t)20 << 20; L->act_perm_sz = (size_t)2 << 20; L->redzone = 0;
  L->ab_sz = (size_t)96 << 20; L->sp_sz = (size_t)4 << 20;
  L->sl_perm = 0; L->sl_st = (size_t)384 << 10; L->sl_ab = (size_t)1536 << 10;
  L->sl_total = L->sl_perm + 2 * L->sl_st + 2 * L->sl_ab;
  L->stk_sz = (size_t)16 << 20; L->def_sz = (size_t)2 << 20;
  L->total = L->sh_perm_sz + 2 * L->ab_sz + L->sp_sz + (size_t)MAX_ACTOR_SLOTS * L->sl_total;
#else
  const size_t KB = 1024, MB = (size_t)1 << 20, GB = (size_t)1 << 30;
  if (arena_bytes == 0) {
    L->sh_perm_sz = 256 * MB; L->act_perm_sz = 64 * MB; L->redzone = 65536;
    L->ab_sz = 1024 * MB; L->sp_sz = 32 * MB;
    L->sl_perm = 4 * MB; L->sl_st = 2 * MB; L->sl_ab = 18 * MB;
    L->sl_total = L->sl_perm + 2 * L->sl_st + 2 * L->sl_ab;
    L->stk_sz = GB; L->def_sz = GB / 4;
    L->total = 8 * GB;
    return;
  }
  size_t page = 65536, total = arena_bytes & ~(page - 1);
  if (total < 8 * MB) total = 8 * MB;
  L->redzone = page;
  L->sh_perm_sz = (total / 32) & ~(page - 1); if (L->sh_perm_sz < 1 * MB) L->sh_perm_sz = 1 * MB;
  L->act_perm_sz = L->sh_perm_sz / 4;
  L->ab_sz = (total / 8) & ~(page - 1); if (L->ab_sz < 256 * KB) L->ab_sz = 256 * KB;
  L->sp_sz = (total / 256) & ~(page - 1); if (L->sp_sz < page) L->sp_sz = page;
  size_t used = L->sh_perm_sz + 2 * L->ab_sz + L->sp_sz;
  size_t pool = total > used ? total - used : 0;
  size_t per = (pool / MAX_ACTOR_SLOTS) & ~(size_t)4095;
  /* same ratio as the default layout: perm : each state bank : each stack bank = 4 : 2 : 18 */
  L->sl_perm = per * 4 / 44; if (L->sl_perm < KB) L->sl_perm = KB;
  L->sl_st   = per * 2 / 44; if (L->sl_st < KB) L->sl_st = KB;
  L->sl_ab   = per * 18 / 44; if (L->sl_ab < 4 * KB) L->sl_ab = 4 * KB;
  L->sl_total = L->sl_perm + 2 * L->sl_st + 2 * L->sl_ab;
  L->total = used + (size_t)MAX_ACTOR_SLOTS * L->sl_total;
  L->stk_sz = total / 8; if (L->stk_sz < 4 * MB) L->stk_sz = 4 * MB;
  L->def_sz = total / 32; if (L->def_sz < 1 * MB) L->def_sz = 1 * MB;
#endif
}

static size_t g_boot_stk_sz, g_boot_def_sz;

static int cosl_boot(const CoslConfig *cfg) {
  CoslLayout L;
  cosl_layout(cfg ? cfg->arena_bytes : 0, &L);
  g_vm.use_jit = 1; g_vm.threaded = !CL_HAS_NATIVE_JIT;
  g_vm.fuse_loops = 1; g_vm.hot_threshold = 300;
  if (cfg) {
    unsigned fl = cfg->flags;
    if (fl & COSL_CFG_NO_JIT)      g_vm.use_jit = 0;
    if (fl & COSL_CFG_NO_FUSE)     g_vm.fuse_loops = 0;
    if (fl & COSL_CFG_SHOW_LOOPS)  g_vm.show_loops = 1;
    if (fl & COSL_CFG_THREADED)    g_vm.threaded = 1;
    if (fl & COSL_CFG_NO_THREADED) g_vm.threaded = 0;
    if (cfg->hot_threshold > 0)   g_vm.hot_threshold = cfg->hot_threshold;
  }
  g_vm.nregs = g_vm.threaded ? CL_TH_NREGS : CL_NREGS;

#ifdef __wasm__
  g_arena = g_vm.arena = reserve_mem(L.total);
#else
  char *ar = mmap(0, L.total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (ar == MAP_FAILED) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "%s: mmap: %s\n", "cosl", strerror(errno));
    g_cosl.has_err = 1;
    return -1;
  }
  mprotect(ar + L.sh_perm_sz - L.redzone, L.redzone, PROT_NONE);
  mprotect(ar + L.sh_perm_sz + L.ab_sz - L.redzone, L.redzone, PROT_NONE);
  mprotect(ar + L.sh_perm_sz + 2 * L.ab_sz - L.redzone, L.redzone, PROT_NONE);
  mprotect(ar + L.total - L.redzone, L.redzone, PROT_NONE);
  g_cosl.arena_map = ar; g_cosl.arena_map_len = L.total;
  g_arena = g_vm.arena = (V *)(uintptr_t)ar;
  stack_t alt = { .ss_sp = malloc(65536), .ss_size = 65536 };
  sigaltstack(&alt, 0);
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_stack_overflow; sa.sa_flags = SA_ONSTACK;
  sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
#endif
  g_vm.perm = g_vm.perm_base = g_arena;
  g_shared_perm_limit = g_arena + (L.sh_perm_sz - L.redzone) / 8;
  g_actor_perm_hi = g_shared_perm_limit;
  V *main_actor_perm_lo = g_arena + (L.sh_perm_sz - L.act_perm_sz) / 8;
  g_vm.perm_limit = main_actor_perm_lo;
  g_vm.stack_a = g_arena + L.sh_perm_sz / 8;
  g_vm.stack_b = g_vm.top_b = g_vm.stack_a + L.ab_sz / 8;
  g_vm.spare_a = g_vm.stack_b + L.ab_sz / 8;
  V *pool_base = g_vm.spare_a + L.sp_sz / 8;
  for (int i = 0; i < MAX_ACTOR_SLOTS; i++) {
    V *b = pool_base + (size_t)i * (L.sl_total / 8);
    g_actor_slots[i].perm_base     = b;
    g_actor_slots[i].state_bank[0] = b + L.sl_perm / 8;
    g_actor_slots[i].state_bank[1] = g_actor_slots[i].state_bank[0] + L.sl_st / 8;
    g_actor_slots[i].stack_a       = g_actor_slots[i].state_bank[1] + L.sl_st / 8;
    g_actor_slots[i].stack_b       = g_actor_slots[i].stack_a + L.sl_ab / 8;
    g_actor_slots[i].end           = g_actor_slots[i].stack_b + L.sl_ab / 8;
    g_free_slots[g_nfree_slots++]  = MAX_ACTOR_SLOTS - 1 - i;
  }
  g_boot_stk_sz = L.stk_sz; g_boot_def_sz = L.def_sz;
  g_vm.stack = reserve_mem(L.stk_sz);
  g_vm.defers = reserve_mem(L.def_sz);
  g_cosl.stack_map = g_vm.stack; g_cosl.defers_map = g_vm.defers;
  cv_init(&g_slot_cv);

  struct { V *v; const char *s; } kws[] = {
    { &s_do, "do" }, { &s_if, "if" }, { &s_let, "=" },
    { &s_dot, "." },
    { &s_quote, "quote" },
    { &s_and, "and" }, { &s_or, "or" }, { &s_amp, "&" }, { &s_defer, "defer" }, { &s_import, "import" },
    { &s_cons, "%cons" },
    { &s_vec, "vector" }, { &s_grow, "grow-a" }, { &s_promote, "promote" },
    { &s_green, "%green" }, { &s_guard, "%guard" },
    { &s_scope_o, "%scope-open" }, { &s_scope_c, "%scope-close" }, { &s_jump, "%jump" },
    { &s_jver, "%jump-version" }, { &s_if_cut, "%if-cut" },
    { &s_let_call, "%let-call" }, { &s_call, "%call" }, { &s_tail, "%tail-call" },
    { &s_again, "again" }, { &s_ret, "%return" }, { &s_exit, "%exit" },
    { &s_p_ab, "promote-ab" }, { &s_upval, "upvalue" }, { &s_global, "global" },
    { &s_cons_b, "cons-b" }, { &s_vec_b, "vector-b" }, { &s_grow_b, "grow-b" },
    { &s_grow_f64, "grow-f64-a" }, { &s_grow_f64_b, "grow-f64-b" },
    { &s_clos, "closure" }, { &s_clos_b, "closure-b" },
    { &s_iadd, "%+" }, { &s_isub, "%-" }, { &s_imul, "%*" }, { &s_idiv, "%floor-divide" }, { &s_imod, "%%" },
    { &s_fadd, "%f+" }, { &s_fsub, "%f-" }, { &s_fmul, "%f*" }, { &s_fdiv, "%f/" }, { &s_idiv_f, "%integer/" },
    { &s_fsqrt, "%float-square-root" }, { &s_itof, "%integer-to-float" }, { &s_ftoi, "%float-to-integer" },
    { &s_ilt, "%<" }, { &s_ile, "%<=" }, { &s_igt, "%>" }, { &s_ige, "%>=" },
    { &s_ieq, "%==" }, { &s_ine, "%!=" },
    { &s_flt, "%f<" }, { &s_fle, "%f<=" }, { &s_fgt, "%f>" }, { &s_fge, "%f>=" },
    { &s_feq, "%f==" }, { &s_fne, "%f!=" },
    { &s_box_flt, "%box-float" }, { &s_box_flt_b, "%box-float-b" }, { &s_unbox_flt, "%unbox-float" },
    { &s_ffi, "%ffi" },
    { &s_uhead, "%head" }, { &s_utail, "%tail" },
    { &s_uempty, "%empty?" }, { &s_ufalse, "%false?" },
    { &s_ustrlen, "%string-length" }, { &s_uveclen, "%vector-length" }, { &s_uvecnth, "%vector-at" },
    { &s_uvecnth_f64, "%vector-at-f64" }, { &s_ustrnth, "%string-at" },
    { &s_utype, "%type?" },
    { &s_do_raw, "%do" }, { &s_cons_chk, "cons-check" }, { &s_cons_chk_b, "cons-check-b" },
    { &s_neg, "%negate" }, { &s_apply_many, "%apply-many" },
    { &s_defer_push, "%defer-push" }, { &s_defer_pop, "%defer-pop" },
    { &s_g_int, "integer?" }, { &s_g_flt, "float?" }, { &s_g_cstr, "cstr?" },
    { &s_g_ptr, "ptr?" }, { &s_g_list, "list?" }, { &s_g_vec, "vector?" },
    { &s_sugar_vec, "%vector" }, { &s_sugar_nth, "%at" }, { &s_sugar_get, "%get" },
    { &s_nth, "at" }, { &s_get, "%get" }, { &s_the, "the" }, { &s_fail, "fail" },
    { &s_type, "type" }, { &s_not, "not" },
    { &s_p_grow, "grow" }, { &s_p_sub, "-" }, { &s_actor_send, "%actor-send" }, { &s_c_fn, "%c_function" },
    { &s_host_call, "%host-call" },
    { &s_cat, ".." },
  };
  for (size_t i = 0; i < sizeof kws / sizeof *kws; i++) *kws[i].v = sym(kws[i].s);
  for (int i = 0; i < NPRIMS; i++) S_SYM(g_prim_sym[i] = sym(g_prims[i].name))->prim = i;
  for (int i = 0; i < NPRIMS; i++)  /* %length is always the primitive, even where `length` is yours */
    if (isalpha((unsigned char)g_prims[i].name[0])) {
      char hygienic[64]; snprintf(hygienic, sizeof hygienic, "%%%s", g_prims[i].name);
      S_SYM(sym(hygienic))->prim = i;
    }
  S_SYM(s_cons)->prim = PR_CONS;
  S_SYM(s_sugar_vec)->prim = PR_VEC; S_SYM(s_sugar_nth)->prim = PR_NTH; S_SYM(s_sugar_get)->prim = PR_GET;
  sym("k"); sym("xs");
  for (int i = 0; i < NPRIMS; i++) prim_wrapper(i);

  static const char *const tn[] = {
    "number","nil","boolean","list","string","function","symbol","file","vector","float","ptr"
  };
  for (int i = 0; i < 11; i++) g_vm.type_names[i] = perm_str(tn[i], strlen(tn[i]));

  /* Builtin actor send-closure `Fn` (`a(x y ...)` enqueues msg and returns `a`) & `become` tag `Fn` */
  {
    Fn *sf = calloc(1, sizeof(Fn));
    g_actor_send_fid = register_fn(sf); g_actor_send_fn = sf;
    sf->name = sym("actor"); sf->file = "<actor>"; sf->arity = 0; sf->rest = 1; sf->exact = -1;
    sf->ncaps = 1; sf->is_opaque = 1;
    int s_args = fn_new_slot(sf, sym("xs"));
    sf->self_slot = fn_new_slot(sf, sf->name);
    int s_res = fn_new_slot(sf, 0);
    sf->body = plist4(s_let, SLOT(s_res),
                      plist4(sym("%actor-send-list"), INT(0), SLOT(sf->self_slot), SLOT(s_args)),
                      plist3(s_ret, INT(F_FN), SLOT(sf->self_slot)));
    fn_add_cut(sf, sf->body, -1);
    compute_fn_cuts(sf);
    sf->keys_list_perm = EMPTY;

    Fn *bf = calloc(1, sizeof(Fn));
    g_become_tag_fid = register_fn(bf); g_become_tag_fn = bf;
    bf->name = sym("become"); bf->file = "<become>"; bf->arity = 0; bf->rest = 0; bf->exact = 0;
    bf->ncaps = 1; bf->is_opaque = 1;
    bf->self_slot = fn_new_slot(bf, bf->name);
    int s_err = fn_new_slot(bf, 0);
    bf->body = plist4(s_let, SLOT(s_err),
                      plist3(s_fail, INT(0), perm_str("cannot call become(...) value", 29)),
                      plist3(s_ret, INT(F_NIL), NIL));
    fn_add_cut(bf, bf->body, -1);
    compute_fn_cuts(bf);
    bf->keys_list_perm = EMPTY;
  }

  fd_table_init();
  define_global(sym("%stdin"),  MAKE_FILE(0), 0, 0);
  define_global(sym("%stdout"), MAKE_FILE(1), 0, 0);
  define_global(sym("%stderr"), MAKE_FILE(2), 0, 0);
  {
    V sn[3] = { sym("name"), sym("size"), sym("dir?") };
    uint16_t sf[3] = { 0, 0, 0 };
    g_stat_desc = make_ns_desc_runtime(sn, sf, 3);
  }

#ifndef __wasm__
  g_has_jmpbuf = 1;
#endif
  load_source(g_prelude, sizeof g_prelude - 1, 1);
  free(g_prelude_cells); g_prelude_cells = calloc(65536, sizeof *g_prelude_cells);
  for (int i = 0; i < 65536; i++) { V v = atomic_load(&g_syms[i]); if (v) g_prelude_cells[i] = S_SYM(v)->cell; }
  load_path_init();
  g_actor_perm = main_actor_perm_lo;
  g_boot_vm = g_vm;
  g_boot_vm.buf = 0; g_boot_vm.blen = g_boot_vm.bcap = 0;
  g_boot_vm.fds = 0; g_boot_vm.nfds = 0; g_boot_vm.cap_fds = 0; g_boot_vm.io_err[0] = 0;
  return 0;
}

static SOME_BUILDS void cosl_recover(void) {
  g_vm.busy = 0;
  g_vm.fp = 0;
  if (g_vm.stack_a && g_vm.stack_b) {
    g_vm.a = g_vm.stack_a;
    g_vm.b = g_vm.top_b = g_vm.stack_b;
    g_vm.out_b = g_vm.stack_b;
  }
  g_vm.line = 0;
  g_vm.file = 0;
  g_host_fp = 0; g_host_room = 0;
}

static void cosl_teardown(void) {
  if (g_vm.stack_a && g_vm.stack_b) g_vm.busy = 0;
  if (g_vm.ndefers && g_vm.spare_a) run_pending_defers_safe();
  task_workers_stop();
#if CL_HAS_THREADS
  timer_stop();
  fd_poller_stop();
#endif
  fd_close_all(g_vm.fds, g_vm.nfds);
  g_vm.fds = 0; g_vm.nfds = g_vm.cap_fds = 0; g_vm.io_err[0] = 0;
  free(g_vm.buf); g_vm.buf = 0;
  if (g_actors) {
    for (int i = 1; i <= g_nactors; i++) {
      Actor *t = g_actors[i];
      if (t && t->is_task) { slab_free(t->init_slab); slab_free(t->result_slab); if (t->task_fds) fd_close_all(t->task_fds, t->task_nfds); free(t->err); free(t); g_actors[i] = 0; }
    }
  }
#if CL_HAS_THREADS
  jit_free_thread();
#endif
#ifndef __wasm__
  for (int i = 0; i < MAX_ACTOR_SLOTS; i++) {
    if (g_actor_slots[i].fds) { fd_close_all(g_actor_slots[i].fds, g_actor_slots[i].nfds); g_actor_slots[i].fds = 0; g_actor_slots[i].nfds = g_actor_slots[i].cap_fds = 0; }
    if (g_actor_slots[i].vm_stack)  munmap(g_actor_slots[i].vm_stack, ((size_t)512 << 10) + 65536);
    if (g_actor_slots[i].vm_defers) munmap(g_actor_slots[i].vm_defers, ((size_t)64 << 10) + 65536);
    g_actor_slots[i].vm_stack = g_actor_slots[i].vm_defers = 0;
  }
  if (g_cosl.stack_map)  munmap(g_cosl.stack_map, g_boot_stk_sz + 65536);
  if (g_cosl.defers_map) munmap(g_cosl.defers_map, g_boot_def_sz + 65536);
  if (g_cosl.arena_map)  munmap(g_cosl.arena_map, g_cosl.arena_map_len);
#endif
  g_cosl.stack_map = g_cosl.defers_map = 0;
  g_cosl.arena_map = 0; g_cosl.arena_map_len = 0;
  g_cosl.open = 0;
  memset(&g_vm, 0, sizeof g_vm);
  memset(&g_boot_vm, 0, sizeof g_boot_vm);
  g_arena = g_shared_perm_limit = g_actor_perm = g_actor_perm_hi = 0;
}

/* Move a value off the dual stacks into the permanent arena (stays valid across calls). */
static V root_perm(V v) {
  if (g_cur_actor_slot >= 0) return v;
  V *hp = heap_ptr(v);
  if (!hp || hp < g_shared_perm_limit) return v;
  V *hi = g_vm.top_b;
  if (g_vm.a > hi) hi = g_vm.a;
  if (g_vm.b > hi) hi = g_vm.b;
  if (g_vm.out_b > hi) hi = g_vm.out_b;
  if (hp >= hi) return v;
  size_t ua = (g_vm.a >= g_vm.stack_b) ? (size_t)(g_vm.a - g_vm.stack_b)
           : (g_vm.a >= g_vm.stack_a ? (size_t)(g_vm.a - g_vm.stack_a) : 0);
  size_t ub = (g_vm.b >= g_vm.stack_b) ? (size_t)(g_vm.b - g_vm.stack_b)
           : (g_vm.b >= g_vm.stack_a ? (size_t)(g_vm.b - g_vm.stack_a) : 0);
  size_t ut = (g_vm.top_b >= g_vm.stack_b) ? (size_t)(g_vm.top_b - g_vm.stack_b) : 0;
  size_t uo = (g_vm.out_b >= g_vm.stack_b) ? (size_t)(g_vm.out_b - g_vm.stack_b) : 0;
  size_t cap = 2 * (ua + ub + ut + uo + 64);
  V *lbuf = malloc(cap * sizeof(V));
  if (!lbuf) FAIL("out of memory");
  MoveCtx m = { g_shared_perm_limit, hi, g_vm.perm, lbuf, g_vm.perm_limit, 0 };
  v = move_obj(&m, v);
  while (m.log > lbuf) { V h = *--m.log; *P(*--m.log) = h; }
  free(lbuf);
  g_vm.perm = m.to;
  return v;
}

static V cosl_do_call(V fn, int argc, const V *argv) {
  if (argc < 0 || argc > 256) FAIL("cosl_call: too many arguments (max 256)");
  V ca[256];
  for (int i = 0; i < argc; i++) ca[i] = argv ? argv[i] : NIL;
  V *sa = g_vm.a, *sb = g_vm.b, *stb = g_vm.top_b, *sob = g_vm.out_b, *sfp = g_vm.fp;
  V rv;
  if (g_host_fp) {
    V *cfp = g_host_fp; int room = g_host_room;
    g_vm.fp = cfp;
    rv = interp_call(fn, ca, argc, cfp, room);
  } else {
    g_vm.a = g_vm.stack_a; g_vm.b = g_vm.top_b;
    rv = (g_vm.use_jit && CL_HAS_JIT) ? jit_run_closure(fn, ca, argc) : interp_call(fn, ca, argc, 0, 0);
    g_vm.top_b = g_vm.out_b;
  }
  V root = root_perm(rv);
  g_vm.a = sa; g_vm.b = sb; g_vm.top_b = stb; g_vm.out_b = sob; g_vm.fp = sfp;
  return root;
}

static V cosl_make_host_fn(V nm, CoslHostFn cb, void *ud) {
  mu_lock(&g_compile_mu);
  uint16_t next_id = atomic_load_explicit(&g_nfns, memory_order_relaxed) + 1;
  if (next_id >= MAX_FNS) { mu_unlock(&g_compile_mu); FAIL("too many functions"); }
  Fn *fn = calloc(1, sizeof(Fn));
  fn->id = next_id;
  fn->name = nm; fn->file = "<host>"; fn->line = 0;
  fn->arity = 0; fn->rest = 1; fn->exact = -1; fn->is_opaque = 1;
  fn->host_cb = cb; fn->host_ud = ud;
  int xs = fn_new_slot(fn, sym("xs"));
  fn->self_slot = fn_new_slot(fn, nm);
  int rs = fn_new_slot(fn, 0);
  fn->body = plist4(s_let, SLOT(rs),
                    plist3(s_host_call, INT(fn->id), SLOT(xs)),
                    plist3(s_ret, INT(F_ANY), SLOT(rs)));
  fn_add_cut(fn, fn->body, -1);
  compute_fn_cuts(fn);
  V *cl = perm_alloc(2);
  cl[0] = HDR(FN, 0); cl[1] = (V)(uintptr_t)fn;
  fn->closure_perm = (V)(uintptr_t)cl;
  fn->keys_list_perm = EMPTY;
  g_fns[next_id] = fn;
  atomic_store_explicit(&g_nfns, next_id, memory_order_release);
  mu_unlock(&g_compile_mu);
  return fn->closure_perm;
}

#ifndef __wasm__
#define COSL_API_ENTER(vm, on_err) do { \
  if (g_cur_actor_slot >= 0) { \
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl API cannot be called from an actor thread\n"); \
    g_cosl.has_err = 1; return (on_err); \
  } \
  (vm)->err[0] = 0; (vm)->has_err = 0; \
  if (g_api_depth++ == 0) { \
    g_err_active = 1; \
    if (sigsetjmp(g_overflowed, 1)) { \
      g_api_depth = 0; g_err_active = 0; \
      snprintf(g_cosl.err, sizeof g_cosl.err, "out of stack (endless recursion, or too much data)\n"); \
      g_cosl.has_err = 1; cosl_recover(); return (on_err); \
    } \
    if (setjmp(g_err_jmp)) { \
      g_api_depth = 0; g_err_active = 0; \
      cosl_recover(); return (on_err); \
    } \
  } \
} while (0)
#define COSL_API_LEAVE() do { if (--g_api_depth <= 0) { g_api_depth = 0; g_err_active = 0; } } while (0)
#else
#define COSL_API_ENTER(vm, on_err) do { \
  if (g_cur_actor_slot >= 0) { \
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl API cannot be called from an actor thread\n"); \
    g_cosl.has_err = 1; return (on_err); \
  } \
  (vm)->err[0] = 0; (vm)->has_err = 0; \
  g_api_depth++; \
} while (0)
#define COSL_API_LEAVE() do { if (--g_api_depth <= 0) g_api_depth = 0; } while (0)
#endif

Cosl *cosl_open(const CoslConfig *cfg) {
  if (g_cosl.open) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "COSL runtime is already open (one VM per process)\n");
    g_cosl.has_err = 1;
    return 0;
  }
  memset(&g_cosl, 0, sizeof g_cosl);
  if (cfg) g_cosl.cfg = *cfg;
  reset_global_runtime();
#ifndef __wasm__
  g_err_active = 1;
  if (sigsetjmp(g_overflowed, 1)) {
    g_err_active = 0;
    snprintf(g_cosl.err, sizeof g_cosl.err, "out of stack while booting\n");
    g_cosl.has_err = 1;
    cosl_teardown();
    return 0;
  }
  if (setjmp(g_err_jmp)) {
    g_err_active = 0;
    cosl_teardown();
    return 0;
  }
#endif
  int rc = cosl_boot(&g_cosl.cfg);
#ifndef __wasm__
  g_err_active = 0;
#endif
  if (rc != 0) { cosl_teardown(); return 0; }
  g_cosl.open = 1;
  return &g_cosl;
}

void cosl_close(Cosl *vm) {
  if (!vm || !vm->open) return;
#ifndef __wasm__
  g_api_depth = 1; g_err_active = 1;
  if (sigsetjmp(g_overflowed, 1)) { }
  else if (setjmp(g_err_jmp)) { }
  g_err_active = 0; g_api_depth = 0;
#endif
  cosl_teardown();
}

const char *cosl_error(Cosl *vm) {
  return (vm && vm->err[0]) ? vm->err : "";
}

int cosl_eval(Cosl *vm, const char *src, size_t len, const char *name) {
  if (g_host_fp) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl_eval cannot be called re-entrantly from a host function\n");
    g_cosl.has_err = 1;
    return -1;
  }
  if (!vm || !vm->open || !src) return -1;
  COSL_API_ENTER(vm, -1);
  if (len == 0) len = strlen(src);
  const char *of = g_vm.file; int ol = g_vm.line;
  g_vm.file = S_SYM(sym(name ? name : "<embed>"))->text;
  g_vm.line = 0;
  load_source(src, len, 0);
  task_drain();
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  g_vm.file = of; g_vm.line = ol;
  COSL_API_LEAVE();
  return 0;
}

int cosl_eval_file(Cosl *vm, const char *path) {
  if (g_host_fp) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl_eval_file cannot be called re-entrantly from a host function\n");
    g_cosl.has_err = 1;
    return -1;
  }
  if (!vm || !vm->open || !path) return -1;
  COSL_API_ENTER(vm, -1);
  size_t n = 0; char *text = slurp_file(path, &n);
  if (!text) {
    snprintf(vm->err, sizeof vm->err, "can't open %s: %s\n", path, strerror(errno));
    vm->has_err = 1;
    COSL_API_LEAVE();
    return -1;
  }
  if (!module_root(path)) { free(text); COSL_API_LEAVE(); return 0; }
  const char *of = g_vm.file; int ol = g_vm.line;
  g_vm.file = S_SYM(sym(path))->text;
  g_vm.line = 0;
  load_source(text, n, 0);
  free(text);
  task_drain();
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  g_vm.file = of; g_vm.line = ol;
  COSL_API_LEAVE();
  return 0;
}

CoslVal cosl_global(Cosl *vm, const char *name) {
  if (!vm || !vm->open || !name) return COSL_NIL;
  COSL_API_ENTER(vm, COSL_NIL);
  V s = sym(name);
  Cell *c = S_SYM(s)->cell;
  V r;
  if (c && c->value) r = root_perm(c->value);
  else if (S_SYM(s)->prim >= 0) r = root_perm(prim_wrapper(S_SYM(s)->prim));
  else r = NIL;
  COSL_API_LEAVE();
  return r;
}

int cosl_define(Cosl *vm, const char *name, CoslVal val) {
  if (g_host_fp) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl_define cannot be called re-entrantly from a host function\n");
    g_cosl.has_err = 1;
    return -1;
  }
  if (!vm || !vm->open || !name) return -1;
  COSL_API_ENTER(vm, -1);
  V v = root_perm(val);
  define_global(sym(name), v, 0, 0);
  COSL_API_LEAVE();
  return 0;
}

int cosl_add_path(Cosl *vm, const char *dir) {
  if (!vm || !vm->open || !dir) return -1;
  load_path_add(dir, strlen(dir));
  return 0;
}

int cosl_add_loader(Cosl *vm, CoslLoader fn, void *ud) {
  if (!vm || !vm->open || !fn) return -1;
  g_loaders = realloc(g_loaders, (g_nloaders + 1) * sizeof *g_loaders);
  g_loaders[g_nloaders++] = (HostLoader){ fn, ud };
  return 0;
}

int cosl_register(Cosl *vm, const char *name, CoslHostFn fn, void *ud) {
  if (g_host_fp) {
    snprintf(g_cosl.err, sizeof g_cosl.err, "cosl_register cannot be called re-entrantly from a host function\n");
    g_cosl.has_err = 1;
    return -1;
  }
  if (!vm || !vm->open || !name || !fn) return -1;
  COSL_API_ENTER(vm, -1);
  V nm = sym(name);
  V hf = cosl_make_host_fn(nm, fn, ud);
  define_global(nm, hf, 0, 0);
  COSL_API_LEAVE();
  return 0;
}

CoslVal cosl_call(Cosl *vm, CoslVal fn, int argc, const CoslVal *argv) {
  if (!vm || !vm->open) return COSL_NIL;
  COSL_API_ENTER(vm, COSL_NIL);
  V r = cosl_do_call(fn, argc, argv);
  COSL_API_LEAVE();
  return r;
}

CoslVal cosl_int(int64_t n) { return INT(n); }
CoslVal cosl_bool(int b) { return b ? TRUE : FALSE; }
CoslVal cosl_float(double d) { return perm_flt(d); }
CoslVal cosl_str(const char *s) { return s ? perm_str(s, strlen(s)) : NIL; }
int cosl_is_nil(CoslVal v) { return v == NIL; }
int cosl_is_int(CoslVal v) { return IS_INT(v); }
int64_t cosl_to_int(CoslVal v, int *ok) {
  if (IS_INT(v)) { if (ok) *ok = 1; return NUM(v); }
  if (ok) *ok = 0;
  return 0;
}
const char *cosl_to_str(CoslVal v, size_t *len) {
  if (IS(v, STR)) { if (len) *len = LEN(v); return TEXT(v); }
  if (len) *len = 0;
  return 0;
}
void cosl_print(CoslVal v) {
  g_vm.blen = 0;
  show_val(v, 0);
  buf_put("\n", 1);
  const char *p = g_vm.buf ? g_vm.buf : "";
  size_t off = 0, len = g_vm.blen;
  while (off < len) {
    ssize_t w = write(1, p + off, len - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  g_vm.blen = 0;
}

#if !defined(COSL_NO_MAIN) || defined(COSL_AOT)
static const char g_usage[] =
  "usage: cosl [options] program.cosl [arguments...]\n"
  "       cosl [options] -e code [-e code...] [arguments...]\n"
  "       cosl [options] - [arguments...]          (the program from standard input)\n"
  "The program sees its arguments as `arguments`, a list of strings.\n"
  "options:\n"
  "  -e code      run code; several -e are lines of one program\n"
  "  --check      report problems (file:line:col: message) without running anything\n"
  "  --emit-c out.c   compile the program ahead of time to C (see aot.h), without running it\n"
  "  --stats      print memory and JIT statistics to stderr when done\n"
  "  --no-jit     interpret only\n"
  "  --threaded   threaded code instead of native code\n"
  "  --no-loops   don't fuse hot loops      --loops  show fused loops\n"
  "  --hot N      calls before a version counts as hot\n"
  "  --           the end of the options: what follows is the program and its arguments\n"
  "  -h, --help   this text                 --version  the version\n";

/* All of standard input. */
static char *slurp_stream(FILE *f, size_t *n) {
  size_t cap = 4096, got; char *t = malloc(cap); *n = 0;
  while ((got = fread(t + *n, 1, cap - *n - 1, f)) > 0) {
    *n += got;
    if (*n + 1 == cap) t = realloc(t, cap *= 2);
  }
  t[*n] = 0;
  return t;
}

/* The command line; `embedded` is the program of a file compiled ahead of time (aot.h), whose
 * command-line arguments are all the program's. */
static int cosl_main(int argc, char **argv, const char *embedded, size_t embedded_n, const char *embedded_path) {
  int show_stats = 0, check = 0, i = 1;
  const char *program = 0, *emit_c = 0;
  char *code = 0; size_t code_len = 0;  /* -e code, one line each */
  CoslConfig cfg; memset(&cfg, 0, sizeof cfg);
  if (embedded) { program = embedded_path; cfg.flags |= COSL_CFG_THREADED; }
  if (getenv("COSL_STATS")) show_stats = 1;  /* also for a compiled program, whose arguments are all its own */
  for (; i < argc && !program; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "--stats"))         show_stats = 1;
    else if (!strcmp(a, "--check"))    check = 1;
    else if (!strcmp(a, "--emit-c") && i + 1 < argc) { emit_c = argv[++i]; cfg.flags |= COSL_CFG_THREADED; }
    else if (!strcmp(a, "--no-jit"))   cfg.flags |= COSL_CFG_NO_JIT;
    else if (!strcmp(a, "--threaded")) cfg.flags |= COSL_CFG_THREADED;
    else if (!strcmp(a, "--no-loops")) cfg.flags |= COSL_CFG_NO_FUSE;
    else if (!strcmp(a, "--loops"))    cfg.flags |= COSL_CFG_SHOW_LOOPS;
    else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { fputs(g_usage, stdout); return 0; }
    else if (!strcmp(a, "--version"))  { puts("cosl " COSL_VERSION); return 0; }
    else if (!strcmp(a, "--hot") && i + 1 < argc) {
      cfg.hot_threshold = atoi(argv[++i]);
      if (cfg.hot_threshold < 1) cfg.hot_threshold = 1;
    } else if (!strcmp(a, "-e") && i + 1 < argc) {
      size_t k = strlen(argv[++i]);
      code = realloc(code, code_len + k + 2);
      memcpy(code + code_len, argv[i], k); code_len += k; code[code_len++] = '\n'; code[code_len] = 0;
    } else if (!strcmp(a, "--")) { if (!code && i + 1 < argc) program = argv[++i]; i++; break; }
    else if (a[0] == '-' && a[1] && !code) { fprintf(stderr, "cosl: unknown option %s\n%s", a, g_usage); return 1; }
    else if (code) break;  /* with -e, the rest are the program's arguments */
    else program = a;
  }
  if (code) program = "-e";
  if (!program) { fputs(g_usage, stderr); return 1; }
  size_t n; char *text;
  if (embedded) { text = malloc(embedded_n + 1); memcpy(text, embedded, embedded_n + 1); n = embedded_n; }
  else if (code) { text = code; n = code_len; }
  else if (!strcmp(program, "-")) text = slurp_stream(stdin, &n);
  else if (!(text = slurp_file(program, &n))) { perror(program); return 1; }
  if (!embedded && (code || !strcmp(program, "-"))) program = code ? "-e" : "-";
  else module_root(program);

#ifndef __wasm__
  if (sigsetjmp(g_overflowed, 1)) {
    fflush(stdout);
    fputs("out of stack (endless recursion, or too much data)\n", stderr);
    vm_quit();
  }
  g_has_jmpbuf = 1;
#endif
  if (cosl_boot(&cfg) != 0) {
    fputs(g_cosl.err[0] ? g_cosl.err : "cosl: boot failed\n", stderr);
    return 1;
  }
  g_cosl.open = 1;

  {  /* the program's arguments, as `arguments` (the prelude's is the empty list) */
    List args = { EMPTY, EMPTY };
    for (; i < argc; i++) plist_add(&args, perm_str(argv[i], strlen(argv[i])));
    Cell *c = cell_of(intern("arguments", 9));
    c->value = args.first;
  }
  g_vm.file = program;
#ifdef __wasm__
  if (check || emit_c) { fputs("--check and --emit-c are not available on wasm\n", stderr); return 2; }
#else
  if (emit_c) {
    int problems = aot_compile_graph(text, n, program);
    if (problems) { fprintf(stderr, "cosl: %d problems: run cosl --check %s\n", problems, program); return 1; }
    FILE *out = fopen(emit_c, "w");
    if (!out) { perror(emit_c); return 1; }
    int shapes = aot_emit_c(out, text, n, program);
    fclose(out);
    fprintf(stderr, "%s: %u versions, %d distinct, compiled ahead of time\n", emit_c, g_ts.nversions, shapes);
    if (show_stats) aot_report();
    return 0;
  }
  if (check) {  /* file:line:col: message, one per problem; exit status 1 if there are any */
    V res = check_source(text, n, program, -1);
    int nd = 0;
    for (V l = HEAD(res); l != EMPTY; l = TAIL(l), nd++) {
      V d = HEAD(l);
      const char *file = TEXT(list_at(d, 4));
      int line = (int)NUM(list_at(d, 2)), col = 1;
      if (!strcmp(file, program)) {
        int64_t s = NUM(list_at(d, 0));
        for (int64_t k = s - 1; k >= 0 && text[k] != '\n'; k--) col++;
      }
      printf("%s:%d:%d: %s\n", file, line, col, TEXT(list_at(d, 3)));
    }
    free(text);
    return nd ? 1 : 0;
  }
#endif
  load_source(text, n, 0);
  task_drain();
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  fflush(stdout);

  if (show_stats) {
    long rss_kb = 0;
#ifndef __wasm__
    struct rusage u; getrusage(RUSAGE_SELF, &u); rss_kb = u.ru_maxrss;
#endif
    uint64_t tot_mv = g_ts.moved_words + atomic_load(&g_agg_moved);
    uint64_t tot_td = g_ts.tidies      + atomic_load(&g_agg_tidies);
    unsigned tot_vr = g_ts.nversions   + (unsigned)atomic_load(&g_agg_vers);
    unsigned tot_fs = g_ts.nfused      + (unsigned)atomic_load(&g_agg_fused);
    fprintf(stderr,
      "peak memory %ld KB, moved %llu KB, loops tidied %llu times, %u versions, %s %zu bytes (cold %zu bytes), %u loops fused\n",
      rss_kb, (unsigned long long)tot_mv / 128, (unsigned long long)tot_td,
      tot_vr, g_vm.threaded ? "threaded tape" : "native code",
      g_ts.native_bytes, g_ts.rare_bytes, tot_fs);
#if !defined(__wasm__) && CL_HAS_JIT
    if (g_naot_functions) fprintf(stderr, "%u of %u versions run C compiled ahead of time\n", g_ts.aot_hits, tot_vr);
#endif
  }
  free(text);
  return 0;
}
#ifndef COSL_NO_MAIN
int main(int argc, char **argv) { return cosl_main(argc, argv, 0, 0, 0); }
#endif
#ifdef COSL_AOT
/* The main of a program compiled ahead of time: its superinstructions, and its source. */
int cosl_aot_main(int argc, char **argv, const AotFunction *functions, int nfunctions,
                  const char *source, size_t n, const char *path) {
  g_aot_functions = functions; g_naot_functions = nfunctions;
  return cosl_main(argc, argv, source, n, path);
}
#endif
#endif /* COSL_NO_MAIN */
