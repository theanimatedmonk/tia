// Direct Tia calls, with no laptop bridge (TIA_DIRECT in secrets.h).
//
// After a turn, the locket sends the recording to POST /aai/voice/chat on Titan
// staging. The server converts it to text and starts a Tia turn in a new
// conversation. The locket then polls /aai/conversation/sync until Tia answers.
// The conversation shows in the Tia panel of the web client.
//
// The work runs in its own task, so loop() and the LED keep running during the
// slow HTTPS calls.
#pragma once

#include <Arduino.h>

namespace tia {

enum class Result { Running, Done, Error };

// Start a turn with `bytes` of 16 kHz, 16-bit, mono PCM. The buffer must not
// change until result() is no longer Running. Returns false if a turn is still
// running or memory is short.
bool start(const uint8_t *pcm, size_t bytes, uint32_t turn);

// State of the last turn. On Error, msg says why.
Result result(String &msg);

}  // namespace tia
