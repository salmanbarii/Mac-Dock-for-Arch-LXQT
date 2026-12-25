#include "macdock.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* .desktop parsing                                                   */
/* ------------------------------------------------------------------ */

static char *unescape_desktop_value(const char *v)
{
    size_t n = strlen(v);
    char *out = xmalloc(n + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (v[i] == '\\' && i + 1 < n) {
            char c = v[++i];
            switch (c) {
            case 's': out[j++] = ' '; break;
            case 'n': out[j++] = '\n'; break;
            case 't': out[j++] = '\t'; break;
            case 'r': out[j++] = '\r'; break;
            case '\\': out[j++] = '\\'; break;
            default:
                out[j++] = '\\';
                out[j++] = c;
                break;
            }
        } else {
            out[j++] = v[i];
        }
    }
    out[j] = '\0';
    return out;
}

/* Remove desktop field codes (%U, %f, %i, ...) from an Exec line. */
static char *expand_exec(const char *in)
{
    size_t n = strlen(in);
    char *out = xmalloc(n + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '%' && i + 1 < n) {
            char c = in[i + 1];
            if (c == '%') {
                out[j++] = '%';
                i++;
                continue;
            }
            if (strchr("fFuUdDnNickvm", c)) {
                i++;
                continue;
            }
        }
        out[j++] = in[i];
    }
    out[j] = '\0';
    char *t = trim_inplace(out);
    memmove(out, t, strlen(t) + 1);
    return out;
}

static char *derive_exe(const char *exec)
{
    if (!exec || !*exec)
        return NULL;
    char *copy = xstrdup(exec);
    char *save = NULL;
    char *tok = strtok_r(copy, " \t", &save);
    while (tok) {
        /* skip "env" and VAR=value prefixes */
        if (strcmp(tok, "env") == 0 || strchr(tok, '=') != NULL) {
            tok = strtok_r(NULL, " \t", &save);
            continue;
        }
        break;
    }
    char *res = NULL;
    if (tok) {
        size_t l = strlen(tok);
        if (l >= 2 && ((tok[0] == '"' && tok[l - 1] == '"') ||
                       (tok[0] == '\'' && tok[l - 1] == '\''))) {
            tok[l - 1] = '\0';
            tok++;
        }
        char *slash = strrchr(tok, '/');
        res = xstrdup(slash ? slash + 1 : tok);
        str_lower_inplace(res);
    }
    free(copy);
    return res;
}

static int parse_desktop_bool(const char *v)
{
    return str_ieq(v, "true") || str_ieq(v, "1") || str_ieq(v, "yes");
}

static DesktopEntry *parse_desktop_file(const char *path, const char *id)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return NULL;

    char *name = NULL, *exec = NULL, *icon = NULL, *wmclass = NULL, *type = NULL;
    int no_display = 0, hidden = 0;
    int in_main = 0;
    char line[4096];

    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
            line[--l] = '\0';
        char *s = line;
        while (*s && isspace((unsigned char)*s))
            s++;
        if (!*s || *s == '#')
            continue;
        if (*s == '[') {
            in_main = (strcmp(s, "[Desktop Entry]") == 0);
            continue;
        }
        if (!in_main)
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim_inplace(s);
        char *val = eq + 1;
        while (*val && isspace((unsigned char)*val))
            val++;
        if (strcmp(key, "Name") == 0 && !name) {
            name = unescape_desktop_value(val);
        } else if (strcmp(key, "Exec") == 0 && !exec) {
            char *raw = unescape_desktop_value(val);
            exec = expand_exec(raw);
            free(raw);
        } else if (strcmp(key, "Icon") == 0 && !icon) {
            icon = unescape_desktop_value(val);
        } else if (strcmp(key, "StartupWMClass") == 0 && !wmclass) {
            wmclass = unescape_desktop_value(val);
            str_lower_inplace(wmclass);
        } else if (strcmp(key, "Type") == 0 && !type) {
            type = xstrdup(val);
        } else if (strcmp(key, "NoDisplay") == 0) {
            no_display = parse_desktop_bool(val);
        } else if (strcmp(key, "Hidden") == 0) {
            hidden = parse_desktop_bool(val);
        }
    }
    fclose(f);

    int is_app = type && strcmp(type, "Application") == 0;
    free(type);
    if (!is_app || !name || !exec) {
        free(name);
        free(exec);
        free(icon);
        free(wmclass);
        return NULL;
    }

    DesktopEntry *e = xcalloc(1, sizeof(*e));
    e->id = xstrdup(id);
    e->name = name;
    e->exec = exec;
    e->icon = icon ? icon : xstrdup("");
    e->wmclass = wmclass;
    e->exe = derive_exe(exec);
    e->path = xstrdup(path);
    e->no_display = no_display;
    e->hidden = hidden;
    return e;
}

static void entry_free(DesktopEntry *e)
{
    if (!e)
        return;
    free(e->id);
    free(e->name);
    free(e->exec);
    free(e->icon);
    free(e->wmclass);
    free(e->exe);
    free(e->path);
    free(e);
}

static void entries_add(DesktopEntry *e)
{
    if (g.nentries == g.centries) {
        g.centries = g.centries ? g.centries * 2 : 64;
        g.entries = xrealloc(g.entries, sizeof(DesktopEntry *) * (size_t)g.centries);
    }
    g.entries[g.nentries++] = e;
}

static void scan_app_dir(const char *dir)
{
    if (!dir || !*dir)
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        size_t l = strlen(de->d_name);
        if (l <= 8 || strcmp(de->d_name + l - 8, ".desktop") != 0)
            continue;
        if (entry_find_by_id(de->d_name))
            continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        DesktopEntry *e = parse_desktop_file(path, de->d_name);
        if (e)
            entries_add(e);
    }
    closedir(d);
}

static int entry_cmp(const void *a, const void *b)
{
    const DesktopEntry *ea = *(const DesktopEntry *const *)a;
    const DesktopEntry *eb = *(const DesktopEntry *const *)b;
    return strcasecmp(ea->id, eb->id);
}

DesktopEntry *entry_find_by_id(const char *id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < g.nentries; i++) {
        if (str_ieq(g.entries[i]->id, id))
            return g.entries[i];
    }
    /* Allow the config to omit the .desktop suffix. */
    size_t l = strlen(id);
    if (l <= 8 || strcasecmp(id + l - 8, ".desktop") != 0) {
        char with_ext[512];
        snprintf(with_ext, sizeof(with_ext), "%s.desktop", id);
        for (int i = 0; i < g.nentries; i++) {
            if (str_ieq(g.entries[i]->id, with_ext))
                return g.entries[i];
        }
    }
    return NULL;
}

void entries_load(void)
{
    const char *home = getenv("HOME");
    if (!home)
        home = "";
    const char *xdg_data = getenv("XDG_DATA_HOME");
    char data_home[600];
    if (xdg_data && *xdg_data)
        snprintf(data_home, sizeof(data_home), "%s", xdg_data);
    else
        snprintf(data_home, sizeof(data_home), "%s/.local/share", home);

    char dir[700];
    snprintf(dir, sizeof(dir), "%s/applications", data_home);
    scan_app_dir(dir);
    scan_app_dir("/usr/local/share/applications");
    scan_app_dir("/usr/share/applications");
    scan_app_dir("/var/lib/flatpak/exports/share/applications");
    scan_app_dir("/var/lib/snapd/desktop/applications");

    if (g.nentries > 1)
        qsort(g.entries, (size_t)g.nentries, sizeof(DesktopEntry *), entry_cmp);
}

void entries_free(void)
{
    for (int i = 0; i < g.nentries; i++)
        entry_free(g.entries[i]);
    free(g.entries);
    g.entries = NULL;
    g.nentries = g.centries = 0;
}

/* ------------------------------------------------------------------ */
/* EWMH window helpers                                                */
/* ------------------------------------------------------------------ */

static unsigned char *get_prop(Window w, Atom prop, Atom type, int *format,
                               unsigned long *nitems)
{
    Atom actual = None;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    if (format)
        *format = 0;
    if (nitems)
        *nitems = 0;
    int rc = XGetWindowProperty(g.dpy, w, prop, 0, 2048, False, type, &actual,
                                &fmt, &n, &left, &data);
    if (rc != Success || actual == None || !data) {
        if (data)
            XFree(data);
        return NULL;
    }
    if (format)
        *format = fmt;
    if (nitems)
        *nitems = n;
    return data;
}

static Window *get_window_list(Atom prop, int *count)
{
    *count = 0;
    int fmt = 0;
    unsigned long n = 0;
    unsigned char *data = get_prop(g.root, prop, XA_WINDOW, &fmt, &n);
    if (!data || fmt != 32 || n == 0) {
        if (data)
            XFree(data);
        return NULL;
    }
    Window *wins = xmalloc(sizeof(Window) * n);
    memcpy(wins, data, sizeof(Window) * n);
    XFree(data);
    *count = (int)n;
    return wins;
}

static Atom *get_atom_list(Window w, Atom prop, int *count)
{
    *count = 0;
    int fmt = 0;
    unsigned long n = 0;
    unsigned char *data = get_prop(w, prop, XA_ATOM, &fmt, &n);
    if (!data || fmt != 32 || n == 0) {
        if (data)
            XFree(data);
        return NULL;
    }
    Atom *atoms = xmalloc(sizeof(Atom) * n);
    memcpy(atoms, data, sizeof(Atom) * n);
    XFree(data);
    *count = (int)n;
    return atoms;
}

static int atom_list_has(const Atom *list, int n, Atom a)
{
    for (int i = 0; i < n; i++)
        if (list[i] == a)
            return 1;
    return 0;
}

static int get_window_pid(Window w, long *pid)
{
    *pid = 0;
    int fmt = 0;
    unsigned long n = 0;
    unsigned char *data = get_prop(w, g.a_net_wm_pid, XA_CARDINAL, &fmt, &n);
    if (!data)
        return 0;
    int ok = (fmt == 32 && n >= 1);
    if (ok)
        *pid = (long)(*(unsigned long *)data);
    XFree(data);
    return ok;
}

static void get_window_class(Window w, char *out, size_t outsz)
{
    out[0] = '\0';
    XClassHint hint;
    memset(&hint, 0, sizeof(hint));
    if (XGetClassHint(g.dpy, w, &hint)) {
        const char *src = hint.res_class && *hint.res_class ? hint.res_class : hint.res_name;
        if (src) {
            snprintf(out, outsz, "%s", src);
            str_lower_inplace(out);
        }
        if (hint.res_name)
            XFree(hint.res_name);
        if (hint.res_class)
            XFree(hint.res_class);
    }
}

static void get_window_title(Window w, char *out, size_t outsz)
{
    out[0] = '\0';
    int fmt = 0;
    unsigned long n = 0;
    unsigned char *data = get_prop(w, g.a_net_wm_name, g.a_utf8_string, &fmt, &n);
    if (!data)
        data = get_prop(w, g.a_wm_name, XA_STRING, &fmt, &n);
    if (data) {
        snprintf(out, outsz, "%s", (char *)data);
        XFree(data);
    }
    /* collapse newlines/tabs */
    for (char *p = out; *p; p++) {
        if (*p == '\n' || *p == '\r' || *p == '\t')
            *p = ' ';
    }
}

static void read_proc_cmdline(long pid, char *out, size_t outsz)
{
    out[0] = '\0';
    if (pid <= 0)
        return;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    ssize_t n = read(fd, out, outsz - 1);
    close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }
    out[n] = '\0';
    for (ssize_t i = 0; i < n; i++)
        if (out[i] == '\0')
            out[i] = ' ';
}

/* Return basenames (lowercase) from a cmdline stored with spaces. */
static int cmdline_basenames(const char *cmdline, char names[][128], int max)
{
    int n = 0;
    if (!cmdline || !*cmdline)
        return 0;
    char *copy = xstrdup(cmdline);
    char *save = NULL;
    for (char *tok = strtok_r(copy, " ", &save); tok && n < max;
         tok = strtok_r(NULL, " ", &save)) {
        const char *slash = strrchr(tok, '/');
        const char *base = slash ? slash + 1 : tok;
        if (!*base)
            continue;
        snprintf(names[n], 128, "%s", base);
        str_lower_inplace(names[n]);
        n++;
    }
    free(copy);
    return n;
}

static int entry_score(const DesktopEntry *e, const char *cls,
                       char names[][128], int nnames)
{
    int score = 0;
    if (e->hidden || e->no_display)
        return 0;

    if (cls && *cls) {
        if (e->wmclass && *e->wmclass && str_ieq(e->wmclass, cls))
            score = 100;
        if (str_ieq(e->id, cls))
            score = score > 95 ? score : 95;
        char stem[512];
        snprintf(stem, sizeof(stem), "%s", e->id);
        size_t l = strlen(stem);
        if (l > 8 && strcasecmp(stem + l - 8, ".desktop") == 0)
            stem[l - 8] = '\0';
        if (str_ieq(stem, cls))
            score = score > 92 ? score : 92;
        if (e->exe && str_ieq(e->exe, cls))
            score = score > 72 ? score : 72;
    }
    if (e->exe) {
        for (int i = 0; i < nnames; i++) {
            if (str_ieq(e->exe, names[i])) {
                int s = 55;
                /* Prefer the primary entry over variants like qterminal-drop. */
                if (strstr(e->id, "-drop.desktop"))
                    s -= 4;
                if (s > score)
                    score = s;
                break;
            }
        }
    }
    return score;
}

static int entry_is_in_dock(const DesktopEntry *e)
{
    for (int i = 0; i < g.napps; i++)
        if (g.apps[i]->entry == e)
            return 1;
    return 0;
}

DesktopEntry *entry_for_window(const char *wmclass, const char *cmdline,
                               char **out_cmdline)
{
    char names[32][128];
    int nnames = cmdline_basenames(cmdline, names, 32);
    if (out_cmdline)
        *out_cmdline = NULL;

    DesktopEntry *best = NULL;
    int best_score = 0;
    for (int i = 0; i < g.nentries; i++) {
        DesktopEntry *e = g.entries[i];
        int s = entry_score(e, wmclass, names, nnames);
        if (s > best_score) {
            best = e;
            best_score = s;
        } else if (s == best_score && s > 0 && best && !entry_is_in_dock(best) &&
                   entry_is_in_dock(e)) {
            best = e;
        }
    }
    if (best_score < 40)
        return NULL;
    return best;
}

static int window_is_task(Window w)
{
    int nt = 0;
    Atom *types = get_atom_list(w, g.a_net_wm_window_type, &nt);
    int is_task = 1;
    if (types) {
        for (int i = 0; i < nt; i++) {
            Atom t = types[i];
            if (t == g.a_net_wm_window_type_desktop || t == g.a_net_wm_window_type_dock ||
                t == g.a_net_wm_window_type_toolbar || t == g.a_net_wm_window_type_menu ||
                t == g.a_net_wm_window_type_utility || t == g.a_net_wm_window_type_splash) {
                is_task = 0;
                break;
            }
        }
        free(types);
    }
    if (!is_task)
        return 0;

    int ns = 0;
    Atom *states = get_atom_list(w, g.a_net_wm_state, &ns);
    if (states) {
        if (atom_list_has(states, ns, g.a_net_wm_state_skip_taskbar))
            is_task = 0;
        free(states);
    }
    return is_task;
}

/* ------------------------------------------------------------------ */
/* App objects                                                        */
/* ------------------------------------------------------------------ */

static App *app_alloc(void)
{
    App *a = xcalloc(1, sizeof(*a));
    a->launch_start = -1.0;
    a->active_idx = -1;
    return a;
}

static void app_append(App *a)
{
    if (g.napps == g.capps) {
        g.capps = g.capps ? g.capps * 2 : 16;
        g.apps = xrealloc(g.apps, sizeof(App *) * (size_t)g.capps);
    }
    a->order = g.napps;
    g.apps[g.napps++] = a;
}

static void app_remove_at(int idx)
{
    if (idx < 0 || idx >= g.napps)
        return;
    app_free(g.apps[idx]);
    for (int i = idx; i < g.napps - 1; i++)
        g.apps[i] = g.apps[i + 1];
    g.napps--;
    if (g.hover_app == idx)
        g.hover_app = -1;
    else if (g.hover_app > idx)
        g.hover_app--;
}

App *app_create_launcher(void)
{
    App *a = app_alloc();
    a->kind = APP_LAUNCHER;
    a->name = xstrdup("Applications");
    a->key = xstrdup("__launcher__");
    a->exec = xstrdup("lxqt-runner");
    a->pinned = 1;
    a->icon = g.ico_launcher; /* owned by g; not freed in app_free */
    return a;
}

App *app_create_pinned(DesktopEntry *e, int order)
{
    App *a = app_alloc();
    a->kind = APP_DESKTOP;
    a->entry = e;
    a->name = xstrdup(e->name);
    a->key = xstrdup(e->id);
    a->exec = xstrdup(e->exec);
    a->icon_name = xstrdup(e->icon);
    a->icon = icon_load_for_entry(e, g.icon_px);
    a->pinned = 1;
    a->order = order;
    return a;
}

App *app_create_dynamic(DesktopEntry *e, const char *key, int order)
{
    App *a = app_alloc();
    a->kind = e ? APP_DESKTOP : APP_ADHOC;
    a->animate_in = 1;
    a->entry = e;
    a->order = order;
    if (e) {
        a->name = xstrdup(e->name);
        a->key = xstrdup(e->id);
        a->exec = xstrdup(e->exec);
        a->icon_name = xstrdup(e->icon);
        a->icon = icon_load_for_entry(e, g.icon_px);
    } else {
        a->key = xstrdup(key ? key : "window");
        a->name = xstrdup(key && *key ? key : "Window");
        a->icon = icon_fallback(a->name, g.icon_px);
    }
    return a;
}

void app_free(App *a)
{
    if (!a)
        return;
    free(a->name);
    free(a->key);
    free(a->exec);
    free(a->icon_name);
    if (a->icon && a->kind != APP_LAUNCHER)
        cairo_surface_destroy(a->icon);
    free(a);
}

int apps_index_of(const App *a)
{
    for (int i = 0; i < g.napps; i++)
        if (g.apps[i] == a)
            return i;
    return -1;
}

void apps_init(void)
{
    g.ico_launcher = make_launcher_icon(g.icon_px);
    g.ico_trash = make_trash_icon(g.icon_px);

    if (g.cfg.show_launcher)
        app_append(app_create_launcher());

    for (int i = 0; i < g.cfg.npinned; i++) {
        DesktopEntry *e = entry_find_by_id(g.cfg.pinned[i]);
        if (!e) {
            fprintf(stderr, "macdock: pinned app '%s' was not found, skipping\n",
                    g.cfg.pinned[i]);
            continue;
        }
        if (e->hidden || e->no_display)
            fprintf(stderr, "macdock: warning: '%s' is hidden in its desktop file\n", e->id);
        app_append(app_create_pinned(e, g.napps));
    }
    g.npinned_fixed = g.napps;
}

static void prettify_class(const char *cls, char *out, size_t outsz)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", cls && *cls ? cls : "App");
    char *dot = strstr(tmp, ".desktop");
    if (dot)
        *dot = '\0';
    int start = 1;
    size_t j = 0;
    for (size_t i = 0; tmp[i] && j + 1 < outsz; i++) {
        char c = tmp[i];
        if (c == '-' || c == '_' || c == '.') {
            if (j > 0 && out[j - 1] != ' ')
                out[j++] = ' ';
            start = 1;
        } else {
            if (start && isalpha((unsigned char)c))
                c = (char)toupper((unsigned char)c);
            out[j++] = c;
            start = 0;
        }
    }
    while (j > 0 && out[j - 1] == ' ')
        j--;
    out[j] = '\0';
    if (!j)
        snprintf(out, outsz, "App");
}

static App *dynamic_app_for_window(const char *cls, DesktopEntry *e,
                                   const char *title, Window w, int *next_order)
{
    if (e) {
        for (int i = 0; i < g.napps; i++) {
            if (g.apps[i]->entry == e)
                return g.apps[i];
        }
        App *a = app_create_dynamic(e, e->id, (*next_order)++);
        app_append(a);
        return a;
    }

    char key[300];
    if (cls && *cls)
        snprintf(key, sizeof(key), "%s", cls);
    else
        snprintf(key, sizeof(key), "__win_%lx", (unsigned long)w);

    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        if (a->entry == NULL && a->kind == APP_ADHOC && str_ieq(a->key, key))
            return a;
    }

    char label[160];
    if (title && *title) {
        snprintf(label, sizeof(label), "%.70s", title);
    } else if (cls && *cls) {
        prettify_class(cls, label, sizeof(label));
    } else {
        snprintf(label, sizeof(label), "Window");
    }
    App *a = app_create_dynamic(NULL, key, (*next_order)++);
    free(a->name);
    a->name = xstrdup(label);
    if (a->icon)
        cairo_surface_destroy(a->icon);
    a->icon = icon_fallback(cls && *cls ? cls : label, g.icon_px);
    app_append(a);
    return a;
}

/*
 * Rebuild the window lists of every app from the EWMH client list.
 * Pinned apps stay in place; unpinned apps disappear when their last window
 * closes.
 */
void apps_sync_windows(int *out_layout_changed)
{
    if (out_layout_changed)
        *out_layout_changed = 1;

    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        a->nwin = 0;
        a->active_idx = -1;
        a->target_active = 0;
    }

    Window active = None;
    int afmt = 0;
    unsigned long an = 0;
    unsigned char *adata = get_prop(g.root, g.a_net_active_window, XA_WINDOW, &afmt, &an);
    if (adata) {
        if (afmt == 32 && an >= 1)
            active = *(Window *)adata;
        XFree(adata);
    }

    int nclients = 0;
    Window *clients = get_window_list(g.a_net_client_list, &nclients);
    int next_order = 1000;

    for (int i = 0; i < nclients; i++) {
        Window w = clients[i];
        if (w == g.win || !window_is_task(w))
            continue;

        char cls[256], title[512], cmdline[1024];
        get_window_class(w, cls, sizeof(cls));
        get_window_title(w, title, sizeof(title));
        long pid = 0;
        get_window_pid(w, &pid);
        read_proc_cmdline(pid, cmdline, sizeof(cmdline));

        DesktopEntry *e = entry_for_window(cls, cmdline, NULL);
        App *a = dynamic_app_for_window(cls, e, title, w, &next_order);
        if (a->nwin < MAX_APP_WINDOWS) {
            if (w == active)
                a->active_idx = a->nwin;
            a->wins[a->nwin++] = w;
        }
    }
    free(clients);

    /* Drop dynamic apps that no longer own a window. */
    for (int i = g.napps - 1; i >= g.npinned_fixed; i--) {
        if (g.apps[i]->nwin == 0)
            app_remove_at(i);
    }

    for (int i = 0; i < g.napps; i++) {
        App *a = g.apps[i];
        a->target_running = a->nwin > 0;
        a->target_active = a->active_idx >= 0;
    }
}

/* ------------------------------------------------------------------ */
/* Launching / activating                                             */
/* ------------------------------------------------------------------ */

static int spawn_detached(const char *cmd)
{
    if (!cmd || !*cmd)
        return -1;
    pid_t p = fork();
    if (p < 0)
        return -1;
    if (p == 0) {
        setsid();
        pid_t p2 = fork();
        if (p2 < 0)
            _exit(1);
        if (p2 > 0)
            _exit(0);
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

void apps_spawn(const char *cmd)
{
    spawn_detached(cmd);
}

void apps_launch(App *a)
{
    if (!a)
        return;
    a->launch_start = mono_now();
    if (a->kind == APP_LAUNCHER) {
        spawn_detached("lxqt-runner");
    } else if (a->exec && *a->exec) {
        spawn_detached(a->exec);
    }
}

void apps_activate(App *a, Time timestamp)
{
    if (!a)
        return;
    if (a->nwin <= 0) {
        apps_launch(a);
        return;
    }

    int idx = 0;
    if (a->nwin > 1) {
        idx = (a->active_idx >= 0) ? (a->active_idx + 1) % a->nwin : 0;
    } else if (a->active_idx == 0) {
        idx = 0; /* raise the already active window again */
    }
    Window w = a->wins[idx];
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = g.a_net_active_window;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = 2; /* pager / dock */
    ev.xclient.data.l[1] = (long)(timestamp ? timestamp : CurrentTime);
    ev.xclient.data.l[2] = 0;
    XSendEvent(g.dpy, g.root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(g.dpy);
}
