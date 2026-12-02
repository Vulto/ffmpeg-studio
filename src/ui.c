/* Immediate-mode UI core: layered hit testing, text fields, web-styled widgets. */
#include "app.h"

#include <math.h>
#include <string.h>

Ui ui;

/* Fast taps (trackpoint/touchpad tap-to-click, quick key presses) can deliver press+release
 * inside one PollInputEvents(); raylib then never reports IsMouseButtonPressed/IsKeyPressed.
 * Chain GLFW's callbacks to latch those presses for exactly one frame. */
typedef struct GLFWwindow GLFWwindow;
typedef void (*GLFWmousebuttonfun)(GLFWwindow *, int, int, int);
typedef void (*GLFWkeyfun)(GLFWwindow *, int, int, int, int);
extern GLFWmousebuttonfun glfwSetMouseButtonCallback(GLFWwindow *, GLFWmousebuttonfun);
extern GLFWkeyfun glfwSetKeyCallback(GLFWwindow *, GLFWkeyfun);
static GLFWmousebuttonfun prev_mouse_cb;
static GLFWkeyfun prev_key_cb;
static bool hooked;
static bool latch_btn[3], frame_btn[3], latch_rel[3], frame_rel[3];
static bool latch_key[512], frame_key[512];

static void mouse_cb(GLFWwindow *w, int button, int action, int mods)
{
    if (button >= 0 && button < 3) { if (action == 1) latch_btn[button] = true; else latch_rel[button] = true; }
    if (prev_mouse_cb) prev_mouse_cb(w, button, action, mods);
}

static void key_cb(GLFWwindow *w, int key, int scancode, int action, int mods)
{
    if (key >= 0 && key < 512 && action == 1) latch_key[key] = true;
    if (prev_key_cb) prev_key_cb(w, key, scancode, action, mods);
}

bool key_pressed(int key)
{
    return IsKeyPressed(key) || (key >= 0 && key < 512 && frame_key[key]);
}

typedef struct { Rectangle r; int layer; } Region;
static Region regs[2][256];
static int nregs[2];
static int cur_set;
static bool pending_unfocus;
static bool history_up, history_down;

void ui_begin(void)
{
    if (!hooked) {
        hooked = true;
        GLFWwindow *w = GetWindowHandle();
        if (w) {
            prev_mouse_cb = glfwSetMouseButtonCallback(w, mouse_cb);
            prev_key_cb = glfwSetKeyCallback(w, key_cb);
        }
    }
    /* raylib already polled events for this frame inside EndDrawing() */
    for (int i = 0; i < 3; i++) { frame_btn[i] = latch_btn[i]; frame_rel[i] = latch_rel[i]; latch_btn[i] = latch_rel[i] = false; }
    memcpy(frame_key, latch_key, sizeof frame_key); memset(latch_key, 0, sizeof latch_key);
    ui.now = GetTime();
    ui.mouse = GetMousePosition();
    ui.lpress = IsMouseButtonPressed(MOUSE_BUTTON_LEFT) || frame_btn[0];
    ui.lrel = IsMouseButtonReleased(MOUSE_BUTTON_LEFT) || (frame_rel[0] && !IsMouseButtonDown(MOUSE_BUTTON_LEFT));
    ui.ldown = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
    ui.rpress = IsMouseButtonPressed(MOUSE_BUTTON_RIGHT) || frame_btn[1];
    ui.mpress = IsMouseButtonPressed(MOUSE_BUTTON_MIDDLE) || frame_btn[2];
    ui.mdown = IsMouseButtonDown(MOUSE_BUTTON_MIDDLE);
    ui.mrel = IsMouseButtonReleased(MOUSE_BUTTON_MIDDLE) || (frame_rel[2] && !ui.mdown);
    Vector2 w = GetMouseWheelMoveV();
    ui.wheel = w.y; ui.wheel_x = w.x;
    if (ui.lpress || ui.rpress) ui.press_pos = ui.mouse;

    /* hover layer from regions registered last frame */
    int prev = cur_set;
    ui.hover_layer = L_CANVAS;
    for (int i = 0; i < nregs[prev]; i++)
        if (CheckCollisionPointRec(ui.mouse, regs[prev][i].r) && regs[prev][i].layer > ui.hover_layer)
            ui.hover_layer = regs[prev][i].layer;
    cur_set ^= 1;
    nregs[cur_set] = 0;
    ui.cur_layer = L_CANVAS;
    ui.cursor_shape = MOUSE_CURSOR_DEFAULT;
    ui.tip = nullptr;
    ui.busy = false;
    pending_unfocus = ui.lpress;
    history_up = history_down = false;
}

void ui_end(void)
{
    if (pending_unfocus) ui.focus = nullptr;
    /* tooltip (browser-native title=) */
    if (ui.tip) {
        if (ui.tip_last.x != ui.tip_rect.x || ui.tip_last.y != ui.tip_rect.y || ui.tip_last.width != ui.tip_rect.width) {
            ui.tip_last = ui.tip_rect;
            ui.tip_since = ui.now;
        }
        if (ui.now - ui.tip_since > 0.55 && !ui.ldown) {
            /* single line when it fits, else wrapped to ~300 px (logical) */
            float MAXW = ui_f(300), LH = ui_f(17);
            float tw = text_w(F_REG, 12, ui.tip);
            bool multi = tw > MAXW || strchr(ui.tip, '\n');
            float w = (multi ? MAXW : tw) + ui_f(16);
            float h = multi ? text_wrap(F_REG, 12, ui.tip, 0, 0, MAXW, LH, T.fg_primary, false) + ui_f(12) : ui_f(24);
            float x = ui.mouse.x + ui_f(10), y = ui.mouse.y + ui_f(18);
            if (x + w > GetScreenWidth() - 4) x = GetScreenWidth() - 4 - w;
            if (x < 4) x = 4;
            if (y + h > GetScreenHeight() - 4) y = ui.mouse.y - ui_f(12) - h;
            Rectangle r = { x, y, w, h };
            shadow_lg(r, ui_f(6));
            rrect_border(r, ui_f(6), T.border_l1, T.surface_l2);
            if (multi) text_wrap(F_REG, 12, ui.tip, x + ui_f(8), y + ui_f(6), MAXW, LH, T.fg_primary, true);
            else text_line(F_REG, 12, ui.tip, x + ui_f(8), y, ui_f(24), T.fg_primary);
        } else ui.busy = true;
    } else {
        ui.tip_last = (Rectangle){ -1, -1, -1, -1 };
    }
    SetMouseCursor(ui.cursor_shape);
}

void ui_region(Rectangle r, int layer)
{
    if (nregs[cur_set] < 256) regs[cur_set][nregs[cur_set]++] = (Region){ r, layer };
}

bool ui_hot(Rectangle r)
{
    return ui.hover_layer == ui.cur_layer && CheckCollisionPointRec(ui.mouse, r);
}

bool ui_pressed(Rectangle r) { return ui.lpress && ui_hot(r); }

bool ui_clicked(Rectangle r)
{
    return ui.lrel && ui_hot(r) && CheckCollisionPointRec(ui.press_pos, r);
}

void ui_tooltip(Rectangle r, const char *tip)
{
    if (tip && ui_hot(r)) { ui.tip = tip; ui.tip_rect = r; }
}

/* ------------------------------------------------------------------ text field */
static int utf8_prev(const char *s, int i) { if (i <= 0) return 0; i--; while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--; return i; }
static int utf8_next(const char *s, int i) { int n = (int)strlen(s); if (i >= n) return n; i++; while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++; return i; }

void tf_set(TextField *tf, const char *s)
{
    str_copy(tf->buf, sizeof tf->buf, s);
    tf->cursor = tf->anchor = (int)strlen(tf->buf);
}

static void tf_delete_sel(TextField *tf)
{
    int a = tf->anchor < tf->cursor ? tf->anchor : tf->cursor;
    int b = tf->anchor < tf->cursor ? tf->cursor : tf->anchor;
    if (a == b) return;
    memmove(tf->buf + a, tf->buf + b, strlen(tf->buf + b) + 1);
    tf->cursor = tf->anchor = a;
}

static void tf_insert(TextField *tf, const char *s)
{
    tf_delete_sel(tf);
    size_t n = strlen(s), len = strlen(tf->buf);
    if (len + n >= sizeof tf->buf) return;
    memmove(tf->buf + tf->cursor + n, tf->buf + tf->cursor, len - (size_t)tf->cursor + 1);
    memcpy(tf->buf + tf->cursor, s, n);
    tf->cursor += (int)n; tf->anchor = tf->cursor;
}

static bool key_rep(int k) { return key_pressed(k) || IsKeyPressedRepeat(k); }

static int tf_hit(TextField *tf, FontFace face, int px, float x)
{
    char tmp[1024]; int best = 0; float bestd = 1e9f;
    for (int i = 0;; i = utf8_next(tf->buf, i)) {
        memcpy(tmp, tf->buf, (size_t)i); tmp[i] = 0;
        float d = fabsf(text_w(face, px, tmp) - x);
        if (d < bestd) { bestd = d; best = i; }
        if (!tf->buf[i]) break;
    }
    return best;
}

bool ui_key_history(int *dir)
{
    if (history_up) { *dir = -1; return true; }
    if (history_down) { *dir = 1; return true; }
    return false;
}

bool ui_text_field(TextField *tf, Rectangle r, FontFace face, int px, const char *placeholder, bool disabled)
{
    bool submitted = false;
    bool mask = ui.mask_next;   /* secrets (API key): drawn as '*', never copied out */
    ui.mask_next = false;
    char shown[1024];
    bool hot = ui_hot(r);
    if (hot && !disabled) ui.cursor_shape = MOUSE_CURSOR_IBEAM;
    float lh = px + 4.f;
    float tx = r.x, ty = r.y + (r.height - lh) * .5f;

    if (!disabled && ui.lpress && hot) {
        pending_unfocus = false;
        ui.focus = tf;
        tf->cursor = tf->anchor = tf_hit(tf, face, px, ui.mouse.x - tx + tf->scroll);
    } else if (!disabled && ui.ldown && ui.focus == tf && CheckCollisionPointRec(ui.press_pos, r)) {
        tf->cursor = tf_hit(tf, face, px, ui.mouse.x - tx + tf->scroll);
    }
    if (disabled && ui.focus == tf) ui.focus = nullptr;

    bool focused = ui.focus == tf;
    if (focused) {
        bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
        bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
        int ch;
        while ((ch = GetCharPressed()) > 0) {
            int sz = 0;
            const char *u = CodepointToUTF8(ch, &sz);
            char tmp[8] = { 0 }; memcpy(tmp, u, (size_t)sz);
            tf_insert(tf, tmp);
        }
        int len = (int)strlen(tf->buf);
        if (key_rep(KEY_BACKSPACE)) {
            if (tf->anchor != tf->cursor) tf_delete_sel(tf);
            else if (tf->cursor > 0) { tf->anchor = utf8_prev(tf->buf, tf->cursor); int c = tf->cursor; tf->cursor = tf->anchor; tf->anchor = c; tf_delete_sel(tf); }
        }
        if (key_rep(KEY_DELETE)) {
            if (tf->anchor != tf->cursor) tf_delete_sel(tf);
            else if (tf->cursor < len) { tf->anchor = utf8_next(tf->buf, tf->cursor); tf_delete_sel(tf); }
        }
        if (key_rep(KEY_LEFT)) { tf->cursor = ctrl ? 0 : utf8_prev(tf->buf, tf->cursor); if (!shift) tf->anchor = tf->cursor; }
        if (key_rep(KEY_RIGHT)) { tf->cursor = ctrl ? (int)strlen(tf->buf) : utf8_next(tf->buf, tf->cursor); if (!shift) tf->anchor = tf->cursor; }
        if (key_pressed(KEY_HOME)) { tf->cursor = 0; if (!shift) tf->anchor = 0; }
        if (key_pressed(KEY_END)) { tf->cursor = (int)strlen(tf->buf); if (!shift) tf->anchor = tf->cursor; }
        if (ctrl && key_pressed(KEY_A)) { tf->anchor = 0; tf->cursor = (int)strlen(tf->buf); }
        if (ctrl && !mask && (key_pressed(KEY_C) || key_pressed(KEY_X)) && tf->anchor != tf->cursor) {
            int a = tf->anchor < tf->cursor ? tf->anchor : tf->cursor;
            int b = tf->anchor < tf->cursor ? tf->cursor : tf->anchor;
            char tmp[1024]; memcpy(tmp, tf->buf + a, (size_t)(b - a)); tmp[b - a] = 0;
            SetClipboardText(tmp);
            if (key_pressed(KEY_X)) tf_delete_sel(tf);
        }
        if (ctrl && key_pressed(KEY_V)) {
            const char *clip = GetClipboardText();
            if (clip) {
                char tmp[1024]; str_copy(tmp, sizeof tmp, clip);
                for (char *p = tmp; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
                tf_insert(tf, tmp);
            }
        }
        if (key_pressed(KEY_ENTER) || key_pressed(KEY_KP_ENTER)) submitted = true;
        if (key_rep(KEY_UP)) history_up = true;
        if (key_rep(KEY_DOWN)) history_down = true;
        if (key_pressed(KEY_ESCAPE)) ui.focus = nullptr;
    }

    /* keep cursor visible */
    if (mask) { str_copy(shown, sizeof shown, tf->buf); for (char *p = shown; *p; p++) *p = '*'; }
    else str_copy(shown, sizeof shown, tf->buf);
    char pre[1024];
    memcpy(pre, shown, (size_t)tf->cursor); pre[tf->cursor] = 0;
    float cx = text_w(face, px, pre);
    if (cx - tf->scroll > r.width - 2) tf->scroll = cx - r.width + 2;
    if (cx - tf->scroll < 0) tf->scroll = cx;
    if (!focused && text_w(face, px, shown) < r.width) tf->scroll = 0;

    BeginScissorMode((int)r.x, (int)r.y - 2, (int)r.width + 1, (int)r.height + 4);
    Color fg = disabled ? with_alpha(T.fg_primary, .4f) : T.fg_primary;
    if (focused && tf->anchor != tf->cursor) {
        int a = tf->anchor < tf->cursor ? tf->anchor : tf->cursor;
        int b = tf->anchor < tf->cursor ? tf->cursor : tf->anchor;
        char t1[1024], t2[1024];
        memcpy(t1, shown, (size_t)a); t1[a] = 0;
        memcpy(t2, shown, (size_t)b); t2[b] = 0;
        float x1 = text_w(face, px, t1), x2 = text_w(face, px, t2);
        DrawRectangleRec((Rectangle){ tx + x1 - tf->scroll, ty, x2 - x1, lh }, with_alpha(T.accent, .35f));
    }
    if (tf->buf[0]) text_line(face, px, shown, tx - tf->scroll, ty, lh, fg);
    else if (placeholder) text_line(face, px, placeholder, tx, ty, lh, with_alpha(T.fg_secondary, .6f));
    if (focused)   /* steady caret: no blink timer, so an idle window costs no CPU */
        DrawRectangleRec((Rectangle){ roundf(tx + cx - tf->scroll), ty + 1, 1, lh - 2 }, T.fg_primary);
    EndScissorMode();
    return submitted;
}

/* ------------------------------------------------------------------ multi-line text area (prompts) */
/* width of the codepoint at s[i]; ASCII widths cached per face/size */
static float cp_w(FontFace face, int px, const char *s, int i, int *len)
{
    static float cache[128]; static int cface = -1, cpx = -1;
    if ((int)face != cface || px != cpx) { for (int k = 0; k < 128; k++) cache[k] = -1; cface = (int)face; cpx = px; }
    unsigned char c = (unsigned char)s[i];
    if (c < 128) {
        *len = 1;
        if (c == '\n') return 0;
        if (cache[c] < 0) { char t[2] = { (char)c, 0 }; cache[c] = text_w(face, px, t); }
        return cache[c];
    }
    int n = utf8_next(s, i) - i;
    char t[8] = { 0 }; memcpy(t, s + i, (size_t)(n < 7 ? n : 7));
    *len = n;
    return text_w(face, px, t);
}

constexpr int TA_MAXL = 512;
/* greedy word wrap: starts[k] = byte offset of visual line k */
static int ta_layout(const char *s, FontFace face, int px, float width, int *starts)
{
    int n = 0, len = (int)strlen(s), ls = 0, sp = -1;
    float x = 0;
    starts[n++] = 0;
    for (int i = 0; i < len && n < TA_MAXL;) {
        int cl; float w = cp_w(face, px, s, i, &cl);
        if (s[i] == '\n') { starts[n++] = i + 1; ls = i + 1; sp = -1; x = 0; i += cl; continue; }
        if (x + w > width && i > ls) {
            int brk = sp > ls ? sp : i;
            starts[n++] = brk; ls = brk; sp = -1; x = 0;
            for (int k = brk; k < i;) { int l2; x += cp_w(face, px, s, k, &l2); k += l2; }
        }
        x += w;
        if (s[i] == ' ') sp = i + 1;
        i += cl;
    }
    return n;
}

static int ta_line_of(const int *starts, int n, int pos)
{
    int k = 0;
    while (k + 1 < n && starts[k + 1] <= pos) k++;
    return k;
}

static int ta_line_end(const char *s, const int *starts, int n, int k)
{
    int e = k + 1 < n ? starts[k + 1] : (int)strlen(s);
    if (e > starts[k] && s[e - 1] == '\n') e--;
    return e;
}

static float ta_x(const char *s, FontFace face, int px, int from, int to)
{
    float x = 0;
    for (int i = from; i < to;) { int l; x += cp_w(face, px, s, i, &l); i += l; }
    return x;
}

static int ta_hit_line(const char *s, FontFace face, int px, const int *starts, int n, int k, float x)
{
    int a = starts[k], e = ta_line_end(s, starts, n, k);
    float cx = 0;
    for (int i = a; i < e;) {
        int l; float w = cp_w(face, px, s, i, &l);
        if (x < cx + w / 2) return i;
        cx += w; i += l;
    }
    return e;
}

void ta_set(TextArea *ta, const char *s)
{
    str_copy(ta->buf, sizeof ta->buf, s);
    ta->cursor = ta->anchor = (int)strlen(ta->buf);
    ta->scroll = 0;
}

static void ta_delete_sel(TextArea *ta)
{
    int a = ta->anchor < ta->cursor ? ta->anchor : ta->cursor;
    int b = ta->anchor < ta->cursor ? ta->cursor : ta->anchor;
    if (a == b) return;
    memmove(ta->buf + a, ta->buf + b, strlen(ta->buf + b) + 1);
    ta->cursor = ta->anchor = a;
}

static void ta_insert(TextArea *ta, const char *s)
{
    ta_delete_sel(ta);
    size_t n = strlen(s), len = strlen(ta->buf);
    if (len + n >= sizeof ta->buf) n = sizeof ta->buf - 1 - len;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   /* never cut a codepoint */
    if (!n) return;
    memmove(ta->buf + ta->cursor + n, ta->buf + ta->cursor, len - (size_t)ta->cursor + 1);
    memcpy(ta->buf + ta->cursor, s, n);
    ta->cursor += (int)n; ta->anchor = ta->cursor;
}

bool ui_text_area(TextArea *ta, Rectangle r, FontFace face, int px, float lh, const char *placeholder)
{
    static int starts[TA_MAXL];
    bool submit = false, moved = false;
    bool hot = ui_hot(r);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_IBEAM;
    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    int n = ta_layout(ta->buf, face, px, r.width - 2, starts);
    if (ui.lpress && hot) {
        pending_unfocus = false;
        ui.focus = &ta->proxy;
        int k = (int)((ui.mouse.y - r.y + ta->scroll) / lh); if (k < 0) k = 0; if (k >= n) k = n - 1;
        ta->cursor = ta_hit_line(ta->buf, face, px, starts, n, k, ui.mouse.x - r.x);
        if (!shift) ta->anchor = ta->cursor;
    } else if (ui.ldown && ui.focus == &ta->proxy && CheckCollisionPointRec(ui.press_pos, r)) {
        int k = (int)((ui.mouse.y - r.y + ta->scroll) / lh); if (k < 0) k = 0; if (k >= n) k = n - 1;
        ta->cursor = ta_hit_line(ta->buf, face, px, starts, n, k, ui.mouse.x - r.x);
        moved = true;
    }
    bool focused = ui.focus == &ta->proxy;
    if (focused) {
        bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
        int ch, before = ta->cursor; size_t blen = strlen(ta->buf);
        while ((ch = GetCharPressed()) > 0) {
            int sz = 0; const char *u = CodepointToUTF8(ch, &sz);
            char tmp[8] = { 0 }; memcpy(tmp, u, (size_t)sz);
            ta_insert(ta, tmp);
        }
        int len = (int)strlen(ta->buf);
        if (key_rep(KEY_BACKSPACE)) {
            if (ta->anchor != ta->cursor) ta_delete_sel(ta);
            else if (ta->cursor > 0) { ta->anchor = utf8_prev(ta->buf, ta->cursor); int c = ta->cursor; ta->cursor = ta->anchor; ta->anchor = c; ta_delete_sel(ta); }
        }
        if (key_rep(KEY_DELETE)) {
            if (ta->anchor != ta->cursor) ta_delete_sel(ta);
            else if (ta->cursor < len) { ta->anchor = utf8_next(ta->buf, ta->cursor); ta_delete_sel(ta); }
        }
        if (key_pressed(KEY_ENTER) || key_pressed(KEY_KP_ENTER)) { if (ctrl) submit = true; else ta_insert(ta, "\n"); }
        n = ta_layout(ta->buf, face, px, r.width - 2, starts);
        if (key_rep(KEY_LEFT)) { ta->cursor = ctrl ? 0 : utf8_prev(ta->buf, ta->cursor); if (!shift) ta->anchor = ta->cursor; }
        if (key_rep(KEY_RIGHT)) { ta->cursor = ctrl ? (int)strlen(ta->buf) : utf8_next(ta->buf, ta->cursor); if (!shift) ta->anchor = ta->cursor; }
        if (key_rep(KEY_UP) || key_rep(KEY_DOWN)) {
            int k = ta_line_of(starts, n, ta->cursor);
            float x = ta_x(ta->buf, face, px, starts[k], ta->cursor);
            int t = k + (key_rep(KEY_UP) ? -1 : 1);
            if (t < 0) ta->cursor = 0;
            else if (t >= n) ta->cursor = (int)strlen(ta->buf);
            else ta->cursor = ta_hit_line(ta->buf, face, px, starts, n, t, x);
            if (!shift) ta->anchor = ta->cursor;
        }
        if (key_pressed(KEY_HOME)) { int k = ta_line_of(starts, n, ta->cursor); ta->cursor = ctrl ? 0 : starts[k]; if (!shift) ta->anchor = ta->cursor; }
        if (key_pressed(KEY_END)) { int k = ta_line_of(starts, n, ta->cursor); ta->cursor = ctrl ? (int)strlen(ta->buf) : ta_line_end(ta->buf, starts, n, k); if (!shift) ta->anchor = ta->cursor; }
        if (ctrl && key_pressed(KEY_A)) { ta->anchor = 0; ta->cursor = (int)strlen(ta->buf); }
        if (ctrl && (key_pressed(KEY_C) || key_pressed(KEY_X)) && ta->anchor != ta->cursor) {
            int a = ta->anchor < ta->cursor ? ta->anchor : ta->cursor;
            int b = ta->anchor < ta->cursor ? ta->cursor : ta->anchor;
            char tmp[sizeof ta->buf]; memcpy(tmp, ta->buf + a, (size_t)(b - a)); tmp[b - a] = 0;
            SetClipboardText(tmp);
            if (key_pressed(KEY_X)) ta_delete_sel(ta);
        }
        if (ctrl && key_pressed(KEY_V)) {
            const char *clip = GetClipboardText();
            if (clip) {
                char tmp[sizeof ta->buf]; str_copy(tmp, sizeof tmp, clip);
                for (char *p = tmp; *p; p++) if (*p == '\r' || *p == '\t') *p = ' ';
                ta_insert(ta, tmp);
            }
        }
        if (key_pressed(KEY_ESCAPE)) ui.focus = nullptr;
        moved |= ta->cursor != before || strlen(ta->buf) != blen;
        n = ta_layout(ta->buf, face, px, r.width - 2, starts);
    }
    /* scrolling: wheel over it, and keep the caret visible after typing / moving */
    float content = n * lh, maxs = fmaxf(0, content - r.height);
    if (hot && ui.wheel != 0) ta->scroll -= ui.wheel * lh * 2;
    int ck = ta_line_of(starts, n, ta->cursor);
    if (focused && moved) {
        if (ck * lh < ta->scroll) ta->scroll = ck * lh;
        if ((ck + 1) * lh > ta->scroll + r.height) ta->scroll = (ck + 1) * lh - r.height;
    }
    ta->scroll = fminf(fmaxf(ta->scroll, 0), maxs);

    BeginScissorMode((int)r.x, (int)r.y, (int)r.width + 1, (int)r.height);
    if (!ta->buf[0] && placeholder) text_wrap(face, px, placeholder, r.x, r.y, r.width - 2, lh, with_alpha(T.fg_secondary, .6f), true);
    int a = ta->anchor < ta->cursor ? ta->anchor : ta->cursor, b = ta->anchor < ta->cursor ? ta->cursor : ta->anchor;
    int first = (int)(ta->scroll / lh), last = (int)((ta->scroll + r.height) / lh) + 1;
    for (int k = first < 0 ? 0 : first; k < n && k <= last; k++) {
        float y = r.y + k * lh - ta->scroll;
        int s0 = starts[k], e = ta_line_end(ta->buf, starts, n, k);
        if (focused && a != b && b > s0 && a <= e) {
            int sa = a > s0 ? a : s0, sb = b < e ? b : e;
            float x1 = ta_x(ta->buf, face, px, s0, sa), x2 = ta_x(ta->buf, face, px, s0, sb);
            if (b > e && k + 1 < n) x2 += 4;   /* selection continues past the line end */
            DrawRectangleRec((Rectangle){ r.x + x1, y, x2 - x1, lh }, with_alpha(T.accent, .35f));
        }
        char line[1024]; int l = e - s0; if (l > 1023) l = 1023; if (l < 0) l = 0;
        memcpy(line, ta->buf + s0, (size_t)l); line[l] = 0;
        text_line(face, px, line, r.x, y, lh, T.fg_primary);
    }
    if (focused) {
        float cx = ta_x(ta->buf, face, px, starts[ck], ta->cursor);
        DrawRectangleRec((Rectangle){ roundf(r.x + cx), r.y + ck * lh - ta->scroll + 2, 1, lh - 4 }, T.fg_primary);
    }
    EndScissorMode();
    if (content > r.height) {   /* thin scroll indicator */
        float th = fmaxf(16, r.height * r.height / content), ty = r.y + (r.height - th) * (ta->scroll / fmaxf(1, maxs));
        rrect((Rectangle){ r.x + r.width - 2, ty, 3, th }, 1.5f, with_alpha(T.fg_secondary, .35f));
    }
    return submit;
}

/* ------------------------------------------------------------------ widgets */
static Color dis(Color c, bool d) { return d ? with_alpha(c, .4f) : c; }

bool btn_ghost_icon(Rectangle r, IconId ic, int px, const char *tip, bool disabled, bool active)
{
    bool hot = ui_hot(r) && !disabled;
    if (active) rrect(r, r.width >= ui_f(28) && px >= 16 ? ui_f(12) : ui_f(8), T.ghost_active);
    else if (hot) rrect(r, r.width >= ui_f(28) && px >= 16 ? ui_f(12) : ui_f(8), T.ghost_hover);
    icon_center(ic, px, r, dis(hot || active ? T.fg_primary : T.fg_secondary, disabled));
    ui_tooltip(r, tip);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

bool btn_hud(Rectangle r, IconId ic, const char *tip, bool active)
{
    bool hot = ui_hot(r);
    shadow_lg(r, ui_f(12));
    Color bg = active ? T.ghost_active : hot ? T.ghost_hover : blend(T.surface_l1, T.canvas_bg, .9f);
    rrect_border(r, ui_f(12), T.border_l1, bg);
    icon_center(ic, 18, r, T.fg_primary);
    ui_tooltip(r, tip);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return ui_clicked(r);
}

bool menu_item(Rectangle r, IconId ic, const char *label, const char *badge, bool disabled, bool active)
{
    bool hot = ui_hot(r) && !disabled;
    if (active) rrect(r, ui_f(8), T.ghost_active);
    else if (hot) rrect(r, ui_f(8), T.ghost_hover);
    icon(ic, 16, r.x + ui_f(10), r.y + (r.height - ui_f(16)) / 2, dis(T.fg_secondary, disabled));
    text_line(F_REG, 12, label, r.x + ui_f(36), r.y, r.height, dis(T.fg_primary, disabled));
    if (badge && *badge) {
        float w = text_w(F_REG, 10, badge);
        text_line(F_REG, 10, badge, r.x + r.width - ui_f(10) - w, r.y, r.height, dis(T.fg_secondary, disabled));
    }
    return !disabled && ui_clicked(r);
}

bool btn_primary(Rectangle r, const char *label, bool disabled)
{
    bool hot = ui_hot(r) && !disabled;
    Color bg = T.fg_primary;
    if (hot) bg = blend(T.fg_primary, T.surface_inset, .9f);
    if (disabled) bg = blend(T.fg_primary, T.surface_inset, .4f);
    rrect(r, ui_f(8), bg);
    text_center(F_MED, 12, label, r, T.surface_base);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

bool btn_danger(Rectangle r, const char *label, bool disabled)
{
    bool hot = ui_hot(r) && !disabled;
    Color bg = hot ? T.red400 : T.red500;
    if (disabled) bg = with_alpha(T.red500, .4f);
    rrect(r, ui_f(8), bg);
    text_center(F_MED, 12, label, r, WHITE);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

bool btn_outline(Rectangle r, IconId ic, const char *label, bool disabled, bool active)
{
    bool hot = ui_hot(r) && !disabled;
    Color border = active ? T.fg_secondary : T.border_l1;
    Color bg = active ? T.ghost_active : hot ? T.ghost_hover : T.surface_l1;
    if (disabled) { border = with_alpha(border, .4f); bg = with_alpha(bg, .4f); }
    rrect_border(r, ui_f(8), border, bg);
    float x = r.x + ui_f(10);
    if ((int)ic >= 0) { icon(ic, 14, x, r.y + (r.height - ui_f(14)) / 2, dis(T.fg_primary, disabled)); x += ui_f(20); }
    text_line(F_REG, 12, label, x, r.y, r.height, dis(T.fg_primary, disabled));
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

bool chip(Rectangle r, const char *label, bool selected, bool disabled)
{
    bool hot = ui_hot(r) && !disabled;
    Color border = selected ? T.fg_secondary : T.border_l1;
    Color bg = selected ? T.ghost_active : hot ? T.ghost_hover : T.surface_l1;
    Color fg = selected || hot ? T.fg_primary : T.fg_secondary;
    rrect_border(r, ui_f(6), dis(border, disabled), dis(bg, disabled));
    text_center(F_REG, 10, label, r, dis(fg, disabled));
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    return !disabled && ui_clicked(r);
}

bool checkbox(Rectangle r, const char *label, bool *v, bool disabled)
{
    bool hot = ui_hot(r) && !disabled;
    float bs = ui_f(14);
    Rectangle box = { r.x + ui_f(2), r.y + (r.height - bs) / 2, bs, bs };
    if (*v) {
        rrect(box, ui_f(4), dis(T.fg_primary, disabled));
        icon(ICON_CHECK, 12, box.x + ui_f(1), box.y + ui_f(1), T.surface_base);
    } else {
        rrect_border(box, ui_f(4), hot ? T.fg_secondary : T.border_l1, T.surface_base);
    }
    text_line(F_REG, 12, label, r.x + ui_f(24), r.y, r.height, dis(T.fg_primary, disabled));
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    if (!disabled && ui_clicked(r)) { *v = !*v; return true; }
    return false;
}

bool ui_slider(Rectangle row, const void *id, float *v, float lo, float hi, float step,
               const char *value_label, const char *tip, bool delta_drag)
{
    static const void *drag;
    static float drag_x, drag_v;
    if (hi <= lo) hi = lo + step;
    if (step <= 0) step = (hi - lo) / 20.f;
    float tw = row.width - ui_f(52);
    Rectangle track = { row.x + ui_f(6), row.y + row.height * .5f - ui_f(2), fmaxf(8, tw - ui_f(12)), ui_f(4) };
    Rectangle hit = { row.x, row.y, tw, row.height };
    float cur = *v;
    if (cur < lo) cur = lo;
    if (cur > hi) cur = hi;
    if (ui_pressed(hit)) { drag = id; drag_x = ui.mouse.x; drag_v = cur; }
    if (drag == id) {
        if (!ui.ldown) drag = nullptr;
        else if (delta_drag) {
            float span = track.width / ((hi - lo) / step);
            cur = drag_v + (ui.mouse.x - drag_x) / fmaxf(1.f, span) * step;
            ui.busy = true;
        } else {
            float t = (ui.mouse.x - track.x) / track.width;
            cur = lo + fminf(1, fmaxf(0, t)) * (hi - lo);
            ui.busy = true;
        }
    }
    cur = lo + nearbyintf((cur - lo) / step) * step;
    if (cur < lo) cur = lo;
    if (cur > hi) cur = hi;
    cur = roundf(cur * 1000.f) / 1000.f;
    bool changed = fabsf(cur - *v) > 1e-6f;
    *v = cur;
    float fx = track.x + track.width * (cur - lo) / (hi - lo);
    rrect(track, ui_f(2), T.border_l1);
    rrect((Rectangle){ track.x, track.y, fx - track.x, track.height }, ui_f(2), T.fg_secondary);
    bool hot = ui_hot(hit) || drag == id;
    float cr = hot ? ui_f(7.5f) : ui_f(6.5f);
    DrawCircle((int)lroundf(fx), (int)lroundf(track.y + track.height * .5f), cr, T.fg_primary);
    DrawCircle((int)lroundf(fx), (int)lroundf(track.y + track.height * .5f), hot ? ui_f(5.5f) : ui_f(4.5f), T.surface_inset);
    if (hot) ui.cursor_shape = MOUSE_CURSOR_POINTING_HAND;
    if (value_label) {
        Rectangle vr = { row.x + tw + ui_f(4), row.y, row.width - tw - ui_f(4), row.height };
        rrect_border(vr, ui_f(6), T.border_l1, T.surface_base);
        text_center(F_MONO, 12, value_label, vr, T.fg_primary);
    }
    if (tip) ui_tooltip(hit, tip);
    return changed;
}
