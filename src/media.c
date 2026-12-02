/* Media nodes: import, async probing/thumbnailing (libav in-process, raylib), video playback. */
#include "app.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

NodeList nodes;

static const char *IMAGE_EXT[] = { ".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".tga", ".tif", ".tiff", ".qoi", ".avif", ".jxl",
                                     ".ico", ".jp2", ".j2k", ".jls", ".exr", ".hdr", ".pfm", ".ppm", ".pgm", ".pbm", ".pam", ".sgi", ".pcx",
                                     ".xwd", ".dpx", ".ras", ".fits", ".xbm", ".wbmp", ".dds", nullptr };
static const char *VIDEO_EXT[] = { ".mp4", ".webm", ".mov", ".mkv", ".avi", ".m4v", ".mpg", ".mpeg", ".ts", ".flv", ".wmv", ".ogv", ".3gp", nullptr };
static const char *AUDIO_EXT[] = { ".m4a", ".mp3", ".wav", ".aac", ".flac", ".ogg", ".opus", ".oga", nullptr };
static const char *RAYLIB_EXT[] = { ".png", ".jpg", ".jpeg", ".bmp", ".tga", ".gif", ".qoi", nullptr };

static bool ext_in(const char *path, const char **list)
{
    const char *e = path_ext(path);
    for (int i = 0; list[i]; i++) if (strcasecmp(e, list[i]) == 0) return true;
    return false;
}

bool media_kind_for_path(const char *path, MediaKind *out)
{
    if (ext_in(path, IMAGE_EXT)) { *out = KIND_IMAGE; return true; }
    if (ext_in(path, VIDEO_EXT)) { *out = KIND_VIDEO; return true; }
    if (ext_in(path, AUDIO_EXT)) { *out = KIND_AUDIO; return true; }
    return false;
}

/* ------------------------------------------------------------------ loader threads */
/* mode: 0 canvas node, 1 shelf thumbnail, 2 shelf hover strip (8 frames side by side) — 1/2 use the disk cache */
typedef struct LoadReq { int id, mode; MediaKind kind; char path[PATH_MAX]; struct LoadReq *next; } LoadReq;
typedef struct LoadRes {
    int id, mode; bool ok; int w, h; double duration, fps; bool has_audio;
    char vcodec[32], acodec[32], error[160];
    Image img;
    struct LoadRes *next;
} LoadRes;

static pthread_mutex_t lmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lcv = PTHREAD_COND_INITIALIZER;
static LoadReq *req_head, *req_tail;
static LoadRes *res_head, *res_tail;
static int in_flight;
static bool lstop;
static pthread_t loaders[3];

static void probe(const char *path, LoadRes *r)
{
    AvInfo in;
    if (!av_probe(path, &in)) { str_copy(r->error, sizeof r->error, in.error[0] ? in.error : "unsupported media"); return; }
    r->w = in.w; r->h = in.h; r->fps = in.fps; r->duration = in.duration; r->has_audio = in.has_audio;
    str_copy(r->vcodec, sizeof r->vcodec, in.vcodec);
    str_copy(r->acodec, sizeof r->acodec, in.acodec);
}

static thread_local bool small_thumb;   /* shelf thumbnails: much smaller */

static void thumb_size(int w, int h, int *tw, int *th)
{
    /* 2x the node display width (max 480) so zooming to 200% stays sharp */
    int maxw = small_thumb ? 384 : 960;
    if (w <= maxw) { *tw = w; *th = h; }
    else { *tw = maxw; *th = (int)lround((double)h * maxw / w); }
    if (*th > 2048) { *tw = (int)lround((double)*tw * 2048 / *th); *th = 2048; }
    if (*tw < 1) *tw = 1;
    if (*th < 1) *th = 1;
}

/* ---- shelf thumbnails: cached on disk ($XDG_CACHE_HOME/ffmpeg-studio/thumbs), keyed by path + size + mtime */
static bool cache_path(const char *path, int mode, char *out, size_t cap)
{
    struct stat st;
    if (stat(path, &st) != 0) return false;
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) { h ^= *p; h *= 1099511628211ULL; }
    h ^= (unsigned long long)st.st_size * 0x9E3779B97F4A7C15ULL; h *= 1099511628211ULL;
    h ^= (unsigned long long)st.st_mtime; h *= 1099511628211ULL;
    const char *xc = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    char dir[PATH_MAX];
    if (xc && *xc) snprintf(dir, sizeof dir, "%s/ffmpeg-studio/thumbs", xc);
    else snprintf(dir, sizeof dir, "%s/.cache/ffmpeg-studio/thumbs", home ? home : "/tmp");
    ensure_dir(dir);
    snprintf(out, cap, "%s/%016llx-%d.png", dir, h, mode);
    return true;
}

static void load_strip(const LoadReq *q, LoadRes *r)
{
    probe(q->path, r);
    if (r->w <= 0 || r->duration <= 0) return;
    constexpr int FW = 192;
    constexpr int NF = 8;
    int fh = (int)lround((double)r->h * FW / r->w); fh += fh & 1; if (fh < 2) fh = 2;
    if (!av_strip(q->path, r->duration, NF, FW, fh, &r->img)) return;
    r->ok = true;
}

static void load_one_uncached(const LoadReq *q, LoadRes *r);

static void load_one(const LoadReq *q, LoadRes *r)
{
    r->id = q->id; r->mode = q->mode;
    if (q->mode == 0) { small_thumb = false; load_one_uncached(q, r); return; }
    small_thumb = true;
    char cp[PATH_MAX];
    bool cached = cache_path(q->path, q->mode == 2 || q->mode == 6 ? 2 : 1, cp, sizeof cp);   /* start-screen thumbs share the shelf's */
    if (cached && file_exists(cp)) {
        Image im = LoadImage(cp);
        if (im.data) {
            if (im.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8) ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            r->img = im; r->ok = true; r->w = im.width; r->h = im.height;
            return;
        }
    }
    if (q->mode == 2 || q->mode == 6) load_strip(q, r);
    else load_one_uncached(q, r);
    if (r->ok && r->img.data && cached) {   /* write to a temp name, then rename: never a half-written cache file */
        char tmp[PATH_MAX + 8]; snprintf(tmp, sizeof tmp, "%s.%d.png", cp, (int)getpid());
        if (ExportImage(r->img, tmp)) rename(tmp, cp); else unlink(tmp);
    }
}

static void load_one_uncached(const LoadReq *q, LoadRes *r)
{
    r->id = q->id;
    if (q->kind == KIND_AUDIO) {   /* audio: the node picture is its waveform */
        int w = small_thumb ? 384 : 960, h = small_thumb ? 160 : 200;
        AvInfo in;
        if (!av_waveform(q->path, w, h, &r->img, &in, r->error, sizeof r->error)) return;
        r->w = w; r->h = h; r->duration = in.duration; r->has_audio = true;
        str_copy(r->acodec, sizeof r->acodec, in.acodec);
        r->ok = true;
        return;
    }
    if (q->kind == KIND_IMAGE && ext_in(q->path, RAYLIB_EXT)) {
        Image im = LoadImage(q->path);
        if (im.data) {
            r->w = im.width; r->h = im.height;
            int tw, th; thumb_size(im.width, im.height, &tw, &th);
            if (tw != im.width || th != im.height) ImageResize(&im, tw, th);
            if (im.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8) ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            r->img = im; r->ok = true;
            return;
        }
    }
    probe(q->path, r);
    if (r->w <= 0) { if (!r->error[0]) snprintf(r->error, sizeof r->error, "unsupported media"); return; }
    if (q->kind == KIND_IMAGE) { r->duration = 0; r->fps = 0; r->has_audio = false; }
    int tw, th; thumb_size(r->w, r->h, &tw, &th);
    char err[160] = "";
    if (!av_thumbnail(q->path, tw, th, &r->img, err, sizeof err)) {
        /* still show the node with metadata; thumbnail decode failed */
        snprintf(r->error, sizeof r->error, "could not decode preview");
    }
    r->ok = true;
}

static void *loader_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&lmu);
        while (!req_head && !lstop) pthread_cond_wait(&lcv, &lmu);
        if (lstop) { pthread_mutex_unlock(&lmu); return nullptr; }
        LoadReq *q = req_head;
        req_head = q->next; if (!req_head) req_tail = nullptr;
        pthread_mutex_unlock(&lmu);

        LoadRes *r = calloc(1, sizeof *r);
        load_one(q, r);
        free(q);
        pthread_mutex_lock(&lmu);
        if (res_tail) res_tail->next = r; else res_head = r;
        res_tail = r;
        pthread_mutex_unlock(&lmu);
    }
}

void media_init(void)
{
    for (int i = 0; i < 3; i++) pthread_create(&loaders[i], nullptr, loader_main, nullptr);
}

void media_shutdown(void)
{
    player_stop();
    pthread_mutex_lock(&lmu);
    lstop = true;
    pthread_cond_broadcast(&lcv);
    pthread_mutex_unlock(&lmu);
    for (int i = 0; i < 3; i++) pthread_join(loaders[i], nullptr);
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].has_tex) UnloadTexture(nodes.items[i].tex);
    free(nodes.items);
}

int media_pending(void) { return in_flight; }

void media_thumb_request(int id, const char *path, MediaKind kind, int mode)
{
    LoadReq *q = calloc(1, sizeof *q);
    q->id = id; q->mode = mode; q->kind = kind;
    str_copy(q->path, sizeof q->path, path);
    pthread_mutex_lock(&lmu);
    if (req_tail) req_tail->next = q; else req_head = q;   /* not counted in in_flight: never delays fit-view */
    req_tail = q;
    pthread_cond_signal(&lcv);
    pthread_mutex_unlock(&lmu);
}

Node *node_by_id(int id)
{
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].id == id) return &nodes.items[i];
    return nullptr;
}

float node_total_h(const Node *n) { return n->disp_h + NODE_FOOTER_H; }

static void set_display(Node *n, int w, int h)
{
    n->nat_w = w; n->nat_h = h;
    if (w <= MAX_NODE_WIDTH) { n->disp_w = (float)w; n->disp_h = (float)h; }
    else { n->disp_w = (float)MAX_NODE_WIDTH; n->disp_h = roundf((float)h * MAX_NODE_WIDTH / (float)w); }
    if (n->disp_w < 160) {     /* keep tiny images clickable while preserving aspect */
        float s = 160.f / n->disp_w; n->disp_w = 160; n->disp_h = roundf(n->disp_h * s);
    }
    if (n->disp_h > 1600) n->disp_h = 1600;
}

int media_add(const char *path, float x, float y, bool is_output) { return media_add_as(path, x, y, is_output, 0); }

int media_add_as(const char *path, float x, float y, bool is_output, int id)
{
    MediaKind kind;
    if (!media_kind_for_path(path, &kind)) return -1;
    if (nodes.count == nodes.cap) {
        nodes.cap = nodes.cap ? nodes.cap * 2 : 64;
        nodes.items = realloc(nodes.items, sizeof(Node) * (size_t)nodes.cap);
    }
    Node *n = &nodes.items[nodes.count++];
    memset(n, 0, sizeof *n);
    if (id > 0) { n->id = id; if (id > nodes.next_id) nodes.next_id = id; }
    else n->id = ++nodes.next_id;
    n->kind = kind;
    str_copy(n->path, sizeof n->path, path);
    str_copy(n->name, sizeof n->name, path_base(path));
    n->is_output = is_output;
    n->loop = -1;
    n->speed = 1;
    n->x = x; n->y = y;
    n->disp_w = 320; n->disp_h = 180;

    LoadReq *q = calloc(1, sizeof *q);
    q->id = n->id; q->kind = kind;
    str_copy(q->path, sizeof q->path, path);
    pthread_mutex_lock(&lmu);
    if (req_tail) req_tail->next = q; else req_head = q;
    req_tail = q;
    in_flight++;
    pthread_cond_signal(&lcv);
    pthread_mutex_unlock(&lmu);
    return n->id;
}

/* the node's file was replaced (trimmer edit): drop the picture and probe again */
void media_reload(Node *n)
{
    if (n->has_tex) UnloadTexture(n->tex);
    if (n->has_strip) UnloadTexture(n->strip);
    n->has_tex = n->has_strip = n->strip_req = false;
    n->probed = n->failed = false; n->error[0] = 0;
    n->a_sel0 = n->a_sel1 = 0;
    bool playing; double t;
    if (player_is(n, &playing, &t)) player_stop();
    LoadReq *q = calloc(1, sizeof *q);
    q->id = n->id; q->kind = n->kind;
    str_copy(q->path, sizeof q->path, n->path);
    pthread_mutex_lock(&lmu);
    if (req_tail) req_tail->next = q; else req_head = q;
    req_tail = q;
    in_flight++;
    pthread_cond_signal(&lcv);
    pthread_mutex_unlock(&lmu);
}

void node_remove(int id)
{
    for (int i = 0; i < nodes.count; i++) {
        if (nodes.items[i].id != id) continue;
        wires_drop_node(id);
        bool playing; double t;
        if (player_is(&nodes.items[i], &playing, &t)) player_stop();
        if (nodes.items[i].has_tex) UnloadTexture(nodes.items[i].tex);
        if (nodes.items[i].has_strip) UnloadTexture(nodes.items[i].strip);
        memmove(&nodes.items[i], &nodes.items[i + 1], sizeof(Node) * (size_t)(nodes.count - i - 1));
        nodes.count--;
        return;
    }
}

void media_poll(void)
{
    pthread_mutex_lock(&lmu);
    LoadRes *list = res_head;
    res_head = res_tail = nullptr;
    pthread_mutex_unlock(&lmu);
    int budget = 24;   /* texture uploads per frame: keep the UI responsive with 1000s of frames */
    while (list) {
        LoadRes *r = list;
        if (budget-- <= 0) {
            /* push the remainder back to the front of the queue for next frame */
            pthread_mutex_lock(&lmu);
            LoadRes *tail = r; while (tail->next) tail = tail->next;
            tail->next = res_head; res_head = r; if (!res_tail) res_tail = tail;
            pthread_mutex_unlock(&lmu);
            ui.busy = true;
            break;
        }
        list = r->next;
        if (r->mode == 3) { start_on_thumb(r->id, r->img, r->ok && r->img.data); free(r); continue; }
        if (r->mode == 4) { gen_on_thumb(r->id, r->img, r->ok && r->img.data); free(r); continue; }
        if (r->mode == 5) { browser_on_thumb(r->id, r->img, r->ok && r->img.data); free(r); continue; }
        if (r->mode == 6) {   /* video trimmer filmstrip */
            Node *sn = node_by_id(r->id);
            if (sn && r->ok && r->img.data) {
                if (sn->has_strip) UnloadTexture(sn->strip);
                sn->strip = LoadTextureFromImage(r->img); SetTextureFilter(sn->strip, TEXTURE_FILTER_BILINEAR); sn->has_strip = true;
            }
            if (r->img.data) UnloadImage(r->img);
            free(r); continue;
        }
        if (r->mode) {   /* shelf thumbnail / hover strip: the shelf takes the image */
            shelf_on_thumb(r->id, r->mode == 2, r->img, r->ok && r->img.data);
            free(r);
            continue;
        }
        pthread_mutex_lock(&lmu); in_flight--; pthread_mutex_unlock(&lmu);
        Node *n = node_by_id(r->id);
        if (n) {
            n->probed = true;
            if (!r->ok) {
                n->failed = true;
                str_copy(n->error, sizeof n->error, r->error);
                app_notice(true, "\"%s\" could not be loaded: %s", n->name, r->error);
            } else {
                set_display(n, r->w, r->h);
                n->duration = r->duration; n->fps = r->fps; n->has_audio = r->has_audio;
                str_copy(n->vcodec, sizeof n->vcodec, r->vcodec);
                str_copy(n->acodec, sizeof n->acodec, r->acodec);
                if (r->img.data) {
                    n->tex = LoadTextureFromImage(r->img);
                    GenTextureMipmaps(&n->tex);
                    SetTextureFilter(n->tex, TEXTURE_FILTER_TRILINEAR);
                    n->has_tex = true;
                }
            }
        }
        if (r->img.data) UnloadImage(r->img);
        free(r);
    }
    if (in_flight > 0) ui.busy = true;
}

/* ------------------------------------------------------------------ video player */
static struct {
    pthread_t th; bool thread_live;
    pthread_mutex_t mu;
    int node_id; char path[PATH_MAX];
    int w, h; double fps, duration, start;
    unsigned char *buf; bool fresh;
    double t; bool playing, ended;
    volatile int stop; volatile int loop; volatile bool done;
    volatile float speed;     /* playback rate; frames are paced here (no ffmpeg -re) */
    Texture2D tex; bool has_tex;
} P = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void *player_main(void *arg)
{
    (void)arg;
    size_t fsz = (size_t)P.w * (size_t)P.h * 4;
    unsigned char *frame = malloc(fsz);
    char err[160];
    AvDec *d = frame ? av_dec_open(P.path, P.w, P.h, 0, err, sizeof err) : nullptr;
    double start = P.start;
    long shown = 0;
    if (d) for (;;) {   /* one pass per loop iteration; Loop restarts from 0 at EOF */
        double ft = 0;
        bool ok = start > 0 ? av_dec_read_at(d, start, frame, P.w * 4, &ft) : (av_dec_seek(d, 0), av_dec_read(d, frame, P.w * 4, &ft));
        /* pacing clock: a frame with time ft is due at t0 + (ft - f0) / speed; re-anchored when speed changes */
        double t0 = now_s(), f0 = ft < 0 ? 0 : ft; float sp = P.speed > 0 ? P.speed : 1;
        long k = 0;
        double fps = P.fps > 0 ? P.fps : 30;
        while (ok && !P.stop) {
            if (ft < 0) ft = start + k / fps;      /* no timestamps: assume constant rate */
            float want = P.speed > 0 ? P.speed : 1;
            if (want != sp) { sp = want; t0 = now_s(); f0 = ft; }
            double due = t0 + (ft - f0) / sp, now = now_s();
            if (due > now) {
                double dd = due - now; if (dd > 1) dd = 1;
                struct timespec ts = { (time_t)dd, (long)((dd - (time_t)dd) * 1e9) };
                nanosleep(&ts, nullptr);
            } else if (now - due > 0.25) { t0 = now; f0 = ft; }   /* decoder fell behind: don't burst */
            if (P.stop) break;
            pthread_mutex_lock(&P.mu);
            memcpy(P.buf, frame, fsz);
            P.fresh = true;
            P.t = ft;
            pthread_mutex_unlock(&P.mu);
            k++; shown++;
            ok = av_dec_read(d, frame, P.w * 4, &ft);
        }
        if (P.stop || !P.loop || k == 0) break;   /* k == 0: nothing decodable, don't spin */
        start = 0;
    }
    av_dec_close(d);
    free(frame);
    pthread_mutex_lock(&P.mu);
    if (!P.stop) { P.ended = true; P.t = P.duration; }
    P.playing = false;
    P.done = true;
    pthread_mutex_unlock(&P.mu);
    (void)shown;
    return nullptr;
}

static void player_join(void)
{
    if (!P.thread_live) return;
    P.stop = 1;
    pthread_join(P.th, nullptr);
    P.thread_live = false;
    P.stop = 0;
}

static void player_start(Node *n, double from)
{
    player_join();
    if (P.node_id != n->id || !P.has_tex || P.w != n->tex.width || P.h != n->tex.height) {
        if (P.has_tex) UnloadTexture(P.tex);
        P.has_tex = false;
        free(P.buf);
        P.w = n->has_tex ? n->tex.width : (int)n->disp_w;
        P.h = n->has_tex ? n->tex.height : (int)n->disp_h;
        P.buf = calloc((size_t)P.w * (size_t)P.h, 4);
        Image im = { .data = P.buf, .width = P.w, .height = P.h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
        P.tex = LoadTextureFromImage(im);
        SetTextureFilter(P.tex, TEXTURE_FILTER_BILINEAR);
        P.has_tex = false;   /* becomes true on first frame */
    }
    P.node_id = n->id;
    str_copy(P.path, sizeof P.path, n->path);
    P.fps = n->fps; P.duration = n->duration;
    P.start = from < 0 ? 0 : from;
    if (P.duration > 0 && P.start >= P.duration - 0.05) P.start = 0;
    P.t = P.start; P.ended = false; P.playing = true; P.fresh = false;
    P.loop = node_loops(n);
    P.speed = n->speed > 0 ? n->speed : 1;
    P.done = false;
    P.thread_live = pthread_create(&P.th, nullptr, player_main, nullptr) == 0;
}

void player_toggle(Node *n)
{
    if (n->kind != KIND_VIDEO) return;
    if (P.node_id == n->id && P.playing) {     /* pause: keep the last frame */
        double t = P.t;
        player_join();
        P.playing = false; P.t = t;
        return;
    }
    player_start(n, P.node_id == n->id && !P.ended ? P.t : 0);
}

void player_seek(Node *n, double t)
{
    bool was = P.node_id == n->id && P.playing;
    player_start(n, t);
    if (!was) {
        /* show the frame at t without continuing playback: let one frame arrive, then pause */
        double wait_until = GetTime() + 0.5;
        while (GetTime() < wait_until) {
            pthread_mutex_lock(&P.mu); bool f = P.fresh; pthread_mutex_unlock(&P.mu);
            if (f) break;
            struct timespec ts = { 0, 5000000 }; nanosleep(&ts, nullptr);
        }
        player_join();
        P.playing = false; P.t = t; P.ended = false;
    }
}

void player_stop(void)
{
    player_join();
    if (P.has_tex || P.tex.id) UnloadTexture(P.tex);
    P.tex = (Texture2D){ 0 };
    P.has_tex = false;
    free(P.buf); P.buf = nullptr;
    P.node_id = 0; P.playing = false;
}

bool player_is(const Node *n, bool *playing, double *t)
{
    if (!n || P.node_id != n->id) return false;
    *playing = P.playing; *t = P.t;
    return true;
}

const float SPEEDS[] = { 0.25f, 0.5f, 0.75f, 1.f, 1.25f, 1.5f, 2.f, 3.f, 4.f };
const int NSPEEDS = (int)(sizeof SPEEDS / sizeof SPEEDS[0]);

double player_frame_time(const Node *n)
{
    return n && P.node_id == n->id ? P.t : 0;
}

/* frame step: pause, then show frame k±1. Seeking slightly before the frame's pts makes
 * the accurate seek (av_dec_read_at) return exactly that frame first. */
void player_step(Node *n, int dir)
{
    if (!n || n->kind != KIND_VIDEO) return;
    double fps = n->fps > 0 ? n->fps : 30;
    double t = P.node_id == n->id ? P.t : 0;
    if (P.node_id == n->id && P.playing) { player_join(); P.playing = false; P.t = t; }
    long k = lround(t * fps) + dir;
    long last = n->duration > 0 ? (long)floor(n->duration * fps) - 1 : k;
    if (k > last) k = last;
    if (k < 0) k = 0;
    double ss = (k - 0.25) / fps;
    player_seek(n, ss < 0 ? 0 : ss);
    P.t = (double)k / fps;
}

bool node_loops(const Node *n)
{
    return n && (n->loop >= 0 ? n->loop == 1 : app.loop_videos);
}

void player_poll(void)
{
    if (!P.node_id) return;
    Node *pn = node_by_id(P.node_id);
    P.loop = node_loops(pn);   /* the toggle applies live, mid-playback */
    if (pn) P.speed = pn->speed > 0 ? pn->speed : 1;
    pthread_mutex_lock(&P.mu);
    if (P.fresh && P.tex.id) {
        UpdateTexture(P.tex, P.buf);
        P.fresh = false;
        P.has_tex = true;
    }
    bool playing = P.playing;
    pthread_mutex_unlock(&P.mu);
    if (playing) ui.busy = true;
    if (!playing && P.thread_live && P.done) { pthread_join(P.th, nullptr); P.thread_live = false; }
}

Texture2D *player_texture(const Node *n)
{
    if (n && P.node_id == n->id && P.has_tex) return &P.tex;
    return nullptr;
}
