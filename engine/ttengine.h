/* ttengine: standalone DWrite-compatible TrueType hinting engine.
 * Builds DWrite's interpreter state (GGS / zones) from the font itself and runs
 * the interpreter (ttinterp.c).  Output is the hinted outline exactly as
 * DirectWrite hands it to its scan converter (overscaled 26.6). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct tte_font tte_font;

typedef struct {
    int nc, np;              /* contours, points (phantoms excluded) */
    const int16_t *sp, *ep;  /* start / end points (sp after duplicate-point removal) */
    const int32_t *x, *y;    /* x * xos, y * yos, 26.6 */
    const uint8_t *on;       /* 1 = on-curve */
    unsigned scan_flags;     /* flags for tts_render */
    int32_t adv_x;           /* hinted advance (pp2 - pp1), overscaled 26.6 */
} tte_outline;

/* data must stay valid while the font is open */
tte_font *tte_open(const uint8_t *data, size_t size, int face_index);
void tte_close(tte_font *f);
int tte_glyph_count(const tte_font *f);
/* ppem16: pixels per em, 16.16; ptsize: DWrite "point size" argument (u16);
 * ctflags: ClearType flags (GGS+0x1c0; Chrome natural symmetric = 0x71). */
int tte_set_size(tte_font *f, int32_t ppem16, unsigned ptsize, unsigned ctflags, int xos, int yos);
/* returns 0 on success; outline arrays stay valid until the next call */
int tte_glyph(tte_font *f, unsigned gid, tte_outline *out);
/* debug: raw state access */
uint8_t *tte_ggs(tte_font *f);
uint8_t *tte_glyph_element(tte_font *f);

/* ---- glyph mask provider for ct (ct_rendering_params.glyph_mask) ---- */
#include "ttscan.h"
typedef struct {
    tte_font *font;
    double ppem;             /* pixels per em */
    int xos, yos;            /* oversampling (Chrome natural symmetric: 6 x 5) */
    unsigned ctflags;        /* 0x71 = DWrite RenderingFlags 0x01 */
    int sized;               /* internal */
} tte_mask_cfg;
/* Hinted, overscaled 1-bit mask of gid via ttscan; frac shifts the outline by
 * frac*xos samples exactly (0 for ct's default whole-sample mask shift).
 * Returns nonzero for glyphs the engine cannot do yet (caller falls back). */
int tte_glyph_mask(void *ctx, unsigned gid, double frac, tts_bitmap *out);
/* convenience: read a font file into memory and open it (data kept until exit) */
tte_font *tte_open_file(const char *path, int face_index);
