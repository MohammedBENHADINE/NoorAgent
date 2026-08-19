// Noor — animated robotic face for the LVGL screen (LVGL 8.3.x).
//
// A full-screen green "face": two rounded-rect glowing eyes and a 5-bar
// equalizer mouth. It reflects the conversation state — sleepy when idle,
// alert while you talk, and lip-syncing while the assistant answers.
//
// Design reference (non-LVGL mockup): the states, geometry and palette here
// mirror the published preview 1:1.
#ifndef NOOR_FACE_H
#define NOOR_FACE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

typedef enum {
    NOOR_FACE_DISCONNECTED = 0, // booting / no websocket link
    NOOR_FACE_IDLE,             // sleepy: no one talking
    NOOR_FACE_LISTENING,        // user is speaking
    NOOR_FACE_THINKING,         // user stopped, awaiting the reply
    NOOR_FACE_SPEAKING,         // assistant is answering
} noor_face_state_t;

// Build the face on `parent` (normally the active screen) and start its
// driving lv_timer. Also makes the whole screen tappable for barge-in
// (tap -> openai_realtime_interrupt()). Call from the LVGL/GUI task.
void noor_face_create(lv_obj_t *parent);

// Thread-safe. The face's lv_timer (LVGL/GUI task) picks the change up on its
// next tick, so this is safe to call from the websocket/audio tasks WITHOUT
// holding the LVGL lock — it only stores an int.
void noor_face_set_state(noor_face_state_t state);
noor_face_state_t noor_face_get_state(void);

#ifdef __cplusplus
}
#endif

#endif // NOOR_FACE_H
