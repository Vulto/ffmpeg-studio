/* Grok Imagine: xAI image & video generation, run as jobs. HTTP goes through http.c (libcurl built in,
 * on the job's worker thread; the curl program only in builds without it). Requests are JSON with images inlined as
 * base64 data URIs; videos are asynchronous (start → poll GET /v1/videos/{id} → download).
 *
 * API (docs.x.ai, checked Nov 2026):
 *   POST /v1/images/generations   model, prompt, n (1-10), aspect_ratio, resolution (1k/2k),
 *                                 quality (low/medium, image 2.0), response_format b64_json
 *   POST /v1/images/edits         + image {url} or images [{url}…] (up to 5 on image 2.0, <IMAGE_n> in the prompt)
 *   POST /v1/videos/generations   model, prompt, duration (1-15), aspect_ratio, resolution (480p/720p/1080p),
 *                                 image (first frame), last_frame, keyframes [{image, timestamp_s}] (≤4),
 *                                 reference_images (≤14 / ≤7), reference_audios [{voice_id}] (≤3), generate_audio
 *   POST /v1/videos/edits         model grok-imagine-video, prompt, video {url} (source ≤ 8.7 s)
 *   POST /v1/videos/extensions    model grok-imagine-video, prompt, video {url} (2-15 s), duration (2-10)
 *   GET  /v1/videos/{request_id}  status pending|done|failed|expired, progress, video.url, error {code,message}
 *
 * The API key comes from $XAI_API_KEY or <config>/xai_key (mode 600). With the built-in libcurl it only
 * lives in memory (wiped after each request); the curl-program fallback puts it in a private -K config
 * file inside a mode-700 temp folder, removed right after the request. Never on a command line, in the
 * job log, a sidecar or the request body. */
#include "app.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *OK = "\x1b[32m", *BAD = "\x1b[31m", *DIM = "\x1b[90m", *RST = "\x1b[0m";

const GenModel GEN_IMAGE_MODELS[2] = {
    { "grok-imagine-image-2.0", "Image 2.0", "grok-imagine-image-2.0: up to 5 source images, quality, 21:9 and 5:2", 5, 0, false, false, false, false, true, true },
    { "grok-imagine-image", "Image 1.0", "grok-imagine-image (1.0): one source image for edits, no quality setting", 1, 0, false, false, false, false, false, false },
};
const GenModel GEN_VIDEO_MODELS[3] = {
    { "grok-imagine-video-1.5", "Video 1.5", "grok-imagine-video-1.5: native 1080p, up to 14 references, first / last / key frames, voices", 14, 15, true, true, true, true, false, false },
    { "grok-imagine-video-1.5-lite", "1.5 Lite", "grok-imagine-video-1.5-lite: cheapest per second; text or one start image only (no references or pinned frames)", 0, 0, false, false, false, true, false, false },
    { "grok-imagine-video", "Video 1.0", "grok-imagine-video (1.0): up to 720p, up to 7 references (10 s); the model for Edit and Extend", 7, 10, false, false, false, false, false, false },
};

const GenModel *gen_model(const char *id)
{
    for (int i = 0; i < 2; i++) if (!strcmp(GEN_IMAGE_MODELS[i].id, id)) return &GEN_IMAGE_MODELS[i];
    for (int i = 0; i < 3; i++) if (!strcmp(GEN_VIDEO_MODELS[i].id, id)) return &GEN_VIDEO_MODELS[i];
    return nullptr;
}

/* ------------------------------------------------------------------ API key */
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    size_t a = 0; while (isspace((unsigned char)s[a])) a++;
    if (a) memmove(s, s + a, n - a + 1);
}

static bool key_ok(const char *k)
{
    size_t n = strlen(k);
    if (n < 8 || n > 512) return false;
    for (const char *p = k; *p; p++) if (*p < 0x21 || *p > 0x7e || *p == '"' || *p == '\\') return false;
    return true;
}

static void key_path(char *out, size_t cap) { snprintf(out, cap, "%s/xai_key", config_dir()); }

int imagine_key(char *out, size_t cap)
{
    const char *e = getenv("XAI_API_KEY");
    if (e && *e) { str_copy(out, cap, e); trim(out); if (*out) return 1; }
    char p[PATH_MAX]; key_path(p, sizeof p);
    out[0] = 0;
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = 0;
    trim(out);
    return *out ? 2 : 0;
}

bool imagine_key_save(const char *key)
{
    char k[600]; str_copy(k, sizeof k, key); trim(k);
    if (!key_ok(k)) return false;
    ensure_dir(config_dir());
    char p[PATH_MAX], tmp[PATH_MAX + 8]; key_path(p, sizeof p);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    size_t n = strlen(k);
    bool ok = write(fd, k, n) == (ssize_t)n && write(fd, "\n", 1) == 1;
    ok = fsync(fd) == 0 && ok;
    close(fd);
    explicit_bzero(k, sizeof k);
    if (!ok || rename(tmp, p) != 0) { unlink(tmp); return false; }
    chmod(p, 0600);
    return true;
}

bool imagine_key_remove(void)
{
    char p[PATH_MAX]; key_path(p, sizeof p);
    return unlink(p) == 0 || !file_exists(p);
}

/* ------------------------------------------------------------------ base64 */
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t b64_encode(const unsigned char *in, size_t n, char *out)
{
    size_t o = 0, i = 0;
    for (; i + 2 < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (unsigned)in[i + 1] << 8 | in[i + 2];
        out[o++] = B64[v >> 18]; out[o++] = B64[(v >> 12) & 63]; out[o++] = B64[(v >> 6) & 63]; out[o++] = B64[v & 63];
    }
    if (i < n) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0);
        out[o++] = B64[v >> 18]; out[o++] = B64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return o;
}

unsigned char *b64_decode(const char *in, size_t n, size_t *out_n)
{
    static signed char rev[256]; static bool init;
    if (!init) { memset(rev, -1, sizeof rev); for (int i = 0; i < 64; i++) rev[(unsigned char)B64[i]] = (signed char)i; rev['-'] = 62; rev['_'] = 63; init = true; }
    unsigned char *out = malloc(n / 4 * 3 + 4);
    if (!out) return nullptr;
    size_t o = 0; unsigned v = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '=' ) break;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        if (rev[c] < 0) { free(out); return nullptr; }
        v = v << 6 | (unsigned)rev[c]; bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (unsigned char)(v >> bits); }
    }
    *out_n = o;
    return out;
}

/* ------------------------------------------------------------------ minimal JSON reader */
static const char *jws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }

static const char *jskip_str(const char *p)   /* p at the opening quote → just past the closing one */
{
    for (p++; *p; p++) {
        if (*p == '\\') { if (!*++p) return nullptr; }
        else if (*p == '"') return p + 1;
    }
    return nullptr;
}

static const char *jskip(const char *p)
{
    p = jws(p);
    if (*p == '"') return jskip_str(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') { p = jskip_str(p); if (!p) return nullptr; p--; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
        }
        return nullptr;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}

static void put_utf8(char **o, unsigned cp)
{
    char *d = *o;
    if (cp < 0x80) *d++ = (char)cp;
    else if (cp < 0x800) { *d++ = (char)(0xC0 | cp >> 6); *d++ = (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { *d++ = (char)(0xE0 | cp >> 12); *d++ = (char)(0x80 | ((cp >> 6) & 63)); *d++ = (char)(0x80 | (cp & 63)); }
    else { *d++ = (char)(0xF0 | cp >> 18); *d++ = (char)(0x80 | ((cp >> 12) & 63)); *d++ = (char)(0x80 | ((cp >> 6) & 63)); *d++ = (char)(0x80 | (cp & 63)); }
    *o = d;
}

static char *junescape(const char *a, const char *b)   /* [a, b): string body without quotes */
{
    char *out = malloc((size_t)(b - a) + 1), *o = out;
    if (!out) return nullptr;
    for (const char *p = a; p < b; p++) {
        if (*p != '\\') { *o++ = *p; continue; }
        if (++p >= b) break;
        switch (*p) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'u': {
            unsigned cp = 0;
            if (p + 4 >= b || sscanf(p + 1, "%4x", &cp) != 1) break;
            p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && p + 6 < b && p[1] == '\\' && p[2] == 'u') {
                unsigned lo = 0;
                if (sscanf(p + 3, "%4x", &lo) == 1 && lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6; }
            }
            put_utf8(&o, cp);
            break;
        }
        default: *o++ = *p; break;   /* \" \\ \/ */
        }
    }
    *o = 0;
    return out;
}

char *json_get(const char *js, const char *path)
{
    if (!js) return nullptr;
    const char *p = jws(js), *q = path;
    while (*q) {
        char seg[64]; size_t n = 0;
        while (*q && *q != '.' && n < sizeof seg - 1) seg[n++] = *q++;
        seg[n] = 0;
        if (*q == '.') q++;
        if (*p == '{') {
            p = jws(p + 1);
            for (;;) {
                if (*p != '"') return nullptr;
                const char *ke = jskip_str(p);
                if (!ke) return nullptr;
                bool match = (size_t)(ke - p - 2) == n && !memcmp(p + 1, seg, n);
                p = jws(ke);
                if (*p != ':') return nullptr;
                p = jws(p + 1);
                if (match) break;
                p = jskip(p);
                if (!p) return nullptr;
                p = jws(p);
                if (*p != ',') return nullptr;
                p = jws(p + 1);
            }
        } else if (*p == '[') {
            char *end; long idx = strtol(seg, &end, 10);
            if (end == seg || *end || idx < 0) return nullptr;
            p = jws(p + 1);
            for (long i = 0; i < idx; i++) {
                if (*p == ']') return nullptr;
                p = jskip(p);
                if (!p) return nullptr;
                p = jws(p);
                if (*p != ',') return nullptr;
                p = jws(p + 1);
            }
            if (*p == ']') return nullptr;
        } else return nullptr;
    }
    if (*p == '"') {
        const char *e = jskip_str(p);
        return e ? junescape(p + 1, e - 1) : nullptr;
    }
    if (!strncmp(p, "null", 4)) return nullptr;
    const char *e = jskip(p);
    return e ? strndup(p, (size_t)(e - p)) : nullptr;
}

/* ------------------------------------------------------------------ request body */
static void jstr(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default: if (*p < 0x20) fprintf(f, "\\u%04x", *p); else fputc(*p, f);
        }
    }
    fputc('"', f);
}

static const char *mime_for(const char *path)
{
    const char *e = path_ext(path);
    if (!strcasecmp(e, ".png")) return "image/png";
    if (!strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(e, ".webp")) return "image/webp";
    if (!strcasecmp(e, ".mp4")) return "video/mp4";
    return nullptr;
}

/* "data:<mime>;base64,<file>" streamed straight into the body file */
static bool data_uri(FILE *f, const char *path, char *err, size_t cap)
{
    const char *mime = mime_for(path);
    FILE *in = mime ? fopen(path, "rb") : nullptr;
    if (!in) { snprintf(err, cap, "%s: %s", path_base(path), mime ? "cannot read it" : "not a PNG, JPEG, WebP or MP4"); return false; }
    fprintf(f, "\"data:%s;base64,", mime);
    unsigned char buf[3 * 4096]; char enc[4 * 4096 + 4];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        size_t m = b64_encode(buf, n, enc);
        fwrite(enc, 1, m, f);
        if (n < sizeof buf) break;
    }
    bool ok = !ferror(in);
    fclose(in);
    fputc('"', f);
    if (!ok) snprintf(err, cap, "%s: read error", path_base(path));
    return ok;
}

static bool img_obj(FILE *f, const char *path, char *err, size_t cap)
{
    fputs("{\"url\":", f);
    bool ok = data_uri(f, path, err, cap);
    fputc('}', f);
    return ok;
}

static double kf_snap(double t, int dur)   /* keyframes sit on a 1/3-second grid, strictly inside the clip */
{
    double s = round(t * 3) / 3;
    if (s <= 0) s = 1.0 / 3;
    if (s >= dur) s = dur - 1.0 / 3;
    return s;
}

const char *gen_endpoint(const GenReq *g)
{
    switch (g->mode) {
    case GEN_IMAGE: return g->nrefs ? "images/edits" : "images/generations";
    case GEN_VIDEO: return "videos/generations";
    case GEN_VIDEO_EDIT: return "videos/edits";
    case GEN_VIDEO_EXTEND: return "videos/extensions";
    }
    return "";
}

static bool r2v(const GenReq *g) { return g->nrefs || g->nvoices || g->last[0] || g->nkf; }

bool gen_validate(const GenReq *g, char *why, size_t cap)
{
    const GenModel *m = gen_model(g->model);
    why[0] = 0;
    if (!m) { snprintf(why, cap, "Unknown model %s", g->model); return false; }
    bool has_prompt = false;
    for (const char *p = g->prompt; *p; p++) if (!isspace((unsigned char)*p)) { has_prompt = true; break; }
    switch (g->mode) {
    case GEN_IMAGE:
        if (!has_prompt) { snprintf(why, cap, g->nrefs ? "Describe the edit in the prompt" : "Write a prompt"); return false; }
        if (g->nrefs > m->max_refs) { snprintf(why, cap, "%s takes up to %d source image%s", m->label, m->max_refs, m->max_refs == 1 ? "" : "s"); return false; }
        if (g->n < 1 || g->n > 10) { snprintf(why, cap, "1 to 10 images per request"); return false; }
        break;
    case GEN_VIDEO:
        if (g->duration < 1 || g->duration > 15) { snprintf(why, cap, "Duration is 1 to 15 s"); return false; }
        if (g->nrefs && !m->max_refs) { snprintf(why, cap, "%s takes no reference images", m->label); return false; }
        if (g->nrefs > m->max_refs) { snprintf(why, cap, "%s takes up to %d reference images", m->label, m->max_refs); return false; }
        if (g->nrefs && g->duration > m->ref_max_dur) { snprintf(why, cap, "With references, %s makes up to %d s", m->label, m->ref_max_dur); return false; }
        if (g->last[0] && !m->last_frame) { snprintf(why, cap, "End frame needs Video 1.5"); return false; }
        if (g->nkf && !m->keyframes) { snprintf(why, cap, "Keyframes need Video 1.5"); return false; }
        if (g->nvoices && !m->voices) { snprintf(why, cap, "Voices need Video 1.5"); return false; }
        for (int i = 0; i < g->nkf; i++)
            if (!(g->kf_t[i] > 0 && g->kf_t[i] < g->duration)) { snprintf(why, cap, "Keyframe %d must sit inside the clip (0 < t < %d s)", i + 1, g->duration); return false; }
        if (!strcmp(g->resolution, "1080p") && !m->p1080) { snprintf(why, cap, "%s goes up to 720p", m->label); return false; }
        if (!strcmp(g->resolution, "1080p") && r2v(g)) { snprintf(why, cap, "References, voices and pinned frames go up to 720p"); return false; }
        if (!has_prompt && !g->first[0] && !g->last[0] && !g->nkf) { snprintf(why, cap, "Write a prompt (optional only with a start, end or key frame)"); return false; }
        if (g->n < 1 || g->n > 4) { snprintf(why, cap, "1 to 4 takes"); return false; }
        break;
    case GEN_VIDEO_EDIT: case GEN_VIDEO_EXTEND:
        if (!g->video[0]) { snprintf(why, cap, "Pick the video to %s", g->mode == GEN_VIDEO_EDIT ? "edit" : "extend"); return false; }
        if (strcmp(g->model, "grok-imagine-video")) { snprintf(why, cap, "Edit and Extend run on Video 1.0 (grok-imagine-video)"); return false; }
        if (!has_prompt) { snprintf(why, cap, g->mode == GEN_VIDEO_EDIT ? "Describe the change" : "Describe what happens next"); return false; }
        if (g->mode == GEN_VIDEO_EXTEND && (g->duration < 2 || g->duration > 10)) { snprintf(why, cap, "An extension adds 2 to 10 s"); return false; }
        break;
    }
    const char *files[GEN_MAX_REFS + 8]; int nf = 0;
    for (int i = 0; i < g->nrefs; i++) files[nf++] = g->refs[i];
    if (g->first[0]) files[nf++] = g->first;
    if (g->last[0]) files[nf++] = g->last;
    for (int i = 0; i < g->nkf; i++) files[nf++] = g->kf[i];
    if (g->video[0]) files[nf++] = g->video;
    for (int i = 0; i < nf; i++) if (!file_exists(files[i])) { snprintf(why, cap, "Missing file: %s", path_base(files[i])); return false; }
    return true;
}

bool gen_write_body(const GenReq *g, const char *path, char *err, size_t cap)
{
    err[0] = 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : nullptr;
    if (!f) { if (fd >= 0) close(fd); snprintf(err, cap, "cannot write the request"); return false; }
    bool ok = true;
    fputs("{\"model\":", f); jstr(f, g->model);
    bool has_prompt = false;
    for (const char *p = g->prompt; *p; p++) if (!isspace((unsigned char)*p)) { has_prompt = true; break; }
    if (has_prompt) { fputs(",\"prompt\":", f); jstr(f, g->prompt); }
    switch (g->mode) {
    case GEN_IMAGE:
        fprintf(f, ",\"n\":%d,\"response_format\":\"b64_json\"", g->n);
        if (g->aspect[0]) { fputs(",\"aspect_ratio\":", f); jstr(f, g->aspect); }
        if (g->resolution[0]) { fputs(",\"resolution\":", f); jstr(f, g->resolution); }
        if (g->quality[0]) { fputs(",\"quality\":", f); jstr(f, g->quality); }
        if (g->nrefs == 1) { fputs(",\"image\":", f); ok = img_obj(f, g->refs[0], err, cap); }
        else if (g->nrefs > 1) {
            fputs(",\"images\":[", f);
            for (int i = 0; i < g->nrefs && ok; i++) { if (i) fputc(',', f); ok = img_obj(f, g->refs[i], err, cap); }
            fputc(']', f);
        }
        break;
    case GEN_VIDEO:
        fprintf(f, ",\"duration\":%d", g->duration);
        if (g->aspect[0] && !g->first[0]) { fputs(",\"aspect_ratio\":", f); jstr(f, g->aspect); }   /* a start image sets the aspect */
        if (g->resolution[0]) { fputs(",\"resolution\":", f); jstr(f, g->resolution); }
        if (g->first[0] && ok) { fputs(",\"image\":", f); ok = img_obj(f, g->first, err, cap); }
        if (g->last[0] && ok) { fputs(",\"last_frame\":", f); ok = img_obj(f, g->last, err, cap); }
        if (g->nkf && ok) {
            fputs(",\"keyframes\":[", f);
            for (int i = 0; i < g->nkf && ok; i++) {
                if (i) fputc(',', f);
                fputs("{\"image\":", f); ok = img_obj(f, g->kf[i], err, cap);
                fprintf(f, ",\"timestamp_s\":%.3f}", kf_snap(g->kf_t[i], g->duration));
            }
            fputc(']', f);
        }
        if (g->nrefs && ok) {
            fputs(",\"reference_images\":[", f);
            for (int i = 0; i < g->nrefs && ok; i++) { if (i) fputc(',', f); ok = img_obj(f, g->refs[i], err, cap); }
            fputc(']', f);
        }
        if (g->nvoices) {
            fputs(",\"reference_audios\":[", f);
            for (int i = 0; i < g->nvoices; i++) { fputs(i ? ",{\"voice_id\":" : "{\"voice_id\":", f); jstr(f, g->voices[i]); fputc('}', f); }
            fputc(']', f);
        }
        if (!g->audio) fputs(",\"generate_audio\":false", f);
        break;
    case GEN_VIDEO_EDIT: case GEN_VIDEO_EXTEND:
        fputs(",\"video\":{\"url\":", f);
        ok = data_uri(f, g->video, err, cap);
        fputc('}', f);
        if (g->mode == GEN_VIDEO_EXTEND) fprintf(f, ",\"duration\":%d", g->duration);
        break;
    }
    fputs("}\n", f);
    ok = fclose(f) == 0 && ok;
    if (!ok && !err[0]) snprintf(err, cap, "cannot write the request");
    return ok;
}

/* ------------------------------------------------------------------ worker */
typedef struct {
    char dir[PATH_MAX];       /* private temp folder (0700): request bodies and responses */
    char key[600];
    char base[512];
} Ctx;

/* server text can be anything: never let the key reach the log */
static void say(const Ctx *c, const char *color, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void say(const Ctx *c, const char *color, const char *fmt, ...)
{
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    size_t kl = strlen(c->key);
    if (kl >= 8) for (char *p; (p = strstr(buf, c->key));) { memset(p, '*', kl); }
    jlog("%s%s%s", color, buf, RST);
}

static void rm_flat(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        unlink(p);
    }
    if (d) closedir(d);
    rmdir(dir);
}

static bool ctx_open(Ctx *c, char *err, size_t cap)
{
    *c = (Ctx){ 0 };
    if (!imagine_key(c->key, sizeof c->key)) { snprintf(err, cap, "No xAI API key: Settings → xAI API key, or set XAI_API_KEY"); return false; }
    if (!key_ok(c->key)) { snprintf(err, cap, "The xAI API key has unexpected characters"); return false; }
    const char *b = getenv("FFS_XAI_BASE");   /* tests point this at a local mock server */
    str_copy(c->base, sizeof c->base, b && *b ? b : "https://api.x.ai/v1");
    size_t bl = strlen(c->base); while (bl && c->base[bl - 1] == '/') c->base[--bl] = 0;
    const char *rt = getenv("XDG_RUNTIME_DIR");
    struct stat st;
    snprintf(c->dir, sizeof c->dir, "%s/ffs-xai-XXXXXX", rt && *rt && stat(rt, &st) == 0 && S_ISDIR(st.st_mode) && access(rt, W_OK) == 0 ? rt : "/tmp");
    if (!mkdtemp(c->dir)) { snprintf(err, cap, "cannot create a temp folder"); return false; }
    return true;
}

static void ctx_close(Ctx *c)
{
    if (c->dir[0]) rm_flat(c->dir);
    explicit_bzero(c->key, sizeof c->key);
}

static char *slurp(const char *path, size_t *n_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return nullptr; }
    char *b = malloc((size_t)n + 1);
    size_t r = b ? fread(b, 1, (size_t)n, f) : 0;
    fclose(f);
    if (!b) return nullptr;
    b[r] = 0;
    if (n_out) *n_out = r;
    return b;
}

static void api_error(const char *body, int code, char *out, size_t cap)
{
    static const char *paths[] = { "error.message", "error", "message", "detail" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        char *v = json_get(body, paths[i]);
        if (v && *v && *v != '{' && *v != '[') { snprintf(out, cap, "HTTP %d: %s", code, v); free(v); return; }
        free(v);
    }
    char t[300]; str_copy(t, sizeof t, body ? body : "");
    for (char *p = t; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    snprintf(out, cap, "HTTP %d%s%s", code, t[0] ? ": " : "", t);
}

/* POST body → resp (cancellable through the job queue); HTTP status, -130 cancelled, -1 transport error (e) */
static int post(Job *j, const Ctx *c, const char *endpoint, const char *body, const char *resp, char *e, size_t ecap)
{
    char url[700];
    snprintf(url, sizeof url, "%s/%s", c->base, endpoint);
    HttpReq r = { .url = url, .bearer = c->key, .body_file = body, .out_file = resp, .tmp_dir = c->dir, .timeout = 900 };
    return http_fetch(j, &r, e, ecap);
}

/* GET a video status quietly (polled every few seconds) */
static int poll_get(Job *j, const Ctx *c, const char *id, const char *resp)
{
    char url[800], e[256];
    snprintf(url, sizeof url, "%s/videos/%s", c->base, id);
    HttpReq r = { .url = url, .bearer = c->key, .out_file = resp, .tmp_dir = c->dir, .timeout = 30, .quiet = true };
    int code = http_fetch(j, &r, e, sizeof e);
    return code > 0 ? code : 0;
}

/* result files are public URLs on xAI's storage: fetched without the API key */
static bool download(Job *j, const Ctx *c, const char *url, const char *out)
{
    char e[256];
    HttpReq r = { .url = url, .out_file = out, .tmp_dir = c->dir, .timeout = 900, .follow = true };
    int code = http_fetch(j, &r, e, sizeof e);
    if (code < 0 && code != -130) say(c, BAD, "download failed: %s", e);
    else if (code > 0 && (code < 200 || code > 299)) { say(c, BAD, "download failed: HTTP %d", code); unlink(out); return false; }
    return code >= 200 && code <= 299 && file_size(out) > 0;
}

static double probe_dur(const char *path)
{
    AvInfo in;
    return av_probe(path, &in) ? in.duration : 0;
}

/* inputs the API accepts as they are (PNG / JPEG / WebP up to 10 MB) are sent unchanged;
 * anything else is converted into the temp folder (the original is never touched).
 * A video in an image slot gives its last frame (its first frame for the end slot). */
static bool prep_image(Job *j, const Ctx *c, const char *src, bool first_frame, int idx, char *out, size_t cap)
{
    MediaKind k = KIND_IMAGE;
    media_kind_for_path(src, &k);
    const char *m = mime_for(src);
    if (k == KIND_IMAGE && m && strcmp(m, "video/mp4") && file_size(src) <= 10ll * 1024 * 1024) { str_copy(out, cap, src); return true; }
    snprintf(out, cap, "%s/in%02d.jpg", c->dir, idx);
    int rc;
    if (k == KIND_VIDEO && !first_frame) {
        char *argv[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-sseof", "-1", "-i", (char *)src, "-update", "1", "-q:v", "2", out, nullptr };
        rc = jexec(j, argv);
    } else {
        char *argv[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", (char *)src, "-frames:v", "1",
                         "-vf", "scale='min(2048,iw)':'min(2048,ih)':force_original_aspect_ratio=decrease", "-q:v", "2", out, nullptr };
        rc = jexec(j, argv);
    }
    return rc == 0 && file_size(out) > 0;
}

static bool prep_video(Job *j, const Ctx *c, const char *src, char *out, size_t cap)
{
    if (!strcasecmp(path_ext(src), ".mp4")) { str_copy(out, cap, src); return true; }
    snprintf(out, cap, "%s/source.mp4", c->dir);
    char *argv[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", (char *)src, "-c:v", "libx264", "-preset", "veryfast",
                     "-crf", "18", "-pix_fmt", "yuv420p", "-c:a", "aac", "-movflags", "+faststart", out, nullptr };
    return jexec(j, argv) == 0 && file_size(out) > 0;
}

static void slug_of(const char *prompt, const char *fallback, char *out, size_t cap)
{
    size_t n = 0; bool dash = false;
    for (const unsigned char *p = (const unsigned char *)prompt; *p && n + 1 < cap && n < 28; p++) {
        if (isalnum(*p)) { if (dash && n) out[n++] = '-'; out[n++] = (char)tolower(*p); dash = false; }
        else dash = true;
    }
    while (n && out[n - 1] == '-') n--;
    out[n] = 0;
    if (!n) str_copy(out, cap, fallback);
}

static void out_name(const char *dir, const char *slug, const char *id, int k, int total, const char *ext, char *out, size_t cap)
{
    if (total > 1) snprintf(out, cap, "%s/grok_%s_%s_%d.%s", dir, slug, id, k + 1, ext);
    else snprintf(out, cap, "%s/grok_%s_%s.%s", dir, slug, id, ext);
    unique_path(out, cap);
}

static const char *mode_name(GenMode m)
{
    return m == GEN_IMAGE ? "image" : m == GEN_VIDEO ? "video" : m == GEN_VIDEO_EDIT ? "video-edit" : "video-extend";
}

/* <output>.json next to the result: prompt, model and every parameter, so it can be reused */
static void write_sidecar(const char *out, const GenReq *g, const char *request_id, double cost)
{
    char p[PATH_MAX + 8]; snprintf(p, sizeof p, "%s.json", out);
    FILE *f = fopen(p, "w");
    if (!f) return;
    char ts[32]; time_t now = time(nullptr); struct tm tm; localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S%z", &tm);
    fputs("{\n  \"generator\": \"ffmpeg-studio grok-imagine\",\n  \"created\": ", f); jstr(f, ts);
    fputs(",\n  \"mode\": ", f); jstr(f, mode_name(g->mode));
    fputs(",\n  \"endpoint\": ", f); jstr(f, gen_endpoint(g));
    fputs(",\n  \"model\": ", f); jstr(f, g->model);
    fputs(",\n  \"prompt\": ", f); jstr(f, g->prompt);
    if (g->aspect[0]) { fputs(",\n  \"aspect_ratio\": ", f); jstr(f, g->aspect); }
    if (g->resolution[0]) { fputs(",\n  \"resolution\": ", f); jstr(f, g->resolution); }
    if (g->quality[0]) { fputs(",\n  \"quality\": ", f); jstr(f, g->quality); }
    if (g->mode == GEN_IMAGE) fprintf(f, ",\n  \"n\": %d", g->n);
    if (g->mode == GEN_VIDEO || g->mode == GEN_VIDEO_EXTEND) fprintf(f, ",\n  \"duration\": %d", g->duration);
    if (g->mode == GEN_VIDEO) fprintf(f, ",\n  \"audio\": %s", g->audio ? "true" : "false");
    if (g->nrefs) { fputs(",\n  \"references\": [", f); for (int i = 0; i < g->nrefs; i++) { if (i) fputs(", ", f); jstr(f, g->refs[i]); } fputc(']', f); }
    if (g->first[0]) { fputs(",\n  \"first_frame\": ", f); jstr(f, g->first); }
    if (g->last[0]) { fputs(",\n  \"last_frame\": ", f); jstr(f, g->last); }
    if (g->nkf) {
        fputs(",\n  \"keyframes\": [", f);
        for (int i = 0; i < g->nkf; i++) { fputs(i ? ", {\"path\": " : "{\"path\": ", f); jstr(f, g->kf[i]); fprintf(f, ", \"t\": %.3f}", kf_snap(g->kf_t[i], g->duration)); }
        fputc(']', f);
    }
    if (g->nvoices) { fputs(",\n  \"voices\": [", f); for (int i = 0; i < g->nvoices; i++) { if (i) fputs(", ", f); jstr(f, g->voices[i]); } fputc(']', f); }
    if (g->video[0]) { fputs(",\n  \"source_video\": ", f); jstr(f, g->video); }
    if (request_id && *request_id) { fputs(",\n  \"request_id\": ", f); jstr(f, request_id); }
    if (cost > 0) fprintf(f, ",\n  \"cost_usd\": %.4f", cost);
    fputs("\n}\n", f);
    fclose(f);
}

static double cost_of(const char *resp)
{
    char *t = json_get(resp, "usage.cost_in_usd_ticks");
    double c = t ? atof(t) / 1e10 : 0;   /* 1 USD = 10^10 ticks */
    free(t);
    return c;
}

static void run_images(Job *j, Ctx *c, const GenReq *g, const char *body)
{
    char resp[PATH_MAX + 16]; snprintf(resp, sizeof resp, "%s/response.json", c->dir);
    char e[600];
    int code = post(j, c, gen_endpoint(g), body, resp, e, sizeof e);
    if (code == -130 || j->cancel) { jlog("\x1b[33m(cancelled)%s", RST); return; }
    char *r = slurp(resp, nullptr);
    if (code != 200) {
        if (code > 0) api_error(r, code, e, sizeof e);
        say(c, BAD, "%s", e);
        free(r);
        return;
    }
    double cost = cost_of(r);
    char slug[40], id[9]; slug_of(g->prompt, "image", slug, sizeof slug); short_id(id);
    int saved = 0, total = 0;
    for (int i = 0; i < 10; i++) {
        char k[48];
        snprintf(k, sizeof k, "data.%d", i);
        char *item = json_get(r, k);
        if (!item) break;
        free(item);
        total++;
    }
    for (int i = 0; i < total && !j->cancel; i++) {
        char k[48], out[PATH_MAX];
        snprintf(k, sizeof k, "data.%d.mime_type", i); char *mime = json_get(r, k);
        const char *ext = mime && strstr(mime, "png") ? "png" : mime && strstr(mime, "webp") ? "webp" : "jpg";
        out_name(outputs_dir(), slug, id, i, total, ext, out, sizeof out);
        snprintf(k, sizeof k, "data.%d.b64_json", i); char *b = json_get(r, k);
        bool ok = false;
        if (b && *b) {
            size_t n = 0; unsigned char *bytes = b64_decode(b, strlen(b), &n);
            FILE *f = bytes && n ? fopen(out, "wb") : nullptr;
            if (f) { ok = fwrite(bytes, 1, n, f) == n; ok = fclose(f) == 0 && ok; }
            free(bytes);
        } else {
            snprintf(k, sizeof k, "data.%d.url", i); char *u = json_get(r, k);
            if (u && *u) ok = download(j, c, u, out);
            free(u);
        }
        if (ok) {
            write_sidecar(out, g, nullptr, total ? cost / total : 0);
            job_output(j, out);
            jlog("%sSaved %s%s", OK, path_base(out), RST);
            saved++;
        } else {
            snprintf(k, sizeof k, "data.%d.respect_moderation", i); char *mod = json_get(r, k);
            say(c, BAD, "Image %d: %s", i + 1, mod && !strcmp(mod, "false") ? "filtered by moderation" : "no image data in the response");
            free(mod);
            unlink(out);
        }
        free(b); free(mime);
    }
    if (!total) { char e[600]; api_error(r, 200, e, sizeof e); say(c, BAD, "No images in the response (%s)", e); }
    if (cost > 0) jlog("%scost $%.4f%s", DIM, cost, RST);
    jlog("%s%d of %d image(s) saved%s", saved ? OK : BAD, saved, total, RST);
    free(r);
}

typedef struct { char id[128]; int state; /* 0 pending 1 done 2 failed */ int progress; char url[2048]; double cost; } Take;

static void run_video(Job *j, Ctx *c, const GenReq *g, const char *body)
{
    int takes = g->mode == GEN_VIDEO ? (g->n < 1 ? 1 : g->n > 4 ? 4 : g->n) : 1;
    Take t[4] = { 0 };
    char resp[PATH_MAX + 16]; snprintf(resp, sizeof resp, "%s/response.json", c->dir);
    int started = 0;
    for (int i = 0; i < takes && !j->cancel; i++) {
        char e[600];
        int code = post(j, c, gen_endpoint(g), body, resp, e, sizeof e);
        if (code == -130 || j->cancel) break;
        char *r = slurp(resp, nullptr);
        char *id = code == 200 ? json_get(r, "request_id") : nullptr;
        if (id && *id) { str_copy(t[i].id, sizeof t[i].id, id); started++; jlog("%srequest %s started%s", DIM, id, RST); }
        else {
            if (code > 0) api_error(r, code, e, sizeof e);
            else if (!e[0]) snprintf(e, sizeof e, "no response");
            say(c, BAD, "%s", e);
            t[i].state = 2;
        }
        free(id); free(r);
    }
    if (j->cancel) { jlog("\x1b[33m(cancelled)%s", RST); return; }
    if (!started) return;
    const char *pe = getenv("FFS_XAI_POLL"), *te = getenv("FFS_XAI_TIMEOUT");
    double every = pe ? atof(pe) : 5, limit = te ? atof(te) : 30 * 60;
    if (every < 0.05) every = 0.05;
    double t0 = now_s(), next = t0;
    jlog("%swaiting for the video%s (usually under a few minutes)…%s", DIM, takes > 1 ? "s" : "", RST);
    for (;;) {
        int pending = 0;
        for (int i = 0; i < takes; i++) pending += t[i].id[0] && t[i].state == 0;
        if (!pending) break;
        if (j->cancel) {
            jlog("\x1b[33m(cancelled — xAI keeps rendering what was already started; nothing is downloaded)%s", RST);
            return;
        }
        if (now_s() - t0 > limit) { say(c, BAD, "Gave up after %.0f min without a finished video", limit / 60); break; }
        if (j->paused || now_s() < next) { struct timespec ts = { 0, 100000000 }; nanosleep(&ts, nullptr); continue; }
        next = now_s() + every;
        float sum = 0;
        for (int i = 0; i < takes; i++) {
            Take *k = &t[i];
            if (!k->id[0]) continue;
            if (k->state == 0) {
                int code = poll_get(j, c, k->id, resp);
                char *r = slurp(resp, nullptr);
                char *st = r ? json_get(r, "status") : nullptr;
                if (code == 200 || code == 202) {
                    char *pr = json_get(r, "progress");
                    if (pr) { k->progress = atoi(pr); free(pr); }
                    if (st && !strcmp(st, "done")) {
                        char *u = json_get(r, "video.url"), *mod = json_get(r, "video.respect_moderation");
                        k->cost = cost_of(r);
                        if (u && *u) { str_copy(k->url, sizeof k->url, u); k->state = 1; k->progress = 100; }
                        else { say(c, BAD, "Video %s: %s", k->id, mod && !strcmp(mod, "false") ? "filtered by moderation" : "done, but no video URL"); k->state = 2; }
                        free(u); free(mod);
                    } else if (st && (!strcmp(st, "failed") || !strcmp(st, "expired"))) {
                        char *code_s = json_get(r, "error.code"), *msg = json_get(r, "error.message");
                        say(c, BAD, "Video %s %s%s%s%s%s%s", k->id, st, code_s ? " (" : "", code_s ? code_s : "", code_s ? ")" : "", msg ? ": " : "", msg ? msg : "");
                        free(code_s); free(msg);
                        k->state = 2;
                    }
                } else if (code >= 400) {
                    char e[600]; api_error(r, code, e, sizeof e);
                    say(c, BAD, "Video %s: %s", k->id, e);
                    if (code != 429 && code < 500) k->state = 2;   /* rate limits / server hiccups: keep polling */
                }
                free(st); free(r);
            }
            sum += k->state == 1 ? 100 : k->progress;
        }
        job_set_progress(j, fminf(90, sum / (float)started * 0.9f));
    }
    char slug[40], id[9]; slug_of(g->prompt, mode_name(g->mode), slug, sizeof slug); short_id(id);
    int done = 0, saved = 0;
    for (int i = 0; i < takes; i++) done += t[i].state == 1;
    for (int i = 0, k = 0; i < takes && !j->cancel; i++) {
        if (t[i].state != 1) continue;
        char out[PATH_MAX];
        out_name(outputs_dir(), slug, id, k++, done, "mp4", out, sizeof out);
        if (download(j, c, t[i].url, out)) {
            write_sidecar(out, g, t[i].id, t[i].cost);
            job_output(j, out);
            jlog("%sSaved %s%s", OK, path_base(out), RST);
            if (t[i].cost > 0) jlog("%scost $%.4f%s", DIM, t[i].cost, RST);
            saved++;
        } else { say(c, BAD, "Download failed for request %s", t[i].id); unlink(out); }
        job_set_progress(j, 90 + 10.f * (float)(i + 1) / (float)takes);
    }
    jlog("%s%d of %d video(s) saved%s", saved ? OK : BAD, saved, takes, RST);
}

void imagine_run(Job *j)
{
    GenReq *src = j->gen;
    if (!src) return;
    jlog("\x1b[36m$ grok imagine · %s · %s%s", src->model, gen_endpoint(src), RST);
    char err[600];
    if (!gen_validate(src, err, sizeof err)) { jlog("%s%s%s", BAD, err, RST); return; }
    Ctx c;
    if (!ctx_open(&c, err, sizeof err)) { jlog("%s%s%s", BAD, err, RST); return; }
    GenReq *g = malloc(sizeof *g);   /* the copy that is sent: inputs converted where needed */
    *g = *src;
    bool ok = true;
    int idx = 0;
    for (int i = 0; i < g->nrefs && ok; i++) ok = prep_image(j, &c, src->refs[i], false, idx++, g->refs[i], sizeof g->refs[i]);
    if (ok && g->first[0]) ok = prep_image(j, &c, src->first, false, idx++, g->first, sizeof g->first);
    if (ok && g->last[0]) ok = prep_image(j, &c, src->last, true, idx++, g->last, sizeof g->last);
    for (int i = 0; i < g->nkf && ok; i++) ok = prep_image(j, &c, src->kf[i], false, idx++, g->kf[i], sizeof g->kf[i]);
    if (ok && g->video[0]) {
        double d = probe_dur(src->video);
        if (g->mode == GEN_VIDEO_EDIT && d > 8.75) { jlog("%sVideo edit takes clips up to 8.7 s (this one is %.1f s): trim it first%s", BAD, d, RST); ok = false; }
        else if (g->mode == GEN_VIDEO_EXTEND && d > 0 && (d < 1.95 || d > 15.05)) { jlog("%sVideo extension takes clips of 2 to 15 s (this one is %.1f s)%s", BAD, d, RST); ok = false; }
        else ok = prep_video(j, &c, src->video, g->video, sizeof g->video);
    }
    if (!ok && !j->cancel) jlog("%sCould not prepare the input files%s", BAD, RST);
    char body[PATH_MAX + 16]; snprintf(body, sizeof body, "%s/request.json", c.dir);
    if (ok && !j->cancel) {
        ok = gen_write_body(g, body, err, sizeof err);
        if (!ok) jlog("%s%s%s", BAD, err, RST);
        else jlog("%srequest %.1f KB%s", DIM, file_size(body) / 1024.0, RST);
    }
    if (ok && !j->cancel) {
        if (g->mode == GEN_IMAGE) run_images(j, &c, src, body);
        else run_video(j, &c, src, body);
    }
    if (j->cancel) jlog("\x1b[33m(cancelled)%s", RST);
    ctx_close(&c);
    free(g);
}

/* ------------------------------------------------------------------ main thread */
static void add_input(Job *j, const char *path)
{
    for (int i = 0; i < nodes.count; i++)
        if (!strcmp(nodes.items[i].path, path)) {
            for (int k = 0; k < j->n_inputs; k++) if (j->inputs[k].node_id == nodes.items[i].id) return;
            job_add_input_node(j, &nodes.items[i]);
            return;
        }
}

int gen_submit(const GenReq *g)
{
    char why[256];
    if (!gen_validate(g, why, sizeof why)) { app_notice(true, "%s", why); return -1; }
    if (!FFS_LIBCURL && !app.have_curl && !path_has_exe("curl")) { app_notice(true, "Generating needs curl in this build (no built-in libcurl): run make deps, or install curl."); return -1; }
    char key[600];
    if (!imagine_key(key, sizeof key)) { app_notice(true, "Add your xAI API key first."); key_dialog_open(); return -1; }
    explicit_bzero(key, sizeof key);
    static const char *labels[] = { "Grok image", "Grok video", "Grok video edit", "Grok video extend" };
    Job *j = job_new(JOB_IMAGINE, g->mode == GEN_IMAGE && g->nrefs ? "Grok image edit" : labels[g->mode]);
    j->gen = malloc(sizeof *j->gen);
    *j->gen = *g;
    for (int i = 0; i < g->nrefs; i++) add_input(j, g->refs[i]);
    if (g->first[0]) add_input(j, g->first);
    if (g->last[0]) add_input(j, g->last);
    for (int i = 0; i < g->nkf; i++) add_input(j, g->kf[i]);
    if (g->video[0]) add_input(j, g->video);
    int id = j->id;
    terminal_writeln("");
    job_submit(j);
    return id;
}
