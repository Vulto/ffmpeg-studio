/* Media shelf: the generated outputs, newest first (like the Grok Imagine gallery).
 * Two modes, remembered in settings:
 *   - docked: a narrow strip on the left of the canvas;
 *   - gallery: the whole window, a masonry grid with All / Videos / Photos / Liked and tag
 *     filters, search (names and tags), likes, tags, a View popover (columns) and a Select mode.
 * Click an item to place / select it on the canvas, or drag it onto the canvas.
 * Likes, hidden items and tags persist in <config>/shelf.txt; thumbnails are cached on disk. */
#include "app.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

constexpr int MAX_ITEMS = 2000;
constexpr int MAX_TAGS = 8;      /* per item */
constexpr int TAG_LEN = 24;
constexpr int MAX_FTAGS = 8;     /* active tag filters */

/* ------------------------------------------------------------------ persisted metadata */
typedef struct { char path[PATH_MAX]; bool liked, hidden, out; int ntags; char tags[MAX_TAGS][TAG_LEN]; } Meta;
static Meta *meta; static int nmeta, mcap; static bool meta_loaded;

typedef struct {
    int id; char path[PATH_MAX]; char name[160]; MediaKind kind; time_t mtime;
    Texture2D tex; bool has_tex, requested, failed;
    Texture2D strip; bool has_strip, strip_req;
    float aspect;          /* h / w */
    bool sel;
} ShelfItem;

static ShelfItem *items; static int nitems, icap, next_id;
static float scroll;
static int press_idx = -1; static Vector2 press_at; static bool dragging, press_in_gallery;

#define THUMB_H   (ui_f(84))
#define ITEM_GAP  (ui_f(8))
#define HEADER_H  (ui_f(48))

/* shelf.txt lives in the project folder; paths inside it are relative to the folder (portable, survives a rename) */
static const char *meta_dir(void) { return app.project_dir[0] ? app.project_dir : config_dir(); }
static void meta_path(char *out, size_t cap) { snprintf(out, cap, "%s/shelf.txt", meta_dir()); }
static const char *meta_abs(const char *p, char *buf, size_t cap)
{
    if (p[0] == '/') return p;
    snprintf(buf, cap, "%s/%s", meta_dir(), p);
    return buf;
}
static const char *meta_rel(const char *p)
{
    const char *d = meta_dir(); size_t n = strlen(d);
    return !strncmp(p, d, n) && p[n] == '/' ? p + n + 1 : p;
}

static Meta *meta_find(const char *path)
{
    for (int i = 0; i < nmeta; i++) if (!strcmp(meta[i].path, path)) return &meta[i];
    return nullptr;
}

static Meta *meta_get(const char *path)
{
    Meta *m = meta_find(path);
    if (m) return m;
    if (nmeta == mcap) { mcap = mcap ? mcap * 2 : 64; meta = realloc(meta, sizeof(Meta) * (size_t)mcap); }
    m = &meta[nmeta++];
    memset(m, 0, sizeof *m);
    str_copy(m->path, sizeof m->path, path);
    return m;
}

static bool meta_has_tag(const Meta *m, const char *t)
{
    for (int i = 0; m && i < m->ntags; i++) if (!strcmp(m->tags[i], t)) return true;
    return false;
}

static void meta_load(void)
{
    meta_loaded = true;
    char p[PATH_MAX]; meta_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab || line[0] == '#') continue;
        *tab = 0;
        char *rest = tab + 1, ab[PATH_MAX];
        if (!strcmp(line, "like")) meta_get(meta_abs(rest, ab, sizeof ab))->liked = true;
        else if (!strcmp(line, "hide")) meta_get(meta_abs(rest, ab, sizeof ab))->hidden = true;
        else if (!strcmp(line, "out")) meta_get(meta_abs(rest, ab, sizeof ab))->out = true;
        else if (!strcmp(line, "tag")) {
            char *t2 = strchr(rest, '\t');
            if (!t2) continue;
            *t2 = 0;
            Meta *m = meta_get(meta_abs(t2 + 1, ab, sizeof ab));
            if (m->ntags < MAX_TAGS && !meta_has_tag(m, rest)) str_copy(m->tags[m->ntags++], TAG_LEN, rest);
        }
    }
    fclose(f);
}

static void meta_save(void)
{
    char p[PATH_MAX], tmp[PATH_MAX + 8]; meta_path(p, sizeof p);
    ensure_dir(meta_dir());
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# ffmpeg-studio media shelf of this project: generated outputs, likes, hidden items and tags (tab separated, paths relative to this folder)\n");
    for (int i = 0; i < nmeta; i++) {
        const Meta *m = &meta[i];
        const char *rp = meta_rel(m->path);
        if (m->out) fprintf(f, "out\t%s\n", rp);
        if (m->liked) fprintf(f, "like\t%s\n", rp);
        if (m->hidden) fprintf(f, "hide\t%s\n", rp);
        for (int t = 0; t < m->ntags; t++) fprintf(f, "tag\t%s\t%s\n", m->tags[t], rp);
    }
    fclose(f);
    rename(tmp, p);
}

/* tags: lower case, no tabs / newlines, trimmed, at most TAG_LEN-1 bytes; false if empty */
static bool tag_clean(const char *in, char out[TAG_LEN])
{
    while (*in == ' ' || *in == '#') in++;
    int n = 0;
    for (; *in && n < TAG_LEN - 1; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        out[n++] = (char)(c < 128 ? tolower(c) : c);
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
    return n > 0;
}

static void tag_add(const char *path, const char *t)
{
    Meta *m = meta_get(path);
    if (m->ntags < MAX_TAGS && !meta_has_tag(m, t)) str_copy(m->tags[m->ntags++], TAG_LEN, t);
}

static void tag_remove(const char *path, const char *t)
{
    Meta *m = meta_find(path);
    for (int i = 0; m && i < m->ntags; i++)
        if (!strcmp(m->tags[i], t)) { memmove(m->tags[i], m->tags[i + 1], (size_t)(m->ntags - i - 1) * TAG_LEN); m->ntags--; return; }
}

bool shelf_liked(const char *path) { if (!meta_loaded) meta_load(); const Meta *m = meta_find(path); return m && m->liked; }
bool shelf_has_tag(const char *path, const char *tag) { if (!meta_loaded) meta_load(); return meta_has_tag(meta_find(path), tag); }

void shelf_set_liked(const char *path, bool on) { if (!meta_loaded) meta_load(); meta_get(path)->liked = on; meta_save(); }
void shelf_tag(const char *path, const char *tag, bool on)
{
    if (!meta_loaded) meta_load();
    char t[TAG_LEN];
    if (!tag_clean(tag, t)) return;
    if (on) tag_add(path, t); else tag_remove(path, t);
    meta_save();
}

/* ------------------------------------------------------------------ items */
static void item_free(ShelfItem *it)
{
    if (it->has_tex) UnloadTexture(it->tex);
    if (it->has_strip) UnloadTexture(it->strip);
    it->has_tex = it->has_strip = false;
}

static void insert_at(int pos, const char *path, MediaKind k, time_t mt)
{
    if (nitems == icap) { icap = icap ? icap * 2 : 128; items = realloc(items, sizeof(ShelfItem) * (size_t)icap); }
    memmove(&items[pos + 1], &items[pos], sizeof(ShelfItem) * (size_t)(nitems - pos));
    ShelfItem *it = &items[pos];
    memset(it, 0, sizeof *it);
    it->id = ++next_id; it->kind = k; it->mtime = mt;
    it->aspect = k == KIND_VIDEO ? 9.f / 16 : 1;
    str_copy(it->path, sizeof it->path, path);
    str_copy(it->name, sizeof it->name, path_base(path));
    nitems++;
}

static int cmp_mtime(const void *a, const void *b)
{
    const ShelfItem *x = a, *y = b;
    if (x->mtime != y->mtime) return (y->mtime > x->mtime) - (y->mtime < x->mtime);
    return -natural_cmp(x->name, y->name);
}

/* The shelf lists every image and video in the current project's folder, recursively (dot folders
 * skipped), newest first. Files outside the project folder are not shown. */
static unsigned long long scan_sig;   /* sum of folder mtimes/sizes: cheap change detection */

static void scan_tree(const char *dir, int depth, unsigned long long *sig, bool collect)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct stat ds;
    if (stat(dir, &ds) == 0) *sig += (unsigned long long)ds.st_mtime * 1000003ULL + (unsigned long long)ds.st_ino;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        /* names first, stat only folders and media files: polling a big folder (e.g. a media drive) stays cheap */
        MediaKind k;
        bool media = media_kind_for_path(e->d_name, &k);
        if (e->d_type != DT_DIR && e->d_type != DT_UNKNOWN && e->d_type != DT_LNK && !(collect && media)) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 6 && e->d_type != DT_LNK) scan_tree(p, depth + 1, sig, collect); continue; }
        if (!collect || !media || !S_ISREG(st.st_mode) || st.st_size == 0) continue;
        if (nitems < MAX_ITEMS) insert_at(nitems, p, k, st.st_mtime);
    }
    closedir(d);
}

void shelf_scan(void)
{
    if (!meta_loaded) meta_load();
    /* keep loaded thumbnails of files that are still there (rescans happen on every folder change) */
    ShelfItem *old = items; int nold = nitems;
    items = nullptr; nitems = icap = 0;
    unsigned long long sig = 0;
    if (app.project_dir[0]) scan_tree(app.project_dir, 0, &sig, true);
    scan_sig = sig;
    for (int i = 0; i < nitems; i++)
        for (int k = 0; k < nold; k++)
            if (old[k].id && old[k].mtime == items[i].mtime && !strcmp(old[k].path, items[i].path)) {
                items[i] = old[k]; old[k].id = 0; break;
            }
    for (int k = 0; k < nold; k++) if (old[k].id) item_free(&old[k]);
    free(old);
    qsort(items, (size_t)nitems, sizeof(ShelfItem), cmp_mtime);
}

/* cheap polling (every 2 s while the shelf or gallery is visible): rescan when a folder changed */
static void shelf_poll(void)
{
    static double last;
    if (!app.project_dir[0] || ui.now - last < 2) return;
    last = ui.now;
    unsigned long long sig = 0;
    scan_tree(app.project_dir, 0, &sig, false);
    if (sig != scan_sig) shelf_scan();
}

void shelf_project_changed(void)
{
    for (int i = 0; i < nitems; i++) item_free(&items[i]);
    nitems = 0; scroll = 0; nmeta = 0; meta_loaded = false;
    shelf_scan();
}

void shelf_add_for(const char *path, const char *project_dir)
{
    if (project_dir && project_dir[0] && strcmp(project_dir, outputs_dir())) {   /* another project's output */
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/shelf.txt", project_dir);
        FILE *f = fopen(p, "a");
        size_t n = strlen(project_dir);
        if (f) { fprintf(f, "out\t%s\n", !strncmp(path, project_dir, n) && path[n] == '/' ? path + n + 1 : path); fclose(f); }
        return;
    }
    shelf_add(path);
}

int shelf_count(void) { return nitems; }

void shelf_add(const char *path)
{
    MediaKind k;
    if (!media_kind_for_path(path, &k)) return;
    if (!meta_loaded) meta_load();
    Meta *m = meta_get(path);
    if (!m->out) { m->out = true; meta_save(); }
    for (int i = 0; i < nitems; i++)
        if (!strcmp(items[i].path, path)) {   /* rewritten output: move to the front, refresh thumbnail */
            ShelfItem it = items[i];
            item_free(&it); it.requested = it.failed = it.strip_req = false; it.mtime = time(nullptr);
            memmove(&items[1], &items[0], sizeof(ShelfItem) * (size_t)i);
            items[0] = it;
            return;
        }
    insert_at(0, path, k, time(nullptr));
}

static int hover_id;          /* gallery item under the mouse (hover strips are kept only for it) */
static bool gallery_fresh;   /* just opened: the opening click must not reach the gallery's own buttons */

void shelf_on_thumb(int id, bool strip, Image img, bool ok)
{
    for (int i = 0; i < nitems; i++) {
        ShelfItem *it = &items[i];
        if (it->id != id) continue;
        if (strip) {
            if (ok && id == hover_id) {
                if (it->has_strip) UnloadTexture(it->strip);
                it->strip = LoadTextureFromImage(img);
                SetTextureFilter(it->strip, TEXTURE_FILTER_BILINEAR);
                it->has_strip = true;
            } else if (!ok) it->has_strip = false;
            else it->strip_req = false;   /* hover moved on: drop it, ask again next time */
        } else if (ok) {
            if (it->has_tex) UnloadTexture(it->tex);
            it->tex = LoadTextureFromImage(img);
            GenTextureMipmaps(&it->tex);
            SetTextureFilter(it->tex, TEXTURE_FILTER_TRILINEAR);
            it->has_tex = true;
            if (img.width > 0) it->aspect = (float)img.height / img.width;
        } else it->failed = true;
        break;
    }
    if (img.data) UnloadImage(img);
}

bool shelf_dragging(void) { return dragging; }

static Node *node_for_path(const char *p)
{
    for (int i = 0; i < nodes.count; i++) if (!strcmp(nodes.items[i].path, p)) return &nodes.items[i];
    return nullptr;
}

static int place(const ShelfItem *it, Vector2 flow, bool at_mouse)
{
    Node *n = at_mouse ? nullptr : node_for_path(it->path);
    if (n) { select_only(n->id); canvas_focus(n->id); return n->id; }
    int id = media_add(it->path, flow.x, flow.y, true);
    if (id > 0) { select_only(id); if (!at_mouse) canvas_focus(id); }
    return id;
}

static void request_thumb(ShelfItem *it)
{
    if (!it->requested) { it->requested = true; media_thumb_request(it->id, it->path, it->kind, 1); }
}

static void draw_tex_fit(Texture2D t, Rectangle src, Rectangle box, float alpha, bool cover)
{
    float s = cover ? fmaxf(box.width / src.width, box.height / src.height) : fminf(box.width / src.width, box.height / src.height);
    float w = src.width * s, h = src.height * s;
    if (cover) {   /* crop the source instead of overflowing the box */
        float cw = box.width / s, ch = box.height / s;
        src.x += (src.width - cw) / 2; src.y += (src.height - ch) / 2; src.width = cw; src.height = ch;
        w = box.width; h = box.height;
    }
    DrawTexturePro(t, src, (Rectangle){ box.x + (box.width - w) / 2, box.y + (box.height - h) / 2, w, h }, (Vector2){ 0 }, 0,
                   with_alpha(WHITE, alpha));
}

static void draw_thumb(const ShelfItem *it, Rectangle box, float alpha)
{
    rrect(box, 8, with_alpha(it->kind == KIND_VIDEO ? BLACK : T.surface_base, alpha));
    if (it->has_tex) {
        /* same overlap as canvas nodes: the bitmap is rectangular, the thumb is rounded */
        begin_rrect_clip(box, 8);
        draw_tex_fit(it->tex, (Rectangle){ 0, 0, (float)it->tex.width, (float)it->tex.height }, box, alpha, false);
        end_rrect_clip();
    }
    else if (it->failed) icon_center(ICON_TRIANGLE_ALERT, 16, box, with_alpha(T.fg_secondary, alpha));
    else spinner(box.x + box.width / 2, box.y + box.height / 2, 16, with_alpha(T.fg_secondary, alpha));
    if (it->kind == KIND_VIDEO) {
        Rectangle b = { box.x + 5, box.y + 5, 20, 16 };
        rrect(b, 4, (Color){ 0, 0, 0, (unsigned char)(150 * alpha) });
        icon_center(ICON_VIDEO, 12, b, with_alpha(WHITE, alpha));
    }
}

/* ------------------------------------------------------------------ mode switching */
static void close_gallery(void);

void shelf_set_docked(bool on)
{
    if (on == app.shelf_open) return;
    app.shelf_open = on; view.ox += on ? -SHELF_W : SHELF_W;
    if (on && !nitems) shelf_scan();
    dragging = false; press_idx = -1;
    settings_save();
}

void shelf_gallery_set(bool on)
{
    if (on == app.gallery_open) return;
    if (on) {
        if (!meta_loaded) meta_load();
        shelf_scan();
        app.gallery_open = true; gallery_fresh = true;
        app.pop = POP_NONE; app.ctx = 0; app.settings_open = false; app.project_menu_open = false; app.jobs_open = false;
        ui.focus = nullptr;
    } else close_gallery();
    settings_save();
}

void shelf_gallery_toggle(void) { shelf_gallery_set(!app.gallery_open); }

/* ------------------------------------------------------------------ docked panel */
static void docked_draw(void)
{
    ui.cur_layer = L_HUD;
    if (!app.shelf_open) {
        Rectangle b = { view.rect.x + ui_f(16), view.rect.y + ui_f(16), ui_f(36), ui_f(36) };
        ui_region(b, L_HUD);
        if (btn_hud(b, ICON_IMAGES, "Media shelf — images and videos in this project's folder, newest first (G: full-window gallery)", false)) shelf_set_docked(true);
        return;
    }
    float sh = (float)GetScreenHeight();
    Rectangle panel = { 0, 0, SHELF_W, sh };
    ui_region(panel, L_HUD);
    DrawRectangleRec(panel, T.surface_inset);
    DrawRectangle(SHELF_W - 1, 0, 1, (int)sh, T.border_l1);
    int vis[MAX_ITEMS], nvis = 0;
    for (int i = 0; i < nitems; i++) { const Meta *m = meta_find(items[i].path); if (!m || !m->hidden) vis[nvis++] = i; }
    text_line(F_MED, 12, "Media", ui_f(14), ui_f(8), ui_f(32), T.fg_primary);
    char cnt[16]; snprintf(cnt, sizeof cnt, "%d", nvis);
    float cw = text_w(F_REG, 10, cnt) + ui_f(10);
    Rectangle cr = { ui_f(14) + text_w(F_MED, 12, "Media") + ui_f(6), ui_f(16), cw, ui_f(16) };
    rrect(cr, ui_f(5), T.ghost_hover);
    text_center(F_REG, 10, cnt, cr, T.fg_secondary);
    if (btn_ghost_icon((Rectangle){ SHELF_W - ui_f(8 + 26 + 30 + 26), ui_f(11), ui_f(26), ui_f(26) }, ICON_UPLOAD, 14, "Load media… (Ctrl+O)", false, false)) {
        load_media_open(); return;
    }
    if (btn_ghost_icon((Rectangle){ SHELF_W - ui_f(8 + 26 + 30), ui_f(9), ui_f(30), ui_f(30) }, ICON_MAXIMIZE_2, 14, "Expand to the full-window gallery (G, or double-click the header)", false, false)) {
        shelf_gallery_set(true); return;
    }
    {   /* double-click on the header (outside its buttons) expands too */
        static double last_click; static Vector2 last_pos;
        Rectangle hdr = { 0, 0, SHELF_W - ui_f(8 + 26 + 30 + 26 + 4), HEADER_H };
        if (ui.lpress && ui_hot(hdr)) {
            if (ui.now - last_click < 0.45 && fabsf(ui.mouse.x - last_pos.x) < 6 && fabsf(ui.mouse.y - last_pos.y) < 6) { last_click = 0; shelf_gallery_set(true); return; }
            last_click = ui.now; last_pos = ui.mouse;
        }
    }
    if (btn_ghost_icon((Rectangle){ SHELF_W - ui_f(8 + 26), ui_f(11), ui_f(26), ui_f(26) }, ICON_X, 14, "Hide shelf", false, false)) { shelf_set_docked(false); return; }
    DrawRectangle(0, (int)HEADER_H - 1, SHELF_W - 1, 1, T.border_l1);

    Rectangle list = { 0, HEADER_H, (float)SHELF_W - 1, sh - HEADER_H };
    float ih = THUMB_H + 20 + ITEM_GAP;
    float content = nvis * ih + ITEM_GAP;
    if (ui_hot(list)) scroll -= ui.wheel * ih;
    if (scroll > content - list.height) scroll = content - list.height;
    if (scroll < 0) scroll = 0;
    if (nvis == 0) {
        text_wrap(F_REG, 10, "Images and videos in this project's folder show up here, newest first. Load media… (Ctrl+O) copies files in, or drop them on the canvas.",
                  ui_f(12), list.y + ui_f(16), SHELF_W - ui_f(24), ui_f(14), T.fg_secondary, true);
    }
    BeginScissorMode((int)list.x, (int)list.y, (int)list.width, (int)list.height);
    int first = (int)(scroll / ih);
    for (int v = first > 0 ? first : 0; v < nvis; v++) {
        float y = list.y + ITEM_GAP + v * ih - scroll;
        if (y > list.y + list.height) break;
        int i = vis[v];
        ShelfItem *it = &items[i];
        request_thumb(it);
        Rectangle cell = { ui_f(8), y, SHELF_W - ui_f(17), THUMB_H + ui_f(18) };
        bool hot = ui_hot(cell) && CheckCollisionPointRec(ui.mouse, list) && !dragging;
        if (hot) rrect((Rectangle){ cell.x - 3, cell.y - 3, cell.width + 6, cell.height + 6 }, 10, T.ghost_hover);
        Rectangle box = { cell.x, cell.y, cell.width, THUMB_H };
        draw_thumb(it, box, 1);
        Node *on = node_for_path(it->path);
        if (on) DrawCircle((int)(box.x + box.width - 9), (int)(box.y + 9), 4, on->selected ? T.accent : T.green400);
        if (shelf_liked(it->path)) icon(ICON_HEART, 12, box.x + box.width - (on ? 30 : 18), box.y + 4, T.red400);
        text_trunc(F_REG, 10, it->name, cell.x + ui_f(2), box.y + THUMB_H + ui_f(2), ui_f(16), cell.width - ui_f(4), T.fg_secondary);
        if (hot) {
            ui_tooltip(cell, on ? "On the canvas — click to select it, drag to add another copy"
                                : "Click to place on the canvas, or drag it there");
            ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
            if (ui.lpress) { press_idx = i; press_at = ui.mouse; press_in_gallery = false; }
        }
    }
    EndScissorMode();
}

/* click vs drag of a pressed item (docked panel or gallery) */
static void press_update(void)
{
    if (press_idx < 0 || press_idx >= nitems) { press_idx = -1; return; }
    ShelfItem *it = &items[press_idx];
    if (!dragging && ui.ldown && (fabsf(ui.mouse.x - press_at.x) > 4 || fabsf(ui.mouse.y - press_at.y) > 4)) dragging = true;
    if (dragging) {
        ui.busy = true;
        ui.cursor_shape = MOUSE_CURSOR_RESIZE_ALL;
        ui.cur_layer = L_MODAL;
        float gh = ui_f(64), gw = fminf(ui_f(120), gh / fmaxf(it->aspect, .3f));
        Rectangle g = { ui.mouse.x - gw / 2, ui.mouse.y - gh / 2, gw, gh };
        shadow_lg(g, 8);
        draw_thumb(it, g, 0.85f);
    }
    if (!ui.ldown) {
        bool gallery = press_in_gallery;
        if (dragging) {
            if (gen_drop(ui.mouse, it->path)) {
                if (gallery) close_gallery();
            } else if (CheckCollisionPointRec(ui.mouse, view.rect)) {
                Vector2 f = screen_to_flow(ui.mouse);
                place(it, (Vector2){ f.x - 80, f.y - 50 }, true);
                if (gallery) close_gallery();
            }
        } else if (ui.lrel && !gallery && CheckCollisionPointRec(ui.mouse, (Rectangle){ 0, HEADER_H, SHELF_W, (float)GetScreenHeight() })) {
            Vector2 c = canvas_center_flow();
            place(it, (Vector2){ c.x - 120, c.y - 80 }, false);
        }
        dragging = false; press_idx = -1;
    }
}

/* ------------------------------------------------------------------ gallery */
typedef enum { GP_NONE, GP_VIEW, GP_MORE, GP_TAGS, GP_TAGFILTER } GPop;
static GPop gpop; static Rectangle gpop_anchor; static int tag_target;   /* item id, or 0 = the selection */
static int ftype;                 /* 0 all, 1 videos, 2 photos */
static bool fliked, show_hidden, select_mode, search_open;
static char ftags[MAX_FTAGS][TAG_LEN]; static int nftags;
static TextField tf_q, tf_tag;
static int focus_tag;   /* frames left to (re)claim focus: the opening click's release would drop it */
static float gscroll, gscroll_to;
static int anchor_vis = -1;
static double hover_since;
static int pending_pop; static int pending_frames;
static int lay_ids[64], nlay;     /* nodes just placed from the gallery, laid out once probed */

typedef struct { char t[TAG_LEN]; int n; } TagCount;

static void close_gallery(void)
{
    app.gallery_open = false; gpop = GP_NONE; ui.focus = nullptr; hover_id = 0;
    for (int i = 0; i < nitems; i++) {   /* hover strips are gallery-only */
        if (items[i].has_strip) UnloadTexture(items[i].strip);
        items[i].has_strip = items[i].strip_req = false;
    }
    settings_save();
}

static bool ftag_on(const char *t)
{
    for (int i = 0; i < nftags; i++) if (!strcmp(ftags[i], t)) return true;
    return false;
}

static void ftag_toggle(const char *t)
{
    for (int i = 0; i < nftags; i++)
        if (!strcmp(ftags[i], t)) { memmove(ftags[i], ftags[i + 1], (size_t)(nftags - i - 1) * TAG_LEN); nftags--; return; }
    if (nftags < MAX_FTAGS) str_copy(ftags[nftags++], TAG_LEN, t);
}

static bool ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) return true;
    for (; *hay; hay++) if (!strncasecmp(hay, needle, n)) return true;
    return false;
}

/* search: every word must match the file name or a tag; "#word" matches tags only (prefix) */
static bool search_match(const ShelfItem *it, const Meta *m, const char *q)
{
    char buf[256]; str_copy(buf, sizeof buf, q);
    for (char *save = nullptr, *w = strtok_r(buf, " ", &save); w; w = strtok_r(nullptr, " ", &save)) {
        bool tag_only = w[0] == '#';
        if (tag_only) w++;
        if (!*w) continue;
        bool ok = !tag_only && ci_contains(it->name, w);
        for (int t = 0; !ok && m && t < m->ntags; t++)
            ok = tag_only ? !strncasecmp(m->tags[t], w, strlen(w)) : ci_contains(m->tags[t], w);
        if (!ok) return false;
    }
    return true;
}

static bool passes(const ShelfItem *it)
{
    const Meta *m = meta_find(it->path);
    bool hidden = m && m->hidden;
    if (hidden != show_hidden) return false;
    if (ftype == 1 && it->kind != KIND_VIDEO) return false;
    if (ftype == 2 && it->kind != KIND_IMAGE) return false;
    if (fliked && !(m && m->liked)) return false;
    for (int i = 0; i < nftags; i++) if (!meta_has_tag(m, ftags[i])) return false;
    if (tf_q.buf[0] && !search_match(it, m, tf_q.buf)) return false;
    return true;
}

static int cmp_tagcount(const void *a, const void *b)
{
    const TagCount *x = a, *y = b;
    if (x->n != y->n) return y->n - x->n;
    return strcmp(x->t, y->t);
}

/* every tag on a shelf item, most used first */
static int all_tags(TagCount *out, int cap)
{
    int n = 0;
    for (int i = 0; i < nitems; i++) {
        const Meta *m = meta_find(items[i].path);
        for (int t = 0; m && t < m->ntags; t++) {
            int k = 0;
            while (k < n && strcmp(out[k].t, m->tags[t])) k++;
            if (k == n) { if (n == cap) continue; str_copy(out[n].t, TAG_LEN, m->tags[t]); out[n].n = 0; n++; }
            out[k].n++;
        }
    }
    for (int i = 0; i < nftags; i++) {   /* an active filter stays visible even with no items left */
        int k = 0;
        while (k < n && strcmp(out[k].t, ftags[i])) k++;
        if (k == n && n < cap) { str_copy(out[n].t, TAG_LEN, ftags[i]); out[n].n = 0; n++; }
    }
    qsort(out, (size_t)n, sizeof(TagCount), cmp_tagcount);
    return n;
}

static int nselected(void) { int n = 0; for (int i = 0; i < nitems; i++) n += items[i].sel; return n; }
static void clear_selection(void) { for (int i = 0; i < nitems; i++) items[i].sel = false; anchor_vis = -1; }

/* round toolbar button (Grok Imagine style) */
static bool gbtn(Rectangle r, IconId ic, const char *tip, bool active)
{
    bool hot = ui_hot(r);
    Color bg = active ? T.fg_primary : hot ? blend(T.fg_primary, T.surface_l1, .12f) : T.surface_l1;
    rrect(r, r.height / 2, bg);
    icon_center(ic, 16, r, active ? T.surface_base : T.fg_primary);
    if (hot) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; if (tip) ui_tooltip(r, tip); }
    return ui_clicked(r);
}

/* pill chip with optional icon; returns clicked; *x advances */
static bool gchip(float *x, float y, IconId ic, bool has_icon, const char *label, bool sel, const char *tip)
{
    float w = text_w(F_MED, 12, label) + ui_f(28) + (has_icon ? ui_f(20) : 0);
    Rectangle r = { *x, y, w, 36 };
    *x += w + 6;
    bool hot = ui_hot(r);
    Color bg = sel ? T.fg_primary : hot ? blend(T.fg_primary, T.surface_l1, .12f) : T.surface_l1;
    Color fg = sel ? T.surface_base : T.fg_primary;
    rrect(r, 18, bg);
    float tx = r.x + 14;
    if (has_icon) { icon(ic, 14, tx, r.y + 11, ic == ICON_HEART && sel ? T.red500 : fg); tx += 20; }
    text_line(F_MED, 12, label, tx, r.y, 36, fg);
    if (hot) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; if (tip) ui_tooltip(r, tip); }
    return ui_clicked(r);
}

static float gchip_w(bool has_icon, const char *label) { return text_w(F_MED, 12, label) + ui_f(28) + (has_icon ? ui_f(20) : 0) + ui_f(6); }

static int auto_cols(float w)
{
    int c = (int)lroundf(w / 170);
    return c < 2 ? 2 : c > 12 ? 12 : c;
}

/* add the given items to the canvas in a row-major block around the view center; selects them */
static int place_many(int *idx, int n)
{
    Vector2 c = canvas_center_flow();
    int cols = n < 4 ? n : 4, placed = 0;
    nlay = 0;
    select_all(false);
    for (int k = 0; k < n; k++) {
        ShelfItem *it = &items[idx[k]];
        Node *ex = node_for_path(it->path);
        int id = ex ? ex->id : media_add(it->path, c.x - cols * 130 + (k % cols) * 260, c.y - 80 + (k / cols) * 220, true);
        if (id > 0) { select_add(id); placed++; if (!ex && nlay < 64) lay_ids[nlay++] = id; }
    }
    return placed;
}

static void tag_popover(Rectangle *pr)
{
    TagCount tc[64]; int ntc = all_tags(tc, 64);
    int targets[MAX_ITEMS], nt = 0;
    for (int i = 0; i < nitems; i++)
        if (tag_target ? items[i].id == tag_target : items[i].sel) targets[nt++] = i;
    if (!nt) { gpop = GP_NONE; return; }
    int rows = ntc < 8 ? ntc : 8;
    float w = 260, h = 44 + rows * 30 + (ntc ? 8 : 0) + 48;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    Rectangle r = { fminf(gpop_anchor.x, sw - w - 8), gpop_anchor.y + gpop_anchor.height + 6, w, h };
    if (r.y + h > sh - 8) r.y = gpop_anchor.y - h - 6;
    if (r.x < 8) r.x = 8;
    *pr = r;
    ui_region(r, L_POPOVER);
    shadow_lg(r, 14);
    rrect_border(r, 14, T.border_l1, T.surface_l1);
    char title[64];
    if (nt == 1) snprintf(title, sizeof title, "Tags");
    else snprintf(title, sizeof title, "Tags · %d items", nt);
    text_line(F_MED, 12, title, r.x + 14, r.y + 8, 28, T.fg_primary);
    float y = r.y + 40;
    static float tscroll;
    if (ntc > rows) { if (ui_hot((Rectangle){ r.x, y, w, rows * 30.f })) tscroll -= ui.wheel * 30; }
    float maxs = (ntc - rows) * 30.f; if (tscroll > maxs) tscroll = maxs; if (tscroll < 0) tscroll = 0;
    BeginScissorMode((int)r.x, (int)y, (int)w, rows * 30);
    for (int k = 0; k < ntc; k++) {
        Rectangle row = { r.x + 6, y + k * 30 - tscroll, w - 12, 28 };
        if (row.y + row.height < y || row.y > y + rows * 30) continue;
        int have = 0;
        for (int t = 0; t < nt; t++) have += shelf_has_tag(items[targets[t]].path, tc[k].t);
        bool hot = ui_hot(row) && CheckCollisionPointRec(ui.mouse, (Rectangle){ r.x, y, w, rows * 30.f });
        if (hot) { rrect(row, 8, T.ghost_hover); ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; }
        Rectangle box = { row.x + 8, row.y + 6, 16, 16 };
        rrect_border(box, 4, have ? T.fg_primary : T.fg_secondary, have ? T.fg_primary : T.surface_l1);
        if (have == nt) icon_center(ICON_CHECK, 12, box, T.surface_base);
        else if (have) icon_center(ICON_MINUS, 12, box, T.surface_base);
        text_trunc(F_REG, 12, tc[k].t, row.x + 32, row.y, 28, row.width - 70, T.fg_primary);
        char cn[16]; snprintf(cn, sizeof cn, "%d", tc[k].n);
        text_line(F_REG, 10, cn, row.x + row.width - 8 - text_w(F_REG, 10, cn), row.y, 28, T.fg_secondary);
        if (hot && ui_clicked(row)) {   /* all have it → remove from all; otherwise add to all */
            for (int t = 0; t < nt; t++) shelf_tag(items[targets[t]].path, tc[k].t, have != nt);
        }
    }
    EndScissorMode();
    y += rows * 30 + (ntc ? 8 : 0);
    Rectangle fr = { r.x + 10, y, w - 20 - 60, 32 };
    if (focus_tag > 0) { focus_tag--; if (!ui.ldown) ui.focus = &tf_tag; else focus_tag++; }
    bool enter = ui_text_field(&tf_tag, fr, F_REG, 12, ntc ? "New tag…" : "Add a tag…", false);
    bool add = btn_primary((Rectangle){ r.x + w - 10 - 54, y, 54, 32 }, "Add", !tf_tag.buf[0]);
    if ((enter || add) && tf_tag.buf[0]) {
        for (int t = 0; t < nt; t++) shelf_tag(items[targets[t]].path, tf_tag.buf, true);
        tf_set(&tf_tag, "");
        ui.focus = &tf_tag;
    }
}

static void simple_popover(Rectangle *pr)
{
    float sw = (float)GetScreenWidth();
    float w = gpop == GP_VIEW ? 250 : gpop == GP_TAGFILTER ? 240 : 230;
    TagCount tc[64]; int ntc = gpop == GP_TAGFILTER ? all_tags(tc, 64) : 0;
    float h = gpop == GP_VIEW ? 156 : gpop == GP_TAGFILTER ? 44 + fminf(ntc, 10) * 30 + 8 : 4 * 34 + 12;
    Rectangle r = { fminf(gpop_anchor.x, sw - w - 8), gpop_anchor.y + gpop_anchor.height + 6, w, h };
    *pr = r;
    ui_region(r, L_POPOVER);
    shadow_lg(r, 14);
    rrect_border(r, 14, T.border_l1, T.surface_l1);
    if (gpop == GP_VIEW) {
        text_line(F_MED, 12, "Columns", r.x + 14, r.y + 8, 28, T.fg_primary);
        static const int opts[] = { 0, 2, 3, 4, 5, 6, 8, 10 };
        float x = r.x + 12, y = r.y + 40;
        for (int i = 0; i < 8; i++) {
            char l[8]; if (opts[i]) snprintf(l, sizeof l, "%d", opts[i]); else snprintf(l, sizeof l, "Auto");
            float cw = opts[i] ? 34 : 52;
            if (x + cw > r.x + w - 8) { x = r.x + 12; y += 36; }
            if (chip((Rectangle){ x, y, cw, 30 }, l, app.gallery_cols == opts[i], false)) { app.gallery_cols = opts[i]; settings_save(); }
            x += cw + 6;
        }
        text_wrap(F_REG, 10, "Auto fits ~170 px wide tiles to the window. Items keep their aspect ratio.",
                  r.x + 14, y + 42, w - 28, 14, T.fg_secondary, true);
    } else if (gpop == GP_MORE) {
        float y = r.y + 6;
        if (menu_item((Rectangle){ r.x + 6, y, w - 12, 32 }, ICON_REPEAT_2, "Rescan", nullptr, false, false)) { shelf_scan(); gpop = GP_NONE; }
        y += 34;
        if (menu_item((Rectangle){ r.x + 6, y, w - 12, 32 }, ICON_FOLDER_OPEN, "Open project folder", nullptr, false, false)) {
            open_folder(outputs_dir()); gpop = GP_NONE;
        }
        y += 34;
        if (menu_item((Rectangle){ r.x + 6, y, w - 12, 32 }, ICON_EYE_OFF, show_hidden ? "Back to visible items" : "Show hidden items", nullptr, false, show_hidden)) {
            show_hidden = !show_hidden; clear_selection(); gpop = GP_NONE;
        }
        y += 34;
        if (menu_item((Rectangle){ r.x + 6, y, w - 12, 32 }, ICON_PANEL_LEFT, "Docked panel instead", "G", false, false)) {
            gpop = GP_NONE; shelf_set_docked(true); close_gallery();
        }
    } else {
        text_line(F_MED, 12, "Filter by tag", r.x + 14, r.y + 8, 28, T.fg_primary);
        for (int k = 0; k < ntc && k < 10; k++) {
            Rectangle row = { r.x + 6, r.y + 40 + k * 30, w - 12, 28 };
            bool on = ftag_on(tc[k].t), hot = ui_hot(row);
            if (hot || on) rrect(row, 8, on ? T.ghost_active : T.ghost_hover);
            icon(ICON_TAG, 14, row.x + 8, row.y + 7, on ? T.fg_primary : T.fg_secondary);
            text_trunc(F_REG, 12, tc[k].t, row.x + 30, row.y, 28, row.width - 70, T.fg_primary);
            char cn[16]; snprintf(cn, sizeof cn, "%d", tc[k].n);
            text_line(F_REG, 10, cn, row.x + row.width - 8 - text_w(F_REG, 10, cn), row.y, 28, T.fg_secondary);
            if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
            if (ui_clicked(row)) ftag_toggle(tc[k].t);
        }
    }
}

static float action_bar(float sw, float sh)
{
    int ns = nselected();
    if (!select_mode || !ns) return 0;
    int idx[MAX_ITEMS], n = 0, nimg = 0;
    for (int i = 0; i < nitems; i++) if (items[i].sel) { idx[n++] = i; nimg += items[i].kind == KIND_IMAGE; }
    bool mixed = nimg && nimg < n;
    bool all_liked = true;
    for (int k = 0; k < n; k++) all_liked &= shelf_liked(items[idx[k]].path);
    char cnt[32]; snprintf(cnt, sizeof cnt, "%d selected", ns);
    struct { IconId ic; const char *l; const char *tip; bool dis; } b[] = {
        { ICON_PLUS, "Add to canvas", "Place the selected items on the canvas and select them there", false },
        { ICON_SPARKLES, "Upscale", mixed ? "Select only images or only videos to upscale them together"
                                          : "Place them on the canvas and open Upscale (one queued job per item)", mixed },
        { ICON_FILM, "Make video", "Place the images on the canvas and open Make video (selection order)", nimg < 2 },
        { ICON_HEART, all_liked ? "Unlike" : "Like", "Like / unlike all selected", false },
        { ICON_TAG, "Tags…", "Add or remove tags on all selected", false },
        { ICON_EYE_OFF, show_hidden ? "Unhide" : "Hide", show_hidden ? "Show these on the shelf again" : "Hide from the shelf (files stay on disk)", false },
    };
    constexpr int NB = (int)(sizeof b / sizeof b[0]);
    float w = 16 + text_w(F_MED, 12, cnt) + 16;
    for (int i = 0; i < NB; i++) w += text_w(F_MED, 12, b[i].l) + 40 + 6;
    w += 36 + 10;
    Rectangle bar = { roundf((sw - w) / 2), sh - 16 - 52, w, 52 };
    ui.cur_layer = L_MENU;   /* above the grid: a click on the bar never reaches the tile under it */
    ui_region(bar, L_MENU);
    shadow_lg(bar, 26);
    rrect_border(bar, 26, T.border_l1, T.surface_l1);
    text_line(F_MED, 12, cnt, bar.x + 18, bar.y, 52, T.fg_primary);
    float x = bar.x + 16 + text_w(F_MED, 12, cnt) + 16;
    for (int i = 0; i < NB; i++) {
        float bw = text_w(F_MED, 12, b[i].l) + 40;
        Rectangle r = { x, bar.y + 8, bw, 36 };
        x += bw + 6;
        if (ui_hot(r)) ui_tooltip(r, b[i].tip);
        if (!btn_outline(r, b[i].ic, b[i].l, b[i].dis, false)) continue;
        switch (i) {
        case 0: case 1: case 2: {
            int pn = 0, pidx[MAX_ITEMS];
            for (int k = 0; k < n; k++) if (i != 2 || items[idx[k]].kind == KIND_IMAGE) pidx[pn++] = idx[k];
            int placed = place_many(pidx, pn);
            close_gallery();
            if (i == 0) app_notice(false, "Placed %d item%s on the canvas.", placed, placed == 1 ? "" : "s");
            else { pending_pop = i == 1 ? POP_UPSCALE : POP_MAKE_VIDEO; pending_frames = 0; }
            clear_selection();
            ui.cur_layer = L_HUD;
            return 0;
        }
        case 3: for (int k = 0; k < n; k++) meta_get(items[idx[k]].path)->liked = !all_liked; meta_save(); break;
        case 4: tag_target = 0; gpop = GP_TAGS; gpop_anchor = r; tf_set(&tf_tag, ""); focus_tag = 4; break;
        case 5: for (int k = 0; k < n; k++) meta_get(items[idx[k]].path)->hidden = !show_hidden; meta_save(); clear_selection(); break;
        }
    }
    Rectangle cl = { x + 4, bar.y + 8, 36, 36 };
    if (btn_ghost_icon(cl, ICON_X, 16, "Clear selection (Esc)", false, false)) clear_selection();
    ui.cur_layer = L_HUD;
    return 52 + 16;
}

static void gallery_draw(void)
{
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    Rectangle win = { 0, 0, sw, sh };
    /* Esc is decided against the state before this frame's widgets (a text field drops focus on Esc itself) */
    bool esc = key_pressed(KEY_ESCAPE);
    TextField *focus0 = ui.focus; GPop gpop0 = gpop;
    ui.cur_layer = L_HUD;
    ui_region(win, L_HUD);
    DrawRectangleRec(win, T.dark ? (Color){ 6, 6, 6, 255 } : T.surface_inset);

    /* ---------------- toolbar */
    constexpr float TB = 60;
    float y = 12;
    float right_end = fminf(sw - 16, jobs_indicator_left() - 8);
    float x = 16;
    if (gbtn((Rectangle){ x, y, 36, 36 }, ICON_PANEL_LEFT, "Docked panel (G)", false)) { shelf_set_docked(true); close_gallery(); return; }
    x += 42;
    if (gbtn((Rectangle){ x, y, 36, 36 }, ICON_UPLOAD, "Load media… (Ctrl+O)", false)) { load_media_open(); return; }
    x += 42;
    if (gbtn((Rectangle){ x, y, 36, 36 }, ICON_SEARCH, "Search names and tags (#tag: tags only)", search_open)) {
        search_open = !search_open; ui.focus = search_open ? &tf_q : nullptr; if (!search_open) tf_set(&tf_q, "");
    }
    x += 42;
    if (gbtn((Rectangle){ x, y, 36, 36 }, ICON_ARROW_LEFT, "Back to the canvas (Esc)", false)) { close_gallery(); return; }
    x += 50;

    /* right group, laid out first so the chips know where to stop */
    float rx = right_end;
    Rectangle sbtn = { rx - 36, y, 36, 36 }; rx -= 42;
    float selw = text_w(F_MED, 12, "Select") + 48;
    Rectangle selb = { rx - selw, y, selw, 36 }; rx -= selw + 6;
    float vieww = text_w(F_MED, 12, "View") + 48;
    Rectangle viewb = { rx - vieww, y, vieww, 36 }; rx -= vieww + 6;
    Rectangle qf = { 0 };
    if (search_open) { float qw = fminf(220, fmaxf(140, rx - x - 420)); qf = (Rectangle){ rx - qw, y, qw, 36 }; rx -= qw + 8; }

    if (gchip(&x, y, ICON_HEART, false, "All", ftype == 0 && !fliked && !nftags, "Everything (clears type, liked and tag filters)")) {
        ftype = 0; fliked = false; nftags = 0;
    }
    if (gchip(&x, y, ICON_VIDEO, true, "Videos", ftype == 1, "Only videos")) ftype = ftype == 1 ? 0 : 1;
    if (gchip(&x, y, ICON_IMAGE, true, "Photos", ftype == 2, "Only images")) ftype = ftype == 2 ? 0 : 2;
    if (gchip(&x, y, ICON_HEART, true, "Liked", fliked, "Only liked items")) fliked = !fliked;
    TagCount tc[64]; int ntc = all_tags(tc, 64);
    int shown = 0;
    if (ntc) {
        DrawRectangle((int)x + 2, (int)y + 8, 1, 20, T.border_l1); x += 9;
        for (int k = 0; k < ntc; k++) {
            float need = gchip_w(true, tc[k].t) + (k + 1 < ntc ? 64 : 0) + 42;
            if (x + need + (show_hidden ? gchip_w(true, "Hidden") + 6 : 0) > rx) break;
            char tip[96]; snprintf(tip, sizeof tip, "Only items tagged “%s” (%d) — combines with the other filters", tc[k].t, tc[k].n);
            if (gchip(&x, y, ICON_TAG, true, tc[k].t, ftag_on(tc[k].t), tip)) ftag_toggle(tc[k].t);
            shown++;
        }
        if (shown < ntc) {
            char more[16]; snprintf(more, sizeof more, "+%d", ntc - shown);
            float bx = x;
            int act = 0; for (int k = shown; k < ntc; k++) act += ftag_on(tc[k].t);
            if (gchip(&x, y, ICON_TAGS, true, more, act > 0, "More tags")) { gpop = gpop == GP_TAGFILTER ? GP_NONE : GP_TAGFILTER; gpop_anchor = (Rectangle){ bx, y, 60, 36 }; }
        }
    }
    Rectangle moreb = { x, y, 36, 36 };
    if (gbtn(moreb, ICON_ELLIPSIS, "More: rescan, open project folder, hidden items, docked panel", gpop == GP_MORE)) { gpop = gpop == GP_MORE ? GP_NONE : GP_MORE; gpop_anchor = moreb; }
    if (show_hidden) {
        x += 42;
        if (gchip(&x, y, ICON_EYE_OFF, true, "Hidden", true, "Showing hidden items (select them to unhide) — click to go back")) { show_hidden = false; clear_selection(); }
    }

    if (search_open) {
        rrect(qf, 18, T.surface_l1);
        icon(ICON_SEARCH, 14, qf.x + 12, qf.y + 11, T.fg_secondary);
        ui_text_field(&tf_q, (Rectangle){ qf.x + 32, qf.y + 2, qf.width - 36, qf.height - 4 }, F_REG, 12, "Search names, #tags", false);
    }
    {
        bool hot = ui_hot(viewb);
        rrect(viewb, 18, gpop == GP_VIEW ? T.fg_primary : hot ? blend(T.fg_primary, T.surface_l1, .12f) : T.surface_l1);
        Color fg = gpop == GP_VIEW ? T.surface_base : T.fg_primary;
        icon(ICON_LAYOUT_GRID, 14, viewb.x + 14, viewb.y + 11, fg);
        text_line(F_MED, 12, "View", viewb.x + 34, viewb.y, 36, fg);
        if (hot) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; ui_tooltip(viewb, "Columns"); }
        if (ui_clicked(viewb)) { gpop = gpop == GP_VIEW ? GP_NONE : GP_VIEW; gpop_anchor = viewb; }
    }
    {
        bool hot = ui_hot(selb);
        rrect(selb, 18, select_mode ? T.fg_primary : hot ? blend(T.fg_primary, T.surface_l1, .12f) : T.surface_l1);
        Color fg = select_mode ? T.surface_base : T.fg_primary;
        icon(ICON_MOUSE_POINTER_2, 14, selb.x + 14, selb.y + 11, fg);
        text_line(F_MED, 12, "Select", selb.x + 34, selb.y, 36, fg);
        if (hot) { ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND; ui_tooltip(selb, "Select several items (Shift: range, Ctrl+A: all shown) to like, tag, hide or send them to the canvas"); }
        if (ui_clicked(selb)) { select_mode = !select_mode; if (!select_mode) clear_selection(); }
    }
    if (gbtn(sbtn, ICON_SEARCH, "Search", search_open)) { search_open = !search_open; ui.focus = search_open ? &tf_q : nullptr; if (!search_open) tf_set(&tf_q, ""); }

    /* ---------------- masonry grid */
    float bottom_pad = select_mode && nselected() ? 52 + 24 : 0;
    Rectangle area = { 0, TB, sw, sh - TB };
    int vis[MAX_ITEMS], nvis = 0;
    for (int i = 0; i < nitems; i++) if (passes(&items[i])) vis[nvis++] = i;
    int cols = app.gallery_cols > 0 ? app.gallery_cols : auto_cols(sw);
    const float GAP = ui_f(2);
    const float PAD = ui_f(4);
    float colw = (sw - 2 * PAD - (cols - 1) * GAP) / cols;
    static Rectangle *rects; static int rcap;
    if (rcap < nvis) { rcap = nvis + 64; rects = realloc(rects, sizeof(Rectangle) * (size_t)rcap); }
    float colh[16] = { 0 };
    for (int v = 0; v < nvis; v++) {
        int c = 0;
        for (int k = 1; k < cols; k++) if (colh[k] < colh[c] - .5f) c = k;
        float h = roundf(colw * fminf(fmaxf(items[vis[v]].aspect, .25f), 3.f));
        rects[v] = (Rectangle){ PAD + c * (colw + GAP), colh[c], colw, h };
        colh[c] += h + GAP;
    }
    float content = 0; for (int k = 0; k < cols; k++) content = fmaxf(content, colh[k]);
    content += PAD + bottom_pad;
    bool over_grid = CheckCollisionPointRec(ui.mouse, area) && ui.hover_layer == L_HUD && !gpop;
    if (over_grid && ui.wheel) gscroll_to -= ui.wheel * 120;
    float maxs = fmaxf(0, content - area.height);
    gscroll_to = fminf(fmaxf(gscroll_to, 0), maxs);
    float d = gscroll_to - gscroll;
    if (fabsf(d) > .5f) { gscroll += d * fminf(1, GetFrameTime() * 14); ui.busy = true; } else gscroll = gscroll_to;

    if (!nvis) {
        const char *msg = nitems == 0 ? "Nothing here yet. Images and videos in the project folder (outputs and anything you add) show up here, newest first."
                        : show_hidden ? "No hidden items." : "Nothing matches these filters.";
        text_center(F_REG, 12, msg, (Rectangle){ 0, TB + 40, sw, 24 }, T.fg_secondary);
    }

    BeginScissorMode((int)area.x, (int)area.y, (int)area.width, (int)area.height);
    int new_hover = 0, loaded = 0;
    for (int i = 0; i < nitems; i++) loaded += items[i].has_tex;
    for (int v = 0; v < nvis; v++) {
        ShelfItem *it = &items[vis[v]];
        Rectangle r = rects[v]; r.y += area.y + PAD - gscroll;
        bool near = r.y + r.height > area.y - sh && r.y < area.y + area.height + sh;
        if (!near) {   /* far away: free the texture when many are loaded (the disk cache brings it back fast) */
            if (loaded > 300 && it->has_tex && (r.y + r.height < area.y - 3 * sh || r.y > area.y + 4 * sh)) {
                UnloadTexture(it->tex); it->has_tex = false; it->requested = false; loaded--;
            }
            continue;
        }
        request_thumb(it);
        if (r.y + r.height < area.y || r.y > area.y + area.height) continue;
        bool hot = over_grid && CheckCollisionPointRec(ui.mouse, r) && !dragging;
        const Meta *m = meta_find(it->path);
        DrawRectangleRec(r, T.dark ? (Color){ 18, 18, 18, 255 } : T.surface_base);
        if (it->has_tex) {
            bool strip = hot && it->kind == KIND_VIDEO && it->has_strip;
            if (strip) {   /* play on hover: 8 frames spread over the clip */
                float fw = it->strip.width / 8.f;
                int f = (int)(ui.now * 2.5) % 8;
                draw_tex_fit(it->strip, (Rectangle){ f * fw, 0, fw, (float)it->strip.height }, r, 1, true);
                ui.busy = true;
            } else draw_tex_fit(it->tex, (Rectangle){ 0, 0, (float)it->tex.width, (float)it->tex.height }, r, 1, true);
        } else if (it->failed) icon_center(ICON_TRIANGLE_ALERT, 16, r, T.fg_secondary);
        else spinner(r.x + r.width / 2, r.y + r.height / 2, 16, T.fg_secondary);
        DrawRectangleLinesEx(r, 1, it->sel ? T.accent : hot ? with_alpha(WHITE, .35f) : with_alpha(T.dark ? WHITE : BLACK, .08f));
        if (it->sel) DrawRectangleLinesEx((Rectangle){ r.x + 1, r.y + 1, r.width - 2, r.height - 2 }, 2, T.accent);
        if (it->kind == KIND_VIDEO) {
            Rectangle b = { r.x + 6, r.y + r.height - 22, 22, 16 };
            rrect(b, 4, (Color){ 0, 0, 0, 150 });
            icon_center(ICON_PLAY, 12, b, WHITE);
        }
        if (m && m->liked && !hot) icon(ICON_HEART, 14, r.x + r.width - 22, r.y + 8, T.red400);
        Node *on = node_for_path(it->path);
        if (on && !hot) DrawCircle((int)(r.x + r.width - (m && m->liked ? 32 : 14)), (int)(r.y + 15), 4, on->selected ? T.accent : T.green400);
        if (select_mode) {
            Rectangle cb = { r.x + 8, r.y + 8, 20, 20 };
            rrect_border(cb, 5, it->sel ? T.accent : with_alpha(WHITE, .8f), it->sel ? T.accent : (Color){ 0, 0, 0, 110 });
            if (it->sel) icon_center(ICON_CHECK, 14, cb, WHITE);
        }
        if (hot) {
            new_hover = it->id;
            if (it->kind == KIND_VIDEO && !it->strip_req && ui.now - hover_since > .25 && hover_id == it->id) {
                it->strip_req = true; media_thumb_request(it->id, it->path, it->kind, 2);
            }
            /* bottom gradient: name + tags */
            float gh = fminf(r.height, ui_f(64));
            DrawRectangleGradientV((int)r.x, (int)(r.y + r.height - gh), (int)r.width, (int)gh, (Color){ 0, 0, 0, 0 }, (Color){ 0, 0, 0, 190 });
            float ty = r.y + r.height - 22;
            if (m && m->ntags) {
                float tx = r.x + 8 + (it->kind == KIND_VIDEO ? 26 : 0);
                for (int t = 0; t < m->ntags; t++) {
                    float tw = text_w(F_REG, 10, m->tags[t]) + 12;
                    if (tx + tw > r.x + r.width - 8) break;
                    Rectangle tr = { tx, ty + 1, tw, 16 };
                    rrect(tr, 8, with_alpha(WHITE, .22f));
                    text_center(F_REG, 10, m->tags[t], tr, WHITE);
                    tx += tw + 4;
                }
                ty -= 20;
            }
            text_trunc(F_REG, 10, it->name, r.x + 8 + (it->kind == KIND_VIDEO && !(m && m->ntags) ? 26 : 0), ty, 18, r.width - 16 - 26, with_alpha(WHITE, .9f));
            /* like + tag buttons */
            Rectangle hb = { r.x + r.width - 34, r.y + 6, 28, 28 }, tb = { r.x + r.width - 66, r.y + 6, 28, 28 };
            bool liked = m && m->liked;
            bool hh = CheckCollisionPointRec(ui.mouse, hb), th = CheckCollisionPointRec(ui.mouse, tb);
            rrect(hb, 14, (Color){ 0, 0, 0, hh ? 200 : 130 });
            icon_center(ICON_HEART, 14, hb, liked ? T.red400 : WHITE);
            rrect(tb, 14, (Color){ 0, 0, 0, th ? 200 : 130 });
            icon_center(ICON_TAG, 14, tb, WHITE);
            if (hh) ui_tooltip(hb, liked ? "Unlike" : "Like");
            else if (th) ui_tooltip(tb, "Tags");
            else ui_tooltip(r, select_mode ? "Click to select (Shift: range)" : on ? "On the canvas — click to select it there, drag to add another copy"
                                                                                   : "Click to place on the canvas, or drag it there");
            ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
            if (ui.lpress) {
                if (hh) shelf_set_liked(it->path, !liked);
                else if (th) {
                    tag_target = it->sel && nselected() > 1 ? 0 : it->id;
                    gpop = GP_TAGS; gpop_anchor = tb; tf_set(&tf_tag, ""); focus_tag = 4;
                } else if (select_mode) {
                    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
                    if (shift && anchor_vis >= 0 && anchor_vis < nvis) {
                        int a = anchor_vis < v ? anchor_vis : v, b = anchor_vis < v ? v : anchor_vis;
                        for (int k = a; k <= b; k++) items[vis[k]].sel = true;
                    } else { it->sel = !it->sel; anchor_vis = v; }
                } else { press_idx = vis[v]; press_at = ui.mouse; press_in_gallery = true; }
            }
        }
    }
    EndScissorMode();
    if (new_hover != hover_id) {
        for (int i = 0; i < nitems; i++)
            if (items[i].id == hover_id && items[i].has_strip) { UnloadTexture(items[i].strip); items[i].has_strip = false; items[i].strip_req = false; }
        hover_id = new_hover; hover_since = ui.now;
        if (new_hover) ui.busy = true;   /* keep frames coming so the strip request fires */
    } else if (hover_id && ui.now - hover_since < .5) ui.busy = true;

    /* click (no drag) in the gallery: place / select on the canvas and go back to it */
    if (press_idx >= 0 && press_in_gallery && !ui.ldown && !dragging) {
        if (ui.lrel) {
            ShelfItem *it = &items[press_idx];
            Vector2 c = canvas_center_flow();
            place(it, (Vector2){ c.x - 120, c.y - 80 }, false);
            close_gallery();
        }
        press_idx = -1;
        return;
    }

    action_bar(sw, sh);

    /* ---------------- popovers */
    if (gpop) {
        ui.cur_layer = L_POPOVER;
        Rectangle pr = { 0 };
        if (gpop == GP_TAGS) tag_popover(&pr); else simple_popover(&pr);
        if (gpop && ui.lpress && !CheckCollisionPointRec(ui.mouse, pr) && !CheckCollisionPointRec(ui.mouse, gpop_anchor)) { gpop = GP_NONE; if (ui.focus == &tf_tag) ui.focus = nullptr; }
        ui.cur_layer = L_HUD;
    }

    /* ---------------- keys */
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    if (esc) {   /* one step back per press; the last one returns to the canvas */
        if (focus0 == &tf_q) { ui.focus = nullptr; if (!tf_q.buf[0]) search_open = false; }
        else if (focus0) ui.focus = nullptr;
        else if (gpop0) gpop = GP_NONE;
        else if (select_mode && nselected()) clear_selection();
        else if (select_mode) select_mode = false;
        else if (search_open && tf_q.buf[0]) { tf_set(&tf_q, ""); search_open = false; }
        else close_gallery();
    }
    if (!ui.focus && ctrl && key_pressed(KEY_A)) { select_mode = true; for (int v = 0; v < nvis; v++) items[vis[v]].sel = true; }
    if (!ui.focus && ctrl && key_pressed(KEY_F)) { search_open = true; ui.focus = &tf_q; }
    if (!ui.focus && !ctrl && key_pressed(KEY_SLASH)) { search_open = true; ui.focus = &tf_q; }
    if (!ui.focus && (key_pressed(KEY_HOME))) gscroll_to = 0;
    if (!ui.focus && (key_pressed(KEY_END))) gscroll_to = maxs;
    if (!ui.focus && key_pressed(KEY_PAGE_DOWN)) gscroll_to += area.height * .9f;
    if (!ui.focus && key_pressed(KEY_PAGE_UP)) gscroll_to -= area.height * .9f;
}

/* ------------------------------------------------------------------ entry points */
void shelf_draw(void)
{
    if ((app.shelf_open || app.gallery_open) && press_idx < 0 && !dragging) shelf_poll();
    if (!app.gallery_open || dragging) docked_draw();
    if (!app.gallery_open) {
        /* Upscale / Make video from the gallery's Select mode: open the popover once the nodes exist */
        if (nlay) {   /* row-wrapped block (4 per row) once the sizes are known */
            bool ready = true;
            for (int k = 0; k < nlay; k++) { Node *n = node_by_id(lay_ids[k]); if (n && !n->probed && !n->failed) ready = false; }
            if (ready) {
                Vector2 c = canvas_center_flow();
                float x0 = c.x - 200, x = x0, y = c.y - 150, rowh = 0;
                for (int k = 0; k < nlay; k++) {
                    Node *n = node_by_id(lay_ids[k]);
                    if (!n) continue;
                    if (k && k % 4 == 0) { x = x0; y += rowh + 60; rowh = 0; }
                    n->x = x; n->y = y;
                    x += n->disp_w + 40; rowh = fmaxf(rowh, n->disp_h);
                }
                canvas_focus(lay_ids[0]);
                nlay = 0;
            }
            ui.busy = true;
        }
        if (pending_pop && !nlay) {
            Rectangle a = { roundf(view.rect.x + view.rect.width / 2 - 60), view.rect.y + view.rect.height - 24 - 36, 120, 36 };
            if (++pending_frames > 2) { popover_open((PopKind)pending_pop, a, true); pending_pop = 0; }
            ui.busy = true;
        }
        if (press_idx >= 0) press_update();
    }
}

/* drawn last over everything (after the terminal) when the gallery is open */
void shelf_gallery_draw(void)
{
    if (!app.gallery_open || app.start_open) return;
    if (press_idx < 0 && !dragging) shelf_poll();
    if (dragging) { press_update(); return; }   /* the canvas shows through while dragging an item onto it */
    if (gallery_fresh && !ui.ldown && !ui.lrel) gallery_fresh = false;
    if (gallery_fresh) {   /* the click that opened it (maximize button) sits right where ← Back is */
        bool lp = ui.lpress, lr = ui.lrel;
        ui.lpress = ui.lrel = false;
        gallery_draw();
        ui.lpress = lp; ui.lrel = lr;
        if (!ui.ldown && !ui.lrel) gallery_fresh = false;   /* until the opening click is fully released */
        return;
    }
    gallery_draw();
    if (app.gallery_open && press_idx >= 0) press_update();
}
