/* th-cursor-lock: keep the X pointer inside the game window while it is focused (Linux/X11).
 *
 * Wine doesn't confine the real pointer for this game (its GrabFullscreen option turns the screen
 * black, and ClipCursor doesn't stick), so on multi-monitor setups the pointer can wander to another
 * screen and click other windows. This helper puts XFixes pointer barriers around the focused game
 * window. The X server enforces them without a grab, so the game still gets all input. They are
 * removed as soon as another window is focused, and when the helper exits.
 *
 * usage: th-cursor-lock [-p PID] [-H] [-R] [WM_CLASS ...]
 *   -p PID     exit when this process exits
 *   -H         also hide the X pointer while it is locked. The game draws its own cursor from
 *              DirectInput, so the system pointer is only in the way. Needed with RTX Remix: its
 *              renderer runs in a separate process that owns the visible window, so the game's own
 *              ShowCursor(FALSE) doesn't reach it under Wine. The pointer shows again on release.
 *   -R         RTX Remix: make NvRemixBridge.exe's fullscreen window let the mouse through to the
 *              game window under it (see scan_remix_windows). Alt+X, which opens the Remix menu,
 *              hands the mouse (and with -H the pointer) back to Remix until it is pressed again.
 *   WM_CLASS   window classes that count as the game (default: steam_app_480 th2003.exe)
 * build: gcc -O2 -o th-cursor-lock th-cursor-lock.c -lX11 -lXfixes -lXi
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/XInput2.h>
#include <X11/keysym.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Display *dpy;
static Window root;
static Atom a_active;
static PointerBarrier bar[4];
static int nbar;

static int hide_pointer, pointer_hidden;
static int remix_passthrough;
static Atom a_pid;
static Window done_win[64];
static int ndone;
static int remix_menu;          /* Remix menu (Alt+X) open: Remix gets the mouse and the pointer */

/* RTX Remix (32-bit games) renders from NvRemixBridge.exe, a separate process. Under Wine that process
 * puts its own fullscreen window over the game's, so the X pointer events land there and the game only
 * gets them second-hand: the mouse feels sluggish and the game can't hide the pointer. Give those
 * windows an empty input shape: they still show the picture, but the mouse goes to the game below. */
static void set_input_passthrough(Window w, int on)
{
    if (on) {
        XserverRegion empty = XFixesCreateRegion(dpy, NULL, 0);
        XFixesSetWindowShapeRegion(dpy, w, ShapeInput, 0, 0, empty);
        XFixesDestroyRegion(dpy, empty);
    } else {
        XFixesSetWindowShapeRegion(dpy, w, ShapeInput, 0, 0, None);   /* back to the whole window */
    }
    XFlush(dpy);
}

static int is_remix_window(Window w)
{
    Atom type; int fmt; unsigned long n, left; unsigned char *data = NULL;
    long pid = 0;
    if (XGetWindowProperty(dpy, w, a_pid, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &left, &data) == Success &&
        data && n == 1)
        pid = (long)*(unsigned long *)data;
    if (data) XFree(data);
    if (pid <= 0) return 0;
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/%ld/cmdline", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    for (size_t i = 0; i < len; i++) if (!buf[i]) buf[i] = ' ';
    buf[len] = 0;
    return strstr(buf, "NvRemixBridge") != NULL;
}

static void make_passthrough(Window w)
{
    for (int i = 0; i < ndone; i++) if (done_win[i] == w) return;
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, w, &wa) || wa.map_state != IsViewable || wa.width < 640 || !is_remix_window(w)) return;
    if (ndone == (int)(sizeof done_win / sizeof *done_win)) ndone = 0;
    done_win[ndone++] = w;
    set_input_passthrough(w, !remix_menu);
    fprintf(stderr, "th-cursor-lock: Remix window 0x%lx now lets the mouse through to the game\n", w);
}

/* Alt+X opens and closes the Remix menu, which is drawn in Remix's own window: while it is open, that
 * window takes the mouse again and the pointer is shown, so the menu can be used. The keys are seen as
 * XInput2 raw events, which leaves them with the game and Remix. */
static void set_remix_menu(int open)
{
    if (open == remix_menu) return;
    remix_menu = open;
    for (int i = 0; i < ndone; i++) set_input_passthrough(done_win[i], !open);
    if (open && pointer_hidden) { XFixesShowCursor(dpy, root); pointer_hidden = 0; }
    if (!open && hide_pointer && nbar && !pointer_hidden) { XFixesHideCursor(dpy, root); pointer_hidden = 1; }
    XFlush(dpy);
    fprintf(stderr, "th-cursor-lock: Remix menu %s\n", open ? "open: mouse to Remix" : "closed: mouse to the game");
}

static int xi_opcode = -1, alt_down;
static Window game_win;           /* last focused game window */

/* A click in the Remix menu can make the window manager focus Remix's window. The game then gets no keys,
 * and Remix reads its keys (Alt+X too) through the game's window, so give the focus back to the game. */
static void refocus_game(void)
{
    XEvent e = {0};
    e.xclient.type = ClientMessage;
    e.xclient.window = game_win;
    e.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    e.xclient.format = 32;
    e.xclient.data.l[0] = 2;                      /* from a pager: window managers don't refuse it */
    e.xclient.data.l[1] = CurrentTime;
    XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(dpy);
}
static KeyCode kc_alt_l, kc_alt_r, kc_x;

static void watch_alt_x(void)
{
    int ev, er, maj = 2, min = 2;   /* 2.1+: raw events keep coming while another client grabs the keyboard */
    if (!XQueryExtension(dpy, "XInputExtension", &xi_opcode, &ev, &er) || XIQueryVersion(dpy, &maj, &min) != Success) {
        xi_opcode = -1;
        fprintf(stderr, "th-cursor-lock: no XInput2; the Remix menu won't get the mouse\n");
        return;
    }
    unsigned char bits[XIMaskLen(XI_LASTEVENT)] = {0};
    XISetMask(bits, XI_RawKeyPress);
    XISetMask(bits, XI_RawKeyRelease);
    XIEventMask m = { XIAllMasterDevices, sizeof bits, bits };
    XISelectEvents(dpy, root, &m, 1);
    kc_alt_l = XKeysymToKeycode(dpy, XK_Alt_L);
    kc_alt_r = XKeysymToKeycode(dpy, XK_Alt_R);
    kc_x = XKeysymToKeycode(dpy, XK_x);
}

static void handle_events(int game_focused)
{
    while (XPending(dpy)) {
        XEvent e;
        XNextEvent(dpy, &e);
        if (e.type != GenericEvent || e.xcookie.extension != xi_opcode || !XGetEventData(dpy, &e.xcookie)) continue;
        const XIRawEvent *r = e.xcookie.data;
        int down = e.xcookie.evtype == XI_RawKeyPress;
        if (r->detail == kc_alt_l || r->detail == kc_alt_r) alt_down = down;
        else if (down && r->detail == kc_x && alt_down && game_focused) set_remix_menu(!remix_menu);
        XFreeEventData(dpy, &e.xcookie);
    }
}

/* top-level windows and their children (the window manager wraps clients in frame windows) */
static void scan_remix_windows(void)
{
    Window r, p, *kids = NULL, *kids2 = NULL; unsigned int nk = 0, nk2 = 0;
    if (!XQueryTree(dpy, root, &r, &p, &kids, &nk)) return;
    for (unsigned int i = 0; i < nk; i++) {
        make_passthrough(kids[i]);
        if (XQueryTree(dpy, kids[i], &r, &p, &kids2, &nk2)) {
            for (unsigned int j = 0; j < nk2; j++) make_passthrough(kids2[j]);
            if (kids2) XFree(kids2);
            kids2 = NULL;
        }
    }
    if (kids) XFree(kids);
}

static void drop_barriers(void)
{
    for (int i = 0; i < nbar; i++) XFixesDestroyPointerBarrier(dpy, bar[i]);
    nbar = 0;
    if (pointer_hidden) { XFixesShowCursor(dpy, root); pointer_hidden = 0; }
    XFlush(dpy);
}

static Window active_window(void)
{
    Atom type; int fmt; unsigned long n, left; unsigned char *data = NULL;
    Window w = 0;
    if (XGetWindowProperty(dpy, root, a_active, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &left, &data) == Success &&
        data && n == 1)
        w = *(Window *)data;
    if (data) XFree(data);
    return w;
}

static int class_matches(Window w, char **classes, int nclasses)
{
    XClassHint h;
    if (!w || !XGetClassHint(dpy, w, &h)) return 0;
    int ok = 0;
    for (int i = 0; i < nclasses && !ok; i++)
        ok = (h.res_name && !strcasecmp(h.res_name, classes[i])) || (h.res_class && !strcasecmp(h.res_class, classes[i]));
    if (h.res_name) XFree(h.res_name);
    if (h.res_class) XFree(h.res_class);
    return ok;
}

/* plain digit parse; atoi() pulls in a glibc 2.38-only symbol and would limit which distros can run the binary */
static long parse_pid(const char *s)
{
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static int ignore_errors(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }
static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

int main(int argc, char **argv)
{
    pid_t watch = 0;
    char *defclass[] = { "steam_app_480", "th2003.exe" };
    char **classes = defclass; int nclasses = 2;
    int a = 1;
    for (;;) {
        if (a + 1 < argc && !strcmp(argv[a], "-p")) { watch = (pid_t)parse_pid(argv[a + 1]); a += 2; }
        else if (a < argc && !strcmp(argv[a], "-H")) { hide_pointer = 1; a++; }
        else if (a < argc && !strcmp(argv[a], "-R")) { remix_passthrough = 1; a++; }
        else break;
    }
    if (a < argc) { classes = argv + a; nclasses = argc - a; }

    if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "th-cursor-lock: no X display\n"); return 1; }
    int ev, er, maj = 0, min = 0;
    if (!XFixesQueryExtension(dpy, &ev, &er) || !XFixesQueryVersion(dpy, &maj, &min) || maj < 5) {
        fprintf(stderr, "th-cursor-lock: XFixes 5 (pointer barriers) not available\n");
        return 1;
    }
    XSetErrorHandler(ignore_errors);   /* windows can vanish between calls */
    root = DefaultRootWindow(dpy);
    a_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    a_pid = XInternAtom(dpy, "_NET_WM_PID", False);
    if (remix_passthrough) watch_alt_x();
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGHUP, on_signal);

    int cx = 0, cy = 0, cw = 0, ch = 0;   /* currently locked rect */
    unsigned tick = 0;
    while (!quit) {
        if (watch && kill(watch, 0) != 0) break;
        if (remix_passthrough && tick++ % 5 == 0) scan_remix_windows();   /* twice a second */
        Window w = active_window();
        int lock = 0, x = 0, y = 0;
        unsigned int wd = 0, ht = 0;
        /* Remix's window has the game's WM_CLASS too, so check it first (cached: it reads /proc) */
        static Window last_w; static int last_is_remix;
        if (w != last_w) { last_w = w; last_is_remix = remix_passthrough && w && is_remix_window(w); }
        if (last_is_remix && game_win) {
            fprintf(stderr, "th-cursor-lock: Remix window took the focus; giving it back to the game\n");
            refocus_game();
            w = game_win;                         /* keep the lock while the window manager catches up */
        }
        if (class_matches(w, classes, nclasses)) {
            game_win = w;
            XWindowAttributes wa;
            Window child;
            if (XGetWindowAttributes(dpy, w, &wa) && wa.map_state == IsViewable && wa.width >= 640 && wa.height >= 480 &&
                XTranslateCoordinates(dpy, w, root, 0, 0, &x, &y, &child)) {
                wd = (unsigned)wa.width; ht = (unsigned)wa.height; lock = 1;
            }
        }
        if (lock && (!nbar || x != cx || y != cy || (int)wd != cw || (int)ht != ch)) {
            drop_barriers();
            int x2 = x + (int)wd, y2 = y + (int)ht;
            /* directions = 0: blocked both ways */
            bar[nbar++] = XFixesCreatePointerBarrier(dpy, root, x, y, x2, y, 0, 0, NULL);     /* top */
            bar[nbar++] = XFixesCreatePointerBarrier(dpy, root, x, y2, x2, y2, 0, 0, NULL);   /* bottom */
            bar[nbar++] = XFixesCreatePointerBarrier(dpy, root, x, y, x, y2, 0, 0, NULL);     /* left */
            bar[nbar++] = XFixesCreatePointerBarrier(dpy, root, x2, y, x2, y2, 0, 0, NULL);   /* right */
            /* pull the pointer back in if it is already outside */
            Window r, c; int px, py, wx, wy; unsigned int m;
            if (XQueryPointer(dpy, root, &r, &c, &px, &py, &wx, &wy, &m) &&
                (px < x || py < y || px >= x2 || py >= y2))
                XWarpPointer(dpy, None, root, 0, 0, 0, 0, x + (int)wd / 2, y + (int)ht / 2);
            if (hide_pointer && !remix_menu) { XFixesHideCursor(dpy, root); pointer_hidden = 1; }
            XFlush(dpy);
            cx = x; cy = y; cw = (int)wd; ch = (int)ht;
            fprintf(stderr, "th-cursor-lock: locked to %ux%u+%d+%d\n", wd, ht, x, y);
        } else if (!lock && nbar) {
            drop_barriers();
            char *name = NULL;
            if (w) XFetchName(dpy, w, &name);
            fprintf(stderr, "th-cursor-lock: released (focus went to 0x%lx \"%s\")\n", w, name ? name : "");
            if (name) XFree(name);
        }
        /* wait up to 100 ms, waking at once for key events (Alt+X) */
        struct pollfd pfd = { ConnectionNumber(dpy), POLLIN, 0 };
        if (!XPending(dpy)) poll(&pfd, 1, 100);
        handle_events(lock);
    }
    drop_barriers();
    XCloseDisplay(dpy);
    return 0;
}
