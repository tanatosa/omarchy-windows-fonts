/* Smart dropout (flags & 4): the dropout pixel is the one containing the
 * midpoint of the two edges' exact intersections with the scanline.  Each
 * crossing carries a tag (sv+0x110): (index of the segment's first point in
 * the point list << 2) | type, type 0 = line, 1 = quadratic, 2 = vertex.
 * Results are 26.6. */

static int32_t isect_row(const SV *s, int y, uint16_t tag) {
    const int32_t *X = s->px + (tag >> 2), *Y = s->py + (tag >> 2);
    int32_t c = (y << 6) + 0x20;
    switch (tag & 3) {
    case 0:
        return X[0] + rdiv(Y[1] - Y[0], (int64_t)(c - Y[0]) * (X[1] - X[0]));
    case 1: {
        int32_t lx, ly, hx, hy, cx = X[1], cy = Y[1];
        if (Y[0] < Y[2]) { lx = X[0]; ly = Y[0]; hx = X[2]; hy = Y[2]; }
        else { lx = X[2]; ly = Y[2]; hx = X[0]; hy = Y[0]; }
        for (int it = 0; it < 4096; it++) {
            int32_t mx = (2 * cx + 1 + hx + lx) >> 2, my = (ly + 1 + hy + 2 * cy) >> 2;
            if (my == c) return mx;
            if (my > c) { cx = (cx + lx) >> 1; cy = (cy + ly) >> 1; hx = mx; hy = my; }
            else { cx = (cx + hx) >> 1; cy = (cy + hy) >> 1; lx = mx; ly = my; }
        }
        return (2 * cx + 1 + hx + lx) >> 2;
    }
    default:
        return X[0];
    }
}

static int32_t isect_col(const SV *s, int x, uint16_t tag) {
    const int32_t *X = s->px + (tag >> 2), *Y = s->py + (tag >> 2);
    int32_t c = (x << 6) + 0x20;
    switch (tag & 3) {
    case 0:
        return Y[0] + rdiv(X[1] - X[0], (int64_t)(c - X[0]) * (Y[1] - Y[0]));
    case 1: {
        int32_t lx, ly, hx, hy, cx = X[1], cy = Y[1];
        if (X[0] < X[2]) { lx = X[0]; ly = Y[0]; hx = X[2]; hy = Y[2]; }
        else { lx = X[2]; ly = Y[2]; hx = X[0]; hy = Y[0]; }
        for (int it = 0; it < 4096; it++) {
            int32_t mx = (2 * cx + 1 + hx + lx) >> 2, my = (2 * cy + 1 + hy + ly) >> 2;
            if (mx == c) return my;
            if (mx > c) { cx = (cx + lx) >> 1; cy = (cy + ly) >> 1; hx = mx; hy = my; }
            else { cx = (cx + hx) >> 1; cy = (cy + hy) >> 1; lx = mx; ly = my; }
        }
        return (2 * cy + 1 + hy + ly) >> 2;
    }
    default:
        return Y[0];
    }
}

static int smart_row(const SV *s, int y, uint16_t tu, uint16_t td, int *out) {
    if ((tu & 3) == 3 || (td & 3) == 3) return ERR_RANGE;
    *out = (isect_row(s, y, tu) + isect_row(s, y, td) - 1) >> 7;
    return 0;
}

static int smart_col(const SV *s, int x, uint16_t tl, uint16_t tr, int *out) {
    if ((tl & 3) == 3 || (tr & 3) == 3) return ERR_RANGE;
    *out = (isect_col(s, x, tl) + isect_col(s, x, tr) - 1) >> 7;
    return 0;
}
