#include "tia.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mbedtls/base64.h>

#include <atomic>

#include "secrets.h"

#ifndef TIA_API_HOST
#define TIA_API_HOST "flockmail-backend.flock-staging.com"
#endif
#ifndef TIA_SESSION_TOKEN
#define TIA_SESSION_TOKEN ""
#endif
#ifndef TIA_LOCALE
#define TIA_LOCALE "en"
#endif
#ifndef TIA_TIMEZONE
#define TIA_TIMEZONE "Asia/Kolkata"
#endif

namespace tia {
namespace {

constexpr uint32_t SAMPLE_RATE = 16000;
constexpr size_t WAV_HEADER_BYTES = 44;
constexpr uint32_t POLL_MS = 1500;
constexpr uint32_t ANSWER_TIMEOUT_MS = 95000;  // main.cpp gives up at 100 s
constexpr uint16_t HTTP_TIMEOUT_MS = 40000;
constexpr const char *FAILED_MARKER = "FAILED";  // text of a turn the server could not finish

struct Job {
  const uint8_t *pcm;
  size_t bytes;
  uint32_t turn;
};

std::atomic<Result> state{Result::Done};
String errorMsg;  // written by the task before state becomes Error
Job job;

void fail(const String &msg) {
  errorMsg = msg;
  Serial.printf("tia: turn %lu failed: %s\n", (unsigned long)job.turn, msg.c_str());
  state.store(Result::Error);
}

void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }
void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

void writeWavHeader(uint8_t *h, uint32_t dataBytes) {
  memcpy(h, "RIFF", 4);
  put32(h + 4, 36 + dataBytes);
  memcpy(h + 8, "WAVEfmt ", 8);
  put32(h + 16, 16);               // fmt chunk size
  put16(h + 20, 1);                // PCM
  put16(h + 22, 1);                // mono
  put32(h + 24, SAMPLE_RATE);
  put32(h + 28, SAMPLE_RATE * 2);  // byte rate
  put16(h + 32, 2);                // block align
  put16(h + 34, 16);               // bits per sample
  memcpy(h + 36, "data", 4);
  put32(h + 40, dataBytes);
}

// Builds {"audio":"<base64 WAV>","audioFormat":"wav","clientContext":{...}} in PSRAM.
uint8_t *buildVoiceBody(size_t &len) {
  size_t wavBytes = WAV_HEADER_BYTES + job.bytes;
  uint8_t *wav = static_cast<uint8_t *>(ps_malloc(wavBytes));
  if (!wav) return nullptr;
  writeWavHeader(wav, job.bytes);
  memcpy(wav + WAV_HEADER_BYTES, job.pcm, job.bytes);

  static const char head[] = "{\"audio\":\"";
  static const char tail[] = "\",\"audioFormat\":\"wav\",\"clientContext\":{\"locale\":\"" TIA_LOCALE
                             "\",\"timezone\":\"" TIA_TIMEZONE "\"}}";
  size_t b64Cap = 4 * ((wavBytes + 2) / 3) + 1;
  uint8_t *body = static_cast<uint8_t *>(ps_malloc(sizeof(head) - 1 + b64Cap + sizeof(tail)));
  if (!body) {
    free(wav);
    return nullptr;
  }
  memcpy(body, head, sizeof(head) - 1);
  size_t b64Len = 0;
  mbedtls_base64_encode(body + sizeof(head) - 1, b64Cap, &b64Len, wav, wavBytes);
  free(wav);
  memcpy(body + sizeof(head) - 1 + b64Len, tail, sizeof(tail) - 1);
  len = sizeof(head) - 1 + b64Len + sizeof(tail) - 1;
  return body;
}

// POST to a Tia API with the session of the staging account. Returns the HTTP
// status, or a negative HTTPClient error. Never prints the token.
int post(const char *path, const uint8_t *body, size_t len, String &response) {
  // Prototype only: the server certificate is not checked. Use a staging account.
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, TIA_API_HOST, 443, path, true)) return -1;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-A1", String("1;") + TIA_SESSION_TOKEN);
  int code = http.POST(const_cast<uint8_t *>(body), len);
  response = code > 0 ? http.getString() : HTTPClient::errorToString(code);
  http.end();
  return code;
}

String httpError(const char *what, int code, const String &response) {
  return String(what) + " HTTP " + code + ": " + response.substring(0, 80);
}

bool startVoiceTurn(uint64_t &conversationId, uint32_t &cursor) {
  size_t len = 0;
  uint8_t *body = buildVoiceBody(len);
  if (!body) {
    fail("no PSRAM for the request");
    return false;
  }
  Serial.printf("tia: turn %lu, sending %u bytes to /aai/voice/chat\n", (unsigned long)job.turn, (unsigned)len);
  String response;
  uint32_t t0 = millis();
  int code = post("/aai/voice/chat", body, len, response);
  free(body);
  if (code != 200) {
    fail(httpError("voice/chat", code, response));
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, response) || !doc["conversationId"].is<uint64_t>()) {
    fail("bad voice/chat response");
    return false;
  }
  conversationId = doc["conversationId"].as<uint64_t>();
  cursor = doc["userMessageId"].as<uint32_t>();
  Serial.printf("tia: conversation %llu in %lu ms, heard: %s\n", (unsigned long long)conversationId,
                (unsigned long)(millis() - t0), doc["transcript"] | "");
  return true;
}

// Polls sync until the turn stops running. True when Tia answered.
bool waitForAnswer(uint64_t conversationId, uint32_t cursor) {
  char body[96];
  size_t len = snprintf(body, sizeof(body), "{\"conversationId\":%llu,\"lastMsgId\":%lu}",
                        (unsigned long long)conversationId, (unsigned long)cursor);
  JsonDocument filter;
  filter["status"] = true;
  filter["messages"][0]["chatRole"] = true;
  filter["messages"][0]["content"]["text"] = true;

  uint32_t t0 = millis();
  while (millis() - t0 < ANSWER_TIMEOUT_MS) {
    delay(POLL_MS);
    String response;
    int code = post("/aai/conversation/sync", reinterpret_cast<const uint8_t *>(body), len, response);
    if (code != 200) {
      Serial.println(httpError("sync", code, response));  // one failed poll is not fatal
      continue;
    }
    JsonDocument doc;
    if (deserializeJson(doc, response, DeserializationOption::Filter(filter))) continue;
    if (strcmp(doc["status"] | "", "Running") == 0) continue;

    const char *reply = "";
    for (JsonObject m : doc["messages"].as<JsonArray>()) {
      if (strcmp(m["chatRole"] | "", "Assistant") == 0) reply = m["content"]["text"] | "";
    }
    if (strcmp(reply, FAILED_MARKER) == 0) {
      fail("Tia could not finish this message");
      return false;
    }
    Serial.printf("tia: answered in %lu ms: %.200s\n", (unsigned long)(millis() - t0), reply);
    return true;
  }
  fail("no answer in time; it can still come in the Tia panel");
  return false;
}

void task(void *) {
  uint64_t conversationId = 0;
  uint32_t cursor = 0;
  if (startVoiceTurn(conversationId, cursor) && waitForAnswer(conversationId, cursor)) {
    state.store(Result::Done);
  }
  vTaskDelete(nullptr);
}

}  // namespace

bool start(const uint8_t *pcm, size_t bytes, uint32_t turn) {
  if (state.load() == Result::Running) return false;
  if (!TIA_SESSION_TOKEN[0]) {
    errorMsg = "TIA_SESSION_TOKEN is not set in secrets.h";
    state.store(Result::Error);
    return true;
  }
  job = {pcm, bytes, turn};
  errorMsg = "";
  state.store(Result::Running);
  // TLS needs a large stack.
  if (xTaskCreatePinnedToCore(task, "tia", 16384, nullptr, 3, nullptr, 0) != pdPASS) {
    errorMsg = "cannot start the Tia task";
    state.store(Result::Error);
  }
  return true;
}

Result result(String &msg) {
  Result r = state.load();
  if (r == Result::Error) msg = errorMsg;
  return r;
}

}  // namespace tia
