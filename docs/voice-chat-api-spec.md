# Spec: Voice chat API for the Tia locket (alchemy)

Status: proposal · Dec 7, 2026 · Repo: `alchemy` (service module)

## 1. Goal

Add one API that receives a short voice recording, converts it to text with
OpenAI speech-to-text, and starts a Tia chat turn with that text. The turn runs
in a **new conversation** every time, through the existing
`ChatHandler.processNewChatMsg`. Thus the voice turn gets the same tools (MCP),
credits, rate limits and storage as a typed message, and the Tia web client
shows it as a normal conversation.

The caller is the Tia locket: an ESP32-S3 with a push-to-talk button and a
microphone. It connects to the cloud through Wi-Fi or a phone hotspot. It has no
screen. The user sees the result in the Tia web client.

## 2. Scope

In scope:

1. A new endpoint `POST /aai/voice/chat`.
2. OpenAI speech-to-text for the recording.
3. A call to `ChatHandler.processNewChatMsg` with the transcript as the user
   message, in a new conversation, with default `ClientContext` values.
4. Tests.

Out of scope (do not change):

- `ChatHandler`, `ChatAgentRunner`, the tools, the prompts and the sync API.
- Text-to-speech. The locket has no speaker.
- Device registration and device status. See section 10.

## 3. End-to-end flow

```
Locket (ESP32)                    alchemy                                 OpenAI
--------------                    -------                                 ------
hold button, record WAV
release button
POST /aai/voice/chat  ─────────►  @AlchemyRequest: session auth,
  (session auth, audio)           plan limits, rate limit, validate
                                  VoiceChatHandler
                                    transcribe(audio) ──────────────────► audio transcriptions
                                    ◄──────────────────────────────────── transcript text
                                    reject if blank
                                    req.text(transcript)
                                    chatHandler.processNewChatMsg(req)
                                      (new conversation, turn submitted)
◄──────────────────────────────── 200 {conversationId, userMessageId,
                                        transcript}
LED: "working"
POST /aai/conversation/sync ───►  existing sync API (poll)
◄──────────────────────────────── turn state, then the answer
LED: "done" or "error"

Tia web client: the new conversation shows in the list, with the transcript as
the user message, the tool calls and the answer.
```

## 4. API contract

### Request

`POST /aai/voice/chat`

- Auth: the same session auth as `POST /aai/chat`. The endpoint uses
  `@AlchemyRequest`, so no new auth code is necessary.
- Content type: `application/json`, the same as the other `/aai` endpoints. The
  existing resolver reads JSON, so the audio goes in the body as base64. A
  30 s recording is 960 KB of WAV and approximately 1.3 MB of base64. If the
  server limits the request size, set the limit to at least 2 MB for this path.

```json
{
  "audio": "<base64 of the WAV file>",
  "audioFormat": "wav",
  "clientContext": {
    "locale": "en",
    "timezone": "Asia/Kolkata"
  }
}
```

| Field | Mandatory | Rule |
|---|---|---|
| `audio` | yes | Base64. Decoded size 1 byte to 2 MB. |
| `audioFormat` | no | `wav` only for now. Default `wav`. The locket sends 16 kHz, 16-bit, mono PCM in a WAV container. |
| `clientContext` | no | If absent, use the defaults in section 6. If present, fill each absent field with its default. |

Do not accept `conversationId`, `lastMsgId` or `text` from the caller. The
endpoint always starts a new conversation, and the text always comes from the
transcript. If the body contains these fields, ignore them (set them to null
before the turn starts).

### Response

`200 OK`:

```json
{
  "conversationId": 123,
  "userMessageId": 1,
  "transcript": "Draft a reply to Vishesh about the pixel fruit idea"
}
```

The response comes back after the turn is admitted, not after the answer. The
caller polls `/aai/conversation/sync` for the answer, the same as the web client.

### Errors

Use the existing `FlockException` and error-code style.

| Case | Result |
|---|---|
| No session, or a bad session | The existing auth error from the resolver. |
| `audio` missing, not base64, empty, or larger than 2 MB | Bad param error. Do not call OpenAI. |
| Unsupported `audioFormat` | Bad param error. |
| OpenAI fails or times out | New error code, for example `VoiceTranscriptionFailed`. No conversation is made. |
| Transcript is blank (silence or noise) | New error code, for example `VoiceNoSpeech`. No conversation is made. |
| Transcript longer than `MAX_CHAT_MESSAGE_LENGTH` | The existing `ChatReq` validation error. |
| Chat not accepting requests, no credits, rate limit | The existing errors from `processNewChatMsg` and `@LimitRate`. |

## 5. Implementation

Follow the existing layering: controller → handler → external service. Read
`service/CLAUDE.md`, `docs/CHAT_DESIGN.md` and `docs/MCP.md` before you start.

### 5.1 Request model: `VoiceChatReq extends ChatReq`

Put it in the interface module next to `ChatReq`
(`com.flock.alchemy.client.model.request.chat`).

Reason for `extends ChatReq`: the resolver fills the session fields on the
request (`aid`, `requesterEmail` from `onAuthSession`, plan details, and the
other fields from `addAccountDetails`). Some of them are `transient` and are set
only during resolution. If the voice request is a subclass, the handler can give
the same object to `processNewChatMsg`, and no session field is lost. Do not
build a new `ChatReq` by hand and copy fields: it is easy to miss one, and
`requesterEmail` is used as the mail sender.

Fields:

- `audio` (String, base64). Do **not** put `@Log` on it, so the request logger
  does not write the audio to the logs.
- `audioFormat` (String, default `wav`).
- `transient String transcript`, for the response.

Behavior:

- `enrichRequest()`: set `conversationId` and `lastMsgId` to null, and set the
  default `ClientContext` (section 6). The resolver calls `enrichRequest()`
  before auth and before `validate()`.
- `validate()`: `ChatReq.validate()` requires `text`, but `text` is empty
  until the transcript exists. Override `validate()`: call the
  `AbstractAiReq` / `AbstractAlchemyReq` validation, then check `audio`,
  `audioFormat` and `clientContext`. Do not check `text` here.
- `validateTranscript()`: a method that the handler calls after it sets `text`
  from the transcript. It does the `ChatReq` text checks: not blank, and not
  longer than `MAX_CHAT_MESSAGE_LENGTH`. Then it clears `audio`, so the
  audio is not kept on the request during the chat run.
- `alchemyFeature()`, `rateLimitId()`, `reqHashKey32Chars()`: keep the
  `ChatReq` behavior. The voice turn uses chat credits and the chat rate limit.

If the subclass does not work with the resolver or Gson, tell me before you
choose another design.

### 5.2 External service: `OpenAiTranscriptionService`

Put it in `service/external` (or next to `LlmCompletionService`, if that is the
convention for OpenAI calls).

- Use the existing `OpenAIClient` bean from `OpenAIChatClientConfig`. Do not
  add a new API key or client.
- Call `client.audio().transcriptions().create(...)` with:
  - model: a new property, default `gpt-4o-mini-transcribe`. Put it next to
    `OPENAI_DEFAULT_CHAT_MODEL` in `EnvProps`.
  - file: the decoded WAV bytes, file name `audio.wav`.
  - response format: text or JSON, whichever is simpler with the SDK.
  - language: do not set it. Users speak English, Hindi, and a mix of both
    (Hinglish). Automatic detection handles this better than a fixed language.
  - prompt (optional): a short hint, for example "Tia, email, draft, reply,
    calendar". It helps with product words.
- Timeout: 20 s.
- Trim the result. Return an empty string for silence.
- Log the duration, the audio size, the model and the transcript length. Do not
  log the transcript text or the audio: they are user content.

### 5.3 Handler: `VoiceChatHandler`

```java
public VoiceChatRes processVoiceChatMsg(VoiceChatReq req) {
  byte[] audio = decodeAndValidate(req);            // base64, size, format
  String transcript = transcriptionService.transcribe(audio, req.audioFormat());
  validateState(!transcript.isBlank(), VoiceNoSpeech);
  req.text(transcript).transcript(transcript);
  req.validateTranscript();
  ChatRes res = chatHandler.processNewChatMsg(req);  // new conversation
  return voiceChatRes(res, transcript);
}
```

Rules:

- Call OpenAI **before** `processNewChatMsg`. If the transcription fails, no
  conversation and no message are made.
- Do not change `ChatHandler`. The new conversation and its name come from the
  existing code (`conversationName(req.text())`).
- The transcription runs on the HTTP thread. With a 30 s audio cap, this is
  acceptable (approximately 1–3 s). Do not move it to the chat executor.

### 5.4 Controller

Add the endpoint to `ChatController`, or to a new `VoiceChatController
extends BaseController`:

```java
@LimitRate(limit = 1000, time = DAYS)
@PostMapping("/voice/chat")
public VoiceChatRes voiceChat(@AlchemyRequest VoiceChatReq request) {
  return voiceChatHandler.processVoiceChatMsg(request);
}
```

If `@LimitRate` uses a key per endpoint, voice turns and typed turns have
separate limits. That is acceptable for now.

### 5.5 Response model: `VoiceChatRes`

In the interface module, next to `ChatRes`: `conversationId`, `userMessageId`,
`transcript`.

## 6. Default `ClientContext`

The locket has no screen, so it has nothing open. Use these defaults for each
field that the request does not give:

| Field | Default | Reason |
|---|---|---|
| `appContext` | `null` | Nothing is open. |
| `locale` | `"en"` | The reply language. The user speaks English and Hinglish. |
| `timezone` | `"Asia/Kolkata"` | Must be a valid `ZoneId`. The locket does not know the user's zone. |
| `titanProduct` | `TITAN` | The class default. |
| `clientType` | `WEB_MAIL` | The class default. If the enum gets a device or voice type later, use it, so analytics can separate voice turns. |
| `accountDisplayName` | `null` | Not known on the device. |

Keep the defaults in one place (a constant or a factory method in
`ObjectFactory`), not in the controller.

## 7. Security

- Auth is the normal session auth. The locket stores a session token for a
  **staging** account only, for this prototype.
- Never log the audio or the transcript. Use `@Log` only on safe fields.
- Do not store the audio. Keep it in memory only for the OpenAI call.
- The transcript becomes the user message. It is untrusted input, the same as
  typed text, so the existing tool rules and confirmations apply without change.
- A voice turn can start tools that send mail. Do not add a shortcut that skips
  a confirmation that a typed turn has.

## 8. Tests

Unit tests, with OpenAI mocked:

1. Valid WAV: OpenAI is called one time, and `processNewChatMsg` gets
   `text == transcript`, `conversationId == null` and `lastMsgId == null`.
2. The caller sends `conversationId`, `lastMsgId` or `text`: they are ignored,
   and a new conversation starts.
3. No `clientContext`: the defaults in section 6 are used. Partial
   `clientContext`: only the absent fields get defaults.
4. Blank transcript: `VoiceNoSpeech`. `processNewChatMsg` is not called.
5. OpenAI error or timeout: `VoiceTranscriptionFailed`. `processNewChatMsg` is
   not called.
6. Bad base64, empty audio, audio larger than 2 MB, unknown format: bad param.
   OpenAI is not called.
7. Transcript longer than `MAX_CHAT_MESSAGE_LENGTH`: the `ChatReq` error.
8. The audio field is not in the request log.
9. Session fields (`aid`, `requesterEmail`) on the request that
   `processNewChatMsg` gets are the same as the ones from the resolver.

Manual test on staging:

```bash
B64=$(base64 -i sample.wav)
curl -X POST "$STAGING/aai/voice/chat" \
  -H "Content-Type: application/json" <session auth header or cookie> \
  -d "{\"audio\":\"$B64\"}"
```

Then open the Tia web client with the same account. A new conversation shows,
with the transcript as the first message and the answer from Tia.

## 9. Acceptance criteria

- [ ] `POST /aai/voice/chat` with a valid session and a WAV returns
      `conversationId`, `userMessageId` and `transcript`.
- [ ] Each call makes a new conversation, also with the same audio two times.
- [ ] The turn uses the same tools, credits and rate limit as `/aai/chat`.
- [ ] The Tia web client shows the conversation and the answer, with no web
      client change.
- [ ] A blank or failed transcription makes no conversation.
- [ ] No audio or transcript text is in the logs.
- [ ] All tests in section 8 pass.

## 10. Open questions for the backend owner

1. **Session token on a device:** which header or cookie carries the session for
   `/aai` requests? How long does a staging session live? The locket must store
   it. A long-lived device token is a later task.
2. **Web client refresh:** the conversation is made on the server, not in the
   open web client. Does the web client show a new conversation without a page
   reload? If not, a small web client change is necessary (for example, poll the
   conversation list).
3. **Speech-to-text cost:** should the transcription use chat credits, or is it
   free for now?
4. **Request size:** is there a body size limit at the gateway or in Jetty that
   blocks 1.3 MB JSON bodies?
5. **Gateway path:** does Envoy route `/aai/voice/chat` with no change, or must
   the route be added?
6. **Device status (later):** to show "locket connected" in the web client, the
   backend needs a device record and a heartbeat. This is not in this spec.
