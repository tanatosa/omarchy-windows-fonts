/* ttscan: DirectWrite-compatible (Windows 10/11) TrueType outline scan
 * converter, including the dropout-control pass.  Input is a grid-fitted outline in 26.6 fixed point,
 * y up (TrueType / FreeType convention).  Output is a 1-bpp MSB-first mask. */
#pragma once
#include <stdint.h>

typedef struct {
    int            n_contours;
    const int16_t *end_pts;     /* last point index of each contour */
    int            n_points;
    const int32_t *x, *y;       /* 26.6, y up */
    const uint8_t *tags;        /* bit0: on-curve; bit1: cubic control (CFF) */
    const int16_t *start_pts;   /* optional first point of each contour (NULL: end_pts[c-1]+1);
                                   duplicate-point removal advances these past duplicate points */
} tts_outline;

typedef struct {
    int      top, left, bottom, right;  /* pixel bounds, y up: rows bottom..top-1 */
    int      pitch;                     /* bytes per row (multiple of 4) */
    uint8_t *bits;                      /* row 0 = y (top-1); malloc'd */
} tts_bitmap;

/* Scan-control flags, as DWrite passes them (fnt graphics state word +0x98,
 * forced to 2 when the scaler allocated no dropout workspace).  The values
 * are the TrueType SCANTYPE rules:
 *   bit 0 (0x1): exclude stubs      bit 1 (0x2): no dropout control
 *   bit 2 (0x4): smart dropout (pixel nearest the true edge midpoint)
 * i.e. 0/1 = simple dropout with/without stubs, 2 = off, 4/5 = smart. */
/* Returns 0, or a DWrite error code (0x1302 crossing out of range, 0x1305 too
 * many points for smart dropout, 0x1306 spline precision overflow, 0x1201 bbox
 * overflow), or TTS_ERR_CUBIC for outlines with cubic segments. */
#define TTS_ERR_CUBIC (-1)
int  tts_render(const tts_outline *o, unsigned flags, tts_bitmap *out);
void tts_free(tts_bitmap *b);
