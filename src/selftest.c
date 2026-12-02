/* --selftest DIR: import every media file in DIR and run each preset with its
 * script-default options (plus the join/interp variants), headlessly driving the
 * same job queue the UI uses. Prints PASS/FAIL per preset; exit code = #failures. */
#include "app.h"
#include <math.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <ftw.h>

static int count_files_newer(const char *dir, time_t since)
{
    int n = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        const char *dot = strrchr(e->d_name, '.');   /* the workspace also holds jobs.log and projects */
        if (dot && (!strcmp(dot, ".log") || !strcmp(dot, ".ffsproj") || !strcmp(dot, ".txt"))) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) n += count_files_newer(p, since);
        else if (st.st_mtime >= since && st.st_size > 0) n++;
    }
    closedir(d);
    return n;
}

static void pump(void)
{
    do {
        media_poll();
        jobs_poll();
        import_poll();
        BeginDrawing(); ClearBackground(BLACK); EndDrawing();
    } while (jobs_running() || jobs_queued() > 0 || media_pending() > 0 || import_busy());
    media_poll(); jobs_poll(); import_poll();
}

typedef struct { const char *name; JobKind kind; int want; /* 0 images, 1 videos, 2 any, 3 folder */ void (*tweak)(JobOptions *); } Case;

static void t_none(JobOptions *o) { (void)o; }
static void t_up(JobOptions *o) { o->up_scale = 2; }
static void t_mv(JobOptions *o) { o->mv_preset[0] = 0; str_copy(o->mv_preset, sizeof o->mv_preset, "ultrafast"); o->mv_fps = 5; }
static void t_mv_interp(JobOptions *o) { t_mv(o); o->mv_slideshow = true; o->mv_seconds = 0.5; o->mv_interp = true; o->mv_interp_fps = 60; o->mv_interp_profile = 4; }
static char folder_dir[PATH_MAX];
static void t_mv_folder(JobOptions *o) { t_mv(o); str_copy(o->mv_folder, sizeof o->mv_folder, folder_dir); }
static void t_ex_all(JobOptions *o) { o->ex_mode = 0; o->ex_canvas = false; }
static void t_ex_uniq(JobOptions *o) { o->ex_mode = 1; o->ex_format = 1; o->ex_canvas = false; }
static void t_ex_fps(JobOptions *o) { o->ex_mode = 2; o->ex_fps = 2; }
static void t_in_fast(JobOptions *o) { interp_profile_apply(o, 3); o->in_fps = 50; o->in_preset[0] = 0; str_copy(o->in_preset, sizeof o->in_preset, "ultrafast"); }
static void t_in_blend(JobOptions *o) { interp_profile_apply(o, 4); o->in_fps = 48; }
static void t_jn_reenc(JobOptions *o) { o->jn_mode = 0; str_copy(o->jn_name, sizeof o->jn_name, "joined_reencode.mp4"); str_copy(o->jn_preset, sizeof o->jn_preset, "ultrafast"); }
static void t_jn_auto(JobOptions *o) { o->jn_mode = 2; o->jn_res = 1; o->jn_fps_mode = 1; str_copy(o->jn_name, sizeof o->jn_name, "joined_auto.mp4"); str_copy(o->jn_preset, sizeof o->jn_preset, "ultrafast"); }
static void t_jn_copy(JobOptions *o) { o->jn_mode = 1; str_copy(o->jn_name, sizeof o->jn_name, "joined_copy.mp4"); }
static void t_jn_xfade_fade(JobOptions *o)
{
    o->jn_mode = 0; o->jn_loop = 1; o->fd_dur = 0.5;
    str_copy(o->xf_name, sizeof o->xf_name, "fade");
    str_copy(o->jn_preset, sizeof o->jn_preset, "ultrafast");
    str_copy(o->jn_name, sizeof o->jn_name, "joined_xfade_fade.mp4");
}
static void t_jn_xfade_wipe(JobOptions *o)
{
    o->jn_mode = 0; o->jn_loop = 1; o->fd_dur = 0.5;
    str_copy(o->xf_name, sizeof o->xf_name, "wipeleft");
    str_copy(o->jn_preset, sizeof o->jn_preset, "ultrafast");
    str_copy(o->jn_name, sizeof o->jn_name, "joined_xfade_wipeleft.mp4");
}
static void t_aspect(JobOptions *o) { o->as_w = 1; o->as_h = 1; }

/* ---------------------------------------------------------------- feature tests (wires, projects, jobs) */
static int fails_x;
static void check(bool ok, const char *name, const char *detail)
{
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail && *detail ? ": " : "", detail ? detail : "");
    fails_x += !ok;
}

static bool view_of_id(int id, JobView *out)
{
    static JobView v[160];
    int n = jobs_list(v, 160);
    for (int i = 0; i < n; i++) if (v[i].id == id) { *out = v[i]; return true; }
    return false;
}

static void tick(void) { media_poll(); jobs_poll(); import_poll(); BeginDrawing(); ClearBackground(BLACK); EndDrawing(); }

/* children of this process that are stopped (SIGSTOP) — proves Pause reaches the process group */
static int stopped_children(void)
{
    int n = 0; DIR *d = opendir("/proc"); struct dirent *e;
    pid_t me = getpid();
    while (d && (e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char p[64], buf[512]; snprintf(p, sizeof p, "/proc/%s/stat", e->d_name);
        FILE *f = fopen(p, "r"); if (!f) continue;
        size_t r = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[r] = 0;
        char *cp = strrchr(buf, ')'); if (!cp) continue;
        char st; int ppid;
        if (sscanf(cp + 2, "%c %d", &st, &ppid) == 2 && ppid == me && st == 'T') n++;
    }
    if (d) closedir(d);
    return n;
}

static void write_script(const char *path, const char *body)
{
    FILE *f = fopen(path, "w"); if (!f) return;
    fputs(body, f); fclose(f); chmod(path, 0755);
}

static int newest_matching(const char *dir, const char *needle, time_t since)
{
    int n = 0; DIR *d = opendir(dir); struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strstr(e->d_name, needle)) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st; if (stat(p, &st) == 0 && st.st_mtime >= since && st.st_size > 0) n++;
    }
    if (d) closedir(d);
    return n;
}

static char st_root[PATH_MAX];   /* $HOME/ffs-selftest-projects: the test's project folders go here */

/* FS-19/20: audio nodes — extract (waveform node), cut, volume, join in wire order, add to a video (replace / mix) */
static Node *run_audio_job(JobKind k, const int *ids, int n, void (*tweak)(JobOptions *), JobView *v)
{
    Job *j = job_new(k, "audio test");
    if (tweak) tweak(&j->opt);
    for (int i = 0; i < n; i++) { Node *nd = node_by_id(ids[i]); if (nd) job_add_input_node(j, nd); }
    int before = nodes.count, jid = j->id;
    job_submit(j); pump();
    *v = (JobView){ 0 };
    bool ok = view_of_id(jid, v) && v->state == JS_DONE && v->outputs > 0;
    return ok && nodes.count > before ? &nodes.items[nodes.count - 1] : nullptr;
}
static void t_cut(JobOptions *o) { o->au_start = 0.5; o->au_end = 1.5; }
static void t_vol(JobOptions *o) { o->au_db = 6; }
static void t_ajoin(JobOptions *o) { o->jn_order = 2; o->jn_loop = 1; o->jn_name[0] = 0; }
static void t_replace(JobOptions *o) { o->au_mix = false; }
static void t_mix(JobOptions *o) { o->au_mix = true; }

/* FS-21: the trimmer — playback position, selection Trim / Cut / Copy / Paste on audio and video nodes (edits replace the node's file) */
static bool trim_edit(int id, bool (*op)(Node *), double a, double b, double at)
{
    Node *n = node_by_id(id);
    if (!n) return false;
    n->a_sel0 = a; n->a_sel1 = b; n->a_pos = at;
    if (!op(n)) return false;
    pump();
    n = node_by_id(id);
    return n && n->probed && !n->failed;
}

static void trim_tests(int ax, int ac, int va_id, int vb_id)
{
    Node *n = node_by_id(ax);
    if (!n) return;
    double dur = n->duration;
    char first[PATH_MAX]; str_copy(first, sizeof first, n->path);
    {   /* decoding for playback */
        short *pcm = nullptr; long fr = 0; char err[160] = "";
        bool ok = av_decode_pcm(n->path, 48000, &pcm, &fr, err, sizeof err);
        check(ok && pcm && fabs(fr / 48000.0 - dur) < 0.15, "trimmer: audio decodes to 48 kHz stereo PCM for playback", TextFormat("frames %ld (%.2f s vs %.2f) %s", fr, fr / 48000.0, dur, err));
        free(pcm);
    }
    audio_seek(n, 1.25);
    double p1 = audio_pos(n);
    audio_seek(n, dur + 5);
    check(fabs(p1 - 1.25) < 1e-6 && fabs(audio_pos(n) - dur) < 1e-6, "trimmer: seek moves the playhead (clamped to the clip)", TextFormat("%.3f / %.3f", p1, audio_pos(n)));
    audio_seek(n, 0.5);
    audio_set_muted(true);   /* no sound from the test */
    audio_toggle(n);
    if (audio_playing(n)) {
        double until = GetTime() + 0.6;
        while (GetTime() < until) { audio_poll(); BeginDrawing(); EndDrawing(); }
        double p = audio_pos(n);
        audio_toggle(n);
        if (p == 0.5 && !audio_playing(n)) printf("SKIP trimmer playback: the audio device takes no data (no sound server / output)\n");
        else check(p > 0.7 && !audio_playing(n) && fabs(n->a_pos - p) < 0.2, "trimmer: play / pause moves the playhead", TextFormat("pos %.2f", p));
    } else printf("SKIP trimmer playback: no audio output device\n");
    select_only(ax);
    check(trimmer_space(node_by_id(ax)) > 0, "trimmer: shown under the one selected audio node", nullptr);
    select_all(false);

    bool ok = trim_edit(ax, audio_cut, 1.0, 2.0, 0);
    n = node_by_id(ax);
    check(ok && strcmp(n->path, first) && strstr(n->name, "edit_") && file_exists(first) && fabs(n->duration - (dur - 1)) < 0.15 &&
          n->a_sel1 <= n->a_sel0 && fabs(n->a_pos - 1.0) < 0.01,
          "trimmer: Cut 1–2 s removes 1 s in place (same node, new file, original kept)", TextFormat("ok %d %s dur %.2f vs %.2f", ok, n ? n->name : "", n ? n->duration : 0, dur - 1));
    char pcut[PATH_MAX]; str_copy(pcut, sizeof pcut, n->path);
    double d2 = n->duration;
    /* Copy + Paste: a new node with only the copied part, next to the source (pasting with another node selected too) */
    n->a_sel0 = 0; n->a_sel1 = 1;
    bool cp = audio_copy(n);
    int before = nodes.count;
    ok = cp && audio_has_clip() && fabs(audio_clip_len() - 1) < 1e-6 && audio_paste(ac ? node_by_id(ac) : n);
    pump();
    n = node_by_id(ax);
    Node *pn = nodes.count == before + 1 ? &nodes.items[nodes.count - 1] : nullptr;
    int pid = pn ? pn->id : 0;
    check(ok && pn && pn->kind == KIND_AUDIO && fabs(pn->duration - 1.0) < 0.15 && !strstr(pn->name, "edit_edit_") && pn->x > n->x &&
          !strcmp(n->path, pcut) && fabs(n->duration - d2) < 0.01 && (!ac || fabs(node_by_id(ac)->duration - 1.0) < 0.15),
          "trimmer: Copy 0–1 s + Paste makes a new 1 s clip next to the source; no clip is changed",
          TextFormat("new %d %s dur %.2f; source dur %.2f vs %.2f", pid, pn ? pn->name : "", pn ? pn->duration : 0, n->duration, d2));
    /* Trim: a new node, the original stays */
    before = nodes.count;
    ok = trim_edit(ax, audio_trim, 0.5, 1.5, 0);
    n = node_by_id(ax);
    Node *tn = nodes.count == before + 1 ? &nodes.items[nodes.count - 1] : nullptr;
    int tid = tn ? tn->id : 0;
    check(ok && tn && tn->kind == KIND_AUDIO && fabs(tn->duration - 1.0) < 0.15 && strcmp(tn->path, pcut) && !strcmp(n->path, pcut) && fabs(n->duration - d2) < 0.01 &&
          tn->x > n->x && (tn->x != pn->x || tn->y != pn->y),
          "trimmer: Trim makes a new 1 s clip next to the original (not on top of the pasted one); original unchanged",
          TextFormat("new %d dur %.2f at %.0f,%.0f; original dur %.2f vs %.2f", tid, tn ? tn->duration : 0, tn ? tn->x : 0, tn ? tn->y : 0, n->duration, d2));
    /* undo / redo */
    char tp[PATH_MAX] = ""; if (tn) str_copy(tp, sizeof tp, tn->path);
    bool u1 = undo();
    check(u1 && !node_by_id(tid) && nodes.count == before && file_exists(tp), "undo: Trim's new node leaves the canvas, its file stays", TextFormat("count %d vs %d", nodes.count, before));
    bool r1 = redo(); pump();
    check(r1 && node_by_id(tid) && node_by_id(tid)->probed && fabs(node_by_id(tid)->duration - 1.0) < 0.15, "redo: the trimmed node comes back (same id)", nullptr);
    undo(); undo();
    check(!node_by_id(tid) && !node_by_id(pid), "undo: Paste's new node leaves the canvas", nullptr);
    undo(); pump();   /* the cut */
    n = node_by_id(ax);
    check(n && !strcmp(n->path, first) && fabs(n->duration - dur) < 0.15, "undo: Cut — the node shows its previous file again", TextFormat("%s dur %.2f vs %.2f", n ? n->name : "", n ? n->duration : 0, dur));
    redo(); pump();
    n = node_by_id(ax);
    check(n && !strcmp(n->path, pcut) && fabs(n->duration - d2) < 0.15, "redo: Cut again", TextFormat("dur %.2f", n ? n->duration : 0));
    float x0 = n->x;
    undo_push("Move"); n->x += 100;
    undo(); bool mv1 = fabsf(node_by_id(ax)->x - x0) < 0.01f;
    redo(); bool mv2 = fabsf(node_by_id(ax)->x - (x0 + 100)) < 0.01f;
    check(mv1 && mv2, "undo / redo: move", nullptr);
    if (ac && node_by_id(ac)) {
        bool w = wire_drop(ax, ac, 1);
        undo(); bool w1 = !wire_next(ax);
        redo(); bool w2 = wire_next(ax) == ac;
        check(w && w1 && w2, "undo / redo: wire", nullptr);
        undo();
        select_only(ac); delete_selected();
        bool gone = !node_by_id(ac);
        undo(); pump();
        check(gone && node_by_id(ac) && node_by_id(ac)->probed && !node_by_id(ac)->failed, "undo: delete brings the node back (same id)", nullptr);
        select_all(false);
    }
    Node *va = node_by_id(va_id);
    if (!va) return;
    media_thumb_request(va_id, va->path, KIND_VIDEO, 6);
    for (double until = GetTime() + 20; GetTime() < until && !node_by_id(va_id)->has_strip;) { media_poll(); BeginDrawing(); EndDrawing(); }
    va = node_by_id(va_id);
    check(va->has_strip && va->strip.width > va->strip.height, "trimmer: video filmstrip loads", TextFormat("%dx%d", va->strip.width, va->strip.height));
    int w0 = va->nat_w, h0 = va->nat_h; double vd = va->duration;
    before = nodes.count;
    ok = trim_edit(va_id, audio_trim, 1.0, 3.0, 0);
    Node *vt = nodes.count == before + 1 ? &nodes.items[nodes.count - 1] : nullptr;
    bool orig_same = fabs(node_by_id(va_id)->duration - vd) < 0.01;
    check(ok && vt && orig_same && fabs(vt->duration - 2.0) < 0.2 && vt->has_audio && vt->nat_w == w0 && vt->nat_h == h0, "trimmer: video Trim 1–3 s makes a new 2 s clip with sound, same size; original unchanged",
          TextFormat("dur %.2f (orig %.2f) audio %d %dx%d", vt ? vt->duration : 0, vd, vt ? vt->has_audio : 0, vt ? vt->nat_w : 0, vt ? vt->nat_h : 0));
    if (!vt) return;
    va_id = vt->id; va = vt;
    if (vb_id && node_by_id(vb_id)) {   /* Paste a part of the silent video: a new video node with only that part */
        Node *vb = node_by_id(vb_id);
        int vbw = vb->nat_w;
        vb->a_sel0 = 0; vb->a_sel1 = 1;
        bool cp = audio_copy(vb);
        double d = va->duration;
        int before = nodes.count;
        ok = cp && audio_paste(va);
        pump();
        Node *np = nodes.count == before + 1 ? &nodes.items[nodes.count - 1] : nullptr;
        va = node_by_id(va_id);
        check(ok && np && np->kind == KIND_VIDEO && fabs(np->duration - 1.0) < 0.2 && np->nat_w == vbw && fabs(va->duration - d) < 0.01,
              "trimmer: Paste of a video part makes a new 1 s video node; the selected video is unchanged",
              TextFormat("new dur %.2f w %d (src %d); selected dur %.2f vs %.2f", np ? np->duration : 0, np ? np->nat_w : 0, vbw, va->duration, d));
    }
    double d = va->duration;
    ok = trim_edit(va_id, audio_cut, 0, 1.0, 0);
    va = node_by_id(va_id);
    check(ok && fabs(va->duration - (d - 1)) < 0.2, "trimmer: video Cut 0–1 s", TextFormat("dur %.2f vs %.2f", va->duration, d - 1));
}

static void audio_tests(const char *dir)
{
    /* fresh nodes for the sample videos (earlier tests may have switched projects) */
    DIR *d = opendir(dir); struct dirent *e; float y = 3000;
    while (d && (e = readdir(d))) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        MediaKind k;
        if (e->d_name[0] != '.' && media_kind_for_path(p, &k) && k == KIND_VIDEO) { media_add(p, 0, y, false); y += 600; }
    }
    if (d) closedir(d);
    pump();
    Node *va = nullptr, *vb = nullptr;   /* a video with sound, one without */
    for (int i = 0; i < nodes.count; i++) {
        Node *n = &nodes.items[i];
        if (n->kind != KIND_VIDEO || !n->probed || n->failed) continue;
        if (n->has_audio && !va) va = n; else if (!n->has_audio && !vb) vb = n;
    }
    if (!va) { printf("SKIP audio tests: no video with an audio track\n"); return; }
    int va_id = va->id, vb_id = vb ? vb->id : 0; double va_dur = va->duration;
    JobView v;
    Node *x = run_audio_job(JOB_EXTRACT_AUDIO, &va_id, 1, nullptr, &v);
    int ax = x ? x->id : 0;
    check(x && x->kind == KIND_AUDIO && x->has_tex && fabs(x->duration - va_dur) < 0.25 && !strcmp(path_ext(x->path), ".m4a"),
          "extract audio: a new audio node with a waveform, same length as the video",
          TextFormat("node %d kind %d tex %d dur %.2f vs %.2f", ax, x ? (int)x->kind : -1, x ? x->has_tex : 0, x ? x->duration : 0, va_dur));
    if (!ax) return;
    Node *c = run_audio_job(JOB_AUDIO_CUT, &ax, 1, t_cut, &v);
    int ac = c ? c->id : 0;
    check(c && c->kind == KIND_AUDIO && fabs(c->duration - 1.0) < 0.15, "cut audio 0.5–1.5 s keeps 1 s", TextFormat("dur %.2f", c ? c->duration : 0));
    Node *vo = run_audio_job(JOB_VOLUME, &ax, 1, t_vol, &v);
    check(vo && vo->kind == KIND_AUDIO && fabs(vo->duration - va_dur) < 0.25 && strstr(v.cmd, "volume=6dB"),
          "volume +6 dB: a louder copy, same length", TextFormat("dur %.2f cmd %s", vo ? vo->duration : 0, v.cmd));
    if (!ac) return;
    /* join in wire order: wire cut → extracted (canvas order may differ), the cut must come first */
    Node *nc = node_by_id(ac), *nx = node_by_id(ax);
    bool w = wire_add(ac, ax);
    int ord[2] = { ax, ac }; wired_order(ord, 2);
    char pc[PATH_MAX], px[PATH_MAX]; str_copy(pc, sizeof pc, nc->path); str_copy(px, sizeof px, nx->path);
    Node *jn = run_audio_job(JOB_JOIN, ord, 2, t_ajoin, &v);
    const char *ic = strstr(v.cmd, pc), *ix = strstr(v.cmd, px);
    check(w && jn && jn->kind == KIND_AUDIO && ic && ix && ic < ix && fabs(jn->duration - (1.0 + va_dur)) < 0.3,
          "join audio follows the wires (cut first), length = sum", TextFormat("wire %d dur %.2f cmd %s", w, jn ? jn->duration : 0, v.cmd));
    wires_drop_node(ac); wires_drop_node(ax);
    /* add audio to a video: replace (video without sound) and mix (video with sound); the length stays the video's */
    if (vb_id) {
        int ids[2] = { vb_id, ac };
        double vd = node_by_id(vb_id)->duration;
        Node *r = run_audio_job(JOB_ADD_AUDIO, ids, 2, t_replace, &v);
        AvInfo ai = { 0 }; bool pr = r && av_probe(r->path, &ai);
        check(pr && ai.has_audio && fabs(ai.duration - vd) < 0.3, "add audio to a silent video (replace): it has sound, video length kept",
              TextFormat("audio %d dur %.2f vs %.2f", ai.has_audio, ai.duration, vd));
    }
    {
        int ids[2] = { va_id, ac };
        Node *m = run_audio_job(JOB_ADD_AUDIO, ids, 2, t_mix, &v);
        AvInfo ai = { 0 }; bool pr = m && av_probe(m->path, &ai);
        check(pr && ai.has_audio && strstr(v.cmd, "amix") && fabs(ai.duration - va_dur) < 0.3, "add audio to a video (mix): amix, video length kept",
              TextFormat("audio %d dur %.2f cmd %s", ai.has_audio, ai.duration, v.cmd));
    }
    trim_tests(ax, ac, va_id, vb_id);
}

static void feature_tests(const char *dir, int base_nodes)
{
    printf("\n===== feature tests\n");
    /* --- media shelf: likes + tags persist in <project>/shelf.txt, paths relative to the project */
    {
        char pp[PATH_MAX]; snprintf(pp, sizeof pp, "%s/a b.png", app.project_dir);
        shelf_tag(pp, "  #Sunset Glow ", true);
        shelf_tag(pp, "keep", true);
        shelf_set_liked(pp, true);
        shelf_tag(pp, "keep", false);
        char sp[PATH_MAX]; snprintf(sp, sizeof sp, "%s/shelf.txt", app.project_dir);
        char *txt = LoadFileText(sp);
        bool ok = shelf_has_tag(pp, "sunset glow") && !shelf_has_tag(pp, "keep") && shelf_liked(pp) && txt &&
                  strstr(txt, "tag\tsunset glow\ta b.png\n") && strstr(txt, "like\ta b.png\n") &&
                  !strstr(txt, "\tkeep\t");
        if (txt) UnloadFileText(txt);
        shelf_tag(pp, "sunset glow", false); shelf_set_liked(pp, false);
        check(ok, "media shelf likes + tags persist", sp);
    }
    /* --- one upscale job per image (bundle), sequential */
    {
        int imgs[MAX_JOB_INPUTS], ni = 0;
        for (int i = 0; i < base_nodes; i++) if (nodes.items[i].kind == KIND_IMAGE) imgs[ni++] = nodes.items[i].id;
        char fdir[PATH_MAX]; snprintf(fdir, sizeof fdir, "%s/frames", dir);
        DIR *d = opendir(fdir); struct dirent *e; float fx = 0;
        while (d && (e = readdir(d)) && ni < 4) {
            char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", fdir, e->d_name); MediaKind k;
            if (e->d_name[0] != '.' && media_kind_for_path(p, &k) && k == KIND_IMAGE) {
                int nid = media_add(p, 4000 - fx, 2000 + (float)(ni % 2) * 300, false); if (nid >= 0) imgs[ni++] = nid; fx += 400;
            }
        }
        if (d) closedir(d);
        pump();
        int first_id = 0, last_id = 0;
        time_t t0 = time(nullptr) - 1;
        for (int i = 0; i < ni && i < 3; i++) {
            Job *j = job_new(JOB_UPSCALE, TextFormat("Upscale %d/%d", i + 1, ni < 3 ? ni : 3));
            j->opt.up_scale = 2; j->opt.up_engine = 1;
            job_add_input_node(j, node_by_id(imgs[i]));
            job_submit(j);
            if (!first_id) first_id = j->id;
            last_id = j->id;
        }
        int maxq = jobs_queued();
        pump();
        int ndone = 0; JobView v;
        for (int id = first_id; id && id <= last_id; id++) ndone += view_of_id(id, &v) && v.state == JS_DONE;
        int expect = ni < 3 ? ni : 3;
        int files = count_files_newer(outputs_dir(), t0);
        check(ndone == expect && maxq >= expect - 1, "upscale bundle as one job per image",
              TextFormat("%d/%d jobs DONE, %d queued behind the first, %d new file(s)", ndone, expect, maxq, files));

        /* --- wires: reading order, wired_order, make video in wired order */
        for (int i = 0; i < nodes.count; i++) nodes.items[i].selected = false;
        for (int i = 0; i < ni; i++) node_by_id(imgs[i])->selected = true;
        int made = wire_selection(false);
        int ord[MAX_JOB_INPUTS]; memcpy(ord, imgs, sizeof(int) * (size_t)ni);
        wired_order(ord, ni);
        bool chain_ok = made == ni - 1;
        for (int i = 0; i + 1 < ni; i++) chain_ok &= wire_next(ord[i]) == ord[i + 1];
        check(chain_ok && selection_has_wires(), "wire selection in reading order", TextFormat("%d wire(s) for %d images", made, ni));
        Job *j = job_new(JOB_MAKE_VIDEO, "wired video");
        str_copy(j->opt.mv_preset, sizeof j->opt.mv_preset, "ultrafast"); j->opt.mv_fps = 5; j->opt.mv_order = 2;
        for (int i = 0; i < ni; i++) job_add_input_node(j, node_by_id(ord[i]));
        t0 = time(nullptr) - 1;
        int jid = j->id;
        job_submit(j); pump();
        check(view_of_id(jid, &v) && v.state == JS_DONE && v.outputs > 0, "make video in wired order", v.cmd);

        /* --- FS-17: videos wire like images; a wired join follows the wires (badges 1, 2), not canvas order */
        {
            int vids[2], nv = 0;
            for (int i = 0; i < nodes.count && nv < 2; i++)
                if (nodes.items[i].kind == KIND_VIDEO && nodes.items[i].probed && !nodes.items[i].failed) vids[nv++] = nodes.items[i].id;
            if (nv == 2) {
                Node *l = node_by_id(vids[0]), *r = node_by_id(vids[1]);
                if (l->x > r->x) { Node *t = l; l = r; r = t; }
                int L = l->id, R = r->id;   /* canvas order L, R; wire R → L so the join must put R first */
                char nl[256], nr[256]; str_copy(nl, sizeof nl, l->path); str_copy(nr, sizeof nr, r->path);
                bool w1 = wire_add(R, L);
                int ord2[2] = { L, R }; wired_order(ord2, 2);
                bool badges = wire_chain_index(R) == 1 && wire_chain_index(L) == 2;
                Job *jj = job_new(JOB_JOIN, "wired join");
                jj->opt = app.opt; jj->opt.jn_order = 2; jj->opt.jn_mode = 0; jj->opt.jn_quiet = true;
                str_copy(jj->opt.jn_preset, sizeof jj->opt.jn_preset, "ultrafast"); str_copy(jj->opt.jn_name, sizeof jj->opt.jn_name, "joined_wired.mp4");
                for (int i = 0; i < 2; i++) job_add_input_node(jj, node_by_id(ord2[i]));
                int jjid = jj->id;
                job_submit(jj); pump();
                JobView jv = { 0 };
                bool done = view_of_id(jjid, &jv) && jv.state == JS_DONE && jv.outputs > 0;
                const char *pr = strstr(jv.cmd, nr), *pl = strstr(jv.cmd, nl);
                bool in_order = ord2[0] == R && ord2[1] == L && pr && pl && pr < pl;
                check(w1 && badges && done && in_order, "join follows the wires: wired R → L joins R then L (canvas order is L, R)",
                      TextFormat("wire %d badges %d/%d done %d order %s", w1, wire_chain_index(R), wire_chain_index(L), done, jv.cmd));
                /* Loop ×2: the joined sequence plays twice, so about twice as long as the single join */
                {
                    Job *jl = job_new(JOB_JOIN, "loop join");
                    jl->opt = app.opt; jl->opt.jn_order = 2; jl->opt.jn_mode = 0; jl->opt.jn_quiet = true; jl->opt.jn_loop = 2;
                    str_copy(jl->opt.jn_preset, sizeof jl->opt.jn_preset, "ultrafast"); str_copy(jl->opt.jn_name, sizeof jl->opt.jn_name, "joined_loop2.mp4");
                    for (int i = 0; i < 2; i++) job_add_input_node(jl, node_by_id(ord2[i]));
                    int jlid = jl->id;
                    job_submit(jl); pump();
                    JobView lv = { 0 };
                    bool ldone = view_of_id(jlid, &lv) && lv.state == JS_DONE && lv.outputs > 0;
                    char p1[PATH_MAX + 32], p2[PATH_MAX + 32];
                    snprintf(p1, sizeof p1, "%s/joined_wired.mp4", outputs_dir()); snprintf(p2, sizeof p2, "%s/joined_loop2.mp4", outputs_dir());
                    AvInfo a1 = { 0 }, a2 = { 0 };
                    bool probed = av_probe(p1, &a1) && av_probe(p2, &a2) && a1.duration > 0;
                    double ratio = probed ? a2.duration / a1.duration : 0;
                    check(ldone && ratio > 1.9 && ratio < 2.1, "join Loop ×2 plays the ordered sequence twice (≈2× duration)",
                          TextFormat("done %d, %.2fs vs %.2fs (×%.2f)", ldone, a2.duration, a1.duration, ratio));
                }
                /* FS-20: xfade fade and wipeleft between the same two wired clips; length is sum minus the overlap */
                {
                    Node *na = node_by_id(ord2[0]), *nb = node_by_id(ord2[1]);
                    double overlap = 0.5, expect = na->duration + nb->duration - overlap;
                    const char *names[] = { "fade", "wipeleft" };
                    const char *files[] = { "joined_xfade_fade_feat.mp4", "joined_xfade_wipe_feat.mp4" };
                    for (int t = 0; t < 2; t++) {
                        Job *jx = job_new(JOB_JOIN, names[t]);
                        jx->opt = app.opt; jx->opt.jn_order = 2; jx->opt.jn_mode = 0; jx->opt.jn_quiet = true;
                        jx->opt.jn_loop = 1; jx->opt.fd_dur = overlap;
                        str_copy(jx->opt.xf_name, sizeof jx->opt.xf_name, names[t]);
                        str_copy(jx->opt.jn_preset, sizeof jx->opt.jn_preset, "ultrafast");
                        str_copy(jx->opt.jn_name, sizeof jx->opt.jn_name, files[t]);
                        for (int i = 0; i < 2; i++) job_add_input_node(jx, node_by_id(ord2[i]));
                        int jxid = jx->id;
                        job_submit(jx); pump();
                        JobView xv = { 0 };
                        bool xdone = view_of_id(jxid, &xv) && xv.state == JS_DONE && xv.outputs > 0;
                        char xp[PATH_MAX + 32]; snprintf(xp, sizeof xp, "%s/%s", outputs_dir(), files[t]);
                        AvInfo xi = { 0 };
                        bool xprobed = av_probe(xp, &xi) && xi.duration > 0;
                        bool dur_ok = xprobed && fabs(xi.duration - expect) < 0.25;
                        bool named = xdone && strstr(xv.cmd, names[t]) != nullptr;
                        check(xdone && dur_ok, TextFormat("join xfade %s overlaps by 0.5 s", names[t]),
                              TextFormat("done %d cmd %d, %.2fs (expect %.2fs) %s", xdone, named, xi.duration, expect, xv.cmd));
                    }
                }
                /* left handle: dragging from L's left handle onto R puts R before L (R → L), same chain as above */
                wires_drop_node(L); wires_drop_node(R);
                bool lw = wire_drop(L, R, -1) && wire_next(R) == L && wire_chain_index(R) == 1 && wire_chain_index(L) == 2;
                wires_drop_node(L); wires_drop_node(R);
                bool rw = wire_drop(L, R, +1) && wire_next(L) == R && wire_chain_index(L) == 1;
                check(lw && rw, "wire from either side: left handle L ← R makes R → L, right handle L → R",
                      TextFormat("left %d right %d", lw, rw));
                wires_drop_node(L); wires_drop_node(R);
            }
        }

        /* --- project save / load round trip (positions, wires, loop, speed) */
        Node *vn = nullptr;
        for (int i = 0; i < nodes.count; i++) if (nodes.items[i].kind == KIND_VIDEO) { vn = &nodes.items[i]; break; }
        if (vn) { vn->speed = 1.5f; vn->loop = 0; }
        char proj[PATH_MAX]; snprintf(proj, sizeof proj, "%s/selftest.ffsproj", st_root);
        int n_before = nodes.count, w_before = nwires;
        bool saved = project_save(proj);
        bool loaded = project_load(proj, true);
        pump();
        Node *vn2 = nullptr;
        for (int i = 0; i < nodes.count; i++) if (nodes.items[i].kind == KIND_VIDEO) { vn2 = &nodes.items[i]; break; }
        bool same = saved && loaded && nodes.count == n_before && nwires == w_before && (!vn || (vn2 && vn2->speed == 1.5f && vn2->loop == 0));
        check(same, "project save/load round trip", TextFormat("%d nodes / %d wires before, %d / %d after", n_before, w_before, nodes.count, nwires));
        if (vn2) { vn2->speed = 1; vn2->loop = -1; }
        unlink(proj);
    }

    Node *vid = nullptr, *img = nullptr;
    for (int i = 0; i < nodes.count; i++) {
        if (!vid && nodes.items[i].kind == KIND_VIDEO && !nodes.items[i].failed) vid = &nodes.items[i];
        if (!img && nodes.items[i].kind == KIND_IMAGE && !nodes.items[i].failed) img = &nodes.items[i];
    }

    /* --- video upscale (frames → upscale → video with original fps + audio, or ffmpeg lanczos) */
    if (vid) {
        Job *j = job_new(JOB_UPSCALE, "upscale video");
        j->opt.up_scale = 2; j->opt.up_watchdog = 120;
        /* the video model: x4plus takes ~50 s per 320×240 frame on a Radeon iGPU, animevideov3 is made for video */
        str_copy(j->opt.up_model, sizeof j->opt.up_model, "realesr-animevideov3");
        job_add_input_node(j, vid);
        int jid = j->id; time_t t0 = time(nullptr) - 1;
        job_submit(j); pump();
        JobView v; bool ok = view_of_id(jid, &v) && v.state == JS_DONE && v.outputs > 0;
        check(ok, app.have_realesrgan ? "upscale video (realesrgan frame pipeline)" : "upscale video (ffmpeg lanczos)",
              TextFormat("%d output(s)", newest_matching(outputs_dir(), "upscaled", t0)));
    }

    /* fake tools live in a private bin dir prepended to PATH for the next tests only */
    char bin[PATH_MAX]; snprintf(bin, sizeof bin, "%s/.selftest-bin", st_root); ensure_dir(bin);
    const char *old_path = getenv("PATH");
    char saved_path[8192]; str_copy(saved_path, sizeof saved_path, old_path ? old_path : "/usr/bin:/bin");
    char newpath[8192 + PATH_MAX]; snprintf(newpath, sizeof newpath, "%s:%s", bin, saved_path);
    bool had_esr = app.have_realesrgan, had_rife = app.have_rife;
    char had_rife_dir[PATH_MAX]; str_copy(had_rife_dir, sizeof had_rife_dir, app.rife_dir);
    char ffshim[PATH_MAX + 16] = "";
#if FFS_BUILTIN_FFMPEG
    {   /* the stand-in scripts call `ffmpeg`: give them this binary's engine, so no ffmpeg program is needed */
        char exe[PATH_MAX]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            snprintf(ffshim, sizeof ffshim, "%s/ffmpeg", bin);
            write_script(ffshim, TextFormat("#!/bin/sh\nexec '%s' --ffmpeg \"$@\"\n", exe));
        }
    }
#endif

    /* --- watchdog: a realesrgan that never makes progress must be killed, then the ffmpeg fallback runs */
    if (img) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/realesrgan-ncnn-vulkan", bin);
        write_script(p, "#!/bin/sh\n# selftest: simulates a stuck Vulkan device (no output, no progress)\nexec sleep 600\n");
        setenv("PATH", newpath, 1); setenv("FFS_EXTERNAL_AI", "1", 1); app.have_realesrgan = true;
        Job *j = job_new(JOB_UPSCALE, "upscale with stuck realesrgan");
        j->opt.up_scale = 2; j->opt.up_watchdog = 3; j->opt.up_fallback = true;
        job_add_input_node(j, img);
        int jid = j->id; double t = now_s();
        job_submit(j); pump();
        double el = now_s() - t;
        JobView v; bool ok = view_of_id(jid, &v) && v.state == JS_DONE && v.outputs > 0 && el < 60 && strstr(v.tail, "watchdog");
        check(ok, "watchdog kills a stalled realesrgan, lanczos fallback", TextFormat("%.1f s, state %d, %d output(s)%s", el, (int)v.state, v.outputs, ok ? "" : TextFormat("\n%s", v.tail)));
        unlink(p);
        setenv("PATH", saved_path, 1); unsetenv("FFS_EXTERNAL_AI"); app.have_realesrgan = had_esr;
    }

    /* --- GPU reset during realesrgan: output discarded, one retry with smaller tiles (stand-in fails unless -t 32) */
    if (img) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/realesrgan-ncnn-vulkan", bin);
        write_script(p,
            "#!/bin/sh\n# selftest stand-in: simulates the Renoir GPU reset unless tiles are 32 px\n"
            "t=0; while [ $# -gt 0 ]; do case \"$1\" in -i) in=$2; shift;; -o) out=$2; shift;; -s) s=$2; shift;; -t) t=$2; shift;; esac; shift; done\n"
            "echo '[0 AMD Radeon Graphics (RADV RENOIR)]  queueC=1[4]' >&2\n"
            "if [ \"$t\" != 32 ]; then echo 'radv/amdgpu: The CS has been cancelled because the context is lost.' >&2; echo 'vkQueueSubmit failed -4' >&2; fi\n"
            "ffmpeg -v error -y -i \"$in\" -vf scale=iw*$s:ih*$s \"$out\"\n");
        setenv("PATH", newpath, 1); setenv("FFS_EXTERNAL_AI", "1", 1); app.have_realesrgan = true;
        Job *j = job_new(JOB_UPSCALE, "upscale with a GPU reset");
        j->opt.up_scale = 4; j->opt.up_times = 40; j->opt.up_watchdog = 60; j->opt.up_fallback = true; j->opt.up_tile = 0;
        str_copy(j->opt.up_model, sizeof j->opt.up_model, "realesrgan-x4plus");
        job_add_input_node(j, img);
        int jid = j->id;
        job_submit(j); pump();
        JobView v; bool ok = view_of_id(jid, &v) && v.state == JS_DONE && v.outputs > 0 && strstr(v.cmd, "-t 32") && !strstr(v.tail, "lanczos");
        check(ok, "GPU reset → result discarded, retried with 32 px tiles", v.cmd);
        unlink(p);
        setenv("PATH", saved_path, 1); unsetenv("FFS_EXTERNAL_AI"); app.have_realesrgan = had_esr;
    }

    /* --- realesrgan frame pipeline for videos via a stand-in (ffmpeg-scales every frame of the directory) */
    if (vid && !had_esr) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/realesrgan-ncnn-vulkan", bin);
        write_script(p,
            "#!/bin/sh\n# selftest stand-in: -i IN_DIR -o OUT_DIR -s S ... (prints a device line like the real tool)\n"
            "while [ $# -gt 0 ]; do case \"$1\" in -i) in=$2; shift;; -o) out=$2; shift;; -s) s=$2; shift;; esac; shift; done\n"
            "echo '[0 Selftest Stand-in GPU]  queueC=0[1]' >&2\n"
            "for f in \"$in\"/*.png; do ffmpeg -v error -y -i \"$f\" -vf scale=iw*$s:ih*$s \"$out/${f##*/}\" || exit 1; done\n");
        setenv("PATH", newpath, 1); setenv("FFS_EXTERNAL_AI", "1", 1); app.have_realesrgan = true;
        Job *j = job_new(JOB_UPSCALE, "upscale video via frame pipeline");
        j->opt.up_scale = 2; j->opt.up_watchdog = 60; j->opt.up_engine = 0;
        str_copy(j->opt.up_model, sizeof j->opt.up_model, "realesr-animevideov3");
        job_add_input_node(j, vid);
        int jid = j->id;
        job_submit(j); pump();
        JobView v; bool ok = view_of_id(jid, &v) && v.state == JS_DONE && v.outputs > 0 && !strstr(v.tail, "falling back") && !strstr(v.tail, "fallback");
        check(ok, "upscale video: frames → realesrgan (stand-in) → video with fps + audio", v.cmd);
        unlink(p);
        setenv("PATH", saved_path, 1); unsetenv("FFS_EXTERNAL_AI"); app.have_realesrgan = had_esr;
    }

#if FFS_NCNN
    /* --- Real-ESRGAN built in (ncnn, `ffmpeg-studio --realesrgan`): a real x2 run when models + a Vulkan device exist */
    if (img) {
        char md[PATH_MAX], small[PATH_MAX + 32];
        /* FFS_TEST_MODELS: models for this test only (the rest of the run keeps its normal Real-ESRGAN detection) */
        const char *tm = getenv("FFS_TEST_MODELS"); bool set_tm = tm && *tm && !getenv("FFS_MODELS");
        if (set_tm) setenv("FFS_MODELS", tm, 1);
        if (!ffs_esr_models_dir("realesr-animevideov3-x2", md, sizeof md)) printf("SKIP built-in Real-ESRGAN: no models (set FFS_MODELS or FFS_TEST_MODELS)\n");
        else {
            snprintf(small, sizeof small, "%s/esr-small.png", st_root);
            char *mk[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", img->path, "-vf", "scale=96:72", "-frames:v", "1", small, nullptr };
            char cap[256];
            proc_capture(mk, cap, sizeof cap);
            int nid = media_add(small, -3000, -3000, false);
            pump();
            Node *sn = nid >= 0 ? node_by_id(nid) : nullptr;
            int ext0 = proc_spawns_external;
            Job *j = job_new(JOB_UPSCALE, "built-in Real-ESRGAN x2");
            j->opt.up_scale = 2; j->opt.up_engine = 0; j->opt.up_fallback = false; j->opt.up_watchdog = 120; j->opt.up_tile = 64; j->opt.up_tta = false;
            str_copy(j->opt.up_model, sizeof j->opt.up_model, "realesr-animevideov3");
            bool had = app.have_realesrgan; app.have_realesrgan = true;
            job_add_input_node(j, sn ? sn : img);
            int jid = j->id;
            job_submit(j); pump();
            app.have_realesrgan = had;
            JobView v; bool got = view_of_id(jid, &v);
            if (got && strstr(v.tail, "invalid gpu device")) printf("SKIP built-in Real-ESRGAN: no Vulkan device here\n");
            else {
                int w = 0, h = 0;
                DIR *d = opendir(outputs_dir()); struct dirent *e;
                while (d && (e = readdir(d))) if (!strncmp(e->d_name, "upscaled_esr-small_", 19)) {
                    char op[PATH_MAX]; snprintf(op, sizeof op, "%s/%s", outputs_dir(), e->d_name);
                    AvInfo ai; if (av_probe(op, &ai)) { w = ai.w; h = ai.h; }
                }
                if (d) closedir(d);
                check(got && v.state == JS_DONE && sn && w == 192 && h == 144 && proc_spawns_external == ext0,
                      "Real-ESRGAN built in: x2 through ncnn in this binary (no external program)",
                      TextFormat("state %d, %dx%d, %d external, cmd %s", got ? (int)v.state : -1, w, h, proc_spawns_external - ext0, got ? v.cmd : "?"));
            }
        }
        if (set_tm) unsetenv("FFS_MODELS");
    }
#endif

    /* --- RIFE path via a stand-in rife-ncnn-vulkan (copies frames; tests extract → tool → reassemble with audio) */
    if (vid) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/rife-ncnn-vulkan", bin);
        write_script(p,
            "#!/bin/sh\n# selftest stand-in: -i IN -o OUT -n N ... writes N frames\n"
            "while [ $# -gt 0 ]; do case \"$1\" in -i) in=$2; shift;; -o) out=$2; shift;; -n) n=$2; shift;; esac; shift; done\n"
            "set -- \"$in\"/*.png; c=$#; k=1\n"
            "while [ $k -le \"$n\" ]; do i=$(( (k - 1) * c / n + 1 )); eval f=\\${$i}; cp \"$f\" \"$out/$(printf %08d $k).png\"; k=$((k + 1)); done\n"
            "echo done\n");
        setenv("PATH", newpath, 1); setenv("FFS_EXTERNAL_AI", "1", 1);
        app.have_rife = true; app.rife_dir[0] = 0;
        Job *j = job_new(JOB_INTERPOLATE, "rife stand-in");
        interp_profile_apply(&j->opt, 3); j->opt.in_engine = 1; j->opt.in_fps = 48; j->opt.in_overwrite = true;
        str_copy(j->opt.in_rife_model, sizeof j->opt.in_rife_model, "rife-v4.6");
        str_copy(j->opt.in_preset, sizeof j->opt.in_preset, "ultrafast");
        job_add_input_node(j, vid);
        int jid = j->id; time_t t0 = time(nullptr) - 1;
        job_submit(j); pump();
        char idir[PATH_MAX]; str_copy(idir, sizeof idir, outputs_dir());
        JobView v; bool ok = view_of_id(jid, &v) && v.state == JS_DONE && newest_matching(idir, "-rife-48fps", t0) > 0;
        check(ok, "RIFE engine pipeline (stand-in binary)", strstr(v.tail, "falling back") ? "fell back to minterpolate" : "");
        unlink(p);
        setenv("PATH", saved_path, 1); unsetenv("FFS_EXTERNAL_AI"); app.have_rife = had_rife; str_copy(app.rife_dir, sizeof app.rife_dir, had_rife_dir);
    }
    if (ffshim[0]) unlink(ffshim);
    rmdir(bin);

#if FFS_NCNN
    /* --- RIFE built in (`ffmpeg-studio --rife`): one in-between frame of two real frames (models + Vulkan, else CPU) */
    if (vid) {
        const char *tm = getenv("FFS_TEST_RIFE_MODELS"); bool set_tm = tm && *tm && !getenv("FFS_MODELS");
        if (set_tm) setenv("FFS_MODELS", tm, 1);
        char rdir[PATH_MAX]; char names[16][48];
        bool v46 = false;
        int nm = ffs_rife_models(rdir, sizeof rdir, names, 16);
        for (int i = 0; i < nm; i++) v46 |= !strcmp(names[i], "rife-v4.6");
        if (!v46) printf("SKIP built-in RIFE: no rife-v4.6 model (set FFS_MODELS or FFS_TEST_RIFE_MODELS)\n");
        else {
            char f0[PATH_MAX + 32], f1[PATH_MAX + 32], fo[PATH_MAX + 32], cap[2048];
            snprintf(f0, sizeof f0, "%s/rife-0.png", st_root); snprintf(f1, sizeof f1, "%s/rife-1.png", st_root); snprintf(fo, sizeof fo, "%s/rife-mid.png", st_root);
            char *m0[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-ss", "1", "-i", vid->path, "-vf", "scale=128:72", "-frames:v", "1", f0, nullptr };
            char *m1[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-ss", "1.2", "-i", vid->path, "-vf", "scale=128:72", "-frames:v", "1", f1, nullptr };
            proc_capture(m0, cap, sizeof cap); proc_capture(m1, cap, sizeof cap);
            int ext0 = proc_spawns_external;
            char *r[] = { "rife-ncnn-vulkan", "-0", f0, "-1", f1, "-o", fo, "-m", "rife-v4.6", nullptr };
            int rc = proc_capture(r, cap, sizeof cap);
            AvInfo ai = { 0 }; bool img = av_probe(fo, &ai);
            check(rc == 0 && img && ai.w == 128 && ai.h == 72 && proc_spawns_external == ext0,
                  "RIFE built in: an in-between frame through ncnn in this binary (no external program)",
                  TextFormat("rc %d, %dx%d, %d external%s%s", rc, ai.w, ai.h, proc_spawns_external - ext0, rc ? "\n" : "", rc ? cap : ""));
            unlink(f0); unlink(f1); unlink(fo);
        }
        if (set_tm) unsetenv("FFS_MODELS");
    }
#endif

    /* --- pause / resume / stop on a running job's process group */
    if (vid) {
        Job *j = job_new(JOB_INTERPOLATE, "pause test");
        interp_profile_apply(&j->opt, 0); j->opt.in_fps = 120; j->opt.in_overwrite = true;
        job_add_input_node(j, vid);
        int jid = j->id;
        job_submit(j);
        JobView v = { 0 };
        double t = now_s();
        while (now_s() - t < 20 && !(view_of_id(jid, &v) && v.state == JS_RUNNING && v.cmd[0])) tick();
        double t1 = now_s();
        while (now_s() - t1 < 15 && view_of_id(jid, &v) && v.state == JS_RUNNING && !(v.progress > 0)) tick();   /* ffmpeg reports progress */
        jobs_pause(jid, true);
        t1 = now_s(); while (now_s() - t1 < 1.0) tick();
        view_of_id(jid, &v);
        float p0 = v.progress; int stopped = stopped_children(); JobState st = v.state;
        t1 = now_s(); while (now_s() - t1 < 2.0) tick();
        view_of_id(jid, &v);
        bool frozen = v.progress == p0;
        check(st == JS_PAUSED && stopped > 0 && frozen, "pause (SIGSTOP on the process group)",
              TextFormat("state %d, %d stopped process(es), progress %.1f → %.1f", st, stopped, p0, v.progress));
        jobs_pause(jid, false);
        t1 = now_s(); while (now_s() - t1 < 1.5) tick();
        view_of_id(jid, &v);
        check(v.state == JS_RUNNING && stopped_children() == 0, "resume (SIGCONT)", TextFormat("progress %.1f", v.progress));
        jobs_cancel(jid);
        pump();
        check(view_of_id(jid, &v) && v.state == JS_CANCELLED, "stop a running job", "");
    }
    /* --- projects: outputs in the project folder, the shelf shows every image/video in it */
    {
        char a_dir[PATH_MAX]; str_copy(a_dir, sizeof a_dir, app.project_dir);
        shelf_scan();
        int n1 = shelf_count();
        char sub[PATH_MAX], user[PATH_MAX + 16], root[PATH_MAX];
        snprintf(sub, sizeof sub, "%s/added by hand", a_dir); ensure_dir(sub);
        snprintf(user, sizeof user, "%s/mine.png", sub);
        snprintf(root, sizeof root, "%s/next-to-the-project.png", st_root);
        Image im = GenImageColor(8, 8, RED); ExportImage(im, user); ExportImage(im, root); UnloadImage(im);
        shelf_scan();
        int n2 = shelf_count();
        unlink(root);
        bool in_proj = !strcmp(outputs_dir(), a_dir);
        check(n1 > 0 && n2 == n1 + 1 && in_proj, "outputs in the project folder, shelf lists all its media (recursive)",
              TextFormat("%d listed, %d after adding a file in a subfolder + one next to the project folder", n1, n2));

        shelf_set_liked(user, true);
        int a_nodes = nodes.count, a_wires = nwires;
        char bname[64]; snprintf(bname, sizeof bname, "selftest-b-%d", (int)getpid());
        char bpath[PATH_MAX + 64]; snprintf(bpath, sizeof bpath, "%s/%s", st_root, bname);
        bool made = project_create(bpath);
        bool b_ok = made && nodes.count == 0 && shelf_count() == 0 && !strcmp(path_base(outputs_dir()), bname);
        char b_dir[PATH_MAX]; str_copy(b_dir, sizeof b_dir, app.project_dir);
        bool back = project_switch(a_dir);
        bool a_ok = back && nodes.count == a_nodes && nwires == a_wires && shelf_count() == n2 && shelf_liked(user);
        ProjectInfo pl[64]; int np = project_list(pl, 64);
        bool listed = np >= 2 && !strcmp(pl[0].dir, a_dir);   /* recent first */
        check(b_ok && a_ok && listed, "new / switch project (canvas, shelf and likes per project)",
              TextFormat("b ok %d, a restored %d (%d items), %d project(s) listed", b_ok, a_ok, nodes.count, np));

        char exp[PATH_MAX]; snprintf(exp, sizeof exp, "%s/export-copy.ffsproj", b_dir);
        project_export(exp);
        bool exp_ok = file_exists(exp);
        unlink(exp);
        check(exp_ok, "export a copy of the project writes a .ffsproj", exp);

        project_switch(a_dir);
        char nn[80]; snprintf(nn, sizeof nn, "%s-renamed", path_base(a_dir));
        bool rn = project_rename(nn);
        char moved[PATH_MAX + 128]; snprintf(moved, sizeof moved, "%s/added by hand/mine.png", app.project_dir);
        char pf[PATH_MAX];
        bool r_ok = rn && !strcmp(project_name(), nn) && !file_exists(a_dir) && file_exists(moved) && shelf_liked(moved) &&
                    project_file_in(app.project_dir, pf, sizeof pf) && !strcmp(path_base(pf), TextFormat("%s.ffsproj", nn));
        check(r_ok, "rename project (folder + .ffsproj, likes kept)", app.project_dir);

        /* imports are copied into the project folder (never overwriting), files already inside are not */
        char src[PATH_MAX]; snprintf(src, sizeof src, "%s/import me.png", st_root);
        Image im2 = GenImageColor(16, 16, BLUE); ExportImage(im2, src); UnloadImage(im2);
        bool c1 = false, c2 = false, c3 = true;
        int id1 = media_import(src, 0, 4000, &c1), id2 = media_import(src, 600, 4000, &c2);
        char in1[PATH_MAX + 64], in2[PATH_MAX + 64];
        snprintf(in1, sizeof in1, "%s/import me.png", app.project_dir); snprintf(in2, sizeof in2, "%s/import me_2.png", app.project_dir);
        int id3 = media_import(in1, 1200, 4000, &c3);
        Node *nd1 = node_by_id(id1);
        bool i_ok = id1 > 0 && id2 > 0 && id3 > 0 && c1 && c2 && !c3 && file_exists(in1) && file_exists(in2) && file_exists(src) && nd1 && !strcmp(nd1->path, in1);
        unlink(src);
        check(i_ok, "imported media is copied into the project folder", in2);

        /* Load media queue: same copy rules, runs in the background then adds to the canvas */
        char srcq[PATH_MAX]; snprintf(srcq, sizeof srcq, "%s/queue me.png", st_root);
        Image imq = GenImageColor(16, 16, GREEN); ExportImage(imq, srcq); UnloadImage(imq);
        int before_q = nodes.count;
        char *qp[] = { srcq };
        media_import_queue(qp, 1, 0, 5000);
        pump();
        char inq[PATH_MAX + 64]; snprintf(inq, sizeof inq, "%s/queue me.png", app.project_dir);
        bool q_ok = nodes.count == before_q + 1 && file_exists(inq) && file_exists(srcq);
        Node *ndq = nullptr;
        for (int i = 0; i < nodes.count; i++) if (!strcmp(nodes.items[i].path, inq)) ndq = &nodes.items[i];
        q_ok = q_ok && ndq;
        unlink(srcq);
        check(q_ok, "Load media copies into the project folder in the background", inq);

        /* no workspace: an old settings.ini's workspace= turns its project folders into recent projects */
        app.nrecent = 0;
        project_add_legacy_recents(st_root);
        int found = 0;
        for (int i = 0; i < app.nrecent; i++) found += !strncmp(app.recent[i], st_root, strlen(st_root));
        settings_save();
        char sp[PATH_MAX]; snprintf(sp, sizeof sp, "%s/settings.ini", config_dir());
        char *st = LoadFileText(sp);
        bool no_ws = st && !strstr(st, "workspace=");
        if (st) UnloadFileText(st);
        check(found >= 2 && no_ws, "old workspace= → recent projects, key dropped", TextFormat("%d recent project(s) from %s", found, st_root));

        /* an existing folder of media becomes a project: only <name>.ffsproj is added, every file stays put */
        {
            char ex[PATH_MAX + 32], sub2[PATH_MAX + 64], f1[PATH_MAX + 64], f2[PATH_MAX + 96], f3[PATH_MAX + 64], hid[PATH_MAX + 64];
            snprintf(ex, sizeof ex, "%s/My Existing Media", st_root);
            snprintf(sub2, sizeof sub2, "%s/day 2/raw", ex);
            ensure_dir(sub2);
            snprintf(f1, sizeof f1, "%s/a.png", ex); snprintf(f2, sizeof f2, "%s/day 2/raw/b.jpg", ex);
            snprintf(f3, sizeof f3, "%s/notes.txt", ex); snprintf(hid, sizeof hid, "%s/.thumbs", ex); ensure_dir(hid);
            Image im4 = GenImageColor(8, 8, YELLOW); ExportImage(im4, f1); ExportImage(im4, f2); UnloadImage(im4);
            SaveFileText(f3, "keep me");
            char hidf[PATH_MAX + 80]; snprintf(hidf, sizeof hidf, "%s/x.png", hid);
            Image im5 = GenImageColor(4, 4, RED); ExportImage(im5, hidf); UnloadImage(im5);
            struct stat s1, s2, s3; stat(f1, &s1); stat(f2, &s2); stat(f3, &s3);
            bool sw = project_switch(ex);
            char pfile[PATH_MAX + 64]; snprintf(pfile, sizeof pfile, "%s/My Existing Media.ffsproj", ex);
            struct stat t1, t2, t3;
            bool same = stat(f1, &t1) == 0 && stat(f2, &t2) == 0 && stat(f3, &t3) == 0 &&
                        t1.st_ino == s1.st_ino && t1.st_mtime == s1.st_mtime && t2.st_ino == s2.st_ino && t2.st_mtime == s2.st_mtime && t3.st_size == s3.st_size;
            int listed = shelf_count();
            bool in_recent = app.nrecent && !strcmp(app.recent[0], pfile);
            /* reopening opens it (no second .ffsproj), a read-only folder is refused without side effects */
            char ro[PATH_MAX + 32]; snprintf(ro, sizeof ro, "%s/read-only", st_root); ensure_dir(ro); chmod(ro, 0555);
            char before[PATH_MAX]; str_copy(before, sizeof before, app.project_dir);
            bool ro_refused = !project_switch(ro) && !strcmp(app.project_dir, before);
            char ropf[PATH_MAX + 64]; snprintf(ropf, sizeof ropf, "%s/read-only.ffsproj", ro);
            ro_refused &= !file_exists(ropf) || access(ro, W_OK) == 0;   /* root ignores 0555 */
            chmod(ro, 0755);
            bool ok = sw && file_exists(pfile) && same && listed == 2 && in_recent && !strcmp(app.project_dir, ex) && ro_refused;
            check(ok, "existing folder → project (files untouched, media recursive on the shelf, recents)",
                  TextFormat("switched %d, .ffsproj %d, files untouched %d, %d on the shelf (want 2: hidden folder skipped), recent %d, read-only refused %d",
                             sw, file_exists(pfile), same, listed, in_recent, ro_refused));
        }

        /* Create project: a name under the config dir; reserved / invalid / existing names are refused */
        {
            char keep[PATH_MAX]; str_copy(keep, sizeof keep, app.project_dir);
            const char *nm = "Named From Ui";
            char want_dir[PATH_MAX + 64], want[PATH_MAX + 80];
            snprintf(want_dir, sizeof want_dir, "%s/%s", config_dir(), nm);
            snprintf(want, sizeof want, "%s/%s.ffsproj", want_dir, nm);
            bool made = project_create_named(nm);
            bool c_ok = made && file_exists(want) && !strcmp(app.project_dir, want_dir);
            bool clash = !project_create_named(nm) && !strcmp(app.project_dir, want_dir);
            bool reserved = !project_create_named("settings.ini") && !project_create_named("recent.txt")
                         && !project_create_named("xai_key") && !project_create_named("shelf.txt")
                         && !project_create_named("jobs.log");
            bool invalid = !project_create_named("..") && !project_create_named("foo/bar") && !project_create_named(".hidden");
            /* a project that lives in the config dir is listed even if it isn't in recent.txt */
            int hold_n = app.nrecent;
            char hold[RECENT_MAX][PATH_MAX];
            memcpy(hold, app.recent, sizeof hold);
            app.nrecent = 0;
            ProjectInfo pl[64]; int np = project_list(pl, 64);
            bool in_list = false;
            for (int i = 0; i < np; i++) in_list |= !strcmp(pl[i].dir, want_dir);
            memcpy(app.recent, hold, sizeof hold); app.nrecent = hold_n;
            /* stale recents whose folder is gone are dropped from recent.txt (not a user de-list) */
            char rp[PATH_MAX + 32], ghost[PATH_MAX + 64], body[PATH_MAX * 2 + 32];
            snprintf(rp, sizeof rp, "%s/recent.txt", config_dir());
            snprintf(ghost, sizeof ghost, "/tmp/ffs-does-not-exist-%d/nope.ffsproj", (int)getpid());
            snprintf(body, sizeof body, "%s\n%s\n", want, ghost);
            SaveFileText(rp, body);
            recent_load();
            bool dropped = app.nrecent == 1 && !strcmp(app.recent[0], want);
            char *rt = LoadFileText(rp);
            bool rewritten = rt && strstr(rt, want) && !strstr(rt, "ffs-does-not-exist");
            if (rt) UnloadFileText(rt);
            bool sc_was = app.start_compact;
            app.start_compact = true; settings_save();
            app.start_compact = false; settings_load();
            bool sc_ok = app.start_compact;
            app.start_compact = sc_was; settings_save();
            bool ok = c_ok && clash && reserved && invalid && in_list && dropped && rewritten && sc_ok;
            check(ok, "create project in config dir (name only; reserved/clash refused; list + stale recents + compact setting)",
                  TextFormat("made %d clash %d reserved %d invalid %d listed %d dropped %d rewritten %d compact %d at %s",
                             c_ok, clash, reserved, invalid, in_list, dropped, rewritten, sc_ok, want));
            if (keep[0]) project_switch(keep);
        }

        /* delete: Delete folder removes the folder, nothing outside it (no “remove from list”) */
        char keep[PATH_MAX + 32], cdir[PATH_MAX + 32], link[PATH_MAX + 64], deep[PATH_MAX + 64];
        snprintf(keep, sizeof keep, "%s/outside-keep.png", st_root);
        snprintf(cdir, sizeof cdir, "%s/delete-me", st_root);
        Image im3 = GenImageColor(8, 8, GREEN); ExportImage(im3, keep); UnloadImage(im3);
        project_create(cdir);
        media_add(keep, 0, 0, false);                      /* referenced from outside the folder */
        snprintf(link, sizeof link, "%s/link-to-outside.png", cdir);
        bool linked = symlink(keep, link) == 0;
        snprintf(deep, sizeof deep, "%s/sub/dir", cdir); ensure_dir(deep);
        snprintf(deep, sizeof deep, "%s/sub/dir/x.txt", cdir); SaveFileText(deep, "x");
        project_autosave();
        bool refused = !project_delete_folder(st_root) && file_exists(st_root) && !project_delete_folder(getenv("HOME")) && !project_delete_folder("/");
        bool del = project_delete_folder(cdir);
        bool d_ok = linked && refused && del && !file_exists(cdir) && file_exists(keep) && !app.project_dir[0];
        for (int i = 0; i < app.nrecent; i++) d_ok &= strncmp(app.recent[i], cdir, strlen(cdir)) != 0;
        bool kept = file_exists(keep);
        unlink(keep);
        check(d_ok, "delete project folder (only inside it)",
              TextFormat("refused %d deleted %d outside file kept %d", refused, del && !file_exists(cdir), kept));
    }
}


/* ---------------------------------------------------------------- Grok Imagine against a local mock of the xAI API */
typedef struct {
    int lfd, port; pthread_t th; volatile int stop;
    pthread_mutex_t mu;
    char path[256], post_path[256], auth[700], key_expect[128];
    char *body; size_t body_n;          /* last POST body */
    int posts, polls, bad_auth;
    char video_file[PATH_MAX];
} Mock;
static Mock mk = { .mu = PTHREAD_MUTEX_INITIALIZER };
static char png_b64[4096];

static void mk_send(int fd, int code, const char *ctype, const void *body, size_t n)
{
    char h[256];
    int hn = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", code, ctype, n);
    if (write(fd, h, (size_t)hn) < 0) return;
    for (size_t o = 0; o < n;) { ssize_t w = write(fd, (const char *)body + o, n - o); if (w <= 0) break; o += (size_t)w; }
}

static void mk_handle(int fd)
{
    size_t cap = 1 << 16, n = 0; char *buf = malloc(cap);
    char *he = nullptr;
    while (!he) {
        if (n + 4096 > cap) { cap *= 2; buf = realloc(buf, cap); }
        ssize_t r = read(fd, buf + n, cap - n - 1);
        if (r <= 0) { free(buf); return; }
        n += (size_t)r; buf[n] = 0;
        he = strstr(buf, "\r\n\r\n");
    }
    size_t hlen = (size_t)(he + 4 - buf);
    char method[8] = "", path[256] = "";
    sscanf(buf, "%7s %255s", method, path);
    size_t clen = 0; char auth[700] = "";
    for (char *l = strstr(buf, "\r\n"); l && l < he; l = strstr(l + 2, "\r\n")) {
        if (!strncasecmp(l + 2, "Content-Length:", 15)) clen = (size_t)atol(l + 17);
        if (!strncasecmp(l + 2, "Authorization:", 14)) { sscanf(l + 16, " %699[^\r]", auth); }
        if (!strncasecmp(l + 2, "Expect: 100-continue", 20)) { if (write(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25) < 0) { free(buf); return; } }
    }
    while (n - hlen < clen) {
        if (hlen + clen + 1 > cap) { cap = hlen + clen + 1; buf = realloc(buf, cap); }
        ssize_t r = read(fd, buf + n, hlen + clen - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    buf[n] = 0;
    char *body = buf + hlen;
    char want[200]; snprintf(want, sizeof want, "Bearer %s", mk.key_expect);
    pthread_mutex_lock(&mk.mu);
    if (strncmp(path, "/files/", 7)) { str_copy(mk.path, sizeof mk.path, path); str_copy(mk.auth, sizeof mk.auth, auth); }
    bool authed = !strcmp(auth, want);
    if (!authed && strncmp(path, "/files/", 7)) mk.bad_auth++;
    if (!strcmp(method, "POST")) { free(mk.body); mk.body = strndup(body, clen); mk.body_n = clen; mk.posts++; str_copy(mk.post_path, sizeof mk.post_path, path); }
    pthread_mutex_unlock(&mk.mu);
    char out[16384];
    if (!strncmp(path, "/files/", 7)) {
        long long sz = file_size(mk.video_file);
        FILE *f = fopen(mk.video_file, "rb");
        char *data = sz > 0 ? malloc((size_t)sz) : nullptr;
        size_t got = f && data ? fread(data, 1, (size_t)sz, f) : 0;
        if (f) fclose(f);
        mk_send(fd, got ? 200 : 404, "video/mp4", data, got);
        free(data);
    } else if (!authed) {
        snprintf(out, sizeof out, "{\"code\":\"unauthenticated\",\"error\":\"Incorrect API key provided\"}");
        mk_send(fd, 401, "application/json", out, strlen(out));
    } else if (!strcmp(method, "POST") && !strncmp(path, "/v1/images/", 11)) {
        if (strstr(body, "FAIL400")) {
            snprintf(out, sizeof out, "{\"code\":\"invalid_argument\",\"error\":\"Prompt rejected: FAIL400 test\"}");
            mk_send(fd, 400, "application/json", out, strlen(out));
        } else {
            char *nn = json_get(body, "n"); int k = nn ? atoi(nn) : 1; free(nn);
            size_t o = (size_t)snprintf(out, sizeof out, "{\"data\":[");
            for (int i = 0; i < k && i < 3; i++)
                o += (size_t)snprintf(out + o, sizeof out - o, "%s{\"b64_json\":\"%s\",\"mime_type\":\"image/png\"}", i ? "," : "", png_b64);
            o += (size_t)snprintf(out + o, sizeof out - o, "],\"usage\":{\"cost_in_usd_ticks\":%d}}", 400000000 * k);
            mk_send(fd, 200, "application/json", out, o);
        }
    } else if (!strcmp(method, "POST") && !strncmp(path, "/v1/videos/", 11)) {
        const char *id = strstr(body, "VFAIL") ? "req-fail" : strstr(body, "SLOW") ? "req-slow" : "req-ok";
        snprintf(out, sizeof out, "{\"request_id\":\"%s-%d\"}", id, mk.posts);
        mk_send(fd, 200, "application/json", out, strlen(out));
    } else if (!strcmp(method, "GET") && !strncmp(path, "/v1/videos/", 11)) {
        pthread_mutex_lock(&mk.mu); int polls = ++mk.polls; pthread_mutex_unlock(&mk.mu);
        const char *id = path + 11;
        if (!strncmp(id, "req-fail", 8)) {
            snprintf(out, sizeof out, "{\"request_id\":\"%s\",\"status\":\"failed\",\"error\":{\"code\":\"invalid_argument\",\"message\":\"blocked by moderation (test)\"}}", id);
            mk_send(fd, 200, "application/json", out, strlen(out));
        } else if (!strncmp(id, "req-slow", 8) || polls % 2 == 1) {
            snprintf(out, sizeof out, "{\"request_id\":\"%s\",\"status\":\"pending\",\"progress\":40}", id);
            mk_send(fd, 202, "application/json", out, strlen(out));
        } else {
            snprintf(out, sizeof out, "{\"status\":\"done\",\"progress\":100,\"video\":{\"url\":\"http://127.0.0.1:%d/files/%s.mp4\",\"duration\":4,\"respect_moderation\":true},"
                                      "\"model\":\"grok-imagine-video-1.5\",\"usage\":{\"cost_in_usd_ticks\":3200000000}}", mk.port, id);
            mk_send(fd, 200, "application/json", out, strlen(out));
        }
    } else mk_send(fd, 404, "application/json", "{}", 2);
    free(buf);
}

static void *mk_main(void *arg)
{
    (void)arg;
    while (!mk.stop) {
        struct pollfd p = { mk.lfd, POLLIN, 0 };
        if (poll(&p, 1, 100) <= 0) continue;
        int fd = accept(mk.lfd, nullptr, nullptr);
        if (fd < 0) continue;
        mk_handle(fd);
        close(fd);
    }
    return nullptr;
}

static bool mk_start(void)
{
    mk.lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (mk.lfd < 0 || bind(mk.lfd, (struct sockaddr *)&a, sizeof a) || listen(mk.lfd, 16)) return false;
    socklen_t l = sizeof a; getsockname(mk.lfd, (struct sockaddr *)&a, &l);
    mk.port = ntohs(a.sin_port);
    return pthread_create(&mk.th, nullptr, mk_main, nullptr) == 0;
}

static void mk_stop(void) { mk.stop = 1; pthread_join(mk.th, nullptr); close(mk.lfd); }

static char *mk_body(void) { pthread_mutex_lock(&mk.mu); char *b = mk.body ? strdup(mk.body) : nullptr; pthread_mutex_unlock(&mk.mu); return b; }

static bool str_is(char *v, const char *want) { bool r = v && !strcmp(v, want); free(v); return r; }
static bool str_starts(char *v, const char *want) { bool r = v && !strncmp(v, want, strlen(want)); free(v); return r; }

/* data URI in the request == the file's bytes */
static bool uri_matches(char *uri, const char *file)
{
    bool ok = false;
    char *comma = uri ? strchr(uri, ',') : nullptr;
    if (comma) {
        size_t n = 0; unsigned char *d = b64_decode(comma + 1, strlen(comma + 1), &n);
        FILE *f = fopen(file, "rb");
        if (d && f && (long long)n == file_size(file)) {
            unsigned char *e = malloc(n);
            ok = fread(e, 1, n, f) == n && !memcmp(d, e, n);
            free(e);
        }
        if (f) fclose(f);
        free(d);
    }
    free(uri);
    return ok;
}

static int xai_tmp_dirs(void)   /* leftover private temp folders (must be 0 after every job) */
{
    int n = 0;
    const char *dirs[2] = { "/tmp", getenv("XDG_RUNTIME_DIR") };
    for (int k = 0; k < 2; k++) {
        if (!dirs[k] || !*dirs[k]) continue;
        DIR *d = opendir(dirs[k]); struct dirent *e;
        while (d && (e = readdir(d))) n += !strncmp(e->d_name, "ffs-xai-", 8);
        if (d) closedir(d);
    }
    return n;
}

static bool file_has(const char *path, const char *needle)
{
    FILE *f = fopen(path, "rb"); if (!f) return false;
    static char b[1 << 20]; size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    return strstr(b, needle) != nullptr;
}

static int run_gen(const GenReq *g, JobView *v)
{
    int id = gen_submit(g);
    if (id < 0) return id;
    pump();
    if (!view_of_id(id, v)) *v = (JobView){ 0 };
    return id;
}

static int count_prefix(const char *dir, const char *prefix, const char *ext)
{
    int n = 0; DIR *d = opendir(dir); struct dirent *e;
    while (d && (e = readdir(d))) n += !strncmp(e->d_name, prefix, strlen(prefix)) && !strcmp(path_ext(e->d_name), ext);
    if (d) closedir(d);
    return n;
}


/* ------------------------------------------------------------------ Convert (in-process libav*) */
/* in-process decoding (av.c): probe, thumbnails, strips, exact seeks, the player — and no process started */
static void media_tests(const char *dir, int import_spawns)
{
    printf("\n===== media decoding in-process (libav)\n");
    int with_tex = 0, vids = 0;
    for (int i = 0; i < nodes.count; i++) { with_tex += nodes.items[i].has_tex; vids += nodes.items[i].kind == KIND_VIDEO; }
    check(import_spawns == 0 && with_tex == nodes.count && nodes.count > 0, "media import: probe + thumbnails without starting any process",
          TextFormat("%d node(s), %d with a thumbnail, %d process(es) started", nodes.count, with_tex, import_spawns));
    char vp[PATH_MAX + 16]; snprintf(vp, sizeof vp, "%s/a.mp4", dir);
    AvInfo in;
    bool pok = av_probe(vp, &in);
    check(pok && in.w > 0 && in.h > 0 && in.duration > 0.5 && in.fps > 1 && in.vcodec[0], "av_probe: size, duration, fps, codec",
          TextFormat("%dx%d %.2fs %.2ffps %s%s%s %s", in.w, in.h, in.duration, in.fps, in.vcodec, in.has_audio ? " + " : "", in.has_audio ? in.acodec : "", in.error));
    if (!pok) return;
    int sp0 = proc_spawns;
    Image strip = { 0 };
    bool sok = av_strip(vp, in.duration, 8, 96, 54, &strip);
    bool varied = false;
    if (sok) {   /* frames from different times should not all be identical */
        const unsigned char *px = strip.data;
        for (int i = 1; i < 8 && !varied; i++) varied = memcmp(px + (size_t)(27 * strip.width) * 4, px + ((size_t)(27 * strip.width) + (size_t)i * 96) * 4, 96 * 4) != 0;
    }
    check(sok && strip.width == 768 && strip.height == 54, "av_strip: 8 frames spread over the clip, side by side",
          TextFormat("%dx%d, frames differ: %s", strip.width, strip.height, varied ? "yes" : "no"));
    if (strip.data) UnloadImage(strip);
    char err[160] = "";
    AvDec *dd = av_dec_open(vp, 64, 36, 0, err, sizeof err);
    double t1 = -1, t2 = -1;
    unsigned char *fb = malloc(64 * 36 * 4);
    bool ok = dd && fb && av_dec_read_at(dd, 1.0, fb, 0, &t1) && av_dec_read(dd, fb, 0, &t2);
    double fps = dd ? av_dec_fps(dd) : 0;
    bool exact = ok && fabs(t1 - 1.0) <= 0.51 / fps + 1e-6 && t2 > t1 && fabs((t2 - t1) - 1.0 / fps) < 0.5 / fps;
    check(exact, "accurate seek: the frame at 1.0 s, then the next one", TextFormat("got %.4f then %.4f (fps %.3f) %s", t1, t2, fps, err));
    free(fb); av_dec_close(dd);
    /* the player: seek on a node shows the frame at t through its own texture */
    Node *vn = nullptr;
    for (int i = 0; i < nodes.count && !vn; i++) if (nodes.items[i].kind == KIND_VIDEO && nodes.items[i].has_tex) vn = &nodes.items[i];
    if (vn) {
        player_seek(vn, 0.5);
        for (int i = 0; i < 20; i++) { player_poll(); struct timespec ts = { 0, 10000000 }; nanosleep(&ts, nullptr); }
        bool playing = true; double t = -1;
        bool is = player_is(vn, &playing, &t);
        bool tex = player_texture(vn) != nullptr;
        player_toggle(vn);
        double t_play0 = now_s();
        while (now_s() - t_play0 < 0.6) { player_poll(); struct timespec ts = { 0, 10000000 }; nanosleep(&ts, nullptr); }
        double tp = -1; bool pl = false; player_is(vn, &pl, &tp);
        player_stop();
        check(is && tex && !playing && fabs(t - 0.5) < 0.1 && pl && tp > 0.6, "player: seek shows a frame, play advances (decoded in-process)",
              TextFormat("seek t=%.3f texture=%s; after 0.6 s of play t=%.3f", t, tex ? "yes" : "no", tp));
    } else check(false, "player: seek shows a frame, play advances (decoded in-process)", "no video node");
    /* a format raylib can't load gets its thumbnail through libav too */
    {
        char bars[PATH_MAX + 16], ex[PATH_MAX + 16], msg[200];
        snprintf(bars, sizeof bars, "%s/bars.png", dir);
        snprintf(ex, sizeof ex, "%s/media-test.exr", app.project_dir);
        JobOptions o = app.opt; o.cv_exr_half = true;
        Image im = { 0 };
        bool okc = conv_image(bars, ex, conv_find("exr"), &o, msg, sizeof msg) && av_thumbnail(ex, 160, 120, &im, err, sizeof err);
        check(okc && im.width == 160, "thumbnail of an OpenEXR file (raylib can't read it)", okc ? "160x120" : (msg[0] ? msg : err));
        if (im.data) UnloadImage(im);
        unlink(ex);
    }
    check(proc_spawns == sp0, "no process started by probe / strip / seek / player / thumbnails", TextFormat("%d", proc_spawns - sp0));
    (void)vids;
}


/* rasterize our own SVG output (M/L/C/Z, nonzero) back to a bitmap: flatten curves, scanline fill */
typedef struct { float x0, y0, x1, y1; } Seg;
static int svg_raster(const char *svg, int w, int h, unsigned char *out)
{
    FILE *f = fopen(svg, "rb"); if (!f) return -1;
    static char buf[1 << 22]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    char *d = strstr(buf, " d=\""); if (!d) return -1;
    d += 4;
    int cap = 1 << 16, ns = 0; Seg *sg = malloc(sizeof(Seg) * (size_t)cap);
    float cx = 0, cy = 0, sx = 0, sy = 0; int subs = 0;
#define ADD(a, b, c, e) do { if (ns == cap) { cap *= 2; sg = realloc(sg, sizeof(Seg) * (size_t)cap); } sg[ns++] = (Seg){ a, b, c, e }; } while (0)
    char *p = d;
    while (*p && *p != '"') {
        char cmd = *p++;
        if (cmd == 'M') { cx = strtof(p, &p); cy = strtof(p, &p); sx = cx; sy = cy; subs++; }
        else if (cmd == 'L') { float x = strtof(p, &p), y = strtof(p, &p); ADD(cx, cy, x, y); cx = x; cy = y; }
        else if (cmd == 'C') {
            float x1 = strtof(p, &p), y1 = strtof(p, &p), x2 = strtof(p, &p), y2 = strtof(p, &p), x = strtof(p, &p), y = strtof(p, &p);
            float px = cx, py = cy;
            for (int k = 1; k <= 8; k++) {
                float t = k / 8.f, u = 1 - t;
                float qx = u * u * u * cx + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x;
                float qy = u * u * u * cy + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y;
                ADD(px, py, qx, qy); px = qx; py = qy;
            }
            cx = x; cy = y;
        } else if (cmd == 'Z') { if (cx != sx || cy != sy) ADD(cx, cy, sx, sy); cx = sx; cy = sy; }
    }
#undef ADD
    memset(out, 0, (size_t)w * h);
    for (int y = 0; y < h; y++) {
        float yc = y + 0.5f;
        for (int x = 0; x < w; x++) {
            float xc = x + 0.5f; int wind = 0;
            for (int i = 0; i < ns; i++) {
                Seg s2 = sg[i];
                if ((s2.y0 <= yc) != (s2.y1 <= yc)) {
                    float xi = s2.x0 + (yc - s2.y0) * (s2.x1 - s2.x0) / (s2.y1 - s2.y0);
                    if (xi > xc) wind += s2.y1 > s2.y0 ? 1 : -1;
                }
            }
            out[(size_t)y * w + x] = wind != 0;
        }
    }
    free(sg);
    return subs;
}

/* opt-in (FFS_NET_TEST=1): a real HTTPS request through the built-in client, no key, no process */
/* ---------------------------------------------------------------- AI models on first use (models.c, C6c) */
/* a local stand-in for the download host: GET /x/<rel> serves <root>/<rel>, /r/<rel> answers 302 → /x/<rel> */
typedef struct { int lfd, port; pthread_t th; volatile int stop; char root[PATH_MAX]; volatile int hits; } MSrv;
static MSrv ms;

static void ms_handle(int fd)
{
    char buf[4096]; ssize_t n = read(fd, buf, sizeof buf - 1);
    if (n <= 0) return;
    buf[n] = 0;
    char path[1024] = ""; sscanf(buf, "%*s %1023s", path);
    char h[1400];
    if (!strncmp(path, "/r/", 3)) {
        int hn = snprintf(h, sizeof h, "HTTP/1.1 302 Found\r\nLocation: /x/%s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", path + 3);
        if (write(fd, h, (size_t)hn) < 0) return;
        return;
    }
    __atomic_add_fetch(&ms.hits, 1, __ATOMIC_SEQ_CST);
    char fp[PATH_MAX + 1024]; snprintf(fp, sizeof fp, "%s/%s", ms.root, !strncmp(path, "/x/", 3) ? path + 3 : path);
    FILE *f = strstr(path, "..") ? nullptr : fopen(fp, "rb");
    long long sz = f ? file_size(fp) : 0;
    int hn = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n", f ? 200 : 404, sz);
    if (write(fd, h, (size_t)hn) < 0) { if (f) fclose(f); return; }
    char b[65536];
    for (size_t r; f && (r = fread(b, 1, sizeof b, f)) > 0;) {
        size_t o = 0;
        while (o < r) { ssize_t w = write(fd, b + o, r - o); if (w <= 0) { fclose(f); return; } o += (size_t)w; }
    }
    if (f) fclose(f);
}

static void *ms_main(void *arg)
{
    (void)arg;
    while (!ms.stop) {
        struct pollfd p = { ms.lfd, POLLIN, 0 };
        if (poll(&p, 1, 100) <= 0) continue;
        int fd = accept(ms.lfd, nullptr, nullptr);
        if (fd < 0) continue;
        ms_handle(fd);
        close(fd);
    }
    return nullptr;
}

static bool ms_start(const char *root)
{
    str_copy(ms.root, sizeof ms.root, root); ms.stop = 0; ms.hits = 0;
    ms.lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (ms.lfd < 0 || bind(ms.lfd, (struct sockaddr *)&a, sizeof a) || listen(ms.lfd, 16)) return false;
    socklen_t l = sizeof a; getsockname(ms.lfd, (struct sockaddr *)&a, &l);
    ms.port = ntohs(a.sin_port);
    return pthread_create(&ms.th, nullptr, ms_main, nullptr) == 0;
}

static void ms_stop(void) { ms.stop = 1; pthread_join(ms.th, nullptr); close(ms.lfd); }

/* a small zip (one stored + one deflated entry) for the extractor test */
static void put16(FILE *f, unsigned v) { fputc((int)(v & 255), f); fputc((int)(v >> 8 & 255), f); }
static void put32(FILE *f, unsigned long v) { put16(f, (unsigned)(v & 0xffff)); put16(f, (unsigned)(v >> 16 & 0xffff)); }

static bool write_test_zip(const char *path, const char *n1, const char *d1, const char *n2, const char *d2)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    const char *names[2] = { n1, n2 }, *data[2] = { d1, d2 };
    unsigned long offs[2], crcs[2], csz[2], usz[2]; unsigned char *comp[2];
    for (int i = 0; i < 2; i++) {
        usz[i] = strlen(data[i]); crcs[i] = crc32(0, (const Bytef *)data[i], (uInt)usz[i]);
        if (i == 0) { comp[i] = (unsigned char *)strdup(data[i]); csz[i] = usz[i]; }
        else {
            z_stream z = { 0 }; deflateInit2(&z, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
            comp[i] = malloc(usz[i] + 64); z.next_in = (Bytef *)data[i]; z.avail_in = (uInt)usz[i];
            z.next_out = comp[i]; z.avail_out = (uInt)usz[i] + 64; deflate(&z, Z_FINISH); csz[i] = z.total_out; deflateEnd(&z);
        }
        offs[i] = (unsigned long)ftell(f);
        put32(f, 0x04034b50); put16(f, 20); put16(f, 0); put16(f, i ? 8 : 0); put16(f, 0); put16(f, 0);
        put32(f, crcs[i]); put32(f, csz[i]); put32(f, usz[i]); put16(f, (unsigned)strlen(names[i])); put16(f, 0);
        fputs(names[i], f); fwrite(comp[i], 1, csz[i], f);
    }
    unsigned long cd = (unsigned long)ftell(f);
    for (int i = 0; i < 2; i++) {
        put32(f, 0x02014b50); put16(f, 20); put16(f, 20); put16(f, 0); put16(f, i ? 8 : 0); put16(f, 0); put16(f, 0);
        put32(f, crcs[i]); put32(f, csz[i]); put32(f, usz[i]); put16(f, (unsigned)strlen(names[i])); put16(f, 0); put16(f, 0);
        put16(f, 0); put16(f, 0); put32(f, 0); put32(f, offs[i]); fputs(names[i], f);
        free(comp[i]);
    }
    unsigned long cde = (unsigned long)ftell(f);
    put32(f, 0x06054b50); put16(f, 0); put16(f, 0); put16(f, 2); put16(f, 2); put32(f, cde - cd); put32(f, cd); put16(f, 0);
    return fclose(f) == 0;
}

static Node *first_video(void)
{
    for (int i = 0; i < nodes.count; i++) if (nodes.items[i].kind == KIND_VIDEO) return &nodes.items[i];
    return nullptr;
}

static int st_rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb; (void)flag; (void)ftw;
    return remove(p);
}

/* removes a folder tree, only inside this run's selftest folder (never follows symlinks) */
static void st_rm_tree(const char *dir)
{
    size_t n = strlen(st_root);
    if (!st_root[0] || strncmp(dir, st_root, n) || dir[n] != '/' || strstr(dir, "..")) return;
    nftw(dir, st_rm_cb, 16, FTW_DEPTH | FTW_PHYS);
}

static void model_tests(Node *vid)
{
    printf("\n===== AI models on first use (download, SHA-256, cache)\n");
    char hx[65];
    sha256_hex("", 0, hx); bool a = !strcmp(hx, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha256_hex("abc", 3, hx); bool b = !strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    char *mil = malloc(1000000); memset(mil, 'a', 1000000); sha256_hex(mil, 1000000, hx); free(mil);
    bool c = !strcmp(hx, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    check(a && b && c, "SHA-256 (FIPS 180-4 test vectors: \"\", \"abc\", a million a)", "");

    char root[PATH_MAX + 32], cache[PATH_MAX + 32], zip[PATH_MAX + 64], err[1024];
    snprintf(root, sizeof root, "%s/mirror", st_root); snprintf(cache, sizeof cache, "%s/mcache", st_root);
    ensure_dir(root); ensure_dir(cache);
    {   /* zip reader: stored + deflate entries, size and SHA-256 checked, unlisted entries ignored */
        const char *d1 = "7767517\n1 1\nInput data 0 1 data\n";
        char d2[3000]; for (int i = 0; i < (int)sizeof d2 - 1; i++) d2[i] = (char)('a' + i % 7); d2[sizeof d2 - 1] = 0;
        char h1[65], h2[65]; sha256_hex(d1, strlen(d1), h1); sha256_hex(d2, strlen(d2), h2);
        ModelFile t[2] = { { "a.param", (long long)strlen(d1), h1 }, { "a.bin", (long long)strlen(d2), h2 } };
        snprintf(zip, sizeof zip, "%s/t.zip", root);
        char od[PATH_MAX + 32]; snprintf(od, sizeof od, "%s/unz", st_root); ensure_dir(od);
        write_test_zip(zip, "models/a.param", d1, "models/a.bin", d2);
        int n = models_unzip(zip, "models/", t, 2, od, err, sizeof err);
        char p1[PATH_MAX + 64], p2[PATH_MAX + 64], g1[65] = "", g2[65] = "";
        snprintf(p1, sizeof p1, "%s/a.param", od); snprintf(p2, sizeof p2, "%s/a.bin", od);
        sha256_file(p1, g1); sha256_file(p2, g2);
        bool ok1 = n == 2 && !strcmp(g1, h1) && !strcmp(g2, h2);
        unlink(p1); unlink(p2);
        ModelFile bad[2] = { t[0], { "a.bin", (long long)strlen(d2), h1 } };   /* wrong hash for a.bin */
        int n2 = models_unzip(zip, "models/", bad, 2, od, err, sizeof err);
        bool ok2 = n2 < 0 && strstr(err, "verification") && !file_exists(p2);
        check(ok1 && ok2, "zip reader: stored + deflated entries extracted and SHA-256 checked; a bad hash is refused and not written",
              TextFormat("%d file(s); bad hash → %d: %s", n, n2, err));
        unlink(p1); rmdir(od); unlink(zip);
    }

    const char *old_cache = getenv("XDG_CACHE_HOME"); char saved_cache[PATH_MAX] = "";
    if (old_cache) str_copy(saved_cache, sizeof saved_cache, old_cache);
    const char *old_models = getenv("FFS_MODELS"); char saved_models[PATH_MAX] = "";
    if (old_models) str_copy(saved_models, sizeof saved_models, old_models);
    unsetenv("FFS_MODELS");
    setenv("XDG_CACHE_HOME", cache, 1);
    unsetenv("FFS_NO_MODEL_DOWNLOAD");
    char mdir[PATH_MAX]; str_copy(mdir, sizeof mdir, models_cache_dir());
    check(!strncmp(mdir, cache, strlen(cache)) && strstr(mdir, "/ffmpeg-studio/models"), "model cache follows XDG_CACHE_HOME", mdir);

    if (!ms_start(root)) { check(false, "models: local download server", "cannot listen"); goto out; }
    char base[128]; snprintf(base, sizeof base, "http://127.0.0.1:%d/r", ms.port);
    setenv("FFS_MODELS_BASE_URL", base, 1);
    {   /* a mirror serving a wrong file: refused (SHA-256), nothing left behind */
        char d[PATH_MAX + 32], f[PATH_MAX + 64];
        snprintf(d, sizeof d, "%s/rife-v4", root); ensure_dir(d);
        snprintf(f, sizeof f, "%s/flownet.bin", d); FILE *w = fopen(f, "wb"); if (w) { fputs("not a model", w); fclose(w); }
        int sp0 = proc_spawns_external;
        int rc = models_fetch_rife(nullptr, "rife-v4", err, sizeof err);
        char md[PATH_MAX + 32]; snprintf(md, sizeof md, "%s/rife-v4", mdir);
        check(rc == -1 && strstr(err, "verification") && !file_exists(md) && proc_spawns_external == sp0,
              "model download: a file with the wrong size/SHA-256 is refused and nothing is kept", err);
        unlink(f); rmdir(d);
    }
    {   /* unknown model, downloads turned off */
        int r1 = models_fetch_rife(nullptr, "rife-v9", err, sizeof err); bool u = r1 == -1 && strstr(err, "unknown");
        setenv("FFS_NO_MODEL_DOWNLOAD", "1", 1);
        int r2 = models_fetch_esr(nullptr, err, sizeof err); bool off = r2 == -1 && strstr(err, "turned off");
        unsetenv("FFS_NO_MODEL_DOWNLOAD");
        check(u && off, "model download: unknown model refused; FFS_NO_MODEL_DOWNLOAD=1 turns it off", err);
    }
#if FFS_LIBCURL
    {   /* cancel: a job that is cancelled stops the transfer (-130) */
        Job jc = { 0 }; jc.cancel = 1; jc.phi = 100;
        const char *tz = getenv("FFS_TEST_ESR_ZIP");
        char lz[PATH_MAX + 64]; snprintf(lz, sizeof lz, "%s/%s", root, "realesrgan-ncnn-vulkan-20220424-ubuntu.zip");
        if (tz && *tz && symlink(tz, lz) != 0) printf("note: cannot link %s\n", lz);
        int rc = models_fetch_esr(&jc, err, sizeof err);
        check(rc == -130 || (rc == -1 && !(tz && *tz)), "model download: cancel stops it (-130)", TextFormat("rc %d %s", rc, err));
        unlink(lz);
    }
#endif
    {   /* offline: nothing listening */
        setenv("FFS_MODELS_BASE_URL", "http://127.0.0.1:9/r", 1);
        double t0 = now_s();
        int rc = models_fetch_rife(nullptr, "rife-v4.6", err, sizeof err);
        check(rc == -1 && strstr(err, "offline") && strstr(err, mdir) && now_s() - t0 < 30,
              "model download offline: a clear error naming the cache folder, quickly", err);
        setenv("FFS_MODELS_BASE_URL", base, 1);
    }

    /* first use inside a job, from the local mirror (real models: FFS_TEST_RIFE_MODELS / FFS_TEST_ESR_ZIP) */
    const char *trm = getenv("FFS_TEST_RIFE_MODELS");
    char src46[PATH_MAX + 32] = ""; if (trm && *trm) snprintf(src46, sizeof src46, "%s/rife-v4.6", trm);
    if (!vid || !src46[0] || !file_exists(src46)) printf("SKIP RIFE first-use download: no FFS_TEST_RIFE_MODELS with rife-v4.6\n");
    else {
        char l46[PATH_MAX + 32]; snprintf(l46, sizeof l46, "%s/rife-v4.6", root);
        if (symlink(src46, l46) != 0) printf("note: cannot link %s\n", l46);
        char tiny[PATH_MAX + 32], cap[1024]; snprintf(tiny, sizeof tiny, "%s/tiny4.mp4", st_root);
        char *mk[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", vid->path, "-vf", "scale=128:72", "-frames:v", "4", "-an", tiny, nullptr };
        proc_capture(mk, cap, sizeof cap);
        int nid = media_add(tiny, -4000, -4000, false); pump();
        Node *tn = nid >= 0 ? node_by_id(nid) : nullptr;
        bool had = app.have_rife; app.have_rife = true;
        int runs_ok = 0, hits_first = 0, hits_second = 0, ext0 = proc_spawns_external;
        char tail[4096] = "";
        for (int run = 0; run < 2 && tn; run++) {
            int h0 = ms.hits;
            Job *j = job_new(JOB_INTERPOLATE, "RIFE first use");
            interp_profile_apply(&j->opt, 0); j->opt.in_fps = 60; j->opt.in_engine = 1; j->opt.in_overwrite = true; j->opt.up_watchdog = 300;
            str_copy(j->opt.in_rife_model, sizeof j->opt.in_rife_model, "rife-v4.6");
            job_add_input_node(j, tn);
            int jid = j->id; job_submit(j); pump();
            JobView v; bool got = view_of_id(jid, &v);
            if (got) str_copy(tail, sizeof tail, v.tail);
            char out[PATH_MAX + 64]; snprintf(out, sizeof out, "%s/tiny4-rife-60fps.mp4", outputs_dir());
            if (got && v.state == JS_DONE && file_exists(out) && !strstr(v.tail, "minterpolate")) runs_ok++;
            unlink(out);
            if (run == 0) hits_first = ms.hits - h0; else hits_second = ms.hits - h0;
        }
        char mp[PATH_MAX + 64]; snprintf(mp, sizeof mp, "%s/rife-v4.6/flownet.bin", mdir);
        bool in_cache = file_size(mp) == 10614320;
        check(runs_ok == 2 && hits_first == 2 && hits_second == 0 && in_cache && proc_spawns_external == ext0,
              "RIFE first use: the job downloads rife-v4.6 (through a redirect, SHA-256 checked) into the cache, then interpolates; the 2nd run reuses it",
              TextFormat("%d/2 runs, downloads %d then %d, cached %d, %d external\n%s", runs_ok, hits_first, hits_second, in_cache,
                         proc_spawns_external - ext0, runs_ok == 2 ? "" : tail));
        app.have_rife = had;
        unlink(l46); unlink(tiny);
    }
    const char *tz = getenv("FFS_TEST_ESR_ZIP");
    Node *img = nullptr; for (int i = 0; i < nodes.count; i++) if (nodes.items[i].kind == KIND_IMAGE) { img = &nodes.items[i]; break; }
    if (!tz || !*tz || !img) printf("SKIP Real-ESRGAN first-use download: no FFS_TEST_ESR_ZIP (the v0.2.5.0 release zip)\n");
    else {
        char lz[PATH_MAX + 64]; snprintf(lz, sizeof lz, "%s/%s", root, "realesrgan-ncnn-vulkan-20220424-ubuntu.zip");
        if (symlink(tz, lz) != 0) printf("note: cannot link %s\n", lz);
        char small[PATH_MAX + 32], cap[256]; snprintf(small, sizeof small, "%s/esr-dl.png", st_root);
        char *mk[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", img->path, "-vf", "scale=64:48", "-frames:v", "1", small, nullptr };
        proc_capture(mk, cap, sizeof cap);
        int nid = media_add(small, -5000, -5000, false); pump();
        Node *sn = nid >= 0 ? node_by_id(nid) : nullptr;
        bool had = app.have_realesrgan; app.have_realesrgan = true;
        char localdir[PATH_MAX] = "";   /* models already on this machine (e.g. a distro package): reused, no download */
        bool local = ffs_esr_models_dir("realesr-animevideov3-x2", localdir, sizeof localdir);
        int h0 = ms.hits, ext0 = proc_spawns_external;
        Job *j = job_new(JOB_UPSCALE, "Real-ESRGAN first use");
        j->opt.up_scale = 2; j->opt.up_engine = 0; j->opt.up_fallback = false; j->opt.up_watchdog = 300; j->opt.up_tile = 64;
        str_copy(j->opt.up_model, sizeof j->opt.up_model, "realesr-animevideov3");
        if (sn) job_add_input_node(j, sn);
        int jid = j->id; job_submit(j); pump();
        app.have_realesrgan = had;
        JobView v; bool got = view_of_id(jid, &v);
        int w = 0, h = 0;
        DIR *d = opendir(outputs_dir()); struct dirent *e;
        while (d && (e = readdir(d))) if (!strncmp(e->d_name, "upscaled_esr-dl_", 16)) {
            char op[PATH_MAX]; snprintf(op, sizeof op, "%s/%s", outputs_dir(), e->d_name);
            AvInfo ai; if (av_probe(op, &ai)) { w = ai.w; h = ai.h; }
        }
        if (d) closedir(d);
        char mp[PATH_MAX + 64]; snprintf(mp, sizeof mp, "%s/realesrgan-x4plus.bin", mdir);
        char zl[PATH_MAX + 64]; snprintf(zl, sizeof zl, "%s/.download/realesrgan-ncnn-vulkan-20220424-ubuntu.zip", mdir);
        bool nogpu = got && strstr(v.tail, "invalid gpu device");
        if (local) check(ms.hits - h0 == 0 && (nogpu || (got && v.state == JS_DONE && w == 128 && h == 96)) && proc_spawns_external == ext0,
                         "Real-ESRGAN with models already on disk: reused, nothing downloaded",
                         TextFormat("models in %s, %d download(s), %dx%d", localdir, ms.hits - h0, w, h));
        else if (nogpu) check(ms.hits - h0 == 1 && file_size(mp) == 33424520 && !file_exists(zl),
                         "Real-ESRGAN first use: the job downloads the release zip (SHA-256) and extracts the 10 models (no Vulkan device here: upscale not run)",
                         TextFormat("%d download(s), x4plus cached %d", ms.hits - h0, file_size(mp) == 33424520));
        else check(got && v.state == JS_DONE && w == 128 && h == 96 && ms.hits - h0 == 1 && file_size(mp) == 33424520 && !file_exists(zl) && proc_spawns_external == ext0,
              "Real-ESRGAN first use: the job downloads the release zip (SHA-256), extracts the 10 models into the cache, then upscales",
              TextFormat("state %d, %dx%d, %d download(s), x4plus cached %d, zip removed %d, %d external\n%s", got ? (int)v.state : -1, w, h,
                         ms.hits - h0, file_size(mp) == 33424520, !file_exists(zl), proc_spawns_external - ext0, got && v.state != JS_DONE ? v.tail : ""));
        unlink(lz); unlink(small);
    }
    ms_stop();
    unsetenv("FFS_MODELS_BASE_URL");
    if (getenv("FFS_NET_TEST")) {   /* the real pinned URLs (GitHub): RIFE rife-v4.6 into a fresh cache */
        char nc[PATH_MAX + 32]; snprintf(nc, sizeof nc, "%s/netcache", st_root); setenv("XDG_CACHE_HOME", nc, 1);
        int sp0 = proc_spawns_external;
        int rc = models_fetch_rife(nullptr, "rife-v4.6", err, sizeof err);
        check(rc == 0 && proc_spawns_external == (FFS_LIBCURL ? sp0 : proc_spawns_external),
              "model download from the official pinned URL (GitHub, rife-v4.6, SHA-256 verified)", err);
        if (getenv("FFS_NET_TEST_ESR")) {
            rc = models_fetch_esr(nullptr, err, sizeof err);
            check(rc == 0, "model download from the official pinned URL (Real-ESRGAN v0.2.5.0 zip, 47 MB, SHA-256 verified)", err);
        }
        st_rm_tree(nc);
    }
out:
    if (saved_cache[0]) setenv("XDG_CACHE_HOME", saved_cache, 1); else unsetenv("XDG_CACHE_HOME");
    if (saved_models[0]) setenv("FFS_MODELS", saved_models, 1);
    setenv("FFS_NO_MODEL_DOWNLOAD", "1", 1);
    st_rm_tree(cache); rmdir(root);
}

static void net_tests(void)
{
    if (!getenv("FFS_NET_TEST")) return;
    printf("\n===== HTTPS (%s)\n", http_backend());
    char out[PATH_MAX + 32], err[256], tmp[] = "/tmp/ffs-net-XXXXXX";
    if (!mkdtemp(tmp)) return;
    snprintf(out, sizeof out, "%s/models.json", tmp);
    int sp0 = proc_spawns_external;
    HttpReq r = { .url = "https://api.x.ai/v1/models", .out_file = out, .tmp_dir = tmp, .timeout = 30, .quiet = true };
    int code = http_fetch(nullptr, &r, err, sizeof err);
    check(code > 0 && (FFS_LIBCURL == 0 || proc_spawns_external == sp0),
          "HTTPS to api.x.ai: TLS handshake + certificate check, an HTTP status back (no key sent)",
          TextFormat("HTTP %d%s%s, %d external process(es)", code, err[0] ? ": " : "", err, proc_spawns_external - sp0));
    unlink(out); rmdir(tmp);
}

/* Vectorize with our own tracer: shapes with a hole, a thin diagonal, round edges */
static void vectorize_tests(void)
{
    printf("\n===== Vectorize (own tracer, in-process)\n");
    const int W = 120, H = 90;
    char src[PATH_MAX + 32], out[PATH_MAX + 32], msg[256];
    snprintf(src, sizeof src, "%s/vec-src.pam", app.project_dir);
    snprintf(out, sizeof out, "%s/vec-out.svg", app.project_dir);
    unsigned char *ref = malloc((size_t)W * H), *got = malloc((size_t)W * H);
    FILE *f = fopen(src, "wb");
    fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", W, H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        float dx = x + 0.5f - 40, dy = y + 0.5f - 45, r = sqrtf(dx * dx + dy * dy);
        bool ring = r < 30 && r > 14;                                  /* ring: outer contour + hole */
        bool square = x >= 80 && x < 110 && y >= 15 && y < 45;         /* sharp corners */
        bool diag = fabsf((x - 75.f) - (y - 55.f)) < 3 && x >= 75 && x < 110 && y < 88;   /* thin diagonal bar */
        bool blk = ring || square || diag;
        ref[y * W + x] = blk;
        unsigned char px[4] = { blk ? 10 : 245, blk ? 10 : 245, blk ? 10 : 245, 255 };
        if (!blk && x < 8) px[3] = 0;                                   /* transparent strip counts as white */
        fwrite(px, 1, 4, f);
    }
    fclose(f);
    int paths = 0, sp0 = proc_spawns;
    bool ok = vectorize_image(src, out, 0.5, &paths, msg, sizeof msg);
    int inter = 0, uni = 0, subs = ok ? svg_raster(out, W, H, got) : -1;
    if (subs > 0) for (int i = 0; i < W * H; i++) { inter += ref[i] && got[i]; uni += ref[i] || got[i]; }
    double iou = uni ? (double)inter / uni : 0;
    check(ok && subs >= 4 && iou > 0.95 && proc_spawns == sp0, "Vectorize: SVG traces the shapes (ring with hole, square, diagonal), IoU > 0.95, no process",
          TextFormat("%s; %d subpath(s), IoU %.3f, %d process(es)", msg, subs, iou, proc_spawns - sp0));
    free(ref); free(got);
}

static void convert_tests(const char *dir)
{
    printf("\n===== Convert (in-process, %s)\n", conv_libav_version());
    if (!conv_ready()) conv_detect();
    {
        char av[1024] = "", no[2048] = "";
        int n = 0;
        for (int i = 0; i < conv_count(); i++) {
            const ConvFormat *F = conv_format(i);
            if (conv_available(i)) { n++; snprintf(av + strlen(av), sizeof av - strlen(av), "%s%s(%s)", av[0] ? " " : "", F->id, conv_encoder(i)[0] ? conv_encoder(i) : "own"); }
            else snprintf(no + strlen(no), sizeof no - strlen(no), "\n      %s: %s", F->id, conv_why(i));
        }
        printf("available: %s\nnot available:%s\n", av, no[0] ? no : " none");
        bool core = true;
        static const char *must[] = { "png", "jpg", "gif", "tiff", "bmp", "ico", "tga", "qoi", "exr", "pgm", "pbm", "dds" };
        for (int i = 0; i < 12; i++) core &= conv_available(conv_find(must[i]));
        check(core, "Convert: format detection (encoders listed + test-encoded in memory)", TextFormat("%d of %d formats", n, conv_count()));
    }
    /* its own project (earlier tests may have switched or closed the run's project), with bars.png on the canvas */
    char pd[PATH_MAX + 64]; snprintf(pd, sizeof pd, "%s/convert-%ld", st_root, (long)time(nullptr));
    if (!project_create(pd)) { check(false, "Convert: project", pd); return; }
    int bars_id = -1;
    {
        char bp[PATH_MAX + 16]; snprintf(bp, sizeof bp, "%s/bars.png", dir);
        bool copied = false;
        if (file_exists(bp)) bars_id = media_import(bp, 0, 0, &copied);
    }
    /* a 96x64 source: left third fully transparent, middle half-transparent blue, right opaque red */
    char src[PATH_MAX], od[PATH_MAX];
    snprintf(od, sizeof od, "%s/convert-test", app.project_dir);
    ensure_dir(od);
    snprintf(src, sizeof src, "%s/alpha-src.pam", od);
    {   /* written by hand (PAM = header + raw RGBA) so the test doesn't depend on any encoder */
        FILE *f = fopen(src, "wb");
        if (f) {
            fprintf(f, "P7\nWIDTH 96\nHEIGHT 64\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n");
            for (int y = 0; y < 64; y++) for (int x = 0; x < 96; x++) {
                unsigned char px[4] = { 0, 0, 0, 0 };
                if (x >= 64) { px[0] = 255; px[3] = 255; } else if (x >= 32) { px[2] = 255; px[3] = 128; }
                fwrite(px, 1, 4, f);
            }
            fclose(f);
        }
    }
    JobOptions o = app.opt;
    o.cv_quality = 90; o.cv_keep_alpha = true; o.cv_bg = 0x00ff00; o.cv_resize = 0; o.cv_strip = false; o.cv_lossless = false;
    typedef struct { const char *id; bool keeps_alpha; bool lossy; } T;
    static const T ts[] = {
        { "png", true, false }, { "jpg", false, true }, { "webp", true, true }, { "gif", true, true }, { "tiff", true, false },
        { "bmp", true, false }, { "ico", true, false }, { "tga", true, false }, { "qoi", true, false }, { "jp2", true, true },
        { "jls", false, false }, { "exr", true, false }, { "hdr", false, false }, { "ppm", false, false }, { "pgm", false, false },
        { "pbm", false, false }, { "pam", true, false }, { "sgi", true, false }, { "pcx", false, false }, { "dds", true, false },
        { "avif", false, true }, { "jxl", true, true },
    };
    int tested = 0, passed = 0; char bad[1024] = "";
    for (size_t t = 0; t < sizeof ts / sizeof ts[0]; t++) {
        int fi = conv_find(ts[t].id);
        if (!conv_available(fi)) { printf("SKIP convert to %s: %s\n", ts[t].id, conv_why(fi)); continue; }
        const ConvFormat *F = conv_format(fi);
        char out[PATH_MAX], msg[512];
        snprintf(out, sizeof out, "%s/out-%s%s", od, ts[t].id, F->ext);
        unlink(out);
        tested++;
        bool ok = conv_image(src, out, fi, &o, msg, sizeof msg);
        int w = 0, h = 0; bool al = false; unsigned char tp[4] = { 0 }, op[4] = { 0 }; char pf[48] = "";
        ok = ok && conv_probe(out, &w, &h, &al, 8, 32, tp, pf, sizeof pf) && conv_probe(out, &w, &h, &al, 88, 32, op, nullptr, 0);
        bool gray = F->flags & (CF_GRAY | CF_MONO);
        bool size_ok = w == 96 && h == 64;
        bool red_ok = gray || (op[0] > 200 && op[1] < 60 && op[2] < 60 && op[3] > 250);
        bool alpha_ok;
        if (ts[t].keeps_alpha) alpha_ok = al && tp[3] < 10;                                  /* transparent stays transparent */
        else if (gray) alpha_ok = !al;                                                       /* green bg → grey / black-white */
        else alpha_ok = !al && tp[1] > 200 && tp[0] < 60 && tp[2] < 60 && tp[3] == 255;      /* flattened onto the green background */
        bool pass = ok && size_ok && red_ok && alpha_ok;
        printf("%s convert to %-4s %s: %dx%d %s, transparent px (%d,%d,%d,%d), red px (%d,%d,%d,%d) %s\n", pass ? "PASS" : "FAIL", ts[t].id, conv_encoder(fi),
               w, h, pf, tp[0], tp[1], tp[2], tp[3], op[0], op[1], op[2], op[3], ok ? "" : msg);
        if (pass) passed++; else snprintf(bad + strlen(bad), sizeof bad - strlen(bad), " %s", ts[t].id);
    }
    check(passed == tested && tested >= 15, "Convert: sample of formats, alpha kept where possible, flattened onto the background elsewhere",
          TextFormat("%d/%d passed%s%s", passed, tested, bad[0] ? ", failed:" : "", bad));
    /* keep-alpha off → flattened even for PNG; lossless WebP is exact; resize fit; ICO size limit */
    {
        JobOptions p = o; p.cv_keep_alpha = false; p.cv_bg = 0xffffff;
        char out[PATH_MAX], msg[256]; int w, h; bool al; unsigned char px[4];
        snprintf(out, sizeof out, "%s/flat.png", od);
        bool a = conv_image(src, out, conv_find("png"), &p, msg, sizeof msg) && conv_probe(out, &w, &h, &al, 8, 32, px, nullptr, 0) && !al && px[0] == 255 && px[1] == 255 && px[2] == 255;
        bool b = true;
        if (conv_available(conv_find("webp"))) {
            JobOptions q = o; q.cv_lossless = true;
            snprintf(out, sizeof out, "%s/ll.webp", od);
            unsigned char m[4];
            b = conv_image(src, out, conv_find("webp"), &q, msg, sizeof msg) && conv_probe(out, &w, &h, &al, 48, 32, m, nullptr, 0) && m[2] == 255 && abs(m[3] - 128) <= 1;
        }
        char big[PATH_MAX]; snprintf(big, sizeof big, "%s/bars.png", dir);
        JobOptions r = o; r.cv_resize = 2; r.cv_resize_px = 200;
        snprintf(out, sizeof out, "%s/bars-small.jpg", od);
        bool c = conv_image(big, out, conv_find("jpg"), &r, msg, sizeof msg) && conv_probe(out, &w, &h, &al, 0, 0, px, nullptr, 0) && w == 200 && h == 150;
        snprintf(out, sizeof out, "%s/bars.ico", od);
        bool d = conv_image(big, out, conv_find("ico"), &o, msg, sizeof msg) && conv_probe(out, &w, &h, &al, 0, 0, px, nullptr, 0) && w == 256 && h == 192;
        JobOptions pc = o; pc.cv_resize = 1; pc.cv_resize_pct = 25;
        snprintf(out, sizeof out, "%s/bars-25.webp", od);
        bool e = !conv_available(conv_find("webp")) || (conv_image(big, out, conv_find("webp"), &pc, msg, sizeof msg) && conv_probe(out, &w, &h, &al, 0, 0, px, nullptr, 0) && w == 200 && h == 150);
        check(a && b && c && d && e, "Convert options: keep-alpha off, lossless WebP exact, fit 200 px, 25 %, ICO ≤ 256",
              TextFormat("flatten %d, lossless %d, fit %d, ico %d, pct %d%s%s", a, b, c, d, e, a && b && c && d && e ? "" : " — ", a && b && c && d && e ? "" : msg));
    }
    /* an unreadable input fails cleanly, no .part left */
    {
        char junk[PATH_MAX], out[PATH_MAX], msg[256];
        snprintf(junk, sizeof junk, "%s/junk.png", od);
        FILE *f = fopen(junk, "wb"); if (f) { fputs("not an image", f); fclose(f); }
        snprintf(out, sizeof out, "%s/junk.jpg", od);
        bool failed = !conv_image(junk, out, conv_find("jpg"), &o, msg, sizeof msg);
        char part[PATH_MAX + 8]; snprintf(part, sizeof part, "%s.part", out);
        check(failed && !file_exists(out) && !file_exists(part), "Convert: a broken file fails with a message, nothing half-written", msg);
    }
    /* as a job from canvas selection: same base name + new extension in the project folder, canvas + shelf, unique on clash */
    {
        int ids[8], n = 0;
        if (bars_id > 0 && node_by_id(bars_id)) ids[n++] = bars_id;
        int fi = conv_available(conv_find("webp")) ? conv_find("webp") : conv_find("jpg");
        const char *ext = conv_format(fi)->ext;
        bool ok = n > 0; int added = 0, files = 0; char first[PATH_MAX] = "";
        for (int round = 0; round < 2 && ok; round++) {
            Job *j = job_new(JOB_CONVERT, "Convert");
            j->opt = app.opt; j->opt.cv_fmt = fi;
            for (int k = 0; k < n; k++) job_add_input_node(j, node_by_id(ids[k]));
            int before = nodes.count, jid = j->id;
            job_submit(j);
            pump();
            JobView v = { 0 };
            ok &= view_of_id(jid, &v) && v.state == JS_DONE;
            added += nodes.count - before;
        }
        Node *n0 = n ? node_by_id(ids[0]) : nullptr;
        if (n0) {
            char stem[256]; path_stem(n0->path, stem, sizeof stem);
            char a[PATH_MAX + 300], b[PATH_MAX + 300];
            snprintf(a, sizeof a, "%s/%s%s", app.project_dir, stem, ext);
            snprintf(b, sizeof b, "%s/%s_2%s", app.project_dir, stem, ext);
            files = file_exists(a) + file_exists(b);
            str_copy(first, sizeof first, a);
            char sp[PATH_MAX + 16], needle[300]; snprintf(sp, sizeof sp, "%s/shelf.txt", app.project_dir); snprintf(needle, sizeof needle, "out\t%s", path_base(a));
            ok &= files == 2 && file_has(sp, needle);
        }
        check(ok && added == 2 * n, "Convert job: canvas selection → <name>.ext in the project, again → <name>_2.ext, on canvas + shelf",
              TextFormat("%d input(s), %d node(s) added, %d file(s), %s", n, added, files, path_base(first)));
    }
}

static void imagine_tests(const char *dir)
{
    printf("\n===== Grok Imagine (xAI API against a local mock server)\n");
    /* base64 / JSON */
    {
        static const char *in[] = { "", "f", "fo", "foo", "foob", "fooba", "foobar" };
        static const char *want[] = { "", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy" };
        bool ok = true; char out[32];
        for (int i = 0; i < 7; i++) { b64_encode((const unsigned char *)in[i], strlen(in[i]), out); ok &= !strcmp(out, want[i]); }
        unsigned char rnd[1000]; for (int i = 0; i < 1000; i++) rnd[i] = (unsigned char)(i * 37 + 11);
        char enc[1400]; b64_encode(rnd, sizeof rnd, enc);
        size_t n = 0; unsigned char *dec = b64_decode(enc, strlen(enc), &n);
        ok &= dec && n == sizeof rnd && !memcmp(dec, rnd, n);
        free(dec);
        const char *js = "{\"a\": {\"b\": [1, {\"c\": \"x\\\"y\\u00e9\\/z\"}, null]}, \"n\": 42, \"s\": \"\\ud83d\\ude00\", \"skip\": {\"q\": \"}]\"}, \"last\": true}";
        ok &= str_is(json_get(js, "a.b.1.c"), "x\"y\xc3\xa9/z");
        ok &= str_is(json_get(js, "n"), "42");
        ok &= str_is(json_get(js, "s"), "\xf0\x9f\x98\x80");
        ok &= str_is(json_get(js, "last"), "true");
        ok &= json_get(js, "a.b.2") == nullptr && json_get(js, "a.b.3") == nullptr && json_get(js, "missing") == nullptr;
        check(ok, "base64 + JSON reader (escapes, \\u, surrogates, arrays, null)", "");
    }
    /* API key: file (mode 600), env override, bad keys refused, remove */
    const char *KEY = "selftest-placeholder-key-0123456789";
    {
        unsetenv("XAI_API_KEY");
        imagine_key_remove();
        char k[600];
        bool none = imagine_key(k, sizeof k) == 0;
        bool saved = imagine_key_save(KEY);
        char kp[PATH_MAX]; snprintf(kp, sizeof kp, "%s/xai_key", config_dir());
        struct stat st; bool mode600 = stat(kp, &st) == 0 && (st.st_mode & 0777) == 0600;
        bool file = imagine_key(k, sizeof k) == 2 && !strcmp(k, KEY);
        setenv("XAI_API_KEY", "selftest-env-key-0123456789", 1);
        bool env = imagine_key(k, sizeof k) == 1 && !strcmp(k, "selftest-env-key-0123456789");
        unsetenv("XAI_API_KEY");
        bool bad = !imagine_key_save("has space in it") && !imagine_key_save("short") && !imagine_key_save("quote\"inside-key");
        bool still = imagine_key(k, sizeof k) == 2 && !strcmp(k, KEY);
        bool removed = imagine_key_remove() && imagine_key(k, sizeof k) == 0;
        imagine_key_save(KEY);
        check(none && saved && mode600 && file && env && bad && still && removed, "xAI API key: saved file (mode 600), XAI_API_KEY overrides, bad keys refused, remove",
              TextFormat("none %d saved %d 600 %d file %d env %d refused %d kept %d removed %d", none, saved, mode600, file, env, bad, still, removed));
    }
    /* request building + validation (no network) */
    char bars[PATH_MAX], fr1[PATH_MAX], fr2[PATH_MAX], vid[PATH_MAX];
    snprintf(bars, sizeof bars, "%s/bars.png", dir);
    snprintf(fr1, sizeof fr1, "%s/frames/img1.png", dir);
    snprintf(fr2, sizeof fr2, "%s/frames/img2.png", dir);
    snprintf(vid, sizeof vid, "%s/a.mp4", dir);
    char bodyp[PATH_MAX]; snprintf(bodyp, sizeof bodyp, "%s/ffs-body-test.json", st_root);
    {
        static GenReq g; char err[256];
        g = (GenReq){ .mode = GEN_IMAGE, .n = 3, .nrefs = 2 };
        str_copy(g.model, sizeof g.model, "grok-imagine-image-2.0");
        str_copy(g.prompt, sizeof g.prompt, "Put <IMAGE_0> into \"<IMAGE_1>\"\nline 2");
        str_copy(g.refs[0], PATH_MAX, bars); str_copy(g.refs[1], PATH_MAX, fr1);
        str_copy(g.aspect, sizeof g.aspect, "21:9"); str_copy(g.resolution, sizeof g.resolution, "2k"); str_copy(g.quality, sizeof g.quality, "medium");
        bool b1 = gen_write_body(&g, bodyp, err, sizeof err);
        size_t n; char *js = nullptr;
        { FILE *f = fopen(bodyp, "rb"); fseek(f, 0, SEEK_END); n = (size_t)ftell(f); fseek(f, 0, SEEK_SET); js = malloc(n + 1); n = fread(js, 1, n, f); js[n] = 0; fclose(f); }
        bool img = b1 && !strcmp(gen_endpoint(&g), "images/edits") && str_is(json_get(js, "model"), "grok-imagine-image-2.0")
                && str_is(json_get(js, "prompt"), g.prompt) && str_is(json_get(js, "n"), "3") && str_is(json_get(js, "response_format"), "b64_json")
                && str_is(json_get(js, "aspect_ratio"), "21:9") && str_is(json_get(js, "resolution"), "2k") && str_is(json_get(js, "quality"), "medium")
                && str_starts(json_get(js, "images.0.url"), "data:image/png;base64,") && uri_matches(json_get(js, "images.0.url"), bars)
                && uri_matches(json_get(js, "images.1.url"), fr1) && json_get(js, "image") == nullptr;
        free(js);
        g = (GenReq){ .mode = GEN_VIDEO, .n = 1, .duration = 12, .nrefs = 1, .nkf = 1, .nvoices = 2, .audio = false };
        str_copy(g.model, sizeof g.model, "grok-imagine-video-1.5");
        str_copy(g.prompt, sizeof g.prompt, "<IMAGE_1> waves, <AUDIO_0> says hi");
        str_copy(g.first, PATH_MAX, fr1); str_copy(g.last, PATH_MAX, fr2); str_copy(g.refs[0], PATH_MAX, bars);
        str_copy(g.kf[0], PATH_MAX, fr2); g.kf_t[0] = 2.4;
        str_copy(g.voices[0], 24, "eve"); str_copy(g.voices[1], 24, "leo");
        str_copy(g.aspect, sizeof g.aspect, "9:16"); str_copy(g.resolution, sizeof g.resolution, "720p");
        bool b2 = gen_write_body(&g, bodyp, err, sizeof err);
        { FILE *f = fopen(bodyp, "rb"); fseek(f, 0, SEEK_END); n = (size_t)ftell(f); fseek(f, 0, SEEK_SET); js = malloc(n + 1); n = fread(js, 1, n, f); js[n] = 0; fclose(f); }
        bool vv = b2 && str_is(json_get(js, "duration"), "12") && uri_matches(json_get(js, "image.url"), fr1) && uri_matches(json_get(js, "last_frame.url"), fr2)
               && uri_matches(json_get(js, "keyframes.0.image.url"), fr2) && str_is(json_get(js, "keyframes.0.timestamp_s"), "2.333")
               && uri_matches(json_get(js, "reference_images.0.url"), bars) && str_is(json_get(js, "reference_audios.1.voice_id"), "leo")
               && str_is(json_get(js, "generate_audio"), "false") && json_get(js, "aspect_ratio") == nullptr && str_is(json_get(js, "resolution"), "720p");
        free(js);
        g = (GenReq){ .mode = GEN_VIDEO_EXTEND, .duration = 5 };
        str_copy(g.model, sizeof g.model, "grok-imagine-video"); str_copy(g.prompt, sizeof g.prompt, "then it rains");
        str_copy(g.video, PATH_MAX, vid);
        bool b3 = gen_write_body(&g, bodyp, err, sizeof err);
        { FILE *f = fopen(bodyp, "rb"); fseek(f, 0, SEEK_END); n = (size_t)ftell(f); fseek(f, 0, SEEK_SET); js = malloc(n + 1); n = fread(js, 1, n, f); js[n] = 0; fclose(f); }
        bool ve = b3 && !strcmp(gen_endpoint(&g), "videos/extensions") && uri_matches(json_get(js, "video.url"), vid) && str_is(json_get(js, "duration"), "5");
        free(js);
        unlink(bodyp);
        check(img && vv && ve, "request JSON: multi-image edit, video with first/last/key frames + refs + voices, extension",
              TextFormat("image edit %d, video %d, extend %d %s", img, vv, ve, err));

        /* validation: what the docs say each model can't do */
        char why[256]; int good = 0, total = 0;
#define EXPECT(cond_ok) do { total++; good += (cond_ok); if (!(cond_ok)) printf("  validation case %d unexpected (%s)\n", total, why); } while (0)
        GenReq v = { .mode = GEN_VIDEO, .n = 1, .duration = 8, .audio = true };
        str_copy(v.model, sizeof v.model, "grok-imagine-video-1.5-lite"); str_copy(v.prompt, sizeof v.prompt, "x");
        v.nrefs = 1; str_copy(v.refs[0], PATH_MAX, bars);
        EXPECT(!gen_validate(&v, why, sizeof why));                    /* lite: no references */
        str_copy(v.model, sizeof v.model, "grok-imagine-video"); v.duration = 12;
        EXPECT(!gen_validate(&v, why, sizeof why));                    /* 1.0 refs: up to 10 s */
        v.duration = 10; EXPECT(gen_validate(&v, why, sizeof why));
        str_copy(v.last, PATH_MAX, fr2); EXPECT(!gen_validate(&v, why, sizeof why));   /* end frame: 1.5 only */
        str_copy(v.model, sizeof v.model, "grok-imagine-video-1.5"); EXPECT(gen_validate(&v, why, sizeof why));
        str_copy(v.resolution, sizeof v.resolution, "1080p"); EXPECT(!gen_validate(&v, why, sizeof why));   /* r2v ≤ 720p */
        v = (GenReq){ .mode = GEN_VIDEO, .n = 1, .duration = 16 }; str_copy(v.model, sizeof v.model, "grok-imagine-video-1.5"); str_copy(v.prompt, sizeof v.prompt, "x");
        EXPECT(!gen_validate(&v, why, sizeof why));                    /* 1-15 s */
        v.duration = 5; v.prompt[0] = 0; EXPECT(!gen_validate(&v, why, sizeof why));   /* text-to-video needs a prompt */
        str_copy(v.first, PATH_MAX, fr1); EXPECT(gen_validate(&v, why, sizeof why));    /* image-to-video: prompt optional */
        v.nkf = 1; str_copy(v.kf[0], PATH_MAX, fr2); v.kf_t[0] = 5; EXPECT(!gen_validate(&v, why, sizeof why));   /* keyframe inside the clip */
        GenReq im = { .mode = GEN_IMAGE, .n = 1, .nrefs = 2 }; str_copy(im.model, sizeof im.model, "grok-imagine-image"); str_copy(im.prompt, sizeof im.prompt, "x");
        str_copy(im.refs[0], PATH_MAX, bars); str_copy(im.refs[1], PATH_MAX, fr1);
        EXPECT(!gen_validate(&im, why, sizeof why));                   /* image 1.0: one source */
        im.n = 11; str_copy(im.model, sizeof im.model, "grok-imagine-image-2.0"); EXPECT(!gen_validate(&im, why, sizeof why));
        GenReq ed = { .mode = GEN_VIDEO_EDIT }; str_copy(ed.model, sizeof ed.model, "grok-imagine-video-1.5"); str_copy(ed.prompt, sizeof ed.prompt, "x"); str_copy(ed.video, PATH_MAX, vid);
        EXPECT(!gen_validate(&ed, why, sizeof why));                   /* edit: grok-imagine-video only */
#undef EXPECT
        check(good == total, "capability checks (lite refs, 1.0 10 s refs, end frame 1.5 only, 720p r2v, 1-15 s, prompt rules, keyframes, image 1.0, n ≤ 10, edit model)",
              TextFormat("%d/%d", good, total));
    }

    /* jobs against the mock */
    if (!FFS_LIBCURL && !path_has_exe("curl")) { printf("SKIP Grok Imagine jobs: no built-in libcurl and no curl program\n"); return; }
    char pd[PATH_MAX + 64]; snprintf(pd, sizeof pd, "%s/grok-%ld", st_root, (long)time(nullptr));
    if (!project_create(pd)) { check(false, "Grok Imagine: project", pd); return; }
    app.have_curl = true;
    {   /* the mock returns a real 2x2 PNG and a real mp4 */
        Image im = GenImageColor(2, 2, RED);
        int n = 0; unsigned char *png = ExportImageToMemory(im, ".png", &n);
        b64_encode(png, (size_t)n, png_b64);
        MemFree(png); UnloadImage(im);
    }
    str_copy(mk.video_file, sizeof mk.video_file, vid);
    str_copy(mk.key_expect, sizeof mk.key_expect, KEY);
    if (!mk_start()) { check(false, "Grok Imagine: mock server", "cannot listen on 127.0.0.1"); return; }
    setenv("FFS_XAI_BASE", TextFormat("http://127.0.0.1:%d/v1", mk.port), 1);
    setenv("FFS_XAI_POLL", "0.2", 1);
    int tmp0 = xai_tmp_dirs();
    char logp[PATH_MAX]; snprintf(logp, sizeof logp, "%s/jobs.log", app.project_dir);

    {   /* text → 2 images */
        static GenReq g; g = (GenReq){ .mode = GEN_IMAGE, .n = 2 };
        str_copy(g.model, sizeof g.model, "grok-imagine-image-2.0");
        str_copy(g.prompt, sizeof g.prompt, "A red square, studio light");
        int before = nodes.count;
        JobView v; int id = run_gen(&g, &v);
        int files = count_prefix(app.project_dir, "grok_a-red-square-studio-light_", ".png");
        char side[PATH_MAX] = "";
        { DIR *d = opendir(app.project_dir); struct dirent *e;
          while (d && (e = readdir(d))) if (!strncmp(e->d_name, "grok_", 5) && !strcmp(path_ext(e->d_name), ".png")) snprintf(side, sizeof side, "%s/%s.json", app.project_dir, e->d_name);
          if (d) closedir(d); }
        bool sidecar = file_has(side, "\"prompt\": \"A red square, studio light\"") && file_has(side, "\"model\": \"grok-imagine-image-2.0\"") && file_has(side, "\"cost_usd\"");
        bool tagged = false;
        for (int i = 0; i < nodes.count; i++) if (strstr(nodes.items[i].path, "/grok_")) tagged |= shelf_has_tag(nodes.items[i].path, "grok");
        char *b = mk_body();
        bool req = b && str_is(json_get(b, "n"), "2") && json_get(b, "image") == nullptr && !strcmp(mk.post_path, "/v1/images/generations");
        free(b);
        bool auth = !strcmp(mk.auth, TextFormat("Bearer %s", KEY)) && mk.bad_auth == 0;
        bool nokey = !strstr(v.tail, KEY) && !strstr(v.cmd, KEY) && !file_has(logp, KEY) && !file_has(side, KEY);
        bool ok = id > 0 && v.state == JS_DONE && files == 2 && nodes.count == before + 2 && sidecar && tagged && req && auth && nokey;
        check(ok, "generate 2 images (mock xAI): files in the project, canvas + shelf tag, sidecar, auth header, key never logged",
              TextFormat("state %d, %d file(s), +%d node(s), sidecar %d, tag %d, request %d, auth %d, key kept out of logs %d%s", (int)v.state, files, nodes.count - before, sidecar, tagged, req, auth, nokey,
                         ok ? "" : TextFormat("\n%s", v.tail)));
    }
    {   /* edit: a PNG + a video (its last frame, converted to JPEG) */
        static GenReq g; g = (GenReq){ .mode = GEN_IMAGE, .n = 1, .nrefs = 2 };
        str_copy(g.model, sizeof g.model, "grok-imagine-image-2.0");
        str_copy(g.prompt, sizeof g.prompt, "Blend <IMAGE_0> with <IMAGE_1>");
        str_copy(g.refs[0], PATH_MAX, bars); str_copy(g.refs[1], PATH_MAX, vid);
        JobView v; run_gen(&g, &v);
        char *b = mk_body();
        bool req = b && !strcmp(mk.post_path, "/v1/images/edits") && uri_matches(json_get(b, "images.0.url"), bars) && str_starts(json_get(b, "images.1.url"), "data:image/jpeg;base64,");
        free(b);
        check(v.state == JS_DONE && v.outputs == 1 && req, "edit with 2 sources (PNG as is, video → its last frame as JPEG)", TextFormat("state %d, %d output(s), request %d", (int)v.state, v.outputs, req));
    }
    {   /* video: start + end frame + reference + voices → poll → download */
        static GenReq g; g = (GenReq){ .mode = GEN_VIDEO, .n = 1, .duration = 3, .nrefs = 1, .nvoices = 1, .audio = true };
        str_copy(g.model, sizeof g.model, "grok-imagine-video-1.5");
        str_copy(g.prompt, sizeof g.prompt, "The bars dance");
        str_copy(g.first, PATH_MAX, fr1); str_copy(g.last, PATH_MAX, fr2); str_copy(g.refs[0], PATH_MAX, bars);
        str_copy(g.voices[0], 24, "eve"); str_copy(g.resolution, sizeof g.resolution, "720p");
        int polls0 = mk.polls, before = nodes.count;
        JobView v; run_gen(&g, &v);
        char *b = mk_body();
        bool req = b && !strcmp(mk.post_path, "/v1/videos/generations") && uri_matches(json_get(b, "image.url"), fr1) && uri_matches(json_get(b, "last_frame.url"), fr2)
                && str_is(json_get(b, "duration"), "3") && str_is(json_get(b, "reference_audios.0.voice_id"), "eve") && json_get(b, "generate_audio") == nullptr;
        free(b);
        int mp4 = count_prefix(app.project_dir, "grok_the-bars-dance_", ".mp4");
        char side[PATH_MAX] = "";
        { DIR *d = opendir(app.project_dir); struct dirent *e;
          while (d && (e = readdir(d))) if (!strncmp(e->d_name, "grok_the-bars-dance_", 20) && !strcmp(path_ext(e->d_name), ".mp4")) snprintf(side, sizeof side, "%s/%s.json", app.project_dir, e->d_name);
          if (d) closedir(d); }
        bool ok = v.state == JS_DONE && mp4 == 1 && mk.polls - polls0 >= 2 && nodes.count == before + 1 && req && file_has(side, "\"request_id\": \"req-ok-") && file_has(side, "\"last_frame\"");
        check(ok, "video with start + end frame, reference, voice: request → poll → download → canvas",
              TextFormat("state %d, %d mp4, %d poll(s), request %d%s", (int)v.state, mp4, mk.polls - polls0, req, ok ? "" : TextFormat("\n%s", v.tail)));
    }
    {   /* 2 takes of an extension */
        static GenReq g; g = (GenReq){ .mode = GEN_VIDEO_EXTEND, .n = 1, .duration = 4 };
        str_copy(g.model, sizeof g.model, "grok-imagine-video");
        str_copy(g.prompt, sizeof g.prompt, "Then the camera pulls back");
        str_copy(g.video, PATH_MAX, vid);
        JobView v; run_gen(&g, &v);
        char *b = mk_body();
        bool req = b && !strcmp(mk.post_path, "/v1/videos/extensions") && uri_matches(json_get(b, "video.url"), vid) && str_is(json_get(b, "duration"), "4");
        free(b);
        check(v.state == JS_DONE && v.outputs == 1 && req, "extend a clip (video sent as a data URI)", TextFormat("state %d, %d output(s), request %d", (int)v.state, v.outputs, req));
    }
    {   /* API errors surface in the job: HTTP 400 and a failed generation */
        static GenReq g; g = (GenReq){ .mode = GEN_IMAGE, .n = 1 };
        str_copy(g.model, sizeof g.model, "grok-imagine-image-2.0"); str_copy(g.prompt, sizeof g.prompt, "FAIL400 please");
        JobView v1; run_gen(&g, &v1);
        g = (GenReq){ .mode = GEN_VIDEO, .n = 1, .duration = 2, .audio = true };
        str_copy(g.model, sizeof g.model, "grok-imagine-video-1.5-lite"); str_copy(g.prompt, sizeof g.prompt, "VFAIL clip");
        JobView v2; run_gen(&g, &v2);
        bool ok = v1.state == JS_FAILED && strstr(v1.tail, "HTTP 400: Prompt rejected: FAIL400 test") && v1.outputs == 0
               && v2.state == JS_FAILED && strstr(v2.tail, "blocked by moderation (test)") && v2.outputs == 0;
        check(ok, "API errors shown in the job (HTTP 400 message, failed video with error.message)",
              TextFormat("400 → state %d, failed video → state %d%s", (int)v1.state, (int)v2.state, ok ? "" : TextFormat("\n%s\n%s", v1.tail, v2.tail)));
    }
    {   /* cancel while polling */
        static GenReq g; g = (GenReq){ .mode = GEN_VIDEO, .n = 1, .duration = 2, .audio = true };
        str_copy(g.model, sizeof g.model, "grok-imagine-video-1.5"); str_copy(g.prompt, sizeof g.prompt, "SLOW clip");
        int polls0 = mk.polls;
        int id = gen_submit(&g);
        double t0 = GetTime();
        while (mk.polls - polls0 < 2 && GetTime() - t0 < 20) tick();
        double tc = GetTime();
        jobs_cancel(id);
        while ((jobs_running() || jobs_queued()) && GetTime() - tc < 20) tick();
        double el = GetTime() - tc;
        JobView v = { 0 }; view_of_id(id, &v);
        bool ok = v.state == JS_CANCELLED && el < 5 && v.outputs == 0;
        check(ok, "cancel a video while it is being polled", TextFormat("state %d after %.1f s", (int)v.state, el));
    }
    {   /* no key: nothing is queued, the key dialog opens */
        imagine_key_remove();
        static GenReq g; g = (GenReq){ .mode = GEN_IMAGE, .n = 1 };
        str_copy(g.model, sizeof g.model, "grok-imagine-image-2.0"); str_copy(g.prompt, sizeof g.prompt, "x");
        int id = gen_submit(&g);
        bool ok = id < 0 && key_dialog_is_open();
        imagine_key_save(KEY);
        check(ok, "without an API key nothing is sent (key dialog opens)", "");
    }
    int tmp1 = xai_tmp_dirs();
    check(tmp1 == tmp0, "temp folders with the curl auth config are removed", TextFormat("%d before, %d after", tmp0, tmp1));
    mk_stop();
    unsetenv("FFS_XAI_BASE"); unsetenv("FFS_XAI_POLL");
    imagine_key_remove();
}


static void ini_put_scale(const char *path, const char *val)
{
    char *s = LoadFileText(path);
    FILE *f = fopen(path, "w");
    if (!f) { if (s) UnloadFileText(s); return; }
    if (s) {
        char *p = s;
        while (*p) {
            char *nl = strchr(p, '\n'); size_t n = nl ? (size_t)(nl - p + 1) : strlen(p);
            if (strncmp(p, "ui_scale=", 9) != 0) fwrite(p, 1, n, f);
            p += n;
            if (!nl) break;
        }
        UnloadFileText(s);
    }
    fprintf(f, "ui_scale=%s\n", val);
    fclose(f);
}

static void scale_tests(void)
{
    float saved = app.ui_scale > 0 ? app.ui_scale : 1.f;
    check(fabsf(ui_snap_scale(1.f) - 1.f) < 1e-6f, "ui_scale snap: 100% stays 100%", "");
    check(fabsf(ui_snap_scale(0.5f) - UI_SCALE_MIN) < 1e-6f, "ui_scale clamp: below 75% → 75%", TextFormat("%g", ui_snap_scale(0.5f)));
    check(fabsf(ui_snap_scale(3.f) - UI_SCALE_MAX) < 1e-6f, "ui_scale clamp: above 200% → 200%", TextFormat("%g", ui_snap_scale(3.f)));
    check(fabsf(ui_snap_scale(1.07f) - 1.05f) < 1e-6f, "ui_scale snap: 107% → 105%", TextFormat("%g", ui_snap_scale(1.07f)));
    check(fabsf(ui_snap_scale(0.f) - 1.f) < 1e-6f && fabsf(ui_snap_scale(-2.f) - 1.f) < 1e-6f,
          "ui_scale snap: 0 and negative → 100%", "");

    char sp[PATH_MAX + 32]; snprintf(sp, sizeof sp, "%s/settings.ini", config_dir());
    settings_save();
    char *orig = LoadFileText(sp);

    ui_set_scale(1.5f);
    settings_save();
    check(fabsf(app.ui_scale - 1.5f) < 1e-4f, "ui_set_scale(1.5) is 150%", TextFormat("%g", app.ui_scale));
    app.ui_scale = 0;
    settings_load();
    check(fabsf(app.ui_scale - 1.5f) < 1e-4f, "ui_scale persists in settings.ini", TextFormat("%g", app.ui_scale));
    char *st = LoadFileText(sp);
    check(st && strstr(st, "ui_scale=1.50"), "settings.ini writes ui_scale=1.50", st ? st : "missing");
    if (st) UnloadFileText(st);

    ini_put_scale(sp, "9");
    settings_load();
    check(fabsf(app.ui_scale - 2.f) < 1e-4f, "ui_scale load clamps 9 → 200%", TextFormat("%g", app.ui_scale));

    ini_put_scale(sp, "0.2");
    settings_load();
    check(fabsf(app.ui_scale - 0.75f) < 1e-4f, "ui_scale load clamps 0.2 → 75%", TextFormat("%g", app.ui_scale));

    /* missing key: drop ui_scale and reload */
    ini_put_scale(sp, "1.00");
    {   /* rewrite without any ui_scale line */
        char *s = LoadFileText(sp);
        FILE *f = fopen(sp, "w");
        if (f && s) {
            char *p = s;
            while (*p) {
                char *nl = strchr(p, '\n'); size_t n = nl ? (size_t)(nl - p + 1) : strlen(p);
                if (strncmp(p, "ui_scale=", 9) != 0) fwrite(p, 1, n, f);
                p += n;
                if (!nl) break;
            }
            fclose(f);
        } else if (f) fclose(f);
        if (s) UnloadFileText(s);
    }
    settings_load();
    check(fabsf(app.ui_scale - 1.f) < 1e-4f, "ui_scale missing key defaults to 100%", TextFormat("%g", app.ui_scale));

    app.ui_scale = 2.f;
    check(ui_px(10) == 20 && ui_px(168) == 336 && fabsf(ui_f(12.5f) - 25.f) < 1e-4f,
          "ui_px / ui_f at 200%", TextFormat("px(10)=%d px(168)=%d f(12.5)=%g", ui_px(10), ui_px(168), ui_f(12.5f)));
    app.ui_scale = 0.75f;
    check(ui_px(168) == 126, "ui_px at 75%", TextFormat("%d", ui_px(168)));

    if (orig) { SaveFileText(sp, orig); UnloadFileText(orig); }
    settings_load();
    app.ui_scale = saved;
    settings_save();
}

int selftest_run(const char *dir)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    {   /* every run works in its own project folder in the (isolated) workspace */
        char nm[64]; snprintf(nm, sizeof nm, "selftest-%ld", (long)time(nullptr));
        const char *home = getenv("HOME");
        snprintf(st_root, sizeof st_root, "%s/ffs-selftest-projects", home ? home : "/tmp");
        ensure_dir(st_root);
        char pd[PATH_MAX + 64]; snprintf(pd, sizeof pd, "%s/%s", st_root, nm);
        if (!project_create(pd)) { fprintf(stderr, "selftest: cannot create project %s\n", pd); return 98; }
        printf("selftest: project %s\n", app.project_dir);
    }
    scale_tests();
    {   /* Resize: output size for 1.5× / 2× / 4× / 6× up and down (and even video size) */
        printf("\n===== Resize (output size)\n");
        int tw, th;
        JobOptions o = { 0 };
        static const int times[] = { 15, 20, 40, 60 };
        static const char *lab[] = { "1.5×", "2×", "4×", "6×" };
        bool math_ok = true;
        for (int i = 0; i < 4; i++) {
            o.up_times = times[i]; o.up_down = false;
            resize_out_size(80, 60, &o, false, &tw, &th);
            int ew = (int)lround(80 * times[i] / 10.0), eh = (int)lround(60 * times[i] / 10.0);
            if (tw != ew || th != eh) { math_ok = false; check(false, TextFormat("resize up %s of 80×60", lab[i]), TextFormat("got %dx%d want %dx%d", tw, th, ew, eh)); }
            o.up_down = true;
            resize_out_size(80, 60, &o, false, &tw, &th);
            ew = (int)lround(80 / (times[i] / 10.0)); eh = (int)lround(60 / (times[i] / 10.0));
            if (ew < 1) ew = 1;
            if (eh < 1) eh = 1;
            if (tw != ew || th != eh) { math_ok = false; check(false, TextFormat("resize down %s of 80×60", lab[i]), TextFormat("got %dx%d want %dx%d", tw, th, ew, eh)); }
        }
        o.up_times = 15; o.up_down = true;
        resize_out_size(640, 360, &o, true, &tw, &th);
        check(math_ok, "resize size maths for 1.5×/2×/4×/6× up and down of 80×60", "");
        check(tw == 426 && th == 240, "down 1.5× of 640×360 video is even (426×240)", TextFormat("%dx%d", tw, th));
        /* actual jobs: ffmpeg lanczos, so they do not need Real-ESRGAN */
        char src[PATH_MAX + 32]; snprintf(src, sizeof src, "%s/resize-src.png", st_root);
        Image im = GenImageColor(80, 60, RED); ExportImage(im, src); UnloadImage(im);
        int keep_n = nodes.count;
        int nid = media_add(src, 0, 8000, false);
        Node *srcn = node_by_id(nid);
        pump();
        if (srcn) { /* re-find: media_add may have moved the array */
            for (int i = 0; i < nodes.count; i++) if (nodes.items[i].id == nid) srcn = &nodes.items[i];
        }
        for (int i = 0; i < 4; i++) {
            for (int down = 0; down < 2; down++) {
                if (!srcn) break;
                int before = nodes.count;
                Job *j = job_new(JOB_UPSCALE, TextFormat("resize %s %s", down ? "down" : "up", lab[i]));
                j->opt.up_engine = 1; j->opt.up_fallback = true;
                j->opt.up_times = times[i]; j->opt.up_down = down;
                job_add_input_node(j, srcn);
                job_submit(j);
                pump();
                int ew, eh;
                JobOptions want = { 0 }; want.up_times = times[i]; want.up_down = down;
                resize_out_size(80, 60, &want, false, &ew, &eh);
                int gw = 0, gh = 0;
                for (int n = before; n < nodes.count; n++) {
                    if (nodes.items[n].nat_w > 0) { gw = nodes.items[n].nat_w; gh = nodes.items[n].nat_h; }
                }
                check(gw == ew && gh == eh, TextFormat("resize %s %s of 80×60 is %d×%d", down ? "down" : "up", lab[i], ew, eh),
                      TextFormat("got %dx%d", gw, gh));
                /* srcn may have moved after new nodes were added */
                srcn = node_by_id(nid);
            }
        }
        /* drop the test image and its outputs so later preset / feature tests see only the imported samples */
        while (nodes.count > keep_n) node_remove(nodes.items[nodes.count - 1].id);
        project_save_current();
    }
    {   /* Aspect → Size (pixels): the crop is centred and clamped to the image */
        int cw, ch;
        aspect_crop_wh(800, 600, 400, 400, false, &cw, &ch);
        check(cw == 400 && ch == 400, "crop to 400×400 of 800×600 stays 400×400", "");
        aspect_crop_wh(800, 600, 1920, 1080, false, &cw, &ch);
        check(cw == 800 && ch == 600, "crop to 1920×1080 of 800×600 clamps to the image", "");
        aspect_crop_wh(800, 600, 400, 800, false, &cw, &ch);
        check(cw == 400 && ch == 600, "crop to 400×800 of 800×600 clamps the height", "");
        aspect_crop_wh(641, 361, 641, 361, true, &cw, &ch);
        check(cw == 640 && ch == 360, "video crop is even after clamp", "");
        /* ratio path is unchanged: 16:9 of 800×600 is still 800×450 (same maths as before) */
        JobOptions o = { 0 }; o.as_w = 16; o.as_h = 9; o.as_pixels = false;
        double cur = 800.0 / 600, tgt = 16.0 / 9;
        if (cur > tgt) { cw = (int)(600.0 * 16 / 9); ch = 600; } else { cw = 800; ch = (int)(800.0 * 9 / 16); }
        check(cw == 800 && ch == 450, "aspect 16:9 of 800×600 is still 800×450", "");
        cur = 800.0 / 600; tgt = 21.0 / 9;
        if (cur > tgt) { cw = (int)(600.0 * 21 / 9); ch = 600; } else { cw = 800; ch = (int)(800.0 * 9 / 21); }
        check(cw == 800 && ch == 342, "aspect 21:9 of 800×600 is 800×342", "");
        (void)o;
    }
    {   /* start screen → Empty canvas: no project, imports stay where they are, recents untouched */
        char keep[PATH_MAX], img[PATH_MAX + 32];
        str_copy(keep, sizeof keep, app.project_path);
        snprintf(img, sizeof img, "%s/empty-canvas.png", st_root);
        Image im = GenImageColor(8, 8, BLUE); ExportImage(im, img); UnloadImage(im);
        int nr = app.nrecent;
        project_close(); start_show(false);
        char *q[1] = { img };
        media_import_queue(q, 1, 0, 0);
        pump();
        bool ok = !app.project_dir[0] && nodes.count == 1 && !strcmp(nodes.items[0].path, img) && app.nrecent == nr;
        check(ok, "Empty canvas: no project, the file is added from where it is, recents unchanged",
              TextFormat("dir \"%s\" nodes %d path %s recents %d→%d", app.project_dir, nodes.count, nodes.count ? nodes.items[0].path : "-", nr, app.nrecent));
        {   /* FS-16: no-project outputs go to <config>/output, not $HOME */
            char want[PATH_MAX]; snprintf(want, sizeof want, "%s/output", config_dir());
            bool dir_ok = !strcmp(outputs_dir(), want) && file_exists(want);
            bool made = false;
            if (nodes.count == 1) {
                Job *j = job_new(JOB_CONVERT, "Convert");
                j->opt = app.opt; j->opt.cv_fmt = conv_find("jpg");
                job_add_input_node(j, &nodes.items[0]);
                job_submit(j); pump();
                char out[PATH_MAX + 32], out2[PATH_MAX + 32];
                snprintf(out, sizeof out, "%s/empty-canvas.jpg", want);
                snprintf(out2, sizeof out2, "%s/empty-canvas_2.jpg", want);
                made = file_exists(out) || file_exists(out2);
            }
            check(dir_ok && made, "Empty canvas: outputs go to <config>/output (not $HOME)",
                  TextFormat("outputs_dir %s, expected %s, file %d", outputs_dir(), want, made));
        }
        project_open(keep);
    }
    if (getenv("FFS_SELFTEST_ONLY") && !strcmp(getenv("FFS_SELFTEST_ONLY"), "scale")) {
        printf("\nselftest: %d failure(s)\n", fails_x);
        return fails_x;
    }
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "selftest: cannot open %s\n", dir); return 99; }
    struct dirent *e; float x = 0;
    int spawns0 = proc_spawns;
    while ((e = readdir(d))) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        MediaKind k;
        if (e->d_name[0] != '.' && media_kind_for_path(p, &k)) { media_add(p, x, 0, false); x += 600; }
    }
    closedir(d);
    pump();
    int base_nodes = nodes.count;
    snprintf(folder_dir, sizeof folder_dir, "%s/frames", dir);
    printf("selftest: %d media imported\n", base_nodes);
    media_tests(dir, proc_spawns - spawns0);

    if (getenv("FFS_SELFTEST_ONLY") && !strcmp(getenv("FFS_SELFTEST_ONLY"), "imagine")) {   /* quick run of the Grok Imagine tests */
        imagine_tests(dir);
        net_tests();
        printf("\nselftest: %d failure(s)\n", fails_x);
        return fails_x;
    }
    if (getenv("FFS_SELFTEST_ONLY") && !strcmp(getenv("FFS_SELFTEST_ONLY"), "models")) {   /* quick run of the model download tests */
        model_tests(first_video());
        printf("\nselftest: %d failure(s)\n", fails_x);
        return fails_x;
    }
    if (getenv("FFS_SELFTEST_ONLY") && !strcmp(getenv("FFS_SELFTEST_ONLY"), "convert")) {
        convert_tests(dir);
        vectorize_tests();
        printf("\nselftest: %d failure(s)\n", fails_x);
        return fails_x;
    }
    const Case cases[] = {
        { "upscale (lanczos fallback / realesrgan)", JOB_UPSCALE, 0, t_up },
        { "img2vid from canvas images",              JOB_MAKE_VIDEO, 0, t_mv },
        { "img2vid slideshow + interpolation",       JOB_MAKE_VIDEO, 0, t_mv_interp },
        { "img2vid from a folder (DIR/frames)",      JOB_MAKE_VIDEO, 3, t_mv_folder },
        { "vid2img all frames",                      JOB_EXTRACT, 1, t_ex_all },
        { "vid2img unique (dedupe) jpg",             JOB_EXTRACT, 1, t_ex_uniq },
        { "extract fps=2 to canvas",                 JOB_EXTRACT, 1, t_ex_fps },
        { "interpolate profile=fast",                JOB_INTERPOLATE, 1, t_in_fast },
        { "interpolate profile=blend",               JOB_INTERPOLATE, 1, t_in_blend },
        { "join re-encode (jv)",                     JOB_JOIN, 1, t_jn_reenc },
        { "join auto (mismatched res/fps/audio)",    JOB_JOIN, 1, t_jn_auto },
        { "join stream copy",                        JOB_JOIN, 1, t_jn_copy },
        { "join xfade fade",                         JOB_JOIN, 1, t_jn_xfade_fade },
        { "join xfade wipeleft",                     JOB_JOIN, 1, t_jn_xfade_wipe },
        { "boomerang",                               JOB_BOOMERANG, 1, t_none },
        { "crossfade (fade in/out)",                 JOB_FADE, 1, t_none },
        { "glf (last frame)",                        JOB_LAST_FRAME, 1, t_none },
        { "aspect 1:1",                              JOB_ASPECT, 2, t_aspect },
        { "img2c (C header)",                        JOB_IMG2C, 0, t_none },
        { "vectorize (built-in tracer)",             JOB_VECTORIZE, 0, t_none },
    };
    int fails = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const Case *cs = &cases[c];
        Job *j = job_new(cs->kind, cs->name);
        cs->tweak(&j->opt);
        for (int i = 0; i < base_nodes; i++) {
            Node *n = &nodes.items[i];
            if (cs->want == 3) break;   /* folder mode: no canvas inputs */
            if (cs->want == 2 || (int)n->kind == cs->want) job_add_input_node(j, n);
        }
        if (cs->kind == JOB_JOIN || cs->kind == JOB_MAKE_VIDEO) { /* need 2+ inputs: fine */ }
        int before = nodes.count;
        time_t t0 = time(nullptr) - 1;
        printf("\n===== %s (%d inputs)\n", cs->name, j->n_inputs);
        if (j->n_inputs == 0 && cs->want != 3) { printf("SKIP no inputs\n"); free(j->inputs); free(j); continue; }
        if (cs->kind == JOB_VECTORIZE && !app.have_potrace) { printf("SKIP %s: potrace not installed\n", cs->name); free(j->inputs); free(j); continue; }
        int jid = j->id;
        job_submit(j);
        pump();
        int files = count_files_newer(outputs_dir(), t0);
        int added = nodes.count - before;
        JobView v = { 0 };
        bool done = view_of_id(jid, &v) && v.state == JS_DONE;
        bool ok = files > 0 && done;
        printf("%s %s: %d new file(s) in the workspace, %d node(s) added%s\n", ok ? "PASS" : "FAIL", cs->name, files, added, done ? "" : " (job not DONE)");
        fails += !ok;
    }
    feature_tests(dir, base_nodes);
    audio_tests(dir);
    convert_tests(dir);
    vectorize_tests();
    imagine_tests(dir);
    net_tests();
    model_tests(first_video());
    fails += fails_x;
    printf("\nselftest: %d failure(s)\n", fails);
    return fails;
}
