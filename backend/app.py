"""Voice Locket backend, iteration 1. See docs/iteration-1-spec.md.

M2 scope: accept the locket WebSocket, save each turn to a WAV file, and show
turns on the status page. Speech-to-text (M3) and Claude (M4, M5) plug into
`process_turn`.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import re
import secrets
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.request
import wave
from collections import deque
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path

from dotenv import load_dotenv
from fastapi import FastAPI, HTTPException, WebSocket, WebSocketDisconnect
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
Any request to write something (an essay, post, note, letter or email, also
one for a named person) is an essay draft; you cannot send anything, so write
it as a draft addressed to that person.
If the request does not ask you to write or edit anything, answer it in one
short sentence and do not mention drafts."""

CLAUDE_BIN = os.environ.get("CLAUDE_BIN") or shutil.which("claude") or "claude"
CLAUDE_MODEL = os.environ.get("CLAUDE_MODEL", "sonnet")
CLAUDE_TIMEOUT = float(os.environ.get("CLAUDE_TIMEOUT", "90"))  # the locket gives up at 100 s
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


# LOCKET_MODE picks where a turn goes:
#   claude     Sarvam speech-to-text, then the local Claude Code (default).
#   tia        Sarvam speech-to-text, then POST /aai/chat on Titan staging.
#   tia-voice  The WAV goes to POST /aai/voice/chat on Titan staging, which does speech-to-text itself.
# In both Tia modes the conversation shows in the Tia panel of the web client. See docs/voice-chat-api-spec.md.
LOCKET_MODE = os.environ.get("LOCKET_MODE", "claude")
TIA_API = os.environ.get("TIA_API", "https://flockmail-backend.flock-staging.com").rstrip("/")
TIA_SESSION_TOKEN = os.environ.get("TIA_SESSION_TOKEN", "")
TIA_LOCALE = os.environ.get("TIA_LOCALE", "en")
TIA_TIMEZONE = os.environ.get("TIA_TIMEZONE", "Asia/Kolkata")
TIA_TIMEOUT = float(os.environ.get("TIA_TIMEOUT", "90"))  # the locket gives up at 100 s
TIA_POLL_SECONDS = 1.5
TIA_FAILED_MARKER = "FAILED"  # text of an assistant message for a turn the server could not finish


def _tia_post(path: str, body: dict, timeout: float = 20) -> dict:
    """POST to a Tia API with the session of the staging account. Never logs the token."""
    req = urllib.request.Request(
        TIA_API + path, data=json.dumps(body).encode(), method="POST",
        headers={"Content-Type": "application/json", "X-A1": f"1;{TIA_SESSION_TOKEN}"},
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        detail = e.read().decode(errors="replace")[:200]
        raise RuntimeError(f"Tia {path} returned HTTP {e.code}: {detail}") from None


def _tia_client_context() -> dict:
    return {"locale": TIA_LOCALE, "timezone": TIA_TIMEZONE}


def _check_tia_token() -> None:
    if not TIA_SESSION_TOKEN:
        raise RuntimeError("TIA_SESSION_TOKEN is not set in backend/.env")


async def ask_tia(text: str) -> tuple[str, list[dict]]:
    """Start a turn with a transcript in a new Tia conversation, then wait for the answer."""
    _check_tia_token()
    started = await asyncio.to_thread(_tia_post, "/aai/chat",
                                      {"text": text, "clientContext": _tia_client_context()})
    return await wait_for_tia_reply(started["conversationId"], started["userMessageId"])


async def start_tia_voice(wav: Path) -> tuple[str, int, int]:
    """Send the WAV to POST /aai/voice/chat. The server converts it to text and starts the turn in a new
    conversation. Returns (transcript, conversation id, user message id)."""
    _check_tia_token()
    body = {"audio": base64.b64encode(wav.read_bytes()).decode(), "audioFormat": "wav",
            "clientContext": _tia_client_context()}
    started = await asyncio.to_thread(_tia_post, "/aai/voice/chat", body, 40)
    return (started.get("transcript") or "").strip(), started["conversationId"], started["userMessageId"]


async def wait_for_tia_reply(conversation_id: int, cursor: int) -> tuple[str, list[dict]]:
    """Poll /aai/conversation/sync until the turn is no longer running. Returns (reply, tools)."""
    log.info("tia: conversation %s, message %s", conversation_id, cursor)
    deadline = time.monotonic() + TIA_TIMEOUT
    while time.monotonic() < deadline:
        await asyncio.sleep(TIA_POLL_SECONDS)
        sync = await asyncio.to_thread(_tia_post, "/aai/conversation/sync",
                                       {"conversationId": conversation_id, "lastMsgId": cursor})
        if sync.get("status") == "Running":
            continue
        replies = [m for m in sync.get("messages") or [] if m.get("chatRole") == "Assistant"]
        reply = ((replies[-1].get("content") or {}).get("text") or "").strip() if replies else ""
        if reply == TIA_FAILED_MARKER:
            raise RuntimeError("Tia could not finish this message")
        tools = [{"name": key} for key in sync.get("toolLabelKeys") or []]
        return reply, tools
    raise RuntimeError(f"Tia took longer than {TIA_TIMEOUT:.0f} s; the answer can still come in the Tia panel")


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


# Spoken Wi-Fi commands, for example "switch to mobile" or "office wifi pe switch karo".
# Only short requests count, so an essay about "switching home" goes to Claude.
WIFI_ALIASES = {"mobile": "mobile", "hotspot": "mobile", "phone": "mobile",
                "home": "home", "office": "office", "auto": "auto", "automatic": "auto"}
WIFI_VERB = re.compile(r"\b(switch|connect)|\bwi[- ]?fi\b|\bnetwork\b", re.I)
WIFI_NAME = re.compile(r"\b(" + "|".join(WIFI_ALIASES) + r")\b", re.I)


def wifi_command(text: str) -> str | None:
    """Return the network name if the transcript is a Wi-Fi switch command."""
    if len(text.split()) > 12 or not WIFI_VERB.search(text):
        return None
    m = WIFI_NAME.search(text)
    return WIFI_ALIASES[m.group(1).lower()] if m else None


async def process_turn(t: Turn) -> str | None:
    """Run the pipeline after the locket sends `end`: Sarvam, then Claude Code.

    Returns a network name when the turn is a Wi-Fi switch command.
    """
    if t.audio_seconds < MIN_AUDIO_SECONDS:
        raise RuntimeError(f"recording too short ({t.audio_seconds:.1f} s)")

    if LOCKET_MODE == "tia-voice":
        return await process_tia_voice_turn(t)

    t0 = time.monotonic()
    t.transcript = await transcribe(RECORDINGS / t.wav_name)
    t.timings["stt"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: transcript %r", t.turn, t.transcript)
    await hub.push_turn(t)
    if not t.transcript:
        raise RuntimeError("no speech heard")

    net = wifi_command(t.transcript)
    if net:
        t.reply = f"Switching the locket to {net} Wi-Fi."
        log.info("turn %s: wifi command -> %s", t.turn, net)
        return net

    t0 = time.monotonic()
    if LOCKET_MODE.startswith("tia"):
        t.reply, t.tools = await ask_tia(t.transcript)
        t.timings["tia"] = round(time.monotonic() - t0, 3)
    else:
        t.reply, t.tools = await ask_claude(t.transcript)
        t.timings["claude"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: reply %r, %d tool calls", t.turn, t.reply, len(t.tools))
    t.timings["total"] = round(time.monotonic() - t.ended_at, 3) if t.ended_at else 0.0
    return None


async def process_tia_voice_turn(t: Turn) -> None:
    """tia-voice mode: the server does speech-to-text. Spoken Wi-Fi commands do not work in this mode,
    because the server has already started the Tia turn when the transcript comes back."""
    t0 = time.monotonic()
    t.transcript, conversation_id, cursor = await start_tia_voice(RECORDINGS / t.wav_name)
    t.timings["stt"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: transcript %r", t.turn, t.transcript)
    await hub.push_turn(t)

    t0 = time.monotonic()
    t.reply, t.tools = await wait_for_tia_reply(conversation_id, cursor)
    t.timings["tia"] = round(time.monotonic() - t0, 3)
    log.info("turn %s: reply %r, %d tool calls", t.turn, t.reply, len(t.tools))
    t.timings["total"] = round(time.monotonic() - t.ended_at, 3) if t.ended_at else 0.0
    return None


# --------------------------------------------------------------------- locket socket


def net_info(msg: dict) -> dict:
    return {k: msg.get(k) for k in ("rssi", "net", "prefer", "nets")}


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

    async def send_wifi(self, net: str) -> None:
        # The locket reconnects at once, so this socket closes soon after.
        await self.ws.send_text(json.dumps({"type": "wifi", "use": net}))
        log.info("sent wifi switch to %s", net)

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
            net = await process_turn(t)
            t.status = "done"
            await self.send_state(t.turn, "done")
            if net:
                await self.send_wifi(net)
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
            hub.device.update(fw=msg.get("fw"), **net_info(msg))
            log.info("locket hello: fw %s, net %s, rssi %s", msg.get("fw"), msg.get("net"), msg.get("rssi"))
            await hub.push_device()
        elif kind == "status":
            hub.device.update(net_info(msg))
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


@app.post("/wifi")
async def switch_wifi(body: dict) -> dict:
    """Tell the locket which Wi-Fi to prefer: {"use": "home" | "mobile" | "office" | "auto"}."""
    if not hub.locket:
        raise HTTPException(409, "locket is offline")
    net = str(body.get("use", "")).lower()
    known = (hub.device.get("nets") or "").replace(" ", "").split(",") + ["auto"]
    if net not in known:
        raise HTTPException(400, f"unknown network {net!r}; known: {', '.join(known)}")
    await hub.locket.send_wifi(net)
    return {"ok": True, "use": net}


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
        if text.endswith(".wav") and LOCKET_MODE == "tia-voice":
            transcript, conversation_id, cursor = await start_tia_voice(Path(text))
            print(f"transcript ({time.monotonic() - t0:.1f} s):", transcript)
            reply, tools = await wait_for_tia_reply(conversation_id, cursor)
            print("tools:", [tool["name"] for tool in tools])
            print("reply:", reply)
            print(f"took {time.monotonic() - t0:.1f} s")
            return
        if text.endswith(".wav"):
            text = await transcribe(Path(text))
            print(f"transcript ({time.monotonic() - t0:.1f} s):", text)
        reply, tools = await (ask_tia(text) if LOCKET_MODE.startswith("tia") else ask_claude(text))
        for tool in tools:
            print("tool:", tool["name"], json.dumps(tool["input"])[:200])
        print("reply:", reply)
        print(f"took {time.monotonic() - t0:.1f} s")

    asyncio.run(_main())
