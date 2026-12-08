// Copy this file to include/secrets.h and fill in your values.
// include/secrets.h is in .gitignore.
#pragma once

// Known Wi-Fi networks: {name, SSID, password}. 2.4 GHz only.
// The name is what you use to switch: "switch to mobile", or "wifi mobile" on
// USB serial. An entry with an empty SSID is skipped.
// iPhone hotspot: turn on "Maximize Compatibility", so it uses 2.4 GHz.
#define WIFI_NETWORKS { \
  {"home",   "your-home-ssid", "your-home-password"}, \
  {"mobile", "your-hotspot-ssid", "your-hotspot-password"}, \
  {"office", "", ""}, \
}

// Password of the locket's own setup Wi-Fi ("Tia-Setup-XXXX"). 8+ characters.
#define SETUP_AP_PASS "tialocket"

// The laptop's mDNS name, without ".local". On the Mac:
// System Settings > General > Sharing > Local hostname. The locket finds the
// laptop by this name on any network. Set "" to use BACKEND_HOST only.
#define BACKEND_MDNS "your-mac-hostname"

// Fallback address if mDNS fails. Through a tunnel use the tunnel host,
// port 443 and BACKEND_USE_SSL 1 (and BACKEND_MDNS "").
#define BACKEND_HOST "192.168.1.10"
#define BACKEND_PORT 8000
#define BACKEND_USE_SSL 0

// Must match DEVICE_TOKEN in backend/.env. Use URL-safe characters only.
#define DEVICE_TOKEN "change-me"

// Tia without the laptop: 1 sends each turn to POST /aai/voice/chat on Titan
// staging, with the session of a staging account. 0 uses the laptop backend.
#define TIA_DIRECT 0
#define TIA_SESSION_TOKEN ""   // session token without the "1;" prefix
#define TIA_API_HOST "flockmail-backend.flock-staging.com"
