/* dwglyph: DWrite-style glyph coverage from the standalone engine (ttengine.c).
 * Shared by the FreeType shim (dwrite-text/shim.c), the Chromium Skia patch and the
 * Google Chrome hook (google-chrome-dwrite/hook.c).
 *
 * One glyph = what Chrome on Windows gets from DWrite (SkScalerContext_DW): an
 * engine-hinted outline at DWrite's oversampling, DWrite's scan converter (ttscan)
 * and DWrite's filter. The rendering mode follows Skia: gasp version 1 range with
 * SYMMETRIC_SMOOTHING -> natural symmetric, without -> natural; no usable gasp:
 * symmetric above 20 px or for unhinted fonts, else natural.
 *   LCD  symmetric  6x5  classic filter (6-sample windows shifted 2 samples per
 *                        channel), rows weighted 4,9,10,9,4, (sum*255+108)/216
 *   LCD  natural    6x1  same windows, (n*255+3)/6
 *   gray symmetric  4x4  one 4x4 cell per pixel, (n*255+8)>>4
 *   gray natural    8x1  8 samples per pixel, (n*255+4)/8
 * Subpixel positioning shifts the 1-bit mask by floor(frac * xos + 0.5) samples,
 * as DWrite does. Thread safe (one global lock). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dwg_font dwg_font;

/* DWG_GRAY: DWrite grayscale antialiasing (DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE; Chrome on
 *   Windows when the font asks for grayscale, e.g. ClearType off system-wide).
 * DWG_GRAY_FROM_LCD: the ClearType texture averaged per pixel, (r + g + b) / 3 (Skia
 *   RGBToA8; Chrome on Windows when subpixel text was asked for but the surface has no
 *   known pixel geometry: --disable-lcd-text, layers at non-integral offsets...;
 *   SkScalerContext::kGenA8FromLCD_Flag). */
enum { DWG_LCD_RGB = 0, DWG_LCD_BGR = 1, DWG_GRAY = 2, DWG_GRAY_FROM_LCD = 3 };

typedef struct {
    int left;        /* pixel x of column 0, relative to the glyph origin */
    int top;         /* rows above the baseline of row 0 (FreeType bitmap_top) */
    int width, rows; /* in pixels */
    int channels;    /* 3 (LCD, R G B or B G R order) or 1 (gray) */
    uint8_t *buf;    /* rows * width * channels, malloc'd; NULL if empty */
} dwg_image;

/* data must stay valid for the lifetime of the process (fonts are never closed).
 * Returns NULL if the font is not a TrueType-outline font the engine handles. */
dwg_font *dwg_font_open(const uint8_t *data, size_t size, int face_index);
int dwg_glyph_count(const dwg_font *f);

/* ppem: pixels per em. fx, fy: subpixel offset of the origin in pixels ([0,1)),
 * x to the right and y up (FreeType convention).
 * Returns 0 on success (out->buf may be NULL for empty glyphs), nonzero when
 * the engine cannot do this glyph (caller falls back to its own rasteriser). */
int dwg_render(dwg_font *f, double ppem, unsigned gid, double fx, double fy, int mode,
               dwg_image *out);
void dwg_image_free(dwg_image *img);

#ifdef __cplusplus
}
#endif
