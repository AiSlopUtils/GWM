/* GWM (Geo's Window Manager) — an infinite-canvas compositing WM for Xorg.
 *
 * Windows live at coordinates on an unbounded 2D canvas. A viewport
 * (pan offset + zoom factor) decides what you see. Zoom is pure display
 * scaling: the compositor renders window contents scaled like an image,
 * apps never reflow. Input still works at any zoom because the real
 * (server-side) window layout is continuously re-anchored at the pointer:
 * the point under the cursor always maps to the correct in-window pixel,
 * and input only ever happens at the cursor.
 *
 * Default keys (Mod = Super/Windows key):
 *   Mod+Arrows            pan the canvas
 *   Mod+= / Mod+-         zoom in / out (true visual zoom)
 *   Mod+scroll            zoom at cursor
 *   Mod+0                 reset zoom to 100%
 *   Mod+R                 launcher: type a command, Enter to run
 *   Mod+Return            spawn a terminal
 *   Mod+Shift+Left/Right  snap window to left/right half
 *   Mod+Shift+Up          fullscreen (toggle)
 *   Mod+Shift+Down        restore snapped window
 *   Mod+Tab               cycle focus (pans to the window)
 *   Mod+1..9              switch workspace (each keeps its own pan/zoom)
 *   Mod+Shift+1..9        send focused window to workspace
 *   PrintScreen           screenshot active monitor -> TMPDIR or /tmp
 *   Mod+F                 maximize focused window (toggle, = green button)
 *   Mod+Q                 close window
 *   Mod+Shift+E           quit WM
 *   Mod+LeftDrag          move window (drag to screen edge to snap L/R/full)
 *   Mod+RightDrag         resize window
 * Mouse on decorations:
 *   drag title bar        move (release at screen edge to snap L/R/full)
 *   title bar buttons     close, minimize (restore via Mod+M), fullscreen
 *   drag window border    resize (any edge or corner)
 *   drag empty canvas     pan
 * Zoom is permanent: windows are really scaled, so you can interact with
 * everything at any zoom level. Zoom only changes when you ask it to.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xcomposite.h>
#ifndef HAVE_DAMAGE
#define HAVE_DAMAGE 0
#endif
#if HAVE_DAMAGE
#include <X11/extensions/Xdamage.h>
#endif
#ifndef HAVE_IMLIB2
#define HAVE_IMLIB2 0
#endif
#if HAVE_IMLIB2
#include <Imlib2.h>
#endif
#ifndef HAVE_XINERAMA
#define HAVE_XINERAMA 0
#endif
#if HAVE_XINERAMA
#include <X11/extensions/Xinerama.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/stat.h>

#define MOD Mod4Mask
#define BORDER 2
#define TBAR 26                 /* title bar height, world units        */
#define BANDW 8                 /* resize band width, screen px         */
#define MAX_BINS 8192
#define LAUNCHER_W 640
#define LAUNCHER_H 44
#define NOT_W 360               /* battery-warning popup width / height   */
#define NOT_H 68

/* resize edge bits */
#define EDGE_N 1
#define EDGE_S 2
#define EDGE_E 4
#define EDGE_W 8

typedef enum { HIT_NONE = 0, HIT_TITLE, HIT_CLOSE, HIT_MIN, HIT_MAX,
               HIT_RESIZE } Hit;

/* ---- colors (0xRRGGBB), macOS dark-mode look ---- */
#define COL_BG        0x000000
#define COL_DOT       0x2a2f44
#define COL_BORDER    0x4c4c4c  /* hairline outline (unfocused)         */
#define COL_FOCUS     0x4c4c4c  /* hairline outline (focused): same —   */
                                /* focus shows via buttons + title text */
#define COL_TBAR      0x333335  /* unfocused title bar background       */
#define COL_TBARF     0x3a3a3c  /* focused title bar background         */
#define COL_TTEXT     0x767678  /* unfocused title text: dim gray       */
#define COL_TTEXTF    0xb9b9bb  /* focused title text                   */
#define COL_BTN_CLOSE 0xff5f57  /* macOS red                            */
#define COL_BTN_MIN   0xfebc2e  /* macOS yellow                         */
#define COL_BTN_MAX   0x28c840  /* macOS green                          */
#define COL_BTN_IDLE  0x8b8b8b  /* dots on unfocused windows            */
#define COL_GLYPH_CLO 0x7a1d1a  /* x glyph on hover                     */
#define COL_GLYPH_MIN 0x9a6a15  /* minus glyph on hover                 */
#define COL_GLYPH_MAX 0x1d6b27  /* expand glyph on hover                */
#define COL_LBG       0x1f2335
#define COL_LFG       0xc0caf5
#define COL_LHINT     0x565f89
#define COL_LACCENT   0x7aa2f7

typedef enum { SNAP_NONE = 0, SNAP_L, SNAP_R, SNAP_FULL,
               SNAP_TL, SNAP_TR, SNAP_BL, SNAP_BR } Snap;

/* user-configurable (from ~/.config/gwm/config.yml) */
static unsigned long col_bg     = COL_BG;
static unsigned long col_border = COL_BORDER;
static unsigned long col_focus  = COL_FOCUS;
static char autostart_cmds[1024];
static char bg_image[512];      /* wallpaper path; screen-fixed */
static char locker_cmd[256] = "i3lock -c 000000 || slock || xsecurelock";
static char battery_name[64];   /* /sys/class/power_supply entry; ""=auto */
static int bat_warn_pct = 15;   /* warn below this %; 0 = disabled        */

typedef struct Client {
    Window win;
    Window frame;               /* InputOnly window catching decoration
                                 * clicks (title bar + resize bands)     */
    double x, y, w, h;          /* world-space geometry                  */
    double sx, sy, sw, sh;      /* saved geometry for snap restore       */
    Snap snapped;
    int fullscreen;             /* EWMH fullscreen (no decorations)      */
    double fsx, fsy, fsw, fsh;  /* saved geometry for fullscreen restore */
    int mapped;
    int minimized;              /* hidden; restore via task manager      */
    int ws;                     /* workspace this window lives on        */
    int is_or;                  /* override-redirect (menus, tooltips)   */
    int screenspace;            /* rendered in screen coords (launcher)  */
    Pixmap pm;
    Picture pict;
    double pict_zoom;           /* zoom the picture transform was set to */
    int lx, ly, lw, lh;         /* last applied real geometry            */
    int frame_margin;           /* last applied input band in X pixels   */
    unsigned long move_serial;  /* last WM request moving a popup        */
    char title[128];
    char cls[64];               /* WM_CLASS (program name)               */
    pid_t pid;                  /* from _NET_WM_PID, 0 if unknown        */
    unsigned long cpu_ticks;    /* utime+stime at last sample            */
    double cpu_t;               /* time of last sample                   */
    double cpu_pct;
    long rss_kb;
    Pixmap icon_pm;             /* _NET_WM_ICON, scaled ARGB             */
    Picture icon;
#if HAVE_DAMAGE
    Damage damage;
    int damage_pending;
#endif
    struct Client *next;        /* list order == stacking, bottom->top   */
} Client;

static Display *dpy;
static int scr;
static Window root;
static int SW, SH;
static Visual *visual;
static int depth;
static Client *clients;         /* bottom -> top */
static Client *focused;

/* viewport: world coords of screen origin + zoom; t* are animation targets */
static double vx, vy, zoom = 1.0;
static double tvx, tvy, tzoom = 1.0;
static double next_frame;

/* workspaces: each is its own canvas with a remembered view (Mod+1..9) */
#define NWS 9
static int cur_ws;
static double ws_vx[NWS], ws_vy[NWS];
static double ws_zoom[NWS] = { 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static double pcx, pcy;         /* last known pointer position (screen) */

static Pixmap backpm;
static Picture backpict, rootpict;
static Pixmap bgpm;             /* wallpaper, pre-scaled to the screen   */
static Picture bgpict;
static XRenderPictFormat *fmt_rgb, *fmt_argb;
static GC dgc;                  /* decoration GC on the backbuffer       */

/* cursors */
static Cursor cur_norm, cur_move, cur_h, cur_v, cur_nw, cur_ne, cur_sw, cur_se;
static Cursor cur_current;

static int dirty = 1;
#if HAVE_DAMAGE
static int pdirty;                      /* partial repaint pending       */
static int dmgx1, dmgy1, dmgx2, dmgy2;  /* damaged bounding box, scr px  */
#endif
static int running = 1;
static int placement_n;

/* launcher */
#define LHIST_MAX 5              /* recent-commands shown below the input */
#define LAUNCHER_HROWH 26
static Window lwin;
static Client *lclient;
static GC lgc;
static XFontStruct *lfont;
static char ltext[256];
static int lopen;
static char *bins[MAX_BINS];
static int nbins = -1;
static char lhist[LHIST_MAX][256];  /* most-recent-first */
static int lhist_n;
static int lsel = -1;               /* arrow-key-selected history row, -1: input */

static Atom A_WM_PROTOCOLS, A_WM_DELETE, A_WM_STATE, A_WM_TAKE_FOCUS,
            A_NET_SUPPORTING, A_NET_WM_NAME, A_NET_ACTIVE, A_UTF8,
            A_NET_WM_PID, A_NET_WM_ICON, A_NET_SUPPORTED, A_NET_CLIENT_LIST,
            A_NET_WM_STATE, A_NET_WM_STATE_FS, A_GWM_ZOOM;

/* task manager (Super+M) */
#define TM_W 560
#define TM_ROWH 30
#define TM_HDR 40
#define TM_GRAPH 128            /* system cpu/ram/disk/net graph height  */
#define TM_ROWTOP (TM_HDR + TM_GRAPH + 8)
#define TM_ICON 20
#define HIST_MAX 120            /* 2 minutes of 1s samples               */
static Window tmwin;
static Client *tmclient;
static GC tmgc;
static Picture tmpict;
static int tmopen;
static double tm_sampled;
static Client **tm_rows;
static int tm_capacity, tm_nrows, tm_first, tm_visible, tm_rowtop;
static int tm_mx, tm_my;        /* monitor holding the panel */
static Time tm_click_time;
static Window tm_click_win;

/* system-wide cpu/ram/disk/net history for the panel graph */
static double hist_cpu[HIST_MAX], hist_ram[HIST_MAX];
static double hist_dsk[HIST_MAX], hist_net[HIST_MAX];   /* bytes/s */
static int hist_len;
static double sys_sampled;
static unsigned long long cpu_prev_total, cpu_prev_busy;
static unsigned long long dsk_prev, net_prev;           /* byte counters */

/* XEmbed system tray, docked at the bottom of the task manager panel */
#define TRAY_MAX 16
#define TRAY_PX 20
#define TRAY_ROW 34
static Window tray[TRAY_MAX];
static int ntray;
static Atom A_TRAY_SEL, A_TRAY_OPCODE, A_TRAY_ORIENT, A_MANAGER, A_XEMBED;

/* battery-warning popup */
static Window notwin;
static Client *notclient;
static GC notgc;
static double notclose_at;     /* monotonic time to auto-dismiss; 0 = hidden */
static int bat_warned;         /* already warned this discharge cycle */

/* decoration hover state (for macOS-style button glyphs) */
static Client *hover_c;
static Hit hover_hit;

/* drag state */
static int drag_mode;           /* 0 none, 1 move, 2 resize, 3 pan */
static Client *drag_c;
static int drag_sx, drag_sy;    /* pointer at drag start (screen) */
static int drag_edges;          /* EDGE_* bitmask for resize drags */
static unsigned drag_button;
static int drag_moved;
static int ptr_grabbed;         /* we hold an active pointer grab  */
static double drag_wx, drag_wy, drag_ww, drag_wh, drag_vx, drag_vy;

#if HAVE_DAMAGE
static int damage_ev, damage_error;
#endif

/* ------------------------------------------------------------------ */
static int xerror(Display *d, XErrorEvent *e) {
    (void)d;
#if HAVE_DAMAGE
    /* Even a live drawable can disappear between draining events and
     * acknowledging its damage. Subtract is our only Damage operation
     * on a pre-existing ID. */
    if (damage_error && e->error_code == damage_error &&
        e->minor_code == X_DamageSubtract) return 0;
#endif
    if (e->error_code == BadWindow || e->error_code == BadDrawable ||
        e->error_code == BadMatch || e->error_code == BadPixmap ||
        e->error_code == BadAccess)
        return 0; /* windows vanish at any time; ignore */
    fprintf(stderr, "gwm: X error code=%d req=%d minor=%d resource=%lx\n",
            e->error_code, e->request_code, e->minor_code, e->resourceid);
    return 0;
}
static int wm_running_err;
static int xerror_start(Display *d, XErrorEvent *e) {
    (void)d; (void)e;
    wm_running_err = 1;
    return 0;
}

static void spawn(const char *cmd) {
    if (!cmd || !*cmd) return;
    if (fork() == 0) {
        if (dpy) close(ConnectionNumber(dpy));
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- config: ~/.config/gwm/config.yml --------------------------- */
static unsigned long parse_color(const char *s, unsigned long def) {
    char hex[8];
    int n = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '#') s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (n < 7 && ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') ||
                     (*s >= 'A' && *s <= 'F')))
        hex[n++] = *s++;
    hex[n] = 0;
    if (n == 3) {   /* #fff shorthand */
        char e[7] = { hex[0], hex[0], hex[1], hex[1], hex[2], hex[2], 0 };
        return strtoul(e, NULL, 16);
    }
    if (n == 6) return strtoul(hex, NULL, 16);
    return def;
}

static const char *config_default =
    "# GWM configuration\n"
    "\n"
    "# programs launched once at startup, separated by spaces\n"
    "autostart: \"\"\n"
    "\n"
    "# colors, hex (#rgb / #rrggbb)\n"
    "background_color: \"#000000\"\n"
    "border_color: \"#4c4c4c\"\n"
    "focus_color: \"#4c4c4c\"\n"
    "\n"
    "# wallpaper (png/jpg), scaled to cover the screen; stays fixed while\n"
    "# the canvas pans and zooms. Needs a build with libimlib2-dev.\n"
    "background_image: \"\"\n"
    "\n"
    "# screen locker command (Super+L). i3lock recommended:\n"
    "#   sudo apt install i3lock\n"
    "locker: \"i3lock -c 000000 || slock || xsecurelock\"\n"
    "\n"
    "# battery shown in the Super+M panel: a name from\n"
    "# /sys/class/power_supply (e.g. BAT0, BAT1).\n"
    "# Empty = auto-detect the first battery.\n"
    "battery: \"\"\n"
    "\n"
    "# low-battery popup warning threshold (percent). Set to 0 to disable.\n"
    "battery_warn: 15\n";

static void load_config(void) {
    char path[512], line[1280];
    const char *home = getenv("HOME");
    FILE *f;
    if (!home) return;
    snprintf(path, sizeof path, "%s/.config/gwm/config.yml", home);
    f = fopen(path, "r");
    if (!f) {
        char alt[512];
        snprintf(alt, sizeof alt, "%s/.gwm.yml", home);
        f = fopen(alt, "r");
    }
    if (!f) {
        /* legacy location from before the GWM rename */
        char alt[512];
        snprintf(alt, sizeof alt, "%s/.config/infinawm/config.yml", home);
        f = fopen(alt, "r");
    }
    if (!f) {
        /* first run: write a commented default config */
        char dir[512];
        snprintf(dir, sizeof dir, "%s/.config", home);
        mkdir(dir, 0755);
        snprintf(dir, sizeof dir, "%s/.config/gwm", home);
        mkdir(dir, 0755);
        f = fopen(path, "w");
        if (f) { fputs(config_default, f); fclose(f); }
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *p = line, *colon, *key, *val, *end;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#' || *p == '\n') continue;
        colon = strchr(p, ':');
        if (!colon) continue;
        *colon = 0;
        key = p;
        end = colon - 1;
        while (end > key && (*end == ' ' || *end == '\t')) *end-- = 0;
        val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        end = val + strlen(val);
        while (end > val && (end[-1] == '\n' || end[-1] == '\r' ||
                             end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (*val == '"' || *val == '\'') {       /* quoted value */
            char q = *val++;
            char *cq = strchr(val, q);
            if (cq) *cq = 0;
        } else {                                  /* strip trailing comment */
            char *h = strstr(val, " #");
            if (h) { *h = 0;
                end = val + strlen(val);
                while (end > val && (end[-1] == ' ' || end[-1] == '\t'))
                    *--end = 0;
            }
        }
        if (!strcmp(key, "autostart"))
            snprintf(autostart_cmds, sizeof autostart_cmds, "%s", val);
        else if (!strcmp(key, "battery"))
            snprintf(battery_name, sizeof battery_name, "%s", val);
        else if (!strcmp(key, "battery_warn"))
            bat_warn_pct = atoi(val);
        else if (!strcmp(key, "locker") && *val)
            snprintf(locker_cmd, sizeof locker_cmd, "%s", val);
        else if (!strcmp(key, "background_image"))
            snprintf(bg_image, sizeof bg_image, "%s", val);
        else if (!strcmp(key, "background_color"))
            col_bg = parse_color(val, col_bg);
        else if (!strcmp(key, "border_color"))
            col_border = parse_color(val, col_border);
        else if (!strcmp(key, "focus_color"))
            col_focus = parse_color(val, col_focus);
    }
    fclose(f);
}

static XRenderColor rcol(unsigned long c) {
    XRenderColor r;
    r.red   = ((c >> 16) & 0xff) * 0x101;
    r.green = ((c >> 8)  & 0xff) * 0x101;
    r.blue  = (c & 0xff) * 0x101;
    r.alpha = 0xffff;
    return r;
}

/* ---- coordinate transforms ------------------------------------------ */
static double w2sx(double wx_) { return (wx_ - vx) * zoom; }
static double w2sy(double wy_) { return (wy_ - vy) * zoom; }
static double s2wx(double sx_) { return vx + sx_ / zoom; }

/* ---- monitors --------------------------------------------------------- */
#define MON_MAX 16
typedef struct { int x, y, w, h; } Mon;
static Mon mons[MON_MAX];
static int nmons;

static void update_monitors(void) {
    nmons = 0;
#if HAVE_XINERAMA
    {
        int n = 0, i;
        XineramaScreenInfo *si;
        if (XineramaIsActive(dpy) && (si = XineramaQueryScreens(dpy, &n))) {
            for (i = 0; i < n && i < MON_MAX; i++) {
                mons[nmons].x = si[i].x_org;
                mons[nmons].y = si[i].y_org;
                mons[nmons].w = si[i].width;
                mons[nmons].h = si[i].height;
                nmons++;
            }
            XFree(si);
        }
    }
#endif
    if (!nmons) {       /* no Xinerama: one monitor spanning the screen */
        mons[0].x = 0; mons[0].y = 0; mons[0].w = SW; mons[0].h = SH;
        nmons = 1;
    }
}

/* the monitor containing a screen point, or the nearest one */
static Mon *monitor_at(double sx_, double sy_) {
    int i, best = 0;
    double bd = -1.0;
    for (i = 0; i < nmons; i++) {
        double dx = sx_ < mons[i].x ? mons[i].x - sx_ :
                    sx_ >= mons[i].x + mons[i].w ?
                        sx_ - (mons[i].x + mons[i].w - 1) : 0.0;
        double dy = sy_ < mons[i].y ? mons[i].y - sy_ :
                    sy_ >= mons[i].y + mons[i].h ?
                        sy_ - (mons[i].y + mons[i].h - 1) : 0.0;
        double d = dx * dx + dy * dy;
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return &mons[best];
}

/* the monitor a window is (mostly) on, by its rendered center */
static Mon *monitor_of(Client *c) {
    return monitor_at(w2sx(c->x + c->w / 2.0), w2sy(c->y + c->h / 2.0));
}

/* ---- client helpers -------------------------------------------------- */
static Client *find_client(Window w) {
    Client *c;
    for (c = clients; c; c = c->next) if (c->win == w) return c;
    return NULL;
}

static Client *find_by_frame(Window w) {
    Client *c;
    if (!w) return NULL;
    for (c = clients; c; c = c->next) if (c->frame == w) return c;
    return NULL;
}

static void restack_frame(Client *c) {
    XWindowChanges wc;
    if (!c->frame) return;
    wc.sibling = c->win;
    wc.stack_mode = Below;
    XConfigureWindow(dpy, c->frame, CWSibling | CWStackMode, &wc);
}

/* A listed window may be minimized or belong to another workspace. */
static int listed(Client *c) {
    return c->mapped && !c->is_or && !c->screenspace;
}

static int eligible(Client *c) {
    return listed(c) && !c->minimized && c->ws == cur_ws;
}

/* send an ICCCM WM_PROTOCOLS message if the client supports it */
static int send_proto(Client *c, Atom proto) {
    Atom *protos = NULL;
    int n = 0, i, found = 0;
    if (XGetWMProtocols(dpy, c->win, &protos, &n)) {
        for (i = 0; i < n; i++) if (protos[i] == proto) found = 1;
        if (protos) XFree(protos);
    }
    if (found) {
        XEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.xclient.type = ClientMessage;
        ev.xclient.window = c->win;
        ev.xclient.message_type = A_WM_PROTOCOLS;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = (long)proto;
        ev.xclient.data.l[1] = CurrentTime;
        XSendEvent(dpy, c->win, False, NoEventMask, &ev);
    }
    return found;
}

/* EWMH _NET_CLIENT_LIST for taskbars / wmctrl / scripts */
static void update_client_list(void) {
    Window *arr;
    int n = 0;
    Client *c;
    for (c = clients; c; c = c->next)
        if (listed(c)) n++;
    arr = n ? malloc((size_t)n * sizeof *arr) : NULL;
    if (n && !arr) return;
    n = 0;
    for (c = clients; c; c = c->next)
        if (listed(c)) arr[n++] = c->win;
    XChangeProperty(dpy, root, A_NET_CLIENT_LIST, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)arr, n);
    free(arr);
}

static void set_wm_state(Client *c) {
    long state[2] = { c->minimized ? IconicState : NormalState, None };
    XChangeProperty(dpy, c->win, A_WM_STATE, A_WM_STATE, 32, PropModeReplace,
                    (unsigned char *)state, 2);
}

static void free_pict(Client *c) {
    if (c->pict) { XRenderFreePicture(dpy, c->pict); c->pict = 0; }
    if (c->pm)   { XFreePixmap(dpy, c->pm); c->pm = 0; }
}

static void detach(Client *c) {
    Client **p;
    for (p = &clients; *p && *p != c; p = &(*p)->next);
    if (*p) *p = c->next;
    c->next = NULL;
}

static void attach_top(Client *c) {
    Client **p;
    for (p = &clients; *p; p = &(*p)->next);
    *p = c;
    c->next = NULL;
}

/* keep an internal panel (launcher / task manager) above everything, in
 * both server stacking and compositor paint order */
static void raise_panel(Client *pc, Window pw) {
    if (!pc) return;
    detach(pc); attach_top(pc);
    XRaiseWindow(dpy, pw);
}

static void raise_client(Client *c) {
    detach(c); attach_top(c);
    XRaiseWindow(dpy, c->win);
    restack_frame(c);
    if (lopen && c != lclient) raise_panel(lclient, lwin);
    if (tmopen && c != tmclient) raise_panel(tmclient, tmwin);
    if (notclose_at && c != notclient) raise_panel(notclient, notwin);
    dirty = 1;
}

static void focus_client(Client *c) {
    Window active;
    if (c && !eligible(c)) return;
    focused = c;
    if (c) {
        XSetInputFocus(dpy, c->win, RevertToPointerRoot, CurrentTime);
        send_proto(c, A_WM_TAKE_FOCUS);
    } else {
        XSetInputFocus(dpy, root, RevertToPointerRoot, CurrentTime);
    }
    active = c ? c->win : None;
    XChangeProperty(dpy, root, A_NET_ACTIVE, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)&active, 1);
    dirty = 1;
}

static void focus_top(void) {
    Client *c, *top = NULL;
    for (c = clients; c; c = c->next) if (eligible(c)) top = c;
    focus_client(top);
}

/* Real (server-side) geometry. Sizes are always the world size, so window
 * contents NEVER reflow when zooming — the compositor scales the pixels.
 * Positions use a pointer-anchored transform: the real layout is the
 * rendered layout scaled up by 1/zoom about the cursor, which makes the
 * real window point under the cursor coincide exactly with the rendered
 * point under the cursor. Input happens at the cursor, so the mapping is
 * always correct there; everything else may sit (far) offscreen. */
static double anchor_x(void) { return pcx * (1.0 - 1.0 / zoom); }
static double anchor_y(void) { return pcy * (1.0 - 1.0 / zoom); }

/* Match the rounded destination origin used in paint(). XRender samples
 * at pixel centers. Rounding the window offset instead would send the
 * last pixels of each 3x/4x block to the next source pixel. */
static double anchored_origin(double screen_origin, double pointer) {
    return pointer - floor((pointer - round(screen_origin) + 0.5) / zoom);
}

static void apply_geometry(Client *c) {
    int px, py, pw, ph, margin;
    double x, y;
    if (c->screenspace || (c->is_or && !c->mapped)) return;
    margin = c->frame ? (int)lround((BORDER + BANDW) / zoom) : 0;
    x = anchored_origin(w2sx(c->x), pcx);
    y = anchored_origin(w2sy(c->y), pcy);
    /* X11 positions are signed 16-bit, including the invisible input
     * frame. Never let a faraway window wrap back into the viewport. */
    if (c->ws != cur_ws || c->minimized ||
        x < INT16_MIN + margin || y < INT16_MIN + margin + TBAR ||
        x > INT16_MAX || y > INT16_MAX) {
        px = (int)fmin(SW + 128, INT16_MAX);
        py = (int)fmin(SH + 128, INT16_MAX);
    } else {
        px = (int)x;
        py = (int)y;
    }
    pw = (int)fmin(UINT16_MAX, fmax(1.0, lround(c->w)));
    ph = (int)fmin(UINT16_MAX, fmax(1.0, lround(c->h)));
    if (px == c->lx && py == c->ly && pw == c->lw && ph == c->lh &&
        margin == c->frame_margin) return;
    if (pw != c->lw || ph != c->lh) free_pict(c);
    c->lx = px; c->ly = py; c->lw = pw; c->lh = ph;
    if (c->is_or) c->move_serial = NextRequest(dpy);
    XMoveResizeWindow(dpy, c->win, px, py, (unsigned)pw, (unsigned)ph);
    if (c->frame) {
        c->frame_margin = margin;
        XMoveResizeWindow(dpy, c->frame, px - margin, py - TBAR - margin,
                          (unsigned)fmin(UINT16_MAX, pw + 2 * margin),
                          (unsigned)fmin(UINT16_MAX, ph + TBAR + 2 * margin));
    }
}

static void update_button_grabs(void);
static void apply_all_geometry(void) {
    Client *c;
    update_button_grabs();
    for (c = clients; c; c = c->next) apply_geometry(c);
}

/* ---- viewport -------------------------------------------------------- */
static void set_zoom_at(double nz, double ax, double ay) {
    double wx_, wy_;
    if (nz < 0.1) nz = 0.1;
    if (nz > 4.0) nz = 4.0;
    if (nz > 1.001) {
        /* past 100%, zoom moves in whole steps (100/200/300/400%) so the
         * magnification is exact pixel-doubling and text stays sharp */
        if (nz > tzoom)      nz = floor(tzoom + 1.0001);
        else if (nz < tzoom) nz = ceil(tzoom - 1.0001);
        if (nz < 1.0) nz = 1.0;
        if (nz > 4.0) nz = 4.0;
    } else if (fabs(nz - 1.0) < 0.07) {
        nz = 1.0;                          /* snap to 100% near 1 */
    }
    if (tzoom == 1.0 && nz != 1.0) {
        /* the pointer isn't polled while at 100%: refresh the anchor
         * before the real layout starts depending on it */
        Window qr, qw; int qx, qy, qwx, qwy; unsigned qm;
        if (XQueryPointer(dpy, root, &qr, &qw, &qx, &qy, &qwx, &qwy, &qm)) {
            pcx = qx; pcy = qy;
        }
    }
    /* keep world point under anchor (screen coords, at target view) fixed */
    wx_ = tvx + ax / tzoom;
    wy_ = tvy + ay / tzoom;
    tzoom = nz;
    tvx = wx_ - ax / tzoom;
    tvy = wy_ - ay / tzoom;
    dirty = 1;
}

static void zoom_step_at(int in, double x, double y) {
    set_zoom_at(in ? tzoom * 1.15 : tzoom / 1.15, x, y);
}

static void pan(double dx, double dy) {       /* screen-px amounts */
    tvx += dx / tzoom;
    tvy += dy / tzoom;
    dirty = 1;
}

static void fly_to(Client *c) {
    /* pan (at the current zoom) so the window is centered */
    tvx = c->x + c->w / 2.0 - SW / (2.0 * tzoom);
    tvy = c->y + c->h / 2.0 - SH / (2.0 * tzoom);
    focus_client(c);
    raise_client(c);
}

static int step_animation(void) {
    double f = 0.35, eps = 0.5, now;
    int moving = fabs(vx - tvx) * zoom > eps || fabs(vy - tvy) * zoom > eps ||
                 fabs(zoom - tzoom) > 0.002;
    if (!moving) {
        next_frame = 0;
        if (vx != tvx || vy != tvy || zoom != tzoom) {
            vx = tvx; vy = tvy; zoom = tzoom;
            apply_all_geometry();
            dirty = 1;
        }
        return 0;
    }
    /* Moving X windows with each rendered frame generates ConfigureNotify
     * traffic. Those wakeups must not accelerate the animation. */
    now = now_s();
    if (now < next_frame) return 1;
    next_frame = now + 0.016;
    vx += (tvx - vx) * f;
    vy += (tvy - vy) * f;
    zoom += (tzoom - zoom) * f;
    apply_all_geometry();
    dirty = 1;
    return 1;
}

/* ---- snapping -------------------------------------------------------- */
static void set_fullscreen(Client *c, int on);

typedef struct { double x, y, z; } View;

static View workspace_view(int ws) {
    if (ws == cur_ws) return (View){ tvx, tvy, tzoom };
    return (View){ ws_vx[ws], ws_vy[ws], ws_zoom[ws] };
}

/* Reapply a layout without toggling it or overwriting restore geometry.
 * Inactive workspaces have their own viewport and scale. */
static void fit_monitor(Client *c, Mon *m) {
    View v = workspace_view(c->ws);
    Snap mode = c->snapped;
    double w = m->w / v.z, h = m->h / v.z;
    c->x = v.x + m->x / v.z;
    c->y = v.y + m->y / v.z;
    if (!c->fullscreen) {
        if (mode != SNAP_FULL) w /= 2;
        if (mode == SNAP_TL || mode == SNAP_TR ||
            mode == SNAP_BL || mode == SNAP_BR) h /= 2;
        if (mode == SNAP_R || mode == SNAP_TR || mode == SNAP_BR) c->x += w;
        if (mode == SNAP_BL || mode == SNAP_BR) c->y += h;
        c->y += TBAR;
        h -= TBAR;
    }
    c->w = fmax(1, w);
    c->h = fmax(1, h);
}

static void refit_client(Client *c) {
    View v = workspace_view(c->ws);
    Mon *m = monitor_at((c->x + c->w / 2 - v.x) * v.z,
                        (c->y + c->h / 2 - v.y) * v.z);
    fit_monitor(c, m);
}

static void snap_client(Client *c, Snap mode) {
    Mon *m;
    if (!c || !eligible(c)) return;
    m = monitor_of(c);
    if (c->fullscreen) set_fullscreen(c, 0);
    if (mode == SNAP_FULL && c->snapped == SNAP_FULL) mode = SNAP_NONE;
    if (mode == SNAP_NONE) {
        if (!c->snapped) return;
        c->x = c->sx; c->y = c->sy; c->w = c->sw; c->h = c->sh;
        c->snapped = SNAP_NONE;
    } else {
        if (!c->snapped) {
            c->sx = c->x; c->sy = c->y; c->sw = c->w; c->sh = c->h;
        }
        c->snapped = mode;
        fit_monitor(c, m);
    }
    apply_geometry(c);
    dirty = 1;
}

/* ---- window management ---------------------------------------------- */
static void send_configure(Client *c);

/* _NET_WM_STATE is a set. Preserve every atom we do not own. */
static int fullscreen_property(Window w, int change) {
    Atom type;
    int format, found = 0;
    unsigned long n, after, i, kept = 0;
    unsigned char *data = NULL;
    Atom *atoms;
    if (XGetWindowProperty(dpy, w, A_NET_WM_STATE, 0, 0x1fffffffL,
                           False, XA_ATOM, &type, &format, &n, &after,
                           &data) != Success) return 0;
    atoms = (Atom *)data;
    if (type == XA_ATOM && format == 32) {
        for (i = 0; i < n; i++) {
            if (atoms[i] == A_NET_WM_STATE_FS) found = 1;
            else atoms[kept++] = atoms[i];
        }
    }
    if (change > 0 && !found) {
        XChangeProperty(dpy, w, A_NET_WM_STATE, XA_ATOM, 32,
                        type == XA_ATOM && format == 32 ? PropModeAppend : PropModeReplace,
                        (unsigned char *)&A_NET_WM_STATE_FS, 1);
    } else if (change < 0 && found) {
        if (kept)
            XChangeProperty(dpy, w, A_NET_WM_STATE, XA_ATOM, 32,
                            PropModeReplace, data, (int)kept);
        else XDeleteProperty(dpy, w, A_NET_WM_STATE);
    }
    if (data) XFree(data);
    return found;
}

static void set_fullscreen(Client *c, int on) {
    if (!c || c->is_or || c->screenspace || c->fullscreen == !!on) return;
    if (on) {
        c->fsx = c->x; c->fsy = c->y; c->fsw = c->w; c->fsh = c->h;
        c->fullscreen = 1;
        refit_client(c);
        if (c->frame) XUnmapWindow(dpy, c->frame);
        if (eligible(c)) raise_client(c);
    } else {
        c->x = c->fsx; c->y = c->fsy; c->w = c->fsw; c->h = c->fsh;
        c->fullscreen = 0;
        if (c->snapped) refit_client(c);
        if (c->frame && eligible(c)) {
            XMapWindow(dpy, c->frame);
            restack_frame(c);
        }
    }
    fullscreen_property(c->win, on ? 1 : -1);
    apply_geometry(c);
    send_configure(c);
    dirty = 1;
}

static void update_title(Client *c) {
    XTextProperty tp;
    char *nm = NULL;
    c->title[0] = 0;
    /* prefer UTF-8 _NET_WM_NAME, fall back to legacy WM_NAME */
    if (XGetTextProperty(dpy, c->win, &tp, A_NET_WM_NAME) &&
        tp.value && tp.nitems) {
        int len = tp.nitems < sizeof c->title - 1 ? (int)tp.nitems
                                                  : (int)sizeof c->title - 1;
        memcpy(c->title, tp.value, (size_t)len);
        c->title[len] = 0;
        XFree(tp.value);
    }
    if (!c->title[0] && XFetchName(dpy, c->win, &nm) && nm) {
        snprintf(c->title, sizeof c->title, "%s", nm);
        XFree(nm);
    }
    if (!c->title[0]) snprintf(c->title, sizeof c->title, "window");
    dirty = 1;
}

static void manage(Window w, XWindowAttributes *wa) {
    Client *c;
    int want_fs = 0;
    if (find_client(w) || w == lwin || w == tmwin || w == notwin || w == backpm) return;
    c = calloc(1, sizeof(Client));
    if (!c) return;
    c->win = w;
    c->is_or = wa->override_redirect;
    c->ws = cur_ws;
    c->lx = c->ly = c->lw = c->lh = -1;
    if (!c->is_or) {
        double vw = SW / tzoom, vh = SH / tzoom;
        /* app pixels == world units; content is never rescaled by zoom */
        c->w = wa->width  > 1 ? wa->width  : 640;
        c->h = wa->height > 1 ? wa->height : 480;
        if (c->w > vw) c->w = vw;
        if (c->h > vh - TBAR) c->h = vh - TBAR;
        c->x = tvx + (vw - c->w) / 2.0 + (placement_n % 7) * 36;
        c->y = tvy + TBAR + (vh - TBAR - c->h) / 2.0 + (placement_n % 7) * 28;
        placement_n++;
        {
            /* dialogs: center over the window they belong to */
            Window tr = None;
            Client *p;
            if (XGetTransientForHint(dpy, w, &tr) && tr &&
                (p = find_client(tr)) && !p->screenspace) {
                c->x = p->x + (p->w - c->w) / 2.0;
                c->y = p->y + (p->h - c->h) / 2.0;
                if (c->y < p->y + TBAR) c->y = p->y + TBAR;
            }
        }
        update_title(c);
        {
            /* program identity for the task manager */
            Atom rt; int fmt2; unsigned long n2, after2;
            unsigned char *d = NULL;
            XClassHint ch; memset(&ch, 0, sizeof ch);
            if (XGetWindowProperty(dpy, w, A_NET_WM_PID, 0, 1, False,
                                   XA_CARDINAL, &rt, &fmt2, &n2, &after2,
                                   &d) == Success && d) {
                if (n2 && fmt2 == 32) c->pid = (pid_t)*(unsigned long *)d;
                XFree(d);
            }
            if (XGetClassHint(dpy, w, &ch)) {
                if (ch.res_class) {
                    snprintf(c->cls, sizeof c->cls, "%s", ch.res_class);
                    XFree(ch.res_class);
                }
                if (ch.res_name) XFree(ch.res_name);
            }
        }
        want_fs = fullscreen_property(w, 0);
        {
            XSetWindowAttributes fa;
            fa.override_redirect = True;
            c->frame = XCreateWindow(dpy, root, 0, 0, 1, 1, 0, 0, InputOnly,
                                     CopyFromParent, CWOverrideRedirect, &fa);
            XSelectInput(dpy, c->frame, ButtonPressMask | ButtonReleaseMask |
                                        PointerMotionMask | EnterWindowMask |
                                        LeaveWindowMask);
        }
        XSelectInput(dpy, w, EnterWindowMask | StructureNotifyMask |
                             PropertyChangeMask);
        XGrabButton(dpy, Button1, AnyModifier, w, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
        apply_geometry(c);
        send_configure(c);
    }
#if HAVE_DAMAGE
    c->damage = XDamageCreate(dpy, w, XDamageReportNonEmpty);
#endif
    attach_top(c);
    if (want_fs) set_fullscreen(c, 1);
    dirty = 1;
}

static void free_icon(Client *c);   /* fwd */
static void draw_tm(void);

static void unmanage(Client *c) {
    free_pict(c);
    free_icon(c);
    if (c->frame) { XDestroyWindow(dpy, c->frame); c->frame = 0; }
    /* Called on DestroyNotify. The server destroyed the window's
     * Damage object along with its drawable. */
    detach(c);
    if (lclient == c) lclient = NULL;
    if (hover_c == c) { hover_c = NULL; hover_hit = HIT_NONE; }
    if (drag_c == c) {
        if (ptr_grabbed) XUngrabPointer(dpy, CurrentTime);
        ptr_grabbed = 0; drag_c = NULL; drag_mode = 0;
    }
    if (focused == c) focus_top();
    if (listed(c)) update_client_list();
    free(c);
    if (tmopen) draw_tm();
    dirty = 1;
}

static void close_client(Client *c) {
    if (!c) return;
    if (!send_proto(c, A_WM_DELETE))
        XKillClient(dpy, c->win);
}

/* ICCCM: tell the client where it ended up, even if nothing changed —
 * GTK apps wait for this after a ConfigureRequest. */
static void send_configure(Client *c) {
    XConfigureEvent ce;
    memset(&ce, 0, sizeof ce);
    ce.type = ConfigureNotify;
    ce.display = dpy;
    ce.event = c->win;
    ce.window = c->win;
    ce.x = c->lx; ce.y = c->ly;
    ce.width = c->lw > 0 ? c->lw : (int)c->w;
    ce.height = c->lh > 0 ? c->lh : (int)c->h;
    ce.border_width = 0;
    ce.above = None;
    ce.override_redirect = False;
    XSendEvent(dpy, c->win, False, StructureNotifyMask, (XEvent *)&ce);
}

static Client *client_at(double sx_, double sy_) {
    /* topmost client whose RENDERED rect (incl. title bar) contains point */
    Client *c, *hit = NULL;
    for (c = clients; c; c = c->next) {
        double rx, ry, rw, rh;
        if (!c->mapped || c->screenspace || c->is_or || c->minimized ||
            c->ws != cur_ws)
            continue;
        rx = w2sx(c->x); ry = w2sy(c->y) - TBAR * zoom;
        rw = c->w * zoom; rh = c->h * zoom + TBAR * zoom;
        if (sx_ >= rx && sx_ < rx + rw && sy_ >= ry && sy_ < ry + rh) hit = c;
    }
    return hit;
}

/* traffic-light geometry, shared by hit-testing and drawing.
 * macOS proportions: tight dots on the left of the title bar. */
static int buttons_visible(int width, int tb) {
    return tb >= 8 && width > 3 * tb;
}

static int btn_d(int tb) {
    int d = (int)(tb * 0.46);
    return d < 6 ? 6 : d;
}
static int btn_x(int rx, int tb, int i) {
    int d = btn_d(tb);
    return rx + (int)(d * 0.7) + i * (int)(d * 1.6);
}

/* classify a screen point against one client's decorations. The InputOnly
 * frame window already resolved the stacking, so no scan is needed. */
static Hit decor_zone(Client *c, int sx_, int sy_, int *edges) {
    int rx = (int)lround(w2sx(c->x));
    int ry = (int)lround(w2sy(c->y));
    int rw = (int)lround(c->w * zoom);
    int rh = (int)lround(c->h * zoom);
    int tb = (int)fmax(2.0, lround(TBAR * zoom));
    int by = ry - tb;
    int e = 0;
    *edges = 0;
    /* title bar; buttons on the left like macOS:
     * [close][minimize][fullscreen] */
    if (sx_ >= rx - BORDER && sx_ < rx + rw + BORDER && sy_ >= by && sy_ < ry) {
        if (buttons_visible(rw, tb)) {
            int d = btn_d(tb), pad = (int)(d * 0.3), i;
            for (i = 0; i < 3; i++) {
                int bx = btn_x(rx, tb, i);
                if (sx_ >= bx - pad && sx_ < bx + d + pad)
                    return (Hit)(HIT_CLOSE + i);
            }
        }
        return HIT_TITLE;
    }
    /* otherwise: resize bands around the frame */
    if (sx_ <  rx)            e |= EDGE_W;
    if (sx_ >= rx + rw)       e |= EDGE_E;
    if (sy_ <  by)            e |= EDGE_N;
    if (sy_ >= ry + rh)       e |= EDGE_S;
    /* widen corner grips */
    if ((e & (EDGE_E | EDGE_W)) && !(e & (EDGE_N | EDGE_S))) {
        if (sy_ < by + 18) e |= EDGE_N;
        else if (sy_ >= ry + rh - 18) e |= EDGE_S;
    }
    if ((e & (EDGE_N | EDGE_S)) && !(e & (EDGE_E | EDGE_W))) {
        if (sx_ < rx + 18) e |= EDGE_W;
        else if (sx_ >= rx + rw - 18) e |= EDGE_E;
    }
    if (e) { *edges = e; return HIT_RESIZE; }
    return HIT_NONE;
}

static Cursor edge_cursor(int e) {
    int h = (e & (EDGE_E | EDGE_W)) != 0, v = (e & (EDGE_N | EDGE_S)) != 0;
    if (h && v) {
        if ((e & EDGE_N) && (e & EDGE_W)) return cur_nw;
        if ((e & EDGE_N) && (e & EDGE_E)) return cur_ne;
        if ((e & EDGE_S) && (e & EDGE_W)) return cur_sw;
        return cur_se;
    }
    return h ? cur_h : cur_v;
}

static Client *next_client(Client *c) {
    Client *i;
    for (i = c ? c->next : clients; i; i = i->next)
        if (eligible(i)) return i;
    for (i = clients; i && i != c; i = i->next)
        if (eligible(i)) return i;
    return (c && eligible(c)) ? c : NULL;
}

/* ---- compositor ------------------------------------------------------ */
static void make_backbuffer(void) {
    if (backpict) XRenderFreePicture(dpy, backpict);
    if (backpm) XFreePixmap(dpy, backpm);
    backpm = XCreatePixmap(dpy, root, (unsigned)SW, (unsigned)SH, (unsigned)depth);
    backpict = XRenderCreatePicture(dpy, backpm, fmt_rgb, 0, NULL);
}

/* ---- anti-aliased title-bar buttons ----------------------------------- */
/* XFillArc gives chunky aliased circles. Instead, rasterize A8 coverage
 * masks on the CPU with 4x4 supersampling (cached per size) and let
 * XRender composite solid color through them: smooth macOS-style dots
 * at any zoom. */
enum { BM_DISC, BM_X, BM_MINUS, BM_EXPAND, BM_NKIND };
#define BTN_CACHE 10
static struct { int d; Picture pict; } btn_cache[BM_NKIND][BTN_CACHE];
static int btn_cache_pos[BM_NKIND];

static int bm_inside(int kind, double x, double y, double d) {
    double r = d / 2.0;
    switch (kind) {
    case BM_DISC:
        return (x - r) * (x - r) + (y - r) * (y - r) <= r * r;
    case BM_X: {                    /* close glyph: two diagonal strokes */
        double in = d * 0.30, w = d * 0.075 > 0.7 ? d * 0.075 : 0.7;
        if (x < in || x > d - in || y < in || y > d - in) return 0;
        return fabs(x - y) <= w || fabs(d - x - y) <= w;
    }
    case BM_MINUS: {                /* minimize glyph: horizontal bar */
        double in = d * 0.26, w = d * 0.075 > 0.7 ? d * 0.075 : 0.7;
        return x >= in && x <= d - in && fabs(y - r) <= w;
    }
    case BM_EXPAND: {               /* zoom glyph: two facing triangles */
        double in = d * 0.28, s = d - 2.0 * in, g = d * 0.10;
        if (x >= in && y >= in && (x - in) + (y - in) <= s - g)
            return 1;               /* upper-left triangle */
        return x <= d - in && y <= d - in &&
               (d - in - x) + (d - in - y) <= s - g;
    }
    }
    return 0;
}

static Picture btn_mask(int kind, int d) {
    int i, x, y, sx_, sy_;
    unsigned char *data;
    XImage *xi;
    Pixmap pm;
    Picture pict;
    GC gc;
    for (i = 0; i < BTN_CACHE; i++)
        if (btn_cache[kind][i].d == d) return btn_cache[kind][i].pict;
    data = malloc((size_t)d * d);
    if (!data) return None;
    for (y = 0; y < d; y++)
        for (x = 0; x < d; x++) {
            int cov = 0;
            for (sy_ = 0; sy_ < 4; sy_++)
                for (sx_ = 0; sx_ < 4; sx_++)
                    cov += bm_inside(kind, x + (sx_ + 0.5) / 4.0,
                                     y + (sy_ + 0.5) / 4.0, d);
            data[y * d + x] = (unsigned char)(cov * 255 / 16);
        }
    pm = XCreatePixmap(dpy, root, (unsigned)d, (unsigned)d, 8);
    xi = XCreateImage(dpy, visual, 8, ZPixmap, 0, (char *)data,
                      (unsigned)d, (unsigned)d, 8, d);
    gc = XCreateGC(dpy, pm, 0, NULL);
    XPutImage(dpy, pm, gc, xi, 0, 0, 0, 0, (unsigned)d, (unsigned)d);
    XFreeGC(dpy, gc);
    XDestroyImage(xi);              /* frees data too */
    pict = XRenderCreatePicture(dpy, pm,
                                XRenderFindStandardFormat(dpy, PictStandardA8),
                                0, NULL);
    XFreePixmap(dpy, pm);           /* the picture keeps a reference */
    i = btn_cache_pos[kind]++ % BTN_CACHE;
    if (btn_cache[kind][i].pict)
        XRenderFreePicture(dpy, btn_cache[kind][i].pict);
    btn_cache[kind][i].d = d;
    btn_cache[kind][i].pict = pict;
    return pict;
}

static Picture solid_pict(unsigned long rgb) {
    static struct { unsigned long rgb; Picture pict; } cache[12];
    static int pos;
    int i;
    XRenderColor col;
    for (i = 0; i < 12; i++)
        if (cache[i].pict && cache[i].rgb == rgb) return cache[i].pict;
    col = rcol(rgb);
    i = pos++ % 12;
    if (cache[i].pict) XRenderFreePicture(dpy, cache[i].pict);
    cache[i].rgb = rgb;
    cache[i].pict = XRenderCreateSolidFill(dpy, &col);
    return cache[i].pict;
}

static unsigned long dim_rgb(unsigned long c, double f) {
    unsigned r = (unsigned)(((c >> 16) & 0xff) * f);
    unsigned g = (unsigned)(((c >> 8) & 0xff) * f);
    unsigned b = (unsigned)((c & 0xff) * f);
    return (unsigned long)(r << 16 | g << 8 | b);
}

static unsigned long bright_rgb(unsigned long c, double f) {
    unsigned r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
    r += (unsigned)((255 - r) * f);
    g += (unsigned)((255 - g) * f);
    b += (unsigned)((255 - b) * f);
    return (unsigned long)(r << 16 | g << 8 | b);
}

/* one traffic light: darker rim ring + face disc (+ hover glyph).
 * `hot` lightens the face of the button directly under the pointer. */
static void draw_btn(int x, int y, int d, unsigned long face, int hot,
                     int glyph, unsigned long glyph_rgb) {
    Picture m = btn_mask(BM_DISC, d);
    if (!m) return;
    if (hot) face = bright_rgb(face, 0.25);
    XRenderComposite(dpy, PictOpOver, solid_pict(dim_rgb(face, 0.72)), m,
                     backpict, 0, 0, 0, 0, x, y, (unsigned)d, (unsigned)d);
    if (d > 4 && (m = btn_mask(BM_DISC, d - 2)))
        XRenderComposite(dpy, PictOpOver, solid_pict(face), m, backpict,
                         0, 0, 0, 0, x + 1, y + 1,
                         (unsigned)(d - 2), (unsigned)(d - 2));
    if (glyph >= 0 && (m = btn_mask(glyph, d)))
        XRenderComposite(dpy, PictOpOver, solid_pict(glyph_rgb), m, backpict,
                         0, 0, 0, 0, x, y, (unsigned)d, (unsigned)d);
}

/* load the wallpaper (if configured) and pre-scale it to cover the screen.
 * It is drawn in screen space, so it never moves with the canvas. */
static void load_wallpaper(void) {
    if (bgpict) { XRenderFreePicture(dpy, bgpict); bgpict = 0; }
    if (bgpm)   { XFreePixmap(dpy, bgpm); bgpm = 0; }
    if (!bg_image[0]) return;
#if HAVE_IMLIB2
    {
        char path[600];
        Imlib_Image im;
        int iw, ih, has_a;
        uint32_t *data, *buf;
        long npx, p;
        Pixmap spm;
        Picture spict;
        GC g32;
        XImage *img;
        XTransform t;
        double s;
        int mi;

        if (bg_image[0] == '~' && bg_image[1] == '/' && getenv("HOME"))
            snprintf(path, sizeof path, "%s/%s", getenv("HOME"), bg_image + 2);
        else
            snprintf(path, sizeof path, "%s", bg_image);
        im = imlib_load_image(path);
        if (!im) {
            fprintf(stderr, "gwm: cannot load wallpaper %s\n", path);
            return;
        }
        imlib_context_set_image(im);
        iw = imlib_image_get_width();
        ih = imlib_image_get_height();
        has_a = imlib_image_has_alpha();
        data = (uint32_t *)imlib_image_get_data_for_reading_only();
        if (!data || iw < 1 || ih < 1) { imlib_free_image(); return; }
        npx = (long)iw * ih;
        buf = malloc((size_t)npx * 4);
        if (!buf) { imlib_free_image(); return; }
        for (p = 0; p < npx; p++) {
            uint32_t v = data[p];
            uint32_t a = has_a ? v >> 24 : 0xff;
            uint32_t r = (v >> 16) & 0xff, g = (v >> 8) & 0xff, b = v & 0xff;
            buf[p] = (a << 24) | ((r * a / 255) << 16) |
                     ((g * a / 255) << 8) | (b * a / 255);
        }
        imlib_free_image();

        spm = XCreatePixmap(dpy, root, (unsigned)iw, (unsigned)ih, 32);
        g32 = XCreateGC(dpy, spm, 0, NULL);
        img = XCreateImage(dpy, visual, 32, ZPixmap, 0, (char *)buf,
                           (unsigned)iw, (unsigned)ih, 32, 0);
        if (img) {
            XPutImage(dpy, spm, g32, img, 0, 0, 0, 0,
                      (unsigned)iw, (unsigned)ih);
            XDestroyImage(img);   /* frees buf */
        } else free(buf);
        XFreeGC(dpy, g32);
        spict = XRenderCreatePicture(dpy, spm, fmt_argb, 0, NULL);

        bgpm = XCreatePixmap(dpy, root, (unsigned)SW, (unsigned)SH,
                             (unsigned)depth);
        bgpict = XRenderCreatePicture(dpy, bgpm, fmt_rgb, 0, NULL);
        {
            XRenderColor bgc = rcol(col_bg);
            XRenderFillRectangle(dpy, PictOpSrc, bgpict, &bgc, 0, 0,
                                 (unsigned)SW, (unsigned)SH);
        }
        /* duplicate the wallpaper on every monitor: scale to cover each
         * monitor's rect, centered (crop the overflow axis) */
        for (mi = 0; mi < nmons; mi++) {
            Mon *m = &mons[mi];
            s = (double)m->w / iw;
            if ((double)m->h / ih > s) s = (double)m->h / ih;
            memset(&t, 0, sizeof t);
            t.matrix[0][0] = XDoubleToFixed(1.0 / s);
            t.matrix[1][1] = XDoubleToFixed(1.0 / s);
            t.matrix[0][2] = XDoubleToFixed((iw - m->w / s) / 2.0);
            t.matrix[1][2] = XDoubleToFixed((ih - m->h / s) / 2.0);
            t.matrix[2][2] = XDoubleToFixed(1.0);
            XRenderSetPictureTransform(dpy, spict, &t);
            XRenderSetPictureFilter(dpy, spict, FilterBilinear, NULL, 0);
            XRenderComposite(dpy, PictOpOver, spict, None, bgpict,
                             0, 0, 0, 0, m->x, m->y,
                             (unsigned)m->w, (unsigned)m->h);
        }
        XRenderFreePicture(dpy, spict);
        XFreePixmap(dpy, spm);
    }
#else
    fprintf(stderr, "gwm: built without Imlib2; "
                    "background_image ignored (apt install libimlib2-dev)\n");
#endif
}

static void ensure_pict(Client *c) {
    XWindowAttributes wa;
    XRenderPictFormat *f;
    XRenderPictureAttributes pa;
    if (c->pict || !c->mapped) return;
    if (!XGetWindowAttributes(dpy, c->win, &wa)) return;
    if (wa.class == InputOnly || wa.map_state != IsViewable) return;
    f = XRenderFindVisualFormat(dpy, wa.visual);
    if (!f) f = fmt_rgb;
    c->pm = XCompositeNameWindowPixmap(dpy, c->win);
    if (!c->pm) return;
    pa.subwindow_mode = IncludeInferiors;
    c->pict = XRenderCreatePicture(dpy, c->pm, f, CPSubwindowMode, &pa);
    c->pict_zoom = -1;
}

static void set_pict_zoom(Client *c, double z) {
    XTransform t;
    if (!c->pict || c->pict_zoom == z) return;
    memset(&t, 0, sizeof t);
    t.matrix[0][0] = XDoubleToFixed(1.0 / z);
    t.matrix[1][1] = XDoubleToFixed(1.0 / z);
    t.matrix[2][2] = XDoubleToFixed(1.0);
    XRenderSetPictureTransform(dpy, c->pict, &t);
    /* zoom-out: bilinear (smooth shrink). Integer zoom-in: nearest, i.e.
     * exact pixel-doubling with sharp edges. Transients: bilinear. */
    XRenderSetPictureFilter(dpy, c->pict,
                            (z > 0.999 && fabs(z - nearbyint(z)) < 0.01)
                                ? FilterNearest : FilterBilinear,
                            NULL, 0);
    c->pict_zoom = z;
}

static void paint(void) {
    XRenderColor col;
    Client *c;
    double spacing;
    int clx1 = 0, cly1 = 0, clx2 = SW, cly2 = SH, partial = 0;

#if HAVE_DAMAGE
    /* app-content damage only (typing, scrolling): repaint just the
     * damaged box instead of the whole screen */
    if (!dirty && pdirty) {
        clx1 = dmgx1 > 0 ? dmgx1 : 0;
        cly1 = dmgy1 > 0 ? dmgy1 : 0;
        clx2 = dmgx2 < SW ? dmgx2 : SW;
        cly2 = dmgy2 < SH ? dmgy2 : SH;
        if (clx2 <= clx1 || cly2 <= cly1) { pdirty = 0; return; }
        partial = clx1 > 0 || cly1 > 0 || clx2 < SW || cly2 < SH;
    }
    pdirty = 0;
#endif
    if (partial) {
        XRectangle r;
        r.x = (short)clx1; r.y = (short)cly1;
        r.width  = (unsigned short)(clx2 - clx1);
        r.height = (unsigned short)(cly2 - cly1);
        XRenderSetPictureClipRectangles(dpy, backpict, 0, 0, &r, 1);
        if (dgc) XSetClipRectangles(dpy, dgc, 0, 0, &r, 1, Unsorted);
    }

    if (bgpict) {
        /* wallpaper: screen-fixed, the canvas moves over it */
        XRenderComposite(dpy, PictOpSrc, bgpict, None, backpict,
                         0, 0, 0, 0, 0, 0, (unsigned)SW, (unsigned)SH);
    } else {
        col = rcol(col_bg);
        XRenderFillRectangle(dpy, PictOpSrc, backpict, &col, 0, 0,
                             (unsigned)SW, (unsigned)SH);
    }

    /* canvas dot grid so panning/zoom is visible (color background only) */
    spacing = 96.0 * zoom;
    if (!bgpict && spacing >= 14.0) {
        double ox = fmod(-vx * zoom, spacing); if (ox < 0) ox += spacing;
        double oy = fmod(-vy * zoom, spacing); if (oy < 0) oy += spacing;
        double X, Y;
        col = rcol(COL_DOT);
        for (Y = oy; Y < cly2; Y += spacing) {
            if (Y + 2 < cly1) continue;
            for (X = ox; X < clx2; X += spacing) {
                if (X + 2 < clx1) continue;
                XRenderFillRectangle(dpy, PictOpSrc, backpict, &col,
                                     (int)X, (int)Y, 2, 2);
            }
        }
    }

    for (c = clients; c; c = c->next) {
        int rx, ry, rw, rh;
        if (!c->mapped) continue;
        if (!c->screenspace && (c->ws != cur_ws || c->minimized)) continue;
        if (c->screenspace) {
            rx = c->lx; ry = c->ly; rw = c->lw; rh = c->lh;
        } else {
            rx = (int)lround(w2sx(c->x));
            ry = (int)lround(w2sy(c->y));
            rw = (int)fmax(1.0, lround(c->w * zoom));
            rh = (int)fmax(1.0, lround(c->h * zoom));
        }
        if (rx + rw + BORDER < clx1 || ry + rh + BORDER < cly1 ||
            rx - BORDER > clx2 || ry - TBAR * zoom - BORDER > cly2)
            continue;
        ensure_pict(c);
        if (!c->pict) continue;
        /* window pixmaps are world-sized; scale them by the animated zoom */
        set_pict_zoom(c, c->screenspace ? 1.0 : zoom);
        if (!c->is_or && !c->screenspace && !c->fullscreen) {
            int tb = (int)fmax(2.0, lround(TBAR * zoom));
            int by = ry - tb;
            int focusedc = (c == focused);
            /* frame (border ring + title bar background) */
            col = rcol(focusedc ? col_focus : col_border);
            XRenderFillRectangle(dpy, PictOpSrc, backpict, &col,
                                 rx - BORDER, by - BORDER,
                                 (unsigned)(rw + 2 * BORDER),
                                 (unsigned)(rh + tb + 2 * BORDER));
            col = rcol(focusedc ? COL_TBARF : COL_TBAR);
            XRenderFillRectangle(dpy, PictOpSrc, backpict, &col,
                                 rx, by, (unsigned)rw, (unsigned)tb);
            /* separator under the title bar completes the outline square */
            col = rcol(focusedc ? col_focus : col_border);
            XRenderFillRectangle(dpy, PictOpSrc, backpict, &col,
                                 rx, ry - BORDER > by ? ry - BORDER : by,
                                 (unsigned)rw, (unsigned)BORDER);
            /* macOS traffic lights: [close][minimize][fullscreen].
             * Hovering the cluster colors all three and shows the
             * glyphs; the dot under the pointer lightens slightly. */
            if (buttons_visible(rw, tb)) {
                int d = btn_d(tb);
                int cy = by + (tb - d) / 2;
                int hov = (c == hover_c && hover_hit >= HIT_CLOSE &&
                           hover_hit <= HIT_MAX);
                int glyphs = hov && d >= 8;
                unsigned long face[3] = { COL_BTN_CLOSE, COL_BTN_MIN,
                                          COL_BTN_MAX };
                unsigned long grgb[3] = { COL_GLYPH_CLO, COL_GLYPH_MIN,
                                          COL_GLYPH_MAX };
                int gkind[3] = { BM_X, BM_MINUS, BM_EXPAND };
                int i;
                for (i = 0; i < 3; i++)
                    draw_btn(btn_x(rx, tb, i), cy, d,
                             focusedc || hov ? face[i] : COL_BTN_IDLE,
                             hov && hover_hit == (Hit)(HIT_CLOSE + i),
                             glyphs ? gkind[i] : -1, grgb[i]);
            }
            /* title text, centered like macOS */
            if (tb >= 15 && lfont && dgc && c->title[0]) {
                int maxw = rw - 4 * tb - 12, len = (int)strlen(c->title);
                while (len > 0 && XTextWidth(lfont, c->title, len) > maxw)
                    len--;
                if (len > 0) {
                    int tw = XTextWidth(lfont, c->title, len);
                    int tx = rx + (rw - tw) / 2;
                    int clus = btn_x(rx, tb, 2) + btn_d(tb) + 8;
                    if (tx < clus) tx = clus;
                    XSetForeground(dpy, dgc,
                                   focusedc ? COL_TTEXTF : COL_TTEXT);
                    XDrawString(dpy, backpm, dgc, tx,
                                by + (tb + lfont->ascent) / 2 - 1,
                                c->title, len);
                }
            }
        }
        XRenderComposite(dpy, PictOpOver, c->pict, None, backpict,
                         0, 0, 0, 0, rx, ry, (unsigned)rw, (unsigned)rh);
    }

    XRenderComposite(dpy, PictOpSrc, backpict, None, rootpict,
                     clx1, cly1, 0, 0, clx1, cly1,
                     (unsigned)(clx2 - clx1), (unsigned)(cly2 - cly1));
    if (partial) {
        XRenderPictureAttributes pa;
        pa.clip_mask = None;
        XRenderChangePicture(dpy, backpict, CPClipMask, &pa);
        if (dgc) XSetClipMask(dpy, dgc, None);
    }
    dirty = 0;
}

/* ---- battery-warning popup ------------------------------------------- */
static int bat_pct = -1;        /* -1: none found / unreadable */

static void draw_notif(void) {
    char line1[64], line2[48];
    int tx, ty, font_h;
    if (!notclose_at) return;
    snprintf(line1, sizeof line1, "Battery Low: %d%%", bat_pct);
    snprintf(line2, sizeof line2, "Click to dismiss");
    font_h = lfont ? lfont->ascent + lfont->descent : 14;
    /* background */
    XSetForeground(dpy, notgc, COL_LBG);
    XFillRectangle(dpy, notwin, notgc, 0, 0, NOT_W, NOT_H);
    /* red border (2 px) */
    XSetForeground(dpy, notgc, 0xff5f57);
    XDrawRectangle(dpy, notwin, notgc, 0, 0, NOT_W - 1, NOT_H - 1);
    XDrawRectangle(dpy, notwin, notgc, 1, 1, NOT_W - 3, NOT_H - 3);
    /* main text */
    tx = 16;
    ty = (NOT_H - font_h * 2 - 6) / 2 + (lfont ? lfont->ascent : 12);
    XSetForeground(dpy, notgc, 0xffffff);
    XDrawString(dpy, notwin, notgc, tx, ty, line1, (int)strlen(line1));
    /* dim sub-text */
    XSetForeground(dpy, notgc, COL_LHINT);
    XDrawString(dpy, notwin, notgc, tx, ty + font_h + 6,
                line2, (int)strlen(line2));
    dirty = 1;
}
static void show_battery_notif(void) {
    int nx = SW - NOT_W - 20, ny = 20;
    notclose_at = now_s() + 8.0;   /* auto-dismiss after 8 s */
    XMoveResizeWindow(dpy, notwin, nx, ny, NOT_W, NOT_H);
    XMapRaised(dpy, notwin);
    if (notclient) { notclient->mapped = 1; free_pict(notclient);
        notclient->lx = nx; notclient->ly = ny;
        notclient->lw = NOT_W; notclient->lh = NOT_H; }
    raise_panel(notclient, notwin);
    draw_notif();
}
static void close_notif(void) {
    if (!notclose_at) return;
    notclose_at = 0;
    XUnmapWindow(dpy, notwin);
    if (notclient) { notclient->mapped = 0; free_pict(notclient); }
    dirty = 1;
}

/* ---- launcher -------------------------------------------------------- */
static int bin_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}
static void scan_path(void) {
    char *path, *p, *tok;
    if (nbins >= 0) return;
    nbins = 0;
    path = getenv("PATH");
    if (!path) return;
    p = strdup(path);
    for (tok = strtok(p, ":"); tok && nbins < MAX_BINS; tok = strtok(NULL, ":")) {
        DIR *d = opendir(tok);
        struct dirent *e;
        if (!d) continue;
        while ((e = readdir(d)) && nbins < MAX_BINS) {
            char full[1024];
            struct stat st;
            if (e->d_name[0] == '.') continue;
            snprintf(full, sizeof full, "%s/%s", tok, e->d_name);
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111))
                bins[nbins++] = strdup(e->d_name);
        }
        closedir(d);
    }
    free(p);
    qsort(bins, (size_t)nbins, sizeof(char *), bin_cmp);
}
static const char *completion(void) {
    int i, len = (int)strlen(ltext);
    if (!len) return NULL;
    for (i = 0; i < nbins; i++)
        if (!strncmp(bins[i], ltext, (size_t)len) && strcmp(bins[i], ltext))
            return bins[i];
    return NULL;
}

/* record a ran command as most-recent, de-duplicating and capping at
 * LHIST_MAX entries so the launcher can offer one-click re-run. */
static void add_lhistory(const char *cmd) {
    int i, j;
    if (!cmd[0]) return;
    for (i = 0; i < lhist_n; i++) {
        if (!strcmp(lhist[i], cmd)) {
            for (j = i; j < lhist_n - 1; j++)
                snprintf(lhist[j], sizeof lhist[j], "%s", lhist[j + 1]);
            lhist_n--;
            break;
        }
    }
    if (lhist_n < LHIST_MAX) lhist_n++;
    for (j = lhist_n - 1; j > 0; j--)
        snprintf(lhist[j], sizeof lhist[j], "%s", lhist[j - 1]);
    snprintf(lhist[0], sizeof lhist[0], "%s", cmd);
}

static void draw_launcher(void) {
    const char *hint = completion();
    int tx = 14, ty = LAUNCHER_H / 2 + (lfont ? lfont->ascent / 2 : 5);
    int h = LAUNCHER_H + (lhist_n ? lhist_n * LAUNCHER_HROWH + 6 : 0);
    char buf[300];
    int i;
    XMoveResizeWindow(dpy, lwin, (SW - LAUNCHER_W) / 2, 10,
                      LAUNCHER_W, (unsigned)h);
    if (lclient) {
        if (lclient->lh != h) free_pict(lclient);
        lclient->lx = (SW - LAUNCHER_W) / 2; lclient->ly = 10;
        lclient->lw = LAUNCHER_W; lclient->lh = h;
    }
    XSetForeground(dpy, lgc, COL_LBG);
    XFillRectangle(dpy, lwin, lgc, 0, 0, LAUNCHER_W, (unsigned)h);
    XSetForeground(dpy, lgc, COL_LACCENT);
    XFillRectangle(dpy, lwin, lgc, 0, LAUNCHER_H - 3, LAUNCHER_W, 3);
    XSetForeground(dpy, lgc, COL_LHINT);
    XDrawString(dpy, lwin, lgc, tx, ty, "run:", 4);
    snprintf(buf, sizeof buf, "%s_", ltext);
    XSetForeground(dpy, lgc, COL_LFG);
    XDrawString(dpy, lwin, lgc, tx + 50, ty, buf, (int)strlen(buf));
    if (hint && lfont) {
        int off = XTextWidth(lfont, ltext, (int)strlen(ltext));
        XSetForeground(dpy, lgc, COL_LHINT);
        XDrawString(dpy, lwin, lgc, tx + 50 + off, ty,
                    hint + strlen(ltext), (int)strlen(hint + strlen(ltext)));
    }
    for (i = 0; i < lhist_n; i++) {
        int ry = LAUNCHER_H + 4 + i * LAUNCHER_HROWH;
        int rty = ry + LAUNCHER_HROWH / 2 + (lfont ? lfont->ascent / 2 : 5);
        if (i == lsel) {
            XSetForeground(dpy, lgc, 0x2a2f44);
            XFillRectangle(dpy, lwin, lgc, 2, ry,
                           LAUNCHER_W - 4, LAUNCHER_HROWH);
        }
        XSetForeground(dpy, lgc, COL_LFG);
        XDrawString(dpy, lwin, lgc, tx, rty, lhist[i], (int)strlen(lhist[i]));
        if (i < lhist_n - 1)
            XSetForeground(dpy, lgc, 0x2a2f44);
        XDrawLine(dpy, lwin, lgc, 8, ry + LAUNCHER_HROWH,
                 LAUNCHER_W - 8, ry + LAUNCHER_HROWH);
    }
    dirty = 1;
}

static void open_launcher(void) {
    if (lopen) return;
    scan_path();
    ltext[0] = 0;
    lsel = -1;
    lopen = 1;
    XMapRaised(dpy, lwin);
    raise_panel(lclient, lwin);
    XGrabKeyboard(dpy, root, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    if (lclient) { lclient->mapped = 1; free_pict(lclient); }
    draw_launcher();
}
static void close_launcher(void) {
    if (!lopen) return;
    lopen = 0;
    XUngrabKeyboard(dpy, CurrentTime);
    XUnmapWindow(dpy, lwin);
    if (lclient) { lclient->mapped = 0; free_pict(lclient); }
    if (focused) XSetInputFocus(dpy, focused->win, RevertToPointerRoot, CurrentTime);
    dirty = 1;
}
/* click on a history row below the input: re-run that command */
static void launcher_click(XButtonEvent *ev) {
    int row;
    if (ev->button != Button1 || ev->y < LAUNCHER_H + 4) return;
    row = (ev->y - (LAUNCHER_H + 4)) / LAUNCHER_HROWH;
    if (row < 0 || row >= lhist_n) return;
    {
        char cmd[256];
        snprintf(cmd, sizeof cmd, "%s", lhist[row]);
        close_launcher();
        spawn(cmd);
        add_lhistory(cmd);
    }
}
static void launcher_key(XKeyEvent *ev) {
    char buf[32];
    KeySym ks;
    int n = XLookupString(ev, buf, sizeof buf - 1, &ks, NULL);
    size_t len = strlen(ltext);
    if (ks == XK_Escape) { close_launcher(); return; }
    /* Up/Down walk the history rows below the input; Enter runs the
     * highlighted row. Any editing key drops back to the input line. */
    if (ks == XK_Down || ks == XK_Up) {
        if (ks == XK_Down) { if (lsel < lhist_n - 1) lsel++; }
        else               { if (lsel >= 0) lsel--; }
        draw_launcher();
        return;
    }
    if (ks == XK_Return) {
        char cmd[300];
        if (lsel >= 0 && lsel < lhist_n)
            snprintf(cmd, sizeof cmd, "%s", lhist[lsel]);
        else
            snprintf(cmd, sizeof cmd, "%s", ltext);
        close_launcher();
        if (cmd[0]) { spawn(cmd); add_lhistory(cmd); }
        return;
    }
    lsel = -1;
    if (ks == XK_Tab) {
        const char *h = completion();
        if (h) snprintf(ltext, sizeof ltext, "%s", h);
    } else if (ks == XK_BackSpace) {
        if (len) ltext[len - 1] = 0;
    } else if (n > 0 && buf[0] >= 32 && buf[0] < 127) {
        if (len + (size_t)n < sizeof ltext - 1) {
            memcpy(ltext + len, buf, (size_t)n);
            ltext[len + (size_t)n] = 0;
        }
    }
    draw_launcher();
}

/* ---- task manager (Super+M) ------------------------------------------ */
static void free_icon(Client *c) {
    if (c->icon) { XRenderFreePicture(dpy, c->icon); c->icon = 0; }
    if (c->icon_pm) { XFreePixmap(dpy, c->icon_pm); c->icon_pm = 0; }
}

/* decode _NET_WM_ICON (ARGB cardinals) into a TM_ICON-sized picture */
static void ensure_icon(Client *c) {
    Atom rt; int fmt2;
    unsigned long n, after, *arr;
    unsigned char *d = NULL;
    unsigned long bw = 0, bh = 0, *bpix = NULL;
    unsigned long i;
    if (c->icon) return;
    if (XGetWindowProperty(dpy, c->win, A_NET_WM_ICON, 0, 1 << 20, False,
                           XA_CARDINAL, &rt, &fmt2, &n, &after, &d) != Success
        || !d) return;
    if (fmt2 != 32) { XFree(d); return; }
    arr = (unsigned long *)d;
    /* pick the icon closest to TM_ICON (prefer the smallest >= TM_ICON) */
    i = 0;
    while (i + 2 <= n) {
        unsigned long w_ = arr[i], h_ = arr[i + 1];
        if (!w_ || !h_ || w_ > 1024 || h_ > 1024 ||
            i + 2 + w_ * h_ > n) break;
        if (!bpix ||
            (bw < TM_ICON && w_ > bw) ||
            (w_ >= TM_ICON && (bw < TM_ICON || w_ < bw))) {
            bw = w_; bh = h_; bpix = arr + i + 2;
        }
        i += 2 + w_ * h_;
    }
    if (bpix && bw && bh && bw <= 512 && bh <= 512) {
        uint32_t *buf = malloc(bw * bh * 4);
        XImage *img;
        GC g32;
        unsigned long p;
        if (buf) {
            for (p = 0; p < bw * bh; p++) {
                uint32_t v = (uint32_t)bpix[p];
                uint32_t a = v >> 24, r = (v >> 16) & 0xff,
                         g = (v >> 8) & 0xff, b = v & 0xff;
                /* premultiply for XRender */
                buf[p] = (a << 24) | ((r * a / 255) << 16) |
                         ((g * a / 255) << 8) | (b * a / 255);
            }
            c->icon_pm = XCreatePixmap(dpy, root, (unsigned)bw, (unsigned)bh, 32);
            g32 = XCreateGC(dpy, c->icon_pm, 0, NULL);
            img = XCreateImage(dpy, visual, 32, ZPixmap, 0, (char *)buf,
                               (unsigned)bw, (unsigned)bh, 32, 0);
            if (img) {
                XPutImage(dpy, c->icon_pm, g32, img, 0, 0, 0, 0,
                          (unsigned)bw, (unsigned)bh);
                XDestroyImage(img);   /* frees buf */
            } else free(buf);
            XFreeGC(dpy, g32);
            c->icon = XRenderCreatePicture(dpy, c->icon_pm, fmt_argb, 0, NULL);
            if (c->icon) {
                XTransform t;
                memset(&t, 0, sizeof t);
                t.matrix[0][0] = XDoubleToFixed((double)bw / TM_ICON);
                t.matrix[1][1] = XDoubleToFixed((double)bh / TM_ICON);
                t.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(dpy, c->icon, &t);
                XRenderSetPictureFilter(dpy, c->icon, FilterBilinear, NULL, 0);
            }
        }
    }
    XFree(d);
}

/* total cpu%% (/proc/stat) and ram%% (/proc/meminfo), once per second */
/* battery: /sys/class/power_supply/<name>/{capacity,status}. The name
 * comes from the config ("battery:"), or the first type==Battery entry. */
static int bat_charging;
static char bat_auto[64];       /* cached auto-detected name */
static double bat_sampled;

static void sample_battery(void) {
    char path[320], buf[64];    /* fits any 255-char sysfs entry name */
    const char *name = battery_name[0] ? battery_name : bat_auto;
    FILE *f;
    /* battery sysfs reads go through the EC and can block for tens of
     * ms — at 1 Hz that stutters video. Battery moves slowly: 10 s. */
    if (now_s() - bat_sampled < 10.0) return;
    bat_sampled = now_s();
    bat_pct = -1;
    bat_charging = 0;
    if (!name[0]) {
        DIR *d = opendir("/sys/class/power_supply");
        struct dirent *e;
        if (d) {
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                snprintf(path, sizeof path,
                         "/sys/class/power_supply/%s/type", e->d_name);
                f = fopen(path, "r");
                if (!f) continue;
                buf[0] = 0;
                if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
                fclose(f);
                if (!strncmp(buf, "Battery", 7)) {
                    snprintf(bat_auto, sizeof bat_auto, "%.63s", e->d_name);
                    break;
                }
            }
            closedir(d);
        }
        name = bat_auto;
        if (!name[0]) return;
    }
    snprintf(path, sizeof path, "/sys/class/power_supply/%s/capacity", name);
    f = fopen(path, "r");
    if (f) {
        if (fgets(buf, sizeof buf, f)) bat_pct = atoi(buf);
        fclose(f);
    } else if (!battery_name[0]) {
        bat_auto[0] = 0;        /* battery vanished: re-detect next time */
        return;
    }
    if (bat_pct > 100) bat_pct = 100;
    snprintf(path, sizeof path, "/sys/class/power_supply/%s/status", name);
    f = fopen(path, "r");
    if (f) {
        if (fgets(buf, sizeof buf, f) &&
            (!strncmp(buf, "Charging", 8) || !strncmp(buf, "Full", 4)))
            bat_charging = 1;
        fclose(f);
    }
    /* reset the warned flag once charging or comfortably above threshold */
    if (bat_charging || bat_pct > bat_warn_pct + 5)
        bat_warned = 0;
    /* show popup if low, discharging, and not already warned */
    if (bat_warn_pct > 0 && bat_pct >= 0 &&
        bat_pct <= bat_warn_pct && !bat_charging && !bat_warned) {
        bat_warned = 1;
        show_battery_notif();
    }
}

static void sample_system(void) {
    FILE *f;
    char buf[256];
    double cpu = hist_len ? hist_cpu[hist_len - 1] : 0.0, ram = 0.0;
    double dsk = 0.0, net = 0.0;
    double tnow = now_s();
    double dt = sys_sampled > 0 ? tnow - sys_sampled : 0.0;
    f = fopen("/proc/stat", "r");
    if (f) {
        unsigned long long u = 0, n = 0, s = 0, i = 0, io = 0,
                           irq = 0, sirq = 0, st = 0;
        if (fgets(buf, sizeof buf, f) &&
            sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &n, &s, &i, &io, &irq, &sirq, &st) >= 4) {
            unsigned long long total = u + n + s + i + io + irq + sirq + st;
            unsigned long long busy = total - i - io;
            if (cpu_prev_total && total > cpu_prev_total)
                cpu = 100.0 * (double)(busy - cpu_prev_busy)
                      / (double)(total - cpu_prev_total);
            cpu_prev_total = total; cpu_prev_busy = busy;
        }
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    if (f) {
        long total = 0, avail = 0;
        while (fgets(buf, sizeof buf, f)) {
            if (!strncmp(buf, "MemTotal:", 9)) sscanf(buf + 9, "%ld", &total);
            if (!strncmp(buf, "MemAvailable:", 13))
                sscanf(buf + 13, "%ld", &avail);
        }
        fclose(f);
        if (total > 0) ram = 100.0 * (total - avail) / total;
    }
    /* disk: pgpgin/pgpgout from /proc/vmstat are KiB moved to/from disk */
    f = fopen("/proc/vmstat", "r");
    if (f) {
        unsigned long long pin = 0, pout = 0;
        int got = 0;
        while (got < 2 && fgets(buf, sizeof buf, f)) {
            if (!strncmp(buf, "pgpgin ", 7)) {
                pin = strtoull(buf + 7, NULL, 10); got++;
            } else if (!strncmp(buf, "pgpgout ", 8)) {
                pout = strtoull(buf + 8, NULL, 10); got++;
            }
        }
        fclose(f);
        {
            unsigned long long tot = (pin + pout) * 1024ULL;
            if (dsk_prev && tot >= dsk_prev && dt > 0.1)
                dsk = (double)(tot - dsk_prev) / dt;
            dsk_prev = tot;
        }
    }
    /* network: total rx+tx bytes over all interfaces except loopback */
    f = fopen("/proc/net/dev", "r");
    if (f) {
        unsigned long long tot = 0;
        while (fgets(buf, sizeof buf, f)) {
            unsigned long long rx = 0, tx = 0;
            char *colon = strchr(buf, ':'), *nm = buf;
            if (!colon) continue;
            *colon = 0;
            while (*nm == ' ' || *nm == '\t') nm++;
            if (!strcmp(nm, "lo")) continue;
            if (sscanf(colon + 1,
                       "%llu %*u %*u %*u %*u %*u %*u %*u %llu",
                       &rx, &tx) == 2)
                tot += rx + tx;
        }
        fclose(f);
        if (net_prev && tot >= net_prev && dt > 0.1)
            net = (double)(tot - net_prev) / dt;
        net_prev = tot;
    }
    if (cpu < 0) cpu = 0;
    if (cpu > 100) cpu = 100;
    if (ram < 0) ram = 0;
    if (ram > 100) ram = 100;
    if (hist_len == HIST_MAX) {
        memmove(hist_cpu, hist_cpu + 1, (HIST_MAX - 1) * sizeof(double));
        memmove(hist_ram, hist_ram + 1, (HIST_MAX - 1) * sizeof(double));
        memmove(hist_dsk, hist_dsk + 1, (HIST_MAX - 1) * sizeof(double));
        memmove(hist_net, hist_net + 1, (HIST_MAX - 1) * sizeof(double));
        hist_len--;
    }
    hist_cpu[hist_len] = cpu;
    hist_ram[hist_len] = ram;
    hist_dsk[hist_len] = dsk;
    hist_net[hist_len] = net;
    hist_len++;
    sample_battery();
    sys_sampled = tnow;
}

/* sample cpu (utime+stime from /proc/pid/stat) and rss for all clients */
static void tm_sample(void) {
    Client *c;
    double t = now_s();
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    for (c = clients; c; c = c->next) {
        char path[64], buf[512], *p;
        FILE *f;
        unsigned long ut = 0, st = 0;
        if (!listed(c) || c->pid <= 0) continue;
        snprintf(path, sizeof path, "/proc/%d/stat", (int)c->pid);
        f = fopen(path, "r");
        if (f) {
            if (fgets(buf, sizeof buf, f) && (p = strrchr(buf, ')'))) {
                /* after ')': state ppid pgrp sess tty tpgid flags minflt
                 * cminflt majflt cmajflt utime stime ... */
                sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u "
                              "%lu %lu", &ut, &st);
                if (c->cpu_t > 0 && t > c->cpu_t)
                    c->cpu_pct = 100.0 * (double)(ut + st - c->cpu_ticks)
                                 / hz / (t - c->cpu_t);
                if (c->cpu_pct < 0) c->cpu_pct = 0;
                c->cpu_ticks = ut + st;
                c->cpu_t = t;
            }
            fclose(f);
        }
        snprintf(path, sizeof path, "/proc/%d/status", (int)c->pid);
        f = fopen(path, "r");
        if (f) {
            while (fgets(buf, sizeof buf, f))
                if (!strncmp(buf, "VmRSS:", 6)) {
                    sscanf(buf + 6, "%ld", &c->rss_kb);
                    break;
                }
            fclose(f);
        }
    }
    tm_sampled = t;
}

static void draw_tm(void) {
    Client *c;
    int n = 0, i, h, y, traytop, rows;
    Mon *m = monitor_at(tm_mx, tm_my);
    int width = m->w < TM_W ? m->w : TM_W;
    int stats = width >= 460;
    int extra = 6 + TRAY_ROW + 8;
    char buf[160];
    for (c = clients; c; c = c->next) {
        if (!listed(c)) continue;
        if (n == tm_capacity) {
            int capacity = tm_capacity ? tm_capacity * 2 : 32;
            Client **list = realloc(tm_rows, (size_t)capacity * sizeof *list);
            if (!list) break;
            tm_rows = list;
            tm_capacity = capacity;
        }
        tm_rows[n++] = c;
    }
    {
        /* heaviest RAM users first (stable: no jitter between redraws) */
        int a, b;
        for (a = 1; a < n; a++) {
            Client *t = tm_rows[a];
            for (b = a - 1; b >= 0 && tm_rows[b]->rss_kb < t->rss_kb; b--)
                tm_rows[b + 1] = tm_rows[b];
            tm_rows[b + 1] = t;
        }
    }
    tm_nrows = n;
    tm_rowtop = TM_ROWTOP;
    if (!stats || m->h < tm_rowtop + TM_ROWH + extra) tm_rowtop = TM_HDR;
    if (m->h < tm_rowtop + TM_ROWH + extra) extra = 0;
    if (m->h < tm_rowtop + TM_ROWH) tm_rowtop = 0;
    rows = (m->h - tm_rowtop - extra) / TM_ROWH;
    if (rows < 1) rows = 1;
    tm_visible = n > rows ? rows : n;
    if (tm_first > n - tm_visible) tm_first = n - tm_visible;
    if (tm_first < 0) tm_first = 0;
    traytop = tm_rowtop + (tm_visible ? tm_visible : 1) * TM_ROWH + 6;
    h = tm_rowtop + (tm_visible ? tm_visible : 1) * TM_ROWH + extra;
    if (h > m->h) h = m->h;
    {
        int x = m->x + (m->w - width) / 2;
        int top = m->y + (m->h - h) / 2;
        XMoveResizeWindow(dpy, tmwin, x, top, (unsigned)width, (unsigned)h);
        if (tmclient) {
            if (tmclient->lh != h || tmclient->lw != width) free_pict(tmclient);
            tmclient->lx = x; tmclient->ly = top;
            tmclient->lw = width; tmclient->lh = h;
        }
    }
    /* panel: black, white outline, like the window theme */
    XSetForeground(dpy, tmgc, 0x000000);
    XFillRectangle(dpy, tmwin, tmgc, 0, 0, width, (unsigned)h);
    XSetForeground(dpy, tmgc, 0xffffff);
    XDrawRectangle(dpy, tmwin, tmgc, 0, 0, width - 1, (unsigned)(h - 1));
    if (tm_rowtop) {
        if (tm_visible < n && width >= 270)
            snprintf(buf, sizeof buf, "Windows %d-%d of %d  (scroll)", tm_first + 1,
                     tm_first + tm_visible, n);
        else snprintf(buf, sizeof buf, "Open Windows");
        XDrawString(dpy, tmwin, tmgc, 14, 24, buf, (int)strlen(buf));
        if (stats) {
            XSetForeground(dpy, tmgc, 0x8e8e8e);
            XDrawString(dpy, tmwin, tmgc, width - 170, 24, "RAM", 3);
            XDrawString(dpy, tmwin, tmgc, width - 70, 24, "CPU", 3);
        }
        XSetForeground(dpy, tmgc, 0x333333);
        XDrawLine(dpy, tmwin, tmgc, 8, TM_HDR - 6, width - 8, TM_HDR - 6);
    }
    /* Leave room for a selectable row on very short screens. */
    if (tm_rowtop == TM_ROWTOP) {
        int gx = 12, gy = TM_HDR, gw = width - 24, gh = TM_GRAPH - 12;
        double step = (double)gw / (HIST_MAX - 1);
        XPoint pc[HIST_MAX], pr[HIST_MAX], pd[HIST_MAX], pn[HIST_MAX];
        double dmax = 1048576.0, nmax = 1048576.0;  /* >= 1 MB/s scale */
        int k;
        for (k = 0; k < hist_len; k++) {
            if (hist_dsk[k] > dmax) dmax = hist_dsk[k];
            if (hist_net[k] > nmax) nmax = hist_net[k];
        }
        XSetForeground(dpy, tmgc, 0x333333);
        XDrawRectangle(dpy, tmwin, tmgc, gx, gy, (unsigned)gw, (unsigned)gh);
        XSetForeground(dpy, tmgc, 0x1c1c1c);
        XDrawLine(dpy, tmwin, tmgc, gx + 1, gy + gh / 2,
                  gx + gw - 1, gy + gh / 2);
        for (k = 0; k < hist_len; k++) {
            int xk = gx + gw - (int)((hist_len - 1 - k) * step);
            if (xk <= gx) xk = gx + 1;
            pc[k].x = pr[k].x = pd[k].x = pn[k].x = (short)xk;
            pc[k].y = (short)(gy + gh - 1 - (int)(hist_cpu[k] / 100.0 * (gh - 2)));
            pr[k].y = (short)(gy + gh - 1 - (int)(hist_ram[k] / 100.0 * (gh - 2)));
            pd[k].y = (short)(gy + gh - 1 - (int)(hist_dsk[k] / dmax * (gh - 2)));
            pn[k].y = (short)(gy + gh - 1 - (int)(hist_net[k] / nmax * (gh - 2)));
        }
        if (hist_len > 1) {
            XSetForeground(dpy, tmgc, 0xff5f57);          /* ram: red     */
            XDrawLines(dpy, tmwin, tmgc, pr, hist_len, CoordModeOrigin);
            XSetForeground(dpy, tmgc, 0x28c840);          /* disk: green  */
            XDrawLines(dpy, tmwin, tmgc, pd, hist_len, CoordModeOrigin);
            XSetForeground(dpy, tmgc, 0x4a90e2);          /* net: blue    */
            XDrawLines(dpy, tmwin, tmgc, pn, hist_len, CoordModeOrigin);
            XSetForeground(dpy, tmgc, 0x9b59b6);          /* cpu: purple  */
            XDrawLines(dpy, tmwin, tmgc, pc, hist_len, CoordModeOrigin);
        }
        if (hist_len) {
            double dv = hist_dsk[hist_len - 1], nv = hist_net[hist_len - 1];
            snprintf(buf, sizeof buf, "CPU %.0f%%", hist_cpu[hist_len - 1]);
            XSetForeground(dpy, tmgc, 0x9b59b6);
            XDrawString(dpy, tmwin, tmgc, gx + 6, gy + 14, buf,
                        (int)strlen(buf));
            snprintf(buf, sizeof buf, "RAM %.0f%%", hist_ram[hist_len - 1]);
            XSetForeground(dpy, tmgc, 0xff5f57);
            XDrawString(dpy, tmwin, tmgc, gx + 96, gy + 14, buf,
                        (int)strlen(buf));
            if (dv >= 1048576.0)
                snprintf(buf, sizeof buf, "DSK %.1f MB/s", dv / 1048576.0);
            else
                snprintf(buf, sizeof buf, "DSK %.0f kB/s", dv / 1024.0);
            XSetForeground(dpy, tmgc, 0x28c840);
            XDrawString(dpy, tmwin, tmgc, gx + 186, gy + 14, buf,
                        (int)strlen(buf));
            if (nv >= 1048576.0)
                snprintf(buf, sizeof buf, "NET %.1f MB/s", nv / 1048576.0);
            else
                snprintf(buf, sizeof buf, "NET %.0f kB/s", nv / 1024.0);
            XSetForeground(dpy, tmgc, 0x4a90e2);
            XDrawString(dpy, tmwin, tmgc, gx + 296, gy + 14, buf,
                        (int)strlen(buf));
        }
        /* battery: green while charging/full, red when low, grey idle.
         * "BAT --" if the configured battery can't be read. */
        if (bat_pct >= 0 || battery_name[0]) {
            if (bat_pct >= 0)
                snprintf(buf, sizeof buf, "%s %d%%%s",
                         battery_name[0] ? battery_name : "BAT", bat_pct,
                         bat_charging ? "+" : "");
            else
                snprintf(buf, sizeof buf, "%s --", battery_name);
            XSetForeground(dpy, tmgc,
                           bat_charging                  ? 0x28c840 :
                           bat_pct >= 0 && bat_pct <= 15 ? 0xff5f57 :
                                                           0xc8c8c8);
            XDrawString(dpy, tmwin, tmgc, gx + 406, gy + 14, buf,
                        (int)strlen(buf));
        }
    }
    if (!n) {
        XSetForeground(dpy, tmgc, 0x8e8e8e);
        XDrawString(dpy, tmwin, tmgc, 14, tm_rowtop + 20,
                    "(no windows open)", 17);
    }
    for (i = 0; i < tm_visible; i++) {
        const char *name;
        int len, ty;
        c = tm_rows[tm_first + i];
        y = tm_rowtop + i * TM_ROWH;
        ty = y + TM_ROWH / 2 + (lfont ? lfont->ascent / 2 : 5) - 2;
        /* icon, or a letter box fallback */
        ensure_icon(c);
        if (c->icon && tmpict) {
            XRenderComposite(dpy, PictOpOver, c->icon, None, tmpict,
                             0, 0, 0, 0, 12, y + (TM_ROWH - TM_ICON) / 2,
                             TM_ICON, TM_ICON);
        } else {
            unsigned long hcol[] = { 0x4a90e2, 0x28c840, 0xff5f57, 0xd9a521,
                                     0x9b59b6, 0x16a085 };
            const char *nm = c->cls[0] ? c->cls : c->title;
            char init[2] = { nm[0] ? nm[0] : '?', 0 };
            unsigned hv = 0; const char *q;
            for (q = nm; *q; q++) hv = hv * 31 + (unsigned char)*q;
            XSetForeground(dpy, tmgc, hcol[hv % 6]);
            XFillRectangle(dpy, tmwin, tmgc, 12,
                           y + (TM_ROWH - TM_ICON) / 2, TM_ICON, TM_ICON);
            XSetForeground(dpy, tmgc, 0xffffff);
            XDrawString(dpy, tmwin, tmgc, 12 + 6,
                        y + (TM_ROWH + TM_ICON) / 2 - 5, init, 1);
        }
        /* name */
        name = c->cls[0] ? c->cls : c->title;
        snprintf(buf, sizeof buf, "%s", name);
        len = (int)strlen(buf);
        while (len > 0 && lfont &&
               XTextWidth(lfont, buf, len) > width - (stats ? 244 : 56)) len--;
        XSetForeground(dpy, tmgc, c == focused ? 0xffffff :
                                  c->minimized ? 0x8e8e8e : 0xc8c8c8);
        XDrawString(dpy, tmwin, tmgc, 44, ty, buf, len);
        /* ram + cpu */
        XSetForeground(dpy, tmgc, 0xc8c8c8);
        if (stats && c->pid > 0) {
            if (c->rss_kb >= 1024)
                snprintf(buf, sizeof buf, "%.1f MB", c->rss_kb / 1024.0);
            else
                snprintf(buf, sizeof buf, "%ld kB", c->rss_kb);
            XDrawString(dpy, tmwin, tmgc, width - 170, ty, buf,
                        (int)strlen(buf));
            snprintf(buf, sizeof buf, "%.1f%%", c->cpu_pct);
            XDrawString(dpy, tmwin, tmgc, width - 70, ty, buf,
                        (int)strlen(buf));
        } else if (stats) {
            XDrawString(dpy, tmwin, tmgc, width - 170, ty, "-", 1);
            XDrawString(dpy, tmwin, tmgc, width - 70, ty, "-", 1);
        }
        if (i) {
            XSetForeground(dpy, tmgc, 0x1c1c1c);
            XDrawLine(dpy, tmwin, tmgc, 8, y, width - 8, y);
        }
    }
    /* system tray row */
    XSetForeground(dpy, tmgc, 0x333333);
    XDrawLine(dpy, tmwin, tmgc, 8, traytop, width - 8, traytop);
    XSetForeground(dpy, tmgc, 0x8e8e8e);
    XDrawString(dpy, tmwin, tmgc, 14,
                traytop + TRAY_ROW / 2 + (lfont ? lfont->ascent / 2 : 5) - 2,
                "tray:", 5);
    if (!ntray) {
        XSetForeground(dpy, tmgc, 0x555555);
        XDrawString(dpy, tmwin, tmgc, 64,
                    traytop + TRAY_ROW / 2 + (lfont ? lfont->ascent / 2 : 5) - 2,
                    "(empty)", 7);
    }
    for (i = 0; i < ntray; i++)
        XMoveWindow(dpy, tray[i], 64 + i * (TRAY_PX + 8),
                    traytop + (TRAY_ROW - TRAY_PX) / 2 + 1);
    dirty = 1;
}

/* dock an XEmbed tray icon (nm-applet, pavucontrol, ...) into the panel */
static void tray_dock(Window w) {
    int i;
    XEvent e;
    if (!w || ntray >= TRAY_MAX) return;
    for (i = 0; i < ntray; i++) if (tray[i] == w) return;
    XSelectInput(dpy, w, StructureNotifyMask);
    XReparentWindow(dpy, w, tmwin, 0, 0);
    XResizeWindow(dpy, w, TRAY_PX, TRAY_PX);
    XSetWindowBackgroundPixmap(dpy, w, ParentRelative); /* may BadMatch: ok */
    tray[ntray++] = w;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = A_XEMBED;
    e.xclient.format = 32;
    e.xclient.data.l[0] = CurrentTime;
    e.xclient.data.l[1] = 0;            /* XEMBED_EMBEDDED_NOTIFY */
    e.xclient.data.l[3] = (long)tmwin;
    XSendEvent(dpy, w, False, NoEventMask, &e);
    XMapWindow(dpy, w);
    if (tmopen) draw_tm();
    dirty = 1;
}

static void tray_remove(Window w) {
    int i, j;
    for (i = 0; i < ntray; i++) {
        if (tray[i] == w) {
            for (j = i; j < ntray - 1; j++) tray[j] = tray[j + 1];
            ntray--;
            if (tmopen) draw_tm();
            dirty = 1;
            return;
        }
    }
}

static void open_tm(void) {
    if (tmopen) return;
    if (lopen) close_launcher();
    tmopen = 1;
    tm_click_win = None;
    tm_first = 0;
    {
        Window r, child;
        int wx, wy;
        unsigned mask;
        XQueryPointer(dpy, root, &r, &child, &tm_mx, &tm_my, &wx, &wy, &mask);
    }
    bat_sampled = 0;            /* show a fresh battery reading */
    sample_battery();
    tm_sample();
    XMapRaised(dpy, tmwin);
    raise_panel(tmclient, tmwin);
    if (tmclient) { tmclient->mapped = 1; free_pict(tmclient); }
    draw_tm();
}
static void close_tm(void) {
    if (!tmopen) return;
    tmopen = 0;
    XUnmapWindow(dpy, tmwin);
    if (tmclient) { tmclient->mapped = 0; free_pict(tmclient); }
    dirty = 1;
}

/* ---- workspaces (Mod+1..9, Mod+Shift+1..9 sends the window) ----------- */
/* Unmapping/parking windows makes X generate EnterNotify for whatever
 * ends up under the (stationary) pointer; focus-follows-mouse would then
 * override the focus we just set. Drain those stale crossing events. */
static void skip_enters(void) {
    XEvent e;
    XSync(dpy, False);
    while (XCheckTypedEvent(dpy, EnterNotify, &e));
}

/* park/unpark a client's real window and frame for its workspace and
 * minimized state */
static void ws_place(Client *c) {
    int shown;
    if (c->screenspace || !c->mapped) return;
    shown = c->ws == cur_ws && !c->minimized;
    if (c->frame) {
        if (shown && !c->fullscreen) {
            XMapWindow(dpy, c->frame);
            restack_frame(c);
        } else {
            XUnmapWindow(dpy, c->frame);
        }
    }
    apply_geometry(c);
}

/* MapNotify can refer to a withdrawn client, including a menu reused by
 * an application that has moved to a different workspace. */
static void mapped_client(Client *c, XWindowAttributes *wa) {
    c->mapped = 1;
    free_pict(c);
    if (c->is_or) {
        Window owner = None;
        Client *parent = NULL;
        if (XGetTransientForHint(dpy, c->win, &owner)) parent = find_client(owner);
        c->ws = parent ? parent->ws : cur_ws;
        c->x = wa->x - anchor_x() + vx;
        c->y = wa->y - anchor_y() + vy;
        c->w = wa->width; c->h = wa->height;
        c->lx = wa->x; c->ly = wa->y;
        c->lw = wa->width; c->lh = wa->height;
        c->move_serial = 0;
        detach(c);
        attach_top(c);
    } else {
        set_wm_state(c);
        update_client_list();
    }
    ws_place(c);
    dirty = 1;
}

/* minimize: hide the window; it stays listed in the task manager
 * (Mod+M), where double-clicking it brings it back */
static void minimize_client(Client *c) {
    if (!c || c->is_or || c->screenspace || c->minimized) return;
    c->minimized = 1;
    set_wm_state(c);
    ws_place(c);
    if (c == focused) focus_top();
    skip_enters();
    dirty = 1;
}

static void unminimize_client(Client *c) {
    if (!c || !c->minimized) return;
    c->minimized = 0;
    set_wm_state(c);
    ws_place(c);
    dirty = 1;
}

static void switch_ws(int n) {
    Client *c;
    if (n < 0 || n >= NWS || n == cur_ws) return;
    ws_vx[cur_ws] = tvx; ws_vy[cur_ws] = tvy; ws_zoom[cur_ws] = tzoom;
    cur_ws = n;
    vx = tvx = ws_vx[n]; vy = tvy = ws_vy[n];   /* jump, don't animate */
    zoom = tzoom = ws_zoom[n];
    update_button_grabs();
    for (c = clients; c; c = c->next) ws_place(c);
    focus_top();
    skip_enters();
    dirty = 1;
}

/* Transfer the window center in screen coordinates. Keep a title bar
 * reachable even when the destination is zoomed in or the source panned
 * away from the focused window. Also translate saved restore positions. */
static void transfer_position(double *x, double *y, double w, double h,
                              View from, View to) {
    double cx = (*x + w / 2 - from.x) * from.z;
    double cy = (*y + h / 2 - from.y) * from.z;
    Mon *m = monitor_at(cx, cy);
    double left = fmin(m->x + m->w - w * to.z, cx - w * to.z / 2);
    double top = fmin(m->y + m->h - h * to.z, cy - h * to.z / 2);
    *x = to.x + fmax(m->x, left) / to.z;
    *y = to.y + fmax(m->y + TBAR * to.z, top) / to.z;
}

static void send_to_ws(Client *c, int n) {
    View from, to;
    Mon *m;
    if (!c || !eligible(c) || n < 0 || n >= NWS || c->ws == n) return;
    m = monitor_of(c);
    from = workspace_view(c->ws);
    to = workspace_view(n);
    if (!c->snapped && !c->fullscreen)
        transfer_position(&c->x, &c->y, c->w, c->h, from, to);
    if (c->snapped) transfer_position(&c->sx, &c->sy, c->sw, c->sh, from, to);
    if (c->fullscreen) transfer_position(&c->fsx, &c->fsy, c->fsw, c->fsh, from, to);
    c->ws = n;
    if (c->snapped || c->fullscreen) fit_monitor(c, m);
    ws_place(c);
    if (c == focused) focus_top();
    skip_enters();
    dirty = 1;
}

/* ---- screenshot (PrintScreen) ----------------------------------------- */
/* Minimal PNG writer: a zlib stream of uncompressed (stored) deflate
 * blocks, so no image library is needed. Bigger files than a real
 * encoder, but every viewer reads them. */
static unsigned long png_crc_tab[256];
static unsigned long png_crc(unsigned long c, const unsigned char *p, size_t n) {
    size_t i;
    if (!png_crc_tab[1]) {
        unsigned long k;
        int j;
        for (i = 0; i < 256; i++) {
            for (k = i, j = 0; j < 8; j++)
                k = (k & 1) ? 0xedb88320UL ^ (k >> 1) : k >> 1;
            png_crc_tab[i] = k;
        }
    }
    for (i = 0; i < n; i++)
        c = png_crc_tab[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c;
}
static void png_be32(unsigned char *p, unsigned long v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}
static void png_chunk(FILE *f, const char *type,
                      const unsigned char *data, size_t n) {
    unsigned char b4[4];
    unsigned long crc;
    png_be32(b4, (unsigned long)n);
    fwrite(b4, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (n) fwrite(data, 1, n, f);
    crc = png_crc(0xffffffffUL, (const unsigned char *)type, 4);
    if (n) crc = png_crc(crc, data, n);
    png_be32(b4, crc ^ 0xffffffffUL);
    fwrite(b4, 1, 4, f);
}
static int mask_shift(unsigned long m) {
    int s = 0;
    if (!m) return 0;
    while (!(m & 1)) { m >>= 1; s++; }
    return s;
}

/* Grab the monitor under the pointer. Respect a session's temporary
 * directory and use /tmp when it has no override. */
static void save_screenshot(void) {
    static const unsigned char sig[8] =
        { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    Window rr, cr;
    int rx = 0, ry = 0, wx, wy, x, y;
    unsigned mm;
    Mon *m;
    XImage *img;
    FILE *f;
    char stamp[64], fname[4096];
    const char *dir = getenv("TMPDIR");
    int fd = -1;
    unsigned attempt = 0;
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);
    unsigned char hdr[13], *raw, *idat;
    size_t rawn, ip, off;
    unsigned long a1 = 1, a2 = 0, rmax, gmax, bmax;
    int rs, gs, bs;

    XQueryPointer(dpy, root, &rr, &cr, &rx, &ry, &wx, &wy, &mm);
    m = monitor_at(rx, ry);
    img = XGetImage(dpy, root, (int)m->x, (int)m->y,
                    (unsigned)m->w, (unsigned)m->h, AllPlanes, ZPixmap);
    if (!img) return;
    if (!lt || !strftime(stamp, sizeof stamp, "%Y-%m-%d_%H%M%S", lt)) {
        XDestroyImage(img);
        return;
    }

    rs = mask_shift(img->red_mask);   rmax = img->red_mask >> rs;
    gs = mask_shift(img->green_mask); gmax = img->green_mask >> gs;
    bs = mask_shift(img->blue_mask);  bmax = img->blue_mask >> bs;
    if (!rmax) rmax = 1;
    if (!gmax) gmax = 1;
    if (!bmax) bmax = 1;

    /* scanlines: filter byte 0 + RGB triples */
    rawn = (size_t)m->h * (1 + (size_t)m->w * 3);
    raw = malloc(rawn);
    idat = malloc(2 + rawn + 5 * (rawn / 65535 + 1) + 4);
    if (!raw || !idat) {
        free(raw); free(idat);
        XDestroyImage(img);
        return;
    }
    ip = 0;
    for (y = 0; y < (int)m->h; y++) {
        raw[ip++] = 0;
        for (x = 0; x < (int)m->w; x++) {
            unsigned long px = XGetPixel(img, x, y);
            raw[ip++] = (unsigned char)(((px & img->red_mask)   >> rs) * 255 / rmax);
            raw[ip++] = (unsigned char)(((px & img->green_mask) >> gs) * 255 / gmax);
            raw[ip++] = (unsigned char)(((px & img->blue_mask)  >> bs) * 255 / bmax);
        }
    }
    XDestroyImage(img);

    /* zlib wrapper + stored deflate blocks + adler32 */
    idat[0] = 0x78; idat[1] = 0x01; ip = 2;
    for (off = 0; off < rawn; off += 65535) {
        size_t blk = rawn - off > 65535 ? 65535 : rawn - off;
        idat[ip++] = off + blk == rawn;                 /* BFINAL */
        idat[ip++] = (unsigned char)blk;
        idat[ip++] = (unsigned char)(blk >> 8);
        idat[ip++] = (unsigned char)~blk;
        idat[ip++] = (unsigned char)(~blk >> 8);
        memcpy(idat + ip, raw + off, blk);
        ip += blk;
    }
    for (off = 0; off < rawn; off++) {
        a1 = (a1 + raw[off]) % 65521;
        a2 = (a2 + a1) % 65521;
    }
    png_be32(idat + ip, a2 << 16 | a1);
    ip += 4;
    free(raw);

    /* Keep the usual name for the first capture. Never truncate a
     * previous shot, even with multiple instances in the same second. */
    if (!dir || !*dir) dir = "/tmp";
    do {
        int len = attempt
            ? snprintf(fname, sizeof fname, "%s/%s-%u.png", dir, stamp, attempt)
            : snprintf(fname, sizeof fname, "%s/%s.png", dir, stamp);
        if (len < 0 || (size_t)len >= sizeof fname) {
            errno = ENAMETOOLONG;
            break;
        }
        fd = open(fname, O_WRONLY | O_CREAT | O_EXCL, 0600);
        attempt++;
    } while (fd < 0 && errno == EEXIST && attempt < 10000);
    if (fd < 0 || !(f = fdopen(fd, "wb"))) {
        perror("gwm: creating screenshot");
        if (fd >= 0) { close(fd); unlink(fname); }
        free(idat);
        return;
    }
    fwrite(sig, 1, 8, f);
    png_be32(hdr, (unsigned long)m->w);
    png_be32(hdr + 4, (unsigned long)m->h);
    hdr[8] = 8;                     /* bit depth   */
    hdr[9] = 2;                     /* RGB         */
    hdr[10] = hdr[11] = hdr[12] = 0;
    png_chunk(f, "IHDR", hdr, 13);
    png_chunk(f, "IDAT", idat, ip);
    png_chunk(f, "IEND", NULL, 0);
    {
        int failed = ferror(f);
        if (fclose(f) != 0 || failed) {
            fprintf(stderr, "gwm: failed to write %s\n", fname);
            unlink(fname);
        }
    }
    free(idat);
}

/* ---- key/button grabs ------------------------------------------------ */
static void grab_key(KeySym ks, unsigned mods) {
    KeyCode kc = XKeysymToKeycode(dpy, ks);
    unsigned extra[] = { 0, LockMask, Mod2Mask, LockMask | Mod2Mask };
    int i;
    if (!kc) return;
    for (i = 0; i < 4; i++)
        XGrabKey(dpy, kc, mods | extra[i], root, True,
                 GrabModeAsync, GrabModeAsync);
}
static void grab_button(unsigned btn, unsigned mods) {
    unsigned extra[] = { 0, LockMask, Mod2Mask, LockMask | Mod2Mask };
    int i;
    for (i = 0; i < 4; i++)
        XGrabButton(dpy, btn, mods | extra[i], root, False,
                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, None, None);
}
/* At non-unit zoom the last pointer sample can belong to a different
 * window. Freeze the press at the root until it can be replayed against
 * the geometry at that exact pixel, even when it started over empty space. */
static void update_button_grabs(void) {
    static int was_zoomed = -1;
    int zoomed = zoom != 1.0;
    unsigned b;
    if (zoomed == was_zoomed) return;
    was_zoomed = zoomed;
    for (b = Button1; b <= Button5; b++) {
        XUngrabButton(dpy, b, AnyModifier, root);
        if (zoomed) {
            XGrabButton(dpy, b, AnyModifier, root, False,
                        ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                        GrabModeSync, GrabModeAsync, None, None);
        }
        /* Retain shortcuts even if a conflicting global binding prevented
         * the broader grab from succeeding. */
        if (b != Button2) grab_button(b, MOD);
    }
}

static void setup_grabs(void) {
    KeySym keys[] = { XK_Left, XK_Right, XK_Up, XK_Down, XK_equal, XK_plus,
                      XK_minus, XK_0, XK_r, XK_q, XK_m, XK_l, XK_f, XK_Return,
                      XK_Tab, XK_e, XK_1, XK_2, XK_3, XK_4, XK_5, XK_6,
                      XK_7, XK_8, XK_9 };
    unsigned i;
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        grab_key(keys[i], MOD);
        grab_key(keys[i], MOD | ShiftMask);
    }
    grab_key(XK_Print, 0);          /* PrintScreen, no modifier */
    update_button_grabs();
}

/* ---- input handling -------------------------------------------------- */
static void key_normal(KeySym ks, unsigned state) {
    int shift = (state & ShiftMask) != 0;
    double step = 0.35 * SW;
    switch (ks) {
    case XK_Left:  shift ? snap_client(focused, SNAP_L) : pan(-step, 0); break;
    case XK_Right: shift ? snap_client(focused, SNAP_R) : pan(step, 0);  break;
    case XK_Up:    shift ? snap_client(focused, SNAP_FULL) : pan(0, -0.35 * SH); break;
    case XK_Down:  shift ? snap_client(focused, SNAP_NONE) : pan(0, 0.35 * SH);  break;
    case XK_equal: case XK_plus:
        set_zoom_at(tzoom * 1.3, SW / 2.0, SH / 2.0); break;
    case XK_minus:
        set_zoom_at(tzoom / 1.3, SW / 2.0, SH / 2.0); break;
    case XK_0:
        set_zoom_at(1.0, SW / 2.0, SH / 2.0); break;
    case XK_r:
        open_launcher(); break;
    case XK_m:
        if (tmopen) close_tm(); else open_tm();
        break;
    case XK_l:
        if (shift) running = 0;        /* log out (ends the X session)   */
        else spawn(locker_cmd);        /* lock screen (i3lock etc.)      */
        break;
    case XK_f:
        snap_client(focused, SNAP_FULL);   /* same as the green button */
        break;
    case XK_q:
        close_client(focused); break;
    case XK_Return:
        spawn("x-terminal-emulator || xterm"); break;
    case XK_Tab: {
        Client *c = next_client(focused);
        if (c) fly_to(c);
        break; }
    case XK_e:
        if (shift) running = 0;
        break;
    case XK_Print:
        save_screenshot(); break;
    case XK_1: case XK_2: case XK_3: case XK_4: case XK_5:
    case XK_6: case XK_7: case XK_8: case XK_9:
        if (shift) send_to_ws(focused, (int)(ks - XK_1));
        else       switch_ws((int)(ks - XK_1));
        break;
    default: break;
    }
}

static void start_drag(Client *c, XButtonEvent *ev, int mode, int edges) {
    drag_c = c;
    drag_mode = mode;
    drag_button = ev->button;
    drag_moved = 0;
    drag_edges = edges;
    drag_sx = ev->x_root; drag_sy = ev->y_root;
    if (c) {
        drag_wx = c->x; drag_wy = c->y; drag_ww = c->w; drag_wh = c->h;
    } else {
        drag_vx = tvx; drag_vy = tvy;
    }
}

static void button_press(XButtonEvent *ev) {
    Client *c;
    int shortcut = ev->window == root &&
        (ev->state & ~(LockMask | Mod2Mask)) == MOD && ev->button != Button2;
    if (zoom != 1.0 && (pcx != ev->x_root || pcy != ev->y_root)) {
        pcx = ev->x_root; pcy = ev->y_root;
        apply_all_geometry();
    }
    if (ev->window == root) {
        /* A pointer poll may already have moved the windows while this
         * press was queued. Its original subwindow can still be stale. */
        if (zoom != 1.0 && !shortcut) {
            Window r;
            int x, y, wx, wy;
            unsigned mask;
            XQueryPointer(dpy, root, &r, &ev->subwindow, &x, &y, &wx, &wy, &mask);
        }
        if (!shortcut && ev->subwindow != None) {
            XAllowEvents(dpy, ReplayPointer, ev->time);
            return;
        }
        /* A shortcut or canvas press is handled by us. Thaw before any
         * early return, including a modifier-click on empty canvas. */
        XAllowEvents(dpy, AsyncPointer, ev->time);
    }
    if (drag_mode) {
        XAllowEvents(dpy, AsyncPointer, ev->time);
        return;
    }
    if (ev->window == lwin) {
        /* clicking a history row re-runs it; clicking elsewhere in the
         * launcher (the input row) does nothing special */
        if (lopen) launcher_click(ev);
        return;
    }
    if (lopen) close_launcher();   /* clicking away dismisses the launcher */
    if (notclose_at) close_notif();     /* any click dismisses the notif  */
    if (ev->window == tmwin) {
        int row = (ev->y - tm_rowtop) / TM_ROWH;
        if (ev->button == Button4 || ev->button == Button5) {
            tm_first += ev->button == Button4 ? -3 : 3;
            tm_click_win = None;
            draw_tm();
        } else if (ev->button == Button1 && ev->y >= tm_rowtop &&
                   row < tm_visible && tm_first + row < tm_nrows) {
            Client *v = tm_rows[tm_first + row];
            /* A redraw can reorder rows between two clicks. */
            if (v->win == tm_click_win && ev->time - tm_click_time < 450) {
                close_tm();
                if (v->ws != cur_ws) switch_ws(v->ws);
                unminimize_client(v);
                fly_to(v);
                skip_enters();
                return;
            }
            tm_click_win = v->win;
            tm_click_time = ev->time;
        }
        return;
    }
    if (tmopen) close_tm();        /* clicking away dismisses it */
    if (shortcut) {
        if (ev->button == Button4 || ev->button == Button5) {
            zoom_step_at(ev->button == Button4, ev->x_root, ev->y_root);
            return;
        }
        c = client_at(ev->x_root, ev->y_root);
        if (!c || c->fullscreen) return;
        focus_client(c);
        raise_client(c);
        start_drag(c, ev, ev->button == Button3 ? 2 : 1,
                   ev->button == Button3 ? (EDGE_E | EDGE_S) : 0);
        return;
    }
    c = find_by_frame(ev->window);
    if (c && eligible(c) && !c->fullscreen) {
        /* click on decorations (title bar / resize bands) */
        Hit zone; int edges;
        if (ev->button != Button1) return;
        zone = decor_zone(c, ev->x_root, ev->y_root, &edges);
        focus_client(c);
        raise_client(c);
        switch (zone) {
        case HIT_CLOSE: close_client(c); return;
        case HIT_MIN:   minimize_client(c); return;
        case HIT_MAX:   snap_client(c, SNAP_FULL); return;
        case HIT_TITLE:
            start_drag(c, ev, 1, 0);
            XGrabPointer(dpy, root, False,
                         ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None,
                         cur_move, ev->time);
            ptr_grabbed = 1;
            return;
        case HIT_RESIZE:
            start_drag(c, ev, 2, edges);
            XGrabPointer(dpy, root, False,
                         ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None,
                         edge_cursor(edges), ev->time);
            ptr_grabbed = 1;
            return;
        default: return;
        }
    }
    if (ev->window == root && ev->subwindow == None) {
        /* empty canvas: drag to pan */
        if (ev->button != Button1) return;
        start_drag(NULL, ev, 3, 0);
        XGrabPointer(dpy, root, False, ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync, None, cur_move, ev->time);
        ptr_grabbed = 1;
        return;
    }
    /* sync click-to-focus grab on a client window */
    c = find_client(ev->window);
    if (c && eligible(c)) { focus_client(c); raise_client(c); }
    XAllowEvents(dpy, ReplayPointer, ev->time);
}

static void set_cursor(Cursor cur) {
    if (cur == cur_current) return;
    cur_current = cur;
    XDefineCursor(dpy, root, cur);
}

static void drag_to(int x, int y) {
    double dx = x - drag_sx, dy = y - drag_sy;
    if (!drag_moved) {
        if (dx == 0 && dy == 0) return;
        if (drag_mode == 1 && drag_c && drag_c->snapped) {
            if (fabs(dx) < 4 && fabs(dy) < 4) return;
            double fx = (drag_sx - w2sx(drag_c->x)) / (drag_c->w * zoom);
            drag_c->w = drag_c->sw; drag_c->h = drag_c->sh;
            drag_wx = s2wx(drag_sx) - fx * drag_c->w;
            drag_c->snapped = SNAP_NONE;
        }
        drag_moved = 1;
    }
    if (drag_mode == 1 && drag_c) {
        drag_c->x = drag_wx + dx / zoom;
        drag_c->y = drag_wy + dy / zoom;
        apply_geometry(drag_c);
        dirty = 1;
    } else if (drag_mode == 2 && drag_c) {
        double nw = drag_ww, nh = drag_wh;
        if (drag_edges & EDGE_E) nw = fmax(60, drag_ww + dx / zoom);
        if (drag_edges & EDGE_S) nh = fmax(40, drag_wh + dy / zoom);
        if (drag_edges & EDGE_W) {
            nw = fmax(60, drag_ww - dx / zoom);
            drag_c->x = drag_wx + (drag_ww - nw);
        }
        if (drag_edges & EDGE_N) {
            nh = fmax(40, drag_wh - dy / zoom);
            drag_c->y = drag_wy + (drag_wh - nh);
        }
        drag_c->w = nw; drag_c->h = nh;
        drag_c->snapped = SNAP_NONE;
        apply_geometry(drag_c);
        dirty = 1;
    } else if (drag_mode == 3) {
        tvx = drag_vx - dx / zoom;
        tvy = drag_vy - dy / zoom;
        dirty = 1;
    }
}

static void motion(XMotionEvent *ev) {
    if (drag_mode) {
        drag_to(ev->x_root, ev->y_root);
    } else {
        /* idle motion: cursor feedback + button hover state */
        Client *c = find_by_frame(ev->window);
        Client *nh = NULL;
        Hit nhit = HIT_NONE;
        if (c) {
            int edges;
            Hit zone = decor_zone(c, ev->x_root, ev->y_root, &edges);
            if (zone == HIT_RESIZE) set_cursor(edge_cursor(edges));
            else set_cursor(cur_norm);
            if (zone >= HIT_CLOSE && zone <= HIT_MAX) { nh = c; nhit = zone; }
        } else if (ev->window == root) {
            set_cursor(cur_norm);
        }
        if (nh != hover_c || nhit != hover_hit) {
            hover_c = nh; hover_hit = nhit;
            dirty = 1;
        }
    }
}

static void button_release(XButtonEvent *ev) {
    if (!drag_mode || ev->button != drag_button) return;
    drag_to(ev->x_root, ev->y_root);
    if (ptr_grabbed) {
        XUngrabPointer(dpy, ev->time);
        ptr_grabbed = 0;
    }
    if (drag_mode == 1 && drag_c && drag_moved) {
        /* corners snap to quarters (generous zones), edges to halves/full */
        int cz = 48;
        int L = ev->x_root <= cz,      R = ev->x_root >= SW - cz - 1;
        int T = ev->y_root <= cz,      B = ev->y_root >= SH - cz - 1;
        if (L && T)                     snap_client(drag_c, SNAP_TL);
        else if (R && T)                snap_client(drag_c, SNAP_TR);
        else if (L && B)                snap_client(drag_c, SNAP_BL);
        else if (R && B)                snap_client(drag_c, SNAP_BR);
        else if (ev->x_root <= 4)       snap_client(drag_c, SNAP_L);
        else if (ev->x_root >= SW - 5)  snap_client(drag_c, SNAP_R);
        else if (ev->y_root <= 4)       snap_client(drag_c, SNAP_FULL);
    }
    drag_mode = 0;
    drag_c = NULL;
}

/* ---- event dispatch -------------------------------------------------- */
static void handle_event(XEvent *ev) {
    switch (ev->type) {
    case MapRequest: {
        XWindowAttributes wa;
        if (!XGetWindowAttributes(dpy, ev->xmaprequest.window, &wa)) break;
        if (wa.override_redirect) break;
        if (wa.class != InputOnly) manage(ev->xmaprequest.window, &wa);
        XMapWindow(dpy, ev->xmaprequest.window);
        break; }
    case MapNotify: {
        Client *c = find_client(ev->xmap.window);
        XWindowAttributes wa;
        /* One notification on the root is enough. Tray children and
         * our own input-only frames are never top-level clients. */
        if (ev->xmap.event != root || (c && (c->mapped || c->screenspace))) break;
        if (!c || c->is_or) {
            if (!XGetWindowAttributes(dpy, ev->xmap.window, &wa) ||
                wa.class == InputOnly || wa.map_state != IsViewable) break;
            if (!c) {
                manage(ev->xmap.window, &wa);
                c = find_client(ev->xmap.window);
            }
        }
        if (c) {
            mapped_client(c, &wa);
            if (eligible(c)) { focus_client(c); raise_client(c); }
            if (tmopen && !c->is_or) draw_tm();
        }
        break; }
    case UnmapNotify: {
        Client *c = find_client(ev->xunmap.window);
        if (c && c->mapped && !c->screenspace) {
            c->mapped = 0;
            free_pict(c);
            if (c->frame) XUnmapWindow(dpy, c->frame);
            if (focused == c) focus_top();
            if (!c->is_or) {
                XDeleteProperty(dpy, c->win, A_WM_STATE);
                update_client_list();
                if (tmopen) draw_tm();
            }
            dirty = 1;
        }
        break; }
    case DestroyNotify: {
        Client *c = find_client(ev->xdestroywindow.window);
        if (c) unmanage(c);
        else tray_remove(ev->xdestroywindow.window);
        break; }
    case ConfigureRequest: {
        XConfigureRequestEvent *cr = &ev->xconfigurerequest;
        Client *c = find_client(cr->window);
        if (c && !c->is_or && !c->screenspace) {
            /* Stacking requests and no-op resizes must not discard a
             * snap. A fullscreen client receives its actual geometry. */
            if (!c->fullscreen) {
                int changed = 0;
                if (eligible(c) && (cr->value_mask & CWX) && cr->x != c->lx) {
                    c->x = cr->x - anchor_x() + vx;
                    changed = 1;
                }
                if (eligible(c) && (cr->value_mask & CWY) && cr->y != c->ly) {
                    c->y = cr->y - anchor_y() + vy;
                    changed = 1;
                }
                if ((cr->value_mask & CWWidth) && cr->width != c->lw) {
                    c->w = cr->width; changed = 1;
                }
                if ((cr->value_mask & CWHeight) && cr->height != c->lh) {
                    c->h = cr->height; changed = 1;
                }
                if (changed) { c->snapped = SNAP_NONE; apply_geometry(c); }
            }
            if ((cr->value_mask & CWStackMode) && cr->detail == Above &&
                !(cr->value_mask & CWSibling) && eligible(c)) raise_client(c);
            send_configure(c);
            dirty = 1;
        } else {
            XWindowChanges wc;
            wc.x = cr->x; wc.y = cr->y;
            wc.width = cr->width; wc.height = cr->height;
            wc.border_width = cr->border_width;
            wc.sibling = cr->above; wc.stack_mode = cr->detail;
            XConfigureWindow(dpy, cr->window, (unsigned)cr->value_mask, &wc);
        }
        break; }
    case ConfigureNotify: {
        XConfigureEvent *ce = &ev->xconfigure;
        if (ce->window == root) {
            SW = ce->width; SH = ce->height;
            update_monitors();
            make_backbuffer();
            load_wallpaper();   /* re-scale to the new resolution */
            for (Client *i = clients; i; i = i->next) {
                if (i->fullscreen || i->snapped) refit_client(i);
                apply_geometry(i);
            }
            if (tmopen) draw_tm();
            if (lopen) draw_launcher();
            dirty = 1;
            break;
        }
        Client *c = find_client(ce->window);
        if (c && c->is_or) {
            if (!c->mapped || ce->serial < c->move_serial ||
                (ce->x == c->lx && ce->y == c->ly &&
                 ce->width == c->lw && ce->height == c->lh)) break;
            /* The app repositioned a live menu or submenu. */
            c->x = ce->x - anchor_x() + vx;
            c->y = ce->y - anchor_y() + vy;
            c->lx = ce->x; c->ly = ce->y;
            if (ce->width != c->lw || ce->height != c->lh) {
                c->w = ce->width; c->h = ce->height;
                c->lw = ce->width; c->lh = ce->height;
                free_pict(c);
            }
            dirty = 1;
        } else if (c && (ce->width != c->lw || ce->height != c->lh)) {
            c->lw = ce->width; c->lh = ce->height;
            free_pict(c);
            dirty = 1;
        }
        break; }
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (lopen) launcher_key(&ev->xkey);
        else key_normal(ks, ev->xkey.state);
        break; }
    case PropertyNotify: {
        Client *c = find_client(ev->xproperty.window);
        if (c && (ev->xproperty.atom == XA_WM_NAME ||
                  ev->xproperty.atom == A_NET_WM_NAME))
            update_title(c);
        if (c && ev->xproperty.atom == A_NET_WM_ICON) {
            free_icon(c);
            if (tmopen) draw_tm();
        }
        break; }
    case ButtonPress:   button_press(&ev->xbutton); break;
    case ButtonRelease: button_release(&ev->xbutton); break;
    case MotionNotify:
        /* Do not pull a later motion across a button release. */
        while (XEventsQueued(dpy, QueuedAlready)) {
            XEvent next;
            XPeekEvent(dpy, &next);
            if (next.type != MotionNotify || next.xmotion.window != ev->xmotion.window ||
                next.xmotion.state != ev->xmotion.state) break;
            XNextEvent(dpy, ev);
        }
        motion(&ev->xmotion);
        break;
    case EnterNotify: {
        Client *c;
        static int lex = -1, ley = -1;
        if (lopen || drag_mode) break;
        if (ev->xcrossing.mode != NotifyNormal) break;
        /* only focus-follow when the pointer actually moved (ignore
         * Enter events caused by windows moving under the pointer) */
        if (ev->xcrossing.x_root == lex && ev->xcrossing.y_root == ley) break;
        lex = ev->xcrossing.x_root; ley = ev->xcrossing.y_root;
        c = find_client(ev->xcrossing.window);
        if (!c) c = find_by_frame(ev->xcrossing.window);
        if (c && eligible(c)) focus_client(c);
        break; }
    case LeaveNotify: {
        Client *c = find_by_frame(ev->xcrossing.window);
        if (c && hover_c == c) {
            hover_c = NULL; hover_hit = HIT_NONE;
            dirty = 1;
        }
        break; }
    case Expose:
        if (ev->xexpose.window == lwin && lopen && ev->xexpose.count == 0)
            draw_launcher();
        if (ev->xexpose.window == tmwin && tmopen && ev->xexpose.count == 0)
            draw_tm();
        if (ev->xexpose.window == notwin && notclose_at && ev->xexpose.count == 0)
            draw_notif();
        break;
    case ClientMessage: {
        XClientMessageEvent *cm = &ev->xclient;
        Client *c;
        if (cm->message_type == A_GWM_ZOOM && cm->window == tmwin) {
            Window r, child;
            int x, y, wx, wy;
            unsigned mask;
            if (cm->format == 32 && (cm->data.l[0] == 1 || cm->data.l[0] == -1) &&
                XQueryPointer(dpy, root, &r, &child, &x, &y, &wx, &wy, &mask))
                zoom_step_at(cm->data.l[0] == 1, x, y);
            break;
        }
        if (cm->message_type == A_TRAY_OPCODE && cm->window == tmwin) {
            if (cm->data.l[1] == 0)   /* SYSTEM_TRAY_REQUEST_DOCK */
                tray_dock((Window)cm->data.l[2]);
            break;
        }
        c = find_client(cm->window);
        if (!c) break;
        if (cm->message_type == A_NET_WM_STATE) {
            /* 0 = remove, 1 = add, 2 = toggle */
            if ((Atom)cm->data.l[1] == A_NET_WM_STATE_FS ||
                (Atom)cm->data.l[2] == A_NET_WM_STATE_FS) {
                int on = cm->data.l[0] == 1 ||
                         (cm->data.l[0] == 2 && !c->fullscreen);
                set_fullscreen(c, on);
            }
        } else if (cm->message_type == A_NET_ACTIVE) {
            if (!listed(c)) break;
            if (c->ws != cur_ws) switch_ws(c->ws);
            unminimize_client(c);
            if (eligible(c)) {
                double rx = w2sx(c->x), ry = w2sy(c->y);
                double rw = c->w * zoom, rh = c->h * zoom;
                focus_client(c);
                raise_client(c);
                /* only travel the canvas when it's actually offscreen */
                if (rx + rw <= 0 || ry + rh <= 0 || rx >= SW || ry >= SH)
                    fly_to(c);
            }
        }
        break; }
    case MappingNotify: {
        XMappingEvent *me = &ev->xmapping;
        XRefreshKeyboardMapping(me);
        if (me->request == MappingKeyboard) {
            XUngrabKey(dpy, AnyKey, AnyModifier, root);
            setup_grabs();
        }
        break; }
    default:
#if HAVE_DAMAGE
        if (ev->type == damage_ev + XDamageNotify) {
            XDamageNotifyEvent *de = (XDamageNotifyEvent *)ev;
            Client *dc = find_client(de->drawable);
            if (!dc || dc->damage != de->damage) break;
            dc->damage_pending = 1;
            if (dc->mapped && !dc->minimized && dc->ws == cur_ws) {
                /* damaged box in screen px (window px == world units) */
                int x1, y1, x2, y2;
                if (dc->screenspace) {
                    x1 = dc->lx + de->area.x;
                    y1 = dc->ly + de->area.y;
                    x2 = x1 + de->area.width;
                    y2 = y1 + de->area.height;
                } else {
                    x1 = (int)floor(w2sx(dc->x + de->area.x));
                    y1 = (int)floor(w2sy(dc->y + de->area.y));
                    x2 = x1 + (int)ceil(de->area.width * zoom) + 1;
                    y2 = y1 + (int)ceil(de->area.height * zoom) + 1;
                }
                x1 -= 2; y1 -= 2; x2 += 2; y2 += 2;
                if (!pdirty) {
                    dmgx1 = x1; dmgy1 = y1; dmgx2 = x2; dmgy2 = y2;
                    pdirty = 1;
                } else {
                    if (x1 < dmgx1) dmgx1 = x1;
                    if (y1 < dmgy1) dmgy1 = y1;
                    if (x2 > dmgx2) dmgx2 = x2;
                    if (y2 > dmgy2) dmgy2 = y2;
                }
            }
        }
#endif
        break;
    }
}

/* The per-screen selection goes away with GWM. DialPad commands target
 * its owner directly, without injecting key or wheel events into apps. */
static int request_zoom(int direction) {
    Window owner = XGetSelectionOwner(dpy, A_GWM_ZOOM);
    XEvent e = {0};
    if (owner == None) {
        fprintf(stderr, "gwm: no running GWM with zoom support on this display\n");
        return 1;
    }
    e.xclient.type = ClientMessage;
    e.xclient.window = owner;
    e.xclient.message_type = A_GWM_ZOOM;
    e.xclient.format = 32;
    e.xclient.data.l[0] = direction;
    return XSendEvent(dpy, owner, False, NoEventMask, &e) ? 0 : 1;
}

/* ---- setup ----------------------------------------------------------- */
int main(int argc, char **argv) {
    XSetWindowAttributes swa;
    XRenderPictureAttributes pa;
    XWindowAttributes rwa;
    int cev, cerr, maj, min;
    int xfd, direction = 0;
    char zoom_name[32];

    if (argc == 2 && !strcmp(argv[1], "--zoom-in")) direction = 1;
    else if (argc == 2 && !strcmp(argv[1], "--zoom-out")) direction = -1;
    else if (argc != 1) {
        fprintf(stderr, "usage: gwm [--zoom-in | --zoom-out]\n");
        return 2;
    }

    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "gwm: cannot open display\n"); return 1; }
    scr = DefaultScreen(dpy);
    snprintf(zoom_name, sizeof zoom_name, "_GWM_ZOOM_S%d", scr);
    A_GWM_ZOOM = XInternAtom(dpy, zoom_name, False);
    if (direction) {
        int status = request_zoom(direction);
        XCloseDisplay(dpy);
        return status;
    }
    load_config();
    root = RootWindow(dpy, scr);
    SW = DisplayWidth(dpy, scr);
    SH = DisplayHeight(dpy, scr);
    visual = DefaultVisual(dpy, scr);
    depth = DefaultDepth(dpy, scr);

    signal(SIGCHLD, SIG_IGN);

    /* become the WM */
    wm_running_err = 0;
    XSetErrorHandler(xerror_start);
    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask |
                            StructureNotifyMask | ButtonPressMask |
                            ButtonReleaseMask | PointerMotionMask);
    XSync(dpy, False);
    if (wm_running_err) {
        fprintf(stderr, "gwm: another window manager is running\n");
        return 1;
    }
    XSetErrorHandler(xerror);

    if (!XCompositeQueryExtension(dpy, &cev, &cerr) ||
        !XRenderQueryExtension(dpy, &cev, &cerr)) {
        fprintf(stderr, "gwm: need Composite and Render extensions\n");
        return 1;
    }
    XCompositeQueryVersion(dpy, &maj, &min);
#if HAVE_DAMAGE
    {
        if (!XDamageQueryExtension(dpy, &damage_ev, &damage_error)) {
            fprintf(stderr, "gwm: Damage extension missing\n");
            return 1;
        }
    }
#endif

    XCompositeRedirectSubwindows(dpy, root, CompositeRedirectManual);

    fmt_rgb  = XRenderFindVisualFormat(dpy, visual);
    fmt_argb = XRenderFindStandardFormat(dpy, PictStandardARGB32);
    XGetWindowAttributes(dpy, root, &rwa);
    pa.subwindow_mode = IncludeInferiors;
    rootpict = XRenderCreatePicture(dpy, root, fmt_rgb, CPSubwindowMode, &pa);
    update_monitors();
    make_backbuffer();
    load_wallpaper();

    A_WM_PROTOCOLS  = XInternAtom(dpy, "WM_PROTOCOLS", False);
    A_WM_DELETE     = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    A_WM_STATE      = XInternAtom(dpy, "WM_STATE", False);
    A_NET_SUPPORTING= XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False);
    A_NET_WM_NAME   = XInternAtom(dpy, "_NET_WM_NAME", False);
    A_NET_ACTIVE    = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    A_UTF8          = XInternAtom(dpy, "UTF8_STRING", False);
    A_NET_WM_PID    = XInternAtom(dpy, "_NET_WM_PID", False);
    A_NET_WM_ICON   = XInternAtom(dpy, "_NET_WM_ICON", False);
    A_WM_TAKE_FOCUS = XInternAtom(dpy, "WM_TAKE_FOCUS", False);
    A_NET_SUPPORTED = XInternAtom(dpy, "_NET_SUPPORTED", False);
    A_NET_CLIENT_LIST = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    A_NET_WM_STATE  = XInternAtom(dpy, "_NET_WM_STATE", False);
    A_NET_WM_STATE_FS = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);

    {
        Atom sup[] = { A_NET_SUPPORTED, A_NET_SUPPORTING, A_NET_WM_NAME,
                       A_NET_ACTIVE, A_NET_CLIENT_LIST, A_NET_WM_STATE,
                       A_NET_WM_STATE_FS, A_NET_WM_PID, A_NET_WM_ICON };
        XChangeProperty(dpy, root, A_NET_SUPPORTED, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)sup,
                        (int)(sizeof sup / sizeof sup[0]));
    }

    /* EWMH check window */
    {
        Window chk = XCreateSimpleWindow(dpy, root, -100, -100, 1, 1, 0, 0, 0);
        XChangeProperty(dpy, chk, A_NET_SUPPORTING, XA_WINDOW, 32,
                        PropModeReplace, (unsigned char *)&chk, 1);
        XChangeProperty(dpy, chk, A_NET_WM_NAME, A_UTF8, 8, PropModeReplace,
                        (unsigned char *)"GWM", 3);
        XChangeProperty(dpy, root, A_NET_SUPPORTING, XA_WINDOW, 32,
                        PropModeReplace, (unsigned char *)&chk, 1);
        XChangeProperty(dpy, root, A_NET_WM_NAME, A_UTF8, 8, PropModeReplace,
                        (unsigned char *)"GWM", 3);
    }

    cur_norm = XCreateFontCursor(dpy, XC_left_ptr);
    cur_move = XCreateFontCursor(dpy, XC_fleur);
    cur_h    = XCreateFontCursor(dpy, XC_sb_h_double_arrow);
    cur_v    = XCreateFontCursor(dpy, XC_sb_v_double_arrow);
    cur_nw   = XCreateFontCursor(dpy, XC_top_left_corner);
    cur_ne   = XCreateFontCursor(dpy, XC_top_right_corner);
    cur_sw   = XCreateFontCursor(dpy, XC_bottom_left_corner);
    cur_se   = XCreateFontCursor(dpy, XC_bottom_right_corner);
    cur_current = cur_norm;
    XDefineCursor(dpy, root, cur_norm);

    /* launcher window */
    swa.override_redirect = True;
    swa.background_pixel = 0;
    swa.event_mask = ExposureMask | ButtonPressMask;
    lwin = XCreateWindow(dpy, root, (SW - LAUNCHER_W) / 2, 10,
                         LAUNCHER_W, LAUNCHER_H, 0, (int)depth, InputOutput,
                         visual, CWOverrideRedirect | CWBackPixel | CWEventMask,
                         &swa);
    lgc = XCreateGC(dpy, lwin, 0, NULL);
    lfont = XLoadQueryFont(dpy, "9x15");
    if (!lfont) lfont = XLoadQueryFont(dpy, "fixed");
    if (lfont) XSetFont(dpy, lgc, lfont->fid);
    dgc = XCreateGC(dpy, backpm, 0, NULL);
    if (lfont) XSetFont(dpy, dgc, lfont->fid);
    lclient = calloc(1, sizeof(Client));
    lclient->win = lwin;
    lclient->screenspace = 1;
    lclient->lx = (SW - LAUNCHER_W) / 2; lclient->ly = 10;
    lclient->lw = LAUNCHER_W; lclient->lh = LAUNCHER_H;
    attach_top(lclient);

    /* battery-warning popup (hidden until needed) */
    swa.event_mask = ExposureMask | ButtonPressMask;
    notwin = XCreateWindow(dpy, root, SW - NOT_W - 20, 20,
                           NOT_W, NOT_H, 0, (int)depth, InputOutput,
                           visual, CWOverrideRedirect | CWBackPixel | CWEventMask,
                           &swa);
    notgc = XCreateGC(dpy, notwin, 0, NULL);
    if (lfont) XSetFont(dpy, notgc, lfont->fid);
    notclient = calloc(1, sizeof(Client));
    notclient->win = notwin;
    notclient->screenspace = 1;
    notclient->lx = SW - NOT_W - 20; notclient->ly = 20;
    notclient->lw = NOT_W; notclient->lh = NOT_H;
    attach_top(notclient);

    /* task manager window (Super+M) */
    swa.event_mask = ExposureMask | ButtonPressMask | SubstructureNotifyMask;
    tmwin = XCreateWindow(dpy, root, (SW - TM_W) / 2, SH / 3, TM_W, 200, 0,
                          (int)depth, InputOutput, visual,
                          CWOverrideRedirect | CWBackPixel | CWEventMask,
                          &swa);
    /* become the XEmbed system tray (nm-applet, volume icons, ...) */
    {
        char selname[32];
        snprintf(selname, sizeof selname, "_NET_SYSTEM_TRAY_S%d", scr);
        A_TRAY_SEL    = XInternAtom(dpy, selname, False);
        A_TRAY_OPCODE = XInternAtom(dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
        A_TRAY_ORIENT = XInternAtom(dpy, "_NET_SYSTEM_TRAY_ORIENTATION", False);
        A_MANAGER     = XInternAtom(dpy, "MANAGER", False);
        A_XEMBED      = XInternAtom(dpy, "_XEMBED", False);
        XSetSelectionOwner(dpy, A_TRAY_SEL, tmwin, CurrentTime);
        if (XGetSelectionOwner(dpy, A_TRAY_SEL) == tmwin) {
            long orient = 0;   /* horizontal */
            XEvent me;
            XChangeProperty(dpy, tmwin, A_TRAY_ORIENT, XA_CARDINAL, 32,
                            PropModeReplace, (unsigned char *)&orient, 1);
            memset(&me, 0, sizeof me);
            me.xclient.type = ClientMessage;
            me.xclient.window = root;
            me.xclient.message_type = A_MANAGER;
            me.xclient.format = 32;
            me.xclient.data.l[0] = CurrentTime;
            me.xclient.data.l[1] = (long)A_TRAY_SEL;
            me.xclient.data.l[2] = (long)tmwin;
            XSendEvent(dpy, root, False, StructureNotifyMask, &me);
        }
    }
    XSetSelectionOwner(dpy, A_GWM_ZOOM, tmwin, CurrentTime);
    /* announce ourselves as the compositor (_NET_WM_CM_Sn): browsers and
     * video players check this to pick compositor-aware render paths */
    {
        char cmname[32];
        snprintf(cmname, sizeof cmname, "_NET_WM_CM_S%d", scr);
        XSetSelectionOwner(dpy, XInternAtom(dpy, cmname, False), tmwin,
                           CurrentTime);
    }
    tmgc = XCreateGC(dpy, tmwin, 0, NULL);
    if (lfont) XSetFont(dpy, tmgc, lfont->fid);
    tmpict = XRenderCreatePicture(dpy, tmwin, fmt_rgb, 0, NULL);
    tmclient = calloc(1, sizeof(Client));
    tmclient->win = tmwin;
    tmclient->screenspace = 1;
    tmclient->lx = (SW - TM_W) / 2; tmclient->ly = SH / 3;
    tmclient->lw = TM_W; tmclient->lh = 200;
    attach_top(tmclient);

    setup_grabs();

    /* adopt pre-existing windows */
    {
        Window d1, d2, *wins = NULL; unsigned n, i;
        if (XQueryTree(dpy, root, &d1, &d2, &wins, &n)) {
            for (i = 0; i < n; i++) {
                XWindowAttributes wa;
                if (wins[i] == lwin) continue;
                if (!XGetWindowAttributes(dpy, wins[i], &wa)) continue;
                if (wa.class == InputOnly) continue;
                if (wa.map_state == IsViewable) {
                    manage(wins[i], &wa);
                    Client *c = find_client(wins[i]);
                    if (c && !c->screenspace) mapped_client(c, &wa);
                }
            }
            if (wins) XFree(wins);
        }
    }

    update_client_list();
    focus_top();
    XSync(dpy, False);
    xfd = ConnectionNumber(dpy);

    /* autostart programs from the config (space separated) */
    if (autostart_cmds[0]) {
        char *copy = strdup(autostart_cmds), *tok;
        for (tok = strtok(copy, " \t"); tok; tok = strtok(NULL, " \t"))
            spawn(tok);
        free(copy);
    }

    /* initial pointer position for the anchored layout */
    {
        Window r_, w_; int rx_, ry_, wx_, wy_; unsigned m_;
        if (XQueryPointer(dpy, root, &r_, &w_, &rx_, &ry_, &wx_, &wy_, &m_)) {
            pcx = rx_; pcy = ry_;
        } else { pcx = SW / 2.0; pcy = SH / 2.0; }
    }

    while (running) {
        XEvent ev;
        int animating;
        fd_set fds;
        struct timeval tv;

        while (XPending(dpy)) {
            XNextEvent(dpy, &ev);
            handle_event(&ev);
        }
#if HAVE_DAMAGE
        /* A final DamageNotify can precede DestroyNotify in the same
         * batch. Acknowledge only objects whose windows survived. */
        for (Client *c = clients; c; c = c->next) {
            if (c->damage_pending && c->mapped) {
                XDamageSubtract(dpy, c->damage, None, None);
                c->damage_pending = 0;
            }
        }
#endif
        /* keep the real layout anchored at the pointer while zoomed.
         * At 100% the anchor is identity — skip the synchronous
         * round-trip entirely (it costs latency on every wakeup). */
        if (tzoom != 1.0 || zoom != 1.0) {
            Window r_, w_; int rx_, ry_, wx_, wy_; unsigned m_;
            if (XQueryPointer(dpy, root, &r_, &w_, &rx_, &ry_, &wx_, &wy_, &m_)
                && ((int)pcx != rx_ || (int)pcy != ry_)) {
                pcx = rx_; pcy = ry_;
                if (zoom != 1.0) apply_all_geometry();
            }
        }
        if (now_s() - sys_sampled > 1.0) {
            sample_system();   /* keep graph history even while closed */
            if (tmopen) {
                tm_sample();
                draw_tm();
            }
        }
        if (notclose_at && now_s() >= notclose_at)
            close_notif();
        animating = step_animation();
#if HAVE_DAMAGE
        if (dirty || pdirty) paint();
        tv.tv_usec = (zoom != 1.0 || tmopen) ? 16000 : 250000;
#else
        paint();                       /* poll mode: repaint every tick */
        tv.tv_usec = 33000;
#endif
        tv.tv_sec = 0;
        if (animating)
            tv.tv_usec = (long)fmax(0, (next_frame - now_s()) * 1e6);
        XFlush(dpy);
        /* Synchronous Xlib calls above can read a button press into
         * Xlib's queue. The socket may now be empty even though the
         * pointer is frozen waiting for us to handle that event. */
        if (XEventsQueued(dpy, QueuedAlready)) continue;
        FD_ZERO(&fds);
        FD_SET(xfd, &fds);
        select(xfd + 1, &fds, NULL, NULL, &tv);
    }
    free(tm_rows);
    XCloseDisplay(dpy);
    return 0;
}
