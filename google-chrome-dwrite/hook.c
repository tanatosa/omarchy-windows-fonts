/* libchrome-dwrite.so: Windows (DirectWrite) text rendering for Google Chrome.
 *
 * Preloaded into Chrome by its launcher (see google-chrome-dwrite). At load time it
 * reads the hook points that chrome-dwrite-locate found for this exact Chrome build
 * (/var/lib/google-chrome-dwrite/<build-id>.conf) and patches them in memory:
 *
 *   SkFontationsScalerContext::generateMetrics / generateImage (vtable slots 2, 3):
 *       plain TrueType glyphs get their image from the DirectWrite-compatible engine
 *       (../engine), blended with Chrome-on-Windows gamma (sRGB, contrast 1).
 *   SkFontationsScalerContext::generateFontMetrics (slot 6): ascent, descent and line
 *       gap as DirectWrite reports them (OS/2 win metrics, GDI external leading) instead
 *       of hhea; differs for e.g. Calibri and Consolas (line height, line-through).
 *   SkFontationsScalerContext::generatePath (slot 4): fake bold (stroke-and-fill) is
 *       drawn from DirectWrite's unhinted outline (fakebold.c), written over the path
 *       Fontations just built.
 *   SkTypeface_Fontations::onFilterRec (slot 9): keeps kGenA8FromLCD (gray text is the
 *       ClearType image averaged, as DWriteFontTypeface does) and gives fake bold
 *       DirectWrite's preblend.
 *   blink::FontMetrics::AscentDescentWithHacks: the Linux-only 1px ascent->descent
 *       borrow is skipped (one jb -> jmp).
 *   gtk::GtkUiPlatformWayland::IncludeFontScaleInDeviceScale: returns false, so the
 *       desktop text size scales UI fonts only, not the page zoom. Google's build
 *       devirtualizes its two callers into `vptr == &GtkUiPlatformStub::vtable` checks;
 *       those branches are rewritten too (code patches from the .conf file).
 *   Windows user agent, only when Chrome runs with a --user-agent naming Windows NT (the
 *       launcher's --windows-user-agent): the client hints platform built in
 *       embedder_support::GetUserAgentMetadata ("Linux" -> "Windows": Sec-CH-UA-Platform,
 *       navigator.userAgentData) and blink::NavigatorBase::platform() ("Linux x86_64" ->
 *       "Win32"), two more code patches.
 *
 * This is the same change as the chromium-dwrite patches, applied to Google's binary.
 * Vtable slots are patched in place (the objects' vtable pointers are untouched, so
 * Chrome's control-flow-integrity checks still pass). Nothing is changed on disk.
 *
 * Struct offsets are Skia's as of Chrome 158 (checked by chrome-dwrite-locate against
 * the code of each new build). Any surprise at run time leaves Chrome stock.
 *
 *   CHROME_DWRITE=0        stock rendering for this run
 *   CHROME_DWRITE_DEBUG=1  report what was hooked on stderr
 *   CHROME_DWRITE_CONF_DIR another directory of <build-id>.conf files (testing)
 *   CHROME_DWRITE_UI_FONT=0 keep the GTK UI font (no Chrome-DWrite theme)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "dwglyph.h"
#include "fakebold.h"

#ifndef CONF_DIR
#define CONF_DIR "/var/lib/google-chrome-dwrite"
#endif

/* ---- Skia 158 layout ------------------------------------------------------
 * SkScalerContext: vptr, SkScalerContextRec fRec (+8), ..., sk_sp<SkTypeface> fTypeface (+64);
 * sizeof 128, then SkFontationsScalerContext's SkVector fScale (+128) and
 * SkMatrix fRemainingMatrix (+136). */
enum {
    SC_REC = 8,
    SC_TYPEFACE = 64,
    SC_SCALE = 128,
    SC_REMAINING = 136,
    /* SkScalerContextRec */
    REC_FRAME_WIDTH = 32,
    REC_LUM_BITS = 44,
    REC_DEVICE_GAMMA = 48,
    REC_CONTRAST = 50,
    REC_MASK_FORMAT = 52,
    REC_FLAGS = 54,
    /* SkGlyph */
    GL_WIDTH = 0, GL_HEIGHT = 2, GL_TOP = 4, GL_LEFT = 6,
    GL_MASK_FORMAT = 40, GL_EXTRA_BITS = 42, GL_ID = 44,
    /* SkScalerContext::GlyphMetrics (returned through a hidden pointer) */
    GM_BOUNDS = 8, GM_EXTRA_BITS = 26, GM_COMPUTE_FROM_PATH = 29,
    /* SkTypeface_proxy::fRealTypeface, SkTypeface_Fontations::fFontData / fTtcIndex */
    TF_PROXY_REAL = 48, TF_FONT_DATA = 48, TF_TTC_INDEX = 56,
    /* SkData: refcount (+0), SkSpan fSpan (+24) */
    DATA_PTR = 24, DATA_SIZE = 32,
    /* std::optional<SkScalerContext::GeneratedPath>: SkPath {sk_sp<SkPathData>, fill type,
     * volatile} (+0), bool modified (+16), engaged (+24) */
    GP_PATHDATA = 0, GP_ENGAGED = 24,
    /* SkPathData (128 bytes, then its points, conics and verbs in the same allocation):
     * refcount (+0), SkSpan fPoints (+48), fConics (+64), fVerbs (+80), SkRect fBounds (+96),
     * fConvexity (+120), fSegmentMask (+121), fType (+122) */
    PD_POINTS = 48, PD_CONICS = 64, PD_VERBS = 80, PD_BOUNDS = 96,
    PD_CONVEXITY = 120, PD_SEGMENT_MASK = 121, PD_TYPE = 122, PD_SIZE = 128,
    /* SkFontMetrics: fFlags, fTop, fAscent (+8), fDescent (+12), fBottom, fLeading (+20) */
    FM_ASCENT = 8, FM_DESCENT = 12, FM_LEADING = 20,
};
enum { kFrameAndFill = 0x1, kEmbolden = 0x8, kSubpixel = 0x10, kLCD_Vertical = 0x200, kLCD_BGR = 0x400, kGenA8FromLCD = 0x800 };
enum { MASK_A8 = 1, MASK_LCD16 = 4 };
enum { BITS_PATH = 1, BITS_DWRITE = 5 }; /* SkFontationsScalerContext::ScalerContextBits */

#define LD(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

static uintptr_t typeface_vptr; /* SkTypeface_Fontations vtable address point */
static int debug;

/* ---- Chrome-on-Windows mask gamma: SkMaskGamma(contrast 1, device gamma 0 = sRGB) ---- */
static uint8_t gamma_tables[8][256]; /* indexed by the top 3 bits of each channel */

static float to_lin(float l) { return l <= 0.04045f ? l / 12.92f : powf((l + 0.055f) / 1.055f, 2.4f); }
static float from_lin(float l) { return l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f; }

static void build_gamma(void) {
    for (unsigned t = 0; t < 8; t++) {
        unsigned b = t << 5, srcI = b | b >> 3 | b >> 6; /* sk_t_scale255<3> */
        const float src = (float)srcI / 255.0f, lsrc = to_lin(src);
        const float dst = 1.0f - src, ldst = to_lin(dst);
        const float contrast = 1.0f * ldst;
        float ii = 0.0f;
        for (int i = 0; i < 256; ++i, ii += 1.0f) {
            float raw = ii / 255.0f;
            float a = raw + ((1.0f - raw) * contrast * raw);
            float r;
            if (fabsf(src - dst) < (1.0f / 256.0f)) {
                r = a;
            } else {
                float da = 1.0f - a;
                float lo = (lsrc * a + da * ldst);
                float out = from_lin(lo);
                r = (out - dst) / (src - dst);
            }
            gamma_tables[t][i] = (uint8_t)(int)floorf(255.0f * r + 0.5f);
        }
    }
}

/* ---- engine fonts, one per SkData (pinned, like the typeface cache keeps them) ---- */
typedef struct { const void *data; dwg_font *font; const uint8_t *bytes; size_t size; unsigned ttc; } font_entry;
static font_entry *fonts;
static size_t nfonts, capfonts;
static pthread_mutex_t fonts_lock = PTHREAD_MUTEX_INITIALIZER;

static const font_entry *entry_for(const uint8_t *self) {
    const uint8_t *tf = LD(const uint8_t *, self, SC_TYPEFACE);
    if (!tf) return NULL;
    if (LD(uintptr_t, tf, 0) != typeface_vptr) {
        /* Chrome's SkTypeface_FCI is an SkTypeface_proxy around the Fontations typeface */
        tf = LD(const uint8_t *, tf, TF_PROXY_REAL);
        if (!tf || LD(uintptr_t, tf, 0) != typeface_vptr) return NULL;
    }
    uint8_t *data = LD(uint8_t *, tf, TF_FONT_DATA);
    if (!data) return NULL;
    pthread_mutex_lock(&fonts_lock);
    for (size_t i = 0; i < nfonts; i++)
        if (fonts[i].data == data) {
            const font_entry *e = &fonts[i];
            pthread_mutex_unlock(&fonts_lock);
            return e;
        }
    const uint8_t *bytes = LD(const uint8_t *, data, DATA_PTR);
    size_t size = LD(size_t, data, DATA_SIZE);
    unsigned ttc = LD(uint32_t, tf, TF_TTC_INDEX);
    dwg_font *f = NULL;
    if (bytes && size >= 12 && size < ((size_t)1 << 31) && ttc < 0x10000)
        f = dwg_font_open(bytes, size, (int)ttc);
    if (nfonts == capfonts) {
        size_t cap = capfonts ? capfonts * 2 : 64;
        font_entry *n = realloc(fonts, cap * sizeof *n);
        if (n) fonts = n, capfonts = cap;
    }
    const font_entry *e = NULL;
    if (nfonts < capfonts) {
        /* The entry (also a NULL one for fonts the engine rejects: CFF, variable...)
         * pins the SkData so its address is never reused for another font. */
        __atomic_add_fetch((int32_t *)data, 1, __ATOMIC_RELAXED);
        fonts[nfonts] = (font_entry){data, f, bytes, size, ttc};
        e = &fonts[nfonts++];
    }
    pthread_mutex_unlock(&fonts_lock);
    return e;
}

/* Entries are never removed, but the array may move when it grows: copy out under the lock. */
static dwg_font *font_for(const uint8_t *self, font_entry *copy) {
    const font_entry *e = entry_for(self);
    if (!e) return NULL;
    pthread_mutex_lock(&fonts_lock);
    font_entry c = *e;
    pthread_mutex_unlock(&fonts_lock);
    if (copy) *copy = c;
    return c.font;
}

static bool near(float a, float b) { return fabsf(a - b) <= 1.0f / 4096; }

static bool identity_remaining(const uint8_t *self) {
    const float *m = (const float *)(self + SC_REMAINING); /* scaleX skewX transX skewY scaleY transY */
    return near(m[0], 1) && near(m[4], 1) && near(m[1], 0) && near(m[3], 0) && near(m[2], 0) && near(m[5], 0);
}

/* The engine image for this glyph, if the patched chromium-dwrite would use one. */
static bool dw_render(const uint8_t *self, const uint8_t *glyph, dwg_image *img) {
    const uint8_t *rec = self + SC_REC;
    uint16_t flags = LD(uint16_t, rec, REC_FLAGS);
    uint8_t recfmt = LD(uint8_t, rec, REC_MASK_FORMAT);
    if ((flags & (kEmbolden | kLCD_Vertical)) || !(LD(float, rec, REC_FRAME_WIDTH) < 0)) return false;
    if (recfmt != MASK_LCD16 && recfmt != MASK_A8) return false;
    if (!identity_remaining(self)) return false;
    float ppem = LD(float, self, SC_SCALE + 4);
    if (!(ppem >= 1 && ppem <= 512)) return false;

    int mode;
    uint8_t f = LD(uint8_t, glyph, GL_MASK_FORMAT);
    if (f == MASK_LCD16) mode = (flags & kLCD_BGR) ? DWG_LCD_BGR : DWG_LCD_RGB;
    else if (f == MASK_A8) mode = (flags & kGenA8FromLCD) ? DWG_GRAY_FROM_LCD : DWG_GRAY;
    else return false;

    dwg_font *font = font_for(self, NULL);
    if (!font) return false;
    uint32_t id = LD(uint32_t, glyph, GL_ID); /* SkPackedGlyphID: subX(2) glyph(16) subY(2) */
    double fx = 0, fy = 0;
    if (flags & kSubpixel) {
        fx = (float)(int32_t)((id & 3) << 14) * (1.0f / 65536);
        fy = (float)(int32_t)((id >> 18 & 3) << 14) * (1.0f / 65536);
    }
    double up = -fy; /* Skia y is down, the engine's is up */
    if (dwg_render(font, ppem, id >> 2 & 0xffff, fx, up - floor(up), mode, img)) return false;
    if (img->buf) img->top += (int)floor(up);
    return true;
}

static void dw_fill(const uint8_t *self, const uint8_t *glyph, void *buf) {
    int gw = LD(uint16_t, glyph, GL_WIDTH), gh = LD(uint16_t, glyph, GL_HEIGHT);
    int gl = LD(int16_t, glyph, GL_LEFT), gt = LD(int16_t, glyph, GL_TOP);
    bool lcd = LD(uint8_t, glyph, GL_MASK_FORMAT) == MASK_LCD16;
    size_t rb = (size_t)gw * (lcd ? 2 : 1);
    memset(buf, 0, rb * (size_t)gh);
    dwg_image img;
    if (!dw_render(self, glyph, &img)) return;
    uint32_t lum = LD(uint32_t, self + SC_REC, REC_LUM_BITS);
    const uint8_t *pr = gamma_tables[(lum >> 16 & 0xff) >> 5];
    const uint8_t *pg = gamma_tables[(lum >> 8 & 0xff) >> 5];
    const uint8_t *pb = gamma_tables[(lum & 0xff) >> 5];
    for (int y = 0; img.buf && y < img.rows; y++) {
        int gy = -img.top + y - gt;
        if (gy < 0 || gy >= gh) continue;
        for (int x = 0; x < img.width; x++) {
            int gx = img.left + x - gl;
            if (gx < 0 || gx >= gw) continue;
            const uint8_t *p = img.buf + ((size_t)y * (size_t)img.width + (size_t)x) * (size_t)img.channels;
            if (lcd) {
                unsigned r = pr[p[0]], g = pg[p[1]], b = pb[p[2]];
                ((uint16_t *)((uint8_t *)buf + (size_t)gy * rb))[gx] =
                    (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)); /* SkPack888ToRGB16 */
            } else {
                ((uint8_t *)buf + (size_t)gy * rb)[gx] = pg[p[0]];
            }
        }
    }
    dwg_image_free(&img);
}

/* ---- hooks --------------------------------------------------------------- */

typedef void *(*metrics_fn)(void *ret, void *self, const void *glyph, void *alloc);
typedef void (*image_fn)(void *self, const void *glyph, void *buf);
typedef void (*filterrec_fn)(const void *self, void *rec);
typedef void *(*path_fn)(void *ret, void *self, const void *glyph);
typedef void (*fontmetrics_fn)(void *self, void *metrics);
static metrics_fn orig_metrics;
static image_fn orig_image;
static filterrec_fn orig_filterrec;
static path_fn orig_path;
static fontmetrics_fn orig_fontmetrics;
static unsigned long fb_done, fb_skipped;

/* GlyphMetrics SkFontationsScalerContext::generateMetrics(const SkGlyph&, SkArenaAlloc*) */
static void *hook_metrics(void *ret, void *self, const void *glyph, void *alloc) {
    orig_metrics(ret, self, glyph, alloc);
    uint8_t *mx = ret;
    if (LD(uint16_t, mx, GM_EXTRA_BITS) != BITS_PATH) return ret; /* bitmap / COLR glyphs */
    dwg_image img;
    if (!dw_render(self, glyph, &img)) return ret;
    float *b = (float *)(mx + GM_BOUNDS); /* SkRect LTRB */
    if (img.buf) {
        b[0] = (float)img.left;
        b[1] = (float)-img.top;
        b[2] = (float)img.left + (float)img.width;
        b[3] = (float)-img.top + (float)img.rows;
    } else {
        b[0] = b[1] = b[2] = b[3] = 0;
    }
    LD(uint16_t, mx, GM_EXTRA_BITS) = BITS_DWRITE;
    LD(uint8_t, mx, GM_COMPUTE_FROM_PATH) = 0;
    dwg_image_free(&img);
    return ret;
}

/* void SkFontationsScalerContext::generateImage(const SkGlyph&, void* imageBuffer) */
static void hook_image(void *self, const void *glyph, void *buf) {
    if (LD(uint16_t, glyph, GL_EXTRA_BITS) == BITS_DWRITE) dw_fill(self, glyph, buf);
    else orig_image(self, glyph, buf);
}

/* Fake bold: replace the hinted outline Fontations returned with DirectWrite's (see
 * fakebold.c), as chromium-dwrite does. The SkPathData was made by this very call and
 * is not shared yet (refcount 1), so its points and verbs are rewritten in place when
 * the new outline fits in its storage; else the glyph stays stock. */
static void dw_fakebold(void *ret, const uint8_t *self, const uint8_t *glyph) {
    const uint8_t *rec = self + SC_REC;
    uint16_t flags = LD(uint16_t, rec, REC_FLAGS);
    if (!(flags & kFrameAndFill) || (flags & kLCD_Vertical) || !(LD(float, rec, REC_FRAME_WIDTH) >= 0)) return;
    if (!LD(uint8_t, ret, GP_ENGAGED) || !identity_remaining(self)) return;
    float ppem = LD(float, self, SC_SCALE + 4);
    if (!(ppem >= 1 && ppem <= 4096)) return;
    uint8_t *pd = LD(uint8_t *, ret, GP_PATHDATA);
    if (!pd || __atomic_load_n((int32_t *)pd, __ATOMIC_ACQUIRE) != 1) return;
    float *pts = LD(float *, pd, PD_POINTS);
    size_t npts = LD(size_t, pd, PD_POINTS + 8);
    uint8_t *conics = LD(uint8_t *, pd, PD_CONICS);
    size_t nconics = LD(size_t, pd, PD_CONICS + 8);
    uint8_t *verbs = LD(uint8_t *, pd, PD_VERBS);
    size_t nverbs = LD(size_t, pd, PD_VERBS + 8);
    /* the layout this was written for: storage right after the object, no conics */
    if (!nverbs || (uint8_t *)pts != pd + PD_SIZE || nconics || conics != (uint8_t *)(pts + 2 * npts) ||
        verbs != conics || npts > 1u << 20 || nverbs > 1u << 20)
        return;
    size_t need = 0;
    for (size_t i = 0; i < nverbs; i++) {
        static const uint8_t n[6] = {1, 1, 2, 0, 3, 0};
        if (verbs[i] > 5 || verbs[i] == 3) return;
        need += n[verbs[i]];
    }
    if (need != npts) return;

    font_entry fe;
    if (!font_for(self, &fe)) return; /* TrueType fonts the engine takes (not CFF, not variable) */
    fb_path p;
    if (fb_outline(fe.bytes, fe.size, (int)fe.ttc, LD(uint32_t, glyph, GL_ID) >> 2 & 0xffff, ppem, &p)) return;
    if (!p.nverbs || (size_t)p.npts > npts || (size_t)p.nverbs > nverbs) {
        if (debug && !__atomic_fetch_add(&fb_skipped, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "chrome-dwrite: fake bold outline does not fit (%d/%zu pts, %d/%zu verbs), stock\n",
                    p.npts, npts, p.nverbs, nverbs);
        fb_path_free(&p);
        return;
    }
    float l = p.pts[0], t = p.pts[1], r = l, b = t;
    uint8_t mask = 0;
    for (int i = 0; i < p.npts; i++) {
        float x = p.pts[2 * i], y = p.pts[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) {
            fb_path_free(&p);
            return;
        }
        l = fminf(l, x), r = fmaxf(r, x), t = fminf(t, y), b = fmaxf(b, y);
    }
    for (int i = 0; i < p.nverbs; i++)
        mask |= p.verbs[i] == 1 ? 1 : p.verbs[i] == 2 ? 2 : p.verbs[i] == 4 ? 8 : 0; /* SkPathSegmentMask */
    memcpy(pts, p.pts, (size_t)p.npts * 2 * sizeof(float));
    memcpy(verbs, p.verbs, (size_t)p.nverbs);
    LD(size_t, pd, PD_POINTS + 8) = (size_t)p.npts;
    LD(size_t, pd, PD_VERBS + 8) = (size_t)p.nverbs;
    float *bounds = (float *)(pd + PD_BOUNDS);
    bounds[0] = l, bounds[1] = t, bounds[2] = r, bounds[3] = b;
    LD(uint8_t, pd, PD_CONVEXITY) = 4; /* SkPathConvexity::kUnknown */
    LD(uint8_t, pd, PD_SEGMENT_MASK) = mask;
    LD(uint8_t, pd, PD_TYPE) = 0; /* SkPathIsAType::kGeneral */
    fb_path_free(&p);
    if (debug && !__atomic_fetch_add(&fb_done, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "chrome-dwrite: fake bold outline in use\n");
}

/* std::optional<GeneratedPath> SkFontationsScalerContext::generatePath(const SkGlyph&) */
static void *hook_path(void *ret, void *self, const void *glyph) {
    orig_path(ret, self, glyph);
    dw_fakebold(ret, self, glyph);
    return ret;
}

/* void SkFontationsScalerContext::generateFontMetrics(SkFontMetrics*): DirectWrite's
 * ascent/descent/line gap (fb_line_metrics), as chromium-dwrite does. */
static void hook_fontmetrics(void *self, void *m) {
    orig_fontmetrics(self, m);
    if (!m) return;
    const font_entry *e = entry_for(self);
    if (!e) return;
    pthread_mutex_lock(&fonts_lock);
    font_entry c = *e;
    pthread_mutex_unlock(&fonts_lock);
    fb_line lm;
    if (!c.bytes || fb_line_metrics(c.bytes, c.size, (int)c.ttc, &lm)) return;
    float scale = LD(float, self, SC_SCALE + 4) / (float)lm.upem;
    if (!isfinite(scale)) return;
    LD(float, m, FM_ASCENT) = -(float)lm.ascent * scale;
    LD(float, m, FM_DESCENT) = (float)lm.descent * scale;
    LD(float, m, FM_LEADING) = (float)lm.line_gap * scale;
}

/* void SkTypeface_Fontations::onFilterRec(SkScalerContextRec*) const */
static void hook_filterrec(const void *self, void *rec) {
    uint16_t *flags = &LD(uint16_t, rec, REC_FLAGS);
    if (*flags & kEmbolden) { /* fake bold: DirectWrite's preblend */
        LD(uint8_t, rec, REC_CONTRAST) = 255; /* 1.0 */
        LD(uint8_t, rec, REC_DEVICE_GAMMA) = 0; /* sRGB */
    }
    uint16_t keep = *flags & kGenA8FromLCD;
    orig_filterrec(self, rec);
    *flags |= keep;
}

/* bool GtkUiPlatformWayland::IncludeFontScaleInDeviceScale() const */
static bool hook_false(const void *self) {
    (void)self;
    return false;
}

/* ---- installation -------------------------------------------------------- */

static uintptr_t base;
static char buildid[41];

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *arg) {
    (void)size;
    (void)arg;
    base = info->dlpi_addr; /* the first entry is the executable */
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_NOTE) continue;
        const uint8_t *n = (const uint8_t *)(info->dlpi_addr + p->p_vaddr), *end = n + p->p_memsz;
        while (n + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *h = (const ElfW(Nhdr) *)n;
            const uint8_t *desc = n + sizeof *h + ((h->n_namesz + 3) & ~3u);
            if (h->n_type == NT_GNU_BUILD_ID && h->n_namesz == 4 && !memcmp(n + sizeof *h, "GNU", 4) &&
                h->n_descsz <= 20) {
                for (unsigned k = 0; k < h->n_descsz; k++) sprintf(buildid + 2 * k, "%02x", desc[k]);
                return 1;
            }
            n = desc + ((h->n_descsz + 3) & ~3u);
        }
    }
    return 1;
}

static bool set_bytes(uintptr_t addr, const void *src, size_t n, int prot_after) {
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t a = addr & ~(uintptr_t)(pg - 1);
    size_t len = (addr + n) - a;
    if (mprotect((void *)a, len, PROT_READ | PROT_WRITE)) return false;
    memcpy((void *)addr, src, n);
    __builtin___clear_cache((char *)addr, (char *)addr + n);
    mprotect((void *)a, len, prot_after);
    return true;
}

/* swap vtable slot `idx` of the vtable at (unrelocated) address vt, if it holds expect */
static void *hook_slot(uint64_t vt, int idx, uint64_t expect, void *hook, const char *what) {
    uintptr_t slot = base + vt + 8 * (uint64_t)idx;
    void *old = *(void **)slot;
    if ((uintptr_t)old != base + expect) {
        if (debug) fprintf(stderr, "chrome-dwrite: %s: unexpected slot content, not hooked\n", what);
        return NULL;
    }
    if (!set_bytes(slot, &hook, sizeof hook, PROT_READ)) {
        if (debug) fprintf(stderr, "chrome-dwrite: %s: mprotect failed\n", what);
        return NULL;
    }
    if (debug) fprintf(stderr, "chrome-dwrite: hooked %s\n", what);
    return old;
}

static int unhex(const char *s, uint8_t *out, int max) {
    int n = 0;
    while (s[0] && s[1] && n < max) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

/* Drop this library from LD_PRELOAD in programs Chrome starts (xdg-open, ...). The
 * string is shortened in place: shells copy the environment from main's envp, so
 * setenv() here would not reach their children. */
static void strip_preload(void) {
    extern char **environ;
    Dl_info di;
    if (!dladdr((void *)strip_preload, &di) || !di.dli_fname) return;
    for (char **e = environ; e && *e; e++) {
        if (strncmp(*e, "LD_PRELOAD=", 11)) continue;
        char *val = *e + 11, *copy = strdup(val), *save = NULL;
        if (!copy) return;
        char *out = val;
        *out = 0;
        for (char *t = strtok_r(copy, ": ", &save); t; t = strtok_r(NULL, ": ", &save))
            if (strcmp(t, di.dli_fname)) {
                if (out != val) *out++ = ':';
                size_t n = strlen(t);
                memmove(out, t, n); /* never longer than what it replaces */
                out += n;
                *out = 0;
            }
        free(copy);
    }
}

/* UI font: Chrome takes its tab, menu and system-ui font from the GTK3 style context.
 * The Chrome-DWrite theme (Adwaita + Segoe UI 9pt, as Chrome on Windows) is set before GTK
 * starts, unless the user chose a GTK_THEME. CHROME_DWRITE_UI_FONT=0 turns it off. */
#define UI_THEME "Chrome-DWrite"
#define UI_THEME_MARK "CHROME_DWRITE_GTK_THEME"
#ifndef UI_THEME_DIR
#define UI_THEME_DIR "/usr/share/themes"
#endif

static void set_ui_theme(void) {
    const char *e = getenv("CHROME_DWRITE_UI_FONT");
    if ((e && e[0] == '0') || getenv("GTK_THEME")) return;
    if (access(UI_THEME_DIR "/" UI_THEME "/gtk-3.0/gtk.css", R_OK)) return;
    setenv("GTK_THEME", UI_THEME, 1);
    setenv(UI_THEME_MARK, "1", 1);
}

/* Programs Chrome starts (xdg-open, file managers...) keep the user's own theme. environ
 * is edited directly: bash, for one, has its own getenv/unsetenv that are not ready yet. */
static void drop_env(const char *name_eq, const char *only_value) {
    extern char **environ;
    size_t n = strlen(name_eq);
    char **w = environ;
    for (char **r = environ; r && *r; r++)
        if (strncmp(*r, name_eq, n) || (only_value && strcmp(*r + n, only_value))) *w++ = *r;
    if (w) *w = NULL;
}

static void clear_ui_theme(void) {
    extern char **environ;
    bool marked = false;
    for (char **r = environ; r && *r; r++)
        if (!strncmp(*r, UI_THEME_MARK "=", sizeof UI_THEME_MARK)) marked = true;
    if (!marked) return;
    drop_env("GTK_THEME=", UI_THEME);
    drop_env(UI_THEME_MARK "=", NULL);
}

/* Chrome started with a Windows --user-agent (what the launcher makes of
 * --windows-user-agent)? Every Chrome process, the zygote included, gets the switch. */
static bool windows_user_agent(void) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return false;
    static char buf[1 << 16];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    bool on = false;
    for (size_t i = 0; i < n; i += strlen(buf + i) + 1)
        if (!strncmp(buf + i, "--user-agent=", 13)) on = strstr(buf + i + 13, "Windows NT") != NULL;
    return on;
}

__attribute__((constructor)) static void chrome_dwrite_init(void) {
    const char *e = getenv("CHROME_DWRITE_DEBUG");
    debug = e && *e && *e != '0';
    dl_iterate_phdr(phdr_cb, NULL);
    char path[512];
    const char *dir = getenv("CHROME_DWRITE_CONF_DIR");
    snprintf(path, sizeof path, "%s/%s.conf", dir && *dir ? dir : CONF_DIR, buildid);
    FILE *f = buildid[0] ? fopen(path, "r") : NULL;
    if (!f) { /* not Chrome, or a Chrome build that was not located: stay out */
        if (debug) fprintf(stderr, "chrome-dwrite: no %s, not hooking\n", path);
        strip_preload();
        clear_ui_theme();
        return;
    }
    e = getenv("CHROME_DWRITE");
    if (e && e[0] == '0') {
        fclose(f);
        return;
    }

    uint64_t sc_vt = 0, sc_metrics = 0, sc_image = 0, sc_path = 0, sc_fontmetrics = 0, tf_vt = 0, tf_fr = 0, gtk_vt = 0, gtk_fn = 0;
    struct { char what[32]; uint64_t va; uint8_t old[32], repl[32]; int n; } code[16];
    int ncode = 0;
    bool windows_ua = windows_user_agent();
    char line[512], key[64], a[128], b[64], c[128], d[128];
    while (fgets(line, sizeof line, f)) {
        int n = sscanf(line, "%63s %127s %63s %127s %127s", key, a, b, c, d);
        if (n < 2 || key[0] == '#') continue;
        uint64_t v = strtoull(a, NULL, 16);
        if (!strcmp(key, "build_id") && strcmp(a, buildid)) { /* stale file */
            fclose(f);
            return;
        }
        if (!strcmp(key, "scaler_vtable")) sc_vt = v;
        else if (!strcmp(key, "scaler_metrics")) sc_metrics = v;
        else if (!strcmp(key, "scaler_image")) sc_image = v;
        else if (!strcmp(key, "scaler_path")) sc_path = v;
        else if (!strcmp(key, "scaler_fontmetrics")) sc_fontmetrics = v;
        else if (!strcmp(key, "typeface_vtable")) tf_vt = v;
        else if (!strcmp(key, "typeface_filterrec")) tf_fr = v;
        else if (!strcmp(key, "gtk_wayland_vtable")) gtk_vt = v;
        else if (!strcmp(key, "gtk_font_scale")) gtk_fn = v;
        else if (!strcmp(key, "code") && n == 5 && ncode < 16) { /* code <what> <va> <old> <new> */
            int n1 = unhex(c, code[ncode].old, 32), n2 = unhex(d, code[ncode].repl, 32);
            if (n1 == n2 && n1 > 0 && (strncmp(a, "ua-", 3) || windows_ua)) {
                snprintf(code[ncode].what, sizeof code[ncode].what, "%.31s", a);
                code[ncode].va = strtoull(b, NULL, 16);
                code[ncode].n = n1;
                ncode++;
            }
        }
    }
    fclose(f);

    if (sc_vt && tf_vt) {
        build_gamma();
        typeface_vptr = base + tf_vt;
        /* image before metrics: a DWRITE glyph must never reach the stock generateImage */
        orig_image = (image_fn)hook_slot(sc_vt, 3, sc_image, (void *)hook_image, "generateImage");
        if (orig_image)
            orig_metrics = (metrics_fn)hook_slot(sc_vt, 2, sc_metrics, (void *)hook_metrics, "generateMetrics");
        orig_filterrec = (filterrec_fn)hook_slot(tf_vt, 9, tf_fr, (void *)hook_filterrec, "onFilterRec");
        if (sc_path) orig_path = (path_fn)hook_slot(sc_vt, 4, sc_path, (void *)hook_path, "generatePath");
        if (sc_fontmetrics)
            orig_fontmetrics = (fontmetrics_fn)hook_slot(sc_vt, 6, sc_fontmetrics, (void *)hook_fontmetrics,
                                                         "generateFontMetrics");
    }
    /* code patches (Blink line metrics, devirtualized text-scale checks, and with a Windows
     * user agent the ua-* platform strings): all sites of a
     * feature are verified first, then all applied, so a feature is never half-done */
    for (int i = 0; i < ncode; i++) {
        bool all = true;
        for (int k = 0; k < ncode; k++)
            if (!strcmp(code[k].what, code[i].what) &&
                memcmp((void *)(base + code[k].va), code[k].old, (size_t)code[k].n) &&
                memcmp((void *)(base + code[k].va), code[k].repl, (size_t)code[k].n))
                all = false;
        bool ok = all && set_bytes(base + code[i].va, code[i].repl, (size_t)code[i].n, PROT_READ | PROT_EXEC);
        if (debug) fprintf(stderr, "chrome-dwrite: %s code patch %s at %#lx\n", ok ? "applied" : "skipped", code[i].what, code[i].va);
    }
    if (gtk_vt) hook_slot(gtk_vt, 8, gtk_fn, (void *)hook_false, "IncludeFontScaleInDeviceScale");
    set_ui_theme();
}
