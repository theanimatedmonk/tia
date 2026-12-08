// Wi-Fi and backend discovery.
//
// The locket knows up to a few named networks (secrets.h, WIFI_NETWORKS), for
// example "home", "mobile" and "office". It connects to the preferred network
// if it can see it, else to the strongest known network. The preference is
// kept in flash, so it stays after a restart.
//
// The locket answers as LOCKET_MDNS.local (for example http://tia-locket.local).
//
// The laptop address changes from network to network, so the backend is found
// by its mDNS name (BACKEND_MDNS, "<name>.local"). BACKEND_HOST is the fallback.
#pragma once

#include <Arduino.h>

namespace net {

void begin();

// Call from loop(). Connects, retries, and looks up the backend.
void loop();

// Name of the connected network, or "" when not connected.
const char *current();

// SSID of the connected network, or "".
String currentSsid();

// SSID configured for a network name, or "".
String ssidOf(const char *name);

// Why the last connect failed, in plain words, or "".
String lastError();

// "auto", or the name of the preferred network.
const char *preferred();

// Comma-separated names of the configured networks.
String names();

// Prefer a network by name, or "auto" for the strongest. Reconnects now.
// Returns false if the name is not configured.
bool use(const char *name);

// Store a network in flash (it replaces a secrets.h network with the same
// name), prefer it, and connect now.
void save(const char *name, const String &ssid, const String &pass);

// Stop scans and connect attempts. The setup page uses this, because a scan
// moves the radio off the setup network's channel.
void pause(bool p);

// True one time after the backend address changes. Puts the address in host.
bool takeBackendChange(String &host);

// Tell net that the backend did not answer, so it looks up the address again.
void backendUnreachable();

}  // namespace net
