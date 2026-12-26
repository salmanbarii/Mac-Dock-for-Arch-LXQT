#include "macdock.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <cairo/cairo.h>

#include <ctype.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SHELF_RADIUS 26.0

static int s_render_hover; /* whether the frame currently being built is in hover mode */
/* Grow-only hover bounding mask.  Updating a tight ShapeBounding silhouette on
 * every animation tick makes the X server expose the dock's whole bounding box
 * on overlapping windows, which flash black while they repaint.  Accumulating
 * the silhouettes into a union that only grows during a hover session avoids
 * uncovering the window behind until the overlay collapses. */
static Pixmap s_hover_union;
static GC s_hover_union_gc;
static int s_hover_union_active;

/* Server-side copies of the captured background for painting under the dock
 * when the shape shrinks or the window moves (see underlay_paint_rect). */
static Pixmap s_hover_bg_px, s_idle_bg_px;
static int s_hover_bg_px_w, s_hover_bg_px_h;
static int s_idle_bg_px_w, s_idle_bg_px_h;

/* Client-side snapshot of the last applied bounding mask, used to find the
 * screen pixels that a shape/window change uncovers. */
static uint64_t *s_applied_bits, *s_old_bits, *s_new_bits;
static int s_bits_words, s_bits_rows;
static int s_applied_valid, s_applied_off, s_applied_union;
static int s_compositor_checked, s_has_compositor;
static int s_xerror_installed;


/* ------------------------------------------------------------------ */
/* Small drawing helpers                                              */
/* ------------------------------------------------------------------ */

static void rr(cairo_t *cr, double x, double y, double w, double h, double r)
{
    if (r < 0) r = 0;
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

static void set_font(cairo_t *cr, double px, int bold)
{
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                           bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, px);
}

static double shelf_radius(void)
{
    double r = g.cfg.shelf_height * 0.36;
    if (r > SHELF_RADIUS) r = SHELF_RADIUS;
    if (r < 10.0) r = 10.0;
    return r;
}

/*
 * Integer bounding box of the shelf plus its anti-aliasing margin for a
 * shelf of width W.  The box coordinates are relative to the dock window.
 */
static void compute_box(double W, int *x, int *y, int *w, int *h)
{
    double raw_x = (g.sw - W) * 0.5 - SHELF_AA_MARGIN;
    double raw_y = g.shelf_y - SHELF_AA_MARGIN;
    int bx = (int)floor(raw_x);
    int by = (int)floor(raw_y);
    double offx = raw_x - bx;
    double offy = raw_y - by;
    int bw = (int)ceil(offx + W + 2.0 * SHELF_AA_MARGIN);
    int bh = (int)ceil(offy + g.cfg.shelf_height + 2.0 * SHELF_AA_MARGIN);
    *x = bx;
    *y = by;
    *w = bw;
    *h = bh;
}

/* ------------------------------------------------------------------ */
/* Geometry and right-cluster layout                                  */
/* ------------------------------------------------------------------ */

static double trash_w(void)
{
    double w = g.cfg.icon_size * 0.74;
    return w < 28.0 ? 28.0 : w;
}

static double volume_w(void)
{
    double w = g.cfg.icon_size * 0.52;
    return w < 22.0 ? 22.0 : w;
}

static double clock_w(void)
{
    double w = g.cfg.icon_size * 0.86;
    return w < 38.0 ? 38.0 : w;
}

/*
 * Build the fixed-width right hand cluster.
 * Returns the number of items; *total includes all widths and gaps between
 * those items, but not the gap before the first right-hand item.
 */
static int build_right_layout(RightKind *kinds, double *widths, int *tray_index,
                              double *total)
{
    int n = 0;
    double t = 0.0;
    int ti = 0;
    double gap = g.cfg.gap;

#define ADD_ITEM(k, w, tidx)                                                   \
    do {                                                                       \
        if (n < MAX_RIGHT_ITEMS) {                                             \
            if (n > 0)                                                         \
                t += gap;                                                      \
            kinds[n] = (k);                                                    \
            widths[n] = (w);                                                   \
            if (tray_index)                                                    \
                tray_index[n] = (tidx);                                        \
            t += (w);                                                          \
            n++;                                                               \
        }                                                                      \
    } while (0)

    ADD_ITEM(RIGHT_SEP, 1.0, -1);
    if (g.cfg.enable_trash)
        ADD_ITEM(RIGHT_TRASH, trash_w(), -1);
    for (int i = 0; i < g.ntray; i++)
        ADD_ITEM(RIGHT_TRAY, (double)g.cfg.tray_size, ti++);
    if (g.cfg.enable_volume)
        ADD_ITEM(RIGHT_VOLUME, volume_w(), -1);
    if (g.cfg.enable_clock)
        ADD_ITEM(RIGHT_CLOCK, clock_w(), -1);
#undef ADD_ITEM

    if (total)
        *total = t;
    return n;
}

void layout_update_right_items(void)
{
    RightKind kinds[MAX_RIGHT_ITEMS];
    double widths[MAX_RIGHT_ITEMS];
    int tray_idx[MAX_RIGHT_ITEMS];
    double total = 0;
    int n = build_right_layout(kinds, widths, tray_idx, &total);

    double sx = (g.sw - g.shelf_w) * 0.5;
    double x = sx + g.shelf_w - g.cfg.pad - total;
    for (int i = 0; i < n; i++) {
        g.ritems[i].kind = kinds[i];
        g.ritems[i].x = x;
        g.ritems[i].w = widths[i];
        g.ritems[i].tray_index = tray_idx[i];
        x += widths[i] + g.cfg.gap;
    }
    g.nritems = n;
    g.right_width = total;
}

static void clamp_shelf_values(void)
{
    /* Keep the shelf inside the screen even if the user pins a silly number of apps. */
    double maxw = g.sw - 2.0 * SHELF_AA_MARGIN - 4.0;
    if (g.shelf_w > maxw) g.shelf_w = maxw;
    if (g.shelf_tw > maxw) g.shelf_tw = maxw;
    if (g.shelf_w < 60.0) g.shelf_w = 60.0;
}

void geom_init(void)
{
    g.sw = DisplayWidth(g.dpy, g.screen);
    g.sh = DisplayHeight(g.dpy, g.screen);

    /* Estimate how many icons the pinned list will yield. */
    int est_apps = g.cfg.show_launcher ? 1 : 0;
    for (int i = 0; i < g.cfg.npinned; i++) {
        if (entry_find_by_id(g.cfg.pinned[i]))
            est_apps++;
    }

    /* Shrink the icons a little on narrow screens. */
    RightKind kt[MAX_RIGHT_ITEMS];
    double wt[MAX_RIGHT_ITEMS];
    double right_total = 0;
    int ntray_est = g.cfg.enable_tray ? 2 : 0;
    int save_ntray = g.ntray;
    g.ntray = ntray_est;
    build_right_layout(kt, wt, NULL, &right_total);
    g.ntray = save_ntray;

    int nitems = est_apps + 1 + (g.cfg.enable_trash ? 1 : 0) + ntray_est +
                 (g.cfg.enable_volume ? 1 : 0) + (g.cfg.enable_clock ? 1 : 0);
    double est = 2.0 * g.cfg.pad + est_apps * (double)g.cfg.icon_size +
                 (nitems - 1) * (double)g.cfg.gap + right_total;
    double max_est = g.sw * 0.84;
    if (est > max_est && est_apps > 0) {
        double avail = max_est - 2.0 * g.cfg.pad - right_total -
                       (nitems - 1) * (double)g.cfg.gap;
        double new_size = floor(avail / est_apps);
        if (new_size < 34.0) new_size = 34.0;
        g.cfg.icon_size = (int)new_size;
        if (g.cfg.shelf_height < g.cfg.icon_size + 26)
            g.cfg.shelf_height = g.cfg.icon_size + 26;
    }

    g.reserve = g.cfg.shadow_top + g.cfg.shelf_height + g.cfg.bottom_gap;
    g.win_w = g.sw;
    g.win_h = g.cfg.overflow_h + g.reserve;
    g.win_x = 0;
    g.win_y = g.sh - g.win_h;
    g.shelf_y = g.cfg.overflow_h + g.cfg.shadow_top;
    g.hidden_offset = (double)(g.win_h - g.shelf_y + SHELF_AA_MARGIN);
    g.icon_px = (int)ceil(g.cfg.icon_size * g.cfg.max_scale) + 2;
    if (g.icon_px < 48)
        g.icon_px = 48;
    g.max_grow = 0;
}

/* ------------------------------------------------------------------ */
/* Live backdrop capture and glass shelf                              */
/* ------------------------------------------------------------------ */

static unsigned int mask_component(unsigned long p, unsigned long mask)
{
    if (!mask)
        return 0;
    int shift = __builtin_ctzll(mask);
    unsigned long max = mask >> shift;
    unsigned long v = (p & mask) >> shift;
    if (max == 0)
        return 0;
    return (unsigned int)((v * 255UL + max / 2) / max);
}

static cairo_surface_t *capture_root_rect(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return NULL;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g.sw) w = g.sw - x;
    if (y + h > g.sh) h = g.sh - y;
    if (w <= 0 || h <= 0)
        return NULL;

    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    uint32_t *dst = (uint32_t *)cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s) / 4;

    XImage *img = XGetImage(g.dpy, g.root, x, y, (unsigned)w, (unsigned)h,
                            AllPlanes, ZPixmap);
    if (!img)
        return NULL;

    for (int yy = 0; yy < h; yy++) {
        for (int xx = 0; xx < w; xx++) {
            unsigned long p = XGetPixel(img, xx, yy);
            unsigned int r = mask_component(p, img->red_mask);
            unsigned int gg = mask_component(p, img->green_mask);
            unsigned int b = mask_component(p, img->blue_mask);
            dst[yy * stride + xx] = 0xff000000u | (r << 16) | (gg << 8) | b;
        }
    }
    XDestroyImage(img);
    cairo_surface_mark_dirty(s);
    return s;
}

void backdrop_free_hover(void)
{
    if (g.hover_bg) {
        cairo_surface_destroy(g.hover_bg);
        g.hover_bg = NULL;
    }
    if (s_hover_bg_px) {
        XFreePixmap(g.dpy, s_hover_bg_px);
        s_hover_bg_px = 0;
    }
    s_hover_bg_px_w = s_hover_bg_px_h = 0;
    g.hover_bg_clean = 0;
    g.hover_bg_shelf_w = 0.0;
}

/* ------------------------------------------------------------------ */
/* Background underlay when the dock uncovers the window behind       */
/* ------------------------------------------------------------------ */

static int underlay_xerror(Display *d, XErrorEvent *e)
{
    /* The underlay paints transiently into the windows below the dock.  A
     * window may vanish or be reshaped between caching its geometry and the
     * copy, so ignore the expected stale-drawable errors and report others. */
    if (e->error_code == BadWindow || e->error_code == BadDrawable ||
        e->error_code == BadMatch || e->error_code == BadValue ||
        e->error_code == BadAccess)
        return 0;
    char buf[128];
    XGetErrorText(d, e->error_code, buf, sizeof(buf));
    fprintf(stderr, "macdock: X error: %s (request %d)\n", buf,
            e->request_code);
    return 0;
}

static unsigned long pack_component(unsigned int v, unsigned long mask)
{
    if (!mask)
        return 0;
    int shift = __builtin_ctzll(mask);
    unsigned long max = mask >> shift;
    unsigned long scaled = (v * max + 127UL) / 255UL;
    return (scaled << shift) & mask;
}

static void rebuild_bg_pixmap(cairo_surface_t *surf, Pixmap *px, int *pw,
                              int *ph)
{
    if (*px) {
        XFreePixmap(g.dpy, *px);
        *px = 0;
    }
    *pw = *ph = 0;
    if (!surf)
        return;
    int w = cairo_image_surface_get_width(surf);
    int h = cairo_image_surface_get_height(surf);
    if (w <= 0 || h <= 0)
        return;
    XImage *img = XCreateImage(g.dpy, g.visual, (unsigned)g.depth, ZPixmap, 0,
                               NULL, (unsigned)w, (unsigned)h, 32, 0);
    if (!img)
        return;
    img->data = calloc((size_t)img->bytes_per_line, (size_t)h);
    if (!img->data) {
        XDestroyImage(img);
        return;
    }
    cairo_surface_flush(surf);
    const unsigned char *src = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    unsigned long rm = g.visual->red_mask;
    unsigned long gm = g.visual->green_mask;
    unsigned long bm = g.visual->blue_mask;
    for (int y = 0; y < h; y++) {
        const uint32_t *row = (const uint32_t *)(src + (size_t)y * stride);
        for (int x = 0; x < w; x++) {
            uint32_t p = row[x];
            unsigned int r = (p >> 16) & 0xff;
            unsigned int gg = (p >> 8) & 0xff;
            unsigned int b = p & 0xff;
            unsigned long val = pack_component(r, rm) |
                                pack_component(gg, gm) |
                                pack_component(b, bm);
            XPutPixel(img, x, y, val);
        }
    }
    Pixmap pm = XCreatePixmap(g.dpy, g.win, (unsigned)w, (unsigned)h,
                              (unsigned)g.depth);
    if (pm) {
        XPutImage(g.dpy, pm, g.gc, img, 0, 0, 0, 0, (unsigned)w, (unsigned)h);
        *px = pm;
        *pw = w;
        *ph = h;
    }
    XDestroyImage(img);
}

static void bits_ensure(void)
{
    int words = (g.win_w + 63) / 64;
    if (words < 1)
        words = 1;
    if (s_applied_bits && s_bits_words == words && s_bits_rows == g.win_h)
        return;
    free(s_applied_bits);
    free(s_old_bits);
    free(s_new_bits);
    size_t n = (size_t)words * (size_t)g.win_h;
    s_applied_bits = calloc(n, sizeof(uint64_t));
    s_old_bits = calloc(n, sizeof(uint64_t));
    s_new_bits = calloc(n, sizeof(uint64_t));
    s_bits_words = words;
    s_bits_rows = g.win_h;
    s_applied_valid = 0;
    s_applied_union = 0;
}

static void mask_bits_snapshot(Pixmap pm, uint64_t *bits)
{
    bits_ensure();
    memset(bits, 0, (size_t)s_bits_words * (size_t)s_bits_rows * sizeof(uint64_t));
    if (!pm)
        return;
    XImage *img = XGetImage(g.dpy, pm, 0, 0, (unsigned)g.win_w,
                            (unsigned)g.win_h, 1, ZPixmap);
    if (!img)
        return;
    if (img->bits_per_pixel == 1 && img->data) {
        int lsb = (img->bitmap_bit_order == LSBFirst);
        for (int y = 0; y < s_bits_rows && y < img->height; y++) {
            const unsigned char *row =
                (const unsigned char *)img->data + (size_t)y * img->bytes_per_line;
            uint64_t *out = bits + (size_t)y * s_bits_words;
            for (int x = 0; x < g.win_w && x < img->width; x++) {
                int bit = lsb ? ((row[x >> 3] >> (x & 7)) & 1)
                              : ((row[x >> 3] >> (7 - (x & 7))) & 1);
                if (bit)
                    out[x >> 6] |= 1ULL << (x & 63);
            }
        }
    } else {
        for (int y = 0; y < s_bits_rows && y < img->height; y++) {
            uint64_t *out = bits + (size_t)y * s_bits_words;
            for (int x = 0; x < g.win_w && x < img->width; x++) {
                if (XGetPixel(img, x, y) & 1)
                    out[x >> 6] |= 1ULL << (x & 63);
            }
        }
    }
    XDestroyImage(img);
}

typedef struct {
    int x0, y0, x1, y1; /* screen rectangle, exclusive right/bottom */
} ExposedRect;


#define MAX_EXPOSED_RECTS 4096
static ExposedRect s_exposed[MAX_EXPOSED_RECTS];

typedef struct {
    int x0, x1, y0, y1;
} ActiveRect;

static int collect_exposed(const uint64_t *ob, int ooff, const uint64_t *nb,
                           int noff, ExposedRect *out, int cap)
{
    int nout = 0;
    ActiveRect active[256];
    int na = 0;
    int y0 = g.win_y + (ooff < noff ? ooff : noff);
    int y1 = g.win_y + (ooff > noff ? ooff : noff) + g.win_h;
    if (y0 < 0) y0 = 0;
    if (y1 > g.sh) y1 = g.sh;

    for (int sy = y0; sy < y1; sy++) {
        int orow = sy - g.win_y - ooff;
        int nrow = sy - g.win_y - noff;
        const uint64_t *op = (ob && orow >= 0 && orow < s_bits_rows)
                                 ? ob + (size_t)orow * s_bits_words : NULL;
        const uint64_t *np = (nb && nrow >= 0 && nrow < s_bits_rows)
                                 ? nb + (size_t)nrow * s_bits_words : NULL;
        int cur_x0[256], cur_x1[256], nc = 0;
        for (int w = 0; w < s_bits_words; w++) {
            uint64_t diff = (op ? op[w] : 0) & ~(np ? np[w] : 0);
            if (!diff)
                continue;
            if (w == s_bits_words - 1 && (g.win_w & 63)) {
                diff &= (1ULL << (g.win_w & 63)) - 1;
            }
            while (diff) {
                int start = __builtin_ctzll(diff);
                uint64_t shifted = diff >> start;
                int len = 0;
                while ((shifted & 1ULL) && len < 64 - start) {
                    len++;
                    shifted >>= 1;
                }
                if (len <= 0)
                    break;
                int xa = w * 64 + start;
                int xb = xa + len;
                if (xb > g.win_w) xb = g.win_w;
                if (nc < 256) {
                    cur_x0[nc] = xa;
                    cur_x1[nc] = xb;
                    nc++;
                }
                if (len >= 64)
                    diff = 0;
                else
                    diff &= ~(((1ULL << len) - 1) << start);
            }
        }
        ActiveRect next[256];
        int nn = 0;
        for (int i = 0; i < nc; i++) {
            int found = -1;
            for (int j = 0; j < na; j++) {
                if (active[j].y1 >= 0 && active[j].x0 == cur_x0[i] &&
                    active[j].x1 == cur_x1[i] && active[j].y1 == sy) {
                    found = j;
                    break;
                }
            }
            if (found >= 0) {
                ActiveRect a = active[found];
                a.y1 = sy + 1;
                active[found].y1 = -1;
                if (nn < 256)
                    next[nn++] = a;
            } else if (nn < 256) {
                next[nn].x0 = cur_x0[i];
                next[nn].x1 = cur_x1[i];
                next[nn].y0 = sy;
                next[nn].y1 = sy + 1;
                nn++;
            }
        }
        for (int j = 0; j < na; j++) {
            if (active[j].y1 >= 0) {
                if (nout < cap) {
                    out[nout].x0 = active[j].x0;
                    out[nout].x1 = active[j].x1;
                    out[nout].y0 = active[j].y0;
                    out[nout].y1 = active[j].y1;
                    nout++;
                }
            }
        }
        for (int i = 0; i < nn; i++)
            active[i] = next[i];
        na = nn;
    }
    for (int j = 0; j < na; j++) {
        if (active[j].y1 >= 0 && nout < cap) {
            out[nout].x0 = active[j].x0;
            out[nout].x1 = active[j].x1;
            out[nout].y0 = active[j].y0;
            out[nout].y1 = active[j].y1;
            nout++;
        }
    }
    return nout;
}

static int compositor_running(void)
{
    if (!s_compositor_checked) {
        char name[32];
        snprintf(name, sizeof(name), "_NET_WM_CM_S%d", g.screen);
        Atom a = XInternAtom(g.dpy, name, False);
        s_has_compositor = (a != None && XGetSelectionOwner(g.dpy, a) != None);
        s_compositor_checked = 1;
    }
    return s_has_compositor;
}

typedef struct {
    Window win;
    int x, y, w, h;
} UnderlayTarget;

static UnderlayTarget s_utargets[256];
static int s_nutargets;
static int s_utargets_dirty = 1;

void render_invalidate_underlay_cache(void)
{
    s_utargets_dirty = 1;
}

static void underlay_collect_window(Window w)
{
    if (s_nutargets >= 256)
        return;
    XWindowAttributes wa;
    if (!XGetWindowAttributes(g.dpy, w, &wa))
        return;
    if (wa.map_state != IsViewable || wa.class != InputOutput)
        return;
    int ax = 0, ay = 0;
    Window child = None;
    if (w != g.root &&
        !XTranslateCoordinates(g.dpy, w, g.root, 0, 0, &ax, &ay, &child))
        return;
    if (wa.depth == g.depth) {
        UnderlayTarget *t = &s_utargets[s_nutargets++];
        t->win = w;
        t->x = ax;
        t->y = ay;
        t->w = wa.width;
        t->h = wa.height;
    }
    Window rr, pp, *kids = NULL;
    unsigned int n = 0;
    if (XQueryTree(g.dpy, w, &rr, &pp, &kids, &n) && kids) {
        for (unsigned int i = 0; i < n; i++)
            underlay_collect_window(kids[i]);
        XFree(kids);
    }
}

static void underlay_refresh_targets(void)
{
    s_nutargets = 0;
    Window rr, pp, *kids = NULL;
    unsigned int n = 0;
    if (XQueryTree(g.dpy, g.root, &rr, &pp, &kids, &n) && kids) {
        int dock_idx = -1;
        for (unsigned int i = 0; i < n; i++) {
            if (kids[i] == g.win) {
                dock_idx = (int)i;
                break;
            }
        }
        if (dock_idx > 0) {
            for (int i = 0; i < dock_idx; i++) {
                if (kids[i] == g.trigger_win)
                    continue;
                underlay_collect_window(kids[i]);
            }
        }
        XFree(kids);
    }
    s_utargets_dirty = 0;
}

static void underlay_prepare(void)
{
    if (!g.window_mapped)
        return;
    if (!s_xerror_installed) {
        XSetErrorHandler(underlay_xerror);
        s_xerror_installed = 1;
    }
    if (compositor_running())
        return;
    if (s_utargets_dirty)
        underlay_refresh_targets();
}

static void underlay_paint_rects(const ExposedRect *rects, int n)
{
    if (n <= 0 || !g.window_mapped || compositor_running())
        return;
    if (!s_xerror_installed) {
        XSetErrorHandler(underlay_xerror);
        s_xerror_installed = 1;
    }

    for (int i = 0; i < n; i++) {
        int sx = rects[i].x0, sy = rects[i].y0;
        int sw = rects[i].x1 - rects[i].x0;
        int sh = rects[i].y1 - rects[i].y0;
        if (sw <= 0 || sh <= 0)
            continue;
        Pixmap src = 0;
        int bgx = 0, bgy = 0, bgw = 0, bgh = 0;
        if (s_idle_bg_px) {
            int ix = g.win_x + g.idle_bg_x;
            int iy = g.win_y + g.idle_bg_y;
            if (sx >= ix && sy >= iy && sx + sw <= ix + s_idle_bg_px_w &&
                sy + sh <= iy + s_idle_bg_px_h) {
                src = s_idle_bg_px;
                bgx = ix; bgy = iy;
                bgw = s_idle_bg_px_w; bgh = s_idle_bg_px_h;
            }
        }
        if (!src && s_hover_bg_px) {
            int ix = g.win_x;
            int iy = g.win_y;
            if (sx >= ix && sy >= iy && sx + sw <= ix + s_hover_bg_px_w &&
                sy + sh <= iy + s_hover_bg_px_h) {
                src = s_hover_bg_px;
                bgx = ix; bgy = iy;
                bgw = s_hover_bg_px_w; bgh = s_hover_bg_px_h;
            }
        }
        if (!src)
            continue;
        for (int t = 0; t < s_nutargets; t++) {
            const UnderlayTarget *ut = &s_utargets[t];
            int ix0 = sx > ut->x ? sx : ut->x;
            int iy0 = sy > ut->y ? sy : ut->y;
            int ix1 = (sx + sw) < (ut->x + ut->w) ? (sx + sw) : (ut->x + ut->w);
            int iy1 = (sy + sh) < (ut->y + ut->h) ? (sy + sh) : (ut->y + ut->h);
            if (ix0 >= ix1 || iy0 >= iy1)
                continue;
            XCopyArea(g.dpy, src, ut->win, g.gc, ix0 - bgx, iy0 - bgy,
                      (unsigned)(ix1 - ix0), (unsigned)(iy1 - iy0),
                      ix0 - ut->x, iy0 - ut->y);
        }
        if (g.depth == DefaultDepth(g.dpy, g.screen) &&
            sx >= bgx && sy >= bgy && sx + sw <= bgx + bgw &&
            sy + sh <= bgy + bgh) {
            XCopyArea(g.dpy, src, g.root, g.gc, sx - bgx, sy - bgy,
                      (unsigned)sw, (unsigned)sh, sx, sy);
        }
    }
}

static void add_bits_bbox(const uint64_t *bits, int off, ExposedRect *out,
                          int *nout, int cap)
{
    if (!bits)
        return;
    int bx0 = g.win_w, bx1 = 0, by0 = g.win_h, by1 = 0;
    for (int y = 0; y < s_bits_rows; y++) {
        const uint64_t *row = bits + (size_t)y * s_bits_words;
        int rx0 = -1, rx1 = -1;
        for (int w = 0; w < s_bits_words; w++) {
            uint64_t v = row[w];
            if (!v)
                continue;
            int a = __builtin_ctzll(v);
            int b = 63 - __builtin_clzll(v);
            int xa = w * 64 + a;
            int xb = w * 64 + b + 1;
            if (xa < 0) xa = 0;
            if (xb > g.win_w) xb = g.win_w;
            if (xa < g.win_w) {
                if (rx0 < 0 || xa < rx0) rx0 = xa;
                if (xb > rx1) rx1 = xb;
            }
        }
        if (rx0 >= 0) {
            if (rx0 < bx0) bx0 = rx0;
            if (rx1 > bx1) bx1 = rx1;
            if (y < by0) by0 = y;
            if (y + 1 > by1) by1 = y + 1;
        }
    }
    if (bx0 >= bx1 || by0 >= by1 || *nout >= cap)
        return;
    int sx0 = g.win_x + bx0;
    int sx1 = g.win_x + bx1;
    int sy0 = g.win_y + off + by0;
    int sy1 = g.win_y + off + by1;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > g.sw) sx1 = g.sw;
    if (sy1 > g.sh) sy1 = g.sh;
    if (sx0 >= sx1 || sy0 >= sy1)
        return;
    out[*nout].x0 = sx0;
    out[*nout].y0 = sy0;
    out[*nout].x1 = sx1;
    out[*nout].y1 = sy1;
    (*nout)++;
}

static void apply_bounding_tight(Pixmap mask)
{
    bits_ensure();
    if (!g.window_mapped) {
        XShapeCombineMask(g.dpy, g.win, ShapeBounding, 0, 0, mask, ShapeSet);
        mask_bits_snapshot(mask, s_applied_bits);
        s_applied_valid = 1;
        s_applied_union = 0;
        s_applied_off = 0;
        return;
    }
    const uint64_t *oldbits = NULL;
    int was_union = s_applied_union;
    if (s_applied_valid) {
        if (was_union) {
            mask_bits_snapshot(s_hover_union, s_old_bits);
            oldbits = s_old_bits;
        } else {
            oldbits = s_applied_bits;
        }
    }
    mask_bits_snapshot(mask, s_new_bits);
    if (s_applied_valid && !was_union &&
        memcmp(s_applied_bits, s_new_bits,
               (size_t)s_bits_words * (size_t)s_bits_rows * sizeof(uint64_t)) == 0)
        return;
    int nrects = 0;
    if (oldbits) {
        add_bits_bbox(oldbits, s_applied_off, s_exposed, &nrects,
                      MAX_EXPOSED_RECTS);
        add_bits_bbox(s_new_bits, s_applied_off, s_exposed, &nrects,
                      MAX_EXPOSED_RECTS);
    }
    if (nrects > 0)
        underlay_prepare();
    XShapeCombineMask(g.dpy, g.win, ShapeBounding, 0, 0, mask, ShapeSet);
    if (nrects > 0)
        underlay_paint_rects(s_exposed, nrects);
    memcpy(s_applied_bits, s_new_bits,
           (size_t)s_bits_words * (size_t)s_bits_rows * sizeof(uint64_t));
    s_applied_valid = 1;
    s_applied_union = 0;
}

static void apply_bounding_union(void)
{
    if (!s_hover_union || !s_hover_union_gc) {
        s_hover_union = XCreatePixmap(g.dpy, g.win, (unsigned)g.win_w,
                                      (unsigned)g.win_h, 1);
        s_hover_union_gc = XCreateGC(g.dpy, s_hover_union, 0, NULL);
        XSetFunction(g.dpy, s_hover_union_gc, GXor);
        XSetForeground(g.dpy, s_hover_union_gc, 1);
        XSetBackground(g.dpy, s_hover_union_gc, 0);
    }
    if (!s_hover_union_active) {
        XSetForeground(g.dpy, g.mask_gc, 0);
        XFillRectangle(g.dpy, s_hover_union, g.mask_gc, 0, 0,
                       (unsigned)g.win_w, (unsigned)g.win_h);
        s_hover_union_active = 1;
    }
    XCopyArea(g.dpy, g.mask, s_hover_union, s_hover_union_gc, 0, 0,
              (unsigned)g.win_w, (unsigned)g.win_h, 0, 0);
    XShapeCombineMask(g.dpy, g.win, ShapeBounding, 0, 0, s_hover_union,
                      ShapeSet);
    s_applied_union = 1;
}

static void apply_window_offset(int off)
{
    if (off == s_applied_off)
        return;
    bits_ensure();
    const uint64_t *bits = NULL;
    if (s_applied_valid) {
        if (s_applied_union) {
            mask_bits_snapshot(s_hover_union, s_old_bits);
            bits = s_old_bits;
        } else {
            bits = s_applied_bits;
        }
    }
    int nrects = 0;
    if (bits) {
        nrects = collect_exposed(bits, s_applied_off, bits, off, s_exposed,
                                 MAX_EXPOSED_RECTS);
        /* XMoveWindow on a shaped window exposes the old bounding-shape box on
         * the windows below, including the transparent corner spandrels that
         * were never part of the rounded mask.  Include that box in the
         * underlay so those corners are restored from the captured background
         * instead of flashing the underlying app's black background. */
        add_bits_bbox(bits, s_applied_off, s_exposed, &nrects,
                      MAX_EXPOSED_RECTS);
    }
    if (nrects > 0)
        underlay_prepare();
    XMoveWindow(g.dpy, g.win, g.win_x, g.win_y + off);
    if (nrects > 0)
        underlay_paint_rects(s_exposed, nrects);
    s_applied_off = off;
}

static cairo_surface_t *fallback_background(int w, int h)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgb(cr, 0.09, 0.11, 0.15);
    cairo_paint(cr);
    cairo_destroy(cr);
    return s;
}

static int dock_fully_hidden(void)
{
    return g.cfg.auto_hide && g.hide_pos >= g.hidden_offset - 0.75;
}

static int idle_bg_rect_for_width(double width, int *sx, int *sy, int *sw,
                                  int *sh)
{
    int bx, by, bw, bh;
    compute_box(width, &bx, &by, &bw, &bh);
    /* Capture all the way to the bottom of the overlay window.  The extra
     * rows are used (screen-aligned) as the background under the shelf while
     * it slides down, so the anti-aliased fringe never samples stale pixels. */
    int x = bx, y = by, w = bw;
    int h = (g.win_h - y > 0) ? (g.win_h - y) : 0;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g.win_w) w = g.win_w - x;
    if (y + h > g.win_h) h = g.win_h - y;
    if (w <= 0 || h <= 0)
        return 0;
    *sx = x;
    *sy = y;
    *sw = w;
    *sh = h;
    return 1;
}

static int idle_bg_covers(int x, int y, int w, int h)
{
    return g.idle_bg && g.idle_bg_x <= x && g.idle_bg_y <= y &&
           g.idle_bg_x + g.idle_bg_w >= x + w &&
           g.idle_bg_y + g.idle_bg_h >= y + h;
}

static int idle_rect_for_current_shelf(int *sx, int *sy, int *sw, int *sh)
{
    double W = g.shelf_tw;
    if (W < 10.0)
        W = g.shelf_w;
    if (g.shelf_w > W)
        W = g.shelf_w;
    return idle_bg_rect_for_width(W, sx, sy, sw, sh);
}

/* Copy a rectangle of ARGB32 pixels between two image surfaces.  Source and
 * destination rectangles are in surface-local coordinates. */
static void blit_image_rect(cairo_surface_t *dst, int dx, int dy,
                            cairo_surface_t *src, int sx, int sy, int w, int h)
{
    if (!dst || !src || w <= 0 || h <= 0)
        return;
    int dw = cairo_image_surface_get_width(dst);
    int dh = cairo_image_surface_get_height(dst);
    int sw = cairo_image_surface_get_width(src);
    int sh = cairo_image_surface_get_height(src);
    if (dx < 0) { w += dx; sx -= dx; dx = 0; }
    if (dy < 0) { h += dy; sy -= dy; dy = 0; }
    if (sx < 0) { w += sx; dx -= sx; sx = 0; }
    if (sy < 0) { h += sy; dy -= sy; sy = 0; }
    if (dx + w > dw) w = dw - dx;
    if (dy + h > dh) h = dh - dy;
    if (sx + w > sw) w = sw - sx;
    if (sy + h > sh) h = sh - sy;
    if (w <= 0 || h <= 0)
        return;
    cairo_surface_flush(src);
    unsigned char *db = cairo_image_surface_get_data(dst);
    unsigned char *sb = cairo_image_surface_get_data(src);
    int ds = cairo_image_surface_get_stride(dst);
    int ss = cairo_image_surface_get_stride(src);
    size_t row = (size_t)w * 4;
    for (int y = 0; y < h; y++)
        memcpy(db + (size_t)(dy + y) * ds + (size_t)dx * 4,
               sb + (size_t)(sy + y) * ss + (size_t)sx * 4, row);
    cairo_surface_mark_dirty(dst);
}

/*
 * Capture a fresh slice of the real screen behind the shelf while the dock
 * does not cover it (startup before mapping, or while it is slid off-screen).
 * The slice is slightly larger than the shelf so the anti-aliased rounded
 * corners can blend into the actual window/wallpaper behind the dock.
 */
void backdrop_capture_idle(void)
{
    int sx, sy, sw, sh;
    if (!idle_rect_for_current_shelf(&sx, &sy, &sw, &sh))
        return;

    cairo_surface_t *cap = capture_root_rect(g.win_x + sx, g.win_y + sy, sw, sh);
    if (!cap)
        cap = fallback_background(sw, sh);

    if (g.idle_bg)
        cairo_surface_destroy(g.idle_bg);
    g.idle_bg = cap;
    g.idle_bg_x = sx;
    g.idle_bg_y = sy;
    g.idle_bg_w = sw;
    g.idle_bg_h = sh;
    g.idle_bg_shelf_w = g.shelf_tw;
    rebuild_bg_pixmap(g.idle_bg, &s_idle_bg_px, &s_idle_bg_px_w,
                      &s_idle_bg_px_h);
}

/*
 * Make sure the clean background slice covers the current shelf width without
 * ever sampling the dock's own pixels.  The slice is only recaptured from the
 * root while the dock is unmapped or fully off-screen.  While visible, growth
 * is handled by extending the existing clean slice with the newly exposed
 * side strips (taken from the live screen while idle, or from the clean hover
 * capture while the hover overlay is up).  Shrinking keeps the wider slice:
 * it is already clean and still covers the smaller shelf.
 */
static void ensure_idle_bg(void)
{
    int nx, ny, nw, nh;
    if (!idle_rect_for_current_shelf(&nx, &ny, &nw, &nh))
        return;
    if (idle_bg_covers(nx, ny, nw, nh))
        return;

    if (!g.window_mapped || dock_fully_hidden() || !g.idle_bg) {
        backdrop_capture_idle();
        return;
    }

    /* Vertical geometry is fixed, so growth only adds left/right strips. */
    int ox = g.idle_bg_x, oy = g.idle_bg_y;
    int ow = g.idle_bg_w, oh = g.idle_bg_h;
    if (oy != ny || oh != nh || nx > ox || nx + nw < ox + ow)
        return; /* unexpected geometry change: wait for a clean recapture */

    int left_w = ox - nx;
    int right_w = (nx + nw) - (ox + ow);
    if (left_w <= 0 && right_w <= 0)
        return;

    int at_rest_idle = g.hide_pos <= 0.01 && !g.shape_hover && !g.hover_active;
    cairo_surface_t *hover_src = g.hover_bg;
    if (!hover_src && !at_rest_idle)
        return;
    if (hover_src &&
        (cairo_image_surface_get_width(hover_src) < g.win_w ||
         cairo_image_surface_get_height(hover_src) < g.win_h))
        hover_src = NULL;
    if (!hover_src && !at_rest_idle)
        return;

    cairo_surface_t *cap = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (cairo_surface_status(cap) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(cap);
        return;
    }
    /* Start from the existing clean pixels, then fill only new side strips. */
    blit_image_rect(cap, ox - nx, oy - ny, g.idle_bg, 0, 0, ow, oh);

    if (left_w > 0) {
        if (!hover_src) {
            cairo_surface_t *strip = capture_root_rect(g.win_x + nx, g.win_y + ny,
                                                       left_w, nh);
            if (!strip) { cairo_surface_destroy(cap); return; }
            blit_image_rect(cap, 0, 0, strip, 0, 0, left_w, nh);
            cairo_surface_destroy(strip);
        } else {
            /* hover_bg is a full-window capture in window coordinates. */
            if (nx < 0 || ny < 0 || nx + left_w > g.win_w || ny + nh > g.win_h) {
                cairo_surface_destroy(cap);
                return;
            }
            blit_image_rect(cap, 0, 0, hover_src, nx, ny, left_w, nh);
        }
    }
    if (right_w > 0) {
        int dx = (ox + ow) - nx;
        int sxw = ox + ow;
        if (!hover_src) {
            cairo_surface_t *strip = capture_root_rect(g.win_x + sxw, g.win_y + ny,
                                                       right_w, nh);
            if (!strip) { cairo_surface_destroy(cap); return; }
            blit_image_rect(cap, dx, 0, strip, 0, 0, right_w, nh);
            cairo_surface_destroy(strip);
        } else {
            if (sxw < 0 || ny < 0 || sxw + right_w > g.win_w || ny + nh > g.win_h) {
                cairo_surface_destroy(cap);
                return;
            }
            blit_image_rect(cap, dx, 0, hover_src, sxw, ny, right_w, nh);
        }
    }

    cairo_surface_destroy(g.idle_bg);
    g.idle_bg = cap;
    g.idle_bg_x = nx;
    g.idle_bg_y = ny;
    g.idle_bg_w = nw;
    g.idle_bg_h = nh;
    g.idle_bg_shelf_w = g.shelf_tw;
    rebuild_bg_pixmap(g.idle_bg, &s_idle_bg_px, &s_idle_bg_px_w,
                      &s_idle_bg_px_h);
}

/*
 * Called just before the bounding shape expands on hover.  While idle the
 * shape only covers the small shelf box, so everything else in the dock
 * window area is not drawn by us: XGetImage returns the live screen content
 * (maximized windows, wallpaper, whatever is there).  Replaying that capture
 * while the shape is expanded makes the lifted icons and tooltip look
 * transparent even without a compositor.
 */
void backdrop_refresh_hover(void)
{
    backdrop_free_hover();
    cairo_surface_t *s = capture_root_rect(g.win_x, g.win_y, g.win_w, g.win_h);
    if (!s)
        s = fallback_background(g.win_w, g.win_h);
    g.hover_bg = s;
    g.hover_bg_shelf_w = g.shelf_w;
    rebuild_bg_pixmap(g.hover_bg, &s_hover_bg_px, &s_hover_bg_px_w,
                      &s_hover_bg_px_h);
}

/*
 * Capture the full hover backdrop while the dock is slid completely off-screen.
 * At that point the visible screen rect at the resting position is unobstructed,
 * so the capture contains only the real content behind the dock.  Keeping it
 * around lets hover magnification start immediately as the dock rises instead
 * of waiting for the slide-in to finish.
 */
void backdrop_capture_hover_hidden(void)
{
    backdrop_refresh_hover();
    g.hover_bg_clean = 1;
}

/*
 * The glass shelf is a self-contained anti-aliased surface with a small
 * transparent margin.  While idle the window's bounding shape follows the
 * rounded shelf silhouette itself, so the real desktop shows live through the
 * corners even without a compositor.  On hover the shape expands only to the
 * opaque silhouettes of lifted icons and the tooltip above the shelf, with
 * the shelf's anti-aliased margin composited over the captured backdrop.
 */
void render_build_shelf(void)
{
    if (g.shelf_w < 10)
        return;
    double M = SHELF_AA_MARGIN;
    double W = g.shelf_w;
    double H = g.cfg.shelf_height;
    double R = shelf_radius();

    double raw_x = (g.sw - W) * 0.5 - M;
    double raw_y = g.shelf_y - M;
    int draw_x = (int)floor(raw_x);
    int draw_y = (int)floor(raw_y);
    double offx = raw_x - draw_x;
    double offy = raw_y - draw_y;
    int iw = (int)ceil(offx + W + 2.0 * M);
    int ih = (int)ceil(offy + H + 2.0 * M);

    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
    cairo_t *cr = cairo_create(s);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double x0 = offx + M;
    double y0 = offy + M;

    cairo_save(cr);
    rr(cr, x0, y0, W, H, R);
    cairo_clip(cr);

    /* deep slate glass body */
    cairo_pattern_t *base = cairo_pattern_create_linear(0, y0, 0, y0 + H);
    cairo_pattern_add_color_stop_rgba(base, 0.00, 0.33, 0.38, 0.50, 1.0);
    cairo_pattern_add_color_stop_rgba(base, 0.42, 0.24, 0.29, 0.40, 1.0);
    cairo_pattern_add_color_stop_rgba(base, 1.00, 0.12, 0.15, 0.22, 1.0);
    cairo_set_source(cr, base);
    cairo_paint(cr);
    cairo_pattern_destroy(base);

    /* cool light pools for depth and a frosted feel */
    double r1 = fmax(W * 0.46, H * 1.7);
    cairo_pattern_t *glow = cairo_pattern_create_radial(x0 + W * 0.20, y0 + H * 0.05, 0,
                                                        x0 + W * 0.20, y0 + H * 0.05, r1);
    cairo_pattern_add_color_stop_rgba(glow, 0.00, 0.62, 0.73, 1.00, 0.24);
    cairo_pattern_add_color_stop_rgba(glow, 0.55, 0.50, 0.60, 0.90, 0.07);
    cairo_pattern_add_color_stop_rgba(glow, 1.00, 0.45, 0.55, 0.85, 0.0);
    cairo_set_source(cr, glow);
    cairo_rectangle(cr, x0, y0, W, H);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);

    double r2 = fmax(W * 0.34, H * 1.4);
    cairo_pattern_t *glow2 = cairo_pattern_create_radial(x0 + W * 0.76, y0, 0,
                                                         x0 + W * 0.76, y0, r2);
    cairo_pattern_add_color_stop_rgba(glow2, 0.00, 0.64, 0.54, 0.96, 0.13);
    cairo_pattern_add_color_stop_rgba(glow2, 1.00, 0.50, 0.42, 0.82, 0.0);
    cairo_set_source(cr, glow2);
    cairo_rectangle(cr, x0, y0, W, H);
    cairo_fill(cr);
    cairo_pattern_destroy(glow2);

    /* top sheen */
    cairo_pattern_t *sheen = cairo_pattern_create_linear(0, y0, 0, y0 + H * 0.62);
    cairo_pattern_add_color_stop_rgba(sheen, 0.00, 1, 1, 1, 0.28);
    cairo_pattern_add_color_stop_rgba(sheen, 0.45, 1, 1, 1, 0.07);
    cairo_pattern_add_color_stop_rgba(sheen, 1.00, 1, 1, 1, 0.0);
    cairo_rectangle(cr, x0, y0, W, H * 0.62);
    cairo_set_source(cr, sheen);
    cairo_fill(cr);
    cairo_pattern_destroy(sheen);

    /* bottom depth shade */
    cairo_pattern_t *shade = cairo_pattern_create_linear(0, y0 + H * 0.42, 0, y0 + H);
    cairo_pattern_add_color_stop_rgba(shade, 0.00, 0, 0, 0, 0.0);
    cairo_pattern_add_color_stop_rgba(shade, 1.00, 0.015, 0.02, 0.04, 0.36);
    cairo_rectangle(cr, x0, y0 + H * 0.42, W, H * 0.58);
    cairo_set_source(cr, shade);
    cairo_fill(cr);
    cairo_pattern_destroy(shade);

    /* horizontal specular band near the top edge */
    cairo_pattern_t *band = cairo_pattern_create_linear(x0, 0, x0 + W, 0);
    cairo_pattern_add_color_stop_rgba(band, 0.0, 1, 1, 1, 0.0);
    cairo_pattern_add_color_stop_rgba(band, 0.5, 1, 1, 1, 0.08);
    cairo_pattern_add_color_stop_rgba(band, 1.0, 1, 1, 1, 0.0);
    cairo_rectangle(cr, x0, y0 + 1.0, W, H * 0.30);
    cairo_set_source(cr, band);
    cairo_fill(cr);
    cairo_pattern_destroy(band);
    cairo_restore(cr);

    /* rim border (anti-aliased) */
    cairo_pattern_t *rim = cairo_pattern_create_linear(0, y0, 0, y0 + H);
    cairo_pattern_add_color_stop_rgba(rim, 0.00, 1, 1, 1, 0.62);
    cairo_pattern_add_color_stop_rgba(rim, 0.45, 1, 1, 1, 0.26);
    cairo_pattern_add_color_stop_rgba(rim, 1.00, 1, 1, 1, 0.16);
    rr(cr, x0 + 0.7, y0 + 0.7, W - 1.4, H - 1.4, R - 0.7);
    cairo_set_line_width(cr, 1.25);
    cairo_set_source(cr, rim);
    cairo_stroke(cr);
    cairo_pattern_destroy(rim);

    /* crisp inner top highlight */
    cairo_save(cr);
    rr(cr, x0, y0, W, H, R);
    cairo_clip(cr);
    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.20);
    cairo_move_to(cr, x0 + R, y0 + 2.2);
    cairo_line_to(cr, x0 + W - R, y0 + 2.2);
    cairo_stroke(cr);
    cairo_restore(cr);

    /* dark inner bottom rim */
    cairo_save(cr);
    rr(cr, x0, y0, W, H, R);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.02, 0.35);
    rr(cr, x0 + 1.2, y0 + H - 2.4, W - 2.4, 2.4, 1.2);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_destroy(cr);
    if (g.shelf_surf)
        cairo_surface_destroy(g.shelf_surf);
    g.shelf_surf = s;
    g.shelf_surf_w = W;
    g.shelf_surf_h = H;
}

/* ------------------------------------------------------------------ */
/* Shape masks                                                        */
/* ------------------------------------------------------------------ */

static void fill_round_rect_mask(int x, int y, int w, int h, int r)
{
    if (w <= 0 || h <= 0)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) {
        XFillRectangle(g.dpy, g.mask, g.mask_gc, x, y, (unsigned)w, (unsigned)h);
        return;
    }
    XFillRectangle(g.dpy, g.mask, g.mask_gc, x + r, y, (unsigned)(w - 2 * r), (unsigned)h);
    XFillRectangle(g.dpy, g.mask, g.mask_gc, x, y + r, (unsigned)w, (unsigned)(h - 2 * r));
    XFillArc(g.dpy, g.mask, g.mask_gc, x, y, (unsigned)(2 * r), (unsigned)(2 * r), 0, 360 * 64);
    XFillArc(g.dpy, g.mask, g.mask_gc, x + w - 2 * r, y, (unsigned)(2 * r), (unsigned)(2 * r), 0, 360 * 64);
    XFillArc(g.dpy, g.mask, g.mask_gc, x, y + h - 2 * r, (unsigned)(2 * r), (unsigned)(2 * r), 0, 360 * 64);
    XFillArc(g.dpy, g.mask, g.mask_gc, x + w - 2 * r, y + h - 2 * r, (unsigned)(2 * r), (unsigned)(2 * r), 0, 360 * 64);
}

static void build_shelf_mask(void)
{
    XSetForeground(g.dpy, g.mask_gc, 0);
    XFillRectangle(g.dpy, g.mask, g.mask_gc, 0, 0, (unsigned)g.win_w, (unsigned)g.win_h);
    XSetForeground(g.dpy, g.mask_gc, 1);

    /* An X shape mask is 1 bit, so clipping to an integer rounded rectangle
     * makes the shelf corners stair-step.  Instead, include every pixel the
     * anti-aliased Cairo shelf touches: its partial coverage then blends into
     * the captured backdrop inside the mask, keeping the corners smooth
     * without a compositor. */
    if (g.shelf_surf &&
        cairo_image_surface_get_format(g.shelf_surf) == CAIRO_FORMAT_ARGB32 &&
        fabs(g.shelf_surf_w - g.shelf_w) <= 0.05) {
        int iw = cairo_image_surface_get_width(g.shelf_surf);
        int ih = cairo_image_surface_get_height(g.shelf_surf);
        double raw_x = (g.sw - g.shelf_w) * 0.5 - SHELF_AA_MARGIN;
        double raw_y = g.shelf_y - SHELF_AA_MARGIN;
        int ox = (int)floor(raw_x);
        int oy = (int)floor(raw_y);
        cairo_surface_flush(g.shelf_surf);
        const unsigned char *data = cairo_image_surface_get_data(g.shelf_surf);
        int stride = cairo_image_surface_get_stride(g.shelf_surf);
        if (data && iw > 0 && ih > 0) {
            for (int y = 0; y < ih; y++) {
                int wy = oy + y;
                if (wy < 0 || wy >= g.win_h)
                    continue;
                const uint32_t *row =
                    (const uint32_t *)(data + (size_t)y * stride);
                int run = -1;
                for (int x = 0; x <= iw; x++) {
                    int visible = 0;
                    if (x < iw) {
                        int wx = ox + x;
                        if (wx >= 0 && wx < g.win_w)
                            visible = (row[x] >> 24) != 0;
                    }
                    if (visible && run < 0) {
                        run = x;
                    } else if (!visible && run >= 0) {
                        int wx0 = ox + run;
                        int wx1 = ox + x;
                        if (wx0 < 0) wx0 = 0;
                        if (wx1 > g.win_w) wx1 = g.win_w;
                        if (wx1 > wx0)
                            XFillRectangle(g.dpy, g.mask, g.mask_gc, wx0, wy,
                                           (unsigned)(wx1 - wx0), 1);
                        run = -1;
                    }
                }
            }
            return;
        }
    }

    double sx = (g.sw - g.shelf_w) * 0.5;
    int x = (int)floor(sx);
    int w = (int)ceil(g.shelf_w);
    int y = g.shelf_y;
    int h = g.cfg.shelf_height;
    if (x < 0) { w += x; x = 0; }
    if (x + w > g.win_w) w = g.win_w - x;
    if (y < 0) { h += y; y = 0; }
    if (y + h > g.win_h) h = g.win_h - y;
    if (w <= 0 || h <= 0)
        return;
    int r = (int)lround(shelf_radius());
    fill_round_rect_mask(x, y, w, h, r);
}

/* Clip the visible and input shapes to the rounded shelf silhouette.  Hover
 * uses the tight shape built by apply_hover_shapes() instead.  The shelf's
 * rounded corners let the real desktop show through live, even without a
 * compositor.  The window background pixmap is the back buffer, which means
 * areas newly exposed by a shape change are filled from the freshly rendered
 * frame rather than flashing black. */
static void apply_shape_common(void)
{
    s_hover_union_active = 0;
    build_shelf_mask();
    XShapeCombineMask(g.dpy, g.win, ShapeInput, 0, 0, g.mask, ShapeSet);
    apply_bounding_tight(g.mask);
}

static void mask_add_rect(XRectangle *r, int x, int y, int w, int h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g.win_w) w = g.win_w - x;
    if (y + h > g.win_h) h = g.win_h - y;
    if (w <= 0 || h <= 0)
        return;
    r->x = (short)x;
    r->y = (short)y;
    r->width = (unsigned short)w;
    r->height = (unsigned short)h;
}

/*
 * While hovered, the shelf itself is clipped to the same rounded silhouette
 * as the idle shape so live desktop pixels remain visible through its corners
 * and outside its edges.  Only the parts that actually draw above the shelf
 * (icons lifted by magnification and the tooltip) get extra opaque regions
 * backed by the hover capture.  Keeping the bounding shape tight avoids
 * freezing the entire 1280x127 window strip over animated content.
 */
static double app_bottom_for(const App *a, double size, double bounce);
static int tooltip_geometry(double *x, double *y, double *w, double *h);

static int collect_hover_icon_rects(XRectangle *rects, int max)
{
    int n = 0;
    for (int i = 0; i < g.napps && n < max; i++) {
        App *a = g.apps[i];
        if (a->size < 1.0 || !a->icon)
            continue;
        double bottom = app_bottom_for(a, a->size, a->bounce);
        double top = bottom - a->size;
        if (top >= g.shelf_y - 0.5)
            continue;
        int x0 = (int)floor(a->cx - a->size * 0.5) - 1;
        int x1 = (int)ceil(a->cx + a->size * 0.5) + 1;
        int y0 = (int)floor(top) - 1;
        int y1 = (int)ceil(bottom) + 1;
        mask_add_rect(&rects[n++], x0, y0, x1 - x0, y1 - y0);
    }
    return n;
}

static void fill_mask_rects(const XRectangle *rects, int n)
{
    if (n <= 0)
        return;
    XSetForeground(g.dpy, g.mask_gc, 1);
    for (int i = 0; i < n; i++) {
        XFillRectangle(g.dpy, g.mask, g.mask_gc, rects[i].x, rects[i].y,
                       rects[i].width, rects[i].height);
    }
}

/*
 * Add only the opaque pixels of a lifted icon above the shelf to the bounding
 * mask.  Using the icon's alpha silhouette instead of its rectangular bounds
 * lets the live desktop keep animating through transparent icon corners
 * while still preserving the anti-aliased edge over the hover capture.
 */
static void fill_icon_silhouette(const App *a)
{
    if (!a->icon || a->size < 1.0)
        return;
    double bottom = app_bottom_for(a, a->size, a->bounce);
    double top = bottom - a->size;
    double left = a->cx - a->size * 0.5;
    int y0 = (int)floor(top);
    int y1 = (int)ceil(bottom);
    if (y0 < 0) y0 = 0;
    if (y1 > g.shelf_y) y1 = g.shelf_y;
    if (y1 > g.win_h) y1 = g.win_h;
    int x0 = (int)floor(left);
    int x1 = (int)ceil(left + a->size);
    if (x0 < 0) x0 = 0;
    if (x1 > g.win_w) x1 = g.win_w;
    if (y0 >= y1 || x0 >= x1)
        return;

    if (cairo_image_surface_get_format(a->icon) != CAIRO_FORMAT_ARGB32) {
        XFillRectangle(g.dpy, g.mask, g.mask_gc, x0, y0,
                       (unsigned)(x1 - x0), (unsigned)(y1 - y0));
        return;
    }
    int iw = cairo_image_surface_get_width(a->icon);
    int ih = cairo_image_surface_get_height(a->icon);
    if (iw <= 0 || ih <= 0)
        return;
    cairo_surface_flush(a->icon);
    const unsigned char *data = cairo_image_surface_get_data(a->icon);
    int stride = cairo_image_surface_get_stride(a->icon);
    if (!data)
        return;

    for (int y = y0; y < y1; y++) {
        double sy = ((y + 0.5) - top) * (double)ih / a->size;
        int iy = (int)floor(sy);
        if (iy < 0) iy = 0;
        if (iy >= ih) iy = ih - 1;
        const uint32_t *row = (const uint32_t *)(data + (size_t)iy * stride);
        int run = -1;
        for (int x = x0; x <= x1; x++) {
            int opaque = 0;
            if (x < x1) {
                double sx = ((x + 0.5) - left) * (double)iw / a->size;
                int ix = (int)floor(sx);
                if (ix >= 0 && ix < iw)
                    opaque = ((row[ix] >> 24) & 0xff) > 8;
            }
            if (opaque && run < 0) {
                run = x;
            } else if (!opaque && run >= 0) {
                XFillRectangle(g.dpy, g.mask, g.mask_gc, run, y,
                               (unsigned)(x - run), 1);
                run = -1;
            }
        }
    }
}

/* Same idea for the tooltip pill: clip the bounding shape to its rendered
 * alpha silhouette so the desktop behind the transparent corners stays live. */
static void fill_tooltip_silhouette(double tx, double ty)
{
    if (!g.tip_surf ||
        cairo_image_surface_get_format(g.tip_surf) != CAIRO_FORMAT_ARGB32)
        return;
    int W = cairo_image_surface_get_width(g.tip_surf);
    int H = cairo_image_surface_get_height(g.tip_surf);
    if (W <= 0 || H <= 0)
        return;
    cairo_surface_flush(g.tip_surf);
    const unsigned char *data = cairo_image_surface_get_data(g.tip_surf);
    int stride = cairo_image_surface_get_stride(g.tip_surf);
    if (!data)
        return;
    int ox = (int)floor(tx);
    int oy = (int)floor(ty);
    for (int y = 0; y < H; y++) {
        int wy = oy + y;
        if (wy < 0 || wy >= g.win_h)
            continue;
        const uint32_t *row = (const uint32_t *)(data + (size_t)y * stride);
        int run = -1;
        for (int x = 0; x <= W; x++) {
            int opaque = 0;
            if (x < W) {
                int wx = ox + x;
                if (wx >= 0 && wx < g.win_w)
                    opaque = ((row[x] >> 24) & 0xff) > 8;
            }
            if (opaque && run < 0) {
                run = x;
            } else if (!opaque && run >= 0) {
                int wx0 = ox + run;
                int wx1 = ox + x;
                if (wx0 < 0) wx0 = 0;
                if (wx1 > g.win_w) wx1 = g.win_w;
                if (wx1 > wx0)
                    XFillRectangle(g.dpy, g.mask, g.mask_gc, wx0, wy,
                                   (unsigned)(wx1 - wx0), 1);
                run = -1;
            }
        }
    }
}

void render_apply_shape(int hover_bounding)
{
    /* Hover shapes are tight and updated per frame by present_frame(). */
    (void)hover_bounding;
    apply_shape_common();
}

static void apply_hover_shapes(void)
{
    build_shelf_mask();
    /* Lifted icons are part of the input region too, so moving the pointer up
     * onto a magnified icon keeps hover alive and lets clicks reach the icon
     * instead of falling through to the window behind the dock. */
    XRectangle icons[96];
    int ni = collect_hover_icon_rects(icons, 96);
    fill_mask_rects(icons, ni);
    XShapeCombineMask(g.dpy, g.win, ShapeInput, 0, 0, g.mask, ShapeSet);

    /* Bounding shape: shelf silhouette plus the actual alpha silhouettes of
     * lifted icons and the tooltip.  While the layout is animating, grow a
     * single union so silhouettes never shrink and uncover the window behind.
     * Once settled, tighten to the exact silhouette and paint the uncovered
     * pixels from the captured background so the window behind does not flash
     * black while it repaints. */
    build_shelf_mask();
    for (int i = 0; i < g.napps; i++)
        fill_icon_silhouette(g.apps[i]);
    double tx, ty, tw, th;
    if (tooltip_geometry(&tx, &ty, &tw, &th))
        fill_tooltip_silhouette(tx, ty);
    if (g.animating)
        apply_bounding_union();
    else
        apply_bounding_tight(g.mask);
}

/* Cache the last idle bounding box so unchanged frames do not poke the X
 * server's shape machinery (and never trigger needless expose work). */
static int s_idle_box_valid;
static int s_idle_bx, s_idle_by, s_idle_bw, s_idle_bh;

static void idle_box_now(int *bx, int *by, int *bw, int *bh)
{
    compute_box(g.shelf_w, bx, by, bw, bh);
    if (*bx < 0) { *bw += *bx; *bx = 0; }
    if (*by < 0) { *bh += *by; *by = 0; }
    if (*bx + *bw > g.win_w) *bw = g.win_w - *bx;
    if (*by + *bh > g.win_h) *bh = g.win_h - *by;
}

static void mark_idle_box_current(void)
{
    idle_box_now(&s_idle_bx, &s_idle_by, &s_idle_bw, &s_idle_bh);
    s_idle_box_valid = 1;
}

static void apply_idle_shape_cached(void)
{
    int bx, by, bw, bh;
    idle_box_now(&bx, &by, &bw, &bh);
    if (s_idle_box_valid && bx == s_idle_bx && by == s_idle_by &&
        bw == s_idle_bw && bh == s_idle_bh)
        return;
    apply_shape_common();
    s_idle_bx = bx;
    s_idle_by = by;
    s_idle_bw = bw;
    s_idle_bh = bh;
    s_idle_box_valid = 1;
}

/* ------------------------------------------------------------------ */
/* Targets, hit testing and hover state                               */
/* ------------------------------------------------------------------ */

void render_compute_targets(void)
{
    double base = g.cfg.icon_size, gap = g.cfg.gap, pad = g.cfg.pad;
    RightKind kinds[MAX_RIGHT_ITEMS];
    double widths[MAX_RIGHT_ITEMS];
    double right_total = 0;
    build_right_layout(kinds, widths, NULL, &right_total);

    int n = g.napps;
    double bw = 2.0 * pad + n * (base + gap) + right_total;
    double base_sx = (g.sw - bw) * 0.5;

    if (!g.hover_active || n == 0) {
        g.shelf_tw = bw;
        for (int i = 0; i < n; i++) {
            App *a = g.apps[i];
            a->tsize = base;
            a->tcx = base_sx + pad + i * (base + gap) + base * 0.5;
            if (a->animate_in) {
                a->cx = a->tcx;
                a->vcx = 0.0;
                a->size = 1.0;
                a->vsize = 0.0;
                a->animate_in = 0;
            }
        }
        clamp_shelf_values();
        return;
    }

    double centers[256];
    double sizes[256];
    if (n > 256)
        n = 256;
    for (int i = 0; i < n; i++) {
        sizes[i] = base;
        centers[i] = base_sx + pad + i * (base + gap) + base * 0.5;
    }

    double R = g.cfg.bump_radius * (base + gap);
    double amp = g.cfg.max_scale - 1.0;
    double total = bw;
    for (int iter = 0; iter < 6; iter++) {
        for (int i = 0; i < n; i++) {
            double u = fabs(g.hover_x - centers[i]) / R;
            double bump = 0.0;
            if (u < 1.0) {
                double c = cos(u * M_PI * 0.5);
                bump = c * c;
            }
            sizes[i] = base * (1.0 + amp * bump);
        }
        total = 2.0 * pad + n * gap + right_total;
        for (int i = 0; i < n; i++)
            total += sizes[i];
        double pen = (g.sw - total) * 0.5 + pad;
        for (int i = 0; i < n; i++) {
            centers[i] = pen + sizes[i] * 0.5;
            pen += sizes[i] + gap;
        }
    }

    g.shelf_tw = total;
    for (int i = 0; i < n; i++) {
        App *a = g.apps[i];
        a->tsize = sizes[i];
        a->tcx = centers[i];
        if (a->animate_in) {
            a->cx = a->tcx;
            a->vcx = 0.0;
            a->size = 1.0;
            a->vsize = 0.0;
            a->animate_in = 0;
        }
    }
    clamp_shelf_values();
}

/* Hover item based on the *target* layout, so tooltips update immediately. */
static void hover_from_targets(void)
{
    int app = -1;
    double best = 1e9;
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        double half = a->tsize * 0.5 + g.cfg.gap * 0.30;
        double dx = fabs(g.hover_x - a->tcx);
        if (dx <= half && dx < best) {
            best = dx;
            app = i;
        }
    }
    int ri = -1;
    if (app < 0) {
        RightKind kinds[MAX_RIGHT_ITEMS];
        double widths[MAX_RIGHT_ITEMS];
        double total = 0;
        int n = build_right_layout(kinds, widths, NULL, &total);
        double sx = (g.sw - g.shelf_tw) * 0.5;
        double x = sx + g.shelf_tw - g.cfg.pad - total;
        for (int i = 0; i < n; i++) {
            if ((kinds[i] == RIGHT_TRASH || kinds[i] == RIGHT_VOLUME || kinds[i] == RIGHT_CLOCK) &&
                g.hover_x >= x - 3 && g.hover_x <= x + widths[i] + 3) {
                ri = i;
                break;
            }
            x += widths[i] + g.cfg.gap;
        }
        /* If the shelf is still expanding, the cursor can temporarily sit outside
         * the target layout. Fall back to the right cluster's current geometry. */
        if (ri < 0 && total > 0) {
            double cur_sx = (g.sw - g.shelf_w) * 0.5;
            double cur_x = cur_sx + g.shelf_w - g.cfg.pad - total;
            for (int i = 0; i < n; i++) {
                if ((kinds[i] == RIGHT_TRASH || kinds[i] == RIGHT_VOLUME || kinds[i] == RIGHT_CLOCK) &&
                    g.hover_x >= cur_x - 3 && g.hover_x <= cur_x + widths[i] + 3) {
                    ri = i;
                    break;
                }
                cur_x += widths[i] + g.cfg.gap;
            }
        }
    }
    g.hover_app = app;
    g.hover_ri = ri;
}

void render_update_hover_target(void)
{
    hover_from_targets();
}

int hit_test_app(double x, double y)
{
    (void)y;
    int best = -1;
    double best_d = 1e9;
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        double half = a->size * 0.5 + g.cfg.gap * 0.32;
        double dx = fabs(x - a->cx);
        if (dx <= half && dx < best_d) {
            best_d = dx;
            best = i;
        }
    }
    return best;
}

int hit_test_right(double x, double y)
{
    if (y < g.shelf_y - 4 || y > g.shelf_y + g.cfg.shelf_height + 4)
        return -1;
    for (int i = 0; i < g.nritems; i++) {
        RightItem *it = &g.ritems[i];
        if (it->kind == RIGHT_TRASH || it->kind == RIGHT_VOLUME || it->kind == RIGHT_CLOCK) {
            if (x >= it->x - 4 && x <= it->x + it->w + 4)
                return i;
        }
    }
    return -1;
}

static double icon_bottom_offset(void)
{
    double b = g.cfg.icon_size * 0.26;
    if (b < 10.5) b = 10.5;
    if (b > 17.0) b = 17.0;
    return b;
}

static double base_icon_baseline(void)
{
    return g.shelf_y + g.cfg.shelf_height - icon_bottom_offset();
}

static double dot_center_y(void)
{
    return g.shelf_y + g.cfg.shelf_height - icon_bottom_offset() * 0.60;
}

static double app_bottom_for(const App *a, double size, double bounce)
{
    (void)a;
    double lift = (size - g.cfg.icon_size) * 0.32;
    return base_icon_baseline() - lift - bounce;
}

double app_icon_bottom(const App *a)
{
    return app_bottom_for(a, a->size, a->bounce);
}

double app_icon_top(const App *a)
{
    return app_bottom_for(a, a->size, a->bounce) - a->size;
}

/* ------------------------------------------------------------------ */
/* Right cluster icons                                                */
/* ------------------------------------------------------------------ */

static void volume_tooltip_text(char *buf, size_t n)
{
    if (!g.vol_known)
        snprintf(buf, n, "Volume");
    else if (g.vol_muted)
        snprintf(buf, n, "Volume (muted)");
    else
        snprintf(buf, n, "Volume %d%%", g.vol_percent);
}

static void draw_volume_glyph(cairo_t *cr, double cx, double cy, double size,
                              int muted, int percent, int known, double alpha)
{
    double sc = size / 24.0;
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_scale(cr, sc, sc);

    cairo_set_source_rgba(cr, 0.97, 0.98, 1.0, 0.95 * alpha);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    /* speaker body */
    cairo_move_to(cr, -10.2, -3.2);
    cairo_line_to(cr, -6.0, -3.2);
    cairo_line_to(cr, -1.2, -7.6);
    cairo_line_to(cr, -1.2, 7.6);
    cairo_line_to(cr, -6.0, 3.2);
    cairo_line_to(cr, -10.2, 3.2);
    cairo_close_path(cr);
    cairo_fill(cr);

    if (muted) {
        cairo_set_source_rgba(cr, 0.98, 0.55, 0.55, 0.95 * alpha);
        cairo_set_line_width(cr, 2.1);
        cairo_move_to(cr, 2.6, -4.2);
        cairo_line_to(cr, 9.8, 4.2);
        cairo_move_to(cr, 9.8, -4.2);
        cairo_line_to(cr, 2.6, 4.2);
        cairo_stroke(cr);
    } else {
        cairo_set_line_width(cr, 2.0);
        cairo_arc(cr, 0.5, 0, 5.6, -M_PI * 0.25, M_PI * 0.25);
        cairo_stroke(cr);
        if (!known || percent >= 35) {
            cairo_arc(cr, 0.5, 0, 10.0, -M_PI * 0.25, M_PI * 0.25);
            cairo_stroke(cr);
        }
    }
    cairo_restore(cr);
}

static void render_clock_cache(int w)
{
    char key[160];
    snprintf(key, sizeof(key), "%s|%s|%d", g.clock_time, g.clock_date, w);
    if (g.clock_surf && strcmp(key, g.clock_cache_key) == 0)
        return;
    if (g.clock_surf) {
        cairo_surface_destroy(g.clock_surf);
        g.clock_surf = NULL;
    }

    int W = w + 14;
    int H = 40;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    cairo_t *cr = cairo_create(s);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double time_px = w * 0.335;
    if (time_px < 11.5) time_px = 11.5;
    if (time_px > 16.0) time_px = 16.0;
    double date_px = w * 0.20;
    if (date_px < 7.4) date_px = 7.4;
    if (date_px > 9.6) date_px = 9.6;

    cairo_text_extents_t te;
    set_font(cr, time_px, 1);
    cairo_text_extents(cr, g.clock_time, &te);
    cairo_move_to(cr, W * 0.5 - te.x_bearing - te.width * 0.5, 16.5);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
    cairo_show_text(cr, g.clock_time);
    if (g.clock_date[0]) {
        set_font(cr, date_px, 1);
        cairo_text_extents(cr, g.clock_date, &te);
        cairo_move_to(cr, W * 0.5 - te.x_bearing - te.width * 0.5, 28.5);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.62);
        cairo_show_text(cr, g.clock_date);
    }
    cairo_destroy(cr);

    g.clock_surf = s;
    g.clock_cache_w = W;
    snprintf(g.clock_cache_key, sizeof(g.clock_cache_key), "%s", key);
}

static void draw_right_items(cairo_t *cr)
{
    for (int i = 0; i < g.nritems; i++) {
        RightItem *it = &g.ritems[i];
        int hovered = (g.hover_active && g.hover_ri == i);
        double cx = it->x + it->w * 0.5;
        double cy = g.shelf_y + g.cfg.shelf_height * 0.5 - 1.0;

        if (it->kind == RIGHT_SEP) {
            double x = floor(it->x) + 0.5;
            double m = g.cfg.shelf_height * 0.24;
            cairo_pattern_t *pat = cairo_pattern_create_linear(0, g.shelf_y + m, 0,
                                                               g.shelf_y + g.cfg.shelf_height - m);
            cairo_pattern_add_color_stop_rgba(pat, 0, 1, 1, 1, 0.06);
            cairo_pattern_add_color_stop_rgba(pat, 0.5, 1, 1, 1, 0.34);
            cairo_pattern_add_color_stop_rgba(pat, 1, 1, 1, 1, 0.06);
            cairo_set_source(cr, pat);
            cairo_set_line_width(cr, 1.1);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_move_to(cr, x, g.shelf_y + m);
            cairo_line_to(cr, x, g.shelf_y + g.cfg.shelf_height - m);
            cairo_stroke(cr);
            cairo_pattern_destroy(pat);
            continue;
        }
        if (it->kind == RIGHT_TRAY) {
            /* A subtle dark tile behind each embedded tray icon.  Non-composited
             * tray clients (nm-applet, Discord, ...) draw on opaque black
             * windows; the tile turns those squares into deliberate-looking
             * rounded buttons that blend with the glass shelf. */
            double half = g.cfg.tray_size * 0.5 + 2.0;
            double tcx = it->x + it->w * 0.5;
            double tcy = g.shelf_y + g.cfg.shelf_height * 0.5;
            cairo_pattern_t *tg = cairo_pattern_create_linear(0, tcy - half, 0, tcy + half);
            cairo_pattern_add_color_stop_rgba(tg, 0, 0.085, 0.10, 0.14, 0.95);
            cairo_pattern_add_color_stop_rgba(tg, 1, 0.025, 0.03, 0.048, 0.96);
            rr(cr, tcx - half, tcy - half, half * 2.0, half * 2.0, half * 0.62);
            cairo_set_source(cr, tg);
            cairo_fill_preserve(cr);
            cairo_pattern_destroy(tg);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            continue;
        }

        if (it->kind == RIGHT_TRASH) {
            double icon_size = it->w * 0.98;
            if (hovered) {
                double hw = it->w + 6, hh = it->w + 2;
                rr(cr, cx - hw * 0.5, cy - hh * 0.5, hw, hh, 10);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.115);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.13);
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);
                icon_size *= 1.07;
            }
            double px = cx - icon_size * 0.5, py = cy - icon_size * 0.5;
            cairo_save(cr);
            cairo_translate(cr, px, py);
            cairo_scale(cr, icon_size / g.icon_px, icon_size / g.icon_px);
            cairo_set_source_surface(cr, g.ico_trash, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
            cairo_paint(cr);
            cairo_restore(cr);
        } else if (it->kind == RIGHT_VOLUME) {
            double vsize = fmin(24.0, g.cfg.icon_size * 0.56);
            if (vsize < 16.0) vsize = 16.0;
            if (hovered) {
                double hh = vsize + 14.0;
                rr(cr, cx - it->w * 0.5 - 4, cy - hh * 0.5, it->w + 8, hh, 9);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.115);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.13);
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);
            }
            draw_volume_glyph(cr, cx, cy, vsize, g.vol_muted, g.vol_percent, g.vol_known, 1.0);
        } else if (it->kind == RIGHT_CLOCK) {
            if (hovered) {
                double hh = g.cfg.shelf_height * 0.66;
                rr(cr, cx - it->w * 0.5 - 2, cy - hh * 0.5, it->w + 4, hh, 9);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.085);
                cairo_fill(cr);
            }
            render_clock_cache((int)ceil(it->w));
            if (g.clock_surf) {
                cairo_set_source_surface(cr, g.clock_surf,
                                         cx - g.clock_cache_w * 0.5,
                                         g.shelf_y + g.cfg.shelf_height * 0.5 - 19.0);
                cairo_paint(cr);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Tooltip                                                            */
/* ------------------------------------------------------------------ */

static void render_tip_cache(void)
{
    if (g.tip_surf && strcmp(g.tip_cache_name, g.tip_name) == 0)
        return;
    if (g.tip_surf) {
        cairo_surface_destroy(g.tip_surf);
        g.tip_surf = NULL;
    }
    if (!g.tip_name[0])
        return;

    double tip_px = g.cfg.icon_size * 0.30;
    if (tip_px < 10.0) tip_px = 10.0;
    if (tip_px > 13.0) tip_px = 13.0;

    /* Measure the label on a scratch surface. */
    cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 4, 4);
    cairo_t *mcr = cairo_create(scratch);
    set_font(mcr, tip_px, 1);
    cairo_text_extents_t te;
    cairo_text_extents(mcr, g.tip_name, &te);
    cairo_destroy(mcr);
    cairo_surface_destroy(scratch);

    double pad_x = fmax(9.0, tip_px * 0.85);
    double pill_w = ceil(te.width + pad_x * 2.0);
    double pill_h = ceil(tip_px + 12.0);
    int W = (int)pill_w + 8;
    int H = (int)pill_h + 8;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    cairo_t *cr = cairo_create(s);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double px = 4.0, py = 2.0;
    rr(cr, px - 1.5, py - 1.0, pill_w + 3.0, pill_h + 3.5, pill_h * 0.46);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.22);
    cairo_fill(cr);
    rr(cr, px, py, pill_w, pill_h, pill_h * 0.42);
    cairo_set_source_rgba(cr, 0.075, 0.085, 0.115, 0.90);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.19);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    set_font(cr, tip_px, 1);
    cairo_move_to(cr, px + pill_w * 0.5 - te.x_bearing - te.width * 0.5,
                  py + pill_h * 0.5 - te.y_bearing - te.height * 0.5);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.97);
    cairo_show_text(cr, g.tip_name);
    cairo_destroy(cr);

    g.tip_surf = s;
    g.tip_cache_w = W;
    g.tip_cache_h = H;
    snprintf(g.tip_cache_name, sizeof(g.tip_cache_name), "%s", g.tip_name);
}

static int tooltip_geometry(double *x, double *y, double *w, double *h)
{
    if (g.tip_alpha <= 0.012 || !g.tip_name[0])
        return 0;
    render_tip_cache();
    if (!g.tip_surf)
        return 0;

    double W = g.tip_cache_w, H = g.tip_cache_h;
    double pill_h = H - 8.0;
    double tx = g.tip_cx - W * 0.5;
    if (tx + 4.0 < 2.0)
        tx = -2.0;
    if (tx + W - 4.0 > g.sw - 2.0)
        tx = g.sw - 2.0 - (W - 4.0);
    double ty = g.tip_bottom - pill_h - 2.0;
    if (ty < 0.0)
        ty = 0.0;
    double maxy = g.shelf_y - pill_h - 2.0;
    if (ty > maxy)
        ty = maxy;
    *x = tx;
    *y = ty;
    *w = W;
    *h = H;
    return 1;
}

static void draw_tooltip(cairo_t *cr)
{
    double x, y, W, H;
    if (!tooltip_geometry(&x, &y, &W, &H))
        return;
    cairo_set_source_surface(cr, g.tip_surf, x, y);
    cairo_paint_with_alpha(cr, g.tip_alpha);
}

/* ------------------------------------------------------------------ */
/* Frame rendering                                                    */
/* ------------------------------------------------------------------ */

static void copy_to_window(void)
{
    XCopyArea(g.dpy, g.back, g.win, g.gc, 0, 0, (unsigned)g.win_w, (unsigned)g.win_h, 0, 0);
}

void render_frame(double now)
{
    (void)now;
    if (!g.back_surf)
        return;

    cairo_t *cr = cairo_create(g.back_surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    int hover_bg_used = (s_render_hover && g.hover_bg);
    /* While the auto-hide slide is in progress the backdrop capture is kept
     * fixed to the screen (the window moves, not the world behind it). */
    int slide = (g.cfg.auto_hide && g.hide_pos > 0.0)
                    ? (int)lround(g.hide_pos) : 0;
    if (hover_bg_used) {
        /* While hovering (or while the overlay collapses), replay the live
         * screen capture taken at hover-enter time so lifted icons, the
         * tooltip and the anti-aliased shelf corners sit seamlessly over
         * whatever is behind the dock. */
        if (slide != 0) {
            cairo_set_source_rgb(cr, 0.09, 0.11, 0.15);
            cairo_paint(cr);
        }
        cairo_set_source_surface(cr, g.hover_bg, 0, -slide);
        cairo_paint(cr);
    } else {
        cairo_set_source_rgb(cr, 0.09, 0.11, 0.15);
        cairo_paint(cr);
    }
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    /* Restore the real background slice behind the shelf.  This is what the
     * transparent margin of the anti-aliased glass surface blends into.
     * A clean full-window capture already contains that screen content at the
     * right position, so don't paste the resting slice over it while sliding. */
    if (g.idle_bg && !(hover_bg_used && g.hover_bg_clean && slide != 0)) {
        if (!s_render_hover) {
            /* Idle/hide frames keep the whole captured slice screen-aligned
             * while the window slides down. */
            cairo_set_source_surface(cr, g.idle_bg, g.idle_bg_x,
                                     g.idle_bg_y - slide);
            cairo_rectangle(cr, g.idle_bg_x, g.idle_bg_y - slide,
                            g.idle_bg_w, g.idle_bg_h);
            cairo_fill(cr);
        } else if (g.hover_bg) {
            /* Hover frames already replay the live full-window capture, whose
             * rounded corners are live desktop pixels because the idle shape
             * no longer covers them.  Only erase the old shelf silhouette
             * captured in hover_bg, clipped to that rounded silhouette so no
             * stale corner rectangle is pasted back over the live desktop. */
            double ow = g.hover_bg_shelf_w;
            if (ow > 1.0) {
                double sx = (g.sw - ow) * 0.5;
                cairo_save(cr);
                rr(cr, floor(sx), g.shelf_y, ceil(ow), g.cfg.shelf_height,
                   (double)lround(shelf_radius()));
                cairo_clip(cr);
                cairo_set_source_surface(cr, g.idle_bg, g.idle_bg_x,
                                         g.idle_bg_y - slide);
                cairo_paint(cr);
                cairo_restore(cr);
            }
        }
    }

    if (!g.shelf_surf || fabs(g.shelf_surf_w - g.shelf_w) > 0.05)
        render_build_shelf();
    if (g.shelf_surf) {
        double raw_x = (g.sw - g.shelf_w) * 0.5 - SHELF_AA_MARGIN;
        double raw_y = g.shelf_y - SHELF_AA_MARGIN;
        cairo_set_source_surface(cr, g.shelf_surf, floor(raw_x), floor(raw_y));
        cairo_paint(cr);
    }

    /* application icons */
    double dot_d = g.cfg.dot_size;
    double dot_y = dot_center_y();
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        double size = a->size;
        if (size < 1.0 || !a->icon)
            continue;
        double bottom = app_bottom_for(a, size, a->bounce);
        double x = a->cx - size * 0.5;
        double y = bottom - size;

        cairo_save(cr);
        cairo_translate(cr, x, y);
        cairo_scale(cr, size / g.icon_px, size / g.icon_px);
        cairo_set_source_surface(cr, a->icon, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_restore(cr);

        double mix = a->dot_mix;
        if (mix > 0.008) {
            double act = a->active_mix;
            double alpha = mix * (0.50 + 0.45 * act);
            double r = dot_d * 0.5 * (1.0 + 0.12 * act);
            cairo_arc(cr, a->cx, dot_y, r, 0, 2 * M_PI);
            cairo_set_source_rgba(cr, 1, 1, 1, alpha);
            cairo_fill(cr);
        }
    }

    draw_right_items(cr);
    draw_tooltip(cr);

    cairo_destroy(cr);
    cairo_surface_flush(g.back_surf);
}

static void present_frame(int want_hover, double now)
{
    layout_update_right_items();
    tray_sync_positions();

    if (want_hover) {
        s_render_hover = 1;
        render_frame(now);
        /* Tighten the bounding shape to the rounded shelf plus only the
         * lifted-icon/tooltip regions currently drawn above it, tracking the
         * animation each frame.  Live desktop stays visible everywhere else. */
        apply_hover_shapes();
        s_idle_box_valid = 0;
        g.shape_hover = 1;
        copy_to_window();
    } else if (g.shape_hover) {
        if (g.cfg.auto_hide && g.hide_target > 0.5) {
            /* The dock is sliding away: trim to the rounded shelf shape first
             * and render a clean idle frame, so no stale hover backdrop or
             * exposed shelf corners can ghost while the window slides down. */
            apply_shape_common();
            mark_idle_box_current();
            g.shape_hover = 0;
            ensure_idle_bg();
            s_render_hover = 0;
            render_frame(now);
            copy_to_window();
        } else {
            /* Pointer left while the magnets were still settling: keep showing
             * the live captured backdrop while the shape shrinks, then trim. */
            s_render_hover = 1;
            render_frame(now);
            copy_to_window();
            apply_shape_common();
            mark_idle_box_current();
            g.shape_hover = 0;
        }
    } else {
        s_render_hover = 0;
        render_frame(now);
        apply_idle_shape_cached();
        copy_to_window();
    }

    /* Slide the whole shaped window for auto-hide / reveal.  Moving the window
     * moves its cached content as one unit, so there is no per-frame shape
     * clipping or redraw flicker. */
    int off = (int)lround(g.hide_pos);
    apply_window_offset(off);
    XFlush(g.dpy);
}

/* ------------------------------------------------------------------ */
/* Animation tick                                                     */
/* ------------------------------------------------------------------ */

static double bounce_at(double t)
{
    if (t < 0.0 || t > 0.95)
        return 0.0;
    /* Two decaying hops, like the classic Dock launch bounce. */
    double p = t / 0.95;
    double env = (1.0 - p);
    env *= env;
    double amp = g.cfg.icon_size * 0.36;
    if (amp < 12.0) amp = 12.0;
    return amp * fabs(sin(t * M_PI * 2.0 / 0.38)) * env;
}

void render_tick(double now)
{
    if (!g.animating)
        return;
    double dt = now - g.last_tick;
    if (dt <= 0.0001)
        dt = 1.0 / 60.0;
    if (dt > 0.033)
        dt = 0.033;
    g.last_tick = now;

    render_compute_targets();
    if (!g.hover_active && !g.shape_hover)
        ensure_idle_bg();

    const double K = g.cfg.stiffness;
    const double D = g.cfg.damping;
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        a->vsize += (K * (a->tsize - a->size) - D * a->vsize) * dt;
        a->size += a->vsize * dt;
        if (a->size < 1.0) { a->size = 1.0; a->vsize = 0.0; }
        a->vcx += (K * (a->tcx - a->cx) - D * a->vcx) * dt;
        a->cx += a->vcx * dt;

        if (a->launch_start >= 0.0) {
            double t = now - a->launch_start;
            if (t >= 0.95) {
                a->launch_start = -1.0;
                a->bounce = 0.0;
            } else {
                a->bounce = bounce_at(t);
            }
        }

        double kdot = 1.0 - exp(-dt * 16.0);
        a->dot_mix += ((double)a->target_running - a->dot_mix) * kdot;
        a->active_mix += ((double)a->target_active - a->active_mix) * kdot;
    }

    g.shelf_v += (K * (g.shelf_tw - g.shelf_w) - D * g.shelf_v) * dt;
    g.shelf_w += g.shelf_v * dt;
    clamp_shelf_values();

    /* Auto-hide slide (critically damped so it never overshoots off-screen). */
    if (g.cfg.auto_hide) {
        const double HK = 280.0, HD = 34.0;
        double hide_goal = g.hide_target * g.hidden_offset;
        g.hide_v += (HK * (hide_goal - g.hide_pos) - HD * g.hide_v) * dt;
        g.hide_pos += g.hide_v * dt;
        if (g.hide_pos < 0.0) {
            g.hide_pos = 0.0;
            if (g.hide_v < 0.0) g.hide_v = 0.0;
        }
        if (g.hide_pos > g.hidden_offset) {
            g.hide_pos = g.hidden_offset;
            if (g.hide_v > 0.0) g.hide_v = 0.0;
        }
    }

    /* Hover target & tooltip */
    int valid_tip = 0;
    if (g.hover_active) {
        hover_from_targets();
        if (g.hover_app >= 0 && g.hover_app < g.napps) {
            App *a = g.apps[g.hover_app];
            snprintf(g.tip_name, sizeof(g.tip_name), "%.48s", a->name ? a->name : "");
            g.tip_cx = a->tcx;
            g.tip_bottom = app_bottom_for(a, a->tsize, a->bounce) - a->tsize - 6.0;
            valid_tip = 1;
        } else if (g.hover_ri >= 0) {
            const RightItem *it = &g.ritems[g.hover_ri];
            double cx = it->x + it->w * 0.5;
            if (it->kind == RIGHT_TRASH) {
                snprintf(g.tip_name, sizeof(g.tip_name), "Trash");
                g.tip_cx = cx;
                g.tip_bottom = g.shelf_y - 6.0;
                valid_tip = 1;
            } else if (it->kind == RIGHT_VOLUME) {
                volume_tooltip_text(g.tip_name, sizeof(g.tip_name));
                g.tip_cx = cx;
                g.tip_bottom = g.shelf_y - 6.0;
                valid_tip = 1;
            } else if (it->kind == RIGHT_CLOCK) {
                snprintf(g.tip_name, sizeof(g.tip_name), "%s",
                         g.clock_tip[0] ? g.clock_tip : "Clock");
                g.tip_cx = cx;
                g.tip_bottom = g.shelf_y - 6.0;
                valid_tip = 1;
            }
        }
    }
    double tip_target = valid_tip ? 1.0 : 0.0;
    g.tip_alpha += (tip_target - g.tip_alpha) * (1.0 - exp(-dt * 20.0));

    /* Settled? */
    int settled = 1;
    for (int i = 0; i < g.napps && settled; i++) {
        App *a = g.apps[i];
        if (fabs(a->tsize - a->size) > 0.015 || fabs(a->vsize) > 0.035 ||
            fabs(a->tcx - a->cx) > 0.015 || fabs(a->vcx) > 0.035) {
            settled = 0;
        }
        if (a->launch_start >= 0.0)
            settled = 0;
        if (fabs((double)a->target_running - a->dot_mix) > 0.004 ||
            fabs((double)a->target_active - a->active_mix) > 0.004)
            settled = 0;
    }
    if (fabs(g.shelf_tw - g.shelf_w) > 0.02 || fabs(g.shelf_v) > 0.04)
        settled = 0;
    if (fabs(g.tip_alpha - tip_target) > 0.006)
        settled = 0;
    if (g.cfg.auto_hide &&
        (fabs(g.hide_target * g.hidden_offset - g.hide_pos) > 0.02 || fabs(g.hide_v) > 0.05))
        settled = 0;

    if (settled) {
        for (int i = 0; i < g.napps; i++) {
            App *a = g.apps[i];
            a->size = a->tsize;
            a->vsize = 0;
            a->cx = a->tcx;
            a->vcx = 0;
            a->bounce = 0;
            a->launch_start = -1.0;
            a->dot_mix = a->target_running;
            a->active_mix = a->target_active;
        }
        g.shelf_w = g.shelf_tw;
        g.shelf_v = 0;
        g.tip_alpha = tip_target;
        if (g.cfg.auto_hide) {
            g.hide_pos = g.hide_target * g.hidden_offset;
            g.hide_v = 0.0;
        }
        g.animating = 0;
    }

    int want_hover;
    if (g.hover_active) {
        want_hover = 1;
    } else if (g.shape_hover && !settled && g.hide_target < 0.5) {
        want_hover = 1; /* keep the live backdrop visible while icons shrink */
    } else {
        want_hover = 0;
    }

    present_frame(want_hover, now);
    /* Keep the pre-captured hover backdrop while the dock is still sliding
     * in, so the first pointer contact can hover immediately. */
    int reveal_in_progress = g.cfg.auto_hide && g.hide_target < 0.5 &&
                             g.hide_pos > 0.01;
    if (!g.shape_hover && !g.hover_active) {
        /* After a collapse (or during an idle slide/width change) make sure
         * the background slice used under the shelf corners is current.
         * Do this before freeing hover_bg: its clean full-window capture is
         * the safest source for newly exposed shelf sides right after a
         * hover shape collapses. */
        ensure_idle_bg();
    }
    if (!g.shape_hover && !want_hover && !reveal_in_progress) {
        backdrop_free_hover();
    }
    if (!g.shape_hover && !g.hover_active && settled)
        malloc_trim(0);
}

void render_force_redraw(void)
{
    layout_update_right_items();
    tray_sync_positions();
    int hover = (g.shape_hover || g.hover_active) && g.hover_bg;
    if (!hover)
        ensure_idle_bg();
    s_render_hover = hover;
    render_frame(mono_now());
    if (hover) {
        apply_hover_shapes();
        s_idle_box_valid = 0;
        g.shape_hover = 1;
    }
    copy_to_window();
    XFlush(g.dpy);
}

/*
 * End hover immediately and snap icons, shelf width and tooltip back to their
 * resting layout.  Used when an auto-hide starts so the shelf can slide away
 * as a clean idle frame; the next tick trims the bounding shape.
 */
void render_snap_to_idle(void)
{
    g.hover_active = 0;
    g.hover_app = -1;
    g.hover_ri = -1;
    g.hover_pending = 0;
    g.tip_alpha = 0.0;
    g.tip_name[0] = '\0';
    render_compute_targets(); /* hover_active is 0, so targets are the base layout */
    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        a->size = a->tsize;
        a->vsize = 0.0;
        a->cx = a->tcx;
        a->vcx = 0.0;
        a->bounce = 0.0;
        a->launch_start = -1.0;
    }
    g.shelf_w = g.shelf_tw;
    g.shelf_v = 0.0;
    if (g.back_surf) {
        ensure_idle_bg();
        /* Trim the hover overlay shape and present a clean idle frame right
         * away so the click/app-launch hide never shows a stale magnified
         * backdrop or tooltip for a frame. */
        present_frame(0, mono_now());
        if (!g.shape_hover)
            backdrop_free_hover();
    }
}

void cache_free(void)
{
    if (s_hover_union) { XFreePixmap(g.dpy, s_hover_union); s_hover_union = 0; }
    if (s_hover_union_gc) { XFreeGC(g.dpy, s_hover_union_gc); s_hover_union_gc = NULL; }
    s_hover_union_active = 0;
    if (s_idle_bg_px) { XFreePixmap(g.dpy, s_idle_bg_px); s_idle_bg_px = 0; }
    s_idle_bg_px_w = s_idle_bg_px_h = 0;
    free(s_applied_bits); s_applied_bits = NULL;
    free(s_old_bits); s_old_bits = NULL;
    free(s_new_bits); s_new_bits = NULL;
    s_bits_words = s_bits_rows = 0;
    s_applied_valid = s_applied_union = s_applied_off = 0;
    if (g.shelf_surf) { cairo_surface_destroy(g.shelf_surf); g.shelf_surf = NULL; }
    if (g.idle_bg) { cairo_surface_destroy(g.idle_bg); g.idle_bg = NULL; }
    backdrop_free_hover();
    if (g.back_surf) { cairo_surface_destroy(g.back_surf); g.back_surf = NULL; }
    if (g.ico_trash) { cairo_surface_destroy(g.ico_trash); g.ico_trash = NULL; }
    if (g.ico_launcher) { cairo_surface_destroy(g.ico_launcher); g.ico_launcher = NULL; }
    if (g.clock_surf) { cairo_surface_destroy(g.clock_surf); g.clock_surf = NULL; }
    if (g.tip_surf) { cairo_surface_destroy(g.tip_surf); g.tip_surf = NULL; }
}
