/* Terminal panel (components/TerminalPanel.tsx): xterm-like log with ANSI colours,
 * \r progress overwrite, wrapping, scrollback, reference chips and the command input. */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr int SCROLLBACK = 5000;
constexpr int TERM_PX = 12;           /* fontSize 12 */
constexpr float TERM_LH = 12 * 1.4f;  /* lineHeight 1.4 */

typedef struct { char *s; int len, cap; int cells; } TLine;

static TLine lines[SCROLLBACK];
static int head, count;           /* ring buffer */
static int color = -1;            /* current fg: -1 default, 0..15 ansi */
static bool pending_cr;
static int esc_state; static char esc_buf[32]; static int esc_len;
static float scroll_rows;         /* rows scrolled up from bottom */
static TextField input;
static char history[100][1024]; static int nhistory, hist_idx;
static int sel_a = -1, sel_b = -1; static bool selecting;
static float char_w;
static int last_cols = 80;

static const char *WELCOME[] = {
    "FFmpeg Studio terminal",
    "Click canvas nodes to insert {{0}}, {{1}}, ... into the command.",
    "Example: ffprobe -hide_banner {{0}}",
    "Example: ffmpeg -i {{0}} -vf \"scale=640:-1\" -y preview.mp4",
    "Successful outputs are added to the canvas automatically.",
    "",
};

static TLine *line_at(int i) { return &lines[(head + i) % SCROLLBACK]; }

static TLine *new_line(void)
{
    if (count == SCROLLBACK) { head = (head + 1) % SCROLLBACK; count--; }
    TLine *l = line_at(count++);
    l->len = 0; l->cells = 0;
    if (!l->s) { l->cap = 128; l->s = malloc((size_t)l->cap); }
    l->s[0] = 0;
    if (color >= 0) {   /* carry colour state over line breaks */
        l->s[l->len++] = 1; l->s[l->len++] = (char)(color + 2); l->s[l->len] = 0;
    }
    if (scroll_rows > 0) scroll_rows += 1;   /* keep the view anchored when scrolled up */
    return l;
}

static TLine *cur_line(void) { return count ? line_at(count - 1) : new_line(); }

static void put_bytes(TLine *l, const char *b, int n)
{
    if (l->len + n + 1 > l->cap) { l->cap = (l->len + n + 1) * 2; l->s = realloc(l->s, (size_t)l->cap); }
    memcpy(l->s + l->len, b, (size_t)n);
    l->len += n; l->s[l->len] = 0;
}

static void set_color(int c)
{
    color = c;
    char m[2] = { 1, (char)(c < 0 ? 1 : c + 2) };
    put_bytes(cur_line(), m, 2);
}

static void handle_sgr(const char *params)
{
    int vals[8], nv = 0;
    const char *p = params;
    while (*p && nv < 8) { vals[nv++] = atoi(p); while (*p && *p != ';') p++; if (*p == ';') p++; }
    if (nv == 0) vals[nv++] = 0;
    for (int i = 0; i < nv; i++) {
        int v = vals[i];
        if (v == 0 || v == 39) set_color(-1);
        else if (v >= 30 && v <= 37) set_color(v - 30);
        else if (v >= 90 && v <= 97) set_color(v - 90 + 8);
    }
}

void terminal_feed(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (esc_state == 1) {
            if (c == '[') { esc_state = 2; esc_len = 0; } else esc_state = 0;
            continue;
        }
        if (esc_state == 2) {
            if ((c >= '0' && c <= '9') || c == ';' || c == '?') {
                if (esc_len < (int)sizeof esc_buf - 1) esc_buf[esc_len++] = (char)c;
            } else {
                esc_buf[esc_len] = 0;
                if (c == 'm') handle_sgr(esc_buf);
                else if (c == 'K' && pending_cr) { /* erase line after CR */ }
                esc_state = 0;
            }
            continue;
        }
        if (c == 0x1b) { esc_state = 1; continue; }
        if (c == '\n') { pending_cr = false; new_line(); continue; }
        if (c == '\r') { pending_cr = true; continue; }
        if (c == '\t') { put_bytes(cur_line(), "    ", 4); cur_line()->cells += 4; continue; }
        if (c < 0x20 || c == 0x7f) continue;
        if (pending_cr) {   /* ffmpeg progress: \r then a fresh status line replaces the old one */
            TLine *l = cur_line();
            l->len = 0; l->cells = 0; l->s[0] = 0;
            if (color >= 0) { char m[2] = { 1, (char)(color + 2) }; put_bytes(l, m, 2); }
            pending_cr = false;
        }
        TLine *l = cur_line();
        put_bytes(l, (const char *)&s[i], 1);
        if ((c & 0xC0) != 0x80) l->cells++;
    }
    ui.busy = true;
}

void terminal_writeln(const char *s)
{
    terminal_feed(s, strlen(s));
    terminal_feed("\n", 1);
}

static void welcome(void)
{
    for (size_t i = 0; i < sizeof WELCOME / sizeof WELCOME[0]; i++) terminal_writeln(WELCOME[i]);
    if (app.ffmpeg_version[0]) terminal_writeln(TextFormat("\x1b[32m●\x1b[0m %s", app.ffmpeg_version));
}

void terminal_init(void) { welcome(); }

void terminal_clear(void)
{
    for (int i = 0; i < count; i++) line_at(i)->len = 0;
    count = 0; head = 0; color = -1; scroll_rows = 0; sel_a = sel_b = -1;
    welcome();
}

const char *terminal_command(void) { return input.buf; }

bool terminal_has_reference(int index)
{
    char tok[32]; snprintf(tok, sizeof tok, "{{%d}}", index);
    return strstr(input.buf, tok) != nullptr;
}

void terminal_focus(void) { ui.focus = &input; }

void terminal_insert_reference(int index)
{
    char tok[40];
    if (terminal_has_reference(index)) return;
    size_t len = strlen(input.buf);
    int at = input.cursor;
    if (ui.focus != &input) at = (int)len;     /* commandSelection is null until the input was used */
    bool spacer = len > 0 && (at == 0 ? false : input.buf[at - 1] != ' ');
    snprintf(tok, sizeof tok, "%s{{%d}}", spacer ? " " : "", index);
    size_t tl = strlen(tok);
    if (len + tl >= sizeof input.buf) return;
    memmove(input.buf + at + tl, input.buf + at, len - (size_t)at + 1);
    memcpy(input.buf + at, tok, tl);
    input.cursor = input.anchor = at + (int)tl;
    terminal_focus();
}

void terminal_toggle_reference(int index)
{
    char tok[32]; snprintf(tok, sizeof tok, "{{%d}}", index);
    char *p = strstr(input.buf, tok);
    if (!p) { terminal_insert_reference(index); return; }
    size_t tl = strlen(tok);
    memmove(p, p + tl, strlen(p + tl) + 1);
    /* .replace(/\s{2,}/g, ' ').trim() */
    char tmp[1024]; size_t n = 0; bool sp = false;
    for (char *q = input.buf; *q; q++) {
        if (*q == ' ' || *q == '\t') { if (!sp && n) tmp[n++] = ' '; sp = true; }
        else { tmp[n++] = *q; sp = false; }
    }
    while (n && tmp[n - 1] == ' ') n--;
    tmp[n] = 0;
    tf_set(&input, tmp);
}

/* ------------------------------------------------------------------ run command */
static char **tokenize(const char *cmd, int *argc)
{
    int cap = 16, n = 0;
    char **v = malloc(sizeof(char *) * (size_t)cap);
    const char *p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char buf[4096]; size_t bl = 0; char q = 0;
        while (*p && (q || (*p != ' ' && *p != '\t'))) {
            if (!q && (*p == '"' || *p == '\'')) { q = *p++; continue; }
            if (q && *p == q) { q = 0; p++; continue; }
            if (*p == '\\' && p[1] && q != '\'') { p++; }
            if (bl < sizeof buf - 1) buf[bl++] = *p;
            p++;
        }
        buf[bl] = 0;
        if (n + 2 > cap) { cap *= 2; v = realloc(v, sizeof(char *) * (size_t)cap); }
        v[n++] = strdup(buf);
    }
    v[n] = nullptr;
    *argc = n;
    return v;
}

static char *substitute(const char *tok, char paths[][PATH_MAX], int np)
{
    size_t cap = strlen(tok) + 1;
    for (int i = 0; i < np; i++) cap += strlen(paths[i]) * 4;
    char *out = malloc(cap + 64), *o = out;
    const char *p = tok;
    while (*p) {
        if (p[0] == '{' && p[1] == '{') {
            const char *e = strstr(p, "}}");
            if (e) {
                char key[32]; size_t kl = (size_t)(e - p - 2);
                if (kl < sizeof key) {
                    memcpy(key, p + 2, kl); key[kl] = 0;
                    int idx = -1;
                    if (!strcmp(key, "input")) idx = 0;
                    else { char *end; long v = strtol(key, &end, 10); if (*key && !*end) idx = (int)v; }
                    if (idx >= 0 && idx < np) { size_t l = strlen(paths[idx]); memcpy(o, paths[idx], l); o += l; p = e + 2; continue; }
                    if (!strcmp(key, "input")) { p = e + 2; continue; }
                }
            }
        }
        *o++ = *p++;
    }
    *o = 0;
    return out;
}

static void run_command(void)
{
    char cmd[1024];
    str_copy(cmd, sizeof cmd, input.buf);
    char *s = cmd; while (*s == ' ') s++;
    size_t l = strlen(s); while (l && s[l - 1] == ' ') s[--l] = 0;
    if (!*s) return;

    int ids[MAX_JOB_INPUTS], np = input_entries(ids, MAX_JOB_INPUTS);
    static char paths[MAX_JOB_INPUTS][PATH_MAX];
    for (int i = 0; i < np; i++) str_copy(paths[i], PATH_MAX, node_by_id(ids[i])->path);

    /* history (terminalStore.pushHistory) */
    for (int i = 0; i < nhistory; i++)
        if (!strcmp(history[i], s)) { memmove(history[i], history[i + 1], sizeof history[0] * (size_t)(nhistory - i - 1)); nhistory--; break; }
    if (nhistory == 100) { memmove(history[0], history[1], sizeof history[0] * 99); nhistory--; }
    str_copy(history[nhistory++], sizeof history[0], s);
    hist_idx = nhistory;

    terminal_writeln("");
    terminal_writeln(TextFormat("\x1b[36m$\x1b[0m %s", s));

    int argc;
    char **toks = tokenize(s, &argc);
    if (argc == 0) { free(toks); return; }
    for (int i = 0; i < argc; i++) { char *n = substitute(toks[i], paths, np); free(toks[i]); toks[i] = n; }
    for (int i = 0; i < argc; i++)
        if (strstr(toks[i], "{{")) terminal_writeln(TextFormat("\x1b[33mwarning:\x1b[0m unresolved reference in '%s' (select the node first)", toks[i]));

    Job *j = job_new(JOB_COMMAND, "Running");
    str_copy(j->command, sizeof j->command, s);
    j->argv = toks;
    for (int i = 0; i < np; i++) {
        Node *n = node_by_id(ids[i]);
        char tok[32]; snprintf(tok, sizeof tok, "{{%d}}", i);
        bool referenced = strstr(s, tok) || (i == 0 && strstr(s, "{{input}}"));
        if (n && referenced) {
            job_add_input_node(j, n);
            if (j->cur_duration <= 0) j->cur_duration = n->duration;
        }
    }
    job_submit(j);
    tf_set(&input, "");
    scroll_rows = 0;
}

/* ------------------------------------------------------------------ drawing */
static int line_rows(const TLine *l, int cols) { int c = l->cells; return c <= 0 ? 1 : (c + cols - 1) / cols; }

static void draw_line(const TLine *l, float x, float y, int cols, int first_row, int max_rows, float lh, Font f, float fs)
{
    Color c = T.term_fg;
    int cell = 0;
    for (int i = 0; i < l->len;) {
        unsigned char b = (unsigned char)l->s[i];
        if (b == 1 && i + 1 < l->len) {
            int v = (unsigned char)l->s[i + 1];
            c = v == 1 ? T.term_fg : T.ansi[(v - 2) & 15];
            i += 2; continue;
        }
        int sz = 1;
        int cp = GetCodepointNext(l->s + i, &sz);
        int row = cell / cols, col = cell % cols;
        if (row >= first_row && row < first_row + max_rows && cp != ' ')
            DrawTextCodepoint(f, cp, (Vector2){ roundf(x + col * char_w), roundf(y + (row - first_row) * lh + (lh - fs) * .5f) }, fs, c);
        cell++;
        i += sz;
    }
}

static void copy_selection(int cols)
{
    if (sel_a < 0) return;
    int a = sel_a < sel_b ? sel_a : sel_b, b = sel_a < sel_b ? sel_b : sel_a;
    size_t cap = 4096, n = 0; char *out = malloc(cap);
    int row = 0;
    for (int i = 0; i < count; i++) {
        TLine *l = line_at(i);
        int r = line_rows(l, cols);
        if (row + r > a && row <= b) {
            for (int k = 0; k < l->len; k++) {
                if (l->s[k] == 1) { k++; continue; }
                if (n + 2 >= cap) { cap *= 2; out = realloc(out, cap); }
                out[n++] = l->s[k];
            }
            out[n++] = '\n';
        }
        row += r;
    }
    out[n] = 0;
    SetClipboardText(out);
    free(out);
}

void terminal_draw(Rectangle r)
{
    bool running = jobs_running();
    ui_region(r, L_HUD);
    DrawRectangleRec(r, T.surface_inset);
    DrawRectangle((int)r.x, (int)r.y, 1, (int)r.height, T.border_l1);   /* border-l */

    /* header h-12 */
    Rectangle hdr = { r.x + 1, r.y, r.width - 1, 48 };
    DrawRectangle((int)hdr.x, (int)(hdr.y + 47), (int)hdr.width, 1, T.border_l1);
    icon(ICON_TERMINAL, 16, hdr.x + 16, hdr.y + 16, T.fg_secondary);
    text_line(F_MED, 14, "Terminal", hdr.x + 40, hdr.y, 48, T.fg_primary);
    if (running) {
        float tw = text_w(F_MED, 14, "Terminal");
        spinner(hdr.x + 40 + tw + 8 + 7, hdr.y + 24, 14, T.fg_secondary);
        int q = jobs_queued();
        if (q > 0) text_line(F_REG, 10, TextFormat("+%d queued", q), hdr.x + 40 + tw + 26, hdr.y, 48, T.fg_secondary);
    }
    float bx = hdr.x + hdr.width - 16 - 28;
    if (btn_ghost_icon((Rectangle){ bx, hdr.y + 10, 28, 28 }, ICON_PANEL_RIGHT_CLOSE, 16, "Hide terminal", false, false)) {
        app.terminal_open = false; settings_save();
    }
    bx -= 32;
    if (btn_ghost_icon((Rectangle){ bx, hdr.y + 10, 28, 28 }, ICON_TRASH_2, 16, "Clear terminal", false, false)) terminal_clear();
    if (running) {
        bx -= 32;
        if (btn_ghost_icon((Rectangle){ bx, hdr.y + 10, 28, 28 }, ICON_SQUARE, 16, "Stop job (and clear queue)", false, false)) {
            jobs_cancel_all();
            terminal_writeln("\x1b[33m(cancelled)\x1b[0m");
        }
    }

    /* chips + form at the bottom */
    int tokens[64], nt = 0;
    for (const char *p = input.buf; (p = strstr(p, "{{")) && nt < 64; p += 2) {
        char *end; long v = strtol(p + 2, &end, 10);
        if (end != p + 2 && end[0] == '}' && end[1] == '}') {
            bool dup = false;
            for (int i = 0; i < nt; i++) if (tokens[i] == v) dup = true;
            if (!dup) tokens[nt++] = (int)v;
        }
    }
    for (int i = 1; i < nt; i++) for (int k = i; k > 0 && tokens[k] < tokens[k - 1]; k--) { int t = tokens[k]; tokens[k] = tokens[k - 1]; tokens[k - 1] = t; }

    float form_h = 69;
    int ids[1024], ne = input_entries(ids, 1024);
    /* lay chips out (flex-wrap gap-1.5 px-3 pb-2) */
    float chips_h = 0;
    Rectangle chip_r[64];
    if (nt) {
        float cx = r.x + 1 + 12, cy = 0, maxx = r.x + r.width - 12;
        for (int i = 0; i < nt; i++) {
            const char *label = tokens[i] < ne ? TextFormat("{{%d}} %s", tokens[i], node_by_id(ids[tokens[i]])->name) : TextFormat("{{%d}}", tokens[i]);
            float w = fminf(text_w(F_MONO, 10, label) + 16, r.width - 26);
            if (cx + w > maxx && cx > r.x + 13) { cx = r.x + 13; cy += 19 + 6; }
            chip_r[i] = (Rectangle){ cx, cy, w, 19 };
            cx += w + 6;
        }
        chips_h = cy + 19 + 8;
    }
    float log_bottom = r.y + r.height - form_h - chips_h;
    for (int i = 0; i < nt; i++) {
        Rectangle cr = chip_r[i]; cr.y += log_bottom;
        bool hot = ui_hot(cr);
        rrect_border(cr, 6, hot ? T.accent : T.border_l1, T.surface_inset);
        const char *label = tokens[i] < ne ? TextFormat("{{%d}} %s", tokens[i], node_by_id(ids[tokens[i]])->name) : TextFormat("{{%d}}", tokens[i]);
        text_trunc(F_MONO, 10, label, cr.x + 8, cr.y, 19, cr.width - 16, hot ? T.fg_primary : T.fg_secondary);
        if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
        if (ui_clicked(cr) && tokens[i] < ne) select_only(ids[tokens[i]]);
    }

    /* form */
    Rectangle form = { r.x + 1, r.y + r.height - form_h, r.width - 1, form_h };
    DrawRectangle((int)form.x, (int)form.y, (int)form.width, 1, T.border_l1);
    Rectangle box = { form.x + 12, form.y + 13, form.width - 24, 44 };
    bool focused = ui.focus == &input;
    rrect_border(box, 12, T.border_l1, T.surface_base);
    text_line(F_MONO, 12, "$", box.x + 13, box.y, box.height, T.fg_secondary);
    Rectangle play = { box.x + box.width - 13 - 26, box.y + 9, 26, 26 };
    Rectangle field = { box.x + 13 + 16, box.y + 1, play.x - 8 - (box.x + 29), box.height - 2 };
    bool submit = ui_text_field(&input, field, F_MONO, 12, "ffmpeg -i {{0}} ...", false);
    int dir;
    if (focused && ui_key_history(&dir) && nhistory) {
        if (dir < 0) hist_idx = hist_idx <= 0 ? 0 : hist_idx - 1;
        else hist_idx = hist_idx >= nhistory - 1 ? nhistory : hist_idx + 1;
        tf_set(&input, hist_idx >= nhistory ? "" : history[hist_idx]);
    }
    bool empty = true;
    for (const char *p = input.buf; *p; p++) if (*p != ' ') empty = false;
    bool hotp = ui_hot(play) && !empty;
    if (hotp) { rrect(play, 8, T.ghost_hover); ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; }
    icon_center(ICON_PLAY, 14, play, empty ? with_alpha(T.fg_primary, .4f) : T.fg_primary);
    ui_tooltip(play, "Run command");
    if ((submit || (!empty && ui_clicked(play))) && !empty) run_command();

    /* log area: px-2 py-2 */
    Rectangle log = { r.x + 1 + 8, r.y + 48 + 8, r.width - 1 - 16, log_bottom - (r.y + 48 + 8) - 8 };
    Font f = font_get(F_MONO, TERM_PX);
    float fs = TERM_PX * 1.3f;
    if (char_w <= 0) char_w = MeasureTextEx(f, "M", fs, 0).x;
    int cols = (int)(log.width / char_w); if (cols < 10) cols = 10;
    last_cols = cols;
    int vis = (int)(log.height / TERM_LH);
    int total = 0;
    for (int i = 0; i < count; i++) total += line_rows(line_at(i), cols);
    /* drop the trailing empty line produced by the last \n (xterm shows the cursor there) */
    float max_scroll = (float)(total - vis); if (max_scroll < 0) max_scroll = 0;
    if (ui_hot(log) && ui.wheel != 0) scroll_rows += ui.wheel * 3;
    if (scroll_rows > max_scroll) scroll_rows = max_scroll;
    if (scroll_rows < 0) scroll_rows = 0;

    int top_row = total - vis - (int)scroll_rows;
    if (top_row < 0) top_row = 0;

    /* selection by row drag */
    if (ui_pressed(log)) { selecting = true; sel_a = sel_b = top_row + (int)((ui.mouse.y - log.y) / TERM_LH); }
    if (selecting && ui.ldown) {
        sel_b = top_row + (int)((ui.mouse.y - log.y) / TERM_LH);
        if (ui.mouse.y < log.y) scroll_rows += 0.5f;
        if (ui.mouse.y > log.y + log.height) scroll_rows -= 0.5f;
    }
    if (selecting && !ui.ldown) { selecting = false; if (sel_a == sel_b) sel_a = sel_b = -1; }
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    if (sel_a >= 0 && ctrl && key_pressed(KEY_C) && (ui.focus == nullptr || ui.focus == &input)) {
        if (ui.focus != &input || input.anchor == input.cursor) copy_selection(cols);
    }

    BeginScissorMode((int)log.x, (int)log.y, (int)log.width + 2, (int)log.height + 2);
    if (sel_a >= 0) {
        int a = sel_a < sel_b ? sel_a : sel_b, b = sel_a < sel_b ? sel_b : sel_a;
        for (int rr = a; rr <= b; rr++) {
            int vr = rr - top_row;
            if (vr < 0 || vr >= vis + 1) continue;
            DrawRectangleRec((Rectangle){ log.x, log.y + vr * TERM_LH, log.width, TERM_LH }, T.term_sel);
        }
    }
    int row = 0;
    for (int i = 0; i < count; i++) {
        TLine *l = line_at(i);
        int lr = line_rows(l, cols);
        if (row + lr > top_row && row < top_row + vis + 1) {
            int first = top_row > row ? top_row - row : 0;
            float y = log.y + (row + first - top_row) * TERM_LH;
            draw_line(l, log.x, y, cols, first, vis + 1, TERM_LH, f, fs);
        }
        row += lr;
        if (row > top_row + vis + 1) break;
    }
    /* xterm cursor on the last line (hollow while the input owns focus, no blink: zero idle CPU) */
    if (scroll_rows == 0 && count) {
        TLine *l = line_at(count - 1);
        int cell = l->cells, lr = line_rows(l, cols);
        int crow = total - lr + cell / cols - top_row;
        if (crow >= 0 && crow <= vis && !running)
            DrawRectangleLinesEx((Rectangle){ log.x + (cell % cols) * char_w, log.y + crow * TERM_LH + 1, char_w, TERM_LH - 2 },
                                 1, with_alpha(T.term_fg, .5f));
    }
    EndScissorMode();
    if (scroll_rows > 0) {   /* jump-to-bottom affordance */
        Rectangle jb = { log.x + log.width - 28, log_bottom - 34, 26, 26 };
        if (btn_ghost_icon(jb, ICON_CHEVRON_DOWN, 16, "Scroll to bottom", false, false)) scroll_rows = 0;
    }
}
