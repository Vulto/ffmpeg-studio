/* HUD (settings button, show-terminal button, bottom toolbar, notices, empty state),
 * context menus, node mini toolbar and the preset option popovers. */
#include "app.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ selection helpers */
typedef struct { int img[MAX_JOB_INPUTS], vid[MAX_JOB_INPUTS], aud[MAX_JOB_INPUTS], nimg, nvid, naud, total; } Sel;

static Sel sel_info(void)
{
    Sel s = { 0 };
    s.nimg = sorted_selection(s.img, MAX_JOB_INPUTS, KIND_IMAGE);
    s.nvid = sorted_selection(s.vid, MAX_JOB_INPUTS, KIND_VIDEO);
    s.naud = sorted_selection(s.aud, MAX_JOB_INPUTS, KIND_AUDIO);
    s.total = selected_count();
    return s;
}

static void submit_kind(JobKind kind, const char *label, const int *ids, int n)
{
    if (n <= 0) return;
    Job *j = job_new(kind, label);
    for (int i = 0; i < n; i++) { Node *nd = node_by_id(ids[i]); if (nd) job_add_input_node(j, nd); }
    terminal_writeln("");
    job_submit(j);
}

static const char *preset_label(JobKind k)
{
    switch (k) {
    case JOB_UPSCALE: return "Resizing";
    case JOB_MAKE_VIDEO: return "Making video";
    case JOB_EXTRACT: return "Extracting frames";
    case JOB_INTERPOLATE: return "Interpolating";
    case JOB_JOIN: return "Joining";
    case JOB_BOOMERANG: return "Boomerang";
    case JOB_FADE: return "Fading";
    case JOB_LAST_FRAME: return "Saving last frame";
    case JOB_ASPECT: return "Cropping";
    case JOB_IMG2C: return "Exporting C header";
    case JOB_VECTORIZE: return "Vectorizing";
    case JOB_CONVERT: return "Converting";
    case JOB_EXTRACT_AUDIO: return "Extracting audio";
    case JOB_AUDIO_CUT: return "Cutting audio";
    case JOB_VOLUME: return "Changing volume";
    case JOB_ADD_AUDIO: return "Adding audio";
    case JOB_EDIT: return "Editing";
    default: return "Running";
    }
}

static void run_on_selection(JobKind k)
{
    Sel s = sel_info();
    if (k == JOB_AUDIO_CUT || k == JOB_VOLUME) { submit_kind(k, preset_label(k), s.aud, s.naud); return; }
    if (k == JOB_EXTRACT_AUDIO) { submit_kind(k, preset_label(k), s.vid, s.nvid); return; }
    if (k == JOB_ADD_AUDIO) { if (s.nvid && s.naud) { int ids[2] = { s.vid[0], s.aud[0] }; submit_kind(k, preset_label(k), ids, 2); } return; }
    bool video = k == JOB_EXTRACT || k == JOB_INTERPOLATE || k == JOB_JOIN || k == JOB_BOOMERANG || k == JOB_FADE || k == JOB_LAST_FRAME;
    if (k == JOB_ASPECT) {
        int ids[MAX_JOB_INPUTS], n = sorted_selection(ids, MAX_JOB_INPUTS, -1);
        submit_kind(k, preset_label(k), ids, n);
        return;
    }
    if (video) submit_kind(k, preset_label(k), s.vid, s.nvid);
    else submit_kind(k, preset_label(k), s.img, s.nimg);
}

void run_preset_simple(JobKind kind) { run_on_selection(kind); }

/* audio clips: join in wire order (canvas order when unwired), once, into joined_audio.m4a */
static void join_audio_selection(void)
{
    Sel s = sel_info();
    if (s.naud < 2) return;
    if (selection_has_wires()) wired_order(s.aud, s.naud);
    Job *j = job_new(JOB_JOIN, "Joining audio");
    j->opt.jn_order = 2; j->opt.jn_loop = 1; j->opt.jn_name[0] = 0;
    for (int i = 0; i < s.naud; i++) { Node *nd = node_by_id(s.aud[i]); if (nd) job_add_input_node(j, nd); }
    job_submit(j);
}

/* Desktop integration, optional: the file manager / default app through xdg-open when the desktop
 * has it; otherwise the path goes to the clipboard so nothing depends on it. */
void desktop_open(const char *path)
{
    if (path_has_exe("xdg-open")) {
        char *argv[] = { "xdg-open", (char *)path, nullptr };
        spawn_detached(argv);
        return;
    }
    SetClipboardText(path);
    app_notice(false, "Path copied to the clipboard: %s", path);
}

void open_folder(const char *dir)
{
    ensure_dir(dir);
    desktop_open(dir);
}

/* ------------------------------------------------------------------ popover forms */

static TextField tf_fps, tf_secs, tf_crf, tf_ifps, tf_mb, tf_search, tf_scd, tf_icrf, tf_jcrf, tf_jname,
                 tf_fade, tf_asw, tf_ash, tf_apw, tf_aph, tf_mvi, tf_cvbg, tf_cvpx;
static char pop_error[96];
static bool adv_open, cv_adv_open;

void f_label(Form *f, const char *s)
{
    if (f->draw) {
        char up[96]; size_t i = 0;
        for (; s[i] && i < sizeof up - 1; i++) up[i] = (s[i] >= 'a' && s[i] <= 'z') ? s[i] - 32 : s[i];
        up[i] = 0;
        /* text-[10px] uppercase tracking-wide (0.025em); font_get already applies ui_scale */
        Font fo = font_get(F_REG, 10);
        float ds = ui_f(10) * 1.2109375f, lh = ui_f(15);
        DrawTextEx(fo, up, (Vector2){ roundf(f->x + ui_f(2)), roundf(f->y + (lh - ds) / 2) }, ds, 0.25f, T.fg_secondary);
    }
    f->y += ui_f(15 + 4);
}

void f_note(Form *f, const char *s, Color c)
{
    float h = text_wrap(F_REG, 10, s, f->x + ui_f(2), f->y, f->w - ui_f(4), ui_f(13.75f), c, f->draw);
    f->y += h + ui_f(6);
}

static void f_mono_note(Form *f, const char *s)
{
    float h = text_wrap(F_MONO, 10, s, f->x + ui_f(2), f->y, f->w - ui_f(4), ui_f(14), T.fg_secondary, f->draw);
    f->y += h + ui_f(6);
}

void f_divider(Form *f)
{
    f->y += ui_f(4);
    if (f->draw) DrawRectangle((int)f->x, (int)f->y, (int)f->w, 1, T.border_l1);
    f->y += ui_f(5 + 4);
}

static bool f_card(Form *f, const char *title, const char *sub, bool disabled, const char *tip)
{
    Rectangle r = { f->x, f->y, f->w, ui_f(47) };
    f->y += ui_f(47 + 4);
    if (!f->draw) return false;
    bool hot = ui_hot(r) && !disabled;
    rrect_border(r, ui_f(8), T.border_l1, hot ? T.ghost_hover : T.surface_l1);
    text_line(F_MED, 12, title, r.x + ui_f(10), r.y + ui_f(7), ui_f(16), disabled ? with_alpha(T.fg_primary, .4f) : T.fg_primary);
    text_line(F_REG, 10, sub, r.x + ui_f(10), r.y + ui_f(25), ui_f(15), disabled ? with_alpha(T.fg_secondary, .4f) : T.fg_secondary);
    ui_tooltip(r, tip);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

/* input with optional suffix; returns true on Enter */
bool f_input(Form *f, TextField *tf, const char *suffix, float width, const char *tip)
{
    float w = width > 0 ? width : f->w - (suffix ? text_w(F_REG, 12, suffix) + ui_f(6) : 0);
    Rectangle r = { f->x, f->y, w, ui_f(30) };
    bool enter = false;
    if (f->draw) {
        bool focused = ui.focus == tf;
        rrect_border(r, ui_f(8), focused ? T.fg_secondary : T.border_l1, T.surface_base);
        enter = ui_text_field(tf, (Rectangle){ r.x + ui_f(8), r.y + 1, r.width - ui_f(16), r.height - 2 }, F_MONO, 12, nullptr, false);
        if (suffix) text_line(F_REG, 12, suffix, r.x + w + ui_f(6), r.y, ui_f(30), T.fg_secondary);
        if (!focused) ui_tooltip(r, tip);
    }
    if (width <= 0) f->y += ui_f(30 + 6);
    return enter;
}

/* a wrapped row of chips (each with its own floating tooltip); returns index clicked or -1.
 * disabled_mask: bit i disables chip i */
int f_chips_ex(Form *f, const char *const *labels, int n, int selected, const char *const *tips, unsigned disabled_mask)
{
    float x = f->x, y = f->y; int hit = -1;
    for (int i = 0; i < n; i++) {
        float w = text_w(F_REG, 10, labels[i]) + ui_f(14);
        if (x + w > f->x + f->w && x > f->x) { x = f->x; y += ui_f(21 + 4); }
        Rectangle r = { x, y, w, ui_f(21) };
        if (f->draw) {
            bool dis = (disabled_mask >> i) & 1u;
            if (chip(r, labels[i], i == selected, dis)) hit = i;
            if (tips && tips[i]) { bool h = CheckCollisionPointRec(ui.mouse, r) && ui.hover_layer == ui.cur_layer; if (h) { ui.tip = tips[i]; ui.tip_rect = r; } }
        }
        x += w + ui_f(4);
    }
    f->y = y + ui_f(21 + 6);
    return hit;
}
static int f_chips(Form *f, const char *const *labels, int n, int selected, const char *const *tips)
{
    return f_chips_ex(f, labels, n, selected, tips, 0);
}

bool f_check(Form *f, const char *label, bool *v, const char *tip)
{
    Rectangle r = { f->x, f->y, f->w, ui_f(22) };
    f->y += ui_f(22 + 2);
    if (!f->draw) return false;
    bool c = checkbox(r, label, v, false);
    ui_tooltip(r, tip);
    return c;
}

bool f_primary(Form *f, const char *label, bool disabled, const char *tip)
{
    f->y += ui_f(2);
    Rectangle r = { f->x, f->y, f->w, ui_f(28) };
    f->y += ui_f(28);
    if (!f->draw) return false;
    bool c = btn_primary(r, label, disabled);
    ui_tooltip(r, tip);
    return c;
}

static double tf_num(const TextField *tf, double fallback)
{
    char *end; double v = strtod(tf->buf, &end);
    return end != tf->buf ? v : fallback;
}

static void seed_fields(PopKind k)
{
    JobOptions *o = &app.opt;
    pop_error[0] = 0;
    switch (k) {
    case POP_EXTRACT: tf_set(&tf_fps, TextFormat("%g", o->ex_fps)); break;
    case POP_MAKE_VIDEO:
        tf_set(&tf_fps, TextFormat("%g", o->mv_fps)); tf_set(&tf_secs, TextFormat("%g", o->mv_seconds));
        tf_set(&tf_crf, TextFormat("%d", o->mv_crf)); tf_set(&tf_mvi, TextFormat("%d", o->mv_interp_fps));
        if (selection_has_wires()) o->mv_order = 2;          /* wired frames: follow the wires by default */
        else if (o->mv_order == 2) o->mv_order = 0;
        break;
    case POP_INTERPOLATE:
        tf_set(&tf_ifps, TextFormat("%d", o->in_fps)); tf_set(&tf_mb, TextFormat("%d", o->in_mb_size));
        tf_set(&tf_search, TextFormat("%d", o->in_search)); tf_set(&tf_scd, TextFormat("%g", o->in_scd_thr));
        tf_set(&tf_icrf, TextFormat("%d", o->in_crf));
        if (app.n_rife_models) {   /* keep a model that exists; prefer rife-v4.6 */
            bool found = false;
            for (int i = 0; i < app.n_rife_models; i++) found |= !strcmp(app.rife_models[i], o->in_rife_model);
            if (!found) {
                str_copy(o->in_rife_model, sizeof o->in_rife_model, app.rife_models[app.n_rife_models - 1]);
                for (int i = 0; i < app.n_rife_models; i++) if (!strcmp(app.rife_models[i], "rife-v4.6")) str_copy(o->in_rife_model, sizeof o->in_rife_model, "rife-v4.6");
            }
        }
        break;
    case POP_JOIN:
        tf_set(&tf_jcrf, TextFormat("%d", o->jn_crf)); tf_set(&tf_jname, o->jn_name);
        if (selection_has_wires()) o->jn_order = 2;          /* wired clips: join in wire order by default */
        else if (o->jn_order == 2) o->jn_order = 0;
        break;
    case POP_UPSCALE:   /* an engine that is not installed falls back to ffmpeg lanczos in the chips too */
        if ((o->up_engine == 0 && !app.have_realesrgan) || (o->up_engine == 2 && !app.have_dnn)) o->up_engine = 1;
        break;
    case POP_FADE: tf_set(&tf_fade, TextFormat("%g", o->fd_dur)); break;
    case POP_ASPECT:
        tf_set(&tf_asw, TextFormat("%d", o->as_w)); tf_set(&tf_ash, TextFormat("%d", o->as_h));
        if (o->as_pw > 0 && o->as_ph > 0) {
            tf_set(&tf_apw, TextFormat("%d", o->as_pw)); tf_set(&tf_aph, TextFormat("%d", o->as_ph));
        } else {
            int W = 0, H = 0;
            for (int i = 0; i < nodes.count; i++)
                if (nodes.items[i].selected && nodes.items[i].probed && !nodes.items[i].failed) {
                    W = nodes.items[i].nat_w; H = nodes.items[i].nat_h; break;
                }
            if (W > 0 && H > 0) { tf_set(&tf_apw, TextFormat("%d", W)); tf_set(&tf_aph, TextFormat("%d", H)); }
            else { tf_set(&tf_apw, ""); tf_set(&tf_aph, ""); }
        }
        break;
    case POP_CONVERT:
        tf_set(&tf_cvbg, TextFormat("#%06X", o->cv_bg & 0xffffffu)); tf_set(&tf_cvpx, TextFormat("%d", o->cv_resize_px));
        if (conv_ready() && !conv_available(o->cv_fmt)) o->cv_fmt = conv_find("png");   /* never preselect one that can't be written */
        break;
    default: break;
    }
}

void popover_open(PopKind k, Rectangle anchor, bool up)
{
    if (app.pop == k && anchor.x == app.pop_anchor.x && anchor.y == app.pop_anchor.y) { app.pop = POP_NONE; return; }
    app.pop = k; app.pop_anchor = anchor; app.pop_up = up; app.pop_opened = GetTime();
    app.ctx = 0;
    seed_fields(k);
}

static float pop_width(PopKind k)
{
    switch (k) {
    case POP_ASPECT: return ui_f(240);
    case POP_EXTRACT: return ui_f(240);
    case POP_UPSCALE: return ui_f(280);
    case POP_INTERPOLATE: return ui_f(300);
    case POP_CONVERT: return ui_f(308);
    case POP_MAKE_VIDEO: case POP_JOIN: return ui_f(264);
    case POP_FADE: return ui_f(280);
    default: return ui_f(224);
    }
}

static void pop_extract(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Extract mode");
    if (f_card(f, "All frames", "Every frame — not limited by fps below", false, "Write every decoded frame (ignores sample rate)")) {
        o->ex_mode = 0; run_on_selection(JOB_EXTRACT); app.pop = POP_NONE; return;
    }
    if (f_card(f, "Unique frames", "Skip near-duplicates only", false, "Drop near-duplicate frames (scene-change score, vid2img)")) {
        o->ex_mode = 1; run_on_selection(JOB_EXTRACT); app.pop = POP_NONE; return;
    }
    f_divider(f);
    f_label(f, "Sample rate");
    f_note(f, "Only used by “Extract at N fps” — not for All or Unique.", T.fg_secondary);
    bool enter = f_input(f, &tf_fps, "fps", 0, "Frames per second to sample (fps filter); Enter to extract");
    static const char *chips[] = { "1", "5", "15", "30" };
    static const char *ctips[] = { "One frame per second", "Five frames per second", "15 frames per second", "30 frames per second" };
    int sel = -1;
    for (int i = 0; i < 4; i++) if (!strcmp(tf_fps.buf, chips[i])) sel = i;
    int hit = f_chips(f, chips, 4, sel, ctips);
    if (hit >= 0) { tf_set(&tf_fps, chips[hit]); pop_error[0] = 0; }
    f_label(f, "Format");
    static const char *fmts[] = { "PNG", "JPG (q:v 2)" };
    static const char *ftips[] = { "Lossless PNG frames (bigger files)", "High-quality JPEG (-q:v 2), much smaller" };
    int fh = f_chips(f, fmts, 2, o->ex_format, ftips);
    if (fh >= 0) o->ex_format = fh;
    f_check(f, "Add frames to canvas", &o->ex_canvas, "Place the extracted frames on the canvas in a grid (capped; the rest stay on disk)");
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    char label[64]; snprintf(label, sizeof label, "Extract at %s fps", tf_fps.buf[0] ? tf_fps.buf : "?");
    if (f_primary(f, label, s->nvid == 0, "Extract frames from the selected videos at this rate") || (enter && f->draw)) {
        double v = tf_num(&tf_fps, -1);
        if (!(v > 0)) snprintf(pop_error, sizeof pop_error, "Enter a number greater than 0");
        else if (v > 60) snprintf(pop_error, sizeof pop_error, "Max 60 fps");
        else { o->ex_mode = 2; o->ex_fps = v; run_on_selection(JOB_EXTRACT); app.pop = POP_NONE; }
    }
}

static const char *const PROFILE_TIPS[5] = {
    "ultra: mci + aobmc, search 400, x264 veryslow CRF 15 — best quality, slowest",
    "high: mci + aobmc, search 200, x264 slow CRF 16",
    "medium: mci + aobmc, search 64, x264 medium CRF 18",
    "fast: mci + obmc, search 32, x264 fast CRF 20",
    "blend: frame blending (no motion estimation), veryfast — quick preview",
};

static void pop_make_video(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Mode");
    static const char *modes[] = { "Frame rate (img2vid)", "Slideshow" };
    static const char *mtips[] = { "Each image is one frame at the chosen fps", "Each image stays on screen for N seconds" };
    int m = f_chips(f, modes, 2, o->mv_slideshow ? 1 : 0, mtips);
    if (m >= 0) o->mv_slideshow = m == 1;
    if (!o->mv_slideshow) {
        f_label(f, "Frame rate");
        f_input(f, &tf_fps, "fps", 0, "Output frames per second (1 image = 1 frame)");
        static const char *c[] = { "12", "24", "25", "30", "60" };
        static const char *ct[] = { "12 fps — stop-motion feel", "24 fps — film", "25 fps — PAL", "30 fps — default", "60 fps — smooth" };
        int sel = -1; for (int i = 0; i < 5; i++) if (!strcmp(tf_fps.buf, c[i])) sel = i;
        int h = f_chips(f, c, 5, sel, ct); if (h >= 0) tf_set(&tf_fps, c[h]);
    } else {
        f_label(f, "Seconds per image");
        f_input(f, &tf_secs, "s", 0, "How long each image is shown");
        static const char *c[] = { "0.5", "1", "2", "3", "5" };
        static const char *ct[] = { "Half a second each", "One second each", "Two seconds each", "Three seconds each", "Five seconds each" };
        int sel = -1; for (int i = 0; i < 5; i++) if (!strcmp(tf_secs.buf, c[i])) sel = i;
        int h = f_chips(f, c, 5, sel, ct); if (h >= 0) tf_set(&tf_secs, c[h]);
    }
    f_label(f, "Order");
    static const char *ord[] = { "Canvas left → right", "File name", "Wired sequence" };
    static const char *otips[] = { "Order by position on the canvas, left to right",
                                   "Natural file-name order (frame2 before frame10)",
                                   "Follow the wires between images (W wires the selection in reading order)" };
    bool wired = selection_has_wires();
    int oh = f_chips_ex(f, ord, 3, o->mv_order, otips, wired ? 0 : 4u); if (oh >= 0) o->mv_order = oh;
    f_label(f, "Size (mismatched images are letterboxed)");
    static const char *fit[] = { "First image", "Largest", "1280 wide" };
    static const char *fitt[] = { "Use the first image's size", "Use the largest image's size", "Scale to 1280 px wide" };
    int fh = f_chips(f, fit, 3, o->mv_fit, fitt); if (fh >= 0) o->mv_fit = fh;
    f_label(f, "Quality (x264 CRF · preset)");
    f_input(f, &tf_crf, nullptr, 56, "x264 CRF: lower = better quality / bigger file (15 ≈ visually lossless)");
    {
        Form g = *f; g.x += 62; g.w -= 62;
        static const char *pr[] = { "veryslow", "slow", "medium", "fast" };
        static const char *prt[] = { "Smallest file for the quality, slowest encode", "Very good compression", "Balanced", "Fast encode, bigger file" };
        int sel = -1; for (int i = 0; i < 4; i++) if (!strcmp(o->mv_preset, pr[i])) sel = i;
        int h = f_chips(&g, pr, 4, sel, prt); if (h >= 0) str_copy(o->mv_preset, sizeof o->mv_preset, pr[h]);
        f->y = fmaxf(f->y + 36, g.y);
    }
    f_divider(f);
    f_check(f, "Interpolate to a higher frame rate", &o->mv_interp, "Add motion-interpolated in-between frames (minterpolate) after building the video");
    if (o->mv_interp) {
        f_input(f, &tf_mvi, "fps", 0, "Target frame rate after interpolation");
        int h = f_chips(f, PROFILE_NAMES, 5, o->mv_interp_profile, PROFILE_TIPS); if (h >= 0) o->mv_interp_profile = h;
    }
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    char label[64];
    snprintf(label, sizeof label, "Make video (%d image%s)", s->nimg, s->nimg == 1 ? "" : "s");
    bool go = f_primary(f, label, s->nimg < 1, "Encode the selected images into an MP4 (H.264)");
    f->y += 6;
    Rectangle fr = { f->x, f->y, f->w, 28 };
    f->y += 28;
    bool folder = f->draw && btn_outline(fr, ICON_FOLDER_OPEN, "Use every image in a folder…", false, false);
    if (f->draw) ui_tooltip(fr, "Pick a folder; its images are used in natural file-name order");
    if (go || folder) {
        double fps = tf_num(&tf_fps, 30), secs = tf_num(&tf_secs, 2);
        int crf = (int)tf_num(&tf_crf, 15), ifps = (int)tf_num(&tf_mvi, 60);
        if (!o->mv_slideshow && !(fps > 0 && fps <= 240)) { snprintf(pop_error, sizeof pop_error, "Frame rate must be between 0 and 240"); return; }
        if (o->mv_slideshow && !(secs > 0)) { snprintf(pop_error, sizeof pop_error, "Seconds must be greater than 0"); return; }
        if (crf < 0 || crf > 51) { snprintf(pop_error, sizeof pop_error, "CRF must be 0–51"); return; }
        o->mv_fps = fps; o->mv_seconds = secs; o->mv_crf = crf; o->mv_interp_fps = ifps;
        app.pop = POP_NONE;
        if (folder) { browser_open(1); return; }
        o->mv_folder[0] = 0;
        int ids[MAX_JOB_INPUTS]; memcpy(ids, s->img, sizeof(int) * (size_t)s->nimg);
        if (o->mv_order == 2) wired_order(ids, s->nimg);
        submit_kind(JOB_MAKE_VIDEO, preset_label(JOB_MAKE_VIDEO), ids, s->nimg);
    }
}

static int chip_index(const char *const *list, int n, const char *v)
{
    for (int i = 0; i < n; i++) if (!strcmp(list[i], v)) return i;
    return -1;
}

static void pop_interpolate(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Engine");
    static const char *eng[] = { "minterpolate (ffmpeg)", "RIFE (AI)" };
    static const char *engt[] = { "ffmpeg motion-compensated interpolation (mci + aobmc, bidirectional, scene-change aware)",
                                  "rife-ncnn-vulkan: AI interpolation on the GPU (frames → RIFE → video, audio kept)" };
    static const char *engt_off[] = { "ffmpeg motion-compensated interpolation (mci + aobmc, bidirectional, scene-change aware)",
                                      "rife-ncnn-vulkan is not installed (not found on PATH)" };
    int h = f_chips_ex(f, eng, 2, o->in_engine, app.have_rife ? engt : engt_off, app.have_rife ? 0 : 2u);
    if (h >= 0) o->in_engine = h;
    if (o->in_engine == 1 && !app.have_rife) o->in_engine = 0;
    f_label(f, "Target fps");
    f_input(f, &tf_ifps, "fps", 0, "Output frame rate");
    static const char *fc[] = { "30", "48", "60", "90", "120", "144", "240" };
    static const char *fct[] = { "30 fps", "48 fps", "60 fps — default", "90 fps", "120 fps", "144 fps", "240 fps — slow-motion source" };
    h = f_chips(f, fc, 7, chip_index(fc, 7, tf_ifps.buf), fct); if (h >= 0) tf_set(&tf_ifps, fc[h]);
    if (o->in_engine == 1) {
        f_label(f, "RIFE model");
        const char *ml[16]; int nm = app.n_rife_models;
        static const char *fallback[] = { "rife-v4.6" };
        for (int i = 0; i < nm; i++) ml[i] = app.rife_models[i];
        if (!nm) { ml[0] = fallback[0]; nm = 1; }
        h = f_chips(f, ml, nm, chip_index(ml, nm, o->in_rife_model), nullptr);
        if (h >= 0) str_copy(o->in_rife_model, sizeof o->in_rife_model, ml[h]);
        f_note(f, strstr(o->in_rife_model, "v4") ? "v4 models reach any target fps." : "This model only doubles the frame rate; v4 models reach any target.",
               T.fg_secondary);
        f_label(f, "Watchdog (no progress)");
        static const char *wd[] = { "60 s", "120 s", "300 s", "Off" };
        static const int wdv[] = { 60, 120, 300, 0 };
        static const char *wdt[] = { "Stop RIFE after 60 s without a new frame", "Stop after 120 s without a new frame (default)",
                                     "Stop after 5 min without a new frame", "Never stop automatically" };
        int ws = 1; for (int i = 0; i < 4; i++) if (wdv[i] == o->up_watchdog) ws = i;
        h = f_chips(f, wd, 4, ws, wdt); if (h >= 0) o->up_watchdog = wdv[h];
    } else {
        f_label(f, "Profile (interpolate.sh)");
        h = f_chips(f, PROFILE_NAMES, 5, o->in_profile, PROFILE_TIPS);
        if (h >= 0) {
            interp_profile_apply(o, h);
            tf_set(&tf_mb, TextFormat("%d", o->in_mb_size)); tf_set(&tf_search, TextFormat("%d", o->in_search));
            tf_set(&tf_scd, TextFormat("%g", o->in_scd_thr)); tf_set(&tf_icrf, TextFormat("%d", o->in_crf));
        }
        /* collapsible advanced section */
        Rectangle ar = { f->x, f->y, f->w, 24 };
        if (f->draw) {
            bool hot = ui_hot(ar);
            if (hot) { rrect(ar, 6, T.ghost_hover); ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; }
            icon(adv_open ? ICON_CHEVRON_DOWN : ICON_CHEVRON_RIGHT, 14, ar.x + 2, ar.y + 5, T.fg_secondary);
            text_line(F_REG, 12, "Motion estimation (advanced)", ar.x + 20, ar.y, 24, T.fg_primary);
            ui_tooltip(ar, "minterpolate options: interpolation mode, motion compensation, search algorithm, block size");
            if (ui_clicked(ar)) adv_open = !adv_open;
        }
        f->y += 24 + 6;
        if (adv_open) {
            static const char *mi[] = { "dup", "blend", "mci" };
            static const char *mit[] = { "dup: duplicate frames (no interpolation)", "blend: cross-fade neighbouring frames",
                                         "mci: motion-compensated interpolation (best)" };
            static const char *mc[] = { "obmc", "aobmc" };
            static const char *mct[] = { "obmc: overlapped block motion compensation", "aobmc: adaptive OBMC — fewer artefacts (best)" };
            static const char *mm[] = { "bidir", "bilat" };
            static const char *mmt[] = { "bidir: bidirectional motion estimation (best)", "bilat: bilateral motion estimation" };
            static const char *me[] = { "esa", "tss", "tdls", "ntss", "fss", "ds", "hexbs", "epzs", "umh" };
            static const char *met[] = { "esa: exhaustive search (very slow)", "tss: three-step search", "tdls: two-dimensional log search",
                                         "ntss: new three-step search", "fss: four-step search", "ds: diamond search", "hexbs: hexagon-based search",
                                         "epzs: enhanced predictive zonal search (default, good balance)",
                                         "umh: uneven multi-hexagon — better for large motion, slower" };
            f_label(f, "mi_mode");
            h = f_chips(f, mi, 3, chip_index(mi, 3, o->in_mi_mode), mit); if (h >= 0) str_copy(o->in_mi_mode, sizeof o->in_mi_mode, mi[h]);
            if (!strcmp(o->in_mi_mode, "mci")) {
                f_label(f, "mc_mode");
                h = f_chips(f, mc, 2, chip_index(mc, 2, o->in_mc_mode), mct); if (h >= 0) str_copy(o->in_mc_mode, sizeof o->in_mc_mode, mc[h]);
                f_label(f, "me_mode");
                h = f_chips(f, mm, 2, chip_index(mm, 2, o->in_me_mode), mmt); if (h >= 0) str_copy(o->in_me_mode, sizeof o->in_me_mode, mm[h]);
                f_label(f, "me (algorithm)");
                h = f_chips(f, me, 9, chip_index(me, 9, o->in_me), met); if (h >= 0) str_copy(o->in_me, sizeof o->in_me, me[h]);
                f_label(f, "mb_size · search_param");
                float y0 = f->y;
                f_input(f, &tf_mb, nullptr, 80, "Macroblock size (default 16)");
                Form g = *f; g.x += 88; f_input(&g, &tf_search, nullptr, 100, "Motion search range in pixels (bigger = slower, catches faster motion)");
                f->y = y0 + 36;
                f_check(f, "vsbmc (variable-size block MC)", &o->in_vsbmc, "Variable-size block motion compensation: sharper edges");
            }
            f_check(f, "Scene change detection (scd=fdiff)", &o->in_scd, "Don't interpolate across cuts (frame-difference scene detection)");
            if (o->in_scd) { f_label(f, "scd_threshold"); f_input(f, &tf_scd, nullptr, 0, "Scene-change threshold (default 10; lower = more cuts detected)"); }
        }
    }
    f_label(f, "Encoder (x264 CRF · preset)");
    {
        float y0 = f->y;
        f_input(f, &tf_icrf, nullptr, 56, "x264 CRF: lower = better quality / bigger file");
        Form g = *f; g.x += 62; g.w -= 62; g.y = y0;
        static const char *pr[] = { "veryslow", "slow", "medium", "fast", "veryfast" };
        static const char *prt[] = { "Best compression, slowest", "Very good compression", "Balanced", "Fast", "Fastest, biggest file" };
        h = f_chips(&g, pr, 5, chip_index(pr, 5, o->in_preset), prt); if (h >= 0) str_copy(o->in_preset, sizeof o->in_preset, pr[h]);
        f->y = fmaxf(y0 + 36, g.y);
    }
    f_check(f, "Copy audio (-c:a copy)", &o->in_copy_audio, "Keep the original audio (re-encoded to AAC only when MP4 can't hold it)");
    f_check(f, "Overwrite existing output", &o->in_overwrite, "Replace <name>-…fps.mp4 in the project folder if it already exists (else it is skipped)");
    /* live filter preview */
    JobOptions tmp = *o;
    tmp.in_fps = (int)tf_num(&tf_ifps, 60); tmp.in_mb_size = (int)tf_num(&tf_mb, 16);
    tmp.in_search = (int)tf_num(&tf_search, 32); tmp.in_scd_thr = tf_num(&tf_scd, 10); tmp.in_crf = (int)tf_num(&tf_icrf, 18);
    if (o->in_engine == 0) {
        char filt[512]; job_interp_filter(&tmp, tmp.in_fps, filt, sizeof filt, tmp.in_profile, true);
        f->y += 2;
        f_mono_note(f, filt);
    }
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    char label[64]; snprintf(label, sizeof label, "Interpolate %d video%s", s->nvid, s->nvid == 1 ? "" : "s");
    if (f_primary(f, label, s->nvid == 0, o->in_engine == 1 ? "Queue RIFE interpolation (falls back to minterpolate on failure)"
                                                              : "Queue motion interpolation with the filter above")) {
        if (tmp.in_fps <= 0 || tmp.in_fps > 1000) { snprintf(pop_error, sizeof pop_error, "FPS must be a number (1–1000)"); return; }
        if (tmp.in_mb_size < 4 || tmp.in_search < 4) { snprintf(pop_error, sizeof pop_error, "mb_size and search_param must be ≥ 4"); return; }
        o->in_fps = tmp.in_fps; o->in_mb_size = tmp.in_mb_size; o->in_search = tmp.in_search;
        o->in_scd_thr = tmp.in_scd_thr; o->in_crf = tmp.in_crf;
        run_on_selection(JOB_INTERPOLATE);
        app.pop = POP_NONE;
    }
}

static void pop_join(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, TextFormat("Joining %d videos", s->nvid));
    /* show the order that will be used */
    int order[MAX_JOB_INPUTS]; int n = s->nvid;
    memcpy(order, s->vid, sizeof(int) * (size_t)n);
    if (o->jn_order == 2) wired_order(order, n);
    if (o->jn_order == 1)
        for (int i = 1; i < n; i++)
            for (int k = i; k > 0 && natural_cmp(node_by_id(order[k])->name, node_by_id(order[k - 1])->name) < 0; k--) { int t = order[k]; order[k] = order[k - 1]; order[k - 1] = t; }
    bool compat = true;
    for (int i = 0; i < n; i++) {
        Node *a = node_by_id(order[0]), *b = node_by_id(order[i]);
        if (i < 6) {
            if (f->draw) text_trunc(F_MONO, 10, TextFormat("%d. %s", i + 1, b->name), f->x + 2, f->y, 15, f->w - 4, T.fg_secondary);
            f->y += 15;
        }
        if (strcmp(a->vcodec, b->vcodec) || a->nat_w != b->nat_w || a->nat_h != b->nat_h || fabs(a->fps - b->fps) > 0.01 ||
            a->has_audio != b->has_audio || strcmp(a->acodec, b->acodec)) compat = false;
    }
    if (n > 6) { if (f->draw) text_line(F_MONO, 10, TextFormat("+%d more", n - 6), f->x + 2, f->y, 15, T.fg_secondary); f->y += 15; }
    f->y += 6;
    f_label(f, "Order");
    static const char *ord[] = { "Canvas left → right", "File name (natural)", "Wired sequence" };
    static const char *ordt[] = { "Join in canvas order, left to right", "Join in natural file-name order",
                                  "Follow the wires between videos (W wires the selection in reading order)" };
    bool wired = selection_has_wires();
    int h = f_chips_ex(f, ord, 3, o->jn_order, ordt, wired ? 0 : 4u); if (h >= 0) o->jn_order = h;
    f_label(f, "Loop (plays the whole sequence N times)");
    static const char *lp[] = { "1×", "2×", "3×", "4×", "6×", "8×" };
    static const char *lpt[] = { "Once (no loop)", "Twice", "3 times", "4 times", "6 times", "8 times" };
    static const int lpv[] = { 1, 2, 3, 4, 6, 8 };
    int lsel = -1; for (int i = 0; i < 6; i++) if (lpv[i] == o->jn_loop) lsel = i;
    h = f_chips(f, lp, 6, lsel, lpt); if (h >= 0) o->jn_loop = lpv[h];
    f_label(f, "Transition (between clips)");
    {
        static const char *cut[] = { "Cut" };
        static const char *cutt[] = { "Hard cut — no transition" };
        bool on = o->xf_name[0] && strcmp(o->xf_name, "none") != 0;
        const char *labs[2] = { "Cut", on ? o->xf_name : "None" };
        const char *tips[2] = { "Hard cut — no transition", "Set in the Transitions menu" };
        int sel = on ? 1 : 0;
        int th = f_chips(f, on ? labs : cut, on ? 2 : 1, sel, on ? tips : cutt);
        if (th == 0) o->xf_name[0] = 0;
    }
    f_label(f, "Mode");
    static const char *modes[] = { "Re-encode (jv)", "Stream copy", "Auto" };
    static const char *modet[] = { "Re-encode everything to one H.264/AAC stream (always works)",
                                   "Concatenate without re-encoding (only when all clips match)", "Stream copy when the clips match, else re-encode" };
    h = f_chips(f, modes, 3, o->jn_mode, modet); if (h >= 0) o->jn_mode = h;
    f_note(f, compat ? "All clips share codec, size, fps and audio — stream copy is safe."
                     : "Clips differ (codec / size / fps / audio) — they will be re-encoded and letterboxed to one size.",
           compat ? T.green400 : T.fg_secondary);
    f_label(f, "Resolution · frame rate");
    static const char *res[] = { "First clip", "Largest" };
    static const char *rest[] = { "Output size of the first clip", "Output size of the largest clip" };
    h = f_chips(f, res, 2, o->jn_res, rest); if (h >= 0) o->jn_res = h;
    static const char *fpsm[] = { "First clip fps", "Highest fps" };
    static const char *fpst[] = { "Frame rate of the first clip", "Highest frame rate among the clips" };
    h = f_chips(f, fpsm, 2, o->jn_fps_mode, fpst); if (h >= 0) o->jn_fps_mode = h;
    f_label(f, "Quality (CRF · preset · audio)");
    {
        float y0 = f->y;
        f_input(f, &tf_jcrf, nullptr, 56, "x264 CRF for re-encoding (lower = better)");
        Form g = *f; g.x += 62; g.w -= 62; g.y = y0;
        static const char *pr[] = { "slow", "medium", "fast", "veryfast" };
        static const char *prt[] = { "Better compression, slower", "Balanced (default)", "Faster", "Fastest" };
        h = f_chips(&g, pr, 4, chip_index(pr, 4, o->jn_preset), prt); if (h >= 0) str_copy(o->jn_preset, sizeof o->jn_preset, pr[h]);
        f->y = fmaxf(y0 + 36, g.y);
    }
    static const char *ab[] = { "128k", "192k", "256k", "320k" };
    static const char *abt[] = { "AAC 128 kb/s", "AAC 192 kb/s (default)", "AAC 256 kb/s", "AAC 320 kb/s" };
    static const int abv[] = { 128, 192, 256, 320 };
    int asel = -1; for (int i = 0; i < 4; i++) if (abv[i] == o->jn_abitrate) asel = i;
    h = f_chips(f, ab, 4, asel, abt); if (h >= 0) o->jn_abitrate = abv[h];
    f_label(f, "Output name");
    f_input(f, &tf_jname, nullptr, 0, "File name in the project folder (an existing file gets a _2, _3 … suffix)");
    f_check(f, "Quiet (-loglevel error)", &o->jn_quiet, "Only log ffmpeg errors");
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    if (f_primary(f, TextFormat("Join %d videos", s->nvid), s->nvid < 2, "Queue the join")) {
        int crf = (int)tf_num(&tf_jcrf, 23);
        if (crf < 0 || crf > 51) { snprintf(pop_error, sizeof pop_error, "CRF must be 0–51"); return; }
        if (strchr(tf_jname.buf, '/')) { snprintf(pop_error, sizeof pop_error, "Use a file name, not a path"); return; }
        o->jn_crf = crf; str_copy(o->jn_name, sizeof o->jn_name, tf_jname.buf);
        if (o->jn_order == 2) submit_kind(JOB_JOIN, preset_label(JOB_JOIN), order, n);   /* exactly the order listed above */
        else run_on_selection(JOB_JOIN);
        app.pop = POP_NONE;
    }
}

/* upscale: one job per item, queued, so a bundle runs one at a time with its own progress */
static void submit_upscale_each(const Sel *s)
{
    /* canvas order (left → right), following wires when the images are wired */
    int img[MAX_JOB_INPUTS], vid[MAX_JOB_INPUTS];
    int ni = sorted_selection(img, MAX_JOB_INPUTS, KIND_IMAGE), nv = sorted_selection(vid, MAX_JOB_INPUTS, KIND_VIDEO);
    if (selection_has_wires()) wired_order(img, ni);
    (void)s;
    int total = ni + nv, k = 0;
    const int *lists[2] = { img, vid }; int counts[2] = { ni, nv };
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < counts[l]; i++) {
            Node *nd = node_by_id(lists[l][i]);
            if (!nd || !nd->probed || nd->failed) continue;
            char label[48];
            if (total > 1) snprintf(label, sizeof label, "Resize %d/%d", ++k, total);
            else snprintf(label, sizeof label, "Resizing");
            Job *j = job_new(JOB_UPSCALE, label);
            job_add_input_node(j, nd);
            terminal_writeln("");
            job_submit(j);
        }
    if (total > 1) app_notice(false, "Queued %d resize jobs — they run one at a time (see the jobs indicator).", total);
}

static void pop_upscale(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    int h;
    bool esr = o->up_engine == 0 && app.have_realesrgan;

    f_label(f, "Direction");
    static const char *dir[] = { "Up", "Down" };
    static const char *dirt[] = { "Make the image or video larger", "Make the image or video smaller (ffmpeg lanczos)" };
    h = f_chips(f, dir, 2, o->up_down ? 1 : 0, dirt);
    if (h >= 0) o->up_down = (h == 1);
    f_label(f, "Scale");
    static const char *sc[] = { "1.5×", "2×", "4×", "6×" };
    static const int stv[] = { 15, 20, 40, 60 };
    static const char *sct[] = {
        "1.5 times the width and height",
        "Twice the width and height",
        "Four times the width and height",
        "Six times the width and height" };
    int times = o->up_times == 15 || o->up_times == 20 || o->up_times == 40 || o->up_times == 60 ? o->up_times
              : o->up_scale == 2 ? 20 : o->up_scale == 3 ? 0 : 40;
    int si = -1; for (int i = 0; i < 4; i++) if (stv[i] == times) si = i;
    h = f_chips(f, sc, 4, si, sct);
    if (h >= 0) { o->up_times = stv[h]; o->up_scale = stv[h] == 20 ? 2 : stv[h] == 40 ? 4 : o->up_scale; }
    if (esr && !o->up_down) {
        int ns = esr_scale_for(o);
        double fac = resize_factor(o);
        if (fabs(fac - ns) > 0.01)
            f_note(f, TextFormat("Real-ESRGAN runs at its native %d×, then ffmpeg lanczos finishes the exact %g×.", ns, fac), T.fg_secondary);
    }
    if (!o->up_down) {
    f_label(f, "Engine");
    static const char *eng[] = { "Real-ESRGAN", "ffmpeg lanczos", "ffmpeg DNN" };
    static const char *engt[] = {
        "realesrgan-ncnn-vulkan (GPU, best quality); falls back to ffmpeg when it fails or stalls",
        "scale=lanczos+accurate_rnd+full_chroma_int + mild unsharp — no GPU needed",
        "ffmpeg dnn_processing with an ESPCN model (models/espcn.pb in the config folder)" };
    static const char *engt_no_esr[] = { "realesrgan-ncnn-vulkan is not installed — the ffmpeg engine will be used",
        "scale=lanczos+accurate_rnd+full_chroma_int + mild unsharp — no GPU needed",
        "ffmpeg dnn_processing with an ESPCN model (models/espcn.pb in the config folder)" };
    unsigned dis = (app.have_realesrgan ? 0u : 1u) | (app.have_dnn ? 0u : 4u);
    h = f_chips_ex(f, eng, app.have_dnn ? 3 : 2, o->up_engine, app.have_realesrgan ? engt : engt_no_esr, dis);
    if (h >= 0) o->up_engine = h;
    esr = o->up_engine == 0 && app.have_realesrgan;
    if (!app.have_realesrgan) f_note(f, "realesrgan-ncnn-vulkan is not on PATH — install it for AI upscaling.", T.fg_secondary);
    if (esr) {
        f_label(f, "Model");
        static const char *models[] = { "realesrgan-x4plus", "realesrgan-x4plus-anime", "realesr-animevideov3" };
        static const char *mlabels[] = { "x4plus", "x4plus-anime", "animevideov3" };
        static const char *mtips[] = { "realesrgan-x4plus: photos and general content (4×)",
                                       "realesrgan-x4plus-anime: illustrations / anime stills (4×)",
                                       "realesr-animevideov3: fast anime video model (2×, 3×, 4×)" };
        h = f_chips(f, mlabels, 3, chip_index(models, 3, o->up_model), mtips);
        if (h >= 0) { str_copy(o->up_model, sizeof o->up_model, models[h]); if (h < 2) o->up_scale = 4; }
#if FFS_NCNN
        if (!app.esr_models_local)
            f_note(f, "The models (47 MB) are downloaded once on first use and checked (SHA-256); without a connection the ffmpeg engine is used.", T.fg_secondary);
#endif
    }
    }
    if (esr && !o->up_down) {
        f_label(f, "Tile size");
        static const char *tiles[] = { "Auto", "32", "64", "128", "256" };
        static const char *ttips[] = { "Auto: 64 px tiles — safe on integrated GPUs (big tiles can make the driver reset the GPU)",
                                       "32 px tiles — least VRAM, slowest", "64 px tiles", "128 px tiles", "256 px tiles — fastest, needs most VRAM" };
        static const int tv[] = { 0, 32, 64, 128, 256 };
        int ts = 0; for (int i = 0; i < 5; i++) if (tv[i] == o->up_tile) ts = i;
        h = f_chips(f, tiles, 5, ts, ttips); if (h >= 0) o->up_tile = tv[h];
        f_label(f, "GPU (-g)");
        static const char *gpu[] = { "Auto", "GPU 0", "GPU 1" };
        static const char *gput[] = { "Let realesrgan pick the Vulkan device", "First Vulkan device", "Second Vulkan device (e.g. a discrete GPU)" };
        h = f_chips(f, gpu, 3, o->up_gpu + 1, gput); if (h >= 0) o->up_gpu = h - 1;
        f_label(f, "Watchdog (no progress)");
        static const char *wd[] = { "60 s", "120 s", "300 s", "Off" };
        static const int wdv[] = { 60, 120, 300, 0 };
        static const char *wdt[] = { "Stop realesrgan after 60 s without output and fall back to ffmpeg",
                                     "Stop after 120 s without output (default)", "Stop after 5 min without output (TTA on big images)",
                                     "Never stop automatically" };
        int ws = 1; for (int i = 0; i < 4; i++) if (wdv[i] == o->up_watchdog) ws = i;
        h = f_chips(f, wd, 4, ws, wdt); if (h >= 0) o->up_watchdog = wdv[h];
        f_check(f, "TTA mode (-x) — 8× slower", &o->up_tta, "Test-time augmentation: slightly cleaner, about 8× slower (minutes per image on iGPUs)");
        f_check(f, "Fall back to ffmpeg lanczos", &o->up_fallback, "If realesrgan fails, stalls or is missing, upscale with ffmpeg instead");
    }
    if (o->up_down) f_note(f, "Downscale uses ffmpeg lanczos (high quality). Videos stay even-sized.", T.fg_secondary);
    else if (s->nvid) f_note(f, "Videos: frames → resize → video at the original fps with the original audio.", T.fg_secondary);
    if (s->nvid && esr && !o->up_down && strcmp(o->up_model, "realesr-animevideov3"))
        f_note(f, "x4plus models are slow on video (≈50 s per small frame on an integrated GPU). animevideov3 is made for video.", T.red400);
    int total = s->nimg + s->nvid;
    char label[64];
    const char *verb = o->up_down ? "Downscale" : "Upscale";
    if (s->nvid && s->nimg) snprintf(label, sizeof label, "Resize %d items", total);
    else if (s->nvid) snprintf(label, sizeof label, "%s %d video%s", verb, s->nvid, s->nvid == 1 ? "" : "s");
    else snprintf(label, sizeof label, "%s %d image%s", verb, s->nimg, s->nimg == 1 ? "" : "s");
    if (f_primary(f, label, total == 0, "One job per item, queued — they run one at a time")) {
        submit_upscale_each(s);
        app.pop = POP_NONE;
    }
}

/* ffmpeg xfade names, grouped as in the Transitions popover. Every name is in FFmpeg n8.1.3. */
enum { XF_FADE, XF_WIPE, XF_SLIDE, XF_GEOM, XF_DIAG, XF_DIST, XF_SLICE, XF_WIND, XF_COVER, XF_NCAT };
typedef struct { const char *name, *tip; int cat; } XfEnt;
static const char *const xf_cat[] = { "Fade", "Wipe", "Slide", "Geometric", "Diagonal", "Distortion", "Slice", "Wind", "Cover" };
static const char *const xf_catt[] = {
    "Smooth blends between clips",
    "One image progressively replaces the other",
    "The incoming clip moves into the frame",
    "Circular, rectangular and symmetrical masks",
    "Diagonal transitions",
    "Pixelize, blur, squeeze and zoom",
    "The frame is divided into moving strips",
    "Wind-like streak transitions",
    "The new clip covers the old one, or the old one is revealed"
};
static const XfEnt xf_list[] = {
    { "fade",      "Smooth blend between clips",           XF_FADE },
    { "fadeblack", "Transition through black",             XF_FADE },
    { "fadewhite", "Transition through white",             XF_FADE },
    { "fadegrays", "Transition through grayscale",         XF_FADE },
    { "fadefast",  "Fast fade",                            XF_FADE },
    { "fadeslow",  "Slow fade",                            XF_FADE },
    { "dissolve",  "Gradual overlapping dissolve",         XF_FADE },
    { "wipeleft",    "Wipe from right to left",              XF_WIPE },
    { "wiperight",   "Wipe from left to right",              XF_WIPE },
    { "wipeup",      "Wipe from bottom to top",              XF_WIPE },
    { "wipedown",    "Wipe from top to bottom",              XF_WIPE },
    { "wipetl",      "Diagonal wipe toward top-left",        XF_WIPE },
    { "wipetr",      "Diagonal wipe toward top-right",       XF_WIPE },
    { "wipebl",      "Diagonal wipe toward bottom-left",     XF_WIPE },
    { "wipebr",      "Diagonal wipe toward bottom-right",    XF_WIPE },
    { "smoothleft",  "Soft-edged wipe to the left",          XF_WIPE },
    { "smoothright", "Soft-edged wipe to the right",         XF_WIPE },
    { "smoothup",    "Soft-edged wipe upward",               XF_WIPE },
    { "smoothdown",  "Soft-edged wipe downward",             XF_WIPE },
    { "slideleft",  "Incoming image slides from the right",  XF_SLIDE },
    { "slideright", "Incoming image slides from the left",   XF_SLIDE },
    { "slideup",    "Incoming image slides from below",      XF_SLIDE },
    { "slidedown",  "Incoming image slides from above",      XF_SLIDE },
    { "circleopen",  "Circle expands from the center",       XF_GEOM },
    { "circleclose", "Circle contracts toward the center",   XF_GEOM },
    { "circlecrop",  "Circular cropping transition",         XF_GEOM },
    { "rectcrop",    "Rectangular cropping transition",      XF_GEOM },
    { "vertopen",    "Opens vertically from the center",     XF_GEOM },
    { "vertclose",   "Closes vertically toward the center",  XF_GEOM },
    { "horzopen",    "Opens horizontally from the center",   XF_GEOM },
    { "horzclose",   "Closes horizontally toward the center",XF_GEOM },
    { "radial",      "Radial wipe",                          XF_GEOM },
    { "distance",    "Transition based on pixel distance",   XF_GEOM },
    { "diagtl", "Diagonal transition toward top-left",      XF_DIAG },
    { "diagtr", "Diagonal transition toward top-right",     XF_DIAG },
    { "diagbl", "Diagonal transition toward bottom-left",   XF_DIAG },
    { "diagbr", "Diagonal transition toward bottom-right",  XF_DIAG },
    { "pixelize", "Image progressively breaks into pixels", XF_DIST },
    { "hblur",    "Horizontal blur transition",             XF_DIST },
    { "squeezeh", "Horizontal squeezing",                   XF_DIST },
    { "squeezev", "Vertical squeezing",                     XF_DIST },
    { "zoomin",   "Zoom-in transition",                     XF_DIST },
    { "hlslice", "Horizontal slices moving from the left",  XF_SLICE },
    { "hrslice", "Horizontal slices moving from the right", XF_SLICE },
    { "vuslice", "Vertical slices moving upward",           XF_SLICE },
    { "vdslice", "Vertical slices moving downward",         XF_SLICE },
    { "hlwind", "Horizontal wind effect from the left",     XF_WIND },
    { "hrwind", "Horizontal wind effect from the right",    XF_WIND },
    { "vuwind", "Vertical wind effect upward",              XF_WIND },
    { "vdwind", "Vertical wind effect downward",            XF_WIND },
    { "coverleft",   "New image covers the old one from the left",  XF_COVER },
    { "coverright",  "New image covers the old one from the right", XF_COVER },
    { "coverup",     "New image covers the old one from below",     XF_COVER },
    { "coverdown",   "New image covers the old one from above",     XF_COVER },
    { "revealleft",  "Old image is revealed from the left",         XF_COVER },
    { "revealright", "Old image is revealed from the right",        XF_COVER },
    { "revealup",    "Old image is revealed from below",            XF_COVER },
    { "revealdown",  "Old image is revealed from above",            XF_COVER },
};
enum { XF_N = (int)(sizeof xf_list / sizeof xf_list[0]) };

static int xf_index(const char *name)
{
    if (!name || !*name) return -1;
    for (int i = 0; i < XF_N; i++) if (!strcmp(xf_list[i].name, name)) return i;
    return -1;
}

static void pop_fade(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Duration");
    f_input(f, &tf_fade, "s", 0, "Length of each fade or between-clip transition, in seconds");
    static const char *c[] = { "0.5", "1", "2", "3" };
    static const char *ct[] = { "Half a second", "One second", "Two seconds", "Three seconds" };
    int h = f_chips(f, c, 4, chip_index(c, 4, tf_fade.buf), ct); if (h >= 0) tf_set(&tf_fade, c[h]);
    f_label(f, "Fade in / out");
    f_check(f, "Fade in from black", &o->fd_in, "Start from black");
    f_check(f, "Fade out to black", &o->fd_out, "End on black");
    f_check(f, "Fade audio too (re-encodes audio)", &o->fd_audio, "Apply afade to the audio as well");
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    if (f_primary(f, TextFormat("Apply fade to %d video%s", s->nvid, s->nvid == 1 ? "" : "s"), s->nvid == 0 || (!o->fd_in && !o->fd_out),
                  "Queue the fade in / out on each selected video")) {
        double d = tf_num(&tf_fade, -1);
        if (!(d > 0)) { snprintf(pop_error, sizeof pop_error, "Enter a duration greater than 0"); return; }
        o->fd_dur = d;
        run_on_selection(JOB_FADE);
        app.pop = POP_NONE;
        return;
    }
    f_divider(f);
    f_label(f, "Between clips");
    int cur = xf_index(o->xf_name);
    int cat = cur >= 0 ? xf_list[cur].cat : -1;
    static const char *none[] = { "None" };
    static const char *nonet[] = { "Hard cut when joining — no transition" };
    /* None + the 9 categories */
    const char *clab[1 + XF_NCAT], *ctip[1 + XF_NCAT];
    clab[0] = none[0]; ctip[0] = nonet[0];
    for (int i = 0; i < XF_NCAT; i++) { clab[i + 1] = xf_cat[i]; ctip[i + 1] = xf_catt[i]; }
    int csel = cur < 0 ? 0 : cat + 1;
    int ch = f_chips(f, clab, 1 + XF_NCAT, csel, ctip);
    if (ch == 0) { o->xf_name[0] = 0; cur = -1; cat = -1; }
    else if (ch > 0) {
        cat = ch - 1;
        if (cur < 0 || xf_list[cur].cat != cat) {
            for (int i = 0; i < XF_N; i++) if (xf_list[i].cat == cat) { str_copy(o->xf_name, sizeof o->xf_name, xf_list[i].name); cur = i; break; }
        }
    }
    if (cat >= 0) {
        const char *elab[16], *etip[16]; int ei[16], ne = 0, esel = -1;
        for (int i = 0; i < XF_N; i++) if (xf_list[i].cat == cat) {
            if (i == cur) esel = ne;
            ei[ne] = i; elab[ne] = xf_list[i].name; etip[ne] = xf_list[i].tip; ne++;
        }
        int eh = f_chips(f, elab, ne, esel, etip);
        if (eh >= 0) { str_copy(o->xf_name, sizeof o->xf_name, xf_list[ei[eh]].name); cur = ei[eh]; }
    }
    bool can = s->nvid >= 2 && cur >= 0;
    if (f_primary(f, TextFormat("Join %d videos with %s", s->nvid, cur >= 0 ? xf_list[cur].name : "a transition"),
                  !can, "Join the selected clips (wired order when they are wired) with this xfade")) {
        double d = tf_num(&tf_fade, -1);
        if (!(d > 0)) { snprintf(pop_error, sizeof pop_error, "Enter a duration greater than 0"); return; }
        o->fd_dur = d;
        if (selection_has_wires()) o->jn_order = 2;
        else if (o->jn_order == 2) o->jn_order = 0;
        run_on_selection(JOB_JOIN);
        app.pop = POP_NONE;
    }
}

static void pop_volume(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Volume change");
    float db = (float)o->au_db;
    if (f->draw) {
        char lab[16]; snprintf(lab, sizeof lab, "%+.1f dB", db);
        if (fabsf(db) < 0.05f) str_copy(lab, sizeof lab, "0 dB");
        if (ui_slider((Rectangle){ f->x, f->y, f->w, ui_f(24) }, &o->au_db, &db, -20.f, 20.f, 0.5f, lab,
                      "Drag left: quieter, right: louder (+6 dB ≈ twice as loud)", false)) o->au_db = db;
    }
    f->y += ui_f(24 + 6);
    f_note(f, o->au_db > 9 ? "Very loud: peaks may clip." : o->au_db >= 0 ? "Louder — +6 dB is about twice as loud." : "Quieter — −6 dB is about half as loud.", T.fg_secondary);
    if (f_primary(f, TextFormat("%s %d audio clip%s", o->au_db >= 0 ? "Louder:" : "Quieter:", s->naud, s->naud == 1 ? "" : "s"), s->naud == 0 || fabs(o->au_db) < 0.05, "Queue the volume change")) {
        run_on_selection(JOB_VOLUME);
        app.pop = POP_NONE;
    }
}

static void pop_add_audio(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    Node *v = s->nvid ? node_by_id(s->vid[0]) : nullptr, *a = s->naud ? node_by_id(s->aud[0]) : nullptr;
    if (v && a) f_note(f, TextFormat("%s → %s", a->name, v->name), T.fg_secondary);
    f_label(f, "The video's own sound");
    static const char *c[] = { "Replace", "Mix" };
    static const char *ct[] = { "Use only the new audio", "Keep the video's sound and mix the new audio in" };
    int h = f_chips(f, c, 2, o->au_mix ? 1 : 0, ct); if (h >= 0) o->au_mix = h == 1;
    if (v && !v->has_audio) f_note(f, "This video has no sound, so the audio is simply added.", T.fg_secondary);
    f_note(f, "The result keeps the video's length (longer audio is cut, shorter audio ends early).", T.fg_secondary);
    if (f_primary(f, "Add audio to video", !(s->nvid == 1 && s->naud == 1), "Queue it")) {
        run_on_selection(JOB_ADD_AUDIO);
        app.pop = POP_NONE;
    }
}

static void pop_aspect(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    (void)s;
    f_label(f, "Aspect ratio (centre crop)");
    static const char *c[] = { "1:1", "3:4", "4:3", "9:16", "16:9", "21:9" };
    static const char *ct[] = { "Square", "Portrait 3:4", "Landscape 4:3", "Vertical video 9:16", "Widescreen 16:9", "Ultrawide 21:9" };
    static const int cw[] = { 1, 3, 4, 9, 16, 21 }, ch[] = { 1, 4, 3, 16, 9, 9 };
    int sel = -1;
    for (int i = 0; i < 6; i++) if (cw[i] == (int)tf_num(&tf_asw, 0) && ch[i] == (int)tf_num(&tf_ash, 0)) sel = i;
    int h = f_chips(f, c, 6, sel, ct);
    if (h >= 0) { tf_set(&tf_asw, TextFormat("%d", cw[h])); tf_set(&tf_ash, TextFormat("%d", ch[h])); }
    f_label(f, "Custom");
    float y0 = f->y;
    f_input(f, &tf_asw, nullptr, 70, "Width part of the ratio");
    if (f->draw) text_line(F_REG, 12, ":", f->x + 78, y0, 30, T.fg_secondary);
    Form g = *f; g.x += 90; f_input(&g, &tf_ash, nullptr, 70, "Height part of the ratio");
    f->y = y0 + 36;
    int n = 0; for (int i = 0; i < nodes.count; i++) n += nodes.items[i].selected && nodes.items[i].probed && !nodes.items[i].failed;
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    if (f_primary(f, TextFormat("Crop %d item%s to %s:%s", n, n == 1 ? "" : "s", tf_asw.buf, tf_ash.buf), n == 0, "Centre-crop the selected images and videos")) {
        int w = (int)tf_num(&tf_asw, 0), hh = (int)tf_num(&tf_ash, 0);
        if (w <= 0 || hh <= 0) { snprintf(pop_error, sizeof pop_error, "Invalid aspect ratio."); return; }
        o->as_w = w; o->as_h = hh;
        o->as_pixels = false;
        run_on_selection(JOB_ASPECT);
        app.pop = POP_NONE;
    }
    f_divider(f);
    f_label(f, "Size (pixels)");
    float yp = f->y;
    bool enter_w = f_input(f, &tf_apw, nullptr, 70, "Crop width in pixels; the crop stays centred and is clamped to the image");
    if (f->draw) text_line(F_REG, 12, "×", f->x + 78, yp, 30, T.fg_secondary);
    Form gp = *f; gp.x += 90; bool enter_h = f_input(&gp, &tf_aph, "px", 70, "Crop height in pixels; the crop stays centred and is clamped to the image");
    f->y = yp + 36;
    int pw = (int)tf_num(&tf_apw, 0), ph = (int)tf_num(&tf_aph, 0);
    if (f_primary(f, TextFormat("Crop %d item%s to %d×%d", n, n == 1 ? "" : "s", pw, ph), n == 0 || pw <= 0 || ph <= 0,
                  "Centre-crop the selected images and videos to this size (clamped to each item)")
        || ((enter_w || enter_h) && n > 0 && pw > 0 && ph > 0)) {
        o->as_pw = pw; o->as_ph = ph; o->as_pixels = true;
        run_on_selection(JOB_ASPECT);
        app.pop = POP_NONE;
    }
}

static void pop_vectorize(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    f_label(f, "Black / white threshold");
    static const char *c[] = { "0.3", "0.4", "0.5", "0.6", "0.7" };
    static const char *ct[] = { "More white (thinner shapes)", "Slightly more white", "Middle (default)", "Slightly more black", "More black (bolder shapes)" };
    int sel = (int)lround((o->vc_threshold - 0.3) * 10);
    int h = f_chips(f, c, 5, sel, ct); if (h >= 0) o->vc_threshold = 0.3 + h * 0.1;
    f_note(f, "Traces the image to an SVG with the built-in tracer (saved in the project folder).", T.fg_secondary);
    if (f_primary(f, TextFormat("Vectorize %d image%s", s->nimg, s->nimg == 1 ? "" : "s"), s->nimg == 0 || !app.have_potrace,
                  "Trace the selected images to SVG")) {
        run_on_selection(JOB_VECTORIZE);
        app.pop = POP_NONE;
    }
}

/* collapsible section header (same look as the Interpolate advanced toggle) */
static void f_section(Form *f, bool *open, const char *label, const char *tip)
{
    Rectangle ar = { f->x, f->y, f->w, 24 };
    if (f->draw) {
        bool hot = ui_hot(ar);
        if (hot) { rrect(ar, 6, T.ghost_hover); ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; }
        icon(*open ? ICON_CHEVRON_DOWN : ICON_CHEVRON_RIGHT, 14, ar.x + 2, ar.y + 5, T.fg_secondary);
        text_line(F_REG, 12, label, ar.x + 20, ar.y, 24, T.fg_primary);
        ui_tooltip(ar, tip);
        if (ui_clicked(ar)) *open = !*open;
    }
    f->y += 24 + 6;
}

static bool parse_hex_rgb(const char *s, unsigned *out)
{
    while (*s == ' ' || *s == '#') s++;
    char *end; unsigned long v = strtoul(s, &end, 16);
    while (*end == ' ') end++;
    if (end - s != 6 && end - s != 3) return false;
    if (*end) return false;
    if (end - s == 3) v = ((v >> 8 & 15) * 0x110000) | ((v >> 4 & 15) * 0x1100) | ((v & 15) * 0x11);
    *out = (unsigned)v;
    return true;
}

static void pop_convert(Form *f, Sel *s)
{
    JobOptions *o = &app.opt;
    int n = conv_count();
    if (!conv_ready()) {
        f_note(f, "Checking which formats this build can write… (each one gets a quick test encode, in-process)", T.fg_secondary);
        f_primary(f, "Convert", true, "Available once the format check finishes");
        return;
    }
    /* format chips in two groups; ones this build can't write are disabled with the reason as tooltip */
    static char tipbuf[64][240];
    for (int g = 0; g < 2; g++) {
        const char *lab[64], *tip[64]; int map[64], m = 0, sel = -1; unsigned dis = 0;
        for (int i = 0; i < n && m < 32; i++) {
            const ConvFormat *F = conv_format(i);
            if (F->group != g) continue;
            if (conv_available(i)) {
                const char *enc = conv_encoder(i);
                snprintf(tipbuf[i], sizeof tipbuf[i], "%s (%s) — %s", F->tip, F->ext, enc[0] ? enc : "own writer");
            } else {
                snprintf(tipbuf[i], sizeof tipbuf[i], "%s — not available: %s", F->label, conv_why(i));
                dis |= 1u << m;
            }
            if (i == o->cv_fmt) sel = m;
            lab[m] = F->label; tip[m] = tipbuf[i]; map[m++] = i;
        }
        f_label(f, g == 0 ? "Format" : "More formats");
        int h = f_chips_ex(f, lab, m, sel, tip, dis);
        if (h >= 0) o->cv_fmt = map[h];
    }
    const ConvFormat *F = conv_format(o->cv_fmt);
    if (!F) return;
    bool ll_ok = conv_lossless_ok(o->cv_fmt);
    bool lossless = ll_ok && o->cv_lossless;

    if ((F->flags & CF_QUALITY) && !lossless) {
        f_label(f, "Quality");
        static const char *qc[] = { "50", "60", "70", "80", "85", "90", "95", "100" };
        static const char *qt[] = { "Smallest files, visible artefacts", "Small files", "Good for previews", "Good balance",
                                    "Default: hard to tell from the original", "High quality", "Very high quality", "Highest quality the format allows (still lossy)" };
        static const int qv[] = { 50, 60, 70, 80, 85, 90, 95, 100 };
        int sel = -1; for (int i = 0; i < 8; i++) if (qv[i] == o->cv_quality) sel = i;
        int h = f_chips(f, qc, 8, sel, qt); if (h >= 0) o->cv_quality = qv[h];
    }
    if (ll_ok) f_check(f, "Lossless", &o->cv_lossless, "Exact pixels, bigger files (quality is ignored)");
    if (F->flags & CF_PNG) {
        f_label(f, "Compression");
        static const char *pc[] = { "Fast", "Default", "Smallest" };
        static const char *pt[] = { "Fastest save, larger file", "zlib default", "Maximum compression with adaptive filters (slow, still lossless)" };
        int h = f_chips(f, pc, 3, o->cv_effort, pt); if (h >= 0) o->cv_effort = h;
    } else if (F->flags & CF_EFFORT) {
        f_label(f, "Effort");
        static const char *ec[] = { "Fast", "Default", "Best" };
        static const char *et[] = { "Encode quickly, slightly bigger files", "Balanced speed and size", "Slowest encode, smallest files at the same quality" };
        int h = f_chips(f, ec, 3, o->cv_effort, et); if (h >= 0) o->cv_effort = h;
    }
    if (F->flags & CF_TIFF) {
        f_label(f, "Compression");
        static const char *tc[] = { "LZW", "Deflate", "PackBits", "None" };
        static const char *tt[] = { "LZW: lossless, read everywhere (default)", "Deflate (zip): lossless, usually smaller",
                                    "PackBits: simple RLE, very fast", "Uncompressed: largest files, maximum compatibility" };
        int h = f_chips(f, tc, 4, o->cv_tiff, tt); if (h >= 0) o->cv_tiff = h;
    }
    if (F->flags & CF_EXR) {
        f_label(f, "Compression");
        static const char *xc[] = { "ZIP16", "ZIP", "RLE", "None" };
        static const char *xt[] = { "ZIP over 16 scanlines (default, good ratio)", "ZIP per scanline (faster random access)",
                                    "Run-length (fast, weaker)", "Uncompressed" };
        int h = f_chips(f, xc, 4, o->cv_exr, xt); if (h >= 0) o->cv_exr = h;
        f_check(f, "Half float (16-bit)", &o->cv_exr_half, "16-bit half floats: half the size, plenty for images; off = 32-bit float");
    }
    if (F->flags & CF_RLE) f_check(f, "RLE compression", &o->cv_rle, "Run-length encoding: lossless, smaller for flat areas");
    if (F->flags & CF_GIF) {
        f_label(f, "Dithering");
        static const char *dc[] = { "Diffuse", "Ordered", "None" };
        static const char *dt[] = { "Error diffusion (sierra2_4a): smooth gradients", "Bayer pattern: stable, smaller files", "Flat colour bands, smallest files" };
        int h = f_chips(f, dc, 3, o->cv_dither, dt); if (h >= 0) o->cv_dither = h;
    }
    if (F->flags & CF_ICO) {
        f_label(f, "Icon size");
        static const char *ic[] = { "16", "32", "48", "64", "128", "256" };
        static const char *it[] = { "Fit inside 16×16", "Fit inside 32×32", "Fit inside 48×48", "Fit inside 64×64", "Fit inside 128×128", "Fit inside 256×256 (the ICO maximum)" };
        static const int iv[] = { 16, 32, 48, 64, 128, 256 };
        int sel = -1; for (int i = 0; i < 6; i++) if (iv[i] == o->cv_ico) sel = i;
        int h = f_chips(f, ic, 6, sel, it); if (h >= 0) o->cv_ico = iv[h];
    }
    if (F->flags & CF_ALPHA) f_check(f, "Keep transparency", &o->cv_keep_alpha, "Off: transparent pixels are filled with the background colour (Size, background & metadata)");
    else f_note(f, TextFormat("%s has no transparency: transparent pixels get the background colour.", F->label), T.fg_secondary);
    if (F->flags & (CF_MONO | CF_GRAY)) f_note(f, F->flags & CF_MONO ? "Black and white only (1 bit)." : "Greyscale only.", T.fg_secondary);

    f_section(f, &cv_adv_open, "Size, background & metadata", "Resize, the colour behind transparent pixels, and metadata");
    if (cv_adv_open) {
        f_label(f, "Size");
        static const char *rc[] = { "Original", "75%", "50%", "25%", "≤ 4096", "≤ 2048", "≤ 1024", "≤ 512" };
        static const char *rt[] = { "Keep the original size", "Scale to 75% (Lanczos)", "Scale to 50% (Lanczos)", "Scale to 25% (Lanczos)",
                                    "Fit inside 4096 px (only shrinks)", "Fit inside 2048 px (only shrinks)", "Fit inside 1024 px (only shrinks)", "Fit inside 512 px (only shrinks)" };
        static const int rv[] = { 0, 75, 50, 25, 4096, 2048, 1024, 512 };
        int sel = -1;
        if (o->cv_resize == 0) sel = 0;
        for (int i = 1; i < 4; i++) if (o->cv_resize == 1 && o->cv_resize_pct == rv[i]) sel = i;
        for (int i = 4; i < 8; i++) if (o->cv_resize == 2 && o->cv_resize_px == rv[i]) sel = i;
        int h = f_chips(f, rc, 8, sel, rt);
        if (h == 0) o->cv_resize = 0;
        else if (h > 0 && h < 4) { o->cv_resize = 1; o->cv_resize_pct = rv[h]; }
        else if (h >= 4) { o->cv_resize = 2; o->cv_resize_px = rv[h]; tf_set(&tf_cvpx, TextFormat("%d", rv[h])); }
        float y0 = f->y;
        if (f->draw) text_line(F_REG, 12, "Fit inside", f->x + 2, y0, 30, T.fg_secondary);
        Form fi = *f; fi.x = f->x + 72;
        if (f_input(&fi, &tf_cvpx, "px", 90, "Longest side in pixels (only shrinks); Enter to use it")) {
            int px = (int)tf_num(&tf_cvpx, 0);
            if (px >= 1 && px <= 65535) { o->cv_resize = 2; o->cv_resize_px = px; }
        }
        f->y = y0 + 30 + 6;

        f_label(f, "Background");
        static const char *bc[] = { "White", "Black", "Grey" };
        static const char *bt[] = { "Fill transparent pixels with white (#FFFFFF)", "Fill transparent pixels with black (#000000)", "Fill transparent pixels with mid grey (#808080)" };
        static const unsigned bv[] = { 0xffffff, 0x000000, 0x808080 };
        sel = -1; for (int i = 0; i < 3; i++) if (bv[i] == o->cv_bg) sel = i;
        h = f_chips(f, bc, 3, sel, bt);
        if (h >= 0) { o->cv_bg = bv[h]; tf_set(&tf_cvbg, TextFormat("#%06X", bv[h])); }
        y0 = f->y;
        Rectangle sw = { f->x + 2, y0 + 7, 16, 16 };
        if (f->draw) rrect_border(sw, 4, T.border_l1, (Color){ (unsigned char)(o->cv_bg >> 16), (unsigned char)(o->cv_bg >> 8), (unsigned char)o->cv_bg, 255 });
        fi = *f; fi.x = f->x + 26;
        bool enter = f_input(&fi, &tf_cvbg, nullptr, 100, "Any colour as hex (#RRGGBB or #RGB); Enter to use it");
        unsigned v;
        if (f->draw && ui.focus != &tf_cvbg && parse_hex_rgb(tf_cvbg.buf, &v)) o->cv_bg = v;   /* applied when leaving the field */
        if (enter) { if (parse_hex_rgb(tf_cvbg.buf, &v)) { o->cv_bg = v; pop_error[0] = 0; } else snprintf(pop_error, sizeof pop_error, "Background must be a hex colour like #FFFFFF"); }
        f->y = y0 + 30 + 6;
        f_check(f, "Strip metadata", &o->cv_strip, "Drop EXIF/XMP tags and the colour profile (orientation is applied to the pixels either way)");
        f_note(f, "Transparent pixels only get the background when the output has no alpha (or Keep transparency is off).", T.fg_secondary);
    }
    if (pop_error[0]) f_note(f, pop_error, T.red400);
    bool can = s->nimg > 0 && conv_available(o->cv_fmt);
    if (f_primary(f, TextFormat("Convert %d image%s to %s", s->nimg, s->nimg == 1 ? "" : "s", F->label), !can,
                  TextFormat("Saves <name>%s in the project folder (a new name if it exists) and adds it to the canvas and shelf — in-process, no external tools", F->ext))) {
        unsigned v;
        if (parse_hex_rgb(tf_cvbg.buf, &v)) o->cv_bg = v;
        run_on_selection(JOB_CONVERT);
        app.pop = POP_NONE;
    }
}

static void pop_content(Form *f, Sel *s)
{
    switch (app.pop) {
    case POP_EXTRACT: pop_extract(f, s); break;
    case POP_MAKE_VIDEO: pop_make_video(f, s); break;
    case POP_INTERPOLATE: pop_interpolate(f, s); break;
    case POP_JOIN: pop_join(f, s); break;
    case POP_UPSCALE: pop_upscale(f, s); break;
    case POP_FADE: pop_fade(f, s); break;
    case POP_VOLUME: pop_volume(f, s); break;
    case POP_ADD_AUDIO: pop_add_audio(f, s); break;
    case POP_ASPECT: pop_aspect(f, s); break;
    case POP_VECTORIZE: pop_vectorize(f, s); break;
    case POP_CONVERT: pop_convert(f, s); break;
    default: break;
    }
}

static void draw_popover(void)
{
    if (app.pop == POP_NONE) return;
    Sel s = sel_info();
    float w = pop_width(app.pop);
    Form m = { 0, 0, w - 16, false };
    pop_content(&m, &s);
    float h = m.y + ui_f(16);
    Rectangle a = app.pop_anchor;
    float x = a.x, y = app.pop_up ? a.y - ui_f(4) - h : a.y + a.height + ui_f(4);
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    if (y < 8) y = app.pop_up ? fminf(a.y + a.height + ui_f(4), sh - h - 8) : 8;
    if (y + h > sh - 8) y = fmaxf(8, sh - h - 8);
    if (x + w > sw - 8) x = sw - 8 - w;
    if (x < 8) x = 8;
    Rectangle r = { x, y, w, h };
    ui.cur_layer = L_POPOVER;
    ui_region(r, L_POPOVER);
    if (ui.lpress && ui.hover_layer < L_POPOVER && !CheckCollisionPointRec(ui.mouse, a)) { app.pop = POP_NONE; return; }
    if (key_pressed(KEY_ESCAPE) && !ui.focus) { app.pop = POP_NONE; return; }
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, T.surface_inset);
    Form f = { x + ui_f(8), y + ui_f(8), w - ui_f(16), true };
    pop_content(&f, &s);
}

/* ------------------------------------------------------------------ bottom toolbar */
typedef struct { IconId ic; const char *label; const char *tip; PopKind pop; JobKind job; bool enabled; int action; /* 1 wire */ } Tool;

static int tools_for(const Sel *s, int kind, Tool *out)
{
    int n = 0;
    if (kind == KIND_AUDIO) {
        if (s->naud >= 2) out[n++] = (Tool){ ICON_SPLINE, "Wire", "Wire the selected audio clips in reading order (W); Join follows the numbered wires", POP_NONE, JOB_COMMAND, true, 1 };
        out[n++] = (Tool){ ICON_SLIDERS_HORIZONTAL, "Volume", "Make the audio louder or quieter", POP_VOLUME, JOB_VOLUME, s->naud > 0, 0 };
        if (s->naud >= 2) out[n++] = (Tool){ ICON_COMBINE, "Join", "Join the audio clips in wire order (canvas order when unwired)", POP_NONE, JOB_JOIN, true, 2 };
    } else if (kind == KIND_IMAGE) {
        out[n++] = (Tool){ ICON_MAXIMIZE_2, "Resize", "Resize images one at a time: up 1.5×/2×/4×/6× (Real-ESRGAN / ffmpeg) or down (ffmpeg lanczos)", POP_UPSCALE, JOB_UPSCALE, s->nimg > 0, 0 };
        if (s->nimg >= 2) out[n++] = (Tool){ ICON_SPLINE, "Wire", "Wire the selected images into a sequence, in reading order (W)", POP_NONE, JOB_COMMAND, true, 1 };
        out[n++] = (Tool){ ICON_SLIDERS_HORIZONTAL, "Make video", "Make video from images (img2vid)", POP_MAKE_VIDEO, JOB_MAKE_VIDEO, s->nimg > 0, 0 };
        out[n++] = (Tool){ ICON_CROP, "Aspect", "Crop to aspect ratio (aspect)", POP_ASPECT, JOB_ASPECT, true, 0 };
        out[n++] = (Tool){ ICON_ARROW_RIGHT_LEFT, "Convert", "Convert to another image format (PNG, JPEG, WebP, AVIF, TIFF, ICO, EXR…), in-process", POP_CONVERT, JOB_CONVERT, s->nimg > 0, 0 };
        out[n++] = (Tool){ ICON_FILE_CODE, "To C", "Export as C header (img2c)", POP_NONE, JOB_IMG2C, s->nimg > 0, 0 };
        if (app.have_potrace) out[n++] = (Tool){ ICON_PEN_TOOL, "Vectorize", "Trace to SVG (built-in tracer)", POP_VECTORIZE, JOB_VECTORIZE, s->nimg > 0, 0 };
    } else {
        out[n++] = (Tool){ ICON_FILM, "Extract frames", "Extract frames from video (vid2img)", POP_EXTRACT, JOB_EXTRACT, s->nvid > 0, 0 };
        out[n++] = (Tool){ ICON_DOWNLOAD, "Extract audio", "Save the video's sound as an audio clip (.m4a) with its own waveform node", POP_NONE, JOB_EXTRACT_AUDIO, s->nvid > 0, 0 };
        out[n++] = (Tool){ ICON_GAUGE, "Interpolate", "Frame interpolation (interpolate)", POP_INTERPOLATE, JOB_INTERPOLATE, s->nvid > 0, 0 };
        if (s->nvid >= 2) out[n++] = (Tool){ ICON_SPLINE, "Wire", "Wire the selected videos in reading order (W); Join follows the numbered wires", POP_NONE, JOB_COMMAND, true, 1 };
        if (s->nvid >= 2) out[n++] = (Tool){ ICON_COMBINE, "Join", "Join videos (jv)", POP_JOIN, JOB_JOIN, true, 0 };
        out[n++] = (Tool){ ICON_REPEAT_2, "Boomerang", "Forward + reversed loop (boomerang)", POP_NONE, JOB_BOOMERANG, s->nvid > 0, 0 };
        out[n++] = (Tool){ ICON_BLEND, "Transitions", "Fade in / out, or a transition between wired clips when joining", POP_FADE, JOB_FADE, s->nvid > 0, 0 };
        out[n++] = (Tool){ ICON_IMAGE_DOWN, "Last frame", "Save the last frame as PNG (glf)", POP_NONE, JOB_LAST_FRAME, s->nvid > 0, 0 };
        out[n++] = (Tool){ ICON_CROP, "Aspect", "Crop to aspect ratio (aspect)", POP_ASPECT, JOB_ASPECT, true, 0 };
        out[n++] = (Tool){ ICON_MAXIMIZE_2, "Resize", "Resize video: frames → scale → video (keeps fps and audio); downscale uses ffmpeg lanczos", POP_UPSCALE, JOB_UPSCALE, s->nvid > 0, 0 };
    }
    return n;
}

static void tool_activate(const Tool *t, Rectangle anchor, bool up)
{
    if (t->action == 1) {
        int w = wire_selection(false);
        app_notice(false, "%d wire%s in reading order — Make video and Join follow the wires.", w, w == 1 ? "" : "s");
        app.pop = POP_NONE;
    } else if (t->action == 2) { join_audio_selection(); app.pop = POP_NONE; }
    else if (t->pop != POP_NONE) popover_open(t->pop, anchor, up);
    else { run_on_selection(t->job); app.pop = POP_NONE; }
}

static void bottom_toolbar(void)
{
    Sel s = sel_info();
    bool has_img = s.nimg > 0, has_vid = s.nvid > 0, has_aud = s.naud > 0;
    bool mixed = has_img + has_vid + has_aud > 1;
    if (s.total == 0 || mixed || (!has_img && !has_vid && !has_aud)) {
        if (app.pop != POP_NONE && app.pop_up) app.pop = POP_NONE;
        return;
    }
    int kind = has_aud ? KIND_AUDIO : has_vid ? KIND_VIDEO : KIND_IMAGE;
    /* auto-hide after 5 s of inactivity */
    static Vector2 last_mouse;
    if (ui.mouse.x != last_mouse.x || ui.mouse.y != last_mouse.y || ui.lpress || ui.rpress || GetKeyPressed() || ui.wheel != 0) app.toolbar_activity = ui.now;
    last_mouse = ui.mouse;
    bool keep = app.toolbar_hover || (app.pop != POP_NONE && app.pop_up);
    float idle = (float)(ui.now - app.toolbar_activity);
    float alpha = keep ? 1 : idle < 5 ? 1 : fmaxf(0, 1 - (idle - 5) / 0.2f);
    if (alpha > 0) ui.busy = true;   /* keep ticking until fully hidden */
    if (alpha <= 0) return;

    Tool tools[12]; int nt = tools_for(&s, kind, tools);
    char label[300];
    if (s.total == 1) { Node *n = node_by_id(kind == KIND_AUDIO ? s.aud[0] : kind == KIND_VIDEO ? s.vid[0] : s.img[0]); str_copy(label, sizeof label, n ? n->name : ""); }
    else snprintf(label, sizeof label, "%d selected", s.total);

    float lw = fminf(ui_f(160), text_w(F_REG, 12, label)) + ui_f(8);
    float bw[12], total = 0;
    bool compact = false;
    for (int pass = 0; pass < 2; pass++) {
        total = ui_f(8) + lw + ui_f(8) + 1 + ui_f(8);
        for (int i = 0; i < nt; i++) {
            bw[i] = compact ? ui_f(30) : ui_f(10 + 14 + 6) + text_w(F_REG, 12, tools[i].label) + ui_f(10);
            total += bw[i] + (i ? ui_f(4) : 0);
        }
        total += ui_f(8) + 2;
        if (total <= view.rect.width - ui_f(260) || compact) break;
        compact = true;
    }
    Rectangle bar = { roundf(view.rect.x + (view.rect.width - total) / 2), view.rect.y + view.rect.height - ui_f(24) - ui_f(44), total, ui_f(44) };
    ui_region(bar, L_HUD);
    app.toolbar_hover = ui_hot(bar);
    if (alpha < 1) {   /* transition-opacity: fade the whole bar */
        Color c = T.canvas_bg; (void)c;
    }
    shadow_lg(bar, ui_f(12));
    rrect_border(bar, ui_f(12), with_alpha(T.border_l1, alpha), with_alpha(blend(T.surface_l1, T.canvas_bg, .9f), alpha));
    float x = bar.x + ui_f(9);
    text_trunc(F_REG, 12, label, x + ui_f(4), bar.y, ui_f(44), ui_f(160), with_alpha(T.fg_secondary, alpha));
    x += lw + ui_f(8);
    DrawRectangle((int)x, (int)(bar.y + ui_f(12)), 1, (int)ui_f(20), T.border_l1);
    x += ui_f(9);
    for (int i = 0; i < nt; i++) {
        Rectangle br = { x, bar.y + ui_f(7), bw[i], ui_f(30) };
        bool active = app.pop == tools[i].pop && tools[i].pop != POP_NONE && app.pop_up;
        bool clicked;
        if (compact) {
            bool hot = ui_hot(br) && tools[i].enabled;
            rrect_border(br, ui_f(8), active ? T.fg_secondary : T.border_l1, active ? T.ghost_active : hot ? T.ghost_hover : T.surface_l1);
            icon_center(tools[i].ic, 14, br, tools[i].enabled ? T.fg_primary : with_alpha(T.fg_primary, .4f));
            clicked = tools[i].enabled && ui_clicked(br);
        } else {
            clicked = btn_outline(br, tools[i].ic, tools[i].label, !tools[i].enabled, active);
        }
        ui_tooltip(br, tools[i].tip);
        if (clicked) tool_activate(&tools[i], br, true);
        x += bw[i] + ui_f(4);
    }
}

/* ------------------------------------------------------------------ node mini toolbar */
void node_toolbar_draw(void)
{
    if (selected_count() != 1) return;
    Node *n = nullptr;
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].selected) n = &nodes.items[i];
    if (!n || !n->probed || n->failed) return;
    ui.cur_layer = L_HUD;
    Sel s = sel_info();
    Tool tools[12]; int nt = tools_for(&s, n->kind, tools);
    Rectangle nr = node_screen_rect(n);
    float w = ui_f(2 + 4) + (nt + 1 + FFS_TERMINAL) * ui_f(28) + (nt + FFS_TERMINAL) * ui_f(2) + ui_f(2);   /* [link] tools… delete */
    Rectangle bar = { roundf(nr.x + nr.width / 2 - w / 2), roundf(nr.y + nr.height + ui_f(12) + trimmer_space(n)), w, ui_f(2 + 8 + 28) };
    if (bar.y > view.rect.y + view.rect.height - 8 || bar.x + w < view.rect.x || bar.x > view.rect.x + view.rect.width) return;
    ui_region(bar, L_HUD);
    shadow_lg(bar, ui_f(12));
    rrect_border(bar, ui_f(12), T.border_l1, T.surface_l2);
    float x = bar.x + ui_f(5);
    Rectangle b = { x, bar.y + ui_f(5), ui_f(28), ui_f(28) };
#if FFS_TERMINAL
    if (btn_ghost_icon(b, ICON_LINK_2, 14, "Reference in terminal", false, false)) {
        int idx = reference_index(n->id);
        if (idx >= 0) terminal_insert_reference(idx);
        if (!app.terminal_open) { app.terminal_open = true; settings_save(); }
    }
    b.x += ui_f(30);
#endif
    for (int i = 0; i < nt; i++) {
        bool active = app.pop == tools[i].pop && tools[i].pop != POP_NONE && !app.pop_up;
        if (btn_ghost_icon(b, tools[i].ic, 14, tools[i].tip, !tools[i].enabled, active)) tool_activate(&tools[i], b, false);
        b.x += ui_f(30);
    }
    if (btn_ghost_icon(b, ICON_TRASH_2, 14, "Delete", false, false)) { undo_push("Delete"); node_remove(n->id); }
}

/* ------------------------------------------------------------------ context menus */
static Rectangle ctx_rect;

static void canvas_menu(void)
{
    float w = ui_f(176), h = ui_f(12 + 32 * 3);
    Rectangle r = { app.ctx_pos.x, app.ctx_pos.y, w, h };
    if (r.x + w > GetScreenWidth() - 4) r.x = GetScreenWidth() - 4 - w;
    if (r.y + h > GetScreenHeight() - 4) r.y = GetScreenHeight() - 4 - h;
    ctx_rect = r;
    ui_region(r, L_MENU);
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, T.surface_inset);
    Rectangle it = { r.x + ui_f(6), r.y + ui_f(6), w - ui_f(12), ui_f(32) };
    if (menu_item(it, ICON_UPLOAD, "Load media…", "Ctrl+O", false, false)) { app.ctx = 0; load_media_open(); }
    it.y += ui_f(32);
    if (menu_item(it, ICON_FOLDER_OPEN, "Video from folder…", nullptr, false, false)) { app.ctx = 0; browser_open(1); }
    it.y += ui_f(32);
    if (menu_item(it, ICON_SCAN, "Fit view", "F", nodes.count == 0, false)) { app.ctx = 0; canvas_fit(); }
}

static void selection_menu(void)
{
    Sel s = sel_info();
    typedef struct { IconId ic; const char *label; int count; int action; bool show; } Item;
    enum { A_REF, A_UPSCALE, A_WIRE, A_WIRE_CLICK, A_UNWIRE, A_SELSEQ, A_MKVID, A_ASPECT, A_IMG2C, A_VECT, A_CONVERT, A_EXTRACT, A_INTERP, A_JOIN, A_BOOM, A_FADE, A_LAST, A_XAUD, A_TTRIM, A_TCUT, A_TCOPY, A_TPASTE, A_VOL, A_AJOIN, A_ADDAUD, A_GEN, A_SEP, A_REVEAL, A_DELETE };
    int nref = s.nimg + s.nvid;
    bool wired = selection_has_wires();
    Item items[] = {
        { ICON_LINK_2, "Reference in terminal", nref, A_REF, FFS_TERMINAL },
        { ICON_MAXIMIZE_2, "Resize", nref, A_UPSCALE, nref > 0 },
        { ICON_SPLINE, "Wire in reading order", s.nimg + s.nvid + s.naud, A_WIRE, s.nimg >= 2 || s.nvid >= 2 || s.naud >= 2 },
        { ICON_SPLINE, "Wire in click order", s.nimg + s.nvid + s.naud, A_WIRE_CLICK, s.nimg >= 2 || s.nvid >= 2 || s.naud >= 2 },
        { ICON_UNLINK, "Unwire", 0, A_UNWIRE, wired },
        { ICON_LIST_CHECKS, "Select sequence", 0, A_SELSEQ, s.total == 1 && wired },
        { ICON_SLIDERS_HORIZONTAL, "Make video", s.nimg, A_MKVID, s.nimg > 0 },
        { ICON_FILE_CODE, "Export as C header", s.nimg, A_IMG2C, s.nimg > 0 },
        { ICON_ARROW_RIGHT_LEFT, "Convert", s.nimg, A_CONVERT, s.nimg > 0 },
        { ICON_PEN_TOOL, "Vectorize (SVG)", s.nimg, A_VECT, s.nimg > 0 && app.have_potrace },
        { ICON_FILM, "Extract frames", s.nvid, A_EXTRACT, s.nvid > 0 },
        { ICON_GAUGE, "Interpolate", s.nvid, A_INTERP, s.nvid > 0 },
        { ICON_COMBINE, "Join videos", s.nvid, A_JOIN, s.nvid >= 2 },
        { ICON_REPEAT_2, "Boomerang", s.nvid, A_BOOM, s.nvid > 0 },
        { ICON_BLEND, "Transitions", s.nvid, A_FADE, s.nvid > 0 },
        { ICON_IMAGE_DOWN, "Save last frame", s.nvid, A_LAST, s.nvid > 0 },
        { ICON_DOWNLOAD, "Extract audio", s.nvid, A_XAUD, s.nvid > 0 },
        { ICON_PLUS, "Add audio to video", 0, A_ADDAUD, s.nvid == 1 && s.naud == 1 },
        { ICON_CROP, "Trim to selection", 0, A_TTRIM, s.total == 1 && s.naud + s.nvid == 1 },
        { ICON_X, "Cut selection (Ctrl+X)", 0, A_TCUT, s.total == 1 && s.naud + s.nvid == 1 },
        { ICON_COPY, "Copy selection (Ctrl+C)", 0, A_TCOPY, s.total == 1 && s.naud + s.nvid == 1 },
        { ICON_IMPORT, "Paste as new clip (Ctrl+V)", 0, A_TPASTE, s.total == 1 && s.naud + s.nvid == 1 && audio_has_clip() },
        { ICON_SLIDERS_HORIZONTAL, "Volume", s.naud, A_VOL, s.naud > 0 },
        { ICON_COMBINE, "Join audio", s.naud, A_AJOIN, s.naud >= 2 },
        { ICON_CROP, "Crop to aspect", nref, A_ASPECT, nref > 0 },
        { ICON_SPARKLES, s.nvid && !s.nimg ? "Extend / edit with Grok" : "Generate from these (Grok)", nref, A_GEN, nref > 0 },
        { 0, nullptr, 0, A_SEP, true },
        { ICON_FOLDER_OPEN, "Show in folder", 0, A_REVEAL, s.total == 1 },
        { ICON_TRASH_2, "Delete", s.total, A_DELETE, true },
    };
    int ni = (int)(sizeof items / sizeof items[0]);
    float w = ui_f(208), h = ui_f(12);
    for (int i = 0; i < ni; i++) if (items[i].show) h += items[i].action == A_SEP ? ui_f(9) : ui_f(32);
    Rectangle r = { app.ctx_pos.x, app.ctx_pos.y, w, h };
    if (r.x + w > GetScreenWidth() - 4) r.x = GetScreenWidth() - 4 - w;
    if (r.y + h > GetScreenHeight() - 4) r.y = fmaxf(4, GetScreenHeight() - 4 - h);
    ctx_rect = r;
    ui_region(r, L_MENU);
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, T.surface_inset);
    float y = r.y + ui_f(6);
    for (int i = 0; i < ni; i++) {
        if (!items[i].show) continue;
        if (items[i].action == A_SEP) { DrawRectangle((int)r.x + ui_px(6), (int)(y + ui_f(4)), (int)w - ui_px(12), 1, T.border_l1); y += ui_f(9); continue; }
        Rectangle it = { r.x + ui_f(6), y, w - ui_f(12), ui_f(32) };
        char badge[16] = "";
        if (items[i].count > 1) snprintf(badge, sizeof badge, "%d", items[i].count);
        bool disabled = items[i].action == A_REF && nref == 0;
        if (menu_item(it, items[i].ic, items[i].label, badge, disabled, false)) {
            switch (items[i].action) {
            case A_REF: {
#if FFS_TERMINAL
                int ids[MAX_JOB_INPUTS], n = sorted_selection(ids, MAX_JOB_INPUTS, -1);
                for (int k = 0; k < n; k++) { int idx = reference_index(ids[k]); if (idx >= 0) terminal_insert_reference(idx); }
                if (!app.terminal_open) { app.terminal_open = true; settings_save(); }
#endif
                app.ctx = 0; break;
            }
            case A_UPSCALE: popover_open(POP_UPSCALE, it, false); break;
            case A_MKVID: popover_open(POP_MAKE_VIDEO, it, false); break;
            case A_WIRE: case A_WIRE_CLICK: {
                int w = wire_selection(items[i].action == A_WIRE_CLICK);
                app_notice(false, "Wired %d item%s in %s order.", w, w == 1 ? "" : "s", items[i].action == A_WIRE_CLICK ? "click" : "reading");
                app.ctx = 0; break;
            }
            case A_UNWIRE: unwire_selection(); app.ctx = 0; break;
            case A_SELSEQ: {
                for (int k = 0; k < nodes.count; k++) if (nodes.items[k].selected) { select_chain(nodes.items[k].id); break; }
                app.ctx = 0; break;
            }
            case A_ASPECT: popover_open(POP_ASPECT, it, false); break;
            case A_VECT: popover_open(POP_VECTORIZE, it, false); break;
            case A_CONVERT: popover_open(POP_CONVERT, it, false); break;
            case A_EXTRACT: popover_open(POP_EXTRACT, it, false); break;
            case A_INTERP: popover_open(POP_INTERPOLATE, it, false); break;
            case A_JOIN: popover_open(POP_JOIN, it, false); break;
            case A_FADE: popover_open(POP_FADE, it, false); break;
            case A_IMG2C: run_on_selection(JOB_IMG2C); app.ctx = 0; break;
            case A_BOOM: run_on_selection(JOB_BOOMERANG); app.ctx = 0; break;
            case A_LAST: run_on_selection(JOB_LAST_FRAME); app.ctx = 0; break;
            case A_XAUD: run_on_selection(JOB_EXTRACT_AUDIO); app.ctx = 0; break;
            case A_ADDAUD: popover_open(POP_ADD_AUDIO, it, false); break;
            case A_TTRIM: case A_TCUT: case A_TCOPY: case A_TPASTE: trimmer_action(items[i].action - A_TTRIM); app.ctx = 0; break;
            case A_VOL: popover_open(POP_VOLUME, it, false); break;
            case A_AJOIN: join_audio_selection(); app.ctx = 0; break;
            case A_REVEAL: {
                for (int k = 0; k < nodes.count; k++) if (nodes.items[k].selected) {
                    char dir[PATH_MAX]; str_copy(dir, sizeof dir, nodes.items[k].path);
                    char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
                    open_folder(dir);
                }
                app.ctx = 0; break;
            }
            case A_DELETE: delete_selected(); app.ctx = 0; break;
            case A_GEN: gen_use_selection(); app.ctx = 0; break;
            }
        }
        y += ui_f(32);
    }
}

/* ------------------------------------------------------------------ settings menu */
static Rectangle settings_btn;

static void settings_menu(void)
{
    float w = ui_f(240);
    /* measure once: theme, nav, zoom slider, project/key rows, checkboxes */
    float h = ui_f(12 + 32 + 9) + ui_f(19 + 27 + 44) + ui_f(9) + ui_f(19 + 4 + 24 + 6) + ui_f(9) + ui_f(32 + 32 + 24 + 24);
    Rectangle r = { settings_btn.x, settings_btn.y - ui_f(8) - h, w, h };
    if (r.y < 4) r.y = 4;
    if (r.y + h > GetScreenHeight() - 4) r.y = fmaxf(4, GetScreenHeight() - 4 - h);
    ui_region(r, L_MENU);
    if (ui.lpress && ui.hover_layer < L_MENU && !CheckCollisionPointRec(ui.mouse, settings_btn)) { app.settings_open = false; return; }
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, T.surface_inset);
    float x = r.x + ui_f(6), y = r.y + ui_f(6), iw = w - ui_f(12);
    /* Theme row (as in the web menu) */
    text_line(F_REG, 12, "Theme", x + ui_f(10), y, ui_f(32), T.fg_secondary);
    if (btn_ghost_icon((Rectangle){ x + iw - ui_f(10 + 32 - 8), y, ui_f(32), ui_f(32) }, T.dark ? ICON_SUN : ICON_MOON, 16,
                       T.dark ? "Switch to light theme" : "Switch to dark theme", false, false)) {
        app.dark = !app.dark; theme_apply(app.dark); settings_save();
    }
    y += ui_f(32);
    DrawRectangle((int)x, (int)(y + ui_f(4)), (int)iw, 1, T.border_l1); y += ui_f(9);
    Form f = { x + ui_f(8), y, iw - ui_f(16), true };
    f_label(&f, "Canvas navigation");
    static const char *nav[] = { "Auto", "Mouse", "Trackpoint" };
    static const char *navt[] = { "Wheel zooms; horizontal scroll from a trackpoint/touchpad pans",
                                  "Mouse: wheel zooms, middle-drag pans", "Trackpoint / touchpad: scroll pans, Ctrl+scroll zooms" };
    int hsel = f_chips(&f, nav, 3, app.nav_mode, navt);
    if (hsel >= 0) { app.nav_mode = hsel; settings_save(); }
    const char *desc = app.nav_mode == 0 ? "Wheel zooms; trackpoint/touchpad scroll pans."
                     : app.nav_mode == 1 ? "Wheel zooms, middle-drag pans."
                     : "Scroll pans, Ctrl+scroll zooms.";
    {
        float dy = f.y - ui_f(2);
        float dh = text_wrap(F_REG, 10, desc, f.x + ui_f(2), dy, f.w, ui_f(14), T.fg_secondary, true);
        y = dy + dh + ui_f(6);
    }
    DrawRectangle((int)x, (int)(y + ui_f(4)), (int)iw, 1, T.border_l1); y += ui_f(9);
    f = (Form){ x + ui_f(8), y, iw - ui_f(16), true };
    f_label(&f, "Interface zoom");
    {
        float z = app.ui_scale > 0 ? app.ui_scale : 1.f;
        char lab[16]; snprintf(lab, sizeof lab, "%d%%", (int)lroundf(z * 100.f));
        Rectangle sr = { f.x, f.y, f.w, ui_f(24) };
        if (ui_slider(sr, &app.ui_scale, &z, UI_SCALE_MIN, UI_SCALE_MAX, UI_SCALE_STEP,
                      lab, "Texts, icons and UI chrome (Ctrl+= / Ctrl+- / Ctrl+0)", true)) {
            ui_set_scale(z);
            settings_save();
        }
        f.y += ui_f(24 + 6);
    }
    y = f.y;
    DrawRectangle((int)x, (int)(y + ui_f(4)), (int)iw, 1, T.border_l1); y += ui_f(9);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_FOLDER_OPEN, "Open project folder", nullptr, !app.project_dir[0], false)) {
        open_folder(app.project_dir); app.settings_open = false;
    }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Presets write their outputs into the current project's folder");
    y += ui_f(32);
    {
        char k[600]; int src = imagine_key(k, sizeof k);
        explicit_bzero(k, sizeof k);
        Rectangle it = { x, y, iw, ui_f(32) };
        if (menu_item(it, ICON_SPARKLES, "xAI API key…", src == 1 ? "env" : src == 2 ? "saved" : "none", false, false)) key_dialog_open();
        ui_tooltip(it, "Grok Imagine (Generate panel): XAI_API_KEY, or a key saved in ~/.config/ffmpeg-studio/xai_key");
        y += ui_f(32);
    }
    if (checkbox((Rectangle){ x + ui_f(8), y + ui_f(1), iw - ui_f(16), ui_f(22) }, "Show minimap", &app.show_minimap, false)) settings_save();
    y += ui_f(24);
    Rectangle lr = { x + ui_f(8), y + ui_f(1), iw - ui_f(16), ui_f(22) };
    if (checkbox(lr, "Loop videos", &app.loop_videos, false)) settings_save();
    ui_tooltip(lr, "Default for every video; the loop button on a video's controls overrides it");
}

/* ------------------------------------------------------------------ HUD */
void app_notice(bool error, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    vsnprintf(app.notice, sizeof app.notice, fmt, ap);
    va_end(ap);
    app.notice_time = GetTime();
    app.notice_error = error;
}

static void notice(void)
{
    if (!app.notice[0]) return;
    if (GetTime() - app.notice_time > 10) { app.notice[0] = 0; return; }   /* DISMISS_MS */
    float w = fminf(ui_f(448), view.rect.width - ui_f(32));
    float th = text_wrap(F_REG, 12, app.notice, 0, 0, w - ui_f(24 + 16 + 12 + 24), ui_f(19.5f), T.fg_primary, false);
    Rectangle r = { view.rect.x + (view.rect.width - w) / 2, view.rect.y + ui_f(16), w, th + ui_f(24) };
    bool full = app.gallery_open || app.start_open;
    if (full) r = (Rectangle){ roundf(((float)GetScreenWidth() - w) / 2), (float)GetScreenHeight() - ui_f(24 + 52 + 16) - (th + ui_f(24)), w, th + ui_f(24) };
    ui_region(r, full ? L_MENU : L_HUD);   /* over the gallery grid / start screen */
    if (full) ui.cur_layer = L_MENU;
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), app.notice_error ? with_alpha(T.red500, .4f) : T.border_l1, T.surface_inset);
    icon(app.notice_error ? ICON_TRIANGLE_ALERT : ICON_INFO, 16, r.x + ui_f(12), r.y + ui_f(14), app.notice_error ? T.red400 : T.fg_secondary);
    text_wrap(F_REG, 12, app.notice, r.x + ui_f(40), r.y + ui_f(12), w - ui_f(40 + 40), ui_f(19.5f), T.fg_primary, true);
    if (btn_ghost_icon((Rectangle){ r.x + r.width - ui_f(12 + 22), r.y + ui_f(10), ui_f(22), ui_f(22) }, ICON_X, 14, "Dismiss", false, false)) app.notice[0] = 0;
    ui.busy = true;
}

void empty_canvas_draw(void)
{
    if (nodes.count) return;
    ui.cur_layer = L_HUD;
    float w = ui_f(384);
    const char *body = "Drag files onto the canvas or choose Load media…. Images and videos of any size.";
    float bh = text_wrap(F_REG, 12, body, 0, 0, w - ui_f(64), ui_f(16), T.fg_secondary, false);
    float h = ui_f(40 + 48 + 16 + 20 + 4) + bh + ui_f(16 + 32 + 40);
    Rectangle r = { roundf(view.rect.x + (view.rect.width - w) / 2), roundf(view.rect.y + (view.rect.height - h) / 2), w, h };
    ui_region(r, L_HUD);
    rrect_border(r, ui_f(12), T.border_l1, blend(T.surface_inset, T.canvas_bg, .9f));
    float y = r.y + ui_f(40);
    Rectangle ib = { r.x + (w - ui_f(48)) / 2, y, ui_f(48), ui_f(48) };
    rrect(ib, ui_f(12), T.ghost_hover);
    icon_center(ICON_IMAGE_PLUS, 24, ib, T.fg_secondary);
    y += ui_f(48 + 16);
    text_center(F_MED, 14, "Drop images or videos", (Rectangle){ r.x, y, w, ui_f(20) }, T.fg_primary);
    y += ui_f(20 + 4);
    /* centred wrapped paragraph */
    {
        char line[256]; const char *p = body; float cy = y;
        while (*p) {
            size_t n = 0; const char *best = p;
            for (const char *q = p;; q++) {
                if (*q == ' ' || !*q) {
                    char tmp[256]; size_t l = (size_t)(q - p); if (l > 255) l = 255;
                    memcpy(tmp, p, l); tmp[l] = 0;
                    if (text_w(F_REG, 12, tmp) > w - ui_f(64) && best != p) break;
                    best = q; n = l;
                    if (!*q) break;
                }
            }
            memcpy(line, p, n); line[n] = 0;
            text_center(F_REG, 12, line, (Rectangle){ r.x, cy, w, ui_f(16) }, T.fg_secondary);
            cy += ui_f(16);
            p = *best ? best + 1 : best;
        }
    }
    y += bh + ui_f(16);
    float bw = text_w(F_MED, 12, "Load media…") + ui_f(32);
    Rectangle b = { roundf(r.x + (w - bw) / 2), y, bw, ui_f(32) };
    bool hot = ui_hot(b);
    rrect(b, ui_f(12), hot ? blend(T.fg_primary, T.surface_inset, .9f) : T.fg_primary);
    text_center(F_MED, 12, "Load media…", b, T.surface_base);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    if (ui_clicked(b)) load_media_open();
}

void hud_draw(void)
{
    ui.cur_layer = L_HUD;
    /* Settings: bottom-6 left-4 */
    settings_btn = (Rectangle){ view.rect.x + ui_f(16), view.rect.y + view.rect.height - ui_f(24) - ui_f(36), ui_f(36), ui_f(36) };
    ui_region(settings_btn, L_HUD);
    if (btn_hud(settings_btn, ICON_SETTINGS, "Settings", app.settings_open)) { app.settings_open = !app.settings_open; app.project_menu_open = false; }
    if (app.start_open || (app.gallery_open && !shelf_dragging())) return;   /* the start screen / gallery covers the window: see hud_overlay_draw */
    project_hud_button();   /* Save / open project, right of Settings */
    {
        Rectangle gb = { view.rect.x + ui_f(16) + 2 * (ui_f(36) + ui_f(8)), view.rect.y + view.rect.height - ui_f(24) - ui_f(36), ui_f(36), ui_f(36) };
        ui_region(gb, L_HUD);
        if (btn_hud(gb, ICON_SPARKLES, "Generate images and videos with Grok Imagine (I)", app.gen_open)) { gen_toggle(); settings_save(); }
    }
    shelf_draw();           /* media shelf (left edge of the canvas) */
    /* Show terminal: top-right of the screen (TODO). Only shown while the panel is hidden,
     * so it can never collide with the panel's own "Hide terminal" button. */
#if FFS_TERMINAL
    if (!app.terminal_open) {
        Rectangle b = { view.rect.x + view.rect.width - ui_f(16) - ui_f(36), view.rect.y + ui_f(16), ui_f(36), ui_f(36) };
        ui_region(b, L_HUD);
        if (btn_hud(b, ICON_PANEL_RIGHT_OPEN, "Show terminal", false)) { app.terminal_open = true; settings_save(); }
    }
#endif
    bottom_toolbar();
    notice();
    jobs_panel_draw();   /* jobs indicator pill (top-right) + details panel */
    import_draw();
#if !FFS_TERMINAL
    status_draw();       /* done / failed card under the indicator */
#endif
}

void hud_overlay_draw(void)
{
    if (!app.start_open && (!app.gallery_open || shelf_dragging())) return;
    ui.cur_layer = L_HUD;
    notice();
    jobs_panel_draw();
    import_draw();
#if !FFS_TERMINAL
    status_draw();
#endif
}

void menus_draw(void)
{
    ui.cur_layer = L_MENU;
    if (app.ctx) {
        if (ui.lpress && ui.hover_layer < L_MENU) app.ctx = 0;
        else if (app.ctx == 1) canvas_menu();
        else selection_menu();
    }
    if (app.settings_open) { ui.cur_layer = L_MENU; settings_menu(); }
    if (app.project_menu_open) { app.settings_open = false; project_menu_draw(); }
    draw_popover();
}
