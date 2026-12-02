/* Audio nodes: preview playback through raylib audio (one clip at a time) and the selection
 * clipboard used by the trimmer (cut / copy / paste / trim run as JOB_EDIT jobs). */
#include "app.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr int A_RATE = 48000;

static struct {
    bool dev_tried, dev_ok, stream_ok, playing;
    AudioStream st;
    short *pcm; long frames;
    char path[PATH_MAX]; int node_id;
    _Atomic long pos;
    _Atomic bool ended, muted;
} S;

static void feed(void *buf, unsigned int frames)
{
    short *out = buf;
    long p = atomic_load(&S.pos);
    for (unsigned int i = 0; i < frames; i++, p++) {
        if (p < S.frames && atomic_load(&S.muted)) out[i * 2] = out[i * 2 + 1] = 0;
        else if (p < S.frames) { out[i * 2] = S.pcm[p * 2]; out[i * 2 + 1] = S.pcm[p * 2 + 1]; }
        else { out[i * 2] = out[i * 2 + 1] = 0; atomic_store(&S.ended, true); }
    }
    atomic_store(&S.pos, p < S.frames ? p : S.frames);
}

static bool device(void)
{
    if (!S.dev_tried) {
        S.dev_tried = true;
        InitAudioDevice();
        S.dev_ok = IsAudioDeviceReady();
        if (S.dev_ok) {
            SetAudioStreamBufferSizeDefault(2048);
            S.st = LoadAudioStream(A_RATE, 16, 2);
            S.stream_ok = IsAudioStreamValid(S.st);
            if (S.stream_ok) SetAudioStreamCallback(S.st, feed);
        }
    }
    return S.dev_ok && S.stream_ok;
}

void audio_stop(void)
{
    if (S.playing && S.stream_ok) StopAudioStream(S.st);
    S.playing = false;
}

static bool load(Node *n)
{
    if (S.node_id == n->id && !strcmp(S.path, n->path) && S.pcm) return true;
    audio_stop();
    free(S.pcm); S.pcm = nullptr; S.frames = 0; S.node_id = 0;
    char err[160] = "";
    if (!av_decode_pcm(n->path, A_RATE, &S.pcm, &S.frames, err, sizeof err)) { app_notice(true, "Can't play \"%s\": %s", n->name, err); return false; }
    S.node_id = n->id; str_copy(S.path, sizeof S.path, n->path);
    return true;
}

void audio_set_muted(bool on) { atomic_store(&S.muted, on); }   /* selftest: play silently */

bool audio_playing(const Node *n) { return n && S.playing && S.node_id == n->id; }

double audio_pos(const Node *n)
{
    if (n && S.node_id == n->id && S.pcm && S.playing) return (double)atomic_load(&S.pos) / A_RATE;
    return n ? n->a_pos : 0;
}

void audio_toggle(Node *n)
{
    if (!n || n->kind != KIND_AUDIO) return;
    if (audio_playing(n)) { n->a_pos = audio_pos(n); audio_stop(); return; }
    if (!device()) { app_notice(true, "No audio output device — playback is not available."); return; }
    audio_stop();
    if (!load(n)) return;
    double t = n->a_pos;
    if (n->a_sel1 > n->a_sel0 && (t < n->a_sel0 || t >= n->a_sel1 - 0.02)) t = n->a_sel0;   /* play the selection */
    else if (t >= (double)S.frames / A_RATE - 0.02) t = 0;
    atomic_store(&S.pos, (long)(t * A_RATE)); atomic_store(&S.ended, false);
    PlayAudioStream(S.st);
    S.playing = true;
}

void audio_seek(Node *n, double t)
{
    if (!n) return;
    if (t < 0) t = 0;
    if (n->duration > 0 && t > n->duration) t = n->duration;
    n->a_pos = t;
    if (S.node_id == n->id) atomic_store(&S.pos, (long)(t * A_RATE));
}

void audio_poll(void)
{
    if (!S.playing) return;
    Node *n = node_by_id(S.node_id);
    if (!n || strcmp(n->path, S.path)) { audio_stop(); return; }
    n->a_pos = (double)atomic_load(&S.pos) / A_RATE;
    bool stop_sel = n->a_sel1 > n->a_sel0 && n->a_pos >= n->a_sel1;
    if (atomic_load(&S.ended) || stop_sel) { audio_stop(); if (stop_sel) n->a_pos = n->a_sel1; }
    ui.busy = true;   /* keep the playhead moving */
}

void audio_shutdown(void)
{
    audio_stop();
    if (S.stream_ok) UnloadAudioStream(S.st);
    if (S.dev_ok) CloseAudioDevice();
    free(S.pcm); S = (typeof(S)){ 0 };
}

/* ------------------------------------------------------------------ selection clipboard (audio + video) */
static struct { bool has; MediaKind kind; bool has_audio; char path[PATH_MAX]; double a, b; int node_id; } clip;

bool audio_has_sel(const Node *n) { return n && n->a_sel1 > n->a_sel0 + 0.01; }
bool audio_has_clip(void) { return clip.has; }
double audio_clip_len(void) { return clip.has ? clip.b - clip.a : 0; }

bool audio_copy(Node *n)
{
    if (!audio_has_sel(n)) return false;
    clip = (typeof(clip)){ true, n->kind, n->has_audio || n->kind == KIND_AUDIO, "", n->a_sel0, n->a_sel1, n->id };
    str_copy(clip.path, sizeof clip.path, n->path);
    app_notice(false, "Copied %.2f s of \"%s\".", clip.b - clip.a, n->name);
    return true;
}

static bool submit_edit(Node *n, int op, double a, double b, const char *label)
{
    if (!n || !n->probed || n->failed || (n->kind != KIND_AUDIO && n->kind != KIND_VIDEO)) return false;
    if (n->op.op_active) { app_notice(true, "\"%s\" is still being edited — try again when it's done.", n->name); return false; }
    Job *j = job_new(JOB_EDIT, label);
    j->opt.ed_op = op; j->opt.ed_node = n->id;
    j->opt.ed_a = a; j->opt.ed_b = b; j->opt.ed_at = n->kind == KIND_AUDIO ? audio_pos(n) : n->a_pos;
    if (op == 2) {
        str_copy(j->opt.ed_clip, sizeof j->opt.ed_clip, clip.path);
        j->opt.ed_clip_a = clip.a; j->opt.ed_clip_b = clip.b; j->opt.ed_clip_audio = clip.has_audio;
    }
    job_add_input_node(j, n);
    if (audio_playing(n)) audio_stop();
    job_submit(j);
    return true;
}

bool audio_cut(Node *n)  { return audio_has_sel(n) && submit_edit(n, 1, n->a_sel0, n->a_sel1, "Cut"); }
bool audio_trim(Node *n) { return audio_has_sel(n) && submit_edit(n, 0, n->a_sel0, n->a_sel1, "Trim"); }

/* Paste: a NEW node with only the copied part, next to the clip it was copied from (nothing is inserted into a clip) */
bool audio_paste(Node *n)
{
    (void)n;
    if (!clip.has) return false;
    Node *src = node_by_id(clip.node_id);
    if (!src || strcmp(src->path, clip.path)) {
        src = nullptr;
        for (int i = 0; i < nodes.count && !src; i++) if (!strcmp(nodes.items[i].path, clip.path)) src = &nodes.items[i];
    }
    if (!src) { app_notice(true, "The copied clip is no longer on the canvas — copy it again."); return false; }
    return submit_edit(src, 0, clip.a, clip.b, "Paste");
}
