/* ttorient.inc - DirectWrite-compatible contour orientation check (ray test,
 * quadratic crossing and division helpers below).
 * Sets element+0x58[c] bit 0 when contour c runs "backwards" for its nesting
 * level: the turn direction at an extreme point disagrees with the parity of
 * a ray cast from that point across the other contours.  Coordinates are
 * doubled FUnits (implied on-curve midpoints stay integral). */

typedef struct { int32_t x, y; } opt;

/* (n / d) as 16.16 in (0, 1] or a sentinel outside it */
static int64_t or_tdiv(int64_t n, int64_t d) {
    int64_t an = n < 0 ? -n : n;
    if ((n < 0) == (d < 0)) {
        int64_t ad = d < 0 ? -d : d;
        if (an < ad) return 1;
        if (an > ad << 16) return 0x10001;
        return (ad / 2 + an) / ad;
    } else {
        int64_t ad = n >= 0 ? -d : d;
        if (an < ad) return -1;
        if (an > ad << 16) return -0x10001;
        return -((ad / 2 + an) / ad);
    }
}

/* crossings of the ray P->Q with the quadratic a0, a1, a2 */
static int or_quad(opt P, opt Q, opt a0, opt a1, opt a2) {
    int32_t rx = Q.x - P.x, ry = Q.y - P.y;
    int32_t bx2 = 2 * (a1.x - a0.x), by2 = 2 * (a1.y - a0.y);
    int32_t cx = a0.x - 2 * a1.x + a2.x, cy = a0.y - 2 * a1.y + a2.y;
    int32_t K = rx * a0.y - rx * P.y - a0.x * ry + P.x * ry;
    int32_t L = by2 * rx - bx2 * ry;
    int32_t M = cy * rx - cx * ry;
    int64_t t[2]; int nt = 0;
    if (M == 0) {
        if (L == 0) return 0;
        t[nt++] = or_tdiv(-((int64_t)K << 16), L);
    } else {
        int64_t m2 = 2 * (int64_t)M;
        int64_t disc = (int64_t)L * L - m2 * K * 2;
        if (disc < 0) return 0;
        if (disc == 0) t[nt++] = or_tdiv(-((int64_t)L << 16), m2);
        else {
            uint64_t r = 0, b = 0x4000000000000000ULL, d = (uint64_t)disc;
            do {
                if (r + b <= d) { d -= r + b; r |= 2 * b; }
                d += d; b >>= 1;
            } while (b >= 0x8000);
            int64_t S = ((int64_t)r + 0x8000) >> 16, L16 = (int64_t)L << 16;
            t[nt++] = or_tdiv(S - L16, m2);
            t[nt++] = or_tdiv(-(L16 + S), m2);
        }
    }
    int cnt = 0;
    int32_t arx = rx < 0 ? -rx : rx, ary = ry < 0 ? -ry : ry;
    for (int k = 0; k < nt; k++) {
        int64_t u = t[k];
        if ((uint64_t)(u - 1) > 0xffff) continue;
        if (arx > ary) {
            int64_t v = ((int64_t)cx * u + ((int64_t)bx2 << 16)) * u + ((int64_t)(a0.x - P.x) << 32);
            if (rx >= 0) { if (v > 0 && v <= (int64_t)rx << 32) cnt++; }
            else if ((int64_t)rx << 32 <= v && v < 0) cnt++;
        } else {
            int64_t v = ((int64_t)cy * u + ((int64_t)by2 << 16)) * u + ((int64_t)(a0.y - P.y) << 32);
            if (ry >= 0) { if (v > 0 && v <= (int64_t)ry << 32) cnt++; }
            else if ((int64_t)ry << 32 <= v && v < 0) cnt++;
        }
    }
    return cnt;
}

/* line segment A->B against the ray */
static int or_line(opt P, opt Q, opt A, opt B) {
    int32_t sx = B.x - A.x, sy = B.y - A.y, rx = Q.x - P.x, ry = Q.y - P.y;
    int32_t det = rx * sy - ry * sx;
    if (!det) return 0;
    int32_t num = P.x * ry - rx * P.y - A.x * ry + rx * A.y;
    int64_t n = -(int64_t)num << 16, d = det, u;
    if ((n < 0) != (d < 0)) return 0;
    int64_t an = n < 0 ? -n : n, ad = d < 0 ? -d : d;
    if (an < ad) u = 1;
    else if (an > ad << 16) return 0;
    else u = (ad / 2 + an) / ad;
    if ((uint64_t)(u - 1) > 0xffff) return 0;
    int32_t arx = rx < 0 ? -rx : rx, ary = ry < 0 ? -ry : ry;
    if (arx > ary) {
        int64_t v = ((int64_t)(A.x - P.x) << 16) + (int64_t)sx * u;
        if (rx >= 0) return v > 0 && v <= (int64_t)rx << 16;
        return (int64_t)rx << 16 <= v && v < 0;
    } else {
        int64_t v = ((int64_t)(A.y - P.y) << 16) + (int64_t)sy * u;
        if (ry >= 0) return v > 0 && v <= (int64_t)ry << 16;
        return (int64_t)ry << 16 <= v && v < 0;
    }
}

/* bounding-box prefilter per ray direction */
static int or_box(int which, opt P, int32_t mnx, int32_t mny, int32_t mxx, int32_t mxy) {
    switch (which) {
    case 0: return !(mny > P.y || mxy < P.y || mnx > P.x);
    case 1: return !(mny > P.y || mxy < P.y) && mxx >= P.x;
    case 2: return !(mxx < P.x || mny > P.y || mnx > P.x);
    default: return !(mnx > P.x || mxx < P.x || mxy < P.y);
    }
}

static int or_test(const uint8_t *e, int c, int which, int idx, opt X) {
    const int32_t *OX = EP32(e, E_OOX), *OY = EP32(e, E_OOY);
    const uint8_t *on = EP8(e, E_ONC);
    const int16_t *SP = EP16(e, E_SP), *EPn = EP16(e, E_EP);
    int s = SP[c];
    int16_t n = (int16_t)((uint16_t)(EPn[c] - SP[c]) + 1);
    opt P, Q;
    switch (which) {
    case 0: P = (opt){ X.x + 1, X.y }; Q = (opt){ -32768, X.y - 1 }; break;
    case 1: P = (opt){ X.x - 1, X.y }; Q = (opt){ 0x7fff, X.y - 1 }; break;
    case 2: P = (opt){ X.x, X.y + 1 }; Q = (opt){ X.x - 1, -32768 }; break;
    default: P = (opt){ X.x, X.y - 1 }; Q = (opt){ X.x - 1, 0x7fff }; break;
    }
    /* local turn: first non-collinear turn walking forward from the extreme point */
    int local = 0;
    {
        int bp = (int16_t)(idx - s);
        int prev = s + (int16_t)((bp - 1 + n) % n);
        int32_t dx = OX[idx] - OX[prev], dy = OY[idx] - OY[prev];
        int32_t px = OX[idx], py = OY[idx];
        int di = 0;
        for (int16_t k = 0; k < n; k++) {
            if (di) { if (di > 0) local = 2; break; }
            int nx_ = s + (int16_t)((bp + 1) % n);
            int32_t nx = OX[nx_], ny = OY[nx_];
            if (!(px == nx && py == ny)) {
                int32_t ex = nx - px, ey = ny - py;
                int32_t cr = ey * dx - ex * dy;
                di = cr < 0 ? -1 : cr > 0;
                px = nx; py = ny; dx = ex; dy = ey;
            }
            bp = (int16_t)((bp + 1) % n);
        }
    }
    int cnt = 0;
    int nc = FLD(int16_t, e, E_NC);
    opt anc = { 0, 0 };
    for (int j = 0; j < nc; j++) {
        if (j == c) continue;
        int sj = SP[j], ej = EPn[j];
        if ((int16_t)(ej - sj + 1) <= 2) continue;
        opt A = { 2 * OX[sj], 2 * OY[sj] };
        int onA = on[sj];
        if (!onA) {
            opt Ee = { 2 * OX[ej], 2 * OY[ej] };
            anc = on[ej] ? Ee : (opt){ (Ee.x + A.x) >> 1, (Ee.y + A.y) >> 1 };
        }
        int i = sj;
        for (;;) {
            int ni = i == ej ? sj : i + 1;
            opt B = { 2 * OX[ni], 2 * OY[ni] };
            int onB = on[ni];
            int kind = (onA ? 2 : 0) | (onB ? 1 : 0);
            if (kind == 3) {
                if (!(A.x == B.x && A.y == B.y)) {
                    int32_t mnx = B.x < A.x ? B.x : A.x, mny = B.y < A.y ? B.y : A.y;
                    int32_t mxx = B.x > A.x ? B.x : A.x, mxy = B.y > A.y ? B.y : A.y;
                    if (or_box(which, P, mnx, mny, mxx, mxy)) cnt += or_line(P, Q, A, B);
                }
            } else if (kind == 2) {
                anc = A;
            } else {
                opt E = kind == 1 ? B : (opt){ (A.x + B.x) >> 1, (A.y + B.y) >> 1 };
                if (!(anc.x == E.x && anc.y == E.y)) {
                    int32_t mnx = anc.x, mny = anc.y, mxx = anc.x, mxy = anc.y;
                    if (A.x < mnx) mnx = A.x;
                    if (E.x < mnx) mnx = E.x;
                    if (A.y < mny) mny = A.y;
                    if (E.y < mny) mny = E.y;
                    if (A.x > mxx) mxx = A.x;
                    if (E.x > mxx) mxx = E.x;
                    if (A.y > mxy) mxy = A.y;
                    if (E.y > mxy) mxy = E.y;
                    if (or_box(which, P, mnx, mny, mxx, mxy)) cnt += or_quad(P, Q, anc, A, E);
                }
                if (kind == 0) anc = E;
            }
            A = B; onA = onB; i = ni;
            if (i == sj) break;
        }
    }
    return ((~cnt & 1) * 2) == local;
}

/* point of a quadratic's extreme (fd2/12c8/1176/e96); axis 0 = x, 1 = y */
static opt or_curve_ext(const uint8_t *e, int i, int s, int ep_, int axis, int max) {
    const int32_t *OX = EP32(e, E_OOX), *OY = EP32(e, E_OOY);
    const uint8_t *on = EP8(e, E_ONC);
    int nx = i == ep_ ? s : i + 1, pv = i == s ? ep_ : i - 1;
    int32_t X0 = on[pv] & 1 ? 2 * OX[pv] : OX[i] + OX[pv], Y0 = on[pv] & 1 ? 2 * OY[pv] : OY[i] + OY[pv];
    int32_t X2 = on[nx] & 1 ? 2 * OX[nx] : OX[nx] + OX[i], Y2 = on[nx] & 1 ? 2 * OY[nx] : OY[nx] + OY[i];
    int32_t X1 = 2 * OX[i], Y1 = 2 * OY[i];
    int32_t D = axis ? Y0 - 2 * Y1 + Y2 : X0 - 2 * X1 + X2;
    if (!D) return (opt){ X1, Y1 };
    int64_t A = axis ? Y0 - Y1 : X0 - X1, B = axis ? Y2 - Y1 : X2 - X1, D2 = (int64_t)D * D;
    int64_t xn = ((int64_t)X0 * B + 2 * (int64_t)X1 * A) * B + (int64_t)X2 * A * A;
    int64_t yn = ((int64_t)Y0 * B + 2 * (int64_t)Y1 * A) * B + (int64_t)Y2 * A * A;
    int64_t main_ = axis ? yn : xn, other = axis ? xn : yn;
    int32_t mv = (int32_t)(max ? (D2 - 1 + main_) / D2 : main_ / D2);
    int32_t ov = (int32_t)(other >= 0 ? (other + D2) / D2 : -((D2 - other) / D2));
    return axis ? (opt){ ov, mv } : (opt){ mv, ov };
}

static void orient(uint8_t *e) {
    int nc = FLD(int16_t, e, E_NC);
    const int32_t *OX = EP32(e, E_OOX), *OY = EP32(e, E_OOY);
    const uint8_t *on = EP8(e, E_ONC);
    for (int c = 0; c < nc; c++) {
        EP8(e, E_ORIENT)[c] = 0;
        int s = EP16(e, E_SP)[c], ep_ = EP16(e, E_EP)[c];
        if ((int16_t)(ep_ - s + 1) <= 2) continue;
        int32_t mnx = 0x7fffffff, mxx = (int32_t)0x80000000, mny = 0x7fffffff, mxy = (int32_t)0x80000000;
        int idx[4] = { -1, -1, -1, -1 };
        opt ext[4] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
        for (int i = s; i <= ep_; i++) {
            int32_t x = OX[i], y = OY[i];
            int rep;
#define SETX(k, axis, mx) do { idx[k] = i; ext[k] = on[i] ? (opt){ 2 * x, 2 * y } : or_curve_ext(e, i, s, ep_, axis, mx); } while (0)
            rep = x < mnx;
            if (!rep && x == mnx) { int o = idx[0]; rep = !on[o] ? 1 : !on[i] ? 0 : OY[i] < OY[o]; }
            if (rep) { mnx = x; SETX(0, 0, 0); }
            rep = x > mxx;
            if (!rep && x == mxx) { int o = idx[1]; rep = !on[o] ? 1 : !on[i] ? 0 : OY[i] > OY[o]; }
            if (rep) { mxx = x; SETX(1, 0, 1); }
            rep = y < mny;
            if (!rep && y == mny) { int o = idx[2]; rep = !on[o] ? 1 : !on[i] ? 0 : OX[i] > OX[o]; }
            if (rep) { mny = y; SETX(2, 1, 0); }
            rep = y > mxy;
            if (!rep && y == mxy) { int o = idx[3]; rep = !on[o] ? 1 : !on[i] ? 0 : OX[i] < OX[o]; }
            if (rep) { mxy = y; SETX(3, 1, 1); }
#undef SETX
        }
        int32_t x0 = OX[idx[0]], y0 = OY[idx[0]];
#define DIST(k) (abs(OX[idx[k]] - x0) + abs(OY[idx[k]] - y0))
        int32_t d1 = DIST(1), d2 = DIST(2), d3 = DIST(3);
#undef DIST
        int second, third;
        if (d2 > d3) { second = 2; third = d3 <= d1 ? 1 : 3; }
        else { second = 3; third = d2 > d1 ? 2 : 1; }
        int b = or_test(e, c, 0, idx[0], ext[0]);
        int a = or_test(e, c, second, idx[second], ext[second]);
        if (a != b) b = or_test(e, c, third, idx[third], ext[third]);
        if (b) EP8(e, E_ORIENT)[c] |= 1;
    }
}
