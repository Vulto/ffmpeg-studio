/* Asynchronous job queue: one worker thread runs presets / terminal commands
 * sequentially so the UI thread never blocks. Output is streamed to the terminal. */
#include "app.h"

#include <dirent.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static Job *q_head, *q_tail, *current, *done_head;
static bool stop;
static pthread_t worker;
static int next_id;

/* log channel worker -> UI */
static char *logbuf; static size_t loglen, logcap;

typedef struct Out { Job *job; char path[PATH_MAX]; struct Out *next; } Out;
static Out *out_head, *out_tail;

/* main-thread placement state per job */
typedef struct { int job_id; float ax, ay; int count; bool set; } Placement;
static Placement places[16];

/* finished jobs for the details panel (main thread only), newest first */
constexpr int HIST = 64;
static JobView hist[HIST]; static int nhist;

double now_s(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* plain-text tail of the running job's log (ANSI stripped, \r → \n), for the jobs panel */
static void tail_append(Job *j, const char *s, size_t n)
{
    static int esc;   /* worker thread only */
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (esc == 1) { esc = c == '[' ? 2 : 0; continue; }
        if (esc == 2) { if (c >= 0x40 && c <= 0x7e) esc = 0; continue; }
        if (c == 0x1b) { esc = 1; continue; }
        if (c == '\r') c = '\n';
        if (c < 0x20 && c != '\n' && c != '\t') continue;
        if (c == '\n' && j->ltail_len && j->ltail[j->ltail_len - 1] == '\n') continue;
        if (j->ltail_len >= sizeof j->ltail - 1) {
            size_t drop = sizeof j->ltail / 4;
            memmove(j->ltail, j->ltail + drop, j->ltail_len - drop);
            j->ltail_len -= drop;
        }
        j->ltail[j->ltail_len++] = (char)c;
    }
    j->ltail[j->ltail_len] = 0;
}

void jwrite(const char *s, size_t n)
{
    static int tee = -1;   /* FFSTUDIO_LOG_STDOUT=1 mirrors the in-app terminal (used by --selftest) */
    if (tee < 0) tee = getenv("FFSTUDIO_LOG_STDOUT") != nullptr;
    if (tee) { fwrite(s, 1, n, stdout); fflush(stdout); }
    pthread_mutex_lock(&mu);
    if (current) {
        /* presets print errors in red (BAD); count them to tell failed jobs from finished ones */
        for (size_t i = 0; i + 5 <= n; i++) if (!memcmp(s + i, "\x1b[31m", 5)) current->errors++;
        tail_append(current, s, n);
        current->last_activity = now_s();
    }
    if (loglen + n + 1 > logcap) {
        logcap = (loglen + n + 1) * 2;
        logbuf = realloc(logbuf, logcap);
    }
    memcpy(logbuf + loglen, s, n);
    loglen += n;
    pthread_mutex_unlock(&mu);
}

void jlog(const char *fmt, ...)
{
    char buf[4096];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 3) n = (int)sizeof buf - 3;
    buf[n++] = '\n'; buf[n] = 0;
    jwrite(buf, (size_t)n);
}

void job_output(Job *j, const char *path)
{
    Out *o = calloc(1, sizeof *o);
    o->job = j;
    str_copy(o->path, sizeof o->path, path);
    pthread_mutex_lock(&mu);
    if (out_tail) out_tail->next = o; else out_head = o;
    out_tail = o;
    j->wrote_any = true;
    j->outputs++;
    pthread_mutex_unlock(&mu);
}

void job_set_progress(Job *j, float p) { j->progress = p; }

/* --- progress parsing (lib/ffmpegProgress.ts) --- */
static void parse_progress(Job *j, const char *s, size_t n)
{
    char tmp[4097];
    if (n > 4096) { s += n - 4096; n = 4096; }
    memcpy(tmp, s, n); tmp[n] = 0;
    const char *t = nullptr, *p = tmp;
    while ((p = strstr(p, "time="))) { t = p; p += 5; }
    int h, m; double sec;
    if (t && sscanf(t, "time=%d:%d:%lf", &h, &m, &sec) == 3 && j->cur_duration > 0) {
        double v = (h * 3600 + m * 60 + sec) / j->cur_duration * 100.0;
        v = j->plo + fmin(100, fmax(0, v)) * (j->phi - j->plo) / 100.0;
        j->progress = (float)fmin(99, fmax(0, v));
        return;
    }
    const char *f = nullptr; p = tmp;
    while ((p = strstr(p, "frame="))) { f = p; p += 6; }
    long fr;
    if (j->count_dir[0]) return;   /* progress comes from counting output files */
    if (f && sscanf(f, "frame=%ld", &fr) == 1 && fr > 0) {
        j->progress = (float)fmin(99, fmax(1, log10((double)fr + 1) * 25));
        return;
    }
    /* realesrgan prints "12.50%" */
    const char *pc = strrchr(tmp, '%');
    if (pc && pc > tmp) {
        const char *b = pc - 1;
        while (b > tmp && (b[-1] == '.' || (b[-1] >= '0' && b[-1] <= '9'))) b--;
        double v = atof(b);
        if (v > 0 && v <= 100) j->progress = (float)fmin(99, j->plo + v * (j->phi - j->plo) / 100.0);
    }
}

typedef struct { Job *j; } ExecCtx;

static int count_files(const char *dir)
{
    int n = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) n += e->d_name[0] != '.';
    closedir(d);
    return n;
}

/* called by proc_run every ~250 ms while a command runs (s == nullptr) */
static void on_tick(Job *j)
{
    pid_t pid = j->pid;
    double t = now_s();
    if (pid > 0 && j->stop_sent) kill(-pid, j->paused ? SIGSTOP : SIGCONT);   /* keep pause state in sync */
    if (j->paused) { j->last_activity = t; return; }
    if (j->count_dir[0] && j->count_total > 0) {
        static double last_count;
        if (t - last_count > 0.5) {
            last_count = t;
            int c = count_files(j->count_dir);
            if (c != j->count_seen) { j->count_seen = c; j->last_activity = t; }
            j->progress = (float)fmin(99, j->plo + (j->phi - j->plo) * fmin(1.0, (double)c / j->count_total));
        }
    }
    if (j->watchdog > 0 && pid > 0 && !j->timed_out && t - j->last_activity > j->watchdog) {
        j->timed_out = 1;
        kill(-pid, SIGKILL);
        jlog("\x1b[33mwatchdog: no output or progress for %d s — stopped %s%s", j->watchdog,
             j->last_cmd[0] ? j->last_cmd : "the command", "\x1b[0m");
    }
}

static void on_chunk(void *ctx, const char *s, size_t n, bool is_err)
{
    Job *j = ((ExecCtx *)ctx)->j;
    if (!s) { on_tick(j); return; }
    if (memmem(s, n, "vkQueueSubmit failed", 20) || memmem(s, n, "context is lost", 15) || memmem(s, n, "VK_ERROR", 8) ||
        memmem(s, n, "vkAllocateMemory failed", 23) || memmem(s, n, "vkWaitForFences failed", 22)) j->vk_errors++;
    if (is_err) {
        jwrite("\x1b[33m", 5); jwrite(s, n); jwrite("\x1b[0m", 4);
        parse_progress(j, s, n);
    } else {
        jwrite(s, n);
    }
    /* keep a tail for error inspection (e.g. Vulkan failures) */
    if (n >= sizeof j->tail) { memcpy(j->tail, s + n - (sizeof j->tail - 1), sizeof j->tail - 1); j->tail_len = sizeof j->tail - 1; }
    else {
        if (j->tail_len + n >= sizeof j->tail) {
            size_t drop = j->tail_len + n - (sizeof j->tail - 1);
            memmove(j->tail, j->tail + drop, j->tail_len - drop);
            j->tail_len -= drop;
        }
        memcpy(j->tail + j->tail_len, s, n);
        j->tail_len += n;
    }
    j->tail[j->tail_len] = 0;
}

static bool needs_quote(const char *a)
{
    if (!*a) return true;
    for (const char *p = a; *p; p++)
        if (*p == ' ' || *p == '"' || *p == '\'' || *p == ';' || *p == '[' || *p == '(' || *p == '|' || *p == '&') return true;
    return false;
}

int jexec(Job *j, char *const argv[])
{
    if (j->cancel) return 130;
    char line[8192]; size_t n = 0;
    for (int i = 0; argv[i] && n < sizeof line - 8; i++) {
        bool q = needs_quote(argv[i]);
        n += (size_t)snprintf(line + n, sizeof line - n, "%s%s%s%s", i ? " " : "", q ? "\"" : "", argv[i], q ? "\"" : "");
    }
    /* paused between two commands: don't start the next one until resumed */
    while (j->paused && !j->cancel) { struct timespec ts = { 0, 100000000 }; nanosleep(&ts, nullptr); }
    if (j->cancel) return 130;
    pthread_mutex_lock(&mu);
    str_copy(j->last_cmd, sizeof j->last_cmd, line);
    pthread_mutex_unlock(&mu);
    jlog("\x1b[90m%s\x1b[0m", line);
    j->last_activity = now_s();
    j->timed_out = 0;
    j->vk_errors = 0;
    j->tail_len = 0; j->tail[0] = 0;
    ExecCtx ctx = { j };
    pid_t pid = 0;
    int rc = proc_run(argv, outputs_dir(), on_chunk, &ctx, (pid_t *)&j->pid);
    (void)pid;
    j->pid = 0;
    if (j->cancel) return 130;
    return rc;
}

static void *worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&mu);
        while (!q_head && !stop) pthread_cond_wait(&cv, &mu);
        if (stop) { pthread_mutex_unlock(&mu); return nullptr; }
        Job *j = q_head;
        q_head = j->next; if (!q_head) q_tail = nullptr;
        j->next = nullptr;
        current = j;
        pthread_mutex_unlock(&mu);

        j->progress = -1;
        j->t_start = j->last_activity = now_s();
        if (j->phi <= 0) j->phi = 100;
        presets_run(j);
        j->t_end = now_s();

        pthread_mutex_lock(&mu);
        current = nullptr;
        j->next = done_head; done_head = j;
        pthread_mutex_unlock(&mu);
    }
}

void jobs_init(void)
{
    pthread_create(&worker, nullptr, worker_main, nullptr);
}

void jobs_shutdown(void)
{
    jobs_cancel_all();
    pthread_mutex_lock(&mu);
    stop = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(worker, nullptr);
}

Job *job_new(JobKind kind, const char *label)
{
    Job *j = calloc(1, sizeof *j);
    j->id = ++next_id;
    j->kind = kind;
    j->progress = -1;
    str_copy(j->label, sizeof j->label, label);
    j->opt = app.opt;
    return j;
}

void job_add_input_node(Job *j, const Node *n)
{
    if (j->n_inputs >= MAX_JOB_INPUTS) return;
    if (j->n_inputs == j->cap_inputs) {
        j->cap_inputs = j->cap_inputs ? j->cap_inputs * 2 : 8;
        j->inputs = realloc(j->inputs, sizeof(JobInput) * (size_t)j->cap_inputs);
    }
    JobInput *in = &j->inputs[j->n_inputs++];
    str_copy(in->path, sizeof in->path, n->path);
    in->kind = n->kind; in->w = n->nat_w; in->h = n->nat_h;
    in->duration = n->duration; in->fps = n->fps; in->has_audio = n->has_audio;
    str_copy(in->vcodec, sizeof in->vcodec, n->vcodec);
    str_copy(in->acodec, sizeof in->acodec, n->acodec);
    in->x = n->x; in->node_id = n->id;
}

void job_submit(Job *j)
{
    if (!j->out_dir[0]) str_copy(j->out_dir, sizeof j->out_dir, outputs_dir());   /* the project it belongs to */
    pthread_mutex_lock(&mu);
    if (q_tail) q_tail->next = j; else q_head = j;
    q_tail = j;
    bool busy = current != nullptr || q_head != j;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    if (busy) terminal_writeln("\x1b[90m(queued — runs after the current job)\x1b[0m");
}

bool jobs_running(void)
{
    pthread_mutex_lock(&mu);
    bool r = current != nullptr || q_head != nullptr || done_head != nullptr || out_head != nullptr || loglen > 0;
    pthread_mutex_unlock(&mu);
    return r;
}

int jobs_queued(void)
{
    pthread_mutex_lock(&mu);
    int n = 0;
    for (Job *j = q_head; j; j = j->next) n++;
    pthread_mutex_unlock(&mu);
    return n;
}

const Job *jobs_current(void) { return current; }

bool jobs_snapshot(char *label, size_t cap, float *progress, JobKind *kind)
{
    pthread_mutex_lock(&mu);
    bool r = current != nullptr;
    if (r) { str_copy(label, cap, current->label); *progress = current->progress; *kind = current->kind; }
    pthread_mutex_unlock(&mu);
    return r;
}

void jobs_cancel_all(void)
{
    pthread_mutex_lock(&mu);
    while (q_head) {
        Job *j = q_head; q_head = j->next;
        if (j->argv) { for (int i = 0; j->argv[i]; i++) free(j->argv[i]); free(j->argv); }
        free(j->inputs); free(j->gen);
        free(j);
    }
    q_tail = nullptr;
    if (current) {
        current->cancel = 1;
        current->paused = 0;
        pid_t pid = current->pid;
        if (pid > 0) { kill(-pid, SIGTERM); kill(-pid, SIGCONT); }
    }
    pthread_mutex_unlock(&mu);
}

void jobs_cancel(int id)
{
    pthread_mutex_lock(&mu);
    if (current && current->id == id) {
        current->cancel = 1;
        current->paused = 0;
        pid_t pid = current->pid;
        if (pid > 0) { kill(-pid, SIGTERM); kill(-pid, SIGCONT); }
    } else {
        Job *prev = nullptr;
        for (Job *j = q_head; j; prev = j, j = j->next) {
            if (j->id != id) continue;
            if (prev) prev->next = j->next; else q_head = j->next;
            if (q_tail == j) q_tail = prev;
            /* keep a record so the panel shows it as cancelled */
            if (nhist == HIST) nhist--;
            memmove(&hist[1], &hist[0], sizeof hist[0] * (size_t)nhist);
            hist[0] = (JobView){ .id = j->id, .kind = j->kind, .state = JS_CANCELLED, .progress = -1, .n_inputs = j->n_inputs };
            str_copy(hist[0].label, sizeof hist[0].label, j->label);
            nhist++;
            if (j->argv) { for (int i = 0; j->argv[i]; i++) free(j->argv[i]); free(j->argv); }
            free(j->inputs); free(j->gen); free(j);
            break;
        }
    }
    pthread_mutex_unlock(&mu);
}

void jobs_pause(int id, bool pause)
{
    pthread_mutex_lock(&mu);
    if (current && current->id == id && !current->cancel) {
        current->paused = pause;
        current->stop_sent = true;
        if (!pause) current->last_activity = now_s();
        pid_t pid = current->pid;
        if (pid > 0) kill(-pid, pause ? SIGSTOP : SIGCONT);
    }
    pthread_mutex_unlock(&mu);
}

static void view_of(const Job *j, JobView *v, JobState st)
{
    *v = (JobView){ .id = j->id, .kind = j->kind, .state = st, .progress = j->progress, .t_start = j->t_start,
                    .t_end = j->t_end, .outputs = j->outputs, .n_inputs = j->n_inputs };
    str_copy(v->label, sizeof v->label, j->label);
    str_copy(v->cmd, sizeof v->cmd, j->last_cmd);
    str_copy(v->tail, sizeof v->tail, j->ltail);
}

int jobs_list(JobView *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&mu);
    if (current && n < max) view_of(current, &out[n++], current->paused ? JS_PAUSED : JS_RUNNING);
    for (Job *j = q_head; j && n < max; j = j->next) view_of(j, &out[n++], JS_QUEUED);
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < nhist && n < max; i++) out[n++] = hist[i];
    return n;
}

void jobs_clear_history(void) { nhist = 0; }
int  jobs_history_count(void) { return nhist; }

static Placement *place_for(Job *j)
{
    for (int i = 0; i < 16; i++) if (places[i].set && places[i].job_id == j->id) return &places[i];
    int slot = 0;
    for (int i = 0; i < 16; i++) if (!places[i].set) { slot = i; break; }
    Placement *p = &places[slot];
    int ids[MAX_JOB_INPUTS], n = 0;
    for (int i = 0; i < j->n_inputs; i++) if (node_by_id(j->inputs[i].node_id)) ids[n++] = j->inputs[i].node_id;
    Vector2 a = output_anchor(ids, n);
    *p = (Placement){ j->id, a.x, a.y, 0, true };
    return p;
}

void jobs_poll(void)
{
    /* 1. stream log text */
    pthread_mutex_lock(&mu);
    if (loglen) {
        char *b = logbuf; size_t n = loglen;
        logbuf = nullptr; loglen = logcap = 0;
        pthread_mutex_unlock(&mu);
        terminal_feed(b, n);
        free(b);
        pthread_mutex_lock(&mu);
    }
    /* 2. outputs -> canvas nodes (grab finished jobs atomically with their outputs) */
    Out *outs = out_head; out_head = out_tail = nullptr;
    Job *done = done_head; done_head = nullptr;
    pthread_mutex_unlock(&mu);
    const Job *undo_job = nullptr;   /* one undo step per job's outputs */
    while (outs) {
        Out *o = outs; outs = o->next;
        Placement *p = place_for(o->job);
        float x = p->ax, y = p->ay;
        if (o->job->kind == JOB_EXTRACT) {     /* frame grids: 8 per row */
            int col = p->count % 8, row = p->count / 8;
            x += col * 200.f; y += row * 160.f;
        } else {
            y += p->count * 40.f;              /* mediaStore: anchor.y + i * 40 */
        }
        bool here = !o->job->out_dir[0] || !strcmp(o->job->out_dir, outputs_dir());   /* still in the job's project? */
        Node *en = o->job->kind == JOB_EDIT && here ? node_by_id(o->job->opt.ed_node) : nullptr;
        if (here && o->job != undo_job) { undo_job = o->job; undo_push(o->job->label); }
        if (en && o->job->opt.ed_op == 0) {   /* Trim: the kept part is a new node next to the original, which stays as it was */
            float nx = en->x + (en->disp_w > 0 ? en->disp_w : 320) + 40, ny = en->y;
            for (bool hit = true; hit;) {   /* don't stack repeated trims / pastes on top of each other */
                hit = false;
                for (int k = 0; k < nodes.count; k++) if (fabsf(nodes.items[k].x - nx) < 1 && fabsf(nodes.items[k].y - ny) < 1) { hit = true; ny += 40; }
            }
            media_add(o->path, nx, ny, true);
            en->a_sel0 = en->a_sel1 = 0;
            shelf_add_for(o->path, o->job->out_dir);
            free(o);
            continue;
        }
        if (en) {   /* trimmer edit: the node now shows the edited file (the previous file stays on disk) */
            double at = o->job->opt.ed_op == 1 ? o->job->opt.ed_a : o->job->opt.ed_op == 2 ? o->job->opt.ed_at + (o->job->opt.ed_clip_b - o->job->opt.ed_clip_a) : 0;
            str_copy(en->path, sizeof en->path, o->path);
            str_copy(en->name, sizeof en->name, path_base(o->path));
            media_reload(en);
            en->a_pos = at;
            shelf_add_for(o->path, o->job->out_dir);
            free(o);
            continue;
        }
        if (here && media_add(o->path, x, y, true) > 0) p->count++;
        if (o->job->kind != JOB_EXTRACT) shelf_add_for(o->path, o->job->out_dir);
        if (o->job->kind == JOB_IMAGINE && here) shelf_tag(o->path, "grok", true);   /* prompt + params: <file>.json */
        free(o);
    }
    /* 3. finished jobs (first flush log text written just before they finished) */
    if (done) {
        pthread_mutex_lock(&mu);
        char *b = logbuf; size_t n = loglen;
        logbuf = nullptr; loglen = logcap = 0;
        pthread_mutex_unlock(&mu);
        if (b) { terminal_feed(b, n); free(b); }
    }
    while (done) {
        Job *j = done; done = j->next;
        int added = 0;
        for (int i = 0; i < 16; i++) {
            if (places[i].set && places[i].job_id == j->id) {
                added = places[i].count;
                if (places[i].count > 0)
                    terminal_writeln(TextFormat("\x1b[32m→\x1b[0m added %d output(s) to canvas", places[i].count));
                places[i].set = false;
            }
        }
#if !FFS_TERMINAL
        status_job_done(j, added);
#else
        (void)added;
#endif
        if (j->kind != JOB_HEALTH) {
            if (nhist == HIST) nhist--;
            memmove(&hist[1], &hist[0], sizeof hist[0] * (size_t)nhist);
            view_of(j, &hist[0], j->cancel ? JS_CANCELLED : j->errors > 0 ? JS_FAILED : JS_DONE);
            if (hist[0].state == JS_DONE) hist[0].progress = 100;
            nhist++;
        }
        if (j->argv) { for (int i = 0; j->argv[i]; i++) free(j->argv[i]); free(j->argv); }
        free(j->inputs); free(j->gen);
        free(j);
    }
    /* 4. node operation overlays */
    for (int i = 0; i < nodes.count; i++) nodes.items[i].op.op_active = 0;
    pthread_mutex_lock(&mu);
    if (current) {
        for (int i = 0; i < current->n_inputs; i++) {
            Node *n = node_by_id(current->inputs[i].node_id);
            if (!n) continue;
            n->op.op_active = 1;
            str_copy(n->op.label, sizeof n->op.label, current->label);
            n->op.progress = current->progress;
        }
        ui.busy = true;
    }
    for (Job *j = q_head; j; j = j->next) {
        for (int i = 0; i < j->n_inputs; i++) {
            Node *n = node_by_id(j->inputs[i].node_id);
            if (!n || n->op.op_active) continue;
            n->op.op_active = 2;
            str_copy(n->op.label, sizeof n->op.label, "Queued");
            n->op.progress = -2;
        }
    }
    pthread_mutex_unlock(&mu);
}
