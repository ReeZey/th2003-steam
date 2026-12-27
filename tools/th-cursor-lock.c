/* th-cursor-lock: keep the X pointer inside the game window while it is focused (Linux/X11).
 *
 * Wine doesn't confine the real pointer for this game (its GrabFullscreen option turns the screen
 * black, and ClipCursor doesn't stick), so on multi-monitor setups the pointer can wander to another
 * screen and click other windows. This helper puts XFixes pointer barriers around the focused game
 * window. The X server enforces them without a grab, so the game still gets all input. They are
 * removed as soon as another window is focused, and when the helper exits.
 *
 * usage: th-cursor-lock [-p PID] [WM_CLASS ...]
 *   -p PID     exit when this process exits
 *   WM_CLASS   window classes that count as the game (default: steam_app_480 th2003.exe)
 * build: gcc -O2 -o th-cursor-lock th-cursor-lock.c -lX11 -lXfixes
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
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

static void drop_barriers(void)
{
    for (int i = 0; i < nbar; i++) XFixesDestroyPointerBarrier(dpy, bar[i]);
    nbar = 0;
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
    if (a + 1 < argc && !strcmp(argv[a], "-p")) { watch = (pid_t)parse_pid(argv[a + 1]); a += 2; }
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
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGHUP, on_signal);

    int cx = 0, cy = 0, cw = 0, ch = 0;   /* currently locked rect */
    while (!quit) {
        if (watch && kill(watch, 0) != 0) break;
        Window w = active_window();
        int lock = 0, x = 0, y = 0;
        unsigned int wd = 0, ht = 0;
        if (class_matches(w, classes, nclasses)) {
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
            XFlush(dpy);
            cx = x; cy = y; cw = (int)wd; ch = (int)ht;
            fprintf(stderr, "th-cursor-lock: locked to %ux%u+%d+%d\n", wd, ht, x, y);
        } else if (!lock && nbar) {
            drop_barriers();
            fprintf(stderr, "th-cursor-lock: released\n");
        }
        usleep(100 * 1000);
    }
    drop_barriers();
    XCloseDisplay(dpy);
    return 0;
}
