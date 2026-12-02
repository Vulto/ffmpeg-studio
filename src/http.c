/* HTTP(S) requests for Grok Imagine.
 * Default build: libcurl + mbedTLS linked statically (third_party/deps), run on the job's worker thread —
 * no process, the API key only ever lives in memory (an Authorization header in a curl_slist that is
 * wiped and freed after the request; never logged, never on disk).
 * Fallback (deps built before the curl step, or a dev build without libcurl): the system curl program,
 * with the key in a private -K config file inside the caller's 0700 temp folder, removed right after. */
#include "app.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if FFS_LIBCURL
#include <curl/curl.h>
#include <threads.h>

static once_flag g_once = ONCE_FLAG_INIT;
static char g_ca[512];          /* system CA bundle, if any */

static void http_init(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    const char *env = getenv("SSL_CERT_FILE");
    static const char *cands[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                                   "/etc/ssl/ca-bundle.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
                                   "/etc/ssl/cert.pem" };
    if (env && *env && access(env, R_OK) == 0) { str_copy(g_ca, sizeof g_ca, env); return; }
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++)
        if (access(cands[i], R_OK) == 0) { str_copy(g_ca, sizeof g_ca, cands[i]); return; }
}

typedef struct { Job *j; bool progress; } Xfer;

static int xfer_cb(void *ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    (void)ut; (void)un;
    const Xfer *x = ud;
    Job *j = x->j;
    if (j && x->progress && dt > 0) {
        j->progress = (float)fmin(99, j->plo + (j->phi - j->plo) * (double)dn / (double)dt);
        j->last_activity = now_s();
    }
    return j && j->cancel ? 1 : 0;
}

const char *http_backend(void) { return "libcurl (built in)"; }

int http_fetch(Job *j, const HttpReq *r, char *err, size_t cap)
{
    call_once(&g_once, http_init);
    err[0] = 0;
    if (!strncmp(r->url, "https:", 6) && !g_ca[0]) {
        snprintf(err, cap, "no CA certificates found on this system (set SSL_CERT_FILE to a PEM bundle)");
        return -1;
    }
    char part[PATH_MAX + 8]; snprintf(part, sizeof part, "%s.part", r->out_file);
    FILE *out = fopen(part, "wb");
    if (!out) { snprintf(err, cap, "cannot write %s", part); return -1; }
    FILE *body = nullptr; long blen = 0;
    if (r->body_file) {
        body = fopen(r->body_file, "rb");
        if (!body) { fclose(out); unlink(part); snprintf(err, cap, "cannot read the request body"); return -1; }
        fseek(body, 0, SEEK_END); blen = ftell(body); fseek(body, 0, SEEK_SET);
    }
    CURL *h = curl_easy_init();
    struct curl_slist *hd = nullptr;
    char auth[700] = "";
    if (r->bearer) { snprintf(auth, sizeof auth, "Authorization: Bearer %s", r->bearer); hd = curl_slist_append(hd, auth); explicit_bzero(auth, sizeof auth); }
    if (body) hd = curl_slist_append(hd, "Content-Type: application/json");
    char ebuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(h, CURLOPT_URL, r->url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hd);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, out);          /* default write callback: fwrite */
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, ebuf);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, r->timeout > 0 ? r->timeout : 900L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    Xfer xf = { j, r->progress };
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &xf);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");    /* gzip/deflate via zlib */
    curl_easy_setopt(h, CURLOPT_USERAGENT, "ffmpeg-studio");
    if (g_ca[0]) curl_easy_setopt(h, CURLOPT_CAINFO, g_ca);
    if (r->follow) { curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L); curl_easy_setopt(h, CURLOPT_MAXREDIRS, 10L);
                     curl_easy_setopt(h, CURLOPT_UNRESTRICTED_AUTH, 0L); }   /* the key never follows a redirect off-host */
    if (body) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_READDATA, body);       /* default read callback: fread */
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)blen);
    }
    CURLcode rc = curl_easy_perform(h);
    long code = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    for (struct curl_slist *s = hd; s; s = s->next) explicit_bzero(s->data, strlen(s->data));
    curl_slist_free_all(hd);
    curl_easy_cleanup(h);
    if (body) fclose(body);
    bool wrote = fclose(out) == 0;
    if (rc == CURLE_ABORTED_BY_CALLBACK || (j && j->cancel)) { unlink(part); return -130; }
    if (rc != CURLE_OK || !wrote) {
        unlink(part);
        snprintf(err, cap, "%s", rc != CURLE_OK ? (ebuf[0] ? ebuf : curl_easy_strerror(rc)) : "write error");
        if (r->bearer && strlen(r->bearer) >= 8) for (char *p; (p = strstr(err, r->bearer));) memset(p, '*', strlen(r->bearer));
        return -1;
    }
    if (rename(part, r->out_file) != 0) { unlink(part); snprintf(err, cap, "cannot write %s", r->out_file); return -1; }
    return (int)code;
}

#else   /* ---------------------------------------------------------------- curl program fallback */

const char *http_backend(void) { return "curl program (fallback: libcurl not built)"; }

static int last_status(const char *hdr)    /* last status line (after redirects / 100-continue) */
{
    FILE *f = fopen(hdr, "rb");
    int code = 0; char line[1024];
    while (f && fgets(line, sizeof line, f)) if (!strncmp(line, "HTTP/", 5)) sscanf(line, "%*s %d", &code);
    if (f) fclose(f);
    return code;
}

int http_fetch(Job *j, const HttpReq *r, char *err, size_t cap)
{
    err[0] = 0;
    char cfg[PATH_MAX + 16], hdr[PATH_MAX + 16], data[PATH_MAX + 2], tmo[16];
    snprintf(cfg, sizeof cfg, "%s/auth.cfg", r->tmp_dir);
    snprintf(hdr, sizeof hdr, "%s/headers.txt", r->tmp_dir);
    snprintf(tmo, sizeof tmo, "%ld", r->timeout > 0 ? r->timeout : 900L);
    unlink(r->out_file); unlink(hdr);
    int fd = open(cfg, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) { snprintf(err, cap, "cannot write the curl config"); return -1; }
    char line[700]; int n = r->bearer ? snprintf(line, sizeof line, "header = \"Authorization: Bearer %s\"\n", r->bearer) : 0;
    bool ok = n == 0 || write(fd, line, (size_t)n) == n;
    explicit_bzero(line, sizeof line);
    close(fd);
    if (!ok) { unlink(cfg); snprintf(err, cap, "cannot write the curl config"); return -1; }
    const char *argv[24]; int k = 0;
    argv[k++] = "curl"; argv[k++] = "-sS"; argv[k++] = "--max-time"; argv[k++] = tmo; argv[k++] = "-K"; argv[k++] = cfg;
    if (r->follow) argv[k++] = "-L";
    if (r->body_file) { snprintf(data, sizeof data, "@%s", r->body_file);
                        argv[k++] = "-H"; argv[k++] = "Content-Type: application/json"; argv[k++] = "--data-binary"; argv[k++] = data; }
    argv[k++] = "-D"; argv[k++] = hdr; argv[k++] = "-o"; argv[k++] = r->out_file; argv[k++] = r->url; argv[k] = nullptr;
    int rc;
    if (r->quiet) { char out[1024]; rc = proc_capture((char **)argv, out, sizeof out); }
    else rc = jexec(j, (char **)argv);
    unlink(cfg);
    if (rc == 130 || (j && j->cancel)) return -130;
    if (rc != 0) { snprintf(err, cap, "curl failed (exit %d): network or DNS problem?", rc); return -1; }
    int code = last_status(hdr);
    unlink(hdr);
    return code;
}
#endif
