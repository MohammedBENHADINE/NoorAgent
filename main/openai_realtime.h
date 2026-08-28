#pragma once
/* Opens the audio pipelines, connects to the OpenAI Realtime API over
 * WebSocket and runs the full-duplex voice conversation. Call once,
 * after Wi-Fi is connected. */
void openai_realtime_start(void);
void openai_realtime_interrupt(void);

/* Re-send session.update to the hub (e.g. after a persona change via the
 * control plane). Persona is applied hub-side; this refreshes the live session
 * so the next turn picks it up. Safe to call anytime; no-op until connected. */
void openai_realtime_refresh_session(void);
