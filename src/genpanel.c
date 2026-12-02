/* Generate panel (Grok Imagine): image / video, prompt, reference images, start / end / key
 * frames, voices, duration, aspect, resolution, count. Requests run as JOB_IMAGINE jobs
 * (imagine.c); results land in the project folder and on the shelf. Also the API key dialog. */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static const char *IMG_ASPECTS[] = { "auto", "1:1", "16:9", "9:16", "4:3", "3:4", "3:2", "2:3", "2:1", "1:2", "19.5:9", "9:19.5", "20:9", "9:20", "21:9", "5:2" };
static const char *VID_ASPECTS[] = { "16:9", "9:16", "1:1", "4:3", "3:4", "3:2", "2:3", "21:9", "5:2" };
static const char *IMG_RES[] = { "1k", "2k" };
static const char *VID_RES[] = { "480p", "720p", "1080p" };
static const char *QUALITY[] = { "Auto", "Low", "Medium" };
static const char *QUALITY_ID[] = { "", "low", "medium" };
enum { N_IMG_ASPECTS = 16, N_VID_ASPECTS = 9 };

static struct {
    int  kind;            /* 0 image, 1 video */
    int  vmode;           /* 0 generate, 1 edit, 2 extend */
    int  img_model, vid_model;
    int  img_aspect, img_res, quality, count;
    int  vid_aspect, vid_res, duration, ext_dur, takes;
    bool audio;
    TextArea prompt;
    TextField voices;
    float scroll, content_h;
    Rectangle prompt_r;                /* last frame's prompt box: the wheel scrolls it, not the panel */
    bool init;
} P;
static GenReq gi, gv;     /* image inputs (refs) / video inputs (frames, refs, source) */

static Rectangle drop_refs, drop_first, drop_last, drop_kf, drop_src;
static Rectangle content_clip;

static void init_once(void)
{
    if (P.init) return;
    P.init = true;
    P.count = 1; P.img_res = 0; P.quality = 0;
    P.vid_aspect = 0; P.vid_res = 1; P.duration = 8; P.ext_dur = 6; P.takes = 1; P.audio = true;
}

static Rectangle panel_rect(void)
{
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    return (Rectangle){ sw - (TERMINAL_SHOWN ? TERMINAL_WIDTH : 0) - GEN_W, 0, GEN_W, sh };
}

void gen_toggle(void) { init_once(); app.gen_open = !app.gen_open; if (!app.gen_open && ui.focus == &P.prompt.proxy) ui.focus = nullptr; }

/* ------------------------------------------------------------------ thumbnails */
typedef struct { char path[PATH_MAX]; int id; Texture2D tex; bool has, failed; double used; } Thumb;
static Thumb thumbs[24];
static int thumb_seq;

void gen_on_thumb(int id, Image img, bool ok)
{
    for (int i = 0; i < 24; i++) {
        if (thumbs[i].id != id) continue;
        if (ok) {
            if (thumbs[i].has) UnloadTexture(thumbs[i].tex);
            thumbs[i].tex = LoadTextureFromImage(img);
            SetTextureFilter(thumbs[i].tex, TEXTURE_FILTER_BILINEAR);
            thumbs[i].has = true;
        } else thumbs[i].failed = true;
        break;
    }
    if (img.data) UnloadImage(img);
}

static Texture2D *thumb_tex(const char *path)
{
    for (int i = 0; i < nodes.count; i++)
        if (nodes.items[i].has_tex && !strcmp(nodes.items[i].path, path)) return &nodes.items[i].tex;
    int lru = 0;
    for (int i = 0; i < 24; i++) {
        if (thumbs[i].id && !strcmp(thumbs[i].path, path)) { thumbs[i].used = ui.now; return thumbs[i].has ? &thumbs[i].tex : nullptr; }
        if (thumbs[i].used < thumbs[lru].used) lru = i;
    }
    Thumb *t = &thumbs[lru];
    if (t->has) UnloadTexture(t->tex);
    *t = (Thumb){ .id = 1000000 + ++thumb_seq, .used = ui.now };
    str_copy(t->path, sizeof t->path, path);
    MediaKind k = KIND_IMAGE; media_kind_for_path(path, &k);
    media_thumb_request(t->id, path, k, 4);
    return nullptr;
}

static void draw_media(Rectangle r, const char *path)
{
    Texture2D *t = thumb_tex(path);
    if (t && t->width > 0) {
        float ta = (float)t->width / t->height, ra = r.width / r.height;
        Rectangle src = { 0, 0, (float)t->width, (float)t->height };
        if (ta > ra) { src.width = t->height * ra; src.x = (t->width - src.width) / 2; }
        else { src.height = t->width / ra; src.y = (t->height - src.height) / 2; }
        DrawTexturePro(*t, src, r, (Vector2){ 0, 0 }, 0, WHITE);
    } else {
        rrect(r, 6, T.surface_l1);
        MediaKind k = KIND_IMAGE; media_kind_for_path(path, &k);
        icon_center(k == KIND_VIDEO ? ICON_VIDEO : ICON_IMAGE, 16, r, T.fg_secondary);
    }
    rrect_lines(r, 6, 1, T.border_l1);
}

/* ------------------------------------------------------------------ selection → inputs */
static int sel_paths(char (*out)[PATH_MAX], int max, int kind)
{
    int ids[MAX_JOB_INPUTS], n = sorted_selection(ids, MAX_JOB_INPUTS, kind), k = 0;
    for (int i = 0; i < n && k < max; i++) { Node *nd = node_by_id(ids[i]); if (nd) str_copy(out[k++], PATH_MAX, nd->path); }
    return k;
}

static const GenModel *img_m(void) { return &GEN_IMAGE_MODELS[P.img_model]; }
static const GenModel *vid_m(void) { return P.vmode ? gen_model("grok-imagine-video") : &GEN_VIDEO_MODELS[P.vid_model]; }

static int add_ref(GenReq *g, const char *path, int max)
{
    for (int i = 0; i < g->nrefs; i++) if (!strcmp(g->refs[i], path)) return 0;
    if (g->nrefs >= max || g->nrefs >= GEN_MAX_REFS) return -1;
    str_copy(g->refs[g->nrefs++], PATH_MAX, path);
    return 1;
}

static void del_ref(GenReq *g, int i)
{
    if (i < 0 || i >= g->nrefs) return;
    memmove(g->refs[i], g->refs[i + 1], (size_t)(g->nrefs - i - 1) * PATH_MAX);
    g->nrefs--;
}

static int refs_max(void) { return P.kind == 0 ? img_m()->max_refs : (vid_m()->max_refs ? vid_m()->max_refs : 0); }

static void add_refs_from(char (*paths)[PATH_MAX], int n)
{
    GenReq *g = P.kind == 0 ? &gi : &gv;
    int added = 0, full = 0, vids = 0;
    for (int i = 0; i < n; i++) {
        MediaKind k = KIND_IMAGE; media_kind_for_path(paths[i], &k);
        vids += k == KIND_VIDEO;
        int r = add_ref(g, paths[i], refs_max());
        added += r > 0; full += r < 0;
    }
    if (!refs_max()) app_notice(true, "%s takes no reference images.", vid_m()->label);
    else if (full) app_notice(true, "Up to %d reference image%s with %s.", refs_max(), refs_max() == 1 ? "" : "s", P.kind == 0 ? img_m()->label : vid_m()->label);
    else if (added && vids) app_notice(false, "Videos used as references give their last frame.");
}

void gen_use_selection(void)
{
    init_once();
    app.gen_open = true;
    static char paths[GEN_MAX_REFS][PATH_MAX];
    char vid[1][PATH_MAX];
    int nv = sel_paths(vid, 1, KIND_VIDEO);
    int ni = sel_paths(paths, GEN_MAX_REFS, KIND_IMAGE);
    if (nv && !ni) {   /* a video: edit / extend it */
        P.kind = 1;
        if (P.vmode == 0) P.vmode = 2;
        str_copy(gv.video, sizeof gv.video, vid[0]);
        app_notice(false, "“%s” is the source clip: Extend continues it, Edit changes it.", path_base(vid[0]));
        return;
    }
    if (P.kind == 1 && P.vmode == 0 && ni == 1 && !gv.first[0]) { str_copy(gv.first, sizeof gv.first, paths[0]); return; }
    if (P.kind == 1 && P.vmode != 0) P.vmode = 0;
    add_refs_from(paths, ni);
}

bool gen_drop(Vector2 at, const char *path)
{
    if (!app.gen_open || app.start_open || app.gallery_open || !CheckCollisionPointRec(at, panel_rect())) return false;
    MediaKind k = KIND_IMAGE; media_kind_for_path(path, &k);
    char one[1][PATH_MAX]; str_copy(one[0], PATH_MAX, path);
    if (P.kind == 1 && P.vmode != 0) {
        if (k != KIND_VIDEO) { app_notice(true, "Edit and Extend take a video clip."); return true; }
        str_copy(gv.video, sizeof gv.video, path);
    } else if (P.kind == 1 && CheckCollisionPointRec(at, drop_first)) str_copy(gv.first, sizeof gv.first, path);
    else if (P.kind == 1 && CheckCollisionPointRec(at, drop_last)) {
        if (!vid_m()->last_frame) app_notice(true, "End frame needs Video 1.5.");
        else str_copy(gv.last, sizeof gv.last, path);
    } else if (P.kind == 1 && CheckCollisionPointRec(at, drop_kf) && vid_m()->keyframes && gv.nkf < 4) {
        str_copy(gv.kf[gv.nkf], PATH_MAX, path);
        gv.kf_t[gv.nkf] = P.duration * (gv.nkf + 1) / 5.0;
        gv.nkf++;
    } else if (P.kind == 1 && !vid_m()->max_refs) str_copy(gv.first, sizeof gv.first, path);   /* lite: the start image */
    else add_refs_from(one, 1);
    return true;
}

/* ------------------------------------------------------------------ widgets */
static void reclip(void) { BeginScissorMode((int)content_clip.x, (int)content_clip.y, (int)content_clip.width, (int)content_clip.height); }

static int slider(Form *f, const void *id, int v, int lo, int hi, int allowed, const char *unit, const char *tip)
{
    static const void *drag;
    Rectangle row = { f->x, f->y, f->w, ui_f(24) };
    f->y += ui_f(24 + 6);
    if (!f->draw) return v;
    float tw = f->w - ui_f(52);
    Rectangle track = { row.x + ui_f(6), row.y + ui_f(10), tw - ui_f(12), ui_f(4) };
    Rectangle hit = { row.x, row.y, tw, ui_f(24) };
    if (ui_pressed(hit)) drag = id;
    if (drag == id) {
        if (!ui.ldown) drag = nullptr;
        else {
            float t = (ui.mouse.x - track.x) / track.width;
            v = lo + (int)roundf(fminf(1, fmaxf(0, t)) * (hi - lo));
        }
        ui.busy = true;
    }
    if (v > allowed) v = allowed;
    if (v < lo) v = lo;
    float fx = track.x + track.width * (float)(v - lo) / (float)(hi - lo);
    float ax = track.x + track.width * (float)(allowed - lo) / (float)(hi - lo);
    rrect(track, ui_f(2), T.border_l1);
    rrect((Rectangle){ track.x, track.y, fx - track.x, track.height }, ui_f(2), T.fg_secondary);
    if (allowed < hi) rrect((Rectangle){ ax, track.y, track.x + track.width - ax, track.height }, ui_f(2), with_alpha(T.red500, .35f));
    if (hi - lo <= 15) for (int i = lo; i <= hi; i++) {
        float x = track.x + track.width * (float)(i - lo) / (float)(hi - lo);
        DrawRectangle((int)x, (int)track.y + 7, 1, 3, with_alpha(T.fg_secondary, i <= allowed ? .5f : .2f));
    }
    bool hot = ui_hot(hit) || drag == id;
    DrawCircle((int)fx, (int)(track.y + track.height * .5f), hot ? ui_f(7.5f) : ui_f(6.5f), T.fg_primary);
    DrawCircle((int)fx, (int)(track.y + track.height * .5f), hot ? ui_f(5.5f) : ui_f(4.5f), T.surface_inset);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    char lab[32]; snprintf(lab, sizeof lab, "%d%s", v, unit);
    Rectangle vr = { row.x + tw + ui_f(4), row.y, ui_f(48), ui_f(24) };
    rrect_border(vr, ui_f(6), T.border_l1, T.surface_base);
    text_center(F_MONO, 12, lab, vr, T.fg_primary);
    ui_tooltip(hit, tip);
    return v;
}

/* a square input slot: returns 1 when the empty slot is clicked, 2 when its × is clicked */
static int tile(Rectangle r, const char *path, const char *badge, bool disabled, const char *tip)
{
    int res = 0;
    bool hot = ui_hot(r) && !disabled;
    if (path && path[0]) {
        draw_media(r, path);
        if (badge) {
            float bw = text_w(F_MONO, 10, badge) + 8;
            Rectangle b = { r.x + 3, r.y + 3, bw, 15 };
            rrect(b, 4, with_alpha(BLACK, .6f));
            text_center(F_MONO, 10, badge, b, WHITE);
        }
        if (hot) {
            Rectangle x = { r.x + r.width - 20, r.y + 2, 18, 18 };
            rrect(x, 5, with_alpha(BLACK, .65f));
            icon_center(ICON_X, 12, x, WHITE);
            if (ui_clicked(x)) res = 2;
        }
        char t[PATH_MAX + 300];
        snprintf(t, sizeof t, "%s%s%s", path_base(path), tip ? "\n" : "", tip ? tip : "");
        if (hot) { static char held[PATH_MAX + 300]; str_copy(held, sizeof held, t); ui_tooltip(r, held); }
    } else {
        Color bc = disabled ? with_alpha(T.border_l1, .5f) : hot ? T.fg_secondary : T.border_l1;
        rrect_border(r, 8, bc, disabled ? with_alpha(T.surface_base, .5f) : hot ? T.ghost_hover : T.surface_base);
        if (badge && r.height >= 44) {
            icon_center(ICON_PLUS, 14, (Rectangle){ r.x, r.y, r.width, r.height - 12 }, disabled ? with_alpha(T.fg_secondary, .4f) : T.fg_secondary);
            text_center(F_REG, 10, badge, (Rectangle){ r.x, r.y + r.height - 20, r.width, 14 }, disabled ? with_alpha(T.fg_secondary, .4f) : T.fg_secondary);
        } else icon_center(ICON_PLUS, 14, r, disabled ? with_alpha(T.fg_secondary, .4f) : T.fg_secondary);
        ui_tooltip(r, tip);
        if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
        if (hot && ui_clicked(r)) res = 1;
    }
    return res;
}

static void refs_grid(Form *f, GenReq *g, int max, bool video)
{
    const float S = 58, G = 6;
    int cols = (int)((f->w + G) / (S + G));
    int cells = g->nrefs + (g->nrefs < max ? 1 : 0);
    int rows = (cells + cols - 1) / cols; if (rows < 1) rows = 1;
    Rectangle area = { f->x, f->y, f->w, rows * (S + G) - G };
    drop_refs = area;
    if (f->draw) {
        for (int i = 0; i < cells; i++) {
            Rectangle r = { f->x + (i % cols) * (S + G), f->y + (i / cols) * (S + G), S, S };
            if (i < g->nrefs) {
                char b[16]; snprintf(b, sizeof b, "%d", i + (video && gv.first[0] ? 1 : 0));
                char tip[160];
                snprintf(tip, sizeof tip, "In the prompt: <IMAGE_%d>%s", i + (video && gv.first[0] ? 1 : 0), video && gv.first[0] ? " (<IMAGE_0> is the start frame)" : "");
                static char tips[GEN_MAX_REFS][160]; str_copy(tips[i], sizeof tips[i], tip);
                if (tile(r, g->refs[i], b, false, tips[i]) == 2) { del_ref(g, i); break; }
            } else if (tile(r, nullptr, nullptr, false, "Add the selected canvas images — or drag items here from the media shelf") == 1) {
                static char paths[GEN_MAX_REFS][PATH_MAX];
                int n = sel_paths(paths, GEN_MAX_REFS, -1);
                if (!n) app_notice(false, "Select images on the canvas first, or drag them here from the media shelf.");
                add_refs_from(paths, n);
            }
        }
    }
    f->y += area.height + 8;
}

static void frame_slot(Rectangle r, char *path, const char *label, bool disabled, const char *tip, bool end)
{
    int c = tile(r, path, path[0] ? label : label, disabled, tip);
    if (c == 2) path[0] = 0;
    if (c == 1) {
        char one[1][PATH_MAX];
        if (sel_paths(one, 1, -1)) str_copy(path, PATH_MAX, one[0]);
        else app_notice(false, "Select an image (or a video: its %s frame) on the canvas, or drag one here from the media shelf.", end ? "first" : "last");
    }
}

static int segmented(Form *f, const char *const *labels, int n, int sel, const char *const *tips, float h)
{
    Rectangle r = { f->x, f->y, f->w, h };
    f->y += h + 8;
    if (!f->draw) return -1;
    rrect_border(r, 8, T.border_l1, T.surface_base);
    int hit = -1;
    float w = (r.width - 4) / n;
    for (int i = 0; i < n; i++) {
        Rectangle b = { r.x + 2 + i * w, r.y + 2, w, h - 4 };
        bool hot = ui_hot(b);
        if (i == sel) rrect(b, 6, T.ghost_active);
        else if (hot) rrect(b, 6, T.ghost_hover);
        text_center(i == sel ? F_MED : F_REG, 12, labels[i], b, i == sel || hot ? T.fg_primary : T.fg_secondary);
        if (tips) ui_tooltip(b, tips[i]);
        if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
        if (ui_clicked(b)) hit = i;
    }
    return hit;
}

static void section(Form *f, const char *label, const char *right)
{
    f->y += 4;
    float y0 = f->y;
    f_label(f, label);
    if (f->draw && right) text_line(F_MONO, 10, right, f->x + f->w - text_w(F_MONO, 10, right), y0, 15, T.fg_secondary);
}

/* ------------------------------------------------------------------ request */
static void parse_voices(GenReq *g)
{
    g->nvoices = 0;
    char tmp[1024]; str_copy(tmp, sizeof tmp, P.voices.buf);
    for (char *s = strtok(tmp, ", ;"); s && g->nvoices < 3; s = strtok(nullptr, ", ;"))
        if (*s) str_copy(g->voices[g->nvoices++], sizeof g->voices[0], s);
}

static void build(GenReq *g)
{
    if (P.kind == 0) {
        *g = gi;
        g->mode = GEN_IMAGE;
        str_copy(g->model, sizeof g->model, img_m()->id);
        str_copy(g->aspect, sizeof g->aspect, P.img_aspect ? IMG_ASPECTS[P.img_aspect] : "");
        str_copy(g->resolution, sizeof g->resolution, IMG_RES[P.img_res]);
        str_copy(g->quality, sizeof g->quality, img_m()->quality ? QUALITY_ID[P.quality] : "");
        g->n = P.count;
        g->first[0] = g->last[0] = g->video[0] = 0; g->nkf = g->nvoices = 0;
    } else {
        *g = gv;
        g->mode = P.vmode == 0 ? GEN_VIDEO : P.vmode == 1 ? GEN_VIDEO_EDIT : GEN_VIDEO_EXTEND;
        str_copy(g->model, sizeof g->model, vid_m()->id);
        g->n = P.takes; g->audio = P.audio;
        if (P.vmode == 0) {
            g->video[0] = 0;
            g->duration = P.duration;
            str_copy(g->aspect, sizeof g->aspect, VID_ASPECTS[P.vid_aspect]);
            str_copy(g->resolution, sizeof g->resolution, VID_RES[P.vid_res]);
            const GenModel *m = vid_m();
            if (!m->max_refs) g->nrefs = 0;
            if (!m->last_frame) g->last[0] = 0;
            if (!m->keyframes) g->nkf = 0;
            if (m->voices) parse_voices(g); else g->nvoices = 0;
        } else {
            g->nrefs = g->nkf = g->nvoices = 0; g->first[0] = g->last[0] = 0;
            g->aspect[0] = g->resolution[0] = 0;
            g->duration = P.vmode == 2 ? P.ext_dur : 0;
            g->n = 1;
        }
        g->quality[0] = 0;
    }
    str_copy(g->prompt, sizeof g->prompt, P.prompt.buf);
}

/* ------------------------------------------------------------------ reuse a result's sidecar */
static char sidecar_for[PATH_MAX];   /* the selected result that has a <file>.json */

static bool sidecar_reuse(const char *media)
{
    char p[PATH_MAX + 8]; snprintf(p, sizeof p, "%s.json", media);
    FILE *f = fopen(p, "rb"); if (!f) return false;
    static char buf[65536]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    char *gen = json_get(buf, "generator");
    bool ours = gen && strstr(gen, "grok-imagine");
    free(gen);
    if (!ours) return false;
    char *mode = json_get(buf, "mode"), *model = json_get(buf, "model"), *prompt = json_get(buf, "prompt");
    char *aspect = json_get(buf, "aspect_ratio"), *res = json_get(buf, "resolution"), *q = json_get(buf, "quality");
    char *nn = json_get(buf, "n"), *dur = json_get(buf, "duration"), *audio = json_get(buf, "audio");
    ta_set(&P.prompt, prompt ? prompt : "");
    GenReq *g;
    if (mode && !strcmp(mode, "image")) {
        P.kind = 0; g = &gi;
        for (int i = 0; i < 2; i++) if (model && !strcmp(model, GEN_IMAGE_MODELS[i].id)) P.img_model = i;
        P.img_aspect = 0;
        for (int i = 0; i < N_IMG_ASPECTS; i++) if (aspect && !strcmp(aspect, IMG_ASPECTS[i])) P.img_aspect = i;
        P.img_res = res && !strcmp(res, "2k");
        P.quality = q && !strcmp(q, "low") ? 1 : q && !strcmp(q, "medium") ? 2 : 0;
        if (nn) P.count = atoi(nn) < 1 ? 1 : atoi(nn) > 10 ? 10 : atoi(nn);
    } else {
        P.kind = 1; g = &gv;
        P.vmode = mode && !strcmp(mode, "video-edit") ? 1 : mode && !strcmp(mode, "video-extend") ? 2 : 0;
        for (int i = 0; i < 3; i++) if (model && !strcmp(model, GEN_VIDEO_MODELS[i].id) && !P.vmode) P.vid_model = i;
        for (int i = 0; i < N_VID_ASPECTS; i++) if (aspect && !strcmp(aspect, VID_ASPECTS[i])) P.vid_aspect = i;
        for (int i = 0; i < 3; i++) if (res && !strcmp(res, VID_RES[i])) P.vid_res = i;
        if (dur) { if (P.vmode == 2) P.ext_dur = atoi(dur); else P.duration = atoi(dur); }
        if (audio) P.audio = strcmp(audio, "false") != 0;
    }
    g->nrefs = 0;
    for (int i = 0; i < GEN_MAX_REFS; i++) {
        char k[32]; snprintf(k, sizeof k, "references.%d", i);
        char *r = json_get(buf, k); if (!r) break;
        if (file_exists(r)) str_copy(g->refs[g->nrefs++], PATH_MAX, r);
        free(r);
    }
    if (g == &gv) {
        char *fi = json_get(buf, "first_frame"), *la = json_get(buf, "last_frame"), *sv = json_get(buf, "source_video");
        str_copy(gv.first, sizeof gv.first, fi && file_exists(fi) ? fi : "");
        str_copy(gv.last, sizeof gv.last, la && file_exists(la) ? la : "");
        str_copy(gv.video, sizeof gv.video, sv && file_exists(sv) ? sv : "");
        free(fi); free(la); free(sv);
        gv.nkf = 0;
        for (int i = 0; i < 4; i++) {
            char k[48]; snprintf(k, sizeof k, "keyframes.%d.path", i);
            char *kp = json_get(buf, k); if (!kp) break;
            snprintf(k, sizeof k, "keyframes.%d.t", i);
            char *kt = json_get(buf, k);
            if (file_exists(kp)) { str_copy(gv.kf[gv.nkf], PATH_MAX, kp); gv.kf_t[gv.nkf] = kt ? atof(kt) : 1; gv.nkf++; }
            free(kp); free(kt);
        }
        char v[128] = "";
        for (int i = 0; i < 3; i++) {
            char k[32]; snprintf(k, sizeof k, "voices.%d", i);
            char *vo = json_get(buf, k); if (!vo) break;
            snprintf(v + strlen(v), sizeof v - strlen(v), "%s%s", i ? ", " : "", vo);
            free(vo);
        }
        tf_set(&P.voices, v);
    }
    free(mode); free(model); free(prompt); free(aspect); free(res); free(q); free(nn); free(dur); free(audio);
    return true;
}

/* ------------------------------------------------------------------ panel */
static void content(Form *f, bool have_key)
{
    drop_refs = drop_first = drop_last = drop_kf = drop_src = (Rectangle){ 0 };
    if (!have_key) {
        Rectangle r = { f->x, f->y, f->w, 82 };
        if (f->draw) {
            rrect_border(r, 8, with_alpha(T.red500, .4f), T.surface_l1);
            icon(ICON_TRIANGLE_ALERT, 16, r.x + 10, r.y + 10, T.red400);
            text_line(F_MED, 12, "No xAI API key yet", r.x + 34, r.y + 8, 20, T.fg_primary);
            text_line(F_REG, 10, "Settings → xAI API key, or set XAI_API_KEY", r.x + 34, r.y + 26, 14, T.fg_secondary);
            if (btn_outline((Rectangle){ r.x + 34, r.y + 46, 132, 26 }, ICON_NONE, "Add API key…", false, false)) key_dialog_open();
        }
        f->y += 82 + 10;
    }
    if (sidecar_for[0]) {
        Rectangle r = { f->x, f->y, f->w, 28 };
        if (btn_outline(r, ICON_HISTORY, "Reuse prompt & settings of the selected result", false, false)) {
            if (sidecar_reuse(sidecar_for)) app_notice(false, "Loaded the prompt and settings of %s.", path_base(sidecar_for));
        }
        static char tip[PATH_MAX + 96]; snprintf(tip, sizeof tip, "%s: its prompt, model and parameters are stored next to it (.json)", path_base(sidecar_for));
        ui_tooltip(r, tip);
        f->y += 28 + 10;
    }
    static const char *kinds[] = { "Image", "Video" };
    static const char *kind_tips[] = { "Text → image, or edit / combine up to 5 images", "Text / image → video, references, first / last / key frames, edit and extend" };
    int k = segmented(f, kinds, 2, P.kind, kind_tips, 32);
    if (k >= 0) P.kind = k;

    if (P.kind == 1) {
        static const char *vm[] = { "Generate", "Edit video", "Extend video" };
        static const char *vmt[] = { "Text, start / end frame, references, keyframes, voices → a new clip",
                                     "Change an existing clip with a prompt (grok-imagine-video; source up to 8.7 s, keeps its length, aspect and resolution up to 720p)",
                                     "Continue a clip from its last frame by 2-10 s (grok-imagine-video; source 2-15 s); the result is the original plus the extension" };
        int v = segmented(f, vm, 3, P.vmode, vmt, 28);
        if (v >= 0) P.vmode = v;
    }
    /* model */
    section(f, "Model", nullptr);
    if (P.kind == 0) {
        const char *labels[2] = { GEN_IMAGE_MODELS[0].label, GEN_IMAGE_MODELS[1].label };
        const char *tips[2] = { GEN_IMAGE_MODELS[0].tip, GEN_IMAGE_MODELS[1].tip };
        int m = f_chips_ex(f, labels, 2, P.img_model, tips, 0);
        if (m >= 0) P.img_model = m;
    } else if (P.vmode == 0) {
        const char *labels[3] = { GEN_VIDEO_MODELS[0].label, GEN_VIDEO_MODELS[1].label, GEN_VIDEO_MODELS[2].label };
        const char *tips[3] = { GEN_VIDEO_MODELS[0].tip, GEN_VIDEO_MODELS[1].tip, GEN_VIDEO_MODELS[2].tip };
        int m = f_chips_ex(f, labels, 3, P.vid_model, tips, 0);
        if (m >= 0) P.vid_model = m;
    } else {
        f_note(f, "Video 1.0 (grok-imagine-video): the only model that edits and extends clips.", T.fg_secondary);
    }
    /* prompt */
    section(f, "Prompt", TextFormat("%zu", strlen(P.prompt.buf)));
    {
        Rectangle box = { f->x, f->y, f->w, 112 };
        if (f->draw) {
            bool foc = ui.focus == &P.prompt.proxy;
            rrect_border(box, 8, foc ? T.fg_secondary : T.border_l1, T.surface_base);
            const char *ph = P.kind == 0 ? (gi.nrefs ? "Describe the edit — refer to the images as <IMAGE_0>, <IMAGE_1>…" : "Describe the image")
                           : P.vmode == 1 ? "Describe the change, and what must stay the same"
                           : P.vmode == 2 ? "What happens next"
                           : "Describe the shot: subject, motion, camera, lighting, sound";
            P.prompt_r = box;
            if (ui_text_area(&P.prompt, (Rectangle){ box.x + 10, box.y + 8, box.width - 20, box.height - 16 }, F_REG, 12, 17, ph)) {
                GenReq *g = malloc(sizeof *g); build(g); gen_submit(g); free(g);
            }
            reclip();
        }
        f->y += box.height + 4;
        f_note(f, "Enter: new line · Ctrl+Enter: generate", with_alpha(T.fg_secondary, .8f));
    }

    if (P.kind == 0) {
        const GenModel *m = img_m();
        if (gi.nrefs > m->max_refs) {
            app_notice(false, "%s takes %d source image(s); kept the first.", m->label, m->max_refs);
            while (gi.nrefs > m->max_refs) del_ref(&gi, gi.nrefs - 1);
        }
        section(f, gi.nrefs == 0 ? "Source images (optional)" : gi.nrefs == 1 ? "Source image · edit" : "Source images · combine", TextFormat("%d/%d", gi.nrefs, m->max_refs));
        refs_grid(f, &gi, m->max_refs, false);
        section(f, "Aspect ratio", gi.nrefs ? "auto = first image" : nullptr);
        unsigned dis = m->wide ? 0 : (1u << 14 | 1u << 15);
        if (!m->wide && P.img_aspect >= 14) P.img_aspect = 0;
        static const char *atips[N_IMG_ASPECTS];
        for (int i = 0; i < N_IMG_ASPECTS; i++) atips[i] = (dis >> i & 1) ? "21:9 and 5:2 need Image 2.0" : i == 0 ? "The model picks (edits: follows the first image)" : nullptr;
        int a = f_chips_ex(f, IMG_ASPECTS, N_IMG_ASPECTS, P.img_aspect, atips, dis);
        if (a >= 0) P.img_aspect = a;
        section(f, "Resolution", nullptr);
        static const char *rtips[] = { "1k (default)", "2k" };
        int r = f_chips_ex(f, IMG_RES, 2, P.img_res, rtips, 0);
        if (r >= 0) P.img_res = r;
        section(f, "Quality", nullptr);
        static const char *qt[] = { "Auto: low for generation, medium for edits", "Low: cheapest", "Medium: finer detail, costs more" };
        static const char *qdis[] = { "Quality is an Image 2.0 setting", "Quality is an Image 2.0 setting", "Quality is an Image 2.0 setting" };
        int q = f_chips_ex(f, QUALITY, 3, m->quality ? P.quality : 0, m->quality ? qt : qdis, m->quality ? 0 : 6);
        if (q >= 0) P.quality = q;
        section(f, "Images", nullptr);
        P.count = slider(f, &P.count, P.count, 1, 10, 10, "", "Images per request (1-10), billed per image");
        return;
    }
    if (P.vmode != 0) {   /* edit / extend: the source clip */
        section(f, P.vmode == 1 ? "Clip to edit" : "Clip to extend", nullptr);
        Rectangle r = { f->x, f->y, f->w, 120 };
        drop_src = r;
        if (f->draw) {
            int c = tile(r, gv.video, gv.video[0] ? path_base(gv.video) : "Select a video on the canvas, or drop one from the shelf", false,
                         P.vmode == 1 ? "Up to 8.7 s; MP4 is sent as is, other formats are converted first" : "2 to 15 s; MP4 is sent as is, other formats are converted first");
            if (c == 2) gv.video[0] = 0;
            if (c == 1) {
                char one[1][PATH_MAX];
                if (sel_paths(one, 1, KIND_VIDEO)) str_copy(gv.video, sizeof gv.video, one[0]);
                else app_notice(false, "Select a video on the canvas, or drag one here from the media shelf.");
            }
        }
        f->y += r.height + 8;
        if (gv.video[0]) {
            double d = 0;
            for (int i = 0; i < nodes.count; i++) if (!strcmp(nodes.items[i].path, gv.video)) d = nodes.items[i].duration;
            if (d > 0) {
                bool bad = P.vmode == 1 ? d > 8.75 : (d < 1.95 || d > 15.05);
                f_note(f, TextFormat("%.1f s%s", d, bad ? (P.vmode == 1 ? " — too long: Edit takes up to 8.7 s" : " — Extend takes 2 to 15 s") : ""), bad ? T.red400 : T.fg_secondary);
            }
        }
        if (P.vmode == 2) {
            section(f, "Add", nullptr);
            P.ext_dur = slider(f, &P.ext_dur, P.ext_dur, 2, 10, 10, " s", "Length of the extension only (2-10 s); the result is the original plus this");
        } else f_note(f, "The result keeps the clip's length and aspect, at up to 720p.", T.fg_secondary);
        return;
    }
    /* video generate */
    const GenModel *m = vid_m();
    section(f, "Frames", nullptr);
    {
        float w = (f->w - 8) / 2, h = 86;
        Rectangle a = { f->x, f->y, w, h }, b = { f->x + w + 8, f->y, w, h };
        drop_first = a; drop_last = b;
        if (f->draw) {
            frame_slot(a, gv.first, "Start frame", false,
                       "Pinned first frame (image-to-video): the clip starts on it and keeps its aspect ratio. A video gives its last frame.", false);
            if (!m->last_frame && gv.last[0]) gv.last[0] = 0;
            frame_slot(b, gv.last, "End frame", !m->last_frame,
                       m->last_frame ? "Pinned last frame: the clip lands on it. Start + end = interpolate; the same image twice = loop. A video gives its first frame."
                                     : "End frame is supported only by Video 1.5 (grok-imagine-video-1.5)", true);
        }
        f->y += h + 8;
    }
    /* keyframes */
    section(f, "Keyframes", m->keyframes ? TextFormat("%d/4", gv.nkf) : "Video 1.5");
    if (!m->keyframes) {
        f_note(f, "Mid-video keyframes (up to 4, pinned at a time) need Video 1.5.", with_alpha(T.fg_secondary, .7f));
    } else {
        const float S = 58, G = 6;
        Rectangle area = { f->x, f->y, f->w, S };
        drop_kf = area;
        if (f->draw) {
            for (int i = 0; i <= gv.nkf && i < 4; i++) {
                Rectangle r = { f->x + i * (S + G), f->y, S, S };
                if (i < gv.nkf) {
                    if (tile(r, gv.kf[i], TextFormat("K%d", i + 1), false, "Pinned at the time set below") == 2) {
                        for (int k2 = i; k2 < gv.nkf - 1; k2++) { memcpy(gv.kf[k2], gv.kf[k2 + 1], PATH_MAX); gv.kf_t[k2] = gv.kf_t[k2 + 1]; }
                        gv.nkf--; break;
                    }
                } else if (tile(r, nullptr, nullptr, false, "Add the selected canvas image as a keyframe — or drag one here from the shelf") == 1) {
                    char one[1][PATH_MAX];
                    if (sel_paths(one, 1, -1)) { str_copy(gv.kf[gv.nkf], PATH_MAX, one[0]); gv.kf_t[gv.nkf] = P.duration * (gv.nkf + 1) / 5.0; gv.nkf++; }
                    else app_notice(false, "Select an image on the canvas first, or drag one here from the media shelf.");
                }
            }
        }
        f->y += S + 8;
        for (int i = 0; i < gv.nkf; i++) {   /* time of each keyframe on the 1/3 s grid, strictly inside the clip */
            int steps = P.duration * 3;
            int v = (int)lround(gv.kf_t[i] * 3);
            if (v < 1) v = 1;
            if (v > steps - 1) v = steps - 1;
            if (f->draw) text_line(F_MONO, 10, TextFormat("K%d  %.2f s", i + 1, v / 3.0), f->x, f->y, 14, T.fg_secondary);
            f->y += 14;
            v = slider(f, &gv.kf_t[i], v, 0, steps, steps - 1, "", "Where this keyframe sits (1/3-second steps, strictly inside the clip)");
            if (v < 1) v = 1;
            gv.kf_t[i] = v / 3.0;
        }
    }
    /* references */
    section(f, "Reference images", m->max_refs ? TextFormat("%d/%d", gv.nrefs, m->max_refs) : nullptr);
    if (!m->max_refs) f_note(f, "1.5 Lite takes no reference images (use Video 1.5 or 1.0).", with_alpha(T.fg_secondary, .7f));
    else {
        refs_grid(f, &gv, m->max_refs, true);
        if (gv.nrefs) f_note(f, "Characters, products, places — not a fixed first frame. Name them <IMAGE_n> in the prompt.", T.fg_secondary);
    }
    /* voices */
    section(f, "Voices", m->voices ? "up to 3" : "Video 1.5");
    if (!m->voices) f_note(f, "Preset voices (lip-synced speech, <AUDIO_0>…) need Video 1.5.", with_alpha(T.fg_secondary, .7f));
    else {
        static const char *vc[] = { "eve", "ara", "leo" };
        static const char *vct[] = { "Preset voice eve", "Preset voice ara", "Preset voice leo" };
        GenReq tmp; parse_voices(&tmp);
        int sel = -1;
        for (int i = 0; i < 3; i++) for (int k2 = 0; k2 < tmp.nvoices; k2++) if (!strcasecmp(tmp.voices[k2], vc[i])) sel = sel < 0 ? i : sel;
        float y0 = f->y;
        int c = f_chips_ex(f, vc, 3, -1, vct, 0);
        if (f->draw) for (int i = 0; i < 3; i++) {   /* mark the voices in the field */
            bool on = false;
            for (int k2 = 0; k2 < tmp.nvoices; k2++) on |= !strcasecmp(tmp.voices[k2], vc[i]);
            if (on) { float x = f->x; for (int q = 0; q < i; q++) x += text_w(F_REG, 10, vc[q]) + 14 + 4; rrect_lines((Rectangle){ x, y0, text_w(F_REG, 10, vc[i]) + 14, 21 }, 6, 1.5f, T.accent); }
        }
        if (c >= 0) {
            bool on = false; int at = -1;
            for (int k2 = 0; k2 < tmp.nvoices; k2++) if (!strcasecmp(tmp.voices[k2], vc[c])) { on = true; at = k2; }
            char out[256] = "";
            for (int k2 = 0; k2 < tmp.nvoices; k2++) if (k2 != at) snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", out[0] ? ", " : "", tmp.voices[k2]);
            if (!on && tmp.nvoices < 3) snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", out[0] ? ", " : "", vc[c]);
            tf_set(&P.voices, out);
        }
        (void)sel;
        float vy = f->y;
        f_input(f, &P.voices, nullptr, 0, "Voice ids, comma separated (the same voices as xAI text-to-speech); refer to them as <AUDIO_0>, <AUDIO_1>… in the prompt");
        if (f->draw && !P.voices.buf[0] && ui.focus != &P.voices)
            text_line(F_REG, 12, "Pick above, or type voice ids (eve, ara, leo…)", f->x + 9, vy, 30, with_alpha(T.fg_secondary, .6f));
        if (f->draw) reclip();
    }
    /* duration */
    int allowed = gv.nrefs && m->ref_max_dur ? m->ref_max_dur : 15;
    section(f, "Duration", nullptr);
    P.duration = slider(f, &P.duration, P.duration, 1, 15, allowed, " s",
                        allowed < 15 ? "1-15 s; with reference images Video 1.0 makes up to 10 s" : "1-15 s, billed per second");
    /* aspect */
    section(f, "Aspect ratio", gv.first[0] ? "follows the start frame" : nullptr);
    {
        unsigned dis = gv.first[0] ? 0x1FFu : 0;
        static const char *tips[N_VID_ASPECTS];
        for (int i = 0; i < N_VID_ASPECTS; i++) tips[i] = gv.first[0] ? "With a start frame the video keeps that image's aspect ratio" : nullptr;
        int a = f_chips_ex(f, VID_ASPECTS, N_VID_ASPECTS, P.vid_aspect, tips, dis);
        if (a >= 0) P.vid_aspect = a;
    }
    /* resolution */
    section(f, "Resolution", nullptr);
    {
        bool r2v = gv.nrefs || gv.last[0] || gv.nkf || (m->voices && P.voices.buf[0]);
        bool no1080 = !m->p1080 || r2v;
        if (no1080 && P.vid_res == 2) P.vid_res = 1;
        static const char *tips[3];
        tips[0] = "480p: fastest, cheapest";
        tips[1] = "720p";
        tips[2] = !m->p1080 ? "Video 1.0 goes up to 720p" : r2v ? "References, voices and pinned end / key frames go up to 720p" : "1080p (native on Video 1.5, upscaled on Lite)";
        int r = f_chips_ex(f, VID_RES, 3, P.vid_res, tips, no1080 ? 4u : 0);
        if (r >= 0) P.vid_res = r;
    }
    {
        Rectangle cr = { f->x, f->y, f->w, 22 };
        if (f->draw) { checkbox(cr, "Audio (generated sound / speech)", &P.audio, false); ui_tooltip(cr, "Off sends generate_audio: false for a silent clip"); }
        f->y += 22 + 6;
    }
    section(f, "Takes", nullptr);
    P.takes = slider(f, &P.takes, P.takes, 1, 4, 4, "", "Separate requests with the same settings (each one is billed)");
}

void gen_panel_draw(void)
{
    init_once();
    sidecar_for[0] = 0;
    if (!app.gen_open || app.start_open || app.gallery_open) return;
    if (selected_count() == 1)
        for (int i = 0; i < nodes.count; i++)
            if (nodes.items[i].selected) {
                char p[PATH_MAX + 8]; snprintf(p, sizeof p, "%s.json", nodes.items[i].path);
                if (file_exists(p)) str_copy(sidecar_for, sizeof sidecar_for, nodes.items[i].path);
            }
    Rectangle pr = panel_rect();
    const float HH = ui_f(52), FH = ui_f(76);
    Rectangle head = { pr.x, 0, pr.width, HH }, foot = { pr.x, pr.height - FH, pr.width, FH };
    content_clip = (Rectangle){ pr.x, HH, pr.width, pr.height - HH - FH };
    ui.cur_layer = L_HUD;
    ui_region(pr, L_HUD);
    ui_region(head, L_MENU);
    ui_region(foot, L_MENU);
    DrawRectangleRec(pr, T.surface_inset);
    DrawRectangle((int)pr.x, 0, 1, (int)pr.height, T.border_l1);

    char key[600]; bool have_key = imagine_key(key, sizeof key) != 0;
    explicit_bzero(key, sizeof key);

    /* scroll (the prompt box scrolls itself) */
    if (CheckCollisionPointRec(ui.mouse, content_clip) && ui.hover_layer == L_HUD && ui.wheel != 0 && !CheckCollisionPointRec(ui.mouse, P.prompt_r))
        P.scroll -= ui.wheel * ui_f(48);
    float maxs = fmaxf(0, P.content_h - content_clip.height);
    P.scroll = fminf(fmaxf(P.scroll, 0), maxs);
    reclip();
    Form f = { pr.x + ui_f(16), content_clip.y + ui_f(12) - P.scroll, pr.width - ui_f(32), true };
    content(&f, have_key);
    EndScissorMode();
    P.content_h = f.y + P.scroll - content_clip.y + ui_f(12);
    if (P.content_h > content_clip.height) {
        float th = fmaxf(ui_f(24), content_clip.height * content_clip.height / P.content_h);
        float ty = content_clip.y + (content_clip.height - th) * (P.scroll / fmaxf(1, maxs));
        rrect((Rectangle){ pr.x + pr.width - 5, ty, 3, th }, 1.5f, with_alpha(T.fg_secondary, .3f));
    }

    /* header */
    ui.cur_layer = L_MENU;
    DrawRectangleRec(head, T.surface_inset);
    DrawRectangle((int)pr.x, (int)HH - 1, (int)pr.width, 1, T.border_l1);
    DrawRectangle((int)pr.x, 0, 1, (int)pr.height, T.border_l1);
    icon(ICON_SPARKLES, 16, pr.x + ui_f(16), ui_f(18), T.fg_primary);
    text_line(F_MED, 14, "Generate", pr.x + ui_f(40), ui_f(8), ui_f(20), T.fg_primary);
    text_line(F_REG, 10, "Grok Imagine · xAI API", pr.x + ui_f(40), ui_f(27), ui_f(14), T.fg_secondary);
    if (btn_ghost_icon((Rectangle){ pr.x + pr.width - ui_f(16 + 28), ui_f(12), ui_f(28), ui_f(28) }, ICON_X, 14, "Close (I)", false, false)) gen_toggle();
    if (btn_ghost_icon((Rectangle){ pr.x + pr.width - ui_f(16 + 28 + 30), ui_f(12), ui_f(28), ui_f(28) }, ICON_SETTINGS, 14,
                       have_key ? "xAI API key (set)" : "xAI API key (not set)", false, false)) key_dialog_open();

    /* footer: what will be sent + Generate */
    DrawRectangleRec(foot, T.surface_inset);
    DrawRectangle((int)pr.x, (int)foot.y, (int)pr.width, 1, T.border_l1);
    DrawRectangle((int)pr.x, (int)foot.y, 1, (int)FH, T.border_l1);
    static GenReq g; build(&g);
    char why[256];
    bool valid = gen_validate(&g, why, sizeof why);
    char sum[256];
    if (g.mode == GEN_IMAGE) snprintf(sum, sizeof sum, "%d image%s · %s · %s", g.n, g.n == 1 ? "" : "s", g.nrefs ? (g.nrefs == 1 ? "edit" : "combine") : "text → image", g.resolution);
    else if (g.mode == GEN_VIDEO)
        snprintf(sum, sizeof sum, "%d s · %s · %s%s%s", g.duration, g.resolution,
                 g.nrefs || g.nvoices || g.last[0] || g.nkf ? "reference-to-video" : g.first[0] ? "image-to-video" : "text-to-video",
                 g.n > 1 ? TextFormat(" · %d takes", g.n) : "", g.audio ? "" : " · silent");
    else if (g.mode == GEN_VIDEO_EDIT) snprintf(sum, sizeof sum, "edit clip · keeps length / aspect");
    else snprintf(sum, sizeof sum, "extend clip by %d s", g.duration);
    text_trunc(F_REG, 10, valid ? sum : why, pr.x + ui_f(16), foot.y + ui_f(8), ui_f(16), pr.width - ui_f(32), valid ? T.fg_secondary : T.red400);
    if (valid) ui_tooltip((Rectangle){ pr.x + ui_f(16), foot.y + ui_f(8), pr.width - ui_f(32), ui_f(16) }, TextFormat("POST /v1/%s · model %s", gen_endpoint(&g), g.model));
    Rectangle gb = { pr.x + ui_f(16), foot.y + ui_f(30), pr.width - ui_f(32), ui_f(32) };
    bool can = valid && app.project_dir[0];
    if (btn_primary(gb, "Generate", !can)) {
        if (gen_submit(&g) > 0)
            app_notice(false, "Queued %s — results go into the project folder and onto the shelf (tag “grok”).",
                       g.mode == GEN_IMAGE ? "the image request" : "the video request (videos take a few minutes)");
    }
    ui_tooltip(gb, !app.project_dir[0] ? "Open a project first" : valid ? "Ctrl+Enter in the prompt" : why);
}

/* ------------------------------------------------------------------ API key dialog */
static bool kd_open; static TextField kd_tf; static int kd_focus;

void key_dialog_open(void) { kd_open = true; tf_set(&kd_tf, ""); kd_focus = 2; app.settings_open = false; }
bool key_dialog_is_open(void) { return kd_open; }

static void kd_close(void) { kd_open = false; explicit_bzero(kd_tf.buf, sizeof kd_tf.buf); kd_tf.cursor = kd_tf.anchor = 0; if (ui.focus == &kd_tf) ui.focus = nullptr; }

void key_dialog_draw(void)
{
    if (!kd_open) return;
    ui.cur_layer = L_MODAL;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    Rectangle full = { 0, 0, sw, sh };
    ui_region(full, L_MODAL);
    DrawRectangleRec(full, with_alpha(BLACK, .45f));
    float w = 460, h = 250;
    Rectangle r = { roundf((sw - w) / 2), roundf((sh - h) / 2), w, h };
    shadow_lg(r, 12);
    rrect_border(r, 12, T.border_l1, T.surface_inset);
    float x = r.x + 20, y = r.y + 18, iw = w - 40;
    icon(ICON_SPARKLES, 16, x, y + 2, T.fg_primary);
    text_line(F_MED, 14, "xAI API key", x + 24, y, 20, T.fg_primary);
    y += 30;
    char cur[600]; int src = imagine_key(cur, sizeof cur);
    char tail[8] = "";
    if (src && strlen(cur) > 8) snprintf(tail, sizeof tail, "%s", cur + strlen(cur) - 4);
    explicit_bzero(cur, sizeof cur);
    char kp[PATH_MAX]; snprintf(kp, sizeof kp, "%s/xai_key", config_dir());
    const char *home = getenv("HOME");
    char shown[PATH_MAX];
    if (home && !strncmp(kp, home, strlen(home))) snprintf(shown, sizeof shown, "~%s", kp + strlen(home)); else str_copy(shown, sizeof shown, kp);
    const char *status = src == 1 ? TextFormat("In use: XAI_API_KEY from the environment (…%s). It overrides a saved key.", tail)
                       : src == 2 ? TextFormat("Saved in %s (…%s), readable only by you.", shown, tail)
                       : "No key yet. Create one at console.x.ai → API keys.";
    float th = text_wrap(F_REG, 12, status, x, y, iw, 17, src ? T.fg_secondary : T.red400, true);
    y += th + 12;
    Rectangle fr = { x, y, iw, 34 };
    if (kd_focus > 0 && !ui.ldown) { ui.focus = &kd_tf; kd_focus--; }
    rrect_border(fr, 8, ui.focus == &kd_tf ? T.fg_secondary : T.border_l1, T.surface_base);
    ui.mask_next = true;
    bool enter = ui_text_field(&kd_tf, (Rectangle){ fr.x + 10, fr.y + 2, fr.width - 20, 30 }, F_MONO, 12, src ? "Paste a new key to replace it" : "Paste your key (xai-…)", false);
    y += 34 + 8;
    th = text_wrap(F_REG, 10, TextFormat("Stored with mode 600 in %s. It is only sent to api.x.ai, in a private curl config file — never on a command line or in the job log.", shown),
                   x, y, iw, 14, T.fg_secondary, true);
    y += th + 6;
    text_wrap(F_REG, 10, "Or set XAI_API_KEY in the environment before starting the app; it takes priority over the saved key.", x, y, iw, 14, T.fg_secondary, true);
    y = r.y + h - 20 - 30;
    bool valid = strlen(kd_tf.buf) >= 8;
    Rectangle save = { r.x + w - 20 - 96, y, 96, 30 }, cancel = { save.x - 8 - 84, y, 84, 30 };
    if (btn_primary(save, "Save key", !valid) || (enter && valid)) {
        if (imagine_key_save(kd_tf.buf)) { kd_close(); app_notice(false, "xAI API key saved (%s, mode 600).", shown); return; }
        app_notice(true, "That doesn't look like an API key (no spaces or quotes), or %s isn't writable.", shown);
    }
    if (btn_outline(cancel, ICON_NONE, "Cancel", false, false) || (key_pressed(KEY_ESCAPE) && ui.focus != &kd_tf)) { kd_close(); return; }
    if (key_pressed(KEY_ESCAPE)) { kd_close(); return; }
    if (file_exists(kp)) {
        Rectangle rm = { x, y, 150, 30 };
        if (btn_danger(rm, "Remove saved key", false)) {
            if (imagine_key_remove()) app_notice(false, "Removed the saved xAI API key.");
            kd_close(); return;
        }
    }
    if (ui.lpress && !CheckCollisionPointRec(ui.mouse, r)) kd_close();
}
