# Voice Locket

Push-to-talk voice locket on a XIAO ESP32-S3 Sense. See [docs/iteration-1-spec.md](docs/iteration-1-spec.md).

## Firmware

1. Copy `include/secrets.example.h` to `include/secrets.h` and set Wi-Fi, backend address and token.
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
