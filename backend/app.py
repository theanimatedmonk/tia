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
import secrets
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


async def process_turn(t: Turn) -> None:
    """Run the pipeline after the locket sends `end`.

    M2: nothing to do beyond the saved WAV. M3 adds the final transcript,
    M4/M5 add the Claude call.
    """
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
        hub.device.update(online=False)
        log.info("locket disconnected")
        await hub.push_device()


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
