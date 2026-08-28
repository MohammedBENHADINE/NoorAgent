#pragma once

/* ======== Wi-Fi (hardcoded for now; move to NVS in Phase 3) ======== */
//#define APP_WIFI_SSID       "Med_Ben_EXT"
#define APP_WIFI_SSID       "ALHN-B6F9" 

//#define APP_WIFI_PASSWORD   "CD561124"
#define APP_WIFI_PASSWORD   "mnQ8dkeP28"

/* ======== Realtime backend selection ======== */
/* 1 = local/self-hosted server (va.yasiji.com), 0 = OpenAI cloud.
 * Both speak the same GA Realtime WebSocket schema (audio/pcma both ways,
 * server VAD), so only the endpoint URI + bearer token differ. */
#define USE_LOCAL_REALTIME  1

#if USE_LOCAL_REALTIME
  /* Self-hosted realtime endpoint. No ?model= query param needed. */
  #define REALTIME_WS_URI     "wss://va.yasiji.com/api/device/realtime"
  #define REALTIME_BEARER     "9752adcc091721d09d79f28b6baad87c8c9c1c8a72ad7e7f2ea17863a1e7979d"
  /* Control plane (REST): personas / hub status, same host + bearer as the WS.
   * See PROTOCOL.md §10. Defining this enables the control-plane fetch task. */
  #define CONTROL_BASE_URL    "https://va.yasiji.com"
#else
  /* Model: "gpt-realtime" is the stable alias; you can pin e.g. "gpt-realtime-2.1" */
  #define OPENAI_REALTIME_MODEL "gpt-realtime"
  #define REALTIME_WS_URI     "wss://api.openai.com/v1/realtime?model=" OPENAI_REALTIME_MODEL
  #define REALTIME_BEARER     OPENAI_API_KEY
  /* OpenAI backend has no control plane: leave CONTROL_BASE_URL undefined so
   * the fetch task never starts and the shade shows disabled/empty sections. */
#endif

/* ======== OpenAI Realtime API ======== */
#define OPENAI_API_KEY      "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"

/* Voices: alloy, ash, ballad, coral, echo, sage, shimmer, verse, marin, cedar */
#define OPENAI_VOICE        "marin"

/* System prompt for the assistant */
#define OPENAI_INSTRUCTIONS \
    "You are a friendly, concise voice assistant running on a small " \
    "ESP32 device. Reply in the same language the user speaks. " \
    "Keep answers short and conversational unless asked for detail."