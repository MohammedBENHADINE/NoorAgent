// Noor — animated robotic face (LVGL 8.3.x). See noor_face.h.
//
// Everything is a plain rounded rectangle, circle, or bar so the look matches
// the design mockup exactly and stays cheap to render on the ESP32-S3.
//
// Screen is 320x480 portrait. Coordinates below are in that space.
//
//   Eyes  : two 96x108 rounded rects (r34), centres at (90,170) & (230,170).
//           "Lid" and blink are done with transform_height, which grows/shrinks
//           the drawn box symmetrically about the object centre, so the eye
//           centre stays put at y=170. Drawn height = 108 + 2*transform_height.
//   Mouth : five 14px bars centred on y=330, spaced 26px from x=101. Bar height
//           is also driven with transform_height (grows both ways = a mouth).
//   Rings : two circles pulsing out from screen centre while listening.
//   Dots  : three bouncing dots while thinking.
//   Zzz   : a drifting "z z z" label while idle.
//
// The face_timer (GUI task) polls the shared state, applies look changes,
// schedules blinks, breathes the idle glow, and drives the speaking mouth.

#include <stdlib.h>
#include <stdint.h>

#include "noor_face.h"
#include "openai_realtime.h"
#include "AudioPipeline.h"    /* audio_codec_set_volume() */

/* SquareLine bitmap fonts already compiled into the app (declared in ui.h). */
LV_FONT_DECLARE(ui_font_Font32);

/* ---- palette (hex; converted to RGB565 by lv_color_hex) ---- */
#define COL_SCREEN   0x04120A
#define COL_ACTIVE   0x35F06B
#define COL_RESTING  0x1F9E48
#define COL_THINK    0x2BD85F
#define COL_HILITE   0x7CFFA6
#define COL_OFF      0x5A6E60

/* ---- geometry ---- */
#define EYE_W        96
#define EYE_H        108
#define EYE_R        34
#define EYE_L_X      42          /* 90 - EYE_W/2  */
#define EYE_R_X      182         /* 230 - EYE_W/2 */
#define EYE_Y        116         /* 170 - EYE_H/2 */

#define BAR_W        14
#define BAR_H        8
#define BAR_STEP     26          /* BAR_W + 12 gap */
#define BAR_X0       101
#define BAR_TOP      326         /* 330 - BAR_H/2 */

#define BLINK_TH     (-50)       /* transform_height that squints the eye to ~8px */

#define TIMER_PERIOD_MS 40

/* ---- widgets ---- */
static lv_obj_t *s_eye_l, *s_eye_r;
static lv_obj_t *s_bar[5];
static lv_obj_t *s_ring[2];
static lv_obj_t *s_dot[3];
static lv_obj_t *s_zzz;
static lv_obj_t *s_vol_icon, *s_vol_pct;
static lv_timer_t *s_timer;

/* ---- state ---- */
static volatile noor_face_state_t s_state   = NOOR_FACE_DISCONNECTED;
static noor_face_state_t          s_applied = (noor_face_state_t)-1;
static int32_t  s_lid          = -31;   /* current eye lid target (transform_height) */
static int32_t  s_breathe_val  = 16;    /* idle glow pulse */
static int8_t   s_breathe_dir  = 1;
static int32_t  s_blink_ms     = 3000;
static int32_t  s_mouth_ms     = 0;
static uint8_t  s_slow_tick    = 0;     /* halves the breathe update rate */

/* ---- exec callbacks (var, value) ---- */
static void eye_exec(void *o, int32_t v)  { lv_obj_set_style_transform_height((lv_obj_t *)o, v, 0); }
static void bar_exec(void *o, int32_t v)  { lv_obj_set_style_transform_height((lv_obj_t *)o, v, 0); }
static void dot_exec(void *o, int32_t v)  { lv_obj_set_style_translate_y((lv_obj_t *)o, -v, 0); }

static void ring_exec(void *o, int32_t v) /* v: 0..100 */
{
    lv_obj_t *r = (lv_obj_t *)o;
    int32_t th = -45 + (v * 90) / 100;                 /* drawn size 60..240 */
    lv_obj_set_style_transform_width(r, th, 0);
    lv_obj_set_style_transform_height(r, th, 0);
    lv_obj_set_style_border_opa(r, (lv_opa_t)(((100 - v) * 150) / 100), 0);
}

static void zzz_exec(void *o, int32_t v)  /* v: 0..100 */
{
    lv_obj_t *z = (lv_obj_t *)o;
    lv_obj_set_style_translate_y(z, -(v * 40) / 100, 0);
    lv_obj_set_style_translate_x(z,  (v * 20) / 100, 0);
    lv_opa_t op = (v < 25) ? (lv_opa_t)(v * 255 / 25)
                           : (lv_opa_t)(255 - (v - 25) * 255 / 75);
    lv_obj_set_style_text_opa(z, op, 0);
}

/* ---- small anim starters ---- */
static void anim_eye_to(lv_obj_t *e, int32_t to, uint32_t t)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, e);
    lv_anim_set_exec_cb(&a, eye_exec);
    lv_anim_set_values(&a, lv_obj_get_style_transform_height(e, LV_PART_MAIN), to);
    lv_anim_set_time(&a, t);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

static void do_blink(void)
{
    lv_obj_t *eyes[2] = { s_eye_l, s_eye_r };
    for (int i = 0; i < 2; i++) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, eyes[i]);
        lv_anim_set_exec_cb(&a, eye_exec);
        lv_anim_set_values(&a, s_lid, BLINK_TH);
        lv_anim_set_time(&a, 90);
        lv_anim_set_playback_time(&a, 120);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    }
}

static void start_wave(void)   /* listening mouth: gentle staggered ripple */
{
    for (int i = 0; i < 5; i++) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_bar[i]);
        lv_anim_set_exec_cb(&a, bar_exec);
        lv_anim_set_values(&a, 1, 12);
        lv_anim_set_time(&a, 700);
        lv_anim_set_playback_time(&a, 700);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_delay(&a, i * 120);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    }
}

static void start_ring(int k)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_ring[k]);
    lv_anim_set_exec_cb(&a, ring_exec);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_time(&a, 1600);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_delay(&a, k * 800);
    lv_anim_start(&a);
}

static void start_dot(int k)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_dot[k]);
    lv_anim_set_exec_cb(&a, dot_exec);
    lv_anim_set_values(&a, 0, 8);
    lv_anim_set_time(&a, 350);
    lv_anim_set_playback_time(&a, 350);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_delay(&a, k * 160);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

static void start_zzz(void)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_zzz);
    lv_anim_set_exec_cb(&a, zzz_exec);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_time(&a, 3400);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

/* ---- apply a whole state (runs on the GUI task) ---- */
static void apply_state(noor_face_state_t st)
{
    lv_color_t col;
    int32_t lid, eglow, bar_flat;
    bool wave = false, rings = false, dots = false, zzz = false;

    switch (st) {
    case NOOR_FACE_LISTENING:
        col = lv_color_hex(COL_ACTIVE);  lid = 6;   eglow = 28; bar_flat = 0;  wave = true; rings = true; break;
    case NOOR_FACE_THINKING:
        col = lv_color_hex(COL_THINK);   lid = -7;  eglow = 20; bar_flat = -2; dots = true; break;
    case NOOR_FACE_SPEAKING:
        col = lv_color_hex(COL_ACTIVE);  lid = 0;   eglow = 32; bar_flat = 0;  break;   /* bars driven by timer */
    case NOOR_FACE_DISCONNECTED:
        col = lv_color_hex(COL_OFF);     lid = -49; eglow = 6;  bar_flat = -1; break;
    case NOOR_FACE_IDLE:
    default:
        col = lv_color_hex(COL_RESTING); lid = -31; eglow = 16; bar_flat = 0;  zzz = true; break;
    }
    s_lid = lid;
    s_breathe_val = eglow;

    /* eyes */
    lv_obj_t *eyes[2] = { s_eye_l, s_eye_r };
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(eyes[i], col, 0);
        lv_obj_set_style_shadow_color(eyes[i], col, 0);
        lv_obj_set_style_shadow_width(eyes[i], eglow, 0);
        anim_eye_to(eyes[i], lid, 260);
    }

    /* mouth bars: stop any wave, recolour, then set per-state shape */
    for (int i = 0; i < 5; i++) {
        lv_anim_del(s_bar[i], bar_exec);
        lv_obj_set_style_bg_color(s_bar[i], col, 0);
        lv_obj_set_style_shadow_color(s_bar[i], col, 0);
    }
    if (wave) {
        start_wave();
    } else if (st == NOOR_FACE_SPEAKING) {
        for (int i = 0; i < 5; i++) lv_obj_set_style_transform_height(s_bar[i], 0, 0);
    } else {
        for (int i = 0; i < 5; i++) lv_obj_set_style_transform_height(s_bar[i], bar_flat, 0);
    }

    /* rings */
    for (int k = 0; k < 2; k++) {
        if (rings) {
            lv_obj_set_style_border_color(s_ring[k], col, 0);
            lv_obj_clear_flag(s_ring[k], LV_OBJ_FLAG_HIDDEN);
            start_ring(k);
        } else {
            lv_anim_del(s_ring[k], ring_exec);
            lv_obj_set_style_border_opa(s_ring[k], LV_OPA_TRANSP, 0);
            lv_obj_add_flag(s_ring[k], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* thinking dots */
    for (int k = 0; k < 3; k++) {
        if (dots) {
            lv_obj_set_style_bg_color(s_dot[k], col, 0);
            lv_obj_set_style_shadow_color(s_dot[k], col, 0);
            lv_obj_clear_flag(s_dot[k], LV_OBJ_FLAG_HIDDEN);
            start_dot(k);
        } else {
            lv_anim_del(s_dot[k], dot_exec);
            lv_obj_set_style_translate_y(s_dot[k], 0, 0);
            lv_obj_add_flag(s_dot[k], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* sleepy zzz */
    if (zzz) {
        lv_obj_clear_flag(s_zzz, LV_OBJ_FLAG_HIDDEN);
        start_zzz();
    } else {
        lv_anim_del(s_zzz, zzz_exec);
        lv_obj_set_style_translate_y(s_zzz, 0, 0);
        lv_obj_set_style_translate_x(s_zzz, 0, 0);
        lv_obj_add_flag(s_zzz, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---- the driver ---- */
static void face_timer_cb(lv_timer_t *t)
{
    (void)t;
    noor_face_state_t st = s_state;   /* volatile read */

    if (st != s_applied) {
        apply_state(st);
        s_applied = st;
    }

    /* periodic blink (only where eyes are open) */
    if (st == NOOR_FACE_IDLE || st == NOOR_FACE_LISTENING || st == NOOR_FACE_SPEAKING) {
        s_blink_ms -= TIMER_PERIOD_MS;
        if (s_blink_ms <= 0) {
            do_blink();
            s_blink_ms = 2600 + (rand() % 3200);
        }
    } else {
        s_blink_ms = 2200;
    }

    /* idle "breathing": slow glow pulse on the eyes, at half rate */
    if (st == NOOR_FACE_IDLE) {
        if (++s_slow_tick >= 2) {
            s_slow_tick = 0;
            s_breathe_val += s_breathe_dir;
            if (s_breathe_val >= 22) { s_breathe_val = 22; s_breathe_dir = -1; }
            if (s_breathe_val <= 10) { s_breathe_val = 10; s_breathe_dir =  1; }
            lv_obj_set_style_shadow_width(s_eye_l, s_breathe_val, 0);
            lv_obj_set_style_shadow_width(s_eye_r, s_breathe_val, 0);
        }
    }

    /* speaking: retarget the equalizer bars on a talking rhythm */
    if (st == NOOR_FACE_SPEAKING) {
        s_mouth_ms -= TIMER_PERIOD_MS;
        if (s_mouth_ms <= 0) {
            s_mouth_ms = 85;
            for (int i = 0; i < 5; i++) {
                int cw = 46 - (i < 2 ? (2 - i) : (i - 2)) * 15;   /* centre bars swing taller */
                if (cw < 12) cw = 12;
                int h = 10 + rand() % (14 + cw);
                lv_obj_set_style_transform_height(s_bar[i], (h - BAR_H) / 2, 0);
            }
        }
    }
}

/* ---- construction ---- */
static void deco(lv_obj_t *o)
{
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
}

static lv_obj_t *make_eye(lv_obj_t *p, int x)
{
    lv_obj_t *e = lv_obj_create(p);
    lv_obj_set_size(e, EYE_W, EYE_H);
    lv_obj_set_pos(e, x, EYE_Y);
    lv_obj_set_style_radius(e, EYE_R, 0);
    lv_obj_set_style_bg_opa(e, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_spread(e, 0, 0);
    lv_obj_set_style_shadow_opa(e, 190, 0);
    deco(e);
    return e;
}

static lv_obj_t *make_bar(lv_obj_t *p, int x)
{
    lv_obj_t *b = lv_obj_create(p);
    lv_obj_set_size(b, BAR_W, BAR_H);
    lv_obj_set_pos(b, x, BAR_TOP);
    lv_obj_set_style_radius(b, BAR_W / 2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(b, 8, 0);
    lv_obj_set_style_shadow_spread(b, 0, 0);
    lv_obj_set_style_shadow_opa(b, 150, 0);
    deco(b);
    return b;
}

static lv_obj_t *make_ring(lv_obj_t *p)
{
    lv_obj_t *r = lv_obj_create(p);
    lv_obj_set_size(r, 150, 150);
    lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(COL_ACTIVE), 0);
    lv_obj_set_style_border_width(r, 2, 0);
    lv_obj_set_style_border_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_align(r, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
    return r;
}

static lv_obj_t *make_dot(lv_obj_t *p, int x)
{
    lv_obj_t *d = lv_obj_create(p);
    lv_obj_set_size(d, 13, 13);
    lv_obj_set_pos(d, x, 320);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(d, 10, 0);
    lv_obj_set_style_shadow_spread(d, 0, 0);
    lv_obj_set_style_shadow_opa(d, 160, 0);
    deco(d);
    lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    return d;
}

static void face_click_cb(lv_event_t *e)
{
    (void)e;
    openai_realtime_interrupt();   /* tap-anywhere barge-in */
}

/* ---- volume slider (its own touch zone; dragging it never barges in) ---- */
#define VOL_DEFAULT 75

static void vol_changed_cb(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int v = lv_slider_get_value(sl);
    audio_codec_set_volume(v);
    if (s_vol_pct)  lv_label_set_text_fmt(s_vol_pct, "%d", v);
    if (s_vol_icon) lv_label_set_text(s_vol_icon,
                        v == 0 ? LV_SYMBOL_MUTE
                               : (v <= 45 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX));
}

static void build_volume(lv_obj_t *parent)
{
    s_vol_icon = lv_label_create(parent);
    lv_label_set_text(s_vol_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(s_vol_icon, lv_color_hex(COL_ACTIVE), 0);
    lv_obj_set_pos(s_vol_icon, 28, 400);

    lv_obj_t *sl = lv_slider_create(parent);
    lv_obj_set_size(sl, 168, 8);
    lv_obj_set_pos(sl, 62, 404);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, VOL_DEFAULT, LV_ANIM_OFF);
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_SCROLLABLE);
    /* track */
    lv_obj_set_style_bg_color(sl, lv_color_hex(0x0e2c1a), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 5, LV_PART_MAIN);
    lv_obj_set_style_border_width(sl, 0, LV_PART_MAIN);
    /* filled indicator */
    lv_obj_set_style_bg_color(sl, lv_color_hex(COL_ACTIVE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 5, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_color(sl, lv_color_hex(COL_ACTIVE), LV_PART_INDICATOR);
    lv_obj_set_style_shadow_width(sl, 10, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_opa(sl, 120, LV_PART_INDICATOR);
    /* knob */
    lv_obj_set_style_bg_color(sl, lv_color_hex(COL_HILITE), LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_color(sl, lv_color_hex(COL_ACTIVE), LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, 14, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(sl, 210, LV_PART_KNOB);
    lv_obj_add_event_cb(sl, vol_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_vol_pct = lv_label_create(parent);
    lv_label_set_text_fmt(s_vol_pct, "%d", VOL_DEFAULT);
    lv_obj_set_style_text_color(s_vol_pct, lv_color_hex(COL_HILITE), 0);
    lv_obj_set_pos(s_vol_pct, 240, 400);

    audio_codec_set_volume(VOL_DEFAULT);   /* sync codec to the slider's start value */
}

static void build_wordmark(lv_obj_t *parent)
{
    lv_obj_t *wm = lv_label_create(parent);
    lv_label_set_text(wm, "NOOR");
    lv_obj_set_style_text_color(wm, lv_color_hex(COL_ACTIVE), 0);
    lv_obj_set_style_text_font(wm, &ui_font_Font32, 0);
    lv_obj_set_style_text_letter_space(wm, 4, 0);
    lv_obj_align(wm, LV_ALIGN_BOTTOM_MID, 2, -12);
}

void noor_face_create(lv_obj_t *parent)
{
    srand((unsigned)lv_tick_get());

    lv_obj_set_style_bg_color(parent, lv_color_hex(COL_SCREEN), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    /* rings first so they sit behind the eyes/mouth */
    s_ring[0] = make_ring(parent);
    s_ring[1] = make_ring(parent);

    s_eye_l = make_eye(parent, EYE_L_X);
    s_eye_r = make_eye(parent, EYE_R_X);

    for (int i = 0; i < 5; i++) s_bar[i] = make_bar(parent, BAR_X0 + i * BAR_STEP);
    for (int i = 0; i < 3; i++) s_dot[i] = make_dot(parent, 127 + i * 27);

    s_zzz = lv_label_create(parent);
    lv_label_set_text(s_zzz, "z z z");
    lv_obj_set_style_text_color(s_zzz, lv_color_hex(COL_HILITE), 0);
    lv_obj_set_pos(s_zzz, 236, 96);
    lv_obj_add_flag(s_zzz, LV_OBJ_FLAG_HIDDEN);

    build_volume(parent);     /* bottom volume slider */
    build_wordmark(parent);   /* green "NOOR" at the bottom */

    /* whole screen is the barge-in touch target */
    lv_obj_add_flag(parent, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(parent, face_click_cb, LV_EVENT_CLICKED, NULL);

    /* first paint + start the driver */
    apply_state(s_state);
    s_applied = s_state;
    s_timer = lv_timer_create(face_timer_cb, TIMER_PERIOD_MS, NULL);
}

void noor_face_set_state(noor_face_state_t state)
{
    s_state = state;
}

noor_face_state_t noor_face_get_state(void)
{
    return s_state;
}
