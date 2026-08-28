#pragma once
/*
 * Noor pull-down shade — a quick-settings menu that slides down from the top
 * of the screen on a top→bottom swipe, over the untouched full-screen face.
 * Holds: volume, a persona/coach picker, and hub status (fed by the control
 * plane, noor_control.*). Everything is empty-safe: with no hub data the
 * persona/status sections show disabled placeholders.
 *
 * Call noor_shade_create() once from noor_face_create(), passing the main
 * screen so the open gesture can be wired onto it (it coexists with the
 * whole-screen barge-in tap — a tap barges in, a swipe opens the shade).
 */
#include "lvgl.h"

void noor_shade_create(lv_obj_t *screen);
void noor_shade_open(void);
void noor_shade_close(void);
