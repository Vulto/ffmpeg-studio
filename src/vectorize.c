/* Vectorize: bitmap → SVG, our own tracer (MIT), replacing potrace (GPL).
 *   1. threshold luminance (transparent pixels count as white)
 *   2. drop specks smaller than `speck` pixels (4-connected components, black and white)
 *   3. trace every black/white boundary along pixel edges into closed lattice polygons
 *      (black on the right: outer contours clockwise, holes counter-clockwise → nonzero = evenodd)
 *   4. simplify each polygon (collinear removal + Ramer–Douglas–Peucker, tolerance ~0.75 px)
 *   5. smooth: corners (turn > ~60°) stay sharp, other vertices get Catmull-Rom tangents → cubic Béziers
 * Everything runs in-process. */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { float x, y; } V2;
typedef struct { V2 *p; int n, cap; } Poly;

static void poly_push(Poly *P, float x, float y)
{
    if (P->n == P->cap) { P->cap = P->cap ? P->cap * 2 : 64; P->p = realloc(P->p, sizeof(V2) * (size_t)P->cap); }
    P->p[P->n++] = (V2){ x, y };
}

/* flood-fill components of one colour smaller than min → flip them */
static void despeckle(unsigned char *b, int w, int h, int min)
{
    if (min <= 1) return;
    int *stack = malloc(sizeof(int) * (size_t)w * h), *comp = malloc(sizeof(int) * (size_t)w * h);
    unsigned char *seen = calloc((size_t)w * h, 1);
    if (!stack || !comp || !seen) { free(stack); free(comp); free(seen); return; }
    for (int s = 0; s < w * h; s++) {
        if (seen[s]) continue;
        unsigned char c = b[s];
        int sp = 0, nc = 0; stack[sp++] = s; seen[s] = 1;
        while (sp) {
            int q = stack[--sp]; comp[nc++] = q;
            int x = q % w, y = q / w;
            int nb[4] = { x > 0 ? q - 1 : -1, x < w - 1 ? q + 1 : -1, y > 0 ? q - w : -1, y < h - 1 ? q + w : -1 };
            for (int k = 0; k < 4; k++) if (nb[k] >= 0 && !seen[nb[k]] && b[nb[k]] == c) { seen[nb[k]] = 1; stack[sp++] = nb[k]; }
        }
        if (nc < min) {   /* touching the border: keep (it's background, not a speck) */
            bool border = false;
            for (int i = 0; i < nc && !border; i++) { int x = comp[i] % w, y = comp[i] / w; border = x == 0 || y == 0 || x == w - 1 || y == h - 1; }
            if (!border) for (int i = 0; i < nc; i++) b[comp[i]] = !c;
        }
    }
    free(stack); free(comp); free(seen);
}

/* edge tracing on the (w+1)×(h+1) vertex lattice.  Directed edges have black on their right.
 * out[v] bit d: an unused edge leaves vertex v in direction d (0 right, 1 down, 2 left, 3 up). */
static int trace(const unsigned char *b, int w, int h, Poly **polys_out)
{
    int W = w + 1, H = h + 1;
    unsigned char *out = calloc((size_t)W * H, 1);
    if (!out) return 0;
#define BLK(x, y) ((x) >= 0 && (y) >= 0 && (x) < w && (y) < h && b[(size_t)(y) * w + (x)])
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        if (!BLK(x, y)) continue;
        /* clockwise around the black pixel (y down): top edge →, right edge ↓, bottom ←, left ↑ */
        if (!BLK(x, y - 1)) out[(size_t)y * W + x] |= 1;                 /* (x,y) → (x+1,y) */
        if (!BLK(x + 1, y)) out[(size_t)y * W + x + 1] |= 2;             /* (x+1,y) ↓ (x+1,y+1) */
        if (!BLK(x, y + 1)) out[(size_t)(y + 1) * W + x + 1] |= 4;       /* (x+1,y+1) ← (x,y+1) */
        if (!BLK(x - 1, y)) out[(size_t)(y + 1) * W + x] |= 8;           /* (x,y+1) ↑ (x,y) */
    }
    static const int DX[4] = { 1, 0, -1, 0 }, DY[4] = { 0, 1, 0, -1 };
    Poly *polys = nullptr; int np = 0, cp = 0;
    for (int v0 = 0; v0 < W * H; v0++) {
        while (out[v0]) {
            int d = __builtin_ctz(out[v0]);
            Poly P = { 0 };
            int x = v0 % W, y = v0 / W;
            int sx = x, sy = y;
            for (;;) {
                poly_push(&P, (float)x, (float)y);
                out[(size_t)y * W + x] &= (unsigned char)~(1u << d);
                x += DX[d]; y += DY[d];
                if (x == sx && y == sy) break;
                unsigned char o = out[(size_t)y * W + x];
                if (!o) break;   /* should not happen on a closed boundary */
                /* prefer turning right (keeps diagonal black pixels apart, like potrace's default policy… minus "minority") */
                int r = (d + 1) & 3, s = d, l = (d + 3) & 3;
                d = (o >> r & 1) ? r : (o >> s & 1) ? s : (o >> l & 1) ? l : __builtin_ctz(o);
            }
            if (P.n >= 4) {
                if (np == cp) { cp = cp ? cp * 2 : 64; polys = realloc(polys, sizeof(Poly) * (size_t)cp); }
                polys[np++] = P;
            } else free(P.p);
        }
    }
#undef BLK
    free(out);
    *polys_out = polys;
    return np;
}

static float seg_dist(V2 p, V2 a, V2 b)
{
    float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    float ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
    return sqrtf(ex * ex + ey * ey);
}

static void rdp(const V2 *p, int i0, int i1, float eps, unsigned char *keep)
{
    if (i1 <= i0 + 1) return;
    float best = -1; int bi = -1;
    for (int i = i0 + 1; i < i1; i++) { float d = seg_dist(p[i], p[i0], p[i1]); if (d > best) { best = d; bi = i; } }
    if (best > eps) { keep[bi] = 1; rdp(p, i0, bi, eps, keep); rdp(p, bi, i1, eps, keep); }
}

/* lattice polygon → simplified polygon.  Pixel-edge staircases become their midpoints first,
 * so a diagonal staircase turns into one straight line instead of a zigzag. */
static void simplify(Poly *P, float eps)
{
    int n = P->n;
    if (n < 3) { P->n = 0; return; }
    V2 *m = malloc(sizeof(V2) * (size_t)n), *ring = malloc(sizeof(V2) * (size_t)(n + 1));
    unsigned char *keep = calloc((size_t)n + 1, 1);
    if (!m || !ring || !keep) { free(m); free(ring); free(keep); return; }
    for (int i = 0; i < n; i++) { V2 a = P->p[i], b = P->p[(i + 1) % n]; m[i] = (V2){ (a.x + b.x) / 2, (a.y + b.y) / 2 }; }
    /* split the closed ring at its two farthest-apart points, RDP each half */
    int far = 0; float fd = -1;
    for (int i = 1; i < n; i++) { float dx = m[i].x - m[0].x, dy = m[i].y - m[0].y, d = dx * dx + dy * dy; if (d > fd) { fd = d; far = i; } }
    for (int i = 0; i <= n; i++) ring[i] = m[i % n];
    keep[0] = keep[far] = keep[n] = 1;
    rdp(ring, 0, far, eps, keep); rdp(ring, far, n, eps, keep);
    P->n = 0;
    for (int i = 0; i < n; i++) if (keep[i]) poly_push(P, ring[i].x, ring[i].y);
    free(m); free(ring); free(keep);
}

static void fmt_num(char *b, size_t cap, float v)
{
    int n = snprintf(b, cap, "%.2f", v);   /* always has a '.', so trimming stops there */
    while (n > 1 && b[n - 1] == '0') b[--n] = 0;
    if (n > 1 && b[n - 1] == '.') b[--n] = 0;
}

/* append one closed path: corners stay sharp, the rest become Catmull-Rom cubic Béziers */
static void emit_path(FILE *f, const Poly *P, float corner_cos)
{
    int n = P->n;
    if (n < 3) return;
    const V2 *p = P->p;
    unsigned char *corner = malloc((size_t)n);
    for (int i = 0; i < n; i++) {
        V2 a = p[(i + n - 1) % n], b = p[i], c = p[(i + 1) % n];
        float ux = b.x - a.x, uy = b.y - a.y, vx = c.x - b.x, vy = c.y - b.y;
        float lu = sqrtf(ux * ux + uy * uy), lv = sqrtf(vx * vx + vy * vy);
        corner[i] = lu > 0 && lv > 0 ? (ux * vx + uy * vy) / (lu * lv) < corner_cos : 1;
    }
    char s1[24], s2[24], s3[24], s4[24], s5[24], s6[24];
    fmt_num(s1, sizeof s1, p[0].x); fmt_num(s2, sizeof s2, p[0].y);
    fprintf(f, "M%s %s", s1, s2);
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        V2 a = p[i], b = p[j];
        if (corner[i] && corner[j]) { fmt_num(s1, sizeof s1, b.x); fmt_num(s2, sizeof s2, b.y); fprintf(f, "L%s %s", s1, s2); continue; }
        V2 pa = p[(i + n - 1) % n], nb = p[(j + 1) % n];
        V2 c1 = corner[i] ? (V2){ a.x + (b.x - a.x) / 3, a.y + (b.y - a.y) / 3 } : (V2){ a.x + (b.x - pa.x) / 6, a.y + (b.y - pa.y) / 6 };
        V2 c2 = corner[j] ? (V2){ b.x - (b.x - a.x) / 3, b.y - (b.y - a.y) / 3 } : (V2){ b.x - (nb.x - a.x) / 6, b.y - (nb.y - a.y) / 6 };
        fmt_num(s1, sizeof s1, c1.x); fmt_num(s2, sizeof s2, c1.y); fmt_num(s3, sizeof s3, c2.x);
        fmt_num(s4, sizeof s4, c2.y); fmt_num(s5, sizeof s5, b.x); fmt_num(s6, sizeof s6, b.y);
        fprintf(f, "C%s %s %s %s %s %s", s1, s2, s3, s4, s5, s6);
    }
    fputc('Z', f);
    free(corner);
}

bool vectorize_image(const char *in, const char *out, double threshold, int *paths, char *msg, size_t cap)
{
    AvInfo info;
    if (!av_probe(in, &info)) { snprintf(msg, cap, "can't read %s: %s", path_base(in), info.error); return false; }
    Image im;
    char err[160] = "";
    if (!av_thumbnail(in, info.w, info.h, &im, err, sizeof err)) { snprintf(msg, cap, "can't decode %s: %s", path_base(in), err); return false; }
    int w = im.width, h = im.height;
    unsigned char *b = malloc((size_t)w * h);
    const unsigned char *px = im.data;
    int thr = (int)lround(threshold * 255);
    for (int i = 0; i < w * h; i++) {
        const unsigned char *q = px + (size_t)i * 4;
        int a = q[3], y = (q[0] * 54 + q[1] * 183 + q[2] * 19) >> 8;   /* BT.709 luma */
        y = (y * a + 255 * (255 - a)) / 255;                              /* transparent = white */
        b[i] = y < thr;
    }
    UnloadImage(im);
    despeckle(b, w, h, 3);
    Poly *polys = nullptr;
    int np = trace(b, w, h, &polys);
    free(b);
    char tmp[PATH_MAX + 8]; snprintf(tmp, sizeof tmp, "%s.part", out);
    FILE *f = fopen(tmp, "w");
    if (!f) { snprintf(msg, cap, "can't write %s", out); for (int i = 0; i < np; i++) free(polys[i].p); free(polys); return false; }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">\n"
               "<!-- traced by ffmpeg-studio (threshold %.2f) -->\n<path fill=\"#000\" fill-rule=\"nonzero\" d=\"", w, h, w, h, threshold);
    int kept = 0;
    for (int i = 0; i < np; i++) {
        simplify(&polys[i], 0.5f);
        if (polys[i].n >= 3) { emit_path(f, &polys[i], 0.5f); kept++; }
        free(polys[i].p);
    }
    free(polys);
    fprintf(f, "\"/>\n</svg>\n");
    bool ok = fclose(f) == 0 && rename(tmp, out) == 0;
    if (!ok) { unlink(tmp); snprintf(msg, cap, "can't write %s", out); return false; }
    if (paths) *paths = kept;
    snprintf(msg, cap, "%dx%d, %d contour%s", w, h, kept, kept == 1 ? "" : "s");
    return true;
}
