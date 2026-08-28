# Noor Realtime Protocol

The contract between the **Noor device** (ESP32-S3 firmware, this repo) and its **brain** — today the
OpenAI Realtime API, tomorrow the local **Noor Hub** (`noor-hub` repo). Any brain that implements the
event subset below can drive the device unchanged; the firmware cannot tell the difference.

This is the **single source of truth** for the interface. The `noor-hub` gateway keeps a synced copy — if
you change events, framing, or the session shape here, update it there too.

> Source of record on the firmware side: `main/openai_realtime.c` (`handle_server_event`,
> `send_session_update`, `openai_realtime_interrupt`, `mic_task`).

---

## 1. Transport

- **WebSocket**, text frames carrying UTF-8 JSON. One event per frame (frames may arrive fragmented; the
  firmware reassembles by payload offset).
- It is a **subset of the OpenAI GA Realtime schema** — a local server only needs the events in §4.
- **Endpoint (OpenAI)**: `wss://api.openai.com/v1/realtime?model=<model>` with header
  `Authorization: Bearer <key>`.
- **Endpoint (Hub)**: `wss://va.yasiji.com/api/device/realtime` (TLS), header
  `Authorization: Bearer <device-token>`. On a trusted LAN a plain `ws://host:port/` with an optional
  shared-token header is also fine.
- **Upgrade-response header size.** The device reads the `101 Switching Protocols` response into a fixed
  handshake buffer (firmware `CONFIG_WS_BUFFER_SIZE`, currently **4096 B**). The hub's upgrade response
  **must keep its header block under that** — do **not** attach browser-only security headers
  (`Content-Security-Policy`, `Report-To`, `Permissions-Policy`, `Referrer-Policy`, …) to the WebSocket
  `101`; they belong on HTML responses, not the upgrade. An oversized header block overflows the buffer
  and the device fails the handshake (`transport_ws: Error read response for Upgrade header`) and then
  reconnect-loops. *(Regression fixed 2026-08: buffer 1024→4096 on the device; strip the headers on the hub.)*

## 2. Audio format

| Property        | Value                                             |
|-----------------|---------------------------------------------------|
| Codec           | **G.711 A-law** (`audio/pcma`)                     |
| Sample rate     | **8 kHz**, mono                                    |
| Frame           | 20 ms = **160 bytes** of A-law                     |
| Uplink batch    | 5 frames = **100 ms = 800 bytes** per `append`     |
| Wire encoding   | **base64** of the raw A-law bytes, in a JSON field |

Both directions are `audio/pcma`. The Hub converts on its edges: A-law ⇄ PCM16, and resamples 8 kHz ⇄ the
model rates (16 kHz for VAD/ASR, 22–24 kHz for TTS). Keeping G.711A on the wire means **zero firmware
audio changes**.

> **Downlink framing (hub requirement).** When the hub streams TTS by reading 16-bit PCM over HTTP and
> re-encoding it to A-law, it **must carry odd-length bytes across HTTP chunk boundaries** — buffer any
> trailing odd byte and prepend it to the next chunk. HTTP splits chunks at arbitrary offsets; feeding an
> odd-length slice to a 16-bit sample reader (e.g. numpy `int16`) raises
> `buffer size must be a multiple of element size` and **kills the reply mid-synthesis**. This was the
> root cause of the `turn_failed` errors during bring-up (fixed hub-side 2026-08); the device's uplink
> decoded fine throughout. Do not let it regress.

> **Uplink backpressure (informative).** The device drains its mic AEC in real time on one task and does
> the (blocking) websocket send on another, buffering ~100 ms A-law batches in a bounded queue. On a
> congested link it **drops the oldest batch** rather than stalling the audio front-end. The hub should
> therefore not assume a perfectly contiguous input stream when the network is behind — server-VAD must
> tolerate an occasional dropped 100 ms of input.

## 3. Session lifecycle (handshake)

The order matters — the firmware only configures the session **after** it receives `session.created`, and
only starts sending mic audio **after** it receives `session.updated`.

```
device ──connect──▶ hub
device ◀── session.created ──── hub      # hub MUST send this first
device ── session.update ─────▶ hub      # device sends its config (see §5)
device ◀── session.updated ──── hub      # hub acks → device unblocks mic uplink, face → Idle
        ... conversation ...
```

If the hub never sends `session.created`, the device never configures. If it never sends
`session.updated`, the device stays connected but **sends no audio** (`s_session_ready` gate in
`mic_task`).

## 4. Event reference

### 4.1 device → hub

| `type`                        | Payload                          | Meaning / hub action                                   |
|-------------------------------|----------------------------------|--------------------------------------------------------|
| `session.update`              | `{ session: {...} }` (see §5)    | Client config: format, voice, instructions, VAD.       |
| `input_audio_buffer.append`   | `{ audio: "<base64 A-law>" }`    | ~100 ms of mic audio. Decode → VAD/ASR.                |
| `response.cancel`             | —                                | **Barge-in**: stop generating; stop sending deltas. Sent **only while a reply is active** (see §7). |
| `input_audio_buffer.clear`    | —                                | Drop any buffered/queued input audio.                  |

### 4.2 hub → device

| `type`                               | Payload                        | Device effect                                            |
|--------------------------------------|--------------------------------|---------------------------------------------------------|
| `session.created`                    | `{}` (any)                     | Triggers the device to send `session.update`.           |
| `session.updated`                    | `{}` (any)                     | Marks session ready → mic uplink starts; face → **Idle**.|
| `input_audio_buffer.speech_started`  | —                              | VAD onset → face → **Listening**.                        |
| `input_audio_buffer.speech_stopped`  | —                              | VAD offset → face → **Thinking**; utterance sealed.      |
| `response.created`                   | —                              | A new reply begins (clears the device's stale-audio drop).|
| `response.output_audio.delta`        | `{ delta: "<base64 A-law>" }`  | TTS audio → face → **Speaking**. Any length; the device slices to 20 ms and paces playback. |
| `response.done`                      | —                              | Reply finished generating. Face stays **Speaking** until playback drains, then **Idle**. |
| `error`                              | `{ error: { ... } }`           | Logged. (Non-fatal, e.g. `response_cancel_not_active`.)  |

Events not listed are ignored by the firmware — the hub can emit a minimal set.

## 5. `session.update` shape (exactly what the firmware sends)

```json
{
  "type": "session.update",
  "session": {
    "type": "realtime",
    "output_modalities": ["audio"],
    "instructions": "<system prompt>",
    "audio": {
      "input": {
        "format": { "type": "audio/pcma" },
        "noise_reduction": { "type": "far_field" },
        "turn_detection": { "type": "server_vad" }
      },
      "output": {
        "format": { "type": "audio/pcma" },
        "voice": "marin"
      }
    }
  }
}
```

The Hub can read `instructions` and `voice` and otherwise assume `audio/pcma` + server-side VAD. It does
**not** need to honor every field — but it **must** do server-side VAD (there is no push-to-talk) and emit
the `speech_started` / `speech_stopped` events.

## 6. Turn-taking & VAD

Turn detection is the **hub's** responsibility (`server_vad`). The hub runs VAD over the incoming audio and
emits `speech_started` on onset and `speech_stopped` after a short trailing silence (~500 ms). The device
has no local push-to-talk.

## 7. Barge-in semantics

When the user taps the screen mid-reply, the device sends, in order:

1. `response.cancel` — **only if a reply is currently active** (the device tracks this; a tap while idle
   sends no cancel). This avoids the hub having to field spurious cancels and reply
   `response_cancel_not_active` (see §4.2). *(Gated on the device 2026-08.)*
2. `input_audio_buffer.clear` — always sent, so the next user turn starts clean.

The hub must **immediately stop generating and stop emitting `response.output_audio.delta`**. The device
also protects itself: after a barge-in it **discards any stale audio still in flight** until the next
`response.created` (or the next `speech_started`). So a late burst of deltas from a cancelled response must
not resume playback — send `response.created` before any audio for the *new* reply.

## 8. Latency expectation

Target **< 1.5 s** from `speech_stopped` to the first `response.output_audio.delta`. Achieved by streaming:
the hub should synthesize and ship the **first sentence** while the LLM is still generating the rest, not
wait for the full reply.

## 9. Face-state mapping (informative)

How the device's animated face reacts — useful for reasoning about timing, not required of the hub:

| Event                          | Face state              |
|--------------------------------|-------------------------|
| connect / disconnect           | Disconnected            |
| `session.updated`              | Idle (sleepy)           |
| `speech_started`               | Listening               |
| `speech_stopped`               | Thinking                |
| `response.output_audio.delta`  | Speaking                |
| `response.done` → drained      | Idle                    |

---

## 10. Control plane (REST, out-of-band from the audio WS)

Structured, non-audio data (personas/coaches, hub status) is fetched over a **separate HTTPS/REST
channel**, not the realtime WebSocket. This keeps §1–§9 a clean audio-only contract while letting the
device customize itself. All routes are on the same host and share the same auth as the WS.

- **Base URL (Hub)**: `https://va.yasiji.com`
- **Auth**: `Authorization: Bearer <device-token>` — the **same** token as the realtime WS (`REALTIME_BEARER`).
- **Encoding**: JSON request/response, UTF-8.
- **Availability**: the device treats the whole control plane as **optional**. If any route is missing,
  slow, or returns an error, the device keeps working (voice unaffected) and shows empty/disabled state.
  The hub may omit it entirely (e.g. the OpenAI backend has no control plane).

### 10.1 device → hub

| Method / route                 | Body                    | Response                                             |
|--------------------------------|-------------------------|-----------------------------------------------------|
| `GET /api/device/personas`     | —                       | `{ "active": "<id>", "personas": [ {"id","name","desc"} … ] }` |
| `GET /api/device/status`       | —                       | `{ "name", "version", "health": "ok\|degraded\|down", "detail" }` |
| `POST /api/device/persona`     | `{ "id": "<id>" }`      | `200 { "active": "<id>" }` on success               |

- **Personas.** `id` is a stable key; `name`/`desc` are for display. `active` is the currently selected
  persona for this device (echo the same list every device may share; `active` is per-device).
- **Status.** Free-form but `health` should be one of the three enum values so the device can render it.
- **Select persona.** The hub applies the persona **server-side, keyed by the device token** — the device
  does **not** send persona text in `session.update` (the `instructions`/`voice` fields there are ignored,
  §5). After a `200`, the device refreshes its realtime session (re-sends `session.update`, or reconnects
  if the hub only re-reads persona at session start) so the next turn uses the new persona. **Whether the
  change applies to the live session or only the next one is the hub's choice — document it here once decided.**

### 10.2 hub → device (async push) — *reserved, not yet implemented*

Reminders/messages and other hub-initiated events are intended to ride the **existing realtime WS** as
additive `noor.*` event types (the device already ignores unknown `type`s, §4.2). Reserved for a later
phase; no device support yet. When added, document the event names and payloads here.
