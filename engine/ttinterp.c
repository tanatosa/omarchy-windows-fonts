/* ttinterp.c - TrueType bytecode interpreter, DirectWrite-compatible.
 *
 * Every handler has the signature
 *     const uint8_t *h(LGS *gs, const uint8_t *ip, int opcode)
 * and returns the next instruction pointer.  On error it stores the error
 * code at gs+0xa8 and returns gs->insEnd (gs+0xb0), which ends the loop.
 *
 * State is kept in DirectWrite's layouts (local graphics state "LGS",
 * global graphics state "GGS", zone elements), accessed by offset; see the
 * field macros below.  Function-pointer fields hold TTI_FN tags (ttinterp.h).
 */
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "ttinterp.h"

#define MS
typedef const uint8_t *(MS *handler_fn)(void *gs, const uint8_t *ip, int op);

#define FLD(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

/* ---- LGS (fnt_LocalGraphicStateType) ---- */
#define L_CE0(g)     FLD(uint8_t *, g, 0x00)
#define L_CE1(g)     FLD(uint8_t *, g, 0x08)
#define L_CE2(g)     FLD(uint8_t *, g, 0x10)
#define L_PVX(g)     FLD(int16_t, g, 0x18)
#define L_PVY(g)     FLD(int16_t, g, 0x1a)
#define L_FVX(g)     FLD(int16_t, g, 0x1c)
#define L_FVY(g)     FLD(int16_t, g, 0x1e)
#define L_DPVX(g)    FLD(int16_t, g, 0x20)
#define L_DPVY(g)    FLD(int16_t, g, 0x22)
#define L_SP(g)      FLD(int32_t *, g, 0x28)
#define L_ELEM(g)    FLD(uint8_t *, g, 0x38)        /* [0] twilight, [1] glyph; 0x70 each */
#define L_GGS(g)     FLD(uint8_t *, g, 0x40)
#define L_RP0(g)     FLD(int32_t, g, 0x50)
#define L_RP1(g)     FLD(int32_t, g, 0x54)
#define L_RP2(g)     FLD(int32_t, g, 0x58)
#define L_LOOP(g)    FLD(int32_t, g, 0x5c)
#define L_PFPROJ(g)  FLD(int16_t, g, 0x62)
#define L_CACHE(g)   FLD(uint16_t, g, 0xa4)
#define L_ERR(g)     FLD(int32_t, g, 0xa8)
#define L_END(g)     FLD(const uint8_t *, g, 0xb0)
#define L_START(g)   FLD(const uint8_t *, g, 0xb8)

/* ---- GGS (fnt_GlobalGraphicStateType) ---- */
#define G_STACK(G)   FLD(int32_t *, G, 0x00)
#define G_STKSZ(G)   FLD(uint16_t, G, 0x08)
#define G_ENGINE(G, i) FLD(int32_t, G, 0x24 + 4 * (i))
#define G_CVTCI(G)   FLD(int32_t, G, 0x78)
#define G_SWCI(G)    FLD(int32_t, G, 0x7c)
#define G_SW(G)      FLD(int32_t, G, 0x80)
#define G_MINDIST(G) FLD(int32_t, G, 0x8c)
#define G_ROUNDFN(G) FLD(void *, G, 0x90)
#define G_DBASE(G)   FLD(uint16_t, G, 0xa8)
#define G_DSHIFT(G)  FLD(uint16_t, G, 0xaa)
#define G_SWFU(G)    FLD(int16_t, G, 0xae)
#define G_SCALEFN(G) FLD(void *, G, 0xe8)

/* scale functions (GGS+0xd8/e0/e8 with params at +0x130/140/150):
 * shift, rounded divide or saturating 16.16 multiply */
static int32_t call_scale(void *fn, uint8_t *sp, int32_t v) {
    if (fn == TTI_FN(TTI_F_SCALE_SHIFT)) return (int32_t)(v * FLD(int32_t, sp, 8) + (FLD(int32_t, sp, 4) >> 1)) >> FLD(int32_t, sp, 0xc);
    if (fn == TTI_FN(TTI_F_SCALE_DIV)) {   /* non-power-of-two upem: rounded signed divide */
        int32_t m = v * FLD(int32_t, sp, 8), r = FLD(int32_t, sp, 4);
        return v >= 0 ? ((r >> 1) + m) / r : -(((r >> 1) - m) / r);
    }
    if (fn == TTI_FN(TTI_F_SCALE_FIXMUL)) {   /* large multiplier: FixMul(v, 16.16 scale), saturated */
        int64_t t = (int64_t)v * FLD(int32_t, sp, 0);
        t = (t + 0x8000 + (t >> 63)) >> 16;
        return t > 0x7fffffff ? 0x7fffffff : t < -0x7fffffffL - 1 ? (int32_t)0x80000000 : (int32_t)t;
    }
    abort();
}

enum {
    E_DIV0 = 0x1103, E_UNDERFLOW = 0x1110, E_OVERFLOW = 0x1111, E_STACKIDX = 0x1113,
    E_ZONE = 0x1116, E_INSPTR = 0x111d,
};

static const uint8_t *fail(void *g, int code) { L_ERR(g) = code; return L_END(g); }
static long depth(void *g) { return L_SP(g) - G_STACK(L_GGS(g)); }
static int room(void *g, long n) { return L_SP(g) + n <= G_STACK(L_GGS(g)) + G_STKSZ(L_GGS(g)); }

#define NEED(n) do { if (depth(g) < (n)) return fail(g, E_UNDERFLOW); } while (0)
#define POP()   (*--L_SP(g))
#define TOP(i)  (L_SP(g)[-1 - (i)])

/* 16.16 multiply, rounded, saturating */
static int32_t fixmul(int32_t a, int32_t b) {
    int64_t p = (int64_t)a * b;
    p = (p + 0x8000 + (p >> 63)) >> 16;
    return p > 0x7fffffff ? 0x7fffffff : p < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)p;
}
/* 16.16 divide, rounded half away from zero, saturating (b == 0 -> 0x7fffffff) */
static int32_t fixdiv(int32_t a, int32_t b) {
    int64_t n = (int64_t)a << 16, h = b / 2;
    n = ((b < 0) == (n < 0)) ? n + h : n - h;
    if (!b) return 0x7fffffff;
    int64_t q = n / b;
    return q > 0x7fffffff ? 0x7fffffff : q < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)q;
}
/* square root of a 2.30 value, bit by bit, rounded */
static int32_t fsqrt(int32_t v) {
    if (v < 0) return (int32_t)0x80000000;
    uint32_t x = (uint32_t)v, r = x >= 0x40000000u ? 0x40000000u : 0, a = x >= 0x40000000u ? x - 0x40000000u : x;
    for (uint32_t b = 0x10000000u; b; b >>= 1) {
        uint32_t t = b + r;
        if (a >= t) { a -= t; r += 2 * b; }
        a += a;
    }
    if (a > r) { a -= r; r++; a = a * 2 - 1; }
    else a += a;
    return (int32_t)(r + (a > r));
}

/* num / den rounded half away from zero; den == 0 saturates */
static int32_t rdiv(int32_t den, int64_t num) {
    int64_t h = den / 2;
    int64_t n = ((den < 0) == (num < 0)) ? num + h : num - h;
    if (den == 0) return n < 0 ? (int32_t)0x80000000 : 0x7fffffff;
    return (int32_t)(n / den);
}

/* ---- rounding helpers -------------------------------------------------------- */
/* round to grid with compensation; a sign change yields 0 */
static int32_t rtg(int32_t v, int32_t c) {
    int32_t r = v >= 0 ? (c + 0x20 + v) & -0x40 : -((c - v + 0x20) & -0x40);
    if ((r ^ v) < 0 && v) r = 0;
    return r;
}
/* NROUND, compensation only */
static int32_t nround(int32_t v, int32_t c) {
    int32_t r = v >= 0 ? v + c : v - c;
    if ((r ^ v) < 0 && v) r = 0;
    return r;
}

/* ---- batch 1: stack, arithmetic, simple state -------------------------------- */
#define POP1_SET(name, store)                                              \
    static const uint8_t *MS name(void *g, const uint8_t *ip, int op) {    \
        (void)op; NEED(1); int32_t v = POP(); store; return ip; }

POP1_SET(op_SRP0, L_RP0(g) = v)
POP1_SET(op_SRP1, L_RP1(g) = v)
POP1_SET(op_SRP2, L_RP2(g) = v)
POP1_SET(op_SLOOP, L_LOOP(g) = v - 1)
POP1_SET(op_SMD, G_MINDIST(L_GGS(g)) = v)
POP1_SET(op_SCVTCI, G_CVTCI(L_GGS(g)) = v)
POP1_SET(op_SSWCI, G_SWCI(L_GGS(g)) = v; L_CACHE(g) = 0)
POP1_SET(op_SDB, G_DBASE(L_GGS(g)) = (uint16_t)v)
POP1_SET(op_SDS, G_DSHIFT(L_GGS(g)) = (uint16_t)v)

static const uint8_t *MS op_SSW(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g);
    L_CACHE(g) = 0;
    NEED(1);
    int16_t v = (int16_t)POP();
    G_SWFU(G) = v;
    G_SW(G) = call_scale(G_SCALEFN(G), G + 0x150, v);
    return ip;
}

static const uint8_t *MS op_SZP(void *g, const uint8_t *ip, int op) {
    NEED(1);
    int32_t v = POP();
    if ((uint32_t)v > 1) return fail(g, E_ZONE);
    uint8_t *z = L_ELEM(g) + (long)v * 0x70;
    switch (op) {
    case 0x13: L_CE0(g) = z; break;
    case 0x14: L_CE1(g) = z; break;
    case 0x15: L_CE2(g) = z; break;
    default:   L_CE2(g) = L_CE1(g) = L_CE0(g) = z; break;
    }
    L_CACHE(g) = 0;
    return ip;
}

static const uint8_t *MS op_DUP(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    if (!room(g, 1)) return fail(g, E_OVERFLOW);
    int32_t v = TOP(0); *L_SP(g)++ = v; return ip;
}
static const uint8_t *MS op_POP(void *g, const uint8_t *ip, int op) { (void)op; NEED(1); L_SP(g)--; return ip; }
static const uint8_t *MS op_CLEAR(void *g, const uint8_t *ip, int op) { (void)op; L_SP(g) = G_STACK(L_GGS(g)); return ip; }
static const uint8_t *MS op_SWAP(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2); int32_t a = TOP(0); TOP(0) = TOP(1); TOP(1) = a; return ip;
}
static const uint8_t *MS op_DEPTH(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (!room(g, 1)) return fail(g, E_OVERFLOW);
    int32_t d = (int32_t)depth(g); *L_SP(g)++ = d; return ip;
}
static const uint8_t *MS op_ROLL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(3);
    int32_t a = TOP(0), b = TOP(1);
    TOP(1) = a; TOP(0) = TOP(2); TOP(2) = b;
    return ip;
}
static const uint8_t *MS op_CINDEX(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    int32_t *slot = L_SP(g) - 1, *base = G_STACK(L_GGS(g));
    int32_t k = *slot;
    if (k < 0) return fail(g, E_UNDERFLOW);       /* SafeInt path: unreachable in practice */
    if (k > slot - base) return fail(g, E_UNDERFLOW);
    int32_t *src = slot - k;
    if (src < base || src >= base + G_STKSZ(L_GGS(g))) return fail(g, E_STACKIDX);
    *slot = *src;
    return ip;
}
static const uint8_t *MS op_MINDEX(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    int32_t *slot = L_SP(g) - 1, *base = G_STACK(L_GGS(g));
    int32_t k = *slot;
    if (k < 0) return fail(g, E_UNDERFLOW);
    if (k > slot - base) return fail(g, E_UNDERFLOW);
    int32_t *src = slot - k;
    if (src < base || src >= base + G_STKSZ(L_GGS(g))) return fail(g, E_STACKIDX);
    int32_t v = *src;
    if (k > 0) {
        for (int32_t i = 0; i < k; i++) src[i] = src[i + 1];
        slot--;
    }
    *slot = v;
    L_SP(g) = slot + 1;
    return ip;
}

#define BINOP(name, expr)                                                  \
    static const uint8_t *MS name(void *g, const uint8_t *ip, int op) {    \
        (void)op; NEED(2); int32_t b = POP(); int32_t a = TOP(0);          \
        TOP(0) = (expr); return ip; }
BINOP(op_LT, a < b)
BINOP(op_LTEQ, a <= b)
BINOP(op_GT, a > b)
BINOP(op_GTEQ, a >= b)
BINOP(op_EQ, a == b)
BINOP(op_NEQ, a != b)
BINOP(op_AND, a && b)
BINOP(op_OR, a || b)
BINOP(op_ADD, (int32_t)((uint32_t)a + (uint32_t)b))
BINOP(op_SUB, (int32_t)((uint32_t)a - (uint32_t)b))
BINOP(op_MAX, a > b ? a : b)
BINOP(op_MIN, a < b ? a : b)

#define UNOP(name, expr)                                                   \
    static const uint8_t *MS name(void *g, const uint8_t *ip, int op) {    \
        (void)op; NEED(1); int32_t a = TOP(0); TOP(0) = (expr); return ip; }
UNOP(op_NOT, !a)
UNOP(op_ABS, a < 0 ? (int32_t)(0u - (uint32_t)a) : a)
UNOP(op_NEG, (int32_t)(0u - (uint32_t)a))
UNOP(op_FLOOR, a & -0x40)
UNOP(op_CEILING, (a + 0x3f) & -0x40)
/* ODD always rounds to grid (round state ignored) */
UNOP(op_ODD, (rtg(a, 0) >> 6) & 1)
/* EVEN, also round to grid */
UNOP(op_EVEN, ((rtg(a, 0) >> 6) - 1) & 1)

static const uint8_t *MS op_DIV(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    int32_t b = POP();
    if (!b) return fail(g, E_DIV0);
    TOP(0) = (int32_t)(((int64_t)TOP(0) << 6) / b);
    return ip;
}
static const uint8_t *MS op_MUL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    int32_t b = POP(), a = TOP(0);
    if (a <= 0xb504 && b <= 0xb504 && a >= -0xb504 && b >= -0xb504) {
        TOP(0) = (a * b + 0x20) >> 6;
        return ip;
    }
    int neg = (a < 0) ^ (b < 0);
    uint32_t ua = a < 0 ? 0u - (uint32_t)a : (uint32_t)a, ub = b < 0 ? 0u - (uint32_t)b : (uint32_t)b;
    /* 32x32 -> 64 split exactly as the original: hi:lo, +0x20, >>6 into 32 bits */
    uint32_t al = ua & 0xffff, ah = ua >> 16, bl = ub & 0xffff, bh = ub >> 16;
    uint32_t mid = ah * bl + al * bh;
    uint32_t hi = ah * bh + (mid >> 16);
    uint32_t m2 = (mid << 16) + 0x20;
    uint32_t lo = al * bl + m2;
    hi += lo < m2;
    uint32_t r = (hi << 26) | (lo >> 6);
    TOP(0) = neg ? (int32_t)(0u - r) : (int32_t)r;
    return ip;
}

static int32_t call_round(void *g, void *fn, int32_t v, int32_t c);
/* ROUND[ab] (68..6b): round state function, engine compensation by distance type */
static const uint8_t *MS op_ROUND(void *g, const uint8_t *ip, int op) {
    NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t v = POP();
    int32_t r = call_round(g, G_ROUNDFN(G), v, G_ENGINE(G, op - 0x68));
    *L_SP(g)++ = r;
    return ip;
}
static const uint8_t *MS op_NROUND(void *g, const uint8_t *ip, int op) {
    NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t v = POP();
    *L_SP(g)++ = nround(v, G_ENGINE(G, op - 0x6c));
    return ip;
}

/* PUSHB[n] (b0..b7), PUSHW[n] (b8..bf), NPUSHB, NPUSHW */
static const uint8_t *push_bytes(void *g, const uint8_t *ip, long n, int words) {
    if (!room(g, n)) return fail(g, E_OVERFLOW);
    if (ip < L_START(g) || ip + n * (words ? 2 : 1) > L_END(g)) return fail(g, E_INSPTR);
    int32_t *sp = L_SP(g);
    for (long i = 0; i < n; i++) {
        if (words) { *sp++ = (int16_t)((ip[0] << 8) | ip[1]); ip += 2; }
        else *sp++ = *ip++;
    }
    L_SP(g) = sp;
    return ip;
}
static const uint8_t *MS op_PUSHB(void *g, const uint8_t *ip, int op) { return push_bytes(g, ip, op - 0xaf, 0); }
static const uint8_t *MS op_PUSHW(void *g, const uint8_t *ip, int op) { return push_bytes(g, ip, op - 0xb7, 1); }
static const uint8_t *MS op_NPUSHB(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
    long n = *ip++;
    if (!room(g, n)) return fail(g, E_OVERFLOW);
    return push_bytes(g, ip, n, 0);
}
static const uint8_t *MS op_NPUSHW(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
    long n = *ip++;
    if (!room(g, n)) return fail(g, E_OVERFLOW);
    return push_bytes(g, ip, n, 1);
}

/* ---- batch 2: control flow, definitions, storage, cvt, queries ------------------- */
#define L_JUMPS(g)   FLD(int32_t, g, 0xc0)       /* jump budget */
#define L_CALLS(g)   FLD(int32_t, g, 0xc4)       /* call depth budget */
#define L_INTERP(g)  FLD(void *, g, 0x80)
#define L_GETCVT(g)  FLD(void *, g, 0x88)
#define L_MPPEMC(g)  FLD(int32_t, g, 0xa0)       /* cached oblique ppem scale */
#define G_STORAGE(G) FLD(int32_t *, G, 0x10)
#define G_CVT(G)     FLD(int32_t *, G, 0x18)
#define G_PPEM(G)    FLD(uint16_t, G, 0x20)
#define G_PTSIZE(G)  FLD(uint16_t, G, 0x22)
#define G_SCANCTL(G) FLD(uint32_t, G, 0x84)
#define G_INSTCTL(G) FLD(uint32_t, G, 0x88)
#define G_FDEFS(G)   FLD(uint8_t *, G, 0xb8)     /* 8 bytes: i32 off, u16 len, u16 pgm */
#define G_IDEFS(G)   FLD(uint8_t *, G, 0xc0)     /* 8 bytes: i32 off, u16 len, u8 pgm, u8 op */
#define G_PGMBASE(G, i) FLD(const uint8_t *, G, 0xf0 + 16 * (i))
#define G_PGMLEN(G, i)  FLD(uint32_t, G, 0xf8 + 16 * (i))
#define G_XSCALE(G)  FLD(int32_t, G, 0x160)
#define G_YSCALE(G)  FLD(int32_t, G, 0x164)
#define G_GETINFO_NOROT(G) FLD(uint8_t, G, 0x1be)
#define G_ROTSTR(G)  FLD(uint8_t, G, 0x169)
#define G_INPREP(G)  FLD(uint8_t, G, 0x16a)
#define G_PGMTYPE(G) FLD(uint8_t, G, 0x16b)
#define G_NIDEFS(G)  FLD(int32_t, G, 0x16c)
#define G_SAMESCALE(G) FLD(uint8_t, G, 0x170)
#define G_MAXP(G)    FLD(uint8_t *, G, 0x178)
#define G_NCVT(G)    FLD(uint16_t, G, 0x180)
#define G_GRAY(G)    FLD(uint8_t, G, 0x194)
#define G_CTFLAGS(G) FLD(uint16_t, G, 0x1c0)
#define G_CTRUN(G)   FLD(uint16_t, G, 0x1c2)
#define G_NPATCH(G)  FLD(uint16_t, G, 0x1c4)
#define G_PATCH(G, i) FLD(uint16_t, G, 0x1c6 + 2 * (i))
#define MAXP_STORAGE(m) FLD(uint16_t, m, 0x12)
#define MAXP_FDEFS(m)   FLD(uint16_t, m, 0x14)
#define MAXP_IDEFS(m)   FLD(uint16_t, m, 0x16)

enum { E_ENDF = 0x1101, E_NOENDF = 0x1104, E_NOEIF = 0x1105, E_CALLDEPTH = 0x1106,
       E_JUMPS = 0x1107, E_FDEFPGM = 0x1108, E_IDEFPGM = 0x1109, E_INTERP = 0x110a,
       E_RANGE = 0x110b, E_FNUM = 0x1114, E_PGM = 0x1115, E_IDEFOP = 0x1117,
       E_IDEFNUM = 0x1118, E_STORAGE = 0x1119, E_CVTIDX = 0x111b };

/* extra bytes after each opcode; 21 = NPUSHB, 22 = NPUSHW */
static uint8_t lentab[256];
static void init_lentab(void) {
    for (int i = 0xb0; i < 0xb8; i++) lentab[i] = (uint8_t)(i - 0xaf);
    for (int i = 0xb8; i < 0xc0; i++) lentab[i] = (uint8_t)(2 * (i - 0xb7));
    lentab[0x40] = 21; lentab[0x41] = 22;
}

static handler_fn *run_tab;   /* dispatch table used by tti_run */
/* the interpreter loop. Sets the program bounds, then fetches and
 * dispatches until ip reaches end; LGS+0xc8 is the instruction budget. */
unsigned long tti_run_calls;
void (*tti_step_hook)(void *g, const uint8_t *ip, int op);
void MS tti_run(void *g, const uint8_t *ip, const uint8_t *end) {
    tti_run_calls++;
    L_END(g) = end; L_START(g) = ip;
    while (ip < end) {
        int op = *ip;
        if (--FLD(int32_t, g, 0xc8) == 0) { L_ERR(g) = 0x110e; return; }
        if (tti_step_hook) tti_step_hook(g, ip, op);
        ip = run_tab[op](g, ip + 1, op);
    }
}
static void run_interp(void *g, const uint8_t *s, const uint8_t *e) { tti_run(g, s, e); }
/* interpreter loops a CALL accepts (DWrite's normal and traced loop; ours later) */
static int is_interp(void *f) {
    return f == TTI_FN(TTI_F_INTERP);
}

/* skip one instruction; ip points just past its opcode */
static const uint8_t *skip_one(void *g, const uint8_t *ip) {
    const uint8_t *op = ip - 1;
    if (op < L_START(g) || ip > L_END(g)) return fail(g, E_INSPTR);
    long n = lentab[*op];
    if (n == 21 || n == 22) {
        if (ip < L_START(g) || ip + 1 > L_END(g)) { L_ERR(g) = E_INSPTR; return L_END(g); }
        n = n == 21 ? *ip + 1 : *ip * 2 + 1;
    }
    ip += n;
    if (ip < L_START(g)) { L_ERR(g) = E_RANGE; return L_END(g); }
    if (ip > L_END(g)) return L_END(g);
    return ip;
}

/* IF: on false, skip to the matching ELSE (past it) or EIF */
static const uint8_t *MS op_IF(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    if (POP()) return ip;
    int level = 1;
    for (;;) {
        if (!level || ip >= L_END(g)) {
            if (ip == L_END(g) && level) L_ERR(g) = E_NOEIF;
            return ip;
        }
        if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
        uint8_t o = *ip++;
        if (o == 0x59) { level--; continue; }
        if (o == 0x58) { level++; continue; }
        if (o == 0x1b) { if (level == 1) { if (ip == L_END(g) && level) L_ERR(g) = E_NOEIF; return ip; } continue; }
        long n = lentab[o];
        if (!n) continue;
        if (n == 21 || n == 22) {
            if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
            n = n == 21 ? *ip + 1 : *ip * 2 + 1;
        }
        ip += n;
        if (ip < L_START(g)) return fail(g, E_RANGE);
        if (ip > L_END(g)) return L_END(g);
    }
}

/* ELSE (reached after a true IF branch): skip to the matching EIF */
static const uint8_t *MS op_ELSE(void *g, const uint8_t *ip, int op) {
    (void)op;
    int level = 1;
    while (level) {
        if (ip >= L_END(g)) { L_ERR(g) = E_NOEIF; return ip; }
        if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
        uint8_t o = *ip++;
        if (o == 0x59) { level--; continue; }
        if (o == 0x58) { level++; continue; }
        long n = lentab[o];
        if (!n) continue;
        if (n == 21 || n == 22) {
            if (ip < L_START(g) || ip + 1 > L_END(g)) { L_ERR(g) = E_INSPTR; ip = L_END(g); continue; }
            n = n == 21 ? *ip + 1 : *ip * 2 + 1;
        }
        ip += n;
        if (ip < L_START(g)) { L_ERR(g) = E_RANGE; ip = L_END(g); continue; }
        if (ip > L_END(g)) ip = L_END(g);
    }
    return ip;
}
static const uint8_t *MS op_EIF(void *g, const uint8_t *ip, int op) { (void)g; (void)op; return ip; }
static const uint8_t *MS op_ENDF(void *g, const uint8_t *ip, int op) { (void)ip; (void)op; return fail(g, E_ENDF); }

static const uint8_t *jump(void *g, const uint8_t *ip, int32_t off) {
    ip += (long)(off - 1);
    if (--L_JUMPS(g) == 0) return fail(g, E_JUMPS);
    if (ip < L_START(g)) { L_ERR(g) = E_RANGE; return L_END(g); }
    return ip > L_END(g) ? L_END(g) : ip;
}
static const uint8_t *MS op_JMPR(void *g, const uint8_t *ip, int op) { (void)op; NEED(1); return jump(g, ip, POP()); }
static const uint8_t *MS op_JROT(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2); int32_t c = POP(), off = POP(); return c ? jump(g, ip, off) : ip;
}
static const uint8_t *MS op_JROF(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2); int32_t c = POP(), off = POP(); return c ? ip : jump(g, ip, off);
}

/* FDEF signatures that switch on ClearType compatibility patches */
static const uint8_t sig_1c3220[4] = { 0xb0, 0x16, 0x43, 0x58 };
static const uint8_t sig_1c3230[5] = { 0x01, 0xb0, 0x18, 0x43, 0x58 };
static const uint8_t sig_1c3240[6] = { 0x01, 0x18, 0xb0, 0x18, 0x43, 0x58 };
static const uint8_t sig_1c3250[7] = { 0x45, 0x23, 0x46, 0x60, 0x20, 0xb0, 0x26 };
static const uint8_t sig_1c3260[10] = { 0x20, 0x20, 0xb0, 0x01, 0x60, 0x46, 0xb0, 0x40, 0x23, 0x42 };
static const uint8_t sig_1c3270[13] = { 0x4b, 0x53, 0x23, 0x4b, 0x51, 0x5a, 0x58, 0x38, 0x1b, 0x21, 0x21, 0x59, 0x2d };
static const uint8_t sig_1c3280[9] = { 0x4b, 0x54, 0x58, 0x38, 0x1b, 0x21, 0x21, 0x59, 0x2d };
static int sig_at(void *g, const uint8_t *ip, const uint8_t *sig, int n) {
    return ip >= L_START(g) && ip + n <= L_END(g) && !memcmp(ip, sig, n);
}

/* scan an FDEF/IDEF body to its ENDF; returns ip after ENDF, stores the length */
static const uint8_t *scan_body(void *g, const uint8_t *body, uint16_t *len, int idef) {
    const uint8_t *ip = body;
    if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
    const uint8_t *after;
    for (;;) {
        if (*ip == 0x2d) { after = ip + 1; if (after == L_END(g)) goto at_end; break; }
        after = ip + 1;
        if (after >= L_END(g)) { if (after == L_END(g)) goto at_end; break; }
        if (idef) ip = skip_one(g, after);
        else {
            long n = lentab[*ip];
            ip = after;
            if (n) {
                if (n == 21 || n == 22) {
                    if (ip < L_START(g) || ip + 1 > L_END(g)) { L_ERR(g) = E_INSPTR; ip = L_END(g); goto check; }
                    n = n == 21 ? *ip + 1 : *ip * 2 + 1;
                }
                ip += n;
                if (ip < L_START(g)) { L_ERR(g) = E_RANGE; ip = L_END(g); }
                else if (ip > L_END(g)) ip = L_END(g);
            }
        }
    check:
        if (ip < L_START(g) || ip + 1 > L_END(g)) return fail(g, E_INSPTR);
    }
    *len = (uint16_t)(after - body - 1);
    return after;
at_end:
    if (after - 1 < L_START(g) || after > L_END(g)) return fail(g, E_INSPTR);
    if (after[-1] != 0x2d) L_ERR(g) = E_NOENDF;
    *len = (uint16_t)(after - body - 1);
    return after;
}

static const uint8_t *MS op_FDEF(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t fn = POP();
    if (fn >= MAXP_FDEFS(G_MAXP(G)) || fn < 0) return fail(g, E_FNUM);
    unsigned pt = G_PGMTYPE(G);
    if (pt >= 2) return fail(g, E_FDEFPGM);
    uint8_t *def = G_FDEFS(G) + 8 * (long)fn;
    FLD(uint16_t, def, 6) = (uint16_t)pt;
    FLD(int32_t, def, 0) = (int32_t)(ip - G_PGMBASE(G, pt));
    if (fn >= 0x40 && fn <= 0x42) {
        if (sig_at(g, ip, sig_1c3220, 4)) G_CTRUN(G) |= 0x100;
    } else if (fn <= 2 || fn == 4 || fn == 7 || fn == 8) {
        if (ip >= L_START(g)) {
            if (sig_at(g, ip, sig_1c3230, 5) || sig_at(g, ip, sig_1c3240, 6)) G_CTRUN(G) |= 0x200;
        }
        if (fn == 0 && sig_at(g, ip, sig_1c3250, 7)) G_CTRUN(G) |= 0x400;
    }
    if (fn == 0x3a && sig_at(g, ip, sig_1c3260, 10)) G_CTRUN(G) |= 0x800;
    if (ip >= L_START(g) && ip + 1 <= L_END(g) && *ip == 0x4b) {
        int hit = (ip + 9 <= L_END(g) && !memcmp(ip, sig_1c3280, 9)) ||
                  (ip + 13 <= L_END(g) && !memcmp(ip, sig_1c3270, 13));
        if (hit && G_NPATCH(G) < 4) { G_PATCH(G, G_NPATCH(G)) = (uint16_t)fn; G_NPATCH(G)++; }
    }
    return scan_body(g, ip, &FLD(uint16_t, def, 4), 0);
}

static const uint8_t *MS op_IDEF(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g);
    unsigned pt = G_PGMTYPE(G);
    if (pt >= 2) return fail(g, E_IDEFPGM);
    NEED(1);
    int32_t o = POP();
    if (o & 0xffffff00) return fail(g, E_IDEFOP);
    uint8_t *e = NULL;
    for (int i = G_NIDEFS(G) - 1, k = 0; i >= 0; i--, k++)
        if (G_IDEFS(G)[8 * k + 7] == (uint8_t)o) { e = G_IDEFS(G) + 8 * k; break; }
    if (!e) {
        if (G_NIDEFS(G) >= MAXP_IDEFS(G_MAXP(G))) return fail(g, E_IDEFNUM);
        e = G_IDEFS(G) + 8 * (long)G_NIDEFS(G)++;
    }
    e[6] = (uint8_t)pt; e[7] = (uint8_t)o;
    FLD(int32_t, e, 0) = (int32_t)(ip - G_PGMBASE(G, pt));
    return scan_body(g, ip, &FLD(uint16_t, e, 4), 1);
}

static int def_range(void *g, const uint8_t *def, int pgm_u16, const uint8_t **s, const uint8_t **e) {
    uint8_t *G = L_GGS(g);
    unsigned pt = pgm_u16 ? FLD(uint16_t, def, 6) : def[6];
    if (pt >= 2) { L_ERR(g) = E_PGM; return -1; }
    const uint8_t *base = G_PGMBASE(G, pt);
    *s = base + FLD(int32_t, def, 0);
    *e = *s + FLD(uint16_t, def, 4);
    if (*s < base || *e > base + G_PGMLEN(G, pt) || *e < *s) { L_ERR(g) = E_RANGE; return -1; }
    return 0;
}

static const uint8_t *MS op_CALL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t fn = POP();
    if (fn >= MAXP_FDEFS(G_MAXP(G)) || fn < 0) return fail(g, E_FNUM);
    const uint8_t *s, *e;
    if (def_range(g, G_FDEFS(G) + 8 * (long)fn, 1, &s, &e)) return L_END(g);
    /* ClearType backward-compatibility patches keyed on function number */
    int compat = (G_CTFLAGS(G) & 1) && !(G_INSTCTL(G) & 4);
    int sv60 = 0, sv58 = 0, svci = 0, p60 = 0, p58 = 0, pci = 0, pfl = 0;
    if (fn < 0x40) {
        if ((fn <= 2 || fn == 4 || fn == 7 || fn == 8) && compat && (G_CTRUN(G) & 0x200)) {
            p60 = 1; sv60 = G_STORAGE(G)[24]; G_STORAGE(G)[24] = 0;
        }
    } else if (fn <= 0x42 && compat && (G_CTRUN(G) & 0x100)) {
        p58 = 1; sv58 = G_STORAGE(G)[22]; G_STORAGE(G)[22] = 0;
    }
    if (fn == 0x3a && compat && (G_CTRUN(G) & 0x800)) {
        pci = 1; svci = G_CVTCI(G); G_CVTCI(G) = 0x7fffffff;
    }
    for (int i = 0; i < G_NPATCH(G); i++)
        if (G_PATCH(G, i) == fn) {
            if (compat) { G_CTRUN(G) |= 0x10; pfl = 1; }
            break;
        }
    if (!is_interp(L_INTERP(g))) return fail(g, E_INTERP);
    if (--L_CALLS(g) == 0) return fail(g, E_CALLDEPTH);
    const uint8_t *se = L_END(g), *ss = L_START(g);
    run_interp(g, s, e);
    L_CALLS(g)++;
    if (pfl) G_CTRUN(G) &= 0xffef;
    if (pci) G_CVTCI(G) = svci;
    if (p60) G_STORAGE(G)[24] = sv60;
    if (p58) G_STORAGE(G)[22] = sv58;
    L_END(g) = se; L_START(g) = ss;
    return L_ERR(g) ? se : ip;
}

static const uint8_t *MS op_LOOPCALL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *G = L_GGS(g);
    int32_t fn = TOP(0);
    L_SP(g)--;
    if (fn >= MAXP_FDEFS(G_MAXP(G)) || fn < 0) return fail(g, E_FNUM);
    const uint8_t *s, *e;
    if (def_range(g, G_FDEFS(G) + 8 * (long)fn, 1, &s, &e)) return L_END(g);
    if (!is_interp(L_INTERP(g))) return fail(g, E_INTERP);
    const uint8_t *se = L_END(g), *ss = L_START(g);
    int32_t n = POP();
    if (--L_CALLS(g) == 0) return fail(g, E_CALLDEPTH);
    while (--n >= 0 && !L_ERR(g)) run_interp(g, s, e);
    L_CALLS(g)++;
    L_END(g) = se; L_START(g) = ss;
    return L_ERR(g) ? se : ip;
}

/* opcodes without a standard meaning: user IDEFs */
static const uint8_t *MS op_UNDEF(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g);
    const uint8_t *se = L_END(g), *ss = L_START(g);
    uint8_t *e = NULL;
    for (int i = G_NIDEFS(G) - 1, k = 0; i >= 0; i--, k++)
        if (G_IDEFS(G)[8 * k + 7] == (uint8_t)op) { e = G_IDEFS(G) + 8 * k; break; }
    if (!e) { L_ERR(g) = E_ENDF; return se; }
    const uint8_t *s, *en;
    if (def_range(g, e, 0, &s, &en)) return se;
    if (--L_CALLS(g) == 0) { L_ERR(g) = E_CALLDEPTH; return se; }
    run_interp(g, s, en);
    L_CALLS(g)++;
    L_END(g) = se; L_START(g) = ss;
    return L_ERR(g) ? se : ip;
}

static const uint8_t *MS op_WS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *G = L_GGS(g);
    int32_t v = POP(), i = POP();
    if (i >= MAXP_STORAGE(G_MAXP(G)) || i < 0) return fail(g, E_STORAGE);
    G_STORAGE(G)[i] = v;
    return ip;
}
static const uint8_t *MS op_RS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t i = POP();
    if (i >= MAXP_STORAGE(G_MAXP(G)) || i < 0) return fail(g, E_STORAGE);
    if (i == 8 && (G_CTFLAGS(G) & 1) && !(G_INSTCTL(G) & 4) && (G_CTRUN(G) & 0x400)) {
        G_CTRUN(G) |= 8;
        *L_SP(g)++ = 0;
        return ip;
    }
    *L_SP(g)++ = G_STORAGE(G)[i];
    return ip;
}

static int32_t fixmul(int32_t a, int32_t b);
static int32_t fsqrt(int32_t v);
/* CVT scale along the projection vector (16.16), cached at LGS+0xa0 */
static int32_t cvt_scale(void *g) {
    uint8_t *G = L_GGS(g);
    int32_t xs = FLD(int32_t, G, 0x160), ys = FLD(int32_t, G, 0x164);
    if (L_PVY(g) == 0) return xs;
    if (L_PVX(g) == 0) return ys;
    if (FLD(int32_t, g, 0xa0)) return FLD(int32_t, g, 0xa0);
    int32_t px = L_PVX(g), py = L_PVY(g);
    int32_t s = fixmul((int16_t)((px * px + 0x2000) >> 14) << 2, fixmul(xs, xs));
    s += fixmul((int16_t)((py * py + 0x2000) >> 14) << 2, fixmul(ys, ys));
    if (s > 0x10000) return 0x10000;
    return FLD(int32_t, g, 0xa0) = (fsqrt(s << 14) + 0x2000) >> 14;
}
static const uint8_t *MS op_RCVT(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t i = POP();
    if ((i >= G_NCVT(G) && i > 0xff) || i < 0) return fail(g, E_CVTIDX);
    if (L_GETCVT(g) != TTI_FN(TTI_F_GETCVT)) abort();   /* non-uniform scaling: not used */
    int32_t v = G_CVT(G)[i];
    *L_SP(g)++ = v;
    return ip;
}
static const uint8_t *MS op_WCVTP(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *G = L_GGS(g);
    int32_t v = POP(), i = POP();
    if (i >= G_NCVT(G) || i < 0) return fail(g, E_CVTIDX);
    if (v && L_GETCVT(g) != TTI_FN(TTI_F_GETCVT)) {
        /* store in unscaled form: v / projection scale, rounded */
        int32_t sc = cvt_scale(g);
        int64_t num = (int64_t)v << 16, h = sc / 2;
        num = ((sc < 0) == (num < 0)) ? num + h : num - h;
        if (sc) {
            int64_t q = num / sc;
            v = q > 0x7fffffff ? 0x7fffffff : q < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)q;
        }
    }
    G_CVT(G)[i] = v;
    return ip;
}
static const uint8_t *MS op_WCVTF(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *G = L_GGS(g);
    int32_t v = POP(), i = POP();
    if (i >= G_NCVT(G) || i < 0) return fail(g, E_CVTIDX);
    G_CVT(G)[i] = call_scale(G_SCALEFN(G), G + 0x150, v);
    return ip;
}

static const uint8_t *MS op_MPS(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (!room(g, 1)) return fail(g, E_OVERFLOW);
    *L_SP(g)++ = G_PTSIZE(L_GGS(g));
    return ip;
}

typedef int32_t (MS *fixmul_fn)(int32_t, int32_t);
typedef int32_t (MS *sqrt_fn)(int32_t);
static const uint8_t *MS op_MPPEM(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g);
    uint32_t ppem = G_PPEM(G);
    if (!G_SAMESCALE(G)) {
        int32_t pvx = L_PVX(g), pvy = L_PVY(g), sc;
        if (pvy == 0) sc = G_XSCALE(G);
        else if (pvx == 0) sc = G_YSCALE(G);
        else if (L_MPPEMC(g)) sc = L_MPPEMC(g);
        else {
            int32_t (*fm)(int32_t, int32_t) = fixmul;
            int32_t xs = G_XSCALE(G), ys = G_YSCALE(G);
            int32_t a = fm(xs, xs);
            int32_t s = fm((int16_t)((pvx * pvx + 0x2000) >> 14) << 2, a);
            int32_t b = fm(ys, ys);
            sc = fm((int16_t)((pvy * pvy + 0x2000) >> 14) << 2, b);
            s += sc;
            if (s <= 0x10000) {
                sc = (fsqrt(s << 14) + 0x2000) >> 14;
                L_MPPEMC(g) = sc;
            }
        }
        int64_t t = (int64_t)sc * ppem;
        t = (t + 0x8000 + (t >> 63)) >> 16;
        ppem = t > 0x7fffffff ? 0xffff : t < -0x7fffffffLL - 1 ? 0 : (uint32_t)t;
    }
    if (!room(g, 1)) return fail(g, E_OVERFLOW);
    *L_SP(g)++ = (uint16_t)ppem;
    return ip;
}

static const uint8_t *MS op_GETINFO(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t a = POP();
    uint32_t r = (a & 1) ? 0x2a : 0;
    uint16_t ct = G_CTFLAGS(G);
    if (!G_GETINFO_NOROT(G)) {
        if ((a & 2) && (G_ROTSTR(G) & 1)) r |= 1 << 8;
        if ((a & 4) && (G_ROTSTR(G) & 2)) r |= 1 << 9;
    }
    if (a & 8) r |= 1 << 10;
    if (a & 0x10) r |= 1 << 11;
    if ((a & 0x20) && G_GRAY(G)) r |= 1 << 12;
    if ((a & 0x40) && (ct & 1)) r |= 1 << 13;
    if ((a & 0x80) && (ct & 2)) r |= 1 << 14;
    if ((a & 0x100) && (ct & 4)) r |= 1 << 15;
    if ((a & 0x200) && (ct & 8)) r |= 1 << 16;
    if ((a & 0x400) && (ct & 0x10)) r |= 1 << 17;
    if ((a & 0x800) && (ct & 0x20)) r |= 1 << 18;
    if ((a & 0x1000) && (ct & 0x80)) r |= 1 << 19;
    *L_SP(g)++ = (int32_t)r;
    return ip;
}

static const uint8_t *MS op_INSTCTRL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *G = L_GGS(g);
    int32_t s = POP(), v = POP();
    if (G_INPREP(G)) {
        if (s == 1) G_INSTCTL(G) &= ~1u;
        else if (s == 2) G_INSTCTL(G) &= ~2u;
        else if (s == 3) G_INSTCTL(G) &= ~4u;
        G_INSTCTL(G) |= (uint32_t)v;
    }
    return ip;
}
static const uint8_t *MS op_SCANCTRL(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t v = POP();
    G_SCANCTL(G) = (G_SCANCTL(G) & 0xffff0000u) | (uint32_t)v;
    return ip;
}
static const uint8_t *MS op_SCANTYPE(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *G = L_GGS(g);
    int32_t v = POP();
    G_SCANCTL(G) = ((uint32_t)v << 16) | (G_SCANCTL(G) & 0xffff);
    return ip;
}

/* ---- batch 2b: round state, flags, Microsoft extras ---------------------------- */
#define L_COMPAT(g)  FLD(uint16_t, g, 0xcc)
#define G_ROUNDST(G) FLD(uint16_t, G, 0x98)
#define G_RPERIOD45(G) FLD(uint16_t, G, 0xa0)
#define G_RPERIOD(G) FLD(uint16_t, G, 0xa2)
#define G_RPHASE(G)  FLD(uint16_t, G, 0xa4)
#define G_RTHRESH(G) FLD(uint16_t, G, 0xa6)
#define G_RNEGPER(G) FLD(int32_t, G, 0x9c)
#define G_SANGW(G)   FLD(uint16_t, G, 0xac)
#define G_AUTOFLIP(G) FLD(uint8_t, G, 0xb0)

/* round functions by state, [8 + state] = ClearType compat variants */
static void **round_table(void) {
    static void *tab[16] = {
        TTI_FN(TTI_F_RTDG), TTI_FN(TTI_F_RDTG), TTI_FN(TTI_F_RUTG), TTI_FN(TTI_F_RTG),
        TTI_FN(TTI_F_RTHG), TTI_FN(TTI_F_ROFF), TTI_FN(TTI_F_SROUND), TTI_FN(TTI_F_S45ROUND),
        TTI_FN(TTI_F_C_RTDG), TTI_FN(TTI_F_C_RDTG), TTI_FN(TTI_F_C_RUTG), TTI_FN(TTI_F_C_RTG),
        TTI_FN(TTI_F_C_RTHG), TTI_FN(TTI_F_C_ROFF), TTI_FN(TTI_F_SROUND), TTI_FN(TTI_F_S45ROUND) };
    return tab;
}
static void set_round(void *g, int state, int clear_cache) {
    uint8_t *G = L_GGS(g);
    G_ROUNDST(G) = (uint16_t)state;
    int compat = L_COMPAT(g) && ((G_INSTCTL(G) & 4) || G_PGMTYPE(G) != 0);
    G_ROUNDFN(G) = round_table()[state + (compat ? 8 : 0)];
    if (clear_cache) L_CACHE(g) = 0;
}
static const uint8_t *MS op_RTDG(void *g, const uint8_t *ip, int op) { (void)op; set_round(g, 0, 1); return ip; }
static const uint8_t *MS op_RDTG(void *g, const uint8_t *ip, int op) { (void)op; set_round(g, 1, 1); return ip; }
static const uint8_t *MS op_RUTG(void *g, const uint8_t *ip, int op) { (void)op; set_round(g, 2, 1); return ip; }
static const uint8_t *MS op_RTG(void *g, const uint8_t *ip, int op)  { (void)op; set_round(g, 3, 0); return ip; }
static const uint8_t *MS op_RTHG(void *g, const uint8_t *ip, int op) { (void)op; set_round(g, 4, 1); return ip; }
static const uint8_t *MS op_ROFF(void *g, const uint8_t *ip, int op) { (void)op; set_round(g, 5, 1); return ip; }

/* super-round parameters; sq2 = 0 for S45ROUND (sqrt(2)/2 grid) */
static void sround_params(void *g, int32_t v, int sq2) {
    uint8_t *G = L_GGS(g);
    unsigned sel = v & 0xc0, p;
    if (!sq2) {
        static const uint16_t per[4] = { 0x17, 0x2d, 0x5b, 4 }, per45[4] = { 0x16a3, 0x2d47, 0x5a8e, 0x3e7 };
        p = per[sel >> 6]; G_RPERIOD45(G) = per45[sel >> 6];
        G_RPERIOD(G) = (uint16_t)p;
    } else {
        p = sel == 0 ? 0x20 : sel == 0x40 ? 0x40 : sel == 0x80 ? 0x80 : 0x3e7;
        G_RPERIOD(G) = (uint16_t)p;
        G_RNEGPER(G) = -(int32_t)p;
    }
    switch (v & 0x30) {
    case 0x00: G_RPHASE(G) = 0; break;
    case 0x10: G_RPHASE(G) = (uint16_t)((p + 2) >> 2); break;
    case 0x20: G_RPHASE(G) = (uint16_t)((p + 1) >> 1); break;
    default:   G_RPHASE(G) = (uint16_t)(((p + 2) + 2 * p) >> 2); break;
    }
    unsigned t = v & 0xf;
    G_RTHRESH(G) = (uint16_t)(t ? ((int)(t - 4) * (int)p + 4) >> 3 : (int)p - 1);
}
static const uint8_t *MS op_SROUND(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1); sround_params(g, POP(), 1); set_round(g, 6, 1); return ip;
}
static const uint8_t *MS op_S45ROUND(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1); sround_params(g, POP(), 0); set_round(g, 7, 1); return ip;
}

static const uint8_t *MS op_FLIPON(void *g, const uint8_t *ip, int op) { (void)op; G_AUTOFLIP(L_GGS(g)) = 1; return ip; }
static const uint8_t *MS op_FLIPOFF(void *g, const uint8_t *ip, int op) { (void)op; G_AUTOFLIP(L_GGS(g)) = 0; return ip; }
static const uint8_t *MS op_POPONE(void *g, const uint8_t *ip, int op) { (void)op; NEED(1); L_SP(g)--; return ip; }
POP1_SET(op_SANGW, G_SANGW(L_GGS(g)) = (uint16_t)v)

/* element (fnt_ElementType, 0x70 bytes) */
#define E_X(e)   FLD(int32_t *, e, 0x00)
#define E_Y(e)   FLD(int32_t *, e, 0x08)
#define E_OX(e)  FLD(int32_t *, e, 0x10)
#define E_OY(e)  FLD(int32_t *, e, 0x18)
#define E_EP(e)  FLD(int16_t *, e, 0x40)
#define E_NC(e)  FLD(int16_t, e, 0x50)
#define E_OOX(e) FLD(int32_t *, e, 0x20)
#define E_OOY(e) FLD(int32_t *, e, 0x28)
#define E_F(e)   FLD(uint8_t *, e, 0x48)

/* 0x28 (Microsoft, undocumented): push the glyph's original advance width */
static const uint8_t *MS op_GETADV(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g);
    if (G_PGMTYPE(G) != 2) return fail(g, 0x110d);
    uint8_t *ge = L_ELEM(g) + 0x70;
    long last = E_EP(ge)[E_NC(ge) - 1];
    if (!room(g, 1)) return fail(g, E_OVERFLOW);
    *L_SP(g)++ = E_OX(ge)[last + 2] - E_OX(ge)[last + 1];
    return ip;
}

/* 0x91 GETVARIATION */
static const uint8_t *MS op_GETVAR(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g);
    int32_t n = FLD(int32_t, G, 0x1d8);
    const int16_t *c = FLD(const int16_t *, G, 0x1e0);
    if (!n) return op_UNDEF(g, ip, op);
    int have = FLD(uint8_t, G, 0x1d5);
    for (; n; n--) {
        if (!room(g, 1)) return fail(g, E_OVERFLOW);
        *L_SP(g)++ = have ? *c++ : 0;
    }
    return ip;
}

/* ---- batch 3a: axis vector setters --------------------------------------------- */
#define L_MOVEFN(g)  FLD(void *, g, 0x68)
#define L_PROJFN(g)  FLD(void *, g, 0x70)
#define L_OPROJFN(g) FLD(void *, g, 0x78)
#define L_D0(g)      FLD(int16_t, g, 0xd0)
#define L_CE(g)      FLD(int16_t, g, 0xce)
/* DWrite's move / project functions (to be ported) */
#define FN_MOVE_X   TTI_FN(TTI_F_MOVE_X)
#define FN_MOVE_Y   TTI_FN(TTI_F_MOVE_Y)
#define FN_MOVE_GEN TTI_FN(TTI_F_MOVE_GEN)
#define FN_PROJ_X   TTI_FN(TTI_F_PROJ_X)
#define FN_PROJ_Y   TTI_FN(TTI_F_PROJ_Y)

/* compat applies along the ClearType subpixel direction only */
static void axis_compat(void *g, int yaxis) {
    uint8_t *G = L_GGS(g);
    unsigned ct = G_CTFLAGS(G);
    L_COMPAT(g) = yaxis ? ((ct & 1) && (ct & 4)) : ((ct & 1) && !(ct & 4));
    int c8 = L_COMPAT(g) && ((G_INSTCTL(G) & 4) || G_PGMTYPE(G) != 0);
    G_ROUNDFN(G) = round_table()[G_ROUNDST(G) + (c8 ? 8 : 0)];
}
/* keep pv.fv away from zero */
static int16_t fix_pf(int16_t pf) {
    if ((uint16_t)(pf + 0x3ff) <= 0x7fe) pf = (int16_t)(((pf >> 15) & 0x8000) + 0x4000);
    return pf;
}

static const uint8_t *MS op_SVTCA(void *g, const uint8_t *ip, int op) {
    int x = op & 1;
    L_PVX(g) = L_FVX(g) = x ? 0x4000 : 0;
    L_PVY(g) = L_FVY(g) = x ? 0 : 0x4000;
    L_MOVEFN(g) = x ? FN_MOVE_X : FN_MOVE_Y;
    L_PROJFN(g) = x ? FN_PROJ_X : FN_PROJ_Y;
    axis_compat(g, !x);
    L_D0(g) = -1; L_CE(g) = -1;
    L_OPROJFN(g) = L_PROJFN(g);
    L_PFPROJ(g) = 0x4000;
    if (L_CACHE(g)) L_CACHE(g) = x ? 1 : 2;
    return ip;
}
static const uint8_t *MS op_SPVTCA(void *g, const uint8_t *ip, int op) {
    int x = op & 1;
    L_PROJFN(g) = x ? FN_PROJ_X : FN_PROJ_Y;
    L_PVX(g) = x ? 0x4000 : 0; L_PVY(g) = x ? 0 : 0x4000;
    axis_compat(g, !x);
    L_D0(g) = -1; L_CE(g) = -1;
    L_PFPROJ(g) = fix_pf(x ? L_FVX(g) : L_FVY(g));
    L_MOVEFN(g) = FN_MOVE_GEN;
    L_OPROJFN(g) = L_PROJFN(g);
    L_CACHE(g) = 0;
    return ip;
}
static const uint8_t *MS op_SFVTCA(void *g, const uint8_t *ip, int op) {
    int x = op & 1;
    L_PFPROJ(g) = x ? L_PVX(g) : L_PVY(g);
    L_FVX(g) = x ? 0x4000 : 0; L_FVY(g) = x ? 0 : 0x4000;
    L_PFPROJ(g) = fix_pf(L_PFPROJ(g));
    L_CACHE(g) = 0;
    L_MOVEFN(g) = FN_MOVE_GEN;
    return ip;
}

/* ---- batch 3b: remaining vector opcodes ------------------------------------------ */
#define FN_PROJ_GEN  TTI_FN(TTI_F_PROJ_GEN)
#define FN_OPROJ_DUAL TTI_FN(TTI_F_OPROJ_DUAL)
#define E_ONC(e)  FLD(uint8_t *, e, 0x30)
#define E_SP(e)   FLD(int16_t *, e, 0x38)
#define E_BUF(e)  FLD(uint8_t *, e, 0x68)
#define G_NPTS(G) FLD(int32_t, G, 0x1b0)
#define MAXP_TWILIGHT(m) FLD(uint16_t, m, 0x10)
enum { E_POINT = 0x1112 };

/* sanity check of an element's contour data */
static int zone_ok(void *g, uint8_t *z) {
    if (z != L_ELEM(g) + 0x70) return 1;
    uint8_t *m = G_MAXP(L_GGS(g));
    uint16_t maxc = FLD(uint16_t, m, 0x8), maxcc = FLD(uint16_t, m, 0xc);
    uint16_t c = maxcc <= maxc ? maxc : maxcc;
    if (c < 1) c = 1;
    uint16_t mp = FLD(uint16_t, m, 0x6), mcp = FLD(uint16_t, m, 0xa);
    uint16_t one = 1;
    const uint16_t *pmax = (mcp <= mp ? mp : mcp) >= 1 ? (mp >= mcp ? &FLD(uint16_t, m, 0x6) : &FLD(uint16_t, m, 0xa)) : &one;
    int nc = E_NC(z);
    if (nc < 1) return 0;
    if ((unsigned)nc <= c) return 1;
    uint32_t span = (uint32_t)((*pmax + 8) * 12) - (uint32_t)(uintptr_t)E_EP(z) + (uint32_t)(uintptr_t)E_BUF(z);
    return !((uint64_t)span < (uint64_t)(nc - 1) * 2);
}
/* point index check used by every point opcode: <= last point (+4 phantoms in the glyph zone) */
static int pt_ok(void *g, uint8_t *z, int32_t i) {
    int extra;
    if (z == L_ELEM(g)) { if (i >= MAXP_TWILIGHT(G_MAXP(L_GGS(g))) || i < 0) return 0; extra = 0; }
    else { if (i >= G_NPTS(L_GGS(g)) || i < 0) return 0; extra = 4; }
    if (!zone_ok(g, z) || E_NC(z) <= 0) return 0;
    return E_EP(z)[E_NC(z) - 1] + extra + 1 > i;
}

static void update_pf(void *g) {
    int16_t pf = (int16_t)(((L_FVY(g) * L_PVY(g) + 0x2000) >> 14) + ((L_FVX(g) * L_PVX(g) + 0x2000) >> 14));
    L_MPPEMC(g) = 0;
    L_PFPROJ(g) = fix_pf(pf);
}
typedef void (MS *normalize_fn)(int32_t dx, int32_t dy, int16_t *out);
static int32_t clamp32(int64_t v) { return v > 0x7fffffff ? 0x7fffffff : v < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)v; }
static int32_t fsqrt(int32_t v);
/* unit vector (2.14) along (dx, dy); (0,0) -> (1,0) */
static int32_t norm_comp(int32_t v, int32_t sq) {
    int64_t n = (int64_t)v << 30, h = sq / 2;
    n = ((sq < 0) == (n < 0)) ? n + h : n - h;
    int64_t q = sq ? n / sq : 0x7fffffffLL + (n < 0);
    return (int16_t)((int32_t)((uint32_t)clamp32(q) + 0x8000) >> 16);
}
static void normalize(int32_t x, int32_t y, int16_t *out) {
    if (!x && !y) { out[0] = 0x4000; out[1] = 0; return; }
    int32_t sum;
    if (x < 0x7fff && x > -0x8000 && (uint32_t)(y + 0x7fff) <= 0xfffd) {
        uint32_t s = (uint32_t)(x * x + y * y);
        int c = 15;
        while ((int32_t)s < 0x20000000) { s <<= 2; c++; }
        x = (int32_t)((uint32_t)x << c); y = (int32_t)((uint32_t)y << c);
        sum = (int32_t)s;
    } else {
        while (x < 0x20000000 && x > -0x20000000 && (uint32_t)(y + 0x1fffffff) <= 0x3ffffffe) { x *= 2; y *= 2; }
        int64_t yy = (int64_t)y * y, xx = (int64_t)x * x;
        sum = (int32_t)((uint32_t)clamp32((yy + (yy >> 63) + 0x20000000) >> 30) + (uint32_t)clamp32((xx + (xx >> 63) + 0x20000000) >> 30));
    }
    int32_t sq = fsqrt(sum);
    out[0] = (int16_t)norm_comp(x, sq);
    out[1] = (int16_t)norm_comp(y, sq);
}

/* compat for a free-form projection vector: on unless pv is the non-subpixel axis */
static void pv_compat(void *g) {
    uint8_t *G = L_GGS(g);
    unsigned ct = G_CTFLAGS(G);
    int c;
    if (!(ct & 1)) c = 0;
    else if (!(ct & 4)) c = !(L_PVY(g) == 0x4000 && L_PVX(g) == 0);
    else c = !(L_PVX(g) == 0x4000 && L_PVY(g) == 0);
    L_COMPAT(g) = (uint16_t)c;
    int c8 = c && ((G_INSTCTL(G) & 4) || G_PGMTYPE(G) != 0);
    G_ROUNDFN(G) = round_table()[G_ROUNDST(G) + (c8 ? 8 : 0)];
}

static const uint8_t *MS op_GPV(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (!room(g, 2)) return fail(g, E_OVERFLOW);
    *L_SP(g)++ = L_PVX(g); *L_SP(g)++ = L_PVY(g); return ip;
}
static const uint8_t *MS op_GFV(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (!room(g, 2)) return fail(g, E_OVERFLOW);
    *L_SP(g)++ = L_FVX(g); *L_SP(g)++ = L_FVY(g); return ip;
}
static const uint8_t *MS op_SFVTPV(void *g, const uint8_t *ip, int op) {
    (void)op;
    L_FVX(g) = L_PVX(g); L_FVY(g) = L_PVY(g);
    L_MOVEFN(g) = FN_MOVE_GEN; L_CACHE(g) = 0; L_PFPROJ(g) = 0x4000;
    return ip;
}
static const uint8_t *MS op_SPVFS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    L_PVY(g) = (int16_t)POP(); L_PVX(g) = (int16_t)POP();
    L_D0(g) = -1; L_CE(g) = -1;
    update_pf(g);
    L_MOVEFN(g) = FN_MOVE_GEN; L_PROJFN(g) = FN_PROJ_GEN;
    pv_compat(g);
    L_OPROJFN(g) = L_PROJFN(g);
    L_CACHE(g) = 0;
    return ip;
}
static const uint8_t *MS op_SFVFS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    L_FVY(g) = (int16_t)POP(); L_FVX(g) = (int16_t)POP();
    update_pf(g);
    L_CACHE(g) = 0; L_MOVEFN(g) = FN_MOVE_GEN;
    return ip;
}

/* pop p2 (zone CE2) then p1 (zone CE1); both must be valid */
static int pop_line(void *g, int32_t *p2, int32_t *p1) {
    *p2 = POP(); *p1 = POP();
    if (!pt_ok(g, L_CE2(g), *p2) || !pt_ok(g, L_CE1(g), *p1)) { L_ERR(g) = E_POINT; return -1; }
    return 0;
}

static const uint8_t *MS op_SPVTL(void *g, const uint8_t *ip, int op) {
    NEED(2);
    int32_t a, b;
    if (pop_line(g, &a, &b)) return L_END(g);
    uint8_t *z2 = L_CE2(g), *z1 = L_CE1(g);
    L_CE(g) = (int16_t)a; L_D0(g) = (int16_t)b;
    normalize(E_X(z1)[b] - E_X(z2)[a], E_Y(z1)[b] - E_Y(z2)[a], &L_PVX(g));
    if (op & 1) { int16_t t = L_PVX(g); L_PVX(g) = (int16_t)-L_PVY(g); L_PVY(g) = t; }
    update_pf(g);
    L_MOVEFN(g) = FN_MOVE_GEN; L_PROJFN(g) = FN_PROJ_GEN;
    pv_compat(g);
    L_OPROJFN(g) = L_PROJFN(g);
    L_CACHE(g) = 0;
    return ip;
}
static const uint8_t *MS op_SFVTL(void *g, const uint8_t *ip, int op) {
    NEED(2);
    int32_t a, b;
    if (pop_line(g, &a, &b)) return L_END(g);
    uint8_t *z2 = L_CE2(g), *z1 = L_CE1(g);
    normalize(E_X(z1)[b] - E_X(z2)[a], E_Y(z1)[b] - E_Y(z2)[a], &L_FVX(g));
    if (op & 1) { int16_t t = L_FVX(g); L_FVX(g) = (int16_t)-L_FVY(g); L_FVY(g) = t; }
    update_pf(g);
    L_CACHE(g) = 0; L_MOVEFN(g) = FN_MOVE_GEN;
    return ip;
}
static const uint8_t *MS op_SDPVTL(void *g, const uint8_t *ip, int op) {
    NEED(2);
    int32_t a, b;
    if (pop_line(g, &a, &b)) return L_END(g);
    uint8_t *z2 = L_CE2(g), *z1 = L_CE1(g);
    L_CE(g) = (int16_t)a; L_D0(g) = (int16_t)b;
    normalize(E_X(z1)[b] - E_X(z2)[a], E_Y(z1)[b] - E_Y(z2)[a], &L_PVX(g));
    normalize(E_OX(z1)[b] - E_OX(z2)[a], E_OY(z1)[b] - E_OY(z2)[a], &L_DPVX(g));
    if (op & 1) {
        int16_t t = L_PVX(g); L_PVX(g) = (int16_t)-L_PVY(g); L_PVY(g) = t;
        t = L_DPVX(g); L_DPVX(g) = (int16_t)-L_DPVY(g); L_DPVY(g) = t;
    }
    update_pf(g);
    L_MOVEFN(g) = FN_MOVE_GEN; L_PROJFN(g) = FN_PROJ_GEN;
    pv_compat(g);
    L_OPROJFN(g) = FN_OPROJ_DUAL;
    L_CACHE(g) = 0;
    return ip;
}

/* ---- batch 4a: point moves ----------------------------------------------------- */
/* Projection/move fields hold TTI_FN tags: project on x, y, pv, dual pv;
 * move along x, y or fv. */
static int32_t pv_dot(int16_t vx, int16_t vy, int32_t dx, int32_t dy) {
    return (int32_t)(((((int64_t)dx * vx) >> 13) + 1) >> 1) + (int32_t)(((((int64_t)dy * vy) >> 13) + 1) >> 1);
}
static int32_t call_proj(void *g, void *fn, int32_t dx, int32_t dy) {
    if (fn == FN_PROJ_X) return dx;
    if (fn == FN_PROJ_Y) return dy;
    if (fn == FN_PROJ_GEN) return pv_dot(L_PVX(g), L_PVY(g), dx, dy);
    if (fn == FN_OPROJ_DUAL) return pv_dot(L_DPVX(g), L_DPVY(g), dx, dy);
    abort();
}
static int32_t rdiv(int32_t den, int64_t num);
/* move along the freedom vector, d measured along the projection vector */
static void move_gen(void *g, uint8_t *z, int32_t p, int32_t d) {
    int16_t pf = L_PFPROJ(g), fx = L_FVX(g), fy = L_FVY(g);
    if (pf == 0x4000) {
        if (fx) { E_X(z)[p] += (int32_t)(((((int64_t)fx * d) >> 13) + 1) >> 1); E_F(z)[p] |= 1; }
        if (fy) { E_Y(z)[p] += (int32_t)(((((int64_t)fy * d) >> 13) + 1) >> 1); E_F(z)[p] |= 2; }
        return;
    }
    if (fx) {
        if (pf == fx) E_X(z)[p] += d;
        else {   /* inline divide: always adds |pf/2| */
            int64_t n = (int64_t)fx * d, h = pf / 2;
            n = pf >= 0 ? n + h : n - h;
            E_X(z)[p] += pf ? (int32_t)(n / pf) : (int32_t)(0x7fffffffLL + (n < 0));
        }
        E_F(z)[p] |= 1;
    }
    if (fy) {
        E_Y(z)[p] = pf == fy ? E_Y(z)[p] + d : rdiv(pf, (int64_t)fy * d) + E_Y(z)[p];
        E_F(z)[p] |= 2;
    }
}
static void call_move(void *g, void *fn, uint8_t *z, int32_t p, int32_t d) {
    if (fn == FN_MOVE_X) { E_X(z)[p] += d; E_F(z)[p] |= 1; }
    else if (fn == FN_MOVE_Y) { E_Y(z)[p] += d; E_F(z)[p] |= 2; }
    else if (fn == FN_MOVE_GEN) move_gen(g, z, p, d);
    else abort();
}
static int32_t project(void *g, uint8_t *z, int32_t p) { return call_proj(g, L_PROJFN(g), E_X(z)[p], E_Y(z)[p]); }
static int32_t oproject(void *g, int32_t dx, int32_t dy) { return call_proj(g, L_OPROJFN(g), dx, dy); }
static void move_pt(void *g, uint8_t *z, int32_t p, int32_t d) { call_move(g, L_MOVEFN(g), z, p, d); }
/* ---- round functions (table 8 normal + 8 ClearType compat) ----
 * Each rounds |v| + comp and keeps the sign; a result whose sign flipped
 * becomes 0 (or the grid offset for the half-grid style ones). */
static int32_t rnd_fix(int32_t r, int32_t v, int32_t z) { return ((r ^ v) < 0 && v) ? (v > 0 ? z : -z) : r; }
/* grid round: r = (|v| + c + add) & mask, plus off (sign restored) */
static int32_t rnd_grid(int32_t v, int32_t c, int32_t add, int32_t mask, int32_t off) {
    int32_t r = v >= 0 ? ((v + c + add) & mask) + off : -(((c - v + add) & mask) + off);
    return rnd_fix(r, v, off);
}
/* S45ROUND / SROUND with a non power-of-two period */
static int32_t sround_div(int16_t a, int16_t b) {
    int32_t n = (int32_t)a << 14;
    if (!n) return 0;
    if (!b) return 0;                 /* DWrite: SafeInt exception */
    return (int16_t)(n / b);          /* DWrite: SafeInt-checked narrowing */
}
static int32_t rnd_super45(void *g, int32_t v, int32_t c) {
    uint8_t *G = L_GGS(g);
    int16_t period = FLD(int16_t, G, 0xa0), phase = FLD(int16_t, G, 0xa4), thr = FLD(int16_t, G, 0xa6);
    int16_t x = (int16_t)(thr - phase);
    x = (int16_t)(v >= 0 ? x + v + c : x - v + c);
    int32_t q = (int16_t)sround_div(x, period) & ~63;
    int32_t r = (int32_t)(((((int64_t)period * q) >> 13) + 1) >> 1) + phase;
    if (v < 0) r = -r;
    return rnd_fix(r, v, phase);
}
static int32_t rnd_super(void *g, int32_t v, int32_t c) {
    uint8_t *G = L_GGS(g);
    int32_t phase = FLD(int16_t, G, 0xa4), thr = FLD(int16_t, G, 0xa6), mask = FLD(int32_t, G, 0x9c);
    int32_t r = v >= 0 ? ((thr - phase + v + c) & mask) + phase : -((((thr - phase) - v + c) & mask) + phase);
    return rnd_fix(r, v, phase);
}
static int32_t call_round(void *g, void *fn, int32_t v, int32_t c) {
    switch ((uintptr_t)fn) {
    case TTI_F_RTDG: return rnd_grid(v, c, 0x10, -0x20, 0);        /* RTDG */
    case TTI_F_RDTG: return rnd_grid(v, c, 0, -0x40, 0);           /* RDTG */
    case TTI_F_RUTG: return rnd_grid(v, c, 0x3f, -0x40, 0);        /* RUTG */
    case TTI_F_RTG: return rnd_grid(v, c, 0x20, -0x40, 0);        /* RTG */
    case TTI_F_RTHG: return rnd_grid(v, c, 0, -0x40, 0x20);        /* RTHG */
    case TTI_F_ROFF: return nround(v, c);                          /* ROFF */
    case TTI_F_SROUND: return rnd_super(g, v, c);
    case TTI_F_S45ROUND: return rnd_super45(g, v, c);
    /* ClearType compat: 1/16-px grid in x, half compensation */
    case TTI_F_C_RTDG: return rnd_grid(v, c / 2, 1, -2, 0);
    case TTI_F_C_RDTG:
        if (!(FLD(uint16_t, L_GGS(g), 0x88) & 4) && L_OPROJFN(g) == FN_PROJ_GEN) return rnd_grid(v, c, 0, -0x40, 0);
        return rnd_grid(v, c / 2, 0, -4, 0);
    case TTI_F_C_RUTG: return rnd_grid(v, c / 2, 3, -4, 0);
    case TTI_F_C_RTHG: return rnd_grid(v, c / 2, 0, -4, 2);
    case TTI_F_C_RTG: return rnd_grid(v, c / 2, 2, -4, 0);
    case TTI_F_C_ROFF: return nround(v, c / 2);
    }
    abort();
}
static int32_t do_round(void *g, int32_t v, int32_t comp) { return call_round(g, G_ROUNDFN(L_GGS(g)), v, comp); }
static int32_t getcvt(void *g, int32_t i) {
    if (L_GETCVT(g) != TTI_FN(TTI_F_GETCVT)) abort();
    return G_CVT(L_GGS(g))[i];
}

static const uint8_t *MS op_MDAP(void *g, const uint8_t *ip, int op) {
    NEED(1);
    uint8_t *z = L_CE0(g);
    int32_t p = POP();
    if (!pt_ok(g, z, p)) return fail(g, E_POINT);
    L_RP0(g) = L_RP1(g) = p;
    int32_t d = 0;
    if (op & 1) {
        int32_t c = project(g, z, p);
        d = do_round(g, c, G_ENGINE(L_GGS(g), 0)) - c;
    }
    move_pt(g, z, p, d);
    return ip;
}

static const uint8_t *MS op_MIAP(void *g, const uint8_t *ip, int op) {
    NEED(2);
    uint8_t *G = L_GGS(g), *z = L_CE0(g);
    int32_t ci = POP();
    if (ci >= G_NCVT(G) || ci < 0) return fail(g, E_CVTIDX);
    int32_t d = getcvt(g, ci);
    int32_t p = POP();
    if (!pt_ok(g, z, p)) return fail(g, E_POINT);
    L_RP0(g) = L_RP1(g) = p;
    if (z == L_ELEM(g)) {
        E_X(z)[p] = (int32_t)(((((int64_t)L_PVX(g) * d) >> 13) + 1) >> 1);
        E_OX(z)[p] = E_X(z)[p];
        E_Y(z)[p] = (int32_t)(((((int64_t)L_PVY(g) * d) >> 13) + 1) >> 1);
        E_OY(z)[p] = E_Y(z)[p];
    }
    int32_t c = project(g, z, p);
    if (op & 1) {
        int32_t diff = d - c;
        if (diff < 0) diff = c - d;
        if (diff > G_CVTCI(G)) d = c;
        d = do_round(g, d, G_ENGINE(G, 0));
    }
    move_pt(g, z, p, d - c);
    return ip;
}

/* ---- batch 4b: IP, SHPIX --------------------------------------------------------- */
#define G_NOOO(G) FLD(uint8_t, G, 0x196)

/* ClearType "IP record" per glyph point (12 bytes at element+0x68):
 * i16 rp1, i16 rp2, ..., u16 flags at +6. */
static int ip_depends(uint8_t *e, int a, int t, int d) {
    if (--d < 0) return 1;
    int16_t *r = (int16_t *)(E_BUF(e) + 12 * (long)a);
    if (r[0] == -1) return 0;
    if (r[1] == -1) return r[0] == t || ip_depends(e, r[0], t, d - 1);
    if (r[0] == t || r[1] == t) return 1;
    return ip_depends(e, r[0], t, d - 1) || ip_depends(e, r[1], t, d - 1);
}
static void ip_record(uint8_t *e, int rp1, int p, int rp2) {
    if (rp1 < 0) return;
    int lim = E_EP(e)[E_NC(e) - 1] + 5;
    if (rp1 >= lim || rp2 < 0 || rp2 >= lim || p < 0 || p >= lim) return;
    if (rp1 == p || rp2 == p || rp1 == rp2) return;
    int16_t *r = (int16_t *)(E_BUF(e) + 12 * (long)p);
    if (ip_depends(e, rp1, p, 100) || ip_depends(e, rp2, p, 100)) { r[3] |= 1; return; }
    if (r[0] == -1 && r[1] == -1) { r[0] = (int16_t)rp1; r[1] = (int16_t)rp2; }
}

static const uint8_t *MS op_IP(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g), *tw = L_ELEM(g);
    uint8_t *z0 = L_CE0(g), *z1 = L_CE1(g), *z2 = L_CE2(g);
    int32_t n = L_LOOP(g) + 1, rp1 = L_RP1(g), rp2 = L_RP2(g);
    if (!pt_ok(g, z0, rp1) || !pt_ok(g, z1, rp2)) return fail(g, E_POINT);
    if (n < 0 || n > depth(g)) return fail(g, E_UNDERFLOW);
    int32_t *sp = L_SP(g);
    int orig = z0 == tw || z1 == tw || z2 == tw || G_NOOO(G);
    int32_t *O0x = orig ? E_OX(z0) : E_OOX(z0), *O0y = orig ? E_OY(z0) : E_OOY(z0);
    int32_t *O1x = orig ? E_OX(z1) : E_OOX(z1), *O1y = orig ? E_OY(z1) : E_OOY(z1);
    int32_t *O2x = orig ? E_OX(z2) : E_OOX(z2), *O2y = orig ? E_OY(z2) : E_OOY(z2);
    int32_t r1x = O0x[rp1], r1y = O0y[rp1], cx1 = E_X(z0)[rp1], cy1 = E_Y(z0)[rp1];
    int32_t oldr = oproject(g, O1x[rp2] - r1x, O1y[rp2] - r1y);
    int cmp_ok = z2 != tw && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2);
    void *pjf = L_PROJFN(g);
    if (!oldr) {
        for (; n; n--) {
            int32_t p = *--sp;
            if (!pt_ok(g, z2, p)) return fail(g, E_POINT);
            if (cmp_ok) ip_record(z2, rp1, p, rp2);
            int32_t a = call_proj(g, pjf, O2x[p] - r1x, O2y[p] - r1y);
            int32_t b = call_proj(g, pjf, E_X(z2)[p] - cx1, E_Y(z2)[p] - cy1);
            move_pt(g, z2, p, a - b);
        }
    } else if (L_MOVEFN(g) == FN_MOVE_X) {
        int32_t cur = E_X(z1)[rp2] - cx1;
        for (; n; n--) {
            int32_t p = *--sp;
            if (!pt_ok(g, z2, p)) return fail(g, E_POINT);
            if (cmp_ok) ip_record(z2, rp1, p, rp2);
            E_X(z2)[p] = cx1 + rdiv(oldr, (int64_t)(O2x[p] - r1x) * cur);
            E_F(z2)[p] |= 1;
        }
    } else if (L_MOVEFN(g) == FN_MOVE_Y) {
        int32_t cur = E_Y(z1)[rp2] - cy1;
        for (; n; n--) {
            int32_t p = *--sp;
            if (!pt_ok(g, z2, p)) return fail(g, E_POINT);
            if (cmp_ok) ip_record(z2, rp1, p, rp2);
            E_Y(z2)[p] = cy1 + rdiv(oldr, (int64_t)(O2y[p] - r1y) * cur);
            E_F(z2)[p] |= 2;
        }
    } else {
        int32_t cur = call_proj(g, pjf, E_X(z1)[rp2] - cx1, E_Y(z1)[rp2] - cy1);
        for (; n; n--) {
            int32_t p = *--sp;
            if (!pt_ok(g, z2, p)) return fail(g, E_POINT);
            if (cmp_ok) ip_record(z2, rp1, p, rp2);
            int32_t a = rdiv(oldr, (int64_t)call_proj(g, pjf, O2x[p] - r1x, O2y[p] - r1y) * cur);
            int32_t b = call_proj(g, pjf, E_X(z2)[p] - cx1, E_Y(z2)[p] - cy1);
            move_pt(g, z2, p, a - b);
        }
    }
    L_SP(g) = sp;
    L_LOOP(g) = 0;
    return ip;
}

/* shared point-shift worker of SHP/SHPIX: shift loop+1 popped
 * points of CE2 by (dx, dy) along the freedom vector axes */
static const uint8_t *shift_points(void *g, const uint8_t *ip, int32_t ref, int pix, int32_t dx, int32_t dy) {
    uint8_t *G = L_GGS(g), *z = L_CE2(g), *tw = L_ELEM(g);
    for (int32_t n = L_LOOP(g) + 1; n; n--) {
        int32_t p = POP();
        if (!pt_ok(g, z, p)) return fail(g, E_POINT);
        if (z != tw && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2)) {
            int lim = E_EP(z)[E_NC(z) - 1] + 5;
            if (ref >= 0 && ref < lim && p >= 0 && p < lim && ref != p) {
                int16_t *rec = (int16_t *)E_BUF(z);
                if (ip_depends(z, ref, p, 100)) rec[6 * p + 3] |= 1;
                else if (rec[6 * p] == -1) {
                    int32_t root = ref, nx = rec[6 * ref];
                    while (nx != -1 && E_OOX(z)[root] == E_OOX(z)[nx]) { root = nx; nx = rec[6 * nx]; }
                    rec[6 * p] = (int16_t)root; rec[6 * p + 1] = -1;
                }
            }
        }
        if (pix && (G_CTRUN(G) & 0x10)) {
            /* patched-function SHPIX: only along the non-subpixel axis */
            unsigned run = G_CTRUN(G);
            int ok;
            if (!(G_CTFLAGS(G) & 4))
                ok = L_PVY(g) == 0x4000 && L_PVX(g) == 0 &&
                     (FLD(uint8_t, G, 0x171) || (((E_F(z)[p] >> 1) & 1) && !(run & 2)));
            else
                ok = L_PVX(g) == 0x4000 && L_PVY(g) == 0 &&
                     (FLD(uint8_t, G, 0x171) || ((E_F(z)[p] & 1) && !(run & 1)));
            if (!ok) continue;
        }
        if (L_FVX(g)) { E_X(z)[p] += dx; E_F(z)[p] |= 1; }
        if (L_FVY(g)) { E_Y(z)[p] += dy; E_F(z)[p] |= 2; }
    }
    L_LOOP(g) = 0;
    return ip;
}
static const uint8_t *MS op_SHPIX(void *g, const uint8_t *ip, int op) {
    (void)op;
    int32_t n = L_LOOP(g) + 2;
    if (n < 0 || n > depth(g)) return fail(g, E_UNDERFLOW);
    int32_t amt = POP();
    int32_t dx = L_FVX(g) ? (int32_t)(((((int64_t)L_FVX(g) * amt) >> 13) + 1) >> 1) : 0;
    int32_t dy = L_FVY(g) ? (int32_t)(((((int64_t)L_FVY(g) * amt) >> 13) + 1) >> 1) : 0;
    return shift_points(g, ip, -1, 1, dx, dy);
}

/* reference displacement of SHP/SHC/SHZ along fv */
static void ref_shift(void *g, uint8_t *rz, int32_t ref, int32_t *dx, int32_t *dy) {
    int64_t d = call_proj(g, L_PROJFN(g), E_X(rz)[ref] - E_OX(rz)[ref], E_Y(rz)[ref] - E_OY(rz)[ref]);
    int16_t fx = L_FVX(g), fy = L_FVY(g), pf = L_PFPROJ(g);
    if (pf == 0x4000) {
        *dx = fx ? (int32_t)(((((int64_t)fx * d) >> 13) + 1) >> 1) : 0;
        *dy = fy ? (int32_t)(((((int64_t)fy * d) >> 13) + 1) >> 1) : 0;
    } else {
        *dx = fx ? rdiv(pf, fx * d) : 0;
        *dy = fy ? rdiv(pf, fy * d) : 0;
    }
}
static const uint8_t *MS op_SHP(void *g, const uint8_t *ip, int op) {
    uint8_t *rz = (op & 1) ? L_CE0(g) : L_CE1(g);
    int32_t ref = (op & 1) ? L_RP1(g) : L_RP2(g);
    if (!pt_ok(g, rz, ref)) return fail(g, E_POINT);
    int32_t dx, dy;
    ref_shift(g, rz, ref, &dx, &dy);
    int32_t n = L_LOOP(g) + 1;
    if (n < 0 || n > depth(g)) return fail(g, E_UNDERFLOW);
    return shift_points(g, ip, ref, 0, dx, dy);
}

enum { E_CONTOUR = 0x111a, E_TWILIGHTONLY = 0x111c };
typedef void (MS *iprecfin_fn)(void *g, uint8_t *z);
/* ---- ClearType IP-record resolution ----
 * rec (12 B/point): i16 r0, i16 r1, i16 back-link, u16 flags (1 dependent,
 * 2 resolved, 4 in progress), i32 resolved x delta. */
#define R_(z, i, k) (((int16_t *)E_BUF(z))[6 * (i) + (k)])
#define R_FL(z, i)  (*(uint16_t *)&R_(z, i, 3))
#define R_D(z, i)   (*(int32_t *)&R_(z, i, 4))
static int32_t ipr_half(void *g, int64_t v) {
    /* v * (GGS+0x1d0 - 1.0) / 2.0, rounded */
    return rdiv(0x20000, v * (int64_t)(FLD(int32_t, L_GGS(g), 0x1d0) - 0x10000));
}
static int32_t ipr_interp(uint8_t *z, int j0, int p, int j1, int32_t a, int32_t b) {
    if (a == b) return a;
    int32_t c1 = E_OX(z)[j1], c0 = E_OX(z)[j0], cp = E_OX(z)[p];
    int32_t hi = c1, dhi = b, lo = c0, dlo = a;
    if (c0 >= c1) { hi = c0; dhi = a; lo = c1; dlo = b; }
    if (lo == hi) return (dhi + dlo) / 2;
    return ((cp - lo) * dhi + (hi - cp) * dlo) / (hi - lo);
}
static int32_t ipr_resolve(void *g, uint8_t *z, int any, int i) {
    if (i == -1) return 0;
    uint16_t fl = R_FL(z, i);
    if (fl & 4) return 0;
    R_FL(z, i) = fl | 4;
    if (fl & 2) goto done;
    int32_t d = 0;
    int last = E_EP(z)[E_NC(z) - 1];
    if (last < i && i <= last + 2) {
        int64_t t = (int64_t)(2 * E_X(z)[i]) * (int64_t)(FLD(int32_t, L_GGS(g), 0x1d0) - 0x10000);
        d = (int32_t)((t < 0 ? t - 0x10000 : t + 0x10000) / 0x20000);
    } else if (R_(z, i, 0) == -1) {
        d = any ? ipr_half(g, 2 * E_X(z)[i]) : 0;
    } else if (R_(z, i, 1) == -1) {
        d = ipr_resolve(g, z, any, R_(z, i, 0));
    } else {
        int32_t b = ipr_resolve(g, z, any, R_(z, i, 1));
        int32_t a = ipr_resolve(g, z, any, R_(z, i, 0));
        d = ipr_interp(z, R_(z, i, 0), i, R_(z, i, 1), a, b);
    }
    if (R_FL(z, i) & 2) goto done;
    int k = R_(z, i, 2);
    if (k != -1 && !(R_FL(z, k) & 2)) {
        if (R_(z, i, 0) == -1 || R_(z, i, 1) == -1) d = ipr_half(g, E_X(z)[k] + E_X(z)[i]);
        E_X(z)[i] += d; E_X(z)[k] += d;
        R_FL(z, k) |= 2; R_D(z, k) = d;
    } else {
        int skip_half = 0;
        if (any && R_(z, i, 1) == -1) {
            if (R_(z, i, 0) != -1 && E_OX(z)[i] == E_OX(z)[R_(z, i, 0)]) skip_half = 1;
            else d = ipr_half(g, 2 * E_X(z)[i]);
            if (skip_half) { E_X(z)[i] += d; goto mark; }
        }
        if (R_(z, i, 0) != -1) E_X(z)[i] += d;
    }
mark:
    R_FL(z, i) |= 2; R_D(z, i) = d;
done:
    R_FL(z, i) &= (uint16_t)~4;
    return R_D(z, i);
}
static void ipr_finalize(void *g, uint8_t *z) {
    int n = E_EP(z)[E_NC(z) - 1] + 5, any = 0;
    for (int i = 0; i < n; i++) if (R_FL(z, i) & 1) { any = 1; break; }
    for (int i = 0; i < n; i++) ipr_resolve(g, z, any, i);
    z[0x60] = 1;
}

/* SHC[a]: shift a whole contour of CE2 by the reference point's displacement */
static const uint8_t *MS op_SHC(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g), *tw = L_ELEM(g);
    uint8_t *rz = (op & 1) ? L_CE0(g) : L_CE1(g);
    int32_t ref = (op & 1) ? L_RP1(g) : L_RP2(g);
    if (!pt_ok(g, rz, ref)) return fail(g, E_POINT);
    int32_t dx, dy;
    ref_shift(g, rz, ref, &dx, &dy);
    NEED(1);
    int32_t c = POP();
    if (rz != tw && G_PGMTYPE(G) == 2 && (G_CTFLAGS(G) & 7) == 3) {
        if (!FLD(uint8_t, rz, 0x60)) {
            ipr_finalize(g, rz);
            dx += FLD(int32_t, E_BUF(rz) + 12 * (long)ref, 8);
        }
    }
    uint8_t *z = L_CE2(g);
    if (G_PGMTYPE(G) != 2 && !(G_PGMTYPE(G) == 0 && z == tw)) return fail(g, E_TWILIGHTONLY);
    if (c < 0 || c >= E_NC(z)) return fail(g, E_CONTOUR);
    int16_t fx = L_FVX(g), fy = L_FVY(g);
    int32_t a = E_SP(z)[c], b = E_EP(z)[c];
    if (!pt_ok(g, z, a) || !pt_ok(g, z, b)) return fail(g, E_POINT);
    int dbg = getenv("SHCDBG") != NULL;
    if (dbg) fprintf(stderr, "DWSHC op %x ref %d c %d refx %d ox %d:", op, ref, c, E_X(rz)[ref], E_OX(rz)[ref]);
    for (int32_t i = a, k = b - a; k >= 0; i++, k--) {
        if (i == ref && rz == z) continue;
        if (dbg && fx && dx) fprintf(stderr, " %d:%+d", i, dx);
        if (fx) { E_X(z)[i] += dx; E_F(z)[i] |= 1; }
        if (fy) { E_Y(z)[i] += dy; E_F(z)[i] |= 2; }
    }
    if (dbg) fprintf(stderr, " err %x\n", L_ERR(g));
    return ip;
}

/* SHZ[a]: shift every point of zone z (no touch flags; the reference is kept) */
static const uint8_t *MS op_SHZ(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g), *tw = L_ELEM(g);
    uint8_t *rz = (op & 1) ? L_CE0(g) : L_CE1(g);
    int32_t ref = (op & 1) ? L_RP1(g) : L_RP2(g);
    if (!pt_ok(g, rz, ref)) return fail(g, E_POINT);
    int32_t dx, dy;
    ref_shift(g, rz, ref, &dx, &dy);
    NEED(1);
    int32_t zi = POP();
    if ((uint32_t)zi > 1) return fail(g, E_ZONE);
    uint8_t *z = tw + 0x70 * (long)zi;
    if (G_PGMTYPE(G) != 2 && !(G_PGMTYPE(G) == 0 && z == tw)) return fail(g, E_TWILIGHTONLY);
    int32_t last = E_EP(z)[E_NC(z) - 1];
    if (!pt_ok(g, z, last)) return fail(g, E_POINT);
    int32_t first = E_SP(z)[0];
    if (!pt_ok(g, z, first)) return fail(g, E_POINT);
    int32_t kx = 0, ky = 0;
    if (rz == z) { kx = E_X(z)[ref]; ky = E_Y(z)[ref]; }
    if (L_FVX(g)) for (int32_t i = first; i <= last; i++) E_X(z)[i] += dx;
    if (L_FVY(g)) for (int32_t i = first; i <= last; i++) E_Y(z)[i] += dy;
    if (rz == z) { E_X(z)[ref] = kx; E_Y(z)[ref] = ky; }
    return ip;
}

/* ---- batch 4c: UTP, FLIPPT, FLIPRGON/OFF, GC, SCFS -------------------------------- */
static const uint8_t *MS op_UTP(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(1);
    uint8_t *z = L_CE0(g);
    int32_t p = POP();
    if (!pt_ok(g, z, p)) return fail(g, E_POINT);
    if (L_FVX(g)) E_F(z)[p] &= 0xfe;
    if (L_FVY(g)) E_F(z)[p] &= 0xfd;
    return ip;
}
static const uint8_t *MS op_FLIPPT(void *g, const uint8_t *ip, int op) {
    (void)op;
    int32_t n = L_LOOP(g) + 1;
    if (n < 0 || n > depth(g)) return fail(g, E_UNDERFLOW);
    uint8_t *z = L_CE0(g);
    int32_t *sp = L_SP(g);
    for (; n > 0; n--) {
        int32_t p = *--sp;
        if (!pt_ok(g, z, p)) return fail(g, E_POINT);
        E_ONC(z)[p] ^= 1;
    }
    L_LOOP(g) = 0;
    L_SP(g) = sp;
    return ip;
}
static const uint8_t *flip_range(void *g, const uint8_t *ip, int on) {
    NEED(2);
    uint8_t *z = L_CE0(g);
    int32_t hi = POP(), lo = POP();
    if (!pt_ok(g, z, hi) || !pt_ok(g, z, lo)) return fail(g, E_POINT);
    for (int32_t i = lo; i <= hi; i++) {
        if (on) E_ONC(z)[i] |= 1; else E_ONC(z)[i] &= 0xfe;
    }
    return ip;
}
static const uint8_t *MS op_FLIPRGON(void *g, const uint8_t *ip, int op) { (void)op; return flip_range(g, ip, 1); }
static const uint8_t *MS op_FLIPRGOFF(void *g, const uint8_t *ip, int op) { (void)op; return flip_range(g, ip, 0); }
static const uint8_t *MS op_GC(void *g, const uint8_t *ip, int op) {
    NEED(1);
    uint8_t *z = L_CE2(g);
    int32_t p = POP();
    if (!pt_ok(g, z, p)) return fail(g, E_POINT);
    int32_t v = (op & 1) ? oproject(g, E_OX(z)[p], E_OY(z)[p]) : project(g, z, p);
    *L_SP(g)++ = v;
    return ip;
}
static const uint8_t *MS op_SCFS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *z = L_CE2(g);
    int32_t v = POP(), p = POP();
    if (!pt_ok(g, z, p)) return fail(g, E_POINT);
    move_pt(g, z, p, v - project(g, z, p));
    if (z == L_ELEM(g)) { E_OX(z)[p] = E_X(z)[p]; E_OY(z)[p] = E_Y(z)[p]; }
    return ip;
}

/* MD[0]: current distance CE0[p2]-CE1[p1]; MD[1]: original distance with the
 * zones swapped (p1 in CE0, p2 in CE1), measured in FUnits when possible */
static const uint8_t *MS op_MD(void *g, const uint8_t *ip, int op) {
    NEED(2);
    uint8_t *G = L_GGS(g), *tw = L_ELEM(g);
    int32_t p1 = TOP(0), p2 = TOP(1);
    uint8_t *z0 = L_CE0(g), *z1 = L_CE1(g);
    int32_t d;
    if (op == 0x49) {
        if (!pt_ok(g, z0, p2) || !pt_ok(g, z1, p1)) return fail(g, E_POINT);
        d = call_proj(g, L_PROJFN(g), E_X(z0)[p2] - E_X(z1)[p1], E_Y(z0)[p2] - E_Y(z1)[p1]);
        if ((G_CTRUN(G) & 0xb) == 0xb && d == 0x40) d = 0x41;
    } else {
        if (!pt_ok(g, z0, p1) || !pt_ok(g, z1, p2)) return fail(g, E_POINT);
        if (z0 == tw || z1 == tw || G_NOOO(G))
            d = oproject(g, E_OX(z1)[p2] - E_OX(z0)[p1], E_OY(z1)[p2] - E_OY(z0)[p1]);
        else if (G_SAMESCALE(G)) {
            d = oproject(g, E_OOX(z1)[p2] - E_OOX(z0)[p1], E_OOY(z1)[p2] - E_OOY(z0)[p1]);
            d = call_scale(G_SCALEFN(G), G + 0x150, d);
        } else {
            int32_t ys = call_scale(FLD(void *, G, 0xe0), G + 0x140, E_OOY(z1)[p2] - E_OOY(z0)[p1]);
            int32_t xs = call_scale(FLD(void *, G, 0xd8), G + 0x130, E_OOX(z1)[p2] - E_OOX(z0)[p1]);
            d = oproject(g, xs, ys);
        }
    }
    L_SP(g) -= 1;
    TOP(0) = d;
    return ip;
}

/* original x of p lies between those of a and b */
static int oox_between(uint8_t *z, int a, int p, int b) {
    int32_t xa = E_OOX(z)[a], xb = E_OOX(z)[b], xp = E_OOX(z)[p];
    return (xa <= xb ? xa : xb) <= xp && xp <= (xa >= xb ? xa : xb);
}
/* link p to ref (following equal-x chains); kind 1 also back-links */
/* Also inlined in MIRP.  The back-link step uses the root found by the oox
 * walk, not ref itself. */
static void ip_link(uint8_t *z, int ref, int p, int kind) {
    if (ref < 0) return;
    int lim = E_EP(z)[E_NC(z) - 1] + 5;
    if (ref >= lim || p < 0 || p >= lim || ref == p) return;
    int16_t *rec = (int16_t *)E_BUF(z);
    int32_t root = ref;
    if (ip_depends(z, ref, p, 100)) rec[6 * p + 3] |= 1;
    else if (rec[6 * p] == -1) {
        int32_t nx = rec[6 * ref];
        while (nx != -1 && E_OOX(z)[root] == E_OOX(z)[nx]) { root = nx; nx = rec[6 * nx]; }
        rec[6 * p] = (int16_t)root; rec[6 * p + 1] = -1;
    }
    if (kind != 1) return;
    if (rec[6 * root + 2] != -1 || rec[6 * p + 2] == root) return;
    int c = rec[6 * root];
    if (c != -1 && rec[6 * c + 2] == root) { rec[6 * p + 3] |= 1; return; }
    rec[6 * root + 2] = (int16_t)p;
}

/* ALIGNPTS: both indices are validated in CE1 (DWrite quirk); p1 moves in CE0 */
static const uint8_t *MS op_ALIGNPTS(void *g, const uint8_t *ip, int op) {
    (void)op; NEED(2);
    uint8_t *z1 = L_CE1(g), *z0 = L_CE0(g);
    int32_t p2 = POP(), p1 = POP();
    if (!pt_ok(g, z1, p2) || !pt_ok(g, z1, p1)) return fail(g, E_POINT);
    int32_t dx = E_X(z1)[p2] - E_X(z0)[p1], dy = E_Y(z1)[p2] - E_Y(z0)[p1], d;
    if (L_PROJFN(g) == FN_PROJ_X) d = dx;
    else if (L_PROJFN(g) == FN_PROJ_Y) d = dy;
    else d = call_proj(g, L_PROJFN(g), dx, dy);
    int32_t h = d >> 1;
    move_pt(g, z0, p1, h);
    move_pt(g, z1, p2, h - d);
    return ip;
}

static const uint8_t *MS op_ALIGNRP(void *g, const uint8_t *ip, int op) {
    (void)op;
    uint8_t *G = L_GGS(g), *z0 = L_CE0(g), *z1 = L_CE1(g);
    int32_t rp0 = L_RP0(g);
    if (!pt_ok(g, z0, rp0)) return fail(g, E_POINT);
    int32_t rx = E_X(z0)[rp0], ry = E_Y(z0)[rp0];
    if (L_LOOP(g) + 1 > depth(g)) return fail(g, E_UNDERFLOW);
    while (L_LOOP(g) >= 0) {
        int32_t p = POP();
        if (!pt_ok(g, z1, p)) return fail(g, E_POINT);
        if (z1 != L_ELEM(g) && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2)) {
            int16_t ce = L_CE(g), d0 = L_D0(g);
            if (ce == -1 || d0 == -1 || !oox_between(z1, ce, p, d0)) ip_link(z1, rp0, p, 3);
            else ip_record(z1, ce, p, d0);
        }
        int32_t d = call_proj(g, L_PROJFN(g), E_X(z1)[p] - rx, E_Y(z1)[p] - ry);
        move_pt(g, z1, p, -d);
        L_LOOP(g)--;
    }
    L_LOOP(g) = 0;
    return ip;
}

/* ---- DELTAP1-3 / DELTAC1-3 ------------------------------------- */
#define L_CVTADJ(g) FLD(void *, g, 0x98)
typedef int32_t (MS *cvtscale_fn0)(void *g);
static const uint8_t *delta_core(void *g, const uint8_t *ip, int cvt, int base, int shift) {
    uint8_t *G = L_GGS(g);
    NEED(1);
    int32_t n2 = POP() * 2;
    if (n2 < 0 || n2 > depth(g)) return fail(g, E_UNDERFLOW);
    L_SP(g) -= n2;
    int32_t *a = L_SP(g);
    int32_t ppem = G_PPEM(G);
    if (!G_SAMESCALE(G)) {
        int64_t t = (int64_t)cvt_scale(g) * ppem;
        t = (t + 0x8000 + (t >> 63)) >> 16;
        ppem = t > 0x7fffffff ? 0x7fffffff : t < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)t;
    }
    uint32_t rel = (uint32_t)(ppem - (int16_t)base);
    if (rel > 15) return ip;
    int32_t target = (int32_t)(rel << 4);
    int32_t lo = 0, step = (n2 >> 1) & ~1;
    while (step > 2) {
        int32_t m = lo + step;
        if ((a[m] & ~0xf) < target) lo = m;
        step = (step >> 1) & ~1;
    }
    for (int32_t i = lo; i < n2; i += 2) {
        int32_t v = a[i];
        if ((v & ~0xf) > target) break;
        if ((v & ~0xf) != target) continue;
        int32_t mag = v & 0xf;
        int32_t d = ((mag - (mag < 8 ? 8 : 7)) << 6) >> shift;
        int32_t t = a[i + 1];
        uint8_t *z = L_CE0(g);
        if (!cvt) {
            if (!pt_ok(g, z, t)) return fail(g, E_POINT);
            unsigned ct = G_CTFLAGS(G);
            if ((ct & 1) && !(G_INSTCTL(G) & 4)) {
                int ok;
                if (!(ct & 4))
                    ok = L_PVY(g) == 0x4000 && L_PVX(g) == 0 &&
                         (FLD(uint8_t, G, 0x171) || ((E_F(z)[t] & 2) && !(G_CTRUN(G) & 2)));
                else
                    ok = L_PVX(g) == 0x4000 && L_PVY(g) == 0 &&
                         (FLD(uint8_t, G, 0x171) || ((E_F(z)[t] & 1) && !(G_CTRUN(G) & 1)));
                if (!ok) continue;
            }
            move_pt(g, z, t, d);
        } else {
            if (t >= G_NCVT(G) || t < 0) return fail(g, E_CVTIDX);
            if (L_CVTADJ(g) != TTI_FN(TTI_F_CVTADJ)) abort();
            G_CVT(G)[t] += d;
        }
    }
    return ip;
}
static const uint8_t *MS op_DELTAP(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g);
    int add = op == 0x5d ? 0 : op == 0x71 ? 16 : 32;
    return delta_core(g, ip, 0, (uint16_t)(G_DBASE(G) + add), G_DSHIFT(G));
}
static const uint8_t *MS op_DELTAC(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g);
    int add = op == 0x73 ? 0 : op == 0x74 ? 16 : 32;
    return delta_core(g, ip, 1, (uint16_t)(G_DBASE(G) + add), G_DSHIFT(G));
}

/* ---- IUP[a] --------------------------------------------------------- */
typedef int32_t (MS *fix2_fn)(int32_t, int32_t);
static void iup_span(int32_t *cur, const int32_t *ox, const int32_t *O, int p1, int p2, int start, int end) {
    int lo, hi;
    if (O[p1] < O[p2]) { lo = p1; hi = p2; } else { lo = p2; hi = p1; }
    int32_t Olo = O[lo] < O[hi] ? O[lo] : O[hi];
    int32_t range = O[p1] < O[p2] ? O[p2] - O[p1] : O[p1] - O[p2];
    int32_t curlo = cur[lo], oxlo = ox[lo], dlo = curlo - oxlo;
    if (range == 0) {
        for (int i = p1 + 1 > end ? start : p1 + 1; i != p2; i = i + 1 > end ? start : i + 1) cur[i] += dlo;
        return;
    }
    int32_t oxhi = ox[hi], dhi = cur[hi] - oxhi, crange = cur[hi] - curlo;
    if (range < 0x8000 && crange < 0x8000) {
        int32_t half = range >> 1;
        for (int i = p1 + 1 > end ? start : p1 + 1; i != p2; i = i + 1 > end ? start : i + 1) {
            int32_t o = ox[i];
            if (o <= oxlo) cur[i] = o < oxhi ? o + dlo : o + dhi;
            else if (o >= oxhi) cur[i] = o + dhi;
            else cur[i] = curlo + ((O[i] - Olo) * crange + half) / range;
        }
    } else {
        int32_t ratio = fixdiv(crange, range);
        int32_t (*fm)(int32_t, int32_t) = fixmul;
        for (int i = p1 + 1 > end ? start : p1 + 1; i != p2; i = i + 1 > end ? start : i + 1) {
            int32_t o = ox[i];
            if (o <= oxlo) cur[i] = o + dlo;
            else if (o >= oxhi) cur[i] = o + dhi;
            else cur[i] = fm(O[i] - Olo, ratio) + curlo;
        }
    }
}

static const uint8_t *MS op_IUP(void *g, const uint8_t *ip, int op) {
    uint8_t *G = L_GGS(g), *z = L_CE2(g);
    unsigned pt = G_PGMTYPE(G);
    if (pt != 2 && !(pt == 0 && z == L_ELEM(g))) return fail(g, E_TWILIGHTONLY);
    if (z != L_ELEM(g) && pt == 2 && (G_CTFLAGS(G) & 3) == 3 &&
        (G_CTFLAGS(G) & 4 ? 4 : 0) != (op & 1) && !FLD(uint8_t, z, 0x60))
        ipr_finalize(g, z);
    int x = op & 1;
    uint8_t bit = x ? 1 : 2;
    int32_t *cur = x ? E_X(z) : E_Y(z), *ox = x ? E_OX(z) : E_OY(z);
    int32_t *O = G_NOOO(G) ? ox : (x ? E_OOX(z) : E_OOY(z));
    uint8_t *f = E_F(z);
    for (int c = 0; c < E_NC(z); c++) {
        int start = E_SP(z)[c], end = E_EP(z)[c];
        if (!pt_ok(g, z, start) || !pt_ok(g, z, end)) return fail(g, E_POINT);
        int first = start;
        while (first <= end && !(f[first] & bit)) first++;
        if (first > end) continue;
        int p1 = first;
        for (;;) {
            int i = p1 + 1 > end ? start : p1 + 1;
            if (f[i] & bit) {
                if (i == first) break;
                p1 = i;
                continue;
            }
            int p2 = i;
            while (!(f[p2] & bit)) p2 = p2 + 1 > end ? start : p2 + 1;
            iup_span(cur, ox, O, p1, p2, start, end);
            p1 = p2;
            if (p1 == first) break;
        }
    }
    G_CTRUN(G) |= (uint16_t)(x ? 1 : 2);
    return ip;
}

/* ---- MSIRP[a] -------------------------------------------------------------------- */
static int contour_of(uint8_t *z, int p) {
    for (int c = 0; c < E_NC(z); c++) if (p <= E_EP(z)[c]) return c;
    return -1;
}
/* classify a link between neighbouring points a, b of one contour */
static int link_kind(uint8_t *z, int a, int b, int def) {
    int ca = contour_of(z, a);
    if (ca < 0) return 0;
    int cb = contour_of(z, b);
    if (cb < 0) return 0;
    if (ca != cb) return def;
    int sp = E_SP(z)[ca], ep = E_EP(z)[ca];
    int an = a == ep ? sp : a + 1, ap = a == sp ? ep : a - 1;
    if (b != an && b != ap) return def;
    const int32_t *X = E_OOX(z), *Y = E_OOY(z);
    int32_t ax = X[a], ay = Y[a];
    int f1 = (ax - X[ap]) * (Y[an] - ay) < (ay - Y[ap]) * (X[an] - ax);
    int bp = b == sp ? ep : b - 1, bn = b == ep ? sp : b + 1;
    int32_t bx = X[b], by = Y[b];
    int f2 = (bx - X[bp]) * (Y[bn] - by) < (by - Y[bp]) * (X[bn] - bx);
    if (f1 != f2) return 0;
    int32_t dx = bx - ax, dy = by - ay;
    dx = dx < 0 ? -dx : dx; dy = dy < 0 ? -dy : dy;
    if (2 * dx < dy) return 0;
    uint8_t orient = FLD(uint8_t *, z, 0x58)[ca];
    return ((~orient & 1) ^ f1) + 1;
}

static const uint8_t *MS op_MSIRP(void *g, const uint8_t *ip, int op) {
    NEED(2);
    uint8_t *G = L_GGS(g), *z0 = L_CE0(g), *z1 = L_CE1(g), *tw = L_ELEM(g);
    int32_t rp0 = L_RP0(g);
    int32_t d = POP(), p = POP();
    if (!pt_ok(g, z0, rp0) || !pt_ok(g, z1, p)) return fail(g, E_POINT);
    if (z1 != tw && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2))
        ip_link(z1, rp0, p, link_kind(z1, rp0, p, 1));
    if (z1 == tw) {
        E_OX(z1)[p] = E_OX(z0)[rp0] + (int32_t)(((((int64_t)L_PVX(g) * d) >> 13) + 1) >> 1);
        E_OY(z1)[p] = E_OY(z0)[rp0] + (int32_t)(((((int64_t)L_PVY(g) * d) >> 13) + 1) >> 1);
        E_X(z1)[p] = E_OX(z1)[p]; E_Y(z1)[p] = E_OY(z1)[p];
    }
    if (!(G_INSTCTL(G) & 4) && L_COMPAT(g)) {
        int32_t o = oproject(g, E_OX(z1)[p] - E_OX(z0)[rp0], E_OY(z1)[p] - E_OY(z0)[rp0]);
        if (o) {
            int32_t diff = (d - o) << 4, ci = G_CVTCI(G);
            if (diff > ci || diff < -ci) d = o;
        }
    }
    int32_t c = call_proj(g, L_PROJFN(g), E_X(z1)[p] - E_X(z0)[rp0], E_Y(z1)[p] - E_Y(z0)[rp0]);
    move_pt(g, z1, p, d - c);
    L_RP1(g) = rp0; L_RP2(g) = p;
    if (op & 1) L_RP0(g) = p;
    return ip;
}

static int32_t single_width(void *g, int32_t d);
/* ---- MDRP[abcde] ------------------------------------------------------------------ */
typedef int32_t (MS *sw_fn)(void *g, int32_t d);
/* original distance rp0(CE0) -> p(CE1), as MD[1] but with these zone roles */
static int32_t orig_dist(void *g, uint8_t *z0, int32_t a, uint8_t *z1, int32_t b) {
    uint8_t *G = L_GGS(g), *tw = L_ELEM(g);
    if (z0 == tw || z1 == tw || G_NOOO(G))
        return oproject(g, E_OX(z1)[b] - E_OX(z0)[a], E_OY(z1)[b] - E_OY(z0)[a]);
    if (G_SAMESCALE(G))
        return call_scale(G_SCALEFN(G), G + 0x150, oproject(g, E_OOX(z1)[b] - E_OOX(z0)[a], E_OOY(z1)[b] - E_OOY(z0)[a]));
    int32_t ys = call_scale(FLD(void *, G, 0xe0), G + 0x140, E_OOY(z1)[b] - E_OOY(z0)[a]);
    int32_t xs = call_scale(FLD(void *, G, 0xd8), G + 0x130, E_OOX(z1)[b] - E_OOX(z0)[a]);
    return oproject(g, xs, ys);
}
static void compat_link(void *g, uint8_t *z1, int32_t rp0, int32_t p) {
    int16_t ce = L_CE(g), d0 = L_D0(g);
    if (ce == -1 || d0 == -1 || !oox_between(z1, ce, p, d0)) ip_link(z1, rp0, p, 3);
    else ip_record(z1, ce, p, d0);
}

static const uint8_t *MS op_MDRP(void *g, const uint8_t *ip, int op) {
    NEED(1);
    uint8_t *G = L_GGS(g), *z0 = L_CE0(g), *z1 = L_CE1(g);
    int32_t rp0 = L_RP0(g), p = POP();
    if (!pt_ok(g, z0, rp0) || !pt_ok(g, z1, p)) return fail(g, E_POINT);
    if (z1 != L_ELEM(g) && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2)) compat_link(g, z1, rp0, p);
    int32_t d = orig_dist(g, z0, rp0, z1, p);
    if (G_SWCI(G)) d = single_width(g, d);
    int32_t comp = G_ENGINE(G, op & 3), r;
    r = (op & 4) ? do_round(g, d, comp) : nround(d, comp);
    if (op & 8) {
        int32_t md = G_MINDIST(G);
        if (L_COMPAT(g)) md = md / 2;
        if (d >= 0) { if (r < md) r = md; }
        else { md = -md; if (r > md) r = md; }
    }
    int32_t c = call_proj(g, L_PROJFN(g), E_X(z1)[p] - E_X(z0)[rp0], E_Y(z1)[p] - E_Y(z0)[rp0]);
    move_pt(g, z1, p, r - c);
    L_RP1(g) = rp0; L_RP2(g) = p;
    if (op & 0x10) L_RP0(g) = p;
    return ip;
}

/* ---- MIRP[abcde] ------------------------------------------------------------------ */
/* snap to the single width when within the single-width cut-in */
static int32_t single_width(void *g, int32_t d) {
    uint8_t *G = L_GGS(g);
    if (FLD(void *, g, 0x90) != TTI_FN(TTI_F_GETSW)) abort();
    int32_t sw = G_SW(G);
    if (d >= 0) {
        int32_t a = d - sw; if (a < 0) a = sw - d;
        return a < G_SWCI(G) ? sw : d;
    }
    int32_t e = -d, a = e - sw; if (a < 0) a = sw - e;
    return -(a < G_SWCI(G) ? sw : e);
}
/* compat "no round": half the engine compensation */
static int32_t nround_half(int32_t v, int32_t comp) { return nround(v, comp / 2); }
static int cutin_fail(int32_t cvt, int32_t orig, int32_t ci, int sh) {
    int32_t d = (cvt - orig) << sh;
    return d > ci || d < -ci;
}
static int32_t rtg_axis(int32_t v, int q) {
    /* q = 0x20 (grid) or 2 (1/16 px) */
    int32_t m = q == 2 ? ~3 : -0x40;
    return v >= 0 ? (v + q) & m : -((q - v) & m);
}
static int32_t min_dist(void *g, int32_t r, int32_t orig) {
    int32_t md = G_MINDIST(L_GGS(g));
    if (L_COMPAT(g)) md = md / 2;
    if (orig >= 0) return r < md ? md : r;
    md = -md;
    return r > md ? md : r;
}

static const uint8_t *MS op_MIRP(void *g, const uint8_t *ip, int op) {
    NEED(2);
    uint8_t *G = L_GGS(g), *z0 = L_CE0(g), *z1 = L_CE1(g), *tw = L_ELEM(g);
    int32_t ci = POP();
    if (ci >= G_NCVT(G) || ci < 0) return fail(g, E_CVTIDX);
    int32_t p = POP(), rp0 = L_RP0(g);
    if (!pt_ok(g, z1, p) || !pt_ok(g, z0, rp0)) return fail(g, E_POINT);
    L_RP1(g) = rp0; L_RP2(g) = p;
    if (z1 != tw && G_PGMTYPE(G) == 2 && L_COMPAT(g) && (G_CTFLAGS(G) & 2))
        ip_link(z1, rp0, p, link_kind(z1, rp0, p, op & 3));
    int ic4 = G_INSTCTL(G) & 4, cc = L_COMPAT(g);
    int32_t cut = G_CVTCI(G);
    if (L_CACHE(g)) {
        int x = L_CACHE(g) == 1;
        int32_t cvt = G_CVT(G)[ci];
        int32_t orig = x ? E_OX(z1)[p] - E_OX(z0)[rp0] : E_OY(z1)[p] - E_OY(z0)[rp0];
        if ((orig ^ cvt) < 0 && G_AUTOFLIP(G)) cvt = -cvt;
        if (cc) {
            if (!ic4 && cutin_fail(cvt, orig, cut, 4)) cvt = orig;
            if (op & 4) {
                if (ic4 && cutin_fail(cvt, orig, cut, 4)) cvt = orig;
                cvt = rtg_axis(cvt, 2);
            }
        } else if (op & 4) {
            if (cutin_fail(cvt, orig, cut, 0)) cvt = orig;
            cvt = rtg_axis(cvt, 0x20);
        }
        if (op & 8) cvt = min_dist(g, cvt, orig);
        if (x) { E_X(z1)[p] = E_X(z0)[rp0] + cvt; E_F(z1)[p] |= 1; }
        else   { E_Y(z1)[p] = E_Y(z0)[rp0] + cvt; E_F(z1)[p] |= 2; }
    } else {
        int32_t cvt = getcvt(g, ci);
        if (G_SWCI(G)) cvt = single_width(g, cvt);
        if (z1 == tw) {
            E_OX(z1)[p] = E_OX(z0)[rp0] + (int32_t)(((((int64_t)L_PVX(g) * cvt) >> 13) + 1) >> 1);
            E_X(z1)[p] = E_OX(z1)[p];
            E_OY(z1)[p] = E_OY(z0)[rp0] + (int32_t)(((((int64_t)L_PVY(g) * cvt) >> 13) + 1) >> 1);
            E_Y(z1)[p] = E_OY(z1)[p];
        }
        int32_t odx = E_OX(z1)[p] - E_OX(z0)[rp0], ody = E_OY(z1)[p] - E_OY(z0)[rp0], orig;
        if (L_OPROJFN(g) == FN_PROJ_X) orig = odx;
        else if (L_OPROJFN(g) == FN_PROJ_Y) orig = ody;
        else orig = oproject(g, odx, ody);
        if ((orig ^ cvt) < 0 && G_AUTOFLIP(G)) cvt = -cvt;
        int32_t comp = G_ENGINE(G, op & 3), r;
        if (cc) {
            if (!ic4 && cutin_fail(cvt, orig, cut, 4)) cvt = orig;
            if (op & 4) {
                if (ic4 && cutin_fail(cvt, orig, cut, 4)) cvt = orig;
                r = do_round(g, cvt, comp);
            } else r = nround_half(cvt, comp);
        } else if (op & 4) {
            if (cutin_fail(cvt, orig, cut, 0)) cvt = orig;
            r = do_round(g, cvt, comp);
        } else r = nround(cvt, comp);
        if (op & 8) r = min_dist(g, r, orig);
        int32_t cdx = E_X(z1)[p] - E_X(z0)[rp0], cdy = E_Y(z1)[p] - E_Y(z0)[rp0], cur;
        if (L_PROJFN(g) == FN_PROJ_X) cur = cdx;
        else if (L_PROJFN(g) == FN_PROJ_Y) cur = cdy;
        else cur = call_proj(g, L_PROJFN(g), cdx, cdy);
        move_pt(g, z1, p, r - cur);
    }
    if (op & 0x10) L_RP0(g) = p;
    return ip;
}

/* ---- ISECT ---------------------------------------------------------- */
#define isect_div(num, den) rdiv((den), (num))
/* 26.6 multiply */
static int32_t mul26(int32_t a, int32_t b) {
    if (a <= 0xb504 && b <= 0xb504 && a >= -0xb504 && b >= -0xb504) return (a * b + 0x20) >> 6;
    int neg = (a < 0) ^ (b < 0);
    uint64_t ua = a < 0 ? -(uint32_t)a : (uint32_t)a, ub = b < 0 ? -(uint32_t)b : (uint32_t)b;
    uint32_t r = (uint32_t)((ua * ub + 0x20) >> 6);
    return (int32_t)(neg ? -r : r);
}
/* record p as lying between i0 and i1 */
static void ip_pair(uint8_t *z, int i0, int i1, int p) {
    if (i0 < 0) return;
    int lim = E_EP(z)[E_NC(z) - 1] + 5;
    if (i0 >= lim || i1 < 0 || i1 >= lim || p < 0 || p >= lim) return;
    if (i0 == p || i1 == p || i0 == i1) return;
    int16_t *rec = (int16_t *)E_BUF(z);
    if (ip_depends(z, i0, p, 100) || ip_depends(z, i1, p, 100)) { rec[6 * p + 3] |= 1; return; }
    if (rec[6 * p] == -1 && rec[6 * p + 1] == -1) { rec[6 * p] = (int16_t)i0; rec[6 * p + 1] = (int16_t)i1; }
}

static const uint8_t *MS op_ISECT(void *g, const uint8_t *ip, int op) {
    (void)op;
    if (depth(g) < 5) return fail(g, 0x1110);
    uint8_t *G = L_GGS(g), *z0 = L_CE0(g), *z1 = L_CE1(g), *z2 = L_CE2(g), *tw = L_ELEM(g);
    int32_t *sp = L_SP(g);
    int32_t b1 = sp[-1], b0 = sp[-2], a1 = sp[-3], a0 = sp[-4], p = sp[-5];
    if (!pt_ok(g, z0, b1) || !pt_ok(g, z0, b0)) return fail(g, E_POINT);
    int rec = G_PGMTYPE(G) == 2 && (G_CTFLAGS(G) & 2);
    int32_t r0 = 0, r1 = 0;
    int32_t bx0 = E_X(z0)[b0], by0 = E_Y(z0)[b0], dbx = E_X(z0)[b1] - bx0, dby = E_Y(z0)[b1] - by0;
    if (rec) { r1 = b1; r0 = b0; }
    if (!pt_ok(g, z1, a1) || !pt_ok(g, z1, a0)) return fail(g, E_POINT);
    int32_t ax0 = E_X(z1)[a0], ay0 = E_Y(z1)[a0], dax = E_X(z1)[a1] - ax0, day = E_Y(z1)[a1] - ay0;
    if (rec) {
        int32_t u = mul26(dax, dby), v = mul26(day, dbx);
        if (u < 0) u = -u;
        if (v < 0) v = -v;
        if (v > u) { r1 = a1; r0 = a0; }
    }
    if (!pt_ok(g, z2, p)) return fail(g, E_POINT);
    L_SP(g) = sp - 5;
    if (z2 != tw && rec) ip_pair(z2, r0, r1, p);
    E_F(z2)[p] |= 3;
    int32_t *X = E_X(z2), *Y = E_Y(z2);
    int32_t num, den;
    if (dby == 0) {
        if (dax == 0) { X[p] = ax0; Y[p] = by0; return ip; }
        num = ay0 - by0; den = -day;
    } else if (dbx == 0) {
        if (day == 0) { X[p] = bx0; Y[p] = ay0; return ip; }
        num = ax0 - bx0; den = -dax;
    } else {
        int32_t ab = dbx < 0 ? -dbx : dbx, aby = dby < 0 ? -dby : dby;
        if (ab < aby) {
            num = bx0 - ax0 + isect_div((int64_t)(ay0 - by0) * dbx, dby);
            den = dax - isect_div((int64_t)day * dbx, dby);
        } else {
            num = ay0 - by0 - isect_div((int64_t)(ax0 - bx0) * dby, dbx);
            den = isect_div((int64_t)dax * dby, dbx) - day;
        }
    }
    if (den == 0) {   /* parallel: midpoint of the four points' halves */
        X[p] = ((dax >> 1) + bx0 + (dbx >> 1) + ax0) >> 1;
        Y[p] = ((day >> 1) + by0 + (dby >> 1) + ay0) >> 1;
        return ip;
    }
    X[p] = isect_div((int64_t)dax * num, den) + ax0;
    Y[p] = isect_div((int64_t)day * num, den) + ay0;
    return ip;
}

/* ---- table management ------------------------------------------------------------- */
static handler_fn port[256];

static void init_port(void) {
    static int done;
    if (done) return;
    done = 1;
    port[0x10] = op_SRP0; port[0x11] = op_SRP1; port[0x12] = op_SRP2;
    for (int i = 0x13; i <= 0x16; i++) port[i] = op_SZP;
    port[0x17] = op_SLOOP; port[0x1a] = op_SMD; port[0x1d] = op_SCVTCI; port[0x1e] = op_SSWCI;
    port[0x1f] = op_SSW; port[0x20] = op_DUP; port[0x21] = op_POP; port[0x22] = op_CLEAR;
    port[0x23] = op_SWAP; port[0x24] = op_DEPTH; port[0x25] = op_CINDEX; port[0x26] = op_MINDEX;
    port[0x40] = op_NPUSHB; port[0x41] = op_NPUSHW;
    port[0x50] = op_LT; port[0x51] = op_LTEQ; port[0x52] = op_GT; port[0x53] = op_GTEQ;
    port[0x54] = op_EQ; port[0x55] = op_NEQ; port[0x56] = op_ODD; port[0x57] = op_EVEN;
    port[0x5a] = op_AND; port[0x5b] = op_OR; port[0x5c] = op_NOT;
    port[0x5e] = op_SDB; port[0x5f] = op_SDS;
    port[0x60] = op_ADD; port[0x61] = op_SUB; port[0x62] = op_DIV; port[0x63] = op_MUL;
    port[0x64] = op_ABS; port[0x65] = op_NEG; port[0x66] = op_FLOOR; port[0x67] = op_CEILING;
    for (int i = 0x68; i <= 0x6b; i++) port[i] = op_ROUND;
    for (int i = 0x6c; i <= 0x6f; i++) port[i] = op_NROUND;
    port[0x8a] = op_ROLL; port[0x8b] = op_MAX; port[0x8c] = op_MIN;
    for (int i = 0xb0; i <= 0xb7; i++) port[i] = op_PUSHB;
    for (int i = 0xb8; i <= 0xbf; i++) port[i] = op_PUSHW;
    init_lentab();
    port[0x1b] = op_ELSE; port[0x1c] = op_JMPR; port[0x2a] = op_LOOPCALL; port[0x2b] = op_CALL;
    port[0x2c] = op_FDEF; port[0x2d] = op_ENDF; port[0x42] = op_WS; port[0x43] = op_RS;
    port[0x44] = op_WCVTP; port[0x45] = op_RCVT; port[0x4b] = op_MPPEM; port[0x4c] = op_MPS;
    port[0x58] = op_IF; port[0x59] = op_EIF; port[0x70] = op_WCVTF; port[0x78] = op_JROT;
    port[0x79] = op_JROF; port[0x7b] = op_ENDF; port[0x85] = op_SCANCTRL; port[0x88] = op_GETINFO;
    port[0x89] = op_IDEF; port[0x8d] = op_SCANTYPE; port[0x8e] = op_INSTCTRL;
    port[0x18] = op_RTG; port[0x19] = op_RTHG; port[0x3d] = op_RTDG; port[0x7a] = op_ROFF;
    port[0x7c] = op_RUTG; port[0x7d] = op_RDTG; port[0x76] = op_SROUND; port[0x77] = op_S45ROUND;
    port[0x4d] = op_FLIPON; port[0x4e] = op_FLIPOFF; port[0x4f] = op_POPONE; port[0x7f] = op_POPONE;
    port[0x00] = port[0x01] = op_SVTCA; port[0x02] = port[0x03] = op_SPVTCA;
    port[0x04] = port[0x05] = op_SFVTCA;
    port[0x06] = port[0x07] = op_SPVTL; port[0x08] = port[0x09] = op_SFVTL;
    port[0x0a] = op_SPVFS; port[0x0b] = op_SFVFS; port[0x0c] = op_GPV; port[0x0d] = op_GFV;
    port[0x0e] = op_SFVTPV; port[0x2e] = port[0x2f] = op_MDAP; port[0x3e] = port[0x3f] = op_MIAP;
    port[0x39] = op_IP; port[0x38] = op_SHPIX; port[0x32] = port[0x33] = op_SHP;
    port[0x34] = port[0x35] = op_SHC; port[0x36] = port[0x37] = op_SHZ;
    port[0x29] = op_UTP; port[0x80] = op_FLIPPT; port[0x81] = op_FLIPRGON; port[0x82] = op_FLIPRGOFF;
    port[0x46] = port[0x47] = op_GC; port[0x48] = op_SCFS; port[0x49] = port[0x4a] = op_MD;
    port[0x27] = op_ALIGNPTS; port[0x3c] = op_ALIGNRP;
    port[0x5d] = port[0x71] = port[0x72] = op_DELTAP; port[0x73] = port[0x74] = port[0x75] = op_DELTAC;
    port[0x30] = port[0x31] = op_IUP; port[0x3a] = port[0x3b] = op_MSIRP;
    for (int i = 0xc0; i <= 0xdf; i++) { port[i] = op_MDRP; }
    for (int i = 0xe0; i <= 0xff; i++) { port[i] = op_MIRP; }
    port[0x0f] = op_ISECT; port[0x86] = port[0x87] = op_SDPVTL;
    port[0x7e] = op_SANGW; port[0x28] = op_GETADV; port[0x91] = op_GETVAR;
    /* opcodes that are undefined unless an IDEF defines them */
    for (int i = 0x83; i <= 0xaf; i++) if (i != 0x85 && i != 0x86 && i != 0x87 && (i < 0x88 || i > 0x8e) && i != 0x91) port[i] = op_UNDEF;
}

/* ---- program executor ------------------------------------------------
 * Builds the LGS for one program run (fpgm 0, prep 1, glyph 2 at GGS+0x16b) over
 * local copies of the twilight and glyph zone headers, runs the loop, and
 * returns the error code. */
static void ipr_reset(uint8_t *z) {
    int n = E_EP(z)[E_NC(z) - 1] + 5;
    for (int i = 0; i < n; i++) { R_(z, i, 0) = R_(z, i, 1) = R_(z, i, 2) = -1; R_FL(z, i) = 0; R_D(z, i) = 0; }
    z[0x60] = 0;
}
void (*tti_exec_hook)(void *lgs, const uint8_t *start, const uint8_t *end);
void (*tti_exec_post_hook)(void *lgs, const uint8_t *start, const uint8_t *end);
static int tti_execute(const uint8_t *twil, const uint8_t *glyph, const uint8_t *start, const uint8_t *end,
                       uint8_t *G) {
    uint8_t zones[0xe0] __attribute__((aligned(16)));
    uint8_t lgs[0xd8] __attribute__((aligned(16)));
    void *g = lgs;
    memset(lgs, 0, sizeof lgs);
    memcpy(zones, twil, 0x70);
    memcpy(zones + 0x70, glyph, 0x70);
    L_CE0(g) = L_CE1(g) = L_CE2(g) = zones + 0x70;
    L_ELEM(g) = zones;
    L_GGS(g) = G;
    L_SP(g) = G_STACK(G);
    L_PVX(g) = 0x4000; L_FVX(g) = 0x4000; L_DPVX(g) = 0x4000; L_PFPROJ(g) = 0x4000;
    L_MOVEFN(g) = FN_MOVE_X; L_PROJFN(g) = FN_PROJ_X; L_OPROJFN(g) = FN_PROJ_X;
    FLD(int32_t, g, 0xc0) = FLD(int32_t, G, 0x198);
    FLD(int32_t, g, 0xc4) = FLD(int32_t, G, 0x19c);
    FLD(int32_t, g, 0xc8) = FLD(int32_t, G, 0x1a0);
    L_CE(g) = -1; L_D0(g) = -1;
    L_CACHE(g) = FLD(int32_t, G, 0x28) == 0;
    int rt = 0;
    if (G_PGMTYPE(G) != 1) {
        G_CTRUN(G) &= 0xffe4;
        uint16_t ct = G_CTFLAGS(G);
        if ((ct & 1) && !(ct & 4)) {
            L_COMPAT(g) = 1;
            if ((G_INSTCTL(G) & 4) || G_PGMTYPE(G)) rt = 8;
        }
        G_ROUNDFN(G) = round_table()[G_ROUNDST(G) + rt];
        if (G_PPEM(G) <= 1) return 0;
        if (!G_SAMESCALE(G)) {
            L_CACHE(g) = 0;
            L_GETCVT(g) = TTI_FN(TTI_F_GETCVT_STRETCH); FLD(void *, g, 0x90) = TTI_FN(TTI_F_GETSW_STRETCH); L_CVTADJ(g) = TTI_FN(TTI_F_CVTADJ_STRETCH);
        } else {
            L_GETCVT(g) = TTI_FN(TTI_F_GETCVT); FLD(void *, g, 0x90) = TTI_FN(TTI_F_GETSW); L_CVTADJ(g) = TTI_FN(TTI_F_CVTADJ);
        }
        if (G_SWFU(G)) { G_SW(G) = call_scale(G_SCALEFN(G), G + 0x150, G_SWFU(G)); L_CACHE(g) = 0; }
    } else {
        L_GETCVT(g) = TTI_FN(TTI_F_GETCVT); FLD(void *, g, 0x90) = TTI_FN(TTI_F_GETSW); L_CVTADJ(g) = TTI_FN(TTI_F_CVTADJ);
    }
    L_INTERP(g) = TTI_FN(TTI_F_INTERP);
    int ct3 = G_PGMTYPE(G) == 2 && (G_CTFLAGS(G) & 3) == 3;
    if (tti_exec_hook) tti_exec_hook(g, start, end);
    if (ct3) ipr_reset(zones + 0x70);
    tti_run(g, start, end);
    if (ct3 && !zones[0x70 + 0x60]) ipr_finalize(g, zones + 0x70);
    if (tti_exec_post_hook) tti_exec_post_hook(g, start, end);
    FLD(int32_t, G, 0x1a0) = FLD(int32_t, g, 0xc8);
    return L_ERR(g);
}

/* Use the ported dispatch table. */
void tti_standalone(void) {
    init_port();
    run_tab = port;
}

/* program executor entry for the engine */
int tti_execute_c(const uint8_t *twil, const uint8_t *glyph, const uint8_t *start, const uint8_t *end, uint8_t *G) {
    return tti_execute(twil, glyph, start, end, G);
}

/* scale function call (GGS+0xd8/e0/e8 with its parameter block) for the engine */
int32_t tti_scale(void *fn, uint8_t *sp, int32_t v) { return call_scale(fn, sp, v); }

int32_t tti_fixdiv(int32_t a, int32_t b) { return fixdiv(a, b); }
