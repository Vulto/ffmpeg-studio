/* The media canvas (components/MediaCanvas.tsx + React Flow behaviour):
 * dotted background, media nodes, selection, marquee, panning, zooming, minimap. */
#include "app.h"
#include "rlgl.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

View view = { .zoom = 1 };

typedef enum { D_NONE, D_NODES, D_MARQUEE, D_PAN, D_SCRUB, D_WIRE, D_TRIM, D_TSCRUB } DragMode;
static DragMode drag;
static int wire_from, wire_side;   /* wire drag: source node, +1 right handle (source → target), -1 left (target → source) */
static Vector2 drag_last, drag_start;
static bool drag_moved, drag_ctrl;
static int drag_node, scrub_node;
static double wheel_pan_latch;
static bool space_pan, space_used;
static int trim_side; static float trim_grab;
static int prev_count;
/* fit animation */
static bool anim; static double anim_t0; static float a_ox, a_oy, a_z, b_ox, b_oy, b_z;

static Texture2D dot_tex; static bool dot_ready;

static void canvas_init_gfx(void)
{
    /* one 20-unit React Flow dot cell rendered at 64px; dot r = size/2 = 0.5 units */
    const int S = 64;
    Image im = GenImageColor(S, S, BLANK);
    float r = 0.5f * S / 20.f * 1.15f;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++) {
            float dx = x + .5f - S / 2.f, dy = y + .5f - S / 2.f;
            float d = sqrtf(dx * dx + dy * dy);
            float a = fminf(1, fmaxf(0, r + .5f - d));
            if (a > 0) ImageDrawPixel(&im, x, y, (Color){ 255, 255, 255, (unsigned char)(a * 255) });
        }
    dot_tex = LoadTextureFromImage(im);
    UnloadImage(im);
    GenTextureMipmaps(&dot_tex);
    SetTextureFilter(dot_tex, TEXTURE_FILTER_TRILINEAR);
    SetTextureWrap(dot_tex, TEXTURE_WRAP_REPEAT);
    dot_ready = true;
}

Vector2 screen_to_flow(Vector2 s)
{
    return (Vector2){ (s.x - view.rect.x - view.ox) / view.zoom, (s.y - view.rect.y - view.oy) / view.zoom };
}

static Vector2 flow_to_screen(float x, float y)
{
    return (Vector2){ view.rect.x + view.ox + x * view.zoom, view.rect.y + view.oy + y * view.zoom };
}

Rectangle node_screen_rect(const Node *n)
{
    Vector2 p = flow_to_screen(n->x, n->y);
    return (Rectangle){ p.x, p.y, n->disp_w * view.zoom, node_total_h(n) * view.zoom };
}

Vector2 canvas_center_flow(void)
{
    return screen_to_flow((Vector2){ view.rect.x + view.rect.width / 2, view.rect.y + view.rect.height / 2 });
}

int selected_count(void)
{
    int c = 0;
    for (int i = 0; i < nodes.count; i++) c += nodes.items[i].selected;
    return c;
}

static void mark_selected(Node *n, bool on)
{
    if (on && !n->selected) n->sel_seq = ++app.sel_counter;   /* click order for "Wire in click order" */
    n->selected = on;
}
void select_only(int id) { for (int i = 0; i < nodes.count; i++) mark_selected(&nodes.items[i], nodes.items[i].id == id); }
void select_add(int id) { for (int i = 0; i < nodes.count; i++) if (nodes.items[i].id == id) mark_selected(&nodes.items[i], true); }
void select_all(bool on) { for (int i = 0; i < nodes.count; i++) mark_selected(&nodes.items[i], on); }

/* ------------------------------------------------------------------ wires: linear chains (a → b) of images, or of videos (join order) */
Wire *wires; int nwires; static int wcap;

int wire_next(int id) { for (int i = 0; i < nwires; i++) if (wires[i].a == id) return wires[i].b; return 0; }
int wire_prev(int id) { for (int i = 0; i < nwires; i++) if (wires[i].b == id) return wires[i].a; return 0; }

static void wire_del_if(bool (*pred)(const Wire *, int), int arg)
{
    int k = 0;
    for (int i = 0; i < nwires; i++) if (!pred(&wires[i], arg)) wires[k++] = wires[i];
    nwires = k;
}
static bool w_from(const Wire *w, int id) { return w->a == id; }
static bool w_to(const Wire *w, int id) { return w->b == id; }
static bool w_touch(const Wire *w, int id) { return w->a == id || w->b == id; }

void wires_set(const Wire *w, int n)
{
    if (n > wcap) { wcap = n; wires = realloc(wires, sizeof(Wire) * (size_t)wcap); }
    if (n) memcpy(wires, w, sizeof(Wire) * (size_t)n);
    nwires = n;
}

bool wire_add(int a, int b)
{
    if (a == b || !node_by_id(a) || !node_by_id(b)) return false;
    for (int x = b, guard = 0; x && guard < 100000; x = wire_next(x), guard++) if (x == a) return false;   /* would close a loop */
    wire_del_if(w_from, a);
    wire_del_if(w_to, b);
    if (nwires == wcap) { wcap = wcap ? wcap * 2 : 64; wires = realloc(wires, sizeof(Wire) * (size_t)wcap); }
    wires[nwires++] = (Wire){ a, b };
    return true;
}

void wires_drop_node(int id) { wire_del_if(w_touch, id); }

int wire_chain_index(int id)
{
    if (!wire_next(id) && !wire_prev(id)) return 0;
    int k = 1;
    for (int x = wire_prev(id), guard = 0; x && guard < 100000; x = wire_prev(x), guard++) k++;
    return k;
}

static int chain_head(int id) { int h = id, guard = 0; for (int p; (p = wire_prev(h)) && guard < 100000; guard++) h = p; return h; }

/* reading order: rows top → bottom (same row when vertically overlapping), left → right inside a row */
static int reading_cmp(const Node *a, const Node *b)
{
    float tol = 0.5f * fminf(node_total_h(a), node_total_h(b));
    if (fabsf(a->y - b->y) > tol) return a->y < b->y ? -1 : 1;
    return (a->x > b->x) - (a->x < b->x);
}

static int wire_kind(bool click_order, int kind)
{
    int ids[MAX_JOB_INPUTS], n = sorted_selection(ids, MAX_JOB_INPUTS, kind);
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0; k--) {
            Node *a = node_by_id(ids[k - 1]), *b = node_by_id(ids[k]);
            bool swap = click_order ? b->sel_seq < a->sel_seq : reading_cmp(b, a) < 0;
            if (!swap) break;
            int t = ids[k]; ids[k] = ids[k - 1]; ids[k - 1] = t;
        }
    for (int i = 0; i < n; i++) wires_drop_node(ids[i]);
    int made = 0;
    for (int i = 0; i + 1 < n; i++) made += wire_add(ids[i], ids[i + 1]);
    return made;
}

/* images chain with images, videos with videos (a join follows the video chain) */
int wire_selection(bool click_order) { undo_push("Wire"); return wire_kind(click_order, KIND_IMAGE) + wire_kind(click_order, KIND_VIDEO) + wire_kind(click_order, KIND_AUDIO); }

void unwire_selection(void)
{
    undo_push("Unwire");
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].selected) wires_drop_node(nodes.items[i].id);
}

bool selection_has_wires(void)
{
    for (int i = 0; i < nodes.count; i++)
        if (nodes.items[i].selected && (wire_next(nodes.items[i].id) || wire_prev(nodes.items[i].id))) return true;
    return false;
}

void select_chain(int id)
{
    for (int x = chain_head(id), guard = 0; x && guard < 100000; x = wire_next(x), guard++) {
        Node *n = node_by_id(x);
        if (n) mark_selected(n, true);
    }
}

int wired_order(int *ids, int n)
{
    /* chains (by their head's position, left → right) in wire order; unwired items as their own chain */
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0; k--) {
            int ha = chain_head(ids[k - 1]), hb = chain_head(ids[k]);
            int c;
            if (ha == hb) c = wire_chain_index(ids[k]) - wire_chain_index(ids[k - 1]);
            else { Node *a = node_by_id(ha), *b = node_by_id(hb); c = a && b ? -((b->x > a->x) - (b->x < a->x)) : 0; if (!c) c = hb - ha; }
            if (c >= 0) break;
            int t = ids[k]; ids[k] = ids[k - 1]; ids[k - 1] = t;
        }
    return n;
}

int sorted_selection(int *ids, int max, int kind_filter)
{
    int n = 0;
    for (int i = 0; i < nodes.count && n < max; i++) {
        Node *nd = &nodes.items[i];
        if (!nd->selected || !nd->probed || nd->failed) continue;
        if (kind_filter >= 0 && (int)nd->kind != kind_filter) continue;
        ids[n++] = nd->id;
    }
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && node_by_id(ids[k])->x < node_by_id(ids[k - 1])->x; k--) { int t = ids[k]; ids[k] = ids[k - 1]; ids[k - 1] = t; }
    return n;
}

void delete_selected(void)
{
    undo_push("Delete");
    for (int i = nodes.count - 1; i >= 0; i--)
        if (nodes.items[i].selected) node_remove(nodes.items[i].id);
}

Vector2 output_anchor(const int *ids, int n)
{
    /* mediaStore getAnchorPosition: right of the anchor nodes + OUTPUT_GAP, average y */
    float maxr = -1e9f, sy = 0; int c = 0;
    for (int i = 0; i < n; i++) {
        Node *nd = node_by_id(ids[i]);
        if (!nd) continue;
        maxr = fmaxf(maxr, nd->x + (nd->disp_w > 0 ? nd->disp_w : 320)); sy += nd->y; c++;
    }
    if (!c) {
        for (int i = 0; i < nodes.count; i++) {
            Node *nd = &nodes.items[i];
            if (selected_count() && !nd->selected) continue;
            maxr = fmaxf(maxr, nd->x + nd->disp_w); sy += nd->y; c++;
        }
    }
    if (!c) return (Vector2){ 120, 120 };
    return (Vector2){ maxr + OUTPUT_GAP, sy / c };
}

static void zoom_at(Vector2 s, float factor)
{
    float nz = fminf(MAX_ZOOM, fmaxf(MIN_ZOOM, view.zoom * factor));
    Vector2 f = screen_to_flow(s);
    view.zoom = nz;
    view.ox = s.x - view.rect.x - f.x * nz;
    view.oy = s.y - view.rect.y - f.y * nz;
    anim = false;
}

void canvas_fit(void)
{
    if (!nodes.count) return;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (int i = 0; i < nodes.count; i++) {
        Node *n = &nodes.items[i];
        x0 = fminf(x0, n->x); y0 = fminf(y0, n->y);
        x1 = fmaxf(x1, n->x + n->disp_w); y1 = fmaxf(y1, n->y + node_total_h(n));
    }
    float bw = x1 - x0, bh = y1 - y0, pad = 0.2f;   /* fitView({ padding: 0.2 }) */
    float z = fminf(view.rect.width / (bw * (1 + pad)), view.rect.height / (bh * (1 + pad)));
    z = fminf(MAX_ZOOM, fmaxf(MIN_ZOOM, z));
    a_ox = view.ox; a_oy = view.oy; a_z = view.zoom;
    b_z = z;
    b_ox = view.rect.width / 2 - (x0 + bw / 2) * z;
    b_oy = view.rect.height / 2 - (y0 + bh / 2) * z;
    anim = true; anim_t0 = GetTime();
}

void canvas_focus(int id)
{
    Node *n = node_by_id(id);
    if (!n) return;
    float z = fmaxf(view.zoom, 0.35f);
    a_ox = view.ox; a_oy = view.oy; a_z = view.zoom;
    b_z = z;
    b_ox = view.rect.width / 2 - (n->x + n->disp_w / 2) * z;
    b_oy = view.rect.height / 2 - (n->y + node_total_h(n) / 2) * z;
    anim = true; anim_t0 = GetTime();
}

static void tick_anim(void)
{
    if (!anim) return;
    float t = (float)((GetTime() - anim_t0) / 0.25);
    if (t >= 1) { t = 1; anim = false; }
    float e = t < .5f ? 2 * t * t : 1 - powf(-2 * t + 2, 2) / 2;   /* ease-in-out */
    view.ox = a_ox + (b_ox - a_ox) * e;
    view.oy = a_oy + (b_oy - a_oy) * e;
    view.zoom = a_z + (b_z - a_z) * e;
    ui.busy = true;
}

/* ------------------------------------------------------------------ canvas text (zoom-scaled) */
static float ctext_w(bool med, float px, const char *s)
{
    return MeasureTextEx(font_canvas(med), s, px * 1.2109375f, -0.1f * view.zoom).x;
}

static void ctext(bool med, float px, const char *s, float x, float y, float lh, Color c)
{
    float fs = px * 1.2109375f;
    DrawTextEx(font_canvas(med), s, (Vector2){ x, y + (lh - fs) / 2 }, fs, -0.1f * view.zoom, c);
}

static void ctext_trunc(bool med, float px, const char *s, float x, float y, float lh, float maxw, Color c)
{
    if (ctext_w(med, px, s) <= maxw) { ctext(med, px, s, x, y, lh, c); return; }
    char buf[300]; size_t n = strlen(s); if (n > 280) n = 280;
    while (n > 0) {
        n--;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
        memcpy(buf, s, n); memcpy(buf + n, "…", 4);
        if (ctext_w(med, px, buf) <= maxw) break;
    }
    if (n == 0) memcpy(buf, "…", 4);
    ctext(med, px, buf, x, y, lh, c);
}

/* ------------------------------------------------------------------ node drawing */
typedef struct { Rectangle play, back, fwd, bar, speed, loop; float time_x; bool valid, steps, time; } VideoCtl;

/* [play] [◀|] [|▶] [──── seek ────] 0:01 / 0:03 [1×] [loop] — steps and time drop out on narrow nodes */
static VideoCtl video_controls(const Node *n, Rectangle img)
{
    VideoCtl v = { 0 };
    if (n->kind != KIND_VIDEO || !n->selected) return v;
    float z = view.zoom;
    float h = 32 * z, y = img.y + img.height - h + 4 * z;
    v.play = (Rectangle){ img.x + 6 * z, y, 24 * z, 24 * z };
    float x = v.play.x + v.play.width + 2 * z;
    v.steps = img.width > 300 * z;
    if (v.steps) {
        v.back = (Rectangle){ x, y + 2 * z, 20 * z, 20 * z };
        v.fwd = (Rectangle){ x + 21 * z, y + 2 * z, 20 * z, 20 * z };
        x += 43 * z;
    }
    v.loop = (Rectangle){ img.x + img.width - 30 * z, y, 24 * z, 24 * z };
    v.speed = (Rectangle){ v.loop.x - 3 * z - 34 * z, y + 3 * z, 34 * z, 18 * z };
    v.time = img.width > 250 * z;
    v.time_x = v.time ? v.speed.x - 6 * z - 70 * z : v.speed.x - 2 * z;
    v.bar = (Rectangle){ x + 6 * z, img.y + img.height - h / 2 - 6 * z, v.time_x - 8 * z - (x + 6 * z), 12 * z };
    v.valid = img.height > 48 * z && v.bar.width > 16 * z;
    return v;
}

static float node_border(void) { return fmaxf(1.f, ui_f(1)); }

static Rectangle img_rect(const Node *n)
{
    Rectangle r = node_screen_rect(n);
    float b = node_border();
    return (Rectangle){ r.x + b, r.y + b, r.width - 2 * b, n->disp_h * view.zoom - b };
}

/* wire handles on the right (→ next) and left (← previous) edges of image and video nodes */
static Vector2 port_out(const Node *n) { Rectangle i = img_rect(n); float b = node_border(); return (Vector2){ i.x + i.width + b, i.y + i.height / 2 }; }
static Vector2 port_in(const Node *n) { Rectangle i = img_rect(n); float b = node_border(); return (Vector2){ i.x - b, i.y + i.height / 2 }; }
static bool near_pt(Vector2 p, Vector2 m) { float rr = fmaxf(7, 9 * view.zoom); return (m.x - p.x) * (m.x - p.x) + (m.y - p.y) * (m.y - p.y) <= rr * rr; }
static int port_side(const Node *n, Vector2 m)   /* +1 right handle, -1 left handle, 0 none */
{
    if (!n->probed || n->failed) return 0;   /* images, videos and audio all wire (same kind only) */
    return near_pt(port_out(n), m) ? 1 : near_pt(port_in(n), m) ? -1 : 0;
}
static bool port_hit(const Node *n, Vector2 m) { return port_side(n, m) != 0; }

/* finish a wire drag from `from` dropped on `to`: right handle → `to` comes after, left handle → `to` comes before */
bool wire_drop(int from, int to, int side)
{
    undo_push("Wire");
    return side < 0 ? wire_add(to, from) : wire_add(from, to);
}

static void draw_wire(Vector2 a, Vector2 b, Color c)
{
    float z = view.zoom, dx = fmaxf(40 * z, fabsf(b.x - a.x) * 0.5f);
    DrawSplineSegmentBezierCubic(a, (Vector2){ a.x + dx, a.y }, (Vector2){ b.x - dx, b.y }, b, fmaxf(1.5f, 2.2f * z), c);
}

/* the same circle at both ends of every wire (like the handles), no arrowhead; drawn over the nodes */
static void draw_wire_ends(void)
{
    Color c = with_alpha(T.accent, .85f);
    float pr = fmaxf(4, 6 * view.zoom);
    for (int i = 0; i < nwires; i++) {
        Node *a = node_by_id(wires[i].a), *b = node_by_id(wires[i].b);
        if (!a || !b) continue;
        Vector2 e[2] = { port_out(a), port_in(b) };
        for (int k = 0; k < 2; k++) { DrawCircleV(e[k], pr + 1.5f, T.node_bg); DrawCircleV(e[k], pr, c); }
    }
}

static void draw_wires(void)
{
    Color c = with_alpha(T.accent, .85f);
    for (int i = 0; i < nwires; i++) {
        Node *a = node_by_id(wires[i].a), *b = node_by_id(wires[i].b);
        if (a && b) draw_wire(port_out(a), port_in(b), c);
    }
    if (drag == D_WIRE) {
        Node *a = node_by_id(wire_from);
        if (a && wire_side < 0) draw_wire(ui.mouse, port_in(a), with_alpha(T.accent, .6f));
        else if (a) draw_wire(port_out(a), ui.mouse, with_alpha(T.accent, .6f));
    }
}

static void draw_badge(float *rx, float y, float lh, const char *s, Color bg, Color fg)
{
    float z = view.zoom;
    float w = ctext_w(false, 10 * z, s) + 12 * z;
    *rx -= w;
    rrect((Rectangle){ *rx, y + (lh - 19 * z) / 2, w, 19 * z }, 6 * z, bg);
    ctext(false, 10 * z, s, *rx + 6 * z, y + (lh - 19 * z) / 2, 19 * z, fg);
    *rx -= 6 * z;
}

static void draw_node(Node *n)
{
    float z = view.zoom;
    Rectangle r = node_screen_rect(n);
    if (r.x > view.rect.x + view.rect.width + 40 || r.y > view.rect.y + view.rect.height + 40 ||
        r.x + r.width < view.rect.x - 40 || r.y + r.height < view.rect.y - 40) return;
    float rad = 12 * z;
#if FFS_TERMINAL
    int ref = reference_index(n->id);
    bool referenced = ref >= 0 && terminal_has_reference(ref);
#else
    bool referenced = false;
#endif
    if (referenced) rrect((Rectangle){ r.x - 2 * z, r.y - 2 * z, r.width + 4 * z, r.height + 4 * z }, rad + 2 * z, T.accent);
    else if (n->selected) rrect((Rectangle){ r.x - 2 * z, r.y - 2 * z, r.width + 4 * z, r.height + 4 * z }, rad + 2 * z, (Color){ 255, 255, 255, 77 });
    else if (z > 0.3f) shadow_lg(r, rad);
    rrect_border(r, rad, T.border_l1, T.node_bg);

    float b = node_border();
    /* inset by the outline; 0.5 px extra keeps the mask's AA inside the fill, not over the border. */
    float cpad = b + 0.5f;
    Rectangle img = { r.x + b, r.y + b, r.width - 2 * b, n->disp_h * z - b };
    Rectangle clip = { r.x + cpad, r.y + cpad, r.width - 2 * cpad, r.height - 2 * cpad };
    float ir = fmaxf(0.f, rad - cpad);
    Texture2D *tex = n->has_tex ? &n->tex : nullptr;
    Texture2D *pt = player_texture(n);
    if (pt) tex = pt;
    if (n->kind == KIND_VIDEO) {   /* bg-black behind object-contain */
        begin_rrect_clip(clip, ir);
        DrawRectangleRec(img, BLACK);
        end_rrect_clip();
    }
    if (tex) {
        begin_rrect_clip(clip, ir);
        /* object-contain inside the image box */
        float sx = img.width / tex->width, sy = img.height / tex->height, s = fminf(sx, sy);
        float w = tex->width * s, h = tex->height * s;
        DrawTexturePro(*tex, (Rectangle){ 0, 0, (float)tex->width, (float)tex->height },
                       (Rectangle){ img.x + (img.width - w) / 2, img.y + (img.height - h) / 2, w, h }, (Vector2){ 0 }, 0, WHITE);
        end_rrect_clip();
    } else if (!n->probed) {
        spinner(img.x + img.width / 2, img.y + img.height / 2, 24 * z, T.fg_secondary);
    } else if (n->failed || !n->has_tex) {
        icon_center(ICON_TRIANGLE_ALERT, 24, (Rectangle){ img.x, img.y + img.height / 2 - 30 * z, img.width, 24 }, T.red400);
        ctext_trunc(false, 11 * z, n->error[0] ? n->error : "no preview", img.x + 12 * z, img.y + img.height / 2, 16 * z,
                    img.width - 24 * z, T.fg_secondary);
    }

    /* video controls (controls={selected}) */
    VideoCtl vc = video_controls(n, img);
    if (vc.valid) {
        bool playing = false; double t = 0;
        player_is(n, &playing, &t);
        Rectangle band = { img.x, img.y + img.height - 32 * z, img.width, 32 * z };
        DrawRectangleGradientV((int)band.x, (int)band.y, (int)band.width, (int)band.height, (Color){ 0, 0, 0, 0 }, (Color){ 0, 0, 0, 170 });
        Color wc = { 255, 255, 255, 235 };
        Vector2 c = { vc.play.x + vc.play.width / 2, vc.play.y + vc.play.height / 2 };
        float s = 7 * z;
        if (playing) {
            DrawRectangleRec((Rectangle){ c.x - s * .8f, c.y - s, s * .55f, 2 * s }, wc);
            DrawRectangleRec((Rectangle){ c.x + s * .25f, c.y - s, s * .55f, 2 * s }, wc);
        } else {
            DrawTriangle((Vector2){ c.x - s * .7f, c.y - s }, (Vector2){ c.x - s * .7f, c.y + s }, (Vector2){ c.x + s, c.y }, wc);
        }
        bool canvas_hover = ui.hover_layer == L_CANVAS;
        int ipx = (int)fmaxf(8, roundf(14 * z));
        if (vc.steps) {
            Color dim = { 255, 255, 255, 190 };
            bool hb = canvas_hover && CheckCollisionPointRec(ui.mouse, vc.back), hf = canvas_hover && CheckCollisionPointRec(ui.mouse, vc.fwd);
            if (hb) rrect(vc.back, 5 * z, (Color){ 255, 255, 255, 30 });
            if (hf) rrect(vc.fwd, 5 * z, (Color){ 255, 255, 255, 30 });
            icon_center(ICON_STEP_BACK, ipx, vc.back, hb ? wc : dim);
            icon_center(ICON_STEP_FORWARD, ipx, vc.fwd, hf ? wc : dim);
            if (hb) ui_tooltip(vc.back, "Previous frame ( , )");
            if (hf) ui_tooltip(vc.fwd, "Next frame ( . )");
        }
        float frac = n->duration > 0 ? (float)fmin(1, t / n->duration) : 0;
        Rectangle track = { vc.bar.x, vc.bar.y + vc.bar.height / 2 - 2 * z, vc.bar.width, 4 * z };
        rrect(track, 2 * z, (Color){ 255, 255, 255, 70 });
        rrect((Rectangle){ track.x, track.y, track.width * frac, track.height }, 2 * z, wc);
        DrawCircleV((Vector2){ track.x + track.width * frac, track.y + track.height / 2 }, 5 * z, wc);
        if (vc.time) {
            char a[16], b[16]; fmt_duration(t, a, sizeof a); fmt_duration(n->duration, b, sizeof b);
            ctext(false, 10 * z, TextFormat("%s / %s", a, b), vc.time_x, band.y, band.height, wc);
        }
        /* speed pill: click = faster, right-click = slower */
        {
            float sp = n->speed > 0 ? n->speed : 1;
            bool hs = canvas_hover && CheckCollisionPointRec(ui.mouse, vc.speed);
            bool on = fabsf(sp - 1) > 0.01f;
            rrect(vc.speed, 6 * z, (Color){ 255, 255, 255, (unsigned char)(on ? (hs ? 70 : 50) : (hs ? 30 : 0)) });
            char st[16]; snprintf(st, sizeof st, "%g×", sp);
            float tw = ctext_w(true, 10 * z, st);
            ctext(true, 10 * z, st, vc.speed.x + (vc.speed.width - tw) / 2, vc.speed.y, vc.speed.height, on ? wc : (Color){ 255, 255, 255, 170 });
            if (hs) ui_tooltip(vc.speed, "Playback speed — click: faster, right-click: slower ( [ / ] )");
        }
        /* Loop toggle: lit pill when on (like the web's active ghost buttons), dim when off */
        bool loops = node_loops(n), hot = CheckCollisionPointRec(ui.mouse, vc.loop) && canvas_hover;
        if (loops) rrect(vc.loop, 6 * z, (Color){ 255, 255, 255, hot ? 70 : 50 });
        else if (hot) rrect(vc.loop, 6 * z, (Color){ 255, 255, 255, 30 });
        int ip = (int)fmaxf(8, roundf(14 * z));
        icon_center(ICON_REPEAT, ip, vc.loop, loops ? wc : (Color){ 255, 255, 255, 140 });
        if (hot) ui_tooltip(vc.loop, loops ? "Loop: on (click to turn off)" : "Loop: off (click to turn on)");
    }

    /* footer: border-t px-3 py-2 */
    float fy = r.y + n->disp_h * z;
    DrawRectangleRec((Rectangle){ r.x + 1, fy, r.width - 2, fmaxf(1, z) }, T.border_l1);
    float lh = 32 * z, ty = fy + 1 * z;
    float rx = r.x + r.width - 12 * z;
    Color bb = T.surface_inset, bf = T.fg_secondary;
    if (z > 0.2f) {
        char tmp[64];
        if (n->probed && !n->failed) {
            if (n->kind == KIND_AUDIO) { draw_badge(&rx, ty, lh, n->acodec[0] ? n->acodec : "audio", bb, bf); }
            else { snprintf(tmp, sizeof tmp, "%d×%d", n->nat_w, n->nat_h); draw_badge(&rx, ty, lh, tmp, bb, bf); }
            if (n->kind == KIND_VIDEO && n->fps > 0) { fmt_fps(n->fps, tmp, sizeof tmp); draw_badge(&rx, ty, lh, tmp, bb, bf); }
            if ((n->kind == KIND_VIDEO || n->kind == KIND_AUDIO) && n->duration > 0) { fmt_duration(n->duration, tmp, sizeof tmp); draw_badge(&rx, ty, lh, tmp, bb, bf); }
        }
        if (n->failed) draw_badge(&rx, ty, lh, "load failed", with_alpha(T.red500, .2f), T.red400);
        if (n->is_output) draw_badge(&rx, ty, lh, "output", (Color){ 34, 197, 94, 51 }, T.green400);
        ctext_trunc(false, 12 * z, n->name, r.x + 12 * z, ty, lh, rx - (r.x + 12 * z) - 2 * z, T.fg_primary);
    }

    /* sequence order badge (wired images; wired videos: join order) */
    int seq = wire_chain_index(n->id);
    if (seq > 0 && z > 0.12f) {
        char num[12]; snprintf(num, sizeof num, "%d", seq);
        float bh = 20 * z, bw = fmaxf(bh, ctext_w(true, 11 * z, num) + 12 * z);
        Rectangle b = { r.x + 8 * z, r.y + 8 * z, bw, bh };
        rrect(b, bh / 2, T.accent);
        ctext(true, 11 * z, num, b.x + (bw - ctext_w(true, 11 * z, num)) / 2, b.y, bh, WHITE);
    }
    /* wire handle */
    if (n->probed && !n->failed && ui.hover_layer == L_CANVAS &&
        (n->selected || CheckCollisionPointRec(ui.mouse, r) || port_hit(n, ui.mouse) || drag == D_WIRE)) {
        int side = port_side(n, ui.mouse);
        float pr = fmaxf(4, 6 * z);
        for (int k = -1; k <= 1; k += 2) {
            Vector2 p = k > 0 ? port_out(n) : port_in(n);
            bool hot = side == k;
            DrawCircleV(p, pr + 1.5f, T.node_bg);
            DrawCircleV(p, pr, hot ? T.accent : with_alpha(T.accent, .7f));
            if (hot) ui_tooltip((Rectangle){ p.x - pr, p.y - pr, 2 * pr, 2 * pr },
                                TextFormat("Drag to another %s: it comes %s this one", n->kind == KIND_VIDEO ? "video" : n->kind == KIND_AUDIO ? "audio clip" : "image",
                                           k > 0 ? "after" : "before"));
        }
    }

    /* operation overlay (MediaNodeChrome) */
    if (n->op.op_active) {
        BeginScissorMode((int)r.x, (int)r.y, (int)r.width, (int)r.height);
        float bh = 4 * z, lh2 = 23 * z;
        /* only the bar's left/right: sit inside the 1px outline, including the rounded corners.
         * the bar is flush with the inner bottom, so the corner requires inset ≈ inner radius.
         * ui_f(1) keeps the border inset in step with the UI scale. */
        float b = fmaxf(1.f, ui_f(1));
        float side = b + fmaxf(0.f, rad - 1.f);
        if (side * 2 >= r.width) side = fmaxf(b, r.width / 4);
        Rectangle bar = { r.x + side, r.y + r.height - 1 - bh, r.width - 2 * side, bh };
        Rectangle lab = { r.x + 1, bar.y - lh2, r.width - 2, lh2 };
        DrawRectangleRec(lab, (Color){ 0, 0, 0, 166 });
        char l[96];
        if (n->op.progress >= 0) snprintf(l, sizeof l, "%s %d%%", n->op.label, (int)lroundf(n->op.progress));
        else if (n->op.op_active == 2) snprintf(l, sizeof l, "%s", n->op.label);
        else snprintf(l, sizeof l, "%s…", n->op.label);
        ctext_trunc(true, 10 * z, l, lab.x + 8 * z, lab.y, lab.height, lab.width - 16 * z, (Color){ 255, 255, 255, 230 });
        DrawRectangleRec(bar, (Color){ 0, 0, 0, 102 });
        if (n->op.progress >= 0) {
            DrawRectangleRec((Rectangle){ bar.x, bar.y, bar.width * fminf(100, n->op.progress) / 100, bar.height }, T.accent);
        } else if (n->op.op_active == 1) {   /* node-progress-indeterminate: 1.2s ease-in-out */
            float t = fmodf((float)GetTime(), 1.2f) / 1.2f;
            float e = t < .5f ? 2 * t * t : 1 - powf(-2 * t + 2, 2) / 2;
            float w = bar.width / 3, x = bar.x + (-1 + 5 * e) * w;
            DrawRectangleRec((Rectangle){ x, bar.y, w, bar.height }, T.accent);
            ui.busy = true;
        }
        EndScissorMode();
    }
}

static void draw_dots(void)
{
    if (!dot_ready) canvas_init_gfx();
    float cell = 20 * view.zoom;   /* <Background gap={20} size={1}> */
    if (cell < 3) return;          /* too dense to see — React Flow renders them sub-pixel */
    if (cell >= 8) {
        /* crisp pixel-aligned dots, like the browser's 1px SVG circles (~76% coverage) */
        Color c = with_alpha(T.dot, .76f);
        float d = fmaxf(1, roundf(view.zoom));
        float x0 = view.rect.x + fmodf(view.ox, cell); if (x0 > view.rect.x) x0 -= cell;
        float y0 = view.rect.y + fmodf(view.oy, cell); if (y0 > view.rect.y) y0 -= cell;
        for (float y = y0; y < view.rect.y + view.rect.height; y += cell)
            for (float x = x0; x < view.rect.x + view.rect.width; x += cell)
                if (x >= view.rect.x && y >= view.rect.y)
                    DrawRectangle((int)floorf(x - d / 2 + .5f), (int)floorf(y - d / 2 + .5f), (int)d, (int)d, c);
        return;
    }
    const float S = 64;
    Rectangle src = { -view.ox / cell * S + S / 2, -view.oy / cell * S + S / 2, view.rect.width / cell * S, view.rect.height / cell * S };
    DrawTexturePro(dot_tex, src, view.rect, (Vector2){ 0 }, 0, T.dot);
}

static void draw_minimap(void)
{
    /* <MiniMap position="bottom-right"> 200x150, Panel margin 15 */
    float MW = ui_f(200), MH = ui_f(150), MG = ui_f(15);
    Rectangle mm = { view.rect.x + view.rect.width - MG - MW, view.rect.y + view.rect.height - MG - MH, MW, MH };
    ui_region(mm, L_HUD);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (int i = 0; i < nodes.count; i++) {
        Node *n = &nodes.items[i];
        x0 = fminf(x0, n->x); y0 = fminf(y0, n->y);
        x1 = fmaxf(x1, n->x + n->disp_w); y1 = fmaxf(y1, n->y + node_total_h(n));
    }
    Vector2 v0 = screen_to_flow((Vector2){ view.rect.x, view.rect.y });
    Vector2 v1 = screen_to_flow((Vector2){ view.rect.x + view.rect.width, view.rect.y + view.rect.height });
    x0 = fminf(x0, v0.x); y0 = fminf(y0, v0.y); x1 = fmaxf(x1, v1.x); y1 = fmaxf(y1, v1.y);
    float bw = x1 - x0, bh = y1 - y0;
    float s = fmaxf(bw / MW, bh / MH);
    float vw = MW * s, vh = MH * s, off = ui_f(5) * s;
    float ox = x0 - (vw - bw) / 2 - off, oy = y0 - (vh - bh) / 2 - off;
    vw += 2 * off; vh += 2 * off;
    float k = MW / vw;
    rrect_border(mm, ui_f(12), T.border_l1, T.minimap_bg);
    BeginScissorMode((int)mm.x + 1, (int)mm.y + 1, (int)mm.width - 2, (int)mm.height - 2);
    for (int i = 0; i < nodes.count; i++) {
        Node *n = &nodes.items[i];
        Rectangle nr = { mm.x + (n->x - ox) * k, mm.y + (n->y - oy) * k, n->disp_w * k, node_total_h(n) * k };
        rrect(nr, 5 * k, T.minimap_node);
    }
    Rectangle vr = { mm.x + (v0.x - ox) * k, mm.y + (v0.y - oy) * k, (v1.x - v0.x) * k, (v1.y - v0.y) * k };
    /* mask everything except the viewport */
    DrawRectangleRec((Rectangle){ mm.x, mm.y, mm.width, fmaxf(0, vr.y - mm.y) }, T.minimap_mask);
    DrawRectangleRec((Rectangle){ mm.x, vr.y + vr.height, mm.width, fmaxf(0, mm.y + mm.height - vr.y - vr.height) }, T.minimap_mask);
    DrawRectangleRec((Rectangle){ mm.x, vr.y, fmaxf(0, vr.x - mm.x), vr.height }, T.minimap_mask);
    DrawRectangleRec((Rectangle){ vr.x + vr.width, vr.y, fmaxf(0, mm.x + mm.width - vr.x - vr.width), vr.height }, T.minimap_mask);
    EndScissorMode();
    rrect_lines(mm, ui_f(12), 1, T.border_l1);
}

static Node *hit_node(Vector2 m)
{
    /* topmost first: selected nodes are drawn on top (elevateNodesOnSelect) */
    for (int pass = 0; pass < 2; pass++)
        for (int i = nodes.count - 1; i >= 0; i--) {
            Node *n = &nodes.items[i];
            if ((pass == 0) != n->selected) continue;
            if (CheckCollisionPointRec(m, node_screen_rect(n))) return n;
        }
    return nullptr;
}

static void speed_step(Node *n, int dir)
{
    float sp = n->speed > 0 ? n->speed : 1;
    int k = 0;
    for (int i = 0; i < NSPEEDS; i++) if (fabsf(SPEEDS[i] - sp) < 0.01f) k = i;
    k += dir;
    if (k < 0) k = 0;
    if (k >= NSPEEDS) k = NSPEEDS - 1;
    n->speed = SPEEDS[k];
}

/* keyboard target for frame step / speed: the single selected video, else the one playing */
/* ------------------------------------------------------------------ trimmer (iPhone Photos style), under one selected audio / video node
 *   0:01.2 / 0:04.0                         Selection 1.0 s
 *   [▶]  ▐█ waveform / filmstrip inside a yellow frame █▌   (outside the frame is dimmed; white line = playhead)
 * Drag the yellow handles to select, click / drag the strip to move the playhead. Space plays, Ctrl+X / C / V edit. */
typedef struct { Rectangle panel, play, strip; float hw; } Trim;
static const Color TRIM_Y = { 255, 204, 0, 255 };

static Node *trim_node(void)
{
    Node *sel = nullptr; int c = 0;
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].selected) { c++; sel = &nodes.items[i]; }
    if (c != 1 || !sel->probed || sel->failed || sel->duration <= 0) return nullptr;
    return sel->kind == KIND_AUDIO || sel->kind == KIND_VIDEO ? sel : nullptr;
}

static Trim trim_geom(const Node *n)
{
    Trim t;
    Rectangle nr = node_screen_rect(n);
    float w = fmaxf(nr.width, ui_f(420));
    t.hw = ui_f(13);
    t.panel = (Rectangle){ roundf(nr.x + nr.width / 2 - w / 2), roundf(nr.y + nr.height + ui_f(8)), w, ui_f(67) };
    t.play = (Rectangle){ t.panel.x + ui_f(8), t.panel.y + ui_f(25), ui_f(34), ui_f(34) };
    float sx = t.play.x + t.play.width + ui_f(8) + t.hw;
    t.strip = (Rectangle){ sx, t.panel.y + ui_f(27), t.panel.x + w - ui_f(8) - t.hw - sx, ui_f(30) };
    return t;
}

float trimmer_space(const Node *n)   /* room the node toolbar leaves for the trimmer */
{
    return n && n == trim_node() ? ui_f(67 + 8) : 0;
}

static const char *TRIM_BTN[4] = { "Trim", "Cut", "Copy", "Paste" };
static const char *TRIM_TIP[4] = { "Keep the selection as a new clip (the original stays)", "Remove the selection (Ctrl+X)", "Copy the selection (Ctrl+C)", "Paste the copied part as a new clip (Ctrl+V)" };

static void trim_buttons(const Trim *g, Rectangle out[4])
{
    float x = g->panel.x + g->panel.width - ui_f(8), h = ui_f(20), y = g->panel.y + ui_f(3);
    for (int i = 3; i >= 0; i--) {
        float w = ctext_w(true, ui_f(11), TRIM_BTN[i]) + ui_f(16);
        x -= w;
        out[i] = (Rectangle){ x, y, w, h };
        x -= ui_f(4);
    }
}

static bool trim_btn_enabled(const Node *n, int i) { return i == 3 ? audio_has_clip() : audio_has_sel(n); }

static void trim_btn_run(Node *n, int i)
{
    if (!trim_btn_enabled(n, i)) {
        app_notice(true, i == 3 ? "Nothing copied yet: select a part and press Copy." : "Select a part first: drag the yellow handles.");
        return;
    }
    if (i == 0) audio_trim(n);
    else if (i == 1) audio_cut(n);
    else if (i == 2) audio_copy(n);
    else audio_paste(n);
}

void trimmer_action(int i)
{
    Node *n = trim_node();
    if (n && i >= 0 && i < 4) trim_btn_run(n, i);
}

static double trim_pos(Node *n)
{
    if (n->kind == KIND_AUDIO) return audio_pos(n);
    bool pl; double t;
    if (drag != D_TRIM && drag != D_TSCRUB && player_is(n, &pl, &t)) n->a_pos = t;
    return n->a_pos;
}

static void trim_range(const Node *n, double *s0, double *s1)
{
    if (n->a_sel1 > n->a_sel0) { *s0 = n->a_sel0; *s1 = n->a_sel1; }
    else { *s0 = 0; *s1 = n->duration; }
}

static float trim_x(const Trim *g, const Node *n, double t) { return g->strip.x + (float)(t / n->duration) * g->strip.width; }
static double trim_t(const Trim *g, const Node *n, float x)
{
    double t = (x - g->strip.x) / g->strip.width * n->duration;
    return t < 0 ? 0 : t > n->duration ? n->duration : t;
}

static void fmt_tc(double s, char *out, size_t cap)
{
    if (s < 0) s = 0;
    int m = (int)(s / 60); double r = s - m * 60;
    snprintf(out, cap, "%d:%04.1f", m, r);
}

/* play / pause; playback runs inside the selection when there is one */
static void trim_play(Node *n)
{
    if (n->kind == KIND_AUDIO) { audio_toggle(n); return; }
    bool pl = false; double t = 0;
    bool mine = player_is(n, &pl, &t);
    if (mine && pl) { player_toggle(n); n->a_pos = t; return; }
    double s0, s1; trim_range(n, &s0, &s1);
    double at = mine ? t : n->a_pos;
    if (at < s0 || at >= s1 - 0.05) at = s0;
    if (!mine || fabs(at - t) > 0.01) player_seek(n, at);
    player_toggle(n);
}

static void trim_tick(Node *n)   /* video: stop (or loop) at the end of the selection */
{
    if (!n || n->kind != KIND_VIDEO || n->a_sel1 <= n->a_sel0) return;
    bool pl; double t;
    if (player_is(n, &pl, &t) && pl && t >= n->a_sel1) {
        if (node_loops(n)) player_seek(n, n->a_sel0);
        else { player_toggle(n); n->a_pos = n->a_sel1; }
    }
}

static bool trim_press(Node *n, Vector2 m)
{
    Trim g = trim_geom(n);
    if (!CheckCollisionPointRec(m, g.panel)) return false;
    if (CheckCollisionPointRec(m, g.play)) { trim_play(n); return true; }
    Rectangle bt[4]; trim_buttons(&g, bt);
    for (int i = 0; i < 4; i++) if (CheckCollisionPointRec(m, bt[i])) { trim_btn_run(n, i); return true; }
    double s0, s1; trim_range(n, &s0, &s1);
    float x0 = trim_x(&g, n, s0), x1 = trim_x(&g, n, s1);
    bool iny = m.y >= g.strip.y - ui_f(6) && m.y <= g.strip.y + g.strip.height + ui_f(6);
    bool h0 = iny && m.x >= x0 - g.hw - ui_f(4) && m.x <= x0 + ui_f(4);
    bool h1 = iny && m.x >= x1 - ui_f(4) && m.x <= x1 + g.hw + ui_f(4);
    if (h0 && h1) { h0 = m.x < (x0 + x1) / 2; h1 = !h0; }
    if (h0 || h1) {
        drag = D_TRIM; trim_side = h1; scrub_node = n->id;
        trim_grab = (h1 ? x1 : x0) - m.x;
        if (n->a_sel1 <= n->a_sel0) { n->a_sel0 = 0; n->a_sel1 = n->duration; }
        return true;
    }
    if (iny && m.x >= g.strip.x - 2 && m.x <= g.strip.x + g.strip.width + 2) {
        drag = D_TSCRUB; scrub_node = n->id;
        double t = trim_t(&g, n, m.x);
        if (n->kind == KIND_AUDIO) audio_seek(n, t); else n->a_pos = t;
    }
    return true;   /* the panel swallows clicks */
}

static void trim_drag(Vector2 m)
{
    Node *n = node_by_id(scrub_node);
    if (!n || n != trim_node()) { drag = D_NONE; return; }
    Trim g = trim_geom(n);
    if (drag == D_TRIM) {
        double minlen = fmin(0.1, n->duration / 2), t = trim_t(&g, n, m.x + trim_grab);
        if (trim_side == 0) n->a_sel0 = fmin(t, n->a_sel1 - minlen) < 0 ? 0 : fmin(t, n->a_sel1 - minlen);
        else n->a_sel1 = fmax(t, n->a_sel0 + minlen) > n->duration ? n->duration : fmax(t, n->a_sel0 + minlen);
        double at = trim_side ? n->a_sel1 : n->a_sel0;
        if (n->kind == KIND_AUDIO) audio_seek(n, at); else n->a_pos = at;
        ui.cursor_shape = MOUSE_CURSOR_RESIZE_EW;
    } else {
        double t = trim_t(&g, n, m.x);
        if (n->kind == KIND_AUDIO) audio_seek(n, t); else n->a_pos = t;
    }
    if (!ui.ldown) {
        if (drag == D_TRIM && n->a_sel0 <= 0.005 && n->a_sel1 >= n->duration - 0.005) n->a_sel0 = n->a_sel1 = 0;   /* whole clip = no selection */
        if (n->kind == KIND_VIDEO) player_seek(n, n->a_pos);   /* show the frame there */
        drag = D_NONE;
    }
}

static void draw_trimmer(void)
{
    Node *n = trim_node();
    if (!n) return;
    trim_tick(n);
    Trim g = trim_geom(n);
    if (g.panel.y > view.rect.y + view.rect.height || g.panel.y + g.panel.height < view.rect.y) return;
    shadow_lg(g.panel, ui_f(12));
    rrect_border(g.panel, ui_f(12), T.border_l1, T.surface_l2);
    bool hov = ui.hover_layer == L_CANVAS && drag == D_NONE;
    Color wc = { 255, 255, 255, 240 };

    /* play / pause */
    bool playing = false;
    if (n->kind == KIND_AUDIO) playing = audio_playing(n);
    else { double t; player_is(n, &playing, &t); }
    bool hp = hov && CheckCollisionPointRec(ui.mouse, g.play);
    rrect(g.play, ui_f(8), (Color){ 255, 255, 255, (unsigned char)(hp ? 40 : 20) });
    Vector2 c = { g.play.x + g.play.width / 2, g.play.y + g.play.height / 2 };
    float s = ui_f(7);
    if (playing) {
        DrawRectangleRec((Rectangle){ c.x - s * .8f, c.y - s, s * .55f, 2 * s }, wc);
        DrawRectangleRec((Rectangle){ c.x + s * .25f, c.y - s, s * .55f, 2 * s }, wc);
    } else {
        DrawTriangle((Vector2){ c.x - s * .6f, c.y - s }, (Vector2){ c.x - s * .6f, c.y + s }, (Vector2){ c.x + s, c.y }, wc);
    }
    if (hp) ui_tooltip(g.play, playing ? "Pause (Space)" : "Play (Space)");

    /* strip: the waveform, or a filmstrip for videos */
    Rectangle st = g.strip;
    DrawRectangleRec(st, (Color){ 0, 0, 0, 255 });
    Texture2D *tex = nullptr;
    if (n->kind == KIND_AUDIO) tex = n->has_tex ? &n->tex : nullptr;
    else {
        if (!n->has_strip && !n->strip_req) { n->strip_req = true; media_thumb_request(n->id, n->path, KIND_VIDEO, 6); }
        tex = n->has_strip ? &n->strip : nullptr;
    }
    if (tex && n->kind == KIND_AUDIO) DrawTexturePro(*tex, (Rectangle){ 0, 0, (float)tex->width, (float)tex->height }, st, (Vector2){ 0 }, 0, WHITE);
    else if (tex) {   /* filmstrip: as many frames as fit at their own aspect, picked evenly from the 8 */
        float fw = tex->width / 8.f, cw = st.height * fw / tex->height;
        int k = (int)ceilf(st.width / fmaxf(1, cw));
        for (int i = 0; i < k; i++) {
            float x = st.x + i * cw, w = fminf(cw, st.x + st.width - x);
            int f = i * 8 / k; if (f > 7) f = 7;
            DrawTexturePro(*tex, (Rectangle){ f * fw, 0, fw * w / cw, (float)tex->height }, (Rectangle){ x, st.y, w, st.height }, (Vector2){ 0 }, 0, WHITE);
        }
    }

    double s0, s1; trim_range(n, &s0, &s1);
    bool has_sel = n->a_sel1 > n->a_sel0;
    float x0 = trim_x(&g, n, s0), x1 = trim_x(&g, n, s1);
    Color dim = { 0, 0, 0, 165 };
    if (x0 > st.x) DrawRectangleRec((Rectangle){ st.x, st.y, x0 - st.x, st.height }, dim);
    if (x1 < st.x + st.width) DrawRectangleRec((Rectangle){ x1, st.y, st.x + st.width - x1, st.height }, dim);

    /* yellow frame + handles */
    float fb = ui_f(3), hw = g.hw;
    Color fy = has_sel || drag == D_TRIM ? TRIM_Y : (Color){ 255, 204, 0, 200 };
    DrawRectangleRec((Rectangle){ x0, st.y - fb, x1 - x0, fb }, fy);
    DrawRectangleRec((Rectangle){ x0, st.y + st.height, x1 - x0, fb }, fy);
    Rectangle hl = { x0 - hw, st.y - fb, hw, st.height + 2 * fb }, hr = { x1, st.y - fb, hw, st.height + 2 * fb };
    rrect(hl, ui_f(4), fy); DrawRectangleRec((Rectangle){ hl.x + hw / 2, hl.y, hw / 2, hl.height }, fy);
    rrect(hr, ui_f(4), fy); DrawRectangleRec((Rectangle){ hr.x, hr.y, hw / 2, hr.height }, fy);
    Color ch = { 60, 45, 0, 255 };
    float cy = st.y + st.height / 2, cs = ui_f(4), lw = fmaxf(1.5f, ui_f(2));
    DrawLineEx((Vector2){ hl.x + hw / 2 + cs / 2, cy - cs }, (Vector2){ hl.x + hw / 2 - cs / 2, cy }, lw, ch);
    DrawLineEx((Vector2){ hl.x + hw / 2 - cs / 2, cy }, (Vector2){ hl.x + hw / 2 + cs / 2, cy + cs }, lw, ch);
    DrawLineEx((Vector2){ hr.x + hw / 2 - cs / 2, cy - cs }, (Vector2){ hr.x + hw / 2 + cs / 2, cy }, lw, ch);
    DrawLineEx((Vector2){ hr.x + hw / 2 + cs / 2, cy }, (Vector2){ hr.x + hw / 2 - cs / 2, cy + cs }, lw, ch);
    if (hov && (CheckCollisionPointRec(ui.mouse, hl) || CheckCollisionPointRec(ui.mouse, hr))) ui.cursor_shape = MOUSE_CURSOR_RESIZE_EW;

    /* playhead */
    double pos = trim_pos(n);
    float px = trim_x(&g, n, pos);
    rrect((Rectangle){ px - ui_f(1.5f), st.y - ui_f(6), ui_f(3), st.height + ui_f(12) }, ui_f(1.5f), (Color){ 0, 0, 0, 90 });
    rrect((Rectangle){ px - ui_f(1), st.y - ui_f(5), ui_f(2), st.height + ui_f(10) }, ui_f(1), WHITE);

    /* time readout */
    char a[24], b[24], line[96];
    fmt_tc(pos, a, sizeof a); fmt_tc(n->duration, b, sizeof b);
    snprintf(line, sizeof line, "%s / %s", a, b);
    Rectangle tr = { g.panel.x + ui_f(10), g.panel.y + ui_f(5), g.panel.width - ui_f(20), ui_f(16) };
    ctext(false, ui_f(12), line, tr.x, tr.y, tr.height, T.fg_primary);
    if (has_sel || drag == D_TRIM) {
        char sa[24], sb[24]; fmt_tc(s0, sa, sizeof sa); fmt_tc(s1, sb, sizeof sb);
        snprintf(line, sizeof line, "%s – %s  ·  %.1f s", sa, sb, s1 - s0);
    } else snprintf(line, sizeof line, "%s", audio_has_clip() ? "Ctrl+V pastes the copied part as a new clip" : "Drag the yellow handles to select");
    Rectangle bt[4]; trim_buttons(&g, bt);
    float lx = tr.x + ctext_w(false, ui_f(12), a) + ctext_w(false, ui_f(12), " / ") + ctext_w(false, ui_f(12), b) + ui_f(14);
    if (lx + ctext_w(false, ui_f(12), line) < bt[0].x - ui_f(6))
        ctext(false, ui_f(12), line, lx, tr.y, tr.height, has_sel || drag == D_TRIM ? TRIM_Y : T.fg_secondary);
    for (int i = 0; i < 4; i++) {
        bool en = trim_btn_enabled(n, i), h = hov && CheckCollisionPointRec(ui.mouse, bt[i]);
        rrect(bt[i], ui_f(6), (Color){ 255, 255, 255, (unsigned char)(en ? (h ? 46 : 24) : 10) });
        float tw = ctext_w(true, ui_f(11), TRIM_BTN[i]);
        ctext(true, ui_f(11), TRIM_BTN[i], bt[i].x + (bt[i].width - tw) / 2, bt[i].y, bt[i].height, en ? T.fg_primary : T.fg_secondary);
        if (h) ui_tooltip(bt[i], TRIM_TIP[i]);
    }
}

static Node *key_video(void)
{
    Node *sel = nullptr; int c = 0;
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].selected) { c++; sel = &nodes.items[i]; }
    if (c == 1 && sel->kind == KIND_VIDEO) return sel;
    for (int i = 0; i < nodes.count; i++) { bool pl; double t; if (player_is(&nodes.items[i], &pl, &t)) return &nodes.items[i]; }
    return nullptr;
}

static void handle_input(void)
{
    Vector2 m = ui.mouse;
    bool over = ui.hover_layer == L_CANVAS && CheckCollisionPointRec(m, view.rect);
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    bool typing = ui.focus != nullptr || app.gallery_open || app.start_open;   /* the gallery owns the keyboard */

    space_pan = !typing && IsKeyDown(KEY_SPACE);

    /* --- wheel: zoom (React Flow default) or pan (trackpoint / touchpad) --- */
    if (over && (ui.wheel != 0 || ui.wheel_x != 0)) {
        if (ui.wheel_x != 0) wheel_pan_latch = ui.now;
        bool pan = app.nav_mode == 2 || (app.nav_mode == 0 && ui.now - wheel_pan_latch < 0.6);
        if (ctrl) pan = false;
        if (app.nav_mode == 2 && ctrl) pan = false;
        if (pan) {
            view.ox += ui.wheel_x * 40; view.oy += ui.wheel * 40; anim = false;
        } else if (ui.wheel != 0) {
            zoom_at(m, powf(1.15f, ui.wheel));
        }
        app.ctx = 0;
    }

    /* --- middle button pan anywhere on the canvas (panOnDrag={[1]}) --- */
    if (over && ui.mpress) { drag = D_PAN; drag_last = m; app.ctx = 0; }
    if (drag == D_PAN) {
        ui.cursor_shape = MOUSE_CURSOR_RESIZE_ALL;
        view.ox += m.x - drag_last.x; view.oy += m.y - drag_last.y; drag_last = m; anim = false;
        bool held = IsMouseButtonDown(MOUSE_BUTTON_MIDDLE) || (IsMouseButtonDown(MOUSE_BUTTON_LEFT) && (space_pan || drag_ctrl));
        if (!held) drag = D_NONE;
        return;
    }

    /* --- left button --- */
    if (over && ui.lpress) {
        app.ctx = 0;
        if (space_pan) { drag = D_PAN; drag_last = m; drag_ctrl = false; space_used = true; return; }
        { Node *tn = trim_node(); if (tn && trim_press(tn, m)) { ui.focus = nullptr; return; } }
        for (int i = nodes.count - 1; i >= 0; i--)
            if (port_hit(&nodes.items[i], m)) { drag = D_WIRE; wire_from = nodes.items[i].id; wire_side = port_side(&nodes.items[i], m); drag_start = drag_last = m; return; }
        Node *n = hit_node(m);
        if (n) {
            VideoCtl vc = video_controls(n, img_rect(n));
            if (vc.valid && CheckCollisionPointRec(m, vc.play)) { player_toggle(n); return; }
            if (vc.valid && CheckCollisionPointRec(m, vc.loop)) { n->loop = node_loops(n) ? 0 : 1; return; }
            if (vc.valid && vc.steps && CheckCollisionPointRec(m, vc.back)) { player_step(n, -1); return; }
            if (vc.valid && vc.steps && CheckCollisionPointRec(m, vc.fwd)) { player_step(n, +1); return; }
            if (vc.valid && CheckCollisionPointRec(m, vc.speed)) { speed_step(n, +1); return; }
            if (vc.valid && CheckCollisionPointRec(m, (Rectangle){ vc.bar.x, vc.bar.y - 4, vc.bar.width, vc.bar.height + 8 })) {
                drag = D_SCRUB; scrub_node = n->id; return;
            }
            if (ctrl || shift) mark_selected(n, !n->selected);   /* Ctrl or Shift: add / remove (click order feeds "Wire in click order") */
            else if (!n->selected) select_only(n->id);
            drag = D_NODES; drag_node = n->id; drag_ctrl = ctrl || shift;
        } else {
            drag = D_MARQUEE; drag_ctrl = ctrl;
            if (!ctrl) select_all(false);
        }
        drag_start = drag_last = m; drag_moved = false;
        ui.focus = nullptr;
    }
    if (drag == D_WIRE) {
        ui.cursor_shape = MOUSE_CURSOR_CROSSHAIR;
        if (!ui.ldown) {
            Node *t = hit_node(m);
            for (int i = nodes.count - 1; i >= 0 && !t; i--) if (port_hit(&nodes.items[i], m)) t = &nodes.items[i];   /* on a handle, just outside the edge */
            Node *f = node_by_id(wire_from);
            if (t && f && t->id != wire_from && t->kind != f->kind) app_notice(true, "Wires connect images to images, videos to videos, audio to audio.");
            else if (t && t->id != wire_from) {
                if (!wire_drop(wire_from, t->id, wire_side)) app_notice(true, "That wire would close a loop — sequences must be linear.");
            }
            drag = D_NONE;
        }
        return;
    }
    if (drag == D_TRIM || drag == D_TSCRUB) { trim_drag(m); return; }
    if (drag == D_SCRUB) {
        Node *n = node_by_id(scrub_node);
        if (!ui.ldown || !n) {
            if (n) {
                VideoCtl vc = video_controls(n, img_rect(n));
                float f = fminf(1, fmaxf(0, (m.x - vc.bar.x) / vc.bar.width));
                player_seek(n, f * n->duration);
            }
            drag = D_NONE;
        }
        return;
    }
    if (drag == D_NODES) {
        if (!drag_moved && (fabsf(m.x - drag_start.x) > 3 || fabsf(m.y - drag_start.y) > 3)) { drag_moved = true; undo_push("Move"); }
        if (drag_moved) {
            float dx = (m.x - drag_last.x) / view.zoom, dy = (m.y - drag_last.y) / view.zoom;
            for (int i = 0; i < nodes.count; i++) if (nodes.items[i].selected) { nodes.items[i].x += dx; nodes.items[i].y += dy; }
            ui.cursor_shape = MOUSE_CURSOR_RESIZE_ALL;
        }
        drag_last = m;
        if (!ui.ldown) {
#if FFS_TERMINAL
            if (!drag_moved && !drag_ctrl) {   /* onNodeClick: toggle {{n}} in the command */
                int idx = reference_index(drag_node);
                if (idx >= 0) terminal_toggle_reference(idx);
            }
#endif
            drag = D_NONE;
        }
    }
    if (drag == D_MARQUEE) {
        if (!drag_moved && (fabsf(m.x - drag_start.x) > 3 || fabsf(m.y - drag_start.y) > 3)) drag_moved = true;
        if (drag_moved) {
            Rectangle sel = { fminf(m.x, drag_start.x), fminf(m.y, drag_start.y), fabsf(m.x - drag_start.x), fabsf(m.y - drag_start.y) };
            for (int i = 0; i < nodes.count; i++) {   /* SelectionMode.Partial */
                Node *n = &nodes.items[i];
                bool hit = CheckCollisionRecs(sel, node_screen_rect(n));
                if (drag_ctrl) { if (hit) mark_selected(n, true); }
                else mark_selected(n, hit);
            }
        }
        if (!ui.ldown) drag = D_NONE;
    }

    /* --- right click: context menus --- */
    if (over && ui.rpress) {
        Node *n = hit_node(m);
        if (n) {
            VideoCtl vc = video_controls(n, img_rect(n));
            if (vc.valid && CheckCollisionPointRec(m, vc.speed)) { speed_step(n, -1); return; }
            if (!n->selected) select_only(n->id);
            app.ctx = 2;
        } else {
            app.ctx = selected_count() > 0 ? 2 : 1;
        }
        app.ctx_pos = m;
        app.pop = POP_NONE;
    }

    /* --- keyboard --- */
    if (!typing && !app.browser_open) {
        if ((key_pressed(KEY_DELETE) || key_pressed(KEY_BACKSPACE)) && selected_count()) delete_selected();
        if (ctrl && key_pressed(KEY_A)) select_all(true);
        if (ctrl && key_pressed(KEY_Z)) { if (shift) redo(); else undo(); }
        if (ctrl && key_pressed(KEY_Y)) redo();
        Node *tn = trim_node();
        if (key_pressed(KEY_SPACE)) space_used = false;
        if (IsKeyReleased(KEY_SPACE) && !space_used && tn) trim_play(tn);
        if (tn && ctrl && key_pressed(KEY_X) && !audio_cut(tn)) app_notice(true, "Select a part first: drag the yellow handles under the clip.");
        if (tn && ctrl && key_pressed(KEY_C) && !audio_copy(tn)) app_notice(true, "Select a part first: drag the yellow handles under the clip.");
        if (ctrl && key_pressed(KEY_V) && (tn || audio_has_clip())) { if (!audio_has_clip()) app_notice(true, "Nothing copied yet: select a part and press Ctrl+C."); else audio_paste(tn); }
        Node *kv = key_video();
        if (kv && key_pressed(KEY_COMMA)) player_step(kv, -1);
        if (kv && key_pressed(KEY_PERIOD)) player_step(kv, +1);
        if (kv && key_pressed(KEY_LEFT_BRACKET)) speed_step(kv, -1);
        if (kv && key_pressed(KEY_RIGHT_BRACKET)) speed_step(kv, +1);
        if (!ctrl && key_pressed(KEY_W) && selected_count() > 1) {
            int k = wire_selection(false);
            if (k) app_notice(false, "Wired in reading order (Make video and Join follow the wires).");
        }
        if (key_pressed(KEY_F) && !ctrl) canvas_fit();
        if (!ctrl && (key_pressed(KEY_EQUAL) || key_pressed(KEY_KP_ADD))) zoom_at((Vector2){ view.rect.x + view.rect.width / 2, view.rect.y + view.rect.height / 2 }, 1.2f);
        if (!ctrl && (key_pressed(KEY_MINUS) || key_pressed(KEY_KP_SUBTRACT))) zoom_at((Vector2){ view.rect.x + view.rect.width / 2, view.rect.y + view.rect.height / 2 }, 1 / 1.2f);
        float step = shift ? 200 : 60;
        if (IsKeyDown(KEY_LEFT)) { view.ox += step * GetFrameTime() * 8; ui.busy = true; }
        if (IsKeyDown(KEY_RIGHT)) { view.ox -= step * GetFrameTime() * 8; ui.busy = true; }
        if (IsKeyDown(KEY_UP)) { view.oy += step * GetFrameTime() * 8; ui.busy = true; }
        if (IsKeyDown(KEY_DOWN)) { view.oy -= step * GetFrameTime() * 8; ui.busy = true; }
        if (key_pressed(KEY_ESCAPE)) {
            if (app.pop || app.ctx || app.settings_open) { app.pop = POP_NONE; app.ctx = 0; app.settings_open = false; }
            else select_all(false);
        }
    }
    if (space_pan && over) ui.cursor_shape = MOUSE_CURSOR_RESIZE_ALL;
}

void canvas_update_and_draw(void)
{
    ui.cur_layer = L_CANVAS;
    ui_region(view.rect, L_CANVAS);

    /* first import: fitView once sizes are known (CanvasViewHelper) */
    if (nodes.count > 0 && prev_count == 0) view.fit_pending = true;
    prev_count = nodes.count;
    if (view.fit_pending && media_pending() == 0) { view.fit_pending = false; canvas_fit(); }
    tick_anim();
    handle_input();

    DrawRectangleRec(view.rect, T.canvas_bg);
    BeginScissorMode((int)view.rect.x, (int)view.rect.y, (int)view.rect.width, (int)view.rect.height);
    draw_dots();
    draw_wires();
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < nodes.count; i++)
            if ((pass == 1) == nodes.items[i].selected) draw_node(&nodes.items[i]);
    draw_wire_ends();
    draw_trimmer();
    if (drag == D_MARQUEE && drag_moved) {
        Rectangle sel = { fminf(ui.mouse.x, drag_start.x), fminf(ui.mouse.y, drag_start.y),
                          fabsf(ui.mouse.x - drag_start.x), fabsf(ui.mouse.y - drag_start.y) };
        DrawRectangleRec(sel, (Color){ 0, 89, 220, 20 });
        DrawRectangleLinesEx(sel, 1, (Color){ 0, 89, 220, 204 });
    }
    if (app.show_minimap) draw_minimap();
    EndScissorMode();
    if (drag != D_NONE) ui.busy = true;
}

/* ------------------------------------------------------------------ node references ({{n}} indices; shared by the terminal and the presets) */
int input_entries(int *ids, int max)
{
    /* lib/presets.ts getInputEntries: selected nodes with a path, else all uploads; sorted by x */
    int n = 0;
    for (int i = 0; i < nodes.count && n < max; i++) {
        Node *nd = &nodes.items[i];
        if (nd->selected && nd->probed && !nd->failed) ids[n++] = nd->id;
    }
    if (n == 0)
        for (int i = 0; i < nodes.count && n < max; i++) {
            Node *nd = &nodes.items[i];
            if (!nd->is_output && nd->probed && !nd->failed) ids[n++] = nd->id;
        }
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && node_by_id(ids[k])->x < node_by_id(ids[k - 1])->x; k--) {
            int t = ids[k]; ids[k] = ids[k - 1]; ids[k - 1] = t;
        }
    return n;
}

int reference_index(int node_id)
{
    int ids[1024], n = input_entries(ids, 1024);
    for (int i = 0; i < n; i++) if (ids[i] == node_id) return i;
    return -1;
}
