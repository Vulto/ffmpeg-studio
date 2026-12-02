/* Projects. A new project is <config_dir>/<name>/ (usually ~/.config/ffmpeg-studio/<name>/).
 * Opening an existing folder anywhere adopts it in place (nothing is moved).
 *
 *   <folder>/<folder name>.ffsproj   canvas: media, positions, per-item settings, wires, view
 *   <folder>/shelf.txt               likes, tags, hidden items, generated outputs (shelf.c)
 *   <folder>/jobs.log                job output (status.c)
 *   <folder>/…                       imported media (copied in) and every output of the presets
 *
 * The .ffsproj is plain text and is autosaved on switch / quit:
 *
 *   ffsproj 1
 *   view <ox> <oy> <zoom>
 *   node <id> <x> <y> <is_output> <loop -1|0|1> <speed> <path>     (path relative to the file when inside its folder)
 *   wire <from id> <to id>
 */
#include "app.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <math.h>
#include <ftw.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

void dir_of(const char *path, char *out, size_t cap)
{
    str_copy(out, cap, path);
    char *sl = strrchr(out, '/');
    if (sl) *sl = 0; else str_copy(out, cap, ".");
}

bool project_save(const char *path)
{
    char dir[PATH_MAX], tmp[PATH_MAX + 8];
    dir_of(path, dir, sizeof dir);
    ensure_dir(dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    size_t dl = strlen(dir);
    fprintf(f, "ffsproj 1\n# FFmpeg Studio project — %d item(s), %d wire(s)\n", nodes.count, nwires);
    /* stored as if the media shelf were closed (the shelf shifts the canvas origin by SHELF_W) */
    fprintf(f, "view %f %f %f\n", view.ox + (app.shelf_open ? SHELF_W : 0), view.oy, view.zoom);
    for (int i = 0; i < nodes.count; i++) {
        const Node *n = &nodes.items[i];
        const char *p = n->path;
        if (!strncmp(p, dir, dl) && p[dl] == '/') p += dl + 1;   /* portable: relative to the project folder */
        fprintf(f, "node %d %f %f %d %d %g %s\n", n->id, n->x, n->y, n->is_output, n->loop, n->speed > 0 ? n->speed : 1, p);
    }
    for (int i = 0; i < nwires; i++) fprintf(f, "wire %d %d\n", wires[i].a, wires[i].b);
    bool ok = fflush(f) == 0 && !ferror(f);
    ok &= fclose(f) == 0;
    if (ok) ok = rename(tmp, path) == 0;
    else unlink(tmp);
    return ok;
}

bool project_load(const char *path, bool replace)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    if (replace) {
        player_stop();
        while (nodes.count) node_remove(nodes.items[nodes.count - 1].id);
        nwires = 0;
        undo_clear();
    }
    char dir[PATH_MAX]; dir_of(path, dir, sizeof dir);
    typedef struct { int old, now; } Map;
    int mcap = 256, nmap = 0, missing = 0;
    Map *map = malloc(sizeof(Map) * (size_t)mcap);
    int (*pending)[2] = nullptr; int npend = 0, pcap = 0;
    char line[PATH_MAX + 160];
    bool have_view = false, v1 = false;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        float x, y, z, sp; int id, out, lp = -1, off = 0, a, b;
        if (!strncmp(line, "ffsproj ", 8)) { v1 = true; continue; }
        if (line[0] == '#' || !line[0]) continue;
        if (sscanf(line, "view %f %f %f", &x, &y, &z) == 3) { view.ox = x - (app.shelf_open ? SHELF_W : 0); view.oy = y; view.zoom = z; have_view = true; continue; }
        if (sscanf(line, "wire %d %d", &a, &b) == 2) {
            if (npend == pcap) { pcap = pcap ? pcap * 2 : 64; pending = realloc(pending, sizeof *pending * (size_t)pcap); }
            pending[npend][0] = a; pending[npend][1] = b; npend++;
            continue;
        }
        const char *p = nullptr;
        id = 0; sp = 1;
        if (v1 && sscanf(line, "node %d %f %f %d %d %f %n", &id, &x, &y, &out, &lp, &sp, &off) == 6 && off > 0) p = line + off;
        else if (!v1 && sscanf(line, "node %f %f %d %d %n", &x, &y, &out, &lp, &off) == 4 && off > 0) p = line + off;   /* older sessions */
        else if (!v1 && (off = 0, lp = -1, sscanf(line, "node %f %f %d %n", &x, &y, &out, &off)) == 3 && off > 0) p = line + off;
        if (!p) continue;
        char full[PATH_MAX];
        if (p[0] == '/') str_copy(full, sizeof full, p); else snprintf(full, sizeof full, "%s/%s", dir, p);
        if (!file_exists(full)) { missing++; continue; }
        int nid = media_add(full, x, y, out);
        Node *nd = nid > 0 ? node_by_id(nid) : nullptr;
        if (!nd) continue;
        nd->loop = (signed char)(lp < -1 || lp > 1 ? -1 : lp);
        nd->speed = sp >= 0.25f && sp <= 4 ? sp : 1;
        if (nmap == mcap) { mcap *= 2; map = realloc(map, sizeof(Map) * (size_t)mcap); }
        map[nmap++] = (Map){ id, nid };
    }
    fclose(f);
    for (int i = 0; i < npend; i++) {   /* ids in the file → ids of the new nodes */
        int na = 0, nb = 0;
        for (int k = 0; k < nmap; k++) { if (map[k].old == pending[i][0]) na = map[k].now; if (map[k].old == pending[i][1]) nb = map[k].now; }
        if (na && nb) wire_add(na, nb);
    }
    free(map); free(pending);
    if (have_view && nodes.count) view.fit_pending = false;
    else if (nodes.count) view.fit_pending = true;
    if (missing && replace) app_notice(true, "%d file(s) from %s are missing and were skipped.", missing, path_base(path));
    return true;
}

/* ------------------------------------------------------------------ recent projects (their .ffsproj paths) */
static void recent_path(char *out, size_t cap) { snprintf(out, cap, "%s/recent.txt", config_dir()); }

static void recent_write(void)
{
    ensure_dir(config_dir());
    char p[PATH_MAX + 16]; recent_path(p, sizeof p);
    FILE *f = fopen(p, "w");
    if (!f) return;
    for (int i = 0; i < app.nrecent; i++) fprintf(f, "%s\n", app.recent[i]);
    fclose(f);
}

void recent_load(void)
{
    char p[PATH_MAX + 16]; recent_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    app.nrecent = 0;
    int dropped = 0;
    if (!f) return;
    char line[PATH_MAX];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        if (line[0] == '/' && file_exists(line) && app.nrecent < RECENT_MAX) str_copy(app.recent[app.nrecent++], PATH_MAX, line);
        else if (line[0] == '/') dropped++;
    }
    fclose(f);
    if (dropped) recent_write();   /* silently drop folders that no longer exist (not a user de-list) */
}

void recent_add(const char *path)
{
    int k = 0;
    static char keep[RECENT_MAX][PATH_MAX];
    str_copy(keep[k++], PATH_MAX, path);
    for (int i = 0; i < app.nrecent && k < RECENT_MAX; i++) if (strcmp(app.recent[i], path)) str_copy(keep[k++], PATH_MAX, app.recent[i]);
    memcpy(app.recent, keep, sizeof keep[0] * (size_t)k);
    app.nrecent = k;
    recent_write();
}

static void recent_replace(const char *old, const char *now)
{
    for (int i = 0; i < app.nrecent; i++) if (!strcmp(app.recent[i], old)) str_copy(app.recent[i], PATH_MAX, now);
    recent_write();
}

void window_title_update(void)
{
    if (!IsWindowReady()) return;
    if (app.project_dir[0]) SetWindowTitle(TextFormat("%s — FFmpeg Studio", project_name()));
    else SetWindowTitle("FFmpeg Studio");
}

/* ------------------------------------------------------------------ the project model */
const char *project_name(void) { return app.project_dir[0] ? path_base(app.project_dir) : ""; }

bool project_file_in(const char *dir, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s.ffsproj", dir, path_base(dir));
    if (file_exists(out)) return true;
    DIR *d = opendir(dir);   /* a folder with any single .ffsproj counts too */
    struct dirent *e; char best[256] = "";
    while (d && (e = readdir(d)))
        if (e->d_name[0] != '.' && !strcmp(path_ext(e->d_name), ".ffsproj") && (!best[0] || strcmp(e->d_name, best) < 0)) str_copy(best, sizeof best, e->d_name);
    if (d) closedir(d);
    if (best[0]) { snprintf(out, cap, "%s/%s", dir, best); return true; }
    snprintf(out, cap, "%s/%s.ffsproj", dir, path_base(dir));
    return false;
}

/* a folder name: trimmed, no slashes, not hidden, not "." / ".." */
static bool reserved_name(const char *nm)
{
    static const char *r[] = { "settings.ini", "recent.txt", "xai_key", "shelf.txt", "jobs.log", nullptr };
    for (int i = 0; r[i]; i++) if (!strcmp(nm, r[i])) return true;
    return false;
}

static bool clean_name(const char *in, char *out, size_t cap)
{
    while (*in == ' ') in++;
    str_copy(out, cap, in);
    size_t n = strlen(out);
    while (n && (out[n - 1] == ' ' || out[n - 1] == '\n')) out[--n] = 0;
    if (!n) { app_notice(true, "Enter a project name."); return false; }
    if (strchr(out, '/') || !strcmp(out, ".") || !strcmp(out, "..") || out[0] == '.' || n > 100) {
        app_notice(true, "A project name can't contain “/”, be “.” or “..”, start with a dot or be longer than 100 characters.");
        return false;
    }
    return true;
}

static void path_home(const char *p, char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (home && home[0] && !strncmp(p, home, strlen(home)) && (p[strlen(home)] == '/' || p[strlen(home)] == 0))
        snprintf(out, cap, "~%s", p + strlen(home));
    else str_copy(out, cap, p);
}

/* Create project (Ctrl+N): only a name; the folder is always <config_dir>/<name>. */
bool project_create_named(const char *name)
{
    char nm[128];
    if (!clean_name(name, nm, sizeof nm)) return false;
    if (reserved_name(nm)) { app_notice(true, "“%s” is reserved for app settings; pick another name.", nm); return false; }
    char dir[PATH_MAX + 140];
    snprintf(dir, sizeof dir, "%s/%s", config_dir(), nm);
    if (file_exists(dir)) { app_notice(true, "“%s” already exists — pick another name.", nm); return false; }
    return project_create(dir);
}

static void clear_canvas(void)
{
    player_stop();
    while (nodes.count) node_remove(nodes.items[nodes.count - 1].id);
    nwires = 0;
    undo_clear();
    view.ox = view.oy = 0; view.zoom = 1;
}

static void set_current(const char *dir, const char *file)
{
    str_copy(app.project_dir, sizeof app.project_dir, dir);
    str_copy(app.project_path, sizeof app.project_path, file);
    recent_add(file);
    window_title_update();
    shelf_project_changed();
    start_show(false);
    settings_save();
}

void project_autosave(void)
{
    if (app.project_path[0] && app.project_dir[0] && file_exists(app.project_dir)) project_save(app.project_path);
}

bool project_create(const char *dir_in)
{
    char dir[PATH_MAX]; str_copy(dir, sizeof dir, dir_in);
    size_t n = strlen(dir); while (n > 1 && dir[n - 1] == '/') dir[--n] = 0;
    const char *nm = path_base(dir);
    if (dir[0] != '/' || !nm[0] || nm[0] == '.') { app_notice(true, "Pick a folder name (not starting with a dot)."); return false; }
    char pf[PATH_MAX];
    if (project_file_in(dir, pf, sizeof pf)) return project_switch(dir);   /* already a project: open it */
    project_autosave();
    ensure_dir(dir);
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) { app_notice(true, "Could not create %s", dir); return false; }
    clear_canvas();
    project_save(pf);
    set_current(dir, pf);
    app_notice(false, "Project “%s” — imports, outputs, likes and tags are kept in %s", nm, dir);
    return true;
}

/* imported media is copied into the project folder (reflink when the filesystem can, else a copy),
 * unless it already is inside it. The copy never overwrites: name_2.ext, name_3.ext … */
static bool copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (out < 0) { close(in); return false; }
    bool ok = ioctl(out, FICLONE, in) == 0;
    if (!ok) {
        struct stat st; fstat(in, &st);
        off_t left = st.st_size; ok = true;
        while (left > 0) {
            ssize_t k = copy_file_range(in, nullptr, out, nullptr, (size_t)left, 0);
            if (k <= 0) {   /* fall back to read/write */
                char buf[1 << 16]; ssize_t r;
                while ((r = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)r) != r) { ok = false; break; }
                if (r < 0) ok = false;
                break;
            }
            left -= k;
        }
    }
    struct stat st; if (fstat(in, &st) == 0) { struct timespec ts[2] = { st.st_atim, st.st_mtim }; futimens(out, ts); }
    ok &= close(out) == 0;
    close(in);
    if (!ok) unlink(dst);
    return ok;
}

/* copy src into dir (unique name, reflink when possible). already-inside → out=src, return true.
 * false: the copy failed (out stays src). no UI: safe on the import worker. */
static bool adopt_into(const char *src, const char *dir, char *out, size_t cap)
{
    str_copy(out, cap, src);
    if (!dir || !dir[0]) return true;
    size_t n = strlen(dir);
    if (!strncmp(src, dir, n) && src[n] == '/') return true;   /* already in the project */
    char stem[256]; path_stem(src, stem, sizeof stem);
    const char *ext = path_ext(src);
    char dst[PATH_MAX + 300];
    snprintf(dst, sizeof dst, "%s/%s", dir, path_base(src));
    for (int i = 2; file_exists(dst) && i < 10000; i++) snprintf(dst, sizeof dst, "%s/%s_%d%s", dir, stem, i, ext);
    if (!copy_file(src, dst)) return false;
    str_copy(out, cap, dst);
    return true;
}

bool project_adopt_file(const char *src, char *out, size_t cap)
{
    if (!adopt_into(src, app.project_dir, out, cap)) {
        app_notice(true, "Could not copy %s into the project folder; it was added from where it is.", path_base(src));
        return false;
    }
    return true;
}

int media_import(const char *src, float x, float y, bool *copied)
{
    MediaKind k;
    if (copied) *copied = false;
    if (!media_kind_for_path(src, &k)) return 0;
    char p[PATH_MAX];
    project_adopt_file(src, p, sizeof p);
    if (copied) *copied = strcmp(p, src) != 0;
    return media_add(p, x, y, false);
}

/* ------------------------------------------------------------------ Load media: copy in a background thread, then add to shelf/canvas */
typedef struct {
    char src[PATH_MAX], dst[PATH_MAX], dir[PATH_MAX];
    float x, y;
    int state;     /* 0 queued, 1 done, 2 fail (still added from src) */
    bool copied;
} ImpItem;

static ImpItem *imps; static int nimps, imps_cap, imp_head;
static int imp_shown;
static int imp_skipped, imp_copied, imp_failed, imp_added;
static pthread_mutex_t imu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  icv = PTHREAD_COND_INITIALIZER;
static pthread_t imp_th; static bool imp_th_on, imp_stop;

static void *import_worker(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&imu);
        while (!imp_stop && imp_head >= nimps) pthread_cond_wait(&icv, &imu);
        if (imp_stop && imp_head >= nimps) { pthread_mutex_unlock(&imu); break; }
        ImpItem it = imps[imp_head];
        int idx = imp_head;
        pthread_mutex_unlock(&imu);
        char dst[PATH_MAX];
        bool ok = adopt_into(it.src, it.dir, dst, sizeof dst);
        pthread_mutex_lock(&imu);
        str_copy(imps[idx].dst, sizeof imps[idx].dst, dst);
        imps[idx].copied = ok && strcmp(dst, it.src) != 0;
        imps[idx].state = ok ? 1 : 2;
        imp_head++;
        pthread_mutex_unlock(&imu);
    }
    return nullptr;
}

static void import_ensure_thread(void)
{
    if (imp_th_on) return;
    imp_stop = false;
    if (pthread_create(&imp_th, nullptr, import_worker, nullptr) == 0) imp_th_on = true;
}

void media_import_queue(char **paths, int n, float x, float y)
{
    int added = 0, skipped = 0;
    pthread_mutex_lock(&imu);
    for (int i = 0; i < n; i++) {
        char real[PATH_MAX];
        MediaKind k;
        if (!realpath(paths[i], real) || !media_kind_for_path(real, &k)) { skipped++; continue; }
        if (nimps == imps_cap) { imps_cap = imps_cap ? imps_cap * 2 : 32; imps = realloc(imps, sizeof *imps * (size_t)imps_cap); }
        ImpItem *it = &imps[nimps++];
        memset(it, 0, sizeof *it);
        str_copy(it->src, sizeof it->src, real);
        str_copy(it->dir, sizeof it->dir, app.project_dir);
        it->x = x + added * 40;
        it->y = y + added * 40;
        added++;
    }
    imp_skipped += skipped;
    if (added) pthread_cond_signal(&icv);
    pthread_mutex_unlock(&imu);
    if (added) import_ensure_thread();
    else if (skipped) app_notice(true, "%d file(s) skipped: unsupported type (images: png jpg webp gif bmp tif · videos: mp4 webm mov mkv avi …)", skipped);
}

bool import_busy(void)
{
    pthread_mutex_lock(&imu);
    bool b = imp_shown < nimps;
    pthread_mutex_unlock(&imu);
    return b;
}

void import_poll(void)
{
    pthread_mutex_lock(&imu);
    while (imp_shown < nimps && imps[imp_shown].state != 0) {
        ImpItem it = imps[imp_shown++];
        pthread_mutex_unlock(&imu);
        const char *path = it.dst[0] ? it.dst : it.src;
        bool here = !strcmp(it.dir, app.project_dir);   /* still the project it was queued in (or still no project) */
        if (here && media_add(path, it.x, it.y, false) > 0) imp_added++;
        if (it.copied) imp_copied++;
        if (it.state == 2) {
            imp_failed++;
            app_notice(true, "Could not copy %s into the project folder; it was added from where it is.", path_base(it.src));
        }
        pthread_mutex_lock(&imu);
    }
    bool done = imp_shown == nimps && nimps > 0;
    int copied = imp_copied, failed = imp_failed, skipped = imp_skipped, added = imp_added;
    if (done) { imp_copied = imp_failed = imp_skipped = imp_added = 0; }
    pthread_mutex_unlock(&imu);
    if (done) {
        if (copied && !failed && !skipped) app_notice(false, "Copied %d file(s) into the project folder.", copied);
        else if (copied || added) {
            if (skipped) app_notice(false, "Loaded %d file(s) (%d copied into the project). %d skipped (unsupported type).", added, copied, skipped);
            else app_notice(false, "Loaded %d file(s) (%d copied into the project).", added, copied);
        } else if (skipped) app_notice(true, "%d file(s) skipped: unsupported type (images: png jpg webp gif bmp tif · videos: mp4 webm mov mkv avi …)", skipped);
        pthread_mutex_lock(&imu);
        if (imp_head == nimps && imp_shown == nimps) { nimps = imp_head = imp_shown = 0; }
        pthread_mutex_unlock(&imu);
    }
}

void import_draw(void)
{
    int done, total;
    char name[256] = "";
    pthread_mutex_lock(&imu);
    total = nimps; done = imp_head;
    if (done < total && imps) str_copy(name, sizeof name, path_base(imps[done].src));
    pthread_mutex_unlock(&imu);
    if (done >= total) return;
    ui.busy = true;
    float w = ui_f(280), h = ui_f(58);
    float x = jobs_indicator_left() - ui_f(8) - w;
    if (x < view.rect.x + ui_f(16)) x = view.rect.x + ui_f(16);
    float y = jobs_indicator_bottom();
    if (jobs_indicator_left() >= (float)GetScreenWidth() - 1)
        { x = view.rect.x + view.rect.width - ui_f(16) - w; y = view.rect.y + ui_f(16); }
    Rectangle r = { roundf(x), roundf(y), w, h };
    ui.cur_layer = L_HUD;
    ui_region(r, L_HUD);
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, blend(T.surface_l1, T.canvas_bg, .9f));
    icon(ICON_UPLOAD, 14, r.x + ui_f(12), r.y + ui_f(10), T.fg_secondary);
    char title[80];
    snprintf(title, sizeof title, "Loading media…  %d / %d", done, total);
    text_line(F_MED, 12, title, r.x + ui_f(32), r.y + ui_f(6), ui_f(22), T.fg_primary);
    if (name[0]) text_trunc(F_REG, 10, name, r.x + ui_f(32), r.y + ui_f(24), ui_f(16), w - ui_f(44), T.fg_secondary);
    float barx = r.x + ui_f(12), bary = r.y + h - ui_f(10), barw = w - ui_f(24);
    rrect((Rectangle){ barx, bary, barw, ui_f(3) }, 1, T.ghost_hover);
    if (total > 0) rrect((Rectangle){ barx, bary, barw * (float)done / (float)total, ui_f(3) }, 1, T.fg_secondary);
}

void import_shutdown(void)
{
    pthread_mutex_lock(&imu);
    imp_stop = true;
    pthread_cond_signal(&icv);
    pthread_mutex_unlock(&imu);
    if (imp_th_on) { pthread_join(imp_th, nullptr); imp_th_on = false; }
    free(imps); imps = nullptr; nimps = imps_cap = imp_head = imp_shown = 0;
}

void load_media_open(void)
{
    browser_open(0);
}

void project_add_legacy_recents(const char *ws)
{
    DIR *d = opendir(ws);
    struct dirent *e;
    char found[RECENT_MAX][PATH_MAX]; int nf = 0;
    while (d && (e = readdir(d)) && nf < RECENT_MAX) {
        if (e->d_name[0] == '.') continue;
        char dir[PATH_MAX], pf[PATH_MAX]; snprintf(dir, sizeof dir, "%s/%s", ws, e->d_name);
        struct stat st; if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (project_file_in(dir, pf, sizeof pf)) str_copy(found[nf++], PATH_MAX, pf);
    }
    if (d) closedir(d);
    time_t mt[RECENT_MAX];   /* most recently saved first */
    for (int i = 0; i < nf; i++) { struct stat st; mt[i] = stat(found[i], &st) == 0 ? st.st_mtime : 0; }
    for (int i = 1; i < nf; i++)
        for (int k = i; k > 0 && mt[k] > mt[k - 1]; k--) {
            char t[PATH_MAX]; str_copy(t, sizeof t, found[k]); str_copy(found[k], PATH_MAX, found[k - 1]); str_copy(found[k - 1], PATH_MAX, t);
            time_t tt = mt[k]; mt[k] = mt[k - 1]; mt[k - 1] = tt;
        }
    for (int i = 0; i < nf && app.nrecent < RECENT_MAX; i++) {
        bool have = false;
        for (int k = 0; k < app.nrecent; k++) have |= !strcmp(app.recent[k], found[i]);
        if (!have) str_copy(app.recent[app.nrecent++], PATH_MAX, found[i]);
    }
    if (nf) recent_write();
}

bool project_switch(const char *dir_in)
{
    char dir[PATH_MAX]; str_copy(dir, sizeof dir, dir_in);
    size_t n = strlen(dir); while (n > 1 && dir[n - 1] == '/') dir[--n] = 0;
    if (!strcmp(dir, app.project_dir)) { start_show(false); return true; }
    if (!file_exists(dir)) { app_notice(true, "Project folder not found: %s", dir); return false; }
    char file[PATH_MAX];
    bool has = project_file_in(dir, file, sizeof file);
    struct stat ds;
    if (stat(dir, &ds) != 0 || !S_ISDIR(ds.st_mode)) { app_notice(true, "Not a folder: %s", dir); return false; }
    if (!has && access(dir, W_OK) != 0) { app_notice(true, "Can't make %s a project: the folder is read-only (the project file, likes and outputs are written into it).", dir); return false; }
    project_autosave();
    if (has) { if (!project_load(file, true)) { app_notice(true, "Cannot open %s", file); return false; } }
    else {   /* a plain folder becomes a project: only <name>.ffsproj is added, nothing is moved */
        clear_canvas();
        if (!project_save(file)) { app_notice(true, "Could not write %s", file); return false; }
    }
    set_current(dir, file);
    if (has) app_notice(false, "Project “%s” — %d item(s), %d wire(s).", project_name(), nodes.count, nwires);
    else app_notice(false, "“%s” is now a project: created %s; %d image/video file(s) from the folder are on the shelf. Nothing was moved or renamed.",
                    project_name(), path_base(file), shelf_count());
    return true;
}

bool project_rename(const char *name)
{
    if (!app.project_dir[0]) return false;
    char nm[128];
    if (!clean_name(name, nm, sizeof nm)) return false;
    if (!strcmp(nm, project_name())) return true;
    if (jobs_running()) { app_notice(true, "Wait for the running jobs to finish before renaming the project."); return false; }
    char parent[PATH_MAX]; dir_of(app.project_dir, parent, sizeof parent);
    char ndir[PATH_MAX + 140]; snprintf(ndir, sizeof ndir, "%s/%s", parent, nm);
    if (file_exists(ndir)) { app_notice(true, "“%s” already exists — pick another name.", nm); return false; }
    project_autosave();
    player_stop();
    char odir[PATH_MAX], ofile[PATH_MAX];
    str_copy(odir, sizeof odir, app.project_dir); str_copy(ofile, sizeof ofile, app.project_path);
    if (rename(odir, ndir) != 0) { app_notice(true, "Could not rename the folder to %s", ndir); return false; }
    /* the .ffsproj follows the folder name when it had the old one */
    char nfile[PATH_MAX + 300];
    const char *fb = path_base(ofile);
    char oldname[PATH_MAX]; snprintf(oldname, sizeof oldname, "%s.ffsproj", path_base(odir));
    snprintf(nfile, sizeof nfile, "%s/%s", ndir, fb);
    if (!strcmp(fb, oldname)) {
        char want[PATH_MAX + 300]; snprintf(want, sizeof want, "%s/%s.ffsproj", ndir, nm);
        if (!file_exists(want) && rename(nfile, want) == 0) str_copy(nfile, sizeof nfile, want);
    }
    size_t on = strlen(odir);   /* items inside the folder move with it */
    for (int i = 0; i < nodes.count; i++) {
        Node *nd = &nodes.items[i];
        if (!strncmp(nd->path, odir, on) && nd->path[on] == '/') {
            char np[PATH_MAX]; snprintf(np, sizeof np, "%s%s", ndir, nd->path + on);
            str_copy(nd->path, sizeof nd->path, np);
        }
    }
    recent_replace(ofile, nfile);
    str_copy(app.project_dir, sizeof app.project_dir, ndir);
    str_copy(app.project_path, sizeof app.project_path, nfile);
    project_save(app.project_path);
    recent_add(nfile);
    window_title_update();
    shelf_project_changed();   /* shelf.txt paths are relative: likes and tags come along */
    settings_save();
    app_notice(false, "Renamed the project to “%s”.", nm);
    return true;
}

void project_export(const char *path)
{
    if (!project_save(path)) { app_notice(true, "Could not write %s", path); return; }
    app_notice(false, "Exported a copy to %s (you are still in “%s”).", path, project_name());
}

void project_open(const char *path)
{
    if (!file_exists(path)) { app_notice(true, "Project not found: %s", path); return; }
    char dir[PATH_MAX]; dir_of(path, dir, sizeof dir);
    project_switch(dir);
}

/* start screen → Empty canvas: no project; nothing is saved, imports stay where they are */
void project_close(void)
{
    project_autosave();
    clear_canvas();
    app.project_dir[0] = app.project_path[0] = 0;
    shelf_project_changed();
    window_title_update();
}

void project_save_current(void)
{
    if (!app.project_dir[0]) { start_show(true); return; }
    if (project_save(app.project_path)) app_notice(false, "Saved “%s” (%d item(s), %d wire(s)).", project_name(), nodes.count, nwires);
    else app_notice(true, "Could not save %s", app.project_path);
}

static int count_nodes(const char *file)
{
    FILE *f = fopen(file, "r"); if (!f) return 0;
    char line[PATH_MAX + 160]; int n = 0;
    while (fgets(line, sizeof line, f)) n += !strncmp(line, "node ", 5);
    fclose(f);
    return n;
}

/* newest image (else video) in the project folder, two levels deep: the card thumbnail */
static void newest_media(const char *dir, int depth, char *best, time_t *bt, bool *img, int *budget)
{
    DIR *d = opendir(dir); if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && --*budget > 0) {
        if (e->d_name[0] == '.') continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st; if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 1) newest_media(p, depth + 1, best, bt, img, budget); continue; }
        MediaKind k; if (!media_kind_for_path(e->d_name, &k)) continue;
        bool isimg = k == KIND_IMAGE;
        if ((isimg && !*img) || (isimg == *img && st.st_mtime > *bt)) { str_copy(best, PATH_MAX, p); *bt = st.st_mtime; *img = isimg; }
    }
    closedir(d);
}

static void fill_info(ProjectInfo *pi, const char *file)
{
    memset(pi, 0, sizeof *pi);
    struct stat fs;
    if (stat(file, &fs) != 0) return;
    str_copy(pi->file, sizeof pi->file, file);
    dir_of(pi->file, pi->dir, sizeof pi->dir);
    str_copy(pi->name, sizeof pi->name, path_base(pi->dir));
    pi->mtime = fs.st_mtime;
    pi->items = count_nodes(pi->file);
    time_t bt = 0; bool img = false; int budget = 400;
    newest_media(pi->dir, 0, pi->thumb, &bt, &img, &budget);
}

int project_list(ProjectInfo *out, int cap)
{
    int n = 0;
    for (int r = 0; r < app.nrecent && n < cap; r++) {
        struct stat fs;
        if (stat(app.recent[r], &fs) != 0) continue;   /* moved or deleted */
        fill_info(&out[n], app.recent[r]);
        if (out[n].file[0]) n++;
    }
    /* every project in the config dir, even if it isn't in recent.txt yet */
    DIR *d = opendir(config_dir());
    ProjectInfo extra[128]; int ne = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) && ne < 128) {
        if (e->d_name[0] == '.' || reserved_name(e->d_name)) continue;
        char dir[PATH_MAX], pf[PATH_MAX];
        snprintf(dir, sizeof dir, "%s/%s", config_dir(), e->d_name);
        struct stat st;
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (!project_file_in(dir, pf, sizeof pf)) continue;
        bool have = false;
        for (int i = 0; i < n && !have; i++) have = !strcmp(out[i].dir, dir);
        if (have) continue;
        fill_info(&extra[ne], pf);
        if (extra[ne].file[0]) ne++;
    }
    if (d) closedir(d);
    for (int i = 1; i < ne; i++)
        for (int k = i; k > 0 && extra[k].mtime > extra[k - 1].mtime; k--) {
            ProjectInfo tmp = extra[k]; extra[k] = extra[k - 1]; extra[k - 1] = tmp;
        }
    for (int i = 0; i < ne && n < cap; i++) out[n++] = extra[i];
    return n;
}

/* ------------------------------------------------------------------ delete / forget a project */
void project_forget(const char *dir)
{
    int k = 0;
    for (int i = 0; i < app.nrecent; i++) {
        char d[PATH_MAX]; dir_of(app.recent[i], d, sizeof d);
        if (strcmp(d, dir)) { if (k != i) str_copy(app.recent[k], PATH_MAX, app.recent[i]); k++; }
    }
    app.nrecent = k;
    recent_write();
}

static char del_root[PATH_MAX]; static size_t del_len;
static int del_files, del_failed; static long long del_bytes;

static bool inside_root(const char *p) { return !strncmp(p, del_root, del_len) && (p[del_len] == '/' || p[del_len] == 0); }

static int count_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
    (void)f;
    if (!inside_root(p)) return 0;
    if (type == FTW_F || type == FTW_SL || type == FTW_SLN) { del_files++; if (type == FTW_F) del_bytes += st->st_size; }
    return 0;
}

static int rm_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
    (void)st; (void)f;
    if (!inside_root(p)) { del_failed++; return 0; }          /* never outside the project folder */
    int rc = type == FTW_DP ? rmdir(p) : unlink(p);            /* symlinks: the link itself, never its target */
    if (rc != 0) del_failed++;
    return 0;
}

/* a folder that is safe to delete: absolute, canonical, a project (.ffsproj inside), not / or an
 * ancestor of $HOME or $HOME itself */
static bool deletable(const char *dir, char *why, size_t cap)
{
    char real[PATH_MAX];
    if (dir[0] != '/' || !realpath(dir, real)) { snprintf(why, cap, "folder not found"); return false; }
    if (strcmp(real, dir)) { snprintf(why, cap, "path is a symlink or not canonical (%s)", real); return false; }
    const char *home = getenv("HOME");
    size_t n = strlen(real);
    if (!strcmp(real, "/") || (home && (!strcmp(real, home) || (!strncmp(home, real, n) && home[n] == '/')))) { snprintf(why, cap, "refusing to delete %s", real); return false; }
    /* a project: <name>/<name>.ffsproj, or a folder in the recent list (a stray .ffsproj is not enough) */
    char pf[PATH_MAX]; snprintf(pf, sizeof pf, "%s/%s.ffsproj", real, path_base(real));
    bool known = file_exists(pf);
    for (int i = 0; i < app.nrecent && !known; i++) { char d[PATH_MAX]; dir_of(app.recent[i], d, sizeof d); known = !strcmp(d, real) && file_exists(app.recent[i]); }
    if (!known) { snprintf(why, cap, "not a project folder (no %s.ffsproj)", path_base(real)); return false; }
    return true;
}

bool project_delete_folder(const char *dir)
{
    char why[PATH_MAX + 64];
    if (!deletable(dir, why, sizeof why)) { app_notice(true, "Not deleted: %s.", why); return false; }
    bool cur = !strcmp(dir, app.project_dir);
    if (jobs_running()) { app_notice(true, "Wait for the running jobs to finish before deleting a project."); return false; }
    if (cur) {   /* close it first: nothing may write into it again */
        clear_canvas();
        app.project_dir[0] = app.project_path[0] = 0;
        shelf_project_changed();
        window_title_update();
    }
    str_copy(del_root, sizeof del_root, dir); del_len = strlen(del_root);
    del_failed = 0;
    nftw(dir, rm_cb, 32, FTW_PHYS | FTW_DEPTH | FTW_MOUNT);
    project_forget(dir);
    if (cur) start_show(true); else if (app.start_open) start_rescan();
    if (del_failed || file_exists(dir)) { app_notice(true, "Deleted the project, but %d item(s) in %s could not be removed.", del_failed, dir); return false; }
    app_notice(false, "Deleted %s.", dir);
    return true;
}

static bool dlg_open; static int dlg_ignore; static char dlg_dir[PATH_MAX]; static int dlg_files; static long long dlg_bytes; static bool dlg_ok; static char dlg_why[PATH_MAX + 64];

bool project_delete_dialog_open(void) { return dlg_open; }

void project_delete_prompt(const char *dir)
{
    str_copy(dlg_dir, sizeof dlg_dir, dir);
    dlg_ok = deletable(dir, dlg_why, sizeof dlg_why);
    str_copy(del_root, sizeof del_root, dir); del_len = strlen(del_root);
    del_files = 0; del_bytes = 0;
    if (dlg_ok) nftw(dir, count_cb, 32, FTW_PHYS | FTW_MOUNT);
    dlg_files = del_files; dlg_bytes = del_bytes;
    dlg_open = true;
    dlg_ignore = 2;
    app.project_menu_open = false;
}

void project_delete_dialog_draw(void)
{
    if (!dlg_open) return;
    if (dlg_ignore > 0) dlg_ignore--;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    ui.cur_layer = L_MODAL;
    ui_region((Rectangle){ 0, 0, sw, sh }, L_MODAL);
    DrawRectangle(0, 0, (int)sw, (int)sh, (Color){ 0, 0, 0, 140 });
    float w = fminf(ui_f(520), sw - ui_f(48)), h = ui_f(220);
    Rectangle r = { roundf((sw - w) / 2), roundf((sh - h) / 2), w, h };
    shadow_lg(r, ui_f(14));
    rrect_border(r, ui_f(14), T.border_l1, T.surface_inset);
    float x = r.x + ui_f(20), y = r.y + ui_f(16), iw = w - ui_f(40);
    icon(ICON_TRASH_2, 16, x, y + ui_f(6), T.red400);
    char title[200]; snprintf(title, sizeof title, "Delete project “%s”?", path_base(dlg_dir));
    text_trunc(F_MED, 14, title, x + ui_f(24), y, ui_f(28), iw - ui_f(24), T.fg_primary);
    y += ui_f(36);
    rrect((Rectangle){ x, y, iw, ui_f(30) }, ui_f(8), T.surface_base);
    text_trunc(F_MONO, 11, dlg_dir, x + ui_f(10), y, ui_f(30), iw - ui_f(20), T.fg_primary);
    ui_tooltip((Rectangle){ x, y, iw, ui_f(30) }, dlg_dir);
    y += ui_f(40);
    char info[400];
    if (dlg_ok) {
        char sz[32];
        if (dlg_bytes < 1024 * 1024) snprintf(sz, sizeof sz, "%.1f KB", dlg_bytes / 1024.0);
        else if (dlg_bytes < 1024LL * 1024 * 1024) snprintf(sz, sizeof sz, "%.1f MB", dlg_bytes / 1048576.0);
        else snprintf(sz, sizeof sz, "%.2f GB", dlg_bytes / 1073741824.0);
        snprintf(info, sizeof info, "This permanently deletes the folder and its %d file%s (%s). Media the canvas uses from outside this folder is not touched.",
                 dlg_files, dlg_files == 1 ? "" : "s", sz);
    } else snprintf(info, sizeof info, "This folder can't be deleted from here (%s).", dlg_why);
    text_wrap(F_REG, 12, info, x, y, iw, ui_f(17), T.fg_secondary, true);
    float by = r.y + h - ui_f(20) - ui_f(32);
    Rectangle bdel = { r.x + w - ui_f(20) - ui_f(130), by, ui_f(130), ui_f(32) };
    Rectangle bc = { x, by, ui_f(90), ui_f(32) };
    bool cancel = btn_outline(bc, ICON_NONE, "Cancel", false, false) || key_pressed(KEY_ESCAPE);
    if (btn_danger(bdel, "Delete folder", !dlg_ok)) { dlg_open = false; project_delete_folder(dlg_dir); return; }
    ui_tooltip(bdel, dlg_ok ? "Permanently deletes the folder and everything inside it" : dlg_why);
    if (cancel) dlg_open = false;
    if (dlg_ignore == 0 && ui.lpress && !CheckCollisionPointRec(ui.mouse, r)) dlg_open = false;
}

/* ------------------------------------------------------------------ create project: name only, saved under the config dir */
static bool cr_open; static int cr_ignore; static TextField cr_tf; static int cr_focus;

void project_create_prompt(void)
{
    cr_open = true;
    cr_ignore = 2;
    tf_set(&cr_tf, "");
    cr_focus = 3;
    app.project_menu_open = false;
    app.settings_open = false;
}

bool project_create_dialog_open(void) { return cr_open; }

void project_create_dialog_draw(void)
{
    if (!cr_open) return;
    if (cr_ignore > 0) cr_ignore--;
    float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
    ui.cur_layer = L_MODAL;
    ui_region((Rectangle){ 0, 0, sw, sh }, L_MODAL);
    DrawRectangle(0, 0, (int)sw, (int)sh, (Color){ 0, 0, 0, 140 });
    float w = fminf(ui_f(460), sw - ui_f(48)), h = ui_f(214);
    Rectangle r = { roundf((sw - w) / 2), roundf((sh - h) / 2), w, h };
    shadow_lg(r, ui_f(14));
    rrect_border(r, ui_f(14), T.border_l1, T.surface_inset);
    float x = r.x + ui_f(20), y = r.y + ui_f(16), iw = w - ui_f(40);
    icon(ICON_FOLDER_PLUS, 16, x, y + ui_f(6), T.fg_primary);
    text_line(F_MED, 14, "Create project", x + ui_f(24), y, ui_f(28), T.fg_primary);
    y += ui_f(36);
    char shown[PATH_MAX], dest[PATH_MAX + 140], nm[128] = "name";
    if (cr_tf.buf[0]) str_copy(nm, sizeof nm, cr_tf.buf);
    snprintf(dest, sizeof dest, "%s/%s", config_dir(), nm);
    path_home(dest, shown, sizeof shown);
    text_wrap(F_REG, 12, TextFormat("The project is saved as %s. Existing folders you open stay where they are.", shown),
              x, y, iw, ui_f(17), T.fg_secondary, true);
    y += ui_f(44);
    if (cr_focus > 0 && !ui.ldown) { ui.focus = &cr_tf; cr_focus--; }
    Rectangle fr = { x, y, iw, ui_f(34) };
    rrect_border(fr, ui_f(8), ui.focus == &cr_tf ? T.fg_secondary : T.border_l1, T.surface_base);
    bool enter = ui_text_field(&cr_tf, (Rectangle){ fr.x + ui_f(10), fr.y + ui_f(2), fr.width - ui_f(20), ui_f(30) }, F_REG, 12, "Project name", false);
    float by = r.y + h - ui_f(20) - ui_f(32);
    Rectangle bok = { r.x + w - ui_f(20) - ui_f(110), by, ui_f(110), ui_f(32) };
    Rectangle bc = { x, by, ui_f(90), ui_f(32) };
    bool empty = !cr_tf.buf[0] || !cr_tf.buf[strspn(cr_tf.buf, " ")];
    if (btn_primary(bok, "Create", empty) || (enter && !empty)) {
        if (project_create_named(cr_tf.buf)) { cr_open = false; if (ui.focus == &cr_tf) ui.focus = nullptr; return; }
    }
    if (btn_outline(bc, ICON_NONE, "Cancel", false, false) || key_pressed(KEY_ESCAPE)) {
        cr_open = false; if (ui.focus == &cr_tf) ui.focus = nullptr; return;
    }
    if (cr_ignore == 0 && ui.lpress && !CheckCollisionPointRec(ui.mouse, r)) { cr_open = false; if (ui.focus == &cr_tf) ui.focus = nullptr; }
}

/* ------------------------------------------------------------------ HUD button + menu (bottom-left, next to Settings) */
static Rectangle proj_btn;
static bool renaming; static TextField rename_tf; static int rename_focus;

void project_hud_button(void)
{
    proj_btn = (Rectangle){ view.rect.x + ui_f(16 + 36 + 8), view.rect.y + view.rect.height - ui_f(24) - ui_f(36), ui_f(36), ui_f(36) };
    ui_region(proj_btn, L_HUD);
    char tip[200]; snprintf(tip, sizeof tip, "Project “%s” — create, open, switch, rename, load media", project_name());
    if (btn_hud(proj_btn, ICON_SAVE, tip, app.project_menu_open)) {
        app.project_menu_open = !app.project_menu_open;
        app.settings_open = false; renaming = false;
    }
}

void project_menu_draw(void)
{
    if (!app.project_menu_open) return;
    ui.cur_layer = L_MENU;
    int nrec = 0; for (int i = 0; i < app.nrecent; i++) nrec += strcmp(app.recent[i], app.project_path) != 0;
    if (nrec > 6) nrec = 6;   /* the rest: Recent projects… */
    float w = ui_f(300), h = ui_f(12 + 40) + (renaming ? ui_f(44) : 0) + ui_f(32) * 8 + ui_f(9 + 22) + ui_f(32) * (nrec ? nrec : 1);
    Rectangle r = { proj_btn.x, proj_btn.y - ui_f(8) - h, w, h };
    if (r.y < 8) r.y = 8;
    ui_region(r, L_MENU);
    if (ui.lpress && ui.hover_layer < L_MENU && !CheckCollisionPointRec(ui.mouse, proj_btn)) { app.project_menu_open = false; renaming = false; return; }
    if (key_pressed(KEY_ESCAPE)) { if (renaming) renaming = false; else app.project_menu_open = false; return; }
    shadow_lg(r, ui_f(12));
    rrect_border(r, ui_f(12), T.border_l1, T.surface_inset);
    float x = r.x + ui_f(6), y = r.y + ui_f(6), iw = w - ui_f(12);
    /* current project */
    text_trunc(F_MED, 12, app.project_dir[0] ? project_name() : "No project", x + ui_f(10), y, ui_f(22), iw - ui_f(20), T.fg_primary);
    text_trunc(F_MONO, 10, app.project_dir[0] ? app.project_dir : "", x + ui_f(10), y + ui_f(18), ui_f(18), iw - ui_f(20), T.fg_secondary);
    if (app.project_dir[0]) ui_tooltip((Rectangle){ x, y, iw, ui_f(40) }, app.project_dir);
    y += ui_f(40);
    if (renaming) {
        if (rename_focus > 0 && !ui.ldown) { ui.focus = &rename_tf; rename_focus--; }
        Rectangle fr = { x + ui_f(6), y + ui_f(4), iw - ui_f(12) - ui_f(70), ui_f(32) };
        rrect_border(fr, ui_f(8), ui.focus == &rename_tf ? T.fg_secondary : T.border_l1, T.surface_base);
        bool enter = ui_text_field(&rename_tf, (Rectangle){ fr.x + ui_f(8), fr.y + ui_f(2), fr.width - ui_f(16), ui_f(28) }, F_REG, 12, "New name", false);
        bool ok = btn_primary((Rectangle){ x + iw - ui_f(6) - ui_f(64), y + ui_f(6), ui_f(64), ui_f(28) }, "Rename", !rename_tf.buf[0]);
        if ((enter || ok) && rename_tf.buf[0]) {
            if (project_rename(rename_tf.buf)) { renaming = false; app.project_menu_open = false; ui.focus = nullptr; return; }
        }
        y += ui_f(44);
    }
    bool has = app.project_dir[0] != 0;
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_FOLDER_PLUS, "Create project…", "Ctrl+N", false, false)) { app.project_menu_open = false; project_create_prompt(); return; }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Type a name; the project is created in the app’s config folder");
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_FOLDER_OPEN, "Open project…", nullptr, false, false)) { app.project_menu_open = false; browser_open(2); return; }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Pick an existing folder: a project opens, or it becomes one (nothing is moved)");
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_HISTORY, "Recent projects…", "Ctrl+Shift+O", false, false)) { app.project_menu_open = false; start_show(true); return; }
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_PENCIL, "Rename project…", nullptr, !has, renaming)) {
        renaming = !renaming; tf_set(&rename_tf, project_name()); rename_focus = 3;
    }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Renames the project folder and its .ffsproj; likes, tags and outputs come along");
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_UPLOAD, "Load media…", "Ctrl+O", false, false)) { app.project_menu_open = false; load_media_open(); return; }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Pick image or video files from anywhere; they are copied into this project folder");
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_SAVE, "Save project", "Ctrl+S", !has, false)) { app.project_menu_open = false; project_save_current(); return; }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Also saved automatically when you switch project or quit");
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_DOWNLOAD, "Export a copy…", "Ctrl+Shift+S", !has, false)) { app.project_menu_open = false; browser_open(4); return; }
    y += ui_f(32);
    if (menu_item((Rectangle){ x, y, iw, ui_f(32) }, ICON_TRASH_2, "Delete project…", nullptr, !has, false)) { project_delete_prompt(app.project_dir); return; }
    ui_tooltip((Rectangle){ x, y, iw, ui_f(32) }, "Permanently delete the project folder");
    y += ui_f(32);
    DrawRectangle((int)x, (int)(y + ui_f(4)), (int)iw, 1, T.border_l1); y += ui_f(9);
    Font fo = font_get(F_REG, 10);
    DrawTextEx(fo, "SWITCH TO", (Vector2){ x + ui_f(10), y + ui_f(4) }, ui_f(10) * 1.2109375f, 0.25f, T.fg_secondary);
    y += ui_f(22);
    if (!nrec) { text_line(F_REG, 12, "No other recent projects", x + ui_f(10), y, ui_f(32), with_alpha(T.fg_secondary, .7f)); return; }
    for (int i = 0, shown = 0; i < app.nrecent && shown < nrec; i++) {
        if (!strcmp(app.recent[i], app.project_path)) continue;
        shown++;
        char d[PATH_MAX]; dir_of(app.recent[i], d, sizeof d);
        Rectangle it = { x, y, iw, ui_f(32) };
        if (menu_item(it, ICON_HISTORY, path_base(d), nullptr, false, false)) {
            app.project_menu_open = false;
            project_switch(d);
            return;
        }
        ui_tooltip(it, d);
        y += ui_f(32);
    }
}
