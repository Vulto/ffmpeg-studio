/* In-process media decoding through libavformat/libavcodec/libswscale: probe, thumbnails,
 * hover strips and the preview player.  Nothing here starts a process. */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>

struct AvDec {
    AVFormatContext *fc;
    AVCodecContext *cc;
    AVStream *st;
    int si;
    AVPacket *pkt;
    AVFrame *fr;
    struct SwsContext *sws;
    int sw, sh, sfmt;          /* source geometry the sws context was made for */
    int tw, th;                /* output size (display orientation) */
    int rot;                   /* clockwise rotation to apply: 0 / 90 / 180 / 270 */
    bool hflip, eof_in, eof_out;
    unsigned char *tmp;        /* sws output (aligned, padded: swscale may write past the row end) */
    int tmp_stride;
    double tb, start;
};

static void av_quiet(void) { av_log_set_level(AV_LOG_QUIET); }

static int rotation_of(const AVStream *st, bool *hflip)
{
    *hflip = false;
    const AVPacketSideData *sd = av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
                                                         AV_PKT_DATA_DISPLAYMATRIX);
    if (!sd || sd->size < 9 * 4) return 0;
    const int32_t *m = (const int32_t *)sd->data;
    double det = (double)m[0] * m[4] - (double)m[1] * m[3];
    int32_t mm[9]; memcpy(mm, m, sizeof mm);
    if (det < 0) { *hflip = true; av_display_matrix_flip(mm, 1, 0); }
    double r = -av_display_rotation_get(mm);           /* ffmpeg's autorotate convention */
    if (isnan(r)) return 0;
    int k = (int)lround(r / 90.0) % 4; if (k < 0) k += 4;
    return k * 90;
}

static int open_input(const char *path, AVFormatContext **fc, char *err, size_t cap)
{
    av_quiet();
    *fc = nullptr;
    if (avformat_open_input(fc, path, nullptr, nullptr) < 0) { snprintf(err, cap, "can't open"); return -1; }
    if (avformat_find_stream_info(*fc, nullptr) < 0) { snprintf(err, cap, "can't read stream info"); avformat_close_input(fc); return -1; }
    return 0;
}

bool av_probe(const char *path, AvInfo *o)
{
    memset(o, 0, sizeof *o);
    AVFormatContext *fc;
    if (open_input(path, &fc, o->error, sizeof o->error) < 0) return false;
    int vi = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    int ai = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vi < 0) { snprintf(o->error, sizeof o->error, "no video stream"); avformat_close_input(&fc); return false; }
    AVStream *st = fc->streams[vi];
    bool hf; int rot = rotation_of(st, &hf);
    o->w = st->codecpar->width; o->h = st->codecpar->height;
    if (rot == 90 || rot == 270) { int t = o->w; o->w = o->h; o->h = t; }
    AVRational r = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
    o->fps = r.num && r.den ? av_q2d(r) : 0;
    o->rate_num = st->r_frame_rate.num; o->rate_den = st->r_frame_rate.den;
    if (fc->duration > 0) o->duration = fc->duration / (double)AV_TIME_BASE;
    else if (st->duration > 0) o->duration = st->duration * av_q2d(st->time_base);
    const AVCodecDescriptor *d = avcodec_descriptor_get(st->codecpar->codec_id);
    str_copy(o->vcodec, sizeof o->vcodec, d ? d->name : "?");
    if (ai >= 0) {
        o->has_audio = true;
        const AVCodecDescriptor *ad = avcodec_descriptor_get(fc->streams[ai]->codecpar->codec_id);
        str_copy(o->acodec, sizeof o->acodec, ad ? ad->name : "?");
    }
    const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get(st->codecpar->format);
    o->alpha = pd && (pd->flags & AV_PIX_FMT_FLAG_ALPHA);
    o->still = (fc->iformat->flags & AVFMT_NOTIMESTAMPS) || o->duration <= 0;
    avformat_close_input(&fc);
    if (o->w <= 0 || o->h <= 0) { snprintf(o->error, sizeof o->error, "no picture size"); return false; }
    return true;
}

AvDec *av_dec_open(const char *path, int tw, int th, int threads, char *err, size_t cap)
{
    AvDec *d = calloc(1, sizeof *d);
    if (!d) return nullptr;
    d->si = -1;
    if (open_input(path, &d->fc, err, cap) < 0) { free(d); return nullptr; }
    const AVCodec *dec = nullptr;
    d->si = av_find_best_stream(d->fc, AVMEDIA_TYPE_VIDEO, -1, -1, &dec, 0);
    if (d->si < 0 || !dec) { snprintf(err, cap, "no decodable video stream"); av_dec_close(d); return nullptr; }
    d->st = d->fc->streams[d->si];
    for (unsigned i = 0; i < d->fc->nb_streams; i++) if ((int)i != d->si) d->fc->streams[i]->discard = AVDISCARD_ALL;
    d->cc = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(d->cc, d->st->codecpar);
    d->cc->thread_count = threads;
    d->cc->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    d->cc->pkt_timebase = d->st->time_base;
    if (avcodec_open2(d->cc, dec, nullptr) < 0) { snprintf(err, cap, "can't open the %s decoder", dec->name); av_dec_close(d); return nullptr; }
    d->rot = rotation_of(d->st, &d->hflip);
    d->tw = tw; d->th = th;
    int mx = tw > th ? tw : th;
    d->tmp_stride = FFALIGN(mx * 4, 64);
    d->tmp = av_malloc((size_t)d->tmp_stride * (mx + 2) + 256);
    d->pkt = av_packet_alloc(); d->fr = av_frame_alloc();
    d->tb = av_q2d(d->st->time_base);
    d->start = d->st->start_time != AV_NOPTS_VALUE ? d->st->start_time * d->tb : 0;
    if (!d->tmp || !d->pkt || !d->fr) { snprintf(err, cap, "out of memory"); av_dec_close(d); return nullptr; }
    return d;
}

void av_dec_close(AvDec *d)
{
    if (!d) return;
    sws_freeContext(d->sws);
    av_frame_free(&d->fr);
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->cc);
    if (d->fc) avformat_close_input(&d->fc);
    av_free(d->tmp);
    free(d);
}

/* next decoded frame into d->fr; false at end of stream or on error */
static bool decode_next(AvDec *d)
{
    for (;;) {
        int r = avcodec_receive_frame(d->cc, d->fr);
        if (r == 0) return true;
        if (r == AVERROR_EOF) { d->eof_out = true; return false; }
        if (r != AVERROR(EAGAIN)) return false;
        if (d->eof_in) return false;
        r = av_read_frame(d->fc, d->pkt);
        if (r < 0) { d->eof_in = true; avcodec_send_packet(d->cc, nullptr); continue; }
        if (d->pkt->stream_index == d->si) {
            int s = avcodec_send_packet(d->cc, d->pkt);
            if (s < 0 && s != AVERROR(EAGAIN) && s != AVERROR_INVALIDDATA) { av_packet_unref(d->pkt); return false; }
        }
        av_packet_unref(d->pkt);
    }
}

static double frame_time(const AvDec *d)
{
    int64_t p = d->fr->best_effort_timestamp;
    if (p == AV_NOPTS_VALUE) p = d->fr->pts;
    return p == AV_NOPTS_VALUE ? -1 : p * d->tb - d->start;
}

/* scale d->fr to the output size (bilinear, like the old scale=…:flags=bilinear), then rotate/flip */
static bool emit(AvDec *d, unsigned char *out, int out_stride)
{
    AVFrame *f = d->fr;
    bool swap = d->rot == 90 || d->rot == 270;
    int sw = swap ? d->th : d->tw, sh = swap ? d->tw : d->th;
    if (!d->sws || d->sw != f->width || d->sh != f->height || d->sfmt != f->format) {
        sws_freeContext(d->sws);
        d->sws = sws_getContext(f->width, f->height, f->format, sw, sh, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        d->sw = f->width; d->sh = f->height; d->sfmt = f->format;
        if (!d->sws) return false;
    }
    uint8_t *dst[4] = { d->tmp };
    int ls[4] = { d->tmp_stride };
    sws_scale(d->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, ls);
    if (d->rot == 0 && !d->hflip) {
        for (int y = 0; y < d->th; y++) memcpy(out + (size_t)y * out_stride, d->tmp + (size_t)y * d->tmp_stride, (size_t)d->tw * 4);
        return true;
    }
    const uint32_t *s = (const uint32_t *)d->tmp;
    for (int y = 0; y < d->th; y++) {
        uint32_t *row = (uint32_t *)(out + (size_t)y * out_stride);
        for (int x = 0; x < d->tw; x++) {
            int xx = d->hflip ? d->tw - 1 - x : x, sx, sy;   /* output (xx,y) ← source (sx,sy) */
            switch (d->rot) {
            case 90:  sx = y;              sy = sh - 1 - xx; break;
            case 180: sx = sw - 1 - xx;    sy = sh - 1 - y;  break;
            case 270: sx = sw - 1 - y;     sy = xx;          break;
            default:  sx = xx;             sy = y;           break;
            }
            row[x] = s[(size_t)sy * (d->tmp_stride / 4) + sx];
        }
    }
    return true;
}

bool av_dec_read(AvDec *d, unsigned char *rgba, int stride, double *t)
{
    if (!decode_next(d)) return false;
    if (t) *t = frame_time(d);
    return emit(d, rgba, stride > 0 ? stride : d->tw * 4);
}

bool av_dec_seek(AvDec *d, double t)
{
    d->eof_in = d->eof_out = false;
    if (t <= 0 && d->start <= 0) {
        if (av_seek_frame(d->fc, d->si, d->st->start_time != AV_NOPTS_VALUE ? d->st->start_time : 0, AVSEEK_FLAG_BACKWARD) < 0)
            avformat_seek_file(d->fc, -1, INT64_MIN, 0, 0, 0);
    } else {
        int64_t ts = (int64_t)((t + d->start) / d->tb);
        if (av_seek_frame(d->fc, d->si, ts, AVSEEK_FLAG_BACKWARD) < 0) return false;
    }
    avcodec_flush_buffers(d->cc);
    return true;
}

/* accurate seek: the first frame whose time ≥ t - half a frame (like ffmpeg -ss before -i) */
bool av_dec_read_at(AvDec *d, double t, unsigned char *rgba, int stride, double *got_t)
{
    double fps = d->st->avg_frame_rate.num ? av_q2d(d->st->avg_frame_rate) : 30;
    double eps = fps > 0 ? 0.5 / fps : 0.02;
    if (t > 0) av_dec_seek(d, t);
    bool have = false;
    while (decode_next(d)) {
        have = true;
        double ft = frame_time(d);
        if (ft < 0 || ft >= t - eps) break;
    }
    if (!have) return false;
    if (got_t) *got_t = frame_time(d);
    return emit(d, rgba, stride > 0 ? stride : d->tw * 4);
}

/* one picture (first frame) scaled to tw×th RGBA */
bool av_thumbnail(const char *path, int tw, int th, Image *out, char *err, size_t cap)
{
    AvDec *d = av_dec_open(path, tw, th, 2, err, cap);
    if (!d) return false;
    unsigned char *buf = malloc((size_t)tw * th * 4);
    bool ok = buf && av_dec_read(d, buf, tw * 4, nullptr);
    if (!ok && err && !err[0]) snprintf(err, cap, "could not decode a frame");
    av_dec_close(d);
    if (!ok) { free(buf); return false; }
    *out = (Image){ .data = buf, .width = tw, .height = th, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    return true;
}

/* n frames evenly spread over the clip, side by side (fw×fh each) */
bool av_strip(const char *path, double duration, int n, int fw, int fh, Image *out)
{
    char err[64];
    AvDec *d = av_dec_open(path, fw, fh, 2, err, sizeof err);
    if (!d) return false;
    int W = fw * n;
    unsigned char *buf = calloc((size_t)W * fh, 4), *cell = malloc((size_t)fw * fh * 4);
    bool ok = buf && cell;
    int got = 0;
    for (int i = 0; ok && i < n; i++) {
        double t = (i + 0.5) * duration / n;
        if (!av_dec_read_at(d, t, cell, fw * 4, nullptr)) {
            if (got == 0) { ok = false; break; }
            for (int y = 0; y < fh; y++) memcpy(cell + (size_t)y * fw * 4, buf + ((size_t)y * W + (size_t)(got - 1) * fw) * 4, (size_t)fw * 4);
        } else got = i + 1;
        for (int y = 0; y < fh; y++) memcpy(buf + ((size_t)y * W + (size_t)i * fw) * 4, cell + (size_t)y * fw * 4, (size_t)fw * 4);
    }
    free(cell);
    av_dec_close(d);
    if (!ok) { free(buf); return false; }
    *out = (Image){ .data = buf, .width = W, .height = fh, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    return true;
}

double av_dec_fps(const AvDec *d)
{
    AVRational r = d->st->avg_frame_rate.num ? d->st->avg_frame_rate : d->st->r_frame_rate;
    return r.num && r.den ? av_q2d(r) : 0;
}

bool av_has_filter(const char *name) { return avfilter_get_by_name(name) != nullptr; }

const char *av_build_kind(void)
{
#ifdef FFS_STATIC_LIBAV
    return "static, built in";
#else
    return "shared system libraries";
#endif
}

/* ------------------------------------------------------------------ unique-frame extraction
 * Same decision rule as FFmpeg's mpdecimate (whose filter is GPL-only, so it isn't in our LGPL build):
 * compare each frame's luma against the last KEPT frame in 8x8 blocks; drop it when no block differs by
 * more than hi (64*12) and at most frac (33%) of the blocks differ by more than lo (64*5).
 * Kept frames are encoded in-process (mjpeg q2 or png) to pattern (a printf with one %d). */
static bool write_image(const unsigned char *rgba, int w, int h, const char *path, bool jpg)
{
    const AVCodec *enc = avcodec_find_encoder(jpg ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_PNG);
    if (!enc) return false;
    AVCodecContext *c = avcodec_alloc_context3(enc);
    AVFrame *f = av_frame_alloc(); AVPacket *p = av_packet_alloc();
    struct SwsContext *s = nullptr;
    bool ok = false;
    if (!c || !f || !p) goto out;
    c->width = w; c->height = h; c->time_base = (AVRational){ 1, 25 };
    c->pix_fmt = jpg ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_RGB24;
    if (jpg) { c->flags |= AV_CODEC_FLAG_QSCALE; c->global_quality = FF_QP2LAMBDA * 2; c->color_range = AVCOL_RANGE_JPEG; }
    if (avcodec_open2(c, enc, nullptr) < 0) goto out;
    f->format = c->pix_fmt; f->width = w; f->height = h;
    if (av_frame_get_buffer(f, 64) < 0) goto out;
    if (jpg) f->quality = c->global_quality;
    s = sws_getContext(w, h, AV_PIX_FMT_RGBA, w, h, c->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr);
    if (!s) goto out;
    const uint8_t *src[1] = { rgba }; int ss[1] = { w * 4 };
    sws_scale(s, src, ss, 0, h, f->data, f->linesize);
    if (avcodec_send_frame(c, f) < 0 || avcodec_send_frame(c, nullptr) < 0) goto out;
    if (avcodec_receive_packet(c, p) < 0) goto out;
    FILE *o = fopen(path, "wb");
    if (!o) goto out;
    ok = fwrite(p->data, 1, (size_t)p->size, o) == (size_t)p->size;
    ok = (fclose(o) == 0) && ok;
out:
    sws_freeContext(s); av_packet_free(&p); av_frame_free(&f); avcodec_free_context(&c);
    return ok;
}

static void luma_of(const unsigned char *rgba, int n, unsigned char *y)
{
    for (int i = 0; i < n; i++, rgba += 4) y[i] = (unsigned char)((66 * rgba[0] + 129 * rgba[1] + 25 * rgba[2] + 128) / 256 + 16);
}

static bool frame_differs(const unsigned char *a, const unsigned char *b, int w, int h)
{
    const int hi = 64 * 12, lo = 64 * 5; int bx = w / 8, by = h / 8, total = bx * by, over_lo = 0;
    int limit = (int)(total * 0.33);
    for (int Y = 0; Y < by; Y++) for (int X = 0; X < bx; X++) {
        int sad = 0;
        for (int r = 0; r < 8; r++) {
            const unsigned char *pa = a + (size_t)(Y * 8 + r) * w + X * 8, *pb = b + (size_t)(Y * 8 + r) * w + X * 8;
            for (int k = 0; k < 8; k++) sad += abs(pa[k] - pb[k]);
        }
        if (sad > hi) return true;
        if (sad > lo && ++over_lo > limit) return true;
    }
    return false;
}

int av_extract_unique(const char *in, const char *pattern, bool jpg, volatile int *cancel,
                      void (*progress)(void *, double), void *ud, char *err, size_t cap)
{
    AvInfo info;
    if (!av_probe(in, &info) || info.w <= 0 || info.h <= 0) { snprintf(err, cap, "%s", info.error[0] ? info.error : "can't read the video"); return -1; }
    int w = info.w, h = info.h;
    AvDec *d = av_dec_open(in, w, h, 0, err, cap);
    if (!d) return -1;
    size_t n = (size_t)w * h;
    unsigned char *rgba = malloc(n * 4), *cur = malloc(n), *kept = malloc(n);
    int count = 0; bool have = false; double t = 0;
    if (!rgba || !cur || !kept) { snprintf(err, cap, "out of memory"); count = -1; goto done; }
    while (!(cancel && *cancel) && av_dec_read(d, rgba, w * 4, &t)) {
        luma_of(rgba, (int)n, cur);
        if (have && !frame_differs(kept, cur, w, h)) continue;
        char path[4096]; snprintf(path, sizeof path, pattern, count + 1);
        if (!write_image(rgba, w, h, path, jpg)) { snprintf(err, cap, "can't write %s", path); count = -1; goto done; }
        count++;
        unsigned char *sw = kept; kept = cur; cur = sw; have = true;
        if (progress) progress(ud, t);
    }
    if (cancel && *cancel) { snprintf(err, cap, "cancelled"); count = -1; }
done:
    free(rgba); free(cur); free(kept); av_dec_close(d);
    return count;
}

/* ------------------------------------------------------------------ audio waveform (audio nodes) */
static float sample_abs(const AVFrame *f, int ch, int i)
{
    enum AVSampleFormat fmt = f->format;
    bool planar = av_sample_fmt_is_planar(fmt);
    int nch = f->ch_layout.nb_channels;
    const uint8_t *p = planar ? f->extended_data[ch] : f->extended_data[0];
    int k = planar ? i : i * nch + ch;
    switch (av_get_packed_sample_fmt(fmt)) {
    case AV_SAMPLE_FMT_U8:  return fabsf((((const uint8_t *)p)[k] - 128) / 128.f);
    case AV_SAMPLE_FMT_S16: return fabsf(((const int16_t *)p)[k] / 32768.f);
    case AV_SAMPLE_FMT_S32: return fabsf(((const int32_t *)p)[k] / 2147483648.f);
    case AV_SAMPLE_FMT_FLT: return fabsf(((const float *)p)[k]);
    case AV_SAMPLE_FMT_DBL: return (float)fabs(((const double *)p)[k]);
    default: return 0;
    }
}

/* Decode the best audio stream and draw its peak waveform (w × h RGBA). Also fills duration / codec. */
bool av_waveform(const char *path, int w, int h, Image *out, AvInfo *info, char *err, size_t cap)
{
    memset(info, 0, sizeof *info);
    AVFormatContext *fc;
    if (open_input(path, &fc, err, cap) < 0) return false;
    const AVCodec *dec = nullptr;
    int si = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, &dec, 0);
    if (si < 0 || !dec) { snprintf(err, cap, "no audio stream"); avformat_close_input(&fc); return false; }
    AVCodecContext *cc = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(cc, fc->streams[si]->codecpar);
    if (avcodec_open2(cc, dec, nullptr) < 0) { snprintf(err, cap, "can't open the audio decoder"); avcodec_free_context(&cc); avformat_close_input(&fc); return false; }
    const AVCodecDescriptor *ad = avcodec_descriptor_get(cc->codec_id);
    str_copy(info->acodec, sizeof info->acodec, ad ? ad->name : "?");
    info->has_audio = true;
    int rate = cc->sample_rate > 0 ? cc->sample_rate : 48000, bucket = rate / 200 > 0 ? rate / 200 : 1;   /* 5 ms peaks */
    float *pk = nullptr; long npk = 0, cpk = 0, total = 0; float cur = 0; int inb = 0;
    AVPacket *pkt = av_packet_alloc(); AVFrame *fr = av_frame_alloc();
    bool eof = false;
    while (!eof) {
        int r = av_read_frame(fc, pkt);
        if (r < 0) { eof = true; avcodec_send_packet(cc, nullptr); }
        else if (pkt->stream_index != si) { av_packet_unref(pkt); continue; }
        else { avcodec_send_packet(cc, pkt); av_packet_unref(pkt); }
        while (avcodec_receive_frame(cc, fr) == 0) {
            int nch = fr->ch_layout.nb_channels > 0 ? fr->ch_layout.nb_channels : 1;
            for (int i = 0; i < fr->nb_samples; i++) {
                float m = 0;
                for (int c = 0; c < nch; c++) { float v = sample_abs(fr, c, i); if (v > m) m = v; }
                if (m > cur) cur = m;
                if (++inb == bucket) {
                    if (npk == cpk) { cpk = cpk ? cpk * 2 : 4096; pk = realloc(pk, sizeof(float) * (size_t)cpk); }
                    pk[npk++] = cur; cur = 0; inb = 0;
                }
            }
            total += fr->nb_samples;
            av_frame_unref(fr);
        }
    }
    if (inb) { if (npk == cpk) { cpk = cpk ? cpk * 2 : 16; pk = realloc(pk, sizeof(float) * (size_t)cpk); } pk[npk++] = cur; }
    av_frame_free(&fr); av_packet_free(&pkt);
    avcodec_free_context(&cc);
    info->duration = fc->duration > 0 ? fc->duration / (double)AV_TIME_BASE : (double)total / rate;
    avformat_close_input(&fc);
    if (npk == 0) { free(pk); snprintf(err, cap, "no audio samples"); return false; }
    unsigned char *px = calloc((size_t)w * h, 4);
    if (!px) { free(pk); return false; }
    for (int i = 0; i < w * h; i++) { px[i * 4] = 24; px[i * 4 + 1] = 24; px[i * 4 + 2] = 27; px[i * 4 + 3] = 255; }
    int mid = h / 2;
    for (int x = 0; x < w; x++) {
        long a = (long)x * npk / w, b = (long)(x + 1) * npk / w; if (b <= a) b = a + 1;
        float m = 0; for (long k = a; k < b && k < npk; k++) if (pk[k] > m) m = pk[k];
        int half = (int)lroundf(fminf(1.f, m) * (h / 2 - 2)); if (half < 1) half = 1;
        for (int y = mid - half; y <= mid + half; y++) {
            unsigned char *q = px + ((size_t)y * w + x) * 4;
            q[0] = 96; q[1] = 165; q[2] = 250; q[3] = 255;
        }
    }
    free(pk);
    info->w = w; info->h = h;
    *out = (Image){ .data = px, .width = w, .height = h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    return true;
}

/* Decode the best audio stream to interleaved 16-bit stereo at `rate` Hz (audio node playback and editing). */
bool av_decode_pcm(const char *path, int rate, short **out, long *frames, char *err, size_t cap)
{
    *out = nullptr; *frames = 0;
    AVFormatContext *fc;
    if (open_input(path, &fc, err, cap) < 0) return false;
    const AVCodec *dec = nullptr;
    int si = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, &dec, 0);
    if (si < 0 || !dec) { snprintf(err, cap, "no audio stream"); avformat_close_input(&fc); return false; }
    AVCodecContext *cc = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(cc, fc->streams[si]->codecpar);
    if (avcodec_open2(cc, dec, nullptr) < 0) { snprintf(err, cap, "can't open the audio decoder"); avcodec_free_context(&cc); avformat_close_input(&fc); return false; }
    SwrContext *swr = nullptr;
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    if (cc->ch_layout.nb_channels <= 0) av_channel_layout_default(&cc->ch_layout, 1);
    if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, rate, &cc->ch_layout, cc->sample_fmt, cc->sample_rate, 0, nullptr) < 0 || swr_init(swr) < 0) {
        snprintf(err, cap, "can't convert the audio"); swr_free(&swr); avcodec_free_context(&cc); avformat_close_input(&fc); return false;
    }
    short *buf = nullptr; long n = 0, capf = 0;
    AVPacket *pkt = av_packet_alloc(); AVFrame *fr = av_frame_alloc();
    bool eof = false;
    while (!eof) {
        int r = av_read_frame(fc, pkt);
        if (r < 0) { eof = true; avcodec_send_packet(cc, nullptr); }
        else if (pkt->stream_index != si) { av_packet_unref(pkt); continue; }
        else { avcodec_send_packet(cc, pkt); av_packet_unref(pkt); }
        for (;;) {
            bool got = avcodec_receive_frame(cc, fr) == 0;
            if (!got && !eof) break;
            int want = swr_get_out_samples(swr, got ? fr->nb_samples : 0);
            if (want <= 0) { if (!got) break; av_frame_unref(fr); continue; }
            if (n + want > capf) { capf = (n + want) * 2; buf = realloc(buf, sizeof(short) * 2 * (size_t)capf); }
            uint8_t *o = (uint8_t *)(buf + n * 2);
            int c = swr_convert(swr, &o, want, got ? (const uint8_t **)fr->extended_data : nullptr, got ? fr->nb_samples : 0);
            if (c > 0) n += c;
            if (got) av_frame_unref(fr);
            if (!got) break;   /* flushed */
        }
    }
    av_frame_free(&fr); av_packet_free(&pkt);
    swr_free(&swr); avcodec_free_context(&cc); avformat_close_input(&fc);
    if (n == 0) { free(buf); snprintf(err, cap, "no audio samples"); return false; }
    *out = buf; *frames = n;
    return true;
}
