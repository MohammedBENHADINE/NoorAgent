// Noor pull-down shade (LVGL 8.3.x). See noor_shade.h.
//
// Layout (320x480 portrait): a container on the top layer, initially parked
// off-screen at y=-SHADE_H, animated down to y=0 on open. A full-screen scrim
// behind it dims the face and closes the shade when its exposed area is tapped.
// Sections top→bottom: header (tap to close), volume, personas, hub status.
//
// Threading: the control-plane fetch task never touches widgets. A GUI-task
// lv_timer polls noor_control_data_version() and rebuilds the persona list /
// status label only when the data changes (same pattern as the face timer).

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "noor_shade.h"
#include "noor_control.h"
#include "app_config.h"      /* CONTROL_BASE_URL */
#include "AudioPipeline.h"   /* audio_codec_set_volume() */

/* ---- palette (matches the face) ---- */
#define SH_BG      0x081C10
#define SH_PANEL   0x0E2C1A
#define SH_ACTIVE  0x35F06B
#define SH_HILITE  0x7CFFA6
#define SH_TEXT    0xBFEFCE
#define SH_OFF     0x5A6E60

/* ---- geometry ---- */
#define SCR_W        320
#define SCR_H        480
#define SHADE_H      452
#define PAD          16
#define INNER_W      (SCR_W - 2 * PAD)   /* 288 */
#define PERSONA_ROW_H 46
#define VOL_DEFAULT  75

/* ---- widgets ---- */
static lv_obj_t  *s_scrim;
static lv_obj_t  *s_shade;
static lv_obj_t  *s_vol_icon, *s_vol_pct;
static lv_obj_t  *s_persona_box;   /* scrollable container of persona buttons */
static lv_obj_t  *s_status_lbl;
static lv_timer_t *s_timer;

static bool     s_open = false;
static uint32_t s_applied_version = (uint32_t)-1;

/* Snapshot of personas backing the on-screen buttons; a button's user_data is
 * its index here, so a tap can recover the id without touching the model. */
static noor_persona_t s_ui_personas[NOOR_MAX_PERSONAS];
static int            s_ui_count = 0;

/* ---------------- open / close ---------------- */

static void shade_y_exec(void *o, int32_t v) { lv_obj_set_y((lv_obj_t *)o, v); }

static void scrim_show(bool on)
{
    if (on) {
        lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void close_ready_cb(lv_anim_t *a) { (void)a; scrim_show(false); }

static void animate_y(int32_t to, lv_anim_ready_cb_t ready_cb)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_shade);
    lv_anim_set_exec_cb(&a, shade_y_exec);
    lv_anim_set_values(&a, lv_obj_get_y(s_shade), to);
    lv_anim_set_time(&a, 260);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    if (ready_cb) lv_anim_set_ready_cb(&a, ready_cb);
    lv_anim_start(&a);
}

void noor_shade_open(void)
{
    if (s_open) return;
    s_open = true;
    scrim_show(true);
    animate_y(0, NULL);
}

void noor_shade_close(void)
{
    if (!s_open) return;
    s_open = false;
    animate_y(-SHADE_H, close_ready_cb);
}

/* ---------------- gestures ---------------- */

static void screen_gesture_cb(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) == LV_DIR_BOTTOM) {
        lv_indev_wait_release(lv_indev_get_act());   /* swallow the follow-on click (no barge-in) */
        noor_shade_open();
    }
}

static void shade_gesture_cb(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) == LV_DIR_TOP) {
        lv_indev_wait_release(lv_indev_get_act());
        noor_shade_close();
    }
}

static void close_click_cb(lv_event_t *e) { (void)e; noor_shade_close(); }

/* ---------------- volume ---------------- */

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

static void build_volume(lv_obj_t *parent, int y)
{
    s_vol_icon = lv_label_create(parent);
    lv_label_set_text(s_vol_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(s_vol_icon, lv_color_hex(SH_ACTIVE), 0);
    lv_obj_set_pos(s_vol_icon, PAD, y);

    lv_obj_t *sl = lv_slider_create(parent);
    lv_obj_set_size(sl, 190, 8);
    lv_obj_set_pos(sl, PAD + 34, y + 4);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, VOL_DEFAULT, LV_ANIM_OFF);
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(sl, lv_color_hex(SH_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 5, LV_PART_MAIN);
    lv_obj_set_style_border_width(sl, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(SH_ACTIVE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 5, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(SH_HILITE), LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(sl, vol_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_vol_pct = lv_label_create(parent);
    lv_label_set_text_fmt(s_vol_pct, "%d", VOL_DEFAULT);
    lv_obj_set_style_text_color(s_vol_pct, lv_color_hex(SH_HILITE), 0);
    lv_obj_set_pos(s_vol_pct, PAD + 238, y);

    audio_codec_set_volume(VOL_DEFAULT);   /* sync codec to the slider start value */
}

/* ---------------- personas ---------------- */

static void persona_click_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < s_ui_count) {
        noor_control_select_persona(s_ui_personas[i].id);
    }
}

static void add_persona_btn(int i, const char *text, bool active, bool enabled)
{
    lv_obj_t *b = lv_btn_create(s_persona_box);
    lv_obj_set_size(b, INNER_W - 12, PERSONA_ROW_H - 6);
    lv_obj_set_pos(b, 0, i * PERSONA_ROW_H);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(active ? SH_ACTIVE : SH_PANEL), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);   /* shadows are far too slow to sw-render here */

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l,
        lv_color_hex(active ? SH_BG : (enabled ? SH_TEXT : SH_OFF)), 0);
    lv_obj_center(l);

    if (enabled) {
        lv_obj_set_user_data(b, (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, persona_click_cb, LV_EVENT_CLICKED, NULL);
    } else {
        lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void rebuild_personas(void)
{
    lv_obj_clean(s_persona_box);   /* GUI task: safe */

    int active_idx = -1;
    s_ui_count = noor_control_get_personas(s_ui_personas, NOOR_MAX_PERSONAS, &active_idx);

    if (s_ui_count == 0) {
        add_persona_btn(0, "No personas (hub offline)", false, false);
        return;
    }
    for (int i = 0; i < s_ui_count; i++) {
        const char *name = s_ui_personas[i].name[0] ? s_ui_personas[i].name
                                                     : s_ui_personas[i].id;
        add_persona_btn(i, name, i == active_idx, true);
    }
}

/* ---------------- hub status ---------------- */

static void rebuild_status(void)
{
    noor_hub_status_t st;
    if (noor_control_get_status(&st)) {
        lv_label_set_text_fmt(s_status_lbl, "%s %s  [%s]\n%s",
            st.name[0] ? st.name : "hub",
            st.version,
            st.health[0] ? st.health : "?",
            st.detail);
    } else {
        lv_label_set_text(s_status_lbl, "Cube: unavailable");
    }
}

/* ---------------- data poll ---------------- */

static void shade_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t v = noor_control_data_version();
    if (v == s_applied_version) return;
    s_applied_version = v;
    rebuild_personas();
    rebuild_status();
}

/* ---------------- section label helper ---------------- */

static lv_obj_t *section_label(lv_obj_t *parent, const char *txt, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(SH_OFF), 0);
    lv_obj_set_pos(l, PAD, y);
    return l;
}

/* ---------------- build ---------------- */

void noor_shade_create(lv_obj_t *screen)
{
    /* Scrim: full-screen dim layer behind the shade; tap to close. */
    s_scrim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_scrim);
    lv_obj_set_size(s_scrim, SCR_W, SCR_H);
    lv_obj_set_pos(s_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scrim, 110, 0);
    lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_scrim, close_click_cb, LV_EVENT_CLICKED, NULL);

    /* Shade panel, parked off-screen above. */
    s_shade = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_shade, SCR_W, SHADE_H);
    lv_obj_set_pos(s_shade, 0, -SHADE_H);
    lv_obj_set_style_bg_color(s_shade, lv_color_hex(SH_BG), 0);
    lv_obj_set_style_bg_opa(s_shade, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_shade, 0, 0);
    lv_obj_set_style_border_width(s_shade, 2, 0);
    lv_obj_set_style_border_color(s_shade, lv_color_hex(SH_PANEL), 0);
    lv_obj_set_style_border_side(s_shade, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_pad_all(s_shade, 0, 0);
    lv_obj_set_style_shadow_width(s_shade, 0, 0);   /* default theme adds one; its blur
                                                     * bleeds onto the screen + WDT-stalls draw */
    lv_obj_clear_flag(s_shade, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_shade, LV_OBJ_FLAG_CLICKABLE);   /* catch swipe-up + block taps falling to scrim */
    lv_obj_add_event_cb(s_shade, shade_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* Header: a full-width bar; tapping it (or swiping up) closes the shade. */
    lv_obj_t *hdr = lv_btn_create(s_shade);
    lv_obj_set_size(hdr, SCR_W, 40);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(SH_PANEL), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(hdr, 0, 0);
    lv_obj_add_event_cb(hdr, close_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ht = lv_label_create(hdr);
    lv_label_set_text(ht, LV_SYMBOL_UP "  MENU");
    lv_obj_set_style_text_color(ht, lv_color_hex(SH_HILITE), 0);
    lv_obj_center(ht);

    /* Volume. */
    section_label(s_shade, "VOLUME", 56);
    build_volume(s_shade, 78);

    /* Personas (scrollable). */
    section_label(s_shade, "PERSONA", 122);
    s_persona_box = lv_obj_create(s_shade);
    lv_obj_remove_style_all(s_persona_box);
    lv_obj_set_size(s_persona_box, INNER_W, 210);
    lv_obj_set_pos(s_persona_box, PAD, 146);
    lv_obj_set_style_pad_all(s_persona_box, 0, 0);
    lv_obj_set_scroll_dir(s_persona_box, LV_DIR_VER);

    /* Cube (hub) status — label + its URL. */
    section_label(s_shade, "CUBE", 372);
#ifdef CONTROL_BASE_URL
    {
        const char *u = CONTROL_BASE_URL;
        if (strncmp(u, "https://", 8) == 0) u += 8;
        else if (strncmp(u, "http://", 7) == 0) u += 7;
        lv_obj_t *url = lv_label_create(s_shade);
        lv_label_set_text(url, u);
        lv_obj_set_style_text_color(url, lv_color_hex(SH_HILITE), 0);
        lv_obj_set_pos(url, PAD + 54, 372);
    }
#endif
    s_status_lbl = lv_label_create(s_shade);
    lv_label_set_text(s_status_lbl, "Cube: unavailable");
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(SH_TEXT), 0);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status_lbl, INNER_W);
    lv_obj_set_pos(s_status_lbl, PAD, 394);

    /* Initial empty render + open gesture on the main screen. */
    rebuild_personas();
    rebuild_status();
    lv_obj_add_event_cb(screen, screen_gesture_cb, LV_EVENT_GESTURE, NULL);

    s_timer = lv_timer_create(shade_timer_cb, 250, NULL);
}
