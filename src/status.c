/* Job status card — used when the app is built without the terminal panel (default).
 * Receives the same log stream the terminal would (terminal_feed / terminal_writeln),
 * keeps it in <project>/jobs.log, and shows at the top-right of the canvas (under the jobs indicator):
 *   failed   → red card with the last error lines; stays until dismissed; "Open log"
 *   finished → short confirmation with the number of outputs added */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr int RECENT = 8;

static FILE *job_log;
static char  cur[512]; static int cur_len;     /* line being assembled (ANSI stripped) */
static bool  cur_bad;                          /* line printed in red (BAD) */
static bool  cur_cancel;
static int   esc_state; static char esc_buf[32]; static int esc_len;
static char  recent[RECENT][256]; static int nrecent;   /* last committed non-empty lines */
static char  live[256];                        /* last \r-progress or committed line, for the card */
static bool  job_failed, job_cancelled;
static char  fail_lines[3][256]; static int nfail;

typedef enum { S_IDLE, S_DONE, S_FAILED } SState;
static SState state;
static char   s_title[160];
static char   s_lines[3][256]; static int s_nlines;
static double s_time;

/* jobs.log lives in the current project's folder (appended; reopened when the project changes) */
static char log_dir[PATH_MAX];
static void log_path(char *out, size_t cap) { snprintf(out, cap, "%s/jobs.log", outputs_dir()); }

static void log_sync(void)
{
    const char *d = outputs_dir();
    if (job_log && !strcmp(d, log_dir)) return;
    if (job_log) { fclose(job_log); job_log = nullptr; }
    str_copy(log_dir, sizeof log_dir, d);
    if (!app.project_dir[0]) return;   /* no project yet (start screen): nothing to log into */
    char p[PATH_MAX + 16]; log_path(p, sizeof p);
    ensure_dir(d);
    job_log = fopen(p, "a");
}

void terminal_init(void) { log_sync(); }

void terminal_clear(void) { nrecent = 0; live[0] = 0; }

static void commit_line(bool newline)
{
    cur[cur_len] = 0;
    if (newline) log_sync();
    if (job_log && newline) { fputs(cur, job_log); fputc('\n', job_log); fflush(job_log); }
    if (cur_len) str_copy(live, sizeof live, cur);
    if (newline && cur_len) {
        bool is_exit = !strncmp(cur, "exit ", 5);
        if (!is_exit) {
            if (nrecent == RECENT) { memmove(recent[0], recent[1], sizeof recent[0] * (RECENT - 1)); nrecent--; }
            str_copy(recent[nrecent++], sizeof recent[0], cur);
        }
        if (cur_cancel || !strcmp(cur, "(cancelled)")) job_cancelled = true;
        else if (cur_bad) {
            if (!job_failed) {                   /* remember the context of the first failure */
                nfail = 0;
                int from = nrecent - (is_exit ? 3 : 2); if (from < 0) from = 0;
                for (int i = from; i < nrecent && nfail < 3; i++) str_copy(fail_lines[nfail++], sizeof fail_lines[0], recent[i]);
                if (is_exit && nfail < 3) str_copy(fail_lines[nfail++], sizeof fail_lines[0], cur);
            }
            job_failed = true;
        }
    }
    cur_len = 0; cur_bad = cur_cancel = false;
}

static void sgr(const char *params)
{
    /* any 31 (red) marks the line as an error; 33 alone on "(cancelled)" is handled by text */
    const char *p = params;
    while (*p) {
        int v = atoi(p);
        if (v == 31) cur_bad = true;
        while (*p && *p != ';') p++;
        if (*p == ';') p++;
    }
}

void terminal_feed(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (esc_state == 1) { if (c == '[') { esc_state = 2; esc_len = 0; } else esc_state = 0; continue; }
        if (esc_state == 2) {
            if (c >= 0x40 && c <= 0x7e) { esc_buf[esc_len] = 0; if (c == 'm') sgr(esc_buf); esc_state = 0; }
            else if (esc_len < (int)sizeof esc_buf - 1) esc_buf[esc_len++] = (char)c;
            continue;
        }
        if (c == 0x1b) { esc_state = 1; continue; }
        if (c == '\n') { commit_line(true); continue; }
        if (c == '\r') { if (i + 1 < n && s[i + 1] == '\n') continue; commit_line(false); continue; }
        if (c < 0x20 && c != '\t') continue;
        if (cur_len < (int)sizeof cur - 1) cur[cur_len++] = (char)c;
    }
}

void terminal_writeln(const char *s) { terminal_feed(s, strlen(s)); terminal_feed("\n", 1); }

void status_job_done(const Job *j, int outputs)
{
    if (cur_len) commit_line(true);
    if (job_failed && !job_cancelled) {
        state = S_FAILED;
        snprintf(s_title, sizeof s_title, "%s failed", j->kind == JOB_HEALTH ? "Health check" : j->label);
        s_nlines = nfail;
        for (int i = 0; i < nfail; i++) str_copy(s_lines[i], sizeof s_lines[0], fail_lines[i]);
        s_time = GetTime();
    } else if (job_cancelled) {
        state = S_DONE; snprintf(s_title, sizeof s_title, "%s cancelled", j->label); s_nlines = 0; s_time = GetTime();
    } else if (j->kind != JOB_HEALTH) {
        state = S_DONE;
        if (outputs > 0) snprintf(s_title, sizeof s_title, "%s finished · %d output%s added", j->label, outputs, outputs == 1 ? "" : "s");
        else snprintf(s_title, sizeof s_title, "%s finished", j->label);
        s_nlines = 0;
        if (j->kind == JOB_IMG2C || j->kind == JOB_VECTORIZE || j->kind == JOB_EXTRACT || j->kind == JOB_CONVERT) {
            s_nlines = 1; str_copy(s_lines[0], sizeof s_lines[0], live);   /* where it was written */
        }
        s_time = GetTime();
    }
    job_failed = job_cancelled = false; nfail = 0; nrecent = 0; live[0] = 0;
}

static void open_log(void)
{
    char p[PATH_MAX + 16]; log_path(p, sizeof p);
    desktop_open(p);
}

void status_draw(void)
{
    ui.cur_layer = L_HUD;
    char label[64]; float prog = -1; JobKind kind = JOB_COMMAND;
    bool running = jobs_snapshot(label, sizeof label, &prog, &kind);
    if (running && kind == JOB_HEALTH) running = false;
    if (state == S_DONE && GetTime() - s_time > 5) state = S_IDLE;
    if (!running && state == S_IDLE) return;

    const float W = fminf(340, view.rect.width - 32), PAD = 12;
    float x0 = view.rect.x + view.rect.width - 16 - W, y0 = view.rect.y + 16;

    /* progress of running / queued jobs lives in the jobs indicator (jobsui.c) above this card */
    if (running && state == S_DONE) return;   /* the next job already started; skip the confirmation */
    if (app.jobs_open) return;                /* the details panel shows the same information */
    y0 = jobs_indicator_bottom();
    if (state == S_IDLE) return;

    bool fail = state == S_FAILED;
    float lh = 15, tw = W - PAD - 26 - PAD - 26;
    float body = 0;
    for (int i = 0; i < s_nlines; i++) body += text_wrap(F_MONO, 10, s_lines[i], 0, 0, W - 2 * PAD - 26, lh, T.fg_secondary, false);
    float h = 8 + 24 + (body > 0 ? body + 4 : 0) + (fail ? 32 : 0) + 8;
    Rectangle r = { x0, y0, W, h };
    ui_region(r, L_HUD);
    shadow_lg(r, 12);
    rrect_border(r, 12, fail ? with_alpha(T.red500, .4f) : T.border_l1, T.surface_inset);
    icon(fail ? ICON_CIRCLE_X : ICON_CIRCLE_CHECK, 16, r.x + PAD, r.y + 12, fail ? T.red400 : T.green400);
    text_trunc(F_MED, 12, s_title, r.x + PAD + 26, r.y + 8, 24, tw, T.fg_primary);
    if (btn_ghost_icon((Rectangle){ r.x + W - PAD - 22, r.y + 9, 22, 22 }, ICON_X, 14, "Dismiss", false, false)) state = S_IDLE;
    float y = r.y + 32;
    for (int i = 0; i < s_nlines; i++)
        y += text_wrap(F_MONO, 10, s_lines[i], r.x + PAD + 26, y, W - 2 * PAD - 26, lh, fail ? T.red400 : T.fg_secondary, true);
    if (fail) {
        Rectangle ob = { r.x + PAD + 26, r.y + h - 8 - 28, 96, 28 };
        if (btn_outline(ob, ICON_EXTERNAL_LINK, "Open log", false, false)) open_log();
        ui_tooltip(ob, "Full job output (jobs.log in the project folder)");
    } else ui.busy = true;   /* keep ticking so the confirmation fades on time */
}
