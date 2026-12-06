# Plan: Move the Backend to the Cloud

Dec 6, 2026 · Status: proposal

## Goal

Make the locket work when the laptop is off, asleep or far away.

Today the backend runs on the laptop. Thus the locket works only when:

- The laptop is on, and its lid is open.
- `caffeinate` prevents sleep.
- The laptop and the locket are on the same Wi-Fi.

After this change, the backend runs on a cloud server all the time. You can take the XIAO and a power bank anywhere, connect it to your phone hotspot, and speak a draft. The draft goes to Supabase. When you open the Studio on any device, the draft is there.

**Done means:** the laptop is closed and off. You hold BOOT on the locket, on your phone hotspot, and say "Draft a post about Bézier curves with an ASCII header". The draft appears in the Studio in less than 30 s.

## What changes, and what stays

| Part | Today | Cloud version |
|---|---|---|
| Backend (FastAPI) | Laptop, port 8000, HTTP | Cloud server, HTTPS and WSS on port 443 |
| Claude | Claude Code CLI on the laptop, laptop login | Claude Code CLI in the server container, long-lived token |
| Essays MCP | `node server.mjs` on the laptop | The same file, in the same container |
| Speech to text | Sarvam API | No change |
| Drafts | Supabase | No change. The Studio shows them everywhere. |
| Locket Wi-Fi | One network | Two or three networks: home and phone hotspot |
| Locket power | USB from the laptop or a charger | Power bank. Later, a LiPo battery. |
| Status page | `http://localhost:8000`, no auth | Public URL, with auth |

The pipeline code (`app.py`) stays almost the same. Most of the work is packaging, secrets and the firmware.

## Architecture

```
 ┌──────────────┐  WSS (TLS)  ┌───────────────────────────────────┐
 │   Locket     │ ──────────► │ Cloud server (one container)      │
 │ XIAO + power │ ◄────────── │                                   │
 │ bank, phone  │  LED state  │  FastAPI backend ──► Sarvam STT   │
 │ hotspot      │             │       │                           │
 └──────────────┘             │       ▼                           │
                              │  claude -p (Claude Code CLI)      │
 ┌──────────────┐  HTTPS      │       │ stdio                     │
 │ Status page  │ ──────────► │       ▼                           │
 │ phone/laptop │  with auth  │  essays MCP (node server.mjs) ────┼──► Supabase
 └──────────────┘             └───────────────────────────────────┘      │
                                                                         ▼
                                                              Studio (any device)
```

## Decisions

### 1. Where the backend runs

| Option | Advantages | Disadvantages |
|---|---|---|
| **A. Small cloud VM or app host (Fly.io, Railway, or a VPS), region near India** | Always on. Works when you travel. No hardware at home. | Monthly cost (small: approximately the price of one small VM). You manage secrets on a third-party host. |
| B. Small always-on computer at home (Raspberry Pi or old Mac mini) + Cloudflare Tunnel | Cheap after you buy it. Secrets stay at home. | Stops when home power or internet stops. More hardware to maintain. |

**Recommendation: A.** The host must support long-lived WebSocket connections and must keep one instance always running. Fly.io has a Mumbai region (`bom`), which is near Sarvam and your Wi-Fi. Do not use a "scale to zero" mode: the locket connection would drop.

### 2. How Claude runs on the server

| Option | Advantages | Disadvantages |
|---|---|---|
| **A. Claude Code CLI with a long-lived token (`claude setup-token`)** | No code change: the backend calls `claude -p` as today. Uses your subscription. | One more secret on the server. Subscription usage limits apply. |
| B. Claude API with an API key | Official server path. Clear usage per request. | Code change: the backend must run its own MCP client or expose the MCP over HTTP. Costs API credits. |

**Recommendation: A** for the first version. Run `claude setup-token` one time on the laptop, and store the token as a server secret (`CLAUDE_CODE_OAUTH_TOKEN`). Keep option B as the fallback if the token or the limits cause problems. The locked-down flags stay the same: no built-in tools, only the essays MCP, no user settings.

### 3. How you see the result when you are away

The locket has no screen and no speaker. You see the result in one of these ways:

- **Status page on your phone** (recommended). It must have auth before it is public. Use Cloudflare Access with your Google account, or a long password from a server secret.
- **Studio:** the draft is there in any case.
- **Later:** a push notification to your phone with the Studio link.

## Work, in phases

Each phase ends with a test. Do them in this order.

### Phase 1: Package the backend (on the laptop)

1. Write a `Dockerfile` with Python and `uv`, Node.js, and the Claude Code CLI.
2. Put the essays MCP into the image: `server.mjs`, `GUIDE.md` and its two packages (`@modelcontextprotocol/sdk`, `zod`). Copy them from the portfolio repo with a script, or add the portfolio repo as a git submodule. Do not copy secrets.
3. Make the backend read all configuration from environment variables:
   - `DEVICE_TOKEN`, `SARVAM_API_KEY`, `CLAUDE_CODE_OAUTH_TOKEN`
   - `VITE_SUPABASE_URL`, `VITE_SUPABASE_ANON_KEY` (public values)
   - The essays token: write it from a secret to `~/.config/essays-mcp/token` with mode 600 when the container starts.
4. Generate `mcp.json` when the container starts, with paths inside the container.
5. Add `GET /health`. It returns 200 when the backend is ready.

**Test:** run the container on the laptop, and point the locket to it. A voice draft works.

### Phase 2: Deploy

1. Create the app in the Mumbai region, with one instance that is always on.
2. Set all secrets with the secrets tool of the host. Never put them in the repo or in the image.
3. Turn on HTTPS. The locket connects to `wss://<host>/locket`.
4. Add an auth layer for `/` and `/ui` (the status page). `/locket` keeps its device token.

**Test:** from the laptop, `uv run python app.py "List my three most recent essays"` works through the server (or a test endpoint with auth). The status page asks for sign-in.

### Phase 3: Firmware for travel

1. Set `BACKEND_HOST` to the cloud host, `BACKEND_PORT` to 443, and `BACKEND_USE_SSL` to 1.
2. Add more Wi-Fi networks: use `WiFiMulti` with the home Wi-Fi and the phone hotspot. Keep the list in `secrets.h`.
3. Send the device token in a header, not in the URL. Then proxies and logs cannot see it.
4. Increase the time-outs: backend 90 s, locket 100 s. Mobile data is slower, and long drafts take more than 20 s.
5. Keep a local mode: a build flag that points to the laptop, for development.

**Test:** the laptop is off. On the phone hotspot, a voice draft appears in the Studio.

### Phase 4: Make it sturdy

1. Recordings: do not keep WAV files on the server, or keep them for 7 days only. The disk of the server is not a backup.
2. Logs: never log the device token, the transcripts in full, or the Claude token.
3. Limits: accept only one locket connection, and at most a set number of turns per hour. This protects your Claude and Sarvam usage if the device token leaks.
4. Monitoring: an uptime check on `/health`, with an alert to your phone.
5. Do the M6 tests from the spec on the cloud setup: Wi-Fi loss, server restart, and a turn during a restart.

## Security

- **Device token:** change the current short test token to a long random value (32 or more characters) before the backend is public.
- **Claude token:** it gives access to your Claude subscription. Store it only as a server secret. If it leaks, revoke it and run `claude setup-token` again.
- **Essays token:** the database allows it to make and edit drafts only. It cannot publish or delete. To stop it, delete the hash row in `app_secrets`.
- **Status page:** it shows your transcripts and replies. It must not be public without auth.
- **Claude tools:** keep `--tools ""` and only the essays MCP. A spoken request must never be able to run shell commands on the server.

## Cost

- **Server:** one small always-on instance, approximately the price of one small VM per month. Check the current prices of the host.
- **Sarvam:** ₹30 for each hour of audio. One turn is approximately 10 s.
- **Claude:** your Claude subscription (option A), or API credits (option B).
- **Mobile data:** a turn sends approximately 32 KB for each second of audio, so 10 s is approximately 320 KB.

## Open questions

1. Which host: Fly.io, Railway, or a VPS?
2. Claude option A (subscription token) or B (API key)?
3. Status page auth: Cloudflare Access with Google, or a password?
4. Do you want a push notification with the Studio link after each draft?
5. Battery: when do we add a LiPo battery, so that the power bank is not necessary?
