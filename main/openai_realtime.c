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

static const char *TAG = "OPENAI_RT";

/* ---- audio framing ---- */
#define FRAME_BYTES        160                 /* 20 ms of G711A @ 8 kHz     */
#define FRAMES_PER_SEND    5                   /* send mic audio every 100 ms */
#define SEND_RAW_BYTES     (FRAME_BYTES * FRAMES_PER_SEND)
#define PLAYER_CHUNK_BYTES FRAME_BYTES         /* player drains 1 item / 20 ms */
#define MAX_PLAYBACK_LEAD_US (3500 * 1000)     /* keep <=3.5 s queued (queue=256*20ms=5.1s) */

/* ---- websocket rx reassembly ---- */
#define RX_BUF_SIZE (96 * 1024)                /* PSRAM; server JSON events   */

static esp_websocket_client_handle_t s_ws;
static recorder_pipeline_handle_t    s_rec;
static player_pipeline_handle_t      s_play;

static char    *s_rx_buf;
static size_t   s_rx_len;
static volatile bool s_session_ready = false;
static int64_t  s_play_until_us = 0;           /* pacing of player queue      */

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
        ESP_LOGI(TAG, "session ready - start talking!");
    } else if (strcmp(t, "input_audio_buffer.speech_started") == 0) {
        ESP_LOGI(TAG, "[user speaking]");
    } else if (strcmp(t, "input_audio_buffer.speech_stopped") == 0) {
        ESP_LOGI(TAG, "[user stopped, waiting for reply]");
    } else if (strcmp(t, "response.done") == 0) {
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

static void mic_task(void *arg)
{
    uint8_t *raw = heap_caps_malloc(SEND_RAW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* base64 of 800 B = 1068 B + JSON wrapper */
    static char msg[1600];
    static uint8_t b64[1200];

    recorder_pipeline_run(s_rec);
    player_pipeline_run(s_play);

    while (1) {
        int got = 0;
        while (got < SEND_RAW_BYTES) {
            int r = recorder_pipeline_read(s_rec, (char *)raw + got, SEND_RAW_BYTES - got);
            if (r > 0) got += r;
            else vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (!s_session_ready) continue;   /* keep draining mic, send nothing */

        size_t b64len = 0;
        if (mbedtls_base64_encode(b64, sizeof(b64), &b64len, raw, SEND_RAW_BYTES) != 0) continue;
        b64[b64len] = 0;

        int n = snprintf(msg, sizeof(msg),
                         "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", b64);
        if (n > 0 && n < (int)sizeof(msg)) {
            ws_send_json(msg);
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

    static char headers[256];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", OPENAI_API_KEY);

    static char uri[128];
    snprintf(uri, sizeof(uri), "wss://api.openai.com/v1/realtime?model=%s", OPENAI_REALTIME_MODEL);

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

    xTaskCreatePinnedToCore(mic_task, "mic_uplink", 8192, NULL, 10, NULL, 1);
    ESP_LOGI(TAG, "started: %s", uri);
}

void openai_realtime_interrupt(void)
{
    /* a) tell the model to stop generating the current reply */
    ws_send_json("{\"type\":\"response.cancel\"}");
 
    /* b) drop any of its speech already queued -> speaker silent immediately */
    if (s_play) {
        player_pipeline_flush(s_play);
    }
 
    /* c) clear the input buffer so your next words start a clean turn */
    ws_send_json("{\"type\":\"input_audio_buffer.clear\"}");
 
    /* reset playback pacing clock (see enqueue_playback) */
    s_play_until_us = 0;
 
    ESP_LOGI(TAG, "interrupted - listening");
}