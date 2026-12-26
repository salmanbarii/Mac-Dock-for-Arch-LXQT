#include "macdock.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/cursorfont.h>
#include <X11/extensions/shape.h>
#include <cairo/cairo.h>
#include <cairo/cairo-xlib.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

Dock g;

static volatile sig_atomic_t s_quit = 0;

static int dock_tray_window(Window w);
static void tray_remove(Window w, int destroyed);
static void clock_refresh_if_needed(void);

/* ------------------------------------------------------------------ */
/* Tiny utilities                                                     */
/* ------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    s_quit = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART, so poll() wakes up */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);

    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigaction(SIGHUP, &ign, NULL);
    sigaction(SIGPIPE, &ign, NULL);
}

static int x_error_handler(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    /* Windows belonging to tray clients and applications disappear all the
     * time; those errors are expected and harmless. */
    if (ev->error_code == BadWindow || ev->error_code == BadMatch ||
        ev->error_code == BadDrawable || ev->error_code == BadPixmap ||
        ev->error_code == BadCursor)
        return 0;
    char text[128];
    XGetErrorText(g.dpy, ev->error_code, text, sizeof(text));
    fprintf(stderr, "macdock: X error: %s (request %d, resource 0x%lx)\n",
            text, ev->request_code, ev->resourceid);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Atoms                                                              */
/* ------------------------------------------------------------------ */

#define INTERN(field, name) g.field = XInternAtom(g.dpy, (name), False)

void atoms_init(void)
{
    INTERN(a_net_client_list, "_NET_CLIENT_LIST");
    INTERN(a_net_active_window, "_NET_ACTIVE_WINDOW");
    INTERN(a_net_wm_name, "_NET_WM_NAME");
    INTERN(a_utf8_string, "UTF8_STRING");
    INTERN(a_wm_name, "WM_NAME");
    INTERN(a_wm_class, "WM_CLASS");
    INTERN(a_net_wm_state, "_NET_WM_STATE");
    INTERN(a_net_wm_state_hidden, "_NET_WM_STATE_HIDDEN");
    INTERN(a_net_wm_state_skip_taskbar, "_NET_WM_STATE_SKIP_TASKBAR");
    INTERN(a_net_wm_state_skip_pager, "_NET_WM_STATE_SKIP_PAGER");
    INTERN(a_net_wm_pid, "_NET_WM_PID");
    INTERN(a_net_wm_window_type, "_NET_WM_WINDOW_TYPE");
    INTERN(a_net_wm_window_type_dock, "_NET_WM_WINDOW_TYPE_DOCK");
    INTERN(a_net_wm_window_type_desktop, "_NET_WM_WINDOW_TYPE_DESKTOP");
    INTERN(a_net_wm_window_type_toolbar, "_NET_WM_WINDOW_TYPE_TOOLBAR");
    INTERN(a_net_wm_window_type_menu, "_NET_WM_WINDOW_TYPE_MENU");
    INTERN(a_net_wm_window_type_utility, "_NET_WM_WINDOW_TYPE_UTILITY");
    INTERN(a_net_wm_window_type_splash, "_NET_WM_WINDOW_TYPE_SPLASH");
    INTERN(a_net_wm_window_type_dialog, "_NET_WM_WINDOW_TYPE_DIALOG");
    INTERN(a_net_wm_window_type_normal, "_NET_WM_WINDOW_TYPE_NORMAL");
    INTERN(a_net_wm_window_type_popup_menu, "_NET_WM_WINDOW_TYPE_POPUP_MENU");
    INTERN(a_net_wm_window_type_dropdown_menu, "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU");
    INTERN(a_net_wm_window_type_tooltip, "_NET_WM_WINDOW_TYPE_TOOLTIP");
    INTERN(a_net_wm_window_type_notification, "_NET_WM_WINDOW_TYPE_NOTIFICATION");
    INTERN(a_net_wm_window_type_dnd, "_NET_WM_WINDOW_TYPE_DND");
    INTERN(a_net_wm_window_type_combo, "_NET_WM_WINDOW_TYPE_COMBO");
    INTERN(a_net_wm_strut, "_NET_WM_STRUT");
    INTERN(a_net_wm_strut_partial, "_NET_WM_STRUT_PARTIAL");
    INTERN(a_net_wm_state_sticky, "_NET_WM_STATE_STICKY");
    INTERN(a_net_wm_state_above, "_NET_WM_STATE_ABOVE");
    INTERN(a_net_system_tray_opcode, "_NET_SYSTEM_TRAY_OPCODE");
    INTERN(a_xembed, "_XEMBED");
    INTERN(a_manager, "MANAGER");
    INTERN(a_net_wm_icon, "_NET_WM_ICON");
    INTERN(a_net_current_desktop, "_NET_CURRENT_DESKTOP");
    INTERN(a_net_wm_desktop, "_NET_WM_DESKTOP");
    INTERN(a_net_wm_state_modal, "_NET_WM_STATE_MODAL");
    INTERN(a_net_wm_state_attached, "_NET_WM_STATE_ATTACHED");
    INTERN(a_wm_state, "WM_STATE");

    char tray_name[64];
    snprintf(tray_name, sizeof(tray_name), "_NET_SYSTEM_TRAY_S%d", g.screen);
    g.a_net_system_tray_s = XInternAtom(g.dpy, tray_name, False);
    snprintf(tray_name, sizeof(tray_name), "_MACDOCK_S%d", g.screen);
    g.a_macdock_selection = XInternAtom(g.dpy, tray_name, False);
}

/* ------------------------------------------------------------------ */
/* Clock and volume                                                   */
/* ------------------------------------------------------------------ */

static void clock_store(void)
{
    time_t t = time(NULL);
    struct tm tm;
    if (!localtime_r(&t, &tm))
        return;
    int minute = tm.tm_hour * 60 + tm.tm_min;
    if (minute == g.last_minute)
        return;
    g.last_minute = minute;

    if (g.cfg.clock_24h) {
        strftime(g.clock_time, sizeof(g.clock_time), "%H:%M", &tm);
    } else {
        strftime(g.clock_time, sizeof(g.clock_time), "%I:%M", &tm);
        if (g.clock_time[0] == '0')
            memmove(g.clock_time, g.clock_time + 1, strlen(g.clock_time));
    }
    strftime(g.clock_date, sizeof(g.clock_date), "%a %d", &tm);
    strftime(g.clock_tip, sizeof(g.clock_tip), "%A, %-d %B %Y", &tm);
}

static void clock_refresh_if_needed(void)
{
    time_t t = time(NULL);
    struct tm tm;
    if (!localtime_r(&t, &tm))
        return;
    int minute = tm.tm_hour * 60 + tm.tm_min;
    if (minute == g.last_minute)
        return;
    clock_store();
    if (g.back_surf)
        render_force_redraw();
}

static int run_sync(const char *cmd)
{
    pid_t p = fork();
    if (p < 0)
        return -1;
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > 2)
                close(dn);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    int st;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR)
        ;
    return 0;
}

void volume_refresh(void)
{
    FILE *fp = popen("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null; "
                     "pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null",
                     "r");
    if (!fp) {
        g.vol_known = 0;
        return;
    }
    char line[512];
    int got_mute = 0, mute = 0, pct = -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "Mute:")) {
            got_mute = 1;
            if (strstr(line, "yes"))
                mute = 1;
        }
        char *pc = strchr(line, '%');
        if (pc && pct < 0) {
            char *q = pc;
            while (q > line && isdigit((unsigned char)q[-1]))
                q--;
            if (q < pc)
                pct = atoi(q);
        }
    }
    pclose(fp);
    if (got_mute) {
        g.vol_known = 1;
        g.vol_muted = mute;
        if (pct >= 0)
            g.vol_percent = pct;
    } else {
        g.vol_known = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Window setup                                                       */
/* ------------------------------------------------------------------ */

static void set_cardinal_prop(Window w, Atom prop, Atom type, unsigned long *vals, int n)
{
    XChangeProperty(g.dpy, w, prop, type, 32, PropModeReplace,
                    (unsigned char *)vals, n);
}

static void apply_window_properties(void)
{
    Window w = g.win;

    XStoreName(g.dpy, w, "MacDock");
    XClassHint ch;
    ch.res_name = (char *)"macdock";
    ch.res_class = (char *)"MacDock";
    XSetClassHint(g.dpy, w, &ch);

    Atom utf8 = g.a_utf8_string;
    const char *title = "MacDock";
    XChangeProperty(g.dpy, w, g.a_net_wm_name, utf8, 8, PropModeReplace,
                    (const unsigned char *)title, (int)strlen(title));

    unsigned long pid = (unsigned long)getpid();
    set_cardinal_prop(w, g.a_net_wm_pid, XA_CARDINAL, &pid, 1);

    Atom type = g.a_net_wm_window_type_dock;
    XChangeProperty(g.dpy, w, g.a_net_wm_window_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&type, 1);

    Atom states[3] = {g.a_net_wm_state_sticky, g.a_net_wm_state_skip_taskbar,
                      g.a_net_wm_state_skip_pager};
    XChangeProperty(g.dpy, w, g.a_net_wm_state, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)states, 3);

    unsigned long desktop = 0xFFFFFFFFUL;
    set_cardinal_prop(w, g.a_net_wm_desktop, XA_CARDINAL, &desktop, 1);

    /* Deliberately no _NET_WM_STRUT: like the macOS Dock, MacDock floats over
     * the bottom of the screen and lets maximized windows fill the whole
     * work area behind it.  No blank reserved strip. */
}

static void create_x_resources(void)
{
    g.gc = XCreateGC(g.dpy, g.win, 0, NULL);
    g.mask = XCreatePixmap(g.dpy, g.win, (unsigned)g.win_w, (unsigned)g.win_h, 1);
    g.mask_gc = XCreateGC(g.dpy, g.mask, 0, NULL);
    g.back = XCreatePixmap(g.dpy, g.win, (unsigned)g.win_w, (unsigned)g.win_h,
                           (unsigned)g.depth);
    /* Use the rendered back buffer as the window background too.  When a
     * shape change exposes a new part of the window, the X server fills it
     * from the current frame instead of flashing the black background pixel. */
    XSetWindowBackgroundPixmap(g.dpy, g.win, g.back);
    g.back_surf = cairo_xlib_surface_create(g.dpy, g.back, g.visual, g.win_w, g.win_h);
    if (cairo_surface_status(g.back_surf) != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "macdock: could not create Cairo back buffer\n");
        exit(1);
    }
}

static void init_initial_layout(void)
{
    int dummy = 0;
    apps_sync_windows(&dummy);
    g.hover_active = 0;
    g.shape_hover = 0;
    g.hover_app = g.hover_ri = -1;
    render_compute_targets();
    g.shelf_w = g.shelf_tw;
    g.shelf_v = 0;
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        a->size = a->tsize;
        a->cx = a->tcx;
        a->vsize = a->vcx = 0;
        a->dot_mix = a->target_running;
        a->active_mix = a->target_active;
        a->bounce = 0;
        a->launch_start = -1;
    }
    layout_update_right_items();
}

/* ------------------------------------------------------------------ */
/* System tray (XEmbed)                                               */
/* ------------------------------------------------------------------ */

void tray_init(void)
{
    if (!g.cfg.enable_tray)
        return;
    XSetSelectionOwner(g.dpy, g.a_net_system_tray_s, g.win, CurrentTime);
    if (XGetSelectionOwner(g.dpy, g.a_net_system_tray_s) != g.win) {
        fprintf(stderr, "macdock: could not acquire the system tray selection\n");
        return;
    }
    g.tray_owned = 1;

    /* ICCCM MANAGER announcement: tells tray clients where to dock. */
    XClientMessageEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ClientMessage;
    ev.window = g.root;
    ev.message_type = g.a_manager;
    ev.format = 32;
    ev.data.l[0] = CurrentTime;
    ev.data.l[1] = (long)g.a_net_system_tray_s;
    ev.data.l[2] = (long)g.win;
    ev.data.l[3] = 0;
    ev.data.l[4] = 0;
    XSendEvent(g.dpy, g.root, False, StructureNotifyMask, (XEvent *)&ev);
    XFlush(g.dpy);
}

static void kick_all_from_main(void);

static void tray_sync_positions_now(void)
{
    if (!g.tray_owned || g.ntray <= 0)
        return;
    for (int i = 0; i < g.nritems; i++) {
        RightItem *it = &g.ritems[i];
        if (it->kind != RIGHT_TRAY)
            continue;
        int ti = it->tray_index;
        if (ti < 0 || ti >= g.ntray)
            continue;
        int x = (int)lround(it->x + (it->w - g.cfg.tray_size) * 0.5);
        int y = (int)lround(g.shelf_y + (g.cfg.shelf_height - g.cfg.tray_size) * 0.5);
        if (g.tray_last_x[ti] != x || g.tray_last_y[ti] != y) {
            XMoveWindow(g.dpy, g.tray_wins[ti], x, y);
            g.tray_last_x[ti] = x;
            g.tray_last_y[ti] = y;
        }
    }
}

void tray_sync_positions(void)
{
    tray_sync_positions_now();
}

static void tray_reset_positions(void)
{
    for (int i = 0; i < MAX_TRAY_ICONS; i++) {
        g.tray_last_x[i] = INT_MIN;
        g.tray_last_y[i] = INT_MIN;
    }
}

#define MAX_PENDING_TRAY 8

typedef struct PendingTray {
    Window win;
    double deadline;
} PendingTray;

static PendingTray s_pending_tray[MAX_PENDING_TRAY];
static int s_npending_tray;

static int tray_icon_depth_ok(Window w)
{
    /* Some clients use 32-bit icon windows.  Reparenting those into a 24-bit
     * parent is not allowed by X11, so politely ignore them. */
    XWindowAttributes wa;
    if (!XGetWindowAttributes(g.dpy, w, &wa))
        return 0;
    if (wa.depth != g.depth) {
        if (!g.tray_error_logged) {
            fprintf(stderr, "macdock: skipping a %d-bit tray icon (dock is %d-bit)\n",
                    wa.depth, g.depth);
            g.tray_error_logged = 1;
        }
        return 0;
    }
    return 1;
}

static int pending_tray_index(Window w)
{
    for (int i = 0; i < s_npending_tray; i++)
        if (s_pending_tray[i].win == w)
            return i;
    return -1;
}

static void pending_tray_remove_at(int idx)
{
    if (idx < 0 || idx >= s_npending_tray)
        return;
    for (int i = idx; i < s_npending_tray - 1; i++)
        s_pending_tray[i] = s_pending_tray[i + 1];
    s_npending_tray--;
}

static void pending_tray_clear(void)
{
    s_npending_tray = 0;
}

static int tray_window_wm_managed(Window w)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(g.dpy, w, &wa))
        return 0;
    if (wa.override_redirect)
        return 0;

    int wm_state = -1;
    Atom actual = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g.dpy, w, g.a_wm_state, 0, 2, False, g.a_wm_state,
                           &actual, &format, &n, &after, &data) == Success &&
        data) {
        if (format == 32 && n >= 1)
            wm_state = (int)(*(unsigned long *)data);
        XFree(data);
    }
    if (wm_state == 1 || wm_state == 3) /* Normal or Iconic */
        return 1;
    if (wm_state == 0) /* Withdrawn */
        return 0;

    /* No WM_STATE yet: a window caught halfway through WM reparenting is
     * already inside the window manager's frame. */
    Window root_ret = None, parent = None, *children = NULL;
    unsigned int nchildren = 0;
    if (XQueryTree(g.dpy, w, &root_ret, &parent, &children, &nchildren)) {
        if (children)
            XFree(children);
        return parent != None && parent != g.root;
    }
    return 0;
}

static int tray_window_withdrawn(Window w)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(g.dpy, w, &wa))
        return 1; /* gone; dock_tray_now will ignore it */
    if (wa.map_state != IsUnmapped)
        return 0;

    Window root_ret = None, parent = None, *children = NULL;
    unsigned int nchildren = 0;
    if (!XQueryTree(g.dpy, w, &root_ret, &parent, &children, &nchildren))
        return 0;
    if (children)
        XFree(children);
    if (parent != g.root)
        return 0;

    int wm_state = -1;
    Atom actual = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g.dpy, w, g.a_wm_state, 0, 2, False, g.a_wm_state,
                           &actual, &format, &n, &after, &data) == Success &&
        data) {
        if (format == 32 && n >= 1)
            wm_state = (int)(*(unsigned long *)data);
        XFree(data);
    }
    return wm_state <= 0; /* Withdrawn or no WM_STATE */
}

static int dock_tray_now(Window w)
{
    if (!g.tray_owned || !w || w == g.win)
        return 0;
    for (int i = 0; i < g.ntray; i++)
        if (g.tray_wins[i] == w)
            return 0;
    if (g.ntray >= MAX_TRAY_ICONS)
        return 0;
    if (!tray_icon_depth_ok(w))
        return 0;

    int ti = g.ntray;
    g.tray_wins[ti] = w;
    g.tray_last_x[ti] = INT_MIN;
    g.tray_last_y[ti] = INT_MIN;
    g.ntray++;

    XSelectInput(g.dpy, w, StructureNotifyMask | PropertyChangeMask);
    XSetWindowBorderWidth(g.dpy, w, 0);
    XReparentWindow(g.dpy, w, g.win, 0, 0);
    XResizeWindow(g.dpy, w, (unsigned)g.cfg.tray_size, (unsigned)g.cfg.tray_size);
    XMapRaised(g.dpy, w);
    XSync(g.dpy, False);

    layout_update_right_items();
    tray_sync_positions_now();
    kick_all_from_main();
    return 1;
}

static void pending_tray_progress(void)
{
    if (s_npending_tray <= 0)
        return;
    double now = mono_now();
    for (int i = 0; i < s_npending_tray;) {
        Window w = s_pending_tray[i].win;
        if (!tray_window_withdrawn(w) && now < s_pending_tray[i].deadline) {
            i++;
            continue;
        }
        pending_tray_remove_at(i);
        dock_tray_now(w);
    }
}

/*
 * A tray client may have mapped its window before sending the dock request,
 * in which case the window manager is already managing it.  Reparenting a
 * managed window behind the WM's back makes the WM unmap it (or steal it back
 * to the root) a few milliseconds later.  Withdraw it cleanly first and dock
 * it once the WM has forgotten about it.
 */
static int dock_tray_window(Window w)
{
    if (!g.tray_owned || !w || w == g.win)
        return 0;
    for (int i = 0; i < g.ntray; i++)
        if (g.tray_wins[i] == w)
            return 0;
    if (pending_tray_index(w) >= 0)
        return 0;
    if (g.ntray + s_npending_tray >= MAX_TRAY_ICONS)
        return 0;
    if (!tray_icon_depth_ok(w))
        return 0;

    if (!tray_window_wm_managed(w))
        return dock_tray_now(w);

    if (s_npending_tray >= MAX_PENDING_TRAY)
        return 0;
    int pi = s_npending_tray++;
    s_pending_tray[pi].win = w;
    s_pending_tray[pi].deadline = mono_now() + 0.20;

    XSelectInput(g.dpy, w, StructureNotifyMask | PropertyChangeMask);
    XWithdrawWindow(g.dpy, w, g.screen);
    XFlush(g.dpy);
    return 1;
}

static void tray_remove(Window w, int destroyed)
{
    int idx = -1;
    for (int i = 0; i < g.ntray; i++) {
        if (g.tray_wins[i] == w) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return;
    if (!destroyed)
        XSelectInput(g.dpy, w, NoEventMask);
    for (int i = idx; i < g.ntray - 1; i++)
        g.tray_wins[i] = g.tray_wins[i + 1];
    g.ntray--;
    tray_reset_positions();
    layout_update_right_items();
    tray_sync_positions_now();
    kick_all_from_main();
}

void tray_shutdown(void)
{
    pending_tray_clear();
    if (!g.tray_owned)
        return;
    for (int i = 0; i < g.ntray; i++) {
        Window w = g.tray_wins[i];
        if (w) {
            XSelectInput(g.dpy, w, NoEventMask);
            XReparentWindow(g.dpy, w, g.root, 0, 0);
            XUnmapWindow(g.dpy, w);
        }
    }
    g.ntray = 0;
    if (g.win)
        XSetSelectionOwner(g.dpy, g.a_net_system_tray_s, None, CurrentTime);
    g.tray_owned = 0;
    XFlush(g.dpy);
}

/* ------------------------------------------------------------------ */
/* Animation kick + cursor                                            */
/* ------------------------------------------------------------------ */

static void kick_animation(void)
{
    if (!g.animating) {
        g.animating = 1;
        g.last_tick = mono_now() - 1.0 / 60.0;
    }
}

static void kick_all_from_main(void)
{
    kick_animation();
}

static void cursor_update(void)
{
    int hand = 0;
    if (g.hover_active) {
        if (g.hover_app >= 0)
            hand = 1;
        else if (g.hover_ri >= 0 && g.hover_ri < g.nritems) {
            RightKind k = g.ritems[g.hover_ri].kind;
            if (k == RIGHT_TRASH || k == RIGHT_VOLUME)
                hand = 1;
        }
    }
    if (hand != g.cursor_hand) {
        g.cursor_hand = hand;
        XDefineCursor(g.dpy, g.win, hand ? g.cur_hand : g.cur_arrow);
        XFlush(g.dpy);
    }
}

/* ------------------------------------------------------------------ */
/* Auto-hide                                                          */
/* ------------------------------------------------------------------ */

static void trigger_raise(void)
{
    if (g.cfg.auto_hide && g.trigger_win)
        XRaiseWindow(g.dpy, g.trigger_win);
}

/* The dock is override-redirect so a window manager cannot keep it below a
 * fullscreen or always-on-top application.  Raise it explicitly whenever it
 * is (or is becoming) visible. */
static void dock_raise(void)
{
    if (g.win)
        XRaiseWindow(g.dpy, g.win);
}

static int dock_not_hidden(void)
{
    if (!g.cfg.auto_hide)
        return 1;
    return g.hide_target < 0.5 || g.hide_pos < g.hidden_offset - 0.5;
}

/*
 * Popup menus, tooltips, notifications and drag icons are override-redirect
 * windows that are meant to float above the dock.  Re-raising the dock (and
 * its bottom-edge trigger) whenever one maps or moves would cover them, so
 * leave those alone while still keeping the dock above fullscreen games and
 * ordinary application windows.
 */
static int window_is_popup_overlay(Window w)
{
    XWindowAttributes wa;
    if (!w || !XGetWindowAttributes(g.dpy, w, &wa))
        return 0;
    if (!wa.override_redirect)
        return 0;

    Atom actual = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g.dpy, w, g.a_net_wm_window_type, 0, 8, False,
                           XA_ATOM, &actual, &format, &n, &after, &data) == Success &&
        data) {
        int popup = 0;
        if (format == 32) {
            Atom *types = (Atom *)data;
            for (unsigned long i = 0; i < n && !popup; i++) {
                Atom t = types[i];
                if (t == g.a_net_wm_window_type_popup_menu ||
                    t == g.a_net_wm_window_type_dropdown_menu ||
                    t == g.a_net_wm_window_type_menu ||
                    t == g.a_net_wm_window_type_tooltip ||
                    t == g.a_net_wm_window_type_notification ||
                    t == g.a_net_wm_window_type_dnd ||
                    t == g.a_net_wm_window_type_combo)
                    popup = 1;
            }
        }
        XFree(data);
        if (popup)
            return 1;
    }

    /* Untyped override-redirect windows: fullscreen games still get the dock
     * raised above them, while smaller transient popups stay on top. */
    return !(wa.x <= 0 && wa.y <= 0 && wa.width >= g.sw && wa.height >= g.sh);
}

/* Is the pointer currently over the dock window (shelf or tray child) or the
 * bottom-edge trigger strip?  Queried on the root so it also sees embedded
 * tray children. */
static int pointer_over_dock_parts(void)
{
    if (!g.dpy || !g.root)
        return 0;
    Window rr, child = None;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    if (!XQueryPointer(g.dpy, g.root, &rr, &child, &rx, &ry, &wx, &wy, &mask))
        return 0;
    return child == g.win || (g.trigger_win && child == g.trigger_win);
}

static void request_show_now(void)
{
    if (!g.cfg.auto_hide)
        return;
    dock_raise();
    g.hide_deadline = 0.0;
    if (g.hide_target > 0.5) {
        /* Coming back from (nearly) hidden: before the window covers the dock
         * area again, grab a fresh slice of whatever is behind it for the
         * anti-aliased shelf corners. */
        if (g.hide_pos >= g.hidden_offset - 0.75) {
            g.hover_active = 0;
            render_compute_targets();
            backdrop_capture_idle();
            backdrop_capture_hover_hidden();
        }
        g.hide_target = 0.0;
        g.hover_pending = 1;
        kick_animation();
    } else if (g.hide_pos > 0.001 || fabs(g.hide_v) > 0.001) {
        kick_animation();
    }
}

static void start_hide_now(void)
{
    if (!g.cfg.auto_hide)
        return;
    g.hide_deadline = 0.0;
    g.hide_target = 1.0;
    render_snap_to_idle();
    kick_animation();
    trigger_raise();
}

static void schedule_hide_in(double delay)
{
    if (!g.cfg.auto_hide || g.hide_target > 0.5)
        return;
    g.hide_deadline = mono_now() + delay;
}

/* Called after clicking an app icon, the launcher or trash: end hover right
 * away and slide the dock down, macOS style. */
static void auto_hide_after_action(void)
{
    if (!g.cfg.auto_hide)
        return;
    g.hide_deadline = 0.0;
    g.hide_target = 1.0;
    render_snap_to_idle();
    kick_animation();
    trigger_raise();
}

static void hover_begin(double x)
{
    g.hide_deadline = 0.0;
    if (g.hide_target > 0.5) {
        /* Still sliding down (or hidden) when the pointer catches the shelf:
         * reverse into a reveal. */
        request_show_now();
        if (g.hide_target > 0.5)
            return;
    }
    g.hover_x = x;
    if (g.cfg.auto_hide && g.hide_target < 0.5 &&
        (int)lround(g.hide_pos) > 0) {
        /* The dock is still sliding up.  Don't magnify or show a tooltip yet:
         * a pointer resting in the bottom trigger strip is briefly crossed by
         * the rising shelf, and starting hover there makes the tooltip flash
         * in and collapse again once the shelf settles above the pointer.
         * Remember the pending hover and start it once the window reaches its
         * resting position (the spring tail below one pixel can finish
         * invisibly while hover is already running). */
        g.hover_pending = 1;
        kick_animation();
        return;
    }
    if (!g.hover_active) {
        /* While the idle shape only covers the small shelf box, everything
         * else in the dock window area is not drawn by us, so XGetImage
         * returns the live screen behind it (maximized windows, etc.).  If the
         * reveal's invisible spring tail is still finishing, reuse the clean
         * capture taken while the dock was off-screen. */
        if (!g.shape_hover &&
            !(g.hover_bg && g.hover_bg_clean && g.hide_pos > 0.02))
            backdrop_refresh_hover();
        g.hover_active = 1;
        g.hover_pending = 0;
    }
    kick_animation();
}

static void hover_end(void)
{
    if (g.hover_active || g.hover_app >= 0 || g.hover_ri >= 0) {
        g.hover_active = 0;
        g.hover_app = -1;
        g.hover_ri = -1;
        kick_animation();
    }
}

static int pointer_could_land_on_shelf(int rx, int ry)
{
    double sx = (g.sw - g.shelf_w) * 0.5;
    double top = g.win_y + g.shelf_y;
    double bottom = top + g.cfg.shelf_height;
    return rx >= sx - 4.0 && rx <= sx + g.shelf_w + 4.0 &&
           ry >= top - 4.0 && ry <= bottom + 4.0;
}

/* After an unhide animation settles, the pointer may already be resting on
 * the shelf (or have left again).  Synthesize the hover start if appropriate. */
static void maybe_finish_hover_pending(void)
{
    if (!g.hover_pending)
        return;
    if (g.hide_target > 0.5)
        return;
    if (g.hover_active) {
        g.hover_pending = 0;
        return;
    }

    Window rr, top = None;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    if (!XQueryPointer(g.dpy, g.root, &rr, &top, &rx, &ry, &wx, &wy, &mask))
        return;
    int at_rest = (int)lround(g.hide_pos) == 0;
    if (top != g.win) {
        /* Once the slide has settled without the pointer on the shelf, stop
         * polling; a later Enter/Motion event will start hover normally.  If
         * the pointer left the bottom edge during the reveal and never landed
         * on the shelf, slide back down after the usual grace period. */
        if (at_rest) {
            g.hover_pending = 0;
            if (!g.pointer_in_trigger)
                schedule_hide_in(0.18);
        } else if (!g.pointer_in_trigger && !pointer_could_land_on_shelf(rx, ry)) {
            /* Pointer moved away while the shelf is still rising and can no
             * longer land on it: don't finish the reveal just to hide again. */
            g.hover_pending = 0;
            schedule_hide_in(0.18);
        }
        return;
    }
    double px = (double)(rx - g.win_x);
    double py = (double)(ry - (g.win_y + (int)lround(g.hide_pos)));
    double sx = (g.sw - g.shelf_w) * 0.5;
    if (px >= sx && px <= sx + g.shelf_w &&
        py >= g.shelf_y && py <= g.shelf_y + g.cfg.shelf_height) {
        /* The shelf is under the pointer: start magnifying as soon as the
         * window reaches its resting offset (hover_begin defers it while the
         * window is still moving). */
        g.hover_pending = 0;
        hover_begin(px);
    } else if (at_rest) {
        g.hover_pending = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Bottom-edge trigger window                                         */
/* ------------------------------------------------------------------ */

static void create_trigger_window(void)
{
    if (!g.cfg.auto_hide)
        return;
    int th = g.cfg.bottom_gap;
    if (th < 2) th = 2;
    if (th > 12) th = 12;
    XSetWindowAttributes ta;
    memset(&ta, 0, sizeof(ta));
    ta.override_redirect = True;
    ta.event_mask = EnterWindowMask | LeaveWindowMask;
    g.trigger_win = XCreateWindow(g.dpy, g.root, 0, g.sh - th,
                                  (unsigned)g.sw, (unsigned)th, 0, 0, InputOnly,
                                  CopyFromParent, CWOverrideRedirect | CWEventMask, &ta);
    if (g.trigger_win) {
        XStoreName(g.dpy, g.trigger_win, "MacDockEdge");
        XMapRaised(g.dpy, g.trigger_win);
    }
}

/* ------------------------------------------------------------------ */
/* Event handling                                                     */
/* ------------------------------------------------------------------ */

static void handle_button_press(XButtonEvent *ev)
{
    double x = ev->x, y = ev->y;
    unsigned int btn = ev->button;

    if (!g.hover_active) {
        /* A click implies the pointer is on the shelf; makes sure the fresh
         * strip has been captured and the magnified layout is active. */
        hover_begin(x);
        g.hover_x = x;
        render_compute_targets();
        render_update_hover_target();
        layout_update_right_items();
    }

    int ri = hit_test_right(x, y);
    if (ri >= 0) {
        RightItem *it = &g.ritems[ri];
        if (it->kind == RIGHT_TRASH) {
            if (btn == 1) {
                apps_spawn("pcmanfm-qt trash:///");
                auto_hide_after_action();
                return;
            }
        } else if (it->kind == RIGHT_VOLUME) {
            if (btn == 1) {
                run_sync("pactl set-sink-mute @DEFAULT_SINK@ toggle");
                volume_refresh();
            } else if (btn == 3) {
                apps_spawn("pavucontrol-qt");
            } else if (btn == 4) {
                run_sync("pactl set-sink-volume @DEFAULT_SINK@ +5%");
                volume_refresh();
            } else if (btn == 5) {
                run_sync("pactl set-sink-volume @DEFAULT_SINK@ -5%");
                volume_refresh();
            }
        }
        kick_animation();
        return;
    }

    int ai = hit_test_app(x, y);
    if (ai >= 0 && ai < g.napps) {
        App *a = g.apps[ai];
        if (btn == 1) {
            apps_activate(a, ev->time);
            kick_animation();
            auto_hide_after_action(); /* hide after opening/activating an app */
        } else if (btn == 2) {
            apps_launch(a);
            kick_animation();
            auto_hide_after_action();
        }
    }
}

static void handle_event(XEvent *ev)
{
    switch (ev->type) {
    case UnmapNotify:
    case CirculateNotify:
    case CreateNotify:
    case GravityNotify:
        if (ev->xany.window != g.win && ev->xany.window != g.trigger_win)
            render_invalidate_underlay_cache();
        break;
    case Expose:
        if (ev->xexpose.count == 0)
            render_force_redraw();
        break;

    case MotionNotify:
        if (ev->xmotion.window != g.win)
            break;
        if (!g.hover_active)
            hover_begin(ev->xmotion.x);
        else {
            g.hover_x = ev->xmotion.x;
            kick_animation();
        }
        break;

    case EnterNotify:
        if (ev->xcrossing.window == g.trigger_win) {
            /* Pointer touched the bottom edge: slide the dock back up. */
            g.pointer_in_trigger = 1;
            g.hide_deadline = 0.0;
            request_show_now();
            break;
        }
        if (ev->xcrossing.window == g.win) {
            /* Entering from a tray child window is expected too; either way
             * the pointer is now on our own shelf surface. */
            g.hide_deadline = 0.0;
            hover_begin(ev->xcrossing.x);
        }
        break;

    case LeaveNotify:
        if (ev->xcrossing.window == g.trigger_win) {
            g.pointer_in_trigger = 0;
            /* Moving up from the trigger zone may land on the shelf (Enter
             * cancels this) or miss it (dock hides again).  While the dock is
             * still rising and the pointer is over the shelf's future path,
             * wait for the shelf to reach it instead of starting a hide timer
             * that could abort the reveal mid-slide. */
            if (!g.hover_active && g.hide_target < 0.5) {
                int waiting = g.hide_pos > 0.02 && g.hover_pending &&
                              pointer_could_land_on_shelf(ev->xcrossing.x_root,
                                                          ev->xcrossing.y_root);
                if (!waiting)
                    schedule_hide_in(0.18);
            }
            break;
        }
        if (ev->xcrossing.window == g.win) {
            if (ev->xcrossing.detail == NotifyInferior) {
                /* Moved into an embedded tray icon: the child receives the
                 * motion events from now on, so update the hover position to
                 * the tray icon instead of leaving the old icon magnified
                 * with a stale tooltip.  Hover stays active so the dock does
                 * not auto-hide while the pointer is on the tray. */
                g.hover_x = (double)(ev->xcrossing.x_root - g.win_x);
                kick_animation();
                break;
            }
            hover_end();
            if (g.cfg.auto_hide && !g.pointer_in_trigger)
                schedule_hide_in(0.22);
        }
        break;

    case ButtonPress:
        if (ev->xbutton.window == g.win)
            handle_button_press(&ev->xbutton);
        break;

    case PropertyNotify:
        if (pending_tray_index(ev->xproperty.window) >= 0) {
            pending_tray_progress();
            break;
        }
        if (ev->xproperty.window == g.root) {
            if (ev->xproperty.atom == g.a_net_client_list ||
                ev->xproperty.atom == g.a_net_active_window ||
                ev->xproperty.atom == g.a_net_current_desktop) {
                int dummy = 0;
                apps_sync_windows(&dummy);
                trigger_raise();
                if (dock_not_hidden())
                    dock_raise();
                kick_animation();
            }
        }
        break;

    case ClientMessage: {
        XClientMessageEvent *cm = &ev->xclient;
        if (cm->window == g.win && cm->message_type == g.a_net_system_tray_opcode &&
            cm->format == 32) {
            long opcode = cm->data.l[1];
            if (opcode == 0) { /* SYSTEM_TRAY_REQUEST_DOCK */
                Window icon = (Window)cm->data.l[2];
                dock_tray_window(icon);
            }
        }
        break;
    }

    case MapNotify:
        /* New windows can cover the input-only bottom trigger strip or stack
         * above the dock.  Keep the trigger on top too, even while the dock is
         * visible, so resting the pointer on the bottom edge never starts a
         * hide/reveal bounce.  Re-raise the dock above newly mapped/
         * fullscreen/always-on-top windows, but not above popup menus,
         * tooltips or notifications. */
        if (ev->xmap.window != g.win && ev->xmap.window != g.trigger_win) {
            render_invalidate_underlay_cache();
        }
        if (ev->xmap.window != g.win && ev->xmap.window != g.trigger_win &&
            !window_is_popup_overlay(ev->xmap.window)) {
            trigger_raise();
            if (dock_not_hidden())
                dock_raise();
        }
        break;

    case ConfigureNotify:
        if (ev->xconfigure.window != g.win &&
            ev->xconfigure.window != g.trigger_win)
            render_invalidate_underlay_cache();
        if (ev->xconfigure.event == g.root && ev->xconfigure.window != g.root &&
            ev->xconfigure.window != g.win && ev->xconfigure.window != g.trigger_win &&
            !window_is_popup_overlay(ev->xconfigure.window)) {
            trigger_raise();
            if (dock_not_hidden())
                dock_raise();
        }
        break;

    case DestroyNotify: {
        if (ev->xdestroywindow.window != g.win &&
            ev->xdestroywindow.window != g.trigger_win)
            render_invalidate_underlay_cache();
        int pi = pending_tray_index(ev->xdestroywindow.window);
        if (pi >= 0)
            pending_tray_remove_at(pi);
        if (ev->xdestroywindow.window != g.win)
            tray_remove(ev->xdestroywindow.window, 1);
        break;
    }

    case ReparentNotify:
        if (ev->xreparent.window != g.win &&
            ev->xreparent.window != g.trigger_win)
            render_invalidate_underlay_cache();
        if (pending_tray_index(ev->xreparent.window) >= 0) {
            pending_tray_progress();
            break;
        }
        if (ev->xreparent.window != g.win && ev->xreparent.parent != g.win) {
            /* During a tray withdrawal the WM reparents the icon through the
             * root window before it is docked; by the time an older event is
             * dequeued the icon may already be our child again, so check its
             * current parent before treating it as having left the shelf. */
            Window rr = None, parent = None, *children = NULL;
            unsigned int nchildren = 0;
            int gone = 1;
            if (XQueryTree(g.dpy, ev->xreparent.window, &rr, &parent,
                           &children, &nchildren)) {
                if (children)
                    XFree(children);
                gone = parent != g.win;
            }
            if (gone)
                tray_remove(ev->xreparent.window, 0);
        }
        break;

    case SelectionClear:
        if (ev->xselectionclear.selection == g.a_net_system_tray_s) {
            pending_tray_clear();
            g.tray_owned = 0;
            g.ntray = 0;
            layout_update_right_items();
            kick_animation();
        }
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Configuration helpers                                              */
/* ------------------------------------------------------------------ */

static void default_config_path(char *out, size_t n)
{
    const char *env = getenv("MACDOCK_CONFIG");
    if (env && *env) {
        snprintf(out, n, "%s", env);
        return;
    }
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, n, "%s/macdock/config", xdg);
        return;
    }
    const char *home = getenv("HOME");
    if (!home)
        home = "";
    snprintf(out, n, "%s/.config/macdock/config", home);
}

static void print_help(const char *argv0)
{
    printf("MacDock %s — a lightweight macOS-style dock for X11\n\n", MACDOCK_VERSION);
    printf("Usage: %s [options]\n\n", argv0);
    printf("  -c, --config PATH   Use PATH instead of ~/.config/macdock/config\n");
    printf("      --print-config  Print the effective configuration and exit\n");
    printf("      --version       Print version and exit\n");
    printf("  -h, --help          Show this help\n\n");
    printf("The dock replaces lxqt-panel and provides pinned apps, running-app\n");
    printf("switcher, Launchpad-style launcher, trash, volume, clock and an\n");
    printf("XEmbed system tray. Run install.sh once to build and enable it.\n");
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    char config_path[512];
    int print_config = 0;
    default_config_path(config_path, sizeof(config_path));

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "macdock: %s needs an argument\n", argv[i]);
                return 2;
            }
            snprintf(config_path, sizeof(config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--print-config") == 0) {
            print_config = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("macdock %s\n", MACDOCK_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "macdock: unknown option '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }

    /* Keep the heap tiny: pixel buffers and screenshots are larger than 64 KiB,
     * so serve them with mmap and hand the pages straight back to the kernel
     * when they are freed instead of letting glibc cache them. */
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);

    memset(&g, 0, sizeof(g));
    snprintf(g.config_path, sizeof(g.config_path), "%s", config_path);
    config_defaults(&g.cfg);
    if (config_load(&g.cfg, config_path) != 0 && !print_config)
        fprintf(stderr, "macdock: no config at %s, using built-in defaults\n", config_path);

    if (print_config) {
        config_print(&g.cfg);
        config_free(&g.cfg);
        return 0;
    }

    install_signals();

    g.dpy = XOpenDisplay(NULL);
    if (!g.dpy) {
        fprintf(stderr, "macdock: cannot open X display (is DISPLAY set?)\n");
        return 1;
    }
    XSetErrorHandler(x_error_handler);

    g.screen = DefaultScreen(g.dpy);
    g.root = RootWindow(g.dpy, g.screen);
    g.visual = DefaultVisual(g.dpy, g.screen);
    g.depth = DefaultDepth(g.dpy, g.screen);
    g.cmap = DefaultColormap(g.dpy, g.screen);
    atoms_init();

    int shape_ev, shape_err;
    if (!XShapeQueryExtension(g.dpy, &shape_ev, &shape_err)) {
        fprintf(stderr, "macdock: the X server has no SHAPE extension\n");
        return 1;
    }

    /* Single instance guard. */
    Window lock_owner = XGetSelectionOwner(g.dpy, g.a_macdock_selection);
    if (lock_owner != None) {
        fprintf(stderr, "macdock: already running (selection owner 0x%lx)\n",
                (unsigned long)lock_owner);
        return 1;
    }

    /* Refuse to fight another panel for the system tray.  A panel that is just
     * shutting down (lxqt-panel takes a second or two) still owns the selection
     * for a moment, so poll briefly before giving up.  install.sh waits for
     * lxqt-panel as well, but this makes a hand-started dock resilient too. */
    if (g.cfg.enable_tray) {
        Window tray_owner = None;
        char owner_name[128] = "unknown";
        for (int attempt = 0; attempt < 30; attempt++) {
            tray_owner = XGetSelectionOwner(g.dpy, g.a_net_system_tray_s);
            if (tray_owner == None)
                break;
            owner_name[0] = '\0';
            XClassHint hint;
            memset(&hint, 0, sizeof(hint));
            if (XGetClassHint(g.dpy, tray_owner, &hint)) {
                if (hint.res_class)
                    snprintf(owner_name, sizeof(owner_name), "%s", hint.res_class);
                if (hint.res_name) XFree(hint.res_name);
                if (hint.res_class) XFree(hint.res_class);
            }
            if (!owner_name[0])
                snprintf(owner_name, sizeof(owner_name), "window 0x%lx",
                         (unsigned long)tray_owner);

            if (str_ieq(owner_name, "macdock") || str_ieq(owner_name, "MacDock")) {
                fprintf(stderr, "macdock: already running (tray owner %s)\n", owner_name);
                return 1;
            }
            if (attempt < 29) {
                struct timespec ts = {0, 100L * 1000L * 1000L};
                while (nanosleep(&ts, &ts) < 0 && errno == EINTR && !s_quit)
                    ;
                if (s_quit)
                    return 0;
            }
        }
        if (tray_owner != None) {
            fprintf(stderr,
                    "macdock: another panel owns the system tray (%s).\n"
                    "         Stop it first (e.g. `pkill -x lxqt-panel`) or run ./install.sh.\n",
                    owner_name);
            return 1;
        }
    }

    entries_load();
    geom_init();
    volume_refresh();
    g.last_minute = -1;
    clock_store();

    g.cur_hand = XCreateFontCursor(g.dpy, XC_hand2);
    g.cur_arrow = XCreateFontCursor(g.dpy, XC_left_ptr);

    apps_init();

    /* Window attributes: an override-redirect, borderless floating dock with
     * no strut.  Staying unmanaged lets us raise it directly above fullscreen
     * and always-on-top applications (a managed dock can be kept underneath
     * them by the window manager), while maximized windows still extend all
     * the way to the bottom edge behind it. */
    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.colormap = g.cmap;
    attrs.cursor = g.cur_arrow;
    attrs.override_redirect = True;
    attrs.event_mask = ExposureMask | EnterWindowMask | LeaveWindowMask |
                       PointerMotionMask | ButtonPressMask | ButtonReleaseMask |
                       StructureNotifyMask;
    g.win = XCreateWindow(g.dpy, g.root, g.win_x, g.win_y, (unsigned)g.win_w,
                          (unsigned)g.win_h, 0, g.depth, InputOutput, g.visual,
                          CWBackPixel | CWBorderPixel | CWColormap | CWCursor |
                              CWEventMask | CWOverrideRedirect,
                          &attrs);
    create_x_resources();
    XSelectInput(g.dpy, g.root, PropertyChangeMask | SubstructureNotifyMask |
                                   StructureNotifyMask);

    apply_window_properties();
    XSetSelectionOwner(g.dpy, g.a_macdock_selection, g.win, CurrentTime);

    /* Build the shelf and the initial icon layout before mapping.  The window
     * is unmapped at this point, so the background slice behind the shelf is
     * a clean capture of the real screen content. */
    init_initial_layout();
    backdrop_capture_idle();
    render_build_shelf();
    render_frame(mono_now());
    render_apply_shape(0);
    XCopyArea(g.dpy, g.back, g.win, g.gc, 0, 0, (unsigned)g.win_w,
              (unsigned)g.win_h, 0, 0);
    XMapRaised(g.dpy, g.win);
    g.window_mapped = 1;
    /* Override-redirect placement is exact, but re-assert the bottom-of-screen
     * geometry after mapping as cheap insurance against WM startup races. */
    XSync(g.dpy, False);
    XMoveWindow(g.dpy, g.win, g.win_x, g.win_y);
    XRaiseWindow(g.dpy, g.win);
    XFlush(g.dpy);

    tray_init();
    create_trigger_window();
    if (g.cfg.auto_hide)
        g.hide_deadline = mono_now() + 1.25; /* show briefly, then slide away */
    XFlush(g.dpy);
    malloc_trim(0);

    double next_tick = 0.0;
    while (!s_quit) {
        while (XPending(g.dpy) > 0) {
            XEvent ev;
            XNextEvent(g.dpy, &ev);
            handle_event(&ev);
        }
        cursor_update();

        double now = mono_now();
        if (g.hide_deadline > 0.0 && now >= g.hide_deadline) {
            g.hide_deadline = 0.0;
            if (!g.hover_active && !g.pointer_in_trigger && !pointer_over_dock_parts())
                start_hide_now();
        }
        if (g.animating && now >= next_tick) {
            render_tick(now);
            next_tick = now + 1.0 / 60.0;
            cursor_update();
        }
        if (!g.animating)
            next_tick = 0.0;
        maybe_finish_hover_pending();
        pending_tray_progress();

        clock_refresh_if_needed();
        XFlush(g.dpy);

        int timeout;
        if (g.animating) {
            double wait = next_tick - mono_now();
            if (wait < 0.001)
                wait = 0.001;
            timeout = (int)ceil(wait * 1000.0);
            if (timeout > 25)
                timeout = 25;
        } else if (g.cfg.enable_clock) {
            struct timespec rt;
            clock_gettime(CLOCK_REALTIME, &rt);
            int ms = (int)((60 - (rt.tv_sec % 60)) * 1000 -
                           rt.tv_nsec / 1000000 + 80);
            if (ms < 60)
                ms = 60;
            if (ms > 60000)
                ms = 60000;
            timeout = ms;
        } else {
            timeout = -1;
        }
        if (g.hide_deadline > 0.0) {
            double rem = (g.hide_deadline - mono_now()) * 1000.0;
            int ms = rem <= 0.0 ? 0 : (int)ceil(rem);
            if (timeout < 0 || ms < timeout)
                timeout = ms;
        }
        if (s_npending_tray > 0 && (timeout < 0 || timeout > 10))
            timeout = 10;

        struct pollfd pfd;
        pfd.fd = ConnectionNumber(g.dpy);
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
    }

    tray_shutdown();
    XSetSelectionOwner(g.dpy, g.a_macdock_selection, None, CurrentTime);
    XSync(g.dpy, False);

    for (int i = 0; i < g.napps; i++)
        app_free(g.apps[i]);
    free(g.apps);
    g.apps = NULL;
    g.napps = g.capps = 0;

    cache_free();
    entries_free();
    config_free(&g.cfg);

    if (g.back_surf) {
        cairo_surface_destroy(g.back_surf);
        g.back_surf = NULL;
    }
    if (g.back) XFreePixmap(g.dpy, g.back);
    if (g.mask) XFreePixmap(g.dpy, g.mask);
    if (g.gc) XFreeGC(g.dpy, g.gc);
    if (g.mask_gc) XFreeGC(g.dpy, g.mask_gc);
    if (g.cur_hand) XFreeCursor(g.dpy, g.cur_hand);
    if (g.cur_arrow) XFreeCursor(g.dpy, g.cur_arrow);
    if (g.trigger_win) {
        XDestroyWindow(g.dpy, g.trigger_win);
        g.trigger_win = 0;
    }
    if (g.win) XDestroyWindow(g.dpy, g.win);
    if (g.dpy) {
        XFlush(g.dpy);
        XCloseDisplay(g.dpy);
        g.dpy = NULL;
    }
    return 0;
}
