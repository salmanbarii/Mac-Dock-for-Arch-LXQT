#include "macdock.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small allocation / string helpers                                  */
/* ------------------------------------------------------------------ */

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "macdock: out of memory\n");
        abort();
    }
    return p;
}

void *xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) {
        fprintf(stderr, "macdock: out of memory\n");
        abort();
    }
    return p;
}

void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "macdock: out of memory\n");
        abort();
    }
    return q;
}

char *xstrdup(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *trim_inplace(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    return s;
}

int str_ieq(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

void str_lower_inplace(char *s)
{
    for (; s && *s; s++)
        *s = (char)tolower((unsigned char)*s);
}

double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                      */
/* ------------------------------------------------------------------ */

static void config_set_pinned(Config *c, const char *value)
{
    for (int i = 0; i < c->npinned; i++)
        free(c->pinned[i]);
    free(c->pinned);
    c->pinned = NULL;
    c->npinned = 0;

    if (!value || !*value)
        return;
    if (str_ieq(value, "none"))
        return;

    char *copy = xstrdup(value);
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = trim_inplace(tok);
        if (!*tok)
            continue;
        c->pinned = xrealloc(c->pinned, sizeof(char *) * (size_t)(c->npinned + 1));
        c->pinned[c->npinned++] = xstrdup(tok);
    }
    free(copy);
}

void config_defaults(Config *c)
{
    memset(c, 0, sizeof(*c));
    c->icon_size = 40;
    c->gap = 6;
    c->pad = 10;
    c->shelf_height = 62;
    c->bottom_gap = 5;
    c->shadow_top = 8;
    c->overflow_h = 52;
    c->shadow_side = 14;
    c->tray_size = 20;
    c->max_scale = 1.55;
    c->bump_radius = 2.15;
    c->stiffness = 430.0;
    c->damping = 34.0;
    c->dot_size = 3.6;
    c->clock_24h = 1;
    c->show_launcher = 1;
    c->enable_tray = 1;
    c->enable_clock = 1;
    c->enable_volume = 1;
    c->enable_trash = 1;
    c->auto_hide = 1;

    static const char *defaults[] = {
        "ai.opencode.desktop.desktop",
        "brave-browser.desktop",
        "fastclient.desktop",
        "discord.desktop",
        "ytm-rs.desktop",
        "pcmanfm-qt.desktop",
        "qterminal.desktop",
    };
    c->npinned = (int)(sizeof(defaults) / sizeof(defaults[0]));
    c->pinned = xcalloc((size_t)c->npinned, sizeof(char *));
    for (int i = 0; i < c->npinned; i++)
        c->pinned[i] = xstrdup(defaults[i]);
}

void config_free(Config *c)
{
    for (int i = 0; i < c->npinned; i++)
        free(c->pinned[i]);
    free(c->pinned);
    c->pinned = NULL;
    c->npinned = 0;
}

static int parse_bool(const char *v)
{
    return str_ieq(v, "1") || str_ieq(v, "true") || str_ieq(v, "yes") ||
           str_ieq(v, "on");
}

static void clamp_config(Config *c)
{
    if (c->icon_size < 28) c->icon_size = 28;
    if (c->icon_size > 96) c->icon_size = 96;
    if (c->gap < 0) c->gap = 0;
    if (c->gap > 40) c->gap = 40;
    if (c->pad < 4) c->pad = 4;
    if (c->pad > 48) c->pad = 48;
    if (c->shelf_height < 48) c->shelf_height = 48;
    if (c->shelf_height > 160) c->shelf_height = 160;
    if (c->shelf_height < c->icon_size) c->shelf_height = c->icon_size;
    if (c->bottom_gap < 0) c->bottom_gap = 0;
    if (c->bottom_gap > 40) c->bottom_gap = 40;
    if (c->shadow_top < 0) c->shadow_top = 0;
    if (c->shadow_top > 40) c->shadow_top = 40;
    if (c->shadow_side < 0) c->shadow_side = 0;
    if (c->shadow_side > 48) c->shadow_side = 48;
    if (c->overflow_h < 24) c->overflow_h = 24;
    if (c->overflow_h > 120) c->overflow_h = 120;
    if (c->tray_size < 16) c->tray_size = 16;
    if (c->tray_size > 40) c->tray_size = 40;
    if (c->max_scale < 1.0) c->max_scale = 1.0;
    if (c->max_scale > 2.2) c->max_scale = 2.2;
    if (c->bump_radius < 0.8) c->bump_radius = 0.8;
    if (c->bump_radius > 5.0) c->bump_radius = 5.0;
    if (c->stiffness < 80.0) c->stiffness = 80.0;
    if (c->stiffness > 1400.0) c->stiffness = 1400.0;
    if (c->damping < 8.0) c->damping = 8.0;
    if (c->damping > 100.0) c->damping = 100.0;
    if (c->dot_size < 2.0) c->dot_size = 2.0;
    if (c->dot_size > 8.0) c->dot_size = 8.0;
}

int config_load(Config *c, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;

    char line[2048];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *s = trim_inplace(line);
        if (!*s || *s == '#' || *s == ';' || *s == '[')
            continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "macdock: %s:%d: ignoring malformed line\n", path, lineno);
            continue;
        }
        *eq = '\0';
        char *key = trim_inplace(s);
        char *val = trim_inplace(eq + 1);
        if (str_ieq(key, "pinned") || str_ieq(key, "apps")) {
            config_set_pinned(c, val);
        } else if (str_ieq(key, "icon_size")) {
            c->icon_size = atoi(val);
        } else if (str_ieq(key, "gap")) {
            c->gap = atoi(val);
        } else if (str_ieq(key, "pad")) {
            c->pad = atoi(val);
        } else if (str_ieq(key, "shelf_height")) {
            c->shelf_height = atoi(val);
        } else if (str_ieq(key, "bottom_gap")) {
            c->bottom_gap = atoi(val);
        } else if (str_ieq(key, "shadow_top")) {
            c->shadow_top = atoi(val);
        } else if (str_ieq(key, "shadow_side")) {
            c->shadow_side = atoi(val);
        } else if (str_ieq(key, "overflow_height")) {
            c->overflow_h = atoi(val);
        } else if (str_ieq(key, "tray_size")) {
            c->tray_size = atoi(val);
        } else if (str_ieq(key, "max_scale")) {
            c->max_scale = atof(val);
        } else if (str_ieq(key, "bump_radius")) {
            c->bump_radius = atof(val);
        } else if (str_ieq(key, "stiffness")) {
            c->stiffness = atof(val);
        } else if (str_ieq(key, "damping")) {
            c->damping = atof(val);
        } else if (str_ieq(key, "dot_size")) {
            c->dot_size = atof(val);
        } else if (str_ieq(key, "clock_24h")) {
            c->clock_24h = parse_bool(val);
        } else if (str_ieq(key, "show_launcher")) {
            c->show_launcher = parse_bool(val);
        } else if (str_ieq(key, "enable_tray")) {
            c->enable_tray = parse_bool(val);
        } else if (str_ieq(key, "enable_clock")) {
            c->enable_clock = parse_bool(val);
        } else if (str_ieq(key, "enable_volume")) {
            c->enable_volume = parse_bool(val);
        } else if (str_ieq(key, "enable_trash")) {
            c->enable_trash = parse_bool(val);
        } else if (str_ieq(key, "auto_hide")) {
            c->auto_hide = parse_bool(val);
        } else {
            fprintf(stderr, "macdock: %s:%d: unknown option '%s'\n", path, lineno, key);
        }
    }
    fclose(f);
    clamp_config(c);
    return 0;
}

void config_print(const Config *c)
{
    printf("icon_size=%d\ngap=%d\npad=%d\nshelf_height=%d\nbottom_gap=%d\n"
           "shadow_top=%d\nshadow_side=%d\noverflow_height=%d\ntray_size=%d\n"
           "max_scale=%.2f\nbump_radius=%.2f\nstiffness=%.1f\ndamping=%.1f\n"
           "dot_size=%.2f\nclock_24h=%d\nshow_launcher=%d\nenable_tray=%d\n"
           "enable_clock=%d\nenable_volume=%d\nenable_trash=%d\nauto_hide=%d\npinned=",
           c->icon_size, c->gap, c->pad, c->shelf_height, c->bottom_gap,
           c->shadow_top, c->shadow_side, c->overflow_h, c->tray_size,
           c->max_scale, c->bump_radius, c->stiffness, c->damping,
           c->dot_size, c->clock_24h, c->show_launcher, c->enable_tray,
           c->enable_clock, c->enable_volume, c->enable_trash, c->auto_hide);
    for (int i = 0; i < c->npinned; i++)
        printf("%s%s", i ? "," : "", c->pinned[i]);
    printf("\n");
}
