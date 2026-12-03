/* fakebold: the glyph outline Chrome on Windows strokes for fake bold (see fakebold.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *verbs; /* SkPathVerb: 0 move, 1 line, 2 quad, 4 cubic, 5 close */
    float *pts;     /* x, y pairs, Skia device space (y down), origin at the glyph origin */
    int nverbs, npts, vcap, pcap;
} fb_path;

/* Outline of glyph gid of the TrueType font in data (face ttc) at em pixels per em.
 * Returns 0 on success (out may be empty), nonzero if the glyph cannot be read. */
int fb_outline(const uint8_t *data, size_t size, int ttc, unsigned gid, float em, fb_path *out);
void fb_path_free(fb_path *p);

/* Line metrics as DirectWrite reports them (font units), when they differ in kind from
 * Fontations' (no USE_TYPO_METRICS, not variable). Returns 0 if out was filled. */
typedef struct { int upem, ascent, descent, line_gap; } fb_line;
int fb_line_metrics(const uint8_t *data, size_t size, int ttc, fb_line *out);
