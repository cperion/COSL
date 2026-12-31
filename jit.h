/* jit.h: Homoiconic Single-IR SBBV + Stitch/PE Fusion + Post-PE Regalloc
 *        + Direct 3-Category Copy-and-Patch x86-64 JIT for COSL. */
#ifndef COSL_JIT_H
#define COSL_JIT_H

#define MAX_VERSIONS         256
#define MAX_PROMOTE_VERSIONS 4096
#define MAX_INLINE_DEPTH     16
#define INIT_FUSE_FUEL       4096
#define COLD_RATIO           100
#define MAX_SCC_SIZE         8192
#define MAX_FUSED            64
#define MAX_COUNTERS         (1 << 20)
#define MAX_PIC              4096

enum { H_NONE = 0, H_REG = 1, H_SPILL = 2, H_FREG = 3, H_FSPILL = 4, H_FSTG = 5 };
typedef struct { uint8_t kind; int16_t loc; } Home;
static inline int is_fhome(Home h) { return h.kind == H_FREG || h.kind == H_FSPILL || h.kind == H_FSTG; }

/* Abstract value fact (zero-init {0} == fact_any()) */
typedef struct {
  uint8_t kind, is_const, promoted, on_b;
  uint16_t fn_id;
  int32_t vobj_id;     /* 1-based virtual aggregate id (0 = none) */
  int32_t mat_slot1;   /* 1-based dominating materialized Unit slot (0 = none) */
  int32_t unbox_slot1; /* 1-based dominating unboxed F_FLT Unit slot for a boxed F_ANY slot */
  V cval;
} Fact;

typedef struct {
  uint8_t kind, promoted, on_b;
  uint16_t fn_id, same_idx;
  V cval;
} SlotFact;

typedef struct { int16_t n; SlotFact slots[256]; } KeyFacts;  /* only slots[0 .. n) mean anything */
/* An empty key for n live slots: touches n slots, not 256 (keys are built on every call exit). */
static inline void kf_init(KeyFacts *kf, int16_t n) { kf->n = n; memset(kf->slots, 0, (size_t)n * sizeof *kf->slots); }

enum { WAY_WITHIN = 0, WAY_CALL = 1, WAY_OVER = 2, WAY_TAILED = 3 };
typedef struct { struct Version *to; uint8_t kind, ret_kind; } Way;
typedef struct PatchSite { char *code_at; void **slot_at; struct PatchSite *next; } PatchSite;

typedef struct Version {
  Fn *fn;
  int16_t point;
  KeyFacts key;
  int32_t id;
  struct Version *next;

  uint8_t compiled, opaque, hot_seen, is_loop, has_alloc;
  int16_t n_entry;
  int16_t *entry_fslots; /* Fn slot per non-elided entry */
  int32_t *entry_uslots; /* Unit slot per non-elided entry */

  Way *ways;
  int16_t nways, cap_ways;
  struct Version *instead, *for_ver, *inside;
  int16_t fused_count;

  V ast;                 /* Specialized Homoiconic ANF S-expression! */
  int32_t nslots, frame_slots;
  int16_t n_gpr_entry;
  uint8_t *is_flt;       /* 1 if PE slot holds unboxed double in XMM/fp */
  Home *homes;

  char *native, *ret_native, *stub_door, *native_end;  /* the tape is [ret_native, native_end) */
  PatchSite *sites;
  unsigned search_id, part_of;
  uint32_t kinds_walk;   /* see return_kinds_of */
  int index, low;
  uint8_t on_stack;
} Version;

enum { EX_COMPILE = 0, EX_HOT, EX_SIDE, EX_CALL, EX_RET, EX_PROMOTE, EX_ERR };
enum {
  ERR_INT = 0, ERR_DIV0, ERR_LIST, ERR_UNDEF, ERR_VEC,
  ERR_FLT, ERR_FRANGE, ERR_CSTR, ERR_PTR, ERR_INT1, ERR_FLT1  /* *1: one value failed a guard */
};
typedef struct {
  uint8_t kind, is_tail, swap_mode, err_or_arity;
  Version *ver;
  Fn *caller_fn;
  int16_t cut_point, nargs, nframes;
  int32_t line;
  uint32_t hot_hits;
  const char *who;
  Home callee_home;
  V callee_const;
  uint8_t callee_is_const;
  Home *arg_homes;
  V *arg_consts;
  uint8_t *arg_is_const; /* 1 = Red const, 2 = Green promoted const */
  struct {
    uint16_t caller_fn_id;
    int16_t ret_point, n_live;
    uint8_t swap_mode;
    Home *homes;
    V *consts;
    uint8_t *is_const;
  } *frames;
  void **ret_row;
  KeyFacts saved_kf;
  Version *callee;     /* EX_RET of a known call: the version called (see link_static_returns) */
  void *ret_row_exit;  /* ... and its own cold exit, which its row slot holds until linked */
  struct CallIC *ic;   /* a call to a function known only at run time: its inline cache */
  V site;              /* ... and the %call / %tail form, to emit a cache entry from */
  int32_t arg_kf_id;   /* ... with its arguments' static facts, callee last (g_call_kfs) */
} ExitDesc;

/* The inline cache of a call site whose function is only known at run time. The site loads the
 * closure into y and runs st_call_ic, which jumps to the entry for the closure's Fn*, or to
 * `miss`: the site's EX_CALL exit, which adds an entry for the function it finds (BBV: each
 * entry is the call compiled with its target known, built lazily the first time it is needed).
 * Layout is the stencil's: [n, miss, fn_0, to_0, fn_1, to_1, ...]. */
#define CALL_IC_WAYS 4
typedef struct CallIC { uint64_t n, miss; struct { uint64_t fn, to; } way[CALL_IC_WAYS]; } CallIC;

typedef struct { Version **vers; int16_t *nvers; void ***ret_rows; } FnJit;

#ifdef __wasm__
#define MAIN_HOT_CAP   (8 << 20)
#define MAIN_RARE_CAP  (4 << 20)
#else
#define MAIN_HOT_CAP   (48 << 20)
#define MAIN_RARE_CAP  (16 << 20)
#endif
#define ACTOR_HOT_CAP  (2 << 20)
#define ACTOR_RARE_CAP (1 << 20)
#define ACTOR_MAX_CNT  16384
#define ACTOR_MAX_FC   1024

static int32_t g_main_counters[MAX_COUNTERS];
static double  g_main_fconst[4096];

static CL_TLS FnJit   *g_fn_jit;
static CL_TLS int32_t *g_counters;
static CL_TLS int32_t  g_max_cnt;
static CL_TLS double  *g_fconst;
static CL_TLS int32_t  g_nfconst, g_max_fc;
static CL_TLS Version **g_vers;
static CL_TLS int32_t  g_cap_vers;
static CL_TLS ExitDesc *g_exits;
static CL_TLS int32_t  g_nexits, g_cap_exits;
static CL_TLS KeyFacts *g_call_kfs;
static CL_TLS int32_t  g_ncall_kfs, g_cap_call_kfs;

static void jit_thread_init(void);
/* May this thread bake addresses on the bound Vm's stacks into its (thread-lifetime) code?
 * Only if it owns them for life: main on its own stacks, or an actor thread on its slot.
 * Not a worker or an inline-run task, whose slot is reused by the next task. */
static inline int thread_owns_stacks(void) { return g_cur_actor_slot < 0 || g_cur_actor_slot == g_actor_thread_slot; }

static inline FnJit *fn_jit(const Fn *fn) {
  if (!g_fn_jit) g_fn_jit = calloc(MAX_FNS, sizeof(FnJit));
  FnJit *fj = &g_fn_jit[fn->id];
  if (!fj->vers) {
    fj->vers     = calloc((size_t)fn->ncuts, sizeof(Version *));
    fj->nvers    = calloc((size_t)fn->ncuts, sizeof(int16_t));
    fj->ret_rows = calloc((size_t)fn->ncuts, sizeof(void **));
  }
  return fj;
}

static int32_t intern_fconst(double d) {
  jit_thread_init();
  uint64_t b; memcpy(&b, &d, 8);
  for (int32_t i = 0; i < g_nfconst; i++) {
    uint64_t e; memcpy(&e, &g_fconst[i], 8);
    if (e == b) return i;
  }
  if (g_nfconst >= g_max_fc) return -1;
  g_fconst[g_nfconst] = d;
  return g_nfconst++;
}

static inline Version *ver_active(Version *v) { while (v && v->instead) v = v->instead; return v; }
static inline Fact fact_any(void) { return (Fact){ 0,0,0,0,0,0,0,0,0 }; }
static inline Fact fact_kind(uint8_t k, uint8_t on_b) {
  return (Fact){ k, 0, 0, (uint8_t)(on_b || is_unboxed_fact(k)), 0, 0, 0, 0, 0 };
}
static inline Fact fact_const(V v, uint8_t prom) {
  uint8_t k = (uint8_t)fact_of_val(v);
  return (Fact){ k, 1, prom, 1, (uint16_t)(k == F_FN ? FN_OF(v)->id : 0), 0, 0, 0, v };
}
static inline V make_const_atom(V v, int green) {
  if (green) return plist2(s_green, v);
  return wrap_const(v);
}
static inline int atom_is_const(V a, V *out_v, int *out_green) {
  if (IS_SLOT(a)) return 0;
  if (IS(a, PAIR)) {
    if (HEAD(a) == s_quote) { *out_v = SECOND(a); *out_green = 0; return 1; }
    if (HEAD(a) == s_green) { *out_v = SECOND(a); *out_green = 1; return 1; }
    return 0;
  }
  *out_v = a; *out_green = 0;
  return 1;
}

static inline int32_t new_exit(ExitDesc ed) {
  if (g_nexits == g_cap_exits) {
    g_cap_exits = g_cap_exits ? 2 * g_cap_exits : 256;
    g_exits = realloc(g_exits, (size_t)g_cap_exits * sizeof(ExitDesc));
  }
  g_exits[g_nexits] = ed;
  return g_nexits++;
}

static int32_t save_call_kf(KeyFacts kf) {
  if (g_ncall_kfs == g_cap_call_kfs) {
    g_cap_call_kfs = g_cap_call_kfs ? 2 * g_cap_call_kfs : 128;
    g_call_kfs = realloc(g_call_kfs, (size_t)g_cap_call_kfs * sizeof(KeyFacts));
  }
  g_call_kfs[g_ncall_kfs] = kf;
  return g_ncall_kfs++;
}

static void ver_add_way(Version *v, Version *to, uint8_t kind, uint8_t rk) {
  for (int16_t i = 0; i < v->nways; i++)
    if (v->ways[i].to == to && v->ways[i].kind == kind && v->ways[i].ret_kind == rk) return;
  if (v->nways == v->cap_ways) {
    v->cap_ways = v->cap_ways ? (int16_t)(2 * v->cap_ways) : 8;
    v->ways = realloc(v->ways, (size_t)v->cap_ways * sizeof(Way));
  }
  v->ways[v->nways++] = (Way){ to, kind, rk };
}

static char *emit_lazy_stub(Version *v);
static void emit_version_native(Version *v);
#if !defined(__wasm__)
static void aot_attach(Version *v);
#endif
static void ver_moved(Version *v);

static int key_eq(const KeyFacts *a, const KeyFacts *b) {
  if (a->n != b->n) return 0;
  for (int16_t i = 0; i < a->n; i++) {
    const SlotFact *x = &a->slots[i], *y = &b->slots[i];
    if (x->kind != y->kind || x->promoted != y->promoted || x->on_b != y->on_b ||
        x->fn_id != y->fn_id || x->same_idx != y->same_idx) return 0;
    if (x->promoted && x->cval != y->cval) return 0;
  }
  return 1;
}

static Version *version_for(Fn *fn, int16_t pt, const KeyFacts *req) {
  jit_thread_init();
  FnJit *fj = fn_jit(fn);
  static CL_TLS KeyFacts generic;  /* past MAX_VERSIONS: one version that assumes nothing */
  if (fj->nvers[pt] >= MAX_VERSIONS) {
    kf_init(&generic, req->n);
    for (int16_t i = 0; i < req->n; i++) {
      uint8_t keep = (pt > 0 && req->slots[i].kind == F_FLT) ? F_FLT : F_ANY;
      generic.slots[i] = (SlotFact){ keep, 0, (uint8_t)(keep == F_FLT), 0, (uint16_t)i, 0 };
    }
    req = &generic;
  }
  for (Version *v = fj->vers[pt]; v; v = v->next) if (key_eq(&v->key, req)) return v;

  Version *v = calloc(1, sizeof(Version));
  v->fn = fn; v->point = pt;
  v->key.n = req->n; memcpy(v->key.slots, req->slots, (size_t)req->n * sizeof *req->slots);
  v->id = (int32_t)(++g_ts.nversions);
  if (v->id >= g_cap_vers) {
    g_cap_vers = g_cap_vers ? 2 * g_cap_vers : 512;
    g_vers = realloc(g_vers, (size_t)g_cap_vers * sizeof(Version *));
  }
  g_vers[v->id] = v;

  const Cut *cp = &fn->cuts[pt];
  v->entry_fslots = malloc((size_t)(cp->n_live + 1) * sizeof(int16_t));
  int16_t ne = 0;
  for (int16_t i = 0; i < cp->n_live; i++) {
    if (pt > 0 && v->key.slots[i].promoted) continue;
    v->entry_fslots[ne++] = cp->live[i];
  }
  v->n_entry = ne;
  v->next = fj->vers[pt]; fj->vers[pt] = v; fj->nvers[pt]++;
  if (v->id < g_max_cnt) g_counters[v->id] = g_vm.hot_threshold;
  v->stub_door = emit_lazy_stub(v);
  return v;
}

/* ============================================================================
 * 1. Homoiconic S-Expression Partial Evaluator + Expression-Ignorant Stitcher
 * ============================================================================ */
typedef struct {
  V op;              /* s_cons / s_cons_b / s_vec / s_vec_b / s_clos / s_clos_b */
  uint16_t fn_id;
  int16_t nfields;
  int depth;         /* how many `%scope-open` were open when it was made */
  V *fields;
  Fact *ffacts;
} VObj;

typedef struct {
  int32_t nslots, cap_slots;
  Fact *uf;          /* Fact per Unit slot */
  V *ucond;          /* specialized predicate S-expr defining Unit slot (or 0) */
  VObj *vobjs;
  int32_t nvobjs, cap_vobjs;
  uint8_t has_alloc, has_backedge;
  int depth;         /* `%scope-open` now open, relative to the start of the version */
  uint8_t mat_first; /* materialize live virtuals before every `%scope-open` */
  uint8_t late_mat;  /* an outer virtual was materialized on an inner scope's stack */
} PECtx;

typedef struct {
  Fn *caller_fn;
  uint16_t callee_fid;
  int16_t ret_point, min_const_list;
  uint8_t swap_mode;
  V *caller_map;
} ActiveFrame;

typedef struct {
  int is_fusing, fuel, depth, path_len, path_cap;
  unsigned scc_id;
  Version *root_ver, *track_ver;
  ActiveFrame stack[MAX_INLINE_DEPTH];
  uint32_t *path;
} Stitch;

static inline uint32_t spath_key(int32_t vid, int d) { return ((uint32_t)vid << 5) | (uint32_t)(d & 31); }
static inline void spath_push(Stitch *S, uint32_t k) {
  if (S->path_len == S->path_cap) {
    S->path_cap = S->path_cap ? 2 * S->path_cap : 256;
    S->path = realloc(S->path, (size_t)S->path_cap * sizeof(uint32_t));
  }
  S->path[S->path_len++] = k;
}
static inline int spath_has(const Stitch *S, int32_t vid) {
  uint32_t k = spath_key(vid, S->depth);
  for (int i = 0; i < S->path_len; i++) if (S->path[i] == k) return 1;
  return 0;
}
static inline int stitch_can_inline(const Stitch *S, uint16_t fid, int na, int16_t min_cl) {
  if (!S->is_fusing || S->fuel <= 0 || S->depth >= MAX_INLINE_DEPTH || !fid) return 0;
  Fn *f = g_fns[fid];
  if (!f || f->is_opaque || f->rest || f->arity != na) return 0;
  for (int i = 0; i < S->depth; i++) {
    int same = (S->stack[i].callee_fid == fid) || (i == 0 && S->stack[i].caller_fn->id == fid);
    if (same && !(min_cl >= 0 && S->stack[i].min_const_list >= 0 && min_cl < S->stack[i].min_const_list))
      return 0;
  }
  return 1;
}

static int ast_has_live_alloc_or_call(V e) {
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return 0;
  V h = HEAD(e);
  if (h == s_fail) return 0;
  if (h == s_let) return ast_has_live_alloc_or_call(THIRD(e)) || ast_has_live_alloc_or_call(FOURTH(e));
  if (h == s_if) return ast_has_live_alloc_or_call(SECOND(e)) ||
                        ast_has_live_alloc_or_call(THIRD(e))  || ast_has_live_alloc_or_call(FOURTH(e));
  if (h == s_guard) return ast_has_live_alloc_or_call(list_at(e, 4));
  if (h == s_ffi) {
    Fn *ff = g_fns[NUM(SECOND(e))];
    return ff && ff->ffi && (ff->ffi->ret == FFI_CSTR || ff->ffi->ret == FFI_PTR);
  }
  if (IS(h, SYM) && S_SYM(h)->prim >= 0 && (g_prims[S_SYM(h)->prim].flags & PF_ALLOC)) return 1;
  return h == s_call || h == s_tail || h == s_promote || h == s_exit || h == s_jver ||
         h == s_scope_o || h == s_scope_c || h == s_p_ab ||
         h == s_cons || h == s_cons_b || h == s_cons_chk || h == s_cons_chk_b ||
         h == s_vec || h == s_vec_b || h == s_grow || h == s_grow_b || h == s_grow_f64 || h == s_grow_f64_b ||
         h == s_clos || h == s_clos_b || h == s_box_flt || h == s_box_flt_b ||
         h == s_apply_many || h == s_defer_push || h == s_host_call;
}

static int32_t pe_new_slot(PECtx *P, Fact **p_uf, Fact f) {
  int32_t s = P->nslots++;
  if (P->nslots > P->cap_slots) {
    int32_t nc = P->cap_slots ? 2 * P->cap_slots : 128;
    P->uf = realloc(P->uf, (size_t)nc * sizeof(Fact));
    P->ucond = realloc(P->ucond, (size_t)nc * sizeof(V));
    for (int32_t i = P->cap_slots; i < nc; i++) { P->uf[i] = fact_any(); P->ucond[i] = 0; }
    P->cap_slots = nc;
  }
  P->uf[s] = f; P->ucond[s] = 0;
  if (p_uf && *p_uf) {
    *p_uf = realloc(*p_uf, (size_t)P->cap_slots * sizeof(Fact));
    (*p_uf)[s] = f;
  }
  return s;
}

static int32_t pe_new_vobj(PECtx *P, V op, uint16_t fid, int16_t nf, const V *flds, const Fact *ff) {
  if (P->nvobjs == P->cap_vobjs) {
    P->cap_vobjs = P->cap_vobjs ? (2 * P->cap_vobjs) : 16;
    P->vobjs = realloc(P->vobjs, (size_t)P->cap_vobjs * sizeof(VObj));
  }
  int32_t id = P->nvobjs++;
  V *cf = nf ? malloc((size_t)nf * sizeof(V)) : 0;
  Fact *cfa = nf ? malloc((size_t)nf * sizeof(Fact)) : 0;
  if (nf) { memcpy(cf, flds, (size_t)nf * sizeof(V)); memcpy(cfa, ff, (size_t)nf * sizeof(Fact)); }
  P->vobjs[id] = (VObj){ op, fid, nf, P->depth, cf, cfa };
  return id + 1;
}

static Fact pe_atom_fact(const Fact *uf, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) return fact_const(cv, (uint8_t)gr);
  return uf[SLOT_ID(a)];
}

static inline V map_atom(const V *fmap, V a) { return IS_SLOT(a) ? fmap[SLOT_ID(a)] : a; }

/* Boxes an unboxed `F_FLT` slot onto stack `a` or `b` when crossing into a GPR `V` context */
static V pe_box(PECtx *P, Fact **p_uf, List *pre, V a, int on_b) {
  if (!IS_SLOT(a)) return a;
  Fact f = (*p_uf)[SLOT_ID(a)];
  if (f.kind != F_FLT) return a;
  if (!on_b) P->has_alloc = 1;
  int32_t bs = pe_new_slot(P, p_uf, fact_kind(F_ANY, (uint8_t)on_b));
  plist_add(pre, plist2(SLOT(bs), plist2(on_b ? s_box_flt_b : s_box_flt, a)));
  return SLOT(bs);
}

/* Extracts or guards+unboxes an `F_FLT` operand for unboxed XMM math */
static V pe_as_flt(PECtx *P, Fact **p_uf, List *pre, V a, V who, V ln, int *ok) {
  Fact f = pe_atom_fact(*p_uf, a);
  if (f.is_const) { *ok = (f.kind == F_FLT); return make_const_atom(f.cval, f.promoted); }
  if (f.kind == F_FLT) { *ok = 1; return a; }
  if (IS_SLOT(a) && f.unbox_slot1 > 0) { *ok = 1; return SLOT(f.unbox_slot1 - 1); }
  if (f.kind == F_ANY && IS_SLOT(a)) {
    V cd = P->ucond[SLOT_ID(a)];
    if (cd && IS(cd, PAIR) && HEAD(cd) == s_uvecnth) {
      int32_t ux = pe_new_slot(P, p_uf, fact_kind(F_FLT, 1));
      plist_add(pre, plist2(SLOT(ux), plist5(s_uvecnth_f64, SECOND(cd), THIRD(cd), who, ln)));
      (*p_uf)[SLOT_ID(a)].unbox_slot1 = ux + 1;
      *ok = 1;
      return SLOT(ux);
    }
    plist_add(pre, plist4(s_guard, s_g_flt, a, plist2(who, ln)));
    int32_t ux = pe_new_slot(P, p_uf, fact_kind(F_FLT, 1));
    plist_add(pre, plist2(SLOT(ux), plist2(s_unbox_flt, a)));
    (*p_uf)[SLOT_ID(a)].unbox_slot1 = ux + 1;
    *ok = 1;
    return SLOT(ux);
  }
  *ok = 0;
  return a;
}

static inline int is_flt_like(Fact f) { return f.kind == F_FLT || f.unbox_slot1 > 0; }

/* Materializes a virtual `VObj` into real `(let SLOT(ms) (cons/vec/closure ...) ...)` bindings */
static V pe_mat(PECtx *P, Fact **p_uf, List *pre, V a) {
  if (!IS_SLOT(a)) return a;
  int32_t s = SLOT_ID(a);
  Fact f = (*p_uf)[s];
  if (f.mat_slot1 > 0) return SLOT(f.mat_slot1 - 1);
  if (f.vobj_id <= 0) return a;
  int32_t vid = f.vobj_id;
  if (P->vobjs[vid - 1].depth < P->depth) P->late_mat = 1;
  int16_t nf = P->vobjs[vid - 1].nfields;
  List rhs = { EMPTY, EMPTY };
  V op = P->vobjs[vid - 1].op;
  int on_b = (op == s_cons_b || op == s_vec_b || op == s_clos_b);
  plist_add(&rhs, op);
  if (op == s_clos || op == s_clos_b)
    plist_add(&rhs, INT(P->vobjs[vid - 1].fn_id));
  for (int16_t i = 0; i < nf; i++) {
    V fld = pe_mat(P, p_uf, pre, P->vobjs[vid - 1].fields[i]);
    plist_add(&rhs, pe_box(P, p_uf, pre, fld, on_b));
  }
  if (!on_b) P->has_alloc = 1;
  Fact mf = f; mf.vobj_id = 0; mf.mat_slot1 = 0; mf.on_b = (uint8_t)on_b;
  int32_t ms = pe_new_slot(P, p_uf, mf);
  (*p_uf)[s].mat_slot1 = ms + 1;
  plist_add(pre, plist2(SLOT(ms), rhs.first));
  return SLOT(ms);
}

static V wrap_pre(const List *pre, V body) {
  int n = list_len(pre->first);
  for (int i = n - 1; i >= 0; i--) {
    V b = list_at(pre->first, i);
    if (HEAD(b) == s_guard) body = plist5(s_guard, SECOND(b), THIRD(b), FOURTH(b), body);
    else if (HEAD(b) == s_scope_o) body = plist5(s_scope_o, SECOND(b), THIRD(b), FOURTH(b), body);
    else body = plist4(s_let, HEAD(b), SECOND(b), body);
  }
  return body;
}

static Fact fact_join(Fact a, Fact b) {
  if (a.is_const && b.is_const && a.cval == b.cval) {
    Fact r = a; r.promoted = (uint8_t)(a.promoted && b.promoted);
    r.vobj_id = 0; r.mat_slot1 = 0; r.unbox_slot1 = 0; return r;
  }
  uint8_t k = (a.kind == b.kind) ? a.kind : (is_seq_fact(a.kind) && is_seq_fact(b.kind)) ? F_LIST : F_ANY;
  uint16_t fid = (k == F_FN && a.fn_id == b.fn_id) ? a.fn_id : 0;
  uint8_t on_b = (uint8_t)((a.on_b && b.on_b) || is_unboxed_fact(k));
  int32_t vid = (a.vobj_id > 0 && a.vobj_id == b.vobj_id) ? a.vobj_id : 0;
  int32_t ms1 = (a.mat_slot1 > 0 && a.mat_slot1 == b.mat_slot1) ? a.mat_slot1 : 0;
  int32_t us1 = (a.unbox_slot1 > 0 && a.unbox_slot1 == b.unbox_slot1) ? a.unbox_slot1 : 0;
  return (Fact){ k, 0, 0, on_b, fid, vid, ms1, us1, 0 };
}

static KeyFacts project_kf(const Fact *uf, const V *atoms, int16_t n) {
  KeyFacts kf; kf_init(&kf, n);
  for (int16_t i = 0; i < n; i++) {
    Fact f = pe_atom_fact(uf, atoms[i]);
    SlotFact sf = { f.kind, 0, (uint8_t)(f.on_b || is_unboxed_fact(f.kind)),
                    (uint16_t)(f.kind == F_FN ? f.fn_id : 0), (uint16_t)i, 0 };
    if (f.is_const && f.promoted) { sf.promoted = 1; sf.cval = f.cval; }
    for (int16_t j = 0; j < i; j++) {
      if (IS_SLOT(atoms[i]) && atoms[i] == atoms[j]) { sf.same_idx = (uint16_t)j; break; }
    }
    kf.slots[i] = sf;
  }
  return kf;
}

/* A %return form: the kind of value returned and, for a closure of a known function, which
 * one (a continuation is keyed on both; see static_return_key). */
static V ret_form(Fact f, V atom) {
  if (f.kind == F_FN && f.fn_id) return plist4(s_ret, INT(F_FN), atom, INT(f.fn_id));
  return plist3(s_ret, INT(f.kind), atom);
}

/* The static facts of a call's arguments, callee last: what a call site knows about any call it
 * will make, so a version keyed on them is right for all of them (see CallIC). */
static int32_t arg_facts_id(const Fact *uf, const V *args, int na, V callee) {
  V atoms[257];
  for (int i = 0; i < na; i++) atoms[i] = args[i];
  atoms[na] = callee;
  return save_call_kf(project_kf(uf, atoms, (int16_t)(na + 1)));
}

static V pe_snap_frames(const Stitch *S, PECtx *P, Fact **p_uf, List *pre) {
  if (S->depth == 0) return EMPTY;
  List fl = { EMPTY, EMPTY };
  for (int d = 0; d < S->depth; d++) {
    const ActiveFrame *af = &S->stack[d];
    const Cut *cp = &af->caller_fn->cuts[af->ret_point];
    List lv = { EMPTY, EMPTY };
    for (int16_t k = 0; k < cp->n_live; k++) {
      int16_t fs = cp->live[k];
      plist_add(&lv, (fs == cp->ret_dst) ? NIL : pe_mat(P, p_uf, pre, af->caller_map[fs]));
    }
    plist_add(&fl, plist4(INT(af->caller_fn->id), INT(af->ret_point), INT(af->swap_mode), lv.first));
  }
  return fl.first;
}

/* Folds binary integer/float/pure expression at compile time when operands are constant */
static int pe_fold_bin(V op, V a, V b, V *out) {
  int pr = IS(op, SYM) ? S_SYM(op)->prim : -1;
  if ((op == s_iadd || pr == PR_ADD) && IS_INT(a) && IS_INT(b)) { *out = (V)((uint64_t)a + (uint64_t)b - 1ULL); return 1; }
  if ((op == s_isub || pr == PR_SUB) && IS_INT(a) && IS_INT(b)) { *out = (V)((uint64_t)a - (uint64_t)b + 1ULL); return 1; }
  if ((op == s_imul || pr == PR_MUL) && IS_INT(a) && IS_INT(b)) { *out = (V)((uint64_t)((int64_t)a >> 1) * ((uint64_t)b - 1ULL) + 1ULL); return 1; }
  if ((op == s_fadd || pr == PR_ADD) && IS(a, FLT) && IS(b, FLT)) { *out = perm_flt(flt_val(a) + flt_val(b)); return 1; }
  if ((op == s_fsub || pr == PR_SUB) && IS(a, FLT) && IS(b, FLT)) { *out = perm_flt(flt_val(a) - flt_val(b)); return 1; }
  if ((op == s_fmul || pr == PR_MUL) && IS(a, FLT) && IS(b, FLT)) { *out = perm_flt(flt_val(a) * flt_val(b)); return 1; }
  if ((op == s_fdiv || pr == PR_DIV_F) && IS(a, FLT) && IS(b, FLT)) { *out = perm_flt(flt_val(a) / flt_val(b)); return 1; }
  if ((op == s_idiv_f || pr == PR_DIV_F) && IS_INT(a) && IS_INT(b)) { *out = perm_flt((double)NUM(a) / (double)NUM(b)); return 1; }
  if ((op == s_idiv || pr == PR_DIV) && IS_INT(a) && IS_INT(b) && NUM(b) != 0) {
    int64_t x = NUM(a), y = NUM(b);
    *out = INT((x == -(1LL<<62) && y == -1) ? -(1LL<<62) : (x / y - (x % y && (x < 0) != (y < 0))));
    return 1;
  }
  if ((op == s_imod || pr == PR_MOD) && IS_INT(a) && IS_INT(b) && NUM(b) != 0) {
    int64_t x = NUM(a), y = NUM(b), r = x % y; if (r && (r < 0) != (y < 0)) r += y; *out = INT(r); return 1;
  }
  if ((pr == PR_LT || op == s_ilt) && IS_INT(a) && IS_INT(b))  { *out = BOOL(NUM(a) <  NUM(b)); return 1; }
  if ((pr == PR_LE || op == s_ile) && IS_INT(a) && IS_INT(b))  { *out = BOOL(NUM(a) <= NUM(b)); return 1; }
  if ((pr == PR_GT || op == s_igt) && IS_INT(a) && IS_INT(b))  { *out = BOOL(NUM(a) >  NUM(b)); return 1; }
  if ((pr == PR_GE || op == s_ige) && IS_INT(a) && IS_INT(b))  { *out = BOOL(NUM(a) >= NUM(b)); return 1; }
  if ((pr == PR_LT || op == s_flt) && IS(a, FLT) && IS(b, FLT)){ *out = BOOL(flt_val(a) <  flt_val(b)); return 1; }
  if ((pr == PR_LE || op == s_fle) && IS(a, FLT) && IS(b, FLT)){ *out = BOOL(flt_val(a) <= flt_val(b)); return 1; }
  if ((pr == PR_GT || op == s_fgt) && IS(a, FLT) && IS(b, FLT)){ *out = BOOL(flt_val(a) >  flt_val(b)); return 1; }
  if ((pr == PR_GE || op == s_fge) && IS(a, FLT) && IS(b, FLT)){ *out = BOOL(flt_val(a) >= flt_val(b)); return 1; }
  if (pr == PR_EQ || op == s_ieq || op == s_feq) { *out = BOOL(equal_val(a, b)); return 1; }
  if (pr == PR_NE || op == s_ine || op == s_fne) { *out = BOOL(!equal_val(a, b)); return 1; }
  return 0;
}

static V pe_make_vobj(PECtx *P, Fact **p_uf, Fact *out_f, uint8_t fk, V op, int on_b,
                      uint16_t fid, int16_t nf, const V *flds, const Fact *ffs) {
  int32_t vid = pe_new_vobj(P, op, fid, nf, flds, ffs);
  Fact vf = { fk, 0, 0, (uint8_t)on_b, fid, vid, 0, 0, 0 };
  *out_f = vf;
  return SLOT(pe_new_slot(P, p_uf, vf));
}

/* Guards that `m` has kind `want_k`; returns the operand to use from here on. After a passing guard
 * the slot's fact narrows to `want_k`. An unboxed float (F_FLT lives in an XMM register) is boxed
 * first, so the check sees the real value and the narrowed slot really is a tagged word. */
static V pe_guard(PECtx *P, Fact **p_uf, List *pre, V m, Fact f, uint8_t want_k, V gsym, V who) {
  if (f.kind == want_k || (want_k == F_LIST && is_seq_fact(f.kind))) return m;
  if (f.kind == F_FLT) m = pe_box(P, p_uf, pre, m, f.on_b);
  plist_add(pre, plist4(s_guard, gsym, m, who));
  if (IS_SLOT(m)) (*p_uf)[SLOT_ID(m)] = fact_kind(want_k, (uint8_t)(f.on_b || is_imm_fact(want_k)));
  return m;
}

static V pe_term(PECtx *P, Stitch *S, Fn *fn, V e, V *fmap, Fact **p_uf,
                 int remap_ba, int inl_mode, Fact *out_f, int *out_ret);

/* Evaluates an ANF `rhs` under PE, appending materialized prerequisites to `pre` */
static V pe_rhs(PECtx *P, Stitch *S, Fn *fn, V rhs, V *fmap, Fact **p_uf,
                int remap_ba, List *pre, Fact *out_f, V *out_cond) {
  *out_cond = 0;
  if (!IS(rhs, PAIR) || HEAD(rhs) == s_quote || HEAD(rhs) == s_green) {
    V a = map_atom(fmap, rhs);
    *out_f = pe_atom_fact(*p_uf, a);
    return a;
  }
  V h = HEAD(rhs);

  if (h == s_if || h == s_let) {
    int r1 = 0;
    V sub = pe_term(P, S, fn, rhs, fmap, p_uf, remap_ba, 1, out_f, &r1);
    return sub;
  }
  if (h == s_scope_c) {
    int sw = (int)NUM(SECOND(rhs));
    V res = pe_mat(P, p_uf, pre, map_atom(fmap, THIRD(rhs)));
    V s1 = map_atom(fmap, FOURTH(rhs));
    V s2 = sw ? map_atom(fmap, SLOT((int)NUM(list_at(rhs, 4)))) : INT(-1);
    *out_f = pe_atom_fact(*p_uf, res);
    if (sw && !out_f->is_const && !is_unboxed_fact(out_f->kind)) out_f->on_b = 0; /* its `b` is our `a` again */
    P->depth--;
    return plist5(s_scope_c, INT(sw), res, s1, s2);
  }
  if (h == s_p_ab) {
    V a = map_atom(fmap, SECOND(rhs));
    Fact fa = pe_atom_fact(*p_uf, a);
    if (remap_ba || fa.is_const || fa.on_b || is_unboxed_fact(fa.kind)) { *out_f = fa; return a; }
    V ma = pe_mat(P, p_uf, pre, a);
    Fact rf = pe_atom_fact(*p_uf, ma); rf.on_b = 1; rf.vobj_id = 0;
    *out_f = rf;
    return plist2(s_p_ab, ma);
  }
  if (h == s_upval) {
    V cl = map_atom(fmap, SECOND(rhs));
    int64_t idx = NUM(THIRD(rhs));
    Fact fc = pe_atom_fact(*p_uf, cl);
    if (fc.vobj_id > 0 && (P->vobjs[fc.vobj_id - 1].op == s_clos || P->vobjs[fc.vobj_id - 1].op == s_clos_b)) {
      *out_f = P->vobjs[fc.vobj_id - 1].ffacts[idx];
      return P->vobjs[fc.vobj_id - 1].fields[idx];
    }
    if (fc.is_const && IS(fc.cval, FN) && (int)idx < FN_OF(fc.cval)->ncaps) {
      V uv = UPVAL(fc.cval, (size_t)idx);
      *out_f = fact_const(uv, 0);
      return make_const_atom(uv, 0);
    }
    V mcl = pe_mat(P, p_uf, pre, cl);
    uint16_t mfid = (fc.fn_id && g_fns[fc.fn_id]->env_fn_ids && (int)idx < g_fns[fc.fn_id]->n_fields)
                  ? g_fns[fc.fn_id]->env_fn_ids[idx] : 0;
    *out_f = mfid ? (Fact){ F_FN, 0, 0, fc.on_b, mfid, 0, 0, 0, 0 } : fact_any();
    return plist3(s_upval, mcl, INT(idx));
  }
  if (h == s_global) {
    Cell *c = (Cell *)(uintptr_t)NUM(SECOND(rhs));
    if (c->value && !c->macro) { *out_f = fact_const(c->value, 0); return make_const_atom(c->value, 0); }
    *out_f = fact_any();
    return rhs;
  }

  /* Virtualized Constructors: `cons`, `cons-check`, `vec`, `closure` -> pure compile-time `VObj`! */
  if (h == s_cons || h == s_cons_b || h == s_cons_chk || h == s_cons_chk_b) {
    V a1 = map_atom(fmap, SECOND(rhs)), a2 = map_atom(fmap, THIRD(rhs));
    Fact f2 = pe_atom_fact(*p_uf, a2);
    if ((h == s_cons_chk || h == s_cons_chk_b) && !is_seq_fact(f2.kind)) {
      V m2 = pe_mat(P, p_uf, pre, a2);
      m2 = pe_guard(P, p_uf, pre, m2, f2, F_LIST, s_g_list, FOURTH(rhs));
      a2 = m2; f2 = pe_atom_fact(*p_uf, a2);
    }
    int on_b = (!remap_ba) && (h == s_cons_b || h == s_cons_chk_b);
    V flds[2] = { a1, a2 }; Fact ffs[2] = { pe_atom_fact(*p_uf, a1), f2 };
    return pe_make_vobj(P, p_uf, out_f, F_FULL, on_b ? s_cons_b : s_cons, on_b, 0, 2, flds, ffs);
  }
  if (h == s_vec || h == s_vec_b) {
    int nf = list_len(rhs) - 1, on_b = (!remap_ba) && (h == s_vec_b);
    if (nf == 0) { *out_f = fact_const(EMPTY_VEC, 0); return EMPTY_VEC; }
    V flds[256]; Fact ffs[256]; int i = 0;
    for (V l = TAIL(rhs); l != EMPTY; l = TAIL(l), i++) {
      flds[i] = map_atom(fmap, HEAD(l)); ffs[i] = pe_atom_fact(*p_uf, flds[i]);
    }
    return pe_make_vobj(P, p_uf, out_f, F_VEC, on_b ? s_vec_b : s_vec, on_b, 0, (int16_t)nf, flds, ffs);
  }
  if (h == s_grow || h == s_grow_b) {
    V a1 = map_atom(fmap, SECOND(rhs)), a2 = map_atom(fmap, THIRD(rhs)), ln = FOURTH(rhs);
    Fact f1 = pe_atom_fact(*p_uf, a1), f2 = pe_atom_fact(*p_uf, a2);
    int on_b = (!remap_ba) && (h == s_grow_b);
    if (f1.vobj_id > 0 && (P->vobjs[f1.vobj_id - 1].op == s_vec || P->vobjs[f1.vobj_id - 1].op == s_vec_b) &&
        P->vobjs[f1.vobj_id - 1].nfields < 64) {
      int16_t nf = P->vobjs[f1.vobj_id - 1].nfields;
      V flds[65]; Fact ffs[65];
      memcpy(flds, P->vobjs[f1.vobj_id - 1].fields, (size_t)nf * sizeof(V));
      memcpy(ffs,  P->vobjs[f1.vobj_id - 1].ffacts, (size_t)nf * sizeof(Fact));
      flds[nf] = a2; ffs[nf] = f2;
      return pe_make_vobj(P, p_uf, out_f, F_VEC, on_b ? s_vec_b : s_vec, on_b, 0, (int16_t)(nf + 1), flds, ffs);
    }
    V m1 = pe_mat(P, p_uf, pre, a1);
    m1 = pe_guard(P, p_uf, pre, m1, f1, F_VEC, s_g_vec, plist2(s_p_grow, ln));
    if (!on_b) P->has_alloc = 1;
    if (is_flt_like(f2)) {
      int ok2 = 0;
      V u2 = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, a2), s_p_grow, ln, &ok2);
      if (ok2) { *out_f = fact_kind(F_VEC, (uint8_t)on_b); return plist4(on_b ? s_grow_f64_b : s_grow_f64, m1, u2, ln); }
    }
    V m2 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, a2), on_b);
    *out_f = fact_kind(F_VEC, (uint8_t)on_b);
    return plist4(on_b ? s_grow_b : s_grow, m1, m2, ln);
  }
  if (h == s_clos || h == s_clos_b) {
    uint16_t fid = (uint16_t)NUM(SECOND(rhs));
    int nf = list_len(rhs) - 2, on_b = (!remap_ba) && (h == s_clos_b);
    V flds[256]; Fact ffs[256]; int i = 0;
    for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l), i++) {
      flds[i] = map_atom(fmap, HEAD(l)); ffs[i] = pe_atom_fact(*p_uf, flds[i]);
    }
    return pe_make_vobj(P, p_uf, out_f, F_FN, on_b ? s_clos_b : s_clos, on_b, fid, (int16_t)nf, flds, ffs);
  }

  if (h == s_defer_push) {
    V m = pe_mat(P, p_uf, pre, map_atom(fmap, SECOND(rhs)));
    *out_f = fact_kind(F_NIL, 1);
    return plist2(h, m);
  }
  if (h == s_defer_pop) { *out_f = fact_kind(F_NIL, 1); return rhs; }
  if (h == s_ffi) {
    Fn *cfn = g_fns[NUM(SECOND(rhs))];
    const FfiSig *sig = cfn->ffi;
    V who = cfn->name ? cfn->name : s_c_fn, ln = INT(fn->line);
    List out = { EMPTY, EMPTY };
    plist_add(&out, s_ffi); plist_add(&out, SECOND(rhs));
    int i = 0;
    for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l), i++) {
      V a = map_atom(fmap, HEAD(l));
      Fact fa = pe_atom_fact(*p_uf, a);
      uint8_t at = sig->args[i];
      if (at == FFI_F64) {
        int ok = 0;
        V u = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, a), who, ln, &ok);
        if (!ok) {
          V mb = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, a), 0);
          plist_add(pre, plist4(s_guard, s_g_flt, mb, plist2(who, ln)));
          int32_t ux = pe_new_slot(P, p_uf, fact_kind(F_FLT, 1));
          plist_add(pre, plist2(SLOT(ux), plist2(s_unbox_flt, mb)));
          u = SLOT(ux);
        }
        plist_add(&out, u);
      } else {
        V m = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, a), 0);
        if (at == FFI_I32 || at == FFI_I64) m = pe_guard(P, p_uf, pre, m, fa, F_INT, s_g_int, plist2(who, ln));
        else if (at == FFI_CSTR && fa.kind != F_STR && fa.kind != F_NIL)
          plist_add(pre, plist4(s_guard, s_g_cstr, m, plist2(who, ln)));
        else if (at == FFI_PTR && fa.kind != F_NIL)
          plist_add(pre, plist4(s_guard, s_g_ptr, m, plist2(who, ln)));
        plist_add(&out, m);
      }
    }
    if (sig->ret == FFI_CSTR || sig->ret == FFI_PTR) P->has_alloc = 1;
    *out_f = sig->ret == FFI_F64 ? fact_kind(F_FLT, 1)
           : (sig->ret == FFI_I32 || sig->ret == FFI_I64) ? fact_kind(F_INT, 1)
           : sig->ret == FFI_VOID ? fact_kind(F_NIL, 1) : fact_any();
    return out.first;
  }
  if (h == s_apply_many) {
    V m = pe_mat(P, p_uf, pre, map_atom(fmap, THIRD(rhs)));
    *out_f = fact_any();
    return plist4(h, SECOND(rhs), m, FOURTH(rhs));
  }
  if (h == s_host_call) {
    V m = pe_mat(P, p_uf, pre, map_atom(fmap, THIRD(rhs)));
    P->has_alloc = 1;
    *out_f = fact_any();
    return plist3(h, SECOND(rhs), m);
  }

  /* Arithmetic `(op a b line)` */
  int pr = S_SYM(h)->prim;
  if (pr >= 0 && g_prims[pr].kind == P_FOLD) {
    V a1 = map_atom(fmap, SECOND(rhs)), a2 = map_atom(fmap, THIRD(rhs)), ln = FOURTH(rhs);
    Fact f1 = pe_atom_fact(*p_uf, a1), f2 = pe_atom_fact(*p_uf, a2);
    V folded;
    if (f1.is_const && f2.is_const && pe_fold_bin(h, f1.cval, f2.cval, &folded)) {
      uint8_t gr = (uint8_t)(f1.promoted || f2.promoted);
      *out_f = fact_const(folded, gr);
      return make_const_atom(folded, gr);
    }
    V m1 = pe_mat(P, p_uf, pre, a1), m2 = pe_mat(P, p_uf, pre, a2);
    if (f1.is_const) m1 = make_const_atom(f1.cval, f1.promoted);
    if (f2.is_const) m2 = make_const_atom(f2.cval, f2.promoted);

    if (pr == PR_MOD) {
      m1 = pe_guard(P, p_uf, pre, m1, f1, F_INT, s_g_int, plist2(h, ln));
      m2 = pe_guard(P, p_uf, pre, m2, f2, F_INT, s_g_int, plist2(h, ln));
      *out_f = fact_kind(F_INT, 1);
      return plist4(s_imod, m1, m2, ln);
    }

    int want_flt = (is_flt_like(f1) && (is_flt_like(f2) || f2.kind == F_ANY))
                || (is_flt_like(f2) && (is_flt_like(f1) || f1.kind == F_ANY));
    int want_int = (f1.kind == F_INT && (f2.kind == F_INT || f2.kind == F_ANY))
                || (f2.kind == F_INT && (f1.kind == F_INT || f1.kind == F_ANY));
    if (want_flt) {
      int ok1 = 0, ok2 = 0;
      V u1 = pe_as_flt(P, p_uf, pre, m1, h, ln, &ok1);
      V u2 = pe_as_flt(P, p_uf, pre, m2, h, ln, &ok2);
      if (ok1 && ok2) {
        V uop = (pr == PR_ADD) ? s_fadd : (pr == PR_SUB) ? s_fsub : (pr == PR_MUL) ? s_fmul : s_fdiv;
        *out_f = fact_kind(F_FLT, 1);
        return plist4(uop, u1, u2, ln);
      }
    }
    if (want_int) {
      m1 = pe_guard(P, p_uf, pre, m1, f1, F_INT, s_g_int, plist2(h, ln));
      m2 = pe_guard(P, p_uf, pre, m2, f2, F_INT, s_g_int, plist2(h, ln));
      if (pr == PR_DIV_F) { *out_f = fact_kind(F_FLT, 1); return plist4(s_idiv_f, m1, m2, ln); }
      V uop = (pr == PR_ADD) ? s_iadd : (pr == PR_SUB) ? s_isub : s_imul;
      *out_f = fact_kind(F_INT, 1);
      return plist4(uop, m1, m2, ln);
    }
    /* Both F_ANY: inline fast path (unboxed `F_FLT` for `/`, inline `Int` check + `rt_prim` fallback for `+ - *`) */
    if (f1.kind == F_ANY && f2.kind == F_ANY) {
      V fb = plist4(h, ln, m1, m2);
      if (pr == PR_DIV_F) {
        int32_t u1 = pe_new_slot(P, p_uf, fact_kind(F_FLT, 1));
        int32_t u2 = pe_new_slot(P, p_uf, fact_kind(F_FLT, 1));
        V int_br = plist5(s_guard, s_g_int, m2, plist2(h, ln), plist4(s_idiv_f, m1, m2, ln));
        V flt_br = plist5(s_guard, s_g_flt, m1, plist2(h, ln),
                   plist5(s_guard, s_g_flt, m2, plist2(h, ln),
                   plist4(s_let, SLOT(u1), plist2(s_unbox_flt, m1),
                   plist4(s_let, SLOT(u2), plist2(s_unbox_flt, m2),
                   plist4(s_fdiv, SLOT(u1), SLOT(u2), ln)))));
        *out_f = fact_kind(F_FLT, 1);
        return plist4(s_if, plist3(s_utype, m1, INT(F_INT)), int_br, flt_br);
      }
      V iop = (pr == PR_ADD) ? s_iadd : (pr == PR_SUB) ? s_isub : s_imul;
      V int_br = plist4(s_if, plist3(s_utype, m2, INT(F_INT)), plist4(iop, m1, m2, ln), fb);
      P->has_alloc = 1;
      *out_f = fact_any();
      return plist4(s_if, plist3(s_utype, m1, INT(F_INT)), int_br, fb);
    }
    /* Static type mismatch: `rt_prim` reports a clean error */
    V b1 = pe_box(P, p_uf, pre, m1, 0), b2 = pe_box(P, p_uf, pre, m2, 0);
    P->has_alloc = 1;
    *out_f = fact_any();
    return plist4(h, ln, b1, b2);
  }

  /* Surface plain / variadic primitives `(op line a1 a2 ...)` */
  V ln = SECOND(rhs);
  int na = list_len(rhs) - 2;
  V args[256]; Fact afs[256];
  int ai = 0;
  for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l), ai++) {
    args[ai] = map_atom(fmap, HEAD(l)); afs[ai] = pe_atom_fact(*p_uf, args[ai]);
  }

  if (h == s_neg) {
    if (afs[0].is_const) {
      if (IS_INT(afs[0].cval)) {
        V c = (V)(2ULL - (uint64_t)afs[0].cval); *out_f = fact_const(c, afs[0].promoted); return make_const_atom(c, afs[0].promoted);
      }
      if (IS(afs[0].cval, FLT)) {
        V c = perm_flt(-flt_val(afs[0].cval)); *out_f = fact_const(c, afs[0].promoted); return make_const_atom(c, afs[0].promoted);
      }
    }
    if (afs[0].kind == F_INT) { *out_f = fact_kind(F_INT, 1); return plist4(s_isub, INT(0), pe_mat(P, p_uf, pre, args[0]), ln); }
    if (is_flt_like(afs[0])) {
      int ok = 0; V u0 = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), s_p_sub, ln, &ok);
      if (ok) { *out_f = fact_kind(F_FLT, 1); return plist4(s_fsub, perm_flt(0.0), u0, ln); }
    }
    V m0 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), 0);
    P->has_alloc = 1; *out_f = fact_any(); return plist3(h, ln, m0);
  }

  switch (pr) {
    case PR_DIV: {
      V folded;
      if (afs[0].is_const && afs[1].is_const && pe_fold_bin(h, afs[0].cval, afs[1].cval, &folded)) {
        uint8_t gr = (uint8_t)(afs[0].promoted || afs[1].promoted);
        *out_f = fact_const(folded, gr);
        return make_const_atom(folded, gr);
      }
      V m0 = afs[0].is_const ? make_const_atom(afs[0].cval, afs[0].promoted) : pe_mat(P, p_uf, pre, args[0]);
      V m1 = afs[1].is_const ? make_const_atom(afs[1].cval, afs[1].promoted) : pe_mat(P, p_uf, pre, args[1]);
      m0 = pe_guard(P, p_uf, pre, m0, afs[0], F_INT, s_g_int, plist2(h, ln));
      m1 = pe_guard(P, p_uf, pre, m1, afs[1], F_INT, s_g_int, plist2(h, ln));
      *out_f = fact_kind(F_INT, 1);
      return plist4(s_idiv, m0, m1, ln);
    }
    case PR_FLOAT: {
      if (afs[0].is_const) {
        if (IS(afs[0].cval, FLT)) { *out_f = afs[0]; return make_const_atom(afs[0].cval, afs[0].promoted); }
        if (IS_INT(afs[0].cval)) {
          V c = perm_flt((double)NUM(afs[0].cval));
          *out_f = fact_const(c, afs[0].promoted); return make_const_atom(c, afs[0].promoted);
        }
      }
      if (is_flt_like(afs[0])) {
        int ok = 0; V u0 = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), h, ln, &ok);
        if (ok) { *out_f = fact_kind(F_FLT, 1); return u0; }
      }
      if (afs[0].kind == F_INT) {
        *out_f = fact_kind(F_FLT, 1);
        return plist2(s_itof, pe_mat(P, p_uf, pre, args[0]));
      }
      V m0 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), 0);
      P->has_alloc = 1;
      int32_t bs = pe_new_slot(P, p_uf, fact_any());
      plist_add(pre, plist2(SLOT(bs), plist3(h, ln, m0)));
      *out_f = fact_kind(F_FLT, 1);
      return plist2(s_unbox_flt, SLOT(bs));
    }
    case PR_INT: {
      if (afs[0].is_const) {
        if (IS_INT(afs[0].cval)) { *out_f = afs[0]; return make_const_atom(afs[0].cval, afs[0].promoted); }
        if (IS(afs[0].cval, FLT) && flt_fits_i63(flt_val(afs[0].cval))) {
          V c = INT((int64_t)flt_val(afs[0].cval));
          *out_f = fact_const(c, afs[0].promoted); return make_const_atom(c, afs[0].promoted);
        }
      }
      if (afs[0].kind == F_INT) { *out_f = fact_kind(F_INT, 1); return args[0]; }
      if (is_flt_like(afs[0])) {
        int ok = 0; V u0 = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), h, ln, &ok);
        if (ok) { *out_f = fact_kind(F_INT, 1); return plist3(s_ftoi, u0, ln); }
      }
      V m0 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), 0);
      *out_f = fact_kind(F_INT, 1);
      return plist3(h, ln, m0);
    }
    case PR_SQRT: {
      if (afs[0].is_const && IS(afs[0].cval, FLT)) {
        V c = perm_flt(cl_sqrt(flt_val(afs[0].cval)));
        *out_f = fact_const(c, afs[0].promoted); return make_const_atom(c, afs[0].promoted);
      }
      if (is_flt_like(afs[0]) || afs[0].kind == F_ANY) {
        int ok = 0; V u0 = pe_as_flt(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), h, ln, &ok);
        if (ok) { *out_f = fact_kind(F_FLT, 1); return plist2(s_fsqrt, u0); }
      }
      V m0 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), 0);
      P->has_alloc = 1; *out_f = fact_any(); return plist3(h, ln, m0);
    }
    case PR_HEAD: case PR_TAIL: {
      int is_h = (pr == PR_HEAD);
      if (afs[0].vobj_id > 0) {
        VObj *vo = &P->vobjs[afs[0].vobj_id - 1];
        if (vo->op == s_cons || vo->op == s_cons_b) {
          *out_f = vo->ffacts[!is_h];
          return vo->fields[!is_h];
        }
        if (vo->op == s_vec || vo->op == s_vec_b) {
          if (is_h) {
            if (vo->nfields > 0) { *out_f = vo->ffacts[0]; return vo->fields[0]; }
            *out_f = fact_const(NIL, 0); return NIL;
          }
          if (vo->nfields <= 1) { *out_f = fact_const(EMPTY_VEC, 0); return EMPTY_VEC; }
          int on_b = (!remap_ba) && (vo->op == s_vec_b);
          int16_t vnf = (int16_t)(vo->nfields - 1);
          const V *vflds = vo->fields + 1;
          const Fact *vffs = vo->ffacts + 1;
          return pe_make_vobj(P, p_uf, out_f, F_VEC, on_b ? s_vec_b : s_vec, on_b, 0, vnf, vflds, vffs);
        }
      }
      if (afs[0].is_const && IS(afs[0].cval, PAIR)) {
        V c = is_h ? HEAD(afs[0].cval) : TAIL(afs[0].cval);
        *out_f = fact_const(c, afs[0].promoted);
        return make_const_atom(c, afs[0].promoted);
      }
      if (afs[0].is_const && IS_VEC(afs[0].cval)) {
        if (is_h) {
          V c = NIL;
          if (VEC_LEN(afs[0].cval) > 0) {
            if (vec_sub(afs[0].cval) == VEC_F64) {
              double d; memcpy(&d, VEC_PTR(afs[0].cval) + 1, 8); c = perm_flt(d);
            } else c = vec_read_elem(afs[0].cval, 0);
          }
          *out_f = fact_const(c, 0);
          return make_const_atom(c, 0);
        }
        if (VEC_LEN(afs[0].cval) <= 1) {
          V c = EMPTY_VEC_SUB(vec_sub(afs[0].cval));
          *out_f = fact_const(c, 0);
          return c;
        }
      }
      if (afs[0].kind == F_NONE) {
        V c = is_h ? NIL : EMPTY; *out_f = fact_const(c, 0); return c;
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      if (afs[0].kind == F_FULL) {
        *out_f = is_h ? fact_any() : fact_kind(F_LIST, afs[0].on_b);
        return plist2(is_h ? s_uhead : s_utail, m0);
      }
      if (afs[0].kind == F_LIST) {
        *out_f = is_h ? fact_any() : fact_kind(F_LIST, afs[0].on_b);
        return plist4(s_if, plist2(s_uempty, m0), is_h ? NIL : EMPTY, plist2(is_h ? s_uhead : s_utail, m0));
      }
      if (afs[0].kind == F_VEC) {
        if (is_h) { *out_f = fact_any(); return *out_cond = plist3(s_uvecnth, m0, INT(1)); }
        P->has_alloc = 1; *out_f = fact_kind(F_VEC, 0); return plist3(h, ln, m0);
      }
      P->has_alloc = 1;
      *out_f = fact_any();
      return plist3(h, ln, m0);
    }
    case PR_EMPTY_P: {
      if (afs[0].kind == F_FULL || afs[0].kind == F_NONE) {
        V c = BOOL(afs[0].kind == F_NONE); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].vobj_id > 0 && (P->vobjs[afs[0].vobj_id - 1].op == s_vec || P->vobjs[afs[0].vobj_id - 1].op == s_vec_b)) {
        V c = BOOL(P->vobjs[afs[0].vobj_id - 1].nfields == 0); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].is_const && IS_VEC(afs[0].cval)) {
        V c = BOOL(VEC_LEN(afs[0].cval) == 0); *out_f = fact_const(c, 0); return c;
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      if (afs[0].kind == F_LIST) {
        *out_f = fact_kind(F_BOOL, 1);
        return *out_cond = plist2(s_uempty, m0);
      }
      if (afs[0].kind == F_VEC) {
        int32_t ls = pe_new_slot(P, p_uf, fact_kind(F_INT, 1));
        plist_add(pre, plist2(SLOT(ls), plist2(s_uveclen, m0)));
        *out_f = fact_kind(F_BOOL, 1);
        return *out_cond = plist3(s_ieq, SLOT(ls), INT(0));
      }
      *out_f = fact_kind(F_BOOL, 1);
      return plist3(h, ln, m0);
    }
    case PR_LEN: {
      if (afs[0].kind == F_NONE) { *out_f = fact_const(INT(0), 0); return INT(0); }
      if (afs[0].vobj_id > 0 && (P->vobjs[afs[0].vobj_id - 1].op == s_vec || P->vobjs[afs[0].vobj_id - 1].op == s_vec_b)) {
        V c = INT(P->vobjs[afs[0].vobj_id - 1].nfields); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].is_const && IS_VEC(afs[0].cval)) {
        V c = INT((int64_t)VEC_LEN(afs[0].cval)); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].is_const && IS(afs[0].cval, STR)) {
        V c = INT((int64_t)LEN(afs[0].cval)); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].is_const && is_list(afs[0].cval)) {
        V c = INT(list_len(afs[0].cval)); *out_f = fact_const(c, 0); return c;
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      *out_f = fact_kind(F_INT, 1);
      if (afs[0].kind == F_VEC) return plist2(s_uveclen, m0);
      if (afs[0].kind == F_STR) return plist2(s_ustrlen, m0);
      return plist3(h, ln, m0);
    }
    case PR_NTH: {
      if (afs[0].kind == F_FN || (afs[1].is_const && IS(afs[1].cval, SYM))) goto namespace_field;  /* o[name] */
      if (afs[0].vobj_id > 0 && afs[1].is_const && IS_INT(afs[1].cval)) {
        VObj *vo = &P->vobjs[afs[0].vobj_id - 1];
        if (vo->op == s_vec || vo->op == s_vec_b) {
          int64_t vi = NUM(afs[1].cval) - 1;
          if (vi >= 0 && vi < vo->nfields) { *out_f = vo->ffacts[vi]; return vo->fields[vi]; }
          *out_f = fact_const(NIL, 0); return NIL;
        }
        if ((vo->op == s_cons || vo->op == s_cons_b) && NUM(afs[1].cval) == 1) {
          *out_f = vo->ffacts[0]; return vo->fields[0];
        }
      }
      if (afs[0].is_const && IS_VEC(afs[0].cval) && afs[1].is_const && IS_INT(afs[1].cval)) {
        int64_t vi = NUM(afs[1].cval) - 1;
        V c = NIL;
        if (vi >= 0 && (size_t)vi < VEC_LEN(afs[0].cval)) {
          if (vec_sub(afs[0].cval) == VEC_F64) {
            double d; memcpy(&d, VEC_PTR(afs[0].cval) + 1 + (size_t)vi, 8); c = perm_flt(d);
          } else c = vec_read_elem(afs[0].cval, (size_t)vi);
        }
        *out_f = fact_const(c, 0); return make_const_atom(c, 0);
      }
      if (afs[0].is_const && is_list(afs[0].cval) && afs[1].is_const && IS_INT(afs[1].cval)) {
        int64_t i = NUM(afs[1].cval);
        V l = afs[0].cval; while (i > 0 && l != EMPTY && --i > 0) l = TAIL(l);
        V c = (NUM(afs[1].cval) >= 1 && l != EMPTY) ? HEAD(l) : NIL;
        *out_f = fact_const(c, 0); return make_const_atom(c, 0);
      }
      if (afs[0].is_const && IS(afs[0].cval, STR) && afs[1].is_const && IS_INT(afs[1].cval)) {
        int64_t i = NUM(afs[1].cval);
        V c = (i >= 1 && (size_t)i <= LEN(afs[0].cval)) ? INT((int64_t)(unsigned char)TEXT(afs[0].cval)[i - 1]) : NIL;
        *out_f = fact_const(c, 0); return make_const_atom(c, 0);
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]), m1 = pe_mat(P, p_uf, pre, args[1]);
      if (afs[1].is_const) m1 = make_const_atom(afs[1].cval, afs[1].promoted);
      *out_f = fact_any();
      if (afs[0].kind == F_VEC || afs[0].kind == F_STR) {  /* a known sequence: an integer position */
        m1 = pe_guard(P, p_uf, pre, m1, afs[1], F_INT, s_g_int, plist2(h, ln));
        return *out_cond = plist3(afs[0].kind == F_VEC ? s_uvecnth : s_ustrnth, m0, m1);
      }
      P->has_alloc = 1;  /* anything else: the runtime decides (a list position, or a namespace name) */
      return plist4(h, ln, m0, m1);
    }
    case PR_APPEND: {
      V m0 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[0]), 0);
      V m1 = pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[1]), 0);
      P->has_alloc = 1;
      *out_f = is_seq_fact(afs[0].kind) ? fact_kind(F_LIST, 0)
             : (afs[0].kind == F_VEC)   ? fact_kind(F_VEC, 0) : fact_any();
      return plist4(h, ln, m0, m1);
    }
    case PR_GET:
    namespace_field: {
      if (afs[1].is_const && IS(afs[1].cval, SYM)) {
        V ksym = afs[1].cval;
        if (afs[0].vobj_id > 0) {
          VObj *vo = &P->vobjs[afs[0].vobj_id - 1];
          if (vo->op == s_clos || vo->op == s_clos_b) {
            Fn *ofn = g_fns[vo->fn_id];
            for (int i = ofn->n_fields - 1; i >= 0; i--) if (ofn->env_names[i] == ksym) {
              *out_f = vo->ffacts[i];
              return vo->fields[i];
            }
          }
        }
        if (afs[0].is_const && IS(afs[0].cval, FN)) {
          Fn *ofn = FN_OF(afs[0].cval);
          for (int i = ofn->n_fields - 1; i >= 0; i--) if (ofn->env_names[i] == ksym) {
            V fv = UPVAL(afs[0].cval, (size_t)i);
            *out_f = fact_const(fv, 0);
            return make_const_atom(fv, 0);
          }
        }
        if (afs[0].kind == F_FN && afs[0].fn_id) {
          Fn *ofn = g_fns[afs[0].fn_id];
          for (int i = ofn->n_fields - 1; i >= 0; i--) if (ofn->env_names[i] == ksym) {
            V m0 = pe_mat(P, p_uf, pre, args[0]);
            uint16_t mfid = ofn->env_fn_ids ? ofn->env_fn_ids[i] : 0;
            *out_f = mfid ? (Fact){ F_FN, 0, 0, afs[0].on_b, mfid, 0, 0, 0, 0 } : fact_any();
            return plist3(s_upval, m0, INT(i));
          }
        }
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]), m1 = pe_mat(P, p_uf, pre, args[1]);
      *out_f = fact_any();
      return plist4(h, ln, m0, m1);
    }
    case PR_KEYS: {
      if (afs[0].kind == F_FN && afs[0].fn_id) {
        V kl = g_fns[afs[0].fn_id]->keys_list_perm;
        *out_f = fact_const(kl, 0);
        return make_const_atom(kl, 0);
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      *out_f = fact_kind(F_LIST, 1);
      return plist3(h, ln, m0);
    }
    case PR_LT: case PR_LE: case PR_GT: case PR_GE: case PR_EQ: case PR_NE: {
      V folded;
      if (afs[0].is_const && afs[1].is_const && pe_fold_bin(h, afs[0].cval, afs[1].cval, &folded)) {
        *out_f = fact_const(folded, 0); return folded;
      }
      /* Lower `(== (type x) "number")` on `F_ANY` slot `x` to 1-instruction `%type?` + PE fact refinement! */
      if (pr == PR_EQ) {
        for (int side = 0; side < 2; side++) {
          V ta = args[side]; Fact sf = afs[1 - side];
          if (IS_SLOT(ta) && P->ucond[SLOT_ID(ta)] && IS(P->ucond[SLOT_ID(ta)], PAIR) &&
              HEAD(P->ucond[SLOT_ID(ta)]) == s_type && sf.is_const && IS(sf.cval, STR)) {
            V xs = SECOND(P->ucond[SLOT_ID(ta)]), cs = sf.cval;
            if (equal_val(cs, g_vm.type_names[1])) {
              *out_f = fact_kind(F_BOOL, 1); return *out_cond = plist3(s_ieq, xs, NIL);
            }
            int fk = equal_val(cs, g_vm.type_names[0]) ? F_INT  : equal_val(cs, g_vm.type_names[3]) ? F_LIST
                   : equal_val(cs, g_vm.type_names[4]) ? F_STR  : equal_val(cs, g_vm.type_names[5]) ? F_FN
                   : equal_val(cs, g_vm.type_names[8]) ? F_VEC  : equal_val(cs, g_vm.type_names[9]) ? F_FLT : 0;
            if (fk) {
              *out_f = fact_kind(F_BOOL, 1);
              return *out_cond = plist3(s_utype, xs, INT(fk));
            }
          }
        }
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]), m1 = pe_mat(P, p_uf, pre, args[1]);
      if (afs[0].is_const) m0 = make_const_atom(afs[0].cval, 0);
      if (afs[1].is_const) m1 = make_const_atom(afs[1].cval, 0);
      int is_eq = (pr == PR_EQ || pr == PR_NE);
      if (is_eq && ((is_flt_like(afs[0]) && afs[1].kind != F_ANY && !is_flt_like(afs[1])) ||
                    (is_flt_like(afs[1]) && afs[0].kind != F_ANY && !is_flt_like(afs[0])))) {
        V c = BOOL(pr == PR_NE); *out_f = fact_const(c, 0); return c;
      }
      if ((is_flt_like(afs[0]) && is_flt_like(afs[1])) ||
          (!is_eq && ((is_flt_like(afs[0]) && afs[1].kind == F_ANY) || (is_flt_like(afs[1]) && afs[0].kind == F_ANY)))) {
        int ok0 = 0, ok1 = 0;
        V u0 = pe_as_flt(P, p_uf, pre, m0, h, ln, &ok0);
        V u1 = pe_as_flt(P, p_uf, pre, m1, h, ln, &ok1);
        if (ok0 && ok1) {
          V uop = pr==PR_LT ? s_flt : pr==PR_LE ? s_fle : pr==PR_GT ? s_fgt
                : pr==PR_GE ? s_fge : pr==PR_EQ ? s_feq : s_fne;
          *out_f = fact_kind(F_BOOL, 1);
          return *out_cond = plist3(uop, u0, u1);
        }
      }
      int fast_eq = is_eq && (is_imm_fact(afs[0].kind) || is_imm_fact(afs[1].kind))
                 && !is_flt_like(afs[0]) && !is_flt_like(afs[1]);
      if ((afs[0].kind == F_INT && afs[1].kind == F_INT) || fast_eq) {
        V uop = pr==PR_LT ? s_ilt : pr==PR_LE ? s_ile : pr==PR_GT ? s_igt
              : pr==PR_GE ? s_ige : pr==PR_EQ ? s_ieq : s_ine;
        *out_f = fact_kind(F_BOOL, 1);
        return *out_cond = plist3(uop, m0, m1);
      }
      m0 = pe_box(P, p_uf, pre, m0, 0); m1 = pe_box(P, p_uf, pre, m1, 0);
      *out_f = fact_kind(F_BOOL, 1);
      return plist4(h, ln, m0, m1);
    }
    case PR_NOT: {
      if (afs[0].kind != F_ANY && afs[0].kind != F_BOOL) {
        V c = BOOL(afs[0].kind == F_NIL); *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].is_const) { V c = BOOL(!TRUTHY(afs[0].cval)); *out_f = fact_const(c, 0); return c; }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      *out_f = fact_kind(F_BOOL, 1);
      return plist3(h, ln, m0);
    }
    case PR_TYPE: {
      if (afs[0].unbox_slot1 > 0) {
        V c = g_vm.type_names[9]; *out_f = fact_const(c, 0); return c;
      }
      if (afs[0].kind != F_ANY) {
        int ti = afs[0].kind==F_INT ? 0 : afs[0].kind==F_NIL ? 1 : afs[0].kind==F_BOOL ? 2
               : is_seq_fact(afs[0].kind) ? 3 : afs[0].kind==F_STR ? 4 : afs[0].kind==F_FN ? 5
               : afs[0].kind==F_FLT ? 9 : 8;
        V c = g_vm.type_names[ti]; *out_f = fact_const(c, 0); return c;
      }
      V m0 = pe_mat(P, p_uf, pre, args[0]);
      *out_f = fact_kind(F_STR, 1);
      if (IS_SLOT(m0)) *out_cond = plist2(h, m0);
      return plist3(h, ln, m0);
    }
    default: break;
  }

  /* Remaining general runtime primitives */
  uint8_t fl = (pr >= 0) ? g_prims[pr].flags : 0;
  if (fl & PF_ALLOC) P->has_alloc = 1;
  List out = { EMPTY, EMPTY };
  plist_add(&out, h); plist_add(&out, ln);
  for (int i = 0; i < na; i++) plist_add(&out, pe_box(P, p_uf, pre, pe_mat(P, p_uf, pre, args[i]), 0));
  uint8_t rk = (pr >= 0) ? g_prims[pr].ret_fact : F_ANY;
  uint16_t rfid = (pr == PR_ACTOR || pr == PR_ACTOR_SEND) ? g_actor_send_fid
                : (pr == PR_BECOME) ? g_become_tag_fid : 0;
  *out_f = rfid ? (Fact){ F_FN, 0, 0, (uint8_t)!(fl & PF_ALLOC), rfid, 0, 0, 0, 0 }
                : rk ? fact_kind(rk, (uint8_t)!(fl & PF_ALLOC)) : fact_any();
  return out.first;
}

/* Evaluates/simplifies a branch condition, returning 1 (true), 0 (false), or -1 (runtime `*out_c`) */
static int pe_cond(PECtx *P, Fact **p_uf, List *pre, V raw_c, const V *fmap, V *out_c, int *inv) {
  *inv = 0;
  V c = map_atom(fmap, raw_c);
  Fact fc = pe_atom_fact(*p_uf, c);
  if (fc.is_const) return TRUTHY(fc.cval) ? 1 : 0;
  if (fc.kind == F_NIL) return 0;
  if (fc.kind != F_ANY && fc.kind != F_BOOL) return 1;
  if (IS_SLOT(c) && P->ucond[SLOT_ID(c)]) {
    *out_c = P->ucond[SLOT_ID(c)];
    return -1;
  }
  V mc = pe_mat(P, p_uf, pre, c);
  *out_c = (fc.kind == F_BOOL) ? plist2(s_ufalse, mc) : mc;
  if (fc.kind == F_BOOL) *inv = 1;
  return -1;
}

static void pe_refine(Fact *uf, V cond, int taken) {
  if (IS_SLOT(cond)) {
    int s = SLOT_ID(cond);
    if (!taken && uf[s].kind == F_BOOL) uf[s] = fact_const(FALSE, 0);
    else if (taken && uf[s].kind == F_BOOL) uf[s] = fact_const(TRUE, 0);
    else if (taken && uf[s].kind == F_LIST) uf[s].kind = F_FULL;
    return;
  }
  if (!IS(cond, PAIR)) return;
  V op = HEAD(cond), a = SECOND(cond);
  if (!IS_SLOT(a)) return;
  int s = SLOT_ID(a);
  if (op == s_uempty) {
    if (taken) uf[s] = fact_const(EMPTY, 0);
    else if (is_seq_fact(uf[s].kind) || uf[s].kind == F_ANY) uf[s].kind = F_FULL;
  } else if (op == s_ufalse) {
    uf[s] = fact_const(taken ? FALSE : TRUE, 0);
  } else if (op == s_utype) {
    int fk = (int)NUM(THIRD(cond));
    if (taken && fk != F_FLT) uf[s] = fact_kind((uint8_t)fk, (uint8_t)(uf[s].on_b || is_imm_fact(fk)));
  } else if ((op == s_ieq && taken) || (op == s_ine && !taken)) {
    V b = THIRD(cond), cv; int gr;
    if (atom_is_const(b, &cv, &gr)) uf[s] = fact_const(cv, uf[s].promoted);
  }
}

/* Unwraps `(let / %guard / %scope-open ... leaf)` onto `pre` when `leaf` is an atom! */
static int unwrap_atom_lets(V expr, List *pre, V *out_atom) {
  V cur = expr;
  List tmp = { EMPTY, EMPTY };
  while (IS(cur, PAIR)) {
    V h = HEAD(cur);
    if (h == s_let) { plist_add(&tmp, plist2(SECOND(cur), THIRD(cur))); cur = FOURTH(cur); }
    else if (h == s_guard) { plist_add(&tmp, plist4(s_guard, SECOND(cur), THIRD(cur), FOURTH(cur))); cur = list_at(cur, 4); }
    else if (h == s_scope_o) { plist_add(&tmp, plist4(s_scope_o, SECOND(cur), THIRD(cur), FOURTH(cur))); cur = list_at(cur, 4); }
    else break;
  }
  V cv; int gr;
  if (IS_SLOT(cur) || atom_is_const(cur, &cv, &gr)) {
    for (V l = tmp.first; l != EMPTY; l = TAIL(l)) plist_add(pre, HEAD(l));
    *out_atom = cur;
    return 1;
  }
  return 0;
}

/* What is still virtual but needed after `e` starts must not be born inside its scope */
static void pe_mat_live(PECtx *P, const Stitch *S, const Fn *fn, V e, const V *fmap, Fact **p_uf, List *pre) {
  uint8_t *used = calloc((size_t)(fn->nslots + 1), 1), *bound = calloc((size_t)(fn->nslots + 1), 1);
  scan_free_slots(fn, e, used, bound);
  for (int i = 0; i < fn->nslots; i++) if (used[i] && fmap[i]) pe_mat(P, p_uf, pre, fmap[i]);
  free(used); free(bound);
  for (int d = 0; d < S->depth; d++) {
    const ActiveFrame *af = &S->stack[d];
    const Cut *cp = &af->caller_fn->cuts[af->ret_point];
    for (int16_t k = 0; k < cp->n_live; k++)
      if (cp->live[k] != cp->ret_dst && af->caller_map[cp->live[k]]) pe_mat(P, p_uf, pre, af->caller_map[cp->live[k]]);
  }
}

static V pe_term(PECtx *P, Stitch *S, Fn *fn, V e, V *fmap, Fact **p_uf,
                 int remap_ba, int inl_mode, Fact *out_f, int *out_ret) {
  List pre = { EMPTY, EMPTY };

  while (IS(e, PAIR) && (HEAD(e) == s_let || HEAD(e) == s_scope_o)) {
    if (HEAD(e) == s_scope_o) {
      int sw = (int)NUM(SECOND(e)), s1 = SLOT_ID(THIRD(e)), s2 = (int)NUM(FOURTH(e));
      if (P->mat_first) pe_mat_live(P, S, fn, e, fmap, p_uf, &pre);
      P->depth++;
      int32_t u1 = pe_new_slot(P, p_uf, fact_any());
      int32_t u2 = sw ? pe_new_slot(P, p_uf, fact_any()) : -1;
      fmap[s1] = SLOT(u1);
      if (sw) fmap[s2] = SLOT(u2);
      P->has_alloc = 1;
      plist_add(&pre, plist4(s_scope_o, INT(sw), SLOT(u1), sw ? SLOT(u2) : INT(-1)));
      e = list_at(e, 4);
      continue;
    }
    int dst = SLOT_ID(SECOND(e));
    Fact rf = fact_any(); V cond_def = 0;
    V rhs = pe_rhs(P, S, fn, THIRD(e), fmap, p_uf, remap_ba, &pre, &rf, &cond_def);
    if (IS(rhs, PAIR) && HEAD(rhs) == s_fail) {
      int32_t us = pe_new_slot(P, p_uf, rf);
      plist_add(&pre, plist2(SLOT(us), rhs));
      if (inl_mode) { *out_ret = 0; *out_f = fact_any(); return wrap_pre(&pre, SLOT(us)); }
      return wrap_pre(&pre, plist3(s_ret, INT(F_ANY), SLOT(us)));
    }
    V cv; int gr;
    if (IS_SLOT(rhs) || atom_is_const(rhs, &cv, &gr)) {
      fmap[dst] = rhs;
    } else {
      int32_t us = pe_new_slot(P, p_uf, rf);
      if (cond_def) P->ucond[us] = cond_def;
      plist_add(&pre, plist2(SLOT(us), rhs));
      fmap[dst] = SLOT(us);
    }
    e = FOURTH(e);
  }

  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) {
    V a = map_atom(fmap, e);
    if (inl_mode) {
      if (inl_mode == 2) a = pe_mat(P, p_uf, &pre, a);
      *out_f = pe_atom_fact(*p_uf, a); *out_ret = 1; return wrap_pre(&pre, a);
    }
    V ma = pe_mat(P, p_uf, &pre, a);
    return wrap_pre(&pre, ret_form(pe_atom_fact(*p_uf, ma), ma));
  }

  V h = HEAD(e);

  if (h == s_jump) {
    int16_t jc = (int16_t)NUM(SECOND(e));
    const Cut *cp = &fn->cuts[jc];
    V val = map_atom(fmap, THIRD(e));
    if (inl_mode) {
      V *jmap = malloc((size_t)fn->nslots * sizeof(V));
      memcpy(jmap, fmap, (size_t)fn->nslots * sizeof(V));
      jmap[cp->ret_dst] = val;
      V r = pe_term(P, S, fn, cp->node, jmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
      free(jmap);
      return wrap_pre(&pre, r);
    }
    V mval = pe_mat(P, p_uf, &pre, val);
    V larr[256];
    for (int16_t k = 0; k < cp->n_live; k++) {
      int16_t fs = cp->live[k];
      larr[k] = (fs == cp->ret_dst) ? mval : pe_mat(P, p_uf, &pre, fmap[fs]);
    }
    KeyFacts jkf = project_kf(*p_uf, larr, cp->n_live);
    Version *jver = version_for(fn, jc, &jkf);
    if (S->track_ver && S->depth == 0) ver_add_way(S->track_ver, jver, WAY_WITHIN, 0);

    if (S->is_fusing && S->depth == 0 && S->fuel > 0 && jver->part_of == S->scc_id && !spath_has(S, jver->id)) {
      S->fuel--;
      spath_push(S, spath_key(jver->id, 0));
      V *jmap = malloc((size_t)fn->nslots * sizeof(V));
      memcpy(jmap, fmap, (size_t)fn->nslots * sizeof(V));
      jmap[cp->ret_dst] = val;
      Fact df = fact_any(); int dr = 0;
      V r = pe_term(P, S, fn, cp->node, jmap, p_uf, remap_ba, 0, &df, &dr);
      S->path_len--;
      free(jmap);
      return wrap_pre(&pre, r);
    }
    List jl = { EMPTY, EMPTY };
    for (int16_t k = 0; k < cp->n_live; k++) {
      if (jver->key.slots[k].promoted) continue;
      V la = larr[k];
      if (jver->key.slots[k].kind != F_FLT) la = pe_box(P, p_uf, &pre, la, 0);
      plist_add(&jl, la);
    }
    if (S->depth > 0) {
      V frs = pe_snap_frames(S, P, p_uf, &pre);
      return wrap_pre(&pre, plist5(s_exit, INT(jver->id), jl.first, frs, INT(fn->line)));
    }
    return wrap_pre(&pre, plist3(s_jver, INT(jver->id), jl.first));
  }

  if (h == s_ret) {
    V a = map_atom(fmap, THIRD(e));
    if (inl_mode) {
      if (inl_mode == 2) a = pe_mat(P, p_uf, &pre, a);
      *out_f = pe_atom_fact(*p_uf, a); *out_ret = 1; return wrap_pre(&pre, a);
    }
    V ma = pe_mat(P, p_uf, &pre, a);
    return wrap_pre(&pre, ret_form(pe_atom_fact(*p_uf, ma), ma));
  }

  if (h == s_if) {
    V sc = 0; int inv = 0;
    int ev = pe_cond(P, p_uf, &pre, SECOND(e), fmap, &sc, &inv);
    V te_src = inv ? FOURTH(e) : THIRD(e);
    V fe_src = inv ? THIRD(e) : FOURTH(e);
    if (ev == 1) {
      V r = pe_term(P, S, fn, te_src, fmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
      return wrap_pre(&pre, r);
    }
    if (ev == 0) {
      V r = pe_term(P, S, fn, fe_src, fmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
      return wrap_pre(&pre, r);
    }
    int32_t cap = P->cap_slots, ns_before = P->nslots;
    Fact *uf_t = malloc((size_t)cap * sizeof(Fact));
    Fact *uf_f = malloc((size_t)cap * sizeof(Fact));
    memcpy(uf_t, *p_uf, (size_t)ns_before * sizeof(Fact));
    memcpy(uf_f, *p_uf, (size_t)ns_before * sizeof(Fact));
    pe_refine(uf_t, sc, 1);
    pe_refine(uf_f, sc, 0);

    int32_t flt_ux = -1;
    V flt_src = 0;
    if (IS(sc, PAIR) && HEAD(sc) == s_utype && NUM(THIRD(sc)) == F_FLT && IS_SLOT(SECOND(sc))) {
      flt_src = SECOND(sc);
      if (uf_t[SLOT_ID(flt_src)].kind == F_ANY && uf_t[SLOT_ID(flt_src)].unbox_slot1 == 0) {
        flt_ux = pe_new_slot(P, &uf_t, fact_kind(F_FLT, 1));
        uf_t[SLOT_ID(flt_src)].unbox_slot1 = flt_ux + 1;
      }
    }

    V *map_t = malloc((size_t)fn->nslots * sizeof(V));
    V *map_f = malloc((size_t)fn->nslots * sizeof(V));
    memcpy(map_t, fmap, (size_t)fn->nslots * sizeof(V));
    memcpy(map_f, fmap, (size_t)fn->nslots * sizeof(V));

    Fact ft = fact_any(), ff = fact_any();
    int rt = 0, rf = 0, dep = P->depth;
    V te = pe_term(P, S, fn, te_src, map_t, &uf_t, remap_ba, inl_mode ? 2 : 0, &ft, &rt);
    if (flt_ux >= 0) te = plist4(s_let, SLOT(flt_ux), plist2(s_unbox_flt, flt_src), te);
    /* Copy any slots newly allocated during `te` into `uf_f` before running `fe` */
    uf_f = realloc(uf_f, (size_t)P->cap_slots * sizeof(Fact));
    for (int32_t k = ns_before; k < P->nslots; k++) uf_f[k] = P->uf[k];
    P->depth = dep;
    V fe = pe_term(P, S, fn, fe_src, map_f, &uf_f, remap_ba, inl_mode ? 2 : 0, &ff, &rf);

    *p_uf = realloc(*p_uf, (size_t)P->cap_slots * sizeof(Fact));
    for (int32_t k = ns_before; k < P->nslots; k++) (*p_uf)[k] = P->uf[k];
    if (inl_mode) {
      *out_ret = (rt || rf);
      Fact jf = (rt && rf) ? fact_join(ft, ff) : rt ? ft : ff;
      if (rt && ft.kind == F_FLT && jf.kind != F_FLT) {
        int32_t fs = pe_new_slot(P, p_uf, ft);
        int32_t bs = pe_new_slot(P, p_uf, fact_kind(F_ANY, 0));
        P->has_alloc = 1;
        te = plist4(s_let, SLOT(fs), te, plist4(s_let, SLOT(bs), plist2(s_box_flt, SLOT(fs)), SLOT(bs)));
      }
      if (rf && ff.kind == F_FLT && jf.kind != F_FLT) {
        int32_t fs = pe_new_slot(P, p_uf, ff);
        int32_t bs = pe_new_slot(P, p_uf, fact_kind(F_ANY, 0));
        P->has_alloc = 1;
        fe = plist4(s_let, SLOT(fs), fe, plist4(s_let, SLOT(bs), plist2(s_box_flt, SLOT(fs)), SLOT(bs)));
      }
      *out_f = jf;
    }
    free(map_t); free(map_f); free(uf_t); free(uf_f);
    return wrap_pre(&pre, plist4(s_if, sc, te, fe));
  }

  if (h == s_promote) {
    int dst = SLOT_ID(SECOND(e));
    int16_t cid = (int16_t)NUM(FOURTH(e));
    V body = list_at(e, 4);
    V src = map_atom(fmap, THIRD(e));
    Fact fs = pe_atom_fact(*p_uf, src);
    if (fs.is_const) {
      fmap[dst] = make_const_atom(fs.cval, 1);
      V r = pe_term(P, S, fn, body, fmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
      return wrap_pre(&pre, r);
    }
    V msrc = pe_mat(P, p_uf, &pre, src);
    const Cut *cp = &fn->cuts[cid];
    List lv = { EMPTY, EMPTY };
    V larr[256];
    int16_t k_ret = -1;
    for (int16_t k = 0; k < cp->n_live; k++) {
      int16_t fs_id = cp->live[k];
      if (fs_id == dst) k_ret = k;
      larr[k] = (fs_id == dst) ? msrc : pe_mat(P, p_uf, &pre, fmap[fs_id]);
      plist_add(&lv, larr[k]);
    }
    V frs = pe_snap_frames(S, P, p_uf, &pre);
    V cold_p = PLIST(s_promote, INT(fn->id), INT(cid), msrc, lv.first, frs);

    /* During loop fusion, stitch matching in-SCC Green PIC targets right under `(= msrc gval)`! */
    Version **matches = 0;
    int nm = 0, cap_m = 0;
    FnJit *fj_p = fn_jit(fn);
    if (!inl_mode && S->is_fusing && S->depth == 0 && S->fuel > 0 && k_ret >= 0) {
      for (Version *pv = fj_p->vers[cid]; pv && nm < MAX_PIC; pv = pv->next) {
        if (pv->part_of != S->scc_id || spath_has(S, pv->id) || !pv->key.slots[k_ret].promoted) continue;
        int ok = 1;
        for (int16_t k = 0; k < cp->n_live; k++) {
          if (k == k_ret) continue;
          const SlotFact *psf = &pv->key.slots[k];
          Fact fk = pe_atom_fact(*p_uf, larr[k]);
          if (psf->promoted && (!fk.is_const || fk.cval != psf->cval)) { ok = 0; break; }
          if (!psf->promoted && psf->kind != F_ANY && fk.kind != F_ANY && psf->kind != fk.kind &&
              !(is_seq_fact(psf->kind) && is_seq_fact(fk.kind))) { ok = 0; break; }
        }
        if (ok) {
          if (nm == cap_m) { cap_m = cap_m ? 2 * cap_m : 32; matches = realloc(matches, (size_t)cap_m * sizeof(Version *)); }
          matches[nm++] = pv;
        }
      }
    }
    if (nm == 0) { free(matches); return wrap_pre(&pre, cold_p); }

    V cur_fb = cold_p;
    int dep = P->depth;
    for (int mi = nm - 1; mi >= 0; mi--) {
      if (S->fuel <= 0) break;
      Version *pv = matches[mi];
      V gval = pv->key.slots[k_ret].cval;
      S->fuel--;
      spath_push(S, spath_key(pv->id, 0));
      V *pmap = malloc((size_t)fn->nslots * sizeof(V));
      memcpy(pmap, fmap, (size_t)fn->nslots * sizeof(V));
      pmap[dst] = make_const_atom(gval, 1);
      int32_t ns_b = P->nslots;
      Fact *puf = malloc((size_t)P->cap_slots * sizeof(Fact));
      memcpy(puf, *p_uf, (size_t)ns_b * sizeof(Fact));
      Fact df = fact_any(); int dr = 0;
      P->depth = dep;
      V br = pe_term(P, S, fn, body, pmap, &puf, remap_ba, 0, &df, &dr);
      *p_uf = realloc(*p_uf, (size_t)P->cap_slots * sizeof(Fact));
      for (int32_t k = ns_b; k < P->nslots; k++) (*p_uf)[k] = P->uf[k];
      S->path_len--;
      free(pmap); free(puf);
      V cmp_op = (pe_atom_fact(*p_uf, msrc).kind == F_FLT && IS(gval, FLT)) ? s_feq : s_ieq;
      cur_fb = plist4(s_if, plist3(cmp_op, msrc, make_const_atom(gval, 0)), br, cur_fb);
    }
    free(matches);
    return wrap_pre(&pre, cur_fb);
  }

  if (h == s_let_call) {
    int dst = SLOT_ID(SECOND(e)), sw = (int)NUM(THIRD(e));
    int16_t cid = (int16_t)NUM(FOURTH(e));
    V cal = map_atom(fmap, list_at(e, 4)), raw_args = list_at(e, 5), cont = list_at(e, 6);
    int na = list_len(raw_args);
    Fact fc = pe_atom_fact(*p_uf, cal);
    uint16_t fid = (fc.kind == F_FN) ? fc.fn_id : 0;
    if (fid && fid == g_actor_send_fid) {
      V mcal = pe_box(P, p_uf, &pre, pe_mat(P, p_uf, &pre, cal), 0);
      List sd = { EMPTY, EMPTY };
      plist_add(&sd, s_actor_send); plist_add(&sd, INT(fn->line)); plist_add(&sd, mcal);
      for (V l = raw_args; l != EMPTY; l = TAIL(l))
        plist_add(&sd, pe_box(P, p_uf, &pre, pe_mat(P, p_uf, &pre, map_atom(fmap, HEAD(l))), 0));
      int32_t us = pe_new_slot(P, p_uf, fc);
      plist_add(&pre, plist2(SLOT(us), sd.first));
      fmap[dst] = mcal;
      return wrap_pre(&pre, pe_term(P, S, fn, cont, fmap, p_uf, remap_ba, inl_mode, out_f, out_ret));
    }
    int16_t min_cl = -1;
    for (V l = raw_args; l != EMPTY; l = TAIL(l)) {
      Fact af0 = pe_atom_fact(*p_uf, map_atom(fmap, HEAD(l)));
      if (af0.is_const && is_list(af0.cval)) {
        int ll = list_len(af0.cval);
        if (min_cl < 0 || ll < min_cl) min_cl = (int16_t)ll;
      }
    }

    /* Stitcher: dissolve non-tail call inline into ANF tree! */
    if (stitch_can_inline(S, fid, na, min_cl)) {
      Fn *cfn = g_fns[fid];
      int spec_swap = (sw && cfn->needs_swap);
      int saved_fuel = S->fuel, saved_dep = P->depth;
      int32_t saved_ns = P->nslots, saved_nv = P->nvobjs;
      uint8_t saved_ha = P->has_alloc, saved_lm = P->late_mat;
      Fact *saved_uf = 0;
      if (spec_swap) {
        saved_uf = malloc((size_t)saved_ns * sizeof(Fact));
        memcpy(saved_uf, *p_uf, (size_t)saved_ns * sizeof(Fact));
      }
      S->fuel--;
      V *cmap = calloc((size_t)cfn->nslots, sizeof(V));
      int i = 0;
      for (V l = raw_args; l != EMPTY; l = TAIL(l), i++) cmap[i] = map_atom(fmap, HEAD(l));
      cmap[cfn->self_slot] = cal;

      ActiveFrame *af = &S->stack[S->depth++];
      af->caller_fn = fn; af->callee_fid = fid; af->ret_point = cid;
      af->min_const_list = min_cl; af->swap_mode = (uint8_t)sw;
      af->caller_map = malloc((size_t)fn->nslots * sizeof(V));
      memcpy(af->caller_map, fmap, (size_t)fn->nslots * sizeof(V));

      Fact cf = fact_any(); int cret = 0;
      V inl_e = pe_term(P, S, cfn, cfn->body, cmap, p_uf, remap_ba || sw, 1, &cf, &cret);
      S->depth--; P->depth = saved_dep;
      free(af->caller_map); free(cmap);

      if (spec_swap && cret && ast_has_live_alloc_or_call(inl_e)) {
        S->fuel = saved_fuel;
        for (int32_t v = saved_nv; v < P->nvobjs; v++) { free(P->vobjs[v].fields); free(P->vobjs[v].ffacts); }
        for (int32_t s = saved_ns; s < P->nslots; s++) { P->uf[s] = fact_any(); P->ucond[s] = 0; }
        P->nslots = saved_ns; P->nvobjs = saved_nv; P->has_alloc = saved_ha; P->late_mat = saved_lm;
        memcpy(*p_uf, saved_uf, (size_t)saved_ns * sizeof(Fact));
        free(saved_uf);
      } else {
        free(saved_uf);
        if (!cret) return wrap_pre(&pre, inl_e); /* callee always exited! */
        V leaf_atom;
        if (unwrap_atom_lets(inl_e, &pre, &leaf_atom)) {
          fmap[dst] = leaf_atom;
        } else {
          int32_t us = pe_new_slot(P, p_uf, cf);
          plist_add(&pre, plist2(SLOT(us), inl_e));
          fmap[dst] = SLOT(us);
        }
        V rest = pe_term(P, S, fn, cont, fmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
        return wrap_pre(&pre, rest);
      }
    }

    /* Non-inlined call terminator */
    V mcal = pe_mat(P, p_uf, &pre, cal);
    V carr[256]; int i = 0;
    for (V l = raw_args; l != EMPTY; l = TAIL(l), i++)
      carr[i] = pe_mat(P, p_uf, &pre, map_atom(fmap, HEAD(l)));
    Version *cver = 0;
    if (fid && g_fns[fid]->exact == na) {
      Fn *tf = g_fns[fid]; const Cut *ec = &tf->cuts[0];
      V el[256];
      for (int16_t k = 0; k < ec->n_live; k++)
        el[k] = (ec->live[k] == tf->self_slot) ? mcal : carr[ec->live[k]];
      KeyFacts ekf = project_kf(*p_uf, el, ec->n_live);
      cver = version_for(tf, 0, &ekf);
      if (S->track_ver) ver_add_way(S->track_ver, cver, WAY_CALL, 0);
    }
    List al = { EMPTY, EMPTY };
    for (int j = 0; j < na; j++) {
      V ca = carr[j];
      if (cver && cver->key.slots[j].kind != F_FLT) ca = pe_box(P, p_uf, &pre, ca, 0);
      plist_add(&al, ca);
    }
    const Cut *rc = &fn->cuts[cid];
    List sl = { EMPTY, EMPTY };
    V sarr[256];
    for (int16_t k = 0; k < rc->n_live; k++) {
      sarr[k] = (rc->live[k] == dst) ? NIL : pe_mat(P, p_uf, &pre, fmap[rc->live[k]]);
      plist_add(&sl, sarr[k]);
    }
    int32_t ckf_id = save_call_kf(project_kf(*p_uf, sarr, rc->n_live));
    V frs = pe_snap_frames(S, P, p_uf, &pre);
    return wrap_pre(&pre, PLIST(s_call, INT(sw), INT(fn->id), INT(cid), INT(cver ? cver->id : 0),
                                INT(ckf_id), mcal, al.first, sl.first, frs, INT(fn->line),
                                INT(cver ? -1 : arg_facts_id(*p_uf, carr, na, mcal))));
  }

  if (h == s_tail) {
    V cal = map_atom(fmap, THIRD(e)), raw_args = FOURTH(e), ln = list_at(e, 4);
    int na = list_len(raw_args);
    Fact fc = pe_atom_fact(*p_uf, cal);
    uint16_t fid = (fc.kind == F_FN) ? fc.fn_id : 0;
    if (fid && fid == g_actor_send_fid) {
      V mcal = pe_box(P, p_uf, &pre, pe_mat(P, p_uf, &pre, cal), 0);
      List sd = { EMPTY, EMPTY };
      plist_add(&sd, s_actor_send); plist_add(&sd, ln); plist_add(&sd, mcal);
      for (V l = raw_args; l != EMPTY; l = TAIL(l))
        plist_add(&sd, pe_box(P, p_uf, &pre, pe_mat(P, p_uf, &pre, map_atom(fmap, HEAD(l))), 0));
      int32_t us = pe_new_slot(P, p_uf, fc);
      plist_add(&pre, plist2(SLOT(us), sd.first));
      if (inl_mode) { *out_f = fc; *out_ret = 1; return wrap_pre(&pre, mcal); }
      return wrap_pre(&pre, plist3(s_ret, INT(F_FN), mcal));
    }
    int16_t min_cl = -1, prev_cl = -1;
    for (V l = raw_args; l != EMPTY; l = TAIL(l)) {
      Fact af0 = pe_atom_fact(*p_uf, map_atom(fmap, HEAD(l)));
      if (af0.is_const && is_list(af0.cval)) {
        int ll = list_len(af0.cval);
        if (min_cl < 0 || ll < min_cl) min_cl = (int16_t)ll;
      }
    }
    if (inl_mode && fid == fn->id) {
      for (int a = 0; a < fn->arity; a++) {
        Fact paf = pe_atom_fact(*p_uf, fmap[a]);
        if (paf.is_const && is_list(paf.cval)) {
          int ll = list_len(paf.cval);
          if (prev_cl < 0 || ll < prev_cl) prev_cl = (int16_t)ll;
        }
      }
    }

    /* Tail call inside an inlined `let-call` simply continues inlined into our active frame! */
    int self_ok = (fid != fn->id) || (min_cl >= 0 && prev_cl >= 0 && min_cl < prev_cl);
    if (inl_mode && fid && self_ok && stitch_can_inline(S, fid, na, min_cl)) {
      Fn *cfn = g_fns[fid];
      S->fuel--;
      V *cmap = calloc((size_t)cfn->nslots, sizeof(V));
      int i = 0;
      for (V l = raw_args; l != EMPTY; l = TAIL(l), i++) cmap[i] = map_atom(fmap, HEAD(l));
      cmap[cfn->self_slot] = cal;
      V r = pe_term(P, S, cfn, cfn->body, cmap, p_uf, remap_ba, inl_mode, out_f, out_ret);
      free(cmap);
      return wrap_pre(&pre, r);
    }

    V mcal = pe_mat(P, p_uf, &pre, cal);
    V orig_a[256], carr[256];
    int i = 0;
    for (V l = raw_args; l != EMPTY; l = TAIL(l), i++) {
      orig_a[i] = map_atom(fmap, HEAD(l));
      carr[i] = pe_mat(P, p_uf, &pre, orig_a[i]);
    }

    Version *tver = 0;
    V el[256];
    if (fid && g_fns[fid]->exact == na) {
      Fn *tf = g_fns[fid]; const Cut *ec = &tf->cuts[0];
      for (int16_t k = 0; k < ec->n_live; k++)
        el[k] = (ec->live[k] == tf->self_slot) ? mcal : carr[ec->live[k]];
      KeyFacts ekf = project_kf(*p_uf, el, ec->n_live);
      tver = version_for(tf, 0, &ekf);
      if (S->track_ver && !inl_mode && S->depth == 0) ver_add_way(S->track_ver, tver, WAY_TAILED, 0);
    }

    /* Fused loop backedge -> `(again a1 a2 ...)`! */
    if (!inl_mode && S->is_fusing && S->depth == 0 && tver && tver == S->root_ver) {
      P->has_backedge = 1;
      List bg = { EMPTY, EMPTY };
      plist_add(&bg, s_again);
      for (int16_t k = 0; k < tver->n_entry; k++) {
        V ea = el[k];
        if (tver->key.slots[k].kind != F_FLT) ea = pe_box(P, p_uf, &pre, ea, 0);
        plist_add(&bg, ea);
      }
      return wrap_pre(&pre, bg.first);
    }

    /* Cross-version tail stitch inside hot Tarjan SCC! */
    if (!inl_mode && S->is_fusing && S->depth == 0 && S->fuel > 0 && tver &&
        tver->part_of == S->scc_id && !spath_has(S, tver->id)) {
      Fn *tf = g_fns[fid];
      S->fuel--;
      spath_push(S, spath_key(tver->id, 0));
      V *tmap = calloc((size_t)tf->nslots, sizeof(V));
      for (int a = 0; a < na; a++) {
        Fact fa = pe_atom_fact(*p_uf, orig_a[a]);
        tmap[a] = (fa.is_const && fa.promoted) ? make_const_atom(fa.cval, 1) : carr[a];
      }
      tmap[tf->self_slot] = mcal;
      Fact df = fact_any(); int dr = 0;
      V r = pe_term(P, S, tf, tf->body, tmap, p_uf, 0, 0, &df, &dr);
      S->path_len--;
      free(tmap);
      return wrap_pre(&pre, r);
    }

    /* Side exit out of fused trace */
    if (!inl_mode && S->is_fusing && tver) {
      List ex = { EMPTY, EMPTY };
      for (int16_t k = 0; k < tver->n_entry; k++) plist_add(&ex, el[k]);
      V frs = pe_snap_frames(S, P, p_uf, &pre);
      return wrap_pre(&pre, plist5(s_exit, INT(tver->id), ex.first, frs, ln));
    }

    List al = { EMPTY, EMPTY };
    for (int j = 0; j < na; j++) {
      V ca = carr[j];
      if (tver && tver->key.slots[j].kind != F_FLT) ca = pe_box(P, p_uf, &pre, ca, 0);
      plist_add(&al, ca);
    }
    V frs = pe_snap_frames(S, P, p_uf, &pre);
    return wrap_pre(&pre, PLIST(s_tail, INT(tver ? tver->id : 0), mcal, al.first, ln, frs,
                                INT(tver ? -1 : arg_facts_id(*p_uf, carr, na, mcal))));
  }

  /* Single rhs expression at tail position */
  Fact rf = fact_any(); V cd = 0;
  V rhs = pe_rhs(P, S, fn, e, fmap, p_uf, remap_ba, &pre, &rf, &cd);
  if (inl_mode) {
    if (inl_mode == 2 && IS_SLOT(rhs)) { rhs = pe_mat(P, p_uf, &pre, rhs); rf = pe_atom_fact(*p_uf, rhs); }
    *out_f = rf; *out_ret = 1; return wrap_pre(&pre, rhs);
  }
  int32_t us = pe_new_slot(P, p_uf, rf);
  plist_add(&pre, plist2(SLOT(us), rhs));
  return wrap_pre(&pre, ret_form(rf, SLOT(us)));
}

/* ============================================================================
 * 2. Strictly Post-PE Dead-Code Pruning & Linear-Scan Tree Register Allocator
 * ============================================================================ */
static int rhs_is_pure(V rhs) {
  if (!IS(rhs, PAIR) || HEAD(rhs) == s_quote || HEAD(rhs) == s_green) return 1;
  V h = HEAD(rhs);
  if (h == s_if) return rhs_is_pure(SECOND(rhs)) && rhs_is_pure(THIRD(rhs)) && rhs_is_pure(FOURTH(rhs));
  return h == s_iadd || h == s_isub || h == s_imul ||
         h == s_ilt || h == s_ile || h == s_igt || h == s_ige || h == s_ieq || h == s_ine ||
         h == s_flt || h == s_fle || h == s_fgt || h == s_fge || h == s_feq || h == s_fne ||
         h == s_fadd || h == s_fsub || h == s_fmul || h == s_fdiv || h == s_idiv_f ||
         h == s_fsqrt || h == s_itof || h == s_unbox_flt ||
         h == s_uhead || h == s_utail || h == s_uempty || h == s_ufalse || h == s_utype ||
         h == s_uveclen || h == s_ustrlen || h == s_uvecnth || h == s_ustrnth ||
         h == s_upval || h == s_not || h == s_type;
}

static void mark_ast_uses(V e, uint8_t *used) {
  if (IS_SLOT(e)) { used[SLOT_ID(e)] = 1; return; }
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return;
  V h = HEAD(e);
  if (h == s_let) { mark_ast_uses(THIRD(e), used); mark_ast_uses(FOURTH(e), used); return; }
  if (h == s_scope_o) {
    used[SLOT_ID(THIRD(e))] = 1;
    if (IS_SLOT(FOURTH(e))) used[SLOT_ID(FOURTH(e))] = 1;
    mark_ast_uses(list_at(e, 4), used);
    return;
  }
  for (V l = IS(HEAD(e), SYM) ? TAIL(e) : e; l != EMPTY; l = TAIL(l)) mark_ast_uses(HEAD(l), used);
}

static V prune_ast(V e, const uint8_t *used, int *changed) {
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return e;
  V h = HEAD(e);
  if (h == s_let) {
    int dst = SLOT_ID(SECOND(e));
    V rhs = prune_ast(THIRD(e), used, changed);
    V body = prune_ast(FOURTH(e), used, changed);
    if (!used[dst] && rhs_is_pure(rhs)) { *changed = 1; return body; }
    return (rhs == THIRD(e) && body == FOURTH(e)) ? e : plist4(s_let, SECOND(e), rhs, body);
  }
  if (h == s_if) {
    V te = prune_ast(THIRD(e), used, changed), fe = prune_ast(FOURTH(e), used, changed);
    return (te == THIRD(e) && fe == FOURTH(e)) ? e : plist4(s_if, SECOND(e), te, fe);
  }
  if (h == s_guard) {
    V bd = prune_ast(list_at(e, 4), used, changed);
    return (bd == list_at(e, 4)) ? e : plist5(s_guard, SECOND(e), THIRD(e), FOURTH(e), bd);
  }
  if (h == s_scope_o) {
    V bd = prune_ast(list_at(e, 4), used, changed);
    return (bd == list_at(e, 4)) ? e : plist5(s_scope_o, SECOND(e), THIRD(e), FOURTH(e), bd);
  }
  return e;
}

static void number_ast(V e, int32_t *pos, int32_t *st, int32_t *en) {
  if (IS_SLOT(e)) {
    int s = SLOT_ID(e);
    if (*pos < st[s]) st[s] = *pos;
    if (*pos > en[s]) en[s] = *pos;
    return;
  }
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return;
  V h = HEAD(e);
  if (h == s_let) {
    number_ast(THIRD(e), pos, st, en);
    int32_t p = ++(*pos);
    int dst = SLOT_ID(SECOND(e));
    if (p < st[dst]) st[dst] = p;
    if (p > en[dst]) en[dst] = p;
    number_ast(FOURTH(e), pos, st, en);
    return;
  }
  if (h == s_scope_o) {
    int32_t p1 = ++(*pos);
    int s1 = SLOT_ID(THIRD(e));
    if (p1 < st[s1]) st[s1] = p1;
    if (p1 > en[s1]) en[s1] = p1;
    if (IS_SLOT(FOURTH(e))) { int s2 = SLOT_ID(FOURTH(e)); if (p1 < st[s2]) st[s2] = p1; if (p1 > en[s2]) en[s2] = p1; }
    number_ast(list_at(e, 4), pos, st, en);
    return;
  }
  ++(*pos);
  for (V l = IS(HEAD(e), SYM) ? TAIL(e) : e; l != EMPTY; l = TAIL(l)) number_ast(HEAD(l), pos, st, en);
}

typedef struct { int32_t slot, start, end; } Iv;
static int cmp_iv(const void *a, const void *b) {
  const Iv *x = a, *y = b;
  return x->start != y->start ? (x->start < y->start ? -1 : 1) : (x->slot - y->slot);
}

/* Deterministic 2-pass entry home layout: GPR entries (r0..r4, then fp[0..]), then Float entries (f0..f5, then fp[ng_spill..]) */
static void compute_key_entry_homes(const Version *v, int16_t max_e, int32_t spill_base,
                                    Home *out_homes, int16_t *out_ngpr) {
  int16_t gi = 0, fi = 0, sp = 0, ng = 0;
  int16_t ei = 0;
  const Cut *cp = &v->fn->cuts[v->point];
  uint8_t ef_is_flt[256];
  for (int16_t i = 0; i < cp->n_live && ei < max_e; i++) {
    if (v->point > 0 && v->key.slots[i].promoted) continue;
    ef_is_flt[ei++] = (uint8_t)(v->key.slots[i].kind == F_FLT);
  }
  for (int16_t e = 0; e < ei; e++) {
    if (!ef_is_flt[e]) {
      ng++;
      if (gi < g_vm.nregs) out_homes[e] = (Home){ H_REG, gi++ };
      else out_homes[e] = (Home){ H_SPILL, (int16_t)(spill_base + sp++) };
    }
  }
  for (int16_t e = 0; e < ei; e++) {
    if (ef_is_flt[e]) {
      if (fi < CL_NFREGS) out_homes[e] = (Home){ H_FREG, fi++ };
      else out_homes[e] = (Home){ H_FSPILL, (int16_t)(spill_base + sp++) };
    }
  }
  if (out_ngpr) *out_ngpr = ng;
}

static void mark_again_prefs(V e, const Home *eh, int16_t ne, Home *pref) {
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return;
  V h = HEAD(e);
  if (h == s_again) {
    int16_t i = 0;
    for (V l = TAIL(e); l != EMPTY && i < ne; l = TAIL(l), i++) {
      if (IS_SLOT(HEAD(l)) && pref[SLOT_ID(HEAD(l))].kind == H_NONE) pref[SLOT_ID(HEAD(l))] = eh[i];
    }
    return;
  }
  if (h == s_let) { mark_again_prefs(THIRD(e), eh, ne, pref); mark_again_prefs(FOURTH(e), eh, ne, pref); return; }
  if (h == s_if) { mark_again_prefs(THIRD(e), eh, ne, pref); mark_again_prefs(FOURTH(e), eh, ne, pref); return; }
  if (h == s_guard || h == s_scope_o) { mark_again_prefs(list_at(e, 4), eh, ne, pref); return; }
}

static void alloc_bank_home(Version *v, int32_t s, int32_t a, int32_t b, Home pref,
                            int nbank, uint8_t rk, uint8_t sk,
                            int32_t *bend, int32_t *bslot, const uint8_t *pin) {
  int ch = (pref.kind == rk && pref.loc < nbank && bend[pref.loc] < a) ? pref.loc : -1;
  if (ch < 0) for (int r = 0; r < nbank; r++) if (bend[r] < a) { ch = r; break; }
  if (ch >= 0) { v->homes[s] = (Home){ rk, (int16_t)ch }; bslot[ch] = s; bend[ch] = b; return; }
  int fr = -1; int32_t fe = b;
  for (int r = 0; r < nbank; r++) if (!pin[bslot[r]] && bend[r] > fe) { fe = bend[r]; fr = r; }
  if (fr >= 0) {
    v->homes[bslot[fr]] = (Home){ sk, (int16_t)v->frame_slots++ };
    v->homes[s] = (Home){ rk, (int16_t)fr }; bslot[fr] = s; bend[fr] = b;
  } else v->homes[s] = (Home){ sk, (int16_t)v->frame_slots++ };
}

static void alloc_version(Version *v) {
  int32_t ns = v->nslots;
  v->homes = calloc((size_t)(ns > 0 ? ns : 1), sizeof(Home));
  v->frame_slots = 0;
  v->n_gpr_entry = 0;
  if (ns == 0) return;

  uint8_t *used = malloc((size_t)ns);
  int chg = 1;
  while (chg) {
    chg = 0; memset(used, 0, (size_t)ns);
    mark_ast_uses(v->ast, used);
    v->ast = prune_ast(v->ast, used, &chg);
  }
  free(used);

  int32_t *st = malloc((size_t)ns * sizeof(int32_t)), *en = malloc((size_t)ns * sizeof(int32_t));
  for (int32_t i = 0; i < ns; i++) { st[i] = 1 << 29; en[i] = -1; }
  for (int16_t e = 0; e < v->n_entry; e++) { st[v->entry_uslots[e]] = 0; en[v->entry_uslots[e]] = 0; }

  int32_t pos = 0;
  number_ast(v->ast, &pos, st, en);

  uint8_t *pin = calloc((size_t)ns, 1);
  int nr = g_vm.nregs;
  int32_t rend[CL_NREGS], rslot[CL_NREGS], fend[CL_NFREGS], fslot[CL_NFREGS];
  for (int r = 0; r < CL_NREGS; r++)  { rend[r] = -1; rslot[r] = -1; }
  for (int f = 0; f < CL_NFREGS; f++) { fend[f] = -1; fslot[f] = -1; }

  Home eh[256];
  compute_key_entry_homes(v, v->n_entry, 0, eh, &v->n_gpr_entry);
  for (int16_t e = 0; e < v->n_entry; e++) {
    int32_t s = v->entry_uslots[e];
    pin[s] = 1;
    v->homes[s] = eh[e];
    if (eh[e].kind == H_REG) { rslot[eh[e].loc] = s; rend[eh[e].loc] = en[s]; }
    else if (eh[e].kind == H_FREG) { fslot[eh[e].loc] = s; fend[eh[e].loc] = en[s]; }
    else if (eh[e].loc + 1 > v->frame_slots) v->frame_slots = eh[e].loc + 1;
  }

  Home *pref = calloc((size_t)ns, sizeof(Home));
  if (v->is_loop) mark_again_prefs(v->ast, eh, v->n_entry, pref);

  Iv *ivs = malloc((size_t)ns * sizeof(Iv));
  int32_t niv = 0;
  for (int32_t s = 0; s < ns; s++)
    if (!pin[s] && en[s] >= 0 && st[s] <= en[s]) ivs[niv++] = (Iv){ s, st[s], en[s] };
  qsort(ivs, (size_t)niv, sizeof(Iv), cmp_iv);

  for (int32_t i = 0; i < niv; i++) {
    int32_t s = ivs[i].slot;
    if (v->is_flt && v->is_flt[s])
      alloc_bank_home(v, s, ivs[i].start, ivs[i].end, pref[s], CL_NFREGS, H_FREG, H_FSPILL, fend, fslot, pin);
    else
      alloc_bank_home(v, s, ivs[i].start, ivs[i].end, pref[s], nr, H_REG, H_SPILL, rend, rslot, pin);
  }
  free(pref); free(ivs); free(pin); free(st); free(en);
}

static int build_version_as(Version *v, int fusing, unsigned scc_id, Version *root_ver, Version *track, int mat_first) {
  PECtx P; memset(&P, 0, sizeof P); P.mat_first = (uint8_t)mat_first;
  const Cut *cp = &v->fn->cuts[v->point];
  V *fmap = calloc((size_t)v->fn->nslots, sizeof(V));
  for (int i = 0; i < v->fn->nslots; i++) fmap[i] = NIL;
  v->entry_uslots = malloc((size_t)(v->n_entry + 1) * sizeof(int32_t));
  v->is_loop = (uint8_t)fusing;

  int16_t ei = 0;
  for (int16_t i = 0; i < cp->n_live; i++) {
    int16_t fs = cp->live[i];
    const SlotFact *sf = &v->key.slots[i];
    if (v->point > 0 && sf->promoted) {
      fmap[fs] = make_const_atom(sf->cval, 1); continue;
    }
    Fact f = sf->promoted ? fact_const(sf->cval, 1) : (Fact){ sf->kind, 0, 0, sf->on_b, sf->fn_id, 0, 0, 0, 0 };
    int32_t us = pe_new_slot(&P, 0, f);
    v->entry_uslots[ei++] = us;
    fmap[fs] = sf->promoted ? make_const_atom(sf->cval, 1) : SLOT(us);
  }

  Fact *uf = malloc((size_t)(P.cap_slots ? P.cap_slots : 1) * sizeof(Fact));
  if (P.nslots > 0) memcpy(uf, P.uf, (size_t)P.nslots * sizeof(Fact));

  Stitch S; memset(&S, 0, sizeof S);
  S.is_fusing = fusing; S.scc_id = scc_id; S.root_ver = root_ver; S.track_ver = track; S.fuel = INIT_FUSE_FUEL;
  if (fusing) spath_push(&S, spath_key(root_ver->id, 0));

  Fact df = fact_any(); int dr = 0;
  v->ast = pe_term(&P, &S, v->fn, cp->node, fmap, &uf, 0, 0, &df, &dr);
  v->nslots = P.nslots;
  v->has_alloc = P.has_alloc;
  v->is_flt = calloc((size_t)(P.nslots > 0 ? P.nslots : 1), 1);
  for (int32_t s = 0; s < P.nslots; s++) v->is_flt[s] = (uint8_t)(P.uf[s].kind == F_FLT);

  free(S.path); free(uf); free(fmap);
  for (int32_t i = 0; i < P.nvobjs; i++) { free(P.vobjs[i].fields); free(P.vobjs[i].ffacts); }
  free(P.vobjs); free(P.uf); free(P.ucond);

  if (P.late_mat && !mat_first) { free(v->entry_uslots); free(v->is_flt); v->is_flt = 0; return build_version_as(v, fusing, scc_id, root_ver, track, 1); }
  if (fusing && !P.has_backedge) { free(v->is_flt); v->is_flt = 0; return 0; }
  alloc_version(v);
  return 1;
}
static int build_version(Version *v, int fusing, unsigned scc_id, Version *root_ver, Version *track) {
  return build_version_as(v, fusing, scc_id, root_ver, track, 0);
}

/* ============================================================================
 * 3. Tarjan SCC Hot-Loop Detector & `--loops` COSL Pretty-Printer
 * ============================================================================ */
typedef struct {
  const Version *v;
  int *uses;
  V *defs;
  int self_uslot;
} LoopShow;

static int show_is_pure_rhs(V r) {
  if (!IS(r, PAIR) || HEAD(r) == s_quote || HEAD(r) == s_green) return 1;
  V h = HEAD(r);
  if (h == s_if || h == s_let || h == s_scope_o || h == s_scope_c ||
      h == s_call || h == s_tail || h == s_exit || h == s_promote || h == s_jver ||
      h == s_defer_push || h == s_defer_pop || h == s_apply_many || h == s_host_call) return 0;
  if (IS(h, SYM) && S_SYM(h)->prim >= 0 && (g_prims[S_SYM(h)->prim].flags & PF_EFFECT)) return 0;
  return 1;
}

static void show_scan_uses(LoopShow *L, V e) {
  if (IS_SLOT(e)) { L->uses[SLOT_ID(e)]++; return; }
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) return;
  V h = HEAD(e);
  while (h == s_guard) { e = list_at(e, 4); if (!IS(e, PAIR)) { show_scan_uses(L, e); return; } h = HEAD(e); }
  if (h == s_let) {
    int dst = SLOT_ID(SECOND(e));
    V rhs = THIRD(e);
    while (IS(rhs, PAIR) && HEAD(rhs) == s_guard) rhs = list_at(rhs, 4);
    show_scan_uses(L, rhs);
    if (IS(rhs, PAIR) && HEAD(rhs) == s_p_ab) L->defs[dst] = SECOND(rhs);
    else if (show_is_pure_rhs(rhs)) L->defs[dst] = rhs;
    show_scan_uses(L, FOURTH(e));
    return;
  }
  if (h == s_scope_o) { show_scan_uses(L, list_at(e, 4)); return; }
  if (h == s_ret) { show_scan_uses(L, THIRD(e)); return; }
  if (h == s_exit) { for (V l = THIRD(e); l != EMPTY; l = TAIL(l)) show_scan_uses(L, HEAD(l)); return; }
  if (h == s_promote) { show_scan_uses(L, FOURTH(e)); return; }
  if (h == s_call) {
    show_scan_uses(L, list_at(e, 6));
    for (V l = list_at(e, 7); l != EMPTY; l = TAIL(l)) show_scan_uses(L, HEAD(l));
    return;
  }
  if (h == s_tail) {
    show_scan_uses(L, THIRD(e));
    for (V l = FOURTH(e); l != EMPTY; l = TAIL(l)) show_scan_uses(L, HEAD(l));
    return;
  }
  for (V l = IS(h, SYM) ? TAIL(e) : e; l != EMPTY; l = TAIL(l)) show_scan_uses(L, HEAD(l));
}

static int show_can_inline(const LoopShow *L, int s) {
  for (int16_t e = 0; e < L->v->n_entry; e++) if (L->v->entry_uslots[e] == s) return 0;
  if (!L->defs[s]) return 0;
  if (IS(L->defs[s], PAIR) && HEAD(L->defs[s]) == s_p_ab) return 1;
  if (!IS(L->defs[s], PAIR) || HEAD(L->defs[s]) == s_quote || HEAD(L->defs[s]) == s_green) return 1;
  return L->uses[s] == 1;
}

static void show_rhs(const LoopShow *L, V r, int parens);
static void show_atom(const LoopShow *L, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) {
    if (IS(cv, FN) && FN_OF(cv)->name) fputs(S_SYM(FN_OF(cv)->name)->text, stderr);
    else if (IS(cv, SYM) || (IS(cv, PAIR))) fprintf(stderr, "(quote %s)", shown(cv));
    else fputs(shown(cv), stderr);
    return;
  }
  if (IS_SLOT(a)) {
    int s = SLOT_ID(a);
    if (show_can_inline(L, s)) { show_rhs(L, L->defs[s], 1); return; }
    for (int16_t e = 0; e < L->v->n_entry; e++) {
      if (L->v->entry_uslots[e] == s) {
        V nm = L->v->fn->slot_names[L->v->entry_fslots[e]];
        if (nm) { fputs(S_SYM(nm)->text, stderr); return; }
      }
    }
    fprintf(stderr, "v%d", s);
    return;
  }
  fputs(shown(a), stderr);
}

static void show_rhs(const LoopShow *L, V r, int parens) {
  while (IS(r, PAIR) && HEAD(r) == s_guard) r = list_at(r, 4);
  while (IS_SLOT(r) && show_can_inline(L, SLOT_ID(r))) r = L->defs[SLOT_ID(r)];
  if (!IS(r, PAIR) || HEAD(r) == s_quote || HEAD(r) == s_green) { show_atom(L, r); return; }
  V h = HEAD(r);
  if (h == s_p_ab) { show_rhs(L, SECOND(r), parens); return; }
  if (h == s_scope_c) { show_rhs(L, THIRD(r), parens); return; }
  if (h == s_vec || h == s_vec_b) {
    fputc('[', stderr);
    for (V l = TAIL(r); l != EMPTY; l = TAIL(l)) { if (l != TAIL(r)) fputc(' ', stderr); show_atom(L, HEAD(l)); }
    fputc(']', stderr);
    return;
  }
  if (parens) fputc('(', stderr);
  if (h == s_upval) {
    if (IS_SLOT(SECOND(r)) && SLOT_ID(SECOND(r)) == L->self_uslot)
      fprintf(stderr, "outer %lld", (long long)NUM(THIRD(r)));
    else { fputs("upvalue ", stderr); show_atom(L, SECOND(r)); fprintf(stderr, " %lld", (long long)NUM(THIRD(r))); }
  } else if (h == s_global) {
    Cell *c = (Cell *)(uintptr_t)NUM(SECOND(r));
    fputs(S_SYM(c->sym)->text, stderr);
  } else if (h == s_clos || h == s_clos_b) {
    Fn *cfn = g_fns[NUM(SECOND(r))];
    if (cfn->is_ns) {
      fputs("= {", stderr);
      int i = 0;
      for (V l = TAIL(TAIL(r)); l != EMPTY; l = TAIL(l), i++) {
        if (i) fputc(';', stderr);
        fprintf(stderr, " = %s ", S_SYM(cfn->env_names[i])->text);
        show_atom(L, HEAD(l));
      }
      fputs(" }", stderr);
    } else {
      fputs("= ...", stderr);
      for (V l = TAIL(TAIL(r)); l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    }
  } else if (h == s_grow || h == s_grow_b || h == s_grow_f64 || h == s_grow_f64_b) {
    fputs("grow ", stderr); show_atom(L, SECOND(r)); fputc(' ', stderr); show_atom(L, THIRD(r));
  } else if (h == s_cons || h == s_cons_b || h == s_cons_chk || h == s_cons_chk_b) {
    fputs("cons ", stderr); show_atom(L, SECOND(r)); fputc(' ', stderr); show_atom(L, THIRD(r));
  } else if (h == s_uveclen || h == s_ustrlen) {
    fputs("len ", stderr); show_atom(L, SECOND(r));
  } else if (h == s_utype) {
    int fk = (int)NUM(THIRD(r));
    int ti = fk==F_INT ? 0 : fk==F_LIST ? 3 : fk==F_STR ? 4 : fk==F_FN ? 5 : fk==F_FLT ? 9 : 8;
    fputs("== (type ", stderr); show_atom(L, SECOND(r)); fprintf(stderr, ") \"%s\"", TEXT(g_vm.type_names[ti]));
  } else if (h == s_uvecnth || h == s_uvecnth_f64 || h == s_ustrnth) {
    fputs("nth ", stderr); show_atom(L, SECOND(r)); fputc(' ', stderr); show_atom(L, THIRD(r));
  } else if (h == s_fadd || h == s_fsub || h == s_fmul || h == s_fdiv || h == s_idiv_f) {
    const char *op = h==s_fadd ? "+" : h==s_fsub ? "-" : h==s_fmul ? "*" : "/";
    fputs(op, stderr); fputc(' ', stderr); show_atom(L, SECOND(r)); fputc(' ', stderr); show_atom(L, THIRD(r));
  } else if (h == s_fsqrt || h == s_itof || h == s_ftoi) {
    fputs(h==s_fsqrt ? "sqrt " : h==s_itof ? "float " : "int ", stderr); show_atom(L, SECOND(r));
  } else if (h == s_box_flt || h == s_box_flt_b || h == s_unbox_flt) {
    show_atom(L, SECOND(r));
  } else if (h == s_ffi) {
    Fn *cfn = g_fns[NUM(SECOND(r))];
    fputs(cfn && cfn->name ? S_SYM(cfn->name)->text : "c_fn", stderr);
    for (V l = TAIL(TAIL(r)); l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
  } else {
    const char *nm = S_SYM(h)->text;
    int is_bin_fold = (*nm=='+' || *nm=='-' || *nm=='*' || *nm=='/' || *nm=='%') && nm[1]==0;
    if (h == s_iadd || h == s_isub || h == s_imul || h == s_idiv || h == s_imod || is_bin_fold) {
      fputs(nm[0] == '%' ? nm + 1 : nm, stderr);
      fputc(' ', stderr); show_atom(L, SECOND(r));
      fputc(' ', stderr); show_atom(L, THIRD(r));
    } else if (nm[0] == '%' && strcmp(nm, "%append") && strcmp(nm, "%like")) {
      fputs(nm[1] == 'f' && (nm[2]=='<' || nm[2]=='>' || nm[2]=='=' || nm[2]=='!') ? nm + 2 : nm + 1, stderr);
      for (V l = TAIL(r); l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    } else {
      /* Checked runtime primitive `(prim line a1 a2 ...)` */
      fputs(nm, stderr);
      V args = (TAIL(r) != EMPTY && IS_INT(SECOND(r))) ? TAIL(TAIL(r)) : TAIL(r);
      for (V l = args; l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    }
  }
  if (parens) fputc(')', stderr);
}

static void show_expr(const LoopShow *L, V e, int ind) {
  for (;;) {
    while (IS(e, PAIR) && (HEAD(e) == s_guard || HEAD(e) == s_scope_o)) e = list_at(e, 4);
    if (IS(e, PAIR) && HEAD(e) == s_let) {
      int s = SLOT_ID(SECOND(e));
      if (show_can_inline(L, s)) { e = FOURTH(e); continue; }
      V rhs = THIRD(e);
      while (IS(rhs, PAIR) && HEAD(rhs) == s_guard) rhs = list_at(rhs, 4);
      fprintf(stderr, "%*s= v%d ", ind, "", s);
      if (IS(rhs, PAIR) && (HEAD(rhs) == s_if || HEAD(rhs) == s_let)) {
        fprintf(stderr, "{\n"); show_expr(L, rhs, ind + 2); fprintf(stderr, "%*s}\n", ind, "");
      } else {
        show_rhs(L, rhs, 1); fputc('\n', stderr);
      }
      e = FOURTH(e);
      continue;
    }
    break;
  }
  if (!IS(e, PAIR) || HEAD(e) == s_quote || HEAD(e) == s_green) {
    fprintf(stderr, "%*s", ind, ""); show_atom(L, e); fputc('\n', stderr); return;
  }
  V h = HEAD(e);
  if (h == s_ret) {
    V ra = THIRD(e);
    fprintf(stderr, "%*s", ind, "");
    if (IS_SLOT(ra) && show_can_inline(L, SLOT_ID(ra))) show_rhs(L, L->defs[SLOT_ID(ra)], 0);
    else show_atom(L, ra);
    fputc('\n', stderr);
  } else if (h == s_again) {
    fprintf(stderr, "%*sagain", ind, "");
    for (V l = TAIL(e); l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    fputc('\n', stderr);
  } else if (h == s_exit || h == s_jver) {
    Version *tv = g_vers[NUM(SECOND(e))];
    const char *tn = (tv && tv->fn && tv->fn->name) ? S_SYM(tv->fn->name)->text : "fn";
    int ln = (h == s_exit) ? (int)NUM(list_at(e, 4)) : (tv && tv->fn ? tv->fn->line : 0);
    fprintf(stderr, "%*sleave_to %s:%d", ind, "", tn, ln);
    for (V l = THIRD(e); l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    fputc('\n', stderr);
  } else if (h == s_promote) {
    Fn *cfn = g_fns[NUM(SECOND(e))];
    const char *tn = (cfn && cfn->name) ? S_SYM(cfn->name)->text : "fn";
    fprintf(stderr, "%*sleave_to %s:%d (promote ", ind, "", tn, cfn ? cfn->line : 0);
    show_atom(L, FOURTH(e));
    fprintf(stderr, ")\n");
  } else if (h == s_call || h == s_tail) {
    V cal = (h == s_call) ? list_at(e, 6) : THIRD(e);
    V al  = (h == s_call) ? list_at(e, 7) : FOURTH(e);
    fprintf(stderr, "%*s", ind, "");
    show_atom(L, cal);
    for (V l = al; l != EMPTY; l = TAIL(l)) { fputc(' ', stderr); show_atom(L, HEAD(l)); }
    fputc('\n', stderr);
  } else if (h == s_if) {
    V c = SECOND(e), te = THIRD(e), fe = FOURTH(e);
    while (IS(c, PAIR) && HEAD(c) == s_guard) c = list_at(c, 4);
    if (IS_SLOT(c) && show_can_inline(L, SLOT_ID(c))) c = L->defs[SLOT_ID(c)];
    if (IS(c, PAIR) && HEAD(c) == s_ufalse) { c = SECOND(c); V tmp = te; te = fe; fe = tmp; }
    fprintf(stderr, "%*sif ", ind, "");
    show_rhs(L, c, 1);
    fprintf(stderr, " {\n");
    show_expr(L, te, ind + 2);
    fprintf(stderr, "%*s} {\n", ind, "");
    show_expr(L, fe, ind + 2);
    fprintf(stderr, "%*s}\n", ind, "");
  } else {
    fprintf(stderr, "%*s", ind, ""); show_rhs(L, e, 0); fputc('\n', stderr);
  }
}

static void show_fused_loop(const Version *root, const Version *lv, int scc_n) {
  static const char *const fw[] = { "","a number","nil","true or false","a list",
    "a list with something in it","empty","a string","a function","a vector","a float" };
  const Fn *fn = root->fn; const Cut *cp = &fn->cuts[root->point];
  fflush(stdout);
  fprintf(stderr, "\n; %s:%d: a loop through %d versions%s",
    fn->file ? fn->file : "?", fn->line, scc_n, root->fused_count ? ", fused again" : "");
  for (int16_t i = 0; i < cp->n_live; i++) {
    uint8_t fk = root->key.slots[i].kind; V nm = fn->slot_names[cp->live[i]];
    if (fk && nm) fprintf(stderr, ", %s is %s", S_SYM(nm)->text, fw[fk]);
  }
  fprintf(stderr, "\n= %s_loop (", fn->name ? S_SYM(fn->name)->text : "fn");
  int self_us = -1;
  for (int16_t e = 0; e < root->n_entry; e++) {
    if (e) fputc(' ', stderr);
    if (root->entry_fslots[e] == fn->self_slot) self_us = lv->entry_uslots[e];
    V nm = fn->slot_names[root->entry_fslots[e]];
    if (nm) fputs(S_SYM(nm)->text, stderr); else fprintf(stderr, "v%d", (int)lv->entry_uslots[e]);
  }
  fprintf(stderr, ") {\n");
  LoopShow L = {
    lv,
    calloc((size_t)(lv->nslots + 1), sizeof(int)),
    calloc((size_t)(lv->nslots + 1), sizeof(V)),
    self_us
  };
  show_scan_uses(&L, lv->ast);
  show_expr(&L, lv->ast, 2);
  free(L.uses); free(L.defs);
  fprintf(stderr, "}\n");
}

static int g_static_profile;  /* --emit-c: no run to measure, so every compiled version counts as hot */
static int ver_times(const Version *v) {
  if (!v->compiled) return 0;
  if (g_static_profile) return g_vm.hot_threshold;
  if (v->hot_seen || v->id >= g_max_cnt) return g_vm.hot_threshold;
  int u = g_vm.hot_threshold - g_counters[v->id];
  return u > 0 ? u : 0;
}
static int may_way(const Version *from, const Way *w) {
  if (w->kind == WAY_CALL || !w->to || w->to->opaque) return 0;
  int tf = ver_times(from), tt = ver_times(w->to);
  return tt > 0 && tt * COLD_RATIO >= tf;
}

typedef struct { Version **stk; int n, cap, idx; unsigned id; } Tarjan;
static void tarjan_dfs(Tarjan *T, Version *v) {
  v->search_id = T->id; v->index = v->low = ++T->idx; v->on_stack = 1;
  if (T->n == T->cap) { T->cap = T->cap ? 2 * T->cap : 64; T->stk = realloc(T->stk, (size_t)T->cap * sizeof(Version *)); }
  T->stk[T->n++] = v;
  for (int16_t i = 0; i < v->nways; i++) {
    if (!may_way(v, &v->ways[i])) continue;
    Version *w = v->ways[i].to;
    if (w->search_id != T->id) { tarjan_dfs(T, w); if (w->low < v->low) v->low = w->low; }
    else if (w->on_stack && w->index < v->low) v->low = w->index;
  }
  if (v->low == v->index && v->index > 1) {
    while (T->stk[--T->n] != v) T->stk[T->n]->on_stack = 0;
    v->on_stack = 0;
  }
}

static inline void ensure_compiled(Version *v) {
  if (v->compiled) return;
  v->compiled = 1; v->opaque = v->fn->is_opaque;
  build_version(v, 0, 0, v, v);
  emit_version_native(v);
  ver_moved(v);
}

static int has_static_return_key(const ExitDesc *ed, uint8_t rk);
static void static_return_key(const ExitDesc *ed, uint8_t rk, int fn, KeyFacts *kf);
static void link_slot_ver(void **slot, Version *v);
/* The kinds of value a version can return: from its own %return sites, and from the versions
 * it goes on to (tail calls, jumps, and the continuations of its calls). Bit F_ANY: any kind. */
/* (A closure's function: 0 none returned yet, -1 several or unknown, else the Fn id.) */
static uint32_t g_kinds_walk;
static int same_fn(int a, int b) { return a == 0 ? b : (b == 0 || a == b) ? a : -1; }
static uint32_t ast_return_kinds(V e, int *fn) {
  if (!IS(e, PAIR)) return 0;
  if (HEAD(e) == s_ret) {
    int fk = (int)NUM(SECOND(e));
    if (fk == F_FN) *fn = same_fn(*fn, IS(TAIL(TAIL(TAIL(e))), PAIR) ? (int)NUM(FOURTH(e)) : -1);
    return 1u << ((fk > F_ANY && fk < KINDS) ? fk : F_ANY);
  }
  if (HEAD(e) == s_tail && NUM(SECOND(e)) == 0) return 1u << F_ANY;  /* to a function known only at run time */
  if (HEAD(e) == s_call) *fn = -1;  /* its continuations may come later: which closures they return isn't known */
  uint32_t kinds = 0;
  for (V l = e; IS(l, PAIR); l = TAIL(l)) kinds |= ast_return_kinds(HEAD(l), fn);
  return kinds;
}
/* The kinds a version can return, and the function of the closures it returns (see same_fn). */
static uint32_t return_kinds_of(Version *v, int *fn) {
  v = ver_active(v);
  if (v->kinds_walk == g_kinds_walk) return 0;  /* already counted on this walk */
  v->kinds_walk = g_kinds_walk;
  if (!v->compiled) { *fn = -1; return 1u << F_ANY; }  /* nothing to read yet */
  uint32_t kinds = ast_return_kinds(v->ast, fn);
  for (int16_t i = 0; i < v->nways; i++)
    if (v->ways[i].kind != WAY_CALL) kinds |= return_kinds_of(v->ways[i].to, fn);
  return kinds;
}
/* The one function whose closures `callee` returns (when it returns closures), or 0. */
static int returned_fn(Version *callee) {
  int fn = 0;
  g_kinds_walk++;
  return_kinds_of(callee, &fn);
  return fn > 0 ? fn : 0;
}
/* Links, ahead of time, the continuation of every known call for each kind its callee can
 * return: the version the EX_RET exit would make on the first return. Returns how many it made. */
static SOME_BUILDS int link_static_returns(void) {
  int made = 0;
  for (int32_t eid = 0; eid < g_nexits; eid++) {
    ExitDesc *ed = &g_exits[eid];
    if (ed->kind != EX_RET || !ed->callee || !ed->ver) continue;
    uint8_t rk = ed->err_or_arity;
    if (!has_static_return_key(ed, rk) || ed->ret_row[rk] != (void *)ed->ret_row_exit) continue;
    int fn = 0;
    g_kinds_walk++;
    if (!(return_kinds_of(ed->callee, &fn) & (1u << rk))) continue;
    if (rk == F_FN && fn <= 0) continue;  /* closures of more than one function: keyed when they come back */
    KeyFacts kf; static_return_key(ed, rk, rk == F_FN ? fn : 0, &kf);
    Version *cont = version_for(ed->caller_fn, ed->cut_point, &kf);
    ed = &g_exits[eid];
    ver_add_way(ed->ver, cont, WAY_OVER, rk);
    link_slot_ver(&ed->ret_row[rk], cont);
    made++;
  }
  return made;
}

static inline void fuse_hot_loop(Version *hot) {
  static CL_TLS unsigned scc_seq;
  Tarjan T = { 0, 0, 0, 0, ++scc_seq };
  tarjan_dfs(&T, hot);
  int cyc = (T.n > 1);
  for (int16_t i = 0; i < hot->nways; i++) if (hot->ways[i].to == hot && may_way(hot, &hot->ways[i])) cyc = 1;
  for (int i = 0; i < T.n; i++) { T.stk[i]->on_stack = 0; T.stk[i]->part_of = T.id; }
  int n = cyc ? T.n : 0;
  if (n <= 0 || n > MAX_SCC_SIZE) { free(T.stk); return; }

  Version *root = 0; int r_np = 9999;
  for (int i = 0; i < n; i++) {
    Version *w = T.stk[i];
    if (w->point != 0) continue;
    int np = 0; for (int16_t k = 0; k < w->key.n; k++) np += w->key.slots[k].promoted;
    if (!root || (w->instead && !root->instead) ||
        (!w->instead == !root->instead && (np < r_np || (np == r_np && (w == hot || (root != hot && ver_times(w) > ver_times(root))))))) {
      root = w; r_np = np;
    }
  }
  if (!root || root->fused_count >= MAX_FUSED) { free(T.stk); return; }
  int alr = 0; for (int i = 0; i < n; i++) alr += (T.stk[i]->inside == root);
  if (alr == n) { free(T.stk); return; }

  Version *lv = calloc(1, sizeof(Version));
  lv->fn = root->fn; lv->point = root->point; lv->key = root->key;
  lv->n_entry = root->n_entry;
  lv->entry_fslots = malloc((size_t)(root->n_entry + 1) * sizeof(int16_t));
  memcpy(lv->entry_fslots, root->entry_fslots, (size_t)root->n_entry * sizeof(int16_t));
  if (!build_version(lv, 1, T.id, root, 0)) { free(lv->entry_fslots); free(lv); free(T.stk); return; }

  lv->id = (int32_t)(++g_ts.nversions);
  if (lv->id >= g_cap_vers) { g_cap_vers = 2 * g_cap_vers; g_vers = realloc(g_vers, (size_t)g_cap_vers * sizeof(Version *)); }
  g_vers[lv->id] = lv;
  lv->compiled = lv->hot_seen = 1;
  if (g_vm.show_loops) show_fused_loop(root, lv, n);
  emit_version_native(lv);

  root->fused_count++; g_ts.nfused++;
  for (int i = 0; i < n; i++) T.stk[i]->inside = root;
  if (root->instead) root->instead->for_ver = 0;
  root->instead = lv; lv->for_ver = root;
  ver_moved(root);
  free(T.stk);
}

/* ============================================================================
 * 4. Direct 3-Category Copy-and-Patch Native Emitter & Exit/PIC Dispatcher
 * ============================================================================ */
#if CL_HAS_JIT
CL_SLOW_CC uint64_t cl_jit_rt(Vm *S, int64_t op, int64_t aux);
#include "stencils.h"

static char g_main_code[MAIN_HOT_CAP + MAIN_RARE_CAP] __attribute__((aligned(65536)));
static int g_main_code_prot;
#if CL_HAS_THREADS
/* JIT resources of one non-main thread. Static (not malloc'd) so stencils can reach the
 * counters and constants with rel32 displacements from the code. */
typedef struct {
  char code[ACTOR_HOT_CAP + ACTOR_RARE_CAP];
  int32_t counters[ACTOR_MAX_CNT];
  double fconst[ACTOR_MAX_FC];
  int prot;
} __attribute__((aligned(65536))) JitHome;
static JitHome g_actor_homes[MAX_ACTOR_SLOTS];  /* one per dedicated actor thread (by slot) */
static JitHome g_worker_homes[TASK_WORKERS];    /* one per task worker thread */
#endif

static CL_TLS char  *g_code;
static CL_TLS size_t g_hot_cap, g_rare_cap;
static CL_TLS int    g_code_ok;
static CL_TLS int   *g_code_prot;  /* this buffer's one-time mprotect flag */
static CL_TLS int    g_worker_idx = -1;

typedef CL_CC uint64_t (*JitFn)(Vm *S, V *fp, V *a, V *b,
  uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3, uint64_t r4, uint64_t x, uint64_t y,
  double f0, double f1, double f2, double f3, double f4, double f5, double fx, double fy);

typedef struct { V op; uint16_t fn_id; int16_t nargs; int32_t line; int64_t aux; } RtCallSite;
static CL_TLS RtCallSite *g_rts;
static CL_TLS int32_t g_nrts, g_cap_rts;

static int32_t new_rts(V op, uint16_t fid, int16_t na, int32_t ln, int64_t aux) {
  if (g_nrts == g_cap_rts) { g_cap_rts = g_cap_rts ? 2 * g_cap_rts : 256; g_rts = realloc(g_rts, (size_t)g_cap_rts * sizeof(RtCallSite)); }
  g_rts[g_nrts] = (RtCallSite){ op, fid, na, ln, aux };
  return g_nrts++;
}

CL_SLOW_CC uint64_t cl_jit_rt(Vm *S, int64_t op, int64_t aux) {
  g_vm.a = S->a; g_vm.b = S->b;
  uint64_t res = NIL;
  switch (op) {
    case RT_PROMOTE_AB:
      res = promote_ab(S->stage[0], P(S->fp[BASE]), g_vm.a, g_vm.b, S->fp + aux);
      g_vm.b = g_vm.out_b; S->a = g_vm.a; S->b = g_vm.b; return res;
    case RT_TIDY: tidy(S, (int)aux); return NIL;
    case RT_GROW:
      res = rt_grow(S->stage[0], S->stage[1], (int)aux, S->fp);
      S->a = g_vm.a; S->b = g_vm.b; return res;
    case RT_CSTR: {
      const char *cs = (const char *)(uintptr_t)S->stage[0];
      res = cs ? str_a(cs, strlen(cs)) : NIL;
      S->a = g_vm.a; S->b = g_vm.b; return res;
    }
    case RT_GROW_F64: {
      double d; memcpy(&d, S->stage + 1, 8);
      res = rt_grow_f64(S->stage[0], d, (int)aux, S->fp);
      S->a = g_vm.a; S->b = g_vm.b; return res;
    }
    case RT_VEC_AT: {
      V v = S->stage[0]; size_t i = (size_t)aux;
      if (i < 1 || i > VEC_LEN(v)) return NIL;
      res = vec_read_elem(v, i - 1);
      S->a = g_vm.a; return res;
    }
    default: break;
  }

  const RtCallSite *s = &g_rts[aux];
  const char *fl = (s->fn_id && g_fns[s->fn_id]) ? g_fns[s->fn_id]->file : g_vm.file;
  switch (op) {
    case RT_GLOBAL: { Cell *c = (Cell *)(uintptr_t)s->aux; res = !c->value ? 0 : c->value; break; }
    case RT_VEC:
      if (s->nargs == 0) res = EMPTY_VEC;
      else {
        V *p = s->aux ? g_vm.b : g_vm.a;
        p[0] = HDR(VEC, (size_t)s->nargs);
        for (int16_t i = 0; i < s->nargs; i++) p[1 + i] = S->stage[i];
        if (s->aux) g_vm.b += 1 + s->nargs; else g_vm.a += 1 + s->nargs;
        res = MAKE_VEC(p, (size_t)s->nargs);
      }
      break;
    case RT_CLOS: {
      uint16_t fid = (uint16_t)(s->aux >> 1);
      int on_b = (int)(s->aux & 1);
      V *p = on_b ? g_vm.b : g_vm.a;
      p[0] = HDR(FN, (size_t)s->nargs); p[1] = (V)(uintptr_t)g_fns[fid];
      for (int16_t i = 0; i < s->nargs; i++) p[2 + i] = S->stage[i];
      if (on_b) g_vm.b += 2 + s->nargs; else g_vm.a += 2 + s->nargs;
      res = (V)(uintptr_t)p;
      break;
    }
    case RT_DEFER_PUSH: g_vm.defers[g_vm.ndefers++] = S->stage[0]; break;
    case RT_DEFER_POP: {
      int cnt = (int)s->aux;
      while (cnt-- > 0 && g_vm.ndefers > 0) {
        V df = g_vm.defers[--g_vm.ndefers], *sa = g_vm.a, *sb = g_vm.b;
        interp_call(df, 0, 0, S->fp, s->nargs);
        poison_mem(sa, g_vm.a); poison_mem(sb, g_vm.b);
        g_vm.a = sa; g_vm.b = sb;
      }
      break;
    }
    case RT_APPLY_MANY: {
      V xs = S->stage[0], av[256]; int n = 0;
      for (V l = xs; l != EMPTY; l = TAIL(l)) av[n++] = HEAD(l);
      res = rt_prim(sym(g_prims[s->aux].name), av, n, fl, s->line, S->fp);
      break;
    }
    case RT_HOST_CALL: {
      uint16_t hfid = (uint16_t)s->aux;
      uint16_t nfns = atomic_load_explicit(&g_nfns, memory_order_acquire);
      Fn *hf = (hfid && hfid <= nfns) ? g_fns[hfid] : 0;
      res = rt_host_call(hf, S->stage[0], S->fp, s->nargs);
      break;
    }
    default:
      res = rt_prim(s->op, (const V *)S->stage, s->nargs, fl, s->line, S->fp);
      break;
  }
  S->a = g_vm.a; S->b = g_vm.b;
  return res;
}

static inline uint64_t flt_bits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }

/* Each OS thread owns its JIT state outright: code buffer, hot counters and float constants
 * (and, in g_ts, the version ids and code offsets that index into them). The owner is picked
 * by *thread* identity -- main, task worker i, or the dedicated thread of actor slot s --
 * never by the Vm currently bound, because tasks swap Vms in and out of the same thread. */
static void jit_thread_init(void) {
  if (g_code) return;
  g_code = g_main_code; g_hot_cap = MAIN_HOT_CAP; g_rare_cap = MAIN_RARE_CAP;
  g_code_prot = &g_main_code_prot;
  g_counters = g_main_counters; g_max_cnt = MAX_COUNTERS;
  g_fconst = g_main_fconst; g_max_fc = 4096;
#if CL_HAS_THREADS
  JitHome *h = g_worker_idx >= 0 ? &g_worker_homes[g_worker_idx]
            : g_actor_thread_slot >= 0 ? &g_actor_homes[g_actor_thread_slot] : 0;
  if (h) {
    g_code = h->code; g_hot_cap = ACTOR_HOT_CAP; g_rare_cap = ACTOR_RARE_CAP; g_code_prot = &h->prot;
    g_counters = h->counters; g_max_cnt = ACTOR_MAX_CNT;
    g_fconst = h->fconst; g_max_fc = ACTOR_MAX_FC;
  }
#endif
}

static int ensure_code_room(void) {
  jit_thread_init();
  if (!g_vm.threaded) {
#if CL_HAS_NATIVE_JIT
    if (g_code_ok == 0) {
      int *pflag = g_code_prot;
      if (!*pflag) {
        if (!mprotect(g_code, g_hot_cap + g_rare_cap, PROT_READ | PROT_WRITE | PROT_EXEC)) *pflag = 1;
      }
      g_code_ok = *pflag ? 1 : -1;
      if (g_code_ok < 0 && g_ts.native_bytes == 0 && g_ts.rare_bytes == 0) {
        g_vm.threaded = 1; g_vm.nregs = CL_TH_NREGS;
      }
    }
    if (!g_vm.threaded && g_code_ok < 0) return 0;
#else
    g_vm.threaded = 1; g_vm.nregs = CL_TH_NREGS;
#endif
  }
  return g_ts.native_bytes < (g_hot_cap - (256<<10)) && g_ts.rare_bytes < (g_rare_cap - (256<<10));
}
#if CL_HAS_NATIVE_JIT
static inline void patch_rel32_raw(char *at, const char *to) { int32_t r = (int32_t)(to - (at + 4)); memcpy(at, &r, 4); }
static inline void patch_i32(char *at, int32_t v)  { memcpy(at, &v, 4); }
static inline void patch_u64(char *at, uint64_t v) { memcpy(at, &v, 8); }
#endif
static inline void patch_code_ver(char *at, const char *to) {
  if (g_vm.threaded) { uint64_t u = (uint64_t)(uintptr_t)to; memcpy(at, &u, 8); }
#if CL_HAS_NATIVE_JIT
  else patch_rel32_raw(at, to);
#endif
}
static inline void patch_rel32(char *at, const char *to) {
  if (g_vm.threaded) {
    uint64_t u = (uint64_t)(uintptr_t)to;
    while (at) {
      uint64_t prev_u; memcpy(&prev_u, at, 8);
      memcpy(at, &u, 8);
      at = (char *)(uintptr_t)prev_u;
    }
    return;
  }
#if CL_HAS_NATIVE_JIT
  while (at) {
    int32_t prev; memcpy(&prev, at, 4);
    patch_rel32_raw(at, to);
    at = prev ? (at + prev) : 0;
  }
#endif
}
static inline int fits_i32(uint64_t v) { int64_t s = (int64_t)v; return s >= INT32_MIN && s <= INT32_MAX; }

static inline char *ver_addr(Version *v)     { v = ver_active(v); return v->native ? v->native : v->stub_door; }
static inline char *ver_ret_addr(Version *v) { v = ver_active(v); return v->ret_native ? v->ret_native : ver_addr(v); }

static void link_jump_ver(char *at, Version *v) {
  PatchSite *ps = malloc(sizeof(PatchSite)); *ps = (PatchSite){ at, 0, v->sites }; v->sites = ps;
  patch_code_ver(at, ver_addr(v));
}
static void link_slot_ver(void **slot, Version *v) {
  PatchSite *ps = malloc(sizeof(PatchSite)); *ps = (PatchSite){ 0, slot, v->sites }; v->sites = ps;
  *slot = (void *)ver_ret_addr(v);
}
static void ver_moved(Version *v) {
  char *a = ver_addr(v), *ra = ver_ret_addr(v);
  for (PatchSite *p = v->sites; p; p = p->next) {
    if (p->code_at) patch_code_ver(p->code_at, a);
    if (p->slot_at) *p->slot_at = (void *)ra;
  }
  if (v->for_ver) ver_moved(v->for_ver);
}
static void stop_counting(Version *v) {
  if (v->native && !v->is_loop) {
    if (g_vm.threaded) {
      uint64_t cur_fn; memcpy(&cur_fn, v->native, 8);
#ifdef __wasm__
      uint64_t hot_w = (uint64_t)st_hot_tick.op_id, nop_w = 0;
#else
      uint64_t hot_w = (uint64_t)(uintptr_t)&th_hot_tick, nop_w = (uint64_t)(uintptr_t)&th_nop2;
#endif
      if (cur_fn == hot_w) {
        memcpy(v->native, &nop_w, 8);
        if (v->point == 0 && v->ret_native == v->native) {
          v->native += 24; v->ret_native = v->native; ver_moved(v);
        }
      }
      return;
    }
#if CL_HAS_NATIVE_JIT
    size_t rem = st_hot_tick.size; char *p = v->native;
    while (rem >= 9) { memcpy(p, "\x66\x0f\x1f\x84\x00\x00\x00\x00\x00", 9); p += 9; rem -= 9; }
    while (rem > 0) *p++ = (char)0x90, rem--;
#endif
  }
}

/* Direct single-pass stencil emitter: copies native bytes OR 1:1 threaded words to `*pp` */
static char *emit_raw(char **pp, const Stencil *st, int32_t x, int32_t y, uint64_t l, Version *tv, int32_t cnt_id) {
  if (g_vm.threaded) {
    char *p = *pp, *jhole = 0;
#ifdef __wasm__
    uint64_t fn = (uint64_t)st->op_id;
#else
    if (!st->th) FAIL("missing threaded stencil handler");
    uint64_t fn = (uint64_t)(uintptr_t)st->th;
#endif
    memcpy(p, &fn, 8);
    p += 8;
    for (uint8_t i = 0; i < st->nth_ops; i++, p += 8) {
      uint64_t w = 0;
      switch (st->th_ops[i]) {
        case 'X': w = (uint64_t)(int64_t)x; memcpy(p, &w, 8); break;
        case 'Y': w = (uint64_t)(int64_t)y; memcpy(p, &w, 8); break;
        case 'L': w = l; memcpy(p, &w, 8); break;
        case '#': w = (uint64_t)(uintptr_t)&g_counters[cnt_id]; memcpy(p, &w, 8); break;
        case 'M': w = flt_bits(g_fconst[cnt_id]); memcpy(p, &w, 8); break;
        case 'V': link_jump_ver(p, tv); break;
        case 'J': w = (uint64_t)(uintptr_t)jhole; memcpy(p, &w, 8); jhole = p; break;
      }
    }
    *pp = p;
    return jhole;
  }
#if CL_HAS_NATIVE_JIT
  char *p = *pp, *jhole = 0;
  *pp += st->size;
  memcpy(p, st->code, st->size);
  for (uint16_t i = 0; i < st->nholes; i++) {
    const Hole *h = &st->holes[i];
    char *at = p + h->at;
    switch (h->hole) {
      case 'N': patch_rel32_raw(at, *pp); break;
      case 'X': patch_i32(at, x + h->add); break;
      case 'Y': patch_i32(at, y + h->add); break;
      case 'L': patch_u64(at, l + (uint64_t)(int64_t)h->add); break;
      case 'F': patch_rel32_raw(at, (const char *)(uintptr_t)cl_jit_rt); break;
      case '#': patch_rel32_raw(at, (const char *)&g_counters[cnt_id]); break;
      case 'M': patch_rel32_raw(at, (const char *)&g_fconst[cnt_id]); break;
      case 'V': link_jump_ver(at, tv); break;
      case 'J': case 'C': {
        int32_t prev = jhole ? (int32_t)(jhole - at) : 0;
        memcpy(at, &prev, 4);
        jhole = at;
        break;
      }
    }
  }
  return jhole;
#else
  (void)pp; (void)st; (void)x; (void)y; (void)l; (void)tv; (void)cnt_id;
  return 0;
#endif
}
#define EMIT(pp, st)           emit_raw((pp), (st), 0, 0, 0, 0, 0)
#define EMIT_X(pp, st, x)      emit_raw((pp), (st), (int32_t)(x), 0, 0, 0, 0)
#define EMIT_XY(pp, st, x, y)  emit_raw((pp), (st), (int32_t)(x), (int32_t)(y), 0, 0, 0)
#define EMIT_L(pp, st, l)      emit_raw((pp), (st), 0, 0, (uint64_t)(l), 0, 0)

static char *emit_cold_raw(const Stencil *st, int32_t x) {
  char *p = g_code + g_hot_cap + g_ts.rare_bytes, *q = p;
  EMIT_X(&q, st, x);
  g_ts.rare_bytes = (size_t)(q - (g_code + g_hot_cap));
  return p;
}

static char *emit_cold_exit(int32_t eid) {
  if (!ensure_code_room()) FAIL("JIT code buffer exhausted");
  return emit_cold_raw(&st_exit, eid);
}
static char *emit_lazy_stub(Version *v) {
  ExitDesc ed; memset(&ed, 0, sizeof ed); ed.kind = EX_COMPILE; ed.ver = v;
  return emit_cold_exit(new_exit(ed));
}

static void emit_const_x(char **hp, V c) {
  if (fits_i32(c)) EMIT_X(hp, &st_imm32_x, (int32_t)(int64_t)c); else EMIT_L(hp, &st_imm64_x, c);
}
static void emit_const_y(char **hp, V c) {
  if (fits_i32(c)) EMIT_X(hp, &st_imm32_y, (int32_t)(int64_t)c); else EMIT_L(hp, &st_imm64_y, c);
}
static void emit_atom_x(char **hp, const Version *v, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) { emit_const_x(hp, cv); return; }
  Home h = v->homes[SLOT_ID(a)];
  if (h.kind == H_REG) EMIT(hp, tbl_get_x[h.loc]);
  else if (h.kind == H_SPILL) EMIT_X(hp, &st_load_x, h.loc * 8);
}
static void emit_atom_y(char **hp, const Version *v, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) { emit_const_y(hp, cv); return; }
  Home h = v->homes[SLOT_ID(a)];
  if (h.kind == H_REG) EMIT(hp, tbl_get_y[h.loc]);
  else if (h.kind == H_SPILL) EMIT_X(hp, &st_load_y, h.loc * 8);
}
static void emit_store_x(char **hp, Home dst) {
  if (dst.kind == H_REG) EMIT(hp, tbl_put_x[dst.loc]);
  else if (dst.kind == H_SPILL) EMIT_X(hp, &st_store_x, dst.loc * 8);
}
static void emit_fatom_fx(char **hp, const Version *v, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) { EMIT_L(hp, &st_fimm64_fx, flt_bits(flt_val(cv))); return; }
  Home h = v->homes[SLOT_ID(a)];
  if (h.kind == H_FREG) EMIT(hp, tbl_get_fx[h.loc]);
  else if (h.kind == H_FSPILL) EMIT_X(hp, &st_fload_fx, h.loc * 8);
}
static void emit_fatom_fy(char **hp, const Version *v, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) { EMIT_L(hp, &st_fimm64_fy, flt_bits(flt_val(cv))); return; }
  Home h = v->homes[SLOT_ID(a)];
  if (h.kind == H_FREG) EMIT(hp, tbl_get_fy[h.loc]);
  else if (h.kind == H_FSPILL) EMIT_X(hp, &st_fload_fy, h.loc * 8);
}
static void emit_store_fx(char **hp, Home dst) {
  if (dst.kind == H_FREG) EMIT(hp, tbl_put_fx[dst.loc]);
  else if (dst.kind == H_FSPILL) EMIT_X(hp, &st_fstore_fx, dst.loc * 8);
}

/* Conflict-free parallel move emitter across `r0..r4`, `f0..f5`, and `fp[k]` (uses `S->stage` to break cycles!) */
typedef struct { Home dst, src; V cval; uint8_t is_c; } PMv;
static int same_h(Home a, Home b) { return a.kind == b.kind && a.loc == b.loc; }
static int home_alias(Home a, Home b) {
  if (same_h(a, b)) return 1;
  return (a.kind == H_SPILL || a.kind == H_FSPILL) && (b.kind == H_SPILL || b.kind == H_FSPILL) && a.loc == b.loc;
}

static void emit_one_pmv(char **hp, Home d, uint8_t ic, Home s, V c) {
  if (!ic && same_h(d, s)) return;
  if (d.kind == H_FREG) {
    if (ic) {
      int32_t fid = intern_fconst(flt_val(c));
      if (fid >= 0) emit_raw(hp, tbl_fmov_fm[d.loc], 0, 0, 0, 0, fid);
      else EMIT_L(hp, tbl_fimm64_f[d.loc], flt_bits(flt_val(c)));
    }
    else if (s.kind == H_FREG) EMIT(hp, tbl_fmov_ff[d.loc][s.loc]);
    else if (s.kind == H_FSPILL) EMIT_X(hp, tbl_fload_f[d.loc], s.loc * 8);
    else { EMIT_X(hp, &st_funstage_fx, s.loc * 8); EMIT(hp, tbl_put_fx[d.loc]); }
  } else if (d.kind == H_FSPILL) {
    if (ic) { EMIT_L(hp, &st_fimm64_fx, flt_bits(flt_val(c))); EMIT_X(hp, &st_fstore_fx, d.loc * 8); }
    else if (s.kind == H_FREG) EMIT_X(hp, tbl_fstore_f[s.loc], d.loc * 8);
    else if (s.kind == H_FSPILL) { EMIT_X(hp, &st_fload_fx, s.loc * 8); EMIT_X(hp, &st_fstore_fx, d.loc * 8); }
    else { EMIT_X(hp, &st_funstage_fx, s.loc * 8); EMIT_X(hp, &st_fstore_fx, d.loc * 8); }
  } else if (d.kind == H_REG) {
    if (ic) {
      if (fits_i32(c)) EMIT_X(hp, tbl_imm32_r[d.loc], (int32_t)(int64_t)c);
      else EMIT_L(hp, tbl_imm64_r[d.loc], c);
    } else if (s.kind == H_REG) EMIT(hp, tbl_mov_rr[d.loc][s.loc]);
    else if (s.kind == H_SPILL) EMIT_X(hp, tbl_load_r[d.loc], s.loc * 8);
    else { EMIT_X(hp, &st_unstage_x, s.loc * 8); EMIT(hp, tbl_put_x[d.loc]); }
  } else {
    if (ic) { emit_const_x(hp, c); EMIT_X(hp, &st_store_x, d.loc * 8); }
    else if (s.kind == H_REG) EMIT_X(hp, tbl_store_r[s.loc], d.loc * 8);
    else if (s.kind == H_SPILL) { EMIT_X(hp, &st_load_x, s.loc * 8); EMIT_X(hp, &st_store_x, d.loc * 8); }
    else { EMIT_X(hp, &st_unstage_x, s.loc * 8); EMIT_X(hp, &st_store_x, d.loc * 8); }
  }
}

static void pmv_dfs(char **hp, PMv *m, uint8_t *st, int n, int i, int *stg) {
  if (!m[i].is_c && same_h(m[i].dst, m[i].src)) { st[i] = 2; return; }
  st[i] = 1;
  for (int j = 0; j < n; j++) {
    if (j != i && st[j] != 2 && !m[j].is_c && home_alias(m[j].src, m[i].dst)) {
      if (st[j] == 0) pmv_dfs(hp, m, st, n, j, stg);
      else if (st[j] == 1) {
        int slot = 48 + ((*stg)++ & 63);
        if (is_fhome(m[j].src)) {
          if (m[j].src.kind == H_FREG) EMIT(hp, tbl_get_fx[m[j].src.loc]);
          else EMIT_X(hp, &st_fload_fx, m[j].src.loc * 8);
          EMIT_X(hp, &st_fstage_fx, slot * 8);
          m[j].src = (Home){ H_FSTG, (int16_t)slot };
        } else {
          if (m[j].src.kind == H_REG) EMIT(hp, tbl_get_x[m[j].src.loc]);
          else EMIT_X(hp, &st_load_x, m[j].src.loc * 8);
          EMIT_X(hp, &st_stage_x, slot * 8);
          m[j].src = (Home){ H_NONE, (int16_t)slot };
        }
      }
    }
  }
  emit_one_pmv(hp, m[i].dst, m[i].is_c, m[i].src, m[i].cval);
  st[i] = 2;
}

static void emit_pmoves(char **hp, PMv *m, int n) {
  uint8_t st[256] = {0};
  int stg = 0;
  for (int i = 0; i < n; i++) if (!st[i]) pmv_dfs(hp, m, st, n, i, &stg);
}
static PMv atom_pmv(const Version *v, Home dst, V a) {
  V cv; int gr;
  if (atom_is_const(a, &cv, &gr)) return (PMv){ dst, {0,0}, cv, 1 };
  return (PMv){ dst, v->homes[SLOT_ID(a)], 0, 0 };
}

static char *emit_err_stub(const Version *v, uint8_t err_k, const char *who, V a1, V a2, int32_t ln) {
  ExitDesc ed; memset(&ed, 0, sizeof ed);
  ed.kind = EX_ERR; ed.err_or_arity = err_k; ed.who = who; ed.caller_fn = v->fn; ed.line = ln;
  ed.nargs = 2;
  ed.arg_homes = calloc(2, sizeof(Home)); ed.arg_consts = calloc(2, sizeof(V)); ed.arg_is_const = calloc(2, 1);
  V ops[2] = { a1, a2 };
  for (int i = 0; i < 2; i++) {
    V cv; int gr;
    if (atom_is_const(ops[i], &cv, &gr)) { ed.arg_is_const[i] = 1; ed.arg_consts[i] = cv; }
    else if (IS_SLOT(ops[i])) ed.arg_homes[i] = v->homes[SLOT_ID(ops[i])];
  }
  return emit_cold_exit(new_exit(ed));
}

static ExitDesc make_exit_from_list(Version *owner, const Version *u_ver, uint8_t kind, V cal, V args_l, V frames_l, int32_t ln) {
  ExitDesc ed; memset(&ed, 0, sizeof ed);
  ed.kind = kind; ed.ver = owner; ed.caller_fn = u_ver->fn; ed.line = ln;
  V cv; int gr;
  if (atom_is_const(cal, &cv, &gr)) { ed.callee_is_const = 1; ed.callee_const = cv; }
  else if (IS_SLOT(cal)) ed.callee_home = u_ver->homes[SLOT_ID(cal)];

  int na = list_len(args_l);
  ed.nargs = (int16_t)na;
  if (na > 0) {
    ed.arg_homes = calloc((size_t)na, sizeof(Home));
    ed.arg_consts = calloc((size_t)na, sizeof(V));
    ed.arg_is_const = calloc((size_t)na, 1);
    int i = 0;
    for (V l = args_l; l != EMPTY; l = TAIL(l), i++) {
      if (atom_is_const(HEAD(l), &cv, &gr)) { ed.arg_is_const[i] = (uint8_t)(gr ? 2 : 1); ed.arg_consts[i] = cv; }
      else ed.arg_homes[i] = u_ver->homes[SLOT_ID(HEAD(l))];
    }
  }
  int nf = list_len(frames_l);
  ed.nframes = (int16_t)nf;
  if (nf > 0) {
    ed.frames = calloc((size_t)nf, sizeof *ed.frames);
    int f = 0;
    for (V fl = frames_l; fl != EMPTY; fl = TAIL(fl), f++) {
      V fr = HEAD(fl), lv = FOURTH(fr);
      int nl = list_len(lv);
      ed.frames[f].caller_fn_id = (uint16_t)NUM(HEAD(fr));
      ed.frames[f].ret_point = (int16_t)NUM(SECOND(fr));
      ed.frames[f].swap_mode = (uint8_t)NUM(THIRD(fr));
      ed.frames[f].n_live = (int16_t)nl;
      if (nl > 0) {
        ed.frames[f].homes = calloc((size_t)nl, sizeof(Home));
        ed.frames[f].consts = calloc((size_t)nl, sizeof(V));
        ed.frames[f].is_const = calloc((size_t)nl, 1);
        int k = 0;
        for (V ll = lv; ll != EMPTY; ll = TAIL(ll), k++) {
          if (atom_is_const(HEAD(ll), &cv, &gr)) { ed.frames[f].is_const[k] = 1; ed.frames[f].consts[k] = cv; }
          else ed.frames[f].homes[k] = u_ver->homes[SLOT_ID(HEAD(ll))];
        }
      }
    }
  }
  return ed;
}

/* A call's continuation for a returned value of kind rk has a static key when the caller's
 * live facts were saved at the call: those facts, with the result slot of kind rk (and, for a
 * closure, its function: then only when the callee returns closures of that function alone). */
static int has_static_return_key(const ExitDesc *ed, uint8_t rk) {
  (void)rk;
  return ed->ver != 0 && ed->saved_kf.n == ed->caller_fn->cuts[ed->cut_point].n_live;
}
static void static_return_key(const ExitDesc *ed, uint8_t rk, int fn, KeyFacts *kf) {
  const Cut *rc = &ed->caller_fn->cuts[ed->cut_point];
  kf_init(kf, rc->n_live);
  memcpy(kf->slots, ed->saved_kf.slots, (size_t)rc->n_live * sizeof *kf->slots);
  int16_t kr = -1, rr = -1;
  for (int16_t k = 0; k < rc->n_live; k++) {
    if (rc->live[k] == rc->ret_dst) {
      kr = k;
      kf->slots[k] = (SlotFact){ rk, 0, (uint8_t)is_unboxed_fact(rk), (uint16_t)fn, (uint16_t)k, 0 };
    } else if (kr >= 0 && kf->slots[k].same_idx == (uint16_t)kr) {
      if (rr < 0) rr = k;
      kf->slots[k].same_idx = (uint16_t)rr;
    }
  }
}
static void **make_ret_row(Version *owner, Fn *cfn, int16_t rpt, int32_t ckf_id, Version *callee) {
  void **row = calloc(KINDS, sizeof(void *));
  for (int fk = 0; fk < KINDS; fk++) {
    ExitDesc ed; memset(&ed, 0, sizeof ed);
    ed.kind = EX_RET; ed.err_or_arity = (uint8_t)fk; ed.ver = owner; ed.caller_fn = cfn;
    ed.cut_point = rpt; ed.ret_row = row; ed.callee = callee;
    if (ckf_id >= 0 && ckf_id < g_ncall_kfs) ed.saved_kf = g_call_kfs[ckf_id];
    int32_t eid = new_exit(ed);
    row[fk] = (void *)emit_cold_exit(eid);
    g_exits[eid].ret_row_exit = row[fk];
  }
  return row;
}

static inline int icmp_idx(V op) {
  return op==s_ilt ? 0 : op==s_ile ? 1 : op==s_igt ? 2 : op==s_ige ? 3 : op==s_ieq ? 4 : op==s_ine ? 5 : -1;
}
static inline int fcmp_idx(V op) {
  return op==s_flt ? 0 : op==s_fle ? 1 : op==s_fgt ? 2 : op==s_fge ? 3 : op==s_feq ? 4 : op==s_fne ? 5 : -1;
}
static inline int fbin_idx(V op) {
  return op==s_fadd ? 0 : op==s_fsub ? 1 : op==s_fmul ? 2 : op==s_fdiv ? 3 : -1;
}

/* Emits branch-on-false for `cond`, returning the `rel32` / tape hole to patch */
static void emit_rhs_into(char **hp, const Version *v, Home dst, V rhs);
static void emit_term_ast(char **hp, Version *v, const char *loop_top, V e);

static char *emit_cond_false(char **hp, const Version *v, V cond) {
  if (!IS(cond, PAIR) || HEAD(cond) == s_quote || HEAD(cond) == s_green) {
    emit_atom_x(hp, v, cond);
    return EMIT(hp, &st_br_not_truthy);
  }
  V op = HEAD(cond);
  if (op == s_uempty) {
    V a = SECOND(cond);
    if (IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG) return EMIT(hp, tbl_br_not_empty_r[v->homes[SLOT_ID(a)].loc]);
    emit_atom_x(hp, v, a); return EMIT(hp, &st_br_not_empty);
  }
  if (op == s_ufalse) { emit_atom_x(hp, v, SECOND(cond)); return EMIT(hp, &st_br_not_false); }
  if (op == s_utype) {
    int fk = (int)NUM(THIRD(cond));
    V a = SECOND(cond);
    if (fk == F_INT && IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG)
      return EMIT(hp, tbl_br_not_int_r[v->homes[SLOT_ID(a)].loc]);
    emit_atom_x(hp, v, a);
    return EMIT(hp, fk==F_INT ? &st_br_not_int : fk==F_LIST ? &st_br_not_list
                  : fk==F_STR ? &st_br_not_str : fk==F_FN   ? &st_br_not_fn
                  : fk==F_FLT ? &st_br_not_flt : &st_br_not_vec);
  }
  int fc = fcmp_idx(op);
  if (fc >= 0) {
    static const Stencil *const (*const f_ff[6])[6] = {
      tbl_br_nflt_ff, tbl_br_nfle_ff, tbl_br_nfgt_ff, tbl_br_nfge_ff, tbl_br_nfeq_ff, tbl_br_nfne_ff
    };
    static const Stencil *const f_xy[6] = {
      &st_br_nflt, &st_br_nfle, &st_br_nfgt, &st_br_nfge, &st_br_nfeq, &st_br_nfne
    };
    V a = SECOND(cond), b = THIRD(cond);
    if (IS_SLOT(a) && IS_SLOT(b) && v->homes[SLOT_ID(a)].kind == H_FREG && v->homes[SLOT_ID(b)].kind == H_FREG)
      return EMIT(hp, f_ff[fc][v->homes[SLOT_ID(a)].loc][v->homes[SLOT_ID(b)].loc]);
    emit_fatom_fx(hp, v, a); emit_fatom_fy(hp, v, b);
    return EMIT(hp, f_xy[fc]);
  }
  int ic = icmp_idx(op);
  if (ic >= 0) {
    static const Stencil *const *const i_ri[6] = {
      tbl_br_nilt_ri, tbl_br_nile_ri, tbl_br_nigt_ri, tbl_br_nige_ri, tbl_br_nieq_ri, tbl_br_nine_ri
    };
    static const Stencil *const i_xi[6] = {
      &st_br_nilt_i, &st_br_nile_i, &st_br_nigt_i, &st_br_nige_i, &st_br_nieq_i, &st_br_nine_i
    };
    static const Stencil *const (*const i_rr[6])[5] = {
      tbl_br_nilt_rr, tbl_br_nile_rr, tbl_br_nigt_rr, tbl_br_nige_rr, tbl_br_nieq_rr, tbl_br_nine_rr
    };
    static const Stencil *const i_xy[6] = {
      &st_br_nilt, &st_br_nile, &st_br_nigt, &st_br_nige, &st_br_nieq, &st_br_nine
    };
    V a = SECOND(cond), b = THIRD(cond), cv; int gr;
    if (atom_is_const(b, &cv, &gr) && fits_i32(cv)) {
      if (IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG)
        return EMIT_X(hp, i_ri[ic][v->homes[SLOT_ID(a)].loc], (int32_t)(int64_t)cv);
      emit_atom_x(hp, v, a);
      return EMIT_X(hp, i_xi[ic], (int32_t)(int64_t)cv);
    }
    if (atom_is_const(a, &cv, &gr) && fits_i32(cv)) {
      int sw_ic = (ic < 4) ? (ic ^ 2) : ic;
      if (IS_SLOT(b) && v->homes[SLOT_ID(b)].kind == H_REG)
        return EMIT_X(hp, i_ri[sw_ic][v->homes[SLOT_ID(b)].loc], (int32_t)(int64_t)cv);
      emit_atom_x(hp, v, b);
      return EMIT_X(hp, i_xi[sw_ic], (int32_t)(int64_t)cv);
    }
    if (IS_SLOT(a) && IS_SLOT(b) && v->homes[SLOT_ID(a)].kind == H_REG && v->homes[SLOT_ID(b)].kind == H_REG)
      return EMIT(hp, i_rr[ic][v->homes[SLOT_ID(a)].loc][v->homes[SLOT_ID(b)].loc]);
    emit_atom_x(hp, v, a); emit_atom_y(hp, v, b);
    return EMIT(hp, i_xy[ic]);
  }
  /* Arbitrary expression condition: evaluate into `x`, branch on `!TRUTHY(x)` */
  emit_rhs_into(hp, v, (Home){ H_NONE, -1 }, cond);
  return EMIT(hp, &st_br_not_truthy);
}

/* Unrolls prefix `%guard`, `%scope-open`, and `let` bindings before a core expression/terminator */
static V emit_prefix(char **hp, const Version *v, V e) {
  while (IS(e, PAIR)) {
    V h = HEAD(e);
    if (h == s_guard) {
      V gk = SECOND(e), ga = THIRD(e), gw = FOURTH(e);
      emit_atom_x(hp, v, ga);
      const Stencil *gs = (gk == s_g_int)  ? &st_br_not_int
                        : (gk == s_g_flt)  ? &st_br_not_flt
                        : (gk == s_g_cstr) ? &st_br_not_cstr
                        : (gk == s_g_ptr)  ? &st_br_not_ptr
                        : (gk == s_g_list) ? &st_br_not_list
                        : (gk == s_g_vec)  ? &st_br_not_vec : &st_br_not_pair;
      uint8_t ek = (gk == s_g_int) ? ERR_INT1 : (gk == s_g_flt) ? ERR_FLT1 : (gk == s_g_cstr) ? ERR_CSTR
                 : (gk == s_g_ptr) ? ERR_PTR : (gk == s_g_vec) ? ERR_VEC : ERR_LIST;
      char *gh = EMIT(hp, gs);
      const char *who = IS(gw, PAIR) ? S_SYM(HEAD(gw))->text : "cons";
      int32_t ln = IS(gw, PAIR) ? (int32_t)NUM(SECOND(gw)) : (int32_t)NUM(gw);
      patch_rel32(gh, emit_err_stub(v, ek, who, ga, ga, ln));
      e = list_at(e, 4);
    } else if (h == s_scope_o) {
      int sw = (int)NUM(SECOND(e));
      Home h1 = v->homes[SLOT_ID(THIRD(e))];
      if (sw) {
        Home h2 = v->homes[SLOT_ID(FOURTH(e))];
        EMIT(hp, &st_scope_open_swap); emit_store_x(hp, h1);
        if (h2.kind == H_REG) EMIT(hp, tbl_put_y[h2.loc]); else EMIT_X(hp, &st_store_y, h2.loc * 8);
      } else { EMIT(hp, &st_scope_open_same); emit_store_x(hp, h1); }
      e = list_at(e, 4);
    } else if (h == s_let) {
      emit_rhs_into(hp, v, v->homes[SLOT_ID(SECOND(e))], THIRD(e));
      e = FOURTH(e);
    } else break;
  }
  return e;
}

/* Evaluates `rhs` into `x`/`fx` and stores into `dst` (when `dst.kind != H_NONE`) */
static void emit_rhs_into(char **hp, const Version *v, Home dst, V rhs) {
  rhs = emit_prefix(hp, v, rhs);
  if (!IS(rhs, PAIR) || HEAD(rhs) == s_quote || HEAD(rhs) == s_green) {
    V cv; int gr;
    if (is_fhome(dst)) {
      if (dst.kind == H_FREG && atom_is_const(rhs, &cv, &gr)) { emit_one_pmv(hp, dst, 1, (Home){0,0}, cv); return; }
      if (dst.kind == H_FREG && IS_SLOT(rhs) && v->homes[SLOT_ID(rhs)].kind == H_FREG) {
        emit_one_pmv(hp, dst, 0, v->homes[SLOT_ID(rhs)], 0); return;
      }
      emit_fatom_fx(hp, v, rhs); emit_store_fx(hp, dst); return;
    }
    if (dst.kind == H_REG && atom_is_const(rhs, &cv, &gr)) { emit_one_pmv(hp, dst, 1, (Home){0,0}, cv); return; }
    if (dst.kind == H_REG && IS_SLOT(rhs) && v->homes[SLOT_ID(rhs)].kind == H_REG) {
      emit_one_pmv(hp, dst, 0, v->homes[SLOT_ID(rhs)], 0); return;
    }
    emit_atom_x(hp, v, rhs); emit_store_x(hp, dst); return;
  }
  V h = HEAD(rhs);
  if (h == s_exit || h == s_promote || h == s_call || h == s_tail || h == s_jver || h == s_ret) {
    emit_term_ast(hp, (Version *)v, 0, rhs);
    return;
  }
  if (h == s_if) {
    char *fh = emit_cond_false(hp, v, SECOND(rhs));
    emit_rhs_into(hp, v, dst, THIRD(rhs));
    char *jh = EMIT(hp, &st_jump);
    patch_rel32(fh, *hp);
    emit_rhs_into(hp, v, dst, FOURTH(rhs));
    patch_rel32(jh, *hp);
    return;
  }
  if (h == s_scope_c) {
    int sw = (int)NUM(SECOND(rhs));
    if (sw) {
      emit_atom_x(hp, v, FOURTH(rhs));
      emit_atom_y(hp, v, list_at(rhs, 4));
      EMIT(hp, &st_scope_close_swap);
    } else {
      emit_atom_x(hp, v, FOURTH(rhs));
      EMIT(hp, &st_scope_close_same);
    }
    if (is_fhome(dst)) { emit_fatom_fx(hp, v, THIRD(rhs)); emit_store_fx(hp, dst); }
    else { emit_atom_x(hp, v, THIRD(rhs)); emit_store_x(hp, dst); }
    return;
  }
  int fb = fbin_idx(h);
  if (fb >= 0) {
    static const Stencil *const (*const f_ff[4])[6] = { tbl_fadd_ff, tbl_fsub_ff, tbl_fmul_ff, tbl_fdiv_ff };
    static const Stencil *const *const  f_fm[4]     = { tbl_fadd_fm, tbl_fsub_fm, tbl_fmul_fm, tbl_fdiv_fm };
    static const Stencil *const *const  f_fx[4]     = { tbl_fadd_fx, tbl_fsub_fx, tbl_fmul_fx, tbl_fdiv_fx };
    static const Stencil *const         f_xy[4]     = { &st_fadd,    &st_fsub,    &st_fmul,    &st_fdiv    };
    V a = SECOND(rhs), b = THIRD(rhs);
    int comm = (fb == 0 || fb == 2);
    if (dst.kind == H_FREG) {
      int d = dst.loc;
      int ra = (IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_FREG) ? v->homes[SLOT_ID(a)].loc : -1;
      int rb = (IS_SLOT(b) && v->homes[SLOT_ID(b)].kind == H_FREG) ? v->homes[SLOT_ID(b)].loc : -1;
      if (ra >= 0 && rb >= 0 && (d != rb || d == ra || comm)) {
        if (comm && d == rb && d != ra) { int t = ra; ra = rb; rb = t; }
        if (d != ra) EMIT(hp, tbl_fmov_ff[d][ra]);
        EMIT(hp, f_ff[fb][d][rb]);
        return;
      }
      if (comm && rb >= 0 && ra < 0) { V t = a; a = b; b = t; ra = rb; rb = -1; }
      if (ra >= 0 && rb < 0) {
        V cv; int gr;
        if (atom_is_const(b, &cv, &gr) && IS(cv, FLT)) {
          int32_t fid = intern_fconst(flt_val(cv));
          if (fid >= 0) {
            if (d != ra) EMIT(hp, tbl_fmov_ff[d][ra]);
            emit_raw(hp, f_fm[fb][d], 0, 0, 0, 0, fid);
            return;
          }
        }
        emit_fatom_fx(hp, v, b);
        if (d != ra) EMIT(hp, tbl_fmov_ff[d][ra]);
        EMIT(hp, f_fx[fb][d]);
        return;
      }
    }
    emit_fatom_fx(hp, v, a); emit_fatom_fy(hp, v, b);
    EMIT(hp, f_xy[fb]);
    emit_store_fx(hp, dst);
    return;
  }
  if (h == s_idiv_f) {
    emit_atom_x(hp, v, SECOND(rhs)); emit_atom_y(hp, v, THIRD(rhs));
    EMIT(hp, &st_idiv_f);
    emit_store_fx(hp, dst);
    return;
  }
  if (h == s_fsqrt) {
    V a = SECOND(rhs);
    if (dst.kind == H_FREG && IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_FREG) {
      EMIT(hp, tbl_fsqrt_ff[dst.loc][v->homes[SLOT_ID(a)].loc]); return;
    }
    emit_fatom_fx(hp, v, a); EMIT(hp, &st_fsqrt); emit_store_fx(hp, dst); return;
  }
  if (h == s_itof) {
    V a = SECOND(rhs);
    if (dst.kind == H_FREG && IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG) {
      EMIT(hp, tbl_itof_fr[dst.loc][v->homes[SLOT_ID(a)].loc]); return;
    }
    emit_atom_x(hp, v, a); EMIT(hp, &st_itof); emit_store_fx(hp, dst); return;
  }
  if (h == s_ftoi) {
    V a = SECOND(rhs); int32_t ln = (int32_t)NUM(THIRD(rhs));
    emit_fatom_fx(hp, v, a);
    char *oh = EMIT(hp, &st_ftoi);
    patch_rel32(oh, emit_err_stub(v, ERR_FRANGE, "int", a, a, ln));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_box_flt || h == s_box_flt_b) {
    emit_fatom_fx(hp, v, SECOND(rhs));
    EMIT(hp, h == s_box_flt ? &st_box_flt_a : &st_box_flt_b);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_unbox_flt) {
    emit_atom_x(hp, v, SECOND(rhs)); EMIT(hp, &st_unbox_flt); emit_store_fx(hp, dst); return;
  }
  if (fcmp_idx(h) >= 0) {
    static const Stencil *const fs[6] = { &st_flt, &st_fle, &st_fgt, &st_fge, &st_feq, &st_fne };
    emit_fatom_fx(hp, v, SECOND(rhs)); emit_fatom_fy(hp, v, THIRD(rhs));
    EMIT(hp, fs[fcmp_idx(h)]);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_iadd || h == s_isub || h == s_imul) {
    V a = SECOND(rhs), b = THIRD(rhs), cv; int gr;
    if (h != s_isub && atom_is_const(a, &cv, &gr) && IS_INT(cv)) { V t = a; a = b; b = t; }
    if (dst.kind == H_REG) {
      int d = dst.loc;
      if (atom_is_const(b, &cv, &gr) && IS_INT(cv) && IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG) {
        int64_t sc = (h == s_imul) ? NUM(cv) : (h == s_isub ? -(int64_t)(cv - 1) : (int64_t)(cv - 1));
        if (sc >= INT32_MIN && sc <= INT32_MAX) {
          EMIT_X(hp, h == s_imul ? tbl_imul_rri[d][v->homes[SLOT_ID(a)].loc] : tbl_iadd_rri[d][v->homes[SLOT_ID(a)].loc], (int32_t)sc);
          return;
        }
      }
      if (IS_SLOT(a) && IS_SLOT(b) && v->homes[SLOT_ID(a)].kind == H_REG && v->homes[SLOT_ID(b)].kind == H_REG) {
        int ra = v->homes[SLOT_ID(a)].loc, rb = v->homes[SLOT_ID(b)].loc;
        EMIT(hp, h==s_iadd ? tbl_iadd_rrr[d][ra][rb] : h==s_isub ? tbl_isub_rrr[d][ra][rb] : tbl_imul_rrr[d][ra][rb]);
        return;
      }
    }
    int done = 0;
    if (atom_is_const(b, &cv, &gr) && IS_INT(cv)) {
      int64_t sc = (h == s_imul) ? NUM(cv) : (h == s_isub ? -(int64_t)(cv - 1) : (int64_t)(cv - 1));
      if (sc >= INT32_MIN && sc <= INT32_MAX) {
        emit_atom_x(hp, v, a);
        EMIT_X(hp, h == s_imul ? &st_imul_i : &st_iadd_i, (int32_t)sc);
        done = 1;
      }
    }
    if (!done) {
      emit_atom_x(hp, v, a); emit_atom_y(hp, v, b);
      EMIT(hp, h==s_iadd ? &st_iadd : h==s_isub ? &st_isub : &st_imul);
    }
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_idiv || h == s_imod) {
    V a = SECOND(rhs), b = THIRD(rhs), cv; int gr;
    int32_t ln = (int32_t)NUM(FOURTH(rhs));
    if (!(atom_is_const(b, &cv, &gr) && IS_INT(cv) && NUM(cv) != 0)) {
      emit_atom_x(hp, v, b);
      char *zh = EMIT_X(hp, &st_br_nine_i, (int32_t)INT(0));
      patch_rel32(zh, emit_err_stub(v, ERR_DIV0, h == s_idiv ? "div" : "%", a, b, ln));
    }
    emit_atom_x(hp, v, a); emit_atom_y(hp, v, b);
    EMIT(hp, h == s_idiv ? &st_idiv : &st_imod);
    emit_store_x(hp, dst);
    return;
  }
  if (icmp_idx(h) >= 0) {
    static const Stencil *const is[6] = { &st_ilt, &st_ile, &st_igt, &st_ige, &st_ieq, &st_ine };
    emit_atom_x(hp, v, SECOND(rhs)); emit_atom_y(hp, v, THIRD(rhs));
    EMIT(hp, is[icmp_idx(h)]);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_utype) {
    char *fh = emit_cond_false(hp, v, rhs);
    emit_const_x(hp, TRUE);
    char *jh = EMIT(hp, &st_jump);
    patch_rel32(fh, *hp);
    emit_const_x(hp, FALSE);
    patch_rel32(jh, *hp);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_uhead || h == s_utail || h == s_uempty || h == s_uveclen || h == s_ustrlen) {
    V a = SECOND(rhs);
    if ((h == s_uhead || h == s_utail) && dst.kind == H_REG && IS_SLOT(a) && v->homes[SLOT_ID(a)].kind == H_REG) {
      EMIT(hp, (h == s_uhead ? tbl_head_rr : tbl_tail_rr)[dst.loc][v->homes[SLOT_ID(a)].loc]);
      return;
    }
    emit_atom_x(hp, v, a);
    EMIT(hp, h==s_uhead ? &st_head : h==s_utail ? &st_tail : h==s_uempty ? &st_empty_p
           : h==s_uveclen ? &st_vec_len : &st_str_len);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_uvecnth_f64) {
    V a0 = SECOND(rhs), a1 = THIRD(rhs), who = FOURTH(rhs);
    int32_t ln = (int32_t)NUM(list_at(rhs, 4));
    emit_atom_x(hp, v, a0); emit_atom_y(hp, v, a1);
    char *bh = EMIT(hp, &st_vec_at_f64);
    patch_rel32(bh, emit_err_stub(v, ERR_FLT, IS(who, SYM) ? S_SYM(who)->text : "nth", a0, a1, ln));
    emit_store_fx(hp, dst);
    return;
  }
  if (h == s_ustrnth) {
    emit_atom_x(hp, v, SECOND(rhs)); emit_atom_y(hp, v, THIRD(rhs));
    EMIT(hp, &st_str_at);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_uvecnth) {
    V a0 = SECOND(rhs), a1 = THIRD(rhs), cv; int gr;
    if (dst.kind == H_REG && IS_SLOT(a0) && v->homes[SLOT_ID(a0)].kind == H_REG &&
        atom_is_const(a1, &cv, &gr) && IS_INT(cv) && NUM(cv) >= 1 && NUM(cv) <= INT32_MAX) {
      if (!ensure_code_room()) FAIL("JIT code buffer exhausted");
      int32_t idx = (int32_t)NUM(cv);
      int rs = v->homes[SLOT_ID(a0)].loc;
      char *sh = EMIT_X(hp, tbl_vec_at_ci[dst.loc][rs], idx);
      char *cold = g_code + g_hot_cap + g_ts.rare_bytes, *q = cold;
      EMIT(&q, tbl_get_x[rs]); EMIT_X(&q, &st_stage_x, 0);
      EMIT_XY(&q, &st_rt_call, RT_VEC_AT, idx);
      EMIT(&q, tbl_put_x[dst.loc]);
      char *retj = EMIT(&q, &st_jump);
      patch_rel32(retj, *hp);
      g_ts.rare_bytes = (size_t)(q - (g_code + g_hot_cap));
      patch_rel32(sh, cold);
      return;
    }
    emit_atom_x(hp, v, a0); emit_atom_y(hp, v, a1);
    char *bh = EMIT(hp, &st_br_not_vec_bounds);
    EMIT(hp, &st_vec_at);
    char *jh = EMIT(hp, &st_jump);
    patch_rel32(bh, *hp);
    emit_const_x(hp, NIL);
    patch_rel32(jh, *hp);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_upval) {
    V a0 = SECOND(rhs);
    if (dst.kind == H_REG && IS_SLOT(a0) && v->homes[SLOT_ID(a0)].kind == H_REG) {
      EMIT_X(hp, tbl_upval_rr[dst.loc][v->homes[SLOT_ID(a0)].loc], (int32_t)(16 + 8 * NUM(THIRD(rhs))));
      return;
    }
    emit_atom_x(hp, v, a0);
    EMIT_X(hp, &st_upval, (int32_t)(16 + 8 * NUM(THIRD(rhs))));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_p_ab) {
    emit_atom_x(hp, v, SECOND(rhs));
    EMIT_X(hp, &st_promote_ab, v->frame_slots + 4);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_global) {
    int32_t ln = (int32_t)NUM(THIRD(rhs));
    EMIT_XY(hp, &st_rt_call, RT_GLOBAL, new_rts(h, v->fn->id, 0, ln, NUM(SECOND(rhs))));
    char *uh = EMIT_X(hp, &st_br_nine_i, 0);
    Cell *c = (Cell *)(uintptr_t)NUM(SECOND(rhs));
    patch_rel32(uh, emit_err_stub(v, ERR_UNDEF, S_SYM(c->sym)->text, NIL, NIL, ln));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_cons || h == s_cons_b) {
    emit_atom_x(hp, v, SECOND(rhs)); emit_atom_y(hp, v, THIRD(rhs));
    EMIT(hp, h == s_cons ? &st_pair_a : &st_pair_b);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_vec || h == s_vec_b) {
    int i = 0;
    for (V l = TAIL(rhs); l != EMPTY; l = TAIL(l), i++) { emit_atom_x(hp, v, HEAD(l)); EMIT_X(hp, &st_stage_x, i * 8); }
    EMIT_XY(hp, &st_rt_call, RT_VEC, new_rts(h, v->fn->id, (int16_t)i, v->fn->line, h == s_vec_b));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_grow || h == s_grow_b) {
    emit_atom_x(hp, v, SECOND(rhs));
    emit_atom_y(hp, v, THIRD(rhs));
    EMIT(hp, h == s_grow ? &st_grow_a : &st_grow_b);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_grow_f64 || h == s_grow_f64_b) {
    emit_atom_x(hp, v, SECOND(rhs));
    emit_fatom_fx(hp, v, THIRD(rhs));
    EMIT(hp, h == s_grow_f64 ? &st_grow_f64_a : &st_grow_f64_b);
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_clos || h == s_clos_b) {
    uint16_t fid = (uint16_t)NUM(SECOND(rhs)); int i = 0;
    int on_b = (h == s_clos_b);
    for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l), i++) { emit_atom_x(hp, v, HEAD(l)); EMIT_X(hp, &st_stage_x, i * 8); }
    EMIT_XY(hp, &st_rt_call, RT_CLOS, new_rts(h, v->fn->id, (int16_t)i, v->fn->line, ((int64_t)fid << 1) | on_b));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_defer_push) {
    emit_atom_x(hp, v, SECOND(rhs)); EMIT_X(hp, &st_stage_x, 0);
    EMIT_XY(hp, &st_rt_call, RT_DEFER_PUSH, new_rts(h, v->fn->id, 1, v->fn->line, 0));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_defer_pop) {
    int16_t room = v->frame_slots > 32767 ? 32767 : (int16_t)v->frame_slots;
    EMIT_XY(hp, &st_rt_call, RT_DEFER_POP, new_rts(h, v->fn->id, room, v->fn->line, NUM(SECOND(rhs))));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_ffi) {
    Fn *cfn = g_fns[NUM(SECOND(rhs))];
    const FfiSig *sig = cfn->ffi;
    uint64_t addr = (uint64_t)(uintptr_t)sig->addr;
    V fargs[16]; int na = 0;
    for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l)) fargs[na++] = HEAD(l);
    /* Direct-shuttle shortcuts for hot 1- and 2-arg float/int C functions (skip S->stage!) */
    if (sig->ret == FFI_F64 && na == 1 && sig->args[0] == FFI_F64) {
      emit_fatom_fx(hp, v, fargs[0]); EMIT_L(hp, &st_ffi_d_d, addr); emit_store_fx(hp, dst); return;
    }
    if (sig->ret == FFI_F64 && na == 2 && sig->args[0] == FFI_F64 && sig->args[1] == FFI_F64) {
      emit_fatom_fx(hp, v, fargs[0]); emit_fatom_fy(hp, v, fargs[1]);
      EMIT_L(hp, &st_ffi_d_dd, addr); emit_store_fx(hp, dst); return;
    }
    if ((sig->ret == FFI_I64 || sig->ret == FFI_I32) && na == 1 &&
        (sig->args[0] == FFI_I64 || sig->args[0] == FFI_I32)) {
      emit_atom_x(hp, v, fargs[0]);
      EMIT_L(hp, sig->ret == FFI_I32 ? &st_ffi_i32_i : &st_ffi_i64_i, addr);
      emit_store_x(hp, dst); return;
    }
    if ((sig->ret == FFI_I64 || sig->ret == FFI_I32) && na == 2 &&
        (sig->args[0] == FFI_I64 || sig->args[0] == FFI_I32) &&
        (sig->args[1] == FFI_I64 || sig->args[1] == FFI_I32)) {
      emit_atom_x(hp, v, fargs[0]); emit_atom_y(hp, v, fargs[1]);
      EMIT_L(hp, sig->ret == FFI_I32 ? &st_ffi_i32_ii : &st_ffi_i64_ii, addr);
      emit_store_x(hp, dst); return;
    }
    /* General SysV x86-64 FFI call (up to 6 GPR + 8 XMM arguments!) */
    int gi = 0, di = 0;
    for (int i = 0; i < na; i++) {
      uint8_t at = sig->args[i];
      if (at == FFI_F64) {
        emit_fatom_fx(hp, v, fargs[i]);
        EMIT_X(hp, &st_fstage_fx, (8 + di++) * 8);
      } else {
        emit_atom_x(hp, v, fargs[i]);
        if (at == FFI_I32 || at == FFI_I64) EMIT(hp, &st_untag_i_x);
        else if (at == FFI_CSTR) EMIT(hp, &st_cstr_ptr_x);
        else EMIT(hp, &st_cptr_raw_x);
        EMIT_X(hp, &st_stage_x, (gi++) * 8);
      }
    }
    if (sig->ret == FFI_F64) {
      EMIT_L(hp, &st_ffi_call_d, addr);
      emit_store_fx(hp, dst);
      return;
    }
    EMIT_L(hp, &st_ffi_call_i, addr);
    if (sig->ret == FFI_VOID)      emit_const_x(hp, NIL);
    else if (sig->ret == FFI_I32)  EMIT(hp, &st_tag_i32_x);
    else if (sig->ret == FFI_I64)  EMIT(hp, &st_tag_i64_x);
    else if (sig->ret == FFI_PTR)  EMIT(hp, &st_box_ptr_a);
    else if (sig->ret == FFI_CSTR) { EMIT_X(hp, &st_stage_x, 0); EMIT_XY(hp, &st_rt_call, RT_CSTR, 0); }
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_host_call) {
    int16_t room = v->frame_slots > 32767 ? 32767 : (int16_t)v->frame_slots;
    emit_atom_x(hp, v, THIRD(rhs)); EMIT_X(hp, &st_stage_x, 0);
    EMIT_XY(hp, &st_rt_call, RT_HOST_CALL, new_rts(h, v->fn->id, room, v->fn->line, NUM(SECOND(rhs))));
    emit_store_x(hp, dst);
    return;
  }
  if (h == s_apply_many) {
    emit_atom_x(hp, v, THIRD(rhs)); EMIT_X(hp, &st_stage_x, 0);
    EMIT_XY(hp, &st_rt_call, RT_APPLY_MANY, new_rts(h, v->fn->id, 1, (int32_t)NUM(FOURTH(rhs)), NUM(SECOND(rhs))));
    emit_store_x(hp, dst);
    return;
  }
  /* Inline fast path for dynamic `not` + general `rt_prim` fallback */
  if (h == s_not) { emit_atom_x(hp, v, THIRD(rhs)); EMIT(hp, &st_not); emit_store_x(hp, dst); return; }
  int32_t ln = (int32_t)NUM(SECOND(rhs)); int i = 0;
  for (V l = TAIL(TAIL(rhs)); l != EMPTY; l = TAIL(l), i++) { emit_atom_x(hp, v, HEAD(l)); EMIT_X(hp, &st_stage_x, i * 8); }
  EMIT_XY(hp, &st_rt_call, RT_PRIM, new_rts(h, v->fn->id, (int16_t)i, ln, 0));
  emit_store_x(hp, dst);
}

/* A call (a %call form, see pe_term) to version `kc` of a known function: save the caller's live
 * values in its frame, move the arguments into kc's entry homes, and jump; `row` is where each
 * kind of return value comes back to. */
static void emit_known_call(char **hp, Version *v, V e, Version *kc, void **row) {
  int sw = (int)NUM(SECOND(e));
  Fn *cfn = g_fns[NUM(THIRD(e))];
  int16_t cid = (int16_t)NUM(FOURTH(e));
  int32_t ckf_id = (int32_t)NUM(list_at(e, 5));
  V cal = list_at(e, 6), al = list_at(e, 7), sl = list_at(e, 8);
  int32_t ln = (int32_t)NUM(list_at(e, 10));
  const Cut *rc = &cfn->cuts[cid];
  int na = list_len(al), nsav = 0;
  for (int16_t k = 0; k < rc->n_live; k++) if (rc->live[k] != rc->ret_dst) nsav++;
  int32_t step = (v->frame_slots > nsav ? v->frame_slots : nsav) + FRAME;
  const KeyFacts *skf = (ckf_id >= 0 && ckf_id < g_ncall_kfs) ? &g_call_kfs[ckf_id] : 0;
  PMv mvs[256]; int nm = 0, si = 0, k = 0;
  for (V l = sl; l != EMPTY; l = TAIL(l), k++) {
    if (rc->live[k] == rc->ret_dst) continue;
    uint8_t hk = (skf && k < skf->n && skf->slots[k].kind == F_FLT) ? H_FSPILL : H_SPILL;
    mvs[nm++] = atom_pmv(v, (Home){ hk, (int16_t)si++ }, HEAD(l));
  }
  Home eh[256]; compute_key_entry_homes(kc, (int16_t)na, step, eh, 0);
  int ai = 0;
  for (V l = al; l != EMPTY; l = TAIL(l), ai++)
    mvs[nm++] = atom_pmv(v, eh[ai], HEAD(l));
  emit_atom_y(hp, v, cal);
  emit_pmoves(hp, mvs, nm);
  emit_raw(hp, sw ? &st_known_call_swap : &st_known_call_same,
           step * 8, (int32_t)PACK_SWAP(sw, cfn->id, ln), (uint64_t)(uintptr_t)row, kc, 0);
}
/* A tail call (a %tail form) to version `kc` of a known function. */
static void emit_known_tail(char **hp, Version *v, V e, Version *kc) {
  V cal = THIRD(e), al = FOURTH(e);
  int na = list_len(al);
  Home eh[256]; int16_t ngpr = 0;
  compute_key_entry_homes(kc, (int16_t)na, 0, eh, &ngpr);
  PMv mvs[256]; int nm = 0, ai = 0;
  for (V l = al; l != EMPTY; l = TAIL(l), ai++)
    mvs[nm++] = atom_pmv(v, eh[ai], HEAD(l));
  emit_atom_y(hp, v, cal);
  emit_pmoves(hp, mvs, nm);
  emit_raw(hp, &st_known_tail, ngpr, 0, 0, kc, 0);
}

/* A call whose function is only known at run time. Outside inlined frames it goes through an
 * inline cache (see CallIC), which starts empty: its miss is this exit. */
static void emit_unknown_call(char **hp, Version *v, ExitDesc ed, V site, V cal, V frs, int32_t arg_kf_id) {
  if (frs != EMPTY || arg_kf_id < 0) { EMIT_X(hp, &st_exit, new_exit(ed)); return; }
  CallIC *ic = calloc(1, sizeof *ic);
  ed.ic = ic; ed.site = site; ed.arg_kf_id = arg_kf_id;
  ic->miss = (uint64_t)(uintptr_t)emit_cold_exit(new_exit(ed));
  emit_atom_y(hp, v, cal);
  EMIT_L(hp, &st_call_ic, ic);
}

/* The miss of exit `eid`'s inline cache found function `tf`: add an entry for it, the call
 * compiled with `tf` known. Its version is keyed on what the site knows statically (its
 * arguments' facts, and that the callee is a `tf`), so the entry is right for every call the
 * site makes to a `tf`. Returns that version, or 0 if the call can't be cached. */
static Version *call_ic_add(int32_t eid, Fn *tf) {
  ExitDesc *ed = &g_exits[eid];
  CallIC *ic = ed->ic;
  V e = ed->site;
  int na = list_len(ed->is_tail ? FOURTH(e) : list_at(e, 7));
  if (ic->n == CALL_IC_WAYS || tf->exact != na || tf->id == g_actor_send_fid || ed->arg_kf_id >= g_ncall_kfs) return 0;
  const KeyFacts *args = &g_call_kfs[ed->arg_kf_id];  /* arguments 0 .. na-1, then the callee */
  const Cut *ec = &tf->cuts[0];
  int16_t from[256];  /* entry slot k holds argument from[k] (na: the callee itself) */
  KeyFacts kf; kf_init(&kf, ec->n_live);
  for (int16_t k = 0; k < ec->n_live; k++) {
    from[k] = ec->live[k] == tf->self_slot ? (int16_t)na : ec->live[k];
    SlotFact sf = args->slots[from[k]];
    sf.same_idx = (uint16_t)k;  /* an alias stays only between arguments, never with the callee */
    for (int16_t j = 0; j < k && from[k] != na; j++)
      if (from[j] != na && from[j] == args->slots[from[k]].same_idx) { sf.same_idx = (uint16_t)j; break; }
    if (from[k] == na) sf = (SlotFact){ F_FN, 0, sf.on_b, tf->id, (uint16_t)k, 0 };
    kf.slots[k] = sf;
  }
  Version *tv = version_for(tf, 0, &kf);
  if (!ensure_code_room()) return 0;
  ed = &g_exits[eid];
  char *entry = g_code + g_ts.native_bytes, *hp = entry;
  if (ed->is_tail) emit_known_tail(&hp, ed->ver, e, tv);
  else emit_known_call(&hp, ed->ver, e, tv, ed->ret_row);
  g_ts.native_bytes = (size_t)(hp - g_code);
  ic->way[ic->n].fn = (uint64_t)(uintptr_t)tf;
  ic->way[ic->n].to = (uint64_t)(uintptr_t)entry;
  ic->n++;
  return tv;
}

static void emit_term_ast(char **hp, Version *v, const char *loop_top, V e) {
  if (UNLIKELY((size_t)(*hp - g_code) > g_hot_cap - (64 << 10))) FAIL("JIT code buffer exhausted");
  e = emit_prefix(hp, v, e);
  V h = HEAD(e);
  if (h == s_if) {
    char *fh = emit_cond_false(hp, v, SECOND(e));
    emit_term_ast(hp, v, loop_top, THIRD(e));
    patch_rel32(fh, *hp);
    emit_term_ast(hp, v, loop_top, FOURTH(e));
    return;
  }
  if (h == s_ret) {
    uint8_t fk = (uint8_t)NUM(SECOND(e));
    if (fk == F_FLT) { emit_fatom_fx(hp, v, THIRD(e)); EMIT(hp, &st_ret_known_f); return; }
    emit_atom_x(hp, v, THIRD(e));
    if (fk > F_ANY && fk < KINDS) EMIT_X(hp, &st_ret_known, fk * (int32_t)sizeof(void *));
    else EMIT(hp, &st_ret_any);
    return;
  }
  if (h == s_again) {
    PMv mvs[256]; int nm = 0, i = 0;
    for (V l = TAIL(e); l != EMPTY && i < v->n_entry; l = TAIL(l), i++)
      mvs[nm++] = atom_pmv(v, v->homes[v->entry_uslots[i]], HEAD(l));
    emit_pmoves(hp, mvs, nm);
    if (v->has_alloc) EMIT_X(hp, &st_tidy_chk, v->n_gpr_entry);
    char *jh = EMIT(hp, &st_jump);
    patch_rel32(jh, loop_top);
    return;
  }
  if (h == s_jver) {
    Version *jv = g_vers[NUM(SECOND(e))];
    Home eh[256]; compute_key_entry_homes(jv, jv->n_entry, 0, eh, 0);
    PMv mvs[256]; int nm = 0, i = 0;
    for (V l = THIRD(e); l != EMPTY; l = TAIL(l), i++)
      mvs[nm++] = atom_pmv(v, eh[i], HEAD(l));
    emit_pmoves(hp, mvs, nm);
    emit_raw(hp, &st_jump_ver, 0, 0, 0, jv, 0);
    return;
  }
  if (h == s_exit) {
    Version *tv = g_vers[NUM(SECOND(e))];
    ExitDesc ed = make_exit_from_list(tv, v, EX_SIDE, NIL, THIRD(e), FOURTH(e), (int32_t)NUM(list_at(e, 4)));
    EMIT_X(hp, &st_exit, new_exit(ed));
    return;
  }
  if (h == s_promote) {
    Fn *cfn = g_fns[NUM(SECOND(e))]; int16_t cid = (int16_t)NUM(THIRD(e));
    ExitDesc ed = make_exit_from_list(v, v, EX_PROMOTE, FOURTH(e), list_at(e, 4), list_at(e, 5), cfn->line);
    ed.caller_fn = cfn; ed.cut_point = cid;
    EMIT_X(hp, &st_exit, new_exit(ed));
    return;
  }
  if (h == s_call) {
    int sw = (int)NUM(SECOND(e));
    Fn *cfn = g_fns[NUM(THIRD(e))];
    int16_t cid = (int16_t)NUM(FOURTH(e));
    int32_t cvid = (int32_t)NUM(list_at(e, 4)), ckf_id = (int32_t)NUM(list_at(e, 5));
    V cal = list_at(e, 6), al = list_at(e, 7), sl = list_at(e, 8), frs = list_at(e, 9);
    int32_t ln = (int32_t)NUM(list_at(e, 10));
    Version *kc = cvid > 0 ? g_vers[cvid] : 0;
    int na = list_len(al);
    if (kc && frs == EMPTY) {
      emit_known_call(hp, v, e, kc, make_ret_row(v, cfn, cid, ckf_id, kc));
    } else {
      List both = { EMPTY, EMPTY };
      for (V l = al; l != EMPTY; l = TAIL(l)) plist_add(&both, HEAD(l));
      for (V l = sl; l != EMPTY; l = TAIL(l)) plist_add(&both, HEAD(l));
      ExitDesc ed = make_exit_from_list(v, v, EX_CALL, cal, both.first, frs, ln);
      ed.caller_fn = cfn; ed.cut_point = cid; ed.swap_mode = (uint8_t)sw;
      ed.err_or_arity = (uint8_t)na; ed.ret_row = make_ret_row(v, cfn, cid, ckf_id, 0);
      if (ckf_id >= 0 && ckf_id < g_ncall_kfs) ed.saved_kf = g_call_kfs[ckf_id];
      emit_unknown_call(hp, v, ed, e, cal, frs, (int32_t)NUM(list_at(e, 11)));
    }
    return;
  }
  if (h == s_tail) {
    int32_t cvid = (int32_t)NUM(SECOND(e));
    V cal = THIRD(e), al = FOURTH(e), frs = list_at(e, 5);
    int32_t ln = (int32_t)NUM(list_at(e, 4));
    Version *kc = cvid > 0 ? g_vers[cvid] : 0;
    if (kc && frs == EMPTY) {
      emit_known_tail(hp, v, e, kc);
    } else {
      ExitDesc ed = make_exit_from_list(v, v, EX_CALL, cal, al, frs, ln);
      ed.is_tail = 1;
      emit_unknown_call(hp, v, ed, e, cal, frs, (int32_t)NUM(list_at(e, 6)));
    }
    return;
  }
}

static void emit_version_native(Version *v) {
  if (!ensure_code_room()) FAIL("JIT code buffer exhausted");
  char *hot_start = g_code + g_ts.native_bytes, *hp = hot_start;

  /* 1. Post-call return prologue (`v->ret_native`, only for `v->point > 0`) */
  if (v->point > 0) {
    const Cut *rc = &v->fn->cuts[v->point];
    PMv mvs[256]; int nm = 0, si = 0;
    for (int16_t k = 0; k < rc->n_live; k++) {
      int16_t fs = rc->live[k], ef = -1;
      for (int16_t e = 0; e < v->n_entry; e++) if (v->entry_fslots[e] == fs) { ef = e; break; }
      int flt_k = (v->key.slots[k].kind == F_FLT);
      if (fs == rc->ret_dst) {
        if (ef >= 0) mvs[nm++] = (PMv){ v->homes[v->entry_uslots[ef]], { flt_k ? H_FREG : H_REG, 0 }, 0, 0 };
      } else {
        if (ef >= 0) mvs[nm++] = (PMv){ v->homes[v->entry_uslots[ef]], { flt_k ? H_FSPILL : H_SPILL, (int16_t)si }, 0, 0 };
        si++;
      }
    }
    emit_pmoves(&hp, mvs, nm);
  }
  char *main_entry = hp;

  /* 2. Hotness tick & `fp[SELF]` load */
  if (!v->is_loop && v->id < g_max_cnt) {
    char *hc = emit_raw(&hp, &st_hot_tick, 0, 0, 0, 0, v->id);
    ExitDesc ed; memset(&ed, 0, sizeof ed); ed.kind = EX_HOT; ed.ver = v;
    patch_rel32(hc, emit_cold_exit(new_exit(ed)));
  }
  if (v->point == 0) {
    for (int16_t e = 0; e < v->n_entry; e++) {
      if (v->entry_fslots[e] == v->fn->self_slot) {
        EMIT(&hp, &st_load_self);
        emit_store_x(&hp, v->homes[v->entry_uslots[e]]);
      }
    }
  }
  char *loop_top = hp;

  /* 3. Emit specialized AST directly! */
  emit_term_ast(&hp, v, loop_top, v->ast);

  g_ts.native_bytes = (size_t)(hp - g_code);
  v->native = main_entry;
  v->ret_native = (v->point > 0) ? hot_start : main_entry;
  v->native_end = hp;
#if !defined(__wasm__)
  if (g_vm.threaded) aot_attach(v);
#endif
}

/* ------------------------------------------------------------- C JIT Dispatcher */
static V read_home(Home h) {
  if (h.kind == H_REG) return g_vm.r[h.loc];
  if (h.kind == H_SPILL) return g_vm.fp[h.loc];
  if (h.kind == H_FREG) return flt_a(g_vm.f[h.loc]);
  if (h.kind == H_FSPILL) { double d; memcpy(&d, &g_vm.fp[h.loc], 8); return flt_a(d); }
  return NIL;
}
static void write_home(Home h, V val) {
  if (h.kind == H_REG) g_vm.r[h.loc] = val;
  else if (h.kind == H_SPILL) g_vm.fp[h.loc] = val;
  else if (h.kind == H_FREG) g_vm.f[h.loc] = flt_val(val);
  else if (h.kind == H_FSPILL) { double d = flt_val(val); memcpy(&g_vm.fp[h.loc], &d, 8); }
}
static void load_ver_homes(Version *v, const V *vals) {
  v = ver_active(v); ensure_compiled(v);
  for (int16_t e = 0; e < v->n_entry; e++) write_home(v->homes[v->entry_uslots[e]], vals[e]);
}
static void load_entry_args(Version *v, const V *eslots, int np) {
  v = ver_active(v); ensure_compiled(v);
  for (int16_t e = 0; e < v->n_entry; e++) {
    int16_t fs = v->entry_fslots[e];
    if (fs < np) write_home(v->homes[v->entry_uslots[e]], eslots[fs]);
  }
}

/* Fact of a live slot: the ones saved by `%scope-open` are raw addresses, never look inside */
static uint8_t slot_fact(const Fn *fn, int16_t s, V v) {
  return fn->slot_names[s] == s_scope_o ? F_ANY : (uint8_t)fact_of_val(v);
}

static KeyFacts entry_kf_for(const Fn *tf, V self, const V *eslots, int all_on_b) {
  const Cut *ec = &tf->cuts[0];
  KeyFacts kf; kf_init(&kf, ec->n_live);
  for (int16_t k = 0; k < ec->n_live; k++) {
    int16_t s = ec->live[k];
    V val = (s == tf->self_slot) ? self : eslots[s];
    uint8_t fk = (uint8_t)fact_of_val(val);
    kf.slots[k] = (SlotFact){ fk, 0, (uint8_t)(all_on_b || is_unboxed_fact(fk)),
                              (uint16_t)(fk == F_FN ? FN_OF(val)->id : 0), (uint16_t)k, 0 };
  }
  return kf;
}

static V *push_vm_frame(V *fp, int32_t adv, V self, void **rip, uint8_t sw, uint16_t fid, int32_t ln) {
  V *nfp = fp ? (fp + adv + FRAME) : (g_vm.stack + FRAME);
  nfp[SELF] = self; nfp[RIP] = (V)(uintptr_t)rip; nfp[RFP] = (V)(uintptr_t)fp;
  nfp[SA] = (V)(uintptr_t)g_vm.a; nfp[SB] = (V)(uintptr_t)g_vm.b;
  nfp[SWAP] = fp ? PACK_SWAP(sw, fid, ln) : 0;
  if (fp && sw) { V *t = g_vm.a; g_vm.a = g_vm.b; g_vm.b = t; nfp[BASE] = nfp[MARK] = (V)(uintptr_t)g_vm.a; }
  else { nfp[BASE] = fp ? fp[BASE] : (V)(uintptr_t)g_vm.a; nfp[MARK] = (V)(uintptr_t)g_vm.a; }
  nfp[LIMIT] = (V)(uintptr_t)(g_vm.a + CHUNK);
  return nfp;
}

static ExitDesc *extract_exit_vals(int32_t eid, V *out) {
  ExitDesc *ed = &g_exits[eid];
  V fbuf[MAX_INLINE_DEPTH][256];
  for (int16_t i = 0; i < ed->nargs; i++) out[i] = ed->arg_is_const[i] ? ed->arg_consts[i] : read_home(ed->arg_homes[i]);
  for (int16_t f = 0; f < ed->nframes; f++)
    for (int16_t k = 0; k < ed->frames[f].n_live; k++)
      fbuf[f][k] = ed->frames[f].is_const[k] ? ed->frames[f].consts[k] : read_home(ed->frames[f].homes[k]);
  int16_t nf = ed->nframes;
  if (nf) {
    V *fp = g_vm.fp;
    for (int16_t f = 0; f < nf; f++) {
      uint16_t cfid = g_exits[eid].frames[f].caller_fn_id;
      int16_t rpt   = g_exits[eid].frames[f].ret_point;
      uint8_t sw    = g_exits[eid].frames[f].swap_mode;
      int32_t ln    = g_exits[eid].line, si = 0;
      Fn *cfn = g_fns[cfid]; const Cut *rc = &cfn->cuts[rpt];
      for (int16_t k = 0; k < rc->n_live; k++) if (rc->live[k] != rc->ret_dst) fp[si++] = fbuf[f][k];
      FnJit *cfj = fn_jit(cfn);
      if (!cfj->ret_rows[rpt]) cfj->ret_rows[rpt] = make_ret_row(0, cfn, rpt, -1, 0);
      void **row = cfj->ret_rows[rpt];
      fp = push_vm_frame(fp, (f == 0 && 32 > si) ? 32 : si, fp[SELF], row, sw, cfn->id, ln);
    }
    g_vm.fp = fp;
  }
  return &g_exits[eid];
}

static CL_TLS char *g_halt_stub, *g_halt_stub_f;
static CL_TLS void *g_halt_row[KINDS];

static V jit_run_closure(V closure, const V *init_args, int nargs) {
  if (!g_halt_stub) {
    if (!g_nexits) {
      ExitDesc hd; memset(&hd, 0, sizeof hd); new_exit(hd);
      new_exit(hd); /* eid 1 = float halt */
    }
    g_halt_stub = emit_cold_exit(0);
    g_halt_stub_f = emit_cold_exit(1);
    for (int k = 0; k < KINDS; k++) g_halt_row[k] = (void *)(k == F_FLT ? g_halt_stub_f : g_halt_stub);
  }
  V eslots[256];
  Fn *fn = prepare_call_args(closure, init_args, nargs, 0, 0, 0, eslots);
  int np = fn->arity + fn->rest;

  V *fp = push_vm_frame(0, 0, closure, g_halt_row, 0, 0, 0);
  KeyFacts kf = entry_kf_for(fn, closure, eslots, 1);
  Version *cur = ver_active(version_for(fn, 0, &kf));
  ensure_compiled(cur);

  g_vm.fp = fp; memset(g_vm.r, 0, sizeof g_vm.r); memset(g_vm.f, 0, sizeof g_vm.f);
  load_entry_args(cur, eslots, np);

  for (;;) {
    uint64_t eid;
    if (g_vm.threaded) {
      const uint64_t *ip = (const uint64_t *)(uintptr_t)ver_addr(cur);
#ifdef __wasm__
      eid = wasm_run_tape(ip, &g_vm);
#else
      ThFn tfn = (ThFn)(uintptr_t)ip[0];
#if CL_TH_NREGS > 4
      eid = tfn(ip + 1, &g_vm, g_vm.fp, g_vm.a, g_vm.b,
                g_vm.r[0], g_vm.r[1], g_vm.r[2], g_vm.r[3], g_vm.r[4], g_vm.r[5], g_vm.r[6],
                g_vm.f[0], g_vm.f[1], g_vm.f[2], g_vm.f[3], g_vm.f[4], g_vm.f[5], g_vm.f[6], g_vm.f[7]);
#else
      eid = tfn(ip + 1, &g_vm, g_vm.fp, g_vm.a, g_vm.b,
                g_vm.r[0], g_vm.r[1], g_vm.r[2], g_vm.r[3], g_vm.r[5], g_vm.r[6],
                g_vm.f[0], g_vm.f[1], g_vm.f[2], g_vm.f[3], g_vm.f[4], g_vm.f[5], g_vm.f[6], g_vm.f[7]);
#endif
#endif
    } else {
#if CL_HAS_NATIVE_JIT
      JitFn code = (JitFn)(uintptr_t)ver_addr(cur);
      eid = code(&g_vm, g_vm.fp, g_vm.a, g_vm.b,
                 g_vm.r[0], g_vm.r[1], g_vm.r[2], g_vm.r[3], g_vm.r[4], g_vm.r[5], g_vm.r[6],
                 g_vm.f[0], g_vm.f[1], g_vm.f[2], g_vm.f[3], g_vm.f[4], g_vm.f[5], g_vm.f[6], g_vm.f[7]);
#else
      eid = 0;
#endif
    }
    if (eid == 0) { g_vm.out_b = g_vm.b; return g_vm.r[0]; }
    if (eid == 1) { g_vm.out_b = g_vm.b; return flt_a(g_vm.f[0]); }

    ExitDesc *ed = &g_exits[eid];
    switch (ed->kind) {
      case EX_COMPILE:
        cur = ver_active(ed->ver); ensure_compiled(cur); break;

      case EX_HOT: {
        Version *hv = ed->ver;
        if (g_vm.busy) { if (hv->id < g_max_cnt) g_counters[hv->id] = g_vm.hot_threshold; cur = ver_active(hv); break; }
        hv->hot_seen = 1;
        if (hv->id < g_max_cnt) g_counters[hv->id] = 1 << 30;
        stop_counting(hv);
        if (g_vm.fuse_loops) fuse_hot_loop(hv);
        cur = ver_active(hv); ensure_compiled(cur);
        break;
      }

      case EX_ERR: {
        V va = ed->arg_is_const[0] ? ed->arg_consts[0] : read_home(ed->arg_homes[0]);
        V vb = ed->arg_is_const[1] ? ed->arg_consts[1] : read_home(ed->arg_homes[1]);
        const char *fl = ed->caller_fn ? ed->caller_fn->file : g_vm.file;
        switch (ed->err_or_arity) {
          case ERR_INT:    fail_at(fl, ed->line, g_vm.fp, "%s expects integers, got %s and %s", ed->who, shown(va), shown(vb)); break;
          case ERR_DIV0:   fail_at(fl, ed->line, g_vm.fp, "division by zero"); break;
          case ERR_LIST:   fail_at(fl, ed->line, g_vm.fp, "%s expects a list, got %s", ed->who, shown(va)); break;
          case ERR_VEC:    fail_at(fl, ed->line, g_vm.fp, "%s expects a vector, got %s", ed->who, shown(va)); break;
          case ERR_FLT:    fail_at(fl, ed->line, g_vm.fp, "%s expects floats, got %s and %s", ed->who, shown(va), shown(vb)); break;
          case ERR_INT1:   fail_at(fl, ed->line, g_vm.fp, "%s expects an integer, got %s", ed->who, shown(va)); break;
          case ERR_FLT1:   fail_at(fl, ed->line, g_vm.fp, "%s expects a float, got %s", ed->who, shown(va)); break;
          case ERR_FRANGE: fail_at(fl, ed->line, g_vm.fp, "float out of integer range: %s", shown(va)); break;
          case ERR_CSTR:   fail_at(fl, ed->line, g_vm.fp, "%s expects a string or nil, got %s", ed->who, shown(va)); break;
          case ERR_PTR:    fail_at(fl, ed->line, g_vm.fp, "%s expects a ptr or nil, got %s", ed->who, shown(va)); break;
          default: {
            Cell *uc = S_SYM(intern(ed->who, strlen(ed->who)))->cell;
            if (uc) fail_at(fl, ed->line, g_vm.fp, "%s", undefined_message(uc));
            fail_at(fl, ed->line, g_vm.fp, "undefined name '%s'", ed->who);
            break;
          }
        }
        break;
      }

      case EX_SIDE: {
        V out[256];
        ed = extract_exit_vals((int32_t)eid, out);
        cur = ver_active(ed->ver);
        if (cur->point == 0) {
          int set_s = 0;
          for (int16_t e = 0; e < cur->n_entry; e++)
            if (cur->entry_fslots[e] == cur->fn->self_slot) { g_vm.fp[SELF] = out[e]; set_s = 1; break; }
          if (!set_s && cur->fn != FN_OF(g_vm.fp[SELF]) && cur->fn->closure_perm) g_vm.fp[SELF] = cur->fn->closure_perm;
        }
        load_ver_homes(cur, out);
        ed = &g_exits[eid];
        if (g_vm.fuse_loops && ++ed->hot_hits == (uint32_t)g_vm.hot_threshold) {
          ensure_compiled(cur); fuse_hot_loop(cur); cur = ver_active(cur);
        }
        break;
      }

      case EX_RET: {
        Fn *cfn = ed->caller_fn; int16_t rpt = ed->cut_point;
        const Cut *rc = &cfn->cuts[rpt];
        uint8_t rk = ed->err_or_arity;
        V rv = (rk == F_FLT) ? flt_a(g_vm.f[0]) : g_vm.r[0], all[256];
        int32_t si = 0;
        for (int16_t k = 0; k < rc->n_live; k++) {
          if (rc->live[k] == rc->ret_dst) all[k] = rv;
          else if (ed->saved_kf.n == rc->n_live && ed->saved_kf.slots[k].kind == F_FLT) {
            double d; memcpy(&d, &g_vm.fp[si++], 8); all[k] = flt_a(d);
          } else all[k] = g_vm.fp[si++];
        }

        KeyFacts kf_c; kf_init(&kf_c, rc->n_live);
        int fn = (rk == F_FN) ? FN_OF(rv)->id : 0;
        int can_p = has_static_return_key(ed, rk) && (rk != F_FN || (ed->callee && returned_fn(ed->callee) == fn));
        if (can_p) {
          static_return_key(ed, rk, fn, &kf_c);
        } else {
          for (int16_t k = 0; k < rc->n_live; k++) {
            uint8_t fk = slot_fact(cfn, rc->live[k], all[k]);
            kf_c.slots[k] = (SlotFact){ fk, 0, (uint8_t)is_unboxed_fact(fk), (uint16_t)(fk == F_FN ? FN_OF(all[k])->id : 0), (uint16_t)k, 0 };
          }
        }
        Version *cont = version_for(cfn, rpt, &kf_c);
        ed = &g_exits[eid];
        if (ed->ver) ver_add_way(ed->ver, cont, WAY_OVER, rk);
        ensure_compiled(cont);
        ed = &g_exits[eid];
        if (can_p) link_slot_ver(&ed->ret_row[rk], cont);

        cur = ver_active(cont);
        V ev[256]; int16_t ei = 0;
        for (int16_t k = 0; k < rc->n_live; k++)
          for (int16_t e = 0; e < cur->n_entry; e++)
            if (cur->entry_fslots[e] == rc->live[k]) { ev[ei++] = all[k]; break; }
        load_ver_homes(cur, ev);
        break;
      }

      case EX_CALL: {
        V cal = ed->callee_is_const ? ed->callee_const : read_home(ed->callee_home), all[256];
        ed = extract_exit_vals((int32_t)eid, all);

        int cna = ed->is_tail ? ed->nargs : ed->err_or_arity;
        const char *fl = ed->caller_fn ? ed->caller_fn->file : g_vm.file;
        V cps[256];
        Fn *tf = prepare_call_args(cal, all, cna, fl, ed->line, g_vm.fp, cps);
        int tnp = tf->arity + tf->rest;
        Version *cached = ed->ic ? call_ic_add((int32_t)eid, tf) : 0;  /* the next call to a tf won't exit */
        ed = &g_exits[eid];

        if (!ed->is_tail) {
          const Cut *rc = &ed->caller_fn->cuts[ed->cut_point];
          int32_t si = 0;
          for (int16_t k = 0; k < rc->n_live; k++) {
            if (rc->live[k] == rc->ret_dst) continue;
            if (ed->saved_kf.n == rc->n_live && ed->saved_kf.slots[k].kind == F_FLT) {
              double d = flt_val(all[cna + k]); memcpy(&g_vm.fp[si++], &d, 8);
            } else g_vm.fp[si++] = all[cna + k];
          }
          int32_t adv = (ed->ver && ed->ver->frame_slots > si) ? ed->ver->frame_slots : si;
          g_vm.fp = push_vm_frame(g_vm.fp, adv, cal, ed->ret_row, ed->swap_mode, ed->caller_fn->id, ed->line);
        } else {
          g_vm.fp[SELF] = cal;
          if (UNLIKELY(g_vm.a > P(g_vm.fp[LIMIT]))) {
            int nr = g_vm.nregs;
            for (int i = 0; i < tnp; i++) { if (i < nr) g_vm.r[i] = cps[i]; else g_vm.fp[i - nr] = cps[i]; }
            tidy(&g_vm, tnp);
            for (int i = 0; i < tnp; i++) cps[i] = (i < nr) ? g_vm.r[i] : g_vm.fp[i - nr];
          }
        }
        Version *tv = cached;
        if (!tv) { KeyFacts ekf = entry_kf_for(tf, g_vm.fp[SELF], cps, 0); tv = version_for(tf, 0, &ekf); }
        ed = &g_exits[eid];
        if (ed->ver) ver_add_way(ed->ver, tv, ed->is_tail ? WAY_TAILED : WAY_CALL, 0);
        cur = ver_active(tv); ensure_compiled(cur);
        load_entry_args(cur, cps, tnp);
        break;
      }

      case EX_PROMOTE: {
        V pval = ed->callee_is_const ? ed->callee_const : read_home(ed->callee_home), all[256];
        ed = extract_exit_vals((int32_t)eid, all);

        Fn *cfn = ed->caller_fn; const Cut *cp = &cfn->cuts[ed->cut_point];
        FnJit *cfj = fn_jit(cfn);
        V *php = heap_ptr(pval);
        int can_g = !php || (IS_PTR(pval) && KIND(pval) == SYM) ||
                    (php >= g_arena && php < g_shared_perm_limit) ||
                    (php >= g_vm.perm_base && php < g_vm.perm) ||
                    (php >= g_vm.stack_b && php < g_vm.top_b && thread_owns_stacks());
        KeyFacts kfp; kf_init(&kfp, cp->n_live);
        V ev[256]; int16_t ei = 0;
        for (int16_t k = 0; k < cp->n_live; k++) {
          V val = all[k];
          uint8_t fk = slot_fact(cfn, cp->live[k], val);
          int is_p = ((ed->arg_is_const[k] == 2) || (cp->live[k] == cp->ret_dst && can_g)) &&
                     (cfj->nvers[ed->cut_point] < MAX_PROMOTE_VERSIONS);
          kfp.slots[k] = (SlotFact){ fk, (uint8_t)is_p, 0, (uint16_t)(fk == F_FN ? FN_OF(val)->id : 0), (uint16_t)k, is_p ? val : 0 };
          if (!is_p) ev[ei++] = val;
        }
        Version *pv = version_for(cfn, ed->cut_point, &kfp);
        ed = &g_exits[eid];
        if (pv->n_entry == cp->n_live) for (int16_t k = 0; k < cp->n_live; k++) ev[k] = all[k];
        if (ed->ver) ver_add_way(ed->ver, pv, WAY_WITHIN, 0);
        cur = ver_active(pv);
        load_ver_homes(cur, ev);
        break;
      }
    }
  }
}

#else /* !CL_HAS_JIT */
static char *emit_lazy_stub(Version *v) { (void)v; return 0; }
static void emit_version_native(Version *v) { (void)v; }
static void ver_moved(Version *v) { (void)v; }
static V jit_run_closure(V closure, const V *init_args, int nargs) { return interp_call(closure, init_args, nargs, 0, 0); }
#endif

#if CL_HAS_THREADS
static void jit_free_thread(void) {
  for (uint32_t i = 1; i <= g_ts.nversions && i < (uint32_t)g_cap_vers; i++) {
    Version *v = g_vers[i];
    if (!v) continue;
    for (PatchSite *p = v->sites, *nx; p; p = nx) { nx = p->next; free(p); }
    free(v->entry_fslots); free(v->entry_uslots); free(v->ways);
    free(v->is_flt); free(v->homes); free(v);
  }
  free(g_vers); g_vers = 0; g_cap_vers = 0;
  for (int32_t i = 0; i < g_nexits; i++) {
    ExitDesc *e = &g_exits[i];
    free(e->arg_homes); free(e->arg_consts); free(e->arg_is_const);
    for (int16_t f = 0; f < e->nframes; f++) {
      free(e->frames[f].homes); free(e->frames[f].consts); free(e->frames[f].is_const);
    }
    free(e->frames);
    if (e->kind == EX_RET && e->err_or_arity == 0) free(e->ret_row);
  }
  free(g_exits); g_exits = 0; g_nexits = g_cap_exits = 0;
  free(g_call_kfs); g_call_kfs = 0; g_ncall_kfs = g_cap_call_kfs = 0;
  free(g_rts); g_rts = 0; g_nrts = g_cap_rts = 0;
  if (g_fn_jit) {
    for (int i = 0; i < MAX_FNS; i++) {
      free(g_fn_jit[i].vers); free(g_fn_jit[i].nvers); free(g_fn_jit[i].ret_rows);
    }
    free(g_fn_jit); g_fn_jit = 0;
  }
  g_code = 0; g_code_ok = 0; g_counters = 0; g_fconst = 0; g_nfconst = 0;
  g_ts.nversions = g_ts.nfused = 0; g_ts.native_bytes = g_ts.rare_bytes = 0;
  g_halt_stub = g_halt_stub_f = 0;
}
#endif
#endif /* COSL_JIT_H */
