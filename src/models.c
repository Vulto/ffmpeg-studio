/* AI models on first use (C6c): Real-ESRGAN and RIFE ncnn models are downloaded once from pinned official
 * URLs (src/models_catalog.h) through http_fetch (built-in libcurl), SHA-256 checked, and stored in
 * $XDG_CACHE_HOME/ffmpeg-studio/models (~/.cache/…). Models already on disk (FFS_MODELS, ~/.local/share,
 * next to the binary, distro packages) are used as they are; none of them is required.
 * FFS_MODELS_BASE_URL replaces the download host (a mirror; the selftest's local server); the SHA-256 check
 * stays. FFS_NO_MODEL_DOWNLOAD=1 turns downloads off. */
#include "app.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "models_catalog.h"

static const char *DIM = "\x1b[90m", *RST = "\x1b[0m";

#define N_ESR  (int)(sizeof ESR_FILES / sizeof ESR_FILES[0])
#define N_RIFE (int)(sizeof RIFE_FILES / sizeof RIFE_FILES[0])

/* ---------------------------------------------------------------- SHA-256 (FIPS 180-4) */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } Sha256;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(Sha256 *s, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_init(Sha256 *s)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof iv); s->len = 0; s->n = 0;
}

static void sha_update(Sha256 *s, const void *data, size_t n)
{
    const uint8_t *p = data;
    s->len += n;
    while (n) {
        size_t k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k); s->n += k; p += k; n -= k;
        if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
    }
}

static void sha_hex(Sha256 *s, char out[65])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, z = 0;
    sha_update(s, &pad, 1);
    while (s->n != 56) sha_update(s, &z, 1);
    uint8_t L[8]; for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, L, 8);
    for (int i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", s->h[i]);
}

void sha256_hex(const void *data, size_t n, char out[65])
{
    Sha256 s; sha_init(&s); sha_update(&s, data, n); sha_hex(&s, out);
}

bool sha256_file(const char *path, char out[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    Sha256 s; sha_init(&s);
    static _Thread_local unsigned char buf[1 << 16];
    for (size_t r; (r = fread(buf, 1, sizeof buf, f)) > 0;) sha_update(&s, buf, r);
    bool ok = !ferror(f);
    fclose(f);
    sha_hex(&s, out);
    return ok;
}

/* ---------------------------------------------------------------- paths */
const char *models_cache_dir(void)
{
    static _Thread_local char d[PATH_MAX];
    const char *x = getenv("XDG_CACHE_HOME"), *h = getenv("HOME");
    if (x && *x == '/') snprintf(d, sizeof d, "%s/ffmpeg-studio/models", x);
    else snprintf(d, sizeof d, "%s/.cache/ffmpeg-studio/models", h && *h ? h : "/tmp");
    return d;
}

static bool mkdirs(const char *path)
{
    char p[PATH_MAX]; str_copy(p, sizeof p, path);
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; if (mkdir(p, 0755) && errno != EEXIST) return false; *s = '/'; }
    return mkdir(p, 0755) == 0 || errno == EEXIST;
}

bool models_download_allowed(void)
{
    const char *e = getenv("FFS_NO_MODEL_DOWNLOAD");
    return !(e && *e && strcmp(e, "0"));
}

static const ModelFile *find_entry(const ModelFile *t, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(t[i].name, name)) return &t[i];
    return nullptr;
}

/* model folder names RIFE can download (rife, rife-HD, … rife-v4.6), in catalog order */
int models_rife_catalog(char (*names)[48], int max)
{
    int n = 0;
    for (int i = 0; i < N_RIFE; i++) {
        char d[48]; const char *sl = strchr(RIFE_FILES[i].name, '/');
        snprintf(d, sizeof d, "%.*s", (int)(sl - RIFE_FILES[i].name), RIFE_FILES[i].name);
        bool seen = false;
        for (int k = 0; k < n; k++) seen |= !strcmp(names[k], d);
        if (!seen && n < max) str_copy(names[n++], 48, d);
    }
    return n;
}

bool models_rife_known(const char *name)
{
    char p[96]; snprintf(p, sizeof p, "%s/flownet.param", name);
    return find_entry(RIFE_FILES, N_RIFE, p) != nullptr;
}

long long models_esr_download_size(void) { return ESR_ZIP_SIZE; }

/* ---------------------------------------------------------------- download one verified file */
static void friendly(char *err, size_t cap, const char *what, const char *why)
{
    bool net = strcasestr(why, "resolve") || strcasestr(why, "connect") || strcasestr(why, "timed out") ||
               strcasestr(why, "network") || strcasestr(why, "unreachable") || strcasestr(why, "DNS");
    snprintf(err, cap, "could not download %s: %s%s. Copy the model files into %s (or set FFS_MODELS) to use them offline",
             what, why, net ? " (offline, or GitHub unreachable?)" : "", models_cache_dir());
}

static const char *url_for(char *buf, size_t cap, const char *official, const char *rel)
{
    const char *base = getenv("FFS_MODELS_BASE_URL");
    if (base && *base) { snprintf(buf, cap, "%s/%s", base, rel); return buf; }
    str_copy(buf, cap, official);
    return buf;
}

/* GET url → dest (written to dest.dl, renamed only when the size and SHA-256 match). 0 ok, -130 cancelled, -1 error */
static int fetch_verified(Job *j, const char *url, const char *dest, long long size, const char *sha,
                          const char *what, float plo, float phi, char *err, size_t cap)
{
    char dl[PATH_MAX + 8], tmpd[PATH_MAX], e[512];
    snprintf(dl, sizeof dl, "%s.dl", dest);
    snprintf(tmpd, sizeof tmpd, "%s/.download", models_cache_dir());
    if (!mkdirs(tmpd)) { snprintf(err, cap, "cannot create %s", tmpd); return -1; }
    chmod(tmpd, 0700);
    if (j) { j->plo = plo; j->phi = phi; j->progress = plo; }
    HttpReq r = { .url = url, .out_file = dl, .tmp_dir = tmpd, .timeout = 3600, .follow = true, .progress = true };
    int code = http_fetch(j, &r, e, sizeof e);
    if (code == -130) { unlink(dl); return -130; }
    if (code < 0) { unlink(dl); friendly(err, cap, what, e); return -1; }
    if (code != 200) { unlink(dl); snprintf(e, sizeof e, "HTTP %d from %s", code, url); friendly(err, cap, what, e); return -1; }
    long long got = file_size(dl);
    char hex[65] = "";
    bool hashed = sha256_file(dl, hex);
    if (got != size || !hashed || strcmp(hex, sha)) {
        unlink(dl);
        snprintf(err, cap, "%s failed verification (%lld bytes, SHA-256 %.16s…; expected %lld bytes, %.16s…): not used",
                 what, got, hex[0] ? hex : "?", size, sha);
        return -1;
    }
    if (rename(dl, dest) != 0) { unlink(dl); snprintf(err, cap, "cannot write %s", dest); return -1; }
    return 0;
}

/* ---------------------------------------------------------------- zip (stored / deflate), only listed files */
static uint32_t rd16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const unsigned char *p) { return rd16(p) | rd16(p + 2) << 16; }

/* extracts the entries "<prefix><name>" whose <name> is in t[] (size + SHA-256 checked) into dir; returns files written or -1 */
int models_unzip(const char *zip, const char *prefix, const ModelFile *t, int nt, const char *dir, char *err, size_t cap)
{
    FILE *f = fopen(zip, "rb");
    if (!f) { snprintf(err, cap, "cannot read %s", zip); return -1; }
    fseek(f, 0, SEEK_END); long zs = ftell(f);
    long tail = zs < 65557 ? zs : 65557;
    unsigned char *tb = malloc((size_t)tail);
    fseek(f, zs - tail, SEEK_SET);
    if (!tb || fread(tb, 1, (size_t)tail, f) != (size_t)tail) { free(tb); fclose(f); snprintf(err, cap, "cannot read %s", zip); return -1; }
    long eo = -1;
    for (long i = tail - 22; i >= 0; i--) if (rd32(tb + i) == 0x06054b50) { eo = i; break; }
    if (eo < 0) { free(tb); fclose(f); snprintf(err, cap, "not a zip file"); return -1; }
    uint32_t nent = rd16(tb + eo + 10), cdsz = rd32(tb + eo + 12), cdoff = rd32(tb + eo + 16);
    free(tb);
    unsigned char *cd = malloc(cdsz ? cdsz : 1);
    fseek(f, (long)cdoff, SEEK_SET);
    if (!cd || fread(cd, 1, cdsz, f) != cdsz) { free(cd); fclose(f); snprintf(err, cap, "zip: bad central directory"); return -1; }
    int written = 0; size_t pl = strlen(prefix); err[0] = 0;
    for (uint32_t i = 0, o = 0; i < nent && o + 46 <= cdsz && !err[0]; i++) {
        const unsigned char *h = cd + o;
        if (rd32(h) != 0x02014b50) { snprintf(err, cap, "zip: bad entry"); break; }
        uint32_t method = rd16(h + 10), csz = rd32(h + 20), usz = rd32(h + 24), nl = rd16(h + 28), xl = rd16(h + 30), cl = rd16(h + 32), lho = rd32(h + 42);
        char name[512]; snprintf(name, sizeof name, "%.*s", (int)(nl < 511 ? nl : 511), (const char *)h + 46);
        o += 46 + nl + xl + cl;
        if (strncmp(name, prefix, pl)) continue;
        const ModelFile *m = find_entry(t, nt, name + pl);
        if (!m) continue;
        if ((long long)usz != m->size || (method != 0 && method != 8)) { snprintf(err, cap, "zip: %s has an unexpected size or method", name); break; }
        unsigned char lh[30];
        fseek(f, (long)lho, SEEK_SET);
        if (fread(lh, 1, 30, f) != 30 || rd32(lh) != 0x04034b50) { snprintf(err, cap, "zip: bad local header for %s", name); break; }
        fseek(f, (long)lho + 30 + rd16(lh + 26) + rd16(lh + 28), SEEK_SET);
        unsigned char *c = malloc(csz ? csz : 1), *u = malloc(usz ? usz : 1);
        bool ok = c && u && fread(c, 1, csz, f) == csz;
        if (ok && method == 0) ok = csz == usz && (memcpy(u, c, usz), true);
        else if (ok) {
            z_stream z = { 0 };
            ok = inflateInit2(&z, -MAX_WBITS) == Z_OK;
            if (ok) {
                z.next_in = c; z.avail_in = csz; z.next_out = u; z.avail_out = usz;
                ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == usz;
                inflateEnd(&z);
            }
        }
        char hex[65] = "";
        if (ok) { sha256_hex(u, usz, hex); ok = !strcmp(hex, m->sha256); }
        if (!ok) snprintf(err, cap, "%s failed verification inside the zip: not used", m->name);
        else {
            char dst[PATH_MAX], part[PATH_MAX + 8];
            snprintf(dst, sizeof dst, "%s/%s", dir, m->name); snprintf(part, sizeof part, "%s.part", dst);
            FILE *w = fopen(part, "wb");
            bool wok = w && fwrite(u, 1, usz, w) == usz;
            if (w) wok = fclose(w) == 0 && wok;
            if (wok && rename(part, dst) == 0) written++;
            else { unlink(part); snprintf(err, cap, "cannot write %s", dst); }
        }
        free(c); free(u);
    }
    free(cd); fclose(f);
    return err[0] ? -1 : written;
}

/* ---------------------------------------------------------------- the two model sets */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static bool have_all_esr(const char *dir)
{
    for (int i = 0; i < N_ESR; i++) {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, ESR_FILES[i].name);
        if (file_size(p) != ESR_FILES[i].size) return false;
    }
    return true;
}

int models_fetch_esr(Job *j, char *err, size_t cap)
{
    err[0] = 0;
    if (!models_download_allowed()) { snprintf(err, cap, "model download is turned off (FFS_NO_MODEL_DOWNLOAD)"); return -1; }
    pthread_mutex_lock(&g_mu);
    const char *dir = models_cache_dir();
    int rc = 0;
    if (!have_all_esr(dir)) {
        if (!mkdirs(dir)) { snprintf(err, cap, "cannot create %s", dir); pthread_mutex_unlock(&g_mu); return -1; }
        char zip[PATH_MAX], url[1024];
        snprintf(zip, sizeof zip, "%s/.download/%s", dir, ESR_ZIP_NAME);
        url_for(url, sizeof url, ESR_ZIP_URL, ESR_ZIP_NAME);
        if (j) jlog("%sDownloading the Real-ESRGAN models once (%.0f MB, Real-ESRGAN v0.2.5.0 release) → %s%s", DIM, ESR_ZIP_SIZE / 1e6, dir, RST);
        rc = fetch_verified(j, url, zip, ESR_ZIP_SIZE, ESR_ZIP_SHA256, "the Real-ESRGAN models", 0, 90, err, cap);
        if (rc == 0) {
            int n = models_unzip(zip, "models/", ESR_FILES, N_ESR, dir, err, cap);
            if (n != N_ESR && !err[0]) snprintf(err, cap, "the Real-ESRGAN zip held %d of %d model files", n, N_ESR);
            rc = err[0] ? -1 : 0;
            if (rc == 0 && j) jlog("%s✓%s Real-ESRGAN models verified (SHA-256) and saved in %s", "\x1b[32m", RST, dir);
        }
        unlink(zip);
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int models_fetch_rife(Job *j, const char *name, char *err, size_t cap)
{
    err[0] = 0;
    if (!models_rife_known(name)) { snprintf(err, cap, "unknown RIFE model %s (no download for it)", name); return -1; }
    if (!models_download_allowed()) { snprintf(err, cap, "model download is turned off (FFS_NO_MODEL_DOWNLOAD)"); return -1; }
    pthread_mutex_lock(&g_mu);
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s/%s", models_cache_dir(), name);
    int rc = 0, nf = 0; long long total = 0, done = 0;
    size_t nl = strlen(name);
    for (int i = 0; i < N_RIFE; i++) if (!strncmp(RIFE_FILES[i].name, name, nl) && RIFE_FILES[i].name[nl] == '/') { nf++; total += RIFE_FILES[i].size; }
    if (!mkdirs(dir)) { snprintf(err, cap, "cannot create %s", dir); rc = -1; }
    else if (j) jlog("%sDownloading the RIFE model %s once (%.1f MB, rife-ncnn-vulkan 20221029) → %s%s", DIM, name, total / 1e6, dir, RST);
    /* flownet.param last: a folder only counts as a model once every file is in place */
    for (int pass = 0; pass < 2 && rc == 0; pass++)
        for (int i = 0; i < N_RIFE && rc == 0; i++) {
            const ModelFile *m = &RIFE_FILES[i];
            if (strncmp(m->name, name, nl) || m->name[nl] != '/') continue;
            bool last = !strcmp(m->name + nl + 1, "flownet.param");
            if (last != (pass == 1)) continue;
            char dst[PATH_MAX], url[1024], off[1024];
            snprintf(dst, sizeof dst, "%s/%s", models_cache_dir(), m->name);
            if (file_size(dst) == m->size) { done += m->size; continue; }
            snprintf(off, sizeof off, "%s/%s", RIFE_BASE_URL, m->name);
            url_for(url, sizeof url, off, m->name);
            float lo = total ? (float)(90.0 * done / total) : 0, hi = total ? (float)(90.0 * (done + m->size) / total) : 90;
            rc = fetch_verified(j, url, dst, m->size, m->sha256, "the RIFE model", lo, hi, err, cap);
            done += m->size;
        }
    if (rc != 0) rmdir(dir);   /* only if empty: verified files already in place stay */
    if (rc == 0 && j) jlog("%s✓%s RIFE model %s verified (SHA-256, %d files) and saved in %s", "\x1b[32m", RST, name, nf, dir);
    pthread_mutex_unlock(&g_mu);
    return rc;
}
