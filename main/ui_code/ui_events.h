// Hand-simplified: only the interrupt button callback remains.
#ifndef _SQUARELINE_PROJECT_UI_EVENTS_H
#define _SQUARELINE_PROJECT_UI_EVENTS_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

void screen1_key(lv_event_t * e);   // Interrupt button

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif