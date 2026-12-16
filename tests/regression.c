/* Run through make test on its disposable 1280x800 Xvfb display. */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Display *d;
static Window root, w;
static Atom active, listed, state, fs, del;
static const char *test;

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s line %d failed: %s\n", test, __LINE__, #expr); exit(1); \
} } while (0)
#define ATOM(name) XInternAtom(d, name, False)

static void pause_ms(int ms) {
    XSync(d, False);
    usleep(ms * 1000);
}

static void key(KeySym sym, int down) {
    XTestFakeKeyEvent(d, XKeysymToKeycode(d, sym), down, 0);
}

static void mod(KeySym sym, int shift) {
    key(XK_Super_L, 1);
    if (shift) key(XK_Shift_L, 1);
    key(sym, 1); key(sym, 0);
    if (shift) key(XK_Shift_L, 0);
    key(XK_Super_L, 0);
}

static void move(int x, int y) {
    XTestFakeMotionEvent(d, DefaultScreen(d), x, y, 0);
}

static void click(int b) {
    XTestFakeButtonEvent(d, b, True, 0);
    XTestFakeButtonEvent(d, b, False, 0);
}

static XWindowAttributes geometry(Window v) {
    XWindowAttributes a;
    CHECK(XGetWindowAttributes(d, v, &a));
    return a;
}

static Window make_window(void) {
    Window v = XCreateSimpleWindow(d, root, 0, 0, 400, 260, 0, 0, 0xb56b1f);
    XSelectInput(d, v, ButtonPressMask | KeyPressMask);
    XStoreName(d, v, "Test");
    XSetWMProtocols(d, v, &del, 1);
    XMapWindow(d, v);
    return v;
}

static Window focus(void) {
    Window f;
    int revert;
    XGetInputFocus(d, &f, &revert);
    return f;
}

static unsigned long prop(Window v, Atom a, int index) {
    Atom type;
    int format;
    unsigned long n, after, value = None;
    unsigned char *p = NULL;
    CHECK(XGetWindowProperty(d, v, a, 0, 64, False, AnyPropertyType,
                             &type, &format, &n, &after, &p) == Success);
    if (p && format == 32 && (unsigned)index < n) value = ((unsigned long *)p)[index];
    if (p) XFree(p);
    return value;
}

static void send_message(Atom type, int op, Atom value) {
    XEvent e = {0};
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = type;
    e.xclient.format = 32;
    e.xclient.data.l[0] = op;
    e.xclient.data.l[1] = value;
    XSendEvent(d, root, False, SubstructureNotifyMask | SubstructureRedirectMask, &e);
    pause_ms(100);
}

static void minimize(void) {
    XWindowAttributes a = geometry(w);
    move(a.x + 29, a.y - 12); click(1); pause_ms(100);
    CHECK(geometry(w).x >= 1280);
    CHECK(prop(w, ATOM("WM_STATE"), 0) == IconicState);
}

static void check_focus(void) {
    XEvent e;
    CHECK(prop(w, ATOM("WM_STATE"), 0) == NormalState);
    CHECK(prop(w, ATOM("WM_STATE"), 1) == None);
    minimize();
    CHECK(prop(root, active, 0) == None);
    XUnmapWindow(d, w); pause_ms(80);
    CHECK(prop(root, listed, 0) == None);
    XMapWindow(d, w); pause_ms(90);
    CHECK(focus() != w && prop(root, listed, 0) == w);
    send_message(active, 1, None);
    CHECK(geometry(w).x == 440 && focus() == w);
    mod(XK_2, 0); pause_ms(100);
    Window other = make_window(); pause_ms(100);
    XUnmapWindow(d, w); pause_ms(80);
    XMapWindow(d, w); pause_ms(100);
    CHECK(focus() == other && prop(root, active, 0) == other);
    key(XK_a, 1); key(XK_a, 0); pause_ms(60);
    CHECK(XCheckTypedWindowEvent(d, other, KeyPress, &e));
    CHECK(e.xkey.keycode == XKeysymToKeycode(d, XK_a));
    XDestroyWindow(d, other); pause_ms(90);
    CHECK(focus() != w && prop(root, active, 0) == None);
}

static void check_grab(void) {
    Window r, child;
    int x, y, wx, wy;
    unsigned mask;
    move(550, 403);
    key(XK_Super_L, 1); key(XK_Shift_L, 1);
    click(1);
    key(XK_Shift_L, 0); key(XK_Super_L, 0);
    move(120, 120); pause_ms(130);
    XQueryPointer(d, root, &r, &child, &x, &y, &wx, &wy, &mask);
    CHECK(x == 120 && y == 120 && !(mask & Button1Mask));
    CHECK(XGrabPointer(d, root, False, 0, GrabModeAsync, GrabModeAsync,
                       None, None, CurrentTime) == GrabSuccess);
    XUngrabPointer(d, CurrentTime);
}

static void check_click(int x, int y, int b, int wx, int wy) {
    XEvent e;
    move(x, y); click(b); pause_ms(100);
    if (!XCheckTypedWindowEvent(d, w, ButtonPress, &e)) {
        fprintf(stderr, "Missing button %d at (%d,%d), window at (%d,%d)\n",
                b, x, y, geometry(w).x, geometry(w).y);
        exit(1);
    }
    if (e.xbutton.x != wx || e.xbutton.y != wy || e.xbutton.button != (unsigned)b) {
        fprintf(stderr, "Click (%d,%d) delivered at (%d,%d), expected (%d,%d)\n",
                x, y, e.xbutton.x, e.xbutton.y, wx, wy);
        exit(1);
    }
}

static void check_dialpad(void) {
    XEvent e;
    /* An off-center anchor distinguishes the dial from the +/- keybinds. */
    move(500, 350); pause_ms(40);
    CHECK(system("TEST_TURN=clockwise gwm-dialpad model") == 0);
    pause_ms(500);
    check_click(700, 450, 1, 160, 117);
    check_click(500, 350, 5, 60, 67);
    CHECK(system("TEST_TURN=counterclockwise gwm-dialpad model") == 0);
    pause_ms(500);
    check_click(700, 450, 4, 260, 167);
    move(500, 350); pause_ms(40);
    CHECK(system("./gwm --zoom-out") == 0);
    pause_ms(500);
    /* Below 100%, a step uses the wheel's factor of 1.15. */
    check_click(548, 392, 1, 115, 115);
    /* Turns arriving during the animation must accumulate at the target. */
    move(500, 350); pause_ms(40);
    CHECK(system("./gwm --zoom-in && ./gwm --zoom-in") == 0);
    pause_ms(500);
    check_click(700, 450, 1, 160, 117);
    CHECK(focus() == w);
    CHECK(!XCheckTypedWindowEvent(d, w, KeyPress, &e));
    CHECK(!XCheckTypedWindowEvent(d, w, ButtonPress, &e));
}

static void check_zoom(void) {
    mod(XK_equal, 0); pause_ms(500);
    check_click(320, 330, 1, 40, 82);
    check_click(880, 580, 1, 320, 207);
    check_click(320, 330, 3, 40, 82);
    check_click(880, 580, 5, 320, 207);
    check_click(880, 580, 1, 320, 207);
    mod(XK_equal, 0); pause_ms(500);
    /* At 3x the last of three pixels still belongs to the same
     * source pixel. The rightmost column must not hit the frame. */
    check_click(642, 401, 1, 200, 117);
    check_click(1239, 399, 1, 399, 116);
    mod(XK_equal, 0); pause_ms(500);
    check_click(643, 403, 1, 200, 117);
    mod(XK_0, 0); pause_ms(500);
    check_click(550, 400, 1, 110, 117);

    /* The previous pointer position puts the wrong client under the
     * next click. The rendered topmost target must win on the first try. */
    Window first = w;
    w = make_window(); pause_ms(100);
    XMoveWindow(d, w, 650, 283);
    XMoveWindow(d, first, 240, 283);
    move(920, 400); pause_ms(100);
    mod(XK_equal, 0); pause_ms(500);
    check_click(700, 400, 1, 20, 117);
    w = first;
    check_click(610, 400, 1, 385, 117);
    CHECK(focus() == first);
}

static void check_buttons(void) {
    XEvent e;
    for (int i = 0; i < 5; i++) mod(XK_minus, 0);
    pause_ms(550);
    move(592, 364); click(1); pause_ms(100);
    CHECK(!XCheckTypedWindowEvent(d, w, ClientMessage, &e));
    mod(XK_0, 0); pause_ms(500);
    move(452, 270); click(1); pause_ms(100);
    CHECK(XCheckTypedWindowEvent(d, w, ClientMessage, &e));
    CHECK((Atom)e.xclient.data.l[0] == del);
}

static void check_wrap(void) {
    XEvent e;
    for (int i = 0; i < 146; i++) mod(XK_Right, 0);
    pause_ms(750);
    CHECK(geometry(w).x >= 1280);
    move(735, 400); click(1); pause_ms(100);
    CHECK(!XCheckTypedWindowEvent(d, w, ButtonPress, &e));
    for (int i = 0; i < 146; i++) mod(XK_Left, 0);
    pause_ms(750);
    CHECK(geometry(w).x == 440);
}

static void check_menus(void) {
    XSetWindowAttributes a = {0};
    a.override_redirect = True;
    a.background_pixel = 0x33bd43;
    Window menu = XCreateWindow(d, root, 130, 130, 250, 90, 0, CopyFromParent,
        InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &a);
    XSetTransientForHint(d, menu, w);
    XMapRaised(d, menu); pause_ms(120);
    XUnmapWindow(d, menu); pause_ms(80);
    mod(XK_2, 1); mod(XK_2, 0); pause_ms(120);
    XMoveWindow(d, menu, 140, 140); XMapRaised(d, menu); pause_ms(150);
    XImage *img = XGetImage(d, root, 187, 177, 1, 1, AllPlanes, ZPixmap);
    CHECK(img && XGetPixel(img, 0, 0) == a.background_pixel);
    XDestroyImage(img);
}

static void check_workspace(void) {
    for (int i = 0; i < 4; i++) mod(XK_Right, 0);
    pause_ms(500);
    w = make_window(); pause_ms(100);
    XWindowAttributes before = geometry(w);
    mod(XK_2, 1); mod(XK_2, 0); pause_ms(110);
    CHECK(geometry(w).x == before.x && geometry(w).y == before.y);
    CHECK(focus() == w);
    mod(XK_equal, 0); pause_ms(500);
    mod(XK_1, 1); mod(XK_1, 0); pause_ms(150);
    CHECK(geometry(w).x == 640 + 2 * (before.x + 200 - 640) - 200);
    CHECK(geometry(w).y == 400 + 2 * (before.y + 130 - 400) - 130);
}

static void check_snap(void) {
    mod(XK_f, 0); pause_ms(100);
    CHECK(geometry(w).width == 1280);
    move(666, 15); click(1); pause_ms(110);
    CHECK(geometry(w).width == 1280);
    XRaiseWindow(d, w); pause_ms(90);
    mod(XK_f, 0); pause_ms(100);
    CHECK(geometry(w).width == 400 && geometry(w).x == 440);
}

static void check_drag(void) {
    move(640, 272); pause_ms(60);
    XTestFakeButtonEvent(d, 1, True, 0); pause_ms(60);
    move(655, 270); XTestFakeButtonEvent(d, 1, False, 0); move(855, 310);
    pause_ms(110);
    CHECK(geometry(w).x == 455 && geometry(w).y == 281);
}

static void check_fullscreen(void) {
    Atom above = ATOM("_NET_WM_STATE_ABOVE");
    Window snapped = make_window(); pause_ms(100);
    mod(XK_Left, 1); pause_ms(100);
    CHECK(geometry(snapped).width == 640);
    XChangeProperty(d, w, state, XA_ATOM, 32, PropModeReplace, (unsigned char *)&above, 1);
    send_message(state, 1, fs);
    CHECK(prop(w, state, 0) == above && prop(w, state, 1) == fs);
    XResizeWindow(d, w, 300, 250); pause_ms(90);
    CHECK(geometry(w).width == 1280 && geometry(w).height == 800);
    CHECK(system("xrandr --output screen --off --fb 1024x768") == 0);
    pause_ms(140);
    CHECK(geometry(w).width == 1024 && geometry(w).height == 768);
    CHECK(geometry(snapped).width == 512 && geometry(snapped).height == 742);
    CHECK(system("xrandr --fb 1280x800 --output screen --mode 1280x800") == 0);
    pause_ms(140);
    send_message(state, 0, fs);
    CHECK(prop(w, state, 0) == above && prop(w, state, 1) == None);
    CHECK(geometry(w).width == 400 && geometry(w).height == 260);
}

static void check_panel(void) {
    for (int i = 1; i < 25; i++) w = make_window();
    pause_ms(450);
    minimize();
    mod(XK_m, 0); pause_ms(220);
    Window panel = XGetSelectionOwner(d, ATOM("_NET_SYSTEM_TRAY_S0"));
    XWindowAttributes a = geometry(panel);
    CHECK(a.map_state == IsViewable && a.y >= 0 && a.y + a.height <= 800);
    move(a.x + 110, a.y + a.height - 63);
    for (int i = 0; i < 4; i++) { click(5); pause_ms(65); }
    click(1); pause_ms(70); click(1); pause_ms(250);
    CHECK(geometry(panel).map_state == IsUnmapped);
    CHECK(focus() == w && geometry(w).x < 1280);
}

static void check_screenshot(void) {
    for (int i = 0; i < 3; i++) { key(XK_Print, 1); key(XK_Print, 0); }
    pause_ms(750);
    int count = 0;
    DIR *dir = opendir(getenv("TMPDIR"));
    struct dirent *entry;
    CHECK(dir);
    while ((entry = readdir(dir))) {
        if (!strstr(entry->d_name, ".png")) continue;
        char path[4096], sig[8];
        snprintf(path, sizeof path, "%s/%s", getenv("TMPDIR"), entry->d_name);
        FILE *f = fopen(path, "rb");
        CHECK(f && fread(sig, 1, sizeof sig, f) == sizeof sig);
        CHECK(!memcmp(sig, "\211PNG\r\n\032\n", sizeof sig));
        fclose(f);
        count++;
    }
    closedir(dir);
    CHECK(count == 3);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    test = argv[1];
    d = XOpenDisplay(NULL);
    CHECK(d);
    root = DefaultRootWindow(d);
    active = ATOM("_NET_ACTIVE_WINDOW");
    listed = ATOM("_NET_CLIENT_LIST");
    state = ATOM("_NET_WM_STATE");
    fs = ATOM("_NET_WM_STATE_FULLSCREEN");
    del = ATOM("WM_DELETE_WINDOW");
    Atom cm = ATOM("_NET_WM_CM_S0");
    for (int i = 0; i < 100 && !XGetSelectionOwner(d, cm); i++) pause_ms(20);
    CHECK(XGetSelectionOwner(d, cm));
    move(15, 15); pause_ms(80);
    w = make_window(); pause_ms(150);
    CHECK(focus() == w && geometry(w).x == 440);
    if (!strcmp(test, "focus")) check_focus();
    else if (!strcmp(test, "grab")) check_grab();
    else if (!strcmp(test, "zoom")) check_zoom();
    else if (!strcmp(test, "dialpad")) check_dialpad();
    else if (!strcmp(test, "buttons")) check_buttons();
    else if (!strcmp(test, "wrap")) check_wrap();
    else if (!strcmp(test, "menus")) check_menus();
    else if (!strcmp(test, "workspace")) check_workspace();
    else if (!strcmp(test, "snap")) check_snap();
    else if (!strcmp(test, "drag")) check_drag();
    else if (!strcmp(test, "fullscreen")) check_fullscreen();
    else if (!strcmp(test, "panel")) check_panel();
    else if (!strcmp(test, "screenshot")) check_screenshot();
    else return 2;
    XCloseDisplay(d);
    return 0;
}
