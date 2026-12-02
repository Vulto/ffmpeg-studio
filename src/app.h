/* FFmpeg Studio — native C23 + raylib edition.
 * Shared types and cross-module declarations. */
#pragma once

#include "raylib.h"
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "icons_list.h"

/* Build option: the in-app terminal panel is opt-in (make TERMINAL=1 / make terminal).
 * Without it, a compact job status card shows progress, failures and the job log. */
#ifndef FFS_TERMINAL
#define FFS_TERMINAL 0
#endif
#define TERMINAL_SHOWN (FFS_TERMINAL && app.terminal_open)
#define ICON_NONE ((IconId)-1)

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Interface zoom (Settings → Interface zoom, also Ctrl+= / Ctrl+- / Ctrl+0).
 * 75–200% in 5% steps, default 100%. Panel widths below are logical 100% sizes
 * and go through ui_px() so chrome, not canvas zoom, follows the slider. */
constexpr float UI_SCALE_MIN  = 0.75f;
constexpr float UI_SCALE_MAX  = 2.00f;
constexpr float UI_SCALE_STEP = 0.05f;
int   ui_px(int logical);      /* rounded logical × scale (≥1 if logical > 0) */
float ui_f(float logical);
float ui_snap_scale(float s);  /* clamp to 75–200% and snap to 5% */
void  ui_set_scale(float s);   /* snap, reload UI font atlases at the new pixel size */

#define TERMINAL_WIDTH  (ui_px(384))   /* --panel-width: 24rem */
constexpr float MIN_ZOOM        = 0.1f;   /* canvas zoom, not UI scale */
constexpr float MAX_ZOOM        = 2.0f;
constexpr int   MAX_NODE_WIDTH  = 480;   /* lib/media.ts */
constexpr int   NODE_FOOTER_H   = 33;    /* border-t + py-2 + text-xs */
constexpr int   OUTPUT_GAP      = 48;    /* mediaStore OUTPUT_GAP */
constexpr int   MAX_JOB_INPUTS  = 512;

/* ------------------------------------------------------------------ theme */
typedef struct {
    Color surface_base, surface_inset, surface_l1, surface_l2;
    Color accent, fg_primary, fg_secondary, border_l1;
    Color ghost_hover, ghost_active, canvas_bg, node_bg;
    Color dot, minimap_bg, minimap_mask, minimap_node;
    Color red400, red500, green400, green500;
    Color term_bg, term_fg, term_sel;
    Color ansi[16];
    bool  dark;
} Theme;

extern Theme T;          /* active theme */
void theme_apply(bool dark);

/* ------------------------------------------------------------------ fonts */
typedef enum { F_REG, F_MED, F_MONO } FontFace;
Font  font_get(FontFace face, int px);           /* exact-size UI font */
Font  font_canvas(bool medium);                  /* big mip-mapped font for zoomable text */
void  fonts_load(void);
void  fonts_unload(void);

/* ------------------------------------------------------------------ draw */
Color with_alpha(Color c, float a);
Color blend(Color top, Color bottom, float a);   /* top over bottom with alpha a */
void  rrect(Rectangle r, float radius, Color c);
void  rrect_border(Rectangle r, float radius, Color border, Color fill); /* 1px border */
void  rrect_lines(Rectangle r, float radius, float thick, Color c);
void  begin_rrect_clip(Rectangle r, float radius); /* rounded alpha mask for the next draw */
void  end_rrect_clip(void);
void  shadow_lg(Rectangle r, float radius);
float text_w(FontFace face, int px, const char *s);
void  text(FontFace face, int px, const char *s, float x, float y, Color c);
/* draw text vertically centered in a line box of height lh */
void  text_line(FontFace face, int px, const char *s, float x, float y, float lh, Color c);
void  text_trunc(FontFace face, int px, const char *s, float x, float y, float lh, float maxw, Color c);
void  text_center(FontFace face, int px, const char *s, Rectangle r, Color c);
/* wrapped paragraph; returns height. draw=false only measures */
float text_wrap(FontFace face, int px, const char *s, float x, float y, float maxw, float lh, Color c, bool draw);
void  icon(IconId id, int px, float x, float y, Color c);
void  icon_center(IconId id, int px, Rectangle r, Color c);
void  icons_load(void);
void  icons_unload(void);
void  spinner(float cx, float cy, float px, Color c);

/* ------------------------------------------------------------------ ui core */
enum { L_CANVAS = 0, L_HUD = 1, L_MENU = 2, L_POPOVER = 3, L_MODAL = 4 };

typedef struct {
    char  buf[1024];
    int   cursor, anchor;    /* byte offsets; anchor==cursor => no selection */
    float scroll;
} TextField;

typedef struct {
    Vector2 mouse, press_pos;
    bool    lpress, lrel, ldown, rpress, mpress, mdown, mrel;
    float   wheel, wheel_x;
    int     hover_layer, cur_layer;
    TextField *focus;
    bool    focus_taken;      /* a field claimed the click this frame */
    const char *tip; Rectangle tip_rect; double tip_since; Rectangle tip_last;
    int     cursor_shape;
    bool    busy;             /* something animating: disable event waiting */
    double  now;
    bool    mask_next;        /* the next ui_text_field draws '*' and refuses copy (API key) */
} Ui;
extern Ui ui;

void ui_begin(void);
bool key_pressed(int key);                    /* IsKeyPressed + latched fast taps */
void ui_end(void);
void ui_region(Rectangle r, int layer);      /* claim mouse for this layer next frame */
bool ui_hot(Rectangle r);                     /* mouse over & on current layer */
bool ui_pressed(Rectangle r);                 /* left press inside this frame */
bool ui_clicked(Rectangle r);                 /* press+release inside */
void ui_tooltip(Rectangle r, const char *tip);
bool ui_text_field(TextField *tf, Rectangle r, FontFace face, int px, const char *placeholder, bool disabled);
void tf_set(TextField *tf, const char *s);
/* multi-line, word-wrapped text (prompts). proxy is the focus token: while it is focused
 * ui.focus == &proxy, so every "typing?" check keeps working. Enter = newline, Ctrl+Enter returns true. */
typedef struct { TextField proxy; char buf[4096]; int cursor, anchor; float scroll; } TextArea;
bool ui_text_area(TextArea *ta, Rectangle r, FontFace face, int px, float lh, const char *placeholder);
void ta_set(TextArea *ta, const char *s);
bool ui_key_history(int *dir);                /* up/down pressed while focused */

/* common web components */
bool btn_ghost_icon(Rectangle r, IconId ic, int px, const char *tip, bool disabled, bool active);
bool btn_hud(Rectangle r, IconId ic, const char *tip, bool active);  /* size-9 floating button */
bool menu_item(Rectangle r, IconId ic, const char *label, const char *badge, bool disabled, bool active);
void open_folder(const char *dir);   /* xdg-open in the background */
bool btn_primary(Rectangle r, const char *label, bool disabled);
bool btn_danger(Rectangle r, const char *label, bool disabled);   /* red: destructive actions */
bool btn_outline(Rectangle r, IconId ic, const char *label, bool disabled, bool active);
bool chip(Rectangle r, const char *label, bool selected, bool disabled);
bool checkbox(Rectangle r, const char *label, bool *v, bool disabled);
/* Horizontal slider. *v is snapped to step in [lo, hi]; value_label is drawn on the right.
 * delta_drag: value follows pointer motion (stable if the track is relaid out mid-drag, e.g. UI zoom). */
bool ui_slider(Rectangle row, const void *id, float *v, float lo, float hi, float step,
               const char *value_label, const char *tip, bool delta_drag);


/* ------------------------------------------------------------------ media */
typedef enum { KIND_IMAGE = 0, KIND_VIDEO = 1, KIND_AUDIO = 2 } MediaKind;

typedef struct {
    int   op_active;          /* 0 none, 1 running, 2 queued */
    char  label[48];
    float progress;           /* <0 indeterminate */
} NodeOp;

typedef struct {
    int       id;
    MediaKind kind;
    char      path[PATH_MAX];
    char      name[256];
    bool      is_output;
    float     x, y;
    int       nat_w, nat_h;
    float     disp_w, disp_h;
    double    duration, fps;
    bool      has_audio;
    char      vcodec[32], acodec[32];
    bool      probed, failed;
    char      error[160];
    Texture2D tex;
    bool      has_tex;
    bool      selected;
    signed char loop;         /* video playback: -1 follow Settings default, 0 off, 1 on */
    float     speed;          /* video playback rate (0.25 … 4), per video */
    int       sel_seq;        /* order in which it was added to the selection (wire "click order") */
    double    a_pos;          /* audio nodes: playhead (s) */
    double    a_sel0, a_sel1; /* audio / video trimmer: selected region (s), empty when a_sel1 <= a_sel0 */
    Texture2D strip;          /* video trimmer: filmstrip (8 frames) */
    bool      has_strip, strip_req;
    NodeOp    op;
} Node;

typedef struct {
    Node *items; int count, cap; int next_id;
} NodeList;
extern NodeList nodes;

bool  media_kind_for_path(const char *path, MediaKind *out);
int   media_add(const char *path, float x, float y, bool is_output);  /* returns node id or -1 */
int   media_add_as(const char *path, float x, float y, bool is_output, int id);   /* undo: bring a node back with its id */
/* undo.c: canvas undo / redo (snapshots of nodes + wires; files are never deleted) */
void  undo_push(const char *label);    /* call before a canvas change */
void  undo_clear(void);
bool  undo(void);
bool  redo(void);
int   undo_depth(void);
Node *node_by_id(int id);
void  node_remove(int id);
void  media_init(void);
void  media_shutdown(void);
void  media_poll(void);                 /* apply finished probes/thumbnails */
float node_total_h(const Node *n);
int   media_pending(void);

/* audio nodes (audio.c): playback through raylib audio, selection-based cut / copy / paste (writes a new .wav,
 * the node then points at it; the original file is never touched) */
void  audio_toggle(Node *n);
void  audio_seek(Node *n, double t);
bool  audio_playing(const Node *n);
double audio_pos(const Node *n);       /* playhead, live while playing */
void  audio_poll(void);
void  audio_stop(void);
void  audio_shutdown(void);
bool  audio_cut(Node *n);              /* remove the selection */
bool  audio_copy(Node *n);             /* selection → audio clipboard */
bool  audio_paste(Node *n);            /* insert the clipboard at the playhead */
bool  audio_trim(Node *n);             /* keep only the selection */
void  audio_set_muted(bool on);
float trimmer_space(const Node *n);
void  trimmer_action(int i);           /* 0 trim, 1 cut, 2 copy, 3 paste on the selected audio / video node */    /* canvas: height of the trimmer under the selected audio / video node */
bool  audio_has_clip(void);
double audio_clip_len(void);
bool  audio_has_sel(const Node *n);
void  media_reload(Node *n);           /* path changed: probe + picture again */

/* video playback (one at a time, muted like the web <video muted>) */
void  player_toggle(Node *n);
void  player_seek(Node *n, double t);
void  player_stop(void);
bool  player_is(const Node *n, bool *playing, double *t);
bool  node_loops(const Node *n);        /* per-video toggle, else Settings → Loop videos */
void  player_poll(void);
Texture2D *player_texture(const Node *n);
void  player_step(Node *n, int dir);    /* pause and move one frame back (-1) / forward (+1) */
double player_frame_time(const Node *n); /* current position (s) of n, 0 if not loaded */
extern const float SPEEDS[]; extern const int NSPEEDS;
void  media_thumb_request(int id, const char *path, MediaKind kind, int mode);   /* disk-cached small thumbnail: mode 1 shelf, 2 shelf hover strip, 3 start screen, 4 Generate panel, 5 file browser */

/* ------------------------------------------------------------------ wires (image sequences) */
typedef struct { int a, b; } Wire;    /* a → b: b follows a (images: frame order, videos: join order) */
extern Wire *wires; extern int nwires;
int   wire_next(int id);
int   wire_prev(int id);
bool  wire_add(int a, int b);         /* keeps chains linear and acyclic */
void  wires_drop_node(int id);
bool  wire_drop(int from, int to, int side);   /* drag end: side +1 right handle (from → to), -1 left handle (to → from) */
int   wire_chain_index(int id);       /* 1-based position in its chain, 0 if unwired */
int   wire_selection(bool click_order);   /* wires selected images (and, separately, videos) in order; returns #wires */
void  unwire_selection(void);
int   wired_order(int *ids, int n);   /* reorder ids following wires (chains by head position); returns n */
bool  selection_has_wires(void);
void  wires_set(const Wire *w, int n);
void  select_chain(int id);

/* ------------------------------------------------------------------ canvas */
typedef struct {
    float ox, oy, zoom;     /* screen = flow*zoom + o (relative to canvas rect) */
    Rectangle rect;         /* canvas area on screen */
    bool  fit_pending;
} View;
extern View view;

void   canvas_update_and_draw(void);
void   canvas_fit(void);
Vector2 canvas_center_flow(void);
Vector2 screen_to_flow(Vector2 s);
int    selected_count(void);
void   select_only(int id);
void   select_all(bool on);
void   select_add(int id);
Vector2 output_anchor(const int *ids, int n);
Rectangle node_screen_rect(const Node *n);
int    sorted_selection(int *ids, int max, int kind_filter /* -1 any */);
void   delete_selected(void);

/* ------------------------------------------------------------------ process */
typedef void (*ProcLineFn)(void *ctx, const char *chunk, size_t n, bool is_stderr);  /* chunk == nullptr: idle tick */
int  proc_run(char *const argv[], const char *cwd, ProcLineFn fn, void *ctx, pid_t *pid_out);
int  proc_capture(char *const argv[], char *out, size_t cap);       /* stdout+stderr */
int  proc_capture_stdout(char *const argv[], unsigned char *out, size_t cap, size_t *got);
bool path_has_exe(const char *bin);   /* in-process PATH scan (stat + access); never runs `which` */
static inline bool which(const char *bin) { return path_has_exe(bin); }   /* old name, kept so branches merging in still build */
pid_t spawn_piped(char *const argv[], const char *cwd, int *out_fd, bool merge_stderr);
int  wait_exit(pid_t pid);
void spawn_detached(char *const argv[]);
void desktop_open(const char *path);
#ifndef FFS_BUILTIN_FFMPEG
#define FFS_BUILTIN_FFMPEG 0
#endif
#if FFS_BUILTIN_FFMPEG
int  ffs_ffmpeg_main(int argc, char **argv);   /* fftools' main, renamed (libffmpegcli.a) */
#endif
extern _Atomic int proc_spawns_external;       /* processes that are NOT this binary itself */   /* xdg-open if present, else copy the path to the clipboard */

/* ------------------------------------------------------------------ jobs */
typedef struct {
    char   path[PATH_MAX];
    MediaKind kind;
    int    w, h;
    double duration, fps;
    bool   has_audio;
    char   vcodec[32], acodec[32];
    float  x;
    int    node_id;
} JobInput;

typedef enum { JS_QUEUED, JS_RUNNING, JS_PAUSED, JS_DONE, JS_FAILED, JS_CANCELLED } JobState;

typedef enum {
    JOB_COMMAND, JOB_UPSCALE, JOB_MAKE_VIDEO, JOB_EXTRACT, JOB_INTERPOLATE,
    JOB_JOIN, JOB_BOOMERANG, JOB_FADE, JOB_LAST_FRAME, JOB_ASPECT, JOB_IMG2C,
    JOB_VECTORIZE, JOB_HEALTH, JOB_IMAGINE, JOB_CONVERT,
    JOB_EXTRACT_AUDIO, JOB_AUDIO_CUT, JOB_VOLUME, JOB_ADD_AUDIO, JOB_EDIT
} JobKind;

/* Grok Imagine (xAI image & video API) request — imagine.c */
constexpr int GEN_MAX_REFS = 14;
typedef enum { GEN_IMAGE, GEN_VIDEO, GEN_VIDEO_EDIT, GEN_VIDEO_EXTEND } GenMode;
typedef struct GenReq {
    GenMode mode;
    char  model[48];
    char  prompt[4096];
    char  aspect[8];          /* "" = not sent (model default / follows the input image) */
    char  resolution[8];      /* images 1k/2k, videos 480p/720p/1080p; "" = default */
    char  quality[8];         /* image 2.0: low / medium; "" = auto */
    int   n;                  /* images per request (1-10) / video takes (separate requests) */
    int   duration;           /* video seconds (1-15), extension 2-10 */
    bool  audio;              /* false → generate_audio: false */
    int   nrefs; char refs[GEN_MAX_REFS][PATH_MAX];   /* image edit sources / video reference_images */
    char  first[PATH_MAX], last[PATH_MAX];            /* pinned first / last frame */
    int   nkf; char kf[4][PATH_MAX]; double kf_t[4];  /* mid-video keyframes (video 1.5) */
    int   nvoices; char voices[3][24];                /* reference_audios voice_id (video 1.5) */
    char  video[PATH_MAX];                            /* source clip for edit / extend */
} GenReq;

typedef struct {
    /* upscale */
    char  up_model[48]; int up_scale; bool up_tta; int up_tile; bool up_fallback;
    int   up_engine;   /* 0 Real-ESRGAN (falls back), 1 ffmpeg lanczos, 2 ffmpeg DNN (if available) */
    int   up_gpu;      /* realesrgan -g: -1 auto, 0, 1 */
    int   up_watchdog; /* seconds without progress before realesrgan is killed (0 = off) */
    int   up_times;    /* 15, 20, 40, 60 = 1.5×/2×/4×/6×; 0 = use up_scale (legacy 2/3/4) */
    bool  up_down;     /* true = downscale */
    /* make video */
    bool  mv_slideshow; double mv_fps; double mv_seconds; int mv_crf; char mv_preset[16];
    int   mv_fit;      /* 0 first image size, 1 largest, 2 1280 wide */
    bool  mv_interp; int mv_interp_fps; int mv_interp_profile; char mv_folder[PATH_MAX];
    int   mv_order;    /* 0 canvas left->right, 1 file name (natural), 2 wired sequence (inputs already ordered) */
    /* extract */
    int   ex_mode; double ex_fps; int ex_format; bool ex_canvas;
    /* interpolate */
    int   in_fps; int in_profile; char in_mi_mode[8]; char in_mc_mode[8]; char in_me_mode[8];
    char  in_me[8]; int in_mb_size; int in_search; bool in_vsbmc; bool in_scd; double in_scd_thr;
    int   in_crf; char in_preset[16]; bool in_copy_audio; bool in_overwrite;
    int   in_engine;   /* 0 ffmpeg minterpolate, 1 RIFE (rife-ncnn-vulkan) */
    char  in_rife_model[48];
    /* join */
    int   jn_order; /* 0 canvas left->right, 1 file name, 2 wired (inputs already ordered) */ int jn_mode; int jn_res; int jn_fps_mode; int jn_crf; char jn_preset[16];
    int   jn_abitrate; bool jn_quiet; char jn_name[128];
    int   jn_loop;     /* play the whole ordered sequence this many times (1 = once) */
    /* audio nodes: cut (seconds), volume (dB), add audio to a video (replace / mix) */
    double au_start, au_end, au_db; bool au_mix;
    /* trimmer edits (JOB_EDIT, audio or video): 0 trim (keep a..b), 1 cut (remove a..b), 2 paste the clip at `at`;
     * the result replaces node ed_node's file in place (a new file, the old one is left alone) */
    int   ed_op, ed_node; double ed_a, ed_b, ed_at; char ed_clip[PATH_MAX]; double ed_clip_a, ed_clip_b; bool ed_clip_audio;
    /* fade in/out, and xfade between clips when joining */
    double fd_dur; bool fd_in, fd_out, fd_audio;
    char  xf_name[32]; /* xfade transition (empty = hard cut) */
    /* aspect */
    int   as_w, as_h;
    int   as_pw, as_ph;      /* exact crop size in pixels (Aspect popover); 0 until set */
    bool  as_pixels;         /* true: crop to as_pw×as_ph (clamped), false: centre-crop to as_w:as_h */
    /* vectorize */
    double vc_threshold;
    /* convert (images, in-process through libav*): see convert.c */
    int   cv_fmt;          /* index into the convert format table */
    int   cv_quality;      /* 1-100 for lossy formats */
    bool  cv_lossless, cv_keep_alpha, cv_strip;
    unsigned cv_bg;        /* 0xRRGGBB: what transparent pixels become when the output has no alpha */
    int   cv_resize;       /* 0 original, 1 percent, 2 fit inside cv_resize_px (only shrinks) */
    int   cv_resize_pct, cv_resize_px;
    int   cv_effort;       /* 0 fast, 1 default, 2 best (WebP / AVIF / JPEG XL / PNG) */
    int   cv_tiff;         /* 0 LZW, 1 Deflate, 2 PackBits, 3 none */
    int   cv_exr;          /* 0 ZIP16, 1 ZIP1, 2 RLE, 3 none */
    bool  cv_exr_half, cv_rle;
    int   cv_dither;       /* GIF: 0 sierra2_4a, 1 bayer, 2 none */
    int   cv_ico;          /* ICO: fit inside this many px (16-256) */
} JobOptions;

typedef struct Job {
    int      id;
    JobKind  kind;
    char     label[48];
    char     command[2048];
    char   **argv;            /* JOB_COMMAND: tokenized + substituted */
    long     started;
    JobInput *inputs;
    int      n_inputs, cap_inputs;
    JobOptions opt;
    /* runtime (worker) */
    double   cur_duration;
    volatile float progress;   /* <0 indeterminate */
    volatile int  cancel;
    volatile pid_t pid;
    char     tail[8192]; size_t tail_len;
    bool     wrote_any;
    /* monitoring (jobs panel, pause, watchdog) */
    char     last_cmd[1024];       /* last command line executed */
    char     ltail[4096]; size_t ltail_len;   /* plain-text log tail of this job */
    volatile int paused; bool stop_sent;
    int      errors;               /* error lines (red) written while it ran */
    int      outputs;
    double   t_start, t_end, last_activity;
    int      watchdog;             /* jexec: kill after N s without output/progress (0 = off) */
    volatile int timed_out;
    int      vk_errors;            /* Vulkan failures seen in the current command's output (GPU reset, OOM) */
    char     count_dir[PATH_MAX];  /* progress = files in count_dir / count_total */
    int      count_total, count_seen;
    float    plo, phi;             /* progress range of the current step (0..100) */
    char     out_dir[PATH_MAX];    /* project folder when it was queued: its outputs go there even after a project switch */
    GenReq  *gen;                  /* JOB_IMAGINE: the request (freed with the job) */
    struct Job *next;
} Job;

typedef struct {
    int id; JobKind kind; JobState state; char label[48]; float progress;
    char cmd[1024]; char tail[4096]; double t_start, t_end; int outputs, n_inputs;
} JobView;

extern const char *PROFILE_NAMES[5];
void   jobs_init(void);
void   jobs_shutdown(void);
Job   *job_new(JobKind kind, const char *label);
void   job_add_input_node(Job *j, const Node *n);
void   job_submit(Job *j);
void   jobs_poll(void);
bool   jobs_running(void);
int    jobs_queued(void);
void   jobs_cancel_all(void);
const Job *jobs_current(void);
bool   jobs_snapshot(char *label, size_t cap, float *progress, JobKind *kind);  /* thread-safe copy of the running job */
int    jobs_list(JobView *out, int max);     /* running, queued, then finished (newest first) */
void   jobs_cancel(int id);                  /* stop one job (running) or drop it (queued) */
void   jobs_pause(int id, bool pause);       /* SIGSTOP / SIGCONT the running job's process group */
void   jobs_clear_history(void);
int    jobs_history_count(void);
void   jobs_panel_draw(void);                /* jobsui.c: compact indicator + details panel (top-right) */
float  jobs_indicator_left(void);            /* x of the jobs pill (last frame), screen width if hidden */
float  jobs_indicator_bottom(void);          /* y below the indicator, for cards stacked under it */
double now_s(void);                          /* monotonic seconds (thread-safe) */

/* worker-side helpers (presets.c uses these) */
void   jlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   jwrite(const char *s, size_t n);
int    jexec(Job *j, char *const argv[]);
void   job_output(Job *j, const char *path);
void   job_set_progress(Job *j, float p);
void   presets_run(Job *j);
void   job_options_default(JobOptions *o);
void   aspect_crop_wh(int W, int H, int pw, int ph, bool video, int *cw, int *ch);
double resize_factor(const JobOptions *o);   /* 1.5, 2, 4, 6 or the reciprocal when down */
void   resize_out_size(int W, int H, const JobOptions *o, bool video, int *ow, int *oh);
int    esr_scale_for(const JobOptions *o);   /* native Real-ESRGAN -s at or above the target, else 4 */
void   interp_profile_apply(JobOptions *o, int profile);
bool   job_interp_filter(const JobOptions *o, int fps, char *out, size_t cap,
                         int profile, bool use_custom);

/* ------------------------------------------------------------------ terminal */
/* terminal.c (FFS_TERMINAL=1) or status.c (FFS_TERMINAL=0) provide init/feed/writeln/clear */
void   terminal_init(void);
void   terminal_feed(const char *s, size_t n);   /* main thread */
void   terminal_writeln(const char *s);
void   terminal_draw(Rectangle r);
void   terminal_clear(void);
void   terminal_toggle_reference(int index);
void   terminal_insert_reference(int index);
bool   terminal_has_reference(int index);
const char *terminal_command(void);
void   terminal_focus(void);
#if !FFS_TERMINAL
void   status_draw(void);                        /* status.c: top-right job card */
void   status_job_done(const Job *j, int outputs);
#endif
int    input_entries(int *ids, int max);         /* {{n}} mapping */
int    reference_index(int node_id);

/* ------------------------------------------------------------------ app / menus */
typedef enum {
    POP_NONE, POP_EXTRACT, POP_MAKE_VIDEO, POP_INTERPOLATE, POP_JOIN, POP_UPSCALE,
    POP_FADE, POP_ASPECT, POP_VECTORIZE, POP_CONVERT, POP_VOLUME, POP_ADD_AUDIO
} PopKind;

constexpr int RECENT_MAX = 16;

typedef struct {
    bool   dark;
    bool   terminal_open;
    float  ui_scale;          /* interface zoom: 0.75–2.0, default 1.0, persisted as ui_scale */
    int    nav_mode;          /* 0 auto, 1 mouse (wheel zooms), 2 trackpoint/touchpad (wheel pans) */
    bool   settings_open;
    bool   show_minimap;
    bool   loop_videos;       /* default for the per-video Loop toggle */
    /* context menus */
    int    ctx;               /* 0 none 1 canvas 2 selection */
    Vector2 ctx_pos;
    /* popover */
    PopKind pop; Rectangle pop_anchor; bool pop_up; double pop_opened;
    /* bottom toolbar autohide */
    double toolbar_activity; bool toolbar_hover;
    char   notice[512]; double notice_time; bool notice_error;
    bool   browser_open; int browser_mode; /* 0 load media, 1 img2vid folder, 2 open / adopt a project folder, 4 export a copy */
    bool   have_realesrgan, have_potrace, have_ffmpeg, have_rife, have_dnn, have_curl;
    bool   esr_models_local;   /* Real-ESRGAN models on disk (else downloaded on first use) */
    bool   gen_open;                    /* Generate (Grok Imagine) panel, right of the canvas */
    char   rife_models[16][48]; int n_rife_models;
    char   rife_dir[PATH_MAX];
    bool   shelf_open, jobs_open, project_menu_open;
    bool   gallery_open; int gallery_cols;   /* full-window media gallery; columns 0 = auto */
    char   project_path[PATH_MAX];      /* current project's .ffsproj: <folder>/<folder name>.ffsproj */
    char   project_dir[PATH_MAX];       /* current project folder (outputs, shelf.txt, jobs.log); "" = none yet */
    bool   start_open;                  /* start screen: create / open / projects */
    bool   start_compact;               /* start screen project list: compact names instead of cards */
    char   recent[RECENT_MAX][PATH_MAX]; int nrecent;   /* recent projects' .ffsproj, newest first */
    int    sel_counter;
    char   ffmpeg_version[160];
    JobOptions opt;           /* persistent per-session preset options */
    bool   quit;
} App;
extern App app;

void   app_notice(bool error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void   settings_load(void);
void   settings_save(void);
bool   project_save(const char *path);          /* .ffsproj text: nodes, per-item settings, wires, view */
bool   project_load(const char *path, bool replace);
void   project_open(const char *path);          /* open the project folder that holds this .ffsproj */
void   project_close(void);                     /* Empty canvas: no project (imports are added from where they are) */
void   project_save_current(void);              /* Ctrl+S: save the current project's .ffsproj */
bool   project_create(const char *dir);         /* folder + <name>.ffsproj at dir, switches to it (opens it if already a project) */
bool   project_create_named(const char *name);  /* Create project: <config_dir>/<name>/, refuses clashes and reserved names */
bool   project_adopt_file(const char *src, char *out, size_t cap);   /* imports: copy into the project folder (out = the copy) */
void   project_add_legacy_recents(const char *old_workspace);
void   project_forget(const char *dir);             /* remove a project from the recent list (files untouched) */
bool   project_delete_folder(const char *dir);      /* rm -r of a project folder: only inside it, never follows symlinks */
void   project_delete_prompt(const char *dir);      /* confirmation: Cancel / Delete folder */
void   project_delete_dialog_draw(void);
bool   project_delete_dialog_open(void);
void   project_create_prompt(void);                /* name dialog for a new project in the config dir */
void   project_create_dialog_draw(void);
bool   project_create_dialog_open(void);
int    media_import(const char *src, float x, float y, bool *copied);   /* copy into the project, then add (sync; tests) */   /* settings.ini had workspace=: its projects go to the recents */
void   media_import_queue(char **paths, int n, float x, float y); /* Load media / drop / argv: copy in a background job, then add */
void   import_poll(void);
void   import_draw(void);
bool   import_busy(void);
void   import_shutdown(void);
void   load_media_open(void);                  /* Ctrl+O: in-app file browser to load image/video files */
bool   project_switch(const char *dir);         /* autosaves the current one, opens <dir>/<name>.ffsproj */
bool   project_rename(const char *name);        /* renames the folder and its .ffsproj, keeps likes/tags */
void   project_export(const char *path);        /* writes a copy of the canvas, stays in the project */
void   project_autosave(void);
const char *project_name(void);                 /* "" when none */
bool   project_file_in(const char *dir, char *out, size_t cap);   /* the .ffsproj that makes dir a project */
typedef struct { char dir[PATH_MAX]; char name[128]; char file[PATH_MAX]; time_t mtime; int items; char thumb[PATH_MAX]; } ProjectInfo;
int    project_list(ProjectInfo *out, int cap);  /* recents that still exist, then other projects in the config dir */
void   start_draw(void);                        /* start screen (full window) */
void   start_show(bool on);
void   start_rescan(void);
void   start_on_thumb(int id, Image img, bool ok);
void   recent_add(const char *path);
void   window_title_update(void);
void   project_menu_draw(void);
void   project_hud_button(void);
void   recent_load(void);
const char *config_dir(void);
void   canvas_focus(int id);                    /* animate the view to centre a node */
/* media shelf (shelf.c): generated outputs, newest first */
#define SHELF_W  (ui_px(168))
void   shelf_scan(void);
void   shelf_project_changed(void);     /* reload <project>/shelf.txt and rescan */
void   shelf_add_for(const char *path, const char *project_dir);   /* register a generated output in its project's shelf */
void   shelf_add(const char *path);
void   shelf_on_thumb(int shelf_id, bool strip, Image img, bool ok);
void   shelf_draw(void);              /* docked panel / its HUD button (from hud_draw) */
void   shelf_gallery_draw(void);      /* full-window gallery, drawn over everything */
void   shelf_gallery_set(bool on);
void   shelf_gallery_toggle(void);    /* G */
void   shelf_set_docked(bool on);
bool   shelf_dragging(void);
int    shelf_count(void);
bool   shelf_liked(const char *path);
void   shelf_set_liked(const char *path, bool on);
bool   shelf_has_tag(const char *path, const char *tag);
void   shelf_tag(const char *path, const char *tag, bool on);   /* add / remove; persisted in <config>/shelf.txt */
void   hud_overlay_draw(void);        /* notice + jobs pill over the gallery */
const char *outputs_dir(void);
void   ensure_dir(const char *path);

void   hud_draw(void);              /* settings btn, show-terminal btn, bottom toolbar, notice */
void   menus_draw(void);            /* context menus + popovers + settings menu */
void   popover_open(PopKind k, Rectangle anchor, bool up);
void   node_toolbar_draw(void);
void   empty_canvas_draw(void);
void   browser_open(int mode);
void   browser_set_name(const char *s);   /* prefill the name field (modes 4) */
void   browser_draw(void);
void   browser_on_thumb(int id, Image img, bool ok);
void   run_preset_simple(JobKind kind);
int    selftest_run(const char *dir);           /* --selftest DIR */          /* boomerang, last frame, img2c ... */

/* popover form helpers (menus.c), shared with the Generate panel */
typedef struct { float x, y, w; bool draw; } Form;
void   f_label(Form *f, const char *s);
void   f_note(Form *f, const char *s, Color c);
void   f_divider(Form *f);
bool   f_input(Form *f, TextField *tf, const char *suffix, float width, const char *tip);
int    f_chips_ex(Form *f, const char *const *labels, int n, int selected, const char *const *tips, unsigned disabled_mask);
bool   f_check(Form *f, const char *label, bool *v, const char *tip);
bool   f_primary(Form *f, const char *label, bool disabled, const char *tip);

/* Grok Imagine (imagine.c) */
#define GEN_W  (ui_px(360))               /* Generate panel width */
typedef struct {
    const char *id, *label, *tip;
    int  max_refs, ref_max_dur;          /* image: edit sources; video: reference_images and their max duration */
    bool last_frame, keyframes, voices, p1080, wide, quality;
} GenModel;
extern const GenModel GEN_IMAGE_MODELS[2], GEN_VIDEO_MODELS[3];
const GenModel *gen_model(const char *id);
int    imagine_key(char *out, size_t cap);          /* 0 none, 1 env XAI_API_KEY, 2 <config>/xai_key */
bool   imagine_key_save(const char *key);           /* writes <config>/xai_key with mode 600 */
bool   imagine_key_remove(void);
size_t b64_encode(const unsigned char *in, size_t n, char *out);   /* out: 4*ceil(n/3)+1 bytes */
unsigned char *b64_decode(const char *in, size_t n, size_t *out_n);  /* malloc'd; nullptr on bad input */
char  *json_get(const char *js, const char *path);  /* "data.0.b64_json" → malloc'd string / number / raw object */
const char *gen_endpoint(const GenReq *g);           /* "images/generations", "videos/edits", ... */
bool   gen_validate(const GenReq *g, char *why, size_t cap);
bool   gen_write_body(const GenReq *g, const char *path, char *err, size_t cap);   /* request JSON (images inlined as data URIs) */
int    gen_submit(const GenReq *g);                  /* queue a JOB_IMAGINE; job id or -1 */
void   imagine_run(Job *j);                          /* worker */

/* In-process decoding (av.c): probe, thumbnails, strips, player frames — no ffmpeg/ffprobe process */
typedef struct {
    int w, h; double fps, duration; bool has_audio, alpha, still;
    int rate_num, rate_den;   /* r_frame_rate, exact (e.g. 30000/1001) */
    char vcodec[32], acodec[32], error[160];
} AvInfo;
typedef struct AvDec AvDec;
extern _Atomic int proc_spawns;   /* proc.c: count of started processes */
bool   av_probe(const char *path, AvInfo *o);
AvDec *av_dec_open(const char *path, int tw, int th, int threads, char *err, size_t cap);
void   av_dec_close(AvDec *d);
bool   av_dec_read(AvDec *d, unsigned char *rgba, int stride, double *t);       /* next frame */
bool   av_dec_seek(AvDec *d, double t);                                          /* keyframe before t */
bool   av_dec_read_at(AvDec *d, double t, unsigned char *rgba, int stride, double *got_t);   /* exact frame at t */
double av_dec_fps(const AvDec *d);
bool   av_thumbnail(const char *path, int tw, int th, Image *out, char *err, size_t cap);
bool   av_strip(const char *path, double duration, int n, int fw, int fh, Image *out);
bool   av_has_filter(const char *name);
bool   av_decode_pcm(const char *path, int rate, short **out, long *frames, char *err, size_t cap);   /* s16 stereo */
bool   av_waveform(const char *path, int w, int h, Image *out, AvInfo *info, char *err, size_t cap);   /* audio nodes: peak waveform */
int    av_extract_unique(const char *in, const char *pattern, bool jpg, volatile int *cancel,
                         void (*progress)(void *, double), void *ud, char *err, size_t cap);   /* mpdecimate rule; count or -1 */
bool   vectorize_image(const char *in, const char *out, double threshold, int *paths, char *msg, size_t cap);   /* vectorize.c, own tracer */
const char *av_build_kind(void);

/* http.c: HTTP(S) for Grok Imagine (built-in libcurl, or the curl program as a fallback) */
#ifndef FFS_NCNN
#define FFS_NCNN 0
#endif
#if FFS_NCNN
int  ffs_realesrgan_main(int argc, char **argv);                       /* src/ai/esrgan_main.cpp */
bool ffs_esr_models_dir(const char *name, char *out, size_t cap);      /* folder holding <name>.param/.bin */
int  ffs_rife_main(int argc, char **argv);                             /* src/ai/rife_main.cpp */
int  ffs_rife_models(char *dir, size_t cap, char (*names)[48], int max);   /* root holding rife* model folders */
bool ffs_rife_model_dir(const char *name, char *out, size_t cap);          /* where model <name> is, if anywhere */
#endif
#ifndef FFS_LIBCURL
#define FFS_LIBCURL 0
#endif
typedef struct {
    const char *url;
    const char *bearer;      /* API key for "Authorization: Bearer", or nullptr */
    const char *body_file;   /* POST this JSON file; nullptr = GET */
    const char *out_file;    /* response body (written to .part, renamed when complete) */
    const char *tmp_dir;     /* caller's private 0700 folder (curl-program fallback only) */
    long timeout;            /* seconds */
    bool follow, quiet;      /* follow redirects; quiet = not shown in the job log */
    bool progress;           /* set the job's progress (plo..phi) from the download (libcurl backend) */
} HttpReq;
int http_fetch(Job *j, const HttpReq *r, char *err, size_t cap);   /* HTTP status, -130 cancelled, -1 failure (err) */

/* models.c: AI models downloaded on first use (pinned URLs, SHA-256 checked) into models_cache_dir() */
typedef struct { const char *name; long long size; const char *sha256; } ModelFile;
const char *models_cache_dir(void);                 /* $XDG_CACHE_HOME/ffmpeg-studio/models or ~/.cache/… */
bool models_download_allowed(void);                 /* false with FFS_NO_MODEL_DOWNLOAD=1 */
int  models_fetch_esr(Job *j, char *err, size_t cap);                     /* 0 ok, -130 cancelled, -1 err */
int  models_fetch_rife(Job *j, const char *name, char *err, size_t cap);  /* one model folder (rife-v4.6 …) */
int  models_rife_catalog(char (*names)[48], int max);
bool models_rife_known(const char *name);
long long models_esr_download_size(void);
int  models_unzip(const char *zip, const char *prefix, const ModelFile *t, int nt, const char *dir, char *err, size_t cap);
void sha256_hex(const void *data, size_t n, char out[65]);
bool sha256_file(const char *path, char out[65]);
const char *http_backend(void);

/* Convert — images to any format the linked libav* (or our own writers) can encode, no subprocess (convert.c) */
enum { CF_ALPHA = 1, CF_QUALITY = 2, CF_LOSSLESS = 4, CF_EFFORT = 8, CF_PNG = 16, CF_TIFF = 32, CF_EXR = 64, CF_RLE = 128,
       CF_GIF = 256, CF_ICO = 512, CF_FLOAT = 1024, CF_GRAY = 2048, CF_MONO = 4096, CF_DEEP = 8192, CF_OWN = 16384 };
typedef struct {
    const char *id, *label, *ext, *muxer;   /* muxer nullptr = image2 (one file) */
    const char *enc[3];                     /* libav encoders to try, in order */
    unsigned flags;
    int group;                              /* 0 common, 1 more */
    const char *tip;
} ConvFormat;
int    conv_count(void);
const ConvFormat *conv_format(int i);
int    conv_find(const char *id);                     /* index or -1 */
bool   conv_ready(void);                              /* detection finished */
bool   conv_available(int i);
const char *conv_why(int i);                          /* why a format is unavailable */
const char *conv_encoder(int i);                      /* encoder that passed the test ("" = own writer) */
bool   conv_lossless_ok(int i);                       /* the chosen encoder can do lossless */
void   conv_detect(void);                             /* worker: list encoders + test-encode each format in memory */
bool   conv_image(const char *in, const char *out, int fmt, const JobOptions *o, char *msg, size_t cap);
void   convert_run(Job *j);                           /* worker */
const char *conv_libav_version(void);
bool   conv_probe(const char *path, int *w, int *h, bool *alpha, int px, int py, unsigned char rgba[4], char *pixfmt, size_t cap);
void   gen_panel_draw(void);
void   gen_toggle(void);
bool   gen_drop(Vector2 at, const char *path);       /* a shelf item dropped on the panel */
void   gen_use_selection(void);                      /* selected canvas media → references / source */
void   gen_on_thumb(int id, Image img, bool ok);
void   key_dialog_open(void);
void   key_dialog_draw(void);
bool   key_dialog_is_open(void);

/* tray.c: XEMBED system tray for dwmblocks; also _NET_WM_ICON on the main window */
void tray_init(void);
void tray_poll(void);
void tray_shutdown(void);
bool tray_active(void);
void tray_wait(double seconds);
void tray_apply_window_icon(const Image *img);   /* RGBA8, after InitWindow; no-op without X11 */

/* util */
void   str_copy(char *dst, size_t cap, const char *src);
const char *path_base(const char *p);
void   path_stem(const char *p, char *out, size_t cap);
void   dir_of(const char *path, char *out, size_t cap);   /* parent folder ("/" for top level) */
const char *path_ext(const char *p);
void   fmt_duration(double s, char *out, size_t cap);
void   fmt_fps(double fps, char *out, size_t cap);
int    natural_cmp(const char *a, const char *b);
bool   file_exists(const char *p);
long long file_size(const char *p);
void   short_id(char out[9]);
void   unique_path(char *path, size_t cap);      /* append _2, _3... if exists */
