// ESP32-S3 push-to-talk voice assistant using OpenRouter's openai/gpt-audio-mini.
//
// Hold the BOOT button and speak, then let go. The board sends your voice (plus the
// last few exchanges, so it remembers the conversation) to OpenRouter, and streams the
// spoken reply back to the speaker while it is still arriving.
//
// The model can also call tools that run on this board (see tools.ino): volume, voice,
// timers, weather, web search, device status, credit usage and forgetting the conversation.
// When it calls one, the board runs it, sends the result back, and the model speaks
// the answer.
//
//   INMP441 mic --I2S--> ESP32-S3 --HTTPS--> OpenRouter (gpt-audio-mini)
//   speaker <-- MAX98357A <--I2S-- ESP32-S3 <--streamed PCM16 audio / tool calls--
//
// Board:   ESP32-S3 DevKitC-1 N16R8 (16 MB flash, 8 MB octal PSRAM)
// Core:    Arduino-ESP32 3.x (tested with 3.3.7). Library: ArduinoJson 7.
// Settings in Arduino IDE (Tools menu):
//   Board: "ESP32S3 Dev Module", PSRAM: "OPI PSRAM", Flash Size: "16MB",
//   USB CDC On Boot: "Disabled" when plugged into the UART port (as on the bench),
//   "Enabled" when plugged into the native USB port.
//
// Before flashing, copy secrets.example.h to secrets.h and fill it in.
//
// RGB LED on the board shows what it is doing:
//   off = ready, blue = listening, yellow = thinking or running a tool,
//   green = speaking, red = error, purple blinking = joining Wi-Fi

#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <HTTPClient.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <freertos/stream_buffer.h>
#include <mbedtls/base64.h>
#include <time.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <ESP_SR.h>  // not called directly: including it makes the build flash the "Hi ESP" model
#include "secrets.h"
#include "types.h"
#include "ui.h"
#include "ear.h"

SET_LOOP_TASK_STACK_SIZE(16 * 1024);  // TLS + JSON in tools need more than the default 8 KB

// ---------------------------------------------------------------- pins ----
#define PIN_BUTTON    0   // BOOT button, active low (push-to-talk)
#define PIN_MIC_SCK   4   // INMP441 SCK
#define PIN_MIC_WS    5   // INMP441 WS
#define PIN_MIC_SD    6   // INMP441 SD (data out of the mic)
#define PIN_AMP_DIN   7   // MAX98357A DIN
#define PIN_AMP_BCLK  15  // MAX98357A BCLK
#define PIN_AMP_LRC   16  // MAX98357A LRC
#define PIN_AMP_SD    17  // MAX98357A SD: low = amp off (no hiss when idle)

// ------------------------------------------------------------ settings ----
static const char *MODEL        = "openai/gpt-audio-mini";
// web_search: Gemini on the Google API with Google Search grounding (needs GEMINI_API_KEY in
// secrets.h). If Google refuses (quota, outage) and the fallback is on, the same model is
// asked through OpenRouter with its web search tool instead.
static const char *SEARCH_MODEL            = "gemini-flash-lite-latest";       // Google alias, now gemini-3.5-flash-lite
static const char *SEARCH_FALLBACK_MODEL   = "google/gemini-3.5-flash-lite";   // OpenRouter has no "latest" alias for it
static const bool  SEARCH_FALLBACK_OPENROUTER = true;
static const char *TIMEZONE     = "Africa/Casablanca";             // IANA name, for the clock
static const char *DEFAULT_VOICE = "alloy";
static const int   DEFAULT_VOLUME_PERCENT = 70;  // 10-100; 100 % = 2x the level OpenRouter sends

static const uint32_t MIC_RATE      = 16000;  // Hz, recording sample rate
static const uint32_t MAX_RECORD_S  = 15;     // longest question, seconds
static const uint32_t CAPTURE_S     = 30;     // recording buffer: waiting time + question
static const uint32_t END_SILENCE_MS = 800;   // this much silence ends your question
static const uint32_t PREROLL_MS    = 250;    // audio kept from just before speech was detected
static const uint32_t WAKE_WAIT_MS  = 5000;   // after "Hi ESP" (or BOOT): time to start talking
static const uint32_t FOLLOWUP_MS   = 8000;   // after a reply: time to continue without "Hi ESP"
static const uint32_t FOLLOWUP_QUESTION_MS = 12000;  // ...when the reply ended with a question
static const uint32_t ECHO_GUARD_MS = 300;    // wait after the speaker stops before listening again
static const uint32_t WAKE_IGNORE_MS = 450;   // after "Hi ESP": the chime and the end of the wake word don't count
static const uint32_t MEMORY_AFTER_SLEEP_MS = 5UL * 60 * 1000;  // forget the conversation after this
static const float    MIC_GAIN      = 16.0f;  // the INMP441 is quiet; raise if replies say they can't hear you
static const uint32_t SPK_RATE      = 24000;  // Hz, gpt-audio pcm16 output is 24 kHz mono
static const uint32_t PREBUFFER_MS  = 250;    // audio to collect before playback starts
static const uint8_t  LED_LEVEL     = 24;     // RGB LED brightness 0-255

static const int      MAX_HISTORY_TURNS   = 6;   // question/answer pairs the assistant remembers
static const uint32_t MAX_HISTORY_AUDIO_S = 60;  // total seconds of your past questions it re-sends
static const int      MAX_TOOL_ROUNDS     = 4;   // tool call -> result -> reply cycles per question
static const int      MAX_CALLS_PER_ROUND = MAX_CALLS;

static const char *HOST = "openrouter.ai";
static const char *PATH = "/api/v1/chat/completions";

// ------------------------------------------------------------- globals ----
I2SClass micI2S;
I2SClass ampI2S;
NetworkClientSecure tls;
Preferences prefs;

// The ESP32 core ships Mozilla's root certificate list; use it to verify servers.
extern const uint8_t x509_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t x509_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");

static const size_t WAV_HEADER = 44;
static const size_t REC_BYTES  = MIC_RATE * 2 * CAPTURE_S;
static uint8_t *wavBuf = nullptr;  // header + recording, in PSRAM

static const size_t SSE_LINE_MAX = 96 * 1024;  // longest SSE line we accept
static char *lineBuf = nullptr;
static uint8_t *pcmBuf = nullptr;              // decoded audio from one SSE line

static const size_t PLAY_BUF_BYTES = 512 * 1024;  // ~10 s of 24 kHz audio
static StreamBufferHandle_t playBuf;
static StaticStreamBuffer_t playBufStruct;

static volatile bool streamEnded   = true;   // network side finished pushing audio
static volatile bool playbackIdle  = true;   // speaker side finished playing
static volatile bool cancelPlay    = false;  // user pressed the button mid-reply
static volatile float volumeGain   = 1.4f;   // set from volumePercent

static TaskHandle_t connectTaskHandle = nullptr;
static volatile int connectResult = 0;  // 0 = pending, 1 = connected, -1 = failed
static bool connectPending = false;     // a background connect was started for this turn
static bool tlsReusable = false;        // last response ended cleanly on a keep-alive connection

// Settings the tools change (saved in flash).
int volumePercent = DEFAULT_VOLUME_PERCENT;
String voiceName = DEFAULT_VOICE;

// Clock
bool clockReady = false;
static uint32_t lastClockSync = 0;

// ----------------------------------------------------- conversation state --
struct Turn {
  uint8_t *wav = nullptr;  // your question (WAV, PSRAM)
  size_t wavLen = 0;
  String reply;            // the spoken answer's transcript, still JSON-escaped
};
static Turn history[MAX_HISTORY_TURNS];
int historyCount = 0;


struct ToolExchange {
  String text;  // anything the model said in that round (JSON-escaped)
  ToolCall calls[MAX_CALLS_PER_ROUND];
  String results[MAX_CALLS_PER_ROUND];
  int n = 0;
};

// What the current request contains.
static const uint8_t *curWav = nullptr;
static size_t curWavLen = 0;
static String curText;            // used instead of audio for timer announcements
static bool curTools = true;
static ToolExchange exch[MAX_TOOL_ROUNDS];
static int nExch = 0;
static String systemJson;         // escaped system prompt for this round
bool forgetRequested = false;     // set by the forget_conversation tool
bool endConversationRequested = false;  // set by the end_conversation tool
static bool lastReplyAsked = false;     // the last reply ended with a question
String lastFailure;               // why the last question failed, for the screen
static bool booted = false;

// Implemented in tools.ino
extern const char TOOLS_JSON[];
String runTool(const String &name, const String &args);
String buildSystemPrompt();
void checkTimers();
void syncClock();
void clearHistory();
String jsonEscape(const String &s);
void toolLabel(const String &name, const String &args, String &title, String &detail, bool &isSearch);
void syncNextTimer();

// ----------------------------------------------------------------- LED ----
static void led(uint8_t r, uint8_t g, uint8_t b) {
#ifdef RGB_BUILTIN
  rgbLedWrite(RGB_BUILTIN, r, g, b);
#endif
}
static void ledOff()       { led(0, 0, 0); }
static void ledListening() { led(0, 0, LED_LEVEL); }
void ledThinking()         { led(LED_LEVEL, LED_LEVEL / 2, 0); }
static void ledSpeaking()  { led(0, LED_LEVEL, 0); }
static void ledError()     { led(LED_LEVEL, 0, 0); }

static bool buttonDown() { return digitalRead(PIN_BUTTON) == LOW; }

// ---------------------------------------------------------------- WiFi ----
static void ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.printf("Connecting to Wi-Fi \"%s\"", WIFI_SSID);
  uiBoot("WIFI", "CONNECTING");
  uiMode(UI_BOOT);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // lower latency
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    led((millis() / 250) % 2 ? LED_LEVEL : 0, 0, (millis() / 250) % 2 ? LED_LEVEL : 0);
    delay(250);
    Serial.print('.');
    if (millis() - start > 20000) {
      Serial.println(" retrying");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      start = millis();
    }
  }
  ledOff();
  Serial.printf(" connected, IP %s\n", WiFi.localIP().toString().c_str());
  uiBoot("WIFI", "CONNECTED");
  if (booted) uiMode(UI_IDLE);
}

// Connects to OpenRouter with certificate checking. stop() wipes the client's TLS
// state, including the certificate bundle, so the bundle is attached on every connect.
static bool openTls() {
  tls.stop();
  tls.setCACertBundle(x509_crt_bundle_start, x509_crt_bundle_end - x509_crt_bundle_start);
  return tls.connect(HOST, 443, 10000);
}

// Opens the TLS connection in the background while you are still talking,
// so the handshake doesn't add to the reply delay.
static void connectTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    bool ok = WiFi.status() == WL_CONNECTED && openTls();
    connectResult = ok ? 1 : -1;
  }
}

static void printConnectError(const char *what) {
  char err[128] = "";
  int code = tls.lastError(err, sizeof(err));
  Serial.printf("%s: TLS error %d (%s). Wi-Fi status %d, signal %d dBm, free heap %u\n",
                what, code, err[0] ? err : "no detail", (int)WiFi.status(), (int)WiFi.RSSI(),
                (unsigned)ESP.getFreeHeap());
}

// ------------------------------------------------------------ playback ----
static void ampEnable(bool on) { digitalWrite(PIN_AMP_SD, on ? HIGH : LOW); }

static void writeSilence(uint32_t ms) {
  static int16_t zeros[256] = {0};
  size_t bytes = SPK_RATE * ms / 1000 * 4;  // stereo 16-bit
  while (bytes) {
    size_t n = bytes < sizeof(zeros) ? bytes : sizeof(zeros);
    ampI2S.write((uint8_t *)zeros, n);
    bytes -= n;
  }
}

// Applies the volume. Anything above 70 % of full scale is bent smoothly toward 100 %
// instead of being chopped off, so high volume gets louder without crackling.
static inline int16_t louder(int16_t in, float vol) {
  float y = in * vol;
  float a = fabsf(y);
  if (a > 0.7f) {
    a = 0.7f + 0.3f * tanhf((a - 0.7f) / 0.3f);
    y = y < 0 ? -a : a;
  }
  return (int16_t)(y * 32767.0f);
}

// Runs forever: pulls PCM16 mono from playBuf and feeds the amp as stereo.
static void playbackTask(void *) {
  static int16_t mono[512];
  static int16_t stereo[1024];
  const size_t prebufferBytes = SPK_RATE * 2 * PREBUFFER_MS / 1000;
  bool playing = false;

  for (;;) {
    if (!playing) {
      size_t avail = xStreamBufferBytesAvailable(playBuf);
      bool start = avail >= prebufferBytes || (streamEnded && avail > 0);
      if (!start) {
        if (streamEnded && avail == 0) playbackIdle = true;
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      playing = true;
      playbackIdle = false;
      uiSpeaking = true;
      ampEnable(true);
      ledSpeaking();
    }

    size_t n = xStreamBufferReceive(playBuf, mono, sizeof(mono), pdMS_TO_TICKS(20));
    if (n == 0 || cancelPlay) {  // nothing to play, or the audio is being thrown away
      if (streamEnded && xStreamBufferBytesAvailable(playBuf) == 0) {
        writeSilence(120);  // let the DMA drain the tail of the reply
        ampEnable(false);
        ledOff();
        playing = false;
        uiSpeaking = false;
        playbackIdle = true;
      } else if (!cancelPlay) {
        writeSilence(10);   // network is late (or a tool is running): play a short gap
      }
      continue;
    }

    const float vol = volumeGain / 32768.0f;
    size_t samples = n / 2;
    for (size_t i = 0; i < samples; i++) {
      int16_t s = louder(mono[i], vol);
      stereo[2 * i] = s;
      stereo[2 * i + 1] = s;
    }
    ampI2S.write((uint8_t *)stereo, samples * 4);
    uiPlayedBytes += samples * 2;
  }
}

void pushAudio(const uint8_t *data, size_t len) {
  static bool haveOdd = false;
  static uint8_t oddByte = 0;
  if (data == nullptr) { haveOdd = false; return; }  // reset between replies

  // Keep samples whole: a base64 chunk could in theory end mid-sample.
  if (haveOdd && len > 0) {
    uint8_t pair[2] = {oddByte, data[0]};
    while (xStreamBufferSend(playBuf, pair, 2, pdMS_TO_TICKS(100)) == 0 && !cancelPlay) {}
    data++; len--; haveOdd = false;
  }
  if (len & 1) { oddByte = data[len - 1]; haveOdd = true; len--; }
  uiReceivedBytes += len;

  size_t sent = 0;
  while (sent < len && !cancelPlay) {
    sent += xStreamBufferSend(playBuf, data + sent, len - sent, pdMS_TO_TICKS(100));
  }
}

static void startPlaybackSession() {
  cancelPlay = false;
  uiPlayedBytes = 0;
  uiReceivedBytes = 0;
  pushAudio(nullptr, 0);
  streamEnded = false;
  playbackIdle = false;  // the playback task sets it back once everything has played
}

static void endPlaybackSession() { streamEnded = true; }

// Two-tone chime, played through the normal playback path (so it follows the volume).
void playChime() {
  startPlaybackSession();
  static int16_t buf[480];
  const float notes[] = {880, 1320, 880, 1320};
  const uint32_t noteSamples = SPK_RATE * 150 / 1000;
  const uint32_t fade = SPK_RATE / 200;
  for (float f : notes) {
    float phase = 0, step = 2 * PI * f / SPK_RATE;
    for (uint32_t done = 0; done < noteSamples;) {
      int n = 0;
      for (; n < 480 && done < noteSamples; n++, done++) {
        float env = 1.0f;
        if (done < fade) env = done / (float)fade;
        if (noteSamples - done < fade) env = (noteSamples - done) / (float)fade;
        buf[n] = (int16_t)(sinf(phase) * 9000 * env);
        phase += step;
      }
      pushAudio((uint8_t *)buf, n * 2);
    }
    memset(buf, 0, sizeof(buf));
    pushAudio((uint8_t *)buf, SPK_RATE * 60 / 1000 * 2);  // 60 ms gap
  }
  endPlaybackSession();
  while (!playbackIdle) delay(10);
}

// ----------------------------------------------------------- recording ----
static void writeWavHeader(uint8_t *h, uint32_t dataBytes) {
  auto u32 = [&](int o, uint32_t v) { h[o] = v; h[o + 1] = v >> 8; h[o + 2] = v >> 16; h[o + 3] = v >> 24; };
  auto u16 = [&](int o, uint16_t v) { h[o] = v; h[o + 1] = v >> 8; };
  memcpy(h, "RIFF", 4);      u32(4, 36 + dataBytes);
  memcpy(h + 8, "WAVEfmt ", 8);
  u32(16, 16);  u16(20, 1);  u16(22, 1);               // PCM, mono
  u32(24, MIC_RATE);         u32(28, MIC_RATE * 2);    // byte rate
  u16(32, 2);   u16(34, 16);                           // block align, bits
  memcpy(h + 36, "data", 4); u32(40, dataBytes);
}

// Captures one question into wavBuf. Waits up to waitMs for someone to start talking,
// then records until END_SILENCE_MS of silence (or MAX_RECORD_S of speech).
// Returns the PCM bytes of the question, trimmed to the speech, or 0 if nobody spoke
// (or BOOT was pressed while waiting, which ends the conversation).
static size_t captureQuestion(uint32_t waitMs, uint32_t ignoreMs) {
  int16_t *pcm = (int16_t *)(wavBuf + WAV_HEADER);
  const size_t cap = CAPTURE_S * MIC_RATE;
  const uint32_t t0 = millis();
  bool kicked = false;
  earRecStart(ignoreMs);
  const char *endReason = "nobody spoke";
  uiListenWaiting(true, t0 + waitMs, waitMs);
  for (;;) {
    delay(20);
    int32_t ss = earSpeechStart();
    size_t n = earRecSamples();
    if (ss < 0) {
      if (millis() - t0 > waitMs) break;          // nobody spoke
      if (buttonDown()) {                         // BOOT while waiting: done talking
        while (buttonDown()) delay(10);
        endReason = "BOOT pressed";
        break;
      }
      continue;
    }
    if (!kicked) {  // someone is talking: open the TLS connection in parallel
      kicked = true;
      uiListenWaiting(false, 0, 0);
      ledListening();
      connectResult = 0;
      connectPending = true;
      xTaskNotifyGive(connectTaskHandle);
    }
    size_t spoken = n > (size_t)ss ? n - ss : 0;
    uiListen(spoken / (float)MIC_RATE);
    if (earSilenceMs() >= END_SILENCE_MS) { endReason = "silence"; break; }
    if (spoken >= MAX_RECORD_S * MIC_RATE || n >= cap) { endReason = "length limit"; break; }
  }
  earRecStop();
  int32_t ss = earSpeechStart();
  Serial.printf("[ear] ended: %s, speech from %.2f s, noise floor %.0f dBFS\n", endReason,
                ss < 0 ? -1.0f : ss / (float)MIC_RATE, earNoiseFloorDb());
  if (ss < 0) return 0;

  // Keep a little audio before the speech started, drop most of the trailing silence.
  size_t n = earRecSamples();
  size_t start = (size_t)ss > PREROLL_MS * MIC_RATE / 1000 ? ss - PREROLL_MS * MIC_RATE / 1000 : 0;
  size_t tail = min(n, (size_t)(earSilenceMs() > 250 ? (earSilenceMs() - 250) * MIC_RATE / 1000 : 0));
  size_t end = n - tail;
  if (end <= start) end = n;
  size_t count = end - start;
  memmove(pcm, pcm + start, count * 2);

  // Gentle auto-gain: bring quiet recordings up (at most 4x).
  int32_t peak = 0;
  for (size_t i = 0; i < count; i++) peak = max(peak, (int32_t)abs(pcm[i]));
  if (peak > 0 && peak < 16000) {
    float g = min(4.0f, 16000.0f / peak);
    for (size_t i = 0; i < count; i++) pcm[i] = (int16_t)(pcm[i] * g);
  }
  Serial.printf("\nYou: (%.1f s of audio, peak %d)\n", count / (float)MIC_RATE, (int)peak);
  return count * 2;
}

// Short tone sequence through the normal playback path (follows the volume).
static void playTones(const float *freqs, int count, uint32_t ms, int amp, bool wait) {
  startPlaybackSession();
  static int16_t buf[480];
  const uint32_t len = SPK_RATE * ms / 1000, fade = SPK_RATE / 250;
  for (int k = 0; k < count; k++) {
    float phase = 0, step = 2 * PI * freqs[k] / SPK_RATE;
    for (uint32_t done = 0; done < len;) {
      int n = 0;
      for (; n < 480 && done < len; n++, done++) {
        float env = 1.0f;
        if (done < fade) env = done / (float)fade;
        if (len - done < fade) env = (len - done) / (float)fade;
        buf[n] = (int16_t)(sinf(phase) * amp * env);
        phase += step;
      }
      pushAudio((uint8_t *)buf, n * 2);
    }
  }
  endPlaybackSession();
  if (wait) while (!playbackIdle) delay(5);
}
static void wakeChime()  { static const float f[] = {988, 1319}; playTones(f, 2, 70, 7000, false); }
static void sleepChime() { static const float f[] = {1047, 784}; playTones(f, 2, 90, 4500, true); }

// -------------------------------------------------------------- history ----
void clearHistory() {
  for (int i = 0; i < historyCount; i++) {
    free(history[i].wav);
    history[i].wav = nullptr;
    history[i].reply = "";
  }
  historyCount = 0;
}

static void dropOldestTurn() {
  free(history[0].wav);
  for (int i = 1; i < historyCount; i++) history[i - 1] = history[i];
  historyCount--;
  history[historyCount].wav = nullptr;
  history[historyCount].reply = "";
}

static void saveTurn(const uint8_t *wav, size_t wavLen, const String &reply) {
  uint8_t *copy = (uint8_t *)ps_malloc(wavLen);
  if (!copy) return;
  memcpy(copy, wav, wavLen);
  if (historyCount == MAX_HISTORY_TURNS) dropOldestTurn();
  history[historyCount].wav = copy;
  history[historyCount].wavLen = wavLen;
  history[historyCount].reply = reply;
  historyCount++;
  // Keep the audio that gets re-sent with every question under the limit.
  size_t total = 0;
  for (int i = 0; i < historyCount; i++) total += history[i].wavLen;
  while (historyCount > 1 && total > MAX_HISTORY_AUDIO_S * MIC_RATE * 2) {
    total -= history[0].wavLen;
    dropOldestTurn();
  }
}

// ------------------------------------------------------------- request ----

static void writeAudioMessage(BodyWriter &w, const uint8_t *wav, size_t len) {
  w.str(",{\"role\":\"user\",\"content\":[{\"type\":\"input_audio\",\"input_audio\":{\"format\":\"wav\",\"data\":\"");
  w.b64(wav, len);
  w.str("\"}}]}");
}

static void writeRequestBody(BodyWriter &w) {
  w.str("{\"model\":\""); w.str(MODEL);
  w.str("\",\"stream\":true,\"modalities\":[\"text\",\"audio\"],\"audio\":{\"voice\":\"");
  w.str(voiceName);
  w.str("\",\"format\":\"pcm16\"},");
  if (curTools) { w.str("\"tools\":"); w.str(TOOLS_JSON); w.str(","); }
  w.str("\"messages\":[{\"role\":\"system\",\"content\":"); w.str(systemJson); w.str("}");

  if (curWav) {  // a spoken question: include the conversation so far
    for (int i = 0; i < historyCount; i++) {
      writeAudioMessage(w, history[i].wav, history[i].wavLen);
      w.str(",{\"role\":\"assistant\",\"content\":\""); w.str(history[i].reply); w.str("\"}");
    }
    writeAudioMessage(w, curWav, curWavLen);
  } else {
    w.str(",{\"role\":\"user\",\"content\":"); w.str(jsonEscape(curText)); w.str("}");
  }

  for (int r = 0; r < nExch; r++) {
    ToolExchange &ex = exch[r];
    w.str(",{\"role\":\"assistant\",\"content\":");
    if (ex.text.length()) { w.str("\""); w.str(ex.text); w.str("\""); } else w.str("null");
    w.str(",\"tool_calls\":[");
    for (int i = 0; i < ex.n; i++) {
      if (i) w.str(",");
      w.str("{\"id\":"); w.str(jsonEscape(ex.calls[i].id));
      w.str(",\"type\":\"function\",\"function\":{\"name\":"); w.str(jsonEscape(ex.calls[i].name));
      w.str(",\"arguments\":"); w.str(jsonEscape(ex.calls[i].args.length() ? ex.calls[i].args : String("{}")));
      w.str("}}");
    }
    w.str("]}");
    for (int i = 0; i < ex.n; i++) {
      w.str(",{\"role\":\"tool\",\"tool_call_id\":"); w.str(jsonEscape(ex.calls[i].id));
      w.str(",\"content\":"); w.str(jsonEscape(ex.results[i])); w.str("}");
    }
  }
  w.str("]}");
}

// ------------------------------------------------------------ response ----
// Reads one line (without CR/LF). Returns false on timeout or disconnect.
static bool readRawLine(char *buf, size_t max, uint32_t timeoutMs) {
  size_t n = 0;
  uint32_t last = millis();
  for (;;) {
    int c = tls.read();
    if (c < 0) {
      if (!tls.connected() && !tls.available()) return false;
      if (millis() - last > timeoutMs) return false;
      delay(1);
      continue;
    }
    last = millis();
    if (c == '\n') break;
    if (c != '\r' && n < max - 1) buf[n++] = (char)c;
  }
  buf[n] = 0;
  return true;
}

// Body reader that understands HTTP chunked transfer encoding.
struct BodyReader {
  bool chunked = false;
  long left = 0;        // bytes left in the current chunk
  bool eof = false;
  bool cleanEnd = false;  // saw the final zero-length chunk

  int read(uint8_t *buf, size_t len, uint32_t timeoutMs) {
    if (eof) return -1;
    if (chunked && left == 0) {
      char line[24];
      if (!readRawLine(line, sizeof(line), timeoutMs)) { eof = true; return -1; }
      if (line[0] == 0 && !readRawLine(line, sizeof(line), timeoutMs)) { eof = true; return -1; }
      left = strtol(line, nullptr, 16);
      if (left == 0) {
        readRawLine(line, sizeof(line), 1000);  // trailing CRLF after the last chunk
        eof = true;
        cleanEnd = true;
        return -1;
      }
    }
    if (chunked && (long)len > left) len = left;
    uint32_t start = millis();
    while (!tls.available()) {
      if (!tls.connected()) { eof = true; return -1; }
      if (millis() - start > timeoutMs) { eof = true; return -1; }
      delay(2);
    }
    int n = tls.read(buf, len);
    if (n > 0 && chunked) left -= n;
    return n;
  }
};

// Prints a JSON string value that starts right after its opening quote.
static void printJsonString(const char *p) {
  for (; *p && *p != '"'; p++) {
    if (*p == '\\' && p[1]) {
      p++;
      if (*p == 'n') Serial.print(' ');
      else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) { Serial.print('?'); p += 4; }
      else Serial.print(*p);
    } else {
      Serial.print(*p);
    }
  }
}

// Appends a JSON string value (starting after its opening quote) to out, still escaped.
static void appendRawJsonString(const char *p, String &out) {
  const char *s = p;
  while (*p && *p != '"') p += (*p == '\\' && p[1]) ? 2 : 1;
  out.concat(s, p - s);
}


// Handles one server-sent-event line. Returns false when the stream is over.
static bool handleSseLine(char *line, size_t len, RoundResult &rr) {
  if (len < 5 || strncmp(line, "data:", 5) != 0) return true;  // comments / blank lines
  char *payload = line + 5;
  while (*payload == ' ') payload++;
  if (strncmp(payload, "[DONE]", 6) == 0) return false;

  if (strstr(payload, "\"error\":")) {
    Serial.printf("\nOpenRouter error: %.400s\n", payload);
    lastFailure = "OpenRouter returned an error";
    rr.error = true;
    return false;
  }

  if (strstr(payload, "\"tool_calls\"")) {
    JsonDocument doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      for (JsonObject tc : doc["choices"][0]["delta"]["tool_calls"].as<JsonArray>()) {
        int idx = tc["index"] | 0;
        if (idx < 0 || idx >= MAX_CALLS_PER_ROUND) continue;
        if (idx >= rr.nCalls) rr.nCalls = idx + 1;
        const char *id = tc["id"];
        const char *name = tc["function"]["name"];
        const char *args = tc["function"]["arguments"];
        if (id) rr.calls[idx].id = id;
        if (name) rr.calls[idx].name = name;
        if (args) rr.calls[idx].args += args;
      }
    }
    return true;
  }

  char *audio = strstr(payload, "\"audio\"");
  if (!audio) return true;

  char *tr = strstr(audio, "\"transcript\":\"");
  if (tr) {
    printJsonString(tr + 14);
    String piece;
    appendRawJsonString(tr + 14, piece);
    rr.transcript += piece;
    uiTranscript(piece);
  }

  char *d = strstr(audio, "\"data\":\"");
  if (d) {
    char *src = d + 8;
    // Copy base64 up to the closing quote, dropping any JSON escapes like "\/".
    char *w = src;
    char *r = src;
    while (*r && *r != '"') {
      if (*r != '\\') *w++ = *r;
      r++;
    }
    size_t b64len = w - src;
    size_t outLen = 0;
    if (b64len > 0 &&
        mbedtls_base64_decode(pcmBuf, SSE_LINE_MAX, &outLen, (const unsigned char *)src, b64len) == 0) {
      pushAudio(pcmBuf, outLen);
      rr.gotAudio = true;
    }
  }
  return true;
}

// Sends the current request and streams the reply into the speaker.
// Returns false if the request could not be made at all.
static bool streamRound(bool firstRound, RoundResult &rr, uint32_t t0) {
  for (int attempt = 0; attempt < 2; attempt++) {
    bool haveConn = false;
    if (firstRound && connectPending && attempt == 0) {
      while (connectResult == 0) delay(5);  // connect() has its own 10 s timeout
      connectPending = false;
      haveConn = connectResult == 1;
      if (!haveConn) printConnectError("Background connect failed");
    } else if (attempt == 0 && tlsReusable && tls.connected()) {
      haveConn = true;  // reuse the keep-alive connection from the previous round
    }
    bool reused = haveConn && !firstRound;
    tlsReusable = false;
    if (!haveConn && !openTls()) {
      printConnectError("Could not connect to openrouter.ai");
      lastFailure = WiFi.status() == WL_CONNECTED ? "Could not reach OpenRouter" : "Wi-Fi is down";
      return false;
    }

    BodyWriter measure;
    writeRequestBody(measure);
    uiThink(measure.len, historyCount);
    tls.printf("POST %s HTTP/1.1\r\n", PATH);
    tls.printf("Host: %s\r\n", HOST);
    tls.print("Authorization: Bearer " OPENROUTER_API_KEY "\r\n");
    tls.print("Content-Type: application/json\r\n");
    tls.print("Accept: text/event-stream\r\n");
    tls.print("X-Title: ESP32 Voice Assistant\r\n");
    tls.printf("Content-Length: %u\r\n", (unsigned)measure.len);
    tls.print("Connection: keep-alive\r\n\r\n");
    BodyWriter body;
    body.sending = true;
    writeRequestBody(body);
    body.flush();

    char hdr[256];
    bool gotStatus = body.ok && readRawLine(hdr, sizeof(hdr), 30000);
    if (!gotStatus) {
      tls.stop();
      if (reused) { Serial.println("(reused connection was closed, reconnecting)"); continue; }
      Serial.println(body.ok ? "No response" : "Upload failed");
      lastFailure = body.ok ? "OpenRouter did not answer in 30 s" : "Upload failed";
      return false;
    }
    Serial.printf("[sent %u KB in %lu ms]\n", (unsigned)(measure.len / 1024), (unsigned long)(millis() - t0));

    int status = 0;
    sscanf(hdr, "HTTP/%*s %d", &status);
    BodyReader reader;
    bool serverCloses = false;
    while (readRawLine(hdr, sizeof(hdr), 10000) && hdr[0]) {
      if (strncasecmp(hdr, "transfer-encoding:", 18) == 0 && strcasestr(hdr, "chunked")) reader.chunked = true;
      if (strncasecmp(hdr, "connection:", 11) == 0 && strcasestr(hdr, "close")) serverCloses = true;
    }

    if (status != 200) {
      Serial.printf("HTTP %d: ", status);
      lastFailure = status == 401 ? String("API key rejected (401)") : status == 402 ? String("Out of credit (402)")
                                  : "OpenRouter HTTP " + String(status);
      static uint8_t err[600];
      int n = reader.read(err, sizeof(err) - 1, 3000);
      if (n > 0) { err[n] = 0; Serial.println((char *)err); }
      tls.stop();
      rr.error = true;
      return true;
    }

    static uint8_t net[4096];
    size_t lineLen = 0;
    bool overflow = false;
    bool more = true;
    while (more) {
      if (buttonDown()) {  // interrupt the reply
        cancelPlay = true;
        rr.stopped = true;
        Serial.print(" [stopped]");
        tls.stop();
        return true;
      }
      int n = reader.read(net, sizeof(net), 20000);
      if (n < 0) break;
      for (int i = 0; i < n && more; i++) {
        char c = (char)net[i];
        if (c == '\n') {
          if (!overflow) {
            if (lineLen && lineBuf[lineLen - 1] == '\r') lineLen--;
            lineBuf[lineLen] = 0;
            more = handleSseLine(lineBuf, lineLen, rr);
          }
          lineLen = 0;
          overflow = false;
        } else if (lineLen < SSE_LINE_MAX - 1) {
          lineBuf[lineLen++] = c;
        } else {
          overflow = true;  // skip absurdly long lines
        }
      }
    }
    // Read to the end of the response so the connection can carry the next round.
    uint8_t scrap[64];
    while (reader.read(scrap, sizeof(scrap), 1500) >= 0) {}
    if (reader.cleanEnd && !serverCloses) tlsReusable = true;
    else tls.stop();
    return true;
  }
  return false;
}

// One question and its answer, including any tool calls in between.
// wav = recorded question (or nullptr to send `text` instead).
bool runTurn(const uint8_t *wav, size_t wavLen, const String &text, bool withTools, bool remember) {
  uint32_t t0 = millis();
  curWav = wav;
  curWavLen = wavLen;
  curText = text;
  curTools = withTools;
  nExch = 0;
  forgetRequested = false;
  systemJson = jsonEscape(buildSystemPrompt());
  lastFailure = "";
  uiNewReply();
  uiThink(0, historyCount);
  startPlaybackSession();

  String spoken;
  bool ok = true, stopped = false;
  Serial.print("Assistant: ");
  for (int round = 0; round < MAX_TOOL_ROUNDS; round++) {
    RoundResult rr;
    if (!streamRound(round == 0, rr, t0) || rr.error) { ok = false; break; }
    if (rr.stopped) { stopped = true; break; }
    if (rr.transcript.length()) {
      if (spoken.length()) spoken += " ";
      spoken += rr.transcript;
    }
    if (rr.nCalls == 0) break;

    // Run the tools the model asked for, then send the results back.
    ledThinking();
    ToolExchange &ex = exch[nExch++];
    ex.text = rr.transcript;
    ex.n = rr.nCalls;
    for (int i = 0; i < rr.nCalls; i++) {
      ex.calls[i] = rr.calls[i];
      Serial.printf("\n  [tool] %s %s\n", rr.calls[i].name.c_str(), rr.calls[i].args.c_str());
      String title, detail;
      bool isSearch = false;
      toolLabel(rr.calls[i].name, rr.calls[i].args, title, detail, isSearch);
      uiTool(title, detail, isSearch);
      uint32_t ts = millis();
      ex.results[i] = runTool(rr.calls[i].name, rr.calls[i].args);
      Serial.printf("  [tool] -> %.300s (%lu ms)\n", ex.results[i].c_str(), (unsigned long)(millis() - ts));
    }
    if (endConversationRequested) break;  // no spoken reply needed: the conversation is over
    systemJson = jsonEscape(buildSystemPrompt());  // volume or voice may have changed
    uiMode(UI_THINK);
    Serial.print("Assistant: ");
  }
  endPlaybackSession();
  if (!tlsReusable) tls.stop();
  Serial.printf("\n[turn took %lu ms]\n", (unsigned long)(millis() - t0));

  String tailText = spoken;
  tailText.trim();
  lastReplyAsked = tailText.endsWith("?") || tailText.endsWith("\u061f") || tailText.endsWith("\xD8\x9F");
  if (ok && !stopped && remember && wav && !forgetRequested && spoken.length()) {
    saveTurn(wav, wavLen, spoken);
  }
  return ok || stopped;
}

// --------------------------------------------------------------- setup ----
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nESP32-S3 voice assistant (OpenRouter gpt-audio-mini, with tools)");

  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_AMP_SD, OUTPUT);
  ampEnable(false);
  ledOff();
  uiBegin();
  uiMode(UI_BOOT);

  prefs.begin("assistant", false);
  volumePercent = constrain(prefs.getInt("volume", DEFAULT_VOLUME_PERCENT), 10, 100);
  volumeGain = volumePercent / 100.0f * 2.0f;
  voiceName = prefs.getString("voice", DEFAULT_VOICE);
  Serial.printf("Volume %d %%, voice %s\n", volumePercent, voiceName.c_str());
  uiSetVoice(voiceName);

  if (!psramFound()) {
    Serial.println("PSRAM not found. Set Tools > PSRAM to \"OPI PSRAM\".");
    for (;;) { ledError(); delay(300); ledOff(); delay(300); }
  }
  wavBuf  = (uint8_t *)ps_malloc(WAV_HEADER + REC_BYTES);
  lineBuf = (char *)ps_malloc(SSE_LINE_MAX);
  pcmBuf  = (uint8_t *)ps_malloc(SSE_LINE_MAX);
  uint8_t *playStorage = (uint8_t *)ps_malloc(PLAY_BUF_BYTES + 1);
  if (!wavBuf || !lineBuf || !pcmBuf || !playStorage) {
    Serial.println("Out of PSRAM");
    for (;;) { ledError(); delay(1000); }
  }
  playBuf = xStreamBufferCreateStatic(PLAY_BUF_BYTES, 1, playStorage, &playBufStruct);

  // Microphone: I2S, 32-bit slots (INMP441 sends 24-bit), left channel (L/R pin to GND).
  micI2S.setPins(PIN_MIC_SCK, PIN_MIC_WS, -1, PIN_MIC_SD);
  if (!micI2S.begin(I2S_MODE_STD, MIC_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.println("Mic I2S init failed");
  }

  // Amplifier: I2S, 16-bit stereo at the reply's sample rate (same sample on L and R).
  ampI2S.setPins(PIN_AMP_BCLK, PIN_AMP_LRC, PIN_AMP_DIN);
  if (!ampI2S.begin(I2S_MODE_STD, SPK_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("Amp I2S init failed");
  }

  tls.setTimeout(20000);

  if (!earBegin((int16_t *)(wavBuf + WAV_HEADER), CAPTURE_S * MIC_RATE)) {
    uiError("No wake word", "Flash with the ESP SR 16M partition scheme");
  }

  xTaskCreatePinnedToCore(playbackTask, "playback", 4096, nullptr, 3, nullptr, 1);
  xTaskCreatePinnedToCore(connectTask, "connect", 16384, nullptr, 2, &connectTaskHandle, 0);

  ensureWiFi();
  syncClock();
  lastClockSync = millis();
  booted = true;
  uiMode(UI_IDLE);
  Serial.println("Ready. Say \"Hi ESP\" (or press BOOT) and ask something.");
}

// ---------------------------------------------------------------- loop ----
// One hands-free conversation: questions and answers until nobody speaks for a few
// seconds after a reply, the model calls end_conversation, or BOOT is pressed while it
// waits. Then the falling chime plays and it waits for "Hi ESP" again.
static void conversation(bool byWake) {
  earWakeword(false);
  endConversationRequested = false;
  wakeChime();
  uint32_t wait = WAKE_WAIT_MS;
  uint32_t ignore = WAKE_IGNORE_MS;
  for (;;) {
    ledListening();
    size_t pcmBytes = captureQuestion(wait, ignore);
    if (!pcmBytes) break;  // nobody spoke: go back to sleep

    ledThinking();
    writeWavHeader(wavBuf, pcmBytes);
    bool ok = runTurn(wavBuf, WAV_HEADER + pcmBytes, "", true, true);
    if (!ok) {
      uiError("No reply", lastFailure.length() ? lastFailure : String("Something went wrong"));
      ledError();
      delay(1500);
      break;
    }
    // Wait for the speaker to finish (BOOT cancels the reply).
    while (!playbackIdle) {
      if (buttonDown()) { cancelPlay = true; while (!playbackIdle) delay(5); cancelPlay = false; }
      delay(10);
    }
    while (buttonDown()) delay(10);
    if (endConversationRequested) break;

    delay(ECHO_GUARD_MS);  // let the room go quiet so it doesn't hear its own voice
    wait = lastReplyAsked ? FOLLOWUP_QUESTION_MS : FOLLOWUP_MS;
    ignore = 0;
    led(0, 0, LED_LEVEL / 4);  // dim blue: still listening
  }
  sleepChime();
  ledOff();
  uiMode(UI_IDLE);
  earWakeword(true);
  Serial.println("Waiting for \"Hi ESP\".");
}

void loop() {
  ensureWiFi();
  static uint32_t lastConversationEnd = 0;

  // Forget the conversation a few minutes after it ended.
  if (historyCount && lastConversationEnd && millis() - lastConversationEnd > MEMORY_AFTER_SLEEP_MS) {
    clearHistory();
    lastConversationEnd = 0;
    Serial.println("Conversation memory cleared.");
  }

  bool woke = earTakeWake();
  bool pressed = false;
  if (!woke && buttonDown()) {
    delay(30);  // debounce
    pressed = buttonDown();
    while (buttonDown()) delay(10);  // tap BOOT, then talk
  }
  if (!woke && !pressed) {
    checkTimers();
    if (millis() - lastClockSync > 6UL * 3600 * 1000) { syncClock(); lastClockSync = millis(); }
    delay(10);
    return;
  }
  Serial.println(woke ? "\n\"Hi ESP\" heard." : "\nBOOT pressed.");
  conversation(woke);
  lastConversationEnd = millis();
}
