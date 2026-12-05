"""Voice Locket backend, iteration 1. See docs/iteration-1-spec.md.

M2 scope: accept the locket WebSocket, save each turn to a WAV file, and show
turns on the status page. Speech-to-text (M3) and Claude (M4, M5) plug into
`process_turn`.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import re
import secrets
import shutil
import sys
import tempfile
import time
import wave
from collections import deque
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path

from dotenv import load_dotenv
from fastapi import FastAPI, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles

BASE = Path(__file__).parent
load_dotenv(BASE / ".env")

DEVICE_TOKEN = os.environ.get("DEVICE_TOKEN", "")
RECORDINGS = BASE / "recordings"
RECORDINGS.mkdir(exist_ok=True)

SAMPLE_RATE = 16000
BYTES_PER_SECOND = SAMPLE_RATE * 2
HISTORY_SIZE = 20

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("locket")


class _RedactToken(logging.Filter):
    """Uvicorn logs WebSocket paths even with --no-access-log; hide the token."""

    def filter(self, record: logging.LogRecord) -> bool:
        if record.args:
            record.args = tuple(re.sub(r"token=[^\s\"']+", "token=***", a) if isinstance(a, str) else a
                                for a in record.args)
        return True


logging.getLogger("uvicorn.error").addFilter(_RedactToken())

app = FastAPI()
app.mount("/recordings", StaticFiles(directory=RECORDINGS), name="recordings")


# --------------------------------------------------------------------- state


@dataclass
class Turn:
    turn: int
    started_at: float
    wav_name: str
    audio_bytes: int = 0
    chunks: int = 0
    ended_at: float | None = None
    status: str = "listening"  # listening, working, done, error
    transcript: str = ""
    reply: str = ""
    tools: list[dict] = field(default_factory=list)
    timings: dict[str, float] = field(default_factory=dict)
    error: str = ""

    @property
    def audio_seconds(self) -> float:
        return self.audio_bytes / BYTES_PER_SECOND

    def public(self) -> dict:
        d = asdict(self)
        d["audio_seconds"] = round(self.audio_seconds, 2)
        d["wav_url"] = f"/recordings/{self.wav_name}"
        return d


class Hub:
    """Holds device state and turn history, and pushes updates to status pages."""

    def __init__(self) -> None:
        self.device: dict = {"online": False, "fw": None, "rssi": None, "since": None}
        self.history: deque[Turn] = deque(maxlen=HISTORY_SIZE)
        self.pages: set[WebSocket] = set()
        self.locket: LocketSession | None = None  # the live locket connection

    def snapshot(self) -> dict:
        return {
            "type": "snapshot",
            "device": self.device,
            "turns": [t.public() for t in reversed(self.history)],
        }

    async def broadcast(self, msg: dict) -> None:
        dead = []
        for ws in self.pages:
            try:
                await ws.send_json(msg)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self.pages.discard(ws)

    async def push_device(self) -> None:
        await self.broadcast({"type": "device", "device": self.device})

    async def push_turn(self, t: Turn) -> None:
        await self.broadcast({"type": "turn", "turn": t.public()})


hub = Hub()


# --------------------------------------------------------------------- pipeline


SYSTEM_PROMPT = """\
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
not mention drafts."""

CLAUDE_BIN = os.environ.get("CLAUDE_BIN") or shutil.which("claude") or "claude"
CLAUDE_MODEL = os.environ.get("CLAUDE_MODEL", "sonnet")
CLAUDE_TIMEOUT = float(os.environ.get("CLAUDE_TIMEOUT", "25"))  # the locket gives up at 30 s
MCP_CONFIG = BASE / "mcp.json"  # only these MCP servers are loaded; see mcp.example.json
# Empty working folder, so Claude Code finds no project CLAUDE.md or settings.
CLAUDE_CWD = Path(tempfile.mkdtemp(prefix="locket-claude-"))


def claude_args() -> list[str]:
    """Flags for a fast, locked-down headless Claude Code run.

    No built-in tools (no shell, no file access). Only the MCP servers in
    mcp.json are loaded, and only their tools are allowed. No user or project
    settings, CLAUDE.md, or claude.ai connectors.
    """
    servers: dict = {}
    if MCP_CONFIG.exists():
        servers = json.loads(MCP_CONFIG.read_text()).get("mcpServers", {})
    args = [
        CLAUDE_BIN, "-p",
        "--model", CLAUDE_MODEL,
        "--system-prompt", SYSTEM_PROMPT,
        "--tools", "",
        "--strict-mcp-config", "--mcp-config", json.dumps({"mcpServers": servers}),
        "--setting-sources", "",
        "--no-session-persistence",
        "--output-format", "stream-json", "--verbose",
    ]
    if servers:
        args += ["--allowedTools", ",".join(f"mcp__{name}" for name in servers)]
    return args


async def ask_claude(text: str) -> tuple[str, list[dict]]:
    """Send one request to the local Claude Code. Returns (reply, tool calls)."""
    env = dict(os.environ)
    # Use the Claude Code login (subscription), never an API key, and do not
    # look like a nested session if the backend was started from Claude Code.
    for k in ("ANTHROPIC_API_KEY", "CLAUDECODE", "CLAUDE_CODE_ENTRYPOINT"):
        env.pop(k, None)
    proc = await asyncio.create_subprocess_exec(
        *claude_args(),
        cwd=CLAUDE_CWD, env=env,
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    try:
        out, err = await asyncio.wait_for(proc.communicate(text.encode()), CLAUDE_TIMEOUT)
    except (asyncio.TimeoutError, asyncio.CancelledError):
        proc.kill()
        await proc.wait()
        raise RuntimeError(f"Claude Code took longer than {CLAUDE_TIMEOUT:.0f} s")

    tools: list[dict] = []
    result: dict | None = None
    for line in out.decode(errors="replace").splitlines():
        try:
            ev = json.loads(line)
        except json.JSONDecodeError:
            continue
        if ev.get("type") == "assistant":
            for c in ev.get("message", {}).get("content", []):
                if c.get("type") == "tool_use":
                    tools.append({"name": c.get("name"), "input": c.get("input")})
        elif ev.get("type") == "result":
            result = ev
    if result is None:
        raise RuntimeError(f"Claude Code failed: {err.decode(errors='replace').strip()[-300:] or proc.returncode}")
    if result.get("is_error"):
        raise RuntimeError(f"Claude Code error: {str(result.get('result') or result.get('subtype'))[:300]}")
    return str(result.get("result", "")).strip(), tools


SARVAM_API_KEY = os.environ.get("SARVAM_API_KEY", "")
SARVAM_MODEL = os.environ.get("SARVAM_MODEL", "saaras:v4")
SARVAM_LANGUAGE = os.environ.get("SARVAM_LANGUAGE", "en-IN")
SARVAM_MODE = os.environ.get("SARVAM_MODE", "transcribe")
MIN_AUDIO_SECONDS = 0.5


def _transcribe_sync(wav: Path) -> str:
    from sarvamai import SarvamAI

    client = SarvamAI(api_subscription_key=SARVAM_API_KEY)
    with open(wav, "rb") as f:
        r = client.speech_to_text.transcribe(
            file=f, model=SARVAM_MODEL, language_code=SARVAM_LANGUAGE, mode=SARVAM_MODE,
        )
    return (r.transcript or "").strip()


async def transcribe(wav: Path) -> str:
    """Speech to text with the Sarvam REST API, on the saved WAV of the turn."""
    if not SARVAM_API_KEY:
        raise RuntimeError("SARVAM_API_KEY is not set in backend/.env")
    return await asyncio.to_thread(_transcribe_sync, wav)


async def process_turn(t: Turn) -> None:
    """Run the pipeline after the locket sends `end`: Sarvam, then Claude Code."""
    if t.audio_seconds < MIN_AUDIO_SECONDS:
        raise RuntimeError(f"recording too short ({t.audio_seconds:.1f} s)")

    t0 = time.monotonic()
    t.transcript = await transcribe(RECORDINGS / t.wav_name)
    t.timings["stt"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: transcript %r", t.turn, t.transcript)
    await hub.push_turn(t)
    if not t.transcript:
        raise RuntimeError("no speech heard")

    t0 = time.monotonic()
    t.reply, t.tools = await ask_claude(t.transcript)
    t.timings["claude"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: reply %r, %d tool calls", t.turn, t.reply, len(t.tools))
    t.timings["total"] = round(time.monotonic() - t.ended_at, 3) if t.ended_at else 0.0


# --------------------------------------------------------------------- locket socket


class LocketSession:
    def __init__(self, ws: WebSocket) -> None:
        self.ws = ws
        self.turn: Turn | None = None
        self.wav: wave.Wave_write | None = None
        self.tasks: set[asyncio.Task] = set()

    async def send_state(self, turn: int, state: str, msg: str | None = None) -> None:
        payload = {"type": "state", "state": state, "turn": turn}
        if msg:
            payload["msg"] = msg
        try:
            await self.ws.send_text(json.dumps(payload))
        except Exception:
            log.warning("could not send %s for turn %s: locket gone", state, turn)

    def close_wav(self) -> None:
        if self.wav:
            self.wav.close()
            self.wav = None

    async def on_start(self, n: int) -> None:
        if self.turn and self.turn.status == "listening":
            log.warning("turn %s started before turn %s ended; dropping old turn", n, self.turn.turn)
            self.close_wav()
            self.turn.status = "error"
            self.turn.error = "superseded"
            await hub.push_turn(self.turn)

        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        t = Turn(turn=n, started_at=time.time(), wav_name=f"{stamp}-turn{n}.wav")
        self.wav = wave.open(str(RECORDINGS / t.wav_name), "wb")
        self.wav.setnchannels(1)
        self.wav.setsampwidth(2)
        self.wav.setframerate(SAMPLE_RATE)
        self.turn = t
        hub.history.append(t)
        log.info("turn %s: start", n)
        await hub.push_turn(t)

    async def on_audio(self, data: bytes) -> None:
        if not self.turn or self.turn.status != "listening" or not self.wav:
            return
        self.wav.writeframes(data)
        self.turn.audio_bytes += len(data)
        self.turn.chunks += 1

    async def on_end(self, n: int) -> None:
        t = self.turn
        if not t or t.turn != n or t.status != "listening":
            log.warning("end for unknown turn %s", n)
            return
        self.close_wav()
        t.ended_at = time.monotonic()
        wall = time.time() - t.started_at
        log.info(
            "turn %s: end, %d chunks, %.2f s audio over %.2f s wall -> %s",
            n, t.chunks, t.audio_seconds, wall, t.wav_name,
        )
        t.status = "working"
        await self.send_state(n, "working")
        await hub.push_turn(t)

        task = asyncio.create_task(self.finish(t))
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)

    async def finish(self, t: Turn) -> None:
        try:
            await process_turn(t)
            t.status = "done"
            await self.send_state(t.turn, "done")
        except Exception as e:  # any failure becomes an error blink
            log.exception("turn %s failed", t.turn)
            t.status = "error"
            t.error = str(e) or type(e).__name__
            await self.send_state(t.turn, "error", t.error[:120])
        await hub.push_turn(t)

    async def on_text(self, raw: str) -> None:
        try:
            msg = json.loads(raw)
        except json.JSONDecodeError:
            log.warning("bad JSON from locket: %r", raw[:200])
            return
        kind = msg.get("type")
        if kind == "hello":
            hub.device.update(fw=msg.get("fw"), rssi=msg.get("rssi"))
            log.info("locket hello: fw %s, rssi %s", msg.get("fw"), msg.get("rssi"))
            await hub.push_device()
        elif kind == "status":
            hub.device["rssi"] = msg.get("rssi")
            await hub.push_device()
        elif kind == "start":
            await self.on_start(int(msg.get("turn", 0)))
        elif kind == "end":
            await self.on_end(int(msg.get("turn", 0)))
        else:
            log.info("unknown message from locket: %s", msg)

    async def cleanup(self) -> None:
        self.close_wav()
        if self.turn and self.turn.status == "listening":
            self.turn.status = "error"
            self.turn.error = "locket disconnected mid-turn"
            await hub.push_turn(self.turn)


@app.websocket("/locket")
async def locket_socket(ws: WebSocket, token: str = "") -> None:
    if not DEVICE_TOKEN or not secrets.compare_digest(token, DEVICE_TOKEN):
        log.warning("locket rejected: bad token from %s", ws.client)
        await ws.close(code=1008)
        return
    await ws.accept()
    session = LocketSession(ws)
    old, hub.locket = hub.locket, session
    if old:  # the locket reconnected before the old socket timed out
        try:
            await old.ws.close()
        except Exception:
            pass
    hub.device.update(online=True, since=time.time())
    log.info("locket connected from %s", ws.client)
    await hub.push_device()
    try:
        while True:
            msg = await ws.receive()
            if msg["type"] == "websocket.disconnect":
                break
            if msg.get("bytes") is not None:
                await session.on_audio(msg["bytes"])
            elif msg.get("text") is not None:
                await session.on_text(msg["text"])
    except WebSocketDisconnect:
        pass
    finally:
        await session.cleanup()
        if hub.locket is session:
            hub.locket = None
            hub.device.update(online=False)
            log.info("locket disconnected")
            await hub.push_device()
        else:
            log.info("old locket socket closed")


# --------------------------------------------------------------------- status page


@app.get("/")
async def index() -> FileResponse:
    return FileResponse(BASE / "static" / "index.html")


@app.websocket("/ui")
async def ui_socket(ws: WebSocket) -> None:
    await ws.accept()
    hub.pages.add(ws)
    await ws.send_json(hub.snapshot())
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass
    finally:
        hub.pages.discard(ws)


# --------------------------------------------------------------------- manual test

if __name__ == "__main__":
    # Test the Claude step without the locket or speech-to-text:
    #   uv run python app.py "Draft a post about Bezier curves with an ASCII header"
    #   uv run python app.py recordings/<file>.wav    (Sarvam, then Claude)
    async def _main() -> None:
        t0 = time.monotonic()
        text = " ".join(sys.argv[1:]) or "Say hello in five words."
        if text.endswith(".wav"):
            text = await transcribe(Path(text))
            print(f"transcript ({time.monotonic() - t0:.1f} s):", text)
        reply, tools = await ask_claude(text)
        for tool in tools:
            print("tool:", tool["name"], json.dumps(tool["input"])[:200])
        print("reply:", reply)
        print(f"took {time.monotonic() - t0:.1f} s")

    asyncio.run(_main())
