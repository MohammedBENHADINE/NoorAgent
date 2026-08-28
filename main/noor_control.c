/*
 * Noor control plane (REST) — see noor_control.h and PROTOCOL.md §10.
 *
 * A low-priority background task polls the hub over HTTPS for the persona list
 * and hub status, storing them in a mutex-guarded in-memory model that the UI
 * reads through the getters. Persona selection is enqueued as a command so the
 * UI thread never blocks on the network (same producer / blocking-IO split as
 * mic_task / send_task in openai_realtime.c). Everything degrades to empty when
 * the hub is unreachable; the device never blocks or crashes.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "app_config.h"
#include "noor_control.h"
#include "openai_realtime.h"

static const char *TAG = "NOOR_CTRL";

/* ---------------- shared model (guarded by s_lock) ---------------- */
static SemaphoreHandle_t s_lock;
static noor_persona_t    s_personas[NOOR_MAX_PERSONAS];
static int               s_persona_count = 0;
static int               s_active_idx    = -1;
static noor_hub_status_t s_status;
static bool              s_status_valid  = false;
static volatile uint32_t s_version       = 0;

static void model_bump(void) { s_version++; }   /* call under lock */

/* ---------------- getters (thread-safe, always compiled) ---------------- */

int noor_control_get_personas(noor_persona_t *out, int max, int *active_idx)
{
    if (active_idx) *active_idx = -1;
    if (!s_lock || !out || max <= 0) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_persona_count < max ? s_persona_count : max;
    for (int i = 0; i < n; i++) out[i] = s_personas[i];
    if (active_idx) *active_idx = (s_active_idx < n) ? s_active_idx : -1;
    xSemaphoreGive(s_lock);
    return n;
}

bool noor_control_get_status(noor_hub_status_t *out)
{
    if (!s_lock || !out) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool valid = s_status_valid;
    if (valid) *out = s_status;
    xSemaphoreGive(s_lock);
    return valid;
}

uint32_t noor_control_data_version(void) { return s_version; }

/* Everything below (HTTP + task + select) exists only when a control-plane
 * base URL is configured. Without it the getters above simply return empty. */
#ifdef CONTROL_BASE_URL

#include "esp_http_client.h"
#include "esp_crt_bundle.h"

#define HTTP_TIMEOUT_MS   8000
#define HTTP_BUF_CAP      8192
#define POLL_INTERVAL_MS  45000            /* status re-poll cadence on success */
#define BACKOFF_MIN_MS    3000
#define BACKOFF_MAX_MS    60000
#define CMD_ID_LEN        40

static QueueHandle_t s_cmd_q;              /* pending persona-select ids */

static void copy_str(char *dst, size_t size, const cJSON *item)
{
    dst[0] = '\0';
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(dst, size, "%s", item->valuestring);
    }
}

/* GET `path` into a PSRAM buffer. Returns the malloc'd, NUL-terminated body
 * (caller frees) and sets status and len, or NULL on transport failure. */
static char *http_get(const char *path, int *status, int *len)
{
    char url[256];
    snprintf(url, sizeof(url), "%s%s", CONTROL_BASE_URL, path);

    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = HTTP_TIMEOUT_MS,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    esp_http_client_set_header(c, "Authorization", "Bearer " REALTIME_BEARER);

    char *buf = NULL;
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET %s open failed: %s", path, esp_err_to_name(err));
        goto done;
    }
    esp_http_client_fetch_headers(c);
    if (status) *status = esp_http_client_get_status_code(c);

    buf = heap_caps_malloc(HTTP_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { ESP_LOGE(TAG, "no PSRAM for GET body"); goto done; }
    int total = 0, r;
    while (total < HTTP_BUF_CAP - 1 &&
           (r = esp_http_client_read(c, buf + total, HTTP_BUF_CAP - 1 - total)) > 0) {
        total += r;
    }
    buf[total] = '\0';
    if (len) *len = total;

done:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return buf;
}

/* Parse `{ "active":"<id>", "personas":[ {id,name,desc}... ] }` into the model.
 * Leaves the model untouched on any parse failure. Returns true on success. */
static bool parse_personas(const char *body, int len)
{
    cJSON *root = cJSON_ParseWithLength(body, len);
    if (!root) { ESP_LOGW(TAG, "personas: unparseable"); return false; }

    cJSON *arr = cJSON_GetObjectItem(root, "personas");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return false; }

    noor_persona_t tmp[NOOR_MAX_PERSONAS];
    int count = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (count >= NOOR_MAX_PERSONAS) break;
        copy_str(tmp[count].id,   sizeof(tmp[count].id),   cJSON_GetObjectItem(it, "id"));
        copy_str(tmp[count].name, sizeof(tmp[count].name), cJSON_GetObjectItem(it, "name"));
        copy_str(tmp[count].desc, sizeof(tmp[count].desc), cJSON_GetObjectItem(it, "desc"));
        if (tmp[count].id[0]) count++;   /* skip entries without an id */
    }

    char active[40] = {0};
    copy_str(active, sizeof(active), cJSON_GetObjectItem(root, "active"));
    cJSON_Delete(root);

    int active_idx = -1;
    for (int i = 0; i < count; i++)
        if (active[0] && strcmp(tmp[i].id, active) == 0) { active_idx = i; break; }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_personas, tmp, sizeof(noor_persona_t) * count);
    s_persona_count = count;
    s_active_idx    = active_idx;
    model_bump();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "personas: %d (active=%d)", count, active_idx);
    return true;
}

static bool parse_status(const char *body, int len)
{
    cJSON *root = cJSON_ParseWithLength(body, len);
    if (!root) { ESP_LOGW(TAG, "status: unparseable"); return false; }

    noor_hub_status_t tmp = {0};
    copy_str(tmp.name,    sizeof(tmp.name),    cJSON_GetObjectItem(root, "name"));
    copy_str(tmp.version, sizeof(tmp.version), cJSON_GetObjectItem(root, "version"));
    copy_str(tmp.health,  sizeof(tmp.health),  cJSON_GetObjectItem(root, "health"));
    copy_str(tmp.detail,  sizeof(tmp.detail),  cJSON_GetObjectItem(root, "detail"));
    cJSON_Delete(root);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status       = tmp;
    s_status_valid = true;
    model_bump();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "status: %s %s (%s)", tmp.name, tmp.version, tmp.health);
    return true;
}

static bool fetch_personas(void)
{
    int status = 0, len = 0;
    char *body = http_get("/api/device/personas", &status, &len);
    if (!body) return false;
    bool ok = (status == 200) && parse_personas(body, len);
    if (status != 200) ESP_LOGW(TAG, "personas: HTTP %d", status);
    heap_caps_free(body);
    return ok;
}

static bool fetch_status(void)
{
    int status = 0, len = 0;
    char *body = http_get("/api/device/status", &status, &len);
    if (!body) return false;
    bool ok = (status == 200) && parse_status(body, len);
    if (status != 200) ESP_LOGW(TAG, "status: HTTP %d", status);
    heap_caps_free(body);
    return ok;
}

/* POST the selection; on 200 update the active persona locally and refresh the
 * realtime session so the next turn uses it (persona is applied hub-side). */
static void do_select_persona(const char *id)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/api/device/persona", CONTROL_BASE_URL);
    char body[64];
    int n = snprintf(body, sizeof(body), "{\"id\":\"%s\"}", id);
    if (n <= 0 || n >= (int)sizeof(body)) return;

    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = HTTP_TIMEOUT_MS,
        .method            = HTTP_METHOD_POST,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return;
    esp_http_client_set_header(c, "Authorization", "Bearer " REALTIME_BEARER);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_post_field(c, body, n);

    esp_err_t err = esp_http_client_perform(c);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(c) : -1;
    esp_http_client_cleanup(c);

    if (status != 200) {
        ESP_LOGW(TAG, "select persona '%s' failed (HTTP %d)", id, status);
        return;   /* leave active + realtime session untouched */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_persona_count; i++)
        if (strcmp(s_personas[i].id, id) == 0) { s_active_idx = i; break; }
    model_bump();
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "persona '%s' selected -> refreshing session", id);
    openai_realtime_refresh_session();
}

static void noor_control_task(void *arg)
{
    (void)arg;
    int fails = 0;
    /* Let Wi-Fi + the audio pipeline settle before the first (CPU-heavy) TLS
     * handshake, so it never coincides with AEC startup on the other core. */
    vTaskDelay(pdMS_TO_TICKS(4000));
    while (1) {
        bool ok = fetch_personas();
        ok = fetch_status() && ok;

        uint32_t wait_ms;
        if (ok) {
            fails = 0;
            wait_ms = POLL_INTERVAL_MS;
        } else {
            uint32_t b = BACKOFF_MIN_MS << (fails < 5 ? fails : 5);
            wait_ms = b > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : b;
            if (fails < 30) fails++;
        }

        /* Wait for the next poll, but wake immediately to service a select. */
        char id[CMD_ID_LEN];
        if (xQueueReceive(s_cmd_q, id, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            do_select_persona(id);
            /* drain any further queued selects before re-polling */
            while (xQueueReceive(s_cmd_q, id, 0) == pdTRUE) do_select_persona(id);
        }
    }
}

void noor_control_start(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_cmd_q) s_cmd_q = xQueueCreate(4, CMD_ID_LEN);
    if (!s_lock || !s_cmd_q) { ESP_LOGE(TAG, "alloc failed; control plane disabled"); return; }
    /* Core 1, below mic_task (prio 10): its blocking TLS crypto must NOT share
     * CPU 0 with the AEC (algo) task, which keeps that core hot and would starve
     * IDLE0 -> task WDT. mic_task preempts this, so mic drain stays real-time. */
    xTaskCreatePinnedToCore(noor_control_task, "noor_ctrl", 8192, NULL, 4, NULL, 1);
    ESP_LOGI(TAG, "control plane started: %s", CONTROL_BASE_URL);
}

void noor_control_select_persona(const char *id)
{
    if (!id || !id[0] || !s_cmd_q) return;
    char buf[CMD_ID_LEN];
    snprintf(buf, sizeof(buf), "%s", id);
    xQueueSend(s_cmd_q, buf, 0);   /* drop silently if queue full */
}

#else  /* CONTROL_BASE_URL not defined — control plane disabled (e.g. OpenAI) */

void noor_control_start(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    ESP_LOGI(TAG, "control plane disabled (no CONTROL_BASE_URL)");
}
void noor_control_select_persona(const char *id) { (void)id; }

#endif /* CONTROL_BASE_URL */
