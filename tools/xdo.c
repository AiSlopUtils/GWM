/* Small XTest driver for exercising GWM on a test display. */
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int key(Display *d, const char *name, int down) {
    KeyCode code = XKeysymToKeycode(d, XStringToKeysym(name));
    if (!code) return 0;
    return XTestFakeKeyEvent(d, code, down, 0);
}

int main(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    int i, event, error, major, minor;
    if (!d || !XTestQueryExtension(d, &event, &error, &major, &minor)) {
        fprintf(stderr, "xdo requires an X display with XTest\n");
        return 1;
    }
    for (i = 1; i < argc; i++) {
        const char *op = argv[i];
        if (i + 1 >= argc) goto usage;
        if (!strcmp(op, "move") && i + 2 < argc) {
            XTestFakeMotionEvent(d, DefaultScreen(d), atoi(argv[i+1]), atoi(argv[i+2]), 0);
            i += 2;
        } else if (!strcmp(op, "click")) {
            int b = atoi(argv[++i]);
            if (b < 1 || b > 255) goto usage;
            XTestFakeButtonEvent(d, b, True, 0);
            XTestFakeButtonEvent(d, b, False, 0);
        } else if (!strcmp(op, "key") || !strcmp(op, "down") || !strcmp(op, "up")) {
            const char *name = argv[++i];
            if (strcmp(op, "up") && !key(d, name, True)) goto usage;
            if (strcmp(op, "down") && !key(d, name, False)) goto usage;
        } else if (!strcmp(op, "wait")) {
            XSync(d, False);
            usleep((unsigned)atoi(argv[++i]) * 1000);
        } else goto usage;
    }
    XCloseDisplay(d);
    return 0;
usage:
    fprintf(stderr, "usage: xdo [move X Y | click BUTTON | key/down/up KEYSYM | wait MS] ...\n");
    XCloseDisplay(d);
    return 2;
}
