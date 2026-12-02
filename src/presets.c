/* Preset implementations. Each one mirrors a script from ~/scripts/ffmpeg-tools or a
 * web-app preset, runs on the worker thread and streams ffmpeg output to the terminal. */
#include "app.h"

#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

const char *PROFILE_NAMES[5] = { "ultra", "high", "medium", "fast", "blend" };

/* ------------------------------------------------------------------ argv builder */
typedef struct { char **v; int n, cap; } Args;

static void A(Args *a, const char *s)
{
    if (a->n + 2 > a->cap) { a->cap = a->cap ? a->cap * 2 : 32; a->v = realloc(a->v, sizeof(char *) * (size_t)a->cap); }
    a->v[a->n++] = strdup(s);
    a->v[a->n] = nullptr;
}

static void Af(Args *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void Af(Args *a, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    char *s = nullptr;
    if (vasprintf(&s, fmt, ap) < 0) s = nullptr;
    va_end(ap);
    A(a, s ? s : "");
    free(s);
}

static void Afree(Args *a) { for (int i = 0; i < a->n; i++) free(a->v[i]); free(a->v); *a = (Args){ 0 }; }

/* growable string for filter graphs */
typedef struct { char *s; size_t n, cap; } Str;
static void S(Str *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void S(Str *b, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    char *t = nullptr;
    int n = vasprintf(&t, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (b->n + (size_t)n + 1 > b->cap) { b->cap = (b->n + (size_t)n + 1) * 2; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, t, (size_t)n + 1);
    b->n += (size_t)n;
    free(t);
}

static const char *OK = "\x1b[32m", *BAD = "\x1b[31m", *DIM = "\x1b[90m", *RST = "\x1b[0m";

/* Outputs go into the current project's folder. On the worker thread it is
 * the folder of the project the job was queued in, so switching projects mid-job is safe.
 * With no project open (Empty canvas) they go to <config_dir>/output, not $HOME. */
static thread_local const char *job_out_dir;
const char *outputs_dir(void)
{
    static thread_local char buf[PATH_MAX];
    if (job_out_dir && *job_out_dir) str_copy(buf, sizeof buf, job_out_dir);
    else if (app.project_dir[0]) str_copy(buf, sizeof buf, app.project_dir);
    else { snprintf(buf, sizeof buf, "%s/output", config_dir()); ensure_dir(buf); }   /* no project open */
    return buf;
}

static void out_path(Job *j, char *dst, size_t cap, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void out_path(Job *j, char *dst, size_t cap, const char *fmt, ...)
{
    (void)j;
    ensure_dir(outputs_dir());
    char name[PATH_MAX];
    va_list ap; va_start(ap, fmt);
    vsnprintf(name, sizeof name, fmt, ap);
    va_end(ap);
    snprintf(dst, cap, "%s/%s", outputs_dir(), name);
}

static bool nonempty(const char *p) { return file_size(p) > 0; }

static void exit_line(int rc)
{
    jwrite("\n", 1);
    if (rc == 0) jlog("%sexit 0%s", OK, RST);
    else if (rc == 130) jlog("\x1b[33m(cancelled)%s", RST);
    else jlog("%sexit %d%s", BAD, rc, RST);
}

static double probe_duration(const char *path)
{
    AvInfo in;
    return av_probe(path, &in) ? in.duration : 0;
}

static void probe_dims(const char *path, int *w, int *h)
{
    AvInfo in;
    *w = *h = 0;
    if (av_probe(path, &in)) { *w = in.w; *h = in.h; }
}

static void concat_escape(const char *in, char *out, size_t cap)
{
    /* concat demuxer: file 'path' with ' escaped as '\'' */
    size_t n = 0;
    for (const char *p = in; *p && n + 5 < cap; p++) {
        if (*p == '\'') { memcpy(out + n, "'\\''", 4); n += 4; }
        else out[n++] = *p;
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------ interpolation */
void interp_profile_apply(JobOptions *o, int profile)
{
    /* profiles from interpolate.sh */
    static const struct { const char *mc; int search; const char *preset; int crf; bool mci; } P[5] = {
        { "aobmc", 400, "veryslow", 15, true },
        { "aobmc", 200, "slow",     16, true },
        { "aobmc",  64, "medium",   18, true },
        { "obmc",   32, "fast",     20, true },
        { "obmc",   32, "veryfast", 22, false },
    };
    if (profile < 0 || profile > 4) return;
    o->in_profile = profile;
    str_copy(o->in_mi_mode, sizeof o->in_mi_mode, P[profile].mci ? "mci" : "blend");
    str_copy(o->in_mc_mode, sizeof o->in_mc_mode, P[profile].mc);
    str_copy(o->in_me_mode, sizeof o->in_me_mode, "bidir");
    str_copy(o->in_me, sizeof o->in_me, "epzs");
    o->in_mb_size = 16;
    o->in_search = P[profile].search;
    o->in_vsbmc = true;
    o->in_scd = true;
    o->in_scd_thr = 10;
    o->in_crf = P[profile].crf;
    str_copy(o->in_preset, sizeof o->in_preset, P[profile].preset);
}

bool job_interp_filter(const JobOptions *o, int fps, char *out, size_t cap, int profile, bool use_custom)
{
    JobOptions tmp = *o;
    if (!use_custom) interp_profile_apply(&tmp, profile);
    size_t n = (size_t)snprintf(out, cap, "minterpolate=fps=%d:mi_mode=%s", fps, tmp.in_mi_mode);
    if (strcmp(tmp.in_mi_mode, "mci") == 0) {
        n += (size_t)snprintf(out + n, cap - n, ":mc_mode=%s:me_mode=%s:me=%s", tmp.in_mc_mode, tmp.in_me_mode, tmp.in_me);
        if (tmp.in_mb_size != 16) n += (size_t)snprintf(out + n, cap - n, ":mb_size=%d", tmp.in_mb_size);
        n += (size_t)snprintf(out + n, cap - n, ":vsbmc=%d:search_param=%d", tmp.in_vsbmc ? 1 : 0, tmp.in_search);
    }
    if (!tmp.in_scd) n += (size_t)snprintf(out + n, cap - n, ":scd=none");
    else n += (size_t)snprintf(out + n, cap - n, ":scd=fdiff:scd_threshold=%g", tmp.in_scd_thr);
    return n < cap;
}

void job_options_default(JobOptions *o)
{
    memset(o, 0, sizeof *o);
    str_copy(o->up_model, sizeof o->up_model, "realesrgan-x4plus");
    o->up_scale = 4; o->up_tile = 0; o->up_fallback = true;
    o->up_tta = false;     /* upscale.sh uses -x, but TTA is 8x slower (minutes per image on iGPUs) */
    o->up_engine = 0; o->up_gpu = -1; o->up_watchdog = 120;
    o->up_times = 0; o->up_down = false;
    o->mv_fps = 30; o->mv_seconds = 2; o->mv_crf = 15;                              /* img2vid.sh */
    str_copy(o->mv_preset, sizeof o->mv_preset, "veryslow");
    o->mv_interp_fps = 60; o->mv_interp_profile = 2;
    o->ex_mode = 2; o->ex_fps = 1; o->ex_canvas = true;                             /* web default fps=1 */
    o->in_fps = 60;                                                                 /* interpolate.sh */
    interp_profile_apply(o, 0);
    o->in_copy_audio = true;
    o->in_engine = 0; str_copy(o->in_rife_model, sizeof o->in_rife_model, "rife-v4.6");
    o->jn_crf = 23; str_copy(o->jn_preset, sizeof o->jn_preset, "medium");         /* jv */
    o->jn_abitrate = 192; o->jn_loop = 1;
    o->au_start = 0; o->au_end = 0; o->au_db = 3; o->au_mix = false;
    str_copy(o->jn_name, sizeof o->jn_name, "output.mp4");
    o->fd_dur = 1; o->fd_in = o->fd_out = true;                                     /* crossfade */
    o->as_w = 16; o->as_h = 9;
    o->as_pw = 0; o->as_ph = 0; o->as_pixels = false;
    o->vc_threshold = 0.5;
    o->cv_fmt = 0; o->cv_quality = 85; o->cv_keep_alpha = true; o->cv_bg = 0xffffff;          /* convert */
    o->cv_resize_pct = 50; o->cv_resize_px = 2048; o->cv_effort = 1; o->cv_exr_half = true; o->cv_rle = true; o->cv_ico = 256;
}

/* ------------------------------------------------------------------ helpers for frame pipelines */
static const char *audio_for_mp4(const char *acodec)
{
    static const char *ok[] = { "aac", "mp3", "ac3", "eac3", "opus", "flac", "alac", nullptr };
    for (int i = 0; ok[i]; i++) if (!strcmp(acodec, ok[i])) return "copy";
    return "aac";
}

static void rm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) rm_tree(p); else unlink(p);
    }
    closedir(d);
    rmdir(dir);
}

/* r_frame_rate as ffprobe prints it ("30000/1001"), so reassembly keeps the exact rate */
static void probe_rate(const char *path, char *out, size_t cap, double fallback)
{
    AvInfo in;
    if (av_probe(path, &in) && in.rate_num > 0 && in.rate_den > 0) { snprintf(out, cap, "%d/%d", in.rate_num, in.rate_den); return; }
    snprintf(out, cap, "%g", fallback > 0 ? fallback : 30);
}

static double rate_value(const char *r) { int a = 0, b = 1; if (sscanf(r, "%d/%d", &a, &b) == 2 && b > 0) return (double)a / b; return atof(r); }

static int count_dir_files(const char *dir)
{
    int n = 0; DIR *d = opendir(dir); struct dirent *e;
    while (d && (e = readdir(d))) n += e->d_name[0] != '.';
    if (d) closedir(d);
    return n;
}

/* factor 1.5 / 2 / 4 / 6, or 1/factor when downscaling; up_times=0 keeps the old integer up_scale */
double resize_factor(const JobOptions *o)
{
    double f = 4;
    if (o) {
        if (o->up_times == 15 || o->up_times == 20 || o->up_times == 30 || o->up_times == 40 || o->up_times == 60)
            f = o->up_times / 10.0;
        else if (o->up_scale > 0) f = o->up_scale;
        if (o->up_down && f != 0) f = 1.0 / f;
    }
    return f;
}

void resize_out_size(int W, int H, const JobOptions *o, bool video, int *ow, int *oh)
{
    double f = resize_factor(o);
    int w = (int)lround((double)W * f), h = (int)lround((double)H * f);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (video) { w &= ~1; h &= ~1; if (w < 2) w = 2; if (h < 2) h = 2; }
    *ow = w; *oh = h;
}

/* Real-ESRGAN native -s: animevideov3 is 2/3/4, x4plus models are 4 only.
 * Pick the nearest native scale at or above the target; if none (e.g. 6×), use 4 (then lanczos). */
int esr_scale_for(const JobOptions *o)
{
    double t = o && o->up_down ? 0 : resize_factor(o);
    bool anime = o && strstr(o->up_model, "animevideov3");
    if (anime) {
        if (t <= 2.0001) return 2;
        if (t <= 3.0001) return 3;
        return 4;
    }
    return 4;
}

/* ffmpeg high-quality resize: lanczos, optional mild unsharp (up only) */
static void lanczos_size(int w, int h, bool sharpen, char *out, size_t cap)
{
    if (sharpen)
        snprintf(out, cap, "scale=%d:%d:flags=lanczos+accurate_rnd+full_chroma_int+full_chroma_inp,unsharp=5:5:0.5:5:5:0.0", w, h);
    else
        snprintf(out, cap, "scale=%d:%d:flags=lanczos+accurate_rnd+full_chroma_int+full_chroma_inp", w, h);
}

static void dnn_model_path(char *out, size_t cap)
{
    const char *e = getenv("FFSTUDIO_SR_MODEL");
    if (e && *e) { str_copy(out, cap, e); return; }
    const char *x = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (x && *x) snprintf(out, cap, "%s/ffmpeg-studio/models/espcn.pb", x);
    else snprintf(out, cap, "%s/.config/ffmpeg-studio/models/espcn.pb", home ? home : "/tmp");
}

/* video → frames → AI tool → frames → video (original/target rate + original audio).
 * tool(j, in_dir, out_dir, nframes, ctx) runs the AI step; returns true when out_dir is complete. */
typedef bool (*FrameTool)(Job *j, const char *in_dir, const char *out_dir, int nframes, void *ctx, char *rate_out, size_t cap);

static bool frames_pipeline(Job *j, const JobInput *in, const char *out, FrameTool tool, void *ctx, const char *post_vf)
{
    char id[9], tmp[PATH_MAX], fin[PATH_MAX + 8], fout[PATH_MAX + 8], pat[PATH_MAX + 32], rate[48], rate_out[48];
    short_id(id);
    snprintf(tmp, sizeof tmp, "%s/.frames_%s", outputs_dir(), id);
    snprintf(fin, sizeof fin, "%s/in", tmp); snprintf(fout, sizeof fout, "%s/out", tmp);
    ensure_dir(fin); ensure_dir(fout);
    probe_rate(in->path, rate, sizeof rate, in->fps);
    double dur = in->duration > 0 ? in->duration : probe_duration(in->path);
    int est = (int)ceil(dur * rate_value(rate));
    jlog("%sframes: %s at %s fps (≈%d frames) → %s%s", DIM, path_base(in->path), rate, est, tmp, RST);
    if (est > 3000) jlog("\x1b[33mnote: %d frames as PNG need a lot of disk space and time%s", est, RST);

    /* 1. decode at a constant rate (vfr sources are normalised so reassembly stays in sync) */
    snprintf(pat, sizeof pat, "%s/%%08d.png", fin);
    char vf[64]; snprintf(vf, sizeof vf, "fps=%s", rate);
    char *ex[] = { "ffmpeg", "-hide_banner", "-y", "-i", (char *)in->path, "-vf", vf, "-fps_mode", "cfr", pat, nullptr };
    j->cur_duration = dur; j->plo = 0; j->phi = 12;
    bool ok = jexec(j, ex) == 0;
    int n = ok ? count_dir_files(fin) : 0;
    if (ok && n == 0) { jlog("%serror:%s no frames decoded", BAD, RST); ok = false; }

    /* 2. AI step (progress = files written to out/) */
    str_copy(rate_out, sizeof rate_out, rate);
    if (ok && !j->cancel) {
        j->plo = 12; j->phi = 88;
        ok = tool(j, fin, fout, n, ctx, rate_out, sizeof rate_out);
        j->count_dir[0] = 0;
    }
    /* 3. reassemble with the source audio */
    if (ok && !j->cancel) {
        snprintf(pat, sizeof pat, "%s/%%08d.png", fout);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-framerate"); A(&a, rate_out); A(&a, "-i"); A(&a, pat);
        A(&a, "-i"); A(&a, in->path); A(&a, "-map"); A(&a, "0:v:0"); A(&a, "-map"); A(&a, "1:a:0?");
        if (post_vf && post_vf[0]) { A(&a, "-vf"); A(&a, post_vf); }
        A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-crf"); A(&a, "16"); A(&a, "-preset"); A(&a, "slow");
        A(&a, "-pix_fmt"); A(&a, "yuv420p"); A(&a, "-c:a"); A(&a, in->has_audio ? audio_for_mp4(in->acodec) : "aac");
        A(&a, "-shortest"); A(&a, "-movflags"); A(&a, "+faststart"); A(&a, out);
        j->plo = 88; j->phi = 100; j->cur_duration = dur;
        ok = jexec(j, a.v) == 0 && nonempty(out);
        Afree(&a);
    }
    j->plo = 0; j->phi = 100;
    rm_tree(tmp);
    return ok && !j->cancel;
}

/* ------------------------------------------------------------------ upscale (upscale.sh + web) */
static void esrgan_args(Job *j, Args *a, const char *in, const char *out, int tile, bool tta, int scale)
{
    const JobOptions *o = &j->opt;
    A(a, "realesrgan-ncnn-vulkan"); A(a, "-i"); A(a, in); A(a, "-o"); A(a, out);
    A(a, "-n"); A(a, o->up_model); A(a, "-s"); Af(a, "%d", scale > 0 ? scale : esr_scale_for(o));
    if (tile > 0) { A(a, "-t"); Af(a, "%d", tile); }
    if (o->up_gpu >= 0) { A(a, "-g"); Af(a, "%d", o->up_gpu); }
    if (tta) A(a, "-x");
    A(a, "-f"); A(a, "png");
}

/* log which Vulkan device realesrgan picked; software devices (llvmpipe/lavapipe) are very slow */
static void esrgan_device_note(Job *j)
{
    const char *d = strstr(j->tail, "[0 ");
    if (!d) d = strstr(j->tail, "[1 ");
    if (!d) return;
    char dev[128]; size_t k = 0;
    while (d[k] && d[k] != ']' && k < sizeof dev - 2) { dev[k] = d[k]; k++; }
    dev[k++] = ']'; dev[k] = 0;
    static char last[128];
    if (strcmp(last, dev)) { str_copy(last, sizeof last, dev); jlog("%sVulkan device: %s%s", DIM, dev, RST); }
    if (strcasestr(dev, "llvmpipe") || strcasestr(dev, "lavapipe") || strcasestr(dev, "swiftshader"))
        jlog("\x1b[33mrealesrgan is running on a software Vulkan device — it will be very slow. Pick a GPU (-g) or the ffmpeg engine.%s", RST);
}

static bool esrgan(Job *j, const char *in, const char *out, int tile, bool tta)
{
    Args a = { 0 };
    esrgan_args(j, &a, in, out, tile, tta, esr_scale_for(&j->opt));
    unlink(out);
    j->watchdog = j->opt.up_watchdog;
    int rc = jexec(j, a.v);
    j->watchdog = 0;
    Afree(&a);
    esrgan_device_note(j);
    bool vk = j->vk_errors > 0 || strstr(j->tail, "invalid gpu device");
    if (vk) jlog("\x1b[33mVulkan error reported by realesrgan (%d) — output discarded%s", j->vk_errors, RST);
    return rc == 0 && nonempty(out) && !vk && !j->timed_out;
}

static int auto_tile(const JobOptions *o, int w, int h)
{
    (void)w; (void)h;
    if (o->up_tile > 0) return o->up_tile;
    /* realesrgan's own default (-t 0) picks 200–400 px tiles from the VRAM heap; on integrated GPUs (e.g. Radeon
     * Renoir, shared memory) one such tile can run long enough for the kernel to reset the GPU context
     * ("context is lost … hard recovery", vkQueueSubmit failed -4). 64 px tiles keep every dispatch short. */
    return 64;
}

/* Real-ESRGAN / RIFE models (C6c): the ones on disk are used as they are, else they are downloaded once
 * (models.c: pinned URLs, SHA-256 checked, into models_cache_dir()). false = use the ffmpeg fallback. */
static _Thread_local int g_model_fail_job;   /* a failed download is not retried for every input of the job */

static bool esr_models_ready(Job *j)
{
#if FFS_NCNN
    if (getenv("FFS_EXTERNAL_AI")) return true;   /* selftest stand-in program */
    const JobOptions *o = &j->opt;
    char name[96], md[PATH_MAX], err[1024];
    if (strstr(o->up_model, "animevideov3")) snprintf(name, sizeof name, "%s-x%d", o->up_model, esr_scale_for(o));
    else str_copy(name, sizeof name, o->up_model);
    if (ffs_esr_models_dir(name, md, sizeof md)) return true;
    if (g_model_fail_job == j->id) return false;
    int rc = models_fetch_esr(j, err, sizeof err);
    if (rc == 0 && ffs_esr_models_dir(name, md, sizeof md)) return true;
    g_model_fail_job = j->id;
    if (rc == -130) jlog("\x1b[33mmodel download cancelled%s", RST);
    else jlog("%serror:%s %s", BAD, RST, err[0] ? err : "no Real-ESRGAN model for this choice after the download");
    return false;
#else
    (void)j; return true;
#endif
}

static bool rife_model_ready(Job *j, const char *model)
{
#if FFS_NCNN
    if (getenv("FFS_EXTERNAL_AI")) return true;
    char md[PATH_MAX], err[1024];
    if (ffs_rife_model_dir(model, md, sizeof md)) return true;
    if (g_model_fail_job == j->id) return false;
    int rc = models_fetch_rife(j, model, err, sizeof err);
    if (rc == 0 && ffs_rife_model_dir(model, md, sizeof md)) return true;
    g_model_fail_job = j->id;
    if (rc == -130) jlog("\x1b[33mmodel download cancelled%s", RST);
    else jlog("%serror:%s %s", BAD, RST, err[0] ? err : "RIFE model missing after the download");
    return false;
#else
    (void)j; (void)model; return true;
#endif
}

/* run realesrgan into dst (retries: smaller tiles on Vulkan error, 8-bit copy otherwise) */
static bool esrgan_image(Job *j, const JobInput *in, const char *src, const char *dst)
{
    const JobOptions *o = &j->opt;
    int tile = auto_tile(o, in->w, in->h);
    bool ok = esrgan(j, src, dst, tile, o->up_tta);
    if (!ok && !j->cancel && !j->timed_out && j->vk_errors) {
        int t2 = tile > 32 ? tile / 2 : 32;
        jlog("\x1b[33mVulkan/GPU error — retrying once with %d px tiles, no TTA%s", t2, RST);
        ok = esrgan(j, src, dst, t2, false);
    } else if (!ok && !j->cancel && !j->timed_out) {
        char tmp[PATH_MAX], id[9]; short_id(id);
        snprintf(tmp, sizeof tmp, "/tmp/realesrgan_fix_%d_%s.png", (int)getpid(), id);
        jlog("\x1b[33mretrying with an 8-bit truecolor copy (upscale.sh fallback)%s", RST);
        char *conv[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", (char *)src,
                         "-frames:v", "1", "-pix_fmt", "rgb24", tmp, nullptr };
        if (jexec(j, conv) == 0) ok = esrgan(j, tmp, dst, tile, false);
        unlink(tmp);
    }
    if (j->timed_out) jlog("\x1b[33mrealesrgan stalled (no progress for %d s; check Vulkan device / tile size)%s", o->up_watchdog, RST);
    return ok;
}

static bool ffmpeg_resize_image(Job *j, const char *src, const char *dst, int tw, int th, bool sharpen, const char *why)
{
    char sc[192];
    lanczos_size(tw, th, sharpen, sc, sizeof sc);
    jlog("\x1b[33mffmpeg %s (lanczos %dx%d%s)%s", why, tw, th, sharpen ? " + mild unsharp" : "", RST);
    char *ff[] = { "ffmpeg", "-hide_banner", "-y", "-i", (char *)src, "-vf", sc, "-frames:v", "1", (char *)dst, nullptr };
    return jexec(j, ff) == 0 && nonempty(dst);
}

static bool upscale_image(Job *j, const JobInput *in, const char *out)
{
    const JobOptions *o = &j->opt;
    int W = in->w, H = in->h, tw, th;
    if (W <= 0 || H <= 0) probe_dims(in->path, &W, &H);
    resize_out_size(W, H, o, false, &tw, &th);
    bool ok = false;

    if (o->up_down) {
        /* downscale is always ffmpeg (lanczos, no unsharp) */
        return ffmpeg_resize_image(j, in->path, out, tw, th, false, "downscale");
    }

    if (o->up_engine == 0 && app.have_realesrgan && esr_models_ready(j)) {
        int s = esr_scale_for(o);
        int ew = W * s, eh = H * s;
        if (ew == tw && eh == th) {
            ok = esrgan_image(j, in, in->path, out);
        } else {
            char tmp[PATH_MAX], id[9]; short_id(id);
            snprintf(tmp, sizeof tmp, "%s/.esr_%s.png", outputs_dir(), id);
            jlog("%sReal-ESRGAN x%d, then lanczos to %dx%d%s", DIM, s, tw, th, RST);
            ok = esrgan_image(j, in, in->path, tmp);
            if (ok) ok = ffmpeg_resize_image(j, tmp, out, tw, th, false, "exact size");
            unlink(tmp);
        }
    } else if (o->up_engine == 0 && !app.have_realesrgan) {
        jlog("\x1b[33mrealesrgan-ncnn-vulkan not found on PATH%s", RST);
    }
    if (!ok && !j->cancel && o->up_engine == 2 && app.have_dnn) {
        char model[PATH_MAX], vf[PATH_MAX + 128]; dnn_model_path(model, sizeof model);
        snprintf(vf, sizeof vf, "format=yuv420p,dnn_processing=dnn_backend=tensorflow:model=%s:input=x:output=y", model);
        jlog("%sffmpeg DNN super-resolution (%s)%s", DIM, path_base(model), RST);
        char *ff[] = { "ffmpeg", "-hide_banner", "-y", "-i", (char *)in->path, "-vf", vf, "-frames:v", "1", (char *)out, nullptr };
        ok = jexec(j, ff) == 0 && nonempty(out);
    }
    if (!ok && !j->cancel && (o->up_fallback || o->up_engine == 1)) {
        ok = ffmpeg_resize_image(j, in->path, out, tw, th, true, o->up_engine == 1 ? "resize" : "fallback");
    }
    return ok;
}

/* AI step for video upscale: one realesrgan process for the whole frame folder */
static bool esrgan_dir_tool(Job *j, const char *in_dir, const char *out_dir, int n, void *ctx, char *rate_out, size_t cap)
{
    (void)ctx; (void)rate_out; (void)cap;
    const JobOptions *o = &j->opt;
    if (o->up_engine != 0 || !app.have_realesrgan) return false;
    const JobInput *in = &j->inputs[0];
    str_copy(j->count_dir, sizeof j->count_dir, out_dir);
    j->count_total = n; j->count_seen = 0;
    int tile = auto_tile(o, in->w, in->h);
    for (int attempt = 0; attempt < 2; attempt++) {
        Args a = { 0 };
        esrgan_args(j, &a, in_dir, out_dir, tile, attempt ? false : o->up_tta, esr_scale_for(o));
        j->watchdog = o->up_watchdog;
        int rc = jexec(j, a.v);
        j->watchdog = 0;
        Afree(&a);
        esrgan_device_note(j);
        int got = count_dir_files(out_dir);
        if (j->timed_out) { jlog("\x1b[33mrealesrgan stalled after %d/%d frames%s", got, n, RST); return false; }
        if (j->vk_errors) {
            /* frames written after a GPU reset are garbage: discard them, retry once with smaller tiles */
            jlog("\x1b[33mVulkan error reported by realesrgan (%d) — frames discarded%s", j->vk_errors, RST);
            char outs[PATH_MAX]; str_copy(outs, sizeof outs, out_dir);
            rm_tree(outs); ensure_dir(outs);
            if (attempt || j->cancel) return false;
            tile = tile > 32 ? tile / 2 : 32;
            jlog("\x1b[33mretrying once with %d px tiles, no TTA%s", tile, RST);
            j->count_seen = 0;
            continue;
        }
        return rc == 0 && got >= n;
    }
    return false;
}

static bool ffmpeg_resize_video(Job *j, const JobInput *in, const char *out, int tw, int th, bool sharpen)
{
    char sc[192];
    lanczos_size(tw, th, sharpen, sc, sizeof sc);
    jlog("\x1b[33mffmpeg-only video resize (lanczos %dx%d%s)%s", tw, th, sharpen ? " + mild unsharp" : "", RST);
    Args a = { 0 };
    A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vf"); A(&a, sc);
    A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-crf"); A(&a, "16"); A(&a, "-preset"); A(&a, "slow");
    A(&a, "-pix_fmt"); A(&a, "yuv420p");
    if (in->has_audio) { A(&a, "-c:a"); A(&a, audio_for_mp4(in->acodec)); } else A(&a, "-an");
    A(&a, "-movflags"); A(&a, "+faststart"); A(&a, out);
    j->cur_duration = in->duration;
    bool ok = jexec(j, a.v) == 0 && nonempty(out);
    Afree(&a);
    return ok;
}

static void run_upscale(Job *j)
{
    const JobOptions *o = &j->opt;
    double fac = resize_factor(o);
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], id[9], out[PATH_MAX];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        static const char *eng[] = { "realesrgan", "ffmpeg lanczos", "ffmpeg dnn" };
        int W = in->w, H = in->h, tw, th;
        if (W <= 0 || H <= 0) probe_dims(in->path, &W, &H);
        resize_out_size(W, H, o, in->kind == KIND_VIDEO, &tw, &th);
        j->progress = -1;
        bool ok;
        const char *tag = o->up_down ? "downscale" : "upscale";
        if (in->kind == KIND_VIDEO) {
            out_path(j, out, sizeof out, o->up_down ? "downscaled_%s_%s.mp4" : "upscaled_%s_%s.mp4", stem, id);
            jlog("%s$ preset %s-video%s %s(%s, %gx → %dx%d%s)%s", "\x1b[36m", tag, RST, DIM,
                 o->up_down ? "ffmpeg lanczos" : eng[o->up_engine], fac, tw, th, (!o->up_down && o->up_tta) ? ", TTA" : "", RST);
            if (o->up_down) {
                ok = ffmpeg_resize_video(j, in, out, tw, th, false);
            } else {
                char post[192] = "";
                int s = esr_scale_for(o);
                if (W * s != tw || H * s != th) lanczos_size(tw, th, false, post, sizeof post);
                JobInput first = j->inputs[0]; j->inputs[0] = *in;   /* the tool reads inputs[0] */
                ok = o->up_engine == 0 && app.have_realesrgan && esr_models_ready(j)
                     && frames_pipeline(j, in, out, esrgan_dir_tool, nullptr, post[0] ? post : nullptr);
                j->inputs[0] = first;
                if (!ok && !j->cancel && (o->up_fallback || o->up_engine != 0))
                    ok = ffmpeg_resize_video(j, in, out, tw, th, true);
            }
        } else {
            out_path(j, out, sizeof out, o->up_down ? "downscaled_%s_%s.png" : "upscaled_%s_%s.png", stem, id);
            jlog("%s$ preset %s%s %s(%s, %gx → %dx%d%s)%s", "\x1b[36m", tag, RST, DIM,
                 o->up_down ? "ffmpeg lanczos" : eng[o->up_engine], fac, tw, th, (!o->up_down && o->up_tta) ? ", TTA" : "", RST);
            ok = upscale_image(j, in, out);
        }
        if (!ok && !j->cancel) unlink(out);
        exit_line(ok ? 0 : j->cancel ? 130 : 1);
        if (ok) { jlog("%s→ output:%s %s", OK, RST, path_base(out)); job_output(j, out); }
    }
}

/* ------------------------------------------------------------------ make video (img2vid.sh + slideshow) */
typedef struct { char path[PATH_MAX]; float x; } Img;

static int cmp_img_x(const void *a, const void *b) { float d = ((const Img *)a)->x - ((const Img *)b)->x; return (d > 0) - (d < 0); }
static int cmp_img_name(const void *a, const void *b) { return natural_cmp(path_base(((const Img *)a)->path), path_base(((const Img *)b)->path)); }

static void run_make_video(Job *j)
{
    const JobOptions *o = &j->opt;
    int n = 0, cap = 64;
    Img *imgs = malloc(sizeof(Img) * (size_t)cap);
    if (o->mv_folder[0]) {
        DIR *d = opendir(o->mv_folder);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            MediaKind k;
            if (e->d_name[0] == '.' || !media_kind_for_path(e->d_name, &k) || k != KIND_IMAGE) continue;
            if (n == cap) { cap *= 2; imgs = realloc(imgs, sizeof(Img) * (size_t)cap); }
            snprintf(imgs[n].path, sizeof imgs[n].path, "%s/%s", o->mv_folder, e->d_name);
            imgs[n++].x = 0;
        }
        if (d) closedir(d);
        qsort(imgs, (size_t)n, sizeof(Img), cmp_img_name);
    } else {
        for (int i = 0; i < j->n_inputs; i++) {
            if (j->inputs[i].kind != KIND_IMAGE) continue;
            if (n == cap) { cap *= 2; imgs = realloc(imgs, sizeof(Img) * (size_t)cap); }
            str_copy(imgs[n].path, sizeof imgs[n].path, j->inputs[i].path);
            imgs[n++].x = j->inputs[i].x;
        }
        if (o->mv_order != 2) qsort(imgs, (size_t)n, sizeof(Img), o->mv_order ? cmp_img_name : cmp_img_x);
        else jlog("%sorder: wired sequence (%d images)%s", DIM, n, RST);
    }
    if (n < 1) { jlog("%serror:%s no images to make a video from", BAD, RST); free(imgs); exit_line(1); return; }

    double fps = o->mv_slideshow ? 30 : (o->mv_fps > 0 ? o->mv_fps : 30);
    double dur = o->mv_slideshow ? (o->mv_seconds > 0 ? o->mv_seconds : 2) : 1.0 / fps;
    if (o->mv_slideshow) jlog("%s$ preset make-video%s %s(slideshow, %g s per image, %d images)%s", "\x1b[36m", RST, DIM, dur, n, RST);
    else {
        jlog("%s$ preset img2vid%s %s(%g fps, %d images)%s", "\x1b[36m", RST, DIM, fps, n, RST);
        jlog("Calculated duration: %.6f seconds per frame", dur);
    }

    /* target size: every frame must share one even resolution */
    int W = 0, H = 0;
    for (int i = 0; i < n && !j->cancel; i++) {
        int w = 0, h = 0;
        bool known = false;
        for (int k = 0; k < j->n_inputs; k++)
            if (strcmp(j->inputs[k].path, imgs[i].path) == 0 && j->inputs[k].w > 0) { w = j->inputs[k].w; h = j->inputs[k].h; known = true; break; }
        if (!known && (i == 0 || o->mv_fit == 1) && n <= 400) probe_dims(imgs[i].path, &w, &h);
        if (i == 0 && o->mv_fit != 1) { W = w; H = h; break; }
        if ((long)w * h > (long)W * H) { W = w; H = h; }
    }
    if (o->mv_fit == 2 && W > 0) { H = (int)lround((double)H * 1280 / W); W = 1280; }
    if (W <= 0 || H <= 0) { W = 1280; H = 720; }
    W &= ~1; H &= ~1;

    /* the concat demuxer needs one codec: normalise mixed formats to PNG first */
    char tmpdir[PATH_MAX] = "";
    const char *e0 = path_ext(imgs[0].path);
    bool mixed = false;
    for (int i = 1; i < n; i++) {
        const char *e = path_ext(imgs[i].path);
        bool jpg0 = !strcasecmp(e0, ".jpg") || !strcasecmp(e0, ".jpeg"), jpg = !strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg");
        if (strcasecmp(e, e0) && !(jpg0 && jpg)) { mixed = true; break; }
    }
    char id[9]; short_id(id);
    if (mixed) {
        snprintf(tmpdir, sizeof tmpdir, "%s/.img2vid_%s", outputs_dir(), id);
        ensure_dir(tmpdir);
        jlog("\x1b[33mmixed image formats — converting to PNG first%s", RST);
        for (int i = 0; i < n && !j->cancel; i++) {
            if (!strcasecmp(path_ext(imgs[i].path), ".png")) continue;
            char dst[PATH_MAX]; snprintf(dst, sizeof dst, "%s/%06d.png", tmpdir, i);
            char *c[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", imgs[i].path, "-frames:v", "1", dst, nullptr };
            if (jexec(j, c) == 0) str_copy(imgs[i].path, sizeof imgs[i].path, dst);
        }
    }

    char list[PATH_MAX];
    out_path(j, list, sizeof list, "list_%s.txt", id);
    FILE *f = fopen(list, "w");
    if (!f) { jlog("%serror:%s cannot write %s", BAD, RST, list); free(imgs); exit_line(1); return; }
    char esc[PATH_MAX * 2];
    for (int i = 0; i < n; i++) {
        concat_escape(imgs[i].path, esc, sizeof esc);
        fprintf(f, "file '%s'\nduration %.6f\n", esc, dur);
    }
    concat_escape(imgs[n - 1].path, esc, sizeof esc);   /* concat rule: repeat the last file */
    fprintf(f, "file '%s'\n", esc);
    fclose(f);

    Str vf = { 0 };
    S(&vf, "scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black,setsar=1,fps=%g",
      W, H, W, H, fps);
    char interp[512] = "";
    if (o->mv_interp && o->mv_interp_fps > fps) {
        job_interp_filter(o, o->mv_interp_fps, interp, sizeof interp, o->mv_interp_profile, false);
        S(&vf, ",%s", interp);
    }
    S(&vf, ",format=yuv420p");

    char out[PATH_MAX];
    if (o->mv_slideshow) out_path(j, out, sizeof out, "slideshow_%s.mp4", id);
    else if (interp[0]) out_path(j, out, sizeof out, "video_%gfps_interp%dfps_%s.mp4", fps, o->mv_interp_fps, id);
    else out_path(j, out, sizeof out, "video_%gfps_%s.mp4", fps, id);

    Args a = { 0 };
    A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-f"); A(&a, "concat"); A(&a, "-safe"); A(&a, "0");
    A(&a, "-i"); A(&a, list); A(&a, "-vf"); A(&a, vf.s);
    A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-preset"); A(&a, o->mv_preset); A(&a, "-crf"); Af(&a, "%d", o->mv_crf);
    A(&a, "-pix_fmt"); A(&a, "yuv420p"); A(&a, "-movflags"); A(&a, "+faststart"); A(&a, out);
    j->cur_duration = n * dur;
    int rc = jexec(j, a.v);
    Afree(&a); free(vf.s);
    exit_line(rc);
    if (rc == 0 && nonempty(out)) {
        unlink(list);
        jlog("%sVideo created successfully:%s %s (%g fps)", OK, RST, path_base(out), interp[0] ? o->mv_interp_fps : fps);
        jlog("Approximate number of frames: %d", n);
        jlog("Expected duration ≈ %.2f seconds", n * dur);
        job_output(j, out);
    } else if (rc != 130) {
        jlog("FFmpeg error. Check the log above.");
    }
    if (tmpdir[0]) {
        DIR *d = opendir(tmpdir); struct dirent *e;
        while (d && (e = readdir(d))) if (e->d_name[0] != '.') { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", tmpdir, e->d_name); unlink(p); }
        if (d) closedir(d);
        rmdir(tmpdir);
    }
    free(imgs);
}

/* ------------------------------------------------------------------ extract frames (vid2img.sh + web) */
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void extract_progress(void *ud, double t)
{
    Job *j = ud;
    if (j->cur_duration > 0) job_set_progress(j, (float)fmin(99, j->plo + (j->phi - j->plo) * fmin(1.0, t / j->cur_duration)));
}

static void run_extract(Job *j)
{
    const JobOptions *o = &j->opt;
    static const char *mode_name[3] = { "all frames", "unique frames", "fps" };
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], id[9], dir[PATH_MAX], pat[PATH_MAX + 32];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, dir, sizeof dir, "frames_%s_%s", stem, id);
        ensure_dir(dir);
        const char *ext = o->ex_format == 1 ? "jpg" : "png";
        snprintf(pat, sizeof pat, "%s/%%06d.%s", dir, ext);
        int limit = o->ex_mode == 0 ? 2000 : o->ex_mode == 1 ? 500 : 100;
        char label[64];
        if (o->ex_mode == 2) snprintf(label, sizeof label, "fps=%g", o->ex_fps);
        else str_copy(label, sizeof label, mode_name[o->ex_mode]);
        jlog("%s$ preset extract-frames%s %s(%s; canvas max %d)%s", "\x1b[36m", RST, DIM, label, limit, RST);

        int rc;
        j->cur_duration = in->duration;
        if (o->ex_mode == 1) {   /* vid2img.sh unique frames: mpdecimate's rule, run in-process (that filter is GPL-only) */
            char err[256] = "";
            int n = av_extract_unique(in->path, pat, o->ex_format == 1, &j->cancel, extract_progress, j, err, sizeof err);
            if (n >= 0) jlog("%d unique frame(s) kept (near-duplicates dropped, in-process)", n);
            else if (!j->cancel) jlog("%s%s%s", BAD, err, RST);
            rc = n >= 0 ? 0 : j->cancel ? 130 : 1;
        } else {
            Args a = { 0 };
            A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path);
            if (o->ex_mode == 0) { A(&a, "-fps_mode"); A(&a, "passthrough"); }
            else { A(&a, "-vf"); Af(&a, "fps=%g", o->ex_fps); }
            if (o->ex_format == 1) { A(&a, "-q:v"); A(&a, "2"); }
            A(&a, pat);
            rc = jexec(j, a.v);
            Afree(&a);
        }
        exit_line(rc);
        if (rc != 0) continue;

        DIR *d = opendir(dir); struct dirent *e;
        int cnt = 0, cap = 256; char **names = malloc(sizeof(char *) * (size_t)cap);
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            if (cnt == cap) { cap *= 2; names = realloc(names, sizeof(char *) * (size_t)cap); }
            names[cnt++] = strdup(e->d_name);
        }
        if (d) closedir(d);
        qsort(names, (size_t)cnt, sizeof(char *), cmp_str);
        int shown = o->ex_canvas ? (cnt < limit ? cnt : limit) : 0;
        for (int k = 0; k < shown; k++) {
            char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, names[k]);
            job_output(j, p);
        }
        for (int k = 0; k < cnt; k++) free(names[k]);
        free(names);
        if (cnt > shown)
            jlog("%swrote %d frames to disk (%s); showing first %d on canvas (rest in %s)%s", DIM, cnt, label, shown, dir, RST);
        else jlog("%sextracted %d frame(s) (%s) → %s%s", DIM, cnt, label, dir, RST);
    }
}

/* ------------------------------------------------------------------ interpolate (interpolate.sh) */

/* RIFE (rife-ncnn-vulkan) on a frame folder; v4 models take any target frame count */
typedef struct { int tfps; } RifeCtx;

static bool rife_tool(Job *j, const char *in_dir, const char *out_dir, int n, void *ctx, char *rate_out, size_t cap)
{
    const JobOptions *o = &j->opt;
    RifeCtx *c = ctx;
    double src = rate_value(rate_out);
    bool v4 = strstr(o->in_rife_model, "v4") != nullptr;
    int target;
    if (v4) {
        if (c->tfps <= src) { jlog("%serror:%s target %d fps is not above the source %.3g fps", BAD, RST, c->tfps, src); return false; }
        target = (int)lround(n * c->tfps / src);
        snprintf(rate_out, cap, "%d", c->tfps);
    } else {
        target = n * 2;
        snprintf(rate_out, cap, "%.6g", src * 2);
        jlog("\x1b[33m%s only doubles the frame rate (→ %s fps); v4 models reach any target%s", o->in_rife_model, rate_out, RST);
    }
    char model[PATH_MAX];
    snprintf(model, sizeof model, "%s/%s", app.rife_dir, o->in_rife_model);
    if (!app.rife_dir[0] || !file_exists(model)) str_copy(model, sizeof model, o->in_rife_model);
    str_copy(j->count_dir, sizeof j->count_dir, out_dir);
    j->count_total = target; j->count_seen = 0;
    Args a = { 0 };
    A(&a, "rife-ncnn-vulkan"); A(&a, "-i"); A(&a, in_dir); A(&a, "-o"); A(&a, out_dir);
    A(&a, "-n"); Af(&a, "%d", target); A(&a, "-m"); A(&a, model); A(&a, "-f"); A(&a, "%08d.png");
    if (o->up_gpu >= 0) { A(&a, "-g"); Af(&a, "%d", o->up_gpu); }
    j->watchdog = o->up_watchdog;
    int rc = jexec(j, a.v);
    j->watchdog = 0;
    Afree(&a);
    int got = count_dir_files(out_dir);
    if (j->timed_out) jlog("\x1b[33mrife stalled after %d/%d frames%s", got, target, RST);
    if (j->vk_errors) jlog("\x1b[33mVulkan error reported by rife (%d) — frames discarded%s", j->vk_errors, RST);
    return rc == 0 && !j->timed_out && !j->vk_errors && got >= target - 1;
}

static void run_interpolate(Job *j)
{
    const JobOptions *o = &j->opt;
    char filter[512];
    job_interp_filter(o, o->in_fps, filter, sizeof filter, o->in_profile, true);
    char dir[PATH_MAX];
    str_copy(dir, sizeof dir, outputs_dir());   /* next to the other outputs: <name>-interp-<fps>fps.mp4 */
    ensure_dir(dir);
    jlog("\x1b[36m$ preset interpolate%s", RST);
    jlog("\x1b[33mTarget FPS:%s %d", RST, o->in_fps);
    jlog("\x1b[33mProfile:%s %s", RST, PROFILE_NAMES[o->in_profile]);
    jlog("  • %s", filter);
    jlog("  • encoder: CRF %d + preset %s", o->in_crf, o->in_preset);
    jlog("\x1b[33mOutput folder:%s %s/", RST, dir);
    jlog("\x1b[33mFiles to process:%s %d", RST, j->n_inputs);
    int done = 0;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], out[PATH_MAX];
        path_stem(in->path, stem, sizeof stem);
        bool rife = o->in_engine == 1;
        snprintf(out, sizeof out, "%s/%s-%s-%dfps.mp4", dir, stem, rife ? "rife" : "interp", o->in_fps);
        if (file_exists(out) && !o->in_overwrite) {
            jlog("\x1b[33mSkipping (exists):%s %s", RST, out);
            job_output(j, out);
            continue;
        }
        jlog("%s→ %s%s", OK, in->path, RST);
        jlog("  → %s", out);
        bool rife_ok = rife && app.have_rife && rife_model_ready(j, o->in_rife_model);
        if (j->cancel) break;
        if (rife_ok) {
            jlog("%sRIFE (%s) via rife-ncnn-vulkan%s", DIM, o->in_rife_model, RST);
            RifeCtx rc = { o->in_fps };
            if (frames_pipeline(j, in, out, rife_tool, &rc, nullptr)) {
                jlog("%s✓ Done:%s %s", OK, RST, out); job_output(j, out); done++; continue;
            }
            if (j->cancel) break;
            jlog("\x1b[33mRIFE failed — falling back to ffmpeg minterpolate%s", RST);
            snprintf(out, sizeof out, "%s/%s-interp-%dfps.mp4", dir, stem, o->in_fps);
        } else if (rife) {
            jlog("\x1b[33m%s — using ffmpeg minterpolate%s", app.have_rife ? "RIFE model unavailable" : "rife-ncnn-vulkan not found", RST);
            snprintf(out, sizeof out, "%s/%s-interp-%dfps.mp4", dir, stem, o->in_fps);
        }
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vf"); A(&a, filter);
        A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-crf"); Af(&a, "%d", o->in_crf); A(&a, "-preset"); A(&a, o->in_preset);
        if (!in->has_audio || !o->in_copy_audio) A(&a, "-an");
        else { A(&a, "-c:a"); A(&a, audio_for_mp4(in->acodec)); }
        A(&a, "-pix_fmt"); A(&a, "yuv420p"); A(&a, "-threads"); A(&a, "0"); A(&a, out);
        j->cur_duration = in->duration;
        j->progress = -1;
        int rc = jexec(j, a.v);
        Afree(&a);
        if (rc == 0 && nonempty(out)) {
            time_t t = time(nullptr); char hms[16]; strftime(hms, sizeof hms, "%H:%M:%S", localtime(&t));
            jlog("%s✓ Done:%s %s  %s", OK, RST, out, hms);
            job_output(j, out);
            done++;
        } else {
            jlog("%s✗ Failed:%s check FFmpeg output above", BAD, RST);
            unlink(out);   /* clean partial file */
        }
    }
    jlog("%sFinished processing %d file(s).%s", OK, done, RST);
}

/* ------------------------------------------------------------------ join (jv) */
static int cmp_in_x(const void *a, const void *b) { float d = ((const JobInput *)a)->x - ((const JobInput *)b)->x; return (d > 0) - (d < 0); }
static int cmp_in_name(const void *a, const void *b) { return natural_cmp(path_base(((const JobInput *)a)->path), path_base(((const JobInput *)b)->path)); }

static bool xfade_name_ok(const char *s)
{
    if (!s || !*s || !strcmp(s, "none")) return false;
    for (const char *p = s; *p; p++) if (*p < 'a' || *p > 'z') return false;
    return true;
}

static void run_join(Job *j)
{
    const JobOptions *o = &j->opt;
    int n = j->n_inputs;
    if (n < 2) { jlog("%serror:%s select at least 2 videos to join", BAD, RST); exit_line(1); return; }
    if (o->jn_order != 2) qsort(j->inputs, (size_t)n, sizeof(JobInput), o->jn_order ? cmp_in_name : cmp_in_x);   /* 2: wired, already in order */
    for (int i = 0; i < n; i++) if (!(j->inputs[i].duration > 0)) j->inputs[i].duration = probe_duration(j->inputs[i].path);

    jlog("\x1b[36m$ preset join%s %s(%d videos, in this order:)%s", RST, DIM, n, RST);
    for (int i = 0; i < n; i++) jlog("  %s", path_base(j->inputs[i].path));
    int loops = o->jn_loop < 1 ? 1 : o->jn_loop > 20 ? 20 : o->jn_loop;   /* loop: the same sequence again, N times in total */
    if (loops > 1) {
        j->inputs = realloc(j->inputs, sizeof(JobInput) * (size_t)(n * loops));
        j->cap_inputs = n * loops;
        for (int r = 1; r < loops; r++) memcpy(&j->inputs[r * n], j->inputs, sizeof(JobInput) * (size_t)n);
        n *= loops; j->n_inputs = n;
        jlog("  %s(the sequence plays %d× in total)%s", DIM, loops, RST);
    }
    if (j->inputs[0].kind == KIND_AUDIO) {   /* audio nodes: concat the audio streams, in this order */
        char name[160];
        str_copy(name, sizeof name, o->jn_name[0] && strcmp(o->jn_name, "output.mp4") ? o->jn_name : "joined_audio.m4a");
        char *dot = strrchr(name, '.');
        if (!dot) strncat(name, ".m4a", sizeof name - strlen(name) - 1);
        else if (!strcasecmp(dot, ".mp4")) str_copy(dot, sizeof name - (size_t)(dot - name), ".m4a");
        char out[PATH_MAX];
        out_path(j, out, sizeof out, "%s", name);
        unique_path(out, sizeof out);
        double total = 0;
        for (int i = 0; i < n; i++) total += j->inputs[i].duration;
        j->cur_duration = total;
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y");
        for (int i = 0; i < n; i++) { A(&a, "-i"); A(&a, j->inputs[i].path); }
        Str fc = { 0 };
        for (int i = 0; i < n; i++) S(&fc, "[%d:a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a%d];", i, i);
        for (int i = 0; i < n; i++) S(&fc, "[a%d]", i);
        S(&fc, "concat=n=%d:v=0:a=1[a]", n);
        A(&a, "-filter_complex"); A(&a, fc.s); free(fc.s);
        A(&a, "-map"); A(&a, "[a]"); A(&a, "-c:a"); A(&a, "aac"); A(&a, "-b:a"); Af(&a, "%dk", o->jn_abitrate > 0 ? o->jn_abitrate : 192);
        A(&a, out);
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) { jlog("%s→ %s created%s", OK, path_base(out), RST); job_output(j, out); }
        return;
    }

    bool xfade = xfade_name_ok(o->xf_name);
    if (o->xf_name[0] && !xfade) jlog("\x1b[33mignoring invalid transition name — joining with a hard cut%s", RST);

    /* compatibility check for stream copy */
    bool compat = true, any_audio = false, all_audio = true;
    for (int i = 0; i < n; i++) {
        const JobInput *a = &j->inputs[0], *b = &j->inputs[i];
        any_audio |= b->has_audio; all_audio &= b->has_audio;
        if (strcmp(a->vcodec, b->vcodec) || a->w != b->w || a->h != b->h || fabs(a->fps - b->fps) > 0.01 ||
            a->has_audio != b->has_audio || strcmp(a->acodec, b->acodec)) compat = false;
    }
    int mode = o->jn_mode;   /* 0 re-encode (jv), 1 stream copy, 2 auto */
    if (xfade) mode = 0;     /* xfade is a filter graph; stream copy cannot do it */
    if (mode == 2) mode = compat ? 1 : 0;
    if (mode == 1 && !compat) {
        jlog("\x1b[33mvideos differ in codec/resolution/fps/audio — stream copy would break; re-encoding instead%s", RST);
        mode = 0;
    }

    char name[160];
    str_copy(name, sizeof name, o->jn_name[0] ? o->jn_name : "output.mp4");
    if (!strchr(name, '.')) strncat(name, ".mp4", sizeof name - strlen(name) - 1);
    char out[PATH_MAX];
    out_path(j, out, sizeof out, "%s", name);
    unique_path(out, sizeof out);

    double total = 0;
    for (int i = 0; i < n; i++) total += j->inputs[i].duration;
    j->cur_duration = total;
    Args a = { 0 };
    char list[PATH_MAX] = "";
    A(&a, "ffmpeg");
    if (o->jn_quiet) { A(&a, "-hide_banner"); A(&a, "-loglevel"); A(&a, "error"); A(&a, "-nostats"); }
    else A(&a, "-hide_banner");
    A(&a, "-y");
    if (mode == 1) {
        char id[9]; short_id(id);
        out_path(j, list, sizeof list, "join_%s.txt", id);
        FILE *f = fopen(list, "w");
        char esc[PATH_MAX * 2];
        for (int i = 0; f && i < n; i++) { concat_escape(j->inputs[i].path, esc, sizeof esc); fprintf(f, "file '%s'\n", esc); }
        if (f) fclose(f);
        A(&a, "-f"); A(&a, "concat"); A(&a, "-safe"); A(&a, "0"); A(&a, "-i"); A(&a, list); A(&a, "-c"); A(&a, "copy");
        A(&a, "-movflags"); A(&a, "+faststart");
    } else {
        int W = j->inputs[0].w, H = j->inputs[0].h; double F = j->inputs[0].fps;
        for (int i = 1; i < n; i++) {
            if (o->jn_res == 1 && (long)j->inputs[i].w * j->inputs[i].h > (long)W * H) { W = j->inputs[i].w; H = j->inputs[i].h; }
            if (o->jn_fps_mode == 1 && j->inputs[i].fps > F) F = j->inputs[i].fps;
        }
        if (W <= 0 || H <= 0) { W = 1280; H = 720; }
        if (!(F > 0)) F = 30;
        W &= ~1; H &= ~1;
        bool same = true;
        for (int i = 0; i < n; i++)
            if (j->inputs[i].w != j->inputs[0].w || j->inputs[i].h != j->inputs[0].h || fabs(j->inputs[i].fps - j->inputs[0].fps) > 0.01) same = false;
        if (!same) jlog("\x1b[33mresolution/fps mismatch — normalising every clip to %dx%d @ %g fps (letterboxed)%s", W, H, F, RST);
        if (any_audio && !all_audio) jlog("\x1b[33msome clips have no audio — inserting silence so concat stays in sync%s", RST);

        for (int i = 0; i < n; i++) { A(&a, "-i"); A(&a, j->inputs[i].path); }
        Str fc = { 0 };
        for (int i = 0; i < n; i++) {
            S(&fc, "[%d:v]scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:(ow-iw)/2:(oh-ih)/2,setsar=1,fps=%g,format=yuv420p[v%d];",
              i, W, H, W, H, F, i);
            if (any_audio && j->inputs[i].has_audio)
                S(&fc, "[%d:a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a%d];", i, i);
            else if (any_audio)   /* silence generated inside the filter graph (no lavfi input device needed) */
                S(&fc, "anullsrc=r=48000:cl=stereo:d=%.3f,aformat=sample_fmts=fltp:channel_layouts=stereo[a%d];",
                  j->inputs[i].duration > 0 ? j->inputs[i].duration : 1, i);
        }
        double xd = o->fd_dur > 0 ? o->fd_dur : 1;
        if (xfade) {
            double mind = 1e9;
            for (int i = 0; i < n; i++) if (j->inputs[i].duration > 0 && j->inputs[i].duration < mind) mind = j->inputs[i].duration;
            if (mind < 1e9 && xd >= mind) {
                xd = mind - (F > 0 ? 1.0 / F : 0.04);
                if (xd < 0.04) xd = mind * 0.5;
                if (xd <= 0 || xd >= mind) { xfade = false; jlog("\x1b[33mclips are shorter than the transition — joining with a hard cut%s", RST); }
                else jlog("\x1b[33mtransition shortened to %.3f s so it fits the shortest clip (%.3f s)%s", xd, mind, RST);
            }
        }
        if (xfade) {
            jlog("  %s(xfade %s, %.3f s between clips)%s", DIM, o->xf_name, xd, RST);
            double acc = 0;
            for (int i = 1; i < n; i++) {
                acc += j->inputs[i - 1].duration;
                double off = acc - xd * i; if (off < 0) off = 0;
                char vprev[16], vout[16];
                if (i == 1) snprintf(vprev, sizeof vprev, "v0"); else snprintf(vprev, sizeof vprev, "xv%d", i - 1);
                if (i == n - 1) snprintf(vout, sizeof vout, "v"); else snprintf(vout, sizeof vout, "xv%d", i);
                S(&fc, "[%s][v%d]xfade=transition=%s:duration=%g:offset=%g[%s];", vprev, i, o->xf_name, xd, off, vout);
            }
            if (any_audio) {
                for (int i = 1; i < n; i++) {
                    char aprev[16], aout[16];
                    if (i == 1) snprintf(aprev, sizeof aprev, "a0"); else snprintf(aprev, sizeof aprev, "xa%d", i - 1);
                    if (i == n - 1) snprintf(aout, sizeof aout, "a"); else snprintf(aout, sizeof aout, "xa%d", i);
                    S(&fc, "[%s][a%d]acrossfade=d=%g[%s]%s", aprev, i, xd, aout, i == n - 1 ? "" : ";");
                }
            }
            j->cur_duration = total - xd * (n - 1);
            if (j->cur_duration < 0) j->cur_duration = 0;
        } else {
            for (int i = 0; i < n; i++) S(&fc, any_audio ? "[v%d][a%d]" : "[v%d]", i, i);
            S(&fc, "concat=n=%d:v=1:a=%d[v]%s", n, any_audio ? 1 : 0, any_audio ? "[a]" : "");
        }
        A(&a, "-filter_complex"); A(&a, fc.s);
        free(fc.s);
        A(&a, "-map"); A(&a, "[v]");
        if (any_audio) { A(&a, "-map"); A(&a, "[a]"); }
        A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-preset"); A(&a, o->jn_preset); A(&a, "-crf"); Af(&a, "%d", o->jn_crf);
        if (any_audio) { A(&a, "-c:a"); A(&a, "aac"); A(&a, "-b:a"); Af(&a, "%dk", o->jn_abitrate); }
        A(&a, "-movflags"); A(&a, "+faststart");
    }
    A(&a, out);
    int rc = jexec(j, a.v);
    Afree(&a);
    if (list[0]) unlink(list);
    exit_line(rc);
    if (rc == 0 && nonempty(out)) { jlog("%s→ %s created%s", OK, path_base(out), RST); job_output(j, out); }
}

/* ------------------------------------------------------------------ audio: extract / cut / volume / add to a video */
static void audio_args_out(Args *a, const char *out) { A(a, "-c:a"); A(a, "aac"); A(a, "-b:a"); A(a, "192k"); A(a, out); }

static void run_extract_audio(Job *j)
{
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        jlog("\x1b[36m$ preset extract-audio%s %s", RST, path_base(in->path));
        if (!in->has_audio) { jlog("%serror:%s \"%s\" has no audio track", BAD, RST, path_base(in->path)); exit_line(1); continue; }
        char stem[256], id[9], out[PATH_MAX];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "audio_%s_%s.m4a", stem, id);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vn"); A(&a, "-map"); A(&a, "0:a:0");
        if (!strcmp(in->acodec, "aac")) { A(&a, "-c:a"); A(&a, "copy"); A(&a, out); }   /* already AAC: copy, no quality loss */
        else audio_args_out(&a, out);
        j->cur_duration = in->duration;
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

static void run_audio_cut(Job *j)
{
    const JobOptions *o = &j->opt;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        double s = o->au_start > 0 ? o->au_start : 0, e = o->au_end;
        char to[32]; if (e > s) snprintf(to, sizeof to, "%.3f s", e); else str_copy(to, sizeof to, "end");
        jlog("\x1b[36m$ preset audio-cut%s %s(%.3f s → %s)%s", RST, DIM, s, to, RST);
        char stem[256], id[9], out[PATH_MAX];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "cut_%s_%s.m4a", stem, id);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vn");
        A(&a, "-ss"); Af(&a, "%.3f", s);
        if (e > s) { A(&a, "-to"); Af(&a, "%.3f", e); }
        audio_args_out(&a, out);
        j->cur_duration = (e > s ? e : in->duration) - s;
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

static void run_volume(Job *j)
{
    const JobOptions *o = &j->opt;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        jlog("\x1b[36m$ preset volume%s %s(%+g dB)%s", RST, DIM, o->au_db, RST);
        char stem[256], id[9], out[PATH_MAX], af[48];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "vol%+gdB_%s_%s.m4a", o->au_db, stem, id);
        snprintf(af, sizeof af, "volume=%gdB", o->au_db);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vn"); A(&a, "-af"); A(&a, af);
        audio_args_out(&a, out);
        j->cur_duration = in->duration;
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

/* ------------------------------------------------------------------ trimmer edits (audio + video): trim / cut / paste
 * Pieces of the node's file (and the copied clip) are put back together with trim + concat; a video clip pasted in
 * is fitted to the target's size and frame rate like Join does. Always a new file: the node then points at it. */
static void run_edit(Job *j)
{
    const JobOptions *o = &j->opt;
    if (j->n_inputs < 1) return;
    const JobInput *in = &j->inputs[0];
    bool video = in->kind == KIND_VIDEO;
    double dur = in->duration, a = o->ed_a, b = o->ed_b, at = o->ed_at;
    if (a < 0) a = 0;
    if (b > dur) b = dur;
    if (at < 0) at = 0;
    if (at > dur) at = dur;
    struct { int src; double s, e; } seg[3]; int ns = 0;
    const char *what = o->ed_op == 0 ? "trim" : o->ed_op == 1 ? "cut" : "paste";
    if (o->ed_op == 0) seg[ns++] = (typeof(seg[0])){ 0, a, b };
    else if (o->ed_op == 1) {
        if (a > 0.01) seg[ns++] = (typeof(seg[0])){ 0, 0, a };
        if (b < dur - 0.01) seg[ns++] = (typeof(seg[0])){ 0, b, dur };
    } else {
        if (at > 0.01) seg[ns++] = (typeof(seg[0])){ 0, 0, at };
        seg[ns++] = (typeof(seg[0])){ 1, o->ed_clip_a, o->ed_clip_b };
        if (at < dur - 0.01) seg[ns++] = (typeof(seg[0])){ 0, at, dur };
    }
    if (o->ed_op == 2) jlog("\x1b[36m$ preset %s%s %s%.2f s of %s at %.2f s%s", what, RST, DIM, o->ed_clip_b - o->ed_clip_a, path_base(o->ed_clip), at, RST);
    else jlog("\x1b[36m$ preset %s%s %s(%.2f s → %.2f s)%s", what, RST, DIM, a, b, RST);
    if (!ns) { jlog("%serror:%s nothing would be left", BAD, RST); exit_line(1); return; }

    char stem[256], id[9], out[PATH_MAX];
    path_stem(in->path, stem, sizeof stem); short_id(id);
    char *base = stem;   /* edit_<name>_<id> → <name>: repeated edits don't stack prefixes */
    size_t sl = strlen(stem);
    if (!strncmp(stem, "edit_", 5) && sl > 14 && stem[sl - 9] == '_') { stem[sl - 9] = 0; base = stem + 5; }
    out_path(j, out, sizeof out, video ? "edit_%s_%s.mp4" : "edit_%s_%s.m4a", base, id);

    bool src_audio[2] = { video ? in->has_audio : true, video ? o->ed_clip_audio : true };
    bool any_audio = false;
    for (int i = 0; i < ns; i++) any_audio |= src_audio[seg[i].src];
    int W = in->w & ~1, H = in->h & ~1; double F = in->fps > 0 ? in->fps : 30;
    if (W < 2) W = 2;
    if (H < 2) H = 2;

    Args av = { 0 };
    A(&av, "ffmpeg"); A(&av, "-hide_banner"); A(&av, "-y"); A(&av, "-i"); A(&av, in->path);
    if (o->ed_op == 2) { A(&av, "-i"); A(&av, o->ed_clip); }
    Str fc = { 0 };
    double total = 0;
    for (int i = 0; i < ns; i++) {
        double s = seg[i].s, e = seg[i].e; int k = seg[i].src;
        total += e - s;
        if (video)
            S(&fc, "[%d:v]trim=start=%.4f:end=%.4f,setpts=PTS-STARTPTS,scale=%d:%d:force_original_aspect_ratio=decrease,"
                   "pad=%d:%d:(ow-iw)/2:(oh-ih)/2,setsar=1,fps=%g,format=yuv420p[v%d];", k, s, e, W, H, W, H, F, i);
        if (!any_audio) continue;
        if (src_audio[k]) S(&fc, "[%d:a]atrim=start=%.4f:end=%.4f,asetpts=PTS-STARTPTS,aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a%d];", k, s, e, i);
        else S(&fc, "anullsrc=r=48000:cl=stereo,atrim=duration=%.4f,aformat=sample_fmts=fltp:channel_layouts=stereo[a%d];", e - s, i);
    }
    for (int i = 0; i < ns; i++) {
        if (video) S(&fc, "[v%d]", i);
        if (any_audio) S(&fc, "[a%d]", i);
    }
    S(&fc, "concat=n=%d:v=%d:a=%d", ns, video ? 1 : 0, any_audio ? 1 : 0);
    if (video) S(&fc, "[v]");
    if (any_audio) S(&fc, "[a]");
    A(&av, "-filter_complex"); A(&av, fc.s);
    free(fc.s);
    if (video) { A(&av, "-map"); A(&av, "[v]"); A(&av, "-c:v"); A(&av, "libx264"); A(&av, "-preset"); A(&av, "veryfast"); A(&av, "-crf"); A(&av, "18"); }
    if (any_audio) { A(&av, "-map"); A(&av, "[a]"); }
    if (video) { if (any_audio) { A(&av, "-c:a"); A(&av, "aac"); A(&av, "-b:a"); A(&av, "192k"); } A(&av, "-movflags"); A(&av, "+faststart"); A(&av, out); }
    else audio_args_out(&av, out);
    j->cur_duration = total;
    int rc = jexec(j, av.v);
    Afree(&av);
    exit_line(rc);
    if (rc == 0 && nonempty(out)) { jlog("%s→ %s (%.2f s)%s", OK, path_base(out), total, RST); job_output(j, out); }
}

/* one video + one audio node: the audio replaces the video's sound, or is mixed into it; the length stays the video's */
static void run_add_audio(Job *j)
{
    const JobOptions *o = &j->opt;
    const JobInput *v = nullptr, *au = nullptr;
    for (int i = 0; i < j->n_inputs; i++) {
        if (j->inputs[i].kind == KIND_VIDEO && !v) v = &j->inputs[i];
        if (j->inputs[i].kind == KIND_AUDIO && !au) au = &j->inputs[i];
    }
    if (!v || !au) { jlog("%serror:%s select one video and one audio clip", BAD, RST); exit_line(1); return; }
    bool mix = o->au_mix && v->has_audio;
    double dur = v->duration > 0 ? v->duration : probe_duration(v->path);
    jlog("\x1b[36m$ preset add-audio%s %s(%s, %s into %s)%s", RST, DIM, mix ? "mix" : "replace", path_base(au->path), path_base(v->path), RST);
    char stem[256], id[9], out[PATH_MAX];
    path_stem(v->path, stem, sizeof stem); short_id(id);
    out_path(j, out, sizeof out, "%s_%s_%s.mp4", mix ? "mixed" : "withaudio", stem, id);
    Args a = { 0 };
    A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, v->path); A(&a, "-i"); A(&a, au->path);
    if (mix) { A(&a, "-filter_complex"); A(&a, "[0:a][1:a]amix=inputs=2:duration=first:normalize=0[a]"); A(&a, "-map"); A(&a, "0:v:0"); A(&a, "-map"); A(&a, "[a]"); }
    else { A(&a, "-map"); A(&a, "0:v:0"); A(&a, "-map"); A(&a, "1:a:0"); }
    A(&a, "-c:v"); A(&a, "copy");
    if (dur > 0) { A(&a, "-t"); Af(&a, "%.3f", dur); }
    A(&a, "-movflags"); A(&a, "+faststart");
    audio_args_out(&a, out);
    j->cur_duration = dur;
    int rc = jexec(j, a.v);
    Afree(&a);
    exit_line(rc);
    if (rc == 0 && nonempty(out)) job_output(j, out);
}

/* ------------------------------------------------------------------ boomerang / fade / last frame / aspect */
static void run_boomerang(Job *j)
{
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], id[9], out[PATH_MAX];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "boomerang_%s_%s.mp4", stem, id);
        jlog("\x1b[36m$ preset boomerang%s", RST);
        if (in->duration > 60) jlog("\x1b[33mnote: reverse buffers every frame in RAM — long clips need lots of memory%s", RST);
        char *argv[] = { "ffmpeg", "-hide_banner", "-y", "-i", (char *)in->path, "-filter_complex",
                         "[0:v]reverse[r];[0:v][r]concat=n=2:v=1:a=0[v]", "-map", "[v]", "-c:v", "libx264",
                         "-pix_fmt", "yuv420p", out, nullptr };
        j->cur_duration = in->duration * 2;
        int rc = jexec(j, argv);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

static void run_fade(Job *j)
{
    const JobOptions *o = &j->opt;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        double dur = in->duration > 0 ? in->duration : probe_duration(in->path);
        double d = o->fd_dur > 0 ? o->fd_dur : 1;
        double st = dur - d; if (st < 0) st = 0;   /* crossfade: fade_start = duration - 1 */
        char stem[256], id[9], out[PATH_MAX], vf[256] = "", af[256] = "";
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "faded_%s_%s.mp4", stem, id);
        if (o->fd_in) snprintf(vf, sizeof vf, "fade=t=in:st=0:d=%g", d);
        if (o->fd_out) snprintf(vf + strlen(vf), sizeof vf - strlen(vf), "%sfade=t=out:st=%.3f:d=%g", vf[0] ? "," : "", st, d);
        if (o->fd_in) snprintf(af, sizeof af, "afade=t=in:st=0:d=%g", d);
        if (o->fd_out) snprintf(af + strlen(af), sizeof af - strlen(af), "%safade=t=out:st=%.3f:d=%g", af[0] ? "," : "", st, d);
        jlog("\x1b[36m$ preset fade%s %s(duration %.3f s, fade-out starts at %.3f)%s", RST, DIM, dur, st, RST);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path);
        if (vf[0]) { A(&a, "-vf"); A(&a, vf); }
        if (!in->has_audio) A(&a, "-an");
        else if (o->fd_audio && af[0]) { A(&a, "-af"); A(&a, af); A(&a, "-c:a"); A(&a, "aac"); A(&a, "-b:a"); A(&a, "192k"); }
        else { A(&a, "-c:a"); A(&a, audio_for_mp4(in->acodec)); }
        A(&a, "-pix_fmt"); A(&a, "yuv420p"); A(&a, out);
        j->cur_duration = dur;
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

static void run_last_frame(Job *j)
{
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        double dur = in->duration > 0 ? in->duration : probe_duration(in->path);
        char stem[256], id[9], out[PATH_MAX], ss[32];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "last_%s_%s.png", stem, id);
        jlog("\x1b[36m$ preset last-frame%s", RST);
        if (!(dur > 0)) { jlog("%sError: Can't read \"%s\" duration.%s", BAD, in->path, RST); exit_line(1); continue; }
        snprintf(ss, sizeof ss, "%.3f", dur - 0.1 > 0 ? dur - 0.1 : 0);   /* glf: dur - 0.1 */
        char *argv[] = { "ffmpeg", "-hide_banner", "-y", "-ss", ss, "-i", (char *)in->path, "-update", "1",
                         "-frames:v", "1", out, nullptr };
        unlink(out);
        int rc = jexec(j, argv);
        if ((rc != 0 || !nonempty(out)) && !j->cancel) {
            jlog("\x1b[33mno frame at the seek point — reading the tail with -sseof instead%s", RST);
            char *alt[] = { "ffmpeg", "-hide_banner", "-y", "-sseof", "-1", "-i", (char *)in->path, "-update", "1", out, nullptr };
            rc = jexec(j, alt);
        }
        exit_line(rc == 0 && nonempty(out) ? 0 : (rc ? rc : 1));
        if (rc == 0 && nonempty(out)) { jlog("%sSaved as %s!%s", OK, path_base(out), RST); job_output(j, out); }
        else jlog("%sFailed to save %s%s", BAD, path_base(out), RST);
    }
}


/* exact size in pixels, centred (ffmpeg crop=w:h), clamped to the image; even for video */
void aspect_crop_wh(int W, int H, int pw, int ph, bool video, int *cw, int *ch)
{
    int w = pw, h = ph;
    if (w > W) w = W;
    if (h > H) h = H;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (video) { w &= ~1; h &= ~1; if (w < 2) w = (W >= 2) ? 2 : W; if (h < 2) h = (H >= 2) ? 2 : H; }
    *cw = w; *ch = h;
}

static void run_aspect(Job *j)
{
    const JobOptions *o = &j->opt;
    int tw = o->as_w > 0 ? o->as_w : 16, th = o->as_h > 0 ? o->as_h : 9;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        int W = in->w, H = in->h;
        if (W <= 0 || H <= 0) probe_dims(in->path, &W, &H);
        if (W <= 0 || H <= 0) { jlog("%serror:%s cannot read size of %s", BAD, RST, in->path); continue; }
        /* aspect: crop the centre to the target ratio (same maths as the magick script) */
        double cur = (double)W / H, tgt = (double)tw / th;
        int cw, ch;
        if (cur > tgt) { cw = (int)((double)H * tw / th); ch = H; }
        else { cw = W; ch = (int)((double)W * th / tw); }
        bool video = in->kind == KIND_VIDEO;
        if (video) { cw &= ~1; ch &= ~1; }
        if (o->as_pixels) aspect_crop_wh(W, H, o->as_pw, o->as_ph, video, &cw, &ch);
        char stem[256], out[PATH_MAX], crop[64];
        path_stem(in->path, stem, sizeof stem);
        const char *ext = video ? ".mp4" : path_ext(in->path);
        if (!video && (!strcasecmp(ext, ".gif") || !*ext)) ext = ".png";
        if (o->as_pixels) out_path(j, out, sizeof out, "%s_%dx%d%s", stem, cw, ch, ext);
        else out_path(j, out, sizeof out, "%s_%dx%d%s", stem, tw, th, ext);
        unique_path(out, sizeof out);
        snprintf(crop, sizeof crop, "crop=%d:%d", cw, ch);
        if (o->as_pixels)
            jlog("\x1b[36m$ preset aspect %dx%d px%s %s(%dx%d → %dx%d, centred)%s", o->as_pw, o->as_ph, RST, DIM, W, H, cw, ch, RST);
        else
            jlog("\x1b[36m$ preset aspect %d:%d%s %s(%dx%d → %dx%d, centred)%s", tw, th, RST, DIM, W, H, cw, ch, RST);
        Args a = { 0 };
        A(&a, "ffmpeg"); A(&a, "-hide_banner"); A(&a, "-y"); A(&a, "-i"); A(&a, in->path); A(&a, "-vf"); A(&a, crop);
        if (video) {
            A(&a, "-c:v"); A(&a, "libx264"); A(&a, "-crf"); A(&a, "18"); A(&a, "-preset"); A(&a, "medium");
            A(&a, "-pix_fmt"); A(&a, "yuv420p");
            if (in->has_audio) { A(&a, "-c:a"); A(&a, audio_for_mp4(in->acodec)); }
        } else {
            A(&a, "-frames:v"); A(&a, "1");
            if (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg")) { A(&a, "-q:v"); A(&a, "2"); }
        }
        A(&a, out);
        j->cur_duration = in->duration;
        int rc = jexec(j, a.v);
        Afree(&a);
        exit_line(rc);
        if (rc == 0 && nonempty(out)) job_output(j, out);
    }
}

/* ------------------------------------------------------------------ img2c / vectorize */
static void run_img2c(Job *j)
{
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], out[PATH_MAX], tmp[PATH_MAX] = "";
        path_stem(in->path, stem, sizeof stem);
        for (char *p = stem; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) *p = '_';
        out_path(j, out, sizeof out, "%s.h", stem);
        jlog("\x1b[36m$ preset img2c%s %s(raylib ExportImageAsCode)%s", RST, DIM, RST);
        const char *src = in->path;
        const char *e = path_ext(src);
        if (strcasecmp(e, ".png") && strcasecmp(e, ".jpg") && strcasecmp(e, ".jpeg") && strcasecmp(e, ".bmp") &&
            strcasecmp(e, ".tga") && strcasecmp(e, ".gif") && strcasecmp(e, ".qoi")) {
            snprintf(tmp, sizeof tmp, "/tmp/img2c_%d_%s.png", (int)getpid(), stem);
            char *c[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", (char *)src, "-frames:v", "1", tmp, nullptr };
            if (jexec(j, c) != 0) { exit_line(1); continue; }
            src = tmp;
        }
        Image im = LoadImage(src);
        bool ok = im.data && ExportImageAsCode(im, out);
        if (im.data) UnloadImage(im);
        if (tmp[0]) unlink(tmp);
        if (ok) jlog("%s●%s wrote %s (%dx%d, %lld bytes)", OK, RST, out, in->w, in->h, file_size(out));
        exit_line(ok ? 0 : 1);
    }
}

static void run_vectorize(Job *j)
{
    const JobOptions *o = &j->opt;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        char stem[256], id[9], out[PATH_MAX], msg[256];
        path_stem(in->path, stem, sizeof stem); short_id(id);
        out_path(j, out, sizeof out, "%s_%s.svg", stem, id);
        jlog("\x1b[36m$ vectorize%s %s %s(threshold %.2f, in-process)%s", RST, path_base(in->path), DIM, o->vc_threshold, RST);
        int paths = 0;
        if (vectorize_image(in->path, out, o->vc_threshold, &paths, msg, sizeof msg)) {
            jlog("%s→ output:%s %s %s(%s)%s", OK, RST, out, DIM, msg, RST);
            exit_line(0);
        } else { jlog("%serror:%s %s", BAD, RST, msg); exit_line(1); }
        job_set_progress(j, 100.f * (float)(i + 1) / (float)j->n_inputs);
    }
}

/* ------------------------------------------------------------------ terminal command + health */
static bool previewable(const char *p)
{
    MediaKind k;
    return media_kind_for_path(p, &k);
}

static void run_command(Job *j)
{
    static const char *TAKES_VALUE[] = { "-i", "-vf", "-filter_complex", "-c:v", "-c:a", "-b:v", "-b:a", "-r", "-s",
        "-aspect", "-metadata", "-map", "-codec", "-vcodec", "-acodec", "-f", "-frames:v", "-t", "-ss", "-to", "-crf",
        "-preset", "-pix_fmt", "-movflags", "-af", "-filter:v", "-filter:a", "-sseof", "-q:v", "-qscale:v", "-loglevel",
        "-v", "-threads", "-fps_mode", "-vsync", "-tune", "-profile:v", "-g", "-ar", "-ac", "-safe", "-update", nullptr };
    time_t start = time(nullptr) - 1;
    int rc = jexec(j, j->argv);
    exit_line(rc);
    if (rc == 0 && j->argv[0] && strstr(j->argv[0], "ffmpeg")) {
        bool skip = false;
        char seen[32][PATH_MAX]; int nseen = 0;
        for (int i = 1; j->argv[i]; i++) {
            const char *a = j->argv[i];
            if (skip) { skip = false; continue; }
            if (a[0] == '-') {
                for (int k = 0; TAKES_VALUE[k]; k++) if (!strcmp(a, TAKES_VALUE[k])) { skip = true; break; }
                continue;
            }
            if (!previewable(a)) continue;
            char full[PATH_MAX];
            if (a[0] == '/') str_copy(full, sizeof full, a);
            else snprintf(full, sizeof full, "%s/%s", outputs_dir(), a);
            struct stat st;
            if (stat(full, &st) != 0 || st.st_size == 0 || st.st_mtime < start) continue;
            bool dup = false;
            for (int k = 0; k < nseen; k++) if (!strcmp(seen[k], full)) dup = true;
            if (dup || nseen >= 32) continue;
            str_copy(seen[nseen++], PATH_MAX, full);
            jlog("%s→ output:%s %s", OK, RST, path_base(full));
            job_output(j, full);
        }
    }
    for (int i = 0; j->argv[i]; i++) free(j->argv[i]);
    free(j->argv);
    j->argv = nullptr;
}

static void run_health(Job *j)
{
    (void)j;
    /* in-process libraries (no process started here) */
    jlog("%s●%s FFmpeg libraries %s, in-process (%s)", OK, RST, conv_libav_version(), av_build_kind());
    snprintf(app.ffmpeg_version, sizeof app.ffmpeg_version, "FFmpeg libraries %s", conv_libav_version());
#if FFS_BUILTIN_FFMPEG
    app.have_ffmpeg = true;   /* video tools run the ffmpeg engine built into this binary */
    jlog("%s●%s video tools: built-in ffmpeg engine (no external program)", OK, RST);
#else
    app.have_ffmpeg = path_has_exe("ffmpeg");
    if (!app.have_ffmpeg) jlog("%s●%s ffmpeg program not found: this build has no built-in engine (make deps), so the video tools need it", BAD, RST);
#endif
#if FFS_NCNN
    {   /* built in (ncnn); needs the model files and, at run time, a Vulkan GPU */
        char md[PATH_MAX];
        bool local = ffs_esr_models_dir("realesrgan-x4plus", md, sizeof md) || ffs_esr_models_dir("realesr-animevideov3-x2", md, sizeof md);
        app.have_realesrgan = local || models_download_allowed();
        app.esr_models_local = local;
        if (local) jlog("%s●%s Real-ESRGAN built in (models: %s)", OK, RST, md);
        else if (app.have_realesrgan) jlog("%s●%s Real-ESRGAN built in; its models (%.0f MB) are downloaded on first use into %s", OK, RST, models_esr_download_size() / 1e6, models_cache_dir());
        else jlog("%s●%s Real-ESRGAN built in, but no models and downloads are off (put the .param/.bin files in %s)", DIM, RST, models_cache_dir());
    }
#else
    app.have_realesrgan = path_has_exe("realesrgan-ncnn-vulkan");
    if (app.have_realesrgan) jlog("%s●%s Real-ESRGAN ready", OK, RST);
    else jlog("%s●%s Real-ESRGAN not found (AI upscale falls back to ffmpeg lanczos)", DIM, RST);
#endif
#if FFS_LIBCURL
    app.have_curl = true;    /* Grok Imagine uses the libcurl built into this binary */
    jlog("%s●%s Grok Imagine HTTPS: %s", OK, RST, http_backend());
#else
    app.have_curl = path_has_exe("curl");
    if (!app.have_curl) jlog("%s●%s curl not found (this build has no built-in libcurl; Grok Imagine needs one or the other)", BAD, RST);
#endif
    conv_detect();   /* in-process: which image formats libav* (and our own writers) can write */
    { int n = 0; for (int i = 0; i < conv_count(); i++) n += conv_available(i);
      jlog("%s●%s Convert: %d of %d image formats (%s)", OK, RST, n, conv_count(), conv_libav_version()); }
    app.have_potrace = true;   /* Vectorize uses our own tracer now (vectorize.c); the flag name stays */
    /* RIFE: model folders; built in (ncnn) or a rife-ncnn-vulkan program on PATH (found without `which`) */
    int nm = 0;
#if FFS_NCNN
    nm = ffs_rife_models(app.rife_dir, sizeof app.rife_dir, app.rife_models, 16);
    int nlocal = nm;
    if (models_download_allowed()) {   /* models not on disk yet are offered too: downloaded on first use */
        char cat[16][48]; int nc = models_rife_catalog(cat, 16);
        for (int i = 0; i < nc && nm < 16; i++) {
            bool have = false;
            for (int k = 0; k < nm; k++) have |= !strcmp(app.rife_models[k], cat[i]);
            if (!have) str_copy(app.rife_models[nm++], sizeof app.rife_models[0], cat[i]);
        }
    }
    app.have_rife = nm > 0;
    if (!nm) jlog("%s●%s RIFE built in, but no models and downloads are off (put rife-v4.6/ etc. in %s)", DIM, RST, models_cache_dir());
    else if (nlocal < nm) jlog("%s●%s RIFE models on disk: %d; the others are downloaded on first use into %s", DIM, RST, nlocal, models_cache_dir());
    if (app.have_rife) {
#else
    char rife[PATH_MAX] = "";
    const char *path = getenv("PATH");
    for (const char *p = path ? path : "/usr/bin"; *p;) {
        const char *e = strchr(p, ':'); size_t n = e ? (size_t)(e - p) : strlen(p);
        char c[PATH_MAX]; snprintf(c, sizeof c, "%.*s/rife-ncnn-vulkan", (int)n, p);
        if (access(c, X_OK) == 0) { str_copy(rife, sizeof rife, c); break; }
        if (!e) break;
        p = e + 1;
    }
    app.have_rife = rife[0] != 0;
    if (app.have_rife) {
        char real[PATH_MAX], dirs[4][PATH_MAX];
        if (!realpath(rife, real)) str_copy(real, sizeof real, rife);
        char *sl = strrchr(real, '/'); if (sl) *sl = 0;
        str_copy(dirs[0], PATH_MAX, real);
        str_copy(dirs[1], PATH_MAX, "/usr/share/rife-ncnn-vulkan");
        str_copy(dirs[2], PATH_MAX, "/usr/local/share/rife-ncnn-vulkan");
        str_copy(dirs[3], PATH_MAX, "/opt/rife-ncnn-vulkan");
        for (int k = 0; k < 4 && !nm; k++) {
            DIR *d = opendir(dirs[k]); struct dirent *e;
            while (d && (e = readdir(d)) && nm < 16)
                if (!strncmp(e->d_name, "rife", 4)) {   /* model folders: rife, rife-anime, rife-v2.3, rife-v4.6 … */
                    char mp[PATH_MAX]; snprintf(mp, sizeof mp, "%s/%s", dirs[k], e->d_name);
                    struct stat st;
                    if (stat(mp, &st) == 0 && S_ISDIR(st.st_mode)) str_copy(app.rife_models[nm++], sizeof app.rife_models[0], e->d_name);
                }
            if (d) closedir(d);
            if (nm) str_copy(app.rife_dir, sizeof app.rife_dir, dirs[k]);
        }
#endif
        for (int i = 1; i < nm; i++)   /* natural order: rife, rife-anime, …, rife-v4, rife-v4.6 */
            for (int k2 = i; k2 > 0 && natural_cmp(app.rife_models[k2], app.rife_models[k2 - 1]) < 0; k2--) {
                char t[48]; memcpy(t, app.rife_models[k2], 48); memcpy(app.rife_models[k2], app.rife_models[k2 - 1], 48); memcpy(app.rife_models[k2 - 1], t, 48);
            }
        app.n_rife_models = nm;
        jlog("%s●%s RIFE ready%s (%d model%s)", OK, RST, FFS_NCNN ? ", built in" : "", nm, nm == 1 ? "" : "s");
    }
    /* ffmpeg DNN super-resolution: needs the dnn_processing filter and a model file */
    char model[PATH_MAX]; dnn_model_path(model, sizeof model);
    app.have_dnn = app.have_ffmpeg && av_has_filter("dnn_processing") && file_exists(model);
    if (app.have_dnn) jlog("%s●%s ffmpeg DNN super-resolution (%s)", OK, RST, model);
}

void presets_run(Job *j)
{
    job_out_dir = j->out_dir;
    switch (j->kind) {
    case JOB_COMMAND:     run_command(j); break;
    case JOB_UPSCALE:     run_upscale(j); break;
    case JOB_MAKE_VIDEO:  run_make_video(j); break;
    case JOB_EXTRACT:     run_extract(j); break;
    case JOB_INTERPOLATE: run_interpolate(j); break;
    case JOB_JOIN:        run_join(j); break;
    case JOB_BOOMERANG:   run_boomerang(j); break;
    case JOB_FADE:        run_fade(j); break;
    case JOB_LAST_FRAME:  run_last_frame(j); break;
    case JOB_ASPECT:      run_aspect(j); break;
    case JOB_IMG2C:       run_img2c(j); break;
    case JOB_VECTORIZE:   run_vectorize(j); break;
    case JOB_HEALTH:      run_health(j); break;
    case JOB_IMAGINE:     imagine_run(j); break;
    case JOB_CONVERT:     convert_run(j); break;
    case JOB_EXTRACT_AUDIO: run_extract_audio(j); break;
    case JOB_AUDIO_CUT:   run_audio_cut(j); break;
    case JOB_VOLUME:      run_volume(j); break;
    case JOB_ADD_AUDIO:   run_add_audio(j); break;
    case JOB_EDIT:        run_edit(j); break;
    }
}
