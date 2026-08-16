#pragma once
/* Opens the audio pipelines, connects to the OpenAI Realtime API over
 * WebSocket and runs the full-duplex voice conversation. Call once,
 * after Wi-Fi is connected. */
void openai_realtime_start(void);
void openai_realtime_interrupt(void);
