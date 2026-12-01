/* ttengine.c - standalone DirectWrite-compatible TrueType hinting engine.
 *
 * Does what DirectWrite does around its interpreter: scaling setup
 * (tte_set_size), fpgm once per font, prep lazily at the first glyph of a
 * size, glyph loading and grid fitting (original/phantom points, pp1 grid
 * shift, side-bearing rounding, glyph program), then the overscale multiply
 * and pp1 translation (tte_glyph).
 * State is laid out like DirectWrite's graphics state and zone elements
 * because the interpreter addresses it by offset.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ttengine.h"
#include "ttinterp.h"

#define FLD(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static int16_t sbe16(const uint8_t *p) { return (int16_t)be16(p); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

typedef struct { const uint8_t *p; uint32_t n; } tab;

/* element (fnt_ElementType, 0x70 bytes) */
enum { E_X = 0x00, E_Y = 0x08, E_OX = 0x10, E_OY = 0x18, E_OOX = 0x20, E_OOY = 0x28, E_ONC = 0x30,
       E_SP = 0x38, E_EP = 0x40, E_F = 0x48, E_NC = 0x50, E_ORIENT = 0x58, E_B60 = 0x60, E_BUF = 0x68 };
#define EP32(e, o) FLD(int32_t *, e, o)
#define EP16(e, o) FLD(int16_t *, e, o)
#define EP8(e, o)  FLD(uint8_t *, e, o)

struct tte_font {
    const uint8_t *d; size_t n;
    tab head, maxp, hhea, hmtx, loca, glyf, cvt, fpgm, prep, os2, vhea, vmtx;
    unsigned upem, locfmt, nhm, ng, nvm;
    uint16_t mp[16];                   /* maxp in host order (GGS+0x178) */
    uint8_t G[0x400] __attribute__((aligned(16)));
    int32_t *stack, *storage, *cvtv;
    uint8_t *fdefs, *idefs, *fpgm_c, *prep_c;
    uint8_t tw[0x70] __attribute__((aligned(16)));
    uint8_t gl[0x70] __attribute__((aligned(16)));
    uint8_t *twmem, *glmem;
    int npts;                          /* glyph element capacity (points incl. 8 phantoms) */
    int ncont;
    int fpgm_done, prep_pending;
    int nohint;                        /* glyph-program error: redo the glyph unhinted */
    int xos, yos;
    int32_t *ox_out, *oy_out;
    int16_t *sp_out;
};

/* GGS offsets */
enum { G_STACK = 0x00, G_STKSZ = 0x08, G_STORAGE = 0x10, G_CVT = 0x18, G_PPEM = 0x20, G_PTSZ = 0x22,
       G_DEF = 0x38, G_CUR = 0x78, G_FDEFS = 0xb8, G_IDEFS = 0xc0, G_SCALEX = 0xd8, G_SCALEY = 0xe0,
       G_SCALE = 0xe8, G_PREP = 0xf0, G_PREPLEN = 0xf8, G_FPGM = 0x100, G_FPGMLEN = 0x108,
       G_SPX = 0x130, G_SPY = 0x140, G_SPU = 0x150, G_XSTR = 0x160, G_YSTR = 0x164,
       G_MAXP = 0x178, G_NCVT = 0x180, G_PPEMX = 0x184, G_PPEMY = 0x188, G_NPTS = 0x1b0, G_CT = 0x1c0 };

static int find_tables(tte_font *f, int face) {
    const uint8_t *d = f->d;
    uint32_t off = 0;
    if (f->n < 12) return -1;
    if (be32(d) == 0x74746366) {   /* 'ttcf' */
        if ((uint32_t)face >= be32(d + 8)) return -1;
        off = be32(d + 12 + 4 * face);
    }
    unsigned nt = be16(d + off + 4);
    for (unsigned i = 0; i < nt; i++) {
        const uint8_t *r = d + off + 12 + 16 * i;
        uint32_t to = be32(r + 8), tl = be32(r + 12);
        if ((size_t)to + tl > f->n) continue;
        tab t = { d + to, tl };
        uint32_t tag = be32(r);
        switch (tag) {
        case 0x68656164: f->head = t; break; case 0x6d617870: f->maxp = t; break;
        case 0x68686561: f->hhea = t; break; case 0x686d7478: f->hmtx = t; break;
        case 0x6c6f6361: f->loca = t; break; case 0x676c7966: f->glyf = t; break;
        case 0x63767420: f->cvt = t; break;  case 0x6670676d: f->fpgm = t; break;
        case 0x70726570: f->prep = t; break; case 0x4f532f32: f->os2 = t; break;
        case 0x76686561: f->vhea = t; break; case 0x766d7478: f->vmtx = t; break;
        }
    }
    if (!f->head.p || !f->maxp.p || !f->hhea.p || !f->hmtx.p || !f->loca.p || !f->glyf.p) return -1;
    return 0;
}

static void elem_init(uint8_t *e, uint8_t **mem, int npts, int ncont) {
    size_t sz = (size_t)npts * (6 * 4 + 2) + (size_t)ncont * (2 * 2 + 1) + (size_t)npts * 12 + 64;
    uint8_t *m = calloc(1, sz), *p = m;
    *mem = m;
    for (int k = 0; k < 6; k++) { FLD(int32_t *, e, 8 * k) = (int32_t *)p; p += 4 * (size_t)npts; }
    FLD(uint8_t *, e, E_ONC) = p; p += npts;
    FLD(uint8_t *, e, E_F) = p; p += npts;
    p = (uint8_t *)(((uintptr_t)p + 7) & ~(uintptr_t)7);
    FLD(int16_t *, e, E_SP) = (int16_t *)p; p += 2 * (size_t)ncont;
    FLD(int16_t *, e, E_EP) = (int16_t *)p; p += 2 * (size_t)ncont;   /* IP record buffer follows ep (zone_ok) */
    p = (uint8_t *)(((uintptr_t)p + 7) & ~(uintptr_t)7);
    FLD(uint8_t *, e, E_BUF) = p; p += 12 * (size_t)npts;
    FLD(uint8_t *, e, E_ORIENT) = p;
}

tte_font *tte_open(const uint8_t *data, size_t size, int face_index) {
    tti_standalone();
    tte_font *f = calloc(1, sizeof *f);
    f->d = data; f->n = size;
    if (find_tables(f, face_index) || f->maxp.n < 32) { free(f); return NULL; }
    f->upem = be16(f->head.p + 18);
    f->locfmt = be16(f->head.p + 50);
    f->nhm = be16(f->hhea.p + 34);
    if (f->vhea.p && f->vmtx.p && f->vhea.n >= 36) f->nvm = be16(f->vhea.p + 34);
    for (int i = 0; i < 16; i++) f->mp[i] = be16(f->maxp.p + 2 * i);
    f->ng = f->mp[2];
    uint16_t *mp = f->mp;   /* byte offsets: 6 maxPoints 8 maxContours a maxCompPts c maxCompCont 10 maxTwilight 12 maxStorage 14 maxFDEFs 16 maxIDEFs 18 maxStack */
    unsigned maxpts = mp[3] > mp[5] ? mp[3] : mp[5], maxc = mp[4] > mp[6] ? mp[4] : mp[6];
    f->npts = (int)maxpts + 8 + 64; f->ncont = (int)maxc + 4;
    f->stack = calloc((size_t)mp[12] + 8, 4);
    f->storage = calloc((size_t)mp[9] + 1, 4);
    unsigned ncvt = f->cvt.n / 2;
    f->cvtv = calloc((ncvt > 256 ? ncvt : 256) + 1, 4);
    f->fdefs = calloc((size_t)mp[10] + 1, 8);
    f->idefs = calloc((size_t)mp[11] + 1, 8);
    f->fpgm_c = malloc(f->fpgm.n + 1); memcpy(f->fpgm_c, f->fpgm.p ? f->fpgm.p : (const uint8_t *)"", f->fpgm.n);
    f->prep_c = malloc(f->prep.n + 1); memcpy(f->prep_c, f->prep.p ? f->prep.p : (const uint8_t *)"", f->prep.n);
    elem_init(f->tw, &f->twmem, mp[8] + 8, 4);
    elem_init(f->gl, &f->glmem, f->npts, f->ncont);
    f->ox_out = calloc(f->npts, 4); f->oy_out = calloc(f->npts, 4); f->sp_out = calloc(f->ncont, 2);

    uint8_t *G = f->G;
    FLD(int32_t *, G, G_STACK) = f->stack;
    FLD(uint16_t, G, G_STKSZ) = mp[12] ? mp[12] : 1;   /* DWrite: maxStackElements 0 -> 1 (Noto prep: PUSHW SCANCTRL PUSHB SCANTYPE) */
    FLD(int32_t *, G, G_STORAGE) = f->storage;
    FLD(int32_t *, G, G_CVT) = f->cvtv;
    FLD(uint8_t *, G, G_FDEFS) = f->fdefs;
    FLD(uint8_t *, G, G_IDEFS) = f->idefs;
    FLD(uint8_t *, G, G_PREP) = f->prep.n ? f->prep_c : NULL; FLD(uint32_t, G, G_PREPLEN) = f->prep.n;
    FLD(uint8_t *, G, G_FPGM) = f->fpgm.n ? f->fpgm_c : NULL; FLD(uint32_t, G, G_FPGMLEN) = f->fpgm.n;
    FLD(uint16_t *, G, G_MAXP) = f->mp;
    FLD(uint16_t, G, G_NCVT) = (uint16_t)ncvt;
    FLD(uint32_t, G, G_NPTS) = maxpts + 4;
    FLD(uint8_t, G, 0x171) = 0;
    FLD(uint16_t, G, 0x195) = 1;               /* 195 = 1, 196 = 0 */
    FLD(int32_t, G, 0x198) = 10000; FLD(int32_t, G, 0x19c) = 100; FLD(int32_t, G, 0x1a0) = 10000000;
    FLD(uint8_t, G, 0x1be) = 1; FLD(uint8_t, G, 0x1bf) = 1;
    /* twilight header */
    EP16(f->tw, E_SP)[0] = 0; EP16(f->tw, E_EP)[0] = (int16_t)(mp[8] - 1); FLD(int16_t, f->tw, E_NC) = 1;
    return f;
}

void tte_close(tte_font *f) {
    if (!f) return;
    free(f->stack); free(f->storage); free(f->cvtv); free(f->fdefs); free(f->idefs);
    free(f->fpgm_c); free(f->prep_c); free(f->twmem); free(f->glmem); free(f->ox_out); free(f->oy_out); free(f->sp_out);
    free(f);
}
int tte_glyph_count(const tte_font *f) { return (int)f->ng; }
uint8_t *tte_ggs(tte_font *f) { return f->G; }
uint8_t *tte_glyph_element(tte_font *f) { return f->gl; }

/* ---- scaling (axis-aligned case) ---- */
static int32_t clamp64(int64_t v) { return v > 0x7fffffff ? 0x7fffffff : v < -0x7fffffffLL - 1 ? (int32_t)0x80000000 : (int32_t)v; }
static int64_t rdiv64(int64_t num, int64_t den) {   /* (num +- den/2) / den, sign-matched, truncating */
    int64_t h = den / 2;
    if ((num < 0) == (den < 0)) num += h; else num -= h;
    return num / den;
}
/* one axis: params {scale16.16, round, mult, shift} at G+o, function tag at G+fo */
static void init_axis(uint8_t *G, int o, int fo, int32_t ppem16, int32_t upem16) {
    int32_t e = ppem16, r = upem16;
    uint32_t a = (uint32_t)(e | r);
    int tz = 0;
    while (!(a & 1)) { a >>= 1; tz++; }
    if (tz - 1 > 0) { e >>= tz - 1; r >>= tz - 1; }
    int32_t m = e << 6;
    if (e >= 0x2000000) { m = e; r >>= 6; }
    FLD(int32_t, G, o) = r ? clamp64(rdiv64((int64_t)m << 16, r)) : 0x7fffffff;
    if (m > 0x7fff) { FLD(void *, G, fo) = TTI_FN(TTI_F_SCALE_FIXMUL); return; }
    FLD(int32_t, G, o + 8) = m;
    FLD(int32_t, G, o + 4) = r;
    if (r && !(r & (r - 1))) {
        int s = 0; while (!((r >> s) & 1)) s++;
        FLD(int32_t, G, o + 0xc) = s;
        FLD(void *, G, fo) = TTI_FN(TTI_F_SCALE_SHIFT);
    } else {
        FLD(void *, G, fo) = TTI_FN(TTI_F_SCALE_DIV);
    }
}

int tte_set_size(tte_font *f, int32_t ppem16, unsigned ptsize, unsigned ctflags, int xos, int yos) {
    uint8_t *G = f->G;
    int32_t upem16 = (int32_t)(f->upem << 16);
    f->xos = xos; f->yos = yos;
    FLD(int32_t, G, G_PPEMX) = ppem16; FLD(int32_t, G, G_PPEMY) = ppem16;
    FLD(int32_t, G, 0x18c) = ppem16; FLD(int32_t, G, 0x190) = ppem16;
    init_axis(G, G_SPX, G_SCALEX, ppem16, upem16);
    init_axis(G, G_SPY, G_SCALEY, ppem16, upem16);
    /* x >= y: uniform = x */
    FLD(void *, G, G_SCALE) = FLD(void *, G, G_SCALEX);
    memcpy(G + G_SPU, G + G_SPX, 16);
    FLD(int32_t, G, G_XSTR) = 0x10000;
    FLD(int32_t, G, G_YSTR) = clamp64(rdiv64((int64_t)ppem16 << 16, ppem16));
    FLD(uint8_t, G, 0x170) = 1;
    FLD(uint16_t, G, G_PPEM) = (uint16_t)((ppem16 + 0x8000) >> 16);
    FLD(uint16_t, G, G_PTSZ) = (uint16_t)ptsize;
    FLD(uint8_t, G, 0x168) = 1; FLD(uint8_t, G, 0x169) = 0;
    FLD(uint16_t, G, G_CT) = (uint16_t)ctflags;
    FLD(uint8_t, G, 0x194) = 0;
    memset(f->storage, 0, 4 * (size_t)f->mp[9]);
    if (!f->fpgm_done) {   /* font program, once */
        f->fpgm_done = 1;
        FLD(int32_t, G, 0x1a0) = 10000000;
        memset(G + 0x24, 0, 16);
        FLD(uint16_t, G, 0x1c2) = 0; FLD(uint16_t, G, 0x1c4) = 0;
        FLD(void *, G, G_CUR + 0x18) = TTI_FN(TTI_F_RTG);
        FLD(int32_t, G, 0x16c) = 0;
        FLD(uint16_t, G, 0x16a) = 0x101;
        FLD(uint16_t, G, G_CUR + 0x20) = 3;
        for (unsigned i = 0; i < f->mp[10]; i++) FLD(uint16_t, f->fdefs, 8 * i + 6) = 2;
        if (f->fpgm.n) {
            int e = tti_execute_c(f->tw, f->gl, f->fpgm_c, f->fpgm_c + f->fpgm.n, G);
            if (e) return e;
        }
    }
    f->prep_pending = 1;
    return 0;
}

/* prep program */
static int run_prep(tte_font *f) {
    uint8_t *G = f->G;
    f->prep_pending = 0;
    FLD(int32_t, G, 0x1a0) = 10000000;
    FLD(void *, G, G_DEF + 0x18) = TTI_FN(TTI_F_RTG);
    FLD(uint16_t, G, G_DEF + 0x20) = 3;
    FLD(int32_t, G, G_DEF + 0x14) = 0x40;
    FLD(int32_t, G, G_DEF + 0x0) = 0x44; FLD(int32_t, G, G_DEF + 0x4) = 0;
    FLD(int32_t, G, G_DEF + 0x34) = 0x80;
    FLD(uint8_t, G, G_DEF + 0x38) = 1;
    FLD(int32_t, G, G_DEF + 0x30) = 0x30009;
    FLD(int32_t, G, G_DEF + 0xc) = FLD(uint8_t, G, 0x1bf) ? 0x120 : 0;
    FLD(int32_t, G, G_DEF + 0x10) = 0;
    FLD(int32_t, G, 0x28) = 0; FLD(int32_t, G, 0x2c) = 0; FLD(int32_t, G, 0x30) = 0; FLD(int32_t, G, 0x24) = 0;
    /* scale */
    unsigned n = f->cvt.n / 2;
    for (unsigned i = 0; i < n; i++) f->cvtv[i] = sbe16(f->cvt.p + 2 * i);
    for (unsigned i = n; i < 256; i++) f->cvtv[i] = 0;
    {
        extern int32_t tti_scale(void *fn, uint8_t *sp, int32_t v);
        void *fn = FLD(void *, G, G_SCALE);
        for (unsigned i = 0; i < FLD(uint16_t, G, G_NCVT); i++) f->cvtv[i] = tti_scale(fn, G + G_SPU, f->cvtv[i]);
    }
    unsigned tn = f->mp[8];
    for (int k = 0; k < 6; k++) memset(FLD(int32_t *, f->tw, 8 * k), 0, 4 * (size_t)tn);
    memset(EP8(f->tw, E_ONC), 0, tn); memset(EP8(f->tw, E_F), 0, tn);
    EP16(f->tw, E_SP)[0] = 0; EP16(f->tw, E_EP)[0] = (int16_t)(tn - 1); FLD(int16_t, f->tw, E_NC) = 1;
    FLD(uint16_t, G, 0x16a) = 1;
    memcpy(G + G_CUR, G + G_DEF, 0x40);
    int e = 0;
    if (f->prep.n) e = tti_execute_c(f->tw, f->gl, f->prep_c, f->prep_c + f->prep.n, G);
    if (!(FLD(uint8_t, G, 0x88) & 2)) memcpy(G + G_DEF, G + G_CUR, 0x40);
    return e;
}

/* ---- glyph data ---- */
static int glyph_range(tte_font *f, unsigned gid, const uint8_t **p, uint32_t *len) {
    if (gid >= f->ng) return -1;
    uint32_t a, b;
    if (f->locfmt) { if (f->loca.n < 4 * (gid + 2)) return -1; a = be32(f->loca.p + 4 * gid); b = be32(f->loca.p + 4 * gid + 4); }
    else { if (f->loca.n < 2 * (gid + 2)) return -1; a = 2u * be16(f->loca.p + 2 * gid); b = 2u * be16(f->loca.p + 2 * gid + 2); }
    if (b < a || b > f->glyf.n) return -1;
    *p = f->glyf.p + a; *len = b - a;
    return 0;
}
static void hmetrics(tte_font *f, unsigned gid, int *aw, int *lsb) {
    unsigned nh = f->nhm ? f->nhm : 1;
    if (gid < nh) { *aw = be16(f->hmtx.p + 4 * gid); *lsb = sbe16(f->hmtx.p + 4 * gid + 2); }
    else { *aw = be16(f->hmtx.p + 4 * (nh - 1)); *lsb = sbe16(f->hmtx.p + 4 * nh + 2 * (gid - nh)); }
}

#include "ttorient.inc"

int32_t tti_scale(void *fn, uint8_t *sp, int32_t v);

/* for each pair of equal consecutive points, shift the
 * points before it up by one and start the contour one later; a closing point
 * equal to the start also advances the start.  Marks the kept copy on-curve. */
static void remove_dups(int nc, int16_t *sp, const int16_t *ep, int32_t *x, int32_t *y, uint8_t *on) {
    for (int c = 0; c < nc; c++) {
        int s = sp[c], e = ep[c], i;
        for (i = s; i < e; i++) {
            if (x[i + 1] == x[i] && y[i + 1] == y[i]) {
                for (int k = i; k > s; k--) { x[k] = x[k - 1]; y[k] = y[k - 1]; on[k] = on[k - 1]; }
                sp[c] = (int16_t)++s;
                on[i + 1] |= 1;
            }
        }
        if (s != e && x[e] == x[s] && y[e] == y[s]) { sp[c]++; on[e] |= 1; }
    }
}

/* read a simple glyph's outline into element view e (FUnits at oox/ooy) */
static int read_simple(tte_font *f, uint8_t *e, int base, const uint8_t *g, uint32_t len, int nc,
                       const uint8_t **ins, unsigned *inslen) {
    const uint8_t *p = g + 10, *end = g + len;
    if (nc > f->ncont - 1 || p + 2 * nc + 2 > end) return 0x1404;
    int np = 0;
    for (int c = 0; c < nc; c++) {
        int ep = be16(p + 2 * c);
        EP16(e, E_SP)[c] = (int16_t)(c ? EP16(e, E_EP)[c - 1] + 1 : 0);
        EP16(e, E_EP)[c] = (int16_t)ep;
        np = ep + 1;
    }
    FLD(int16_t, e, E_NC) = (int16_t)nc;
    p += 2 * nc;
    *inslen = be16(p); p += 2;
    *ins = p; p += *inslen;
    if (p > end || base + np + 8 > f->npts) return 0x1404;
    uint8_t *fl = EP8(e, E_ONC);
    for (int i = 0; i < np;) {
        if (p >= end) return 0x1404;
        uint8_t b = *p++;
        int rep = 0;
        if (b & 8) { if (p >= end) return 0x1404; rep = *p++; }
        for (int k = 0; k <= rep && i < np; k++) fl[i++] = b;
    }
    int32_t *X = EP32(e, E_OOX), *Y = EP32(e, E_OOY), v = 0;
    for (int i = 0; i < np; i++) {
        uint8_t b = fl[i];
        if (b & 2) { if (p >= end) return 0x1404; int d = *p++; v += (b & 0x10) ? d : -d; }
        else if (!(b & 0x10)) { if (p + 2 > end) return 0x1404; v += sbe16(p); p += 2; }
        X[i] = v;
    }
    v = 0;
    for (int i = 0; i < np; i++) {
        uint8_t b = fl[i];
        if (b & 4) { if (p >= end) return 0x1404; int d = *p++; v += (b & 0x20) ? d : -d; }
        else if (!(b & 0x20)) { if (p + 2 > end) return 0x1404; v += sbe16(p); p += 2; }
        Y[i] = v;
    }
    for (int i = 0; i < np; i++) fl[i] &= 1;
    return 0;
}

static int npts_of(const uint8_t *e) { int nc = FLD(int16_t, e, E_NC); return nc ? EP16(e, E_EP)[nc - 1] + 1 : 0; }

/*  / PhantomPoints: device scale (GGS+0x195) or child scale */
static void scale_pts(tte_font *f, uint8_t *e, int a, int b) {
    uint8_t *G = f->G;
    int same = FLD(uint8_t, G, 0x195);
    void *fx = FLD(void *, G, same ? G_SCALEX : 0xc8), *fy = FLD(void *, G, same ? G_SCALEY : 0xd0);
    uint8_t *px = G + (same ? G_SPX : 0x110), *py = G + (same ? G_SPY : 0x120);
    for (int i = a; i < b; i++) {
        EP32(e, E_OX)[i] = tti_scale(fx, px, EP32(e, E_OOX)[i]);
        EP32(e, E_OY)[i] = tti_scale(fy, py, EP32(e, E_OOY)[i]);
    }
}

typedef struct { int16_t xmin, ymin, xmax, ymax; int aw, lsb; } gmetrics;

static int32_t fixmul32(int32_t a, int32_t b) {
    int64_t t = (int64_t)a * b;
    return clamp64((t + 0x8000 + (t >> 63)) >> 16);
}
extern int32_t tti_fixdiv(int32_t a, int32_t b);

/* scale params 110/120 (fns c8/d0) from a
 * component-transformed matrix B (16.16 3x3, rows of 3) */
static void init_child_scaling(tte_font *f, const int32_t *B) {
    uint8_t *G = f->G;
    int32_t u = (int32_t)(f->upem << 16), sx, sy;
    if (FLD(uint8_t, G, 0x1d4)) sx = sy = u;
    else {
        sx = abs(B[0]) > abs(B[1]) ? abs(B[0]) : abs(B[1]);
        sy = abs(B[3]) > abs(B[4]) ? abs(B[3]) : abs(B[4]);
    }
    init_axis(G, 0x110, 0xc8, sx, u);
    init_axis(G, 0x120, 0xd0, sy, u);
}
/* FUnits*64 -> device 26.6 with a scale block */
static int32_t scale_fixed(void *fn, const uint8_t *sp, int32_t v) {
    int32_t sc = FLD(int32_t, sp, 0), rd = FLD(int32_t, sp, 4), mu = FLD(int32_t, sp, 8), sh = FLD(int32_t, sp, 0xc);
    if (fn == TTI_FN(TTI_F_SCALE_SHIFT) && mu < 0x1ff) return (int32_t)(v * mu + (rd >> 1)) >> (sh + 6);
    if (fn == TTI_FN(TTI_F_SCALE_DIV)) { int32_t m = v * (mu >> 6); return v >= 0 ? ((rd >> 1) + m) / rd : -(((rd >> 1) - m) / rd); }
    return fixmul32(v, sc >> 6);
}
/* B = A x B (A = component 2x2 {m00, m01, m10, m11}) */
static void mx_concat(const int32_t A[4], int32_t *B) {
    int32_t b0 = B[0], b1 = B[1], b2 = B[2], b3 = B[3], b4 = B[4], b5 = B[5];
    B[5] = fixmul32(A[3], b5) + fixmul32(A[2], b2);
    B[4] = fixmul32(A[3], b4) + fixmul32(A[2], b1);
    B[3] = fixmul32(A[3], b3) + fixmul32(A[2], b0);
    B[2] = fixmul32(A[1], b5) + fixmul32(A[0], b2);
    B[1] = fixmul32(A[1], b4) + fixmul32(A[0], b1);
    B[0] = fixmul32(A[1], b3) + fixmul32(A[0], b0);
}

/*   (same layout for simple glyphs, ) */
static void orig_phantoms(tte_font *f, uint8_t *e, int np, const gmetrics *m) {
    int asc, desc;   /* vertical metrics: typo ascender/descender (no vmtx) */
    if (f->os2.p && f->os2.n >= 72) { asc = sbe16(f->os2.p + 68); desc = sbe16(f->os2.p + 70); }
    else { asc = sbe16(f->hhea.p + 4); desc = sbe16(f->hhea.p + 6); }
    int ah = (int16_t)(asc - desc), tsb = (int16_t)(asc - m->ymax);
    int vx = (uint16_t)m->aw >> 1;
    int32_t *OOX = EP32(e, E_OOX), *OOY = EP32(e, E_OOY);
    for (int k = 0; k < 8; k++) { OOX[np + k] = 0; OOY[np + k] = 0; }
    int32_t p1 = m->xmin - m->lsb, t = tsb + m->ymax;
    OOX[np] = p1; OOX[np + 1] = p1 + m->aw; OOX[np + 4] = p1; OOX[np + 5] = m->xmin;
    OOY[np + 2] = t; OOY[np + 3] = t - ah; OOY[np + 6] = t; OOY[np + 7] = m->ymax;
    OOX[np + 2] = OOX[np + 3] = OOX[np + 6] = OOX[np + 7] = vx;
}

static void round_sb(tte_font *f, uint8_t *e, int np, int compat) {
    uint8_t *G = f->G;
    int32_t *OOX = EP32(e, E_OOX), *OOY = EP32(e, E_OOY), *X = EP32(e, E_X), *Y = EP32(e, E_Y);
    int64_t up = (int16_t)f->upem, h = up / 2;
    int64_t a16 = (int64_t)(int16_t)(OOX[np + 1] - OOX[np]) * FLD(int32_t, G, G_PPEMX);
    a16 = up >= 0 ? a16 + h : a16 - h;
    int32_t adv = (int32_t)((up ? a16 / up : 0x7fffffff) + 0x200) >> 10;
    adv = compat ? (adv + 2) & ~3 : (adv + 0x20) & ~0x3f;
    X[np + 1] = X[np] + adv;
    int64_t v16 = (int64_t)(int16_t)(OOY[np + 3] - OOY[np + 2]) * FLD(int32_t, G, G_PPEMY);
    v16 = up >= 0 ? v16 + h : v16 - h;
    int32_t dv = (int32_t)((up ? v16 / up : 0x7fffffff) + 0x200) >> 10;
    Y[np + 2] = (Y[np + 2] + 0x20) & ~0x3f;
    Y[np + 3] = (Y[np + 2] + 0x20 + dv) & ~0x3f;
}

/* A glyph-program error aborts the glyph; tte_glyph then renders it again without
 * hinting, as DWrite does (NotoSerif-Italic gid 1919-1945 at 15/41 ppem: RCVT -24). */
#define TTE_PGM_ERR 0x7ffe
static int run_glyph_pgm(tte_font *f, uint8_t *e, int np, const uint8_t *ins, unsigned inslen) {
    memset(EP8(e, E_F), 0, (size_t)np + 8);
    FLD(uint16_t, f->G, 0x16a) = 0x200;
    if (FLD(uint8_t, f->G, 0x88) & 1) return 0;
    return tti_execute_c(f->tw, e, ins, ins + inslen, f->G) ? TTE_PGM_ERR : 0;
}

/* scan type of a glyph record : SCANTYPE if SCANCTRL turns
 * dropout on at this ppem (bit 8: ppem <= threshold or threshold 0xff), else 2 */
static unsigned scan_rule(tte_font *f) {
    uint32_t sc = FLD(uint32_t, f->G, G_CUR + 0xc);
    unsigned thr = sc & 0xff, ppem = FLD(uint16_t, f->G, G_PPEM);
    if ((sc & 0x100) && (thr == 0xff || ppem <= thr)) return sc >> 16 & 0xffff;
    return 2;
}

static int compat_of(tte_font *f) { return (FLD(uint16_t, f->G, G_CT) & 5) == 1; }

/* simple glyph:   on element view e */
static int do_simple(tte_font *f, uint8_t *e, int base, const uint8_t *g, uint32_t len, const gmetrics *m, unsigned *st,
                     int same, const int32_t *B) {
    uint8_t *G = f->G;
    const uint8_t *ins = NULL; unsigned inslen = 0;
    int nc = len >= 10 ? sbe16(g) : 0;
    if (nc > 0) {
        int r = read_simple(f, e, base, g, len, nc, &ins, &inslen);
        if (r) return r;
    } else {   /* empty glyph: DWrite makes one contour of one point at the origin */
        FLD(int16_t, e, E_NC) = 1; EP16(e, E_SP)[0] = 0; EP16(e, E_EP)[0] = 0;
        EP32(e, E_OOX)[0] = EP32(e, E_OOY)[0] = 0; EP8(e, E_ONC)[0] = 1;
    }
    int np = npts_of(e);
    orient(e);
    orig_phantoms(f, e, np, m);
    for (int k = 0; k < 8; k++) EP8(e, E_ONC)[np + k] = 0;
    memcpy(G + G_CUR, G + G_DEF, 0x40);
    FLD(uint8_t, G, 0x171) = 0;
    FLD(uint8_t, G, 0x196) = FLD(uint8_t, G, 0x195) == 0;
    int compat = compat_of(f);
    int hint = !(FLD(uint8_t, G, 0x88) & 1) && !f->nohint && !getenv("TTE_NOHINT");
    int32_t *OX = EP32(e, E_OX), *OY = EP32(e, E_OY), *X = EP32(e, E_X), *Y = EP32(e, E_Y);
    if (!hint && !same) {
        for (int i = 0; i < np + 8; i++) { X[i] = EP32(e, E_OOX)[i] << 6; Y[i] = EP32(e, E_OOY)[i] << 6; }
        *st = scan_rule(f);
        return 0;
    }
    if (hint) {
        FLD(uint8_t, G, 0x195) = (uint8_t)same;
        FLD(uint8_t, G, 0x196) = !(FLD(uint8_t, G, 0x171) == 0 && same);
        if (!same) init_child_scaling(f, B);
    }
    scale_pts(f, e, 0, np + 8);
    if (hint) {
        int32_t v = OX[np], d = (compat ? (v + 2) & ~3 : (v + 0x20) & ~0x3f) - v;
        if (d) for (int i = 0; i < np + 8; i++) OX[i] += d;
    }
    memcpy(X, OX, 4 * (size_t)(np + 8)); memcpy(Y, OY, 4 * (size_t)(np + 8));
    if (hint) {
        round_sb(f, e, np, compat);
        if (inslen && run_glyph_pgm(f, e, np, ins, inslen)) return TTE_PGM_ERR;
        if (!same) {   /*   / PhantomPoints : to FUnits*64 */
            int32_t sx = FLD(int32_t, G, 0x110) >> 6, sy = FLD(int32_t, G, 0x120) >> 6;
            for (int i = 0; i < np + 8; i++) { X[i] = tti_fixdiv(X[i], sx); Y[i] = tti_fixdiv(Y[i], sy); }
        }
    }
    *st = scan_rule(f);
    return 0;
}

#define MAXCOMP 256
typedef struct {
    unsigned gid; int xy, round, usemm, scaled, hasxf;
    int16_t a1, a2;   /* xy offsets or point numbers */
    int32_t m[4];     /* 16.16: xx, yx (scale01), xy (scale10), yy */
} comp;

static int do_glyph(tte_font *f, uint8_t *e, int base, unsigned gid, int depth, unsigned *st, int same, const int32_t *B);

/* composite: components in order, placement, then the composite's own program */
static int do_composite(tte_font *f, uint8_t *e, int base, const uint8_t *g, uint32_t len, const gmetrics *m, int depth, unsigned *st,
                        int same, const int32_t *B) {
    uint8_t *G = f->G;
    comp cs[MAXCOMP]; int ncomp = 0, anyins = 0;
    const uint8_t *p = g + 10, *end = g + len;
    for (;;) {
        if (ncomp >= MAXCOMP || p + 4 > end) return 0x140d;
        comp *c = &cs[ncomp++];
        memset(c, 0, sizeof *c);
        unsigned fl = be16(p); c->gid = be16(p + 2); p += 4;
        c->xy = !!(fl & 2); c->round = !!(fl & 4); c->usemm = !!(fl & 0x200);
        c->scaled = !!(fl & 0x800) && !(fl & 0x1000);
        if (fl & 0x100) anyins = 1;
        if (fl & 1) { if (p + 4 > end) return 0x140d; c->a1 = (int16_t)be16(p); c->a2 = (int16_t)be16(p + 2); p += 4; }
        else { if (p + 2 > end) return 0x140d;
               if (c->xy) { c->a1 = (int8_t)p[0]; c->a2 = (int8_t)p[1]; } else { c->a1 = p[0]; c->a2 = p[1]; } p += 2; }
        c->m[0] = c->m[3] = 0x10000;
        if (fl & 0xc8) {
            c->hasxf = 1;
            if (fl & 0x80) { if (p + 8 > end) return 0x140d;
                for (int k = 0; k < 4; k++) c->m[k] = sbe16(p + 2 * k) * 4;
                p += 8; }
            else if (fl & 0x40) { if (p + 4 > end) return 0x140d; c->m[0] = sbe16(p) * 4; c->m[3] = sbe16(p + 2) * 4; p += 4; }
            else { if (p + 2 > end) return 0x140d; c->m[0] = c->m[3] = sbe16(p) * 4; p += 2; }
        }
        if (!(fl & 0x20)) break;
    }
    const uint8_t *ins = NULL; unsigned inslen = 0;
    if (anyins && p + 2 <= end) { inslen = be16(p); ins = p + 2; if (ins + inslen > end) inslen = 0; }
    int compat = compat_of(f);
    int usemm = 0; int32_t mm[4] = { 0, 0, 0, 0 };
    unsigned pst = 0xffff;
    FLD(int16_t, e, E_NC) = 0;
    for (int k = 0; k < ncomp; k++) {
        comp *c = &cs[k];
        /* only identity / unit-flip transforms keep the "same transform" path (rec+0xd4) */
        int csame = !c->m[1] && !c->m[2] && abs(c->m[0]) == abs(c->m[3]) && abs(c->m[0]) == 0x10000;
        int32_t CB[9];
        memcpy(CB, B, sizeof CB);
        if (c->hasxf) mx_concat(c->m, CB);
        if (!same) return 0x7fff;   /* components of transformed composites: not ported */
        /* child view right after the parent's points */
        uint8_t ce[0x70] __attribute__((aligned(16)));
        int pn = npts_of(e), pc = FLD(int16_t, e, E_NC);
        memcpy(ce, e, 0x70);
        if (pc) {
            for (int q = 0; q < 6; q++) FLD(int32_t *, ce, 8 * q) = FLD(int32_t *, e, 8 * q) + pn;
            EP8(ce, E_ONC) = EP8(e, E_ONC) + pn; EP8(ce, E_F) = EP8(e, E_F) + pn;
            EP8(ce, E_ORIENT) = EP8(e, E_ORIENT) + pc;
            EP8(ce, E_BUF) = EP8(e, E_BUF) + 12 * (size_t)pn;
            EP16(ce, E_SP) = EP16(e, E_SP) + pc; EP16(ce, E_EP) = EP16(e, E_EP) + pc;
            FLD(int16_t, ce, E_NC) = 0;
        }
        unsigned cst;
        int r = do_glyph(f, ce, base + pn, c->gid, depth + 1, &cst, csame, CB);
        pst = pst == 0xffff ? cst : (((cst & 3) | 4) & pst);
        if (r) return r;
        int cn = npts_of(ce), cc = FLD(int16_t, ce, E_NC);
        int32_t *X = EP32(ce, E_X), *Y = EP32(ce, E_Y);
        /* a mirrored component reverses its contours' orientation */
        if ((int32_t)(fixmul32(c->m[3], c->m[0]) - fixmul32(c->m[2], c->m[1])) < 0)
            for (int q = 0; q < cc; q++) EP8(ce, E_ORIENT)[q] ^= 1;
        /* apply the component matrix to the hinted points */
        if (c->m[0] != 0x10000 || c->m[3] != 0x10000 || c->m[1] || c->m[2])
            for (int i = 0; i < cn + 8; i++) {
                int32_t x = X[i], y = Y[i];
                X[i] = fixmul32(c->m[0], x) + fixmul32(c->m[2], y);
                Y[i] = fixmul32(c->m[1], x) + fixmul32(c->m[3], y);
            }
        if (!csame) {   /* transformed child under a same-transform parent -> device */
            FLD(uint8_t, G, 0x195) = 1;
            FLD(uint8_t, G, 0x196) = FLD(uint8_t, G, 0x171) != 0;
            for (int i = 0; i < cn + 8; i++) {
                X[i] = scale_fixed(FLD(void *, G, G_SCALEX), G + G_SPX, X[i]);
                Y[i] = scale_fixed(FLD(void *, G, G_SCALEY), G + G_SPY, Y[i]);
            }
        }
        int32_t dx, dy;
        if (c->xy) {   /*   (same transform, parent not rotated) */
            dx = tti_scale(FLD(void *, G, G_SCALEX), G + G_SPX, c->a1);
            dy = tti_scale(FLD(void *, G, G_SCALEY), G + G_SPY, c->a2);
            if (c->scaled) {
                int32_t sx = abs(c->m[0]) > abs(c->m[1]) ? abs(c->m[0]) : abs(c->m[1]);
                int32_t sy = abs(c->m[2]) > abs(c->m[3]) ? abs(c->m[2]) : abs(c->m[3]);
                if (sx != 0x10000 || sy != 0x10000) { dx = fixmul32(dx, sx); dy = fixmul32(dy, sy); }
            }
            if (c->round) {
                int ct = FLD(uint16_t, G, G_CT) & 1;
                dx = ct ? (dx + 2) & ~3 : (dx + 0x20) & ~0x3f;
                dy = (dy + 0x20) & ~0x3f;
            }
        } else {       /* point matching: parent point a1, child point a2 */
            if (c->a1 > pn + 7 || c->a2 > cn + 7) return 0x1401;
            dx = EP32(e, E_X)[(uint16_t)c->a1] - X[(uint16_t)c->a2];
            dy = EP32(e, E_Y)[(uint16_t)c->a1] - Y[(uint16_t)c->a2];
        }
        for (int i = 0; i < cn; i++) { X[i] += dx; Y[i] += dy; }
        if (c->usemm) { usemm = 1; mm[0] = X[cn]; mm[1] = Y[cn]; mm[2] = X[cn + 1]; mm[3] = Y[cn + 1]; }

        if (pc) for (int q = 0; q < cc; q++) { EP16(ce, E_SP)[q] += (int16_t)pn; EP16(ce, E_EP)[q] += (int16_t)pn; }
        FLD(int16_t, e, E_NC) = (int16_t)(pc + cc);
    }
    /* the composite's own program on the merged, hinted points */
    int np = npts_of(e);
    memcpy(G + G_CUR, G + G_DEF, 0x40);
    FLD(uint8_t, G, 0x171) = 1; FLD(uint8_t, G, 0x196) = 1;
    orig_phantoms(f, e, np, m);
    for (int k = 0; k < 8; k++) EP8(e, E_ONC)[np + k] = 0;
    int32_t *OX = EP32(e, E_OX), *OY = EP32(e, E_OY), *X = EP32(e, E_X), *Y = EP32(e, E_Y);
    memcpy(OX, X, 4 * (size_t)np); memcpy(OY, Y, 4 * (size_t)np);
    int hint = !(FLD(uint8_t, G, 0x88) & 1);
    if (hint) FLD(uint8_t, G, 0x195) = 1;          /* +0x196 stays 1 (+0x171 set) */
    scale_pts(f, e, np, np + 8);
    if (hint) {
        int32_t v = OX[np], r = compat ? (v + 2) & ~3 : (v + 0x20) & ~0x3f;
        OX[np] = r; OX[np + 1] += r - v;
    }
    memcpy(X + np, OX + np, 32); memcpy(Y + np, OY + np, 32);
    if (hint) {
        round_sb(f, e, np, compat);
        if (inslen && !f->nohint && run_glyph_pgm(f, e, np, ins, inslen)) return TTE_PGM_ERR;
    }
    *st = FLD(uint32_t, G, G_CUR + 0xc) != FLD(uint32_t, G, G_DEF + 0xc) ? scan_rule(f) : pst;
    if (usemm) { X[np] = mm[0]; Y[np] = mm[1]; X[np + 1] = mm[2]; Y[np + 1] = mm[3]; }
    return 0;
}

static int do_glyph(tte_font *f, uint8_t *e, int base, unsigned gid, int depth, unsigned *st, int same, const int32_t *B) {
    if (depth > 16) return 0x140b;
    const uint8_t *g; uint32_t len;
    if (glyph_range(f, gid, &g, &len)) return 0x1404;
    gmetrics m = { 0, 0, 0, 0, 0, 0 };
    hmetrics(f, gid, &m.aw, &m.lsb);
    if (len >= 10) { m.xmin = sbe16(g + 2); m.ymin = sbe16(g + 4); m.xmax = sbe16(g + 6); m.ymax = sbe16(g + 8); }
    FLD(uint8_t, e, E_B60) = 0;
    if (len >= 10 && sbe16(g) < 0) { if (!same) return 0x7fff; return do_composite(f, e, base, g, len, &m, depth, st, same, B); }
    return do_simple(f, e, base, g, len, &m, st, same, B);
}

int tte_glyph(tte_font *f, unsigned gid, tte_outline *out) {
    uint8_t *G = f->G, *e = f->gl;
    memset(out, 0, sizeof *out);
    if (f->prep_pending) run_prep(f);   /* prep errors are ignored here */
    EP16(f->tw, E_SP)[0] = 0; EP16(f->tw, E_EP)[0] = (int16_t)(f->mp[8] - 1); FLD(int16_t, f->tw, E_NC) = 1;
    FLD(int32_t, G, 0x1a0) = 10000000;
    FLD(int16_t, e, E_NC) = 0;
    unsigned st;
    int32_t B[9] = { FLD(int32_t, G, G_PPEMX), 0, 0, 0, FLD(int32_t, G, G_PPEMY), 0, 0, 0, 0x10000 };
    int r = do_glyph(f, e, 0, gid, 0, &st, 1, B);
    if (r == TTE_PGM_ERR) {
        FLD(int16_t, e, E_NC) = 0;
        f->nohint = 1;
        r = do_glyph(f, e, 0, gid, 0, &st, 1, B);
        f->nohint = 0;
    }
    if (r) return r;
    int nc = FLD(int16_t, e, E_NC), np = npts_of(e);
    int compat = compat_of(f), hint = !(FLD(uint8_t, G, 0x88) & 1);
    int32_t *X = EP32(e, E_X), *Y = EP32(e, E_Y);
    /* pp1 to the origin, then overscale */
    {
        int32_t dx = -X[np], dy = -Y[np];
        if (hint) dx = compat ? (dx + 2) & ~3 : (dx + 0x20) & ~0x3f;
        if (dx || dy) for (int i = 0; i < np + 8; i++) { X[i] += dx; Y[i] += dy; }
    }
    for (int i = 0; i < np + 8; i++) {
        f->ox_out[i] = X[i] * f->xos;
        f->oy_out[i] = Y[i] * f->yos;
    }
    out->scan_flags = st;
    memcpy(f->sp_out, EP16(e, E_SP), 2 * (size_t)nc);
    remove_dups(nc, f->sp_out, EP16(e, E_EP), f->ox_out, f->oy_out, EP8(e, E_ONC));
    {   /* nothing left to fill (every contour collapsed to one point): DWrite allocates
         * no dropout workspace and passes 2 */
        int live = 0;
        for (int c = 0; c < nc; c++) if (f->sp_out[c] < EP16(e, E_EP)[c]) live = 1;
        if (!live) out->scan_flags = 2;
    }
    out->nc = nc; out->np = np; out->ep = EP16(e, E_EP); out->sp = f->sp_out;
    out->x = f->ox_out; out->y = f->oy_out; out->on = EP8(e, E_ONC);
    out->adv_x = f->ox_out[np + 1] - f->ox_out[np];
    return 0;
}

/* ---- ct glyph mask provider ---- */
#include <math.h>
int tte_glyph_mask(void *ctx, unsigned gid, double frac, tts_bitmap *out) {
    tte_mask_cfg *c = ctx;
    memset(out, 0, sizeof *out);
    if (!c->sized) {
        int32_t p16 = (int32_t)lround(c->ppem * 65536);
        unsigned pts = getenv("TTE_PTSIZE") ? (unsigned)atoi(getenv("TTE_PTSIZE")) : (unsigned)floor(c->ppem * 0.75 + 0.5);
        unsigned ctf = getenv("TTE_CTFLAGS") ? (unsigned)strtoul(getenv("TTE_CTFLAGS"), NULL, 0) : c->ctflags;
        if (tte_set_size(c->font, p16, pts, ctf, c->xos, c->yos)) return -1;
        c->sized = 1;
    }
    tte_outline o;
    int r = tte_glyph(c->font, gid, &o);
    if (r) return r;
    if (o.np < 2) return 0;                /* empty glyph: empty mask */
    int32_t *x = (int32_t *)o.x, *y = (int32_t *)o.y;
    int32_t dx = (int32_t)lround(frac * c->xos * 64.0);
    int32_t dy = getenv("TTE_YOFF") ? atoi(getenv("TTE_YOFF")) : 0;   /* debug: 26.6 overscaled units */
    if (dx) { x = malloc(4 * (size_t)o.np); for (int i = 0; i < o.np; i++) x[i] = o.x[i] + dx; }
    if (dy) { y = malloc(4 * (size_t)o.np); for (int i = 0; i < o.np; i++) y[i] = o.y[i] + dy; }
    tts_outline t = { o.nc, o.ep, o.np, x, y, o.on, o.sp };
    r = tts_render(&t, o.scan_flags, out);
    if (dx) free(x);
    if (dy) free(y);
    return r;
}

tte_font *tte_open_file(const char *path, int face_index) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, fp) != (size_t)n) { fclose(fp); free(d); return NULL; }
    fclose(fp);
    return tte_open(d, (size_t)n, face_index);
}

/* test hook: run the orientation port on an element header (0x70 bytes) */
void tte_orient(uint8_t *e) { orient(e); }
