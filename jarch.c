/*
 * jarch - a zen-styled package manager for Arch, Debian and Fedora.
 *
 * Wayland + cairo + Pango.  No X11, no GTK, no Qt.
 *
 *   make
 *   ./jarch
 *   ./jarch '#378484'        (optional accent override)
 *   ./jarch rainbow         (cycle the accent)
 *   ./jarch --page about
 *
 * jarch detects the native package manager (pacman, apt/dpkg or dnf/rpm),
 * reads the installed set plus the repository database (pacman -Slq,
 * apt-cache pkgnames, dnf list --available) into memory, filters it from the
 * search bar, and can install or remove packages and apply a full system
 * update.  Privileged actions run through pkexec (or directly when jarch is
 * root); their output is streamed into the console card at the bottom.
 *
 * The palette and typography follow ~/jtupdate/repos/jtsettings and
 * ~/JTLab/config.h: #030303 background, #404040 borders, #E8A03C amber
 * accent by default, #66B366 success green, and the Liberation font.
 * The accent is read from /etc/jt/accent.conf at startup and can still be
 * overridden from outside (launch arguments or JTLab over the control
 * socket).
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <pango/pangocairo.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "cursor-shape-client-protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define APP_NAME    "jarch"
#define APP_VERSION "1.0.0"

/* ------------------------------------------------------------------ */
/*  Look & feel                                                        */
/* ------------------------------------------------------------------ */

#define DESIGN_W 1080.0
#define DESIGN_H 720.0
static double WIN_W = DESIGN_W;
static double WIN_H = DESIGN_H;

#define MIN_W 668.0
#define MIN_H 432.0

#define SIDEBAR_W 252.0
#define HEADER_H  84.0
#define FOOTER_H  36.0

#define CONTENT_X (SIDEBAR_W + 36.0)
#define CONTENT_W (WIN_W - CONTENT_X - 36.0)

#define NAV_TOP   100.0
#define NAV_PITCH 41.0
#define NAV_BOX_H 38.0

#define SEARCH_Y 112.0
#define SEARCH_H 38.0
#define LIST_TOP 188.0
#define ROW_H    44.0

#define C_BG        0x030303
#define C_BG_TOP    0x070708
#define C_SIDEBAR   0x060607
#define C_FG        0xFFFFFF
#define C_DIM       0x8C8C8C
#define C_FAINT     0x5C5C5C
#define C_BORDER    0x404040
#define C_CARD      0x0F1011
#define C_CARD_TOP  0x131416
#define C_TRACK     0x1A1A1C
#define C_GREEN     0x66B366
#define C_RED       0xC45555

#define PI 3.14159265358979323846

#define R_(h) ((((h) >> 16) & 0xFF) / 255.0)
#define G_(h) ((((h) >> 8) & 0xFF) / 255.0)
#define B_(h) (((h) & 0xFF) / 255.0)

/* Pages */
enum {
    PAGE_PACKAGES,
    PAGE_UNINSTALL,
    PAGE_ABOUT,
    PAGE_COUNT
};

static const char *PAGE_NAMES[PAGE_COUNT] = {
    "Packages", "Uninstall", "About",
};

static const char *PAGE_SUBS[PAGE_COUNT] = {
    "Search the package database and apply system updates",
    "Remove software from this system",
    "Version, build and system information",
};

/* Hit kinds */
enum {
    HIT_NAV = 1,
    HIT_TITLE,
    HIT_UPDATE,
    HIT_SEARCH,
    HIT_ROW,
    HIT_REMOVE,
    HIT_INSTALL,
    HIT_CONSOLE_CLOSE,
    HIT_CONFIRM_OK,
    HIT_CONFIRM_CANCEL,
};

/* ------------------------------------------------------------------ */
/*  Application state (Wayland objects live in the backend section)    */
/* ------------------------------------------------------------------ */

typedef struct App App;

typedef struct {
    struct wl_buffer *wl;
    void *data;
    size_t size;
    int busy;
    App *app;
} FrameBuf;

struct App {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_manager;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct wp_cursor_shape_manager_v1 *cursor_mgr;
    struct wp_cursor_shape_device_v1 *cursor_dev;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_callback *frame_cb;

    int width, height;
    int configured;
    int dirty;
    int quit;
    int has_argb;

    FrameBuf buf;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    uint32_t pointer_serial;
    double pointer_x, pointer_y;
    double last_job_anim;

    /* Live control socket: JTLab pushes the wallpaper accent here. */
    int ctl_fd;
    int ctl_client_fd;
    int ctl_queued[8];
    int ctl_queued_count;
    char ctl_buf[256];
    size_t ctl_len;
    dev_t ctl_dev;
    ino_t ctl_ino;
};

static App *g_app;

typedef struct {
    int page;
    int hover;
    int pressed;
    double scroll[PAGE_COUNT];
    int search_focus;
} Ui;

static Ui g_ui;

/* ------------------------------------------------------------------ */
/*  Small helpers                                                      */
/* ------------------------------------------------------------------ */

static double mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double clampd(double v, double lo, double hi)
{
    if (!isfinite(v))
        return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

static void rgba(cairo_t *cr, unsigned hex, double a)
{
    cairo_set_source_rgba(cr, R_(hex), G_(hex), B_(hex), a);
}

static void rounded_rect(cairo_t *cr, double x, double y,
                         double w, double h, double r)
{
    double d = 2.0 * r;
    if (d > w) d = w;
    if (d > h) d = h;
    r = d / 2.0;

    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -PI / 2.0, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, PI / 2.0, PI);
    cairo_arc(cr, x + r, y + r, r, PI, 3.0 * PI / 2.0);
    cairo_close_path(cr);
}

static int command_exists(const char *cmd)
{
    const char *path = getenv("PATH");
    if (!path || !*path)
        path = "/usr/local/bin:/usr/bin:/bin";
    char *copy = strdup(path);
    if (!copy)
        return 0;
    char buf[1024];
    char *save = NULL;
    for (char *dir = strtok_r(copy, ":", &save); dir;
         dir = strtok_r(NULL, ":", &save)) {
        snprintf(buf, sizeof buf, "%s/%s", dir, cmd);
        if (access(buf, X_OK) == 0) {
            free(copy);
            return 1;
        }
    }
    free(copy);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Accent colour                                                      */
/* ------------------------------------------------------------------ */

static unsigned accent_rgb = 0xE8A03C;
static unsigned accent_hi_rgb = 0xF2B25C;
static unsigned accent_lo_rgb = 0xCE8A2F;
static unsigned on_accent_rgb = 0x14100A;
static unsigned accent_base_rgb = 0xE8A03C;
static int rainbow_mode = 0;
static double rainbow_start = 0.0;

#define C_ACCENT    accent_rgb
#define C_ACCENT_HI accent_hi_rgb
#define C_ACCENT_LO accent_lo_rgb
#define C_ON_ACCENT on_accent_rgb

static int accent_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int accent_parse(const char *s, unsigned *out)
{
    if (!s)
        return 0;
    if (*s == '#')
        s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    if (strlen(s) != 6)
        return 0;

    unsigned value = 0;
    for (int i = 0; i < 6; i++) {
        int nibble = accent_hex_nibble(s[i]);
        if (nibble < 0)
            return 0;
        value = (value << 4) | (unsigned)nibble;
    }
    *out = value;
    return 1;
}

static double accent_linear_channel(unsigned channel)
{
    double c = channel / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static double accent_luminance(unsigned rgb)
{
    return 0.2126 * accent_linear_channel((rgb >> 16) & 0xFF) +
           0.7152 * accent_linear_channel((rgb >> 8) & 0xFF) +
           0.0722 * accent_linear_channel(rgb & 0xFF);
}

static unsigned accent_ink(unsigned rgb)
{
    return accent_luminance(rgb) > 0.42 ? 0x14100A : 0xFFFFFF;
}

static unsigned accent_mix(unsigned rgb, unsigned toward, double amount)
{
    amount = clampd(amount, 0.0, 1.0);
    unsigned r = (unsigned)lround(((rgb >> 16) & 0xFF) * (1.0 - amount) +
                                  ((toward >> 16) & 0xFF) * amount);
    unsigned g = (unsigned)lround(((rgb >> 8) & 0xFF) * (1.0 - amount) +
                                  ((toward >> 8) & 0xFF) * amount);
    unsigned b = (unsigned)lround((rgb & 0xFF) * (1.0 - amount) +
                                  (toward & 0xFF) * amount);
    return (r << 16) | (g << 8) | b;
}

/* One full hue wheel every eight seconds. */
static unsigned rainbow_color(double t)
{
    double phase = fmod(t, 8.0);
    if (phase < 0.0)
        phase += 8.0;
    double h = phase * 0.75;
    int i = (int)h;
    double f = h - i;
    double q = 1.0 - f;
    double r = 0.0, g = 0.0, b = 0.0;
    switch (i) {
    case 0: r = 1.0; g = f;   b = 0.0; break;
    case 1: r = q;   g = 1.0; b = 0.0; break;
    case 2: r = 0.0; g = 1.0; b = f;   break;
    case 3: r = 0.0; g = q;   b = 1.0; break;
    case 4: r = f;   g = 0.0; b = 1.0; break;
    default:r = 1.0; g = 0.0; b = q;   break;
    }
    return ((unsigned)lround(r * 255.0) << 16) |
           ((unsigned)lround(g * 255.0) << 8) |
           (unsigned)lround(b * 255.0);
}

static void accent_apply(unsigned rgb)
{
    accent_rgb = rgb;
    accent_hi_rgb = accent_mix(rgb, 0xFFFFFF, 0.16);
    accent_lo_rgb = accent_mix(rgb, 0x000000, 0.14);
    on_accent_rgb = accent_ink(rgb);
}

static void accent_set(unsigned rgb)
{
    accent_base_rgb = rgb;
    accent_apply(rgb);
}

static void rainbow_set(int on, double t)
{
    int was_on = rainbow_mode;
    rainbow_mode = on ? 1 : 0;
    if (rainbow_mode) {
        if (!was_on) {
            accent_base_rgb = accent_rgb;
            rainbow_start = t;
            accent_apply(rainbow_color(0.0));
        }
    } else if (was_on) {
        accent_apply(accent_base_rgb);
    }
}

static int accent_tick(double t)
{
    if (!rainbow_mode)
        return 0;
    unsigned rgb = rainbow_color(t - rainbow_start);
    if (rgb == accent_rgb)
        return 0;
    accent_apply(rgb);
    return 1;
}

/* /etc/jt/accent.conf: either a bare color ("#RRGGBB") or "accent=#RRGGBB".
 * A '#' line that does not parse as a color is treated as a comment. */
static void accent_config_load(void)
{
    FILE *f = fopen("/etc/jt/accent.conf", "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        char *end = p + strlen(p);
        while (end > p && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        if (!strncasecmp(p, "accent=", 7)) {
            p += 7;
            while (*p == ' ' || *p == '\t')
                p++;
        }
        unsigned rgb;
        if (accent_parse(p, &rgb))
            accent_set(rgb);
    }
    fclose(f);
}

/* Strip a launch accent ('#RRGGBB', --accent COLOR) and "rainbow" args. */
static int accent_cli(int *argc, char **argv)
{
    for (int i = 1; i < *argc; i++) {
        const char *value = NULL;
        int consumed = 0;

        if (!strcmp(argv[i], "--rainbow") || !strcmp(argv[i], "rainbow")) {
            rainbow_set(1, mono_sec());
            for (int j = i; j + 1 < *argc; j++)
                argv[j] = argv[j + 1];
            (*argc)--;
            i--;
            continue;
        }

        if (!strcmp(argv[i], "--accent")) {
            if (i + 1 >= *argc) {
                fprintf(stderr, "%s: --accent requires a color\n", argv[0]);
                return 0;
            }
            value = argv[i + 1];
            consumed = 2;
        } else if (!strncmp(argv[i], "--accent=", 9)) {
            value = argv[i] + 9;
            consumed = 1;
        } else if (argv[i][0] == '#') {
            value = argv[i];
            consumed = 1;
        } else if (i == 1) {
            unsigned candidate;
            if (accent_parse(argv[i], &candidate)) {
                value = argv[i];
                consumed = 1;
            }
        }

        if (!value)
            continue;

        unsigned rgb;
        if (!accent_parse(value, &rgb)) {
            fprintf(stderr, "%s: invalid accent '%s' (expected #RRGGBB)\n",
                    argv[0], value);
            return 0;
        }
        if (rainbow_mode)
            rainbow_mode = 0;
        accent_set(rgb);

        for (int j = i; j + consumed < *argc; j++)
            argv[j] = argv[j + consumed];
        *argc -= consumed;
        i--;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Text                                                               */
/* ------------------------------------------------------------------ */

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

static char g_font_family[128] = "Monospace";

/* Font descriptions are immutable and reused for every string drawn at the
 * same size and weight. */
typedef struct {
    int key;
    PangoFontDescription *fd;
} FontEnt;

#define FONT_CACHE 64
static FontEnt g_fonts[FONT_CACHE];
static int g_font_count;

static PangoFontDescription *font_get(double size, int weight)
{
    int key = (int)lround(size * 10.0) * 10000 + weight;

    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].key == key)
            return g_fonts[i].fd;

    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, g_font_family);
    /* jtsettings sizes text in device units, not points, so the two apps
     * render the same text at the same pixel size. */
    pango_font_description_set_absolute_size(fd, size * PANGO_SCALE);
    pango_font_description_set_weight(fd, (PangoWeight)weight);

    if (g_font_count < FONT_CACHE) {
        g_fonts[g_font_count].key = key;
        g_fonts[g_font_count].fd = fd;
        g_font_count++;
    }
    return fd;
}

static void font_config_load(void)
{
    FILE *f = fopen("/etc/jt/fonts.conf", "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, "font=", 5))
            continue;
        p += 5;
        char *end = p + strlen(p);
        while (end > p && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
            *--end = '\0';
        if (*p)
            snprintf(g_font_family, sizeof g_font_family, "%s", p);
    }
    fclose(f);
}

static PangoLayout *layout_make(cairo_t *cr, const char *text, double size,
                                int weight, double spacing)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_text(l, text, -1);
    pango_layout_set_font_description(l, font_get(size, weight));

    if (spacing > 0.0) {
        PangoAttrList *attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs,
            pango_attr_letter_spacing_new((int)lround(spacing * PANGO_SCALE)));
        pango_layout_set_attributes(l, attrs);
        pango_attr_list_unref(attrs);
    }
    return l;
}

static double text_width(cairo_t *cr, const char *text, double size,
                         int weight, double spacing)
{
    if (!text || !*text)
        return 0.0;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double w = logical.width;
    g_object_unref(l);
    return w;
}

static double text_draw(cairo_t *cr, const char *text, double size, int weight,
                        unsigned hex, double alpha, double x, double y,
                        int align, double spacing)
{
    if (!text || !*text)
        return 0.0;

    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);

    double w = logical.width;
    if (align == ALIGN_CENTER)
        x -= w / 2.0;
    else if (align == ALIGN_RIGHT)
        x -= w;

    cairo_move_to(cr, x, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return w;
}

/* Draw text vertically centred on cy. */
static double text_draw_cy(cairo_t *cr, const char *text, double size,
                           int weight, unsigned hex, double alpha,
                           double x, double cy, int align, double spacing)
{
    if (!text || !*text)
        return 0.0;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);

    double w = logical.width;
    double tx = x;
    if (align == ALIGN_CENTER)
        tx -= w / 2.0;
    else if (align == ALIGN_RIGHT)
        tx -= w;

    cairo_move_to(cr, tx, cy - logical.height / 2.0);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return w;
}

/* Ellipsized text inside maxw.  x is the anchor for the requested align. */
static void text_draw_ellipsis(cairo_t *cr, const char *text, double size,
                               int weight, unsigned hex, double alpha,
                               double x, double y, double maxw, int align,
                               double spacing)
{
    if (!text || !*text)
        return;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double w = logical.width;
    if (w > maxw) {
        /* Only pay for the second shaping pass when it is actually needed. */
        pango_layout_set_width(l, (int)lround(maxw * PANGO_SCALE));
        pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
        pango_layout_get_pixel_extents(l, NULL, &logical);
        w = maxw;
    }
    double tx = x;
    if (align == ALIGN_CENTER)
        tx -= w / 2.0;
    else if (align == ALIGN_RIGHT)
        tx -= w;

    cairo_move_to(cr, tx, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
}

/* Word-wrapped text inside a fixed width.  Returns the height used. */
static double text_wrap(cairo_t *cr, const char *text, double size, int weight,
                        unsigned hex, double alpha, double x, double y,
                        double width, int max_lines)
{
    if (!text || !*text)
        return 0.0;

    PangoLayout *l = layout_make(cr, text, size, weight, 0.0);
    pango_layout_set_width(l, (int)lround(width * PANGO_SCALE));
    pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    pango_layout_set_height(l, max_lines > 0 ? -max_lines : -1);

    cairo_move_to(cr, x, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);

    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double h = logical.height;
    g_object_unref(l);
    return h;
}

/* ------------------------------------------------------------------ */
/*  Package backend                                                    */
/* ------------------------------------------------------------------ */

enum { PM_NONE, PM_PACMAN, PM_APT, PM_DNF };
static int g_pm = PM_NONE;
static char g_distro[128] = "Linux";

static void os_release_field(const char *field, char *out, size_t n)
{
    out[0] = '\0';
    FILE *f = fopen("/etc/os-release", "r");
    if (!f)
        return;
    char line[512];
    size_t fl = strlen(field);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, field, fl) || line[fl] != '=')
            continue;
        char *v = line + fl + 1;
        char *end = v + strlen(v);
        while (end > v && (end[-1] == '\n' || end[-1] == '\r'))
            *--end = '\0';
        if (*v == '"' || *v == '\'') {
            char q = *v++;
            end = v + strlen(v);
            if (end > v && end[-1] == q)
                end[-1] = '\0';
        }
        snprintf(out, n, "%s", v);
        break;
    }
    fclose(f);
}

static void pm_detect(void)
{
    char id[64];
    os_release_field("ID", id, sizeof id);
    os_release_field("PRETTY_NAME", g_distro, sizeof g_distro);
    if (!g_distro[0])
        snprintf(g_distro, sizeof g_distro, "Linux");

    if (command_exists("pacman")) {
        g_pm = PM_PACMAN;
    } else if (command_exists("dnf") &&
               (!strcmp(id, "fedora") || !strcmp(id, "rhel") ||
                !strcmp(id, "centos") || !strcmp(id, "rocky") ||
                !strcmp(id, "almalinux"))) {
        g_pm = PM_DNF;
    } else if (command_exists("apt-get") || command_exists("apt")) {
        g_pm = PM_APT;
    } else if (command_exists("dnf")) {
        g_pm = PM_DNF;
    } else if (command_exists("rpm")) {
        g_pm = PM_DNF;
    } else {
        g_pm = PM_NONE;
    }
}

static const char *pm_name(void)
{
    switch (g_pm) {
    case PM_PACMAN: return "pacman";
    case PM_APT:    return "apt";
    case PM_DNF:    return "dnf";
    default:        return "none";
    }
}

static const char *pm_list_cmd(void)
{
    switch (g_pm) {
    case PM_PACMAN:
        return "pacman -Q 2>/dev/null";
    case PM_APT:
        return "dpkg-query -W -f='${Package} ${Version}\\n' 2>/dev/null";
    case PM_DNF:
        return "rpm -qa --qf '%{NAME} %{VERSION}-%{RELEASE}\\n' 2>/dev/null";
    default:
        return "true";
    }
}

static const char *pm_avail_cmd(void)
{
    switch (g_pm) {
    case PM_PACMAN:
        return "pacman -Slq 2>/dev/null";
    case PM_APT:
        return "apt-cache pkgnames 2>/dev/null";
    case PM_DNF:
        return "dnf -q list --available 2>/dev/null";
    default:
        return NULL;
    }
}

static const char *priv_prefix(void)
{
    if (geteuid() == 0)
        return "";
    if (command_exists("pkexec"))
        return "pkexec ";
    if (getenv("SUDO_ASKPASS"))
        return "sudo -A ";
    return "";
}

static int priv_available(void)
{
    return geteuid() == 0 || command_exists("pkexec") ||
           getenv("SUDO_ASKPASS");
}

/* Shell-quote in into out. */
static void shell_quote(const char *in, char *out, size_t n)
{
    size_t o = 0;
    if (o + 1 < n)
        out[o++] = '\'';
    for (size_t i = 0; in[i] && o + 4 < n; i++) {
        if (in[i] == '\'') {
            out[o++] = '\'';
            out[o++] = '\\';
            out[o++] = '\'';
            out[o++] = '\'';
        } else {
            out[o++] = in[i];
        }
    }
    if (o + 1 < n)
        out[o++] = '\'';
    out[o] = '\0';
}

/* Package names are validated before they reach a shell. */
static int pkg_name_valid(const char *name)
{
    if (!name || !*name)
        return 0;
    for (const char *p = name; *p; p++) {
        if (!(isalnum((unsigned char)*p) || strchr("._+:@~-", *p)))
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Package database                                                   */
/* ------------------------------------------------------------------ */

#define PKG_NAME_MAX 256

typedef struct {
    char *name;
    char *version;
    int installed;
} Pkg;

static Pkg *g_pkgs;
static int g_pkg_count, g_pkg_cap;
static int *g_vis;
static int g_vis_cap, g_vis_count;
static char g_search[128];
static int g_search_cursor;

/* Enumerating the repository database can take seconds (dnf especially), so
 * it runs in a child process and its output is merged into g_pkgs as it
 * arrives. */
typedef struct {
    pid_t pid;
    int fd;
    int running;
    char **names;
    int count, cap;
    char partial[PKG_NAME_MAX];
    size_t partial_len;
} DbLoad;

static DbLoad g_db = { .fd = -1 };

static void pkg_push(const char *name, const char *ver, int installed)
{
    if (!name || !*name)
        return;
    if (g_pkg_count == g_pkg_cap) {
        g_pkg_cap = g_pkg_cap ? g_pkg_cap * 2 : 256;
        g_pkgs = realloc(g_pkgs, (size_t)g_pkg_cap * sizeof *g_pkgs);
        if (!g_pkgs) {
            g_pkg_cap = g_pkg_count = 0;
            return;
        }
    }
    g_pkgs[g_pkg_count].name = strdup(name);
    g_pkgs[g_pkg_count].version = strdup(ver && *ver ? ver : "-");
    g_pkgs[g_pkg_count].installed = installed;
    g_pkg_count++;
}

static int pkg_cmp(const void *a, const void *b)
{
    const Pkg *pa = a, *pb = b;
    return strcmp(pa->name, pb->name);
}

/* Binary search; g_pkgs must be sorted. */
static int pkg_find(const char *name)
{
    int lo = 0, hi = g_pkg_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int c = strcmp(g_pkgs[mid].name, name);
        if (c == 0)
            return mid;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

/* Sort by name and collapse duplicates, preferring the installed entry. */
static void pkg_sort_dedupe(void)
{
    qsort(g_pkgs, (size_t)g_pkg_count, sizeof *g_pkgs, pkg_cmp);
    int w = 0;
    for (int i = 0; i < g_pkg_count; i++) {
        if (w > 0 && !strcmp(g_pkgs[w - 1].name, g_pkgs[i].name)) {
            if (!g_pkgs[w - 1].installed && g_pkgs[i].installed) {
                free(g_pkgs[w - 1].name);
                free(g_pkgs[w - 1].version);
                g_pkgs[w - 1] = g_pkgs[i];
            } else {
                free(g_pkgs[i].name);
                free(g_pkgs[i].version);
            }
            continue;
        }
        g_pkgs[w++] = g_pkgs[i];
    }
    g_pkg_count = w;
}

/* Re-read the installed set and merge it into the repository list. */
static void pkg_sync_installed(void)
{
    Pkg *tmp = NULL;
    int tn = 0, tc = 0;

    FILE *f = popen(pm_list_cmd(), "r");
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, f)) >= 0) {
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
                line[--n] = '\0';
            char *sp = strchr(line, ' ');
            if (sp)
                *sp++ = '\0';
            if (!*line)
                continue;
            if (tn == tc) {
                tc = tc ? tc * 2 : 128;
                tmp = realloc(tmp, (size_t)tc * sizeof *tmp);
            }
            tmp[tn].name = strdup(line);
            tmp[tn].version = strdup(sp && *sp ? sp : "-");
            tmp[tn].installed = 1;
            tn++;
        }
        free(line);
        pclose(f);
    }

    for (int i = 0; i < g_pkg_count; i++)
        g_pkgs[i].installed = 0;

    /* Update in place first so g_pkgs stays sorted for pkg_find(); new
     * names are appended afterwards. */
    int missing = 0;
    for (int i = 0; i < tn; i++) {
        int idx = pkg_find(tmp[i].name);
        if (idx >= 0) {
            g_pkgs[idx].installed = 1;
            free(g_pkgs[idx].version);
            g_pkgs[idx].version = tmp[i].version;
            tmp[i].version = NULL;
            free(tmp[i].name);
            tmp[i].name = NULL;
        } else {
            tmp[missing++] = tmp[i];
        }
    }
    for (int i = 0; i < missing; i++) {
        pkg_push(tmp[i].name, tmp[i].version, 1);
        free(tmp[i].name);
        free(tmp[i].version);
    }
    free(tmp);

    pkg_sort_dedupe();
}

static int pkg_installed_count(void)
{
    int n = 0;
    for (int i = 0; i < g_pkg_count; i++)
        if (g_pkgs[i].installed)
            n++;
    return n;
}

/* ------------------------------------------------------------------ */
/*  Repository database (background load)                              */
/* ------------------------------------------------------------------ */

static void db_names_clear(void)
{
    for (int i = 0; i < g_db.count; i++)
        free(g_db.names[i]);
    g_db.count = 0;
    g_db.partial_len = 0;
}

/* "bash.x86_64" -> "bash": dnf list prints name.arch. */
static void db_name_normalize(char *name)
{
    static const char *const archs[] = {
        ".x86_64", ".i686", ".i386", ".aarch64", ".noarch", ".armv7hl",
        ".armv6hl", ".ppc64le", ".s390x", ".riscv64", ".src", ".x86",
    };
    size_t len = strlen(name);
    for (size_t i = 0; i < sizeof archs / sizeof archs[0]; i++) {
        size_t al = strlen(archs[i]);
        if (len > al && !strcmp(name + len - al, archs[i])) {
            name[len - al] = '\0';
            return;
        }
    }
}

static int db_name_is_header(const char *name)
{
    static const char *const headers[] = {
        "Available", "Installed", "Updating", "Obsoleting", "Last",
        "Repository", "Package", "Arch", "Version", "Release", "Size",
        "Repo", "Extra", "Metadata", "Dependencies", "Resolving",
    };
    for (size_t i = 0; i < sizeof headers / sizeof headers[0]; i++)
        if (!strcmp(name, headers[i]))
            return 1;
    return 0;
}

/* Take the first token of a database line. */
static void db_name_add(const char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;

    char name[PKG_NAME_MAX];
    size_t i = 0;
    while (line[i] && !isspace((unsigned char)line[i]) &&
           i + 1 < sizeof name) {
        name[i] = line[i];
        i++;
    }
    name[i] = '\0';
    if (!*name)
        return;

    db_name_normalize(name);
    if (db_name_is_header(name))
        return;

    if (g_db.count == g_db.cap) {
        g_db.cap = g_db.cap ? g_db.cap * 2 : 512;
        g_db.names = realloc(g_db.names,
                             (size_t)g_db.cap * sizeof *g_db.names);
        if (!g_db.names) {
            g_db.cap = 0;
            return;
        }
    }
    g_db.names[g_db.count++] = strdup(name);
}

static void db_load_start(void)
{
    db_names_clear();
    if (g_db.running)
        return;
    const char *cmd = pm_avail_cmd();
    if (!cmd)
        return;

    int fds[2];
    if (pipe(fds) != 0)
        return;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        if (fds[1] > STDERR_FILENO)
            close(fds[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    g_db.pid = pid;
    g_db.fd = fds[0];
    g_db.running = 1;
}

static void db_merge(void)
{
    for (int i = 0; i < g_db.count; i++)
        pkg_push(g_db.names[i], "-", 0);
    db_names_clear();
    pkg_sort_dedupe();
    g_ui.scroll[PAGE_PACKAGES] = 0.0;
    g_ui.scroll[PAGE_UNINSTALL] = 0.0;
}

static void db_read(void)
{
    if (!g_db.running || g_db.fd < 0)
        return;

    char buf[8192];
    for (int r = 0; r < 8; r++) {
        ssize_t n = read(g_db.fd, buf, sizeof buf);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                char c = buf[i];
                if (c == '\n' || c == '\r') {
                    g_db.partial[g_db.partial_len] = '\0';
                    db_name_add(g_db.partial);
                    g_db.partial_len = 0;
                } else if (g_db.partial_len + 1 < sizeof g_db.partial) {
                    g_db.partial[g_db.partial_len++] = c;
                }
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (g_db.partial_len) {
            g_db.partial[g_db.partial_len] = '\0';
            db_name_add(g_db.partial);
            g_db.partial_len = 0;
        }
        close(g_db.fd);
        g_db.fd = -1;
        waitpid(g_db.pid, NULL, 0);
        g_db.running = 0;
        db_merge();
        if (g_app)
            g_app->dirty = 1;
        return;
    }
}

static void pkg_filter(int installed_only)
{
    if (g_vis_cap < g_pkg_count) {
        g_vis_cap = g_pkg_count + 64;
        g_vis = realloc(g_vis, (size_t)g_vis_cap * sizeof *g_vis);
        if (!g_vis) {
            g_vis_cap = 0;
            g_vis_count = 0;
            return;
        }
    }
    const char *q = g_search;
    while (*q == ' ')
        q++;
    g_vis_count = 0;
    for (int i = 0; i < g_pkg_count; i++) {
        if (installed_only && !g_pkgs[i].installed)
            continue;
        if (!*q || strcasestr(g_pkgs[i].name, q))
            g_vis[g_vis_count++] = i;
    }
}

/* ------------------------------------------------------------------ */
/*  Background jobs (update / remove)                                   */
/* ------------------------------------------------------------------ */

#define JOB_KIND_UPDATE 1
#define JOB_KIND_REMOVE 2
#define JOB_KIND_INSTALL 3
#define LOG_CAP (192 * 1024)

typedef struct {
    pid_t pid;
    int fd;
    int running;
    int kind;
    char title[256];
    char target[PKG_NAME_MAX];
    char activity[192];
    double progress;        /* 0..1 while the manager reports (n/m), else -1 */
    char line[256];
    size_t line_len;
    char log[LOG_CAP];
    size_t len;
    unsigned gen;           /* bumped on every append; keys the log cache */
    int status;
    int finished;
} Job;

static Job g_job = { .fd = -1, .progress = -1.0 };

static void job_append(const char *s, size_t n)
{
    if (n >= LOG_CAP)
        n = LOG_CAP - 1;
    if (g_job.len + n > LOG_CAP - 1) {
        size_t drop = g_job.len + n - (LOG_CAP - 1);
        if (drop > g_job.len)
            drop = g_job.len;
        memmove(g_job.log, g_job.log + drop, g_job.len - drop);
        g_job.len -= drop;
    }
    memcpy(g_job.log + g_job.len, s, n);
    g_job.len += n;
    g_job.log[g_job.len] = '\0';
    g_job.gen++;
}

/* Human-readable result of the last job, shown in the console header and
 * appended to the log when the command exits. */
static void job_summary(char *out, size_t n)
{
    int ok = g_job.status == 0;
    switch (g_job.kind) {
    case JOB_KIND_UPDATE:
        snprintf(out, n, ok ? "System update finished"
                            : "System update failed");
        break;
    case JOB_KIND_INSTALL:
        if (ok)
            snprintf(out, n, "Installed %s", g_job.target);
        else
            snprintf(out, n, "Could not install %s", g_job.target);
        break;
    case JOB_KIND_REMOVE:
        if (ok)
            snprintf(out, n, "Removed %s", g_job.target);
        else
            snprintf(out, n, "Could not remove %s", g_job.target);
        break;
    default:
        snprintf(out, n, ok ? "Finished" : "Failed");
        break;
    }
}

/* Turn one line of package-manager output into the activity shown under the
 * console title, and pick up "(n/m)" counters for the progress bar. */
static void job_activity_line(const char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line)
        return;

    const char *body = line;
    if (body[0] == '[') {
        const char *close = strchr(body, ']');
        if (close) {
            body = close + 1;
            while (*body == ' ')
                body++;
        }
    }
    if (body[0] == '(') {
        const char *close = strchr(body, ')');
        if (close) {
            body = close + 1;
            while (*body == ' ')
                body++;
        }
    }

    int pkg_action = strstr(body, "installing") || strstr(body, "upgrading") ||
                     strstr(body, "removing") || strstr(body, "reinstalling") ||
                     strstr(body, "Installing") || strstr(body, "Upgrading") ||
                     strstr(body, "Removing");
    const char *paren = strchr(line, '(');
    if (paren && pkg_action) {
        int cur, total;
        if (sscanf(paren, "(%d/%d)", &cur, &total) == 2 && total > 0)
            g_job.progress = clampd((double)cur / (double)total, 0.0, 1.0);
    }

    char act[192];
    act[0] = '\0';

    if (!strncmp(line, ":: Retrieving packages", 22))
        snprintf(act, sizeof act, "Retrieving packages");
    else if (!strncmp(line, ":: Processing package changes", 29))
        snprintf(act, sizeof act, "Processing package changes");
    else if (!strncmp(line, ":: Running post-transaction hooks", 33))
        snprintf(act, sizeof act, "Running post-transaction hooks");
    else if (!strncmp(line, "downloading ", 12))
        snprintf(act, sizeof act, "Downloading %.150s", line + 12);
    else if (!strncmp(body, "installing ", 11))
        snprintf(act, sizeof act, "Installing %.150s", body + 11);
    else if (!strncmp(body, "upgrading ", 10))
        snprintf(act, sizeof act, "Upgrading %.150s", body + 10);
    else if (!strncmp(body, "reinstalling ", 13))
        snprintf(act, sizeof act, "Reinstalling %.150s", body + 13);
    else if (!strncmp(body, "removing ", 9))
        snprintf(act, sizeof act, "Removing %.150s", body + 9);
    else if (!strncmp(line, "Get:", 4)) {
        const char *p = line + 4;
        while (*p == ' ')
            p++;
        while (*p && *p != ' ')
            p++; /* skip the mirror URL */
        char tmp[160];
        snprintf(tmp, sizeof tmp, "%s", p);
        char *br = strchr(tmp, '[');
        if (br)
            *br = '\0';
        snprintf(act, sizeof act, "Downloading%s", tmp);
    } else if (!strncmp(line, "Unpacking ", 10))
        snprintf(act, sizeof act, "Unpacking %.150s", line + 10);
    else if (!strncmp(line, "Setting up ", 11))
        snprintf(act, sizeof act, "Setting up %.150s", line + 11);
    else if (!strncmp(line, "Preparing to unpack", 19))
        snprintf(act, sizeof act, "Preparing packages");
    else if (!strncmp(line, "Transaction Summary", 19))
        snprintf(act, sizeof act, "Transaction summary");
    else if (!strncmp(line, "Complete!", 9))
        snprintf(act, sizeof act, "Complete");
    else if (!strncmp(body, "Installing", 10) ||
             !strncmp(body, "Upgrading", 9) ||
             !strncmp(body, "Removing", 8) ||
             !strncmp(body, "Downloading", 11))
        snprintf(act, sizeof act, "%.150s", body);

    if (!act[0])
        return;

    size_t n = strlen(act);
    while (n > 0 && (act[n - 1] == ' ' || act[n - 1] == '.' ||
                     act[n - 1] == '\t'))
        act[--n] = '\0';
    if (act[0])
        snprintf(g_job.activity, sizeof g_job.activity, "%s", act);
}

static void job_activity_feed(const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\n' || c == '\r') {
            g_job.line[g_job.line_len] = '\0';
            job_activity_line(g_job.line);
            g_job.line_len = 0;
        } else if (g_job.line_len + 1 < sizeof g_job.line) {
            g_job.line[g_job.line_len++] = c;
        }
    }
}

static void job_message(int kind, const char *title, const char *msg)
{
    g_job.len = 0;
    g_job.log[0] = '\0';
    g_job.running = 0;
    g_job.finished = 1;
    g_job.status = 1;
    g_job.kind = kind;
    g_job.activity[0] = '\0';
    g_job.progress = -1.0;
    g_job.line_len = 0;
    snprintf(g_job.title, sizeof g_job.title, "%s", title);
    job_append(msg, strlen(msg));
    job_append("\n", 1);
}

static void job_start(int kind, const char *title, const char *cmd)
{
    if (g_job.running)
        return;

    g_job.len = 0;
    g_job.log[0] = '\0';
    g_job.status = 0;
    g_job.finished = 0;
    g_job.kind = kind;
    g_job.progress = -1.0;
    g_job.line_len = 0;
    g_job.target[0] = '\0';
    snprintf(g_job.activity, sizeof g_job.activity, "Starting...");
    snprintf(g_job.title, sizeof g_job.title, "%s", title);

    int fds[2];
    if (pipe(fds) != 0) {
        job_message(kind, title, "jarch: could not create pipe");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        job_message(kind, title, "jarch: could not fork");
        return;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        if (fds[1] > STDERR_FILENO)
            close(fds[1]);
        /* Give prompts EOF instead of a hang: a manager that wants input
         * fails visibly rather than waiting forever. */
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    g_job.pid = pid;
    g_job.fd = fds[0];
    g_job.running = 1;
    if (g_app)
        g_app->dirty = 1;
}

static void job_read(void)
{
    if (!g_job.running || g_job.fd < 0)
        return;

    char buf[4096];
    for (int i = 0; i < 16; i++) {
        ssize_t n = read(g_job.fd, buf, sizeof buf);
        if (n > 0) {
            job_append(buf, (size_t)n);
            job_activity_feed(buf, (size_t)n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        /* EOF or a read error: the command is done. */
        close(g_job.fd);
        g_job.fd = -1;
        int st = 0;
        waitpid(g_job.pid, &st, 0);
        g_job.running = 0;
        g_job.finished = 1;
        g_job.status = WIFEXITED(st) ? WEXITSTATUS(st)
                                    : 128 + WTERMSIG(st);

        if (g_job.line_len > 0) {
            g_job.line[g_job.line_len] = '\0';
            job_activity_line(g_job.line);
            g_job.line_len = 0;
        }

        /* Leave an explicit result in the log instead of going quiet. */
        char sum[256];
        job_summary(sum, sizeof sum);
        if (g_job.len > 0 && g_job.log[g_job.len - 1] != '\n')
            job_append("\n", 1);
        char tail[320];
        if (g_job.status)
            snprintf(tail, sizeof tail, "==> %s (exit %d)\n",
                     sum, g_job.status);
        else
            snprintf(tail, sizeof tail, "==> %s\n", sum);
        job_append(tail, strlen(tail));
        g_job.activity[0] = '\0';
        g_job.progress = -1.0;

        pkg_sync_installed();
        if (g_app)
            g_app->dirty = 1;
        return;
    }
}

#define APT_DPKG_OPTS \
    "-o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold"

static void job_update(void)
{
    if (g_job.running)
        return;
    if (!priv_available()) {
        job_message(JOB_KIND_UPDATE, "Update",
                    "jarch: no graphical privilege escalation found.\n"
                    "Install polkit/pkexec, or run jarch as root.");
        return;
    }

    const char *priv = priv_prefix();
    char cmd[512];
    switch (g_pm) {
    case PM_PACMAN:
        snprintf(cmd, sizeof cmd, "%spacman -Syu --noconfirm", priv);
        break;
    case PM_APT:
        snprintf(cmd, sizeof cmd,
                 "%senv DEBIAN_FRONTEND=noninteractive sh -c "
                 "'apt-get update && apt-get -y %s upgrade'",
                 priv, APT_DPKG_OPTS);
        break;
    case PM_DNF:
        snprintf(cmd, sizeof cmd, "%sdnf -y upgrade", priv);
        break;
    default:
        job_message(JOB_KIND_UPDATE, "Update",
                    "jarch: no supported package manager detected.");
        return;
    }
    job_start(JOB_KIND_UPDATE, "Updating packages", cmd);
}

static void job_pkg_action(int kind, const char *gerund, const char *name)
{
    if (g_job.running || !pkg_name_valid(name))
        return;
    if (!priv_available()) {
        job_message(kind, gerund,
                    "jarch: no graphical privilege escalation found.\n"
                    "Install polkit/pkexec, or run jarch as root.");
        return;
    }

    const char *priv = priv_prefix();
    char quoted[PKG_NAME_MAX + 8];
    char cmd[512];
    char title[300];
    shell_quote(name, quoted, sizeof quoted);
    snprintf(title, sizeof title, "%s %s", gerund, name);

    switch (g_pm) {
    case PM_PACMAN:
        if (kind == JOB_KIND_INSTALL)
            snprintf(cmd, sizeof cmd, "%spacman -S --noconfirm %s",
                     priv, quoted);
        else
            snprintf(cmd, sizeof cmd, "%spacman -Rns --noconfirm %s",
                     priv, quoted);
        break;
    case PM_APT:
        if (kind == JOB_KIND_INSTALL)
            snprintf(cmd, sizeof cmd,
                     "%senv DEBIAN_FRONTEND=noninteractive apt-get -y %s install %s",
                     priv, APT_DPKG_OPTS, quoted);
        else
            snprintf(cmd, sizeof cmd,
                     "%senv DEBIAN_FRONTEND=noninteractive apt-get -y %s purge %s",
                     priv, APT_DPKG_OPTS, quoted);
        break;
    case PM_DNF:
        if (kind == JOB_KIND_INSTALL)
            snprintf(cmd, sizeof cmd, "%sdnf -y install %s", priv, quoted);
        else
            snprintf(cmd, sizeof cmd, "%sdnf -y remove %s", priv, quoted);
        break;
    default:
        job_message(kind, title,
                    "jarch: no supported package manager detected.");
        return;
    }
    job_start(kind, title, cmd);
    snprintf(g_job.target, sizeof g_job.target, "%s", name);
}

static void job_remove(const char *name)
{
    job_pkg_action(JOB_KIND_REMOVE, "Removing", name);
}

static void job_install(const char *name)
{
    job_pkg_action(JOB_KIND_INSTALL, "Installing", name);
}

/* ------------------------------------------------------------------ */
/*  Hits                                                               */
/* ------------------------------------------------------------------ */

#define MAX_HITS 2048

typedef struct {
    int kind, a, b;
    double x, y, w, h;
} Hit;

static Hit g_hits[MAX_HITS];
static int g_hit_count;
static double g_hit_clip_top = -1.0, g_hit_clip_bottom = -1.0;

static int add_hit(int kind, int a, int b,
                   double x, double y, double w, double h)
{
    if (g_hit_clip_bottom > g_hit_clip_top &&
        (y < g_hit_clip_top || y + h > g_hit_clip_bottom))
        return -1;
    if (g_hit_count >= MAX_HITS)
        return -1;
    Hit *hit = &g_hits[g_hit_count];
    hit->kind = kind;
    hit->a = a;
    hit->b = b;
    hit->x = x;
    hit->y = y;
    hit->w = w;
    hit->h = h;
    return g_hit_count++;
}

static int hit_at(double x, double y)
{
    for (int i = g_hit_count - 1; i >= 0; i--) {
        Hit *h = &g_hits[i];
        if (x >= h->x && x <= h->x + h->w &&
            y >= h->y && y <= h->y + h->h)
            return i;
    }
    return -1;
}

static int hit_hover(int idx)
{
    return idx >= 0 && idx == g_ui.hover;
}

/* ------------------------------------------------------------------ */
/*  Widgets                                                            */
/* ------------------------------------------------------------------ */

static void paint_divider(cairo_t *cr, double x, double y, double w)
{
    rgba(cr, C_BORDER, 0.30);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, x, y + 0.5);
    cairo_line_to(cr, x + w, y + 0.5);
    cairo_stroke(cr);
}

static void paint_card(cairo_t *cr, double x, double y, double w, double h)
{
    cairo_pattern_t *fill = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(fill, 0.0,
        R_(C_CARD_TOP), G_(C_CARD_TOP), B_(C_CARD_TOP), 0.96);
    cairo_pattern_add_color_stop_rgba(fill, 1.0,
        R_(0x0A0A0C), G_(0x0A0A0C), B_(0x0A0A0C), 0.96);
    cairo_set_source(cr, fill);
    rounded_rect(cr, x, y, w, h, 10.0);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);

    rgba(cr, C_BORDER, 0.42);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, 9.5);
    cairo_stroke(cr);
}

static void section_label(cairo_t *cr, const char *text, double x, double y)
{
    text_draw(cr, text, 9.5, 600, C_FAINT, 0.95,
              x, y, ALIGN_LEFT, 1.6);
}

/* style: 0 secondary, 1 primary (accent), 2 danger */
static void paint_button(cairo_t *cr, double x, double y, double w, double h,
                         const char *label, int style, int kind, int a,
                         int disabled)
{
    int idx = add_hit(kind, a, 0, x, y, w, h);
    int hot = !disabled && hit_hover(idx);
    int pressed = !disabled && idx >= 0 && g_ui.pressed == idx;

    if (style == 1) {
        rgba(cr, C_ACCENT, disabled ? 0.30 : (pressed ? 0.72 : (hot ? 0.95 : 0.86)));
        rounded_rect(cr, x, y, w, h, h / 2.0);
        cairo_fill(cr);
    } else if (style == 2) {
        rgba(cr, C_RED, disabled ? 0.30 : (pressed ? 0.72 : (hot ? 0.95 : 0.84)));
        rounded_rect(cr, x, y, w, h, h / 2.0);
        cairo_fill(cr);
    } else {
        rgba(cr, pressed ? C_FG : C_TRACK, pressed ? 0.09 : 0.95);
        rounded_rect(cr, x, y, w, h, h / 2.0);
        cairo_fill(cr);
        rgba(cr, C_BORDER, hot ? 0.75 : 0.45);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, h / 2.0 - 0.5);
        cairo_stroke(cr);
    }

    unsigned fg;
    double alpha;
    if (style == 1) {
        fg = C_ON_ACCENT;
        alpha = disabled ? 0.45 : 0.97;
    } else if (style == 2) {
        fg = 0xFFFFFF;
        alpha = disabled ? 0.45 : 0.97;
    } else {
        fg = hot ? C_FG : 0xD2D2D2;
        alpha = disabled ? 0.45 : 0.92;
    }
    text_draw_cy(cr, label, 10.5, 600, fg, alpha,
                 x + w / 2.0, y + h / 2.0, ALIGN_CENTER, 0.1);
}

static void paint_search(cairo_t *cr, double x, double y, double w, double h)
{
    int idx = add_hit(HIT_SEARCH, 0, 0, x, y, w, h);
    int hot = hit_hover(idx);
    int focus = g_ui.search_focus;

    rgba(cr, C_CARD_TOP, 0.95);
    rounded_rect(cr, x, y, w, h, 9.0);
    cairo_fill(cr);
    rgba(cr, focus ? C_ACCENT : C_BORDER, focus ? 0.80 : (hot ? 0.70 : 0.42));
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, 8.5);
    cairo_stroke(cr);

    /* magnifier */
    double ix = x + 20.0, iy = y + h / 2.0 - 1.0;
    rgba(cr, focus ? C_ACCENT : C_DIM, focus ? 0.95 : 0.75);
    cairo_set_line_width(cr, 1.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_new_path(cr);
    cairo_arc(cr, ix, iy, 5.4, 0.0, 2.0 * PI);
    cairo_stroke(cr);
    cairo_move_to(cr, ix + 4.0, iy + 4.0);
    cairo_line_to(cr, ix + 8.0, iy + 8.0);
    cairo_stroke(cr);

    double tx = x + 38.0;
    double maxw = w - 100.0;
    if (g_search[0]) {
        text_draw_ellipsis(cr, g_search, 11.0, 400, C_FG, 0.95,
                           tx, y + h / 2.0 - 9.0, maxw, ALIGN_LEFT, 0.1);
    } else {
        text_draw(cr, "Search packages...", 11.0, 400, C_DIM, 0.55,
                  tx, y + h / 2.0 - 9.0, ALIGN_LEFT, 0.1);
    }

    if (focus) {
        char prefix[128];
        int cp = g_search_cursor;
        if (cp < 0) cp = 0;
        if (cp > (int)strlen(g_search)) cp = (int)strlen(g_search);
        memcpy(prefix, g_search, (size_t)cp);
        prefix[cp] = '\0';
        double pw = text_width(cr, prefix, 11.0, 400, 0.1);
        rgba(cr, C_ACCENT, 1.0);
        cairo_rectangle(cr, tx + pw + 1.0, y + 11.0, 1.5, h - 22.0);
        cairo_fill(cr);
    } else {
        rgba(cr, C_FG, 0.03);
        rounded_rect(cr, x + w - 34.0, y + 9.0, 22.0, 20.0, 5.0);
        cairo_fill(cr);
        text_draw(cr, "/", 10.0, 600, C_FAINT, 0.9,
                  x + w - 23.0, y + 12.0, ALIGN_CENTER, 0.0);
    }
}

/* Small package glyph used in list rows. */
static void paint_pkg_icon(cairo_t *cr, double x, double y, double size,
                           unsigned tint)
{
    rgba(cr, tint, 0.13);
    rounded_rect(cr, x, y, size, size, 8.0);
    cairo_fill(cr);
    rgba(cr, tint, 0.55);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, x + 0.5, y + 0.5, size - 1.0, size - 1.0, 7.5);
    cairo_stroke(cr);

    double cx = x + size / 2.0;
    double cy = y + size / 2.0;
    double bw = size * 0.46, bh = size * 0.34;
    rgba(cr, tint, 0.85);
    rounded_rect(cr, cx - bw / 2.0, cy - bh / 2.0 + 2.0, bw, bh, 2.0);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - bw / 2.0, cy - bh / 2.0 + 5.0);
    cairo_line_to(cr, cx + bw / 2.0, cy - bh / 2.0 + 5.0);
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy - bh / 2.0 + 2.0);
    cairo_line_to(cr, cx, cy + bh / 2.0 + 2.0);
    cairo_stroke(cr);
}

/* The jarch mark: a parcel on a dark disc, matching icons/jarch.svg. */
static void paint_logo(cairo_t *cr, double x, double y, double size)
{
    double cx = x + size / 2.0;
    double cy = y + size / 2.0;

    cairo_pattern_t *glow = cairo_pattern_create_radial(
        cx, cy - size * 0.04, size * 0.05,
        cx, cy - size * 0.04, size * 0.55);
    cairo_pattern_add_color_stop_rgba(glow, 0.0, 1, 1, 1, 0.14);
    cairo_pattern_add_color_stop_rgba(glow, 1.0, 1, 1, 1, 0.0);
    cairo_set_source(cr, glow);
    cairo_arc(cr, cx, cy, size * 0.55, 0.0, 2.0 * PI);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);

    cairo_pattern_t *disc = cairo_pattern_create_linear(
        x, y, x, y + size);
    cairo_pattern_add_color_stop_rgb(disc, 0.0, R_(0x101113), G_(0x101113), B_(0x101113));
    cairo_pattern_add_color_stop_rgb(disc, 1.0, R_(0x030303), G_(0x030303), B_(0x030303));
    cairo_set_source(cr, disc);
    cairo_arc(cr, cx, cy, size * 0.40, 0.0, 2.0 * PI);
    cairo_fill(cr);
    cairo_pattern_destroy(disc);

    rgba(cr, C_BORDER, 0.90);
    cairo_set_line_width(cr, size * 0.008 + 0.5);
    cairo_arc(cr, cx, cy, size * 0.40, 0.0, 2.0 * PI);
    cairo_stroke(cr);

    double bw = size * 0.34;
    double bh = size * 0.24;
    double bx = cx - bw / 2.0;
    double by = cy - bh / 2.0 + size * 0.02;

    cairo_pattern_t *white = cairo_pattern_create_linear(
        x, by - size * 0.08, x, by + bh);
    cairo_pattern_add_color_stop_rgb(white, 0.0, 1, 1, 1);
    cairo_pattern_add_color_stop_rgb(white, 1.0, 0.85, 0.85, 0.85);

    cairo_set_source(cr, white);
    rounded_rect(cr, bx, by, bw, bh, size * 0.035);
    cairo_fill(cr);
    rounded_rect(cr, bx - size * 0.012, by - size * 0.07,
                 bw + size * 0.024, size * 0.085, size * 0.03);
    cairo_fill(cr);

    rgba(cr, C_ACCENT, 1.0);
    rounded_rect(cr, cx - size * 0.035, by - size * 0.07,
                 size * 0.07, bh + size * 0.07, size * 0.012);
    cairo_fill(cr);
    cairo_pattern_destroy(white);

    rgba(cr, C_GREEN, 1.0);
    cairo_arc(cr, x + size * 0.75, y + size * 0.60, size * 0.024, 0.0, 2.0 * PI);
    cairo_fill(cr);
}

static void paint_nav_icon(cairo_t *cr, int page, double x, double y,
                           unsigned col, double alpha)
{
    cairo_new_path(cr);
    rgba(cr, col, alpha);
    cairo_set_line_width(cr, 1.35);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    switch (page) {
    case PAGE_PACKAGES:
        rounded_rect(cr, x + 1.5, y + 3.5, 15.0, 12.0, 2.5);
        cairo_stroke(cr);
        cairo_move_to(cr, x + 1.5, y + 8.0);
        cairo_line_to(cr, x + 16.5, y + 8.0);
        cairo_stroke(cr);
        cairo_move_to(cr, x + 8.6, y + 3.5);
        cairo_line_to(cr, x + 8.6, y + 15.5);
        cairo_stroke(cr);
        break;
    case PAGE_UNINSTALL:
        cairo_move_to(cr, x + 2.5, y + 5.0);
        cairo_line_to(cr, x + 15.5, y + 5.0);
        cairo_stroke(cr);
        rounded_rect(cr, x + 6.5, y + 1.8, 5.0, 3.0, 1.0);
        cairo_stroke(cr);
        cairo_move_to(cr, x + 4.2, y + 5.0);
        cairo_line_to(cr, x + 5.2, y + 16.0);
        cairo_line_to(cr, x + 12.8, y + 16.0);
        cairo_line_to(cr, x + 13.8, y + 5.0);
        cairo_stroke(cr);
        cairo_move_to(cr, x + 7.4, y + 8.0);
        cairo_line_to(cr, x + 7.7, y + 13.2);
        cairo_move_to(cr, x + 10.6, y + 8.0);
        cairo_line_to(cr, x + 10.3, y + 13.2);
        cairo_stroke(cr);
        break;
    case PAGE_ABOUT:
        cairo_arc(cr, x + 9.0, y + 9.0, 7.4, 0.0, 2.0 * PI);
        cairo_stroke(cr);
        cairo_arc(cr, x + 9.0, y + 5.6, 0.9, 0.0, 2.0 * PI);
        cairo_fill(cr);
        cairo_move_to(cr, x + 9.0, y + 8.6);
        cairo_line_to(cr, x + 9.0, y + 13.0);
        cairo_stroke(cr);
        break;
    default:
        break;
    }
}

static void paint_spinner(cairo_t *cr, double cx, double cy, double r, double t)
{
    rgba(cr, C_TRACK, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_arc(cr, cx, cy, r, 0.0, 2.0 * PI);
    cairo_stroke(cr);

    double a0 = fmod(t * 2.6, 2.0 * PI);
    rgba(cr, C_ACCENT, 1.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, 2.0);
    cairo_arc(cr, cx, cy, r, a0, a0 + 1.7);
    cairo_stroke(cr);
}

/* ------------------------------------------------------------------ */
/*  Page geometry / state                                              */
/* ------------------------------------------------------------------ */

static int g_confirm_open;
static int g_confirm_install;
static char g_confirm_pkg[PKG_NAME_MAX];

static double console_height(void)
{
    if (!g_job.running && g_job.len == 0)
        return 0.0;
    double avail = WIN_H - FOOTER_H - 12.0 - LIST_TOP - 100.0;
    double h = 170.0;
    if (h > avail)
        h = avail;
    if (h < 60.0)
        h = 60.0;
    return h;
}

static double list_bottom(void)
{
    double b = WIN_H - FOOTER_H - 12.0;
    double ch = console_height();
    if (ch > 0.0)
        b -= ch + 12.0;
    return b;
}

static double console_y(void)
{
    return WIN_H - FOOTER_H - 12.0 - console_height();
}

static void ui_scroll(double amount)
{
    if (g_confirm_open)
        return;
    if (g_ui.page == PAGE_PACKAGES || g_ui.page == PAGE_UNINSTALL) {
        g_ui.scroll[g_ui.page] =
            clampd(g_ui.scroll[g_ui.page] + amount * ROW_H, 0.0, 1e9);
    } else if (g_ui.page == PAGE_ABOUT) {
        g_ui.scroll[PAGE_ABOUT] =
            clampd(g_ui.scroll[PAGE_ABOUT] + amount * 34.0, 0.0, 1e9);
    } else {
        return;
    }
    if (g_app)
        g_app->dirty = 1;
}

static void ui_set_page(int page)
{
    if (page < 0 || page >= PAGE_COUNT)
        return;
    g_ui.page = page;
    g_ui.search_focus = 0;
    g_search[0] = '\0';
    g_search_cursor = 0;
}

static void confirm_open_for(int pkg_index, int install)
{
    if (pkg_index < 0 || pkg_index >= g_pkg_count)
        return;
    snprintf(g_confirm_pkg, sizeof g_confirm_pkg, "%s", g_pkgs[pkg_index].name);
    g_confirm_install = install ? 1 : 0;
    g_confirm_open = 1;
}

static void confirm_accept(void)
{
    if (!g_confirm_open)
        return;
    char pkg[PKG_NAME_MAX];
    int install = g_confirm_install;
    snprintf(pkg, sizeof pkg, "%s", g_confirm_pkg);
    g_confirm_open = 0;
    if (install)
        job_install(pkg);
    else
        job_remove(pkg);
}

static void ui_activate(App *a, int idx)
{
    if (idx < 0 || idx >= g_hit_count)
        return;
    Hit *h = &g_hits[idx];

    if (g_confirm_open && h->kind != HIT_CONFIRM_OK &&
        h->kind != HIT_CONFIRM_CANCEL)
        return;

    switch (h->kind) {
    case HIT_NAV:
        ui_set_page(h->a);
        break;
    case HIT_UPDATE:
        job_update();
        break;
    case HIT_SEARCH:
        g_ui.search_focus = 1;
        break;
    case HIT_REMOVE:
        confirm_open_for(h->a, 0);
        break;
    case HIT_INSTALL:
        confirm_open_for(h->a, 1);
        break;
    case HIT_CONFIRM_OK:
        confirm_accept();
        break;
    case HIT_CONFIRM_CANCEL:
        g_confirm_open = 0;
        break;
    case HIT_CONSOLE_CLOSE:
        g_job.len = 0;
        g_job.log[0] = '\0';
        g_job.finished = 0;
        break;
    default:
        break;
    }
    (void)a;
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/*  Sidebar, header, footer                                            */
/* ------------------------------------------------------------------ */

/* Sidebar backdrop (solid fill + corner glow), cached the same way. */
static cairo_surface_t *g_side_surface;
static int g_side_h;
static unsigned g_side_accent;
static double g_side_built;

static void sidebar_backdrop_build(int h)
{
    if (g_side_surface && g_side_h != h) {
        cairo_surface_destroy(g_side_surface);
        g_side_surface = NULL;
    }
    if (!g_side_surface)
        g_side_surface = cairo_image_surface_create(
            CAIRO_FORMAT_ARGB32, (int)SIDEBAR_W, h);

    cairo_t *cr = cairo_create(g_side_surface);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    rgba(cr, C_SIDEBAR, 1.0);
    cairo_rectangle(cr, 0, 0, SIDEBAR_W, h);
    cairo_fill(cr);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_pattern_t *glow = cairo_pattern_create_radial(
        40.0, 34.0, 4.0, 40.0, 34.0, 300.0);
    cairo_pattern_add_color_stop_rgba(glow, 0.0, R_(C_ACCENT), G_(C_ACCENT),
                                     B_(C_ACCENT), 0.09);
    cairo_pattern_add_color_stop_rgba(glow, 1.0, R_(C_ACCENT), G_(C_ACCENT),
                                     B_(C_ACCENT), 0.0);
    cairo_set_source(cr, glow);
    cairo_rectangle(cr, 0, 0, SIDEBAR_W, 320.0);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);
    cairo_destroy(cr);

    g_side_h = h;
    g_side_accent = accent_rgb;
    g_side_built = mono_sec();
}

static void paint_sidebar(cairo_t *cr)
{
    int h = (int)WIN_H;
    int size_changed = !g_side_surface || g_side_h != h;
    int accent_changed = g_side_accent != accent_rgb;
    if (size_changed ||
        (accent_changed && mono_sec() - g_side_built >= 0.1))
        sidebar_backdrop_build(h);
    cairo_set_source_surface(cr, g_side_surface, 0, 0);
    cairo_paint(cr);

    /* logo mark */
    rgba(cr, C_ACCENT, 0.14);
    rounded_rect(cr, 18.0, 18.0, 42.0, 42.0, 12.0);
    cairo_fill(cr);
    rgba(cr, C_ACCENT, 0.95);
    rounded_rect(cr, 22.0, 22.0, 34.0, 34.0, 9.0);
    cairo_fill(cr);
    rgba(cr, C_ON_ACCENT, 0.92);
    rounded_rect(cr, 32.0, 31.0, 14.0, 11.0, 2.0);
    cairo_fill(cr);
    rounded_rect(cr, 30.5, 27.5, 17.0, 5.0, 1.6);
    cairo_fill(cr);
    cairo_rectangle(cr, 36.2, 27.5, 3.6, 14.5);
    cairo_fill(cr);

    text_draw(cr, "jarch", 17.0, 700, C_FG, 0.97,
              72.0, 22.0, ALIGN_LEFT, 0.1);
    text_draw(cr, "PACKAGES", 8.0, 600, C_DIM, 0.78,
              73.0, 44.0, ALIGN_LEFT, 2.4);

    for (int i = 0; i < PAGE_COUNT; i++) {
        double y = NAV_TOP + i * NAV_PITCH;
        int idx = add_hit(HIT_NAV, i, 0, 12.0, y, SIDEBAR_W - 24.0, NAV_BOX_H);
        int active = g_ui.page == i;
        int hot = hit_hover(idx);

        if (active || hot) {
            rgba(cr, active ? C_ACCENT : C_FG, active ? 0.105 : 0.04);
            rounded_rect(cr, 12.0, y, SIDEBAR_W - 24.0, NAV_BOX_H, 8.0);
            cairo_fill(cr);
        }
        if (active) {
            rgba(cr, C_ACCENT, 0.95);
            rounded_rect(cr, 12.0, y + 10.0, 3.0, 18.0, 1.5);
            cairo_fill(cr);
        }

        paint_nav_icon(cr, i, 26.0, y + 10.0,
                       active ? C_ACCENT : (hot ? C_FG : C_DIM),
                       active ? 0.95 : (hot ? 0.82 : 0.62));
        text_draw(cr, PAGE_NAMES[i], 11.5, active ? 600 : 500,
                  active ? C_FG : (hot ? 0xE0E0E0 : C_DIM),
                  active ? 0.98 : 0.88,
                  54.0, y + 11.0, ALIGN_LEFT, 0.1);

        if (active) {
            rgba(cr, C_ACCENT, 0.9);
            cairo_arc(cr, SIDEBAR_W - 28.0, y + 19.0, 2.0, 0.0, 2.0 * PI);
            cairo_fill(cr);
        }
    }

    rgba(cr, C_BORDER, 0.35);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, SIDEBAR_W - 0.5, 0.0);
    cairo_line_to(cr, SIDEBAR_W - 0.5, WIN_H);
    cairo_stroke(cr);
}

static void paint_header(cairo_t *cr)
{
    paint_divider(cr, SIDEBAR_W, HEADER_H, WIN_W - SIDEBAR_W);
    add_hit(HIT_TITLE, 0, 0, CONTENT_X - 24.0, 0.0,
            WIN_W - (CONTENT_X - 24.0) - 190.0, HEADER_H);

    text_draw(cr, PAGE_NAMES[g_ui.page], 22.0, 700, C_FG, 0.98,
              CONTENT_X, 18.0, ALIGN_LEFT, 0.0);
    text_draw(cr, PAGE_SUBS[g_ui.page], 10.0, 400, C_DIM, 0.82,
              CONTENT_X, 51.0, ALIGN_LEFT, 0.15);

    if (g_ui.page != PAGE_ABOUT) {
        double bw = 132.0, bh = 36.0;
        double bx = WIN_W - 36.0 - bw;
        paint_button(cr, bx, 24.0, bw, bh,
                     g_job.running ? "Working..." : "Update",
                     1, HIT_UPDATE, 0, g_job.running);
    }
}

static void paint_footer(cairo_t *cr)
{
    paint_divider(cr, SIDEBAR_W, WIN_H - FOOTER_H, WIN_W - SIDEBAR_W);

    rgba(cr, C_ACCENT, 0.9);
    cairo_arc(cr, CONTENT_X + 4.0, WIN_H - 18.0, 3.5, 0.0, 2.0 * PI);
    cairo_fill(cr);

    char st[320];
    snprintf(st, sizeof st, "jarch %s  ·  %s  ·  %d installed  ·  %d known",
             APP_VERSION, pm_name(), pkg_installed_count(), g_pkg_count);
    text_draw(cr, st, 9.0, 500, C_DIM, 0.85,
              CONTENT_X + 16.0, WIN_H - 26.0, ALIGN_LEFT, 0.3);

    text_draw(cr, "/ search    tab pages    ctrl+q quit", 8.5, 400,
              C_FAINT, 0.8, WIN_W - 36.0, WIN_H - 25.0, ALIGN_RIGHT, 0.2);
}

/* ------------------------------------------------------------------ */
/*  Lists                                                              */
/* ------------------------------------------------------------------ */

static void paint_list(cairo_t *cr, int uninstall)
{
    pkg_filter(uninstall);

    double x = CONTENT_X, w = CONTENT_W;
    double top = LIST_TOP;
    double bottom = list_bottom();
    if (bottom < top + 80.0)
        bottom = top + 80.0;

    paint_card(cr, x, top, w, bottom - top);

    section_label(cr, uninstall ? "REMOVE SOFTWARE" : "PACKAGE DATABASE",
                  x + 20.0, top + 13.0);
    char cnt[96];
    if (uninstall)
        snprintf(cnt, sizeof cnt, "%d of %d installed",
                 g_vis_count, pkg_installed_count());
    else if (g_db.running)
        snprintf(cnt, sizeof cnt, "%d of %d · loading", g_vis_count, g_pkg_count);
    else
        snprintf(cnt, sizeof cnt, "%d of %d", g_vis_count, g_pkg_count);
    text_draw(cr, cnt, 9.0, 500, C_FAINT, 0.9,
              x + w - 20.0, top + 14.0, ALIGN_RIGHT, 0.5);
    paint_divider(cr, x + 20.0, top + 34.0, w - 40.0);

    double view_top = top + 42.0;
    double view_bottom = bottom - 10.0;
    double view_h = view_bottom - view_top;

    double total = (double)g_vis_count * ROW_H;
    double max_scroll = total > view_h ? total - view_h : 0.0;
    int page = g_ui.page;
    g_ui.scroll[page] = clampd(g_ui.scroll[page], 0.0, max_scroll);

    cairo_save(cr);
    cairo_rectangle(cr, x, view_top, w, view_h);
    cairo_clip(cr);
    g_hit_clip_top = view_top;
    g_hit_clip_bottom = view_bottom;

    for (int i = 0; i < g_vis_count; i++) {
        double ry = view_top + i * ROW_H - g_ui.scroll[page];
        if (ry + ROW_H <= view_top || ry >= view_bottom)
            continue;
        int pi = g_vis[i];
        Pkg *p = &g_pkgs[pi];

        int ridx = add_hit(HIT_ROW, pi, 0, x + 8.0, ry, w - 16.0, ROW_H);
        int hot = hit_hover(ridx);
        if (hot) {
            rgba(cr, C_FG, 0.035);
            rounded_rect(cr, x + 10.0, ry + 3.0, w - 20.0, ROW_H - 6.0, 7.0);
            cairo_fill(cr);
        }

        paint_pkg_icon(cr, x + 20.0, ry + (ROW_H - 26.0) / 2.0, 26.0,
                       p->installed ? C_ACCENT : C_FAINT);

        double btn_w = 70.0;
        int show_btn = uninstall || !p->installed;
        double ver_right = show_btn ? x + w - 20.0 - btn_w - 16.0
                                    : x + w - 20.0;
        double name_max = ver_right - (x + 58.0) - 16.0;
        text_draw_ellipsis(cr, p->name, 11.5, 600,
                           hot ? C_FG : 0xE8E8E8, 0.96,
                           x + 58.0, ry + 8.0, name_max, ALIGN_LEFT, 0.1);
        if (p->installed) {
            text_draw_ellipsis(cr, p->version, 9.0, 400, C_DIM, 0.72,
                               ver_right, ry + 11.0, 200.0, ALIGN_RIGHT, 0.1);
        } else {
            text_draw(cr, "available", 8.5, 500, C_FAINT, 0.85,
                      ver_right, ry + 12.0, ALIGN_RIGHT, 0.8);
        }

        if (uninstall) {
            paint_button(cr, x + w - 20.0 - btn_w, ry + 9.0, btn_w, 26.0,
                         "Remove", 0, HIT_REMOVE, pi, g_job.running);
        } else if (!p->installed) {
            paint_button(cr, x + w - 20.0 - btn_w, ry + 9.0, btn_w, 26.0,
                         "Install", 0, HIT_INSTALL, pi, g_job.running);
        }
    }

    if (g_vis_count == 0) {
        if (!g_pkg_count) {
            text_draw(cr, "No packages found", 14.0, 600, C_FG, 0.9,
                      x + w / 2.0, view_top + view_h / 2.0 - 44.0,
                      ALIGN_CENTER, 0.15);
            text_draw(cr, g_pm == PM_NONE
                          ? "No supported package manager was detected."
                          : "The package database could not be read.",
                      9.5, 400, C_DIM, 0.72,
                      x + w / 2.0, view_top + view_h / 2.0 - 18.0,
                      ALIGN_CENTER, 0.1);
        } else if (uninstall && !g_search[0]) {
            text_draw(cr, "Nothing to uninstall", 14.0, 600, C_FG, 0.9,
                      x + w / 2.0, view_top + view_h / 2.0 - 44.0,
                      ALIGN_CENTER, 0.15);
            text_draw(cr, "No packages are installed.", 9.5, 400, C_DIM,
                      0.72, x + w / 2.0, view_top + view_h / 2.0 - 18.0,
                      ALIGN_CENTER, 0.1);
        } else {
            text_draw(cr, "No matching packages", 14.0, 600, C_FG, 0.9,
                      x + w / 2.0, view_top + view_h / 2.0 - 44.0,
                      ALIGN_CENTER, 0.15);
            text_draw(cr, "Try a different search.", 9.5, 400, C_DIM, 0.72,
                      x + w / 2.0, view_top + view_h / 2.0 - 18.0,
                      ALIGN_CENTER, 0.1);
        }
    }

    g_hit_clip_top = -1.0;
    g_hit_clip_bottom = -1.0;
    cairo_restore(cr);

    if (max_scroll > 0.0) {
        double track_x = x + w - 7.0;
        double track_h = view_h - 2.0;
        double thumb_h = track_h * view_h / total;
        if (thumb_h < 28.0)
            thumb_h = 28.0;
        double ty = view_top + 1.0 +
                    (track_h - thumb_h) * (g_ui.scroll[page] / max_scroll);
        rgba(cr, C_TRACK, 0.8);
        rounded_rect(cr, track_x, view_top + 1.0, 4.0, track_h, 2.0);
        cairo_fill(cr);
        rgba(cr, C_ACCENT, 0.55);
        rounded_rect(cr, track_x, ty, 4.0, thumb_h, 2.0);
        cairo_fill(cr);
    }
}

/* ------------------------------------------------------------------ */
/*  Console                                                            */
/* ------------------------------------------------------------------ */

/* Parsed tail of the job log, kept between frames: the console repaints for
 * the spinner alone, and re-scanning the whole log every time is wasted
 * work.  Keyed on the log generation and the number of visible lines. */
#define LOG_RING_MAX 64
static char g_log_ring[LOG_RING_MAX][512];
static int g_log_total, g_log_shown;
static unsigned g_log_gen;
static int g_log_visible;

static void log_ring_build(int visible)
{
    int total = 0;
    size_t i = 0;
    while (i < g_job.len) {
        size_t j = i;
        while (j < g_job.len && g_job.log[j] != '\n')
            j++;

        /* A physical line may hold several \r-updated fragments
         * (progress bars); only the last fragment is shown. */
        size_t start = i;
        for (size_t k = i; k < j; k++)
            if (g_job.log[k] == '\r')
                start = k + 1;

        char raw[512];
        size_t rn = 0;
        for (size_t k = start; k < j && rn + 1 < sizeof raw; k++) {
            unsigned char c = (unsigned char)g_job.log[k];
            if (c == 0x1b) {
                k++;
                if (k < j && g_job.log[k] == '[') {
                    k++;
                    while (k < j && !(g_job.log[k] >= '@' &&
                                      g_job.log[k] <= '~'))
                        k++;
                }
                continue;
            }
            raw[rn++] = c == '\t' ? ' ' : (char)c;
        }
        raw[rn] = '\0';

        char *s = raw;
        while (*s == ' ')
            s++;
        size_t sn = strlen(s);
        while (sn > 0 && s[sn - 1] == ' ')
            s[--sn] = '\0';

        int progress_noise = sn > 0 && strchr(s, '%') && strchr(s, '[') &&
                             !strchr(s, ':');
        if (sn > 0 && !progress_noise) {
            snprintf(g_log_ring[total % visible], sizeof g_log_ring[0],
                     "%s", s);
            total++;
        }
        i = j < g_job.len ? j + 1 : j;
    }

    g_log_total = total;
    g_log_shown = total < visible ? total : visible;
    g_log_gen = g_job.gen;
    g_log_visible = visible;
}

static void paint_console(cairo_t *cr)
{
    double h = console_height();
    if (h <= 0.0)
        return;

    double x = CONTENT_X, w = CONTENT_W;
    double y = console_y();
    paint_card(cr, x, y, w, h);

    text_draw(cr, g_job.title[0] ? g_job.title : "Output",
              11.5, 600, C_FG, 0.95,
              x + 18.0, y + 9.0, ALIGN_LEFT, 0.1);

    double right = x + w - 18.0;
    if (g_job.running) {
        paint_spinner(cr, right - 8.0, y + 17.0, 7.0, mono_sec());
        text_draw(cr, "WORKING", 8.5, 600, C_ACCENT, 0.9,
                  right - 22.0, y + 12.0, ALIGN_RIGHT, 1.2);
    } else {
        int idx = add_hit(HIT_CONSOLE_CLOSE, 0, 0,
                          right - 24.0, y + 6.0, 24.0, 24.0);
        int hot = hit_hover(idx);
        rgba(cr, C_FG, hot ? 0.07 : 0.03);
        rounded_rect(cr, right - 24.0, y + 6.0, 24.0, 24.0, 6.0);
        cairo_fill(cr);
        rgba(cr, hot ? C_FG : C_DIM, 0.9);
        cairo_set_line_width(cr, 1.2);
        cairo_move_to(cr, right - 17.0, y + 13.0);
        cairo_line_to(cr, right - 7.0, y + 23.0);
        cairo_move_to(cr, right - 7.0, y + 13.0);
        cairo_line_to(cr, right - 17.0, y + 23.0);
        cairo_stroke(cr);

        char status[64];
        unsigned col;
        if (g_job.status == 0) {
            snprintf(status, sizeof status, "FINISHED");
            col = C_GREEN;
        } else {
            snprintf(status, sizeof status, "FAILED  \xC2\xB7  EXIT %d", g_job.status);
            col = 0xE07070;
        }
        text_draw(cr, status, 8.5, 600, col, 0.92,
                  right - 32.0, y + 12.0, ALIGN_RIGHT, 1.2);
    }

    /* Second line: live activity while running, the result once done. */
    if (g_job.running) {
        if (g_job.activity[0])
            text_draw_ellipsis(cr, g_job.activity, 8.5, 400, C_DIM, 0.9,
                               x + 18.0, y + 26.0, w - 36.0,
                               ALIGN_LEFT, 0.2);
    } else if (g_job.finished) {
        char sum[256];
        job_summary(sum, sizeof sum);
        text_draw_ellipsis(cr, sum, 8.5, 500,
                           g_job.status == 0 ? C_GREEN : 0xE07070, 0.95,
                           x + 18.0, y + 26.0, w - 36.0,
                           ALIGN_LEFT, 0.2);
    }

    /* Progress bar when the manager reports (n/m) counters. */
    if (g_job.running && g_job.progress >= 0.0) {
        double pw = w - 36.0;
        rgba(cr, C_TRACK, 0.9);
        rounded_rect(cr, x + 18.0, y + 39.0, pw, 2.0, 1.0);
        cairo_fill(cr);
        rgba(cr, C_ACCENT, 0.9);
        rounded_rect(cr, x + 18.0, y + 39.0, pw * g_job.progress, 2.0, 1.0);
        cairo_fill(cr);
    }

    paint_divider(cr, x + 18.0, y + 43.0, w - 36.0);

    double log_top = y + 49.0;
    double log_h = h - 57.0;
    if (log_h < 10.0)
        return;

    cairo_save(cr);
    cairo_rectangle(cr, x + 18.0, log_top, w - 36.0, log_h);
    cairo_clip(cr);

    if (g_job.len == 0) {
        text_draw(cr, "Waiting for output...", 9.0, 400, C_DIM, 0.6,
                  x + 18.0, log_top + 4.0, ALIGN_LEFT, 0.2);
    } else {
        const double lh = 14.0;
        int visible = (int)(log_h / lh);
        if (visible < 1)
            visible = 1;
        if (visible > LOG_RING_MAX)
            visible = LOG_RING_MAX;

        if (g_log_gen != g_job.gen || g_log_visible != visible)
            log_ring_build(visible);

        for (int k = 0; k < g_log_shown; k++) {
            const char *s = g_log_ring[
                (g_log_total - g_log_shown + k) % g_log_visible];
            unsigned col = C_DIM;
            double alpha = 0.86;
            if (!strncmp(s, "==> ", 4)) {
                if (strstr(s, "finished") || strstr(s, "Installed") ||
                    strstr(s, "Removed") || strstr(s, "Complete")) {
                    col = C_GREEN;
                    alpha = 0.95;
                } else {
                    col = 0xE07070;
                    alpha = 0.95;
                }
            } else if (strcasestr(s, "error") || strcasestr(s, "failed") ||
                       strcasestr(s, "denied") || strcasestr(s, "conflict")) {
                col = 0xE07070;
                alpha = 0.92;
            } else if (!strncmp(s, "::", 2) || !strncmp(s, "==>", 3) ||
                       !strncmp(s, "-->", 3)) {
                col = C_ACCENT_HI;
                alpha = 0.92;
            } else if (!strncasecmp(s, "warning", 7)) {
                col = 0xE8C06C;
                alpha = 0.92;
            }
            text_draw_ellipsis(cr, s, 8.6, 400, col, alpha,
                               x + 18.0, log_top + 2.0 + k * lh,
                               w - 36.0, ALIGN_LEFT, 0.1);
        }
    }

    cairo_restore(cr);
}

/* ------------------------------------------------------------------ */
/*  About                                                              */
/* ------------------------------------------------------------------ */

#define ABOUT_CONTENT_H 400.0

static void about_system_row(cairo_t *cr, double x, double y, double w,
                             const char *label, const char *value)
{
    text_draw(cr, label, 9.0, 600, C_FAINT, 0.9,
              x, y, ALIGN_LEFT, 1.2);
    text_draw_ellipsis(cr, value, 10.5, 500, 0xE0E0E0, 0.94,
                       x + w, y - 2.0, w * 0.62, ALIGN_RIGHT, 0.1);
}

static void page_about(cairo_t *cr)
{
    double x = CONTENT_X, w = CONTENT_W;
    double top = 118.0;
    double bottom = WIN_H - FOOTER_H - 8.0;
    double view_h = bottom - top;
    double max_scroll = ABOUT_CONTENT_H - view_h;
    if (max_scroll < 0.0)
        max_scroll = 0.0;
    g_ui.scroll[PAGE_ABOUT] =
        clampd(g_ui.scroll[PAGE_ABOUT], 0.0, max_scroll);
    double sy = -g_ui.scroll[PAGE_ABOUT];

    cairo_save(cr);
    cairo_rectangle(cr, 0.0, top, WIN_W, view_h);
    cairo_clip(cr);
    g_hit_clip_top = top;
    g_hit_clip_bottom = bottom;

    /* identity block */
    paint_logo(cr, x, top + 8.0 + sy, 84.0);
    text_draw(cr, "jarch", 30.0, 700, C_FG, 0.98,
              x + 104.0, top + 14.0 + sy, ALIGN_LEFT, 0.0);
    text_draw(cr, "Package manager for Arch, Debian and Fedora",
              10.0, 400, C_DIM, 0.85,
              x + 105.0, top + 56.0 + sy, ALIGN_LEFT, 0.15);

    text_wrap(cr,
              "A quiet little package manager for Arch, Debian and Fedora. "
              "Search every package in your repositories, apply system "
              "updates, install and remove software - all in the JTLab "
              "visual language.",
              10.0, 400, C_DIM, 0.82,
              x, top + 112.0 + sy, w - 12.0, 3);

    /* system card */
    section_label(cr, "SYSTEM", x, top + 178.0 + sy);
    double cy = top + 194.0 + sy;
    paint_card(cr, x, cy, w, 132.0);
    about_system_row(cr, x + 20.0, cy + 18.0, w - 40.0,
                     "PACKAGE MANAGER", pm_name());
    paint_divider(cr, x + 20.0, cy + 44.0, w - 40.0);
    about_system_row(cr, x + 20.0, cy + 62.0, w - 40.0,
                     "DISTRIBUTION", g_distro);
    paint_divider(cr, x + 20.0, cy + 88.0, w - 40.0);
    char count[32];
    snprintf(count, sizeof count, "%d", pkg_installed_count());
    about_system_row(cr, x + 20.0, cy + 106.0, w - 40.0,
                     "INSTALLED PACKAGES", count);

    text_draw(cr, "Wayland  \xC2\xB7  cairo  \xC2\xB7  Pango  \xC2\xB7  no GTK, no Qt",
              9.0, 400, C_FAINT, 0.8,
              x, top + 358.0 + sy, ALIGN_LEFT, 0.3);

    g_hit_clip_top = -1.0;
    g_hit_clip_bottom = -1.0;
    cairo_restore(cr);
}

/* ------------------------------------------------------------------ */
/*  Confirmation modal                                                 */
/* ------------------------------------------------------------------ */

static void paint_confirm(cairo_t *cr)
{
    int install = g_confirm_install;
    unsigned tone = install ? C_GREEN : C_RED;

    rgba(cr, 0x000000, 0.55);
    cairo_rectangle(cr, 0, 0, WIN_W, WIN_H);
    cairo_fill(cr);

    double w = 440.0, h = 186.0;
    double x = (WIN_W - w) / 2.0;
    double y = (WIN_H - h) / 2.0;
    paint_card(cr, x, y, w, h);

    rgba(cr, tone, 0.14);
    rounded_rect(cr, x + 24.0, y + 24.0, 34.0, 34.0, 10.0);
    cairo_fill(cr);
    rgba(cr, tone, 0.95);
    cairo_set_line_width(cr, 1.4);
    if (install) {
        /* download-style arrow into a tray */
        cairo_move_to(cr, x + 41.0, y + 31.0);
        cairo_line_to(cr, x + 41.0, y + 43.0);
        cairo_move_to(cr, x + 35.5, y + 38.0);
        cairo_line_to(cr, x + 41.0, y + 43.5);
        cairo_line_to(cr, x + 46.5, y + 38.0);
        cairo_move_to(cr, x + 33.0, y + 50.0);
        cairo_line_to(cr, x + 49.0, y + 50.0);
        cairo_stroke(cr);
    } else {
        cairo_move_to(cr, x + 41.0, y + 33.0);
        cairo_line_to(cr, x + 41.0, y + 44.0);
        cairo_stroke(cr);
        cairo_arc(cr, x + 41.0, y + 48.5, 1.2, 0.0, 2.0 * PI);
        cairo_fill(cr);
    }

    text_draw(cr, install ? "Install package?" : "Remove package?",
              16.0, 700, C_FG, 0.97,
              x + 72.0, y + 24.0, ALIGN_LEFT, 0.0);
    text_draw_ellipsis(cr, g_confirm_pkg, 11.0, 600, C_ACCENT, 0.95,
                       x + 72.0, y + 50.0, w - 96.0, ALIGN_LEFT, 0.1);
    text_wrap(cr,
              install
                  ? "This installs the package and anything it depends on."
                  : "This uninstalls the package and any dependencies it no longer needs.",
              9.5, 400, C_DIM, 0.8,
              x + 24.0, y + 80.0, w - 48.0, 2);

    paint_button(cr, x + w - 24.0 - 104.0 - 12.0 - 104.0, y + h - 52.0,
                 104.0, 34.0, "Cancel", 0, HIT_CONFIRM_CANCEL, 0, 0);
    paint_button(cr, x + w - 24.0 - 104.0, y + h - 52.0,
                 104.0, 34.0, install ? "Install" : "Remove",
                 install ? 1 : 2, HIT_CONFIRM_OK, 0, g_job.running);
}

/* ------------------------------------------------------------------ */
/*  Frame                                                              */
/* ------------------------------------------------------------------ */

/* Cached background layers.  The window gradient is static per size, and the
 * accent glow is only rebuilt when the accent actually changes (throttled to
 * 10 Hz so rainbow mode does not pay for it on every frame). */
static cairo_surface_t *g_bg_surface;
static int g_bg_w, g_bg_h;
static unsigned g_bg_accent;
static double g_bg_built;

static void bg_build(int w, int h)
{
    if (g_bg_surface && (g_bg_w != w || g_bg_h != h)) {
        cairo_surface_destroy(g_bg_surface);
        g_bg_surface = NULL;
    }
    if (!g_bg_surface)
        g_bg_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);

    cairo_t *cr = cairo_create(g_bg_surface);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, h);
    cairo_pattern_add_color_stop_rgb(bg, 0.0,
        R_(C_BG_TOP), G_(C_BG_TOP), B_(C_BG_TOP));
    cairo_pattern_add_color_stop_rgb(bg, 1.0,
        R_(C_BG), G_(C_BG), B_(C_BG));
    cairo_set_source(cr, bg);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);
    cairo_pattern_destroy(bg);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_pattern_t *glow = cairo_pattern_create_radial(
        w * 0.70, 40.0, 10.0, w * 0.70, 40.0, 620.0);
    cairo_pattern_add_color_stop_rgba(glow, 0.0, R_(C_ACCENT), G_(C_ACCENT),
                                     B_(C_ACCENT), 0.045);
    cairo_pattern_add_color_stop_rgba(glow, 1.0, R_(C_ACCENT), G_(C_ACCENT),
                                     B_(C_ACCENT), 0.0);
    cairo_set_source(cr, glow);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);
    cairo_destroy(cr);

    g_bg_w = w;
    g_bg_h = h;
    g_bg_accent = accent_rgb;
    g_bg_built = mono_sec();
}

static void paint_background(cairo_t *cr)
{
    int w = (int)WIN_W, h = (int)WIN_H;
    int size_changed = !g_bg_surface || g_bg_w != w || g_bg_h != h;
    int accent_changed = g_bg_accent != accent_rgb;
    if (size_changed ||
        (accent_changed && mono_sec() - g_bg_built >= 0.1))
        bg_build(w, h);

    cairo_set_source_surface(cr, g_bg_surface, 0, 0);
    cairo_paint(cr);
}

static void paint_content(cairo_t *cr)
{
    g_hit_count = 0;

    paint_background(cr);
    paint_sidebar(cr);
    paint_header(cr);

    switch (g_ui.page) {
    case PAGE_PACKAGES:
        paint_search(cr, CONTENT_X, SEARCH_Y, CONTENT_W, SEARCH_H);
        paint_list(cr, 0);
        break;
    case PAGE_UNINSTALL:
        paint_search(cr, CONTENT_X, SEARCH_Y, CONTENT_W, SEARCH_H);
        paint_list(cr, 1);
        break;
    case PAGE_ABOUT:
        page_about(cr);
        break;
    default:
        break;
    }

    paint_console(cr);
    paint_footer(cr);

    if (g_confirm_open)
        paint_confirm(cr);
}

/* ------------------------------------------------------------------ */
/*  Wayland backend                                                    */
/* ------------------------------------------------------------------ */

static void buffer_release(void *data, struct wl_buffer *wl_buffer)
{
    (void)wl_buffer;
    FrameBuf *b = data;
    b->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    App *a = data;
    wl_callback_destroy(cb);
    a->frame_cb = NULL;
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static int app_draw(App *a)
{
    if (!a->configured || a->width <= 0 || a->height <= 0)
        return 0;
    if (a->buf.busy || a->frame_cb)
        return 0;

    int stride = a->width * 4;
    size_t size = (size_t)stride * (size_t)a->height;

    /* Reuse the mapped buffer between frames; only reallocate on resize. */
    if (a->buf.wl && a->buf.size != size) {
        wl_buffer_destroy(a->buf.wl);
        a->buf.wl = NULL;
        munmap(a->buf.data, a->buf.size);
        a->buf.data = NULL;
    }
    if (!a->buf.wl) {
        int fd = memfd_create("jarch-shm", MFD_CLOEXEC);
        if (fd < 0)
            return 0;
        if (ftruncate(fd, (off_t)size) < 0) {
            close(fd);
            return 0;
        }
        void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            close(fd);
            return 0;
        }

        struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
        uint32_t fmt = a->has_argb ? WL_SHM_FORMAT_ARGB8888
                                  : WL_SHM_FORMAT_XRGB8888;
        struct wl_buffer *wl_buf = wl_shm_pool_create_buffer(
            pool, 0, a->width, a->height, stride, fmt);
        wl_shm_pool_destroy(pool);
        close(fd);

        a->buf.wl = wl_buf;
        a->buf.data = data;
        a->buf.size = size;
        a->buf.app = a;
        wl_buffer_add_listener(wl_buf, &buffer_listener, &a->buf);
    }
    a->buf.busy = 1;
    void *data = a->buf.data;
    struct wl_buffer *wl_buf = a->buf.wl;

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        data,
        a->has_argb ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24,
        a->width, a->height, stride);
    cairo_t *cr = cairo_create(surf);
    paint_content(cr);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);

    wl_surface_attach(a->surface, wl_buf, 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, a->width, a->height);
    a->frame_cb = wl_surface_frame(a->surface);
    wl_callback_add_listener(a->frame_cb, &frame_listener, a);
    wl_surface_commit(a->surface);
    return 1;
}

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)shm;
    App *a = data;
    if (format == WL_SHM_FORMAT_ARGB8888)
        a->has_argb = 1;
}

static const struct wl_shm_listener shm_listener = {
    .format = shm_format,
};

static void pointer_enter(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    (void)surface;
    App *a = data;
    a->pointer_serial = serial;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    a->dirty = 1;
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface)
{
    (void)pointer;
    (void)serial;
    (void)surface;
    App *a = data;
    g_ui.hover = -1;
    a->dirty = 1;
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
                           uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    (void)time;
    App *a = data;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    int idx = hit_at(a->pointer_x, a->pointer_y);
    g_ui.hover = idx;
    a->dirty = 1;

    if (a->cursor_dev) {
        uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
        if (idx >= 0) {
            int kind = g_hits[idx].kind;
            if (kind == HIT_SEARCH && g_ui.search_focus)
                shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
            else if (kind == HIT_NAV || kind == HIT_UPDATE ||
                     kind == HIT_ROW || kind == HIT_REMOVE ||
                     kind == HIT_INSTALL ||
                     kind == HIT_CONSOLE_CLOSE || kind == HIT_CONFIRM_OK ||
                     kind == HIT_CONFIRM_CANCEL || kind == HIT_SEARCH)
                shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        }
        wp_cursor_shape_device_v1_set_shape(a->cursor_dev,
                                           a->pointer_serial, shape);
    }
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    (void)pointer;
    (void)time;
    App *a = data;
    if (button != 0x110) /* BTN_LEFT */
        return;

    a->pointer_serial = serial;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        int idx = hit_at(a->pointer_x, a->pointer_y);
        if (idx >= 0 && g_hits[idx].kind == HIT_TITLE) {
            xdg_toplevel_move(a->toplevel, a->seat, serial);
            return;
        }
        if (idx >= 0 && g_confirm_open &&
            g_hits[idx].kind != HIT_CONFIRM_OK &&
            g_hits[idx].kind != HIT_CONFIRM_CANCEL)
            idx = -1;
        g_ui.pressed = idx;
    } else {
        int idx = hit_at(a->pointer_x, a->pointer_y);
        if (g_confirm_open && idx >= 0 &&
            g_hits[idx].kind != HIT_CONFIRM_OK &&
            g_hits[idx].kind != HIT_CONFIRM_CANCEL)
            idx = -1;
        if (g_ui.pressed >= 0 && idx == g_ui.pressed)
            ui_activate(a, idx);
        g_ui.pressed = -1;
    }
    a->dirty = 1;
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
                         uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer;
    (void)time;
    (void)data;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
        return;

    static double accum;
    accum += wl_fixed_to_double(value);
    while (accum >= 10.0) {
        ui_scroll(3.0);
        accum -= 10.0;
    }
    while (accum <= -10.0) {
        ui_scroll(-3.0);
        accum += 10.0;
    }
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)data;
    (void)pointer;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer,
                               uint32_t axis_source)
{
    (void)data;
    (void)pointer;
    (void)axis_source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis)
{
    (void)data;
    (void)pointer;
    (void)time;
    (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete)
{
    (void)data;
    (void)pointer;
    (void)axis;
    (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

/* ------------------------------------------------------------------ */
/*  Keyboard                                                           */
/* ------------------------------------------------------------------ */

static size_t utf8_seq_len(unsigned char c)
{
    if (c < 0x80)
        return 1;
    if ((c & 0xE0) == 0xC0)
        return 2;
    if ((c & 0xF0) == 0xE0)
        return 3;
    if ((c & 0xF8) == 0xF0)
        return 4;
    return 0;
}

static int utf8_prev(const char *s, int pos)
{
    if (pos <= 0)
        return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80)
        pos--;
    return pos;
}

static int utf8_next(const char *s, int pos)
{
    int len = (int)strlen(s);
    if (pos >= len)
        return len;
    pos++;
    while (pos < len && ((unsigned char)s[pos] & 0xC0) == 0x80)
        pos++;
    return pos;
}

static int search_key(App *a, uint32_t key, xkb_keysym_t sym, int ctrl)
{
    int len = (int)strlen(g_search);

    if (sym == XKB_KEY_Escape) {
        g_search[0] = '\0';
        g_search_cursor = 0;
        g_ui.search_focus = 0;
        g_ui.scroll[g_ui.page] = 0.0;
        return 1;
    }
    if (sym == XKB_KEY_Tab) {
        g_ui.search_focus = 0;
        ui_set_page((g_ui.page + 1) % PAGE_COUNT);
        return 1;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)
        return 1;
    if (sym == XKB_KEY_BackSpace) {
        if (g_search_cursor > 0) {
            int p = utf8_prev(g_search, g_search_cursor);
            memmove(g_search + p, g_search + g_search_cursor,
                    (size_t)(len - g_search_cursor + 1));
            g_search_cursor = p;
        }
        g_ui.scroll[g_ui.page] = 0.0;
        return 1;
    }
    if (sym == XKB_KEY_Delete) {
        if (g_search_cursor < len) {
            int nx = utf8_next(g_search, g_search_cursor);
            memmove(g_search + g_search_cursor, g_search + nx,
                    (size_t)(len - nx + 1));
        }
        return 1;
    }
    if (sym == XKB_KEY_Left) {
        g_search_cursor = utf8_prev(g_search, g_search_cursor);
        return 1;
    }
    if (sym == XKB_KEY_Right) {
        g_search_cursor = utf8_next(g_search, g_search_cursor);
        return 1;
    }
    if (sym == XKB_KEY_Home) {
        g_search_cursor = 0;
        return 1;
    }
    if (sym == XKB_KEY_End) {
        g_search_cursor = len;
        return 1;
    }
    if (ctrl) {
        if (sym == XKB_KEY_u || sym == XKB_KEY_U) {
            g_search[0] = '\0';
            g_search_cursor = 0;
            g_ui.scroll[g_ui.page] = 0.0;
        }
        return 1;
    }

    char tmp[16];
    int got = a->xkb_state
        ? xkb_state_key_get_utf8(a->xkb_state, key + 8, tmp, sizeof tmp)
        : 0;
    for (int i = 0; i < got; ) {
        unsigned char c = (unsigned char)tmp[i];
        size_t clen = utf8_seq_len(c);
        if (!clen || (size_t)(got - i) < clen) {
            i++;
            continue;
        }
        if (clen == 1 && (c < 0x20 || c == 0x7F)) {
            i++;
            continue;
        }
        if (len + (int)clen > (int)sizeof g_search - 1)
            break;
        memmove(g_search + g_search_cursor + clen,
                g_search + g_search_cursor,
                (size_t)(len - g_search_cursor + 1));
        memcpy(g_search + g_search_cursor, tmp + i, clen);
        g_search_cursor += (int)clen;
        len += (int)clen;
        i += (int)clen;
    }
    g_ui.scroll[g_ui.page] = 0.0;
    return 1;
}

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
                            uint32_t format, int32_t fd, uint32_t size)
{
    (void)keyboard;
    App *a = data;

    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !a->xkb_ctx) {
        close(fd);
        return;
    }

    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;

    struct xkb_keymap *km = xkb_keymap_new_from_string(
        a->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km)
        return;

    struct xkb_state *st = xkb_state_new(km);
    if (!st) {
        xkb_keymap_unref(km);
        return;
    }

    xkb_state_unref(a->xkb_state);
    xkb_keymap_unref(a->xkb_keymap);
    a->xkb_keymap = km;
    a->xkb_state = st;
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)data; (void)keyboard; (void)serial; (void)surface; (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface)
{
    (void)data; (void)keyboard; (void)serial; (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
                         uint32_t serial, uint32_t time,
                         uint32_t key, uint32_t state)
{
    (void)keyboard;
    (void)serial;
    (void)time;
    App *a = data;

    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !a->xkb_state)
        return;

    a->dirty = 1;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);
    int ctrl = xkb_state_mod_name_is_active(
        a->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;

    if (ctrl && (sym == XKB_KEY_q || sym == XKB_KEY_Q || sym == XKB_KEY_w)) {
        a->quit = 1;
        return;
    }

    if (g_confirm_open) {
        if (sym == XKB_KEY_Escape)
            g_confirm_open = 0;
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)
            confirm_accept();
        return;
    }

    if (g_ui.search_focus) {
        search_key(a, key, sym, ctrl);
        return;
    }

    if (sym == XKB_KEY_Tab) {
        ui_set_page((g_ui.page + 1) % PAGE_COUNT);
        return;
    }
    if (sym == XKB_KEY_slash || sym == XKB_KEY_KP_Divide) {
        g_ui.search_focus = 1;
        return;
    }
    if (sym == XKB_KEY_Down)
        ui_scroll(1.0);
    else if (sym == XKB_KEY_Up)
        ui_scroll(-1.0);
    else if (sym == XKB_KEY_Page_Down)
        ui_scroll(8.0);
    else if (sym == XKB_KEY_Page_Up)
        ui_scroll(-8.0);
    else if (sym == XKB_KEY_Escape) {
        g_search[0] = '\0';
        g_search_cursor = 0;
        g_confirm_open = 0;
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
                               uint32_t serial, uint32_t dep,
                               uint32_t lat, uint32_t lock, uint32_t group)
{
    (void)keyboard;
    (void)serial;
    App *a = data;
    if (a->xkb_state)
        xkb_state_update_mask(a->xkb_state, dep, lat, lock, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
                                 int32_t rate, int32_t delay)
{
    (void)data;
    (void)keyboard;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

/* ------------------------------------------------------------------ */
/*  Seat                                                               */
/* ------------------------------------------------------------------ */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    App *a = data;

    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->pointer, &pointer_listener, a);
        if (a->cursor_mgr)
            a->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(
                a->cursor_mgr, a->pointer);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ------------------------------------------------------------------ */
/*  xdg-shell                                                          */
/* ------------------------------------------------------------------ */

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xs,
                                  uint32_t serial)
{
    App *a = data;
    xdg_surface_ack_configure(xs, serial);
    a->configured = 1;
    a->dirty = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    (void)t;
    (void)states;
    App *a = data;
    if (width > 0 && height > 0) {
        a->width = width;
        a->height = height;
        WIN_W = width;
        WIN_H = height;
    }
    a->dirty = 1;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    App *a = data;
    a->quit = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void decoration_configure(void *data,
                                 struct zxdg_toplevel_decoration_v1 *dec,
                                 uint32_t mode)
{
    (void)data;
    (void)dec;
    (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {
    .configure = decoration_configure,
};

/* ------------------------------------------------------------------ */
/*  Registry                                                           */
/* ------------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *iface, uint32_t ver)
{
    App *a = data;

    if (!strcmp(iface, wl_compositor_interface.name)) {
        a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                        ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        wl_shm_add_listener(a->shm, &shm_listener, a);
    } else if (!strcmp(iface, wl_seat_interface.name)) {
        a->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                  ver < 5 ? ver : 5);
        wl_seat_add_listener(a->seat, &seat_listener, a);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(a->wm_base, &wm_base_listener, a);
    } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
        a->deco_manager = wl_registry_bind(
            reg, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
        a->cursor_mgr = wl_registry_bind(
            reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg,
                                   uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */
/*  Startup / event loop                                               */
/* ------------------------------------------------------------------ */

static int wayland_start(App *a)
{
    a->display = wl_display_connect(NULL);
    if (!a->display) {
        fprintf(stderr, "%s: cannot connect to a Wayland display\n", APP_NAME);
        return 0;
    }

    a->registry = wl_display_get_registry(a->display);
    wl_registry_add_listener(a->registry, &registry_listener, a);
    wl_display_roundtrip(a->display);

    if (!a->compositor || !a->shm || !a->wm_base) {
        fprintf(stderr, "%s: the compositor is missing wl_compositor, "
                        "wl_shm or xdg_wm_base\n", APP_NAME);
        return 0;
    }

    a->width = (int)DESIGN_W;
    a->height = (int)DESIGN_H;

    a->surface = wl_compositor_create_surface(a->compositor);
    a->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, a->surface);
    xdg_surface_add_listener(a->xdg_surface, &xdg_surface_listener, a);
    a->toplevel = xdg_surface_get_toplevel(a->xdg_surface);
    xdg_toplevel_add_listener(a->toplevel, &toplevel_listener, a);
    xdg_toplevel_set_title(a->toplevel, APP_NAME);
    xdg_toplevel_set_app_id(a->toplevel, APP_NAME);
    xdg_toplevel_set_min_size(a->toplevel, (int32_t)MIN_W, (int32_t)MIN_H);

    if (a->deco_manager) {
        a->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, a->toplevel);
        zxdg_toplevel_decoration_v1_add_listener(
            a->decoration, &decoration_listener, a);
        zxdg_toplevel_decoration_v1_set_mode(
            a->decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }

    if (a->cursor_mgr && a->pointer && !a->cursor_dev)
        a->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(
            a->cursor_mgr, a->pointer);

    wl_surface_commit(a->surface);
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Live control socket                                                */
/* ------------------------------------------------------------------ */

#define CTL_MAX_ACCEPTS 8
#define CTL_MAX_READS   32

static void ctl_path(char *buf, size_t n)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    int len;
    if (rt && rt[0])
        len = snprintf(buf, n, "%s/jarch-ctl.sock", rt);
    else
        len = snprintf(buf, n, "/tmp/jarch-ctl-%u.sock", (unsigned)getuid());
    if (len < 0 || (size_t)len >= n)
        buf[0] = '\0';
}

/* Remove only the socket path we actually created, never another
 * instance's replacement. */
static void ctl_unlink_owned(const char *path, dev_t dev, ino_t ino)
{
    if (!path || !*path || (dev == 0 && ino == 0))
        return;
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) &&
        st.st_dev == dev && st.st_ino == ino)
        unlink(path);
}

/* One line from JTLab: "accent #RRGGBB", "rainbow on|off|toggle", "quit". */
static void ctl_handle_line(App *a, char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;

    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t' ||
                     line[n - 1] == '\r' || line[n - 1] == '\n'))
        line[--n] = '\0';

    if (!*line)
        return;

    if (!strcmp(line, "quit")) {
        a->quit = 1;
        return;
    }

    if (!strncmp(line, "accent", 6) &&
        (line[6] == ' ' || line[6] == '\t')) {
        const char *arg = line + 6;
        while (*arg == ' ' || *arg == '\t')
            arg++;
        unsigned rgb;
        if (accent_parse(arg, &rgb)) {
            if (rainbow_mode)
                rainbow_set(0, mono_sec()); /* explicit colour takes over */
            accent_set(rgb);
            a->dirty = 1;
        }
        return;
    }

    if (!strncmp(line, "rainbow", 7) &&
        (line[7] == '\0' || line[7] == ' ' || line[7] == '\t')) {
        const char *arg = line + 7;
        while (*arg == ' ' || *arg == '\t')
            arg++;
        int on;
        if (!*arg || !strcmp(arg, "toggle"))
            on = !rainbow_mode;
        else if (!strcmp(arg, "on"))
            on = 1;
        else if (!strcmp(arg, "off"))
            on = 0;
        else
            return;
        rainbow_set(on, mono_sec());
        a->dirty = 1;
    }
}

static void ctl_close_client(App *a)
{
    if (a->ctl_client_fd >= 0) {
        close(a->ctl_client_fd);
        a->ctl_client_fd = -1;
    }
    a->ctl_len = 0;
    /* Move the next queued connection in so its command is not lost. */
    if (a->ctl_queued_count > 0) {
        a->ctl_client_fd = a->ctl_queued[0];
        memmove(a->ctl_queued, a->ctl_queued + 1,
                (size_t)(a->ctl_queued_count - 1) * sizeof a->ctl_queued[0]);
        a->ctl_queued_count--;
    }
}

static void ctl_process(App *a, int flush)
{
    size_t start = 0;
    for (size_t i = 0; i < a->ctl_len; i++) {
        if (a->ctl_buf[i] != '\n')
            continue;
        a->ctl_buf[i] = '\0';
        ctl_handle_line(a, a->ctl_buf + start);
        start = i + 1;
    }
    if (start > 0) {
        memmove(a->ctl_buf, a->ctl_buf + start, a->ctl_len - start);
        a->ctl_len -= start;
    }
    if (flush && a->ctl_len > 0) {
        a->ctl_buf[a->ctl_len] = '\0';
        ctl_handle_line(a, a->ctl_buf);
        a->ctl_len = 0;
    }
}

static void ctl_read_client(App *a)
{
    if (a->ctl_client_fd < 0)
        return;

    char buf[128];
    for (int r = 0; r < CTL_MAX_READS; r++) {
        ssize_t n = read(a->ctl_client_fd, buf, sizeof buf);
        if (n > 0) {
            size_t room = sizeof a->ctl_buf - 1 - a->ctl_len;
            if ((size_t)n > room) {
                ctl_close_client(a);
                return;
            }
            memcpy(a->ctl_buf + a->ctl_len, buf, (size_t)n);
            a->ctl_len += (size_t)n;
            ctl_process(a, 0);
            continue;
        }
        if (n == 0) {
            ctl_process(a, 1);
            ctl_close_client(a);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            ctl_process(a, 1);
            ctl_close_client(a);
            return;
        }
        return;
    }
}

static void ctl_accept(App *a)
{
    for (int i = 0; i < CTL_MAX_ACCEPTS; i++) {
        int fd = accept4(a->ctl_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (a->ctl_client_fd >= 0) {
            int cap = (int)(sizeof a->ctl_queued / sizeof a->ctl_queued[0]);
            if (a->ctl_queued_count < cap)
                a->ctl_queued[a->ctl_queued_count++] = fd;
            else
                close(fd);
            continue;
        }
        a->ctl_client_fd = fd;
        a->ctl_len = 0;
    }
}

static int ctl_start(App *a)
{
    char path[256];
    ctl_path(path, sizeof path);
    if (!*path)
        return 0;

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path))
        return 0;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);

    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return 0;

    /* A Unix socket's mode is fixed at bind() time; keep it private. */
    mode_t old_umask = umask(0077);
    int bound = bind(fd, (struct sockaddr *)&addr, sizeof addr);
    umask(old_umask);
    if (bound < 0) {
        close(fd);
        return 0;
    }

    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) {
        close(fd);
        return 0;
    }
    a->ctl_dev = st.st_dev;
    a->ctl_ino = st.st_ino;

    if (listen(fd, 8) < 0) {
        close(fd);
        ctl_unlink_owned(path, a->ctl_dev, a->ctl_ino);
        return 0;
    }
    a->ctl_fd = fd;
    return 1;
}

static void ctl_cleanup(App *a)
{
    while (a->ctl_client_fd >= 0 || a->ctl_queued_count > 0)
        ctl_close_client(a);
    if (a->ctl_fd >= 0) {
        char path[256];
        ctl_path(path, sizeof path);
        ctl_unlink_owned(path, a->ctl_dev, a->ctl_ino);
        close(a->ctl_fd);
        a->ctl_fd = -1;
    }
}

static int pump(App *a, int timeout)
{
    while (wl_display_prepare_read(a->display) != 0) {
        if (wl_display_dispatch_pending(a->display) < 0)
            return -1;
    }
    wl_display_flush(a->display);

    struct pollfd fds[5];
    int n = 1;
    fds[0].fd = wl_display_get_fd(a->display);
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    int jobfd = g_job.running ? g_job.fd : -1;
    int job_slot = -1;
    if (jobfd >= 0) {
        job_slot = n;
        fds[n].fd = jobfd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        n++;
    }
    int dbfd = g_db.running ? g_db.fd : -1;
    int db_slot = -1;
    if (dbfd >= 0) {
        db_slot = n;
        fds[n].fd = dbfd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        n++;
    }
    int ctl_slot = -1, cli_slot = -1;
    if (a->ctl_fd >= 0) {
        ctl_slot = n;
        fds[n].fd = a->ctl_fd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        n++;
    }
    if (a->ctl_client_fd >= 0) {
        cli_slot = n;
        fds[n].fd = a->ctl_client_fd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        n++;
    }

    int r = poll(fds, (nfds_t)n, timeout);
    if (r <= 0) {
        wl_display_cancel_read(a->display);
        if (r < 0 && errno != EINTR)
            return -1;
        return 0;
    }

    if (fds[0].revents & POLLIN) {
        if (wl_display_read_events(a->display) < 0)
            return -1;
    } else {
        wl_display_cancel_read(a->display);
        if (fds[0].revents & (POLLERR | POLLHUP))
            return -1;
    }

    if (job_slot >= 0 &&
        (fds[job_slot].revents & (POLLIN | POLLHUP | POLLERR)))
        job_read();
    if (db_slot >= 0 &&
        (fds[db_slot].revents & (POLLIN | POLLHUP | POLLERR)))
        db_read();
    if (ctl_slot >= 0 && (fds[ctl_slot].revents & POLLIN))
        ctl_accept(a);
    if (cli_slot >= 0 &&
        (fds[cli_slot].revents & (POLLIN | POLLHUP | POLLERR)))
        ctl_read_client(a);

    if (wl_display_dispatch_pending(a->display) < 0)
        return -1;
    return 0;
}

static void app_cleanup(App *a)
{
    if (a->buf.wl) {
        wl_buffer_destroy(a->buf.wl);
        a->buf.wl = NULL;
    }
    if (a->buf.data) {
        munmap(a->buf.data, a->buf.size);
        a->buf.data = NULL;
    }
    if (a->frame_cb) {
        wl_callback_destroy(a->frame_cb);
        a->frame_cb = NULL;
    }
    if (a->cursor_dev)
        wp_cursor_shape_device_v1_destroy(a->cursor_dev);
    if (a->cursor_mgr)
        wp_cursor_shape_manager_v1_destroy(a->cursor_mgr);
    if (a->decoration)
        zxdg_toplevel_decoration_v1_destroy(a->decoration);
    if (a->deco_manager)
        zxdg_decoration_manager_v1_destroy(a->deco_manager);
    if (a->keyboard)
        wl_keyboard_destroy(a->keyboard);
    if (a->pointer)
        wl_pointer_destroy(a->pointer);
    if (a->seat)
        wl_seat_destroy(a->seat);
    if (a->toplevel)
        xdg_toplevel_destroy(a->toplevel);
    if (a->xdg_surface)
        xdg_surface_destroy(a->xdg_surface);
    if (a->surface)
        wl_surface_destroy(a->surface);
    if (a->wm_base)
        xdg_wm_base_destroy(a->wm_base);
    if (a->shm)
        wl_shm_destroy(a->shm);
    if (a->compositor)
        wl_compositor_destroy(a->compositor);
    if (a->registry)
        wl_registry_destroy(a->registry);
    if (a->xkb_state)
        xkb_state_unref(a->xkb_state);
    if (a->xkb_keymap)
        xkb_keymap_unref(a->xkb_keymap);
    if (a->xkb_ctx)
        xkb_context_unref(a->xkb_ctx);
    if (a->display)
        wl_display_disconnect(a->display);
    if (g_job.fd >= 0) {
        close(g_job.fd);
        g_job.fd = -1;
    }
    if (g_db.fd >= 0) {
        close(g_db.fd);
        g_db.fd = -1;
    }
    ctl_cleanup(a);
}

static void usage(const char *argv0)
{
    printf("usage: %s [#RRGGBB] [--accent #RRGGBB] [rainbow] [--page NAME]\n",
           argv0);
    printf("  rainbow        cycle the accent (or --rainbow)\n");
    printf("  --page NAME    packages, uninstall or about\n");
}

static int page_from_name(const char *name)
{
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (!strcasecmp(name, PAGE_NAMES[i]))
            return i;
    }
    if (!strcasecmp(name, "package"))
        return PAGE_PACKAGES;
    if (!strcasecmp(name, "remove"))
        return PAGE_UNINSTALL;
    return -1;
}

int main(int argc, char **argv)
{
    signal(SIGCHLD, SIG_DFL);

    font_config_load();
    accent_config_load();

    if (!accent_cli(&argc, argv)) {
        usage(argv[0]);
        return 2;
    }

    int page = PAGE_PACKAGES;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--page") && i + 1 < argc) {
            int p = page_from_name(argv[++i]);
            if (p < 0) {
                fprintf(stderr, "%s: unknown page '%s'\n", argv[0], argv[i]);
                return 2;
            }
            page = p;
        } else if (!strncmp(argv[i], "--page=", 7)) {
            int p = page_from_name(argv[i] + 7);
            if (p < 0) {
                fprintf(stderr, "%s: unknown page '%s'\n", argv[0],
                        argv[i] + 7);
                return 2;
            }
            page = p;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-v")) {
            printf("%s %s\n", APP_NAME, APP_VERSION);
            return 0;
        } else {
            fprintf(stderr, "%s: unknown argument '%s'\n", argv[0], argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    pm_detect();
    pkg_sync_installed();

    g_ui.page = page;
    g_ui.hover = -1;
    g_ui.pressed = -1;

    App a;
    memset(&a, 0, sizeof a);
    g_app = &a;
    a.ctl_fd = -1;
    a.ctl_client_fd = -1;
    a.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

    if (!wayland_start(&a)) {
        app_cleanup(&a);
        return 1;
    }

    ctl_start(&a);

    /* Repository packages load in the background while the window runs. */
    db_load_start();

    while (!a.quit) {
        if (rainbow_mode && accent_tick(mono_sec()))
            a.dirty = 1;
        /* Animate the job spinner at 10 Hz rather than at the compositor's
         * refresh rate: a full repaint just for a spinner is wasted work. */
        if (g_job.running) {
            double now = mono_sec();
            if (now - a.last_job_anim >= 0.1) {
                a.dirty = 1;
                a.last_job_anim = now;
            }
        }

        if (a.dirty && app_draw(&a))
            a.dirty = 0;

        int timeout = (!a.configured || a.dirty || rainbow_mode ||
                       g_job.running) ? 100 : -1;
        if (pump(&a, timeout) < 0)
            break;
    }

    /* A running update is deliberately left alone on quit: the child
     * continues in the background so pacman/apt/dnf is never interrupted. */
    app_cleanup(&a);
    return 0;
}
