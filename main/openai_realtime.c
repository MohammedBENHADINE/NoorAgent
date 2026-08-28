/*
 * OpenAI Realtime API client (GA schema, WebSocket transport).
 *
 * Audio in : mic -> recorder pipeline (AEC -> G711 A-law 8 kHz)
 *            -> base64 -> input_audio_buffer.append
 * Audio out: response.output_audio.delta -> base64 decode
 *            -> player pipeline (G711 A-law decode -> speaker)
 *
 * Turn taking: server-side VAD (OpenAI detects when you stop speaking
 * and responds automatically). The board's AEC removes the speaker
 * signal from the mic, so the assistant does not hear itself.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "AudioPipeline.h"
#include "app_config.h"
#include "openai_realtime.h"
#include "ui_code/noor_face.h"

static const char *TAG = "OPENAI_RT";

/* ---- audio framing ---- */
#define FRAME_BYTES        160                 /* 20 ms of G711A @ 8 kHz     */
#define FRAMES_PER_SEND    5                   /* send mic audio every 100 ms */
#define SEND_RAW_BYTES     (FRAME_BYTES * FRAMES_PER_SEND)
#define PLAYER_CHUNK_BYTES FRAME_BYTES         /* player drains 1 item / 20 ms */
#define MAX_PLAYBACK_LEAD_US (3500 * 1000)     /* keep <=3.5 s queued (queue=256*20ms=5.1s) */

/* Mic uplink is split into two tasks so a slow/jittery network never stalls
 * the AFE drain (which caused "AFE_VC: ERROR! rb_out slow!!!"). mic_task only
 * reads the recorder pipeline at real time and hands 100 ms G711A batches to
 * this queue; send_task does base64 + the (blocking) websocket send. On queue
 * overflow (network behind) we drop the OLDEST batch to bound uplink latency.
 * Depth 16 = 1.6 s of jitter absorption. */
#define MIC_TX_QUEUE_DEPTH 16

/* ---- websocket rx reassembly ---- */
#define RX_BUF_SIZE (96 * 1024)                /* PSRAM; server JSON events   */

static esp_websocket_client_handle_t s_ws;
static recorder_pipeline_handle_t    s_rec;
static player_pipeline_handle_t      s_play;

static char    *s_rx_buf;
static size_t   s_rx_len;
static QueueHandle_t s_tx_q;                   /* uint8_t* PSRAM batches, mic->send */
static volatile bool s_session_ready = false;
static int64_t  s_play_until_us = 0;           /* pacing of player queue      */

/* After a barge-in we cancel the reply, but the server may have already sent
 * a burst of audio deltas that are still queued for us to process. Without
 * this flag those stale deltas keep re-filling the player right after we
 * flush it, so the assistant "resumes" ~1 s later. s_drop_audio makes us
 * discard all assistant audio until a genuinely new response starts. */
static volatile bool s_drop_audio      = false;
/* True while the model is actively generating a reply (between the first
 * audio delta / response.created and response.done). Used to keep the face
 * in SPEAKING until the *played* audio has actually drained, rather than
 * dropping to idle the instant response.done arrives (audio is still queued). */
static volatile bool s_response_active = false;

/* ---------------- helpers ---------------- */

static void ws_send_json(const char *json)
{
    if (s_ws && esp_websocket_client_is_connected(s_ws)) {
        esp_websocket_client_send_text(s_ws, json, strlen(json), pdMS_TO_TICKS(5000));
    }
}

static void send_session_update(void)
{
    static const char *fmt =
        "{\"type\":\"session.update\",\"session\":{"
          "\"type\":\"realtime\","
          "\"output_modalities\":[\"audio\"],"
          "\"instructions\":\"%s\","
          "\"audio\":{"
            "\"input\":{"
              "\"format\":{\"type\":\"audio/pcma\"},"
              "\"noise_reduction\":{\"type\":\"far_field\"},"
              "\"turn_detection\":{\"type\":\"server_vad\"}"
            "},"
            "\"output\":{"
              "\"format\":{\"type\":\"audio/pcma\"},"
              "\"voice\":\"%s\""
            "}"
          "}"
        "}}";
    static char msg[1024];
    snprintf(msg, sizeof(msg), fmt, OPENAI_INSTRUCTIONS, OPENAI_VOICE);
    ws_send_json(msg);
    ESP_LOGI(TAG, "session.update sent (pcma in/out, server VAD, voice=%s)", OPENAI_VOICE);
}

/* Feed decoded audio to the player in 20 ms items, pacing so the player's
 * 256-item queue never overflows (OpenAI bursts audio faster than realtime). */
static void enqueue_playback(const uint8_t *pcm_alaw, size_t len)
{
    int64_t now = esp_timer_get_time();
    if (s_play_until_us < now) {
        s_play_until_us = now;
    }
    for (size_t off = 0; off < len; off += PLAYER_CHUNK_BYTES) {
        if (s_drop_audio) return;   /* barge-in: stop feeding the player mid-buffer */
        size_t n = (len - off) < PLAYER_CHUNK_BYTES ? (len - off) : PLAYER_CHUNK_BYTES;
        player_pipeline_write(s_play, (char *)pcm_alaw + off, n);
        s_play_until_us += 20 * 1000; /* each chunk is 20 ms */
        int64_t lead = s_play_until_us - esp_timer_get_time();
        if (lead > MAX_PLAYBACK_LEAD_US) {
            vTaskDelay(pdMS_TO_TICKS((lead - MAX_PLAYBACK_LEAD_US) / 1000));
        }
    }
}

/* ---------------- server event handling ---------------- */

static void handle_server_event(const char *json, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        ESP_LOGW(TAG, "unparseable event (%u bytes)", (unsigned)len);
        return;
    }
    const cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) { cJSON_Delete(root); return; }
    const char *t = type->valuestring;

    if (strcmp(t, "response.output_audio.delta") == 0) {
        if (s_drop_audio) { cJSON_Delete(root); return; }  /* stale audio after barge-in */
        s_response_active = true;
        noor_face_set_state(NOOR_FACE_SPEAKING);      /* assistant is talking */
        const cJSON *delta = cJSON_GetObjectItem(root, "delta");
        if (cJSON_IsString(delta)) {
            size_t b64len = strlen(delta->valuestring);
            size_t rawcap = (b64len / 4) * 3 + 4;
            uint8_t *raw = heap_caps_malloc(rawcap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (raw) {
                size_t rawlen = 0;
                if (mbedtls_base64_decode(raw, rawcap, &rawlen,
                        (const uint8_t *)delta->valuestring, b64len) == 0 && rawlen > 0) {
                    enqueue_playback(raw, rawlen);
                }
                heap_caps_free(raw);
            }
        }
    } else if (strcmp(t, "session.created") == 0) {
        ESP_LOGI(TAG, "session.created -> configuring");
        send_session_update();
    } else if (strcmp(t, "session.updated") == 0) {
        s_session_ready = true;
        s_drop_audio = false;
        noor_face_set_state(NOOR_FACE_IDLE);          /* connected, waiting */
        ESP_LOGI(TAG, "session ready - start talking!");
    } else if (strcmp(t, "response.created") == 0) {
        /* a genuinely new reply is starting -> stop dropping audio */
        s_drop_audio = false;
        s_response_active = true;
    } else if (strcmp(t, "input_audio_buffer.speech_started") == 0) {
        s_drop_audio = false;                         /* new user turn */
        noor_face_set_state(NOOR_FACE_LISTENING);     /* user is talking */
        ESP_LOGI(TAG, "[user speaking]");
    } else if (strcmp(t, "input_audio_buffer.speech_stopped") == 0) {
        noor_face_set_state(NOOR_FACE_THINKING);      /* awaiting the reply */
        ESP_LOGI(TAG, "[user stopped, waiting for reply]");
    } else if (strcmp(t, "response.done") == 0) {
        /* Response finished generating, but queued audio may still be playing.
         * Only drop straight to idle if no audio ever arrived (e.g. THINKING);
         * otherwise stay SPEAKING and let mic_task flip to idle once the
         * player has actually drained. */
        s_response_active = false;
        if (noor_face_get_state() == NOOR_FACE_THINKING) {
            noor_face_set_state(NOOR_FACE_IDLE);
        }
        ESP_LOGI(TAG, "[response complete]");
    } else if (strcmp(t, "error") == 0) {
        char *s = cJSON_PrintUnformatted(root);
        ESP_LOGE(TAG, "server error: %s", s ? s : "?");
        if (s) cJSON_free(s);
    }
    cJSON_Delete(root);
}

/* ---------------- websocket events ---------------- */

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "websocket connected");
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "websocket disconnected");
        s_session_ready = false;
        noor_face_set_state(NOOR_FACE_DISCONNECTED);
        break;
    case WEBSOCKET_EVENT_DATA:
        /* Text frames (op 0x1) carry JSON; frames may arrive fragmented:
         * reassemble using payload_offset/payload_len. Ignore ping/pong. */
        if (d->op_code == 0x1 || d->op_code == 0x0) {
            if (d->payload_len > RX_BUF_SIZE) {
                ESP_LOGW(TAG, "event too big (%d), dropping", d->payload_len);
                s_rx_len = 0;
                break;
            }
            if (d->payload_offset == 0) {
                s_rx_len = 0;
            }
            memcpy(s_rx_buf + d->payload_offset, d->data_ptr, d->data_len);
            s_rx_len = d->payload_offset + d->data_len;
            if (s_rx_len >= (size_t)d->payload_len) {
                handle_server_event(s_rx_buf, s_rx_len);
                s_rx_len = 0;
            }
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "websocket error");
        break;
    }
}

/* ---------------- mic uplink task ---------------- */

/* Consumer: base64-encode each queued 100 ms batch and push it to the server.
 * The websocket send here can block (up to its 5 s timeout) on a slow link,
 * but that no longer stalls the AFE drain -- it only lets s_tx_q back up, and
 * mic_task drops the oldest batch once it's full. */
static void send_task(void *arg)
{
    /* base64 of 800 B = 1068 B + JSON wrapper */
    static char    msg[1600];
    static uint8_t b64[1200];

    uint8_t *raw;
    while (1) {
        if (xQueueReceive(s_tx_q, &raw, portMAX_DELAY) != pdTRUE) continue;

        size_t b64len = 0;
        if (mbedtls_base64_encode(b64, sizeof(b64), &b64len, raw, SEND_RAW_BYTES) == 0) {
            b64[b64len] = 0;
            int n = snprintf(msg, sizeof(msg),
                             "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", b64);
            if (n > 0 && n < (int)sizeof(msg)) {
                ws_send_json(msg);
            }
        }
        heap_caps_free(raw);
    }
}

/* Producer: drain the recorder pipeline at real time (never blocks on the
 * network) and enqueue 100 ms G711A batches for send_task. Keeping this task
 * off the websocket send is what prevents "AFE_VC: rb_out slow!!!". */
static void mic_task(void *arg)
{
    recorder_pipeline_run(s_rec);
    player_pipeline_run(s_play);

    while (1) {
        uint8_t *raw = heap_caps_malloc(SEND_RAW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!raw) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }

        int got = 0;
        while (got < SEND_RAW_BYTES) {
            int r = recorder_pipeline_read(s_rec, (char *)raw + got, SEND_RAW_BYTES - got);
            if (r > 0) got += r;
            else vTaskDelay(pdMS_TO_TICKS(5));
        }

        /* Once the reply has finished generating AND all queued audio has
         * actually played out, drop the face from speaking back to idle.
         * (~100 ms cadence, this loop.) */
        if (noor_face_get_state() == NOOR_FACE_SPEAKING && !s_response_active &&
            s_play_until_us != 0 && esp_timer_get_time() >= s_play_until_us) {
            noor_face_set_state(NOOR_FACE_IDLE);
        }

        if (!s_session_ready) { heap_caps_free(raw); continue; }  /* keep draining, send nothing */

        /* Hand off to send_task. If it's behind (queue full), drop the oldest
         * batch so uplink latency stays bounded rather than growing unbounded. */
        if (xQueueSend(s_tx_q, &raw, 0) != pdTRUE) {
            uint8_t *stale;
            if (xQueueReceive(s_tx_q, &stale, 0) == pdTRUE) heap_caps_free(stale);
            if (xQueueSend(s_tx_q, &raw, 0) != pdTRUE) heap_caps_free(raw);
        }
    }
}

/* ---------------- public API ---------------- */

void openai_realtime_start(void)
{
    s_rx_buf = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(s_rx_buf);

    s_rec  = recorder_pipeline_open();
    s_play = player_pipeline_open();
    assert(s_rec && s_play);

    static char headers[512];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", REALTIME_BEARER);

    static const char *uri = REALTIME_WS_URI;

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .task_stack = 8192,
        .network_timeout_ms = 10000,
        .reconnect_timeout_ms = 3000,
        .ping_interval_sec = 20,
    };
    s_ws = esp_websocket_client_init(&cfg);
    assert(s_ws);
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    ESP_ERROR_CHECK(esp_websocket_client_start(s_ws));

    s_tx_q = xQueueCreate(MIC_TX_QUEUE_DEPTH, sizeof(uint8_t *));
    assert(s_tx_q);

    /* mic_task on core 1 (real-time AFE drain); send_task on core 0 (blocking
     * TLS writes) so a stalled send can't compete with the mic drain. */
    xTaskCreatePinnedToCore(mic_task,  "mic_uplink", 8192, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(send_task, "mic_send",   8192, NULL, 9,  NULL, 0);
    ESP_LOGI(TAG, "started: %s", uri);
}

void openai_realtime_interrupt(void)
{
    /* Start discarding assistant audio *first*, so any deltas still queued in
     * the websocket task are dropped instead of re-filling the player after
     * the flush below (that was the "resumes after ~1 s" bug). Cleared again
     * on response.created / speech_started. */
    s_drop_audio = true;
    bool was_active = s_response_active;   /* capture before we clear it below */
    s_response_active = false;

    /* a) tell the model to stop generating the current reply -- but only if one
     * is actually in flight, else the server replies response_cancel_not_active
     * and it just clutters the logs. */
    if (was_active) {
        ws_send_json("{\"type\":\"response.cancel\"}");
    }

    /* b) drop any of its speech already queued -> speaker silent immediately */
    if (s_play) {
        player_pipeline_flush(s_play);
    }

    /* c) clear the input buffer so your next words start a clean turn */
    ws_send_json("{\"type\":\"input_audio_buffer.clear\"}");

    /* reset playback pacing clock (see enqueue_playback) */
    s_play_until_us = 0;

    noor_face_set_state(NOOR_FACE_IDLE);   /* stop lip-sync; VAD flips to LISTENING on next speech */

    ESP_LOGI(TAG, "interrupted - listening");
}

void openai_realtime_refresh_session(void)
{
    /* Re-send session.update so the hub re-reads this device's session (the
     * persona is applied hub-side, keyed by the bearer token; see PROTOCOL.md
     * §10). Cheap; takes effect on the next turn. No-op until the session is
     * up -- the initial session.created handshake will configure it anyway. */
    if (s_ws && esp_websocket_client_is_connected(s_ws) && s_session_ready) {
        send_session_update();
        ESP_LOGI(TAG, "session refreshed (persona change)");
    } else {
        ESP_LOGW(TAG, "session refresh skipped: not ready yet");
    }
}