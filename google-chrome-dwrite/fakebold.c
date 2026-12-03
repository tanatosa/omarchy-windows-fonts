/* fakebold.c: the outline Chrome on Windows strokes for fake bold.
 *
 * DWriteFontTypeface draws synthetic bold (and any stroke-and-fill text) from
 * IDWriteFontFace::GetGlyphRunOutline: the unhinted outline, design units scaled by
 * emSize / unitsPerEm in float, every quadratic handed over as a float32 cubic
 * (weights 2/3 = 0x3f2aaaaa, 1/3 = 0x3eaaaaab), which SkDWriteGeometrySink turns back
 * into a quad when check_quadratic passes, dropping zero-length segments.
 *
 * chromium-dwrite does this in SkTypeface_fontations.cpp (dw_outline) on the design-unit
 * path Fontations draws at size = unitsPerEm. Google's binary cannot be asked for that
 * path, so it is rebuilt here from the glyf table with the same arithmetic: skrifa's
 * unhinted FreeType-style scaler (26.6 points, 16.16 component transforms), read-fonts'
 * contour walk (ScanBackward start, truncating 26.6 midpoints) and Skia's
 * VerbsPointsPen (y flipped, repeated points dropped). Steps are kept in separate
 * statements and the file is built with -ffp-contract=off, so float rounding matches. */
#include "fakebold.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { V_MOVE = 0, V_LINE = 1, V_QUAD = 2, V_CUBIC = 4, V_CLOSE = 5 };

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ---- font tables ---------------------------------------------------------- */

typedef struct {
    const uint8_t *glyf, *loca;
    size_t glyf_len, loca_len;
    int long_loca;
    unsigned ng, upem;
} font;

static bool table(const uint8_t *d, size_t size, size_t dir, uint32_t tag, const uint8_t **p, size_t *len) {
    if (dir + 12 > size) return false;
    unsigned n = be16(d + dir + 4);
    if (dir + 12 + (size_t)n * 16 > size) return false;
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *r = d + dir + 12 + (size_t)i * 16;
        if (be32(r) != tag) continue;
        size_t off = be32(r + 8), l = be32(r + 12);
        if (off > size || l > size - off) return false;
        *p = d + off;
        *len = l;
        return true;
    }
    return false;
}

static bool font_init(font *f, const uint8_t *d, size_t size, int ttc) {
    size_t dir = 0;
    if (size < 12) return false;
    if (be32(d) == 0x74746366) { /* 'ttcf' */
        if (ttc < 0 || 12 + (size_t)ttc * 4 + 4 > size || (unsigned)ttc >= be32(d + 8)) return false;
        dir = be32(d + 12 + (size_t)ttc * 4);
    } else if (ttc != 0) {
        return false;
    }
    const uint8_t *head, *maxp;
    size_t hl, ml;
    if (!table(d, size, dir, 0x68656164, &head, &hl) || hl < 54 || /* head */
        !table(d, size, dir, 0x6d617870, &maxp, &ml) || ml < 6 ||  /* maxp */
        !table(d, size, dir, 0x676c7966, &f->glyf, &f->glyf_len) || /* glyf */
        !table(d, size, dir, 0x6c6f6361, &f->loca, &f->loca_len))   /* loca */
        return false;
    f->upem = be16(head + 18);
    f->long_loca = be16(head + 50) != 0;
    f->ng = be16(maxp + 4);
    return f->upem != 0;
}

static bool glyph_data(const font *f, unsigned gid, const uint8_t **p, size_t *len) {
    size_t a, b;
    if (gid >= f->ng) return false;
    if (f->long_loca) {
        if ((size_t)(gid + 2) * 4 > f->loca_len) return false;
        a = be32(f->loca + (size_t)gid * 4), b = be32(f->loca + (size_t)gid * 4 + 4);
    } else {
        if ((size_t)(gid + 2) * 2 > f->loca_len) return false;
        a = (size_t)be16(f->loca + (size_t)gid * 2) * 2, b = (size_t)be16(f->loca + (size_t)gid * 2 + 2) * 2;
    }
    if (b < a || b > f->glyf_len) return false;
    *p = f->glyf + a;
    *len = b - a;
    return true;
}

/* ---- glyph points: skrifa FreeTypeScaler, unhinted, size = upem ------------
 * The scale is 64 in 16.16, so simple-glyph points are design units in 26.6 exactly. */

typedef struct {
    int32_t *x, *y; /* 26.6 */
    uint8_t *on;
    int np, pcap;
    int *ends;
    int nc, ccap;
} points;

static bool grow(void **p, int *cap, int need, size_t elt) {
    if (need <= *cap) return true;
    int c = *cap ? *cap : 64;
    while (c < need) c *= 2;
    void *n = realloc(*p, (size_t)c * elt);
    if (!n) return false;
    *p = n;
    *cap = c;
    return true;
}

static bool add_points(points *P, int n) {
    /* the three arrays share one capacity: it is only raised once all have grown */
    int need = P->np + n, c1 = P->pcap, c2 = P->pcap, c3 = P->pcap;
    if (!grow((void **)&P->x, &c1, need, sizeof *P->x) || !grow((void **)&P->y, &c2, need, sizeof *P->y) ||
        !grow((void **)&P->on, &c3, need, 1))
        return false;
    P->pcap = c1;
    return true;
}

static int32_t fixmul(int32_t a, int32_t b) { /* font-types Fixed * Fixed */
    int64_t ab = (int64_t)a * b;
    return (int32_t)((ab + 0x8000 - (ab < 0)) >> 16);
}

enum {
    ARG_1_AND_2_ARE_WORDS = 0x1, ARGS_ARE_XY_VALUES = 0x2, WE_HAVE_A_SCALE = 0x8,
    MORE_COMPONENTS = 0x20, WE_HAVE_AN_X_AND_Y_SCALE = 0x40, WE_HAVE_A_TWO_BY_TWO = 0x80,
    SCALED_COMPONENT_OFFSET = 0x800, UNSCALED_COMPONENT_OFFSET = 0x1000,
};

static bool load(const font *f, unsigned gid, int depth, points *P) {
    const uint8_t *g;
    size_t len;
    if (depth > 64 ||  /* read-fonts MAX_RECURSION_DEPTH */
         !glyph_data(f, gid, &g, &len)) return false;
    if (len == 0) return true;
    if (len < 10) return false;
    const uint8_t *end = g + len;
    int nc = (int16_t)be16(g);
    if (nc >= 0) {
        const uint8_t *p = g + 10;
        if (p + (size_t)nc * 2 + 2 > end) return false;
        int np = nc ? be16(p + (size_t)(nc - 1) * 2) + 1 : 0;
        int base = P->np;
        if (!grow((void **)&P->ends, &P->ccap, P->nc + nc, sizeof *P->ends) || !add_points(P, np)) return false;
        for (int i = 0; i < nc; i++) P->ends[P->nc + i] = base + be16(p + (size_t)i * 2);
        p += (size_t)nc * 2;
        p += 2 + be16(p); /* instructions */
        uint8_t *fl = P->on + base;
        for (int i = 0; i < np;) {
            if (p >= end) return false;
            uint8_t c = *p++;
            int rep = 1;
            if (c & 8) {
                if (p >= end) return false;
                rep += *p++;
            }
            for (; rep-- && i < np; i++) fl[i] = c;
        }
        int32_t v = 0;
        for (int i = 0; i < np; i++) {
            uint8_t c = fl[i];
            if (c & 2) {
                if (p >= end) return false;
                v += (c & 0x10) ? *p : -(int32_t)*p;
                p++;
            } else if (!(c & 0x10)) {
                if (p + 2 > end) return false;
                v += (int16_t)be16(p);
                p += 2;
            }
            P->x[base + i] = v * 64;
        }
        v = 0;
        for (int i = 0; i < np; i++) {
            uint8_t c = fl[i];
            if (c & 4) {
                if (p >= end) return false;
                v += (c & 0x20) ? *p : -(int32_t)*p;
                p++;
            } else if (!(c & 0x20)) {
                if (p + 2 > end) return false;
                v += (int16_t)be16(p);
                p += 2;
            }
            P->y[base + i] = v * 64;
        }
        for (int i = 0; i < np; i++) {
            if (!(fl[i] & 1) && (fl[i] & 0x80)) return false; /* cubic off-curve point: not handled */
            fl[i] &= 1;
        }
        P->np += np;
        P->nc += nc;
        return true;
    }

    /* composite */
    const int point_base = P->np;
    const uint8_t *p = g + 10;
    uint16_t flags;
    do {
        if (p + 4 > end) return false;
        flags = be16(p);
        unsigned child = be16(p + 2);
        p += 4;
        int32_t a1, a2;
        if (flags & ARG_1_AND_2_ARE_WORDS) {
            if (p + 4 > end) return false;
            if (flags & ARGS_ARE_XY_VALUES) a1 = (int16_t)be16(p), a2 = (int16_t)be16(p + 2);
            else a1 = be16(p), a2 = be16(p + 2);
            p += 4;
        } else {
            if (p + 2 > end) return false;
            if (flags & ARGS_ARE_XY_VALUES) a1 = (int8_t)p[0], a2 = (int8_t)p[1];
            else a1 = p[0], a2 = p[1];
            p += 2;
        }
        /* F2Dot14 -> Fixed */
        int32_t xx = 0x10000, yx = 0, xy = 0, yy = 0x10000;
        if (flags & WE_HAVE_A_SCALE) {
            if (p + 2 > end) return false;
            xx = yy = (int16_t)be16(p) * 4;
            p += 2;
        } else if (flags & WE_HAVE_AN_X_AND_Y_SCALE) {
            if (p + 4 > end) return false;
            xx = (int16_t)be16(p) * 4, yy = (int16_t)be16(p + 2) * 4;
            p += 4;
        } else if (flags & WE_HAVE_A_TWO_BY_TWO) {
            if (p + 8 > end) return false;
            xx = (int16_t)be16(p) * 4, yx = (int16_t)be16(p + 2) * 4;
            xy = (int16_t)be16(p + 4) * 4, yy = (int16_t)be16(p + 6) * 4;
            p += 8;
        }
        const int start = P->np;
        if (!load(f, child, depth + 1, P)) return false;
        const int stop = P->np;
        const bool have_xform = flags & (WE_HAVE_A_SCALE | WE_HAVE_AN_X_AND_Y_SCALE | WE_HAVE_A_TWO_BY_TWO);
        if (have_xform)
            for (int i = start; i < stop; i++) {
                int32_t px = P->x[i], py = P->y[i];
                P->x[i] = (int32_t)((uint32_t)fixmul(px, xx) + (uint32_t)fixmul(py, xy));
                P->y[i] = (int32_t)((uint32_t)fixmul(px, yx) + (uint32_t)fixmul(py, yy));
            }
        int32_t ox, oy;
        if (flags & ARGS_ARE_XY_VALUES) {
            int32_t x = a1, y = a2;
            if (have_xform &&
                (flags & (SCALED_COMPONENT_OFFSET | UNSCALED_COMPONENT_OFFSET)) == SCALED_COMPONENT_OFFSET) {
                int32_t a = abs(xx), b = abs(xy);
                int32_t hx = a > b ? a + ((3 * b) >> 3) : b + ((3 * a) >> 3);
                a = abs(yy), b = abs(yx);
                int32_t hy = a > b ? a + ((3 * b) >> 3) : b + ((3 * a) >> 3);
                x = fixmul(x, hx);
                y = fixmul(y, hy);
            }
            ox = fixmul(x, 64 << 16), oy = fixmul(y, 64 << 16); /* Scale26Dot6::apply */
        } else {
            long bi = (long)point_base + a1, ci = (long)start + a2;
            if (bi >= P->np || ci >= P->np) return false;
            ox = P->x[bi] - P->x[ci], oy = P->y[bi] - P->y[ci];
        }
        if (ox || oy)
            for (int i = start; i < stop; i++) P->x[i] += ox, P->y[i] += oy;
    } while (flags & MORE_COMPONENTS);
    return true;
}

/* ---- paths ------------------------------------------------------------------ */

static bool path_push(fb_path *o, int verb, const float *pts, int n) {
    int need = o->npts + n;
    if (!grow((void **)&o->verbs, &o->vcap, o->nverbs + 1, 1) ||
        (n && !grow((void **)&o->pts, &o->pcap, need, 2 * sizeof(float))))
        return false;
    o->verbs[o->nverbs++] = (uint8_t)verb;
    memcpy(o->pts + 2 * o->npts, pts, (size_t)n * 2 * sizeof(float));
    o->npts = need;
    return true;
}

/* Skia's VerbsPointsPen (src/ports/fontations/src/verbs_points_pen.rs) */
typedef struct {
    fb_path *out;
    bool started, ok;
    float cx, cy;
} pen;

static void pen_going_to(pen *P, float x, float y) {
    if (!P->started) {
        P->started = true;
        float m[2] = {P->cx, P->cy};
        P->ok &= path_push(P->out, V_MOVE, m, 1);
    }
    P->cx = x, P->cy = y;
}
static void pen_close(pen *P) {
    fb_path *o = P->out;
    if (o->nverbs && o->verbs[o->nverbs - 1] != V_CLOSE) P->ok &= path_push(o, V_CLOSE, NULL, 0);
}
static void pen_move(pen *P, float x, float y) {
    if (P->started) {
        pen_close(P);
        P->started = false;
    }
    P->cx = x, P->cy = -y;
}
static void pen_line(pen *P, float x, float y) {
    float p[2] = {x, -y};
    if (P->cx != p[0] || P->cy != p[1]) {
        pen_going_to(P, p[0], p[1]);
        P->ok &= path_push(P->out, V_LINE, p, 1);
    }
}
static void pen_quad(pen *P, float x0, float y0, float x, float y) {
    float p[4] = {x0, -y0, x, -y};
    if (P->cx != p[0] || P->cy != p[1] || P->cx != p[2] || P->cy != p[3]) {
        pen_going_to(P, p[2], p[3]);
        P->ok &= path_push(P->out, V_QUAD, p, 2);
    }
}

/* read-fonts outline_to_path (FreeType style: ScanBackward) on 26.6 points */
static float f26(int32_t v) { return (float)v * (1.0f / 64.0f); }
static int32_t mid26(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b) / 2; }

static bool contours_to_path(const points *P, pen *pn) {
    int base = 0;
    for (int c = 0; c < P->nc; c++) {
        int e = P->ends[c];
        if (e < base || e >= P->np) return false;
        int len = e - base + 1;
        const int32_t *X = P->x + base, *Y = P->y + base;
        const uint8_t *ON = P->on + base;
        int32_t sx, sy;
        int from, count;
        if (ON[0]) {
            sx = X[0], sy = Y[0], from = 1, count = len - 1;
        } else if (ON[len - 1]) {
            sx = X[len - 1], sy = Y[len - 1], from = 0, count = len - 1;
        } else {
            sx = mid26(X[len - 1], X[0]), sy = mid26(Y[len - 1], Y[0]), from = 0, count = len;
        }
        pen_move(pn, f26(sx), f26(sy));
        bool pend = false;
        int32_t qx = 0, qy = 0;
        for (int k = 0; k <= count; k++) {
            int32_t x, y;
            bool on;
            if (k < count) {
                int i = (from + k) % len;
                x = X[i], y = Y[i], on = ON[i];
            } else { /* finish: back to the start point, on-curve */
                if (!pend) break;
                x = sx, y = sy, on = true;
            }
            if (!pend) {
                if (on) pen_line(pn, f26(x), f26(y));
                else pend = true, qx = x, qy = y;
            } else if (!on) {
                pen_quad(pn, f26(qx), f26(qy), f26(mid26(qx, x)), f26(mid26(qy, y)));
                qx = x, qy = y;
            } else {
                pen_quad(pn, f26(qx), f26(qy), f26(x), f26(y));
                pend = false;
            }
        }
        pen_close(pn);
        base = e + 1;
    }
    return pn->ok;
}

/* ---- chromium-dwrite dw_outline ---------------------------------------------- */

static uint32_t biased(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return (u & 0x80000000u) ? ~u + 1 : (u | 0x80000000u);
}
static bool is_nan(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return (u & 0x7f800000u) == 0x7f800000u && (u & 0x7fffffu);
}
static bool almost_equal(float a, float b) { /* SkFloatingPoint<float, 10>::AlmostEquals */
    if (is_nan(a) || is_nan(b)) return false;
    uint32_t x = biased(a), y = biased(b);
    return (x >= y ? x - y : y - x) <= 10;
}
static bool dw_mid(float p0, float p1, float p2, float p3, float *mid) {
    float d10 = p1 - p0;
    float d23 = p2 - p3;
    float a = d10 * 3;
    a = a / 2;
    float m = p0 + a;
    float b = d23 * 3;
    b = b / 2;
    float n = b + p3;
    *mid = m;
    return almost_equal(m, n);
}

typedef struct {
    fb_path *out;
    bool started, ok;
    float cx, cy;
} builder;

static void b_going_to(builder *B, float x, float y) {
    if (!B->started) {
        B->started = true;
        float m[2] = {B->cx, B->cy};
        B->ok &= path_push(B->out, V_MOVE, m, 1);
    }
    B->cx = x, B->cy = y;
}
static void b_close(builder *B) { /* SkPathBuilder::close */
    fb_path *o = B->out;
    if (o->nverbs && o->verbs[o->nverbs - 1] != V_CLOSE) B->ok &= path_push(o, V_CLOSE, NULL, 0);
}

static bool dw_outline(const fb_path *src, float em, float upem, fb_path *dst) {
    float k1, k2;
    const uint32_t k1bits = 0x3eaaaaab, k2bits = 0x3f2aaaaa;
    memcpy(&k1, &k1bits, 4);
    memcpy(&k2, &k2bits, 4);
    const float k = em / upem;
    builder B = {dst, false, true, 0, 0};
    const float *pt = src->pts;
    for (int v = 0; v < src->nverbs; v++) {
        switch (src->verbs[v]) {
        case V_MOVE:
            if (B.started) b_close(&B);
            B.started = false;
            B.cx = pt[0] * k, B.cy = pt[1] * k;
            pt += 2;
            break;
        case V_LINE: {
            float p[2] = {pt[0] * k, pt[1] * k};
            pt += 2;
            if (p[0] != B.cx || p[1] != B.cy) {
                b_going_to(&B, p[0], p[1]);
                B.ok &= path_push(dst, V_LINE, p, 1);
            }
            break;
        }
        case V_QUAD: {
            float qx = pt[0] * k, qy = pt[1] * k, x3 = pt[2] * k, y3 = pt[3] * k;
            pt += 4;
            float x0 = B.cx, y0 = B.cy, a, b;
            a = qx * k2, b = x0 * k1;
            float c1x = a + b;
            a = qy * k2, b = y0 * k1;
            float c1y = a + b;
            a = qx * k2, b = x3 * k1;
            float c2x = a + b;
            a = qy * k2, b = y3 * k1;
            float c2y = a + b;
            if (c1x == B.cx && c1y == B.cy && c2x == B.cx && c2y == B.cy && x3 == B.cx && y3 == B.cy) break;
            b_going_to(&B, x3, y3);
            float mx, my;
            if (dw_mid(x0, c1x, c2x, x3, &mx) && dw_mid(y0, c1y, c2y, y3, &my)) {
                float q[4] = {mx, my, x3, y3};
                B.ok &= path_push(dst, V_QUAD, q, 2);
            } else {
                float c[6] = {c1x, c1y, c2x, c2y, x3, y3};
                B.ok &= path_push(dst, V_CUBIC, c, 3);
            }
            break;
        }
        case V_CLOSE:
            if (B.started) b_close(&B);
            B.started = false;
            break;
        default:
            return false;
        }
    }
    if (B.started) b_close(&B);
    return B.ok;
}

/* ---- entry --------------------------------------------------------------------- */

void fb_path_free(fb_path *p) {
    free(p->verbs);
    free(p->pts);
    memset(p, 0, sizeof *p);
}

int fb_outline(const uint8_t *data, size_t size, int ttc, unsigned gid, float em, fb_path *out) {
    memset(out, 0, sizeof *out);
    font f;
    if (!font_init(&f, data, size, ttc)) return -1;
    points P = {0};
    fb_path design = {0};
    pen pn = {&design, false, true, 0, 0};
    int r = -1;
    if (load(&f, gid, 0, &P) && contours_to_path(&P, &pn) && dw_outline(&design, em, (float)f.upem, out)) r = 0;
    free(P.x);
    free(P.y);
    free(P.on);
    free(P.ends);
    fb_path_free(&design);
    if (r) fb_path_free(out);
    return r;
}

/* ---- line metrics ----------------------------------------------------------- */

/* DirectWrite's DWRITE_FONT_METRICS, as Chrome on Windows gets them: unless OS/2
 * USE_TYPO_METRICS is set, ascent/descent are usWinAscent/usWinDescent and the line gap is
 * GDI's external leading, max(0, hhea (ascender - descender + lineGap) - win height).
 * Fontations uses hhea, which differs for e.g. Calibri and Consolas. Variable fonts
 * (fvar) are left alone. Returns 0 if out holds the DirectWrite values (font units). */
int fb_line_metrics(const uint8_t *d, size_t size, int ttc, fb_line *out) {
    size_t dir = 0;
    if (size < 12) return 1;
    if (be32(d) == 0x74746366) { /* 'ttcf' */
        if (ttc < 0 || 12 + (size_t)ttc * 4 + 4 > size || (unsigned)ttc >= be32(d + 8)) return 1;
        dir = be32(d + 12 + (size_t)ttc * 4);
    } else if (ttc != 0) {
        return 1;
    }
    const uint8_t *head, *os2, *hhea, *fvar;
    size_t hl, ol, hhl, fl;
    if (table(d, size, dir, 0x66766172, &fvar, &fl)) return 1;                      /* fvar */
    if (!table(d, size, dir, 0x68656164, &head, &hl) || hl < 54 ||                 /* head */
        !table(d, size, dir, 0x4f532f32, &os2, &ol) || ol < 78 ||                  /* OS/2 */
        !table(d, size, dir, 0x68686561, &hhea, &hhl) || hhl < 12)                 /* hhea */
        return 1;
    if (be16(os2 + 62) & (1 << 7)) return 1; /* USE_TYPO_METRICS: Fontations agrees */
    int upem = be16(head + 18), wa = be16(os2 + 74), wd = be16(os2 + 76);
    if (upem < 16 || wa + wd <= 0) return 1;
    int hh = (int16_t)be16(hhea + 4) - (int16_t)be16(hhea + 6) + (int16_t)be16(hhea + 8);
    out->upem = upem;
    out->ascent = wa;
    out->descent = wd;
    out->line_gap = hh - wa - wd > 0 ? hh - wa - wd : 0;
    return 0;
}
