/* Subprocess helpers: posix_spawn with pipes, own process group, stdin=/dev/null. */
#include "app.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Atomic int proc_spawns;   /* every process started; the selftest checks paths that must start none */

_Atomic int proc_spawns_external;

/* "ffmpeg …" runs the engine built into this binary: /proc/self/exe --ffmpeg …, with the x264
 * options (GPL, not in this build) mapped onto OpenH264 (BSD).  Returns argv itself when nothing
 * changes; otherwise a malloc'ed vector (free with engine_free). */
static bool is_engine(const char *a0) { return FFS_BUILTIN_FFMPEG && a0 && !strcmp(a0, "ffmpeg"); }

static char **engine_argv(char *const argv[])
{
    /* Real-ESRGAN built in (src/ai); FFS_EXTERNAL_AI=1 uses a realesrgan-ncnn-vulkan program from PATH instead (tests, own builds) */
    if (FFS_NCNN && argv[0] && (!strcmp(argv[0], "realesrgan-ncnn-vulkan") || !strcmp(argv[0], "rife-ncnn-vulkan")) && !getenv("FFS_EXTERNAL_AI")) {
        int n = 0; while (argv[n]) n++;
        char **v = calloc((size_t)n + 2, sizeof *v);
        v[0] = strdup("/proc/self/exe"); v[1] = strdup(argv[0][0] == 'r' && argv[0][1] == 'i' ? "--rife" : "--realesrgan");
        for (int i = 1; i < n; i++) v[i + 1] = strdup(argv[i]);
        return v;
    }
    if (!is_engine(argv[0])) return (char **)argv;
    int n = 0; while (argv[n]) n++;
    char **v = calloc((size_t)n * 3 + 8, sizeof *v);
    int k = 0;
    v[k++] = strdup("/proc/self/exe"); v[k++] = strdup("--ffmpeg");
    bool h264 = false;
    for (int i = 1; i < n; i++) if (!strcmp(argv[i], "libx264") && i > 1 && (!strcmp(argv[i - 1], "-c:v") || !strcmp(argv[i - 1], "-vcodec") || !strcmp(argv[i - 1], "-codec:v"))) h264 = true;
    for (int i = 1; i < n; i++) {
        const char *a = argv[i], *nx = i + 1 < n ? argv[i + 1] : nullptr;
        if (h264 && nx && (!strcmp(a, "-preset") || !strcmp(a, "-tune") || !strcmp(a, "-x264-params") || !strcmp(a, "-x264opts"))) { i++; continue; }
        if (h264 && nx && !strcmp(a, "-crf")) {   /* x264 CRF → OpenH264 constant-quality range around the same QP */
            int crf = atoi(nx); i++;
            int lo = crf - 4 < 10 ? 10 : crf - 4, hi = crf + 4 > 51 ? 51 : crf + 4;
            char b[16];
            v[k++] = strdup("-rc_mode"); v[k++] = strdup("quality");
            v[k++] = strdup("-qmin"); snprintf(b, sizeof b, "%d", lo); v[k++] = strdup(b);
            v[k++] = strdup("-qmax"); snprintf(b, sizeof b, "%d", hi); v[k++] = strdup(b);
            v[k++] = strdup("-b:v"); v[k++] = strdup("0");
            continue;
        }
        v[k++] = strdup(!strcmp(a, "libx264") ? "libopenh264" : a);
    }
    v[k] = nullptr;
    return v;
}

static void engine_free(char **v, char *const argv[])
{
    if ((char *const *)v == argv) return;
    for (int i = 0; v[i]; i++) free(v[i]);
    free(v);
}

/* FFS_TRACE_SPAWN=1 prints every process ffmpeg-studio starts (audit of external dependencies) */
static void proc_note_spawn(char *const argv[])
{
    proc_spawns++;
    bool self = argv[0] && !strcmp(argv[0], "/proc/self/exe");
    if (!self) proc_spawns_external++;
    if (getenv("FFS_TRACE_SPAWN")) {
        fprintf(stderr, self ? "[spawn self]" : "[spawn]");
        for (int i = 0; argv[i] && i < 12; i++) fprintf(stderr, " %s", argv[i]);
        fprintf(stderr, "\n");
    }
}

extern char **environ;

/* posix_spawnp with a working directory. posix_spawn_file_actions_addchdir_np needs glibc 2.29; the portable
 * release is built against glibc 2.28 (make release), where a cwd falls back to fork + chdir + exec with the
 * same child setup (stdin /dev/null, stdout/stderr, own process group, SIGPIPE/SIGINT default). */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29))
#define HAVE_SPAWN_CHDIR 1
#else
#define HAVE_SPAWN_CHDIR 0
#endif

static int spawn_cwd(pid_t *pid, char **ev, posix_spawn_file_actions_t *fa, posix_spawnattr_t *at, const char *cwd, int out, int err)
{
    if (!cwd || !*cwd) return posix_spawnp(pid, ev[0], fa, at, ev, environ);
#if HAVE_SPAWN_CHDIR
    (void)out; (void)err;
    posix_spawn_file_actions_addchdir_np(fa, cwd);
    return posix_spawnp(pid, ev[0], fa, at, ev, environ);
#else
    int ep[2];
    if (pipe2(ep, O_CLOEXEC)) return errno;
    pid_t p = fork();
    if (p < 0) { int e = errno; close(ep[0]); close(ep[1]); return e; }
    if (p == 0) {   /* child: async-signal-safe calls only */
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL); signal(SIGINT, SIG_DFL);
        int nul = open("/dev/null", O_RDWR);
        dup2(nul, 0); dup2(out, 1); dup2(err >= 0 ? err : nul, 2);
        if (chdir(cwd) == 0) execvp(ev[0], ev);
        int e = errno;
        if (write(ep[1], &e, sizeof e) < 0) _exit(127);
        _exit(127);
    }
    close(ep[1]);
    int e = 0; ssize_t n;
    while ((n = read(ep[0], &e, sizeof e)) < 0 && errno == EINTR) {}
    close(ep[0]);
    if (n == (ssize_t)sizeof e) { while (waitpid(p, nullptr, 0) < 0 && errno == EINTR) {} return e; }   /* exec failed */
    *pid = p;
    return 0;
#endif
}

pid_t spawn_piped(char *const argv[], const char *cwd, int *out_fd, bool merge_stderr)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    if (merge_stderr) posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
    else posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_setpgroup(&at, 0);
    sigset_t def; sigemptyset(&def); sigaddset(&def, SIGPIPE); sigaddset(&def, SIGINT);
    posix_spawnattr_setsigdefault(&at, &def);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
    pid_t pid = -1;
    char **ev = engine_argv(argv);
    proc_note_spawn(ev);
    int rc = spawn_cwd(&pid, ev, &fa, &at, cwd, fds[1], merge_stderr ? fds[1] : -1);
    engine_free(ev, argv);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); errno = rc; return -1; }
    *out_fd = fds[0];
    return pid;
}

int wait_exit(pid_t pid)
{
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 1;
}

int proc_run(char *const argv[], const char *cwd, ProcLineFn fn, void *ctx, pid_t *pid_out)
{
    /* separate stdout / stderr pipes so the terminal can colour them like the web app */
    int po[2], pe[2];
    if (pipe2(po, O_CLOEXEC) || pipe2(pe, O_CLOEXEC)) return 127;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, po[1], 1);
    posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
    sigset_t def; sigemptyset(&def); sigaddset(&def, SIGPIPE); sigaddset(&def, SIGINT);
    posix_spawnattr_setsigdefault(&at, &def);
    posix_spawnattr_setpgroup(&at, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
    pid_t pid = -1;
    char **ev = engine_argv(argv);
    proc_note_spawn(ev);
    int rc = spawn_cwd(&pid, ev, &fa, &at, cwd, po[1], pe[1]);
    engine_free(ev, argv);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(po[1]); close(pe[1]);
    if (rc != 0) {
        close(po[0]); close(pe[0]);
        char msg[512];
        int n = snprintf(msg, sizeof msg, "%s: %s\n", argv[0], strerror(rc));
        if (fn) fn(ctx, msg, (size_t)n, true);
        return 127;
    }
    if (pid_out) *pid_out = pid;
    struct pollfd pf[2] = { { po[0], POLLIN, 0 }, { pe[0], POLLIN, 0 } };
    int open_fds = 2;
    double last_tick = 0;
    char buf[4096];
    while (open_fds > 0) {
        int pr = poll(pf, 2, 250);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        /* periodic tick (watchdog, pause, file-count progress), also while output streams */
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        double t = (double)ts.tv_sec + ts.tv_nsec / 1e9;
        if (pr == 0 || t - last_tick >= 0.25) { last_tick = t; if (fn) fn(ctx, nullptr, 0, false); }
        if (pr == 0) continue;
        for (int i = 0; i < 2; i++) {
            if (pf[i].fd < 0 || !(pf[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = read(pf[i].fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { close(pf[i].fd); pf[i].fd = -1; open_fds--; continue; }
            if (fn) fn(ctx, buf, (size_t)n, i == 1);
        }
    }
    int code = wait_exit(pid);
    if (pid_out) *pid_out = 0;
    return code;
}

int proc_capture(char *const argv[], char *out, size_t cap)
{
    int fd;
    pid_t pid = spawn_piped(argv, nullptr, &fd, true);
    if (pid < 0) { if (cap) out[0] = 0; return 127; }
    size_t got = 0;
    char tmp[4096];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        size_t c = (size_t)n;
        if (got + c >= cap) c = cap > got + 1 ? cap - got - 1 : 0;
        memcpy(out + got, tmp, c); got += c;
    }
    if (cap) out[got] = 0;
    close(fd);
    return wait_exit(pid);
}

int proc_capture_stdout(char *const argv[], unsigned char *out, size_t cap, size_t *got_out)
{
    int fd;
    pid_t pid = spawn_piped(argv, nullptr, &fd, false);
    if (pid < 0) return 127;
    size_t got = 0;
    for (;;) {
        if (got >= cap) { /* drain */
            char sink[4096];
            ssize_t n = read(fd, sink, sizeof sink);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            continue;
        }
        ssize_t n = read(fd, out + got, cap - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got_out) *got_out = got;
    return wait_exit(pid);
}

bool path_has_exe(const char *bin)
{
    if (strchr(bin, '/')) return access(bin, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    char buf[PATH_MAX];
    const char *p = path;
    while (*p) {
        const char *e = strchr(p, ':');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        snprintf(buf, sizeof buf, "%.*s/%s", (int)n, p, bin);
        struct stat st;
        if (stat(buf, &st) == 0 && S_ISREG(st.st_mode) && access(buf, X_OK) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

static void *reaper(void *arg) { waitpid((pid_t)(intptr_t)arg, nullptr, 0); return nullptr; }

void spawn_detached(char *const argv[])
{
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
    pid_t pid;
    char **ev = engine_argv(argv);
    proc_note_spawn(ev);
    int src = posix_spawnp(&pid, ev[0], &fa, &at, ev, environ);
    engine_free(ev, argv);
    if (src == 0) {
        pthread_t th;   /* reap in the background so no zombie is left behind */
        if (pthread_create(&th, nullptr, reaper, (void *)(intptr_t)pid) == 0) pthread_detach(th);
    }
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
}
