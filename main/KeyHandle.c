// Interrupt ("barge-in") button handler.
// Tapping the on-screen button silences the assistant mid-reply and
// leaves the mic streaming, so you can immediately start talking.

#include "lvgl.h"
#include "esp_log.h"
#include "ui_code/ui.h"
#include "openai_realtime.h"

static const char *TAG = "KEY";

void screen1_key(lv_event_t * e)
{
    (void)e;
    ESP_LOGI(TAG, "Interrupt pressed - barge in");
    openai_realtime_interrupt();
}