# Voice Locket

Push-to-talk voice locket on a XIAO ESP32-S3 Sense. See [docs/iteration-1-spec.md](docs/iteration-1-spec.md).

## Firmware

1. Copy `include/secrets.example.h` to `include/secrets.h` and set Wi-Fi, backend address and token.

### Wi-Fi networks

`secrets.h` holds up to three named networks (`home`, `mobile`, `office`). The
locket connects to the preferred network if it can see it, else to the strongest
known one. It finds the laptop by its mDNS name (`BACKEND_MDNS`), so the laptop
IP can change. The laptop must be on the same network as the locket.

To change the preferred network:

- Say "switch to mobile" (or home, office, auto) into the locket.
- Click a network on the status page, or run
  `curl -X POST localhost:8000/wifi -H 'Content-Type: application/json' -d '{"use":"mobile"}'`.
- On USB serial, type `wifi mobile`. Type `wifi` to see the current state.

The preference stays after a restart.

### Setup page

The locket has a setup page for the hotspot, the API host and the session token.

1. Start setup mode: tap BOOT three times in 2 s. Setup mode also starts when the
   locket has no Wi-Fi for 60 s. The LED blinks two times every 1.5 s.
2. On a phone or laptop, connect to the Wi-Fi `Tia-Setup-XXXX` (password in
   `SETUP_AP_PASS`, default `tialocket`). The setup page opens. If it does not
   open, go to `http://192.168.4.1`.
3. Enter the hotspot name and password, the API host (for example
   `titan-backend.flock-staging.com`) and the session token (the `X-A1` header
   of a signed-in staging web client).
4. Click **Save and connect**. If the locket uses the hotspot of the same phone,
   turn on the hotspot now.

The locket saves these values in flash. The page never shows the token again.
When the locket is on Wi-Fi, the page shows the status at
`http://tia-locket.local`. Setup mode stops 60 s after the locket connects.
2. Build and flash: `pio run -t upload`, then `pio device monitor`.

Note: if `pio` fails with "Python's lzma module is unavailable", install the CLI with
`uv tool install platformio --python 3.13`.

## Backend

```sh
cd backend
cp .env.example .env        # set DEVICE_TOKEN (same as in secrets.h)
uv sync
uv run uvicorn app:app --host 0.0.0.0 --port 8000 --no-access-log
```

Claude runs through the Claude Code CLI on this laptop (its own login, no API key).
To load your MCP, copy `mcp.example.json` to `mcp.json` and edit it.
To test the Claude step alone: `uv run python app.py "Draft a post about Bézier curves"`.

Open http://localhost:8000 for the status page. Recordings go to `backend/recordings/`.

`--no-access-log` keeps the device token (it is in the WebSocket URL) out of the log.
The status page has no auth. Do not expose it through a tunnel until it has one.
