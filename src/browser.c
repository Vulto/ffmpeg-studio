/* In-app file browser (no GTK/zenity dependency), styled like the web menus.
 * Modes: 0 load media (images/videos, multi-select, copied into the project), 1 pick a folder
 *        for img2vid, 2 open a project (an existing folder: a project opens, or it is adopted
 *        in place), 4 export a copy. New projects are created from the name dialog, not here. */
#include "app.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct { char name[256]; bool dir; long long size; MediaKind kind; bool sel; bool proj; int media; bool isproj;
                 Texture2D tex; bool has_tex, asked; } Entry;   /* media/isproj: folders, mode 2; tex: mode 0 thumbs */

static char cwd[PATH_MAX];
static Entry *ents; static int nents, cap;
static float scroll;
static int last_click = -1; static double last_click_t;
static TextField pathf;
static int anchor_idx = -1;
static TextField namef;   /* mode 4: project file name */
static int focus_name;    /* frames left to (re)focus the name field after the opening click */
static bool show_hidden;  /* dot files and folders */
static int ignore_enter;  /* the key that opened the browser must not also confirm */
static char tgt_path[PATH_MAX]; static int tgt_media; static bool tgt_more, tgt_proj;   /* mode 2: the folder the button acts on */
static int filt;          /* mode 0: 0 all, 1 photos, 2 videos */
static int thumb_gen;     /* bumped on each load_dir so late thumb callbacks are ignored */

static bool proj_mode(void) { return app.browser_mode == 4; }

static bool ent_shown(const Entry *e)
{
    if (e->dir || app.browser_mode != 0) return true;
    if (filt == 1) return e->kind == KIND_IMAGE;
    if (filt == 2) return e->kind == KIND_VIDEO;
    return true;
}

void browser_on_thumb(int id, Image img, bool ok)
{
    int gen = id >> 16, i = id & 0xffff;
    if (gen == thumb_gen && i >= 0 && i < nents && ok && img.data && app.browser_open && app.browser_mode == 0) {
        if (ents[i].has_tex) UnloadTexture(ents[i].tex);
        ents[i].tex = LoadTextureFromImage(img);
        SetTextureFilter(ents[i].tex, TEXTURE_FILTER_BILINEAR);
        ents[i].has_tex = true;
    }
    if (img.data) UnloadImage(img);
}

static bool is_proj(const char *name)
{
    size_t n = strlen(name);
    return n > 8 && !strcasecmp(name + n - 8, ".ffsproj");
}

static int cmp_ent(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return natural_cmp(x->name, y->name);
}

/* direct media files of a folder (capped) and whether it is a project; cheap: names only, no stat */
static int quick_media(const char *dir, bool *isproj)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e; int n = 0, seen = 0;
    char want[300]; snprintf(want, sizeof want, "%s.ffsproj", path_base(dir));
    while ((e = readdir(d)) && ++seen < 4000) {
        if (e->d_name[0] == '.') continue;
        MediaKind k;
        if (media_kind_for_path(e->d_name, &k)) n++;
        else if (isproj && is_proj(e->d_name)) *isproj = true;
    }
    closedir(d);
    return n;
}

/* media files of a folder and its subfolders (dot folders skipped), with a budget so a huge drive stays quick */
static int deep_media(const char *dir, int depth, int *budget)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e; int n = 0;
    while ((e = readdir(d)) && --*budget > 0) {
        if (e->d_name[0] == '.') continue;
        bool isdir = e->d_type == DT_DIR;
        char p[PATH_MAX];
        if (e->d_type == DT_UNKNOWN) { snprintf(p, sizeof p, "%s/%s", dir, e->d_name); struct stat st; isdir = stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
        if (isdir) { if (depth < 6) { snprintf(p, sizeof p, "%s/%s", dir, e->d_name); n += deep_media(p, depth + 1, budget); } continue; }
        MediaKind k; if (media_kind_for_path(e->d_name, &k)) n++;
    }
    closedir(d);
    return n;
}

static void set_target(const char *p)
{
    if (!strcmp(p, tgt_path)) return;
    str_copy(tgt_path, sizeof tgt_path, p);
    int budget = 30000;
    tgt_media = deep_media(p, 0, &budget);
    tgt_more = budget <= 0;
    char pf[PATH_MAX]; tgt_proj = project_file_in(p, pf, sizeof pf);
}

static void load_dir(const char *dir)
{
    char real[PATH_MAX];
    if (!realpath(dir, real)) { app_notice(true, "Cannot open %s", dir); return; }
    DIR *d = opendir(real);
    if (!d) { app_notice(true, "Cannot open %s", real); return; }
    str_copy(cwd, sizeof cwd, real);
    tf_set(&pathf, cwd);
    for (int i = 0; i < nents; i++) if (ents[i].has_tex) UnloadTexture(ents[i].tex);
    nents = 0; scroll = 0; anchor_idx = -1; tgt_path[0] = 0;
    thumb_gen = (thumb_gen + 1) & 0x7fff;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (e->d_name[0] == '.' && !show_hidden) continue;
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", real, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        Entry en = { 0 };
        str_copy(en.name, sizeof en.name, e->d_name);
        en.dir = S_ISDIR(st.st_mode);
        if (!en.dir) {
            if (proj_mode()) { if (!is_proj(e->d_name)) continue; en.proj = true; }
            else if (app.browser_mode != 0) continue;
            else if (!media_kind_for_path(e->d_name, &en.kind)) continue;
            en.size = (long long)st.st_size;
        }
        if (en.dir && app.browser_mode == 2 && nents < 400) { en.media = quick_media(full, &en.isproj); }
        if (nents == cap) { cap = cap ? cap * 2 : 256; ents = realloc(ents, sizeof(Entry) * (size_t)cap); }
        ents[nents++] = en;
    }
    closedir(d);
    qsort(ents, (size_t)nents, sizeof(Entry), cmp_ent);
}

void browser_set_name(const char *s) { tf_set(&namef, s); }

void browser_open(int mode)
{
    app.browser_open = true;
    app.browser_mode = mode;
    ignore_enter = 2;
    app.pop = POP_NONE; app.ctx = 0; app.settings_open = false;
    if (!cwd[0]) {
        const char *home = getenv("HOME");
        char vids[PATH_MAX]; snprintf(vids, sizeof vids, "%s/Videos", home ? home : "/");
        str_copy(cwd, sizeof cwd, file_exists(vids) ? vids : (home ? home : "/"));
    }
    if (mode == 2) {   /* next to the current / last project */
        const char *ref = app.project_dir[0] ? app.project_dir : nullptr;
        char d[PATH_MAX];
        if (!ref && app.nrecent) { dir_of(app.recent[0], d, sizeof d); ref = d; }
        if (ref) { char up[PATH_MAX]; dir_of(ref, up, sizeof up); if (file_exists(up)) str_copy(cwd, sizeof cwd, up); }
    }
    if (mode == 4) {
        /* start next to the current project */
        if (app.project_path[0]) {
            str_copy(cwd, sizeof cwd, app.project_path);
            char *sl = strrchr(cwd, '/'); if (sl && sl != cwd) *sl = 0;
        }
        {
            const char *b = app.project_path[0] ? strrchr(app.project_path, '/') : nullptr;
            tf_set(&namef, b ? b + 1 : "untitled.ffsproj");
            focus_name = 3;
        }
    }
    load_dir(cwd);
}

static void import_selected(void)
{
    Vector2 c = canvas_center_flow();
    char **paths = nullptr; int n = 0;
    for (int i = 0; i < nents; i++) {
        if (!ents[i].sel || ents[i].dir || !ent_shown(&ents[i])) continue;
        paths = realloc(paths, sizeof *paths * (size_t)(n + 1));
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", cwd, ents[i].name);
        paths[n++] = strdup(full);
    }
    app.browser_open = false;
    if (n) media_import_queue(paths, n, c.x, c.y);
    for (int i = 0; i < n; i++) free(paths[i]);
    free(paths);
}

static void fmt_size(long long b, char *out, size_t cap)
{
    if (b < 1024) snprintf(out, cap, "%lld B", b);
    else if (b < 1024 * 1024) snprintf(out, cap, "%.1f KB", b / 1024.0);
    else if (b < 1024LL * 1024 * 1024) snprintf(out, cap, "%.1f MB", b / 1048576.0);
    else snprintf(out, cap, "%.2f GB", b / 1073741824.0);
}

static void project_target(char *out, size_t cap)
{
    char name[256]; str_copy(name, sizeof name, namef.buf);
    if (!is_proj(name)) { size_t n = strlen(name); if (n + 8 < sizeof name) memcpy(name + n, ".ffsproj", 9); }
    snprintf(out, cap, "%s/%s", cwd, name);
}

static void save_as_here(void)
{
    if (!namef.buf[0] || strchr(namef.buf, '/')) { app_notice(true, "Enter a file name (no slashes)."); return; }
    char path[PATH_MAX]; project_target(path, sizeof path);
    app.browser_open = false;
    if (ui.focus == &namef) ui.focus = nullptr;
    project_export(path);
}

void browser_draw(void)
{
    if (!app.browser_open) return;
    if (ignore_enter > 0) ignore_enter--;
    ui.cur_layer = L_MODAL;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    ui_region((Rectangle){ 0, 0, sw, sh }, L_MODAL);
    DrawRectangle(0, 0, (int)sw, (int)sh, (Color){ 0, 0, 0, 120 });
    float w = fminf(720, sw - 48), h = fminf(560, sh - 48);
    Rectangle r = { roundf((sw - w) / 2), roundf((sh - h) / 2), w, h };
    shadow_lg(r, 12);
    rrect_border(r, 12, T.border_l1, T.surface_inset);

    static const char *titles[] = { "Load media (copied into the project folder)", "Make video from a folder of images", "Open project: pick a folder",
                                    "", "Export a copy of the project" };
    icon(app.browser_mode == 0 ? ICON_UPLOAD : app.browser_mode == 4 ? ICON_SAVE : ICON_FOLDER_OPEN, 16, r.x + 16, r.y + 16, T.fg_secondary);
    text_line(F_MED, 14, titles[app.browser_mode], r.x + 40, r.y, 48, T.fg_primary);
    if (btn_ghost_icon((Rectangle){ r.x + w - 16 - 28, r.y + 10, 28, 28 }, ICON_X, 16, "Close", false, false) ||
        (key_pressed(KEY_ESCAPE) && ui.focus != &pathf)) { if (ui.focus == &namef) ui.focus = nullptr; app.browser_open = false; return; }
    DrawRectangle((int)r.x + 1, (int)(r.y + 47), (int)w - 2, 1, T.border_l1);

    /* path row */
    float y = r.y + 60;
    if (btn_ghost_icon((Rectangle){ r.x + 12, y, 30, 30 }, ICON_ARROW_UP, 16, "Parent folder", false, false)) {
        char up[PATH_MAX]; snprintf(up, sizeof up, "%s/..", cwd); load_dir(up);
    }
    Rectangle pr = { r.x + 48, y, w - 60, 30 };
    rrect_border(pr, 8, ui.focus == &pathf ? T.fg_secondary : T.border_l1, T.surface_base);
    if (ui_text_field(&pathf, (Rectangle){ pr.x + 8, pr.y + 1, pr.width - 16, 28 }, F_MONO, 12, nullptr, false)) load_dir(pathf.buf);
    y += 40;
    /* places: home folders, mount points that exist, the current project, and the hidden toggle */
    const char *home = getenv("HOME"), *user = getenv("USER");
    char plabel[12][32], ppath[12][PATH_MAX]; int np = 0;
    const char *std[] = { "Home", "Desktop", "Downloads", "Pictures", "Videos" };
    for (int i = 0; i < 5; i++) {
        if (i == 0) str_copy(ppath[np], PATH_MAX, home ? home : "/");
        else snprintf(ppath[np], PATH_MAX, "%s/%s", home ? home : "", std[i]);
        if (!file_exists(ppath[np]) && i == 2) snprintf(ppath[np], PATH_MAX, "%s/downloads", home ? home : "");
        if (!file_exists(ppath[np]) && i == 4) snprintf(ppath[np], PATH_MAX, "%s/videos", home ? home : "");
        if (file_exists(ppath[np])) str_copy(plabel[np++], 32, std[i]);
    }
    {
        char m[4][PATH_MAX]; const char *ml[4] = { "~/mnt", "/mnt", "/media", "/run/media" };
        snprintf(m[0], PATH_MAX, "%s/mnt", home ? home : "");
        str_copy(m[1], PATH_MAX, "/mnt");
        snprintf(m[2], PATH_MAX, "/media/%s", user ? user : "");
        snprintf(m[3], PATH_MAX, "/run/media/%s", user ? user : "");
        for (int i = 0; i < 4 && np < 11; i++) {
            struct stat st;
            if (stat(m[i], &st) == 0 && S_ISDIR(st.st_mode)) { str_copy(ppath[np], PATH_MAX, m[i]); str_copy(plabel[np++], 32, ml[i]); }
        }
    }
    if (app.project_dir[0] && np < 12) { str_copy(ppath[np], PATH_MAX, app.project_dir); str_copy(plabel[np++], 32, "Project"); }
    float x = r.x + 12;
    for (int i = 0; i < np; i++) {
        float cw = text_w(F_REG, 10, plabel[i]) + 14;
        if (x + cw > r.x + w - 90) break;
        if (chip((Rectangle){ x, y, cw, 21 }, plabel[i], !strcmp(cwd, ppath[i]), false)) load_dir(ppath[i]);
        ui_tooltip((Rectangle){ x, y, cw, 21 }, ppath[i]);
        x += cw + 4;
    }
    {
        float cw = text_w(F_REG, 10, "Hidden") + 14;
        Rectangle hr = { r.x + w - 12 - cw, y, cw, 21 };
        if (chip(hr, "Hidden", show_hidden, false)) { show_hidden = !show_hidden; char keep[PATH_MAX]; str_copy(keep, sizeof keep, cwd); load_dir(keep); }
        ui_tooltip(hr, "Show hidden (dot) files and folders");
    }
    y += 21 + 8;
    if (app.browser_mode == 0) {
        const char *fl[] = { "All", "Photos", "Videos" };
        float fx = r.x + 12;
        for (int i = 0; i < 3; i++) {
            float cw = text_w(F_REG, 10, fl[i]) + 14;
            if (chip((Rectangle){ fx, y, cw, 21 }, fl[i], filt == i, false)) { filt = i; scroll = 0; }
            fx += cw + 4;
        }
        y += 21 + 8;
    }

    /* list */
    float footer = app.browser_mode == 2 ? 72 : 56;
    Rectangle list = { r.x + 8, y, w - 16, r.y + h - footer - y };
    DrawRectangle((int)r.x + 1, (int)(list.y - 1), (int)w - 2, 1, T.border_l1);
    float row = app.browser_mode == 0 ? 36 : 30;
    int nvis = 0;
    for (int i = 0; i < nents; i++) if (ent_shown(&ents[i])) nvis++;
    float content = nvis * row;
    if (ui_hot(list)) scroll -= ui.wheel * row * 3;
    if (scroll > content - list.height) scroll = content - list.height;
    if (scroll < 0) scroll = 0;
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    int nav_to = -1;
    BeginScissorMode((int)list.x, (int)list.y, (int)list.width, (int)list.height);
    int v = -1;
    for (int i = 0; i < nents; i++) {
        if (!ent_shown(&ents[i])) continue;
        v++;
        if ((v + 1) * row < scroll) continue;
        if (v * row - scroll >= list.height) break;
        Rectangle it = { list.x, list.y + v * row - scroll, list.width, row };
        bool hot = ui_hot(it) && CheckCollisionPointRec(ui.mouse, list);
        if (ents[i].sel) rrect(it, 8, T.ghost_active);
        else if (hot) rrect(it, 8, T.ghost_hover);
        float icx = it.x + 36;
        if (!ents[i].dir && app.browser_mode == 0) {
            Rectangle tb = { it.x + 8, it.y + 4, 28, 28 };
            if (ents[i].has_tex) {
                DrawTexturePro(ents[i].tex, (Rectangle){ 0, 0, (float)ents[i].tex.width, (float)ents[i].tex.height }, tb, (Vector2){ 0, 0 }, 0, WHITE);
            } else {
                rrect(tb, 5, T.ghost_hover);
                IconId ic = ents[i].kind == KIND_VIDEO ? ICON_FILE_VIDEO_CAMERA : ICON_FILE_IMAGE;
                icon_center(ic, 14, tb, T.fg_secondary);
                if (ents[i].kind == KIND_IMAGE && !ents[i].asked) {
                    char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", cwd, ents[i].name);
                    media_thumb_request((thumb_gen << 16) | i, full, ents[i].kind, 5);
                    ents[i].asked = true;
                }
            }
            icx = it.x + 40;
        } else {
            IconId ic = ents[i].dir ? ICON_FOLDER : ents[i].proj ? ICON_FILE_PLUS : ents[i].kind == KIND_VIDEO ? ICON_FILE_VIDEO_CAMERA : ICON_FILE_IMAGE;
            icon(ic, 16, it.x + 10, it.y + (row - 16) / 2, ents[i].dir ? T.accent : T.fg_secondary);
        }
        char sz[48] = "";
        if (!ents[i].dir) fmt_size(ents[i].size, sz, sizeof sz);
        else if (app.browser_mode == 2) {
            if (ents[i].isproj) snprintf(sz, sizeof sz, "project%s", ents[i].media ? TextFormat(" · %d media", ents[i].media) : "");
            else if (ents[i].media) snprintf(sz, sizeof sz, "%d%s media", ents[i].media >= 3999 ? 3999 : ents[i].media, ents[i].media >= 3999 ? "+" : "");
        }
        float szw = text_w(F_REG, 10, sz);
        text_trunc(F_REG, 12, ents[i].name, icx, it.y, row, it.x + it.width - icx - szw - 16, T.fg_primary);
        if (sz[0]) text_line(F_REG, 10, sz, it.x + it.width - 12 - szw, it.y, row, ents[i].isproj ? T.accent : T.fg_secondary);
        if (hot && ui.lpress) {
            bool dbl = last_click == i && ui.now - last_click_t < 0.4;
            last_click = i; last_click_t = ui.now;
            if (ents[i].dir) { if (dbl) nav_to = i; else { for (int k = 0; k < nents; k++) ents[k].sel = false; ents[i].sel = true; } }
            else if (ents[i].proj) {
                for (int k = 0; k < nents; k++) ents[k].sel = k == i;
                if (app.browser_mode == 4) tf_set(&namef, ents[i].name);
                if (dbl) {
                    EndScissorMode();
                    save_as_here();
                    return;
                }
            }
            else if (app.browser_mode == 0) {
                if (shift && anchor_idx >= 0) {
                    int a = anchor_idx < i ? anchor_idx : i, b = anchor_idx < i ? i : anchor_idx;
                    for (int k = 0; k < nents; k++) ents[k].sel = !ents[k].dir && ent_shown(&ents[k]) && k >= a && k <= b;
                } else if (ctrl) { ents[i].sel = !ents[i].sel; anchor_idx = i; }
                else { for (int k = 0; k < nents; k++) ents[k].sel = false; ents[i].sel = true; anchor_idx = i; }
                if (dbl) { for (int k = 0; k < nents; k++) ents[k].sel = k == i; import_selected(); EndScissorMode(); return; }
            }
        }
    }
    if (nvis == 0) text_center(F_REG, 12, app.browser_mode == 0 ? (nents ? "No matching media files here" : "No folders or media files here") : proj_mode() ? "No folders or .ffsproj files here" : app.browser_mode == 2 ? "No sub-folders here: use this folder" : "No sub-folders here",
                                (Rectangle){ list.x, list.y + 20, list.width, 20 }, T.fg_secondary);
    EndScissorMode();
    if (nav_to >= 0) { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", cwd, ents[nav_to].name); load_dir(p); return; }

    /* footer */
    float fy = r.y + h - footer;
    DrawRectangle((int)r.x + 1, (int)fy, (int)w - 2, 1, T.border_l1);
    int nsel = 0, nfiles = 0;
    for (int i = 0; i < nents; i++) if (ent_shown(&ents[i]) && !ents[i].dir) { nfiles++; nsel += ents[i].sel; }
    if (app.browser_mode == 0) {
        text_line(F_REG, 12, TextFormat("%d selected · %d media file%s", nsel, nfiles, nfiles == 1 ? "" : "s"), r.x + 16, fy, footer, T.fg_secondary);
        Rectangle ib = { r.x + w - 16 - 120, fy + 14, 120, 28 };
        Rectangle ab = { ib.x - 8 - 92, fy + 14, 92, 28 };
        if (btn_outline(ab, ICON_NONE, "Select all", nfiles == 0, false)) for (int i = 0; i < nents; i++) ents[i].sel = !ents[i].dir && ent_shown(&ents[i]);
        if (btn_primary(ib, nsel ? TextFormat("Load %d", nsel) : "Load", nsel == 0)) import_selected();
        if (ctrl && key_pressed(KEY_A) && !ui.focus) for (int i = 0; i < nents; i++) ents[i].sel = !ents[i].dir && ent_shown(&ents[i]);
        if (ignore_enter == 0 && (key_pressed(KEY_ENTER) || key_pressed(KEY_KP_ENTER)) && !ui.focus && nsel) import_selected();
    } else if (app.browser_mode == 4) {
        if (focus_name > 0 && !ui.ldown) { ui.focus = &namef; focus_name--; }
        Rectangle ib = { r.x + w - 16 - 100, fy + 14, 100, 28 };
        Rectangle nr = { r.x + 16, fy + 13, w - 32 - 100 - 12 - 150, 30 };
        rrect_border(nr, 8, ui.focus == &namef ? T.fg_secondary : T.border_l1, T.surface_base);
        bool enter = ui_text_field(&namef, (Rectangle){ nr.x + 8, nr.y + 1, nr.width - 16, 28 }, F_MONO, 12, nullptr, false);
        char target[PATH_MAX]; project_target(target, sizeof target);
        bool exists = file_exists(target);
        text_trunc(F_REG, 10, exists ? "Replaces the existing file" : "Paths here are saved relative",
                   nr.x + nr.width + 10, fy, footer, 150 - 4, exists ? T.red400 : T.fg_secondary);
        if (btn_primary(ib, exists ? "Replace" : "Export", !namef.buf[0]) || enter) save_as_here();
    } else if (app.browser_mode == 2) {
        char sub[PATH_MAX]; str_copy(sub, sizeof sub, cwd);
        for (int i = 0; i < nents; i++) if (ents[i].sel && ents[i].dir) snprintf(sub, sizeof sub, "%s/%s", cwd, ents[i].name);
        set_target(sub);
        icon(tgt_proj ? ICON_FOLDER_OPEN : ICON_FOLDER, 14, r.x + 16, fy + 10, tgt_proj ? T.accent : T.fg_secondary);
        text_trunc(F_MONO, 11, sub, r.x + 36, fy + 2, 22, w - 52 - 176, T.fg_primary);
        ui_tooltip((Rectangle){ r.x + 36, fy + 2, w - 52 - 176, 22 }, sub);
        char info[160];
        int subproj = 0; bool cwd_target = !strcmp(sub, cwd);
        for (int i = 0; i < nents && cwd_target; i++) subproj += ents[i].isproj;
        if (tgt_proj) snprintf(info, sizeof info, "Already a project: opens it");
        else if (subproj) snprintf(info, sizeof info, "Holds %d project%s: select one to open it", subproj, subproj == 1 ? "" : "s");
        else snprintf(info, sizeof info, "%d%s image/video file%s · %s.ffsproj is created in it", tgt_media, tgt_more ? "+" : "", tgt_media == 1 ? "" : "s", path_base(sub));
        text_trunc(F_REG, 10, info, r.x + 36, fy + 24, 20, w - 52 - 176, T.fg_secondary);
        ui_tooltip((Rectangle){ r.x + 36, fy + 24, w - 52 - 176, 20 }, tgt_proj ? "Opens the project in this folder" :
                   "The folder becomes a project: its .ffsproj, likes/tags and job log are added inside, every image and video in it (and its subfolders) shows up on the shelf. Nothing is moved, renamed or deleted.");
        Rectangle ib = { r.x + w - 16 - 160, fy + (footer - 28) / 2, 160, 28 };
        bool go = btn_primary(ib, tgt_proj ? "Open project" : "Use as project", false);
        if (!go && !ui.focus && ignore_enter == 0 && (key_pressed(KEY_ENTER) || key_pressed(KEY_KP_ENTER))) go = true;
        if (go) {
            app.browser_open = false;
            project_switch(sub);
        }
    } else {
        char sub[PATH_MAX]; str_copy(sub, sizeof sub, cwd);
        for (int i = 0; i < nents; i++) if (ents[i].sel && ents[i].dir) snprintf(sub, sizeof sub, "%s/%s", cwd, ents[i].name);
        text_trunc(F_MONO, 10, sub, r.x + 16, fy, footer, w - 32 - 170, T.fg_secondary);
        Rectangle ib = { r.x + w - 16 - 150, fy + 14, 150, 28 };
        if (btn_primary(ib, "Make video here", false)) {
            if (app.browser_mode == 1) {
                Job *j = job_new(JOB_MAKE_VIDEO, "Making video");
                str_copy(j->opt.mv_folder, sizeof j->opt.mv_folder, sub);
                terminal_writeln("");
                job_submit(j);
#if FFS_TERMINAL
                if (!app.terminal_open) { app.terminal_open = true; settings_save(); }
#endif
                app.browser_open = false;
            }
        }
    }
}
