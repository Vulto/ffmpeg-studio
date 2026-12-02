/* XEMBED system tray (freedesktop _NET_SYSTEM_TRAY) for dwmblocks.
 * The tray picks its glyph from this window's WM_CLASS, not from a pixmap.
 * X11 is opened the way GLFW does (dlopen), on GLFW's existing Display;
 * there is no hard libX11 link. No X11, no tray owner, or Wayland: skip quietly.
 * _XEMBED_INFO is never set on the main raylib window. */
#include "app.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>

/* X11 types locally: <X11/Xlib.h> typedefs Font, which clashes with raylib. */
typedef struct XDisplay Display;
typedef struct XScreen Screen;
typedef unsigned long XID;
typedef XID Window;
typedef XID Atom;
typedef unsigned long Time;
typedef int XBool;
typedef char *XPointer;

enum {
    XFalse = 0, XTrue = 1,
    XClientMessage = 33, XButtonPress = 4,
    XButton1 = 1, XButton3 = 3,
    XPropModeReplace = 0
};
#define XCurrentTime ((Time)0)
#define XNoEventMask 0L
#define XButtonPressMask (1L << 2)
#define X_XA_STRING   ((Atom)31)
#define X_XA_CARDINAL ((Atom)6)

typedef struct {
    int type;
    unsigned long serial;
    XBool send_event;
    Display *display;
    Window window;
    Window root, subwindow;
    Time time;
    int x, y, x_root, y_root;
    unsigned state, button;
    XBool same_screen;
} XButtonEvent;

typedef struct {
    int type;
    unsigned long serial;
    XBool send_event;
    Display *display;
    Window window;
    Atom message_type;
    int format;
    union { char b[20]; short s[10]; long l[5]; } data;
} XClientMessageEvent;

typedef union {
    int type;
    XClientMessageEvent xclient;
    XButtonEvent xbutton;
    long pad[24];
} XEvent;

typedef struct {
    /* layout matches Xlib's XWindowAttributes on 64-bit; we only read .screen */
    unsigned char _pad[128];
    Screen *screen;
} XWindowAttributes;

enum { TRAY_SZ = 20, XEMBED_MAPPED = 1, SYSTEM_TRAY_REQUEST_DOCK = 0 };

static void *libx11;
static Display *dpy;
static Window tray, main_win;
static int screen = -1;
static bool docked;
static Atom atom_opcode, atom_xembed_info, atom_manager, atom_tray_sel, atom_wm_class, atom_net_wm_icon, atom_cardinal;

static int (*p_XDefaultScreen)(Display *);
static Window (*p_XDefaultRootWindow)(Display *);
static Atom (*p_XInternAtom)(Display *, const char *, XBool);
static Window (*p_XGetSelectionOwner)(Display *, Atom);
static Window (*p_XCreateSimpleWindow)(Display *, Window, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long);
static int (*p_XChangeProperty)(Display *, Window, Atom, Atom, int, int, const unsigned char *, int);
static int (*p_XSendEvent)(Display *, Window, XBool, long, XEvent *);
static int (*p_XSelectInput)(Display *, Window, long);
static XBool (*p_XCheckTypedWindowEvent)(Display *, Window, int, XEvent *);
static XBool (*p_XCheckIfEvent)(Display *, XEvent *, XBool (*)(Display *, XEvent *, XPointer), XPointer);
static int (*p_XDestroyWindow)(Display *, Window);
static int (*p_XFlush)(Display *);
static int (*p_XSync)(Display *, XBool);
static int (*p_XGetWindowAttributes)(Display *, Window, XWindowAttributes *);
static int (*p_XScreenNumberOfScreen)(Screen *);
static Display *(*p_XOpenDisplay)(const char *);
static int (*p_XCloseDisplay)(Display *);
static char *(*p_XDisplayString)(Display *);
static int (*p_XPending)(Display *);
static int (*p_XNextEvent)(Display *, XEvent *);
static int (*p_XConnectionNumber)(Display *);

/* linked from raylib's GLFW; not resolved with dlsym (not in the dynamic table). */
extern Display *glfwGetX11Display(void);
extern Window glfwGetX11Window(void *window);

#define LOAD(fn) do { p_##fn = (typeof(p_##fn))dlsym(libx11, #fn); if (!p_##fn) return false; } while (0)

static bool x11_bind(void)
{
    const char *names[] = { "libX11.so.6", "libX11.so", "libX11-6.so", nullptr };
    for (int i = 0; names[i] && !libx11; i++) libx11 = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
    if (!libx11) return false;

    LOAD(XDefaultScreen); LOAD(XDefaultRootWindow); LOAD(XInternAtom);
    LOAD(XGetSelectionOwner); LOAD(XCreateSimpleWindow); LOAD(XChangeProperty);
    LOAD(XSendEvent); LOAD(XSelectInput); LOAD(XCheckTypedWindowEvent);
    LOAD(XCheckIfEvent); LOAD(XDestroyWindow); LOAD(XFlush); LOAD(XSync);
    LOAD(XGetWindowAttributes); LOAD(XScreenNumberOfScreen);
    LOAD(XOpenDisplay); LOAD(XCloseDisplay); LOAD(XDisplayString);
    LOAD(XPending); LOAD(XNextEvent); LOAD(XConnectionNumber);
    return true;
}

static Window glfw_main_window(void)
{
    void *h = GetWindowHandle();
    return h ? glfwGetX11Window(h) : 0;
}

static int real_screen(void)
{
    /* DISPLAY is the display (e.g. :1), not the screen. Use the screen of the
     * GLFW window when we can, otherwise the connection's default. */
    if (main_win && p_XGetWindowAttributes && p_XScreenNumberOfScreen) {
        XWindowAttributes wa;
        memset(&wa, 0, sizeof wa);
        if (p_XGetWindowAttributes(dpy, main_win, &wa) && wa.screen)
            return p_XScreenNumberOfScreen(wa.screen);
    }
    return p_XDefaultScreen(dpy);
}

static void intern_atoms(void)
{
    char sel[64];
    snprintf(sel, sizeof sel, "_NET_SYSTEM_TRAY_S%d", screen);
    atom_tray_sel    = p_XInternAtom(dpy, sel, XFalse);
    atom_opcode      = p_XInternAtom(dpy, "_NET_SYSTEM_TRAY_OPCODE", XFalse);
    atom_xembed_info = p_XInternAtom(dpy, "_XEMBED_INFO", XFalse);
    atom_manager     = p_XInternAtom(dpy, "MANAGER", XFalse);
    atom_wm_class    = p_XInternAtom(dpy, "WM_CLASS", XFalse);
    atom_net_wm_icon = p_XInternAtom(dpy, "_NET_WM_ICON", XFalse);
    atom_cardinal    = X_XA_CARDINAL;
}

static void request_dock(Window owner)
{
    if (!tray || owner == 0) return;
    XEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.xclient.type = XClientMessage;
    ev.xclient.window = owner;
    ev.xclient.message_type = atom_opcode;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = (long)XCurrentTime;
    ev.xclient.data.l[1] = SYSTEM_TRAY_REQUEST_DOCK;
    ev.xclient.data.l[2] = (long)tray;
    ev.xclient.data.l[3] = 0;
    ev.xclient.data.l[4] = 0;
    p_XSendEvent(dpy, owner, XFalse, XNoEventMask, &ev);
    p_XSync(dpy, XFalse);
    docked = true;
}

static void try_dock(void)
{
    if (!dpy || !tray || docked) return;
    Window owner = p_XGetSelectionOwner(dpy, atom_tray_sel);
    if (owner) request_dock(owner);
}

static void make_tray_window(void)
{
    Window root = p_XDefaultRootWindow(dpy);
    tray = p_XCreateSimpleWindow(dpy, root, 0, 0, TRAY_SZ, TRAY_SZ, 0, 0, 0);
    if (!tray) return;

    /* version 0, XEMBED_MAPPED. Only on the tray window, never the main one. */
    unsigned long info[2] = { 0, XEMBED_MAPPED };
    p_XChangeProperty(dpy, tray, atom_xembed_info, atom_xembed_info, 32,
                      XPropModeReplace, (unsigned char *)info, 2);

    /* instance "ffs-tray", class "FFmpeg Studio" — the tray keys its glyph on this. */
    const char inst[] = "ffs-tray";
    const char cls[]  = "FFmpeg Studio";
    char class_prop[sizeof inst + sizeof cls];
    memcpy(class_prop, inst, sizeof inst);
    memcpy(class_prop + sizeof inst, cls, sizeof cls);
    p_XChangeProperty(dpy, tray, atom_wm_class, X_XA_STRING, 8, XPropModeReplace,
                      (unsigned char *)class_prop, (int)(sizeof inst + sizeof cls));

    p_XSelectInput(dpy, tray, XButtonPressMask);
    /* StructureNotify on the root, on this connection only, for the MANAGER message */
    p_XSelectInput(dpy, p_XDefaultRootWindow(dpy), 1L << 17); /* StructureNotifyMask */
    p_XFlush(dpy);
}

void tray_apply_window_icon(const Image *img)
{
    if (!dpy || !main_win || !img || !img->data) return;
    if (img->format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8) return;
    if (img->width <= 0 || img->height <= 0) return;
    const unsigned char *px = (const unsigned char *)img->data;
    long n = 2L + (long)img->width * (long)img->height;
    unsigned long *icon = (unsigned long *)malloc((size_t)n * sizeof *icon);
    if (!icon) return;
    icon[0] = (unsigned long)img->width;
    icon[1] = (unsigned long)img->height;
    for (int i = 0; i < img->width * img->height; i++) {
        icon[2 + i] = ((unsigned long)px[i * 4 + 0] << 16) |
                      ((unsigned long)px[i * 4 + 1] <<  8) |
                      ((unsigned long)px[i * 4 + 2] <<  0) |
                      ((unsigned long)px[i * 4 + 3] << 24);
    }
    p_XChangeProperty(dpy, main_win, atom_net_wm_icon, atom_cardinal, 32,
                      XPropModeReplace, (unsigned char *)icon, (int)n);
    p_XFlush(dpy);
    free(icon);
}

void tray_init(void)
{
    if (dpy) return;
    if (!x11_bind()) return;
    Display *glfw_dpy = glfwGetX11Display();
    if (!glfw_dpy) { /* Wayland, or GLFW has no X11 connection */ return; }
    /* a second connection: GLFW drains the first and would drop our ButtonPress */
    const char *ds = p_XDisplayString(glfw_dpy);
    dpy = p_XOpenDisplay(ds);
    if (!dpy) return;
    main_win = glfw_main_window();
    screen = real_screen();
    intern_atoms();
    make_tray_window();
    try_dock();
}

static XBool is_our_manager(Display *d, XEvent *e, XPointer arg)
{
    (void)d; (void)arg;
    return e->type == XClientMessage
        && e->xclient.message_type == atom_manager
        && (Atom)e->xclient.data.l[1] == atom_tray_sel;
}

void tray_poll(void)
{
    if (!dpy) return;
    if (tray && !docked) try_dock();
    XEvent ev;
    while (p_XPending(dpy)) {
        p_XNextEvent(dpy, &ev);
        if (tray && !docked && is_our_manager(dpy, &ev, nullptr)) {
            Window owner = (Window)ev.xclient.data.l[2];
            if (!owner) owner = p_XGetSelectionOwner(dpy, atom_tray_sel);
            request_dock(owner);
        } else if (tray && ev.type == XButtonPress && ev.xbutton.window == tray) {
            unsigned b = ev.xbutton.button;
            if (b == XButton1) {
                if (IsWindowHidden()) ClearWindowState(FLAG_WINDOW_HIDDEN);
                else SetWindowState(FLAG_WINDOW_HIDDEN);
            } else if (b == XButton3) {
                app.quit = true;
            }
        }
    }
}


bool tray_active(void)
{
    return dpy && tray;
}

void tray_wait(double seconds)
{
    if (!dpy || !p_XConnectionNumber) { WaitTime(seconds); return; }
    if (p_XPending(dpy)) { tray_poll(); return; }
    int fd = p_XConnectionNumber(dpy);
    if (fd < 0) { WaitTime(seconds); return; }
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int ms = seconds > 0 ? (int)(seconds * 1000.0 + 0.5) : 0;
    poll(&pfd, 1, ms);
    tray_poll();
}

void tray_shutdown(void)
{
    if (dpy && tray && p_XDestroyWindow) {
        p_XDestroyWindow(dpy, tray);
        p_XFlush(dpy);
    }
    if (dpy && p_XCloseDisplay) p_XCloseDisplay(dpy);
    tray = 0;
    docked = false;
    main_win = 0;
    dpy = nullptr;
    /* leave libx11 loaded; GLFW still uses it */
}
