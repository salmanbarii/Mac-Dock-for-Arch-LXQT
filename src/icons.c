#include "macdock.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ */
/* Cairo helpers                                                      */
/* ------------------------------------------------------------------ */

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

static cairo_surface_t *new_icon_surface(int px)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_t *cr = cairo_create(s);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_destroy(cr);
    return s;
}

static void add_tile_finish(cairo_t *cr, double px, double r, double border_alpha)
{
    /* inner top gloss */
    cairo_save(cr);
    rounded_rect(cr, 2.5, 2.5, px - 5, px - 5, r);
    cairo_set_line_width(cr, 1.2);
    cairo_set_source_rgba(cr, 1, 1, 1, border_alpha);
    cairo_stroke(cr);
    cairo_restore(cr);
    cairo_save(cr);
    rounded_rect(cr, px * 0.07, px * 0.055, px * 0.86, px * 0.40, r * 0.72);
    cairo_pattern_t *gloss = cairo_pattern_create_linear(0, px * 0.05, 0, px * 0.47);
    cairo_pattern_add_color_stop_rgba(gloss, 0, 1, 1, 1, 0.22);
    cairo_pattern_add_color_stop_rgba(gloss, 1, 1, 1, 1, 0.0);
    cairo_set_source(cr, gloss);
    cairo_fill(cr);
    cairo_pattern_destroy(gloss);
    cairo_restore(cr);
}

/* ------------------------------------------------------------------ */
/* PNG loading and lookup                                             */
/* ------------------------------------------------------------------ */

cairo_surface_t *icon_load_png_scaled(const char *path, int px)
{
    if (!path || px <= 0)
        return NULL;
    cairo_surface_t *src = cairo_image_surface_create_from_png(path);
    if (cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(src);
        return NULL;
    }
    int w = cairo_image_surface_get_width(src);
    int h = cairo_image_surface_get_height(src);
    if (w <= 0 || h <= 0) {
        cairo_surface_destroy(src);
        return NULL;
    }

    cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_t *cr = cairo_create(dst);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double sc = (double)px / (double)(w > h ? w : h);
    double dw = w * sc, dh = h * sc;
    cairo_translate(cr, (px - dw) * 0.5, (px - dh) * 0.5);
    cairo_scale(cr, sc, sc);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_pattern_t *pat = cairo_get_source(cr);
    cairo_pattern_set_filter(pat, CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(src);
    return dst;
}

static char *try_icon_in_dir(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.png", dir, name);
    if (access(path, R_OK) == 0)
        return xstrdup(path);
    return NULL;
}

char *icon_find_png(const char *icon_name)
{
    if (!icon_name || !*icon_name)
        return NULL;

    /* An explicit path (absolute or relative) wins. */
    if (strchr(icon_name, '/')) {
        if (access(icon_name, R_OK) == 0)
            return xstrdup(icon_name);
        return NULL;
    }

    char base[256];
    snprintf(base, sizeof(base), "%s", icon_name);
    size_t bl = strlen(base);
    if (bl > 4 && str_ieq(base + bl - 4, ".png"))
        base[bl - 4] = '\0';
    else if (bl > 5 && str_ieq(base + bl - 5, ".svg"))
        base[bl - 5] = '\0';

    const char *home = getenv("HOME");
    if (!home)
        home = "";

    const char *size_dirs[] = {"256x256", "128x128", "96x96", "64x64", "48x48", "32x32"};
    const char *subdirs[] = {"apps", "categories", "places", "status", "devices", "applets"};

    char dir[768];
    char *found = NULL;

    /* User icon directories first, then system hicolor, then Oxygen. */
    const char *prefixes[4];
    char user_icons[600], user_local[600];
    snprintf(user_icons, sizeof(user_icons), "%s/.icons", home);
    snprintf(user_local, sizeof(user_local), "%s/.local/share/icons", home);
    prefixes[0] = user_local;
    prefixes[1] = user_icons;
    prefixes[2] = "/usr/local/share/icons";
    prefixes[3] = "/usr/share/icons";

    for (int p = 0; p < 4 && !found; p++) {
        if (!*prefixes[p])
            continue;
        for (size_t s = 0; s < sizeof(size_dirs) / sizeof(size_dirs[0]) && !found; s++) {
            snprintf(dir, sizeof(dir), "%s/hicolor/%s/apps", prefixes[p], size_dirs[s]);
            found = try_icon_in_dir(dir, base);
        }
    }

    if (!found) {
        for (size_t s = 0; s < sizeof(size_dirs) / sizeof(size_dirs[0]) && !found; s++) {
            if (strcmp(size_dirs[s], "96x96") == 0)
                continue;
            for (size_t k = 0; k < sizeof(subdirs) / sizeof(subdirs[0]) && !found; k++) {
                snprintf(dir, sizeof(dir), "/usr/share/icons/oxygen/base/%s/%s",
                         size_dirs[s], subdirs[k]);
                found = try_icon_in_dir(dir, base);
            }
        }
    }

    if (!found) {
        for (size_t s = 0; s < sizeof(size_dirs) / sizeof(size_dirs[0]) && !found; s++) {
            snprintf(dir, sizeof(dir), "/usr/share/icons/Adwaita/%s/apps", size_dirs[s]);
            found = try_icon_in_dir(dir, base);
        }
    }

    if (!found) {
        snprintf(dir, sizeof(dir), "/usr/share/pixmaps");
        found = try_icon_in_dir(dir, base);
    }
    return found;
}

/* ------------------------------------------------------------------ */
/* Built-in vektor icons                                              */
/* ------------------------------------------------------------------ */

cairo_surface_t *make_launcher_icon(int px)
{
    cairo_surface_t *s = new_icon_surface(px);
    cairo_t *cr = cairo_create(s);
    double r = px * 0.235;

    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, px);
    cairo_pattern_add_color_stop_rgb(bg, 0, 0.985, 0.988, 1.0);
    cairo_pattern_add_color_stop_rgb(bg, 0.55, 0.90, 0.92, 0.965);
    cairo_pattern_add_color_stop_rgb(bg, 1, 0.79, 0.825, 0.895);
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_set_source(cr, bg);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(bg);
    cairo_set_line_width(cr, 1.2);
    cairo_set_source_rgba(cr, 0.35, 0.40, 0.52, 0.55);
    cairo_stroke(cr);

    static const double cols[9][6] = {
        {0.30, 0.70, 1.00, 0.08, 0.42, 0.95}, /* blue   */
        {0.42, 0.90, 0.45, 0.10, 0.68, 0.31}, /* green  */
        {1.00, 0.78, 0.32, 1.00, 0.52, 0.12}, /* orange */
        {0.74, 0.53, 1.00, 0.47, 0.27, 0.93}, /* purple */
        {1.00, 0.53, 0.72, 0.94, 0.20, 0.51}, /* pink   */
        {0.32, 0.86, 0.95, 0.04, 0.63, 0.84}, /* cyan   */
        {1.00, 0.90, 0.38, 0.94, 0.67, 0.08}, /* yellow */
        {0.45, 0.52, 1.00, 0.24, 0.29, 0.88}, /* indigo */
        {1.00, 0.50, 0.42, 0.91, 0.22, 0.25}, /* red    */
    };

    double inner = px * 0.62;
    double gap = inner * 0.095;
    double tile = (inner - 2 * gap) / 3.0;
    double ox = (px - inner) * 0.5;
    double oy = (px - inner) * 0.5 + px * 0.006;
    double tr = tile * 0.31;

    for (int i = 0; i < 9; i++) {
        double x = ox + (i % 3) * (tile + gap);
        double y = oy + (i / 3) * (tile + gap);
        cairo_pattern_t *tile_grad = cairo_pattern_create_linear(0, y, 0, y + tile);
        cairo_pattern_add_color_stop_rgb(tile_grad, 0, cols[i][0], cols[i][1], cols[i][2]);
        cairo_pattern_add_color_stop_rgb(tile_grad, 1, cols[i][3], cols[i][4], cols[i][5]);
        rounded_rect(cr, x, y, tile, tile, tr);
        cairo_set_source(cr, tile_grad);
        cairo_fill(cr);
        cairo_pattern_destroy(tile_grad);

        cairo_pattern_t *hl = cairo_pattern_create_linear(0, y, 0, y + tile * 0.55);
        cairo_pattern_add_color_stop_rgba(hl, 0, 1, 1, 1, 0.40);
        cairo_pattern_add_color_stop_rgba(hl, 1, 1, 1, 1, 0.0);
        rounded_rect(cr, x + tile * 0.10, y + tile * 0.07, tile * 0.80, tile * 0.42, tr * 0.6);
        cairo_set_source(cr, hl);
        cairo_fill(cr);
        cairo_pattern_destroy(hl);
    }
    add_tile_finish(cr, px, r, 0.65);
    cairo_destroy(cr);
    return s;
}

cairo_surface_t *make_trash_icon(int px)
{
    cairo_surface_t *s = new_icon_surface(px);
    cairo_t *cr = cairo_create(s);
    double r = px * 0.235;

    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, px);
    cairo_pattern_add_color_stop_rgb(bg, 0, 0.93, 0.955, 0.99);
    cairo_pattern_add_color_stop_rgb(bg, 0.55, 0.77, 0.82, 0.91);
    cairo_pattern_add_color_stop_rgb(bg, 1, 0.58, 0.655, 0.79);
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_set_source(cr, bg);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(bg);
    cairo_set_line_width(cr, 1.2);
    cairo_set_source_rgba(cr, 0.20, 0.26, 0.38, 0.55);
    cairo_stroke(cr);

    /* soft floor shadow */
    cairo_save(cr);
    cairo_translate(cr, px * 0.5, px * 0.83);
    cairo_scale(cr, 1.0, 0.26);
    cairo_arc(cr, 0, 0, px * 0.25, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 0.10, 0.15, 0.25, 0.22);
    cairo_fill(cr);
    cairo_restore(cr);

    /* handle */
    cairo_set_line_width(cr, px * 0.050);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, 0.28, 0.35, 0.48, 1.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, px * 0.5, px * 0.255, px * 0.095, M_PI * 1.08, M_PI * 1.92);
    cairo_stroke(cr);

    /* lid */
    cairo_pattern_t *lid = cairo_pattern_create_linear(0, px * 0.24, 0, px * 0.33);
    cairo_pattern_add_color_stop_rgb(lid, 0, 0.46, 0.54, 0.68);
    cairo_pattern_add_color_stop_rgb(lid, 1, 0.28, 0.35, 0.48);
    rounded_rect(cr, px * 0.22, px * 0.255, px * 0.56, px * 0.075, px * 0.035);
    cairo_set_source(cr, lid);
    cairo_fill(cr);
    cairo_pattern_destroy(lid);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
    rounded_rect(cr, px * 0.25, px * 0.263, px * 0.50, px * 0.018, px * 0.009);
    cairo_fill(cr);

    /* body (slightly tapered) */
    cairo_pattern_t *body = cairo_pattern_create_linear(0, px * 0.33, 0, px * 0.82);
    cairo_pattern_add_color_stop_rgb(body, 0, 0.52, 0.61, 0.76);
    cairo_pattern_add_color_stop_rgb(body, 0.6, 0.39, 0.47, 0.62);
    cairo_pattern_add_color_stop_rgb(body, 1, 0.27, 0.34, 0.48);
    cairo_move_to(cr, px * 0.30, px * 0.335);
    cairo_line_to(cr, px * 0.70, px * 0.335);
    cairo_line_to(cr, px * 0.655, px * 0.785);
    cairo_curve_to(cr, px * 0.65, px * 0.815, px * 0.625, px * 0.83, px * 0.59, px * 0.83);
    cairo_line_to(cr, px * 0.41, px * 0.83);
    cairo_curve_to(cr, px * 0.375, px * 0.83, px * 0.35, px * 0.815, px * 0.345, px * 0.785);
    cairo_close_path(cr);
    cairo_set_source(cr, body);
    cairo_fill(cr);
    cairo_pattern_destroy(body);

    /* body highlight strip */
    cairo_pattern_t *hl = cairo_pattern_create_linear(px * 0.34, 0, px * 0.5, 0);
    cairo_pattern_add_color_stop_rgba(hl, 0, 1, 1, 1, 0.0);
    cairo_pattern_add_color_stop_rgba(hl, 0.45, 1, 1, 1, 0.22);
    cairo_pattern_add_color_stop_rgba(hl, 1, 1, 1, 1, 0.0);
    cairo_rectangle(cr, px * 0.35, px * 0.36, px * 0.12, px * 0.42);
    cairo_set_source(cr, hl);
    cairo_fill(cr);
    cairo_pattern_destroy(hl);

    /* slots */
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, px * 0.036);
    cairo_set_source_rgba(cr, 0.86, 0.91, 0.98, 0.78);
    double sx[3] = {0.405, 0.5, 0.595};
    for (int i = 0; i < 3; i++) {
        cairo_move_to(cr, px * sx[i], px * 0.43);
        cairo_line_to(cr, px * sx[i] + (i - 1) * px * -0.012, px * 0.72);
        cairo_stroke(cr);
    }

    add_tile_finish(cr, px, r, 0.55);
    cairo_destroy(cr);
    return s;
}

cairo_surface_t *make_finder_icon(int px)
{
    cairo_surface_t *s = new_icon_surface(px);
    cairo_t *cr = cairo_create(s);
    double r = px * 0.235;

    cairo_save(cr);
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_clip(cr);

    /* left / right face */
    cairo_pattern_t *left = cairo_pattern_create_linear(0, 0, px * 0.5, px);
    cairo_pattern_add_color_stop_rgb(left, 0, 0.69, 0.90, 1.00);
    cairo_pattern_add_color_stop_rgb(left, 0.55, 0.36, 0.76, 1.00);
    cairo_pattern_add_color_stop_rgb(left, 1, 0.18, 0.56, 0.95);
    cairo_rectangle(cr, 0, 0, px * 0.5 + 0.5, px);
    cairo_set_source(cr, left);
    cairo_fill(cr);
    cairo_pattern_destroy(left);

    cairo_pattern_t *right = cairo_pattern_create_linear(px * 0.5, 0, px, px);
    cairo_pattern_add_color_stop_rgb(right, 0, 0.35, 0.75, 1.00);
    cairo_pattern_add_color_stop_rgb(right, 0.55, 0.15, 0.56, 0.97);
    cairo_pattern_add_color_stop_rgb(right, 1, 0.06, 0.36, 0.84);
    cairo_rectangle(cr, px * 0.5 - 0.5, 0, px * 0.5 + 0.5, px);
    cairo_set_source(cr, right);
    cairo_fill(cr);
    cairo_pattern_destroy(right);

    /* subtle top sheen */
    cairo_pattern_t *sheen = cairo_pattern_create_linear(0, 0, 0, px * 0.55);
    cairo_pattern_add_color_stop_rgba(sheen, 0, 1, 1, 1, 0.30);
    cairo_pattern_add_color_stop_rgba(sheen, 1, 1, 1, 1, 0.0);
    cairo_rectangle(cr, 0, 0, px, px * 0.55);
    cairo_set_source(cr, sheen);
    cairo_fill(cr);
    cairo_pattern_destroy(sheen);

    double navy_r = 0.055, navy_g = 0.16, navy_b = 0.34;

    /* centre nose / face split */
    cairo_set_source_rgba(cr, navy_r, navy_g, navy_b, 0.72);
    cairo_set_line_width(cr, px * 0.036);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, px * 0.5, px * 0.30);
    cairo_curve_to(cr, px * 0.455, px * 0.42, px * 0.455, px * 0.54, px * 0.5, px * 0.62);
    cairo_curve_to(cr, px * 0.545, px * 0.54, px * 0.545, px * 0.42, px * 0.5, px * 0.30);
    cairo_stroke(cr);

    /* eyes */
    cairo_set_source_rgba(cr, navy_r, navy_g, navy_b, 0.96);
    rounded_rect(cr, px * 0.305, px * 0.355, px * 0.068, px * 0.165, px * 0.034);
    cairo_fill(cr);
    rounded_rect(cr, px * 0.627, px * 0.355, px * 0.068, px * 0.165, px * 0.034);
    cairo_fill(cr);

    /* eye glints */
    cairo_set_source_rgba(cr, 1, 1, 1, 0.55);
    cairo_arc(cr, px * 0.331, px * 0.388, px * 0.012, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_arc(cr, px * 0.653, px * 0.388, px * 0.012, 0, 2 * M_PI);
    cairo_fill(cr);

    /* smile */
    cairo_set_source_rgba(cr, navy_r, navy_g, navy_b, 0.96);
    cairo_set_line_width(cr, px * 0.050);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, px * 0.295, px * 0.635);
    cairo_curve_to(cr, px * 0.35, px * 0.80, px * 0.65, px * 0.80, px * 0.705, px * 0.635);
    cairo_stroke(cr);
    cairo_restore(cr);

    /* border */
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_set_line_width(cr, 1.3);
    cairo_set_source_rgba(cr, 0.98, 0.99, 1.0, 0.55);
    cairo_stroke(cr);
    rounded_rect(cr, 1.4, 1.4, px - 2.8, px - 2.8, r + 0.5);
    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr, 0.05, 0.20, 0.42, 0.50);
    cairo_stroke(cr);

    cairo_destroy(cr);
    return s;
}

cairo_surface_t *make_terminal_icon(int px)
{
    cairo_surface_t *s = new_icon_surface(px);
    cairo_t *cr = cairo_create(s);
    double r = px * 0.235;

    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, px);
    cairo_pattern_add_color_stop_rgb(bg, 0, 0.245, 0.265, 0.32);
    cairo_pattern_add_color_stop_rgb(bg, 0.5, 0.12, 0.135, 0.175);
    cairo_pattern_add_color_stop_rgb(bg, 1, 0.045, 0.055, 0.08);
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_set_source(cr, bg);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(bg);
    cairo_set_line_width(cr, 1.3);
    cairo_set_source_rgba(cr, 0.56, 0.62, 0.75, 0.55);
    cairo_stroke(cr);

    /* mint chevron ">" */
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, px * 0.070);
    cairo_set_source_rgba(cr, 0.89, 0.96, 0.92, 0.97);
    cairo_move_to(cr, px * 0.255, px * 0.345);
    cairo_line_to(cr, px * 0.425, px * 0.50);
    cairo_line_to(cr, px * 0.255, px * 0.655);
    cairo_stroke(cr);

    /* green cursor block "_" */
    cairo_set_source_rgba(cr, 0.35, 0.94, 0.58, 0.98);
    rounded_rect(cr, px * 0.53, px * 0.605, px * 0.24, px * 0.070, px * 0.030);
    cairo_fill(cr);

    /* tiny glow under cursor */
    cairo_pattern_t *glow = cairo_pattern_create_radial(px * 0.65, px * 0.64, 0, px * 0.65, px * 0.64, px * 0.25);
    cairo_pattern_add_color_stop_rgba(glow, 0, 0.35, 0.94, 0.58, 0.22);
    cairo_pattern_add_color_stop_rgba(glow, 1, 0.35, 0.94, 0.58, 0.0);
    cairo_set_source(cr, glow);
    cairo_rectangle(cr, px * 0.35, px * 0.35, px * 0.60, px * 0.58);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);

    add_tile_finish(cr, px, r, 0.25);
    cairo_destroy(cr);
    return s;
}

/* ------------------------------------------------------------------ */
/* Fallback icon                                                      */
/* ------------------------------------------------------------------ */

cairo_surface_t *icon_fallback(const char *name, int px)
{
    cairo_surface_t *s = new_icon_surface(px);
    cairo_t *cr = cairo_create(s);
    double r = px * 0.235;

    static const double palette[][6] = {
        {0.36, 0.66, 0.98, 0.17, 0.38, 0.84},
        {0.60, 0.47, 0.96, 0.36, 0.22, 0.78},
        {0.98, 0.50, 0.62, 0.84, 0.20, 0.43},
        {0.98, 0.67, 0.32, 0.88, 0.40, 0.12},
        {0.25, 0.80, 0.69, 0.06, 0.55, 0.54},
        {0.47, 0.57, 0.96, 0.27, 0.31, 0.78},
        {0.94, 0.76, 0.26, 0.81, 0.49, 0.08},
    };
    unsigned hash = 5381;
    for (const char *p = name ? name : "app"; *p; p++)
        hash = hash * 33u + (unsigned char)*p;
    int pi = (int)(hash % (sizeof(palette) / sizeof(palette[0])));

    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, px);
    cairo_pattern_add_color_stop_rgb(bg, 0, palette[pi][0], palette[pi][1], palette[pi][2]);
    cairo_pattern_add_color_stop_rgb(bg, 1, palette[pi][3], palette[pi][4], palette[pi][5]);
    rounded_rect(cr, 2, 2, px - 4, px - 4, r);
    cairo_set_source(cr, bg);
    cairo_fill(cr);
    cairo_pattern_destroy(bg);

    char initials[3] = {0, 0, 0};
    if (name) {
        while (*name && isspace((unsigned char)*name))
            name++;
        if (*name) {
            initials[0] = (char)toupper((unsigned char)*name);
            const char *p = name + 1;
            while (*p && isspace((unsigned char)*p))
                p++;
            if (*p)
                initials[1] = (char)toupper((unsigned char)*p);
        }
    }
    if (!initials[0])
        strcpy(initials, "?");

    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, px * 0.40);
    cairo_text_extents_t te;
    cairo_text_extents(cr, initials, &te);
    cairo_move_to(cr, (px - te.width) * 0.5 - te.x_bearing,
                  (px - te.height) * 0.5 - te.y_bearing);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
    cairo_show_text(cr, initials);
    add_tile_finish(cr, px, r, 0.45);
    cairo_destroy(cr);
    return s;
}

/* ------------------------------------------------------------------ */
/* Entry icon resolution                                              */
/* ------------------------------------------------------------------ */

cairo_surface_t *icon_load_for_entry(DesktopEntry *e, int px)
{
    if (!e)
        return icon_fallback("app", px);

    /* Two built-ins get bespoke vector icons that fit the dock's theme. */
    if (str_ieq(e->id, "pcmanfm-qt.desktop") || str_ieq(e->icon, "pcmanfm-qt") ||
        str_ieq(e->icon, "system-file-manager"))
        return make_finder_icon(px);
    if (str_ieq(e->id, "qterminal.desktop") || str_ieq(e->icon, "qterminal"))
        return make_terminal_icon(px);

    if (e->icon && *e->icon) {
        char *path = icon_find_png(e->icon);
        if (path) {
            cairo_surface_t *s = icon_load_png_scaled(path, px);
            free(path);
            if (s)
                return s;
        }
    }

    /* A few common aliases when the primary icon only exists as SVG. */
    static const char *aliases[][2] = {
        {"system-file-manager", "system-file-manager"},
        {"utilities-terminal", "utilities-terminal"},
        {"preferences-system", "preferences-system"},
        {"org.gnome.Terminal", "utilities-terminal"},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (e->icon && str_ieq(e->icon, aliases[i][0])) {
            char *path = icon_find_png(aliases[i][1]);
            if (path) {
                cairo_surface_t *s = icon_load_png_scaled(path, px);
                free(path);
                if (s)
                    return s;
            }
        }
    }

    return icon_fallback(e->name ? e->name : e->id, px);
}
