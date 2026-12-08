// Setup page.
//
// The locket runs a small web server on port 80. In setup mode it also starts
// its own Wi-Fi ("Tia-Setup-XXXX") with a captive page, so a phone or laptop can
// enter the hotspot name and password, the API host and the session token.
//
// Setup mode starts when:
//   - no Wi-Fi network is configured, or
//   - the locket has no Wi-Fi for 60 s, or
//   - you tap BOOT three times in 2 s, or
//   - you type "setup" on USB serial.
// It stops 60 s after the locket connects to Wi-Fi.
//
// Outside setup mode the same page shows the status at http://tia-locket.local
// (or the locket IP) on the locket's network.
#pragma once

#include <Arduino.h>

namespace portal {

// backendOnline reports whether the backend connection is up, for the status.
void begin(bool (*backendOnline)(), const char *fwVersion);
void loop();

void start();
void stop();
bool active();

// Saved by the setup page. Empty when not set.
String apiHost();
String sessionToken();

}  // namespace portal
