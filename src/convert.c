/* Convert: images to (almost) any still-image format, in-process.
 *
 * Decoding, scaling, pixel-format conversion, GIF palettes, encoding and muxing all go
 * through the linked libav* libraries (libavformat / libavcodec / libavfilter / libswscale /
 * libavutil) — no ffmpeg binary is spawned. DDS (which libavcodec can read but not write)
 * has a small writer of its own. Which formats work is decided at run time: every format's
 * encoder is looked up and a 64×64 test image is encoded with it, in memory, so the menu only
 * offers what this build can really write.
 *
 * Pipeline per file: decode first frame → apply the EXIF / display-matrix orientation →
 * resize (lanczos) → flatten onto the background colour when the output can't keep alpha →
 * convert to the encoder's best pixel format → encode → mux to <name>.part → rename. */
#include "app.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

static const ConvFormat FMTS[] = {
    { "png",  "PNG",  ".png",  nullptr, { "png" }, CF_ALPHA | CF_PNG | CF_DEEP, 0, "PNG: lossless, keeps transparency and 16-bit depth" },
    { "jpg",  "JPEG", ".jpg",  nullptr, { "mjpeg" }, CF_QUALITY, 0, "JPEG: lossy photos; no transparency (filled with the background colour)" },
    { "webp", "WebP", ".webp", "webp",  { "libwebp" }, CF_ALPHA | CF_QUALITY | CF_LOSSLESS | CF_EFFORT, 0, "WebP: lossy or lossless, keeps transparency" },
    { "avif", "AVIF", ".avif", "avif",  { "libaom-av1", "libsvtav1", "librav1e" }, CF_QUALITY | CF_LOSSLESS | CF_EFFORT, 0, "AVIF (AV1 still image): very small files; transparency is flattened" },
    { "jxl",  "JPEG XL", ".jxl", nullptr, { "libjxl" }, CF_ALPHA | CF_QUALITY | CF_LOSSLESS | CF_EFFORT | CF_DEEP, 0, "JPEG XL: lossy or lossless, transparency, high bit depth" },
    { "gif",  "GIF",  ".gif",  "gif",   { "gif" }, CF_ALPHA | CF_GIF, 0, "GIF: 256 colours (optimised palette), 1-bit transparency" },
    { "tiff", "TIFF", ".tif",  nullptr, { "tiff" }, CF_ALPHA | CF_TIFF | CF_DEEP, 0, "TIFF: lossless, transparency, 16-bit" },
    { "bmp",  "BMP",  ".bmp",  nullptr, { "bmp" }, CF_ALPHA, 0, "BMP: uncompressed; 32-bit BGRA when the image has transparency" },
    { "ico",  "ICO",  ".ico",  "ico",   { "png", "bmp" }, CF_ALPHA | CF_ICO, 0, "Windows icon: one image up to 256×256 (larger images are shrunk to fit)" },
    { "tga",  "TGA",  ".tga",  nullptr, { "targa" }, CF_ALPHA | CF_RLE, 1, "Truevision TGA, optional RLE compression" },
    { "qoi",  "QOI",  ".qoi",  nullptr, { "qoi" }, CF_ALPHA, 1, "Quite OK Image: fast lossless, transparency" },
    { "jp2",  "JPEG 2000", ".jp2", nullptr, { "jpeg2000", "libopenjpeg" }, CF_ALPHA | CF_QUALITY | CF_LOSSLESS | CF_DEEP, 1, "JPEG 2000 (.jp2): lossy or lossless (5/3 wavelet)" },
    { "jls",  "JPEG-LS", ".jls", nullptr, { "jpegls" }, 0, 1, "JPEG-LS: lossless, no transparency" },
    { "exr",  "OpenEXR", ".exr", nullptr, { "exr" }, CF_ALPHA | CF_EXR | CF_FLOAT, 1, "OpenEXR: half / float HDR, transparency" },
    { "hdr",  "Radiance HDR", ".hdr", nullptr, { "hdr" }, CF_FLOAT, 1, "Radiance RGBE (.hdr): floating-point HDR, no transparency" },
    { "pfm",  "PFM",  ".pfm",  nullptr, { "pfm" }, CF_FLOAT, 1, "Portable FloatMap: 32-bit float RGB" },
    { "ppm",  "PPM",  ".ppm",  nullptr, { "ppm" }, CF_DEEP, 1, "Portable PixMap (RGB)" },
    { "pgm",  "PGM",  ".pgm",  nullptr, { "pgm" }, CF_GRAY | CF_DEEP, 1, "Portable GrayMap (greyscale)" },
    { "pbm",  "PBM",  ".pbm",  nullptr, { "pbm" }, CF_MONO, 1, "Portable BitMap (black and white, dithered)" },
    { "pam",  "PAM",  ".pam",  nullptr, { "pam" }, CF_ALPHA | CF_DEEP, 1, "Portable Arbitrary Map: RGB(A)" },
    { "sgi",  "SGI",  ".sgi",  nullptr, { "sgi" }, CF_ALPHA | CF_RLE | CF_DEEP, 1, "Silicon Graphics image, optional RLE" },
    { "pcx",  "PCX",  ".pcx",  nullptr, { "pcx" }, 0, 1, "ZSoft PCX (RGB, RLE)" },
    { "xwd",  "XWD",  ".xwd",  nullptr, { "xwd" }, 0, 1, "X Window Dump" },
    { "dpx",  "DPX",  ".dpx",  nullptr, { "dpx" }, CF_ALPHA | CF_DEEP, 1, "Digital Picture Exchange (film scans), up to 16-bit" },
    { "ras",  "Sun Raster", ".ras", nullptr, { "sunrast" }, 0, 1, "Sun Raster" },
    { "fits", "FITS", ".fits", nullptr, { "fits" }, CF_ALPHA | CF_DEEP, 1, "FITS (astronomy)" },
    { "xbm",  "XBM",  ".xbm",  nullptr, { "xbm" }, CF_MONO, 1, "X BitMap (black and white C source)" },
    { "wbmp", "WBMP", ".wbmp", nullptr, { "wbmp" }, CF_MONO, 1, "Wireless BitMap (black and white)" },
    { "dds",  "DDS",  ".dds",  nullptr, { nullptr }, CF_ALPHA | CF_OWN, 1, "DirectDraw Surface: uncompressed 32-bit BGRA texture (written by ffmpeg-studio itself)" },
};
constexpr int NFMT = (int)(sizeof FMTS / sizeof FMTS[0]);

typedef struct { bool avail; char enc[24]; char why[160]; } DetRow;
static DetRow det[NFMT];
static atomic_bool det_done;                 /* set once det[] is complete; the UI only reads det[] after that */
static pthread_mutex_t det_mx = PTHREAD_MUTEX_INITIALIZER;   /* one detection at a time (health job vs a Convert job) */

int conv_count(void) { return NFMT; }
const ConvFormat *conv_format(int i) { return i >= 0 && i < NFMT ? &FMTS[i] : nullptr; }
int conv_find(const char *id) { for (int i = 0; i < NFMT; i++) if (!strcmp(FMTS[i].id, id)) return i; return -1; }
bool conv_ready(void) { return atomic_load(&det_done); }
bool conv_available(int i) { return i >= 0 && i < NFMT && atomic_load(&det_done) && det[i].avail; }
const char *conv_why(int i) { return i >= 0 && i < NFMT ? det[i].why : ""; }
const char *conv_encoder(int i) { return i >= 0 && i < NFMT ? det[i].enc : ""; }
bool conv_lossless_ok(int i)
{
    if (!(FMTS[i].flags & CF_LOSSLESS)) return false;
    return strcmp(det[i].enc, "libsvtav1") && strcmp(det[i].enc, "librav1e");   /* only libaom does lossless AV1 */
}
const char *conv_libav_version(void)
{
    static char v[96];
    unsigned c = avcodec_version(), f = avformat_version();
    snprintf(v, sizeof v, "libavcodec %u.%u.%u, libavformat %u.%u.%u", c >> 16, (c >> 8) & 255, c & 255, f >> 16, (f >> 8) & 255, f & 255);
    return v;
}

/* ------------------------------------------------------------------ libav log → last message (per thread) */
static thread_local char last_err[256];
static void log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_ERROR) return;
    static thread_local int prefix = 1;
    char line[256];
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof line, &prefix);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n) str_copy(last_err, sizeof last_err, line);
}

static bool fail(char *msg, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool fail(char *msg, size_t cap, const char *fmt, ...)
{
    if (msg && cap) {
        va_list ap; va_start(ap, fmt); vsnprintf(msg, cap, fmt, ap); va_end(ap);
        if (last_err[0]) { size_t n = strlen(msg); snprintf(msg + n, cap - n, " (%s)", last_err); }
    }
    return false;
}

static void init_once(void)
{
    static bool done;
    if (done) return;
    done = true;
    av_log_set_callback(log_cb);
}

/* ------------------------------------------------------------------ decode */
typedef struct { AVFrame *f; AVDictionary *meta; } Decoded;

static bool decode_first(const char *path, Decoded *d, char *msg, size_t cap)
{
    AVFormatContext *ic = nullptr;
    AVCodecContext *dc = nullptr;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    bool ok = false;
    int r = avformat_open_input(&ic, path, nullptr, nullptr);
    if (r < 0) { fail(msg, cap, "can't open %s", path_base(path)); goto out; }
    avformat_find_stream_info(ic, nullptr);
    int si = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (si < 0) { fail(msg, cap, "%s has no image", path_base(path)); goto out; }
    const AVCodec *dec = avcodec_find_decoder(ic->streams[si]->codecpar->codec_id);
    if (!dec) { fail(msg, cap, "no decoder for %s in this build (%s)", path_base(path), avcodec_get_name(ic->streams[si]->codecpar->codec_id)); goto out; }
    dc = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(dc, ic->streams[si]->codecpar);
    dc->thread_count = 0;
    if (avcodec_open2(dc, dec, nullptr) < 0) { fail(msg, cap, "can't open the %s decoder", dec->name); goto out; }
    bool got = false, eof = false;
    while (!got) {
        if (!eof) {
            r = av_read_frame(ic, pkt);
            if (r < 0) { eof = true; avcodec_send_packet(dc, nullptr); }
            else {
                if (pkt->stream_index == si) avcodec_send_packet(dc, pkt);
                av_packet_unref(pkt);
            }
        }
        r = avcodec_receive_frame(dc, fr);
        if (r == 0) got = true;
        else if (r == AVERROR_EOF || (eof && r == AVERROR(EAGAIN))) break;
    }
    if (!got) { fail(msg, cap, "could not decode %s", path_base(path)); goto out; }
    d->f = fr; fr = nullptr;
    d->meta = nullptr;
    av_dict_copy(&d->meta, ic->metadata, 0);
    av_dict_copy(&d->meta, ic->streams[si]->metadata, AV_DICT_DONT_OVERWRITE);
    ok = true;
out:
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dc);
    avformat_close_input(&ic);
    return ok;
}

static bool fmt_has_alpha(const AVFrame *f)
{
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    if (!d) return false;
    if (d->flags & AV_PIX_FMT_FLAG_ALPHA) return true;
    if ((d->flags & AV_PIX_FMT_FLAG_PAL) && f->data[1]) {           /* palette entries are BGRA: look for alpha < 255 */
        const uint32_t *pal = (const uint32_t *)f->data[1];
        for (int i = 0; i < 256; i++) if ((pal[i] >> 24) != 0xff) return true;
    }
    return false;
}

/* ------------------------------------------------------------------ frame helpers (packed RGBA / RGBA64 working formats) */
static AVFrame *new_frame(int fmt, int w, int h)
{
    AVFrame *f = av_frame_alloc();
    f->format = fmt; f->width = w; f->height = h;
    if (av_frame_get_buffer(f, 0) < 0) { av_frame_free(&f); return nullptr; }
    return f;
}

static AVFrame *sws_to(const AVFrame *src, int fmt, int w, int h, bool full_range_out)
{
    AVFrame *dst = new_frame(fmt, w, h);
    if (!dst) return nullptr;
    struct SwsContext *sc = sws_getContext(src->width, src->height, src->format, w, h, fmt,
                                           SWS_LANCZOS | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr, nullptr, nullptr);
    if (!sc) { av_frame_free(&dst); return nullptr; }
    if (full_range_out) {
        int *inv, *tab, sr, dr, b, c, s;
        if (sws_getColorspaceDetails(sc, &inv, &sr, &tab, &dr, &b, &c, &s) >= 0)
            sws_setColorspaceDetails(sc, inv, sr, tab, 1, b, c, s);
    }
    sws_scale(sc, (const uint8_t *const *)src->data, src->linesize, 0, src->height, dst->data, dst->linesize);
    sws_freeContext(sc);
    return dst;
}

/* rotate / mirror a packed frame (bpp 4 or 8): rot = clockwise quarter turns */
static AVFrame *orient(AVFrame *f, int rot, bool hflip)
{
    int bpp = av_get_padded_bits_per_pixel(av_pix_fmt_desc_get(f->format)) / 8;
    int W = f->width, H = f->height;
    int ow = rot & 1 ? H : W, oh = rot & 1 ? W : H;
    AVFrame *o = new_frame(f->format, ow, oh);
    if (!o) return f;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int sx = hflip ? W - 1 - x : x;
            int dx, dy;
            switch (rot & 3) {
            case 1: dx = H - 1 - y; dy = x; break;
            case 2: dx = W - 1 - x; dy = H - 1 - y; break;
            case 3: dx = y; dy = W - 1 - x; break;
            default: dx = x; dy = y; break;
            }
            memcpy(o->data[0] + (size_t)dy * o->linesize[0] + (size_t)dx * bpp, f->data[0] + (size_t)y * f->linesize[0] + (size_t)sx * bpp, (size_t)bpp);
        }
    av_frame_free(&f);
    return o;
}

static void flatten(AVFrame *f, unsigned bg)
{
    double br = ((bg >> 16) & 255) / 255.0, bgc = ((bg >> 8) & 255) / 255.0, bb = (bg & 255) / 255.0;
    if (f->format == AV_PIX_FMT_RGBA) {
        for (int y = 0; y < f->height; y++) {
            uint8_t *p = f->data[0] + (size_t)y * f->linesize[0];
            for (int x = 0; x < f->width; x++, p += 4) {
                unsigned a = p[3];
                p[0] = (uint8_t)((p[0] * a + (unsigned)lround(br * 255) * (255 - a) + 127) / 255);
                p[1] = (uint8_t)((p[1] * a + (unsigned)lround(bgc * 255) * (255 - a) + 127) / 255);
                p[2] = (uint8_t)((p[2] * a + (unsigned)lround(bb * 255) * (255 - a) + 127) / 255);
                p[3] = 255;
            }
        }
    } else if (f->format == AV_PIX_FMT_RGBA64) {
        for (int y = 0; y < f->height; y++) {
            uint16_t *p = (uint16_t *)(f->data[0] + (size_t)y * f->linesize[0]);
            for (int x = 0; x < f->width; x++, p += 4) {
                double a = p[3] / 65535.0;
                p[0] = (uint16_t)lround(p[0] * a + br * 65535 * (1 - a));
                p[1] = (uint16_t)lround(p[1] * a + bgc * 65535 * (1 - a));
                p[2] = (uint16_t)lround(p[2] * a + bb * 65535 * (1 - a));
                p[3] = 65535;
            }
        }
    } else if (f->format == AV_PIX_FMT_GBRAPF32) {   /* planes: G, B, R, A */
        for (int y = 0; y < f->height; y++) {
            float *g = (float *)(f->data[0] + (size_t)y * f->linesize[0]), *b = (float *)(f->data[1] + (size_t)y * f->linesize[1]);
            float *r = (float *)(f->data[2] + (size_t)y * f->linesize[2]), *a = (float *)(f->data[3] + (size_t)y * f->linesize[3]);
            for (int x = 0; x < f->width; x++) {
                float al = fminf(fmaxf(a[x], 0), 1);
                r[x] = r[x] * al + (float)br * (1 - al); g[x] = g[x] * al + (float)bgc * (1 - al); b[x] = b[x] * al + (float)bb * (1 - al);
                a[x] = 1;
            }
        }
    }
}

/* ------------------------------------------------------------------ own writer: DDS (uncompressed A8R8G8B8) */
static bool write_dds(const AVFrame *rgba, const char *out, char *msg, size_t cap)
{
    FILE *fp = fopen(out, "wb");
    if (!fp) return fail(msg, cap, "can't write %s: %s", out, strerror(errno));
    uint32_t h[32] = { 0 };
    int W = rgba->width, H = rgba->height;
    h[0] = 124;                       /* dwSize */
    h[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000;   /* CAPS | HEIGHT | WIDTH | PITCH | PIXELFORMAT */
    h[2] = (uint32_t)H; h[3] = (uint32_t)W; h[4] = (uint32_t)W * 4;
    h[18] = 32; h[19] = 0x40 | 0x1;   /* ddspf: size, DDPF_RGB | DDPF_ALPHAPIXELS */
    h[21] = 32; h[22] = 0x00ff0000; h[23] = 0x0000ff00; h[24] = 0x000000ff; h[25] = 0xff000000;
    h[26] = 0x1000;                   /* DDSCAPS_TEXTURE */
    bool ok = fwrite("DDS ", 1, 4, fp) == 4 && fwrite(h, 4, 31, fp) == 31;   /* magic + 124-byte header (little-endian hosts) */
    uint8_t *row = malloc((size_t)W * 4);
    for (int y = 0; ok && y < H; y++) {
        const uint8_t *p = rgba->data[0] + (size_t)y * rgba->linesize[0];
        for (int x = 0; x < W; x++) { row[x * 4] = p[x * 4 + 2]; row[x * 4 + 1] = p[x * 4 + 1]; row[x * 4 + 2] = p[x * 4]; row[x * 4 + 3] = p[x * 4 + 3]; }
        ok = fwrite(row, 4, (size_t)W, fp) == (size_t)W;
    }
    free(row);
    if (fclose(fp) != 0) ok = false;
    return ok ? true : fail(msg, cap, "write error on %s", out);
}

/* ------------------------------------------------------------------ GIF: optimised palette through libavfilter (palettegen + paletteuse) */
static AVFrame *gif_palette(const AVFrame *rgba, bool alpha, int dither, char *msg, size_t cap)
{
    static const char *DITHER[] = { "sierra2_4a", "bayer:bayer_scale=3", "none" };
    AVFilterGraph *g = avfilter_graph_alloc();
    AVFilterContext *src = nullptr, *sink = nullptr;
    AVFrame *out = nullptr;
    char args[256];
    snprintf(args, sizeof args, "video_size=%dx%d:pix_fmt=%d:time_base=1/25:pixel_aspect=1/1", rgba->width, rgba->height, rgba->format);
    if (avfilter_graph_create_filter(&src, avfilter_get_by_name("buffer"), "in", args, nullptr, g) < 0 ||
        avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, g) < 0) {
        fail(msg, cap, "GIF palette: libavfilter buffer filters missing"); goto done;
    }
    char desc[256];
    snprintf(desc, sizeof desc, "split[a][b];[a]palettegen=stats_mode=single:reserve_transparent=%d[p];[b][p]paletteuse=dither=%s%s",
             alpha ? 1 : 0, DITHER[dither < 0 || dither > 2 ? 0 : dither], alpha ? ":alpha_threshold=128" : "");
    AVFilterInOut *ins = avfilter_inout_alloc(), *outs = avfilter_inout_alloc();
    outs->name = av_strdup("in"); outs->filter_ctx = src; outs->pad_idx = 0; outs->next = nullptr;
    ins->name = av_strdup("out"); ins->filter_ctx = sink; ins->pad_idx = 0; ins->next = nullptr;
    int r = avfilter_graph_parse_ptr(g, desc, &ins, &outs, nullptr);
    avfilter_inout_free(&ins); avfilter_inout_free(&outs);
    if (r < 0 || avfilter_graph_config(g, nullptr) < 0) { fail(msg, cap, "GIF palette: filter graph failed"); goto done; }
    AVFrame *in = av_frame_clone(rgba);
    in->pts = 0;
    if (av_buffersrc_add_frame(src, in) < 0 || av_buffersrc_add_frame(src, nullptr) < 0) { av_frame_free(&in); fail(msg, cap, "GIF palette: can't feed the graph"); goto done; }
    av_frame_free(&in);
    out = av_frame_alloc();
    if (av_buffersink_get_frame(sink, out) < 0) { av_frame_free(&out); fail(msg, cap, "GIF palette: no output frame"); }
done:
    avfilter_graph_free(&g);
    return out;
}

/* ------------------------------------------------------------------ encode + mux one frame */
static int pick_pix_fmt(const AVCodecContext *ctx, const AVCodec *codec, int src_fmt, bool alpha, unsigned flags, const char *enc)
{
    const enum AVPixelFormat *list = nullptr; int n = 0;
    if (avcodec_get_supported_config(ctx, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, (const void **)&list, &n) < 0 || !list || !n) return src_fmt;
    if (!strcmp(enc, "libaom-av1") || !strcmp(enc, "libsvtav1") || !strcmp(enc, "librav1e")) {
        for (int i = 0; i < n; i++) if (list[i] == AV_PIX_FMT_YUV420P) return AV_PIX_FMT_YUV420P;
    }
    if (flags & CF_GRAY) {   /* prefer real grey formats */
        for (int i = 0; i < n; i++) if (list[i] == AV_PIX_FMT_GRAY16BE && src_fmt == AV_PIX_FMT_RGBA64) return list[i];
        for (int i = 0; i < n; i++) if (list[i] == AV_PIX_FMT_GRAY8) return list[i];
    }
    /* copy the list without -1 terminator issues */
    enum AVPixelFormat tmp[256]; int k = 0;
    for (int i = 0; i < n && k < 255; i++) {
        if (!alpha && (av_pix_fmt_desc_get(list[i])->flags & AV_PIX_FMT_FLAG_ALPHA)) continue;   /* never write a fake alpha channel */
        if (list[i] == AV_PIX_FMT_PAL8) continue;                                                  /* palettes only via the GIF path */
        tmp[k++] = list[i];
    }
    if (!k) for (int i = 0; i < n && k < 255; i++) tmp[k++] = list[i];
    tmp[k] = AV_PIX_FMT_NONE;
    return avcodec_find_best_pix_fmt_of_list(tmp, src_fmt, alpha, nullptr);
}

static double jxl_distance(int q)
{
    if (q >= 100) return 0;
    if (q >= 30) return 0.1 + (100 - q) * 0.09;
    return 6.4 + pow(2.5, (30 - q) / 5.0) / 6.25;
}

typedef struct { const JobOptions *o; AVDictionary *meta; const AVFrameSideData *icc; } EncCtx;

static bool encode_mux(AVFrame *work, bool alpha, int fi, const char *enc, const EncCtx *e, const char *out, char *msg, size_t cap)
{
    const ConvFormat *F = &FMTS[fi];
    const JobOptions *o = e->o;
    if (F->flags & CF_OWN) {   /* DDS */
        AVFrame *rgba = work->format == AV_PIX_FMT_RGBA ? work : sws_to(work, AV_PIX_FMT_RGBA, work->width, work->height, false);
        bool ok = rgba && write_dds(rgba, out, msg, cap);
        if (rgba != work) av_frame_free(&rgba);
        return ok;
    }
    const AVCodec *codec = avcodec_find_encoder_by_name(enc);
    if (!codec) return fail(msg, cap, "encoder %s not in this build", enc);
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    AVFormatContext *oc = nullptr;
    AVFrame *ef = nullptr, *pal = nullptr;
    AVPacket *pkt = av_packet_alloc();
    AVDictionary *opts = nullptr, *mopts = nullptr;
    bool ok = false, header = false;
    int q = o->cv_quality < 1 ? 1 : o->cv_quality > 100 ? 100 : o->cv_quality;
    bool lossless = o->cv_lossless && (F->flags & CF_LOSSLESS);

    ctx->width = work->width; ctx->height = work->height;
    ctx->time_base = (AVRational){ 1, 25 }; ctx->framerate = (AVRational){ 25, 1 };
    ctx->sample_aspect_ratio = (AVRational){ 1, 1 };
    ctx->thread_count = 0;
    if (F->flags & CF_GIF) {
        pal = gif_palette(work, alpha, o->cv_dither, msg, cap);
        if (!pal) goto out;
        ctx->pix_fmt = AV_PIX_FMT_PAL8;
        ef = pal; pal = nullptr;
    } else {
        int pf = pick_pix_fmt(ctx, codec, work->format, alpha, F->flags, enc);
        if (!strcmp(enc, "libaom-av1") && lossless) pf = AV_PIX_FMT_GBRP;
        if ((F->flags & CF_ICO) && !strcmp(enc, "png")) pf = AV_PIX_FMT_RGBA;   /* the ICO muxer only takes RGBA PNGs */
        ctx->pix_fmt = pf;
        bool full = !strcmp(enc, "mjpeg");
        if (full) ctx->color_range = AVCOL_RANGE_JPEG;
        if (pf == AV_PIX_FMT_GBRP) ctx->colorspace = AVCOL_SPC_RGB;
        ef = pf == work->format ? av_frame_clone(work) : sws_to(work, pf, work->width, work->height, full);
        if (!ef) { fail(msg, cap, "pixel format conversion to %s failed", av_get_pix_fmt_name(pf)); goto out; }
    }
    ef->pts = 0;
    /* per-encoder options */
    if (!strcmp(enc, "mjpeg") || (!strcmp(enc, "jpeg2000") && !lossless)) {
        int qv = !strcmp(enc, "mjpeg") ? (int)lround(2 + (100 - q) * 29 / 100.0) : (int)lround(1 + (100 - q) * 0.5);
        if (!strcmp(enc, "mjpeg") && q >= 98) { qv = 1; ctx->qmin = 1; }
        ctx->flags |= AV_CODEC_FLAG_QSCALE;
        ctx->global_quality = qv * FF_QP2LAMBDA;
        ef->quality = ctx->global_quality;
    }
    if (!strcmp(enc, "jpeg2000") && lossless) av_dict_set(&opts, "pred", "dwt53", 0);
    if (!strcmp(enc, "libopenjpeg") && !lossless) av_dict_set_int(&opts, "compression_level", (100 - q) / 2, 0);
    if (!strcmp(enc, "png")) {
        static const int lv[] = { 1, -1, 9 };
        if (lv[o->cv_effort % 3] >= 0) ctx->compression_level = lv[o->cv_effort % 3];
        if (o->cv_effort == 2) av_dict_set(&opts, "pred", "mixed", 0);
    }
    if (!strcmp(enc, "libwebp")) {
        static const int lv[] = { 2, 4, 6 };
        ctx->compression_level = lv[o->cv_effort % 3];
        if (lossless) { av_dict_set(&opts, "lossless", "1", 0); av_dict_set(&opts, "quality", "100", 0); }
        else av_dict_set_int(&opts, "quality", q, 0);
    }
    if (!strcmp(enc, "libaom-av1")) {
        static const int cpu[] = { 8, 6, 4 };
        av_dict_set_int(&opts, "cpu-used", cpu[o->cv_effort % 3], 0);
        av_dict_set(&opts, "still-picture", "1", 0);
        ctx->bit_rate = 0;
        if (lossless) av_dict_set(&opts, "aom-params", "lossless=1", 0);
        else av_dict_set_int(&opts, "crf", (int)lround(63 - q * 0.63), 0);
    }
    if (!strcmp(enc, "libsvtav1")) {
        static const int pr[] = { 10, 8, 6 };
        av_dict_set_int(&opts, "preset", pr[o->cv_effort % 3], 0);
        av_dict_set_int(&opts, "crf", (int)lround(63 - q * 0.63), 0);
    }
    if (!strcmp(enc, "librav1e")) {
        static const int sp[] = { 10, 6, 4 };
        av_dict_set_int(&opts, "speed", sp[o->cv_effort % 3], 0);
        av_dict_set_int(&opts, "qp", (int)lround((100 - q) * 2.55), 0);
    }
    if (!strcmp(enc, "libjxl")) {
        static const int ef_[] = { 3, 7, 9 };
        char d[32]; snprintf(d, sizeof d, "%.3f", lossless ? 0.0 : jxl_distance(q));
        av_dict_set(&opts, "distance", d, 0);
        av_dict_set_int(&opts, "effort", ef_[o->cv_effort % 3], 0);
        if (lossless) av_dict_set(&opts, "modular", "1", 0);
    }
    if (!strcmp(enc, "tiff")) { static const char *t[] = { "lzw", "deflate", "packbits", "raw" }; av_dict_set(&opts, "compression_algo", t[o->cv_tiff & 3], 0); }
    if (!strcmp(enc, "exr")) {
        static const char *c[] = { "zip16", "zip1", "rle", "none" };
        av_dict_set(&opts, "compression", c[o->cv_exr & 3], 0);
        av_dict_set(&opts, "format", o->cv_exr_half ? "half" : "float", 0);
    }
    if (!strcmp(enc, "targa") || !strcmp(enc, "sgi")) av_dict_set(&opts, "rle", o->cv_rle ? "1" : "0", 0);

    if (e->icc && !o->cv_strip) {   /* encoders that know ICC (png, mjpeg, tiff, webp, jxl…) write it */
        AVFrameSideData *sd = av_frame_new_side_data(ef, AV_FRAME_DATA_ICC_PROFILE, e->icc->size);
        if (sd) memcpy(sd->data, e->icc->data, e->icc->size);
    }
    if (avcodec_open2(ctx, codec, &opts) < 0) { fail(msg, cap, "can't open the %s encoder (%dx%d %s)", enc, ctx->width, ctx->height, av_get_pix_fmt_name(ctx->pix_fmt)); goto out; }

    const char *mux = F->muxer ? F->muxer : "image2";
    if (avformat_alloc_output_context2(&oc, nullptr, mux, out) < 0 || !oc) { fail(msg, cap, "muxer %s missing in this build", mux); goto out; }
    AVStream *st = avformat_new_stream(oc, nullptr);
    avcodec_parameters_from_context(st->codecpar, ctx);
    st->time_base = ctx->time_base;
    if (!o->cv_strip && e->meta) av_dict_copy(&oc->metadata, e->meta, 0);
    if (!F->muxer) av_dict_set(&mopts, "update", "1", 0);   /* one file, '%' in names is not a pattern */
    if (!(oc->oformat->flags & AVFMT_NOFILE) && avio_open(&oc->pb, out, AVIO_FLAG_WRITE) < 0) { fail(msg, cap, "can't write %s", out); goto out; }
    if (avformat_write_header(oc, &mopts) < 0) { fail(msg, cap, "%s muxer refused the image", mux); goto out; }
    header = true;
    int r = avcodec_send_frame(ctx, ef);
    if (r < 0) { fail(msg, cap, "%s could not encode the image", enc); goto out; }
    avcodec_send_frame(ctx, nullptr);
    int npk = 0;
    while ((r = avcodec_receive_packet(ctx, pkt)) == 0) {
        pkt->stream_index = st->index;
        av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
        if (av_interleaved_write_frame(oc, pkt) < 0) { fail(msg, cap, "write error"); goto out; }
        npk++;
    }
    if (!npk) { fail(msg, cap, "%s produced no data", enc); goto out; }
    if (av_write_trailer(oc) < 0) { fail(msg, cap, "can't finish %s", out); goto out; }
    header = false;
    ok = true;
out:
    (void)header;
    if (oc) { if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb); avformat_free_context(oc); }
    av_dict_free(&opts); av_dict_free(&mopts);
    av_frame_free(&ef); av_frame_free(&pal);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return ok;
}

/* ------------------------------------------------------------------ one file */
static bool convert_with(const char *in, const char *out, int fi, const char *enc, const JobOptions *o, char *msg, size_t cap)
{
    const ConvFormat *F = &FMTS[fi];
    Decoded d = { 0 };
    if (!decode_first(in, &d, msg, cap)) return false;
    AVFrame *src = d.f;
    bool ok = false;
    const AVPixFmtDescriptor *sd = av_pix_fmt_desc_get(src->format);
    bool src_alpha = fmt_has_alpha(src);
    bool src_float = sd && (sd->flags & AV_PIX_FMT_FLAG_FLOAT);
    bool src_deep = sd && sd->comp[0].depth > 8;
    int wf = AV_PIX_FMT_RGBA;
    if ((F->flags & CF_FLOAT) && src_float) wf = AV_PIX_FMT_GBRAPF32;
    else if ((F->flags & (CF_DEEP | CF_FLOAT)) && (src_deep || src_float)) wf = AV_PIX_FMT_RGBA64;
    bool out_alpha = src_alpha && (F->flags & CF_ALPHA) && o->cv_keep_alpha;

    AVFrame *work = sws_to(src, wf, src->width, src->height, false);
    if (!work) { fail(msg, cap, "can't convert %s from %s", path_base(in), av_get_pix_fmt_name(src->format)); goto out; }
    /* orientation (EXIF / display matrix): packed working formats only */
    const AVFrameSideData *dm = av_frame_get_side_data(src, AV_FRAME_DATA_DISPLAYMATRIX);
    if (dm && dm->size >= 9 * sizeof(int32_t) && wf != AV_PIX_FMT_GBRAPF32) {
        int32_t m[9]; memcpy(m, dm->data, sizeof m);
        double det = (double)m[0] * m[4] - (double)m[1] * m[3];
        bool flip = det < 0;
        if (flip) av_display_matrix_flip(m, 1, 0);
        double ang = -av_display_rotation_get(m);              /* clockwise degrees */
        if (isnan(ang)) ang = 0;
        int rot = (int)lround(ang / 90.0) & 3;
        if (rot || flip) work = orient(work, rot, flip);
    }
    int W = work->width, H = work->height, tw = W, th = H;
    if (o->cv_resize == 1 && o->cv_resize_pct > 0 && o->cv_resize_pct != 100) {
        tw = (int)lround(W * o->cv_resize_pct / 100.0); th = (int)lround(H * o->cv_resize_pct / 100.0);
    } else if (o->cv_resize == 2 && o->cv_resize_px > 0 && (W > o->cv_resize_px || H > o->cv_resize_px)) {
        double s = (double)o->cv_resize_px / (W > H ? W : H);
        tw = (int)lround(W * s); th = (int)lround(H * s);
    }
    if (F->flags & CF_ICO) {
        int lim = o->cv_ico > 0 && o->cv_ico <= 256 ? o->cv_ico : 256;
        if (tw > lim || th > lim) { double s = (double)lim / (tw > th ? tw : th); tw = (int)lround(tw * s); th = (int)lround(th * s); }
    }
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if (tw > 32768 || th > 32768) { fail(msg, cap, "%dx%d is too large", tw, th); goto out; }
    if (tw != W || th != H) {
        AVFrame *r = sws_to(work, wf, tw, th, false);
        if (!r) { fail(msg, cap, "resize failed"); goto out; }
        av_frame_free(&work); work = r;
    }
    if (src_alpha && !out_alpha) flatten(work, o->cv_bg);
    char part[PATH_MAX + 8];
    snprintf(part, sizeof part, "%s.part", out);
    EncCtx e = { o, d.meta, av_frame_get_side_data(src, AV_FRAME_DATA_ICC_PROFILE) };
    if (encode_mux(work, out_alpha, fi, enc, &e, part, msg, cap)) {
        if (rename(part, out) == 0) ok = true;
        else fail(msg, cap, "can't rename to %s: %s", out, strerror(errno));
    }
    if (!ok) unlink(part);
    if (ok && msg && cap) snprintf(msg, cap, "%dx%d%s%s", tw, th, out_alpha ? ", alpha" : src_alpha ? ", alpha flattened" : "",
                                   (tw != src->width && th != src->height && !(tw == src->height && th == src->width)) ? ", resized" : "");
out:
    av_frame_free(&work);
    av_frame_free(&src);
    av_dict_free(&d.meta);
    return ok;
}

bool conv_image(const char *in, const char *out, int fi, const JobOptions *o, char *msg, size_t cap)
{
    init_once();
    last_err[0] = 0;
    if (fi < 0 || fi >= NFMT) return fail(msg, cap, "unknown format");
    if (!atomic_load(&det_done)) conv_detect();
    if (!det[fi].avail) return fail(msg, cap, "%s: %s", FMTS[fi].label, det[fi].why);
    return convert_with(in, out, fi, det[fi].enc, o, msg, cap);
}

/* ------------------------------------------------------------------ detection */
void conv_detect(void)
{
    init_once();
    pthread_mutex_lock(&det_mx);
    static DetRow nd[NFMT];   /* filled here, published in one copy at the end */
    char dir[] = "/tmp/ffs-convert-XXXXXX";
    bool have_dir = mkdtemp(dir) != nullptr;
    char probe[PATH_MAX];
    snprintf(probe, sizeof probe, "%s/probe.png", dir);
    /* a 64×64 test picture with a gradient and soft alpha, written with our own PNG path */
    JobOptions o = { 0 };
    o.cv_quality = 80; o.cv_keep_alpha = true; o.cv_bg = 0xffffff; o.cv_effort = 0; o.cv_tiff = 0; o.cv_exr_half = true; o.cv_rle = true; o.cv_ico = 256;
    bool probe_ok = false;
    if (have_dir) {
        AVFrame *f = new_frame(AV_PIX_FMT_RGBA, 64, 64);
        if (f) {
            for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
                uint8_t *p = f->data[0] + (size_t)y * f->linesize[0] + (size_t)x * 4;
                p[0] = (uint8_t)(x * 4); p[1] = (uint8_t)(y * 4); p[2] = 128; p[3] = (uint8_t)(255 - x * 2);
            }
            EncCtx e = { &o, nullptr, nullptr };
            int png = conv_find("png");
            probe_ok = encode_mux(f, true, png, "png", &e, probe, nullptr, 0);
            av_frame_free(&f);
        }
    }
    for (int i = 0; i < NFMT; i++) {
        const ConvFormat *F = &FMTS[i];
        nd[i].avail = false; nd[i].enc[0] = 0; nd[i].why[0] = 0;
        if (!probe_ok) { snprintf(nd[i].why, sizeof nd[i].why, "the image libraries could not write a test PNG"); continue; }
        const char *hide = getenv("FFS_CONVERT_HIDE");   /* testing: pretend these ids (comma list) are missing */
        if (hide) {
            char want[16]; snprintf(want, sizeof want, ",%s,", F->id);
            char list[256]; snprintf(list, sizeof list, ",%s,", hide);
            if (strstr(list, want)) { snprintf(nd[i].why, sizeof nd[i].why, "needs the %s encoder, which this libavcodec doesn't have (hidden by FFS_CONVERT_HIDE)", F->enc[0] ? F->enc[0] : F->id); continue; }
        }
        if (F->flags & CF_OWN) { nd[i].avail = true; continue; }
        bool any_enc = false;
        for (int k = 0; k < 3 && F->enc[k]; k++) any_enc |= avcodec_find_encoder_by_name(F->enc[k]) != nullptr;
        if (any_enc && F->muxer && !av_guess_format(F->muxer, nullptr, nullptr)) {
            snprintf(nd[i].why, sizeof nd[i].why, "this build has no %s muxer", F->muxer); continue;
        }
        char missing[96] = "", failed[160] = "";
        for (int k = 0; k < 3 && F->enc[k]; k++) {
            if (!avcodec_find_encoder_by_name(F->enc[k])) { snprintf(missing + strlen(missing), sizeof missing - strlen(missing), "%s%s", missing[0] ? ", " : "", F->enc[k]); continue; }
            char out[PATH_MAX], m[160] = "";
            snprintf(out, sizeof out, "%s/t%d%s", dir, i, F->ext);
            last_err[0] = 0;
            if (convert_with(probe, out, i, F->enc[k], &o, m, sizeof m) && file_size(out) > 0) {
                nd[i].avail = true; str_copy(nd[i].enc, sizeof nd[i].enc, F->enc[k]);
                unlink(out);
                break;
            }
            unlink(out);
            snprintf(failed, sizeof failed, "%s failed a test encode: %s", F->enc[k], m);
        }
        if (!nd[i].avail) {
            if (failed[0]) str_copy(nd[i].why, sizeof nd[i].why, failed);
            else snprintf(nd[i].why, sizeof nd[i].why, strchr(missing, ',') ? "needs one of the %s encoders, which this libavcodec doesn't have" : "needs the %s encoder, which this libavcodec doesn't have", missing);
        }
    }
    if (have_dir) { unlink(probe); rmdir(dir); }
    memcpy(det, nd, sizeof det);
    atomic_store(&det_done, true);
    pthread_mutex_unlock(&det_mx);
}

/* ------------------------------------------------------------------ job */
void convert_run(Job *j)
{
    const JobOptions *o = &j->opt;
    int fi = o->cv_fmt;
    if (!atomic_load(&det_done)) conv_detect();
    if (fi < 0 || fi >= NFMT || !det[fi].avail) {
        jlog("\x1b[31merror:\x1b[0m %s can't be written here: %s", fi >= 0 && fi < NFMT ? FMTS[fi].label : "?", fi >= 0 && fi < NFMT ? det[fi].why : "");
        return;
    }
    const ConvFormat *F = &FMTS[fi];
    int done = 0, failed = 0;
    for (int i = 0; i < j->n_inputs && !j->cancel; i++) {
        const JobInput *in = &j->inputs[i];
        job_set_progress(j, (float)(100.0 * i / j->n_inputs));
        char stem[256], out[PATH_MAX], msg[512];
        path_stem(in->path, stem, sizeof stem);
        ensure_dir(outputs_dir());
        snprintf(out, sizeof out, "%s/%s%s", outputs_dir(), stem, F->ext);
        unique_path(out, sizeof out);
        jlog("\x1b[36m$ convert\x1b[0m %s → %s \x1b[90m(%s%s%s, in-process)\x1b[0m", path_base(in->path), path_base(out), F->label,
             det[fi].enc[0] ? " · " : "", det[fi].enc[0] ? det[fi].enc : "own writer");
        if (conv_image(in->path, out, fi, o, msg, sizeof msg)) {
            jlog("\x1b[32m●\x1b[0m %s \x1b[90m(%s, %lld bytes)\x1b[0m", path_base(out), msg, file_size(out));
            job_output(j, out);
            done++;
        } else {
            jlog("\x1b[31m●\x1b[0m %s: %s", path_base(in->path), msg);
            failed++;
        }
    }
    if (j->cancel) jlog("\x1b[33m(cancelled)\x1b[0m");
    jlog("%d of %d image(s) converted to %s", done, j->n_inputs, F->label);
    (void)failed;
}

/* decode a file and read one pixel as RGBA 8-bit (tests, and handy for previews) */
bool conv_probe(const char *path, int *w, int *h, bool *alpha, int px, int py, unsigned char rgba[4], char *codec, size_t ccap)
{
    init_once();
    Decoded d = { 0 };
    char msg[256];
    if (!decode_first(path, &d, msg, sizeof msg)) return false;
    *w = d.f->width; *h = d.f->height; *alpha = fmt_has_alpha(d.f);
    if (codec) str_copy(codec, ccap, av_get_pix_fmt_name(d.f->format));
    AVFrame *r = sws_to(d.f, AV_PIX_FMT_RGBA, d.f->width, d.f->height, false);
    bool ok = r != nullptr;
    if (r) {
        px = px < 0 ? 0 : px >= r->width ? r->width - 1 : px; py = py < 0 ? 0 : py >= r->height ? r->height - 1 : py;
        memcpy(rgba, r->data[0] + (size_t)py * r->linesize[0] + (size_t)px * 4, 4);
    }
    av_frame_free(&r); av_frame_free(&d.f); av_dict_free(&d.meta);
    return ok;
}
