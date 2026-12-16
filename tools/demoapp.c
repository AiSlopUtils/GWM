/* A single X11 client that reports where clicks actually arrived. */
#include <X11/Xlib.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    Window w;
    Atom close;
    GC gc;
    char label[96] = "Click to display the window coordinates";
    if (!d) { fprintf(stderr, "demoapp cannot open the display\n"); return 1; }
    w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 400, 260, 0, 0, 0x26374b);
    XStoreName(d, w, argc > 1 ? argv[1] : "GWM input demo");
    close = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, w, &close, 1);
    gc = XCreateGC(d, w, 0, NULL);
    XSetForeground(d, gc, WhitePixel(d, DefaultScreen(d)));
    XSelectInput(d, w, ExposureMask | ButtonPressMask);
    XMapWindow(d, w);
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == ClientMessage && (Atom)e.xclient.data.l[0] == close) break;
        if (e.type == ButtonPress) {
            snprintf(label, sizeof label, "Button %u at (%d, %d)",
                     e.xbutton.button, e.xbutton.x, e.xbutton.y);
            puts(label);
            fflush(stdout);
            XClearWindow(d, w);
            XDrawArc(d, w, gc, e.xbutton.x - 5, e.xbutton.y - 5, 10, 10, 0, 360 * 64);
        }
        if (e.type == Expose || e.type == ButtonPress)
            XDrawString(d, w, gc, 12, 20, label, (int)strlen(label));
    }
    XCloseDisplay(d);
    return 0;
}
