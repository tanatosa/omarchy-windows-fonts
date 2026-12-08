/* libdwft.so - LD_PRELOAD shim: FreeType glyph rendering -> DWrite-style ClearType.
 *
 * Interposes FT_Load_Glyph / FT_Render_Glyph (and the outline/transform calls that
 * move a loaded outline). When an application renders a TrueType glyph in gray or
 * horizontal-LCD mode, the bitmap is produced by dwglyph (DWrite's hinting engine,
 * scan converter and ClearType filter) instead of FreeType. Layout and advances stay
 * the application's; only glyph images change. Anything unusual (CFF/variable
 * fonts, rotated or synthetic-bold outlines, vertical LCD, mono) falls back to
 * FreeType unchanged.
 *
 * Env: DWFT_DISABLE=1 pass-through; DWFT_GRAY=0 leave gray-mode glyphs to FreeType;
 * DWFT_DEBUG=1 log decisions to stderr. Processes named in DWFT_EXCLUDE (comma
 * list, default "Hyprland,hyprlock,hypridle") are never touched.
 * Processes named in DWFT_LCD_APPS (comma list, default "nautilus") get ClearType
 * colours in GTK4: GTK4 hard-codes CAIRO_ANTIALIAS_GRAY and its GPU renderers draw
 * glyphs as alpha masks, so for those processes the shim sets GSK_RENDERER=cairo
 * before main (overriding the session's value) and turns GRAY font options into
 * SUBPIXEL/RGB, the latter only while GSK_RENDERER is cairo. With DWFT_LCD_ROUND
 * (default 1) those apps also get whole-pixel advances and glyph positions.
 * All FreeType symbols are resolved with dlsym (see real_sym), so processes without
 * FreeType are unaffected by the preload; a symbol that cannot be resolved makes its
 * hook fail with an error instead of crashing. */
#define _GNU_SOURCE
#include "dwglyph.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include FT_TRUETYPE_TAGS_H
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

/* ---- real functions ---- */
static FT_Error (*r_load)(FT_Face, FT_UInt, FT_Int32);
static FT_Error (*r_render)(FT_GlyphSlot, FT_Render_Mode);
static void (*r_set_transform)(FT_Face, FT_Matrix *, FT_Vector *);
static void (*r_get_transform)(FT_Face, FT_Matrix *, FT_Vector *);
static void (*r_translate)(const FT_Outline *, FT_Pos, FT_Pos);
static void (*r_transform)(const FT_Outline *, const FT_Matrix *);
static FT_Error (*r_embolden)(FT_Outline *, FT_Pos);
static FT_Error (*r_emboldenxy)(FT_Outline *, FT_Pos, FT_Pos);
static void (*r_slot_embolden)(FT_GlyphSlot);
static FT_Error (*r_done_face)(FT_Face);
static void (*r_cbox)(const FT_Outline *, FT_BBox *);

static int enabled = -1, do_gray = 1, debug;
static unsigned long n_dw, n_dw_lcd, n_aa_forced, n_fb_mode, n_fb_state, n_fb_cbox, n_fb_engine, n_loads, n_load_ok;
static void report(void) {
    fprintf(stderr, "dwft: loads %lu (eligible %lu), dwrite %lu (lcd %lu), fallback: mode %lu, state %lu, outline %lu, engine %lu; gray->subpixel %lu\n",
            n_loads, n_load_ok, n_dw, n_dw_lcd, n_fb_mode, n_fb_state, n_fb_cbox, n_fb_engine, n_aa_forced);
}
static __thread int depth;   /* >0 while inside a real FreeType call */

/* Resolve the real FreeType symbol. RTLD_NEXT only searches the global scope, so it
 * finds nothing when FreeType came in with a library loaded by dlopen(RTLD_LOCAL)
 * (.NET's NativeLibrary, e.g. Pinta; Python ctypes; plugins), while cairo's calls
 * still bind to our hooks because a preload is searched first by every object.
 * Fall back to the loaded libfreetype's own scope; dlsym on its handle searches only
 * it and its dependencies, never the preload. */
static int via_handle;
static void *real_sym(const char *n) {
    void *p = dlsym(RTLD_NEXT, n);
    if (p) return p;
    void *h = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (!h) return NULL;
    p = dlsym(h, n);
    dlclose(h);                     /* only drops the reference NOLOAD took */
    if (p) via_handle = 1;
    return p;
}
#define SYM(v, n) do { if (!v) *(void **)&v = real_sym(n); } while (0)

/* Is this process named in the comma list ex? */
static int comm_in(const char *ex) {
    char comm[64] = "";
    FILE *f = fopen("/proc/self/comm", "r");
    if (f) { if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0; fclose(f); }
    size_t n = strlen(comm);
    for (const char *p = ex; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && n && !strncmp(p, comm, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static int excluded(void) {
    const char *ex = getenv("DWFT_EXCLUDE");
    return comm_in(ex ? ex : "Hyprland,hyprlock,hypridle");
}

/* ---- GTK4 ClearType colours (DWFT_LCD_APPS) ---- */
static int lcd_app, lcd_round;
__attribute__((constructor)) static void lcd_app_init(void) {
    const char *d = getenv("DWFT_DISABLE"), *l = getenv("DWFT_LCD_APPS"), *r = getenv("DWFT_LCD_ROUND");
    if ((d && *d && *d != '0') || excluded() || !comm_in(l ? l : "nautilus")) return;
    lcd_app = 1;
    lcd_round = !(r && *r == '0');
    /* Before gtk_init. Overrides a session-wide choice (Omarchy sets GSK_RENDERER=gl on
     * NVIDIA): the GPU renderers keep only the alpha of a glyph, and subpixel glyphs
     * read as alpha look broken. */
    setenv("GSK_RENDERER", "cairo", 1);
}

/* Only where the colour survives: the process asked for it and renders with cairo. */
static int lcd_active(void) {
    const char *gsk = getenv("GSK_RENDERER");
    return lcd_app && gsk && !strcmp(gsk, "cairo");
}

/* As real_sym: the library may have been dlopen'ed RTLD_LOCAL. */
static void *lib_sym(const char *lib, const char *n) {
    void *p = dlsym(RTLD_NEXT, n);
    if (p) return p;
    void *h = dlopen(lib, RTLD_LAZY | RTLD_NOLOAD);
    if (!h) return NULL;
    p = dlsym(h, n);
    dlclose(h);
    return p;
}

/* cairo and pango types as ints: the shim does not build against them. */
EXPORT void cairo_font_options_set_antialias(void *o, int aa) {
    static void (*r_aa)(void *, int), (*r_order)(void *, int);
    if (!r_aa) *(void **)&r_aa = lib_sym("libcairo.so.2", "cairo_font_options_set_antialias");
    if (!r_order) *(void **)&r_order = lib_sym("libcairo.so.2", "cairo_font_options_set_subpixel_order");
    if (!r_aa) return;
    if (aa == 2 /* CAIRO_ANTIALIAS_GRAY */ && r_order && lcd_active()) {
        aa = 3;                              /* CAIRO_ANTIALIAS_SUBPIXEL */
        n_aa_forced++;
        r_order(o, 1);                       /* CAIRO_SUBPIXEL_ORDER_RGB */
    }
    r_aa(o, aa);
}

/* DWFT_LCD_ROUND (default on): whole-pixel advances and glyph positions, as ClearType
 * text on Windows (GDI-compatible layout), instead of GTK4's fractional layout, which
 * cairo's image backend snaps per glyph to quarter pixels and shows as uneven spacing. */
EXPORT void cairo_font_options_set_hint_metrics(void *o, int hm) {
    static void (*r_hm)(void *, int);
    if (!r_hm) *(void **)&r_hm = lib_sym("libcairo.so.2", "cairo_font_options_set_hint_metrics");
    if (!r_hm) return;
    if (hm == 1 /* CAIRO_HINT_METRICS_OFF */ && lcd_round && lcd_active()) hm = 2;   /* ON */
    r_hm(o, hm);
}

EXPORT void pango_context_set_round_glyph_positions(void *ctx, int round) {
    static void (*r_round)(void *, int);
    if (!r_round) *(void **)&r_round = lib_sym("libpango-1.0.so.0", "pango_context_set_round_glyph_positions");
    if (!r_round) return;
    if (!round && lcd_round && lcd_active()) round = 1;
    r_round(ctx, round);
}

static void init(void) {
    if (enabled >= 0) return;
    SYM(r_load, "FT_Load_Glyph"); SYM(r_render, "FT_Render_Glyph");
    SYM(r_set_transform, "FT_Set_Transform"); SYM(r_get_transform, "FT_Get_Transform");
    SYM(r_translate, "FT_Outline_Translate"); SYM(r_transform, "FT_Outline_Transform");
    SYM(r_embolden, "FT_Outline_Embolden"); SYM(r_emboldenxy, "FT_Outline_EmboldenXY");
    SYM(r_slot_embolden, "FT_GlyphSlot_Embolden"); SYM(r_done_face, "FT_Done_Face");
    SYM(r_cbox, "FT_Outline_Get_CBox");
    const char *d = getenv("DWFT_DISABLE"), *g = getenv("DWFT_GRAY");
    debug = getenv("DWFT_DEBUG") ? atoi(getenv("DWFT_DEBUG")) : 0;
    do_gray = !(g && *g == '0');
    enabled = !(d && *d && *d != '0') && r_load && r_render && r_get_transform && r_cbox && !excluded();
    if (debug) {
        fprintf(stderr, "dwft: %s%s\n", enabled ? "enabled" : "disabled",
                via_handle ? " (FreeType resolved via libfreetype.so.6 handle)" : "");
        if (!r_load || !r_render || !r_set_transform || !r_translate || !r_transform ||
            !r_embolden || !r_emboldenxy || !r_slot_embolden || !r_done_face)
            fprintf(stderr, "dwft: warning: FreeType symbols unresolved; those calls fail safely\n");
        atexit(report);
    }
}

/* ---- font registry: one dwg_font per font file/face index, kept for the process ---- */
typedef struct font_ent {
    struct font_ent *next;
    char *path; size_t size; uint32_t hash; long index;
    dwg_font *df;            /* NULL = not eligible */
} font_ent;
static font_ent *fonts;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static uint32_t fnv(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* face -> font mapping, invalidated by FT_Done_Face */
#define NFACE 256
static struct { FT_Face face; FT_Long nglyphs; unsigned long ssize; dwg_font *df; int known; } faces[NFACE];

static uint8_t *read_stream(FT_Stream s, size_t *n) {
    *n = s->size;
    if (!s->size) return NULL;
    if (!s->read) return s->base;              /* memory font: caller copies */
    uint8_t *b = malloc(s->size);
    if (!b) return NULL;
    if (s->read(s, 0, b, s->size) != s->size) { free(b); return NULL; }
    return b;
}

#define TOMB ((void *)1)
/* caller holds mu */
static dwg_font *font_for(FT_Face face) {
    unsigned h = (unsigned)(((uintptr_t)face >> 4) % NFACE);
    for (unsigned i = 0; i < NFACE; i++) {
        unsigned k = (h + i) % NFACE;
        if (faces[k].face == face) {
            if (faces[k].nglyphs == face->num_glyphs && faces[k].ssize == face->stream->size) return faces[k].df;
            faces[k].face = TOMB;              /* stale (face freed without FT_Done_Face) */
            break;
        }
        if (!faces[k].face) break;
    }
    dwg_font *df = NULL;
    FT_Stream s = face->stream;
    long index = face->face_index & 0xffff;
    if (FT_IS_SFNT(face) && !FT_IS_TRICKY(face) && !FT_HAS_MULTIPLE_MASTERS(face) &&
        (face->face_flags & FT_FACE_FLAG_SCALABLE) && s && s->size >= 12) {
        const char *path = s->pathname.pointer;
        struct stat st;
        int is_file = path && s->read && !stat(path, &st) && (size_t)st.st_size == s->size;
        uint32_t hash = 0;
        if (!is_file && s->base && !s->read) hash = fnv(s->base, s->size < 65536 ? s->size : 65536);
        font_ent *e;
        for (e = fonts; e; e = e->next)
            if (e->index == index && e->size == s->size &&
                (is_file ? e->path && !strcmp(e->path, path) : !e->path && e->hash == hash)) break;
        if (!e && (e = calloc(1, sizeof *e))) {
            e->size = s->size; e->index = index; e->hash = hash;
            uint8_t *data = NULL;
            if (is_file) {
                int fd = open(path, O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    void *m = mmap(NULL, s->size, PROT_READ, MAP_PRIVATE, fd, 0);
                    close(fd);
                    if (m != MAP_FAILED) data = m;
                }
                e->path = strdup(path);
            } else {
                size_t n;
                uint8_t *b = read_stream(s, &n);
                if (b == s->base && b) { data = malloc(n); if (data) memcpy(data, b, n); }
                else data = b;
            }
            e->df = data ? dwg_font_open(data, s->size, (int)index) : NULL;
            if (debug) fprintf(stderr, "dwft: font %s #%ld: %s\n", path ? path : "(memory)", index,
                               e->df ? "DWrite engine" : "FreeType");
            e->next = fonts; fonts = e;
        }
        df = e ? e->df : NULL;
    }
    for (unsigned i = 0; i < NFACE; i++) {
        unsigned k = (h + i) % NFACE;
        if (!faces[k].face || faces[k].face == TOMB) {
            faces[k].face = face; faces[k].nglyphs = face->num_glyphs;
            faces[k].ssize = face->stream ? face->stream->size : 0; faces[k].df = df;
            break;
        }
    }
    return df;
}

/* ---- per-slot state ---- */
#define NSLOT 1024
typedef struct {
    FT_GlyphSlot slot;
    FT_Face face;
    dwg_font *df;
    FT_UInt gid;
    int ok;                  /* eligible load, outline untouched except translations */
    FT_Pos ox, oy;           /* origin offset of the outline (26.6): FT_Set_Transform delta + translations */
    FT_BBox cbox;            /* cbox expected now */
    unsigned char *own;      /* bitmap buffer we allocated for this slot */
} slot_st;
static slot_st slots[NSLOT];

static slot_st *slot_get(FT_GlyphSlot s, int create) {
    unsigned h = (unsigned)(((uintptr_t)s >> 4) % NSLOT);
    slot_st *free_ = NULL;
    for (unsigned i = 0; i < NSLOT; i++) {
        slot_st *t = &slots[(h + i) % NSLOT];
        if (t->slot == s) return t;
        if (t->slot == TOMB) { if (!free_) free_ = t; continue; }
        if (!t->slot) { if (!free_) free_ = t; break; }
    }
    if (!create || !free_) return NULL;
    memset(free_, 0, sizeof *free_);
    free_->slot = s;
    return free_;
}

static slot_st *slot_for_outline(const FT_Outline *o) {
    FT_GlyphSlot s = (FT_GlyphSlot)((char *)o - offsetof(FT_GlyphSlotRec, outline));
    slot_st *t = slot_get(s, 0);
    return t && t->ok ? t : NULL;
}

/* ---- interposed API ---- */
EXPORT FT_Error FT_Load_Glyph(FT_Face face, FT_UInt gid, FT_Int32 flags) {
    init();
    if (!enabled || depth) {
        if (!r_load) return FT_Err_Invalid_Library_Handle;
        depth++; FT_Error e = r_load(face, gid, flags); depth--;
        return e;
    }
    depth++;
    FT_Error err = r_load(face, gid, flags & ~FT_LOAD_RENDER);
    depth--;
    FT_GlyphSlot s = face->glyph;
    pthread_mutex_lock(&mu);
    n_loads++;
    slot_st *t = slot_get(s, 1);
    if (t) {
        if (t->own) { if (s->bitmap.buffer == t->own) s->bitmap.buffer = NULL; free(t->own); t->own = NULL; }
        t->ok = 0;
        if (!err && s->format == FT_GLYPH_FORMAT_OUTLINE && face->size &&
            !(flags & (FT_LOAD_NO_SCALE | FT_LOAD_VERTICAL_LAYOUT | FT_LOAD_MONOCHROME)) &&
            FT_LOAD_TARGET_MODE(flags) != FT_RENDER_MODE_MONO) {
            FT_Matrix m; FT_Vector d;
            r_get_transform(face, &m, &d);
            FT_Fixed xs = face->size->metrics.x_scale, ys = face->size->metrics.y_scale;
            if (m.xx == 0x10000 && m.yy == 0x10000 && !m.xy && !m.yx &&
                labs(xs - ys) <= (ys >> 10) && (t->df = font_for(face))) {
                t->face = face; t->gid = gid; t->ok = 1; n_load_ok++;
                t->ox = d.x; t->oy = d.y;
                r_cbox(&s->outline, &t->cbox);
            }
        }
    }
    pthread_mutex_unlock(&mu);
    if (!err && (flags & FT_LOAD_RENDER))
        err = FT_Render_Glyph(s, (FT_Render_Mode)FT_LOAD_TARGET_MODE(flags));
    return err;
}

static int dw_render(FT_GlyphSlot s, FT_Render_Mode mode) {
    int dm;
    if (mode == FT_RENDER_MODE_LCD) dm = DWG_LCD_RGB;
    else if ((mode == FT_RENDER_MODE_NORMAL || mode == FT_RENDER_MODE_LIGHT) && do_gray) dm = DWG_GRAY;
    else { n_fb_mode++; if (debug > 1) fprintf(stderr, "dwft: render mode %d\n", mode); return -1; }
    if (s->format != FT_GLYPH_FORMAT_OUTLINE || s->bitmap.buffer) { n_fb_state++; return -1; }
    pthread_mutex_lock(&mu);
    slot_st *t = slot_get(s, 0);
    int ok = t && t->ok && t->face == s->face;
    slot_st c = ok ? *t : (slot_st){0};
    pthread_mutex_unlock(&mu);
    if (!ok) { n_fb_state++; return -1; }
    FT_BBox b;
    r_cbox(&s->outline, &b);
    if (memcmp(&b, &c.cbox, sizeof b)) {
        if (debug > 1) fprintf(stderr, "dwft: gid %u outline changed (cbox %ld,%ld %ld,%ld vs %ld,%ld %ld,%ld)\n", c.gid,
                               b.xMin, b.yMin, b.xMax, b.yMax, c.cbox.xMin, c.cbox.yMin, c.cbox.xMax, c.cbox.yMax);
        n_fb_cbox++;
        return -1;
    }
    FT_Size_Metrics *sm = &s->face->size->metrics;
    double ppem = (double)sm->y_scale * s->face->units_per_EM / 65536.0 / 64.0;
    double fx = c.ox / 64.0, fy = c.oy / 64.0;
    long ix = (long)floor(fx), iy = (long)floor(fy);
    dwg_image im;
    if (debug > 2) fprintf(stderr, "dwft: render gid %u ppem %.3f off %.4f,%.4f mode %d\n", c.gid, ppem, fx - ix, fy - iy, dm);
    if (dwg_render(c.df, ppem, c.gid, fx - ix, fy - iy, dm, &im)) { n_fb_engine++; return -1; }
    n_dw++;
    if (dm != DWG_GRAY) n_dw_lcd++;
    int w = im.buf ? im.width : 0, h = im.buf ? im.rows : 0;
    int bw = dm == DWG_GRAY ? w : 3 * w, pitch = (bw + 3) & ~3;
    unsigned char *buf = NULL;
    if (w && h) {
        buf = calloc((size_t)pitch * h, 1);
        if (!buf) { dwg_image_free(&im); return -1; }
        for (int y = 0; y < h; y++) memcpy(buf + (size_t)y * pitch, im.buf + (size_t)y * bw, (size_t)bw);
    }
    dwg_image_free(&im);
    pthread_mutex_lock(&mu);
    t = slot_get(s, 0);
    if (t) { free(t->own); t->own = buf; }
    pthread_mutex_unlock(&mu);
    if (!t) { free(buf); return -1; }
    s->bitmap.width = (unsigned)bw;
    s->bitmap.rows = (unsigned)h;
    s->bitmap.pitch = pitch;
    s->bitmap.buffer = buf;
    s->bitmap.num_grays = 256;
    s->bitmap.pixel_mode = dm == DWG_GRAY ? FT_PIXEL_MODE_GRAY : FT_PIXEL_MODE_LCD;
    s->bitmap_left = (FT_Int)(w && h ? im.left + ix : 0);
    s->bitmap_top = (FT_Int)(w && h ? im.top + iy : 0);
    s->format = FT_GLYPH_FORMAT_BITMAP;
    return 0;
}

EXPORT FT_Error FT_Render_Glyph(FT_GlyphSlot s, FT_Render_Mode mode) {
    init();
    if (enabled && !depth && !dw_render(s, mode)) return 0;
    if (!r_render) return FT_Err_Invalid_Library_Handle;
    depth++; FT_Error e = r_render(s, mode); depth--;
    return e;
}

EXPORT void FT_Set_Transform(FT_Face face, FT_Matrix *m, FT_Vector *d) {
    init();
    if (r_set_transform) r_set_transform(face, m, d);
}

EXPORT void FT_Outline_Translate(const FT_Outline *o, FT_Pos dx, FT_Pos dy) {
    init();
    if (!r_translate) return;
    r_translate(o, dx, dy);
    if (!enabled || depth) return;
    pthread_mutex_lock(&mu);
    slot_st *t = slot_for_outline(o);
    if (t) {
        t->ox += dx; t->oy += dy;
        t->cbox.xMin += dx; t->cbox.xMax += dx; t->cbox.yMin += dy; t->cbox.yMax += dy;
    }
    pthread_mutex_unlock(&mu);
}

static void invalidate_outline(const FT_Outline *o) {
    if (!enabled || depth) return;
    pthread_mutex_lock(&mu);
    slot_st *t = slot_for_outline(o);
    if (t) t->ok = 0;
    pthread_mutex_unlock(&mu);
}

EXPORT void FT_Outline_Transform(const FT_Outline *o, const FT_Matrix *m) {
    init();
    if (!r_transform) return;
    r_transform(o, m);
    if (m && m->xx == 0x10000 && m->yy == 0x10000 && !m->xy && !m->yx) return;
    invalidate_outline(o);
}

EXPORT FT_Error FT_Outline_Embolden(FT_Outline *o, FT_Pos str) {
    init();
    if (!r_embolden) return FT_Err_Invalid_Library_Handle;
    depth++; FT_Error e = r_embolden(o, str); depth--;
    invalidate_outline(o);
    return e;
}

EXPORT FT_Error FT_Outline_EmboldenXY(FT_Outline *o, FT_Pos xs, FT_Pos ys) {
    init();
    if (!r_emboldenxy) return FT_Err_Invalid_Library_Handle;
    depth++; FT_Error e = r_emboldenxy(o, xs, ys); depth--;
    invalidate_outline(o);
    return e;
}

EXPORT void FT_GlyphSlot_Embolden(FT_GlyphSlot s) {
    init();
    if (!r_slot_embolden) return;
    depth++; r_slot_embolden(s); depth--;
    invalidate_outline(&s->outline);
}

EXPORT FT_Error FT_Done_Face(FT_Face face) {
    init();
    if (face && enabled) {
        pthread_mutex_lock(&mu);
        for (unsigned i = 0; i < NFACE; i++) if (faces[i].face == face) faces[i].face = TOMB;
        if (face->glyph) {
            slot_st *t = slot_get(face->glyph, 0);
            if (t) {
                if (t->own && face->glyph->bitmap.buffer == t->own) face->glyph->bitmap.buffer = NULL;
                free(t->own);
                memset(t, 0, sizeof *t);
                t->slot = TOMB;
            }
        }
        pthread_mutex_unlock(&mu);
    }
    if (!r_done_face) return FT_Err_Invalid_Library_Handle;
    depth++; FT_Error e = r_done_face(face); depth--;
    return e;
}
