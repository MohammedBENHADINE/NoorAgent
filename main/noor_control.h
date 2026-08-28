#pragma once
/*
 * Noor control plane (REST) — out-of-band from the realtime audio WebSocket.
 *
 * Fetches structured, non-audio data from the hub over HTTPS: the list of
 * personas/coaches and hub/model status (see PROTOCOL.md §10). A background
 * task polls the hub with backoff; the UI reads a thread-safe in-memory model
 * through the getters below. Everything is optional: if the hub is down or the
 * control plane is disabled (OpenAI backend), the getters return empty and the
 * device keeps working normally.
 *
 * Enabled only when CONTROL_BASE_URL is defined (app_config.h). Call
 * noor_control_start() once, after Wi-Fi is up.
 */
#include <stdint.h>
#include <stdbool.h>

#define NOOR_MAX_PERSONAS 12

typedef struct {
    char id[40];
    char name[48];
    char desc[96];
} noor_persona_t;

typedef struct {
    char name[48];
    char version[24];
    char health[16];   /* "ok" | "degraded" | "down" (free-form tolerated) */
    char detail[96];
} noor_hub_status_t;

/* Spawn the fetch task. No-op (and the task never starts) if CONTROL_BASE_URL
 * is undefined. Safe to call once after wifi_connect_blocking(). */
void noor_control_start(void);

/* Copy the current persona list into `out` (up to `max`). Returns the count
 * (0 = none fetched yet / hub offline). If `active_idx` is non-NULL it receives
 * the index of the active persona, or -1 if none/unknown. Thread-safe. */
int noor_control_get_personas(noor_persona_t *out, int max, int *active_idx);

/* Copy the latest hub status into `out`. Returns false if never fetched
 * (caller should render an empty/unavailable state). Thread-safe. */
bool noor_control_get_status(noor_hub_status_t *out);

/* Request selection of a persona by id. Non-blocking: enqueues a POST for the
 * fetch task, which on success updates the model and refreshes the realtime
 * session. No-op if the id is empty or the control plane is disabled. */
void noor_control_select_persona(const char *id);

/* Monotonic counter, bumped whenever the in-memory model changes. The UI can
 * poll this cheaply (from an lv_timer) to know when to rebuild its widgets. */
uint32_t noor_control_data_version(void);
