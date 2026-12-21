/*
 * gen-icon - draws the jarch application icon with cairo and writes a PNG.
 *
 *   cc -O2 -o gen-icon gen-icon.c $(pkg-config --cflags --libs cairo) -lm
 *   ./gen-icon jarch.png
 *
 * The artwork mirrors icons/jarch.svg: a parcel on a dark disc, an amber
 * tape band and a small green status bead, in the same family as the
 * jtsettings cog icon.
 */

#include <cairo/cairo.h>
#include <math.h>
#include <stdio.h>

#define PI 3.14159265358979323846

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

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "jarch.png";
    const int S = 256;

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
    cairo_t *cr = cairo_create(surf);

    /* soft glow behind the disc */
    cairo_pattern_t *glow = cairo_pattern_create_radial(
        128.0, 118.0, 8.0, 128.0, 118.0, 112.0);
    cairo_pattern_add_color_stop_rgba(glow, 0.0, 1, 1, 1, 0.16);
    cairo_pattern_add_color_stop_rgba(glow, 1.0, 1, 1, 1, 0.0);
    cairo_set_source(cr, glow);
    cairo_arc(cr, 128.0, 118.0, 112.0, 0.0, 2.0 * PI);
    cairo_fill(cr);
    cairo_pattern_destroy(glow);

    /* dark disc */
    cairo_pattern_t *disc = cairo_pattern_create_linear(0, 28, 0, 224);
    cairo_pattern_add_color_stop_rgb(disc, 0.0, 0x10 / 255.0, 0x11 / 255.0, 0x13 / 255.0);
    cairo_pattern_add_color_stop_rgb(disc, 1.0, 3 / 255.0, 3 / 255.0, 3 / 255.0);
    cairo_set_source(cr, disc);
    cairo_arc(cr, 128.0, 126.0, 98.0, 0.0, 2.0 * PI);
    cairo_fill(cr);
    cairo_pattern_destroy(disc);

    cairo_set_source_rgba(cr, 0x40 / 255.0, 0x40 / 255.0, 0x40 / 255.0, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_arc(cr, 128.0, 126.0, 98.0, 0.0, 2.0 * PI);
    cairo_stroke(cr);

    /* parcel body and lid */
    cairo_pattern_t *box = cairo_pattern_create_linear(0, 94, 0, 174);
    cairo_pattern_add_color_stop_rgb(box, 0.0, 1, 1, 1);
    cairo_pattern_add_color_stop_rgb(box, 1.0, 0xD8 / 255.0, 0xD8 / 255.0, 0xD8 / 255.0);
    cairo_set_source(cr, box);
    rounded_rect(cr, 78.0, 108.0, 100.0, 66.0, 10.0);
    cairo_fill(cr);
    rounded_rect(cr, 70.0, 94.0, 116.0, 26.0, 9.0);
    cairo_fill(cr);
    cairo_pattern_destroy(box);

    /* lid highlight */
    cairo_set_source_rgba(cr, 1, 1, 1, 0.55);
    rounded_rect(cr, 78.0, 99.0, 100.0, 3.0, 1.5);
    cairo_fill(cr);

    /* amber tape band */
    cairo_pattern_t *tape = cairo_pattern_create_linear(0, 94, 0, 174);
    cairo_pattern_add_color_stop_rgb(tape, 0.0, 0xF2 / 255.0, 0xB2 / 255.0, 0x5C / 255.0);
    cairo_pattern_add_color_stop_rgb(tape, 1.0, 0xCE / 255.0, 0x8A / 255.0, 0x2F / 255.0);
    cairo_set_source(cr, tape);
    rounded_rect(cr, 117.0, 94.0, 22.0, 80.0, 3.0);
    cairo_fill(cr);
    cairo_pattern_destroy(tape);

    /* green status bead, shared with the jtsettings icon */
    cairo_set_source_rgb(cr, 0x66 / 255.0, 0xB3 / 255.0, 0x66 / 255.0);
    cairo_arc(cr, 193.0, 155.0, 6.0, 0.0, 2.0 * PI);
    cairo_fill(cr);

    cairo_destroy(cr);
    cairo_surface_flush(surf);

    cairo_status_t st = cairo_surface_write_to_png(surf, out);
    cairo_surface_destroy(surf);

    if (st != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "gen-icon: cannot write %s: %s\n",
                out, cairo_status_to_string(st));
        return 1;
    }
    return 0;
}
