-- mkstencils.lua: unified 1:1 3-category stencil & threaded-handler generator for COSL (pure Lua 5.4).
-- From ONE single C definition per stencil, generates BOTH:
--   1. Native x86-64 Copy-and-Patch machine-code stencils (11 GPRs: S,fp,a,b,r0..r4,x,y + 8 XMMs: f0..f5,fx,fy)
--   2. Zero-PROT_EXEC preserve_none + musttail threaded handlers (ip + S,fp,a,b,r0..r3[r4 on arm64],x,y + f0..f5,fx,fy)
local dir = (arg[0] and arg[0]:match("^(.*)/[^/]+$")) or "."
local tmp_c, tmp_o = "/tmp/cl_st.c", "/tmp/cl_st.o"

local defs = {}
local function def(name, body)
  defs[#defs + 1] = { name = name, body = body }
end
local function def_custom(name, nat_body, th_body, th_ops)
  defs[#defs + 1] = { name = name, nat_body = nat_body, th_body = th_body, th_ops = th_ops }
end

-- Category 3: Control, Hotness, Plain Tidy, Scopes, Calls, Returns, Exits
def("st_jump",     "GO_JUMP;")
def("st_jump_ver", "GO_VER;")
def_custom("st_hot_tick", [[
  __asm__ goto("decl H_COUNT(%%rip); jz %l[hot]" : : : "cc", "memory" : hot);
  CL_TAIL H_NEXT(ARGS);
hot:; CL_TAIL H_COLD(ARGS);
]], [[
  int32_t *cnt = (int32_t *)(uintptr_t)ip[0];
  if (UNLIKELY(--(*cnt) == 0)) TH_GOTO(ip[1]);
  TH_NEXT(2);
]], { "#", "J" })

def("st_tidy_chk", [[
  if (UNLIKELY(a > P(fp[LIMIT]))) {
    S->fp = fp; S->a = a; S->b = b;
    SAVE_GPRS;
    CALL_RT(S, RT_TIDY, IMM_X);
    fp = S->fp; a = S->a; b = S->b;
    LOAD_GPRS;
  }
  GO_NEXT;
]])
def("st_rt_call", [[
  S->fp = fp; S->a = a; S->b = b;
  x = CALL_RT(S, IMM_X, IMM_Y);
  fp = S->fp; a = S->a; b = S->b;
  GO_NEXT;
]])
def("st_scope_open_same",  "x = (V)(uintptr_t)a; GO_NEXT;")
def("st_scope_close_same", "a = P(x); GO_NEXT;")
def("st_scope_open_swap", [[
  V *tmp = a; x = fp[BASE]; y = (V)(uintptr_t)b;
  a = b; b = tmp; fp[BASE] = (V)(uintptr_t)a;
  GO_NEXT;
]])
def("st_scope_close_swap", [[
  V *mine = P(y); fp[BASE] = x; a = b; b = mine;
  GO_NEXT;
]])
def("st_known_call_swap", [[
  V *nfp = (V *)((char *)fp + IMM_ADDR), *tmp = a;
  nfp[SELF] = y; nfp[RIP] = IMM_L; nfp[RFP] = (V)(uintptr_t)fp;
  nfp[SA] = (V)(uintptr_t)a; nfp[SB] = (V)(uintptr_t)b; nfp[SWAP] = (V)IMM_Y;
  a = b; b = tmp;
  nfp[BASE] = (V)(uintptr_t)a; nfp[MARK] = (V)(uintptr_t)a; nfp[LIMIT] = (V)(uintptr_t)(a + CHUNK);
  fp = nfp; GO_VER;
]])
def("st_known_call_same", [[
  V *nfp = (V *)((char *)fp + IMM_ADDR);
  nfp[SELF] = y; nfp[RIP] = IMM_L; nfp[RFP] = (V)(uintptr_t)fp;
  nfp[SA] = (V)(uintptr_t)a; nfp[SB] = (V)(uintptr_t)b; nfp[SWAP] = (V)IMM_Y;
  nfp[BASE] = fp[BASE]; nfp[MARK] = (V)(uintptr_t)a; nfp[LIMIT] = (V)(uintptr_t)(a + CHUNK);
  fp = nfp; GO_VER;
]])
-- A call to a function known only at run time, through the call site's inline cache: the
-- closure in y picks the entry for its Fn*, anything else takes the miss exit (see CallIC in jit.h).
def_custom("st_call_ic", [[
  const uint64_t *ic = (const uint64_t *)(uintptr_t)IMM_L;
  uint64_t to = ic[1];
  if (IS(y, FN)) for (uint64_t i = 0, fn = P(y)[1]; i < ic[0]; i++) if (ic[2 + 2 * i] == fn) { to = ic[3 + 2 * i]; break; }
  typedef CL_CC uint64_t (*Cont)(PARAMS);
  CL_TAIL ((Cont)(uintptr_t)to)(ARGS);
]], [[
  const uint64_t *ic = (const uint64_t *)(uintptr_t)ip[0];
  uint64_t to = ic[1];
  if (IS(y, FN)) for (uint64_t i = 0, fn = P(y)[1]; i < ic[0]; i++) if (ic[2 + 2 * i] == fn) { to = ic[3 + 2 * i]; break; }
  TH_GOTO(to);
]], { "L" })
def("st_known_tail", [[
  fp[SELF] = y;
  if (UNLIKELY(a > P(fp[LIMIT]))) {
    S->fp = fp; S->a = a; S->b = b;
    SAVE_GPRS;
    CALL_RT(S, RT_TIDY, IMM_X);
    fp = S->fp; a = S->a; b = S->b;
    LOAD_GPRS;
  }
  GO_VER;
]])
def_custom("st_ret_known", [[
  char *rip = (char *)(uintptr_t)fp[RIP];
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  typedef CL_CC uint64_t (*Cont)(PARAMS);
  Cont to = *(Cont *)(rip + (int64_t)H_IMM32);
  CL_TAIL to(S, fp, a, b, x, 0, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
]], [[
  char *rip = (char *)(uintptr_t)fp[RIP];
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  const uint64_t *to = *(const uint64_t *const *)(rip + (int64_t)ip[0]);
  TH_RET_DISPATCH(to, x, 0.0);
]], { "X" })

def_custom("st_ret_known_f", [[
  char *rip = (char *)(uintptr_t)fp[RIP];
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  typedef CL_CC uint64_t (*Cont)(PARAMS);
  Cont to = *(Cont *)(rip + F_FLT * 8);
  CL_TAIL to(S, fp, a, b, 0, 0, 0, 0, 0, 0, 0, fx, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
]], [[
  char *rip = (char *)(uintptr_t)fp[RIP];
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  const uint64_t *to = ((const uint64_t *const *)(uintptr_t)rip)[F_FLT];
  TH_RET_DISPATCH(to, 0, fx);
]], {})

def_custom("st_ret_any", [[
  int fk = fact_of_val(x);
  void **row = (void **)(uintptr_t)fp[RIP];
  double rv = 0.0;
  if (fk == F_FLT) __builtin_memcpy(&rv, P(x) + 1, 8);
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  typedef CL_CC uint64_t (*Cont)(PARAMS);
  Cont to = (Cont)row[fk];
  CL_TAIL to(S, fp, a, b, x, 0, 0, 0, 0, 0, 0, rv, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
]], [[
  int fk = fact_of_val(x);
  const uint64_t *const *row = (const uint64_t *const *)(uintptr_t)fp[RIP];
  double rv = 0.0;
  if (fk == F_FLT) __builtin_memcpy(&rv, P(x) + 1, 8);
  if (fp[SWAP] & 1) { V *m = P(fp[SB]); a = b; b = m; } else { a = P(fp[SA]); }
  fp = P(fp[RFP]);
  const uint64_t *to = row[fk];
  TH_RET_DISPATCH(to, x, rv);
]], {})

def("st_exit", [[
  S->fp = fp; S->a = a; S->b = b;
  SAVE_GPRS;
  S->r[5] = x;  S->r[6] = y;
  S->f[0] = f0; S->f[1] = f1; S->f[2] = f2; S->f[3] = f3; S->f[4] = f4; S->f[5] = f5;
  S->f[6] = fx; S->f[7] = fy;
  return (uint64_t)IMM_X;
]])

-- Data moves: GPR (r0..r4, x, y) & XMM (f0..f5, fx, fy), fp, stage, constants
def("st_imm32_x",   "x = (uint64_t)IMM_X; GO_NEXT;")
def("st_imm64_x",   "x = IMM_L; GO_NEXT;")
def("st_imm32_y",   "y = (uint64_t)IMM_X; GO_NEXT;")
def("st_imm64_y",   "y = IMM_L; GO_NEXT;")
def("st_load_x",    "x = OFF_FP; GO_NEXT;")
def("st_store_x",   "OFF_FP = x; GO_NEXT;")
def("st_load_y",    "y = OFF_FP; GO_NEXT;")
def("st_store_y",   "OFF_FP = y; GO_NEXT;")
def("st_load_self", "x = fp[SELF]; GO_NEXT;")
def("st_stage_x",   "*(uint64_t *)((char *)S->stage + IMM_ADDR) = x; GO_NEXT;")
def("st_unstage_x", "x = *(uint64_t *)((char *)S->stage + IMM_ADDR); GO_NEXT;")

def("st_fimm64_fx",   "fx = IMM_F64; GO_NEXT;")
def("st_fimm64_fy",   "fy = IMM_F64; GO_NEXT;")
def("st_fload_fx",    "fx = FOFF_FP; GO_NEXT;")
def("st_fstore_fx",   "FOFF_FP = fx; GO_NEXT;")
def("st_fload_fy",    "fy = FOFF_FP; GO_NEXT;")
def("st_fstage_fx",   "*(double *)((char *)S->stage + IMM_ADDR) = fx; GO_NEXT;")
def("st_funstage_fx", "fx = *(double *)((char *)S->stage + IMM_ADDR); GO_NEXT;")

-- Category 1: Pure Wrapping Integer/Float ALU, Conversions, Box/Unbox, Object Loads, Allocations & Promote-AB
def("st_iadd",   "x = x + y - 1ULL; GO_NEXT;")
def("st_isub",   "x = x - y + 1ULL; GO_NEXT;")
def("st_imul",   "x = (uint64_t)((int64_t)x >> 1) * (y - 1ULL) + 1ULL; GO_NEXT;")
def("st_iadd_i", "IADD_X_IMM; GO_NEXT;")
def("st_imul_i", "x = (x - 1ULL) * (uint64_t)IMM_X + 1ULL; GO_NEXT;")
def("st_idiv", [[
  int64_t a0 = NUM(x), b0 = NUM(y);
  int64_t r = UNLIKELY(a0 == -(1LL << 62) && b0 == -1) ? -(1LL << 62) : (a0 / b0 - (a0 % b0 != 0 && (a0 < 0) != (b0 < 0)));
  x = INT(r);
  GO_NEXT;
]])
def("st_imod", [[
  int64_t a0 = NUM(x), b0 = NUM(y), r = a0 % b0;
  if (r != 0 && (r < 0) != (b0 < 0)) r += b0;
  x = INT(r);
  GO_NEXT;
]])
def("st_ilt",    "x = BOOL((int64_t)x <  (int64_t)y); GO_NEXT;")
def("st_ile",    "x = BOOL((int64_t)x <= (int64_t)y); GO_NEXT;")
def("st_igt",    "x = BOOL((int64_t)x >  (int64_t)y); GO_NEXT;")
def("st_ige",    "x = BOOL((int64_t)x >= (int64_t)y); GO_NEXT;")
def("st_ieq",    "x = BOOL(x == y); GO_NEXT;")
def("st_ine",    "x = BOOL(x != y); GO_NEXT;")

def("st_fadd",   "fx = fx + fy; GO_NEXT;")
def("st_fsub",   "fx = fx - fy; GO_NEXT;")
def("st_fmul",   "fx = fx * fy; GO_NEXT;")
def("st_fdiv",   "fx = fx / fy; GO_NEXT;")
def("st_idiv_f", "fx = (double)NUM(x) / (double)NUM(y); GO_NEXT;")
def("st_fsqrt",  "FSQRT_OP(fx, fx); GO_NEXT;")
def("st_itof",   "fx = (double)NUM(x); GO_NEXT;")
def("st_ftoi", [[
  uint64_t bits; __builtin_memcpy(&bits, &fx, 8);
  uint64_t ab = bits & 0x7fffffffffffffffULL;
  if (UNLIKELY(ab >= 0x43d0000000000000ULL && bits != 0xc3d0000000000000ULL)) GO_COLD;
  x = INT((int64_t)fx);
  GO_NEXT;
]])
def("st_box_flt_a", [[
  V *p = a; a += 2; p[0] = HDR(FLT, 0); __builtin_memcpy(p + 1, &fx, 8); x = (V)(uintptr_t)p;
  GO_NEXT;
]])
def("st_box_flt_b", [[
  V *p = b; b += 2; p[0] = HDR(FLT, 0); __builtin_memcpy(p + 1, &fx, 8); x = (V)(uintptr_t)p;
  GO_NEXT;
]])
def("st_unbox_flt", "__builtin_memcpy(&fx, P(x) + 1, 8); GO_NEXT;")

-- FFI stencils: direct C function pointer calls (SysV x86-64 & AAPCS64 ARM64, zero libffi!)
def("st_ffi_d_d", [[
  typedef double (*F)(double);
  fx = ((F)(uintptr_t)IMM_L)(fx);
  GO_NEXT;
]])
def("st_ffi_d_dd", [[
  typedef double (*F)(double, double);
  fx = ((F)(uintptr_t)IMM_L)(fx, fy);
  GO_NEXT;
]])
def("st_ffi_i64_i", [[
  typedef int64_t (*F)(int64_t);
  x = INT(((F)(uintptr_t)IMM_L)(NUM(x)));
  GO_NEXT;
]])
def("st_ffi_i32_i", [[
  typedef int32_t (*F)(int64_t);
  x = INT((int64_t)((F)(uintptr_t)IMM_L)(NUM(x)));
  GO_NEXT;
]])
def("st_ffi_i64_ii", [[
  typedef int64_t (*F)(int64_t, int64_t);
  x = INT(((F)(uintptr_t)IMM_L)(NUM(x), NUM(y)));
  GO_NEXT;
]])
def("st_ffi_i32_ii", [[
  typedef int32_t (*F)(int64_t, int64_t);
  x = INT((int64_t)((F)(uintptr_t)IMM_L)(NUM(x), NUM(y)));
  GO_NEXT;
]])
def("st_ffi_call_i", [[
  typedef uint64_t (*CFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                          double, double, double, double, double, double, double, double);
  uint64_t *st = S->stage;
  double *fst = (double *)(S->stage + 8);
  x = ((CFn)(uintptr_t)IMM_L)(st[0], st[1], st[2], st[3], st[4], st[5],
                              fst[0], fst[1], fst[2], fst[3], fst[4], fst[5], fst[6], fst[7]);
  GO_NEXT;
]])
def("st_ffi_call_d", [[
  typedef double (*CFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        double, double, double, double, double, double, double, double);
  uint64_t *st = S->stage;
  double *fst = (double *)(S->stage + 8);
  fx = ((CFn)(uintptr_t)IMM_L)(st[0], st[1], st[2], st[3], st[4], st[5],
                               fst[0], fst[1], fst[2], fst[3], fst[4], fst[5], fst[6], fst[7]);
  GO_NEXT;
]])
def("st_untag_i_x",  "x = (uint64_t)NUM(x); GO_NEXT;")
def("st_tag_i64_x",  "x = INT((int64_t)x); GO_NEXT;")
def("st_tag_i32_x",  "x = INT((int64_t)(int32_t)x); GO_NEXT;")
def("st_cstr_ptr_x", "x = (x == NIL) ? 0ULL : (uint64_t)(uintptr_t)(P(x) + 1); GO_NEXT;")
def("st_cptr_raw_x", [[
  if (x == NIL) x = 0ULL;
  else if (IS_VEC(x)) x = VEC_LEN(x) ? (uint64_t)(uintptr_t)(S->arena + ((x >> 4) & 0x3fffffffULL) + 1) : 0ULL;
  else x = P(x)[1];
  GO_NEXT;
]])
def("st_box_ptr_a", [[
  if (x == 0) { x = NIL; } else { V *p = a; a += 2; p[0] = HDR(PTR, 0); p[1] = x; x = (V)(uintptr_t)p; }
  GO_NEXT;
]])
def("st_flt", "x = BOOL(fx <  fy); GO_NEXT;")
def("st_fle", "x = BOOL(fx <= fy); GO_NEXT;")
def("st_fgt", "x = BOOL(fx >  fy); GO_NEXT;")
def("st_fge", "x = BOOL(fx >= fy); GO_NEXT;")
def("st_feq", "x = BOOL(fx == fy); GO_NEXT;")
def("st_fne", "x = BOOL(fx != fy); GO_NEXT;")

def("st_not",     "x = BOOL(!TRUTHY(x)); GO_NEXT;")
def("st_empty_p", "x = BOOL(x == EMPTY); GO_NEXT;")
def("st_head",    "x = P(x)[1]; GO_NEXT;")
def("st_tail",    "x = P(x)[2]; GO_NEXT;")
def("st_str_len", "x = INT((int64_t)LEN(x)); GO_NEXT;")
def("st_str_at", [[
  V *p = P(x);
  int64_t i = NUM(y);
  size_t n = LEN(x);
  x = (i >= 1 && (uint64_t)i <= n)
    ? INT((int64_t)(unsigned char)((const char *)(p + 1))[i - 1])
    : NIL;
  GO_NEXT;
]])
def("st_vec_len", "x = ((x >> 34) << 1) | 1ULL; GO_NEXT;")
def("st_vec_at", [[
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  int64_t i = NUM(y);
  int sub = VEC_SUB_HDR(p[0]);
  if (LIKELY(sub == VEC_ANY)) {
    x = p[i];
  } else if (sub == VEC_F64) {
    V *f = a; a += 2; f[0] = HDR(FLT, 0); f[1] = p[i]; x = (V)(uintptr_t)f;
  } else if (sub == VEC_I64) {
    x = INT((int64_t)p[i]);
  } else if (sub == VEC_I32) {
    int32_t v32; __builtin_memcpy(&v32, (const char *)(p + 1) + (size_t)(i - 1) * 4, 4);
    x = INT((int64_t)v32);
  } else {
    x = INT((int64_t)((const uint8_t *)(p + 1))[i - 1]);
  }
  GO_NEXT;
]])
def("st_vec_at_f64", [[
  int64_t i = NUM(y);
  if (UNLIKELY(i < 1 || (uint64_t)i > VEC_LEN(x))) GO_JUMP;
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  int sub = VEC_SUB_HDR(p[0]);
  if (LIKELY(sub == VEC_F64)) {
    __builtin_memcpy(&fx, p + i, 8);
    GO_NEXT;
  }
  if (sub == VEC_ANY && IS(p[i], FLT)) {
    __builtin_memcpy(&fx, P(p[i]) + 1, 8);
    GO_NEXT;
  }
  GO_JUMP;
]])
def("st_grow_f64_a", [[
  size_t n = VEC_LEN(x);
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  if (LIKELY(n > 0 && p[0] == HDR_EX(VEC, VEC_F64, n))) {
    if (p + 1 + n == a) {
      p[0] = HDR_EX(VEC, VEC_F64, n + 1); __builtin_memcpy(a, &fx, 8); a++; x += (1ULL << 34);
      GO_NEXT;
    }
    if (p + 1 + n == b) {
      p[0] = HDR_EX(VEC, VEC_F64, n + 1); __builtin_memcpy(b, &fx, 8); b++; x += (1ULL << 34);
      GO_NEXT;
    }
  }
  S->fp = fp; S->a = a; S->b = b; S->stage[0] = x; __builtin_memcpy(S->stage + 1, &fx, 8);
  x = CALL_RT(S, RT_GROW_F64, 0);
  fp = S->fp; a = S->a; b = S->b;
  GO_NEXT;
]])
def("st_grow_f64_b", [[
  size_t n = VEC_LEN(x);
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  if (LIKELY(n > 0 && p + 1 + n == b && p[0] == HDR_EX(VEC, VEC_F64, n))) {
    p[0] = HDR_EX(VEC, VEC_F64, n + 1); __builtin_memcpy(b, &fx, 8); b++; x += (1ULL << 34);
  } else {
    S->fp = fp; S->a = a; S->b = b; S->stage[0] = x; __builtin_memcpy(S->stage + 1, &fx, 8);
    x = CALL_RT(S, RT_GROW_F64, 1);
    fp = S->fp; a = S->a; b = S->b;
  }
  GO_NEXT;
]])
def("st_upval",  "x = *(V *)((char *)P(x) + IMM_ADDR); GO_NEXT;")
def("st_pair_a", "V *p = a; a += 3; p[0] = HDR(PAIR, 0); p[1] = x; p[2] = y; x = (V)(uintptr_t)p; GO_NEXT;")
def("st_pair_b", "V *p = b; b += 3; p[0] = HDR(PAIR, 0); p[1] = x; p[2] = y; x = (V)(uintptr_t)p; GO_NEXT;")
def("st_grow_a", [[
  size_t n = VEC_LEN(x);
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  if (LIKELY(n > 0 && p[0] == HDR(VEC, n))) {
    if (p + 1 + n == a) {
      p[0] = HDR(VEC, n + 1); *a++ = y; x += (1ULL << 34);
      GO_NEXT;
    }
    if (p + 1 + n == b && !in_scratch(y, S->arena, P(fp[BASE]), a)) {
      p[0] = HDR(VEC, n + 1); *b++ = y; x += (1ULL << 34);
      GO_NEXT;
    }
  }
  S->fp = fp; S->a = a; S->b = b; S->stage[0] = x; S->stage[1] = y;
  x = CALL_RT(S, RT_GROW, 0);
  fp = S->fp; a = S->a; b = S->b;
  GO_NEXT;
]])
def("st_grow_b", [[
  size_t n = VEC_LEN(x);
  V *p = S->arena + ((x >> 4) & 0x3fffffffULL);
  if (LIKELY(n > 0 && p + 1 + n == b && p[0] == HDR(VEC, n))) {
    p[0] = HDR(VEC, n + 1);
    *b++ = y;
    x += (1ULL << 34);
  } else {
    S->fp = fp; S->a = a; S->b = b; S->stage[0] = x; S->stage[1] = y;
    x = CALL_RT(S, RT_GROW, 1);
    fp = S->fp; a = S->a; b = S->b;
  }
  GO_NEXT;
]])
def("st_promote_ab", [[
  if (in_scratch(x, S->arena, P(fp[BASE]), a)) {
    S->fp = fp; S->a = a; S->b = b; S->stage[0] = x;
    x = CALL_RT(S, RT_PROMOTE_AB, IMM_X);
    fp = S->fp; a = S->a; b = S->b;
  }
  GO_NEXT;
]])

-- Category 2: Guards & Conditional Branches
def("st_br_not_truthy", "if (UNLIKELY(!TRUTHY(x))) GO_JUMP; GO_NEXT;")
def("st_br_not_false",  "if (x != FALSE) GO_JUMP; GO_NEXT;")
def("st_br_not_empty",  "if (x != EMPTY) GO_JUMP; GO_NEXT;")
def("st_br_not_int",    "if (UNLIKELY(!IS_INT(x))) GO_JUMP; GO_NEXT;")
def("st_br_not_flt",    "if (UNLIKELY(!IS(x, FLT))) GO_JUMP; GO_NEXT;")
def("st_br_not_pair",   "if (UNLIKELY(!IS(x, PAIR))) GO_JUMP; GO_NEXT;")
def("st_br_not_list",   "if (UNLIKELY(!is_list(x))) GO_JUMP; GO_NEXT;")
def("st_br_not_str",    "if (UNLIKELY(!IS(x, STR))) GO_JUMP; GO_NEXT;")
def("st_br_not_cstr",   "if (UNLIKELY(x != NIL && !IS(x, STR))) GO_JUMP; GO_NEXT;")
def("st_br_not_ptr", [[
  if (x == NIL || IS(x, PTR)) GO_NEXT;
  if (IS_VEC(x)) {
    size_t n = VEC_LEN(x);
    int sub = n ? VEC_SUB_HDR((S->arena + ((x >> 4) & 0x3fffffffULL))[0]) : (int)((x >> 4) & 15);
    if (sub != 0) GO_NEXT;
  }
  GO_JUMP;
]])
def("st_br_not_vec",     "if (UNLIKELY(!IS_VEC(x))) GO_JUMP; GO_NEXT;")
def("st_br_not_fn",      "if (UNLIKELY(!IS(x, FN))) GO_JUMP; GO_NEXT;")
def("st_br_not_vec_bounds", [[
  int64_t i = NUM(y);
  if (UNLIKELY(i < 1 || (uint64_t)i > VEC_LEN(x))) GO_JUMP;
  GO_NEXT;
]])
def("st_br_nilt",   "if (!((int64_t)x <  (int64_t)y)) GO_JUMP; GO_NEXT;")
def("st_br_nile",   "if (!((int64_t)x <= (int64_t)y)) GO_JUMP; GO_NEXT;")
def("st_br_nigt",   "if (!((int64_t)x >  (int64_t)y)) GO_JUMP; GO_NEXT;")
def("st_br_nige",   "if (!((int64_t)x >= (int64_t)y)) GO_JUMP; GO_NEXT;")
def("st_br_nieq",   "if (!(x == y)) GO_JUMP; GO_NEXT;")
def("st_br_nine",   "if (!(x != y)) GO_JUMP; GO_NEXT;")
def("st_br_nilt_i", "if (UNLIKELY(!((int64_t)x <  (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")
def("st_br_nile_i", "if (UNLIKELY(!((int64_t)x <= (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")
def("st_br_nigt_i", "if (UNLIKELY(!((int64_t)x >  (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")
def("st_br_nige_i", "if (UNLIKELY(!((int64_t)x >= (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")
def("st_br_nieq_i", "if (UNLIKELY(!(x == (uint64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")
def("st_br_nine_i", "if (UNLIKELY(!(x != (uint64_t)IMM_PTR))) GO_JUMP; GO_NEXT;")

def("st_br_nflt", "if (UNLIKELY(!(fx <  fy))) GO_JUMP; GO_NEXT;")
def("st_br_nfle", "if (UNLIKELY(!(fx <= fy))) GO_JUMP; GO_NEXT;")
def("st_br_nfgt", "if (UNLIKELY(!(fx >  fy))) GO_JUMP; GO_NEXT;")
def("st_br_nfge", "if (UNLIKELY(!(fx >= fy))) GO_JUMP; GO_NEXT;")
def("st_br_nfeq", "if (UNLIKELY(!(fx == fy))) GO_JUMP; GO_NEXT;")
def("st_br_nfne", "if (UNLIKELY(!(fx != fy))) GO_JUMP; GO_NEXT;")

local fmt = string.format
for i = 0, 4 do
  def(fmt("st_get_x_%d", i),          fmt("x = r%d; GO_NEXT;", i))
  def(fmt("st_put_x_%d", i),          fmt("r%d = x; GO_NEXT;", i))
  def(fmt("st_get_y_%d", i),          fmt("y = r%d; GO_NEXT;", i))
  def(fmt("st_put_y_%d", i),          fmt("r%d = y; GO_NEXT;", i))
  def(fmt("st_imm32_r_%d", i),        fmt("r%d = (uint64_t)IMM_X; GO_NEXT;", i))
  def(fmt("st_imm64_r_%d", i),        fmt("r%d = IMM_L; GO_NEXT;", i))
  def(fmt("st_load_r_%d", i),         fmt("r%d = OFF_FP; GO_NEXT;", i))
  def(fmt("st_store_r_%d", i),        fmt("OFF_FP = r%d; GO_NEXT;", i))
  def(fmt("st_br_not_empty_r_%d", i), fmt("if (r%d != EMPTY) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_not_int_r_%d", i),   fmt("if (UNLIKELY(!IS_INT(r%d))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nilt_ri_%d", i),     fmt("if (UNLIKELY(!((int64_t)r%d <  (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nile_ri_%d", i),     fmt("if (UNLIKELY(!((int64_t)r%d <= (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nigt_ri_%d", i),     fmt("if (UNLIKELY(!((int64_t)r%d >  (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nige_ri_%d", i),     fmt("if (UNLIKELY(!((int64_t)r%d >= (int64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nieq_ri_%d", i),     fmt("if (UNLIKELY(!(r%d == (uint64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  def(fmt("st_br_nine_ri_%d", i),     fmt("if (UNLIKELY(!(r%d != (uint64_t)IMM_PTR))) GO_JUMP; GO_NEXT;", i))
  for j = 0, 4 do
    def(fmt("st_mov_rr_%d_%d", i, j),   fmt("r%d = r%d; GO_NEXT;", i, j))
    def(fmt("st_iadd_rri_%d_%d", i, j), fmt("IADD_RRI(r%d, r%d); GO_NEXT;", i, j))
    def(fmt("st_imul_rri_%d_%d", i, j), fmt("r%d = (r%d - 1ULL) * (uint64_t)IMM_X + 1ULL; GO_NEXT;", i, j))
    def(fmt("st_head_rr_%d_%d", i, j),  fmt("r%d = P(r%d)[1]; GO_NEXT;", i, j))
    def(fmt("st_tail_rr_%d_%d", i, j),  fmt("r%d = P(r%d)[2]; GO_NEXT;", i, j))
    def(fmt("st_upval_rr_%d_%d", i, j), fmt("r%d = *(V *)((char *)P(r%d) + IMM_ADDR); GO_NEXT;", i, j))
    def(fmt("st_vec_at_ci_%d_%d", i, j), fmt([[
  uint64_t idx = (uint64_t)IMM_PTR;
  if (UNLIKELY(idx > VEC_LEN(r%d))) GO_JUMP;
  V *p = S->arena + ((r%d >> 4) & 0x3fffffffULL);
  if (UNLIKELY(VEC_SUB_HDR(p[0]) != VEC_ANY)) GO_JUMP;
  r%d = p[idx];
  GO_NEXT;]], j, j, i))
    def(fmt("st_br_nilt_rr_%d_%d", i, j), fmt("if (!((int64_t)r%d <  (int64_t)r%d)) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nile_rr_%d_%d", i, j), fmt("if (!((int64_t)r%d <= (int64_t)r%d)) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nigt_rr_%d_%d", i, j), fmt("if (!((int64_t)r%d >  (int64_t)r%d)) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nige_rr_%d_%d", i, j), fmt("if (!((int64_t)r%d >= (int64_t)r%d)) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nieq_rr_%d_%d", i, j), fmt("if (!(r%d == r%d)) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nine_rr_%d_%d", i, j), fmt("if (!(r%d != r%d)) GO_JUMP; GO_NEXT;", i, j))
    for k = 0, 4 do
      def(fmt("st_iadd_rrr_%d_%d_%d", i, j, k), fmt("r%d = r%d + r%d - 1ULL; GO_NEXT;", i, j, k))
      def(fmt("st_isub_rrr_%d_%d_%d", i, j, k), fmt("r%d = r%d - r%d + 1ULL; GO_NEXT;", i, j, k))
      def(fmt("st_imul_rrr_%d_%d_%d", i, j, k), fmt("r%d = (uint64_t)((int64_t)r%d >> 1) * (r%d - 1ULL) + 1ULL; GO_NEXT;", i, j, k))
    end
  end
end

for i = 0, 5 do
  def(fmt("st_get_fx_%d", i),   fmt("fx = f%d; GO_NEXT;", i))
  def(fmt("st_put_fx_%d", i),   fmt("f%d = fx; GO_NEXT;", i))
  def(fmt("st_get_fy_%d", i),   fmt("fy = f%d; GO_NEXT;", i))
  def(fmt("st_fimm64_f_%d", i), fmt("f%d = IMM_F64; GO_NEXT;", i))
  def(fmt("st_fload_f_%d", i),  fmt("f%d = FOFF_FP; GO_NEXT;", i))
  def(fmt("st_fstore_f_%d", i), fmt("FOFF_FP = f%d; GO_NEXT;", i))
  def(fmt("st_fadd_fx_%d", i),  fmt("f%d = f%d + fx; GO_NEXT;", i, i))
  def(fmt("st_fsub_fx_%d", i),  fmt("f%d = f%d - fx; GO_NEXT;", i, i))
  def(fmt("st_fmul_fx_%d", i),  fmt("f%d = f%d * fx; GO_NEXT;", i, i))
  def(fmt("st_fdiv_fx_%d", i),  fmt("f%d = f%d / fx; GO_NEXT;", i, i))
  def(fmt("st_fmov_fm_%d", i),  fmt("f%d = IMM_FCONST; GO_NEXT;", i))
  def(fmt("st_fadd_fm_%d", i),  fmt("f%d = f%d + IMM_FCONST; GO_NEXT;", i, i))
  def(fmt("st_fsub_fm_%d", i),  fmt("f%d = f%d - IMM_FCONST; GO_NEXT;", i, i))
  def(fmt("st_fmul_fm_%d", i),  fmt("f%d = f%d * IMM_FCONST; GO_NEXT;", i, i))
  def(fmt("st_fdiv_fm_%d", i),  fmt("f%d = f%d / IMM_FCONST; GO_NEXT;", i, i))
  for r = 0, 4 do
    def(fmt("st_itof_fr_%d_%d", i, r), fmt("f%d = (double)NUM(r%d); GO_NEXT;", i, r))
  end
  for j = 0, 5 do
    def(fmt("st_fmov_ff_%d_%d", i, j),    fmt("f%d = f%d; GO_NEXT;", i, j))
    def(fmt("st_fadd_ff_%d_%d", i, j),    fmt("f%d = f%d + f%d; GO_NEXT;", i, i, j))
    def(fmt("st_fsub_ff_%d_%d", i, j),    fmt("f%d = f%d - f%d; GO_NEXT;", i, i, j))
    def(fmt("st_fmul_ff_%d_%d", i, j),    fmt("f%d = f%d * f%d; GO_NEXT;", i, i, j))
    def(fmt("st_fdiv_ff_%d_%d", i, j),    fmt("f%d = f%d / f%d; GO_NEXT;", i, i, j))
    def(fmt("st_fsqrt_ff_%d_%d", i, j),   fmt("FSQRT_OP(f%d, f%d); GO_NEXT;", i, j))
    def(fmt("st_br_nflt_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d <  f%d))) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nfle_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d <= f%d))) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nfgt_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d >  f%d))) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nfge_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d >= f%d))) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nfeq_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d == f%d))) GO_JUMP; GO_NEXT;", i, j))
    def(fmt("st_br_nfne_ff_%d_%d", i, j), fmt("if (UNLIKELY(!(f%d != f%d))) GO_JUMP; GO_NEXT;", i, j))
  end
end

-- 1. Build Native x86-64 Copy-and-Patch bytes via Clang + objdump
-- The C every stencil body is written against: types, tags, helpers, and the Vm prefix the
-- stencils see. The native stencils add holes and GO_*; the threaded handlers add TH_*.
local core_prelude = [[
#include <stdint.h>
#include <stddef.h>
#define CL_CC      __attribute__((preserve_none))
#define CL_SLOW_CC __attribute__((preserve_all))
#define CL_TAIL    __attribute__((musttail)) return
#define LIKELY(e)   __builtin_expect(!!(e), 1)
#define UNLIKELY(e) __builtin_expect(!!(e), 0)

typedef uint64_t V;
enum { PAIR = 0, STR = 1, FN = 2, SYM = 3, VEC = 4, FLT = 5, PTR = 6 };
enum { VEC_ANY = 0, VEC_F64 = 1, VEC_I64 = 2, VEC_I32 = 3, VEC_U8 = 4 };
enum { F_ANY=0, F_INT=1, F_NIL=2, F_BOOL=3, F_LIST=4, F_FULL=5, F_NONE=6, F_STR=7, F_FN=8, F_VEC=9, F_FLT=10 };
enum { SELF=-1, RIP=-2, RFP=-3, SA=-4, SB=-5, SWAP=-6, BASE=-7, MARK=-8, LIMIT=-9 };
enum {
  RT_PRIM=0, RT_GLOBAL=1, RT_VEC=2, RT_CLOS=3, RT_TIDY=4,
  RT_DEFER_PUSH=5, RT_DEFER_POP=6, RT_APPLY_MANY=7,
  RT_GROW=8, RT_CSTR=9, RT_GROW_F64=10, RT_VEC_AT=11, RT_PROMOTE_AB=12, RT_HOST_CALL=13
};
#define CHUNK   8192
#define NIL     ((V)2)
#define FALSE   ((V)10)
#define TRUE    ((V)18)
#define EMPTY   ((V)26)
#define IS_INT(v)  (((v) & 1) != 0)
#define IS_FILE(v) (((v) & 15) == 4)
#define IS_VEC(v)  (((v) & 15) == 12)
#define IS_PTR(v)  ((v) != 0 && ((v) & 7) == 0)
#define INT(n)     (((V)(uint64_t)(int64_t)(n) << 1) | 1ULL)
#define NUM(v)     ((int64_t)(v) >> 1)
#define P(v)       ((V *)(uintptr_t)(v))
#define HDR(k, n)        (((V)(n) << 8) | ((V)(k) << 1) | 1ULL)
#define HDR_EX(k, s, n)  (((V)(n) << 8) | ((V)(s) << 4) | ((V)(k) << 1) | 1ULL)
#define KIND(v)          ((int)((P(v)[0] >> 1) & 7))
#define VEC_SUB_HDR(h)   ((int)(((h) >> 4) & 15))
#define LEN(v)           ((size_t)(P(v)[0] >> 8))
#define VEC_LEN(v)       ((size_t)((v) >> 34))
#define IS(v, k)         (IS_PTR(v) && KIND(v) == (k))
#define TRUTHY(v)        ((v) != NIL && (v) != FALSE)
#define BOOL(e)          ((e) ? TRUE : FALSE)
static inline size_t vec_data_words(int sub, size_t n) {
  size_t b = n * (sub == VEC_I32 ? 4ULL : sub == VEC_U8 ? 1ULL : 8ULL);
  return (b + 7ULL) >> 3;
}
static inline int in_scratch(V y, V *arena, V *base, V *a) {
  if (IS_PTR(y)) return P(y) >= base && P(y) < a;
  if (IS_VEC(y) && VEC_LEN(y) > 0) {
    V *hy = arena + ((y >> 4) & 0x3fffffffULL);
    return hy < a && hy + 1 + vec_data_words(VEC_SUB_HDR(hy[0]), VEC_LEN(y)) > base;
  }
  return 0;
}
static inline int is_list(V v) { return v == EMPTY || IS(v, PAIR); }
static inline int fact_of_val(V v) {
  if (v & 1) return F_INT;
  if (v == NIL) return F_NIL;
  if (v == TRUE || v == FALSE) return F_BOOL;
  if (v == EMPTY) return F_NONE;
  if (IS_VEC(v)) return F_VEC;
  if (IS_FILE(v)) return F_ANY;
  int k = KIND(v);
  if (k == PAIR) return F_FULL;
  if (k == STR)  return F_STR;
  if (k == FN)   return F_FN;
  if (k == FLT)  return F_FLT;
  return F_ANY;
}

typedef struct Vm { V *fp, *a, *b, *arena; uint64_t r[8]; double f[8]; uint64_t stage[256]; } Vm;
]]
local nat_src = { core_prelude .. [[
#define PARAMS Vm *S, V *fp, V *a, V *b, \
               uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3, uint64_t r4, \
               uint64_t x, uint64_t y, \
               double f0, double f1, double f2, double f3, double f4, double f5, \
               double fx, double fy
#define ARGS   S, fp, a, b, r0, r1, r2, r3, r4, x, y, f0, f1, f2, f3, f4, f5, fx, fy

#define HIDDEN __attribute__((visibility("hidden")))
extern HIDDEN CL_CC uint64_t H_NEXT(PARAMS);
extern HIDDEN CL_CC uint64_t H_JUMP(PARAMS);
extern HIDDEN CL_CC uint64_t H_COLD(PARAMS);
extern HIDDEN CL_CC uint64_t H_VER(PARAMS);
extern HIDDEN CL_SLOW_CC uint64_t H_RT(Vm *S, int64_t op, int64_t aux);
extern HIDDEN char H_IMM32[], H_IMM32B[], H_COUNT[], H_FCONST[];
static inline int64_t hole_imm32(void) { int64_t v; __asm__("movq $H_IMM32, %0" : "=r"(v)); return v; }
static inline int64_t hole_imm32b(void){ int64_t v; __asm__("movq $H_IMM32B, %0": "=r"(v)); return v; }
static inline uint64_t hole_imm64(void){ uint64_t v; __asm__("movabsq $H_IMM64, %0": "=r"(v)); return v; }
static inline double hole_fimm64(void) {
  uint64_t bits = hole_imm64(); double d;
  __builtin_memcpy(&d, &bits, 8);
  return d;
}
#define IMM_X           hole_imm32()
#define IMM_ADDR        ((int64_t)H_IMM32)
#define IMM_PTR         ((intptr_t)H_IMM32)
#define IMM_Y           hole_imm32b()
#define IMM_L           hole_imm64()
#define IMM_F64         hole_fimm64()
#define IMM_FCONST      (*(const double *)H_FCONST)
#define OFF_FP          (*(uint64_t *)((char *)fp + IMM_ADDR))
#define FOFF_FP         (*(double   *)((char *)fp + IMM_ADDR))
#define IADD_X_IMM      __asm__("leaq H_IMM32(%0), %0" : "+r"(x))
#define IADD_RRI(d, s)  __asm__("leaq H_IMM32(%1), %0" : "=r"(d) : "r"(s))
#define FSQRT_OP(d, s)  __asm__("sqrtsd %1, %0" : "=x"(d) : "x"(s))
#define CALL_RT         H_RT
#define SAVE_GPRS       do { S->r[0]=r0; S->r[1]=r1; S->r[2]=r2; S->r[3]=r3; S->r[4]=r4; } while (0)
#define LOAD_GPRS       do { r0=S->r[0]; r1=S->r[1]; r2=S->r[2]; r3=S->r[3]; r4=S->r[4]; } while (0)
#define GO_NEXT         CL_TAIL H_NEXT(ARGS)
#define GO_JUMP         CL_TAIL H_JUMP(ARGS)
#define GO_COLD         CL_TAIL H_COLD(ARGS)
#define GO_VER          CL_TAIL H_VER(ARGS)
]] }

for _, d in ipairs(defs) do
  nat_src[#nat_src + 1] = fmt("CL_CC uint64_t %s(PARAMS) { %s }\n", d.name, d.nat_body or d.body)
end

local f = assert(io.open(tmp_c, "w")); f:write(table.concat(nat_src)); f:close()
assert(os.execute("clang -std=gnu11 -O2 -Wno-tautological-compare -ffunction-sections -fno-pic -fno-plt -fno-jump-tables -fno-stack-protector -fno-asynchronous-unwind-tables -mcmodel=small -c " .. tmp_c .. " -o " .. tmp_o))

local hmap = { H_NEXT="N", H_JUMP="J", H_COLD="C", H_VER="V", H_RT="F", H_COUNT="#", H_FCONST="M", H_IMM32="X", H_IMM32B="Y", H_IMM64="L" }
local funcs, cur = {}, nil
local p = assert(io.popen("objdump -dr " .. tmp_o, "r"))
for line in p:lines() do
  local fn = line:match("^[0-9a-f]+ <(st_[%w_]+)>:")
  if fn then cur = { name = fn, bytes = {}, holes = {}, insns = {} }; funcs[fn] = cur
  elseif cur then
    local off_s, hex, asm = line:match("^%s*([0-9a-f]+):%s+([0-9a-f][0-9a-f %s]-)%s%s+(.*)$")
    if not off_s then off_s, hex = line:match("^%s*([0-9a-f]+):%s+([0-9a-f][0-9a-f ]+)%s*$") end
    if off_s and hex then
      local base = tonumber(off_s, 16)
      if asm then cur.insns[#cur.insns + 1] = { off = base, asm = asm } end
      for b in hex:gmatch("[0-9a-f][0-9a-f]") do cur.bytes[base + 1] = tonumber(b, 16); base = base + 1 end
    else
      local roff, rtype, sym_s = line:match("^%s*([0-9a-f]+):%s+([%w_]+)%s+(.+)$")
      if roff and sym_s then
        local sname, add_s = sym_s:match("^([%w_]+)([%+%-]0x[0-9a-f]+)$")
        if not sname then sname = sym_s:match("^([%w_]+)$") end
        local hch = hmap[sname]
        assert(hch and not rtype:find("GOT"), "bad relocation in " .. cur.name .. ": " .. line)
        local add = 0
        if add_s then local sg, hx = add_s:match("^([%+%-])0x([0-9a-f]+)$"); add = tonumber(hx, 16) * (sg == "-" and -1 or 1) end
        cur.holes[#cur.holes + 1] = { at = tonumber(roff, 16), hole = hch, add = add }
      end
    end
  end
end
p:close(); os.remove(tmp_c); os.remove(tmp_o)

-- 2. Transform each stencil body 1:1 into a portable C11 `preserve_none` threaded handler
local function build_threaded(d)
  if d.th_body then return d.th_body, d.th_ops, false end
  local b = d.body
  local uses_r4 = b:find("%f[%w_]r4%f[^%w_]") ~= nil
  local ops, idx = {}, {}
  local function add_op(k)
    if not idx[k] then ops[#ops + 1] = k; idx[k] = #ops - 1 end
    return idx[k]
  end
  if b:find("IMM_X") or b:find("IMM_ADDR") or b:find("IMM_PTR") or b:find("OFF_FP") or b:find("FOFF_FP") or b:find("IADD_X_IMM") or b:find("IADD_RRI") then add_op("X") end
  if b:find("IMM_Y")      then add_op("Y") end
  if b:find("IMM_L") or b:find("IMM_F64") then add_op("L") end
  if b:find("IMM_FCONST") then add_op("M") end
  if b:find("GO_VER")     then add_op("V") end
  if b:find("GO_JUMP") or b:find("GO_COLD") then add_op("J") end

  local tb = b
  tb = tb:gsub("FOFF_FP",    function() return fmt("(*(double *)((char *)fp + (int64_t)ip[%d]))", idx.X) end)
  tb = tb:gsub("OFF_FP",     function() return fmt("(*(uint64_t *)((char *)fp + (int64_t)ip[%d]))", idx.X) end)
  tb = tb:gsub("IADD_X_IMM", function() return fmt("x = x + ip[%d]", idx.X) end)
  tb = tb:gsub("IADD_RRI%(([^,]+),%s*([^%)]+)%)", function(dst, src) return fmt("%s = %s + ip[%d]", dst, src, idx.X) end)
  tb = tb:gsub("FSQRT_OP%(([^,]+),%s*([^%)]+)%)", function(dst, src) return fmt("%s = cl_sqrt(%s)", dst, src) end)
  tb = tb:gsub("IMM_ADDR",   function() return fmt("((int64_t)ip[%d])", idx.X) end)
  tb = tb:gsub("IMM_PTR",    function() return fmt("((int64_t)ip[%d])", idx.X) end)
  tb = tb:gsub("IMM_X",      function() return fmt("((int64_t)ip[%d])", idx.X) end)
  tb = tb:gsub("IMM_Y",      function() return fmt("((int64_t)ip[%d])", idx.Y) end)
  tb = tb:gsub("IMM_F64",    function() return fmt("th_f64(ip[%d])", idx.L) end)
  tb = tb:gsub("IMM_L",      function() return fmt("(ip[%d])", idx.L) end)
  tb = tb:gsub("IMM_FCONST", function() return fmt("th_f64(ip[%d])", idx.M) end)
  tb = tb:gsub("CALL_RT",    "cl_jit_rt")
  tb = tb:gsub("SAVE_GPRS",  "TH_SAVE_GPRS")
  tb = tb:gsub("LOAD_GPRS",  "TH_LOAD_GPRS")
  tb = tb:gsub("GO_VER",     function() return fmt("TH_GOTO(ip[%d])", idx.V) end)
  tb = tb:gsub("GO_JUMP",    function() return fmt("TH_GOTO(ip[%d])", idx.J) end)
  tb = tb:gsub("GO_COLD",    function() return fmt("TH_GOTO(ip[%d])", idx.J) end)
  tb = tb:gsub("GO_NEXT",    fmt("TH_NEXT(%d)", #ops))
  return tb, ops, uses_r4
end

-- The threaded calling convention: handlers take ip (their operands) and the registers.
local threaded_macros = [[
#if CL_TH_NREGS > 4
#define TH_PARAMS const uint64_t *ip, Vm *S, V *fp, V *a, V *b, \
                  uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3, uint64_t r4, \
                  uint64_t x, uint64_t y, \
                  double f0, double f1, double f2, double f3, double f4, double f5, double fx, double fy
#define TH_ARGS   S, fp, a, b, r0, r1, r2, r3, r4, x, y, f0, f1, f2, f3, f4, f5, fx, fy
#define TH_SAVE_GPRS do { S->r[0]=r0; S->r[1]=r1; S->r[2]=r2; S->r[3]=r3; S->r[4]=r4; } while (0)
#define TH_LOAD_GPRS do { r0=S->r[0]; r1=S->r[1]; r2=S->r[2]; r3=S->r[3]; r4=S->r[4]; } while (0)
#define TH_RET_GPRS(v) (v), 0, 0, 0, 0, 0, 0
#define CL_TH_R4(fn) (&(fn))
#else
#define TH_PARAMS const uint64_t *ip, Vm *S, V *fp, V *a, V *b, \
                  uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3, \
                  uint64_t x, uint64_t y, \
                  double f0, double f1, double f2, double f3, double f4, double f5, double fx, double fy
#define TH_ARGS   S, fp, a, b, r0, r1, r2, r3, x, y, f0, f1, f2, f3, f4, f5, fx, fy
#define TH_SAVE_GPRS do { S->r[0]=r0; S->r[1]=r1; S->r[2]=r2; S->r[3]=r3; } while (0)
#define TH_LOAD_GPRS do { r0=S->r[0]; r1=S->r[1]; r2=S->r[2]; r3=S->r[3]; } while (0)
#define TH_RET_GPRS(v) (v), 0, 0, 0, 0, 0
#define CL_TH_R4(fn) 0
#endif
#define TH_RET_FPRS(fv) (fv), 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0

typedef CL_CC uint64_t (*ThFn)(TH_PARAMS);
#define TH_NEXT(k)   do { ThFn _fn = (ThFn)(uintptr_t)ip[(k)]; CL_TAIL _fn(ip + ((k) + 1), TH_ARGS); } while (0)
#define TH_GOTO(w)   do { const uint64_t *_to = (const uint64_t *)(uintptr_t)(w); ThFn _fn = (ThFn)(uintptr_t)_to[0]; CL_TAIL _fn(_to + 1, TH_ARGS); } while (0)
#define TH_RET_DISPATCH(to, gv, fv) do { ThFn _fn = (ThFn)(uintptr_t)(to)[0]; CL_TAIL _fn((to) + 1, S, fp, a, b, TH_RET_GPRS(gv), TH_RET_FPRS(fv)); } while (0)
]]
local out = { [[
/* Generated by mkstencils.lua: unified 1:1 x86-64 stencils, zero-PROT_EXEC threaded handlers, & Wasm SSA br_table. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wtautological-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wself-assign"

static inline double th_f64(uint64_t b) { double d; __builtin_memcpy(&d, &b, 8); return d; }

#ifndef __wasm__
]] .. threaded_macros .. [[

static __attribute__((unused)) CL_CC uint64_t th_nop2(TH_PARAMS) { TH_NEXT(2); }
#else
typedef void *ThFn;
#define CL_TH_R4(fn) 0
#define TH_SAVE_GPRS do { S->r[0]=r0; S->r[1]=r1; S->r[2]=r2; S->r[3]=r3; S->r[4]=r4; } while (0)
#define TH_LOAD_GPRS do { r0=S->r[0]; r1=S->r[1]; r2=S->r[2]; r3=S->r[3]; r4=S->r[4]; } while (0)
#define TH_NEXT(k)   do { ip += (k); goto next_op; } while (0)
#define TH_GOTO(w)   do { ip = (const uint64_t *)(uintptr_t)(w); goto next_op; } while (0)
#define TH_RET_DISPATCH(to, gv, fv) do { \
  uint64_t _gv = (gv); double _fv = (fv); \
  r0 = _gv; r1 = r2 = r3 = r4 = x = y = 0; \
  f0 = _fv; f1 = f2 = f3 = f4 = f5 = fx = fy = 0.0; \
  ip = (to); goto next_op; \
} while (0)
#endif

typedef struct { uint16_t at; char hole; int16_t add; } Hole;
typedef struct {
#if CL_HAS_NATIVE_JIT
  const char *code; uint16_t size, nholes; const Hole *holes;
#endif
  ThFn th; uint16_t op_id; uint8_t nth_ops; char th_ops[4];
} Stencil;
#if CL_HAS_NATIVE_JIT
#define CL_NAT_INIT(c, s, nh, h) c, s, nh, h,
#else
#define CL_NAT_INIT(c, s, nh, h)
#endif
#ifdef __wasm__
#define CL_TH_FN(ref) 0
#else
#define CL_TH_FN(ref) (ref)
#endif

]] }

local wasm_cases = {}
local sources = {}  -- each threaded body as C text, for ahead-of-time compilation (cosl --emit-c)
local function c_string(text)
  return '"' .. text:gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n') .. '"'
end
for op_id, d in ipairs(defs) do
  local name = d.name
  local th_name = "th_" .. name:sub(4)
  local tb, ops, uses_r4 = build_threaded(d)
  sources[#sources + 1] = fmt("{&%s,%s,%d}", name, c_string(tb), uses_r4 and 1 or 0)
  wasm_cases[#wasm_cases + 1] = fmt("      case %d: { %s }\n", op_id, tb)
  out[#out + 1] = "#ifndef __wasm__\n"
  if uses_r4 then out[#out + 1] = "#if CL_TH_NREGS > 4\n" end
  out[#out + 1] = fmt("static __attribute__((unused)) CL_CC uint64_t %s(TH_PARAMS) { %s }\n", th_name, tb)
  if uses_r4 then out[#out + 1] = "#endif\n" end
  out[#out + 1] = "#endif\n"

  local st = assert(funcs[name], "missing objdump function " .. name)
  local n, nh = #st.bytes, #st.holes
  -- 1. Strip trailing `jmp H_NEXT` fallthrough (e9 rel32)
  if nh > 0 then
    local last = st.holes[nh]
    if last.hole == "N" and last.at + 4 == n and st.bytes[last.at] == 0xe9 then n = n - 5; nh = nh - 1 end
  end
  -- 2. Invert trailing `jcc H_NEXT; jmp H_JUMP` -> `j!cc H_JUMP` (zero-branch hot fallthrough!)
  if nh >= 2 then
    local h1, h2 = st.holes[nh - 1], st.holes[nh]
    if h1.hole == "N" and h2.hole == "J" and h2.at + 4 == n and st.bytes[h2.at] == 0xe9 and
       h1.at + 4 == h2.at - 1 and st.bytes[h1.at - 1] == 0x0f and
       st.bytes[h1.at] >= 0x80 and st.bytes[h1.at] <= 0x8f then
      local safe = true
      for i = 1, #st.insns - 2 do
        if st.insns[i].asm:match("^j") then safe = false; break end
      end
      if safe then
        st.bytes[h1.at] = st.bytes[h1.at] ~ 1
        h1.hole = "J"
        n = n - 5
        nh = nh - 1
      end
    end
  end

  local hs = "0"
  if nh > 0 then
    local hp = {}
    for i = 1, nh do hp[i] = fmt("{%d,'%s',%d}", st.holes[i].at, st.holes[i].hole, st.holes[i].add) end
    out[#out + 1] = fmt("#if CL_HAS_NATIVE_JIT\nstatic const Hole ho_%s[] = {%s};\n#endif\n", name, table.concat(hp, ","))
    hs = "ho_" .. name
  end
  local bs = {}
  for i = 1, n do bs[i] = fmt("\\x%02x", st.bytes[i]) end
  local oc = { "0", "0", "0", "0" }
  for i = 1, #ops do oc[i] = "'" .. ops[i] .. "'" end
  local th_ref = uses_r4 and fmt("CL_TH_R4(%s)", th_name) or ("&" .. th_name)
  out[#out + 1] = fmt('static const Stencil %s = {CL_NAT_INIT("%s", %d, %d, %s) CL_TH_FN(%s), %d, %d, {%s}};\n',
                      name, table.concat(bs), n, nh, hs, th_ref, op_id, #ops, table.concat(oc, ","))
end

out[#out + 1] = [[
#ifdef __wasm__
static __attribute__((noinline)) uint64_t wasm_run_tape(const uint64_t *ip, Vm *S) {
  V *fp = S->fp, *a = S->a, *b = S->b;
  uint64_t r0 = S->r[0], r1 = S->r[1], r2 = S->r[2], r3 = S->r[3], r4 = S->r[4], x = S->r[5], y = S->r[6];
  double f0 = S->f[0], f1 = S->f[1], f2 = S->f[2], f3 = S->f[3], f4 = S->f[4], f5 = S->f[5], fx = S->f[6], fy = S->f[7];
  for (;;) {
    switch ((uint32_t)*ip++) {
      case 0: { TH_NEXT(2); }
]] .. table.concat(wasm_cases) .. [[
      default: __builtin_unreachable();
    }
    next_op:;
  }
}
#endif
]]

local function arr1(tname, prefix, n)
  local items = {}
  for i = 0, n - 1 do items[i + 1] = "&" .. prefix .. "_" .. i end
  out[#out + 1] = fmt("static const Stencil *const %s[%d] = {%s};\n", tname, n, table.concat(items, ","))
end
arr1("tbl_get_x", "st_get_x", 5);     arr1("tbl_put_x", "st_put_x", 5)
arr1("tbl_get_y", "st_get_y", 5);     arr1("tbl_put_y", "st_put_y", 5)
arr1("tbl_imm32_r", "st_imm32_r", 5); arr1("tbl_imm64_r", "st_imm64_r", 5)
arr1("tbl_load_r", "st_load_r", 5);   arr1("tbl_store_r", "st_store_r", 5)
arr1("tbl_br_not_empty_r", "st_br_not_empty_r", 5)
arr1("tbl_br_not_int_r", "st_br_not_int_r", 5)
arr1("tbl_br_nilt_ri", "st_br_nilt_ri", 5); arr1("tbl_br_nile_ri", "st_br_nile_ri", 5)
arr1("tbl_br_nigt_ri", "st_br_nigt_ri", 5); arr1("tbl_br_nige_ri", "st_br_nige_ri", 5)
arr1("tbl_br_nieq_ri", "st_br_nieq_ri", 5); arr1("tbl_br_nine_ri", "st_br_nine_ri", 5)
arr1("tbl_get_fx", "st_get_fx", 6);   arr1("tbl_put_fx", "st_put_fx", 6)
arr1("tbl_get_fy", "st_get_fy", 6)
arr1("tbl_fimm64_f", "st_fimm64_f", 6)
arr1("tbl_fload_f", "st_fload_f", 6); arr1("tbl_fstore_f", "st_fstore_f", 6)
arr1("tbl_fadd_fx", "st_fadd_fx", 6); arr1("tbl_fsub_fx", "st_fsub_fx", 6)
arr1("tbl_fmul_fx", "st_fmul_fx", 6); arr1("tbl_fdiv_fx", "st_fdiv_fx", 6)
arr1("tbl_fmov_fm", "st_fmov_fm", 6)
arr1("tbl_fadd_fm", "st_fadd_fm", 6); arr1("tbl_fsub_fm", "st_fsub_fm", 6)
arr1("tbl_fmul_fm", "st_fmul_fm", 6); arr1("tbl_fdiv_fm", "st_fdiv_fm", 6)

local function arr2(tname, prefix, n, m)
  m = m or n
  local rows = {}
  for i = 0, n - 1 do
    local row = {}
    for j = 0, m - 1 do row[j + 1] = fmt("&%s_%d_%d", prefix, i, j) end
    rows[i + 1] = "{" .. table.concat(row, ",") .. "}"
  end
  out[#out + 1] = fmt("static const Stencil *const %s[%d][%d] = {%s};\n", tname, n, m, table.concat(rows, ","))
end
local function arr3(tname, prefix, n)
  local slabs = {}
  for i = 0, n - 1 do
    local rows = {}
    for j = 0, n - 1 do
      local row = {}
      for k = 0, n - 1 do row[k + 1] = fmt("&%s_%d_%d_%d", prefix, i, j, k) end
      rows[j + 1] = "{" .. table.concat(row, ",") .. "}"
    end
    slabs[i + 1] = "{" .. table.concat(rows, ",") .. "}"
  end
  out[#out + 1] = fmt("static const Stencil *const %s[%d][%d][%d] = {%s};\n", tname, n, n, n, table.concat(slabs, ","))
end
arr2("tbl_mov_rr", "st_mov_rr", 5)
arr2("tbl_iadd_rri", "st_iadd_rri", 5); arr2("tbl_imul_rri", "st_imul_rri", 5)
arr2("tbl_head_rr", "st_head_rr", 5);   arr2("tbl_tail_rr", "st_tail_rr", 5)
arr2("tbl_upval_rr", "st_upval_rr", 5); arr2("tbl_vec_at_ci", "st_vec_at_ci", 5)
arr2("tbl_br_nilt_rr", "st_br_nilt_rr", 5); arr2("tbl_br_nile_rr", "st_br_nile_rr", 5)
arr2("tbl_br_nigt_rr", "st_br_nigt_rr", 5); arr2("tbl_br_nige_rr", "st_br_nige_rr", 5)
arr2("tbl_br_nieq_rr", "st_br_nieq_rr", 5); arr2("tbl_br_nine_rr", "st_br_nine_rr", 5)
arr3("tbl_iadd_rrr", "st_iadd_rrr", 5); arr3("tbl_isub_rrr", "st_isub_rrr", 5); arr3("tbl_imul_rrr", "st_imul_rrr", 5)
arr2("tbl_fmov_ff", "st_fmov_ff", 6)
arr2("tbl_fadd_ff", "st_fadd_ff", 6); arr2("tbl_fsub_ff", "st_fsub_ff", 6)
arr2("tbl_fmul_ff", "st_fmul_ff", 6); arr2("tbl_fdiv_ff", "st_fdiv_ff", 6)
arr2("tbl_fsqrt_ff", "st_fsqrt_ff", 6)
arr2("tbl_itof_fr", "st_itof_fr", 6, 5)
arr2("tbl_br_nflt_ff", "st_br_nflt_ff", 6); arr2("tbl_br_nfle_ff", "st_br_nfle_ff", 6)
arr2("tbl_br_nfgt_ff", "st_br_nfgt_ff", 6); arr2("tbl_br_nfge_ff", "st_br_nfge_ff", 6)
arr2("tbl_br_nfeq_ff", "st_br_nfeq_ff", 6); arr2("tbl_br_nfne_ff", "st_br_nfne_ff", 6)
-- What a file of superinstructions (cosl --emit-c) is compiled against, before linking with
-- the runtime: the same prelude, the threaded convention, and the one runtime entry handlers use.
local aot_prelude = core_prelude .. [[
static inline double th_f64(uint64_t b) { double d; __builtin_memcpy(&d, &b, 8); return d; }
static inline double cl_sqrt(double d) {
#if defined(__x86_64__)
  double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(d)); return r;
#else
  return __builtin_sqrt(d);
#endif
}
CL_SLOW_CC uint64_t cl_jit_rt(Vm *S, int64_t op, int64_t aux);
]] .. threaded_macros
out[#out + 1] = fmt([[
#ifndef __wasm__
static const __attribute__((unused)) char g_stencil_prelude[] = %s;
#endif
]], c_string(aot_prelude))
out[#out + 1] = fmt([[
#ifndef __wasm__
/* Every stencil with its threaded body as C text (cosl --emit-c composes them; see aot.h) */
typedef struct { const Stencil *st; const char *body; uint8_t uses_r4; } StencilSource;
static const __attribute__((unused)) StencilSource g_stencil_sources[%d] = {%s};
#endif
]], #sources, table.concat(sources, ",\n"))
out[#out + 1] = "\n#pragma clang diagnostic pop\n"

local out_path = dir .. "/stencils.h"
local wf = assert(io.open(out_path, "w")); wf:write(table.concat(out)); wf:close()
io.stderr:write(fmt("mkstencils.lua: built %d 1:1 native+threaded stencils -> %s (%d lines)\n", #defs, out_path, #out))
