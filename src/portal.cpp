#include "portal.h"

#include <ArduinoJson.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>

#include "net.h"
#include "secrets.h"

#ifndef SETUP_AP_PASS
#define SETUP_AP_PASS "tialocket"  // WPA2 needs at least 8 characters
#endif

namespace {

constexpr uint32_t NO_WIFI_START_MS = 60000;  // start setup mode after this long with no Wi-Fi
constexpr uint32_t CONNECTED_STOP_MS = 60000; // stop setup mode this long after Wi-Fi connects
constexpr uint32_t SAVE_GRACE_MS = 180000;    // after a save, let net retry even with a phone on the AP

const char PAGE[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Tia locket setup</title>
<style>
:root{--bg:#fafaf9;--fg:#1c1917;--mu:#78716c;--li:#e7e5e4;--ca:#fff;--ok:#15803d;--bad:#b91c1c;--wk:#b45309}
@media(prefers-color-scheme:dark){:root{--bg:#1c1917;--fg:#f5f5f4;--mu:#a8a29e;--li:#44403c;--ca:#292524;--ok:#4ade80;--bad:#f87171;--wk:#fbbf24}}
*{box-sizing:border-box}body{margin:0;font:16px/1.5 system-ui,sans-serif;background:var(--bg);color:var(--fg)}
main{max-width:460px;margin:0 auto;padding:20px 16px 48px}h1{font-size:22px;margin:0 0 14px}
h2{font-size:12px;text-transform:uppercase;letter-spacing:.06em;color:var(--mu);margin:0 0 8px}
section{background:var(--ca);border:1px solid var(--li);border-radius:12px;padding:14px 16px;margin-bottom:14px}
label{display:block;font-size:14px;color:var(--mu);margin:10px 0 4px}
input{width:100%;font:inherit;padding:9px 10px;border:1px solid var(--li);border-radius:8px;background:var(--bg);color:var(--fg)}
button{width:100%;margin-top:16px;font:inherit;font-weight:600;padding:11px;border:0;border-radius:8px;background:var(--fg);color:var(--bg)}
.row{display:flex;justify-content:space-between;gap:10px;padding:3px 0}.row span:first-child{color:var(--mu)}
.ok{color:var(--ok)}.bad{color:var(--bad)}.wk{color:var(--wk)}.hint{font-size:13px;color:var(--mu);margin:6px 0 0}
#msg{margin-top:10px;font-size:14px}
</style></head><body><main>
<h1>Tia locket</h1>
<section><h2>Status</h2><div id="st">Loading…</div></section>
<section><h2>Setup</h2>
<form id="f">
<label for="ssid">Hotspot or Wi-Fi name</label>
<input id="ssid" name="ssid" list="nets" autocomplete="off" autocapitalize="none" required>
<datalist id="nets"></datalist>
<p class="hint">2.4 GHz only. iPhone: turn on "Maximize Compatibility".</p>
<label for="pass">Password</label>
<input id="pass" name="pass" type="password" placeholder="leave empty to keep the saved one">
<label for="host">API host</label>
<input id="host" name="host" autocapitalize="none" placeholder="api.example.com">
<label for="token">Session token (X-A1)</label>
<input id="token" name="token" type="password" autocomplete="off" placeholder="leave empty to keep the saved one">
<button>Save and connect</button>
<div id="msg"></div>
</form></section>
</main><script>
const $=i=>document.getElementById(i);
const esc=s=>String(s??"").replace(/[&<>"']/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c]));
const row=(k,v,c="")=>`<div class="row"><span>${k}</span><span class="${c}">${v}</span></div>`;
let filled=false;
async function status(){
  try{
    const s=await (await fetch("/status")).json();
    const w=s.wifi==="connected"?row("Wi-Fi",`connected to ${esc(s.ssid)}`,"ok")
      :row("Wi-Fi",s.wifi+(s.error?` (${esc(s.error)})`:""),s.wifi==="connecting"?"wk":"bad");
    $("st").innerHTML=w
      +(s.ip?row("IP",esc(s.ip)+(s.rssi?`, ${s.rssi} dBm`:"")):"")
      +row("Backend",s.backend?"connected":"not connected",s.backend?"ok":"bad")
      +row("API host",esc(s.host)||"not set",s.host?"":"bad")
      +row("Session token",s.token?"saved":"not set",s.token?"ok":"bad")
      +row("Firmware",esc(s.fw))
      +(s.setup?row("Setup Wi-Fi",esc(s.ap)):"");
    if(!filled){filled=true;$("ssid").value=s.saved_ssid||"";$("host").value=s.host||"";}
  }catch(e){$("st").innerHTML=row("Locket","not reachable","bad");}
}
async function scan(){
  try{const l=await (await fetch("/scan")).json();
    $("nets").innerHTML=l.map(n=>`<option value="${esc(n)}">`).join("");}catch(e){}
}
$("f").onsubmit=async e=>{
  e.preventDefault();
  $("msg").textContent="Saving…";
  const r=await fetch("/save",{method:"POST",body:new URLSearchParams(new FormData($("f")))});
  const j=await r.json();
  $("msg").className=r.ok?"ok":"bad";
  $("msg").textContent=r.ok?"Saved. The locket is connecting. If it uses this phone's hotspot, turn the hotspot on now. The LED stops blinking when it is connected.":j.error;
  $("pass").value="";$("token").value="";
};
status();scan();setInterval(status,1500);
</script></body></html>)HTML";

WebServer server(80);
DNSServer dns;
Preferences prefs;
bool (*backendOnlineFn)() = nullptr;
const char *fw = "";
bool isActive = false;
String apName;
uint32_t connectedSince = 0;
uint32_t lastSave = 0;
uint32_t noWifiSince = 0;
String scanCache = "[]";

String cleanHost(String h) {
  h.trim();
  if (h.startsWith("https://")) h = h.substring(8);
  if (h.startsWith("http://")) h = h.substring(7);
  int slash = h.indexOf('/');
  if (slash >= 0) h = h.substring(0, slash);
  return h;
}

void refreshScan() {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n && arr.size() < 20; i++) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;
    bool dup = false;
    for (JsonVariant v : arr) dup |= (s == v.as<const char *>());
    if (!dup) arr.add(s);
  }
  WiFi.scanDelete();
  scanCache = "";
  serializeJson(doc, scanCache);
}

void handleStatus() {
  JsonDocument doc;
  bool up = WiFi.status() == WL_CONNECTED;
  String err = net::lastError();
  doc["wifi"] = up ? "connected" : (net::names().isEmpty() ? "not configured" : (err.length() ? "failed" : "connecting"));
  doc["ssid"] = net::currentSsid();
  doc["error"] = err;
  if (up) {
    doc["ip"] = WiFi.localIP().toString();
    doc["rssi"] = WiFi.RSSI();
  }
  doc["backend"] = backendOnlineFn && backendOnlineFn();
  doc["host"] = portal::apiHost();
  doc["token"] = portal::sessionToken().length() > 0;  // never send the token back
  doc["saved_ssid"] = net::ssidOf("mobile");
  doc["fw"] = fw;
  doc["setup"] = isActive;
  doc["ap"] = apName;
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
}

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String host = cleanHost(server.arg("host"));
  String token = server.arg("token");
  ssid.trim();
  token.trim();
  if (!ssid.length() || ssid.length() > 32) {
    server.send(400, "application/json", "{\"error\":\"Enter the Wi-Fi name (at most 32 characters).\"}");
    return;
  }
  if (pass.length() && (pass.length() < 8 || pass.length() > 63)) {
    server.send(400, "application/json", "{\"error\":\"A Wi-Fi password has 8 to 63 characters.\"}");
    return;
  }
  // An empty password keeps the saved one, but only for the same network.
  if (!pass.length()) {
    if (ssid != net::ssidOf("mobile")) {
      server.send(400, "application/json", "{\"error\":\"Enter the password for this network.\"}");
      return;
    }
  }
  if (host.length()) prefs.putString("host", host);
  if (token.length()) prefs.putString("token", token);
  server.send(200, "application/json", "{\"ok\":true}");

  lastSave = millis();
  net::pause(false);
  if (pass.length()) net::save("mobile", ssid, pass);
  else net::use("mobile");
  Serial.printf("setup: saved Wi-Fi %s, host %s, token %s\n", ssid.c_str(), host.c_str(),
                token.length() ? "changed" : "kept");
}

// Captive page: phones open a check URL on a new Wi-Fi. Send every unknown
// request on the setup Wi-Fi to the setup page.
void handleNotFound() {
  if (isActive) {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "not found");
  }
}

}  // namespace

namespace portal {

void begin(bool (*backendOnline)(), const char *fwVersion) {
  backendOnlineFn = backendOnline;
  fw = fwVersion;
  prefs.begin("cloud", false);

  uint8_t mac[6];
  WiFi.macAddress(mac);
  char name[24];
  snprintf(name, sizeof(name), "Tia-Setup-%02X%02X", mac[4], mac[5]);
  apName = name;

  server.on("/", HTTP_GET, [] { server.send_P(200, "text/html", PAGE); });
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/scan", HTTP_GET, [] {
    if (server.hasArg("refresh")) refreshScan();
    server.send(200, "application/json", scanCache);
  });
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleNotFound);
  server.begin();

  if (net::names().isEmpty()) start();
}

void start() {
  if (isActive) return;
  refreshScan();  // before the AP starts, so the scan does not disturb it
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName.c_str(), SETUP_AP_PASS);
  dns.start(53, "*", WiFi.softAPIP());
  isActive = true;
  connectedSince = 0;
  Serial.printf("setup: Wi-Fi %s (password %s), page http://%s/\n", apName.c_str(), SETUP_AP_PASS,
                WiFi.softAPIP().toString().c_str());
}

void stop() {
  if (!isActive) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  isActive = false;
  net::pause(false);
  Serial.println("setup: stopped");
}

bool active() { return isActive; }

void loop() {
  server.handleClient();
  bool up = WiFi.status() == WL_CONNECTED;
  uint32_t now = millis();

  if (up) noWifiSince = now;
  else if (!isActive && now - noWifiSince > NO_WIFI_START_MS) start();

  if (!isActive) return;
  dns.processNextRequest();

  // A scan moves the radio to other channels and drops the phone from the
  // setup Wi-Fi. While someone is on the page, stop the scans until they save.
  bool someoneOnPage = WiFi.softAPgetStationNum() > 0;
  net::pause(!up && someoneOnPage && now - lastSave > SAVE_GRACE_MS);

  if (!up) {
    connectedSince = 0;
  } else if (!connectedSince) {
    connectedSince = now;
  } else if (now - connectedSince > CONNECTED_STOP_MS) {
    stop();
  }
}

String apiHost() { return prefs.getString("host", ""); }
String sessionToken() { return prefs.getString("token", ""); }

}  // namespace portal
