#include "net.h"

#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>

#include <vector>

#include "secrets.h"

#ifndef BACKEND_MDNS
#define BACKEND_MDNS ""
#endif
#ifndef LOCKET_MDNS
#define LOCKET_MDNS "tia-locket"
#endif

namespace {

struct KnownNet {
  String name;
  String ssid;
  String pass;
};

struct DefaultNetwork {
  const char *name;
  const char *ssid;
  const char *pass;
};

const DefaultNetwork DEFAULTS[] = WIFI_NETWORKS;

// A connect attempt can take more than 10 s. A shorter retry cuts it off.
constexpr uint32_t RETRY_MS = 20000;
constexpr uint32_t MDNS_TIMEOUT_MS = 2000;

std::vector<KnownNet> nets;
Preferences prefs;
String pref = "auto";
int currentIdx = -1;
uint32_t lastTry = 0;
bool tryNow = true;
bool paused = false;
bool needLookup = false;
String backendHost;
bool backendChanged = false;
String lastErr;

int find(const char *name) {
  for (size_t k = 0; k < nets.size(); k++)
    if (nets[k].ssid.length() && nets[k].name.equalsIgnoreCase(name)) return k;
  return -1;
}

// Scan, then return the preferred network if seen, else the strongest known one.
int pick() {
  int n = WiFi.scanNetworks();
  int best = -1, bestRssi = -1000, preferredIdx = -1;
  for (int i = 0; i < n; i++) {
    for (size_t k = 0; k < nets.size(); k++) {
      if (!nets[k].ssid.length() || WiFi.SSID(i) != nets[k].ssid) continue;
      Serial.printf("Wi-Fi scan: %s (%s), channel %d, RSSI %d\n", nets[k].name.c_str(), nets[k].ssid.c_str(),
                    WiFi.channel(i), WiFi.RSSI(i));
      if (pref.equalsIgnoreCase(nets[k].name)) preferredIdx = k;
      if (WiFi.RSSI(i) > bestRssi) {
        bestRssi = WiFi.RSSI(i);
        best = k;
      }
    }
  }
  WiFi.scanDelete();
  if (preferredIdx >= 0) return preferredIdx;
  if (best < 0) {
    Serial.printf("Wi-Fi scan: no known network on 2.4 GHz (%d networks found)\n", n);
    lastErr = "no known network found";
  } else if (pref != "auto") {
    Serial.printf("Wi-Fi: %s not seen, using %s\n", pref.c_str(), nets[best].name.c_str());
  }
  return best;
}

void connect() {
  lastTry = millis();
  tryNow = false;
  WiFi.disconnect();
  currentIdx = pick();
  if (currentIdx < 0) return;
  const KnownNet &n = nets[currentIdx];
  Serial.printf("Wi-Fi: connecting to %s (%s)\n", n.name.c_str(), n.ssid.c_str());
  WiFi.begin(n.ssid.c_str(), n.pass.c_str());
}

void lookup() {
  needLookup = false;
  String host;
  if (BACKEND_MDNS[0]) {
    IPAddress ip = MDNS.queryHost(BACKEND_MDNS, MDNS_TIMEOUT_MS);
    if (ip.toString() != "0.0.0.0") host = ip.toString();
    else Serial.printf("mDNS: %s.local not found, using %s\n", BACKEND_MDNS, BACKEND_HOST);
  }
  if (host.isEmpty()) host = BACKEND_HOST;
  if (host != backendHost) {
    Serial.printf("backend: %s\n", host.c_str());
    backendHost = host;
    backendChanged = true;
  }
}

// NVS keys are at most 15 characters.
String key(char kind, const String &name) { return String(kind) + "_" + name.substring(0, 12); }

}  // namespace

namespace net {

void begin() {
  prefs.begin("net", false);

  // Networks from secrets.h, then networks saved from the setup page. A saved
  // network replaces the secrets.h network with the same name.
  for (const auto &d : DEFAULTS) nets.push_back({d.name, d.ssid, d.pass});
  String saved = prefs.getString("saved", "");
  int start = 0;
  while (start < (int)saved.length()) {
    int comma = saved.indexOf(',', start);
    if (comma < 0) comma = saved.length();
    String name = saved.substring(start, comma);
    start = comma + 1;
    if (name.isEmpty()) continue;
    KnownNet n{name, prefs.getString(key('s', name).c_str(), ""), prefs.getString(key('p', name).c_str(), "")};
    int k = -1;
    for (size_t i = 0; i < nets.size(); i++)
      if (nets[i].name.equalsIgnoreCase(name)) k = i;
    if (k >= 0) nets[k] = n;
    else nets.push_back(n);
  }

  pref = prefs.getString("prefer", "auto");
  if (pref != "auto" && find(pref.c_str()) < 0) pref = "auto";
  Serial.printf("Wi-Fi: networks %s, prefer %s\n", names().c_str(), pref.c_str());

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    uint8_t r = info.wifi_sta_disconnected.reason;
    const char *why = WiFi.disconnectReasonName((wifi_err_reason_t)r);
    Serial.printf("Wi-Fi: disconnected, reason %u (%s)\n", r, why);
    if (r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT)
      lastErr = "wrong password?";
    else if (r == WIFI_REASON_NO_AP_FOUND) lastErr = "network not found";
    else if (r == 210) lastErr = "security type not supported (enterprise?)";
    else if (r != WIFI_REASON_ASSOC_LEAVE) lastErr = String("reason ") + r + " " + why;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  if (MDNS.begin(LOCKET_MDNS)) MDNS.addService("http", "tcp", 80);
}

void loop() {
  static wl_status_t last = WL_IDLE_STATUS;
  wl_status_t w = WiFi.status();
  if (w != last) {
    if (w == WL_CONNECTED) {
      Serial.printf("Wi-Fi: connected to %s, IP %s, RSSI %d\n", current(), WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      lastErr = "";
      needLookup = true;
    } else if (last == WL_CONNECTED) {
      Serial.println("Wi-Fi: lost");
    }
    last = w;
  }
  if (paused) return;
  if (tryNow || (w != WL_CONNECTED && millis() - lastTry > RETRY_MS)) connect();
  else if (w == WL_CONNECTED && needLookup) lookup();
}

const char *current() {
  return WiFi.status() == WL_CONNECTED && currentIdx >= 0 ? nets[currentIdx].name.c_str() : "";
}

String currentSsid() { return WiFi.status() == WL_CONNECTED && currentIdx >= 0 ? nets[currentIdx].ssid : ""; }

String ssidOf(const char *name) {
  int k = find(name);
  return k >= 0 ? nets[k].ssid : "";
}

String lastError() { return lastErr; }

const char *preferred() { return pref.c_str(); }

String names() {
  String s;
  for (const auto &n : nets) {
    if (!n.ssid.length()) continue;
    if (s.length()) s += ", ";
    s += n.name;
  }
  return s;
}

bool use(const char *name) {
  if (strcasecmp(name, "auto") != 0 && find(name) < 0) return false;
  pref = name;
  pref.toLowerCase();
  prefs.putString("prefer", pref);
  Serial.printf("Wi-Fi: prefer %s\n", pref.c_str());
  tryNow = true;
  return true;
}

void save(const char *name, const String &ssid, const String &pass) {
  String n(name);
  n.toLowerCase();
  prefs.putString(key('s', n).c_str(), ssid);
  prefs.putString(key('p', n).c_str(), pass);
  String saved = prefs.getString("saved", "");
  if (("," + saved + ",").indexOf("," + n + ",") < 0) prefs.putString("saved", saved.length() ? saved + "," + n : n);

  int k = -1;
  for (size_t i = 0; i < nets.size(); i++)
    if (nets[i].name.equalsIgnoreCase(n)) k = i;
  if (k >= 0) nets[k] = {n, ssid, pass};
  else nets.push_back({n, ssid, pass});
  Serial.printf("Wi-Fi: saved %s (%s)\n", n.c_str(), ssid.c_str());
  lastErr = "";
  use(n.c_str());
}

void pause(bool p) {
  if (p == paused) return;
  paused = p;
  if (!p) tryNow = WiFi.status() != WL_CONNECTED;
}

bool takeBackendChange(String &host) {
  if (!backendChanged) return false;
  backendChanged = false;
  host = backendHost;
  return true;
}

void backendUnreachable() {
  if (WiFi.status() == WL_CONNECTED) needLookup = true;
}

}  // namespace net
