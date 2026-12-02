/* Start screen (full window): Create project (a name, saved under the config dir) and
 * Open project (folder browser: open or adopt in place), plus every project in the
 * config dir and the recent list (thumbnail cards or a compact list). Shown at startup
 * and from the project menu (Create / Open / Recent). Same look as the empty canvas card. */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

constexpr int MAX_PROJ = 128;
static ProjectInfo *projs; static int nprojs;
static Texture2D tex[MAX_PROJ]; static bool has_tex[MAX_PROJ], req[MAX_PROJ], failed[MAX_PROJ];
static int gen;   /* thumbnail request ids: gen * MAX_PROJ + index, so stale results are dropped */
static float scroll, scroll_to;
static int card_menu = -1; static Rectangle card_menu_at;   /* ⋯ menu of a project row/card */

static void free_thumbs(void)
{
    for (int i = 0; i < MAX_PROJ; i++) { if (has_tex[i]) UnloadTexture(tex[i]); has_tex[i] = req[i] = failed[i] = false; }
}

void start_rescan(void)
{
    if (!projs) projs = calloc(MAX_PROJ, sizeof *projs);
    free_thumbs();
    gen++;
    nprojs = project_list(projs, MAX_PROJ);
    scroll = scroll_to = 0;
}

void start_show(bool on)
{
    if (on == app.start_open) { if (on) start_rescan(); return; }
    app.start_open = on;
    if (on) {
        start_rescan();
        app.pop = POP_NONE; app.ctx = 0; app.settings_open = false; app.project_menu_open = false;
        if (app.gallery_open) shelf_gallery_set(false);

    } else {
        free_thumbs();
    }
}

void start_on_thumb(int id, Image img, bool ok)
{
    int g = id / MAX_PROJ, i = id % MAX_PROJ;
    if (g == gen && i >= 0 && i < MAX_PROJ && app.start_open) {
        if (ok) {
            if (has_tex[i]) UnloadTexture(tex[i]);
            tex[i] = LoadTextureFromImage(img);
            GenTextureMipmaps(&tex[i]);
            SetTextureFilter(tex[i], TEXTURE_FILTER_TRILINEAR);
            has_tex[i] = true;
        } else failed[i] = true;
    }
    if (img.data) UnloadImage(img);
}

static void when(time_t t, char *out, size_t cap)
{
    struct tm tm; localtime_r(&t, &tm);
    time_t now = time(nullptr); struct tm tn; localtime_r(&now, &tn);
    if (tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday) strftime(out, cap, "Today %H:%M", &tm);
    else if (tm.tm_year == tn.tm_year) strftime(out, cap, "%d %b %H:%M", &tm);
    else strftime(out, cap, "%d %b %Y", &tm);
}

static void path_home(const char *p, char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (home && home[0] && !strncmp(p, home, strlen(home)) && (p[strlen(home)] == '/' || p[strlen(home)] == 0))
        snprintf(out, cap, "~%s", p + strlen(home));
    else str_copy(out, cap, p);
}

static bool start_busy(void)
{
    return app.browser_open || project_delete_dialog_open() || project_create_dialog_open();
}

void start_draw(void)
{
    if (!app.start_open) return;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    Rectangle win = { 0, 0, sw, sh };
    bool esc = key_pressed(KEY_ESCAPE) && !start_busy();
    ui.cur_layer = L_HUD;
    ui_region(win, L_HUD);
    DrawRectangleRec(win, T.canvas_bg);

    float W = fminf(ui_f(920), sw - ui_f(64)), x0 = roundf((sw - W) / 2), y = ui_f(40);
    /* header: title, back */
    text_line(F_MED, 20, "FFmpeg Studio", x0, y, ui_f(32), T.fg_primary);
    if (app.project_dir[0]) {
        char back[180]; snprintf(back, sizeof back, "Back to “%s”", project_name());
        float bw = fminf(ui_f(260), text_w(F_MED, 12, back) + ui_f(44));
        if (btn_outline((Rectangle){ x0 + W - bw, y, bw, ui_f(32) }, ICON_ARROW_LEFT, back, false, false) ) { start_show(false); return; }
        ui_tooltip((Rectangle){ x0 + W - bw, y, bw, ui_f(32) }, "Esc");
    }
    y += ui_f(32 + 6);
    char cfg[PATH_MAX], shown[PATH_MAX];
    path_home(config_dir(), shown, sizeof shown);
    snprintf(cfg, sizeof cfg, "New projects are saved in %s. Opening a folder leaves its files where they are.", shown);
    text_line(F_REG, 12, cfg, x0, y, ui_f(24), T.fg_secondary);
    Rectangle eb = { x0 + W - ui_f(140), y - ui_f(2), ui_f(140), ui_f(28) };
    if (btn_outline(eb, ICON_IMAGE, "Empty canvas", false, false) && !start_busy()) { project_close(); start_show(false); return; }
    ui_tooltip(eb, "No project: nothing is saved, files are added from where they are");
    y += ui_f(24 + 16);

    /* Create / Open */
    float gap = ui_f(16), cw = (W - gap) / 2, ch = ui_f(100);
    Rectangle cc = { x0, y, cw, ch }, oc = { x0 + cw + gap, y, cw, ch };
    bool chot = ui_hot(cc) && !start_busy(), ohot = ui_hot(oc) && !start_busy();
    rrect_border(cc, ui_f(16), chot ? T.fg_secondary : T.border_l1, T.surface_inset);
    rrect_border(oc, ui_f(16), ohot ? T.fg_secondary : T.border_l1, T.surface_inset);
    icon(ICON_FOLDER_PLUS, 20, cc.x + ui_f(20), cc.y + ui_f(18), T.fg_primary);
    icon(ICON_FOLDER_OPEN, 20, oc.x + ui_f(20), oc.y + ui_f(18), T.fg_primary);
    text_line(F_MED, 14, "Create project", cc.x + ui_f(52), cc.y + ui_f(12), ui_f(26), T.fg_primary);
    text_line(F_MED, 14, "Open project", oc.x + ui_f(52), oc.y + ui_f(12), ui_f(26), T.fg_primary);
    text_trunc(F_REG, 11, "Type a name. It’s created in the folder above.",
               cc.x + ui_f(52), cc.y + ui_f(40), ui_f(20), cw - ui_f(64), T.fg_secondary);
    text_trunc(F_REG, 11, "Pick a folder: a project opens, or it becomes one.",
               oc.x + ui_f(52), oc.y + ui_f(40), ui_f(20), cw - ui_f(64), T.fg_secondary);
    Rectangle cb = { cc.x + cw - ui_f(16) - ui_f(108), cc.y + ch - ui_f(16) - ui_f(30), ui_f(108), ui_f(30) };
    Rectangle ob = { oc.x + cw - ui_f(16) - ui_f(108), oc.y + ch - ui_f(16) - ui_f(30), ui_f(108), ui_f(30) };
    bool create_it = btn_primary(cb, "Create…", false);
    bool open_it = btn_outline(ob, ICON_NONE, "Open…", false, false);
    ui_tooltip(cb, "Ctrl+N");
    ui_tooltip(ob, "Ctrl+O  ·  Enter");
    if (chot && !CheckCollisionPointRec(ui.mouse, cb)) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; if (ui_clicked(cc)) create_it = true; }
    if (ohot && !CheckCollisionPointRec(ui.mouse, ob)) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; if (ui_clicked(oc)) open_it = true; }
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    if (!ui.focus && !start_busy() && !ctrl && (key_pressed(KEY_ENTER) || key_pressed(KEY_KP_ENTER))) open_it = true;
    if (!ui.focus && !start_busy() && ctrl && !shift && key_pressed(KEY_O)) open_it = true;
    if (create_it) { project_create_prompt(); return; }
    if (open_it) { browser_open(2); return; }
    y += ch + ui_f(28);

    /* project list */
    char hdr[64]; snprintf(hdr, sizeof hdr, "Projects · %d", nprojs);
    text_line(F_MED, 14, hdr, x0, y, ui_f(24), T.fg_primary);
    /* Cards / List toggle, remembered in settings */
    float tw = ui_f(86);
    Rectangle listb = { x0 + W - tw, y, tw, ui_f(24) };
    Rectangle cardb = { listb.x - ui_f(8) - tw, y, tw, ui_f(24) };
    if (chip(cardb, "Cards", !app.start_compact, false)) { app.start_compact = false; scroll = scroll_to = 0; settings_save(); }
    if (chip(listb, "List", app.start_compact, false)) { app.start_compact = true; scroll = scroll_to = 0; settings_save(); }
    ui_tooltip(cardb, "Thumbnail cards");
    ui_tooltip(listb, "Compact list of names");
    y += ui_f(32);
    Rectangle area = { 0, y, sw, sh - y };
    if (!nprojs) {
        text_center(F_REG, 12, "No projects yet — create one or open a folder.", (Rectangle){ x0, y + ui_f(24), W, ui_f(24) }, T.fg_secondary);
    }
    const float CW = ui_f(212), TH = ui_f(120), CARD_H = TH + ui_f(58), GAP = ui_f(16), ROW_H = ui_f(52);
    int cols = (int)((W + GAP) / (CW + GAP)); if (cols < 1) cols = 1;
    float gx = x0 + (W - (cols * CW + (cols - 1) * GAP)) / 2;
    int rows = app.start_compact ? nprojs : (nprojs + cols - 1) / cols;
    float unit = app.start_compact ? ROW_H + ui_f(8) : CARD_H + GAP;
    float content = rows * unit + ui_f(24);
    if (CheckCollisionPointRec(ui.mouse, area) && ui.wheel) scroll_to -= ui.wheel * ui_f(100);
    float maxs = fmaxf(0, content - area.height);
    scroll_to = fminf(fmaxf(scroll_to, 0), maxs);
    if (fabsf(scroll_to - scroll) > .5f) { scroll += (scroll_to - scroll) * fminf(1, GetFrameTime() * 14); ui.busy = true; } else scroll = scroll_to;
    BeginScissorMode(0, (int)area.y, (int)sw, (int)area.height);
    for (int i = 0; i < nprojs; i++) {
        ProjectInfo *p = &projs[i];
        Rectangle c;
        if (app.start_compact) c = (Rectangle){ x0, area.y + i * unit - scroll, W, ROW_H };
        else c = (Rectangle){ gx + (i % cols) * (CW + GAP), area.y + (i / cols) * unit - scroll, CW, CARD_H };
        if (c.y > sh || c.y + c.height < area.y) continue;
        bool cur = !strcmp(p->dir, app.project_dir);
        bool hot = ui_hot(c) && CheckCollisionPointRec(ui.mouse, area) && !start_busy();
        rrect_border(c, app.start_compact ? ui_f(10) : ui_f(14), cur ? T.accent : hot ? T.fg_secondary : T.border_l1, T.surface_inset);
        char wd[48], meta[PATH_MAX + 96], shownp[PATH_MAX];
        when(p->mtime, wd, sizeof wd);
        path_home(p->dir, shownp, sizeof shownp);
        snprintf(meta, sizeof meta, "%s · %s · %d item%s%s", shownp, wd, p->items, p->items == 1 ? "" : "s", cur ? " · open" : "");
        Rectangle mb;
        if (app.start_compact) {
            text_trunc(F_MED, 13, p->name, c.x + ui_f(14), c.y + ui_f(6), ui_f(22), W - ui_f(14) - ui_f(44), T.fg_primary);
            text_trunc(F_REG, 10, meta, c.x + ui_f(14), c.y + ui_f(28), ui_f(18), W - ui_f(14) - ui_f(44), T.fg_secondary);
            mb = (Rectangle){ c.x + W - ui_f(10) - ui_f(28), c.y + (ROW_H - ui_f(28)) / 2, ui_f(28), ui_f(28) };
        } else {
            Rectangle th = { c.x + ui_f(6), c.y + ui_f(6), CW - ui_f(12), TH };
            rrect(th, ui_f(10), T.surface_base);
            if (i < MAX_PROJ && p->thumb[0] && !req[i]) {
                MediaKind k; req[i] = true;
                if (media_kind_for_path(p->thumb, &k)) media_thumb_request(gen * MAX_PROJ + i, p->thumb, k, 3);
            }
            if (i < MAX_PROJ && has_tex[i]) {   /* cover-crop into the card */
                float s = fmaxf(th.width / tex[i].width, th.height / tex[i].height);
                float tw = th.width / s, thh = th.height / s;
                Rectangle src = { (tex[i].width - tw) / 2, (tex[i].height - thh) / 2, tw, thh };
                DrawTexturePro(tex[i], src, th, (Vector2){ 0 }, 0, WHITE);
            } else if (p->thumb[0] && !(i < MAX_PROJ && failed[i])) spinner(th.x + th.width / 2, th.y + th.height / 2, 16, T.fg_secondary);
            else icon_center(ICON_IMAGES, 24, th, with_alpha(T.fg_secondary, .6f));
            text_trunc(F_MED, 12, p->name, c.x + ui_f(12), c.y + TH + ui_f(10), ui_f(20), CW - ui_f(24), T.fg_primary);
            char cmeta[96];
            snprintf(cmeta, sizeof cmeta, "%s · %d item%s%s", wd, p->items, p->items == 1 ? "" : "s", cur ? " · open" : "");
            text_trunc(F_REG, 10, cmeta, c.x + ui_f(12), c.y + TH + ui_f(30), ui_f(18), CW - ui_f(24), T.fg_secondary);
            mb = (Rectangle){ c.x + CW - ui_f(6 + 6 + 28), c.y + ui_f(12), ui_f(28), ui_f(28) };
        }
        bool menu_hot = CheckCollisionPointRec(ui.mouse, mb);
        if (hot || card_menu == i) {
            rrect(mb, ui_f(8), with_alpha(T.surface_inset, .85f));
            if (btn_ghost_icon(mb, ICON_ELLIPSIS, 16, "More: open folder, delete", false, card_menu == i)) {
                card_menu = card_menu == i ? -1 : i; card_menu_at = mb;
            }
        }
        if (hot && !menu_hot) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; ui_tooltip(c, p->dir); }
        if (hot && !menu_hot && card_menu < 0 && ui_clicked(c)) {
            char d[PATH_MAX]; str_copy(d, sizeof d, p->dir);
            EndScissorMode();
            project_switch(d);
            return;
        }
    }
    EndScissorMode();

    if (card_menu >= nprojs) card_menu = -1;
    if (card_menu >= 0) {   /* ⋯ menu of a card or list row */
        ui.cur_layer = L_MENU;
        float mw = ui_f(220), mh = ui_f(12 + 32 * 3);
        Rectangle m = { card_menu_at.x + card_menu_at.width - mw, card_menu_at.y + card_menu_at.height + ui_f(4), mw, mh };
        if (m.y + mh > sh - 8) m.y = card_menu_at.y - ui_f(4) - mh;
        ui_region(m, L_MENU);
        shadow_lg(m, ui_f(12));
        rrect_border(m, ui_f(12), T.border_l1, T.surface_inset);
        ProjectInfo *p = &projs[card_menu];
        float mx = m.x + ui_f(6), my = m.y + ui_f(6), iw = mw - ui_f(12);
        int act = 0;
        if (menu_item((Rectangle){ mx, my, iw, ui_f(32) }, ICON_FOLDER_OPEN, "Open project", nullptr, false, false)) act = 1;
        my += ui_f(32);
        if (menu_item((Rectangle){ mx, my, iw, ui_f(32) }, ICON_FOLDER, "Show in file manager", nullptr, false, false)) act = 2;
        my += ui_f(32);
        if (menu_item((Rectangle){ mx, my, iw, ui_f(32) }, ICON_TRASH_2, "Delete project…", nullptr, false, false)) act = 3;
        ui_tooltip((Rectangle){ mx, my, iw, ui_f(32) }, "Permanently delete the project folder");
        char d[PATH_MAX]; str_copy(d, sizeof d, p->dir);
        if (act) card_menu = -1;
        if (act == 1) { project_switch(d); return; }
        if (act == 2) open_folder(d);
        if (act == 3) project_delete_prompt(d);
        if (!act && (esc || (ui.lpress && !CheckCollisionPointRec(ui.mouse, m) && !CheckCollisionPointRec(ui.mouse, card_menu_at)))) { card_menu = -1; esc = false; }
    }

    if (esc) {
        if (app.project_dir[0]) start_show(false);
    }
}
