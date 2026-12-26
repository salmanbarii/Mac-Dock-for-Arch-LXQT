/*
 * MacDock — a tiny, GPU-free macOS-style dock for X11 desktops.
 *
 * Rendering is done with Cairo into an X11 back buffer.  The window is shaped
 * with the X Shape extension so it works with or without a compositor and
 * without reserving a work-area strut: idle it is only the rounded glass
 * shelf.  When hover lifts icons and shows the tooltip, the bounding shape
 * grows only to their silhouettes (plus the shelf) and a fresh XGetImage of
 * the live screen behind the dock is replayed underneath, which makes the
 * overflow look genuinely transparent while the rest of the desktop stays
 * live and click-through.
 */
#ifndef MACDOCK_H
#define MACDOCK_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/shape.h>
#include <cairo/cairo.h>

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define MACDOCK_VERSION "1.1.3"
#define MAX_APP_WINDOWS 16
#define MAX_TRAY_ICONS 8
#define MAX_RIGHT_ITEMS 20
/* Small transparent margin around the shelf in the overlay window.  It lets
 * the rounded corners be anti-aliased against a freshly captured slice of the
 * real background while the window shape is clipped to the rounded shelf
 * (idle) or the tight shelf + lifted-icon + tooltip silhouettes (hover). */
#define SHELF_AA_MARGIN 2

/* ------------------------------------------------------------------ */
/* Configuration                                                      */
/* ------------------------------------------------------------------ */

typedef struct Config {
    int icon_size;          /* base icon edge in px                         */
    int gap;                /* spacing between dock items                   */
    int pad;                /* horizontal padding inside the shelf          */
    int shelf_height;       /* glass shelf height                           */
    int bottom_gap;         /* gap between shelf and bottom screen edge     */
    int shadow_top;         /* overlay headroom directly above the shelf    */
    int overflow_h;         /* additional hover-overlay height above that   */
    int shadow_side;        /* legacy setting, accepted but unused          */
    int tray_size;          /* embedded tray icon size                      */
    double max_scale;       /* magnification at the cursor                  */
    double bump_radius;     /* magnification falloff radius (in icon slots) */
    double stiffness;       /* spring stiffness (higher = snappier)         */
    double damping;         /* spring damping                               */
    double dot_size;        /* running indicator dot diameter               */
    int clock_24h;          /* 1 = 24 hour clock, 0 = 12 hour               */
    int show_launcher;      /* show the Launchpad-style apps button         */
    int enable_tray;        /* claim the XEmbed system tray                 */
    int enable_clock;       /* show clock in the right cluster              */
    int enable_volume;      /* show volume button                           */
    int enable_trash;       /* show trash button                            */
    int auto_hide;          /* hide after opening apps / leaving the shelf  */
    char **pinned;          /* desktop file ids                             */
    int npinned;
} Config;

/* ------------------------------------------------------------------ */
/* Desktop entries                                                    */
/* ------------------------------------------------------------------ */

typedef struct DesktopEntry {
    char *id;               /* e.g. brave-browser.desktop                   */
    char *name;
    char *exec;             /* field codes already expanded                 */
    char *icon;
    char *wmclass;
    char *exe;              /* basename of the executable, for window match */
    char *path;
    int hidden;
    int no_display;
} DesktopEntry;

/* ------------------------------------------------------------------ */
/* Dock items                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    APP_LAUNCHER,           /* built-in app launcher button                 */
    APP_DESKTOP,            /* backed by a .desktop entry                   */
    APP_ADHOC               /* running window with no desktop entry         */
} AppKind;

typedef struct App {
    AppKind kind;
    DesktopEntry *entry;    /* may be NULL for launcher / ad-hoc apps       */
    char *name;             /* tooltip label                                */
    char *key;              /* class / ad-hoc key for matching              */
    char *exec;             /* command for ad-hoc apps (may be NULL)        */
    char *icon_name;
    cairo_surface_t *icon;
    int pinned;             /* part of the configured pinned list           */
    int order;              /* stable order inside the app list             */
    int animate_in;         /* first layout should pop in at its slot       */

    /* running state */
    int nwin;
    int active_idx;         /* index in wins that is the active window, or -1 */
    Window wins[MAX_APP_WINDOWS];
    int target_running;
    int target_active;
    double dot_mix;         /* 0..1 running indicator fade                  */
    double active_mix;      /* 0..1 active indicator fade                   */

    /* animation state (all values in pixels) */
    double size, tsize, vsize;
    double cx, tcx, vcx;
    double launch_start;    /* monotonic time of launch bounce, <0 = none    */
    double bounce;          /* current upward offset                        */
} App;

typedef enum {
    RIGHT_NONE = 0,
    RIGHT_SEP,
    RIGHT_TRASH,
    RIGHT_TRAY,
    RIGHT_VOLUME,
    RIGHT_CLOCK
} RightKind;

typedef struct RightItem {
    RightKind kind;
    double x, w;
    int tray_index;         /* for RIGHT_TRAY                                */
} RightItem;

/* ------------------------------------------------------------------ */
/* Global dock state                                                  */
/* ------------------------------------------------------------------ */

typedef struct Dock {
    /* X11 */
    Display *dpy;
    int screen;
    Window root;
    Window win;
    Window mask;
    GC gc;
    GC mask_gc;
    Pixmap back;
    cairo_surface_t *back_surf; /* cairo xlib surface on `back`              */
    Visual *visual;
    int depth;
    Colormap cmap;
    Atom a_net_client_list, a_net_active_window, a_net_wm_name, a_utf8_string;
    Atom a_wm_name, a_wm_class, a_net_wm_state, a_net_wm_state_hidden;
    Atom a_net_wm_state_skip_taskbar, a_net_wm_state_skip_pager;
    Atom a_net_wm_pid, a_net_wm_window_type, a_net_wm_window_type_dock;
    Atom a_net_wm_window_type_desktop, a_net_wm_window_type_toolbar;
    Atom a_net_wm_window_type_menu, a_net_wm_window_type_utility;
    Atom a_net_wm_window_type_splash, a_net_wm_window_type_dialog;
    Atom a_net_wm_window_type_normal;
    Atom a_net_wm_window_type_popup_menu, a_net_wm_window_type_dropdown_menu;
    Atom a_net_wm_window_type_tooltip, a_net_wm_window_type_notification;
    Atom a_net_wm_window_type_dnd, a_net_wm_window_type_combo;
    Atom a_net_wm_strut, a_net_wm_strut_partial;
    Atom a_net_wm_state_sticky, a_net_wm_state_above;
    Atom a_net_system_tray_s, a_net_system_tray_opcode, a_xembed;
    Atom a_manager, a_macdock_selection;
    Atom a_net_wm_icon;
    Atom a_net_current_desktop, a_net_wm_desktop;
    Atom a_net_wm_state_modal;
    Atom a_net_wm_state_attached;
    Atom a_wm_state;

    /* geometry */
    int sw, sh;             /* screen size in pixels                        */
    int win_x, win_y, win_w, win_h;
    int window_mapped;      /* dock window has been mapped at least once   */
    int reserve;            /* overlay height below the gap above the shelf */
    int shelf_y;            /* shelf top, relative to the window            */
    int icon_px;            /* cached icon surface edge                     */
    int max_grow;           /* max extra shelf width while magnified        */

    /* config */
    Config cfg;
    char config_path[512];

    /* desktop entries */
    DesktopEntry **entries;
    int nentries, centries;

    /* dock apps: launcher (optional), pinned, then dynamic running apps */
    App **apps;
    int napps, capps;
    int npinned_fixed;      /* launcher + pinned entries                    */

    /* right cluster */
    RightItem ritems[MAX_RIGHT_ITEMS];
    int nritems;
    double right_width;     /* sum of fixed right widths (including gaps)   */

    /* shelf animation */
    double shelf_w, shelf_tw, shelf_v;
    double base_w;

    /* Live screen captures used for compositor-free transparency:
     * idle_bg is a small slice behind the shelf (captured while the dock is
     * unmapped or moved off-screen).  It erases the old shelf silhouette from
     * hover_bg when it shrinks, backs the shelf's anti-aliasing fringe, and
     * stays screen-aligned under the shelf while the dock slides.  hover_bg is
     * the full window content captured before the hover overlay expands. */
    cairo_surface_t *idle_bg;
    int idle_bg_x, idle_bg_y, idle_bg_w, idle_bg_h;
    double idle_bg_shelf_w;     /* base shelf width idle_bg was captured for  */
    cairo_surface_t *hover_bg;
    double hover_bg_shelf_w;    /* shelf width rendered when hover_bg was captured */
    int hover_bg_clean;         /* hover_bg captured with the dock off-screen */

    /* cached shelf glass */
    cairo_surface_t *shelf_surf;
    double shelf_surf_w;
    double shelf_surf_h;

    /* Auto-hide / slide animation */
    Window trigger_win;         /* input-only strip along the bottom screen edge */
    double hide_pos;            /* 0 = fully visible, hidden_offset = fully hidden */
    double hide_v;
    double hide_target;         /* 0 = show, 1 = hide                          */
    double hide_deadline;       /* monotonic time for a pending delayed hide, 0 = none */
    double hidden_offset;       /* pixels to slide down to hide the shelf      */
    int pointer_in_trigger;
    int hover_pending;          /* begin hover once the slide-up finishes      */

    /* built-in vector icons and cached text */
    cairo_surface_t *ico_launcher;
    cairo_surface_t *ico_trash;
    cairo_surface_t *ico_fallback;
    cairo_surface_t *clock_surf;
    char clock_cache_key[192];
    int clock_cache_w;
    cairo_surface_t *tip_surf;
    char tip_cache_name[160];
    int tip_cache_w, tip_cache_h;

    /* file-manager icon used for the trash glyph if present (unused) */

    /* hover / animation */
    int shape_hover;        /* bounding shape currently expanded            */
    int hover_active;       /* pointer is on the dock surface               */
    double hover_x;         /* pointer x relative to the window             */
    int hover_app;          /* app index or -1                              */
    int hover_ri;           /* right item index or -1                       */
    int animating;
    double last_tick;
    double last_motion_time;
    Cursor cur_hand, cur_arrow;
    int cursor_hand;

    /* tooltip */
    double tip_alpha;
    char tip_name[160];
    double tip_cx, tip_bottom;

    /* system tray */
    Window tray_wins[MAX_TRAY_ICONS];
    int tray_last_x[MAX_TRAY_ICONS];
    int tray_last_y[MAX_TRAY_ICONS];
    int ntray;
    int tray_error_logged;
    int tray_owned;

    /* clock + volume */
    char clock_time[16];
    char clock_date[16];
    char clock_tip[96];
    int last_minute;
    int vol_percent;
    int vol_muted;
    int vol_known;
} Dock;

/* ------------------------------------------------------------------ */
/* Shared helpers                                                     */
/* ------------------------------------------------------------------ */

extern Dock g;

double mono_now(void);
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *trim_inplace(char *s);
int str_ieq(const char *a, const char *b);
void str_lower_inplace(char *s);

/* config.c */
void config_defaults(Config *c);
void config_free(Config *c);
int config_load(Config *c, const char *path);
void config_print(const Config *c);

/* desktop.c */
void entries_load(void);
void entries_free(void);
DesktopEntry *entry_find_by_id(const char *id);
DesktopEntry *entry_for_window(const char *wmclass, const char *cmdline,
                               char **out_cmdline);
App *app_create_launcher(void);
App *app_create_pinned(DesktopEntry *e, int order);
App *app_create_dynamic(DesktopEntry *e, const char *key, int order);
void app_free(App *a);
void apps_init(void);
void apps_sync_windows(int *out_layout_changed);
int apps_index_of(const App *a);
void apps_launch(App *a);
void apps_activate(App *a, Time timestamp);
void apps_spawn(const char *cmd);

/* icons.c */
cairo_surface_t *icon_load_png_scaled(const char *path, int px);
cairo_surface_t *icon_load_for_entry(DesktopEntry *e, int px);
cairo_surface_t *icon_fallback(const char *name, int px);
char *icon_find_png(const char *icon_name);
cairo_surface_t *make_launcher_icon(int px);
cairo_surface_t *make_trash_icon(int px);
cairo_surface_t *make_finder_icon(int px);
cairo_surface_t *make_terminal_icon(int px);

/* render.c */
void geom_init(void);
void backdrop_capture_idle(void);
void backdrop_refresh_hover(void);
void backdrop_capture_hover_hidden(void);
void backdrop_free_hover(void);
void render_build_shelf(void);
void render_frame(double now);
void render_tick(double now);
void render_compute_targets(void);
void layout_update_right_items(void);
void render_apply_shape(int hover);
void render_update_input_shape(void);
void render_force_redraw(void);
void render_snap_to_idle(void);
void render_invalidate_underlay_cache(void);
int hit_test_app(double x, double y);
int hit_test_right(double x, double y);
void render_update_hover_target(void);
double app_icon_top(const App *a);
double app_icon_bottom(const App *a);
void cache_free(void);

/* main.c */
void atoms_init(void);
void tray_init(void);
void tray_shutdown(void);
void tray_sync_positions(void);
void volume_refresh(void);

#endif /* MACDOCK_H */
