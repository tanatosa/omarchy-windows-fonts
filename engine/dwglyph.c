/* dwglyph.c - see dwglyph.h */
#include "dwglyph.h"
#include "ttengine.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define NSIZES 12

/* DWrite sampling grids, as Chrome's Skia (SkScalerContext_DW) requests them:
 * rendering mode NATURAL_SYMMETRIC or NATURAL x antialias mode CLEARTYPE or GRAYSCALE.
 * ctflags = RenderingFlags (0x01 hinting | 0x80 symmetric) as stored at GGS+0x1c0. */
enum { G_CT_SYM, G_CT_NAT, G_GRAY_SYM, G_GRAY_NAT };
static const struct { int xos, yos; unsigned ctflags; } grids[] = {
    { 6, 5, 0x71 },   /* ClearType, natural symmetric: 6x5, classic filter, rows 4,9,10,9,4 */
    { 6, 1, 0x51 },   /* ClearType, natural: 6x1, classic filter, (n*255+3)/6 */
    { 4, 4, 0xf1 },   /* grayscale, natural symmetric: 4x4 box, (n*255+8)>>4 */
    { 8, 1, 0xd1 },   /* grayscale, natural: 8x1 box, (n*255+4)/8 */
};

typedef struct {
    int32_t ppem16;
    int grid;
    unsigned long used;
    tte_mask_cfg cfg;
} sized;

struct dwg_font {
    const uint8_t *data;
    size_t size;
    int index;
    int nglyphs;
    int hinted;              /* maxp.maxSizeOfInstructions != 0 (Skia is_hinted) */
    int gasp_n;              /* gasp version 1 ranges (0: none / version 0 / bad) */
    uint16_t gasp_max[64], gasp_flags[64];
    sized sz[NSIZES];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long tick;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* offset of the sfnt table directory for face_index, or -1 on error */
static long sfnt_dir(const uint8_t *d, size_t n, int index) {
    if (n < 12 || index < 0) return -1;
    if (be32(d) == 0x74746366) {                               /* 'ttcf' */
        if (n < 16 || (uint32_t)index >= be32(d + 8) || 12 + 4 * (size_t)index + 4 > n) return -1;
        size_t off = be32(d + 12 + 4 * (size_t)index);
        return off + 12 <= n ? (long)off : -1;
    }
    return index == 0 ? 0 : -1;
}

/* table data and length, or NULL */
static const uint8_t *find_table(const uint8_t *d, size_t n, size_t dir, uint32_t tag, size_t *len) {
    unsigned nt = be16(d + dir + 4);
    if (dir + 12 + 16 * (size_t)nt > n) return NULL;
    for (unsigned i = 0; i < nt; i++) {
        const uint8_t *r = d + dir + 12 + 16 * i;
        if (be32(r) != tag) continue;
        size_t off = be32(r + 8), l = be32(r + 12);
        if (off > n || l > n - off) return NULL;
        if (len) *len = l;
        return d + off;
    }
    return NULL;
}
static int has_table(const uint8_t *d, size_t n, size_t dir, uint32_t tag) {
    return find_table(d, n, dir, tag, NULL) != NULL;
}

dwg_font *dwg_font_open(const uint8_t *data, size_t size, int face_index) {
    long dl = sfnt_dir(data, size, face_index);
    if (dl < 0) return NULL;
    size_t dir = (size_t)dl;
    uint32_t ver = be32(data + dir);
    if (ver != 0x00010000 && ver != 0x74727565) return NULL;   /* TrueType outlines only */
    if (!has_table(data, size, dir, 0x676c7966) ||              /* glyf */
        !has_table(data, size, dir, 0x6c6f6361) ||              /* loca */
        has_table(data, size, dir, 0x67766172))                 /* gvar: variable fonts not ported */
        return NULL;
    pthread_mutex_lock(&lock);
    tte_font *t = tte_open(data, size, face_index);
    int ng = t ? tte_glyph_count(t) : 0;
    if (t) tte_close(t);
    pthread_mutex_unlock(&lock);
    if (!t || ng <= 0) return NULL;
    dwg_font *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->data = data; f->size = size; f->index = face_index; f->nglyphs = ng;
    size_t l;
    const uint8_t *m = find_table(data, size, dir, 0x6d617870, &l);          /* maxp */
    f->hinted = m && l >= 32 && be32(m) == 0x00010000 && be16(m + 26) != 0;
    const uint8_t *g = find_table(data, size, dir, 0x67617370, &l);          /* gasp */
    if (g && l >= 4 && be16(g) == 1) {           /* Skia only uses ranges of version 1 here */
        unsigned nr = be16(g + 2);
        if (nr <= 1024 && 4 + 4 * (size_t)nr <= l)
            for (unsigned i = 0; i < nr && f->gasp_n < 64; i++, f->gasp_n++) {
                f->gasp_max[f->gasp_n] = be16(g + 4 + 4 * i);
                f->gasp_flags[f->gasp_n] = be16(g + 6 + 4 * i);
            }
        if (!f->gasp_n) f->gasp_n = -1;          /* version 1 table without a usable range */
    }
    return f;
}

int dwg_glyph_count(const dwg_font *f) { return f->nglyphs; }

/* SkScalerContext_DW's rendering-mode choice (no embedded bitmaps):
 * gasp version 1 range for round(size) -> SYMMETRIC_SMOOTHING ? symmetric : natural;
 * else size > 20 or no hints -> symmetric; else natural at the 1/64-rounded size. */
static int pick_grid(const dwg_font *f, double *ppem, int gray) {
    double gdi = floor(*ppem * 64.0 + 0.5) / 64.0;
    if (gdi == 0) gdi = 1;
    int sym;
    if (f->gasp_n > 0) {
        int sz = (int)floor(gdi + 0.5), lo = -1, found = 0;
        sym = 1;
        for (int i = 0; i < f->gasp_n; i++) {
            if (lo < sz && sz <= f->gasp_max[i]) { sym = (f->gasp_flags[i] & 8) != 0; found = 1; break; }
            lo = f->gasp_max[i];
        }
        if (!found) goto nogasp;
    } else {
    nogasp:
        if (*ppem > 20 || !f->hinted) sym = 1;
        else { sym = 0; *ppem = gdi; }
    }
    return gray ? (sym ? G_GRAY_SYM : G_GRAY_NAT) : (sym ? G_CT_SYM : G_CT_NAT);
}

/* caller holds lock */
static tte_mask_cfg *get_size(dwg_font *f, double ppem, int grid) {
    int32_t p16 = (int32_t)lround(ppem * 65536);
    sized *victim = &f->sz[0];
    for (int i = 0; i < NSIZES; i++) {
        sized *s = &f->sz[i];
        if (s->cfg.font && s->ppem16 == p16 && s->grid == grid) { s->used = ++tick; return &s->cfg; }
        if (!s->cfg.font) { victim = s; break; }
        if (s->used < victim->used) victim = s;
    }
    if (victim->cfg.font) tte_close(victim->cfg.font);
    memset(victim, 0, sizeof *victim);
    tte_font *t = tte_open(f->data, f->size, f->index);
    if (!t) return NULL;
    victim->ppem16 = p16;
    victim->grid = grid;
    victim->used = ++tick;
    victim->cfg.font = t;
    victim->cfg.ppem = p16 / 65536.0;
    victim->cfg.xos = grids[grid].xos;
    victim->cfg.yos = grids[grid].yos;
    victim->cfg.ctflags = grids[grid].ctflags;
    return &victim->cfg;
}

static long floordiv(long a, long b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

static const int vw5[5] = { 4, 9, 10, 9, 4 };

int dwg_render(dwg_font *f, double ppem, unsigned gid, double fx, double fy, int mode,
               dwg_image *out) {
    memset(out, 0, sizeof *out);
    if (!f || gid >= (unsigned)f->nglyphs || !(ppem > 0.5) || ppem > 2048) return -1;
    const int gray = mode == DWG_GRAY;
    int grid = pick_grid(f, &ppem, gray);
    const char *force = getenv("DWG_GRID");       /* debug: 0..3 overrides the choice */
    if (force && *force >= '0' && *force <= '3' && (force[0] - '0' >= G_GRAY_SYM) == gray) grid = force[0] - '0';
    const int XOS = grids[grid].xos, YOS = grids[grid].yos;
    tts_bitmap tb;
    pthread_mutex_lock(&lock);
    tte_mask_cfg *c = get_size(f, ppem, grid);
    int r = c ? tte_glyph_mask(c, gid, 0.0, &tb) : -1;
    pthread_mutex_unlock(&lock);
    if (r) return r;
    out->channels = gray || mode == DWG_GRAY_FROM_LCD ? 1 : 3;
    if (!tb.bits || tb.right <= tb.left || tb.top <= tb.bottom) { tts_free(&tb); return 0; }

    /* filter margin: classic ClearType windows reach 2 samples past the pixel */
    const int ext = gray ? 0 : 2;
    fx -= floor(fx); fy -= floor(fy);
    long ssh = (long)floor(fx * XOS + 0.5);        /* DWrite whole-sample origin rounding */
    long vsh = (long)floor(fy * YOS + 0.5);        /* (half up, GlyphRunAnalysis ctor) */
    long sx0 = tb.left + ssh, sx1 = tb.right - 1 + ssh;        /* sample columns */
    long sy0 = tb.bottom + vsh, sy1 = tb.top - 1 + vsh;        /* sample rows, y up */
    long px0 = -floordiv(-(sx0 - ext - (XOS - 1)), XOS);
    long px1 = floordiv(sx1 + ext, XOS);
    long py0 = floordiv(sy0, YOS), py1 = floordiv(sy1, YOS);           /* pixel rows, y up */
    int w = (int)(px1 - px0 + 1), h = (int)(py1 - py0 + 1), ch = gray ? 1 : 3;
    uint8_t *buf = calloc((size_t)w * h * ch, 1);
    if (!buf) { tts_free(&tb); return -1; }
    int any = 0;
    for (int row = 0; row < h; row++) {
        long pup = py1 - row;                                  /* this pixel row, y up */
        for (int x = 0; x < w; x++) {
            long px = px0 + x;
            for (int c3 = 0; c3 < ch; c3++) {
                long st = px * XOS - ext + c3 * ext;           /* first sample of the window */
                int sum = 0;
                for (int k = 0; k < YOS; k++) {
                    long sup = pup * YOS + k - vsh;            /* sample row in mask coords */
                    if (sup < tb.bottom || sup >= tb.top) continue;
                    const uint8_t *src = tb.bits + (size_t)(tb.top - 1 - sup) * tb.pitch;
                    int rs = 0;
                    for (int s = 0; s < XOS; s++) {
                        long mx = st + s - ssh - tb.left;      /* mask column */
                        if (mx >= 0 && mx < tb.right - tb.left && (src[mx >> 3] & (0x80 >> (mx & 7)))) rs++;
                    }
                    sum += grid == G_CT_SYM ? vw5[YOS - 1 - k] * rs : rs;
                }
                uint8_t a;
                switch (grid) {
                case G_CT_SYM:   a = (uint8_t)((sum * 255 + 108) / 216); break;
                case G_CT_NAT:   a = (uint8_t)((sum * 255 + 3) / 6); break;
                case G_GRAY_SYM: a = (uint8_t)((sum * 255 + 8) >> 4); break;
                default:         a = (uint8_t)((sum * 255 + 4) / 8); break;
                }
                int o = mode == DWG_LCD_BGR ? 2 - c3 : c3;
                buf[((size_t)row * w + x) * ch + o] = a;
                any |= a;
            }
        }
    }
    tts_free(&tb);
    if (!any) { free(buf); return 0; }
    if (mode == DWG_GRAY_FROM_LCD)                     /* Skia RGBToA8, in place */
        for (size_t i = 0; i < (size_t)w * h; i++)
            buf[i] = (uint8_t)((buf[3 * i] + buf[3 * i + 1] + buf[3 * i + 2]) / 3);
    out->left = (int)px0; out->top = (int)(py1 + 1);
    out->width = w; out->rows = h; out->buf = buf;
    return 0;
}

void dwg_image_free(dwg_image *img) {
    free(img->buf);
    img->buf = NULL;
}
