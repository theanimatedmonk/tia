// Copy this file to include/secrets.h and fill in your values.
// include/secrets.h is in .gitignore.
#pragma once

#define WIFI_SSID "your-2.4GHz-ssid"
#define WIFI_PASS "your-wifi-password"

// Backend address. For local testing use the laptop's LAN IP and port 8000
// with BACKEND_USE_SSL 0. Through a tunnel use the tunnel host, port 443
// and BACKEND_USE_SSL 1.
#define BACKEND_HOST "192.168.1.10"
#define BACKEND_PORT 8000
#define BACKEND_USE_SSL 0

// Must match DEVICE_TOKEN in backend/.env. Use URL-safe characters only.
#define DEVICE_TOKEN "change-me"
