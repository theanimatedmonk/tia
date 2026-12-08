# Voice Locket: Iteration 1 Spec

Nov 29, 2026 · @Sajal

## Goal and scope

Iteration 1 proves the full loop with no extra hardware: hold a button on the XIAO, speak a request, and a blog draft appears through your own MCP. Titan comes later; this iteration swaps it for your blog-draft MCP.

**Done means:** you say "Draft a post about Bézier curves with an ASCII header", release the button, and within about 10 seconds a new draft exists, the status page shows what you said and what Claude did, and the LED double-blinks.

**In scope**

- Push-to-talk voice capture on the XIAO ESP32-S3 Sense (built-in mic, BOOT button, user LED)
- Audio streamed over Wi-Fi to a backend on your laptop
- Speech-to-text with Sarvam
- Claude calling your blog MCP (draft writing, ASCII art, JS/canvas art, pixel art)
- A status page for text feedback, since there is no speaker

**Not in scope:** speaker or text-to-speech, wake word, camera, Titan, battery, proactive hooks.

### Architecture (6 parts)

The backend holds every key and runs the whole pipeline.

```
 ┌──────────────┐   audio    ┌──────────────────────┐   audio     ┌──────────────────┐
 │   Locket     │ ─────────► │       Backend        │ ──────────► │   Sarvam STT     │
 │ XIAO S3 Sense│ ◄───────── │ FastAPI on laptop    │ ◄────────── │ saaras:v4 (REST) │
 └──────────────┘ LED state  └──────────────────────┘ transcript  └──────────────────┘
                               │               │
                  live updates │               │ request
                               ▼               ▼
                 ┌──────────────────┐   ┌──────────────┐  MCP tools  ┌──────────────────────┐
                 │   Status page    │   │ Claude Code  │ ──────────► │      Blog MCP        │
                 │ browser on laptop│   │  Sonnet 5.5  │             │ drafts, ASCII, pixel │
                 └──────────────────┘   └──────────────┘             └──────────────────────┘
```

The locket only sends audio and shows LED states; the backend talks to Sarvam, Claude and the status page, and Claude Code (the CLI on the laptop) reaches your blog MCP.

## Hardware

Only the XIAO ESP32-S3 Sense, powered over USB-C. Nothing to solder.

| Part | Pin | Role |
|---|---|---|
| PDM microphone (Sense add-on board) | Clock GPIO42, data GPIO41 | Voice in, 16 kHz, 16-bit mono |
| BOOT button | GPIO0, active low | Push-to-talk, read as input after startup |
| User LED (orange) | GPIO21, on when LOW | Status feedback |
| Wi-Fi | Built in, 2.4 GHz | Link to the backend |
| PSRAM | 8 MB, OPI | Audio buffer |

The camera stays unused in this iteration.

## Firmware

The locket is a thin client: it records while BOOT is held, streams the audio, and shows the result on the LED. It holds no API keys.

**Each turn, in order**

1. **Idle:** connected to Wi-Fi and to the backend WebSocket; LED off.
2. **Listening:** BOOT pressed. Send `start`, then read the mic and send 100 ms chunks (3,200 bytes of PCM) as binary frames. LED solid on.
3. **Working:** BOOT released. Send `end`. LED blinks slowly until the backend answers.
4. **Done:** backend sends `done`. LED gives two quick blinks, then back to Idle.
5. **Error:** backend sends `error`, or there's no answer within 100 s. LED blinks rapidly for 2 s, then back to Idle.

**Rules**

- Ignore presses shorter than 300 ms (accidental taps); cap a recording at 30 s.
- If Wi-Fi or the WebSocket drops, reconnect every 2 s; while disconnected, blink rapidly every few seconds.
- Print every state change to Serial for debugging.

| State | LED |
|---|---|
| Idle | Off |
| Listening | Solid on |
| Working | Slow blink, 1 Hz |
| Done | Two quick blinks |
| Error / offline | Rapid blink, 2 s |

**Toolchain:** PlatformIO with Arduino core 3.x (pioarduino platform), board `seeed_xiao_esp32s3`, the `ESP_I2S` library for the PDM mic, and `links2004/WebSockets` for the client. Wi-Fi details and the backend URL go in a `secrets.h` that stays out of git.

```ini
[env:xiao_s3]
platform = https://github.com/pioarduino/platform-espressif32/releases/download/stable/platform-espressif32.zip
board = seeed_xiao_esp32s3
framework = arduino
board_build.arduino.memory_type = qio_opi
build_flags =
  -DBOARD_HAS_PSRAM
  -DARDUINO_USB_CDC_ON_BOOT=1
monitor_speed = 115200
lib_deps = links2004/WebSockets
```

## WebSocket protocol

One WebSocket at `wss://<tunnel-host>/locket?token=<device token>`. Text frames carry JSON control messages; binary frames carry raw audio (16 kHz, 16-bit little-endian, mono PCM).

| Direction | Frame | Content | When |
|---|---|---|---|
| Locket to backend | Text | `{"type":"hello","fw":"0.1.0","rssi":-55}` | After connecting |
| Locket to backend | Text | `{"type":"status","rssi":-55}` | Every 10 s |
| Locket to backend | Text | `{"type":"start","turn":<n>}` | BOOT pressed |
| Locket to backend | Binary | 3,200 bytes of PCM (100 ms) | While BOOT is held |
| Locket to backend | Text | `{"type":"end","turn":<n>}` | BOOT released |
| Backend to locket | Text | `{"type":"state","state":"working"}` | Transcript received |
| Backend to locket | Text | `{"type":"state","state":"done"}` | Claude finished |
| Backend to locket | Text | `{"type":"state","state":"error","msg":"..."}` | Any failure |

The backend rejects connections with a wrong token. `turn` is a counter the locket increments, so late messages from an old turn can be ignored. Backend `state` messages also carry `"turn":<n>`, and the locket ignores a message for a different turn.

The locket sends `start` only after BOOT is held for 300 ms. It records from the moment of the press, so the first 300 ms of audio is not lost. A shorter tap sends nothing.

## Backend

A Python FastAPI app on your laptop, reachable through a Cloudflare Tunnel or ngrok. It owns every key and runs the whole pipeline.

**Per turn**

1. On `start`, save the audio of the turn to `recordings/<turn>.wav`.
2. On `end`, send `working` to the locket.
3. Send the WAV to the Sarvam speech-to-text REST API (`saaras:v4`, `en-IN`, mode `transcribe`) and show the transcript on the status page. A turn is at most 30 s, so the REST API is sufficient; a realtime stream can come later.
4. Run the local Claude Code CLI in headless mode (`claude -p`) with the transcript, the system prompt below, and only your blog MCP loaded. It uses the Claude Code login on the laptop, so there is no Anthropic API key.
5. When Claude finishes, send `done` to the locket and post Claude's reply, the tools it called, and any draft link to the status page. On any failure, send `error`.

**Model:** Claude Sonnet 5.5 (`--model sonnet`). Without a voice reply, speed matters less than writing quality, and the job is writing drafts. Switch to Haiku 5.5 later if it feels slow.

**System prompt (starting point)**

```
You turn short spoken requests into essay drafts for Sajal's Writing, using
the essays tools.
The request was transcribed from speech, so ignore filler words and fix
obvious mis-hearings.
Before you create or edit a draft, call essay_writing_guide and follow it
exactly (fields, house style, code-art blocks). Call list_categories when you
set categories.
Always save the result as a draft; never publish.
Reply in at most two sentences: what you made, and the Studio link to the
draft.
If the request is not about an essay, answer it in one short sentence and do
not mention drafts.
```

**Claude Code flags (for speed and safety):** `--system-prompt` (short, replaces the default), `--tools ""` (no shell or file tools), `--strict-mcp-config --mcp-config` with only the blog MCP, `--allowedTools mcp__<name>`, `--setting-sources ""`, `--no-session-persistence`, and an empty working folder, so no CLAUDE.md, settings or claude.ai connectors load. A call with no tools takes about 2.5 s. The backend kills the call after 90 s, before the locket's 100 s limit. A new draft with code art takes 15–30 s.

**Your MCP:** listed in `backend/mcp.json` (see `mcp.example.json`). Claude Code supports HTTP, SSE and STDIO servers, so the MCP can stay local.

**Sign-in:** Claude Code handles the MCP's OAuth. If the MCP needs a sign-in, do it one time in an interactive Claude Code session.

**Config (`.env`, never committed)**

| Variable | Holds |
|---|---|
| `SARVAM_API_KEY` | Sarvam subscription key |
| `DEVICE_TOKEN` | Shared secret the locket sends when connecting |

## Status page

With no speaker, the words come back on a single page the backend serves at `/` and updates live over a second WebSocket. Keep it open on the laptop while testing.

- **Connection:** whether the locket is online, its firmware version, and Wi-Fi signal strength
- **Transcript:** the final transcript of each turn
- **Claude:** its reply, each MCP tool it called, and how long each step took (speech-to-text, Claude, total)
- **Result:** a link to the new draft, plus a preview of any ASCII or pixel art
- **History:** the last 20 turns, newest first, each with a play button for its saved WAV

## Milestones

Build in this order; each milestone proves one link before the next is added. Tick them off as you go.

- [x] **M1 · Board alive:** PlatformIO project builds and flashes.
  Done when Serial shows about 8 MB of PSRAM, and holding BOOT turns the LED on.
- [x] **M2 · Audio reaches the laptop:** WebSocket streaming of the mic while BOOT is held.
  Done when the saved WAV plays back clearly on the laptop, at the right speed, with no gaps.
- [x] **M3 · Words:** Sarvam speech-to-text wired in.
  Done when the status page shows your sentence correctly for 4 of 5 test phrases, including a Hinglish one.
- [x] **M4 · Claude, no tools:** transcript goes to Claude, reply shows on the page.
  Done when the LED goes slow blink, then double blink, and the reply appears.
- [ ] **M5 · Your MCP:** blog MCP loaded into Claude Code through `mcp.json`.
  Done when "Draft a post about Bézier curves with an ASCII header" creates a draft you can open, in under 10 s from button release.
- [ ] **M6 · Sturdy:** reconnects, error states, 30 s cap.
  Done when pulling the Wi-Fi or killing the backend mid-turn gives the error blink, and the locket recovers on its own.

## Later, and open questions

**Next iterations:** a speaker with Sarvam Bulbul text-to-speech, a wake word (ESP-SR WakeNet), the camera as input ("write a post about this"), a battery, proactive hooks, and swapping the blog MCP for Titan's.

**Open questions**

- How does the blog MCP run (HTTP URL or STDIO command), and how does it sign in?
- Does the MCP return a link to the draft it creates? If not, the status page shows the tool's raw result instead.
- Laptop-only for now, or a small cloud host so the locket works away from your desk?
