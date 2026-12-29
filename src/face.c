/* Two white rounded rectangles; black shapes on top act as eyelids. */
#include "yuki.h"
#include <math.h>
#include <stdlib.h>

typedef struct { double hl, hr, w, low, top, slant, lx, ly; } Pose;
/* hl/hr eye height, w width, low: happy lid, top: upper lid, slant >0 sad <0 angry */
static const Pose POSES[] = {
    [EMO_NEUTRAL]   = { 1.00, 1.00, 1.00, 0,   0,    0,    0,    0    },
    [EMO_HAPPY]     = { 0.95, 0.95, 1.08, 1,   0,    0,    0,    0    },
    [EMO_SAD]       = { 0.80, 0.80, 0.95, 0,   0.18,  1,   0,    0.10 },
    [EMO_ANGRY]     = { 0.80, 0.80, 1.00, 0,   0.18, -1,   0,    0    },
    [EMO_SURPRISED] = { 1.22, 1.22, 1.10, 0,   0,    0,    0,   -0.05 },
    [EMO_THINK]     = { 1.00, 0.55, 1.00, 0,   0,    0,    0.25,-0.22 },
    [EMO_LOVE]      = { 1.05, 1.05, 1.12, 0.8, 0,    0,    0,    0    },
    [EMO_SLEEP]     = { 0.06, 0.06, 1.05, 0,   0,    0,    0,    0.20 },
};
static Pose cur = { 0, 0, 1, 0, 0, 0, 0, 0 };
static Emotion emo = EMO_NEUTRAL;
static double blink = 1, next_blink = 3, wake = -1, look, next_look = 2, look_to, t;

void face_set(Emotion e) { emo = e; }
void face_blink(void) { blink = 0; }
void face_wake(void) { wake = 0; cur = (Pose){ 0, 0, 1, 0, 0, 0, 0, 0 }; }

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > h / 2) r = h / 2;
    if (r > w / 2) r = w / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
    cairo_close_path(cr);
}
static void ease(double *v, double to, double dt) { *v += (to - *v) * (1 - exp(-dt * 12)); }

void face_draw(cairo_t *cr, double W, double H, double dt, int typing, int bounce) {
    t += dt;
    Pose p = POSES[emo];
    if (typing && emo == EMO_NEUTRAL) p.ly = 0.18;              /* look at the text */
    if (wake >= 0) {                                            /* slit, then two blinks */
        double before = wake;
        wake += dt;
        if (wake < 0.9) p.hl = p.hr = 0.08;
        if ((before < 1.5 && wake >= 1.5) || (before < 1.95 && wake >= 1.95)) blink = 0;
        if (wake > 2.4) wake = -1;
    }
    if (emo == EMO_NEUTRAL && !typing && wake < 0 && (next_look -= dt) < 0) {
        next_look = 1.5 + rand() % 30 / 10.0;
        look_to = (rand() % 3 - 1) * 0.22;
    }
    ease(&look, emo == EMO_NEUTRAL && !typing ? look_to : 0, dt);
    ease(&cur.hl, p.hl, dt); ease(&cur.hr, p.hr, dt); ease(&cur.w, p.w, dt);
    ease(&cur.low, p.low, dt); ease(&cur.top, p.top, dt); ease(&cur.slant, p.slant, dt);
    ease(&cur.lx, p.lx, dt); ease(&cur.ly, p.ly, dt);

    if ((next_blink -= dt) < 0 && emo != EMO_SLEEP && wake < 0) { blink = 0; next_blink = 2.5 + rand() % 40 / 10.0; }
    double squeeze = 1;
    if (blink < 1) { blink += dt / 0.22; squeeze = blink < 1 ? fabs(1 - 2 * blink) * 0.95 + 0.05 : 1; }

    double u = fmin(W / 8.0, H / 5.5), ew = u * 1.45 * cur.w, gap = u * 1.1;
    double cy = H * 0.36 + cur.ly * u + sin(t * 1.6) * u * 0.025;
    if (bounce) cy += fabs(sin(t * 6)) * u * 0.12;
    for (int i = 0; i < 2; i++) {
        double h = u * 1.8 * (i ? cur.hr : cur.hl) * squeeze;
        if (h < u * 0.07) h = u * 0.07;
        double cx = W / 2 + (i ? 1 : -1) * (gap / 2 + u * 0.72) + (look + cur.lx) * u;
        double x = cx - ew / 2, y = cy - h / 2;
        cairo_set_source_rgb(cr, 1, 1, 1);
        rrect(cr, x, y, ew, h, u * 0.45);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0, 0, 0);
        if (cur.low > 0.02) {                                   /* half circle from below */
            double r = ew * 0.72;
            cairo_arc(cr, cx, y + h + r - h * 0.48 * cur.low, r, 0, 2 * M_PI);
            cairo_fill(cr);
        }
        if (cur.top > 0.01) {
            double side = i ? -1 : 1, d = h * cur.top, s = h * 0.22 * cur.slant * side;
            cairo_move_to(cr, x - 4, y - 4);
            cairo_line_to(cr, x + ew + 4, y - 4);
            cairo_line_to(cr, x + ew + 4, y + d - s);
            cairo_line_to(cr, x - 4, y + d + s);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
    }
}
