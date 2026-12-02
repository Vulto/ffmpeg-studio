/* Theme, fonts, drawing primitives, icons and small utilities. */
#include "app.h"
#include "assets.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

Theme T;

static Color hex(uint32_t v) { return (Color){ (v >> 16) & 255, (v >> 8) & 255, v & 255, 255 }; }
static Color hexa(uint32_t v, float a) { Color c = hex(v); c.a = (unsigned char)(a * 255.f + .5f); return c; }

void theme_apply(bool dark)
{
    /* values copied from src/index.css, lib/canvasThemes.ts, lib/terminalThemes.ts */
    T.dark = dark;
    if (dark) {
        T.surface_base = hex(0x0a0a0a); T.surface_inset = hex(0x111213);
        T.surface_l1 = hex(0x1a1a1a);   T.surface_l2 = hex(0x222222);
        T.accent = hex(0x60a5fa);       T.fg_primary = hex(0xf8f8f8);
        T.fg_secondary = hex(0xababab); T.border_l1 = hex(0x262626);
        T.ghost_hover = hex(0x1e1e1e);  T.ghost_active = hex(0x2b2b2b);
        T.canvas_bg = hex(0x141414);    T.node_bg = hex(0x1e1e1e);
        T.dot = hex(0x777777);          T.minimap_bg = hex(0x141414);
        T.minimap_mask = hexa(0x3c3c3c, .6f); T.minimap_node = hex(0x2b2b2b);
        T.term_fg = hex(0xf8f8f8);      T.term_sel = hex(0x3c3c3c);
        uint32_t a[16] = { 0x111213, 0xf87171, 0x4ade80, 0xfacc15, 0x60a5fa, 0xc084fc, 0x22d3ee, 0xf8f8f8,
                           0xababab, 0xf87171, 0x4ade80, 0xfacc15, 0x60a5fa, 0xc084fc, 0x22d3ee, 0xffffff };
        for (int i = 0; i < 16; i++) T.ansi[i] = hex(a[i]);
    } else {
        T.surface_base = hex(0xf5f5f5); T.surface_inset = hex(0xffffff);
        T.surface_l1 = hex(0xfafafa);   T.surface_l2 = hex(0xf0f0f0);
        T.accent = hex(0x2563eb);       T.fg_primary = hex(0x171717);
        T.fg_secondary = hex(0x737373); T.border_l1 = hex(0xe5e5e5);
        T.ghost_hover = hex(0xebebeb);  T.ghost_active = hex(0xe0e0e0);
        T.canvas_bg = hex(0xebebeb);    T.node_bg = hex(0xffffff);
        T.dot = hex(0xbbbbbb);          T.minimap_bg = hex(0xf5f5f5);
        T.minimap_mask = hexa(0xa3a3a3, .6f); T.minimap_node = hex(0xd4d4d4);
        T.term_fg = hex(0x171717);      T.term_sel = hex(0xd4d4d4);
        uint32_t a[16] = { 0x171717, 0xdc2626, 0x16a34a, 0xca8a04, 0x2563eb, 0x9333ea, 0x0891b2, 0xfafafa,
                           0x737373, 0xdc2626, 0x16a34a, 0xca8a04, 0x2563eb, 0x9333ea, 0x0891b2, 0xffffff };
        for (int i = 0; i < 16; i++) T.ansi[i] = hex(a[i]);
    }
    T.term_bg = T.surface_inset;   /* .xterm-viewport is transparent over bg-surface-inset */
    T.red400 = hex(0xf87171); T.red500 = hex(0xef4444);
    T.green400 = hex(0x4ade80); T.green500 = hex(0x22c55e);
}

/* ------------------------------------------------------------------ fonts / interface zoom */
typedef struct { FontFace face; int px; Font font; } FontSlot;
static FontSlot slots[48];
static int nslots;


int ui_px(int logical)
{
    if (logical <= 0) return logical;
    int v = (int)lroundf((float)logical * (app.ui_scale > 0 ? app.ui_scale : 1.f));
    return v < 1 ? 1 : v;
}

float ui_f(float logical)
{
    return logical * (app.ui_scale > 0 ? app.ui_scale : 1.f);
}

float ui_snap_scale(float s)
{
    if (!isfinite(s) || s <= 0.f) return 1.f;
    float q = nearbyintf(s / UI_SCALE_STEP) * UI_SCALE_STEP;
    q = roundf(q * 100.f) / 100.f;
    if (q < UI_SCALE_MIN) q = UI_SCALE_MIN;
    if (q > UI_SCALE_MAX) q = UI_SCALE_MAX;
    return q;
}

static void fonts_reset_ui(void)
{
    for (int i = 0; i < nslots; i++) UnloadFont(slots[i].font);
    nslots = 0;
}

void ui_set_scale(float s)
{
    float ns = ui_snap_scale(s);
    float old = app.ui_scale > 0 ? app.ui_scale : 1.f;
    if (fabsf(ns - old) < 0.0001f) { app.ui_scale = ns; return; }
    int old_shelf = app.shelf_open ? (int)lroundf(168.f * old) : 0;
    app.ui_scale = ns;
    fonts_reset_ui();
    if (app.shelf_open) view.ox += (float)(old_shelf - ui_px(168));
}

/* ------------------------------------------------------------------ fonts
 * raylib sizes fonts by (ascent - descent) while CSS sizes by the em box, so we
 * scale by the face's (asc+desc)/upm ratio to match the web exactly. Glyph atlases
 * are rasterized at 2x and drawn at 1x (supersampled AA + half-pixel advances).
 * UI fonts take a logical pixel size and are re-rasterized at logical × ui_scale
 * so zooming the interface does not stretch a bitmap atlas. */
static Font canvas_reg, canvas_med;
static int *codepoints; static int ncodepoints;

static const float FACE_K[3] = { 1.2109375f, 1.2109375f, 1.3f };   /* Inter, Inter, Plex Mono */

static void build_codepoints(void)
{
    static const int extra[] = { 0x2010, 0x2011, 0x2012, 0x2013, 0x2014, 0x2015, 0x2018, 0x2019, 0x201A,
        0x201C, 0x201D, 0x201E, 0x2020, 0x2021, 0x2022, 0x2026, 0x2030, 0x2039, 0x203A, 0x2190, 0x2191,
        0x2192, 0x2193, 0x2248, 0x2264, 0x2265, 0x25CF, 0x25B6, 0x2713, 0x2717 };
    int n = (126 - 32 + 1) + (383 - 160 + 1) + (int)(sizeof extra / sizeof extra[0]) + 128;
    codepoints = malloc(sizeof(int) * (size_t)n);
    for (int c = 32; c <= 126; c++) codepoints[ncodepoints++] = c;
    for (int c = 160; c <= 383; c++) codepoints[ncodepoints++] = c;
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) codepoints[ncodepoints++] = extra[i];
    for (int c = 0x2500; c < 0x2580; c++) codepoints[ncodepoints++] = c;   /* box drawing (mono) */
}

static Font load_face(FontFace face, int base)
{
    const unsigned char *data; int len;
    switch (face) {
    case F_MED:  data = font_inter_medium;  len = font_inter_medium_len;  break;
    case F_MONO: data = font_plex_mono;     len = font_plex_mono_len;     break;
    default:     data = font_inter_regular; len = font_inter_regular_len; break;
    }
    Font f = LoadFontFromMemory(".ttf", data, len, base, codepoints, ncodepoints);
    return f;
}

void fonts_load(void)
{
    build_codepoints();
    canvas_reg = load_face(F_REG, 72);
    canvas_med = load_face(F_MED, 72);
    GenTextureMipmaps(&canvas_reg.texture);
    GenTextureMipmaps(&canvas_med.texture);
    SetTextureFilter(canvas_reg.texture, TEXTURE_FILTER_TRILINEAR);
    SetTextureFilter(canvas_med.texture, TEXTURE_FILTER_TRILINEAR);
}

void fonts_unload(void)
{
    fonts_reset_ui();
    UnloadFont(canvas_reg); UnloadFont(canvas_med);
    free(codepoints);
}

Font font_get(FontFace face, int px)
{
    int spx = ui_px(px);
    for (int i = 0; i < nslots; i++)
        if (slots[i].face == face && slots[i].px == spx) return slots[i].font;
    Font f = load_face(face, (int)lroundf(spx * FACE_K[face] * 2.f));
    SetTextureFilter(f.texture, TEXTURE_FILTER_BILINEAR);
    if (nslots == (int)(sizeof slots / sizeof slots[0])) { UnloadFont(slots[0].font); memmove(slots, slots + 1, sizeof slots[0] * (size_t)(nslots - 1)); nslots--; }
    if (nslots < (int)(sizeof slots / sizeof slots[0])) slots[nslots++] = (FontSlot){ face, spx, f };
    return f;
}

Font font_canvas(bool medium) { return medium ? canvas_med : canvas_reg; }

static float draw_size(FontFace face, int px) { return ui_f((float)px) * FACE_K[face]; }

float text_w(FontFace face, int px, const char *s)
{
    if (!s || !*s) return 0;
    return MeasureTextEx(font_get(face, px), s, draw_size(face, px), face == F_MONO ? 0.f : -0.1f).x;
}

void text(FontFace face, int px, const char *s, float x, float y, Color c)
{
    if (!s || !*s) return;
    DrawTextEx(font_get(face, px), s, (Vector2){ roundf(x), roundf(y) }, draw_size(face, px),
               face == F_MONO ? 0.f : -0.1f, c);
}

void text_line(FontFace face, int px, const char *s, float x, float y, float lh, Color c)
{
    text(face, px, s, x, y + (lh - draw_size(face, px)) * .5f, c);
}

void text_trunc(FontFace face, int px, const char *s, float x, float y, float lh, float maxw, Color c)
{
    if (!s) return;
    if (text_w(face, px, s) <= maxw) { text_line(face, px, s, x, y, lh, c); return; }
    char buf[512];
    size_t n = strlen(s);
    if (n > sizeof buf - 4) n = sizeof buf - 4;
    float ell = text_w(face, px, "…");
    while (n > 0) {
        n--;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   /* utf-8 boundary */
        memcpy(buf, s, n); buf[n] = 0;
        if (text_w(face, px, buf) + ell <= maxw) break;
    }
    memcpy(buf + n, "…", 4);
    text_line(face, px, buf, x, y, lh, c);
}

void text_center(FontFace face, int px, const char *s, Rectangle r, Color c)
{
    float w = text_w(face, px, s);
    text_line(face, px, s, r.x + (r.width - w) * .5f, r.y, r.height, c);
}

float text_wrap(FontFace face, int px, const char *s, float x, float y, float maxw, float lh, Color c, bool draw)
{
    char line[512]; size_t ln = 0; float cy = y;
    const char *p = s;
    while (*p) {
        const char *w = p;
        while (*p && *p != ' ' && *p != '\n') p++;
        size_t wl = (size_t)(p - w);
        char cand[512];
        snprintf(cand, sizeof cand, "%.*s%s%.*s", (int)ln, line, ln ? " " : "", (int)wl, w);
        if (ln && text_w(face, px, cand) > maxw) {
            if (draw) text_line(face, px, line, x, cy, lh, c);
            cy += lh;
            ln = 0;
            snprintf(cand, sizeof cand, "%.*s", (int)wl, w);
        }
        ln = strlen(cand); memcpy(line, cand, ln + 1);
        /* a single token wider than the box (paths, filter strings): hard-break it */
        while (ln > 1 && text_w(face, px, line) > maxw) {
            size_t cut = ln;
            char tmp[512];
            do {
                do cut--; while (cut > 1 && ((unsigned char)line[cut] & 0xC0) == 0x80);
                snprintf(tmp, sizeof tmp, "%.*s", (int)cut, line);
            } while (cut > 1 && text_w(face, px, tmp) > maxw);
            if (draw) text_line(face, px, tmp, x, cy, lh, c);
            cy += lh;
            memmove(line, line + cut, ln - cut + 1);
            ln -= cut;
        }
        if (*p == '\n') {
            if (draw) text_line(face, px, line, x, cy, lh, c);
            cy += lh; ln = 0; line[0] = 0; p++;
        } else if (*p == ' ') p++;
    }
    if (ln) { if (draw) text_line(face, px, line, x, cy, lh, c); cy += lh; }
    return cy - y;
}

/* ------------------------------------------------------------------ shapes */
Color with_alpha(Color c, float a) { c.a = (unsigned char)(c.a * a); return c; }

Color blend(Color top, Color bottom, float a)
{
    return (Color){ (unsigned char)(top.r * a + bottom.r * (1 - a)), (unsigned char)(top.g * a + bottom.g * (1 - a)),
                    (unsigned char)(top.b * a + bottom.b * (1 - a)), 255 };
}

void rrect(Rectangle r, float radius, Color c)
{
    if (r.width <= 0 || r.height <= 0) return;
    float m = fminf(r.width, r.height);
    if (radius <= 0.5f) { DrawRectangleRec(r, c); return; }
    float rn = fminf(1.f, 2.f * radius / m);
    DrawRectangleRounded(r, rn, radius > 8 ? 10 : 6, c);
}

void rrect_lines(Rectangle r, float radius, float thick, Color c)
{
    float m = fminf(r.width, r.height);
    if (m <= 0) return;
    float rn = fminf(1.f, 2.f * radius / m);
    DrawRectangleRoundedLinesEx(r, rn, radius > 8 ? 10 : 6, thick, c);
}

void rrect_border(Rectangle r, float radius, Color border, Color fill)
{
    rrect(r, radius, border);
    rrect((Rectangle){ r.x + 1, r.y + 1, r.width - 2, r.height - 2 }, fmaxf(0, radius - 1), fill);
}

/* clip drawn pixels to a rounded rectangle (screen space). used so media sits inside a rounded outline. */
static Shader rclip_shader;
static int rclip_loc_rect, rclip_loc_radius, rclip_loc_screen;
static bool rclip_ready;
static const char *RCLIP_FS =
    "#version 330\n"
    "in vec2 fragTexCoord; in vec4 fragColor; out vec4 finalColor;\n"
    "uniform sampler2D texture0; uniform vec4 colDiffuse;\n"
    "uniform vec4 rect; uniform float radius; uniform float screenH;\n"
    "void main(){\n"
    "  vec2 p = vec2(gl_FragCoord.x, screenH - gl_FragCoord.y);\n"
    "  vec2 c = rect.xy + rect.zw*0.5; vec2 q = abs(p - c) - rect.zw*0.5 + vec2(radius);\n"
    "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;\n"
    "  vec4 t = texture(texture0, fragTexCoord) * colDiffuse * fragColor;\n"
    "  finalColor = vec4(t.rgb, t.a * clamp(0.5 - d, 0.0, 1.0));\n"
    "}\n";

static void rclip_init(void)
{
    if (rclip_ready) return;
    rclip_shader = LoadShaderFromMemory(nullptr, RCLIP_FS);
    rclip_loc_rect = GetShaderLocation(rclip_shader, "rect");
    rclip_loc_radius = GetShaderLocation(rclip_shader, "radius");
    rclip_loc_screen = GetShaderLocation(rclip_shader, "screenH");
    rclip_ready = true;
}

void begin_rrect_clip(Rectangle r, float radius)
{
    rclip_init();
    BeginShaderMode(rclip_shader);
    float rect[4] = { r.x, r.y, r.width, r.height }, rr = fmaxf(0.f, radius), sh = (float)GetScreenHeight();
    SetShaderValue(rclip_shader, rclip_loc_rect, rect, SHADER_UNIFORM_VEC4);
    SetShaderValue(rclip_shader, rclip_loc_radius, &rr, SHADER_UNIFORM_FLOAT);
    SetShaderValue(rclip_shader, rclip_loc_screen, &sh, SHADER_UNIFORM_FLOAT);
}

void end_rrect_clip(void)
{
    EndShaderMode();
}

void shadow_lg(Rectangle r, float radius)
{
    /* tailwind shadow-lg: 0 10px 15px -3px rgb(0 0 0/.1), 0 4px 6px -4px rgb(0 0 0/.1) */
    float base = T.dark ? .10f : .06f;
    for (int i = 0; i < 4; i++) {
        float g = 2.f + i * 3.f;
        Rectangle s = { r.x - g + 3, r.y - g + 3 + 7, r.width + 2 * g - 6, r.height + 2 * g - 6 };
        rrect(s, radius + g, (Color){ 0, 0, 0, (unsigned char)(255 * base * (1.f - i * .22f) * .5f) });
    }
}

/* ------------------------------------------------------------------ icons */
static Texture2D icon_tex;
static const int icon_sizes[ICON_SIZE_COUNT] = ICON_SIZES;

void icons_load(void)
{
    Image im = LoadImageFromMemory(".png", icons_png, icons_png_len);
    icon_tex = LoadTextureFromImage(im);
    UnloadImage(im);
    SetTextureFilter(icon_tex, TEXTURE_FILTER_BILINEAR);
}

void icons_unload(void) { UnloadTexture(icon_tex); }

static int icon_row(int px)
{
    int best = 0;
    for (int i = 0; i < ICON_SIZE_COUNT; i++)
        if (abs(icon_sizes[i] - px) < abs(icon_sizes[best] - px)) best = i;
    return best;
}

void icon(IconId id, int px, float x, float y, Color c)
{
    int spx = ui_px(px);
    int row = icon_row(spx), s = icon_sizes[row];
    Rectangle src = { (float)(id * ICON_CELL), (float)(row * ICON_CELL), (float)s, (float)s };
    DrawTexturePro(icon_tex, src, (Rectangle){ roundf(x), roundf(y), (float)spx, (float)spx }, (Vector2){ 0 }, 0, c);
}

void icon_center(IconId id, int px, Rectangle r, Color c)
{
    int spx = ui_px(px);
    icon(id, px, r.x + (r.width - spx) * .5f, r.y + (r.height - spx) * .5f, c);
}

void spinner(float cx, float cy, float px, Color c)
{
    float spx = ui_f(px);
    int row = icon_row((int)lroundf(spx)), s = icon_sizes[row];
    Rectangle src = { (float)(ICON_LOADER_CIRCLE * ICON_CELL), (float)(row * ICON_CELL), (float)s, (float)s };
    float ang = fmodf((float)GetTime() * 360.f, 360.f);   /* animate-spin: 1s linear */
    DrawTexturePro(icon_tex, src, (Rectangle){ cx, cy, spx, spx }, (Vector2){ spx / 2, spx / 2 }, ang, c);
    ui.busy = true;
}

/* ------------------------------------------------------------------ util */
void str_copy(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

const char *path_base(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

const char *path_ext(const char *p)
{
    const char *b = path_base(p), *d = strrchr(b, '.');
    return d ? d : "";
}

void path_stem(const char *p, char *out, size_t cap)
{
    const char *b = path_base(p), *d = strrchr(b, '.');
    size_t n = d && d != b ? (size_t)(d - b) : strlen(b);
    if (n >= cap) n = cap - 1;
    memcpy(out, b, n); out[n] = 0;
}

void fmt_duration(double s, char *out, size_t cap)
{
    long t = (long)floor(s);
    snprintf(out, cap, "%ld:%02ld", t / 60, t % 60);
}

void fmt_fps(double fps, char *out, size_t cap)
{
    if (!(fps > 0)) { out[0] = 0; return; }
    double r = round(fps * 100) / 100;
    if (fabs(r - round(r)) < 1e-9) { snprintf(out, cap, "%g fps", r); return; }
    double one = round(fps * 10) / 10;
    if (fabs(fps - one) < 0.05) snprintf(out, cap, "%g fps", one);
    else snprintf(out, cap, "%g fps", r);
}

int natural_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (*a == '0') a++;
            while (*b == '0') b++;
            const char *ea = a, *eb = b;
            while (isdigit((unsigned char)*ea)) ea++;
            while (isdigit((unsigned char)*eb)) eb++;
            if (ea - a != eb - b) return (int)((ea - a) - (eb - b));
            int c = strncmp(a, b, (size_t)(ea - a));
            if (c) return c;
            a = ea; b = eb;
        } else {
            if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
            a++; b++;
        }
    }
    return (unsigned char)*a - (unsigned char)*b;
}

bool file_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

long long file_size(const char *p) { struct stat st; return stat(p, &st) == 0 ? (long long)st.st_size : -1; }

void short_id(char out[9])
{
    static unsigned seed;
    if (!seed) seed = (unsigned)time(nullptr) ^ (unsigned)getpid();
    seed = seed * 1103515245u + 12345u;
    unsigned v = seed ^ (unsigned)(GetTime() * 1e6);
    snprintf(out, 9, "%08x", v);
}

void unique_path(char *path, size_t cap)
{
    if (!file_exists(path)) return;
    char stem[PATH_MAX], dir[PATH_MAX], ext[64];
    str_copy(dir, sizeof dir, path);
    char *slash = strrchr(dir, '/');
    if (slash) slash[1] = 0; else dir[0] = 0;
    path_stem(path, stem, sizeof stem);
    str_copy(ext, sizeof ext, path_ext(path));
    for (int i = 2; i < 10000; i++) {
        snprintf(path, cap, "%s%s_%d%s", dir, stem, i, ext);
        if (!file_exists(path)) return;
    }
}

void ensure_dir(const char *path)
{
    char tmp[PATH_MAX];
    str_copy(tmp, sizeof tmp, path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}
