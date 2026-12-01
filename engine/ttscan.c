/* ttscan.c - reimplementation of DirectWrite's TrueType scan converter.
 *
 * Parts: measure (bounding box), fill_glyph (line and quadratic edges ->
 * sorted row/column crossings), fill_bitmap (spans between crossings) and the
 * dropout-control pass (simple and smart, rows and columns).
 *
 * Coordinates are 26.6 fixed point.  Pixel (x, y) has its centre at
 * (64x+32, 64y+32).  A row crossing is stored as the index of the first pixel
 * whose centre lies right of the edge; a column crossing as the index of the
 * first pixel whose centre lies above it.  Row y is filled between the i-th
 * sorted upward crossing and the i-th sorted downward crossing.
 *
 * Arithmetic deliberately mirrors the 32-bit two's-complement behaviour of
 * DirectWrite; build with -fwrapv.
 */
#include <stdlib.h>
#include <string.h>
#include "ttscan.h"

#define ERR_RANGE   0x1302
#define ERR_SPLINE  0x1306
#define ERR_BBOX    0x1201

/* growable sorted list of crossings.  v = coordinate, t = smart-dropout tag */
typedef struct { int16_t *v; uint16_t *t; int n, cap; } xlist;

enum { L_UP, L_DOWN };           /* row lists   (sv+0x30/0x38 families) */
enum { L_LEFT, L_RIGHT };        /* column lists (sv+0x70/0x78 families) */

typedef struct {
    /* sv+0x00..0x14: P0, P1 (current point), first-direction point */
    int32_t p0x, p0y, p1x, p1y, fdx, fdy;
    int32_t xmin, xmax, ymax, ymin;          /* sv+0x18, 0x1c, 0x20, 0x24 */
    int nrows, ncols;
    xlist *rows[2];                          /* [L_UP/L_DOWN][row - ymin] */
    xlist *cols[2];                          /* [L_LEFT/L_RIGHT][col - xmin] */
    int rowsel, colsel;                      /* sv+0x58 / sv+0x98 selection */
    unsigned flags;
    /* smart dropout bookkeeping: sv+0xf8/0x100 point arrays, sv+0x110 tag */
    int32_t *px, *py; int npt, ptcap;
    uint16_t tag;
} SV;

static int list_ins(xlist *l, int v, uint16_t tag) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = realloc(l->v, l->cap * sizeof *l->v);
        l->t = realloc(l->t, l->cap * sizeof *l->t);
    }
    int i = l->n++;
    while (i > 0 && l->v[i - 1] > (int16_t)v) { l->v[i] = l->v[i - 1]; l->t[i] = l->t[i - 1]; i--; }
    l->v[i] = (int16_t)v; l->t[i] = tag;
    return 0;
}

/* insert x into row y of the selected row list */
static int row_ins(SV *s, int x, int y) {
    if (x < s->xmin || x > s->xmax || y < s->ymin || y >= s->ymax) return ERR_RANGE;
    return list_ins(&s->rows[s->rowsel][y - s->ymin], x, s->tag);
}

/* insert y into column x of the selected column list */
static int col_ins(SV *s, int x, int y) {
    if (x < s->xmin || x >= s->xmax || y < s->ymin || y > s->ymax) return ERR_RANGE;
    return list_ins(&s->cols[s->colsel][x - s->xmin], y, s->tag);
}

/* --- smart-dropout bookkeeping (flags & 4) --------------------------------- */
static int add_pt(SV *s, int32_t x, int32_t y) {
    if (s->npt == s->ptcap) {
        s->ptcap = s->ptcap ? s->ptcap * 2 : 64;
        s->px = realloc(s->px, s->ptcap * 4); s->py = realloc(s->py, s->ptcap * 4);
    }
    s->px[s->npt] = x; s->py[s->npt] = y; s->npt++;
    return 0;
}
static int set_tag(SV *s, int type) {
    if (s->npt - 1 > 0x3fff) return 0x1305;
    s->tag = (uint16_t)(((s->npt - 1) << 2) | type);
    return 0;
}

/* --- vertex helpers ---------------------------------------------------------- */
static int vtx_up(SV *s) {
    s->rowsel = L_UP;
    if (!(s->flags & 2)) { s->colsel = L_RIGHT; if (s->flags & 4) { int r = set_tag(s, 2); if (r) return r; } }
    return row_ins(s, (s->p1x + 0x1f) >> 6, s->p1y >> 6);
}
static int vtx_down(SV *s) {
    s->rowsel = L_DOWN;
    if (!(s->flags & 2)) { s->colsel = L_RIGHT; if (s->flags & 4) { int r = set_tag(s, 2); if (r) return r; } }
    return row_ins(s, (s->p1x + 0x20) >> 6, s->p1y >> 6);
}
static int vtx_l(SV *s) {
    s->rowsel = L_UP;
    if (!(s->flags & 2)) { s->colsel = L_LEFT; if (s->flags & 4) { int r = set_tag(s, 2); if (r) return r; } }
    return col_ins(s, s->p1x >> 6, (s->p1y + 0x1f) >> 6);
}
static int vtx_r(SV *s) {
    s->rowsel = L_UP;
    if (!(s->flags & 2)) { s->colsel = L_RIGHT; if (s->flags & 4) { int r = set_tag(s, 2); if (r) return r; } }
    return col_ins(s, s->p1x >> 6, (s->p1y + 0x20) >> 6);
}

/* P1 lies exactly on a row centre; P0 = previous, P2 = next */
static int vtx_y(SV *s, int32_t p2x, int32_t p2y) {
    int32_t vy = s->p1y, py = s->p0y;
    int r;
    if (p2y > vy) {
        if (vy > py) return vtx_up(s);
        if (vy < py) { if ((r = vtx_up(s))) return r; return vtx_down(s); }
        return s->p1x < s->p0x ? vtx_up(s) : 0;
    }
    if (p2y < vy) {
        if (vy > py) { if ((r = vtx_up(s))) return r; return vtx_down(s); }
        if (vy < py) return vtx_down(s);
        return s->p1x > s->p0x ? vtx_down(s) : 0;
    }
    int a;
    if (vy > py) a = 1;
    else if (vy < py) a = 0;
    else if (s->p1x > s->p0x) a = 0;
    else if (s->p1x == s->p0x) return 0;
    else a = 1;
    if (a) return p2x > s->p1x ? vtx_up(s) : 0;
    return p2x < s->p1x ? vtx_down(s) : 0;
}

/* P1 on a column centre */
static int vtx_x(SV *s, int32_t p2x, int32_t p2y) {
    int32_t vx = s->p1x, px = s->p0x;
    int r;
    if (p2x < vx) {
        if (vx < px) return vtx_l(s);
        if (vx > px) { if ((r = vtx_l(s))) return r; return vtx_r(s); }
        return s->p1y < s->p0y ? vtx_l(s) : 0;
    }
    if (p2x > vx) {
        if (vx < px) { if ((r = vtx_l(s))) return r; return vtx_r(s); }
        if (vx == px) return s->p1y > s->p0y ? vtx_r(s) : 0;
        return vtx_r(s);
    }
    int a;
    if (vx < px) a = 1;
    else if (vx > px) a = 0;
    else if (s->p1y > s->p0y) a = 0;
    else if (s->p1y == s->p0y) return 0;
    else a = 1;
    if (a) return p2y > s->p1y ? vtx_l(s) : 0;
    return p2y < s->p1y ? vtx_r(s) : 0;
}

/* --- line edges ----------------------------------------------------------------- */
static int calc_line(SV *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    unsigned flags = s->flags;
    int32_t ystart, ystep, yadj, fy, dy, ycount, bias, q;
    int32_t xstart, xstep, xadj, fx, dx, xcount, e;
    int r;
    if (y1 >= y0) {
        int32_t c = ((y0 + 0x20) & -0x40) + 0x20;
        ystep = 1; yadj = 0; fy = c - y0; ystart = c >> 6; dy = y1 - y0;
        ycount = ((y1 - 0x21) >> 6) - ystart + 1;
        q = 1; bias = 0;
        if (y1 == y0) {
            if (flags & 2) return 0;
            ystart = (x1 >= x0) ? (y0 + 0x20) >> 6 : (y0 - 1 + 0x20) >> 6;
            ycount = 0;
        }
    } else {
        int32_t c = ((y0 - 0x21) & -0x40) + 0x20;
        ystep = -1; yadj = 1; fy = y0 - c; ystart = c >> 6; dy = y0 - y1;
        ycount = ystart - ((y1 + 0x20) >> 6) + 1;
        q = 4; bias = 1;
    }
    if (x1 >= x0) {
        int32_t c = ((x0 + 0x20) & -0x40) + 0x20;
        xadj = 0; dx = x1 - x0; fx = c - x0; xstart = c >> 6;
        xcount = ((x1 - 0x21) >> 6) - xstart + 1;
        xstep = 1; e = bias;
        if (x1 == x0) {
            xstart = (y1 <= y0) ? (x0 + 0x20) >> 6 : (x0 - 1 + 0x20) >> 6;
            xcount = 0;
        }
    } else {
        int32_t c = ((x0 - 0x21) & -0x40) + 0x20;
        xadj = 1; e = 1 - bias; fx = x0 - c; xstart = c >> 6; dx = x0 - x1;
        q = (q != 1) + 2;
        xcount = xstart - ((x1 + 0x20) >> 6) + 1;
        xstep = -1;
    }
    s->rowsel = (q == 1 || q == 2) ? L_UP : L_DOWN;
    if (!(flags & 2)) {
        s->colsel = (q == 2 || q == 3) ? L_LEFT : L_RIGHT;
        if (flags & 4) {
            if ((r = set_tag(s, 0))) return r;
            add_pt(s, x1, y1);
        }
        if (y0 == y1) {
            for (int i = 0; i < xcount; i++, xstart += xstep)
                if ((r = col_ins(s, xstart, ystart))) return r;
            return 0;
        }
        if (x0 == x1) {
            for (int i = 0; i < ycount; i++, ystart += ystep)
                if ((r = row_ins(s, xstart, ystart))) return r;
            return 0;
        }
        e += dx * fy - dy * fx;
        int32_t total = ycount + xcount, ddx = dx << 6, ddy = -dy << 6;
        for (int i = 0; i < total; i++) {
            if (e > 0) {
                if ((r = col_ins(s, xstart, yadj + ystart))) return r;
                xstart += xstep; e += ddy;
            } else {
                if ((r = row_ins(s, xadj + xstart, ystart))) return r;
                ystart += ystep; e += ddx;
            }
        }
        return 0;
    }
    if (x0 == x1) {
        for (int i = 0; i < ycount; i++, ystart += ystep)
            if ((r = row_ins(s, xstart, ystart))) return r;
        return 0;
    }
    e += dx * fy - dy * fx;
    xstart += xadj;
    int32_t total = xcount + ycount, ddx = dx << 6, ddy = -dy << 6;
    for (int i = 0; i < total; i++) {
        if (e > 0) { xstart += xstep; e += ddy; }
        else {
            if ((r = row_ins(s, xstart, ystart))) return r;
            ystart += ystep; e += ddx;
        }
    }
    return 0;
}

/* --- quadratic edges (monotonic) ------------------------------------------ */
static const int8_t T_BITS[16] = { 0, 1, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4 };
static const int8_t T_SHIFT[38] = {
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0, 1,1,1,2,2,2,3,3 };

static int bitlen(int32_t sv) {
    uint32_t v = sv < 0 ? (uint32_t)-sv : (uint32_t)sv;
    if (v < 0x10) return T_BITS[v];
    if (v < 0x100) return T_BITS[v >> 4] + 4;
    if (v < 0x1000) return T_BITS[v >> 8] + 8;
    if (v < 0x10000) return T_BITS[v >> 12] + 12;
    if (v < 0x100000) return T_BITS[v >> 16] + 16;
    if (v < 0x1000000) return T_BITS[v >> 20] + 20;
    if (v < 0x10000000) return T_BITS[v >> 24] + 24;
    return T_BITS[v >> 28] + 28;
}
static int32_t iabs32(int32_t v) { return v < 0 ? (int32_t)(0u - (uint32_t)v) : v; }

static int calc_spline(SV *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
    unsigned flags = s->flags;
    int32_t xstepv = -1, ystepv, yadj, xadj, q, fy, fx, c3c;
    int32_t esi, r12, ebx, r15, r11, r10, r8, ebp, edi, r14, r9, ax;
    int r;
    r14 = 1;
    if (y2 > y0) {
        esi = ((y0 + 0x20) & -0x40) + 0x20; q = 1; ystepv = 1; fy = esi - y0;
        r12 = ((y2 - 0x21) >> 6) + 1; esi >>= 6;
        r11 = y1 - y0; r8 = y2 - y0; yadj = 0;
    } else {
        esi = ((y0 - 0x21) & -0x40) + 0x20; q = 4; ystepv = -1;
        r12 = ((y2 + 0x20) >> 6) - 1; fy = y0 - esi;
        r11 = y0 - y1; r8 = y0 - y2; esi >>= 6; yadj = 1;
    }
    c3c = yadj;
    if (x2 > x0) {
        ebx = ((x0 + 0x20) & -0x40) + 0x20; xstepv = 1; xadj = 0;
        r15 = ((x2 - 0x21) >> 6) + 1; fx = ebx - x0; ebx >>= 6;
        edi = 1; ax = x1 - x0; r10 = x2 - x0;
    } else {
        xadj = 1; c3c = 1 - yadj;
        r15 = ((x2 + 0x20) >> 6) - 1;
        ebx = ((x0 - 0x21) & -0x40) + 0x20; fx = x0 - ebx; ax = x0 - x1; ebx >>= 6;
        r10 = x0 - x2; q = (q != 1) + 2; edi = -1;
    }
    s->rowsel = (q == 1 || q == 2) ? L_UP : L_DOWN;
    int fl2 = flags & 2;
    if (fl2) {
        if (esi == r12) return 0;
        if (ebx == r15) {
            ebx += xadj;
            for (; esi != r12; esi += ystepv) if ((r = row_ins(s, ebx, esi))) return r;
            return 0;
        }
    } else {
        s->colsel = (q == 2 || q == 3) ? L_LEFT : L_RIGHT;
        if (flags & 4) {
            if ((r = set_tag(s, 1))) return r;
            add_pt(s, x1, y1); add_pt(s, x2, y2);
        }
        if (ebx == r15) {
            ebx += xadj;
            for (; esi != r12; esi += ystepv) if ((r = row_ins(s, ebx, esi))) return r;
            return 0;
        }
        if (esi == r12) {
            esi += yadj;
            for (; ebx != r15; ebx += edi) if ((r = col_ins(s, ebx, esi))) return r;
            return 0;
        }
    }
    /* main */
    ebp = ax;
    r9 = 2 * (r8 * ebp - r10 * r11);
    int32_t c40 = r9;
    int ecx = bitlen(r9);
    int edx = (r10 > r8) ? bitlen(r10) : bitlen(r8);
    if (edx > 0xc || ecx > 0x19) return ERR_SPLINE;
    int sh = T_SHIFT[edx + ecx];
    int S = 6 - sh;
    if (sh > 0) {
        int32_t h = 1 << (sh - 1);
        fx = (fx + h) >> sh; r10 = (r10 + h) >> sh; r8 = (r8 + h) >> sh;
        ebp = (ebp + h) >> sh; r11 = (r11 + h) >> sh; fy = (fy + h) >> sh;
        r9 = 2 * (r8 * ebp - r10 * r11); c40 = r9;
    }
    if (iabs32(r9 * r10) >= 0x23000000) return ERR_SPLINE;
    if (iabs32(r9 * r8) >= 0x23000000) return ERR_SPLINE;
    r10 = r10 - 2 * ebp;                 /* cx */
    r8 = r8 - 2 * r11;                   /* cy */
    int32_t c38 = r9 * r11;
    edi = r8 * r8;                       /* cy^2 */
    r8 = -(r8 * r10);                    /* -cx*cy */
    r10 = r10 * r10;                     /* cx^2 */
    int32_t c48 = r9 * ebp;
    r14 = 1 << S;
    int32_t d0, c20;
    if (edx > 7) {
        d0 = edi << (S - 1);
        int32_t e2 = r8 * fy;
        r14 >>= 1;
        r11 = r8; r8 = r8 * fx;
        ebp = (fx + r14) * edi;
        edi = (edi >> 1) * fx;
        r11 <<= S;
        c20 = r10 << (S - 1);
        ebp += e2; ebp += c38;
        edi += e2; edi += c38;
        r14 = (r14 + fy) * r10;
        r10 = (r10 >> 1) * fy;
        edi >>= S;
        r14 += r8; r14 -= c48;
        r10 -= c48; r10 >>= S; r10 *= fy;
    } else {
        r11 = 2 * r8;
        r8 = r11 * fy;
        r9 = -c48; r9 *= 2;
        int32_t e2 = 2 * c38;
        int32_t eax = (r14 + 2 * fy) * r10;
        ebp = (r14 + 2 * fx) * edi;
        r14 = r11 * fx;
        eax += r9;
        ebp += e2;
        r14 += eax;
        ebp += r8;
        eax = edi;
        ebp <<= S;
        edi = edi * fx;
        r14 <<= S;
        d0 = eax << (2 * S);
        eax = r10;
        r10 = r10 * fy;
        edi += e2;
        c20 = eax << (2 * S);
        r11 <<= 2 * S;
        edi += r8;
        r10 += r9;
        r9 = c40;
        r10 *= fy;
    }
    /* bd5 */
    edi *= fx;
    int32_t c8 = r11;
    edi += r10;
    int32_t e0 = 2 * d0;
    edi += c3c;
    int32_t c0 = 2 * c20;
    if (!fl2) {
        if (r9 > 0) {
            for (;;) {
                if (ebx == r15) {
                    for (; esi != r12; esi += ystepv) if ((r = row_ins(s, xadj + ebx, esi))) return r;
                    return 0;
                }
                if (esi == r12) {
                    for (; ebx != r15; ebx += xstepv) if ((r = col_ins(s, ebx, yadj + esi))) return r;
                    return 0;
                }
                if (edi < 0 || r14 > c20) {
                    if ((r = col_ins(s, ebx, yadj + esi))) return r;
                    ebx += xstepv; edi += ebp; ebp += e0; r14 += c8;
                } else {
                    if ((r = row_ins(s, xadj + ebx, esi))) return r;
                    esi += ystepv; edi += r14; ebp += c8; r14 += c0;
                }
            }
        } else {
            for (;;) {
                if (ebx == r15) {
                    for (; esi != r12; esi += ystepv) if ((r = row_ins(s, xadj + ebx, esi))) return r;
                    return 0;
                }
                if (esi == r12) {
                    for (; ebx != r15; ebx += xstepv) if ((r = col_ins(s, ebx, yadj + esi))) return r;
                    return 0;
                }
                if (edi < 0 || ebp > d0) {
                    if ((r = row_ins(s, xadj + ebx, esi))) return r;
                    esi += ystepv; edi += r14; ebp += c8; r14 += c0;
                } else {
                    if ((r = col_ins(s, ebx, yadj + esi))) return r;
                    ebx += xstepv; edi += ebp; ebp += e0; r14 += c8;
                }
            }
        }
    }
    ebx += xadj; r15 += xadj;
    if (r9 > 0) {
        for (;;) {
            if (ebx == r15) break;
            if (esi == r12) return 0;
            if (edi >= 0 && r14 <= c20) {
                if ((r = row_ins(s, ebx, esi))) return r;
                edi += r14; esi += ystepv; ebp += c8; r14 += c0;
            } else {
                ebx += xstepv; edi += ebp; ebp += e0; r14 += c8;
            }
        }
    } else {
        for (;;) {
            if (ebx == r15) break;
            if (esi == r12) return 0;
            if (edi < 0 || ebp > d0) {
                if ((r = row_ins(s, ebx, esi))) return r;
                edi += r14; esi += ystepv; ebp += c8; r14 += c0;
            } else {
                ebx += xstepv; edi += ebp; ebp += e0; r14 += c8;
            }
        }
    }
    for (; esi != r12; esi += ystepv) if ((r = row_ins(s, ebx, esi))) return r;
    return 0;
}

/* rounded division (half away from zero); den==0 saturates */
static int32_t rdiv(int32_t den, int64_t num) {
    int64_t h = den / 2;
    int64_t n = ((den < 0) == (num < 0)) ? num + h : num - h;
    if (den == 0) return n < 0 ? (int32_t)0x80000000 : 0x7fffffff;
    return (int32_t)(n / den);
}

/* the vertex classification done before every segment (lines and curves).
 * Returns <0 when the segment is degenerate
 * (P2 == P1): the caller then emits it without touching P0/P1. */
static int pre_segment(SV *s, int32_t p2x, int32_t p2y) {
    int r;
    if ((s->p1y & 0x3f) == 0x20) {
        if (s->p1x == p2x && s->p1y == p2y) return -1;
        if (s->p0x == 0x7fffffff) { s->fdx = p2x; s->fdy = p2y; }
        else if ((r = vtx_y(s, p2x, p2y))) return r;
    }
    if (!(s->flags & 2) && (s->p1x & 0x3f) == 0x20) {
        if (s->p1x == p2x && s->p1y == p2y) return -1;
        if (s->p0x == 0x7fffffff) { s->fdx = p2x; s->fdy = p2y; }
        else if ((r = vtx_x(s, p2x, p2y))) return r;
    }
    s->p0x = s->p1x; s->p0y = s->p1y;
    s->p1x = p2x; s->p1y = p2y;
    return 0;
}

/* quadratic from (x0,y0) via (x1,y1) to (x2,y2) */
static int curve(SV *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
    int r;
    for (;;) {
        int32_t dxa = x1 - x0, dxb = x2 - x1, dya = y1 - y0, dyb = y2 - y1;
        if ((dya > 0 && dyb < 0) || (dya < 0 && dyb > 0)) {
            /* split at the y extremum */
            int32_t den = dya - dyb;
            int32_t ax = x0 + rdiv(den, (int64_t)dxa * dya);
            int32_t bx = rdiv(den, (int64_t)dxb * dya) + x1;
            int32_t mx = ax + rdiv(den, (int64_t)(bx - ax) * dya);
            int32_t my = rdiv(den, (int64_t)dya * dya) + y0;
            if ((r = curve(s, x0, y0, ax, my, mx, my))) return r;
            x0 = mx; y0 = my; x1 = bx; y1 = my;
            continue;
        }
        if ((dxa > 0 && dxb < 0) || (dxa < 0 && dxb > 0)) {
            /* split at the x extremum */
            int32_t den = dxa - dxb;
            int32_t ay = y0 + rdiv(den, (int64_t)dya * dxa);
            int32_t by = rdiv(den, (int64_t)dyb * dxa) + y1;
            int32_t my = rdiv(den, (int64_t)(by - ay) * dxa) + ay;
            int32_t mx = x0 + rdiv(den, (int64_t)dxa * dxa);
            if ((r = curve(s, x0, y0, mx, ay, mx, my))) return r;
            x0 = mx; y0 = my; x1 = mx; y1 = by;
            continue;
        }
        if (iabs32(x2 - x0) > 0xc80 || iabs32(y2 - y0) > 0xc80) {
            int32_t ay = (y0 + y1) >> 1, by = (y1 + y2) >> 1;
            int32_t ax = (x0 + x1) >> 1, bx = (x1 + x2) >> 1;
            int32_t my = (by + ay) >> 1, mx = (bx + ax) >> 1;
            if ((r = curve(s, x0, y0, ax, ay, mx, my))) return r;
            x0 = mx; y0 = my; x1 = bx; y1 = by;
            continue;
        }
        r = pre_segment(s, x2, y2);
        if (r > 0) return r;
        if (dya * dxb != dyb * dxa)
            return calc_spline(s, x0, y0, x1, y1, x2, y2);
        return calc_line(s, x0, y0, x2, y2);
    }
}

/* --- contour walk ---------------------------------------------------- */
static int walk(SV *s, const tts_outline *o) {
    int r;
    for (int c = 0; c < o->n_contours; c++) {
        int sp = o->start_pts ? o->start_pts[c] : c ? o->end_pts[c - 1] + 1 : 0, ep = o->end_pts[c];
        if (sp == ep) continue;
        const int32_t *X = o->x, *Y = o->y;
        int on_ep = o->tags[ep] & 1;
        int32_t sx, sy;          /* start point ([rsp+0x40/0x44]) */
        int i;                   /* index of the current point */
        int32_t cx, cy; int con; /* current point (ebp, r13, r12b) */
        int end = ep + 1;        /* r15 */
        if (on_ep) {
            sx = X[ep]; sy = Y[ep];
            i = sp; cx = X[sp]; cy = Y[sp]; con = o->tags[sp] & 1;
        } else {
            sx = X[ep - 1]; sy = Y[ep - 1];
            if (!(o->tags[ep - 1] & 1)) { sx = (sx + 1 + X[ep]) >> 1; sy = (sy + 1 + Y[ep]) >> 1; }
            end = ep;
            i = sp - 1; cx = X[ep]; cy = Y[ep]; con = 0;
        }
        s->p1x = sx; s->p1y = sy; s->p0x = 0x7fffffff;
        if ((s->flags & 6) == 4) add_pt(s, sx, sy);
        int32_t x0 = sx, y0 = sy;
        for (;;) {
            if (i >= end) break;
            if (con) {
                r = pre_segment(s, cx, cy);
                if (r > 0) return r;
                if ((r = calc_line(s, x0, y0, cx, cy))) return r;
                i++;
                x0 = cx; y0 = cy;
            } else {
                /* next point after the off-curve one (indices wrap through sp) */
                int ni = i + 1;
                int32_t nx = X[ni], ny = Y[ni];
                int32_t ex, ey;
                if (o->tags[ni] & 1) { ex = nx; ey = ny; i = ni + 1; }
                else { ex = (nx + 1 + cx) >> 1; ey = (ny + 1 + cy) >> 1; i = ni; }
                if ((r = curve(s, x0, y0, cx, cy, ex, ey))) return r;
                x0 = ex; y0 = ey;
            }
            if (i >= end) break;
            cx = X[i]; cy = Y[i]; con = o->tags[i] & 1;
        }
        /* closing vertex = the contour start point */
        if ((s->p1y & 0x3f) == 0x20) if ((r = vtx_y(s, s->fdx, s->fdy))) return r;
        if (!(s->flags & 2) && (s->p1x & 0x3f) == 0x20) if ((r = vtx_x(s, s->fdx, s->fdy))) return r;
    }
    return 0;
}

/* --- bitmap fill & dropout ------------------------------------------------------------ */
static int getpix(const SV *s, const tts_bitmap *b, int x, int y) {
    if (x < s->xmin || x >= s->xmax || y < s->ymin || y >= s->ymax) return 0;
    int c = x - s->xmin;
    return b->bits[(s->ymax - 1 - y) * b->pitch + (c >> 3)] & (0x80 >> (c & 7));
}
static int setpix(const SV *s, tts_bitmap *b, int x, int y) {
    if (x < s->xmin || x >= s->xmax || y < s->ymin || y >= s->ymax) return ERR_RANGE;
    int c = x - s->xmin;
    b->bits[(s->ymax - 1 - y) * b->pitch + (c >> 3)] |= 0x80 >> (c & 7);
    return 0;
}
static void span(tts_bitmap *b, uint8_t *row, int a, int z) {   /* [a, z] inclusive */
    (void)b;
    for (int c = a; c <= z; c++) row[c >> 3] |= 0x80 >> (c & 7);
}

/* crossings equal to x in row y (up and down lists, pairwise) */
static int rowcount(const SV *s, int x, int y) {
    if (y < s->ymin || y >= s->ymax) return 0;
    const xlist *u = &s->rows[L_UP][y - s->ymin], *d = &s->rows[L_DOWN][y - s->ymin];
    int n = 0;
    for (int i = 0; i < u->n; i++) { n += u->v[i] == (int16_t)x; n += i < d->n && d->v[i] == (int16_t)x; }
    return n;
}
/* crossings equal to y in column x */
static int colcount(const SV *s, int x, int y) {
    if (x < s->xmin || x >= s->xmax) return 0;
    const xlist *l = &s->cols[L_LEFT][x - s->xmin], *r = &s->cols[L_RIGHT][x - s->xmin];
    int n = 0;
    for (int i = 0; i < l->n; i++) { n += l->v[i] == (int16_t)y; n += i < r->n && r->v[i] == (int16_t)y; }
    return n;
}

static int smart_row(const SV *s, int y, uint16_t tu, uint16_t td, int *out);
static int smart_col(const SV *s, int x, uint16_t tl, uint16_t tr, int *out);


static int drop_row(SV *s, tts_bitmap *b, int e, uint16_t tu, uint16_t td, int y) {
    unsigned flags = s->flags;
    int lx = e - 1;
    if (flags & 1) {
        if (rowcount(s, e, y + 1) + colcount(s, e - 1, y + 1) + colcount(s, e, y + 1) < 2) return 0;
        if (rowcount(s, e, y - 1) + colcount(s, e - 1, y) + colcount(s, e, y) < 2) return 0;
    }
    if (e > s->xmin && getpix(s, b, e - 1, y)) return 0;
    if (e < s->xmax && getpix(s, b, e, y)) return 0;
    if (flags & 4) { int r = smart_row(s, y, tu, td, &lx); if (r) return r; }
    int x = lx < s->xmin ? s->xmin : lx;
    if (x >= s->xmax) x = s->xmax - 1;
    return setpix(s, b, x, y);
}


static int drop_col(SV *s, tts_bitmap *b, int x, int e, uint16_t tl, uint16_t tr) {
    unsigned flags = s->flags;
    if (e < s->ymin || e > s->ymax) return 0;
    if (flags & 1) {
        if (colcount(s, x - 1, e) + (e < s->ymax ? rowcount(s, x, e) : 0) + rowcount(s, x, e - 1) < 2) return 0;
        if (colcount(s, x + 1, e) + (e < s->ymax ? rowcount(s, x + 1, e) : 0) + rowcount(s, x + 1, e - 1) < 2) return 0;
    }
    if (e > s->ymin && getpix(s, b, x, e - 1)) return 0;
    if (e < s->ymax && getpix(s, b, x, e)) return 0;
    int ly = e - 1;
    if (flags & 4) { int r = smart_col(s, x, tl, tr, &ly); if (r) return r; }
    int y = ly < s->ymin ? s->ymin : ly;
    if (y >= s->ymax) y = s->ymax - 1;
    if (y < s->ymin || y >= s->ymax) return 0;
    return setpix(s, b, x, y);
}

int tts_imbalance;
static int fill_bitmap(SV *s, tts_bitmap *b) {
    for (int y = s->ymax - 1; y >= s->ymin; y--) {
        const xlist *u = &s->rows[L_UP][y - s->ymin], *d = &s->rows[L_DOWN][y - s->ymin];
        uint8_t *row = b->bits + (s->ymax - 1 - y) * b->pitch;
        /* balanced for any closed outline; degenerate contours lying exactly
         * on pixel centres can unbalance the lists, where DWrite reads past
         * the list into its neighbour - we just ignore the unmatched tail. */
        int n = u->n < d->n ? u->n : d->n;
        if (u->n != d->n) tts_imbalance++;
        for (int i = 0; i < n; i++) {
            int on = u->v[i] - s->xmin, off = d->v[i] - s->xmin;
            if (on < off) span(b, row, on, off - 1);
            else if (on > off) span(b, row, off, on - 1);
        }
    }
    if (s->flags & 2) return 0;
    int r;
    for (int y = s->ymax - 1; y >= s->ymin; y--) {
        const xlist *u = &s->rows[L_UP][y - s->ymin], *d = &s->rows[L_DOWN][y - s->ymin];
        if (u->n != d->n) tts_imbalance++;
        for (int i = 0; i < (u->n < d->n ? u->n : d->n); i++)
            if (u->v[i] == d->v[i])
                if ((r = drop_row(s, b, u->v[i], u->t[i], d->t[i], y))) return r;
    }
    for (int x = s->xmin; x < s->xmax; x++) {
        const xlist *l = &s->cols[L_LEFT][x - s->xmin], *rr = &s->cols[L_RIGHT][x - s->xmin];
        if (l->n != rr->n) tts_imbalance++;
        for (int i = (l->n < rr->n ? l->n : rr->n) - 1; i >= 0; i--)
            if (l->v[i] == rr->v[i])
                if ((r = drop_col(s, b, x, l->v[i], l->t[i], rr->t[i]))) return r;
    }
    return 0;
}

/* --- smart dropout (flags & 4) ------------------------------------------------------- */
#include "ttscan_smart.inc"

/* --- entry ------------------------------------------------------------------------- */
static void sv_free(SV *s) {
    for (int k = 0; k < 2; k++) {
        if (s->rows[k]) for (int i = 0; i < s->nrows; i++) { free(s->rows[k][i].v); free(s->rows[k][i].t); }
        if (s->cols[k]) for (int i = 0; i < s->ncols; i++) { free(s->cols[k][i].v); free(s->cols[k][i].t); }
        free(s->rows[k]); free(s->cols[k]);
    }
    free(s->px); free(s->py);
}

int tts_render(const tts_outline *o, unsigned flags, tts_bitmap *out) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < o->n_points; i++)
        if (o->tags[i] & 2) return TTS_ERR_CUBIC;   /* CFF path not ported */
    /* bounding box of all contours with more than one point */
    int32_t xmn = 0, xmx = 0, ymn = 0, ymx = 0;
    int first = 1;
    for (int c = 0; c < o->n_contours; c++) {
        int sp = o->start_pts ? o->start_pts[c] : c ? o->end_pts[c - 1] + 1 : 0, ep = o->end_pts[c];
        if (sp == ep) continue;
        if (first) { xmn = xmx = o->x[sp]; ymn = ymx = o->y[sp]; first = 0; }
        for (int i = sp; i <= ep; i++) {
            if (o->x[i] > xmx) xmx = o->x[i];
            if (o->x[i] < xmn) xmn = o->x[i];
            if (o->y[i] > ymx) ymx = o->y[i];
            if (o->y[i] < ymn) ymn = o->y[i];
        }
    }
    int left = (xmn + 0x1f) >> 6, bottom = (ymn + 0x1f) >> 6;
    int right = (xmx + 0x20) >> 6, top = (ymx + 0x20) >> 6;
    if (left != (int16_t)left || bottom != (int16_t)bottom || right != (int16_t)right ||
        top != (int16_t)top || top == 0x7fff || right == 0x7fff) return ERR_BBOX;
    int widened = 0;
    if (!first) {
        if (left == right) { right++; widened = 1; }
        if (bottom == top) { top++; widened = 1; }
    }
    out->top = top; out->left = left; out->bottom = bottom; out->right = right;
    int w = right - left, h = top - bottom;
    out->pitch = ((w + 31) >> 5) << 2;
    if (top <= bottom) return 0;                 /* empty */
    if (widened) flags &= 0xfffe;
    out->bits = calloc((size_t)h * out->pitch + 4, 1);

    SV s;
    memset(&s, 0, sizeof s);
    s.flags = flags;
    s.xmin = left; s.xmax = right; s.ymin = bottom; s.ymax = top;
    s.nrows = h; s.ncols = w;
    for (int k = 0; k < 2; k++) {
        s.rows[k] = calloc(h, sizeof(xlist));
        s.cols[k] = calloc(w > 0 ? w : 1, sizeof(xlist));
    }
    s.p0x = 0x7fffffff;
    int r = walk(&s, o);
    if (!r) r = fill_bitmap(&s, out);
    sv_free(&s);
    return r;
}

void tts_free(tts_bitmap *b) { free(b->bits); b->bits = NULL; }
