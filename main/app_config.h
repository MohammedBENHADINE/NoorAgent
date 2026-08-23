#pragma once

/* ======== Wi-Fi (hardcoded for now; move to NVS in Phase 3) ======== */
#define APP_WIFI_SSID       "Med_Ben_EXT"
//#define APP_WIFI_SSID       "ALHN-B6F9" 

#define APP_WIFI_PASSWORD   "CD561124"
//#define APP_WIFI_PASSWORD   "mnQ8dkeP28"

/* ======== OpenAI Realtime API ======== */
#define OPENAI_API_KEY      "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"

/* Model: "gpt-realtime" is the stable alias; you can pin e.g. "gpt-realtime-2.1" */
#define OPENAI_REALTIME_MODEL "gpt-realtime"

/* Voices: alloy, ash, ballad, coral, echo, sage, shimmer, verse, marin, cedar */
#define OPENAI_VOICE        "marin"

/* System prompt for the assistant */
#define OPENAI_INSTRUCTIONS \
    "You are a friendly, concise voice assistant running on a small " \
    "ESP32 device. Reply in the same language the user speaks. " \
    "Keep answers short and conversational unless asked for detail."