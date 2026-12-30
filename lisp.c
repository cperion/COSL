/* lisp.c: COL (Cedric's Own Lisp, nicknamed Jules) — Homoiconic Single-IR SBBV + BBVBT Fusion JIT
 *         on Dual GC-Free Stacks (`a` scratch, `b` results).
 *
 *   lua clisp/mkstencils.lua
 *   clang -std=gnu11 -O2 -Wall -Wextra -Werror -o clisp/jules clisp/lisp.c
 *   ./clisp/jules [--stats] [--loops] [--no-loops] [--threaded] [--no-jit] [--hot N] program.jul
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
#if !defined(__wasm__) || defined(_REENTRANT)
#include <pthread.h>
#define CL_HAS_THREADS  1
#define CL_TLS          _Thread_local
#define MAX_ACTOR_SLOTS 128
#else
#define CL_HAS_THREADS  0
#define CL_TLS
#define MAX_ACTOR_SLOTS 16
#endif
#ifdef __wasm__
#include <math.h>
#else
#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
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
  RT_GROW = 8, RT_CSTR = 9, RT_GROW_F64 = 10, RT_VEC_AT = 11, RT_PROMOTE_AB = 12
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
typedef struct Cell { V value, sym; int macro, prelude; } Cell;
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
} Fn;

typedef struct Vm {
  V *fp, *a, *b, *arena;
  uint64_t r[8];     /* r[0..4] persistent GPRs, r[5]=x, r[6]=y */
  double   f[8];     /* f[0..5] persistent XMMs, f[6]=fx, f[7]=fy */
  uint64_t stage[256];

  V *stack, *stack_a, *stack_b, *top_b, *out_b, *perm, *perm_base, *perm_limit, *spare_a;
  V *defers;
  size_t ndefers;
  FILE **files;
  size_t nfiles;
  char *buf;
  size_t blen, bcap;
  char **loaded;
  size_t nloaded;
  const char *file;
  int line, number_lines, busy;
  V type_names[11];

  int use_jit, threaded, nregs, fuse_loops, show_loops, hot_threshold;
  uint64_t moved_words, tidies;
  unsigned nversions, nfused;
  size_t native_bytes, rare_bytes;
} Vm;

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
#endif

static CL_TLS Vm g_vm;
static CL_TLS int g_cur_actor_id;
static CL_TLS int g_cur_actor_slot = -1;
static Vm g_boot_vm;
static V *g_arena, *g_shared_perm_limit, *g_actor_perm, *g_actor_perm_hi;
static Fn *g_fns[MAX_FNS];
static _Atomic uint16_t g_nfns;
static uint16_t g_actor_send_fid, g_become_tag_fid;
static Fn *g_actor_send_fn, *g_become_tag_fn;
static ClMu g_sym_mu = CL_MU_INIT, g_actor_mu = CL_MU_INIT, g_compile_mu = CL_MU_INIT;
static _Atomic uint64_t g_agg_moved, g_agg_tidies, g_agg_vers, g_agg_fused;
#ifndef __wasm__
static CL_TLS sigjmp_buf g_overflowed;
static CL_TLS int g_has_jmpbuf;
#endif

/* ------------------------------------------------------------- objects, symbols & printing */
static SLOW void fail_at(const char *file, int line, V *fp, const char *fmt, ...);
#define FAIL(...) fail_at(g_vm.file, g_vm.line, 0, __VA_ARGS__)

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
  for (size_t i = 0; i < g_vm.nfiles; i++) if (g_vm.files[i]) fclose(g_vm.files[i]);
  exit(1);
}

static SLOW void fail_at(const char *file, int line, V *fp, const char *fmt, ...) {
  va_list ap;
  fflush(stdout);
  if (file) {
    fprintf(stderr, "%s:", file);
    if (line) fprintf(stderr, "%d:", line);
    fputc(' ', stderr);
  }
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  for (int d = 0; fp && fp[RFP] && d < 20; fp = P(fp[RFP]), d++) {
    uint16_t fid = (uint16_t)((fp[SWAP] >> 16) & 0xffff);
    int ln = (int)(fp[SWAP] >> 32);
    uint16_t nfns = atomic_load_explicit(&g_nfns, memory_order_acquire);
    Fn *fn = (fid && fid <= nfns) ? g_fns[fid] : 0;
    if (fn && (fn->name || ln)) {
      fprintf(stderr, "  in %s", fn->name ? S_SYM(fn->name)->text : "fn");
      if (fn->file && ln) fprintf(stderr, " (%s:%d)", fn->file, ln);
      fputc('\n', stderr);
    }
  }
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
    *y->cell = (Cell){ 0, name, 0, 0 };
  }
  return y->cell;
}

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
  return ring[k] = strdup(g_vm.buf ? g_vm.buf : "");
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
  g_vm.moved_words += (uint64_t)(m.to - b);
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
  g_vm.moved_words += 2 * len;
  g_vm.tidies++;
  S->a = mark + len;
  fp[LIMIT] = (V)(uintptr_t)(mark + (3 * len > CHUNK ? 3 * len : CHUNK));
}

/* ------------------------------------------------------------- reader */
static V s_do, s_if, s_let, s_fn, s_dot, s_quote;
static V s_and, s_or, s_amp, s_defer, s_import, s_cons, s_vec, s_grow, s_promote;
static V s_green, s_guard, s_scope_o, s_scope_c, s_jump, s_jver, s_if_cut;
static V s_let_call, s_call, s_tail, s_again, s_ret, s_exit;
static V s_p_ab, s_upval, s_global, s_cons_b, s_vec_b, s_grow_b, s_grow_f64, s_grow_f64_b, s_clos, s_clos_b;
static V s_iadd, s_isub, s_imul, s_idiv, s_imod, s_ilt, s_ile, s_igt, s_ige, s_ieq, s_ine;
static V s_fadd, s_fsub, s_fmul, s_fdiv, s_idiv_f, s_fsqrt, s_itof, s_ftoi;
static V s_flt, s_fle, s_fgt, s_fge, s_feq, s_fne, s_box_flt, s_box_flt_b, s_unbox_flt, s_ffi;
static V s_uhead, s_utail, s_uempty, s_ufalse, s_ustrlen, s_uveclen, s_uvecnth, s_uvecnth_f64, s_utype;
static V s_do_raw, s_cons_chk, s_cons_chk_b, s_neg, s_apply_many, s_defer_push, s_defer_pop;
static V s_g_int, s_g_flt, s_g_cstr, s_g_ptr, s_g_list, s_g_vec;
static V s_nth, s_get, s_the, s_fail, s_type, s_not, s_p_grow, s_p_sub, s_actor_send, s_c_fn;

enum { P_LIST = 0, P_VEC, P_CONS, P_GROW, P_FOLD, P_PLAIN, P_MANY, P_PROMOTE };
enum { PF_ALLOC = 1, PF_MAY_A = 2, PF_OPAQUE = 4, PF_EFFECT = 8 };
enum {
  PR_LIST = 0, PR_VEC, PR_CONS, PR_GROW, PR_VEC_OF, PR_VEC_ZEROS, PR_APPEND,
  PR_ADD, PR_SUB, PR_MUL, PR_DIV_F, PR_MOD, PR_DIV, PR_FLOAT, PR_INT, PR_SQRT,
  PR_LT, PR_GT, PR_LE, PR_GE, PR_EQ, PR_NE, PR_NOT,
  PR_HEAD, PR_TAIL, PR_EMPTY_P, PR_LEN, PR_NTH, PR_GET, PR_KEYS,
  PR_TYPE, PR_PROMOTE, PR_REPLACE, PR_SYMBOL, PR_LIKE,
  PR_PRINT, PR_WRITE, PR_STR, PR_FAIL,
  PR_OPEN, PR_CLOSE, PR_READ_LINE, PR_WRITE_TO,
  PR_C_OPEN, PR_C_FN,
  PR_ACTOR, PR_BECOME, PR_JOIN, PR_SELF, PR_ACTOR_SEND, PR_ACTOR_SEND_LIST
};
static const struct { const char *name; int8_t args, kind; uint8_t flags, ret_fact; } g_prims[] = {
  [PR_LIST] = { "list", 0, P_LIST, PF_ALLOC|PF_MAY_A, F_LIST },   [PR_VEC]       = { "vec",       0, P_VEC,   PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_CONS] = { "cons", 2, P_CONS, PF_ALLOC|PF_MAY_A, F_FULL },   [PR_GROW]      = { "grow",      2, P_GROW,  PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_VEC_OF] = { "vec_of", 0, P_MANY, PF_ALLOC|PF_MAY_A, F_VEC },[PR_VEC_ZEROS] = { "vec_zeros", 2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_VEC  },
  [PR_APPEND] = { "%append", 2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY  },
  [PR_ADD]  = { "+",    2, P_FOLD,  0, F_ANY  }, [PR_SUB]   = { "-",     2, P_FOLD,  0, F_ANY  },
  [PR_MUL]  = { "*",    2, P_FOLD,  0, F_ANY  }, [PR_DIV_F] = { "/",     2, P_FOLD,  0, F_FLT  },
  [PR_MOD]  = { "%",    2, P_FOLD,  0, F_INT  }, [PR_DIV]   = { "div",   2, P_PLAIN, 0, F_INT  },
  [PR_FLOAT]= { "float",1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FLT }, [PR_INT] = { "int", 1, P_PLAIN, 0, F_INT },
  [PR_SQRT] = { "sqrt", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FLT },
  [PR_LT]   = { "<",    2, P_PLAIN, 0, F_BOOL }, [PR_GT]    = { ">",     2, P_PLAIN, 0, F_BOOL },
  [PR_LE]   = { "<=",   2, P_PLAIN, 0, F_BOOL }, [PR_GE]    = { ">=",    2, P_PLAIN, 0, F_BOOL },
  [PR_EQ]   = { "==",   2, P_PLAIN, 0, F_BOOL }, [PR_NE]    = { "!=",    2, P_PLAIN, 0, F_BOOL },
  [PR_NOT]  = { "not",  1, P_PLAIN, 0, F_BOOL }, [PR_EMPTY_P]={ "empty?",1, P_PLAIN, 0, F_BOOL },
  [PR_HEAD] = { "head", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY }, [PR_TAIL] = { "tail", 1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_LEN]  = { "len",  1, P_PLAIN, 0,                 F_INT }, [PR_NTH]  = { "nth",  2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_GET]  = { "get",  2, P_PLAIN, PF_MAY_A, F_ANY  }, [PR_KEYS] = { "keys", 1, P_PLAIN, 0,        F_LIST },
  [PR_TYPE] = { "type", 1, P_PLAIN, 0,        F_STR  }, [PR_PROMOTE]={ "promote", 1, P_PROMOTE, 0, F_ANY },
  [PR_REPLACE] = { "replace", 3, P_PLAIN, PF_ALLOC|PF_MAY_A, F_STR },
  [PR_SYMBOL]  = { "symbol",  1, P_PLAIN, 0,                 F_ANY },
  [PR_LIKE]    = { "%like",   2, P_PLAIN, PF_ALLOC|PF_MAY_A, F_ANY },
  [PR_PRINT]   = { "print",   0, P_MANY,  PF_EFFECT,         F_NIL }, [PR_WRITE] = { "write", 0, P_MANY, PF_EFFECT, F_NIL },
  [PR_STR]     = { "str",     0, P_MANY,  PF_ALLOC|PF_MAY_A, F_STR }, [PR_FAIL]  = { "fail",  0, P_MANY, PF_EFFECT, F_ANY },
  [PR_OPEN]    = { "open",    2, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY },
  [PR_CLOSE]   = { "close",   1, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_NIL },
  [PR_READ_LINE] = { "read_line", 1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY },
  [PR_WRITE_TO]  = { "write_to",  0, P_MANY,  PF_OPAQUE|PF_EFFECT,         F_NIL },
  [PR_C_OPEN]  = { "c_open",  1, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_ANY }, [PR_C_FN] = { "c_fn", 4, P_PLAIN, PF_OPAQUE|PF_EFFECT, F_FN },
  [PR_ACTOR]   = { "actor",   1, P_PLAIN, PF_EFFECT,           F_FN  }, [PR_BECOME]={ "become",1, P_PLAIN, PF_ALLOC|PF_MAY_A, F_FN },
  [PR_JOIN]    = { "join",    1, P_PLAIN, PF_ALLOC|PF_MAY_A|PF_EFFECT, F_ANY }, [PR_SELF] = { "self", 0, P_PLAIN, 0, F_ANY },
  [PR_ACTOR_SEND] = { "%actor-send", 0, P_MANY, PF_EFFECT, F_FN }, [PR_ACTOR_SEND_LIST] = { "%actor-send-list", 2, P_PLAIN, PF_EFFECT, F_FN },
};
#define NPRIMS ((int)(sizeof g_prims / sizeof *g_prims))

static CL_TLS const char *g_src, *g_end;
static V with_line(V p, int ln) { if (g_vm.number_lines && IS(p, PAIR)) P(p)[0] = HDR(PAIR, ln); return p; }
static int list_len(V l) { int n = 0; for (; l != EMPTY; l = TAIL(l)) n++; return n; }
static V list_at(V l, int i) { while (i--) l = TAIL(l); return HEAD(l); }
static inline int in_set(char c, const char *set) { return c != 0 && strchr(set, c) != 0; }

/* Rules:
 *   1. Spaced = Lisp: a line is (...), { ... } / do ... end is (do ...), else / also is } {, [...] is (vec ...).
 *   2. Glued (no space) = Infix/Postfix: o.x is (. o x), f(a b) is (f a b), v[i] is (nth v i), a+b is (+ a b),
 *      and parenthesized glued infix (a+b)*c groups (+ a b) as a value rather than a 0-arg call.              */
static char *alias_blocks(const char *in, size_t n, size_t *out_n) {
  char *out = malloc(n + 1);
  size_t o = 0, i = 0;
  int prev = 0, qwait = 0, qdep = 0;
  if (n > 1 && in[0] == '#' && in[1] == '!') {
    while (i < n && in[i] != '\n') out[o++] = in[i++];
  }
  while (i < n) {
    char c = in[i];
    if (c == ';') {
      while (i < n && in[i] != '\n') out[o++] = in[i++];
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
      out[o++] = in[i++];
    } else if (in_set(c, "()[]{}.:")) {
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
      out[o++] = (qdep > 0 || qwait) ? '=' : ' ';
      i++; prev = 0; qwait = 0;
    } else {
      size_t j = i;
      while (j < n && in[j] && !in_set(in[j], " \t\r\f\v\n(){}[];\".=:") &&
             !((in[j] == '!' || in[j] == '<' || in[j] == '>') && j + 1 < n && in[j + 1] == '=')) j++;
      size_t wl = j - i;
      if (qdep == 0 && !qwait && prev != '.') {
        if (wl == 2 && !memcmp(in + i, "do", 2) && prev != '(') { out[o++] = '{'; i = j; prev = 0; continue; }
        if (wl == 3 && !memcmp(in + i, "end", 3))               { out[o++] = '}'; i = j; prev = 0; continue; }
        if (wl == 4 && (!memcmp(in + i, "else", 4) || !memcmp(in + i, "also", 4))) {
          memcpy(out + o, "} {", 3); o += 3; i = j; prev = 0; continue;
        }
        if (wl == 5 && !memcmp(in + i, "quote", 5)) {
          memcpy(out + o, in + i, wl); o += wl;
          if (prev == '(' && (j >= n || in[j] != '(')) qdep = 1;
          else qwait = 1;
          prev = 0; i = j; continue;
        }
      }
      memcpy(out + o, in + i, wl); o += wl;
      prev = 0; qwait = 0; i = j;
    }
  }
  out[o] = 0;
  *out_n = o;
  return out;
}

static void skip_ws(int nl) {
  for (; g_src < g_end; g_src++) {
    if (*g_src == ';') { while (g_src < g_end && *g_src != '\n') g_src++; if (g_src == g_end) return; }
    if (*g_src == '\n') { if (!nl) return; g_vm.line++; }
    else if (!in_set(*g_src, " \t\r\f\v")) return;
  }
}

static int infix_prec_str(const char *s, size_t n) {
  if (n == 3) return !memcmp(s, "and", 3) ? 2 : 0;
  if (n == 2) {
    if (!memcmp(s, "or", 2)) return 1;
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
static V read_expr_ex(int *was_infix);

static V read_base_expr(int *out_kind) { /* *out_kind: 0 = expr/num/str, 1 = sym, 2 = block */
  skip_ws(1);
  if (g_src == g_end) FAIL("unexpected end of file");
  char c = *g_src;
  int start = g_vm.line;
  if (c == ')' || c == '}' || c == ']') FAIL("unexpected '%c'", c);
  if (c == ':') FAIL("unexpected ':' (remove space before ':' to chain obj:fn(...))");
  if (c == '{') { g_src++; *out_kind = 2; return read_block('}'); }
  if (c == '(' || c == '[') {
    char cl = (c == '(') ? ')' : ']';
    List l = { EMPTY, EMPTY };
    if (c == '[') plist_add(&l, s_vec);
    int count = 0, first_inf = 0;
    for (g_src++;;) {
      skip_ws(1);
      if (g_src == g_end) { g_vm.line = start; FAIL("unclosed '%c'", c); }
      if (*g_src == cl) {
        g_src++;
        *out_kind = 0;
        if (c == '(' && count == 1 && first_inf) return HEAD(l.first);
        return with_line(l.first, start);
      }
      int wi = 0;
      plist_add(&l, read_expr_ex(&wi));
      if (++count == 1) first_inf = wi;
    }
  }
  if (c == '"') {
    g_vm.blen = 0;
    for (g_src++;; g_src++) {
      if (g_src >= g_end) { g_vm.line = start; FAIL("unclosed string"); }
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
    return perm_str(g_vm.buf ? g_vm.buf : "", g_vm.blen);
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

static V read_postfix_expr(int *out_kind, int *was_unary, int start) {
  skip_ws(1);
  if (g_src + 1 < g_end && g_src[0] == '-' && is_unary_minus_rhs(g_src[1])) {
    g_src++;
    int sk = 0, su = 0;
    V sub = read_postfix_expr(&sk, &su, start);
    *out_kind = 0;
    *was_unary = 1;
    return with_line(plist2(s_p_sub, sub), start);
  }
  V e = read_base_expr(out_kind);
  if (*out_kind == 2) return e;
  for (;;) {
    if (g_src + 1 < g_end && g_src[0] == '.' && is_dot_field_char(g_src[1])) {
      g_src++;
      const char *fs = g_src;
      while (g_src < g_end && is_dot_field_char(*g_src)) {
        if (g_src > fs && infix_op_at(g_src, g_end)) break;
        g_src++;
      }
      e = with_line(plist3(s_dot, e, intern(fs, (size_t)(g_src - fs))), start);
      *out_kind = 1;
    } else if (g_src + 1 < g_end && g_src[0] == ':' && is_dot_field_char(g_src[1])) {
      g_src++;
      const char *ms = g_src;
      while (g_src < g_end && is_dot_field_char(*g_src)) {
        if (g_src > ms && infix_op_at(g_src, g_end)) break;
        g_src++;
      }
      V cal = intern(ms, (size_t)(g_src - ms));
      while (g_src + 1 < g_end && g_src[0] == '.' && is_dot_field_char(g_src[1])) {
        g_src++;
        const char *fs = g_src;
        while (g_src < g_end && is_dot_field_char(*g_src)) {
          if (g_src > fs && infix_op_at(g_src, g_end)) break;
          g_src++;
        }
        cal = with_line(plist3(s_dot, cal, intern(fs, (size_t)(g_src - fs))), start);
      }
      if (g_src >= g_end || *g_src != '(')
        FAIL("expected '(' after ':' method name (write obj:fn(...))");
      int pstart = g_vm.line;
      List cl = { EMPTY, EMPTY };
      plist_add(&cl, cal);
      plist_add(&cl, e);
      for (g_src++;;) {
        skip_ws(1);
        if (g_src == g_end) { g_vm.line = pstart; FAIL("unclosed '('"); }
        if (*g_src == ')') { g_src++; break; }
        plist_add(&cl, read_expr());
      }
      e = with_line(cl.first, start);
      *out_kind = 0;
    } else if (g_src < g_end && *g_src == '(') {
      int pstart = g_vm.line;
      List cl = { EMPTY, EMPTY };
      plist_add(&cl, e);
      for (g_src++;;) {
        skip_ws(1);
        if (g_src == g_end) { g_vm.line = pstart; FAIL("unclosed '('"); }
        if (*g_src == ')') { g_src++; break; }
        plist_add(&cl, read_expr());
      }
      e = with_line(cl.first, start);
      *out_kind = 0;
    } else if (g_src < g_end && *g_src == '[') {
      int bstart = g_vm.line;
      g_src++;
      skip_ws(1);
      if (g_src == g_end) { g_vm.line = bstart; FAIL("unclosed '['"); }
      if (*g_src == ']') FAIL("empty index []");
      V idx = read_expr();
      skip_ws(1);
      if (g_src == g_end || *g_src != ']') { g_vm.line = bstart; FAIL("unclosed '['"); }
      g_src++;
      e = with_line(plist3(s_nth, e, idx), start);
      *out_kind = 0;
    } else break;
  }
  return e;
}

static V read_infix_rhs(V lhs, int min_prec, int *was_infix, int start) {
  for (;;) {
    size_t oplen = 0; int prec = 0;
    size_t adv = peek_infix_op(g_src, g_end, &oplen, &prec);
    if (!adv || prec < min_prec) break;
    V op = intern(g_src + adv - oplen, oplen);
    g_src += adv;
    int k2 = 0, u2 = 0;
    V rhs = read_postfix_expr(&k2, &u2, start);
    if (k2 != 2 && (u2 || !is_infix_sym(rhs))) {
      int dummy = 0;
      rhs = read_infix_rhs(rhs, prec + 1, &dummy, start);
    }
    lhs = with_line(plist3(op, lhs, rhs), start);
    *was_infix = 1;
  }
  return lhs;
}

static V read_expr_ex(int *was_infix) {
  skip_ws(1);
  int start = g_vm.line, k1 = 0, u1 = 0;
  V lhs = read_postfix_expr(&k1, &u1, start);
  *was_infix = u1;
  if (k1 == 2 || (!u1 && is_infix_sym(lhs))) return lhs;
  return read_infix_rhs(lhs, 1, was_infix, start);
}

static V read_expr(void) { int wi = 0; return read_expr_ex(&wi); }

static V read_block(char stop) {
  int start = g_vm.line;
  List blk = { EMPTY, EMPTY };
  plist_add(&blk, s_do);
  with_line(blk.first, start);
  for (;;) {
    skip_ws(1);
    if (g_src == g_end) { if (stop) { g_vm.line = start; FAIL("unclosed '{'"); } return blk.first; }
    if (stop && *g_src == stop) { g_src++; return blk.first; }
    List st = { EMPTY, EMPTY };
    int ln = g_vm.line;
    do { plist_add(&st, read_expr()); skip_ws(0); }
    while (g_src < g_end && *g_src != '\n' && !(stop && *g_src == stop));
    plist_add(&blk, TAIL(st.first) == EMPTY ? HEAD(st.first) : with_line(st.first, ln));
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
  V caps[256];
  int ncaps;
} AScope;

static V make_closed_fn(V name, V params, V body);

static int is_reserved(V v) {
  return v==s_do || v==s_if || v==s_let || v==s_fn || v==s_dot ||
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
      FAIL("usage: let name value or let name (args) { body }");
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

static void ascope_declare(AScope *s, V name, int slot, V macro) {
  if (s->n == 256) FAIL("too many names in one function");
  s->names[s->n] = name;
  s->slots[s->n] = slot;
  s->macros[s->n] = macro;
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

static Fn *compile_fn_seeded(AScope *up, V name, V params, V body,
                             const V *seed_names, const uint16_t *seed_fids, int nseed,
                             V *out_caps, int *out_ncaps);
static Fn *compile_fn(AScope *up, V name, V params, V body, V *out_caps, int *out_ncaps);
static V g_prim_wrappers[NPRIMS];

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

/* 0 = global, 1 = local slot, 2 = captured upval, 3 = local macro, 4 = self */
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

static V expand_form(AScope *s, V e) {
  for (V m; IS(e, PAIR) && (m = macro_for(s, HEAD(e)));) {
    if (LEN(e)) g_vm.line = (int)LEN(e);
    int here = g_vm.line;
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
  if (sh != s_let && sh != s_fn) return ST_OTHER;
  int n = list_len(st);
  if (!is_last && sh == s_let && n >= 3 && IS(SECOND(st), PAIR))
    FAIL("put a space before '(' in function definitions: let name (args) do ... end");
  if (sh == s_let && n >= 3 && !is_list(SECOND(st)) && (n == 3 || !is_list(THIRD(st)))) return ST_LET_VAL;
  if ((sh == s_let && n >= 4 && !is_anon_let_expr(st)) || (sh == s_fn && n >= 4)) return ST_LET_FN;
  return ST_OTHER;
}

static inline V quoted_macro_of(V val) {
  return (IS(val, PAIR) && HEAD(val) == s_quote && IS(SECOND(val), FN) && FN_OF(SECOND(val))->is_macro)
         ? SECOND(val) : 0;
}

static V lower_stmts(AScope *s, Anf *A, V items, int dest) {
  Fn *fn = s->fn;
  if (items == EMPTY) return deliver_anf(fn, A, NIL, dest, 0);
  for (V l = items; l != EMPTY; l = TAIL(l)) {
    V st = expand_form(s, HEAD(l));
    int last = (TAIL(l) == EMPTY);
    V sh = IS(st, PAIR) ? HEAD(st) : 0;
    if (sh && LEN(st)) g_vm.line = (int)LEN(st);
    int lk = classify_let_stmt(st, last);
    if (lk == ST_LET_VAL || lk == ST_LET_FN) {
      V nm, ps, bd;
      if (lk == ST_LET_VAL) nm = check_name(SECOND(st));
      else split_fn_form(st, &nm, &ps, &bd);
      V val = lower_anf(s, A, lk == ST_LET_VAL ? let_val_rhs(st) : st, ON_A);
      V mval = quoted_macro_of(val);
      if (mval) {
        ascope_declare(s, nm, -1, mval);
        if (last) return deliver_anf(fn, A, val, dest, 0);
      } else {
        int sl = IS_SLOT(val) ? SLOT_ID(val) : SLOT_ID(anf_bind(fn, A, val, nm));
        if (!fn->slot_names[sl]) fn->slot_names[sl] = nm;
        ascope_declare(s, nm, sl, 0);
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

static V lower_anf(AScope *s, Anf *A, V e, int dest) {
  Fn *fn = s->fn;
  e = expand_form(s, e);
  if (!IS(e, PAIR)) {
    if (e == EMPTY) FAIL("empty call ()");
    if (IS(e, SYM)) {
      if (is_reserved(e)) FAIL("'%s' is reserved", S_SYM(e)->text);
      const char *t = S_SYM(e)->text; t += (*t == '-');
      if (*t >= '0' && *t <= '9') FAIL("malformed number: %s", S_SYM(e)->text);
      int idx = 0; V mac = 0;
      int rk = resolve_ref(s, e, &idx, &mac);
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
    return lower_anf(s, A, plist3(s_get, SECOND(e), plist2(s_quote, THIRD(e))), dest);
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
    V body = expand_form(s, SECOND(e));
    V items = (IS(body, PAIR) && HEAD(body) == s_do) ? TAIL(body) : plist1(body);
    int sub_d = (dest == ON_A) ? ON_A : ON_B;
    int saved_n = s->n, nexp = 0;
    V exp_names[256], exp_atoms[256], call_fn_form = 0;
    uint16_t exp_fids[256];

    for (V l = items; l != EMPTY; l = TAIL(l)) {
      V st = expand_form(s, HEAD(l));
      int last = (TAIL(l) == EMPTY);
      V sh = IS(st, PAIR) ? HEAD(st) : 0;
      if (sh && LEN(st)) g_vm.line = (int)LEN(st);
      if (last && (sh == s_let || sh == s_fn) && list_len(st) >= 3 && is_list(SECOND(st))) {
        call_fn_form = st;
        continue;
      }
      int lk = classify_let_stmt(st, last);
      if (lk == ST_LET_VAL || lk == ST_LET_FN) {
        V nm, ps, bd;
        if (lk == ST_LET_VAL) nm = check_name(SECOND(st));
        else split_fn_form(st, &nm, &ps, &bd);
        for (int i = 0; i < nexp; i++) if (exp_names[i] == nm) FAIL("duplicate field '%s' in let block", S_SYM(nm)->text);
        V val = lower_anf(s, A, lk == ST_LET_VAL ? let_val_rhs(st) : st, sub_d);
        uint16_t fid = (IS(val, PAIR) && HEAD(val) == s_quote && IS(SECOND(val), FN)) ? FN_OF(SECOND(val))->id : 0;
        if (!fid && IS_SLOT(val)) {
          for (V b = A->binds.first; b != EMPTY; b = TAIL(b))
            if (HEAD(HEAD(b)) == val && IS(SECOND(HEAD(b)), PAIR) &&
                (HEAD(SECOND(HEAD(b))) == s_clos || HEAD(SECOND(HEAD(b))) == s_clos_b))
              fid = (uint16_t)NUM(SECOND(SECOND(HEAD(b))));
        }
        int sl = IS_SLOT(val) ? SLOT_ID(val) : SLOT_ID(anf_bind(fn, A, val, nm));
        if (!fn->slot_names[sl]) fn->slot_names[sl] = nm;
        ascope_declare(s, nm, sl, quoted_macro_of(val));
        exp_names[nexp] = nm; exp_atoms[nexp] = SLOT(sl); exp_fids[nexp++] = fid;
      } else if (st != NIL || items != plist1(body)) {
        if (sh == s_defer) FAIL("'defer' cannot be used inside 'let { ... }'");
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

  if (h == s_let || h == s_fn) {
    if (h == s_let && list_len(e) >= 3 && !is_list(SECOND(e)) && (list_len(e) == 3 || !is_list(THIRD(e))))
      FAIL("'let' only works as a statement in a block");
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

  /* Builtin primitive call (unless shadowed locally!) */
  int shadow_idx = 0; V shadow_mac = 0;
  if (IS(h, SYM) && S_SYM(h)->prim >= 0 && !resolve_ref(s, h, &shadow_idx, &shadow_mac) && !S_SYM(h)->cell) {
    int p = S_SYM(h)->prim, k = g_prims[p].kind, na = list_len(e) - 1;
    V args = TAIL(e);
    const char *nm = g_prims[p].name;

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
  if (n_quoted && n_eval) FAIL("cannot mix quoted and evaluated parameters in let");
  if (n_quoted) fn->is_macro = 1;

  AScope sc; memset(&sc, 0, sizeof sc);
  sc.up = up; sc.fn = fn; sc.self = name;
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
    FAIL("syntax closure '%s' cannot capture runtime local variables", name ? S_SYM(name)->text : "let");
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
  uint64_t g[6] = {0}; double d[8] = {0};
  int gi = 0, di = 0;
  for (int i = 0; i < sig->nargs; i++) {
    V v = av[i];
    switch (sig->args[i]) {
      case FFI_I32: case FFI_I64:
        if (!IS_INT(v)) fail_at(f, ln, fp, "%s expects int for arg %d, got %s", who, i + 1, shown(v));
        g[gi++] = (uint64_t)NUM(v);
        break;
      case FFI_F64:
        if (!IS(v, FLT)) fail_at(f, ln, fp, "%s expects float for arg %d, got %s", who, i + 1, shown(v));
        d[di++] = flt_val(v);
        break;
      case FFI_CSTR:
        if (v == NIL) g[gi++] = 0;
        else if (IS(v, STR)) g[gi++] = (uint64_t)(uintptr_t)TEXT(v);
        else fail_at(f, ln, fp, "%s expects string or nil for arg %d, got %s", who, i + 1, shown(v));
        break;
      case FFI_PTR:
        if (v == NIL) g[gi++] = 0;
        else if (IS(v, PTR)) g[gi++] = (uint64_t)(uintptr_t)ptr_val(v);
        else if (IS_VEC(v) && vec_sub(v) != VEC_ANY)
          g[gi++] = VEC_LEN(v) ? (uint64_t)(uintptr_t)(VEC_PTR(v) + 1) : 0;
        else fail_at(f, ln, fp, "%s expects ptr, packed vec, or nil for arg %d, got %s", who, i + 1, shown(v));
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
    if (!IS(item, FLT)) fail_at(f, ln, fp, "f64 vector expects a float, got %s", shown(item));
    double d = flt_val(item); memcpy(p + 1 + idx, &d, 8); return;
  }
  if (!IS_INT(item)) fail_at(f, ln, fp, "packed int vector expects an int, got %s", shown(item));
  int64_t iv = NUM(item);
  if (sub == VEC_I64) { memcpy(p + 1 + idx, &iv, 8); return; }
  if (sub == VEC_I32) {
    if (iv < INT32_MIN || iv > INT32_MAX) fail_at(f, ln, fp, "i32 value out of range: %lld", (long long)iv);
    int32_t v32 = (int32_t)iv; memcpy((char *)(p + 1) + idx * 4, &v32, 4); return;
  }
  if (iv < 0 || iv > 255) fail_at(f, ln, fp, "u8 value out of range: %lld", (long long)iv);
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
static V rt_actor_join(V act_v, const char *f, int ln, V *fp);
static V rt_actor_self(void);
static V rt_actor_send(V self_v, const V *args, int nargs, const char *f, int ln, V *fp);

static FILE *rt_file(V v, const char *who, const char *f, int ln, V *fp) {
  size_t i = v >> 4;
  if (!IS_FILE(v) || i >= g_vm.nfiles || !g_vm.files[i])
    fail_at(f, ln, fp, "%s expects an open file, got %s", who, shown(v));
  return g_vm.files[i];
}

static V rt_prim(V op, const V *a, int n, const char *f, int ln, V *fp) {
  const char *nm = S_SYM(op)->text;
  if (op == s_neg) {
    if (IS_INT(a[0])) return (V)(2ULL - (uint64_t)a[0]);
    if (IS(a[0], FLT)) return flt_a(-flt_val(a[0]));
    fail_at(f, ln, fp, "- expects a number, got %s", shown(a[0]));
  }
  int pr = S_SYM(op)->prim;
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
      fail_at(f, ln, fp, "%s expects two ints or two floats, got %s and %s", nm, shown(a[0]), shown(a[1]));
    case PR_DIV: case PR_MOD: {
      if (!IS_INT(a[0]) || !IS_INT(a[1]))
        fail_at(f, ln, fp, "%s expects two ints, got %s and %s", nm, shown(a[0]), shown(a[1]));
      int64_t x = NUM(a[0]), y = NUM(a[1]), r = 0;
      if (!y) fail_at(f, ln, fp, "division by zero");
      if (pr == PR_DIV) r = (x == -(1LL<<62) && y == -1) ? -(1LL<<62) : (x / y - (x % y && (x < 0) != (y < 0)));
      else { r = x % y; if (r && (r < 0) != (y < 0)) r += y; }
      return INT(r);
    }
    case PR_FLOAT:
      if (IS(a[0], FLT)) return a[0];
      if (IS_INT(a[0]))  return flt_a((double)NUM(a[0]));
      fail_at(f, ln, fp, "float expects a number, got %s", shown(a[0]));
    case PR_INT:
      if (IS_INT(a[0])) return a[0];
      if (IS(a[0], FLT)) {
        double d = flt_val(a[0]);
        if (!flt_fits_i63(d)) fail_at(f, ln, fp, "float out of int range: %s", shown(a[0]));
        return INT((int64_t)d);
      }
      fail_at(f, ln, fp, "int expects a number, got %s", shown(a[0]));
    case PR_SQRT:
      if (!IS(a[0], FLT)) fail_at(f, ln, fp, "sqrt expects a float, got %s", shown(a[0]));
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
      } else fail_at(f, ln, fp, "%s expects two ints, two floats or two strings, got %s and %s", nm, shown(a[0]), shown(a[1]));
      return BOOL(pr == PR_LT ? c < 0 : pr == PR_LE ? c <= 0 : pr == PR_GT ? c > 0 : c >= 0);
    }
    case PR_EQ: return BOOL(equal_val(a[0], a[1]));
    case PR_NE: return BOOL(!equal_val(a[0], a[1]));
    case PR_NOT: return BOOL(!TRUTHY(a[0]));
    case PR_EMPTY_P:
      if (IS_VEC(a[0])) return BOOL(VEC_LEN(a[0]) == 0);
      if (!is_list(a[0])) fail_at(f, ln, fp, "empty? expects a list or vector, got %s", shown(a[0]));
      return BOOL(a[0] == EMPTY);
    case PR_HEAD:
      if (IS_VEC(a[0])) return VEC_LEN(a[0]) ? vec_read_elem(a[0], 0) : NIL;
      if (a[0] == EMPTY) return NIL;
      if (!IS(a[0], PAIR)) fail_at(f, ln, fp, "head expects a list or vector, got %s", shown(a[0]));
      return HEAD(a[0]);
    case PR_TAIL:
      if (IS_VEC(a[0])) {
        int sub = vec_sub(a[0]);
        size_t vl = VEC_LEN(a[0]);
        if (vl <= 1) return EMPTY_VEC_SUB(sub);
        size_t cnt = vl - 1, w = vec_total_words(sub, cnt), esz = (size_t)vec_elem_sz(sub);
        V *src = VEC_PTR(a[0]), *dst = g_vm.a; g_vm.a += w;
        dst[w - 1] = 0; dst[0] = HDR_EX(VEC, sub, cnt);
        memcpy(dst + 1, (const char *)(src + 1) + esz, cnt * esz);
        return MAKE_VEC(dst, cnt);
      }
      if (a[0] == EMPTY) return EMPTY;
      if (!IS(a[0], PAIR)) fail_at(f, ln, fp, "tail expects a list or vector, got %s", shown(a[0]));
      return TAIL(a[0]);
    case PR_LEN: {
      if (IS_VEC(a[0]))  return INT((int64_t)VEC_LEN(a[0]));
      if (IS(a[0], STR)) return INT((int64_t)LEN(a[0]));
      if (!is_list(a[0])) fail_at(f, ln, fp, "len expects a list, vector or string, got %s", shown(a[0]));
      int64_t c = 0; for (V l = a[0]; l != EMPTY; l = TAIL(l)) c++; return INT(c);
    }
    case PR_VEC_OF: {
      if (n < 1) fail_at(f, ln, fp, "vec_of expects a type symbol (any/f64/i64/i32/u8)");
      int sub = parse_vec_sub(a[0]);
      if (sub < 0) fail_at(f, ln, fp, "vec_of unknown element type %s (expected any/f64/i64/i32/u8)", shown(a[0]));
      size_t cnt = (size_t)(n - 1);
      if (cnt == 0) return EMPTY_VEC_SUB(sub);
      size_t w = vec_total_words(sub, cnt);
      V *dst = g_vm.a; g_vm.a += w;
      dst[w - 1] = 0; dst[0] = HDR_EX(VEC, sub, cnt);
      for (size_t i = 0; i < cnt; i++) vec_write_elem(dst, sub, i, a[1 + i], f, ln, fp);
      return MAKE_VEC(dst, cnt);
    }
    case PR_VEC_ZEROS: {
      int sub = parse_vec_sub(a[0]);
      if (sub < 0) fail_at(f, ln, fp, "vec_zeros unknown element type %s (expected any/f64/i64/i32/u8)", shown(a[0]));
      if (!IS_INT(a[1]) || NUM(a[1]) < 0) fail_at(f, ln, fp, "vec_zeros expects a non-negative int length, got %s", shown(a[1]));
      size_t cnt = (size_t)NUM(a[1]);
      if (cnt == 0) return EMPTY_VEC_SUB(sub);
      size_t w = vec_total_words(sub, cnt);
      V *dst = g_vm.a; g_vm.a += w;
      dst[0] = HDR_EX(VEC, sub, cnt);
      if (sub == VEC_ANY) { for (size_t i = 0; i < cnt; i++) dst[1 + i] = NIL; }
      else memset(dst + 1, 0, (w - 1) * sizeof(V));
      return MAKE_VEC(dst, cnt);
    }
    case PR_NTH: {
      if (!IS_INT(a[1])) fail_at(f, ln, fp, "nth expects a number, got %s", shown(a[1]));
      int64_t i = NUM(a[1]);
      if (IS_VEC(a[0])) return (i >= 1 && (size_t)i <= VEC_LEN(a[0])) ? vec_read_elem(a[0], (size_t)(i - 1)) : NIL;
      if (!is_list(a[0])) fail_at(f, ln, fp, "nth expects a list or vector, got %s", shown(a[0]));
      if (i < 1) return NIL;
      V l = a[0]; while (l != EMPTY && --i > 0) l = TAIL(l);
      return l == EMPTY ? NIL : HEAD(l);
    }
    case PR_GET: {
      if (!IS(a[1], SYM)) fail_at(f, ln, fp, "get expects a symbol key, got %s", shown(a[1]));
      if (!IS(a[0], FN))  fail_at(f, ln, fp, "get expects a function, got %s", shown(a[0]));
      Fn *ofn = FN_OF(a[0]);
      for (int i = 0; i < ofn->n_fields; i++) if (ofn->env_names[i] == a[1]) return UPVAL(a[0], i);
      fail_at(f, ln, fp, "%s has no field '%s'", shown(a[0]), S_SYM(a[1])->text);
    }
    case PR_KEYS:
      if (!IS(a[0], FN)) fail_at(f, ln, fp, "keys expects a function, got %s", shown(a[0]));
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
          fail_at(f, ln, fp, "append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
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
          fail_at(f, ln, fp, "append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
        int sub = vec_sub(a[0]);
        size_t na = VEC_LEN(a[0]), nb = IS_VEC(a[1]) ? VEC_LEN(a[1]) : (size_t)list_len(a[1]);
        if (nb == 0) return a[0];
        if (na == 0 && IS_VEC(a[1]) && vec_sub(a[1]) == sub) return a[1];
        size_t cnt = na + nb, w = vec_total_words(sub, cnt), esz = (size_t)vec_elem_sz(sub);
        V *dst = g_vm.a; g_vm.a += w;
        dst[w - 1] = 0; dst[0] = HDR_EX(VEC, sub, cnt);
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
      fail_at(f, ln, fp, "append expects lists or vectors, got %s and %s", shown(a[0]), shown(a[1]));
      return NIL;
    }
    case PR_REPLACE: {
      if (!IS(a[0], STR) || !IS(a[1], STR) || !IS(a[2], STR)) fail_at(f, ln, fp, "replace expects three strings");
      if (!LEN(a[1])) fail_at(f, ln, fp, "replace can't search for an empty string");
      g_vm.blen = 0;
      for (size_t i = 0; i < LEN(a[0]);) {
        if (i + LEN(a[1]) <= LEN(a[0]) && !memcmp(TEXT(a[0]) + i, TEXT(a[1]), LEN(a[1]))) {
          buf_put(TEXT(a[2]), LEN(a[2])); i += LEN(a[1]);
        } else buf_put(TEXT(a[0]) + i++, 1);
      }
      return str_a(g_vm.buf ? g_vm.buf : "", g_vm.blen);
    }
    case PR_SYMBOL:
      if (!IS(a[0], STR) || !LEN(a[0])) fail_at(f, ln, fp, "symbol expects a string, got %s", shown(a[0]));
      return intern(TEXT(a[0]), LEN(a[0]));
    case PR_LIKE:
      if (IS(a[1], PAIR) && IS(a[0], PAIR)) { V r = cons_a(HEAD(a[1]), TAIL(a[1])); P(r)[0] = P(a[0])[0]; return r; }
      return a[1];
    case PR_OPEN: {
      if (!IS(a[0], STR)) fail_at(f, ln, fp, "open expects a path, got %s", shown(a[0]));
      if (!IS(a[1], STR) || LEN(a[1]) != 1 || !in_set(*TEXT(a[1]), "rwa"))
        fail_at(f, ln, fp, "open expects \"r\", \"w\" or \"a\", got %s", shown(a[1]));
      FILE *fl = fopen(TEXT(a[0]), TEXT(a[1]));
      if (!fl) fail_at(f, ln, fp, "can't open %s: %s", TEXT(a[0]), strerror(errno));
      if (!(g_vm.nfiles & (g_vm.nfiles - 1)))
        g_vm.files = realloc(g_vm.files, (g_vm.nfiles ? 2 * g_vm.nfiles : 1) * sizeof *g_vm.files);
      g_vm.files[g_vm.nfiles] = fl;
      return ((V)g_vm.nfiles++ << 4) | 4ULL;
    }
    case PR_CLOSE: {
      FILE *fl = rt_file(a[0], "close", f, ln, fp);
      g_vm.files[a[0] >> 4] = 0;
      if (fclose(fl)) fail_at(f, ln, fp, "can't finish writing: %s", strerror(errno));
      return NIL;
    }
    case PR_READ_LINE: {
      FILE *fl = rt_file(a[0], "read_line", f, ln, fp);
      int c; g_vm.blen = 0;
      while ((c = getc(fl)) != EOF && c != '\n') { char ch = (char)c; buf_put(&ch, 1); }
      if (c == EOF && !g_vm.blen) return NIL;
      return str_a(g_vm.buf ? g_vm.buf : "", g_vm.blen);
    }
    case PR_FAIL: {
      g_vm.blen = 0;
      for (int i = 0; i < n; i++) show_val(a[i], 0);
      buf_put("", 1);
      fail_at(f, ln, fp, "%s", strdup(g_vm.buf ? g_vm.buf : "failed"));
      return NIL;
    }
    case PR_PRINT: case PR_WRITE: case PR_STR:
      g_vm.blen = 0;
      for (int i = 0; i < n; i++) { if (i && pr == PR_PRINT) PUTS(" "); show_val(a[i], 0); }
      if (pr == PR_STR) return str_a(g_vm.buf ? g_vm.buf : "", g_vm.blen);
      if (pr == PR_PRINT) PUTS("\n");
      fwrite(g_vm.buf, 1, g_vm.blen, stdout);
      return NIL;
    case PR_C_OPEN: {
      if (a[0] != NIL && !IS(a[0], STR))
        fail_at(f, ln, fp, "c_open expects a string or nil, got %s", shown(a[0]));
#ifdef __wasm__
      return shared_perm_ptr((void *)(uintptr_t)16);
#else
      void *h = dlopen(a[0] == NIL ? 0 : TEXT(a[0]), RTLD_LAZY);
      if (!h) fail_at(f, ln, fp, "c_open failed: %s", dlerror());
      return shared_perm_ptr(h);
#endif
    }
    case PR_C_FN: {
#ifndef __wasm__
      void *h = RTLD_DEFAULT;
#endif
      if (a[0] != NIL) {
        if (!IS(a[0], PTR)) fail_at(f, ln, fp, "c_fn expects a library ptr or nil, got %s", shown(a[0]));
#ifndef __wasm__
        h = ptr_val(a[0]);
#endif
      }
      if (!IS(a[1], STR) || !LEN(a[1])) fail_at(f, ln, fp, "c_fn expects a symbol name string, got %s", shown(a[1]));
      int rt = parse_ffi_type(a[2], 1);
      if (rt < 0) fail_at(f, ln, fp, "c_fn unknown return type %s (expected void/i32/i64/f64/cstr/ptr)", shown(a[2]));
      if (!is_list(a[3])) fail_at(f, ln, fp, "c_fn expects a list of argument types, got %s", shown(a[3]));
      FfiSig sig; memset(&sig, 0, sizeof sig);
      sig.ret = (uint8_t)rt;
      for (V l = a[3]; l != EMPTY; l = TAIL(l)) {
        int at = parse_ffi_type(HEAD(l), 0);
        if (at < 0) fail_at(f, ln, fp, "c_fn unknown arg type %s (expected i32/i64/f64/cstr/ptr)", shown(HEAD(l)));
        if (at == FFI_F64) { if (++sig.n_xmm > 8) fail_at(f, ln, fp, "c_fn supports at most 8 f64 arguments"); }
        else { if (++sig.n_gpr > 6) fail_at(f, ln, fp, "c_fn supports at most 6 int/ptr/cstr arguments"); }
        sig.args[sig.nargs++] = (uint8_t)at;
      }
#ifdef __wasm__
      sig.addr = wasm_dlsym(TEXT(a[1]));
      if (!sig.addr) fail_at(f, ln, fp, "c_fn cannot find '%s' in wasm builtin table", TEXT(a[1]));
#else
      dlerror();
      sig.addr = dlsym(h, TEXT(a[1]));
      const char *err = dlerror();
      if (err || !sig.addr) fail_at(f, ln, fp, "c_fn cannot find '%s': %s", TEXT(a[1]), err ? err : "not found");
#endif
      return compile_ffi_fn(a[1], sig, f, ln);
    }
    case PR_ACTOR:  return rt_actor_create(a[0], f, ln, fp);
    case PR_BECOME: return rt_actor_become(a[0], f, ln, fp);
    case PR_JOIN:   return rt_actor_join(a[0], f, ln, fp);
    case PR_SELF:   return rt_actor_self();
    case PR_ACTOR_SEND:
      if (n < 1) fail_at(f, ln, fp, "internal %%actor-send missing target");
      return rt_actor_send(a[0], a + 1, n - 1, f, ln, fp);
    case PR_ACTOR_SEND_LIST: {
      V av[256]; int na = 0;
      for (V l = a[1]; l != EMPTY; l = TAIL(l)) {
        if (na >= 255) fail_at(f, ln, fp, "too many arguments to actor (at most 254)");
        av[na++] = HEAD(l);
      }
      return rt_actor_send(a[0], av, na, f, ln, fp);
    }
    case PR_WRITE_TO: {
      if (n < 1) fail_at(f, ln, fp, "write_to expects an open file");
      FILE *fl = rt_file(a[0], "write_to", f, ln, fp);
      g_vm.blen = 0;
      for (int i = 1; i < n; i++) show_val(a[i], 0);
      if (g_vm.blen && fwrite(g_vm.buf, 1, g_vm.blen, fl) != g_vm.blen)
        fail_at(f, ln, fp, "can't write: %s", strerror(errno));
      return NIL;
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
    if (!c->value || c->macro) fail_at(fn->file, (int)NUM(THIRD(rhs)), fp, "undefined name '%s'", S_SYM(c->sym)->text);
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
} ActorSlot;

typedef struct Actor {
  int id, slot_idx, bank, done;
  V send_clos, cur_fn;
  V *state_hi;
  Msg *q_head, *q_tail;
  MsgSlab *init_slab, *result_slab;
  ClMu mu;
  ClCv q_cv, done_cv;
} Actor;

static ActorSlot g_actor_slots[MAX_ACTOR_SLOTS];
static int       g_free_slots[MAX_ACTOR_SLOTS];
static int       g_nfree_slots;
static ClCv      g_slot_cv;
static Actor   **g_actors;
static int       g_nactors, g_cap_actors;

typedef struct {
  V *log; size_t nlog, cap_log;
  size_t total_words;
  const char *err;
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
  if (IS_FILE(v)) { P->err = "cannot send an open file across actors"; return; }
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

static MsgSlab *slab_pack(const V *roots, int nroots, const char *f, int ln, V *fp) {
  PackCtx P; memset(&P, 0, sizeof P);
  for (int i = 0; i < nroots; i++) pack_measure(&P, roots[i]);
  pack_unroll(&P);
  if (P.err) { free(P.log); fail_at(f, ln, fp, "%s", P.err); }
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
    g_vm.moved_words += (uint64_t)(m.to - sl->state_bank[nb]);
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
  return 1;
}

#if CL_HAS_THREADS
static void *actor_thread_main(void *arg) {
  Actor *ac = (Actor *)arg;
  g_vm = g_boot_vm;
  g_cur_actor_id = ac->id;
  ac->slot_idx = acquire_actor_slot();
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
    if (actor_step_msg(ac, msg)) break;
  }

  atomic_fetch_add(&g_agg_moved,  g_vm.moved_words);
  atomic_fetch_add(&g_agg_tidies, g_vm.tidies);
  atomic_fetch_add(&g_agg_vers,   g_vm.nversions);
  atomic_fetch_add(&g_agg_fused,  g_vm.nfused);
  free(g_vm.buf); g_vm.buf = 0;
  jit_free_thread();
  int sidx = ac->slot_idx; ac->slot_idx = -1;
  release_actor_slot(sidx);
  return 0;
}
#endif

static Actor *actor_of_val(V v, const char *who, const char *f, int ln, V *fp) {
  if (!IS(v, FN) || FN_OF(v)->id != g_actor_send_fid)
    fail_at(f, ln, fp, "%s expects an actor closure, got %s", who, shown(v));
  int id = (int)NUM(UPVAL(v, 0));
  mu_lock(&g_actor_mu);
  Actor *ac = (id > 0 && id <= g_nactors) ? g_actors[id] : 0;
  mu_unlock(&g_actor_mu);
  if (!ac) fail_at(f, ln, fp, "invalid actor handle");
  return ac;
}

static V rt_actor_create(V init_fn, const char *f, int ln, V *fp) {
  if (!IS(init_fn, FN) || FN_OF(init_fn)->id == g_become_tag_fid)
    fail_at(f, ln, fp, "actor expects a closure, got %s", shown(init_fn));
  MsgSlab *islab = slab_pack(&init_fn, 1, f, ln, fp);
  Actor *ac = calloc(1, sizeof(Actor));
  ac->slot_idx = -1;
  ac->init_slab = islab;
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

#if CL_HAS_THREADS
  pthread_t th;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, (size_t)2 << 20);
  if (pthread_create(&th, &attr, actor_thread_main, ac) != 0) {
    pthread_attr_destroy(&attr);
    fail_at(f, ln, fp, "actor failed to spawn OS thread");
  }
  pthread_attr_destroy(&attr);
#endif
  return ac->send_clos;
}

static V rt_actor_become(V next_fn, const char *f, int ln, V *fp) {
  if (!IS(next_fn, FN) || FN_OF(next_fn)->id == g_become_tag_fid)
    fail_at(f, ln, fp, "become expects a closure, got %s", shown(next_fn));
  V *p = g_vm.a; g_vm.a += 3;
  p[0] = HDR(FN, 1); p[1] = (V)(uintptr_t)g_become_tag_fn; p[2] = next_fn;
  return (V)(uintptr_t)p;
}

static V rt_actor_self(void) {
  if (g_cur_actor_id <= 0) return NIL;
  mu_lock(&g_actor_mu);
  V sc = g_actors[g_cur_actor_id]->send_clos;
  mu_unlock(&g_actor_mu);
  return sc;
}

static V rt_actor_send(V self_v, const V *args, int nargs, const char *f, int ln, V *fp) {
  Actor *ac = actor_of_val(self_v, "actor send", f, ln, fp);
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
  return self_v;
}

static V rt_actor_join(V act_v, const char *f, int ln, V *fp) {
  Actor *ac = actor_of_val(act_v, "join", f, ln, fp);
  if (ac->id == g_cur_actor_id) fail_at(f, ln, fp, "actor cannot join itself");
#if CL_HAS_THREADS
  mu_lock(&ac->mu);
  while (!ac->done) cv_wait(&ac->done_cv, &ac->mu);
  mu_unlock(&ac->mu);
#else
  while (!ac->done) {
    int progressed = 0;
    for (int i = 1; i <= g_nactors; i++) {
      Actor * cur = g_actors[i];
      if (!cur || cur->done || !cur->q_head) continue;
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
      g_vm.nversions = saved_vm.nversions; g_vm.nfused = saved_vm.nfused;
      g_vm.native_bytes = saved_vm.native_bytes; g_vm.rare_bytes = saved_vm.rare_bytes;
      int halted = actor_step_msg(cur, msg);
      saved_vm.perm        = g_vm.perm;
      saved_vm.moved_words = g_vm.moved_words;
      saved_vm.tidies      = g_vm.tidies;
      saved_vm.nversions   = g_vm.nversions; saved_vm.nfused     = g_vm.nfused;
      saved_vm.native_bytes= g_vm.native_bytes; saved_vm.rare_bytes = g_vm.rare_bytes;
      if (halted) { int si = cur->slot_idx; cur->slot_idx = -1; release_actor_slot(si); }
      g_vm = saved_vm; g_cur_actor_id = saved_id; g_cur_actor_slot = saved_sl;
      if (ac->done) break;
    }
    if (!progressed && !ac->done) fail_at(f, ln, fp, "join deadlocked: actor has no queued messages");
  }
#endif
  V rv = NIL;
  slab_unpack(ac->result_slab, &rv, &g_vm.a);
  return rv;
}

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

static void define_global(V name, V val, int macro, int prel) {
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
  Cell *c = cell_of(name);
  if (c->value) {
    if (!c->prelude) FAIL("'%s' is already defined", S_SYM(name)->text);
    S_SYM(name)->cell = 0; c = cell_of(name);
  }
  c->value = val; c->macro = macro; c->prelude = prel;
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

static int first_time_loaded(const char *path) {
#ifdef __wasm__
  char *real = strdup(path);
#else
  char *real = realpath(path, 0);
#endif
  if (!real) return 1;
  for (size_t i = 0; i < g_vm.nloaded; i++)
    if (!strcmp(g_vm.loaded[i], real)) { free(real); return 0; }
  g_vm.loaded = realloc(g_vm.loaded, (g_vm.nloaded + 1) * sizeof(char *));
  g_vm.loaded[g_vm.nloaded++] = real;
  return 1;
}

static void load_source(const char *text, size_t n, int prel);
static void import_file(V e) {
  if (list_len(e) != 2 || !IS(SECOND(e), STR)) FAIL("usage: import \"file.jul\"");
  const char *rel = TEXT(SECOND(e)), *slash = g_vm.file ? strrchr(g_vm.file, '/') : 0;
  char path[4096];
  if (rel[0] != '/' && slash) snprintf(path, sizeof path, "%.*s/%s", (int)(slash - g_vm.file), g_vm.file, rel);
  else snprintf(path, sizeof path, "%s", rel);
  if (!first_time_loaded(path)) return;
  size_t n; char *text = slurp_file(path, &n);
  if (!text) FAIL("can't open %s: %s", path, strerror(errno));
  const char *of = g_vm.file; int ol = g_vm.line;
  g_vm.file = strdup(path);
  load_source(text, n, 0);
  free(text); g_vm.file = of; g_vm.line = ol;
}

static void exec_top(V prog, int prel) {
  for (V l = TAIL(prog); l != EMPTY; l = TAIL(l)) {
    V e = expand_form(0, HEAD(l));
    V h = IS(e, PAIR) ? HEAD(e) : 0;
    if (h && LEN(e)) g_vm.line = (int)LEN(e);
    int lk = classify_let_stmt(e, 0);
    if (lk == ST_LET_VAL) {
      V nm = check_name(SECOND(e)); int ln = g_vm.line;
      V v = run_closure(make_closed_fn(0, EMPTY, let_val_rhs(e)), EMPTY, 1);
      g_vm.line = ln; define_global(nm, v, IS(v, FN) && FN_OF(v)->is_macro, prel);
    } else if (lk == ST_LET_FN) {
      V nm, ps, bd; split_fn_form(e, &nm, &ps, &bd); int ln = g_vm.line;
      V f = make_closed_fn(nm, ps, bd);
      g_vm.line = ln; define_global(nm, f, FN_OF(f)->is_macro, prel);
    } else if (h == s_import) {
      import_file(e);
    } else if (h == s_defer) {
      g_vm.defers[g_vm.ndefers++] = make_closed_fn(0, EMPTY, deferred(e));
    } else {
      run_closure(make_closed_fn(0, EMPTY, e), EMPTY, 0);
    }
  }
}

static void load_source(const char *text, size_t n, int prel) {
  const char *os = g_src, *oe = g_end; int onl = g_vm.number_lines;
  size_t an = 0;
  char *aliased = alias_blocks(text, n, &an);
  g_src = aliased; g_end = aliased + an; g_vm.line = 1; g_vm.number_lines = !prel;
  if (an > 1 && aliased[0] == '#' && aliased[1] == '!') while (g_src < g_end && *g_src != '\n') g_src++;
  V blk = read_block(0);
  free(aliased);
  g_src = os; g_end = oe;
  exec_top(blk, prel);
  g_vm.number_lines = onl;
}

static const char g_prelude[] =
"let Any   (v) { true }\n"
"let Nil   (v) { v==nil }\n"
"let Int   (v) { type(v)==\"number\" }\n"
"let Float (v) { type(v)==\"float\" }\n"
"let Num   (v) { or Int(v) Float(v) }\n"
"let Bool  (v) { type(v)==\"boolean\" }\n"
"let Str   (v) { type(v)==\"string\" }\n"
"let Sym   (v) { type(v)==\"symbol\" }\n"
"let List  (v) { type(v)==\"list\" }\n"
"let Vec   (v) { type(v)==\"vector\" }\n"
"let Seq   (v) { or List(v) Vec(v) }\n"
"let Fn    (v) { type(v)==\"function\" }\n"
"let File  (v) { type(v)==\"file\" }\n"
"let Ptr   (v) { type(v)==\"ptr\" }\n"
"let %reduce_vec (f acc v i n) { if i>n { acc } { %reduce_vec f f(acc v[i]) v i+1 n } }\n"
"let %reduce_list (f acc l) { if empty?(l) { acc } { %reduce_list f f(acc head(l)) tail(l) } }\n"
"let %reduce_seq (f acc l) { if Vec(l) { %reduce_vec f acc l 1 len(l) } { %reduce_list f acc l } }\n"
"let reduce (a b c) {\n"
"  if Seq(a) {\n"
"    if Fn(b) { %reduce_seq b c a } { %reduce_seq c b a }\n"
"  } { %reduce_seq a b c }\n"
"}\n"
"let %map_vec (f v i n acc) { if i>n { acc } { %map_vec f v i+1 n grow(acc f(v[i])) } }\n"
"let %map_list (f l) { if empty?(l) { list() } { cons f(head(l)) %map_list(f tail(l)) } }\n"
"let map (a b) {\n"
"  if Seq(a) {\n"
"    if Vec(a) { %map_vec b a 1 len(a) [] } { %map_list b a }\n"
"  } {\n"
"    if Vec(b) { %map_vec a b 1 len(b) [] } { %map_list a b }\n"
"  }\n"
"}\n"
"let %filter_vec (f v i n acc) {\n"
"  if i>n { acc } {\n"
"    let x v[i]\n"
"    %filter_vec f v i+1 n (if f(x) grow(acc x) acc)\n"
"  }\n"
"}\n"
"let %filter_list (f l) {\n"
"  if empty?(l) { list() } { if f(head(l)) { cons head(l) %filter_list(f tail(l)) } { %filter_list f tail(l) } }\n"
"}\n"
"let filter (a b) {\n"
"  if Seq(a) {\n"
"    if Vec(a) { %filter_vec b a 1 len(a) [] } { %filter_list b a }\n"
"  } {\n"
"    if Vec(b) { %filter_vec a b 1 len(b) [] } { %filter_list a b }\n"
"  }\n"
"}\n"
"let %rev_vec (v i acc) { if i<1 { acc } { %rev_vec v i-1 grow(acc v[i]) } }\n"
"let reverse (l) { if Vec(l) { %rev_vec l len(l) [] } { %reduce_list (let (acc x) cons(x acc)) list() l } }\n"
"let append (& ls) {\n"
"  if empty?(ls) { list() } {\n"
"    let h head(ls)\n"
"    if empty?(tail(ls)) { %append h (if Vec(h) [] list()) } { %reduce_list %append h tail(ls) }\n"
"  }\n"
"}\n"
"let range (a b) {\n"
"  let down (b acc) { if b<a { acc } { down b-1 cons(b acc) } }\n"
"  down b list()\n"
"}\n"
"let %last_list (l) { if empty?(tail(l)) { head l } { %last_list tail(l) } }\n"
"let last (l) { if Vec(l) { l[len(l)] } { %last_list l } }\n"
"let %take_vec (v i n acc) { if i>n { acc } { %take_vec v i+1 n grow(acc v[i]) } }\n"
"let %but_last_list (l) { if empty?(tail(l)) { list() } { cons head(l) %but_last_list(tail(l)) } }\n"
"let but_last (l) { if Vec(l) { %take_vec l 1 len(l)-1 [] } { %but_last_list l } }\n"
"let unless (quote(test) quote(body)) { list quote(if) test nil body }\n"
"let each (quote(items) quote(names) quote(body)) {\n"
"  list quote(reduce) list(quote(let) cons(quote(_) names) body) nil items\n"
"}\n"
"let for (quote(name) quote(in) quote(items) quote(body)) { list quote(each) items list(name) body }\n"
"let %choose (lines) {\n"
"  if empty?(lines) { nil } {\n"
"    if empty?(tail(lines)) { head lines } {\n"
"      let c head(lines)\n"
"      let ans (if empty?(tail(tail(c))) c[2] tail(c))\n"
"      list quote(if) head(c) ans %choose(tail(lines))\n"
"    }\n"
"  }\n"
"}\n"
"let choose (quote(body)) { %choose tail(body) }\n"
"; Cedric's device (supports multi-block `do ... also ... end`)\n"
"let %take (n l) { if (or n<=0 empty?(l)) { list() } { cons head(l) %take(n-1 tail(l)) } }\n"
"let %drop (n l) { if (or n<=0 empty?(l)) { l } { %drop n-1 tail(l) } }\n"
"let with_words (names words parts) {\n"
"  let n len(names)\n"
"  cons list(quote(let) names cons(quote(do) append(words %drop(n parts)))) %take(n parts)\n"
"}\n"
"let activity (quote(name) & quote(spec)) {\n"
"  let names (if len(spec)==1 list() head(spec))\n"
"  let words tail(last(spec))\n"
"  list quote(let) name quote((& quote(parts))) list(quote(with_words) list(quote(quote) names) list(quote(quote) words) quote(parts))\n"
"}\n"
"; Homoiconic types & packed numeric vectors\n"
"let f64_vec (& xs) { %reduce_list grow vec_of(quote(f64)) xs }\n"
"let i64_vec (& xs) { %reduce_list grow vec_of(quote(i64)) xs }\n"
"let i32_vec (& xs) { %reduce_list grow vec_of(quote(i32)) xs }\n"
"let u8_vec  (& xs) { %reduce_list grow vec_of(quote(u8))  xs }\n"
"let extern (quote(lib) quote(name) quote(args) quote(ret)) {\n"
"  list quote(let) name list(quote(c_fn) lib str(name) list(quote(quote) ret) list(quote(quote) args))\n"
"}\n"
"let Maybe (T)   { let (v) { or v==nil T(v) } }\n"
"let Or    (A B) { let (v) { or A(v) B(v) } }\n"
"let And   (A B) { let (v) { and A(v) B(v) } }\n"
"let Shape (ks)  { let (v) { and Fn(v) keys(v)==ks } }\n"
"let %fields_ok (spec ks v) {\n"
"  if empty?(ks) { true } {\n"
"    let k head(ks)\n"
"    and get(spec k)(get(v k)) %fields_ok(spec tail(ks) v)\n"
"  }\n"
"}\n"
"let %has_key (ks k) {\n"
"  if empty?(ks) { false } { or head(ks)==k %has_key(tail(ks) k) }\n"
"}\n"
"let %has_fields (spec ks vks v) {\n"
"  if empty?(ks) { true } {\n"
"    let k head(ks)\n"
"    and %has_key(vks k) get(spec k)(get(v k)) %has_fields(spec tail(ks) vks v)\n"
"  }\n"
"}\n"
"let %record (spec) {\n"
"  let ks keys(spec)\n"
"  let (v) { and Fn(v) keys(v)==ks %fields_ok(spec ks v) }\n"
"}\n"
"let %has (spec) {\n"
"  let ks keys(spec)\n"
"  let (v) { and Fn(v) %has_fields(spec ks keys(v) v) }\n"
"}\n"
"let %spec_field (s) {\n"
"  if type(s)==\"list\" {\n"
"    list quote(let) last(s) (if len(s)==2 head(s) but_last(s))\n"
"  } { list quote(let) s quote(Any) }\n"
"}\n"
"let %spec_ns (specs) {\n"
"  if (and len(specs)==1 type(head(specs))==\"list\" head(head(specs))==quote(let)) {\n"
"    head specs\n"
"  } { list quote(let) cons(quote(do) map(%spec_field specs)) }\n"
"}\n"
"let Record (& quote(specs)) { list quote(%record) %spec_ns(specs) }\n"
"let Has    (& quote(specs)) { list quote(%has)    %spec_ns(specs) }\n"
"let the (quote(T) quote(expr)) {\n"
"  let msg str(\"type error: expected \" T \", got \")\n"
"  if type(expr)==\"symbol\" {\n"
"    list(quote(if) list(T expr) expr list(quote(fail) msg expr))\n"
"  } {\n"
"    list(quote(%do) list(quote(let) quote(%tv) expr) list(quote(if) list(T quote(%tv)) quote(%tv) list(quote(fail) msg quote(%tv))))\n"
"  }\n"
"}\n"
"let spawn (f) { actor(f)() }\n"
"let promise () { actor((let (v) v)) }\n";

#ifndef __wasm__
static void on_stack_overflow(int sig) { (void)sig; if (g_has_jmpbuf) siglongjmp(g_overflowed, 1); _exit(139); }
#endif

int main(int argc, char **argv) {
  int show_stats = 0;
  const char *program = 0;
  g_vm.use_jit = 1; g_vm.threaded = !CL_HAS_NATIVE_JIT;
  g_vm.nregs = g_vm.threaded ? CL_TH_NREGS : CL_NREGS;
  g_vm.fuse_loops = 1; g_vm.hot_threshold = 300;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--stats"))         show_stats = 1;
    else if (!strcmp(argv[i], "--no-jit"))   g_vm.use_jit = 0;
    else if (!strcmp(argv[i], "--threaded")) { g_vm.threaded = 1; g_vm.nregs = CL_TH_NREGS; }
    else if (!strcmp(argv[i], "--no-loops")) g_vm.fuse_loops = 0;
    else if (!strcmp(argv[i], "--loops"))    g_vm.show_loops = 1;
    else if (!strcmp(argv[i], "--hot") && i + 1 < argc) {
      g_vm.hot_threshold = atoi(argv[++i]);
      if (g_vm.hot_threshold < 1) g_vm.hot_threshold = 1;
    } else program = argv[i];
  }
  if (!program) {
    fprintf(stderr, "usage: %s [--stats] [--loops] [--no-loops] [--threaded] [--no-jit] [--hot N] program.jul\n", argv[0]);
    return 1;
  }
  size_t n; char *text = slurp_file(program, &n);
  if (!text) { perror(program); return 1; }
  first_time_loaded(program);

#ifdef __wasm__
  const size_t sh_perm_sz = (size_t)20 << 20, act_perm_sz = (size_t)2 << 20, redzone = 0;
  const size_t ab_sz = (size_t)96 << 20, sp_sz = (size_t)4 << 20;
  const size_t sl_perm = 0, sl_st = (size_t)384 << 10, sl_ab = (size_t)1536 << 10;
  const size_t sl_total = sl_perm + 2 * sl_st + 2 * sl_ab;
  const size_t stk_sz = (size_t)16 << 20, def_sz = (size_t)2 << 20;
  g_arena = g_vm.arena = reserve_mem(sh_perm_sz + 2 * ab_sz + sp_sz + MAX_ACTOR_SLOTS * sl_total);
#else
  const size_t GB = (size_t)1 << 30, MB = (size_t)1 << 20, redzone = 65536;
  const size_t sh_perm_sz = 256 * MB, act_perm_sz = 64 * MB;
  const size_t ab_sz = 1024 * MB, sp_sz = 32 * MB;
  const size_t sl_perm = 4 * MB, sl_st = 2 * MB, sl_ab = 18 * MB;
  const size_t sl_total = sl_perm + 2 * sl_st + 2 * sl_ab;
  const size_t stk_sz = GB, def_sz = GB / 4;
  char *ar = mmap(0, 8 * GB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (ar == MAP_FAILED) { perror("mmap"); return 1; }
  mprotect(ar + sh_perm_sz - redzone, redzone, PROT_NONE);
  mprotect(ar + sh_perm_sz + ab_sz - redzone, redzone, PROT_NONE);
  mprotect(ar + sh_perm_sz + 2 * ab_sz - redzone, redzone, PROT_NONE);
  mprotect(ar + 8 * GB - redzone, redzone, PROT_NONE);
  g_arena = g_vm.arena = (V *)(uintptr_t)ar;
  stack_t alt = { .ss_sp = malloc(65536), .ss_size = 65536 };
  sigaltstack(&alt, 0);
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_stack_overflow; sa.sa_flags = SA_ONSTACK;
  sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
#endif
  g_vm.perm = g_vm.perm_base = g_arena;
  g_shared_perm_limit = g_arena + (sh_perm_sz - redzone) / 8;
  g_actor_perm_hi = g_shared_perm_limit;
  V *main_actor_perm_lo = g_arena + (sh_perm_sz - act_perm_sz) / 8;
  g_vm.perm_limit = main_actor_perm_lo;
  g_vm.stack_a = g_arena + sh_perm_sz / 8;
  g_vm.stack_b = g_vm.top_b = g_vm.stack_a + ab_sz / 8;
  g_vm.spare_a = g_vm.stack_b + ab_sz / 8;
  V *pool_base = g_vm.spare_a + sp_sz / 8;
  for (int i = 0; i < MAX_ACTOR_SLOTS; i++) {
    V *b = pool_base + (size_t)i * (sl_total / 8);
    g_actor_slots[i].perm_base     = b;
    g_actor_slots[i].state_bank[0] = b + sl_perm / 8;
    g_actor_slots[i].state_bank[1] = g_actor_slots[i].state_bank[0] + sl_st / 8;
    g_actor_slots[i].stack_a       = g_actor_slots[i].state_bank[1] + sl_st / 8;
    g_actor_slots[i].stack_b       = g_actor_slots[i].stack_a + sl_ab / 8;
    g_actor_slots[i].end           = g_actor_slots[i].stack_b + sl_ab / 8;
    g_free_slots[g_nfree_slots++]  = MAX_ACTOR_SLOTS - 1 - i;
  }
  g_vm.stack = reserve_mem(stk_sz);
  g_vm.defers = reserve_mem(def_sz);
  cv_init(&g_slot_cv);

  struct { V *v; const char *s; } kws[] = {
    { &s_do, "do" }, { &s_if, "if" }, { &s_let, "let" }, { &s_fn, "fn" },
    { &s_dot, "." },
    { &s_quote, "quote" },
    { &s_and, "and" }, { &s_or, "or" }, { &s_amp, "&" }, { &s_defer, "defer" }, { &s_import, "import" },
    { &s_cons, "%cons" },
    { &s_vec, "vec" }, { &s_grow, "grow-a" }, { &s_promote, "promote" },
    { &s_green, "%green" }, { &s_guard, "%guard" },
    { &s_scope_o, "%scope-o" }, { &s_scope_c, "%scope-c" }, { &s_jump, "%jump" },
    { &s_jver, "%jver" }, { &s_if_cut, "%if-cut" },
    { &s_let_call, "%let-call" }, { &s_call, "%call" }, { &s_tail, "%tail-call" },
    { &s_again, "again" }, { &s_ret, "%ret" }, { &s_exit, "%exit" },
    { &s_p_ab, "promote-ab" }, { &s_upval, "upval" }, { &s_global, "global" },
    { &s_cons_b, "cons-b" }, { &s_vec_b, "vec-b" }, { &s_grow_b, "grow-b" },
    { &s_grow_f64, "grow-f64-a" }, { &s_grow_f64_b, "grow-f64-b" },
    { &s_clos, "clos" }, { &s_clos_b, "clos-b" },
    { &s_iadd, "%+" }, { &s_isub, "%-" }, { &s_imul, "%*" }, { &s_idiv, "%div" }, { &s_imod, "%%" },
    { &s_fadd, "%f+" }, { &s_fsub, "%f-" }, { &s_fmul, "%f*" }, { &s_fdiv, "%f/" }, { &s_idiv_f, "%i/" },
    { &s_fsqrt, "%fsqrt" }, { &s_itof, "%itof" }, { &s_ftoi, "%ftoi" },
    { &s_ilt, "%<" }, { &s_ile, "%<=" }, { &s_igt, "%>" }, { &s_ige, "%>=" },
    { &s_ieq, "%==" }, { &s_ine, "%!=" },
    { &s_flt, "%f<" }, { &s_fle, "%f<=" }, { &s_fgt, "%f>" }, { &s_fge, "%f>=" },
    { &s_feq, "%f==" }, { &s_fne, "%f!=" },
    { &s_box_flt, "%box-flt" }, { &s_box_flt_b, "%box-flt-b" }, { &s_unbox_flt, "%unbox-flt" },
    { &s_ffi, "%ffi" },
    { &s_uhead, "%head" }, { &s_utail, "%tail" },
    { &s_uempty, "%empty?" }, { &s_ufalse, "%false?" },
    { &s_ustrlen, "%str-len" }, { &s_uveclen, "%vec-len" }, { &s_uvecnth, "%vec-nth" },
    { &s_uvecnth_f64, "%vec-nth-f64" },
    { &s_utype, "%type?" },
    { &s_do_raw, "%do" }, { &s_cons_chk, "cons-chk" }, { &s_cons_chk_b, "cons-chk-b" },
    { &s_neg, "%neg" }, { &s_apply_many, "%apply-many" },
    { &s_defer_push, "%defer-push" }, { &s_defer_pop, "%defer-pop" },
    { &s_g_int, "int?" }, { &s_g_flt, "flt?" }, { &s_g_cstr, "cstr?" },
    { &s_g_ptr, "ptr?" }, { &s_g_list, "list?" }, { &s_g_vec, "vec?" },
    { &s_nth, "nth" }, { &s_get, "get" }, { &s_the, "the" }, { &s_fail, "fail" },
    { &s_type, "type" }, { &s_not, "not" },
    { &s_p_grow, "grow" }, { &s_p_sub, "-" }, { &s_actor_send, "%actor-send" }, { &s_c_fn, "c_fn" },
  };
  for (size_t i = 0; i < sizeof kws / sizeof *kws; i++) *kws[i].v = sym(kws[i].s);
  for (int i = 0; i < NPRIMS; i++) S_SYM(sym(g_prims[i].name))->prim = i;
  S_SYM(s_cons)->prim = PR_CONS;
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

#ifndef __wasm__
  if (sigsetjmp(g_overflowed, 1)) {
    fflush(stdout);
    fputs("out of stack (endless recursion, or too much data)\n", stderr);
    vm_quit();
  }
  g_has_jmpbuf = 1;
#endif

  load_source(g_prelude, sizeof g_prelude - 1, 1);
  g_actor_perm = main_actor_perm_lo;
  g_boot_vm = g_vm;
  g_boot_vm.nversions = 0; g_boot_vm.nfused = 0;
  g_boot_vm.native_bytes = 0; g_boot_vm.rare_bytes = 0;
  g_boot_vm.moved_words = 0; g_boot_vm.tidies = 0;
  g_boot_vm.buf = 0; g_boot_vm.blen = g_boot_vm.bcap = 0;
  g_boot_vm.loaded = 0; g_boot_vm.nloaded = 0;
  g_boot_vm.files = 0; g_boot_vm.nfiles = 0;

  g_vm.file = program;
  load_source(text, n, 0);
  while (g_vm.ndefers) run_closure(g_vm.defers[--g_vm.ndefers], EMPTY, 0);
  fflush(stdout);

  if (show_stats) {
    long rss_kb = 0;
#ifndef __wasm__
    struct rusage u; getrusage(RUSAGE_SELF, &u); rss_kb = u.ru_maxrss;
#endif
    uint64_t tot_mv = g_vm.moved_words + atomic_load(&g_agg_moved);
    uint64_t tot_td = g_vm.tidies      + atomic_load(&g_agg_tidies);
    unsigned tot_vr = g_vm.nversions   + (unsigned)atomic_load(&g_agg_vers);
    unsigned tot_fs = g_vm.nfused      + (unsigned)atomic_load(&g_agg_fused);
    fprintf(stderr,
      "peak memory %ld KB, moved %llu KB, loops tidied %llu times, %u versions, %s %zu bytes (cold %zu bytes), %u loops fused\n",
      rss_kb, (unsigned long long)tot_mv / 128, (unsigned long long)tot_td,
      tot_vr, g_vm.threaded ? "threaded tape" : "native code",
      g_vm.native_bytes, g_vm.rare_bytes, tot_fs);
  }
  free(text);
  return 0;
}
