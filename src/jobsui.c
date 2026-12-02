/* Jobs indicator (top-right) and details panel: every job — queued, running, paused,
 * finished, failed, cancelled — with progress, the command line and a log tail, plus
 * Stop and Pause / Resume (SIGSTOP / SIGCONT on the job's process group). */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static JobView views[160];
static int nviews;
static int expanded = -1;
static float pscroll;
static Rectangle pill = { 0 }; static bool pill_shown;

static float right_edge(void)
{
    if (app.gallery_open && !shelf_dragging()) return (float)GetScreenWidth() - ui_f(16);
    float x = view.rect.x + view.rect.width - ui_f(16);
#if FFS_TERMINAL
    if (!app.terminal_open) x -= ui_f(36 + 8);   /* leave room for "Show terminal" */
#endif
    return x;
}

float jobs_indicator_left(void) { return pill_shown ? pill.x : (float)GetScreenWidth(); }
float jobs_indicator_bottom(void) { return pill_shown ? pill.y + pill.height + ui_f(8) : view.rect.y + ui_f(16); }

static const char *state_name(JobState s)
{
    static const char *n[] = { "Queued", "Running", "Paused", "Done", "Failed", "Cancelled" };
    return n[s];
}

static void fmt_elapsed(double s, char *out, size_t cap)
{
    if (s < 0) s = 0;
    if (s < 60) snprintf(out, cap, "%.0fs", s);
    else if (s < 3600) snprintf(out, cap, "%dm %02ds", (int)s / 60, (int)s % 60);
    else snprintf(out, cap, "%dh %02dm", (int)s / 3600, ((int)s / 60) % 60);
}

static void state_icon(const JobView *v, float cx, float cy)
{
    Rectangle r = { cx - 8, cy - 8, 16, 16 };
    switch (v->state) {
    case JS_RUNNING: spinner(cx, cy, 14, T.fg_secondary); break;
    case JS_PAUSED: icon_center(ICON_PAUSE, 14, r, T.fg_secondary); break;
    case JS_QUEUED: icon_center(ICON_CLOCK, 14, r, with_alpha(T.fg_secondary, .7f)); break;
    case JS_DONE: icon_center(ICON_CIRCLE_CHECK, 14, r, T.green400); break;
    case JS_FAILED: icon_center(ICON_CIRCLE_X, 14, r, T.red400); break;
    case JS_CANCELLED: icon_center(ICON_SQUARE, 12, r, with_alpha(T.fg_secondary, .6f)); break;
    }
}

static void progress_line(Rectangle tr, float prog, bool active)
{
    rrect(tr, 1, T.ghost_hover);
    if (prog >= 0) rrect((Rectangle){ tr.x, tr.y, tr.width * fminf(100, prog) / 100.f, tr.height }, 1, T.fg_secondary);
    else if (active) {
        float t = (float)fmod(GetTime(), 1.4) / 1.4f, seg = tr.width * .3f;
        float sx = tr.x + (tr.width + seg) * t - seg;
        float a = fmaxf(sx, tr.x), b = fminf(sx + seg, tr.x + tr.width);
        if (b > a) rrect((Rectangle){ a, tr.y, b - a, tr.height }, 1, T.fg_secondary);
        ui.busy = true;
    }
}

/* compact indicator: spinner + current job + % + queued chip; a list icon when idle */
static void draw_pill(void)
{
    pill_shown = false;
    nviews = jobs_list(views, (int)(sizeof views / sizeof views[0]));
    const JobView *run = nullptr; int queued = 0, failed = 0;
    for (int i = 0; i < nviews; i++) {
        if (views[i].state == JS_RUNNING || views[i].state == JS_PAUSED) { if (views[i].kind != JOB_HEALTH) run = &views[i]; }
        else if (views[i].state == JS_QUEUED) queued++;
    }
    for (int i = 0; i < nviews && i < 1; i++) if (views[i].state == JS_FAILED) failed = 1;
    if (!run && !queued && !jobs_history_count()) { app.jobs_open = false; return; }
    float rx = right_edge();
    char title[96] = "", qb[24] = "";
    float w;
    if (run || queued) {
        if (run && run->state == JS_PAUSED) snprintf(title, sizeof title, "%s · paused", run->label);
        else if (run && run->progress >= 0) snprintf(title, sizeof title, "%s %d%%", run->label, (int)run->progress);
        else if (run) snprintf(title, sizeof title, "%s…", run->label);
        else snprintf(title, sizeof title, "Starting…");
        if (queued) snprintf(qb, sizeof qb, "+%d", queued);
        w = ui_f(12 + 16 + 8) + fminf(ui_f(190), text_w(F_MED, 12, title)) + (qb[0] ? ui_f(8) + text_w(F_REG, 10, qb) + ui_f(10) : 0) + ui_f(8 + 14 + 10);
    } else w = ui_f(36);
    pill = (Rectangle){ roundf(rx - w), view.rect.y + ui_f(16), w, ui_f(36) };
    pill_shown = true;
    ui.cur_layer = L_HUD;
    ui_region(pill, L_HUD);
    bool hot = ui_hot(pill);
    shadow_lg(pill, ui_f(12));
    rrect_border(pill, ui_f(12), failed && !run ? with_alpha(T.red500, .5f) : T.border_l1,
                 app.jobs_open ? T.ghost_active : hot ? T.ghost_hover : blend(T.surface_l1, T.canvas_bg, .9f));
    if (run || queued) {
        float x = pill.x + ui_f(12);
        if (run) state_icon(run, x + ui_f(8), pill.y + ui_f(18)); else state_icon(&(JobView){ .state = JS_QUEUED }, x + ui_f(8), pill.y + ui_f(18));
        x += ui_f(16 + 8);
        text_trunc(F_MED, 12, title, x, pill.y, ui_f(36), ui_f(190), T.fg_primary);
        x += fminf(ui_f(190), text_w(F_MED, 12, title)) + ui_f(8);
        if (qb[0]) {
            Rectangle qr = { x, pill.y + ui_f(10), text_w(F_REG, 10, qb) + ui_f(10), ui_f(16) };
            rrect(qr, ui_f(5), T.ghost_hover);
            text_center(F_REG, 10, qb, qr, T.fg_secondary);
        }
        icon_center(app.jobs_open ? ICON_CHEVRON_UP : ICON_CHEVRON_DOWN, 14, (Rectangle){ pill.x + w - ui_f(10 + 14), pill.y, ui_f(14), ui_f(36) }, T.fg_secondary);
        if (run) progress_line((Rectangle){ pill.x + ui_f(12), pill.y + ui_f(36) - ui_f(5), w - ui_f(24), ui_f(2) }, run->state == JS_PAUSED ? run->progress : run->progress, run->state == JS_RUNNING);
        ui.busy = true;
    } else {
        icon_center(ICON_LIST_CHECKS, 18, pill, failed ? T.red400 : T.fg_primary);
    }
    ui_tooltip(pill, app.jobs_open ? "Hide job details" : "Jobs — progress, details, stop / pause");
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    if (ui_clicked(pill)) { app.jobs_open = !app.jobs_open; pscroll = 0; }
}

static float row_height(const JobView *v, float w)
{
    float h = 44;
    if (v->id == expanded) {
        h += 18 + fminf(4 * 14, text_wrap(F_MONO, 10, v->cmd[0] ? v->cmd : "—", 0, 0, w - 24, 14, BLANK, false)) + 6;
        h += 18 + 6 * 14 + 8;
    }
    return h;
}

static void draw_row(const JobView *v, Rectangle r, Rectangle clip)
{
    bool hot = ui_hot(r) && CheckCollisionPointRec(ui.mouse, clip);
    bool live = v->state == JS_RUNNING || v->state == JS_PAUSED;
    if (v->id == expanded) rrect(r, 8, T.ghost_hover);
    else if (hot) rrect(r, 8, with_alpha(T.ghost_hover, .6f));
    state_icon(v, r.x + 18, r.y + 18);
    /* right side: buttons for live / queued jobs, else elapsed */
    float bx = r.x + r.width - 8;
    bool clicked_btn = false;
    if (live || v->state == JS_QUEUED) {
        bx -= 26;
        Rectangle sb = { bx, r.y + 5, 26, 26 };
        if (btn_ghost_icon(sb, ICON_SQUARE, 14, v->state == JS_QUEUED ? "Remove from the queue" : "Stop this job", false, false)) { jobs_cancel(v->id); clicked_btn = true; }
        if (CheckCollisionPointRec(ui.mouse, sb)) clicked_btn |= ui.lrel;
        if (live) {
            bx -= 28;
            Rectangle pb = { bx, r.y + 5, 26, 26 };
            bool paused = v->state == JS_PAUSED;
            if (btn_ghost_icon(pb, paused ? ICON_PLAY : ICON_PAUSE, 14, paused ? "Resume (SIGCONT)" : "Pause (SIGSTOP the ffmpeg / realesrgan process group)", false, paused)) {
                jobs_pause(v->id, !paused); clicked_btn = true;
            }
            if (CheckCollisionPointRec(ui.mouse, pb)) clicked_btn |= ui.lrel;
        }
    }
    char right[48] = "";
    double el = v->t_start > 0 ? ((v->t_end > 0 ? v->t_end : now_s()) - v->t_start) : -1;
    char es[24] = ""; if (el >= 0) fmt_elapsed(el, es, sizeof es);
    if (live && v->progress >= 0) snprintf(right, sizeof right, "%d%% · %s", (int)v->progress, es);
    else if (live) snprintf(right, sizeof right, "%s", es);
    else if (v->state == JS_DONE) snprintf(right, sizeof right, "%s%s%s", es, v->outputs ? " · " : "", v->outputs ? TextFormat("%d out", v->outputs) : "");
    else if (v->state == JS_FAILED) snprintf(right, sizeof right, "failed%s%s", es[0] ? " · " : "", es);
    else if (v->state == JS_CANCELLED) snprintf(right, sizeof right, "cancelled");
    else snprintf(right, sizeof right, "queued");
    float rw = text_w(F_REG, 10, right);
    text_line(F_REG, 10, right, bx - 8 - rw, r.y + 4, 28, v->state == JS_FAILED ? T.red400 : T.fg_secondary);
    float tx = r.x + 34;
    text_trunc(F_MED, 12, v->label, tx, r.y + 4, 28, bx - 16 - rw - tx, T.fg_primary);
    /* second line: kind / inputs, progress for live jobs */
    if (live) progress_line((Rectangle){ tx, r.y + 34, r.width - (tx - r.x) - 12, 2 }, v->progress, v->state == JS_RUNNING);
    else text_line(F_REG, 10, TextFormat("%s · %d input%s", state_name(v->state), v->n_inputs, v->n_inputs == 1 ? "" : "s"),
                   tx, r.y + 26, 14, with_alpha(T.fg_secondary, .8f));
    if (hot && !clicked_btn && ui_clicked(r) && ui.mouse.y < r.y + 44) expanded = expanded == v->id ? -1 : v->id;
    if (v->id != expanded) return;
    float y = r.y + 44;
    Font fo = font_get(F_REG, 10);
    DrawTextEx(fo, "COMMAND", (Vector2){ tx, y + 2 }, 10 * 1.2109375f, 0.25f, T.fg_secondary);
    y += 18;
    float ch = fminf(4 * 14, text_wrap(F_MONO, 10, v->cmd[0] ? v->cmd : "—", 0, 0, r.width - 24, 14, BLANK, false));
    BeginScissorMode((int)(r.x + 12), (int)y, (int)(r.width - 24), (int)ch);
    text_wrap(F_MONO, 10, v->cmd[0] ? v->cmd : "—", r.x + 12, y, r.width - 24, 14, T.fg_primary, true);
    EndScissorMode();
    BeginScissorMode((int)clip.x, (int)clip.y, (int)clip.width, (int)clip.height);
    if (v->cmd[0]) ui_tooltip((Rectangle){ r.x + 12, y, r.width - 24, ch }, "Command line of the last step (also in jobs.log)");
    y += ch + 6;
    DrawTextEx(fo, "LOG (LAST LINES)", (Vector2){ tx, y + 2 }, 10 * 1.2109375f, 0.25f, T.fg_secondary);
    y += 18;
    /* last 6 non-empty lines of the tail */
    const char *lines[6]; int nl = 0;
    char buf[sizeof v->tail]; str_copy(buf, sizeof buf, v->tail);
    for (char *p = buf + strlen(buf); p > buf && nl < 6;) {
        while (p > buf && (p[-1] == '\n' || p[-1] == ' ')) *--p = 0;
        char *s = p; while (s > buf && s[-1] != '\n') s--;
        if (*s) lines[nl++] = s;
        p = s;
    }
    if (!nl) text_line(F_MONO, 10, "—", r.x + 12, y, 14, T.fg_secondary);
    for (int i = nl - 1, k = 0; i >= 0; i--, k++)
        text_trunc(F_MONO, 10, lines[i], r.x + 12, y + k * 14, 14, r.width - 24, v->state == JS_FAILED && i == 0 ? T.red400 : T.fg_secondary);
}

void jobs_panel_draw(void)
{
    draw_pill();
    if (!app.jobs_open || !pill_shown) return;
    ui.cur_layer = L_MENU;
    float w = fminf(420, view.rect.width - 32);
    float rx = right_edge();
    int nrun = 0, nq = 0, nfin = 0, npause = 0;
    for (int i = 0; i < nviews; i++) {
        if (views[i].kind == JOB_HEALTH) continue;
        if (views[i].state == JS_RUNNING || views[i].state == JS_PAUSED) { nrun++; npause += views[i].state == JS_PAUSED; }
        else if (views[i].state == JS_QUEUED) nq++;
        else nfin++;
    }
    float content = 0;
    for (int i = 0; i < nviews; i++) if (views[i].kind != JOB_HEALTH) content += row_height(&views[i], w - 16) + 2;
    float maxh = view.rect.height - (pill.y + pill.height + 8) - 90;
    float h = 48 + fminf(fmaxf(content, 40), maxh) + 8;
    Rectangle r = { roundf(rx - w), pill.y + pill.height + 8, w, h };
    ui_region(r, L_MENU);
    if (ui.lpress && ui.hover_layer < L_MENU && !CheckCollisionPointRec(ui.mouse, pill)) { app.jobs_open = false; return; }
    shadow_lg(r, 12);
    rrect_border(r, 12, T.border_l1, T.surface_inset);
    text_line(F_MED, 14, "Jobs", r.x + 14, r.y, 48, T.fg_primary);
    char sum[96]; snprintf(sum, sizeof sum, "%d %s · %d queued · %d finished", nrun, npause ? "paused" : "running", nq, nfin);
    text_trunc(F_REG, 10, sum, r.x + 14 + text_w(F_MED, 14, "Jobs") + 10, r.y, 48, w - 200, T.fg_secondary);
    float bx = r.x + w - 10 - 26;
    if (btn_ghost_icon((Rectangle){ bx, r.y + 11, 26, 26 }, ICON_X, 14, "Close", false, false)) { app.jobs_open = false; return; }
    bx -= 30;
    if (btn_ghost_icon((Rectangle){ bx, r.y + 11, 26, 26 }, ICON_TRASH_2, 14, "Clear finished jobs from the list", nfin == 0, false)) jobs_clear_history();
    bx -= 30;
    if (btn_ghost_icon((Rectangle){ bx, r.y + 11, 26, 26 }, ICON_SQUARE, 14, "Stop all (running and queued)", nrun + nq == 0, false)) jobs_cancel_all();
    DrawRectangle((int)r.x + 1, (int)(r.y + 47), (int)w - 2, 1, T.border_l1);

    Rectangle list = { r.x + 8, r.y + 52, w - 16, h - 52 - 4 };
    if (ui_hot(list)) pscroll -= ui.wheel * 60;
    if (pscroll > content - list.height) pscroll = content - list.height;
    if (pscroll < 0) pscroll = 0;
    if (content <= 0) text_center(F_REG, 12, "No jobs yet", (Rectangle){ list.x, list.y + 8, list.width, 20 }, T.fg_secondary);
    BeginScissorMode((int)list.x, (int)list.y, (int)list.width, (int)list.height);
    float y = list.y - pscroll;
    for (int i = 0; i < nviews; i++) {
        if (views[i].kind == JOB_HEALTH) continue;
        float rh = row_height(&views[i], list.width);
        if (y + rh >= list.y && y <= list.y + list.height) draw_row(&views[i], (Rectangle){ list.x, y, list.width, rh }, list);
        y += rh + 2;
    }
    EndScissorMode();
    ui.busy = ui.busy || nrun > 0;
}
