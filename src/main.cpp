// Voice Locket firmware, iteration 1. See docs/iteration-1-spec.md.
//
// Thin client: while BOOT is held, record the PDM mic and stream 100 ms PCM
// chunks to the backend over a WebSocket. The LED shows the turn state.
//
// With TIA_DIRECT 1 in secrets.h there is no laptop backend: after the press,
// the locket sends the recording to Tia on Titan staging itself (see tia.h).

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP_I2S.h>
#include <WebSocketsClient.h>
#include <WiFi.h>

#include <atomic>

#include "net.h"
#include "portal.h"
#include "secrets.h"
#include "tia.h"

#ifndef TIA_DIRECT
#define TIA_DIRECT 0
#endif

// ---------------------------------------------------------------- constants

static constexpr const char *FW_VERSION = "0.3.0";

static constexpr int PIN_MIC_CLK = 42;
static constexpr int PIN_MIC_DATA = 41;
static constexpr int PIN_BUTTON = 0;   // BOOT, active low
static constexpr int PIN_LED = 21;     // user LED, on when LOW

static constexpr uint32_t SAMPLE_RATE = 16000;
static constexpr size_t CHUNK_BYTES = 3200;       // 100 ms of 16-bit mono
static constexpr size_t BLOCK_BYTES = 320;        // 10 ms, one I2S read
static constexpr size_t MAX_CHUNKS = 300;         // 30 s cap

static constexpr uint32_t MIN_PRESS_MS = 300;     // shorter presses are taps
static constexpr uint32_t DEBOUNCE_MS = 30;
static constexpr uint32_t WORKING_TIMEOUT_MS = 100000;
static constexpr uint32_t ERROR_BLINK_MS = 2000;
static constexpr uint32_t OFFLINE_PERIOD_MS = 5000;  // rapid blink 2 s of every 5 s
static constexpr uint32_t STATUS_PERIOD_MS = 10000;  // RSSI report

// ---------------------------------------------------------------- state

enum class State { Offline, Idle, Listening, Working, Done, Error };

static const char *stateName(State s) {
  switch (s) {
    case State::Offline: return "OFFLINE";
    case State::Idle: return "IDLE";
    case State::Listening: return "LISTENING";
    case State::Working: return "WORKING";
    case State::Done: return "DONE";
    case State::Error: return "ERROR";
  }
  return "?";
}

static State state = State::Offline;
static uint32_t stateSince = 0;
static uint32_t turn = 0;

static WebSocketsClient ws;
static I2SClass i2s;

// Audio: the audio task fills PSRAM chunk by chunk; loop() sends finished chunks.
static uint8_t *audioBuf = nullptr;
static std::atomic<bool> recordRequested{false};
static std::atomic<bool> recordActive{false};
static std::atomic<uint32_t> chunksWritten{0};
static uint32_t chunksSent = 0;
static bool startSent = false;      // `start` goes out once the press passes 300 ms
static bool turnLocal = false;      // press began while offline: LED only, nothing sent

// Button.
static bool buttonDown = false;
static bool buttonRaw = false;
static uint32_t buttonRawSince = 0;
static uint32_t pressStart = 0;
static bool waitForRelease = false;  // after the 30 s cap, ignore until released

static uint32_t lastStatusSent = 0;
static bool wsStarted = false;      // ws.begin() runs after the backend address is known

// ---------------------------------------------------------------- helpers

static void setLed(bool on) { digitalWrite(PIN_LED, on ? LOW : HIGH); }

static void enterState(State s, const char *why = nullptr) {
  if (s == state) return;
  Serial.printf("[%8lu] %s -> %s (turn %lu)%s%s\n", millis(), stateName(state), stateName(s),
                (unsigned long)turn, why ? ": " : "", why ? why : "");
  state = s;
  stateSince = millis();
}

// In TIA_DIRECT mode the locket talks to Tia over HTTPS, so Wi-Fi is enough.
static bool backendConnected() { return TIA_DIRECT || ws.isConnected(); }

static bool online() { return WiFi.status() == WL_CONNECTED && backendConnected(); }

static void sendJson(JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  ws.sendTXT(out);
}

static void sendControl(const char *type) {
  JsonDocument doc;
  doc["type"] = type;
  doc["turn"] = turn;
  sendJson(doc);
}

static void addNetInfo(JsonDocument &doc) {
  doc["rssi"] = WiFi.RSSI();
  doc["net"] = net::current();
  doc["prefer"] = net::preferred();
  doc["nets"] = net::names();
}

static void sendStatus() {
  JsonDocument doc;
  doc["type"] = "status";
  addNetInfo(doc);
  sendJson(doc);
}

// ---------------------------------------------------------------- audio

static void audioTask(void *) {
  static uint8_t block[BLOCK_BYTES];
  size_t fill = 0;
  for (;;) {
    // Always read, so the DMA buffer holds fresh audio when a press starts.
    size_t n = i2s.readBytes(reinterpret_cast<char *>(block), BLOCK_BYTES);

    bool want = recordRequested.load();
    if (want && !recordActive.load()) {
      fill = 0;
      chunksWritten.store(0);
      recordActive.store(true);
      continue;  // drop the block that straddles the press
    }
    if (!want) {
      if (recordActive.load()) recordActive.store(false);  // partial chunk dropped
      continue;
    }

    uint32_t idx = chunksWritten.load();
    if (idx >= MAX_CHUNKS || n == 0) continue;
    size_t take = min(n, CHUNK_BYTES - fill);
    memcpy(audioBuf + idx * CHUNK_BYTES + fill, block, take);
    fill += take;
    if (fill == CHUNK_BYTES) {
      fill = 0;
      chunksWritten.store(idx + 1);
    }
  }
}

static void startRecording() {
  chunksSent = 0;
  recordRequested.store(true);
}

static void stopRecording() {
  recordRequested.store(false);
  uint32_t t0 = millis();
  while (recordActive.load() && millis() - t0 < 50) delay(1);
}

static void flushChunks() {
  uint32_t ready = chunksWritten.load();
  while (chunksSent < ready && ws.isConnected()) {
    ws.sendBIN(audioBuf + chunksSent * CHUNK_BYTES, CHUNK_BYTES);
    chunksSent++;
  }
}

// ---------------------------------------------------------------- websocket

static void onBackendMessage(const char *payload, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) {
    Serial.printf("bad JSON from backend: %.*s\n", (int)len, payload);
    return;
  }
  const char *type = doc["type"] | "";
  if (strcmp(type, "wifi") == 0) {
    const char *use = doc["use"] | "";
    if (!net::use(use)) Serial.printf("backend: unknown network '%s'\n", use);
    return;
  }
  if (strcmp(type, "state") != 0) return;

  // Ignore late messages from an earlier turn.
  if (doc["turn"].is<uint32_t>() && doc["turn"].as<uint32_t>() != turn) {
    Serial.printf("ignoring message for old turn %lu\n", (unsigned long)doc["turn"].as<uint32_t>());
    return;
  }
  if (state != State::Working) return;

  const char *s = doc["state"] | "";
  if (strcmp(s, "working") == 0) {
    Serial.println("backend: transcript received");
  } else if (strcmp(s, "done") == 0) {
    enterState(State::Done);
  } else if (strcmp(s, "error") == 0) {
    enterState(State::Error, doc["msg"] | "backend error");
  }
}

static void onWsEvent(WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED: {
      Serial.printf("ws connected: %.*s\n", (int)length, (const char *)payload);
      JsonDocument doc;
      doc["type"] = "hello";
      doc["fw"] = FW_VERSION;
      addNetInfo(doc);
      sendJson(doc);
      lastStatusSent = millis();
      break;
    }
    case WStype_DISCONNECTED:
      Serial.println("ws disconnected");
      break;
    case WStype_TEXT:
      onBackendMessage(reinterpret_cast<const char *>(payload), length);
      break;
    case WStype_ERROR:
      Serial.printf("ws error: %.*s\n", (int)length, (const char *)payload);
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------- button

// Returns +1 on press, -1 on release, 0 otherwise (debounced).
static int pollButton() {
  bool raw = digitalRead(PIN_BUTTON) == LOW;
  uint32_t now = millis();
  if (raw != buttonRaw) {
    buttonRaw = raw;
    buttonRawSince = now;
  }
  if (buttonRaw != buttonDown && now - buttonRawSince >= DEBOUNCE_MS) {
    buttonDown = buttonRaw;
    return buttonDown ? 1 : -1;
  }
  return 0;
}

// ---------------------------------------------------------------- turn flow

static void beginPress() {
  turn++;
  pressStart = millis();
  startSent = false;
  turnLocal = !online();
  startRecording();
  enterState(State::Listening, turnLocal ? "offline, LED test only" : nullptr);
}

static void endTurn(const char *why) {
  stopRecording();
  uint32_t held = millis() - pressStart;

  if (held < MIN_PRESS_MS) {
    // Three taps in 2 s start setup mode.
    static uint32_t taps[3] = {0, 0, 0};
    taps[0] = taps[1];
    taps[1] = taps[2];
    taps[2] = millis();
    if (taps[0] && taps[2] - taps[0] < 2000) {
      taps[0] = taps[1] = taps[2] = 0;
      Serial.println("three taps: setup mode");
      portal::start();
    }
    Serial.printf("tap of %lu ms ignored\n", (unsigned long)held);
    enterState(online() ? State::Idle : State::Offline, "tap");
    return;
  }
  if (TIA_DIRECT) {
    if (turnLocal || WiFi.status() != WL_CONNECTED) {
      enterState(State::Error, "no Wi-Fi");
    } else if (!tia::start(audioBuf, chunksWritten.load() * CHUNK_BYTES, turn)) {
      enterState(State::Error, "previous Tia turn still running");
    } else {
      Serial.printf("recorded %lu chunks (%.1f s)\n", (unsigned long)chunksWritten.load(), chunksWritten.load() / 10.0f);
      enterState(State::Working, why);
    }
    return;
  }
  if (turnLocal || !startSent || !ws.isConnected()) {
    enterState(State::Error, "not connected to backend");
    return;
  }
  flushChunks();
  sendControl("end");
  Serial.printf("sent %lu chunks (%.1f s)\n", (unsigned long)chunksSent, chunksSent / 10.0f);
  enterState(State::Working, why);
}

static void updateListening() {
  if (turnLocal) return;

  if (TIA_DIRECT) {  // nothing is streamed; the whole recording goes out at the end
    if (chunksWritten.load() >= MAX_CHUNKS) {
      waitForRelease = true;
      endTurn("30 s cap");
    }
    return;
  }

  if (!ws.isConnected()) {
    stopRecording();
    enterState(State::Error, "connection lost while listening");
    return;
  }
  if (!startSent && millis() - pressStart >= MIN_PRESS_MS) {
    sendControl("start");
    startSent = true;
  }
  if (startSent) flushChunks();

  if (chunksWritten.load() >= MAX_CHUNKS) {
    waitForRelease = true;
    endTurn("30 s cap");
  }
}

// ---------------------------------------------------------------- LED

static void updateLed() {
  // Setup mode with no Wi-Fi: two short blinks every 1.5 s.
  if (portal::active() && WiFi.status() != WL_CONNECTED &&
      (state == State::Offline || state == State::Idle)) {
    uint32_t p = millis() % 1500;
    setLed(p < 100 || (p >= 250 && p < 350));
    return;
  }
  uint32_t t = millis() - stateSince;
  switch (state) {
    case State::Idle: setLed(false); break;
    case State::Listening: setLed(true); break;
    case State::Working: setLed((t / 500) % 2 == 0); break;  // 1 Hz
    case State::Done: setLed(t < 100 || (t >= 200 && t < 300)); break;
    case State::Error: setLed((t / 50) % 2 == 0); break;  // rapid, 10 Hz
    case State::Offline: {
      uint32_t p = t % OFFLINE_PERIOD_MS;
      setLed(p < ERROR_BLINK_MS && (p / 50) % 2 == 0);
      break;
    }
  }
}

// ---------------------------------------------------------------- backend and serial

// Start the WebSocket when the backend address is known or changes. If the
// backend does not answer for 20 s, ask net to look up the address again.
static void connectBackend() {
  if (TIA_DIRECT) return;
  String host;
  if (net::takeBackendChange(host)) {
    if (wsStarted) ws.disconnect();
    String path = String("/locket?token=") + DEVICE_TOKEN;
#if BACKEND_USE_SSL
    ws.beginSSL(host.c_str(), BACKEND_PORT, path.c_str());
#else
    ws.begin(host.c_str(), BACKEND_PORT, path.c_str());
#endif
    ws.onEvent(onWsEvent);
    ws.setReconnectInterval(2000);
    ws.enableHeartbeat(15000, 3000, 2);
    wsStarted = true;
    Serial.printf("ws: connecting to %s:%d\n", host.c_str(), BACKEND_PORT);
  }

  static uint32_t downSince = 0;
  if (ws.isConnected() || WiFi.status() != WL_CONNECTED) {
    downSince = millis();
  } else if (millis() - downSince > 20000) {
    downSince = millis();
    net::backendUnreachable();
  }
}

// USB serial commands, for use when the backend cannot be reached:
//   wifi            show the networks and the preference
//   wifi <name>     prefer a network (home, mobile, office, ...) or auto
//   setup           start setup mode (the "Tia-Setup-XXXX" Wi-Fi and page)
//   setup stop      stop setup mode
static void readSerialCommand() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') {
      if (line.length() < 64) line += c;
      continue;
    }
    line.trim();
    if (line == "wifi") {
      Serial.printf("Wi-Fi: on '%s', prefer %s, networks %s\n", net::current(), net::preferred(), net::names().c_str());
    } else if (line.startsWith("wifi ")) {
      String name = line.substring(5);
      name.trim();
      if (!net::use(name.c_str())) Serial.printf("unknown network '%s'. Known: %s, auto\n", name.c_str(), net::names().c_str());
    } else if (line == "setup") {
      portal::start();
    } else if (line == "setup stop") {
      portal::stop();
    } else if (line.length()) {
      Serial.printf("unknown command '%s'. Use: wifi, wifi <name>, setup, setup stop\n", line.c_str());
    }
    line = "";
  }
}

// ---------------------------------------------------------------- setup/loop

void setup() {
  pinMode(PIN_LED, OUTPUT);
  setLed(false);
  pinMode(PIN_BUTTON, INPUT_PULLUP);

  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) delay(10);

  Serial.printf("\nVoice Locket fw %s\n", FW_VERSION);
  Serial.printf("PSRAM: %u bytes total, %u free\n", ESP.getPsramSize(), ESP.getFreePsram());

  audioBuf = static_cast<uint8_t *>(ps_malloc(MAX_CHUNKS * CHUNK_BYTES));
  if (!audioBuf) {
    Serial.println("FATAL: cannot allocate audio buffer in PSRAM");
    for (;;) { setLed(true); delay(100); setLed(false); delay(100); }
  }

  i2s.setPinsPdmRx(PIN_MIC_CLK, PIN_MIC_DATA);
  if (!i2s.begin(I2S_MODE_PDM_RX, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
    Serial.println("FATAL: I2S PDM init failed");
    for (;;) { setLed(true); delay(100); setLed(false); delay(100); }
  }
  xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 5, nullptr, 1);

  net::begin();
  portal::begin([] { return online(); }, FW_VERSION);
  if (TIA_DIRECT) Serial.println("TIA_DIRECT: turns go to Tia on staging, no laptop backend");

  enterState(State::Offline, "boot");
}

void loop() {
  net::loop();
  portal::loop();
  connectBackend();
  readSerialCommand();

  if (wsStarted && WiFi.status() == WL_CONNECTED) ws.loop();
  uint32_t now = millis();

  int edge = pollButton();
  if (edge < 0) waitForRelease = false;

  switch (state) {
    case State::Offline:
      if (online()) enterState(State::Idle, "connected");
      else if (edge > 0 && !waitForRelease) beginPress();
      break;

    case State::Idle:
      if (!online()) enterState(State::Offline, "disconnected");
      else if (edge > 0 && !waitForRelease) beginPress();
      break;

    case State::Listening:
      if (edge < 0) endTurn("released");
      else updateListening();
      break;

    case State::Working:
      if (TIA_DIRECT) {
        String why;
        tia::Result r = tia::result(why);
        if (r == tia::Result::Done) enterState(State::Done);
        else if (r == tia::Result::Error) enterState(State::Error, why.c_str());
        else if (now - stateSince >= WORKING_TIMEOUT_MS) enterState(State::Error, "no answer in 100 s");
      } else if (!ws.isConnected()) enterState(State::Error, "connection lost while working");
      else if (now - stateSince >= WORKING_TIMEOUT_MS) enterState(State::Error, "no answer in 100 s");
      break;

    case State::Done:
      if (now - stateSince >= 400) enterState(online() ? State::Idle : State::Offline);
      break;

    case State::Error:
      if (now - stateSince >= ERROR_BLINK_MS) enterState(online() ? State::Idle : State::Offline);
      break;
  }

  if (ws.isConnected() && now - lastStatusSent >= STATUS_PERIOD_MS) {
    sendStatus();
    lastStatusSent = now;
  }

  updateLed();
  delay(1);
}
