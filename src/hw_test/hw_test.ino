// Hardware test for the cloud voice assistant.
// Same pins and audio settings as voice_assistant.ino. Run this before the real firmware.
//
// On boot it checks, in order, and prints PASS / FAIL for each:
//   1. Wi-Fi     joins the network from secrets.h, prints IP and signal strength
//   2. Internet  opens a verified HTTPS connection to openrouter.ai
//   3. API key   asks OpenRouter about the key (free call, no model used)
//   4. Speaker   plays three rising beeps
//   5. Mic       5 s live level meter: talk or clap and watch the bars move
// Then it loops: hold BOOT to record (up to 5 s), let go to hear it played back.
//
// Wi-Fi and key come from secrets.h (a link to ../voice_assistant/secrets.h).

#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <ESP_I2S.h>
#include <math.h>
#include "secrets.h"

#define PIN_BUTTON    0
#define PIN_MIC_SCK   4
#define PIN_MIC_WS    5
#define PIN_MIC_SD    6
#define PIN_AMP_DIN   7
#define PIN_AMP_BCLK  15
#define PIN_AMP_LRC   16
#define PIN_AMP_SD    17

static const uint32_t MIC_RATE = 16000;
static const uint32_t SPK_RATE = 24000;
static const float    MIC_GAIN = 16.0f;  // same as the main firmware
static const float    VOLUME   = 0.6f;
static const uint32_t REC_SECONDS = 5;

I2SClass micI2S;
I2SClass ampI2S;
extern const uint8_t x509_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t x509_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");

static int16_t *recBuf = nullptr;
static uint32_t ampRate = 0;

static void led(uint8_t r, uint8_t g, uint8_t b) {
#ifdef RGB_BUILTIN
  rgbLedWrite(RGB_BUILTIN, r, g, b);
#endif
}

static void result(const char *name, bool ok, const char *detail = "") {
  Serial.printf("[%s] %-9s %s\n", ok ? "PASS" : "FAIL", name, detail);
}

// ------------------------------------------------------------------ Wi-Fi --
static bool testWiFi() {
  Serial.printf("\n--- 1. Wi-Fi: joining \"%s\"\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    led(20, 0, 20); delay(150); led(0, 0, 0); delay(150);
    Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    char why[120];
    snprintf(why, sizeof(why), "status %d. Check SSID/password; the S3 only does 2.4 GHz "
             "(iPhone hotspot: turn on Maximize Compatibility)", (int)WiFi.status());
    result("Wi-Fi", false, why);
    return false;
  }
  int rssi = WiFi.RSSI();
  char info[120];
  snprintf(info, sizeof(info), "IP %s, signal %d dBm (%s)", WiFi.localIP().toString().c_str(), rssi,
           rssi > -60 ? "good" : rssi > -72 ? "ok" : "weak");
  result("Wi-Fi", true, info);
  return true;
}

// Sends one GET to openrouter.ai and returns the HTTP status (0 = no connection).
static int openRouterGet(const char *path, bool withKey, String *body) {
  NetworkClientSecure tls;
  tls.setCACertBundle(x509_crt_bundle_start, x509_crt_bundle_end - x509_crt_bundle_start);
  tls.setTimeout(10000);
  uint32_t t0 = millis();
  if (!tls.connect("openrouter.ai", 443, 10000)) return 0;
  uint32_t handshake = millis() - t0;
  tls.printf("GET %s HTTP/1.1\r\nHost: openrouter.ai\r\n", path);
  if (withKey) tls.print("Authorization: Bearer " OPENROUTER_API_KEY "\r\n");
  tls.print("Connection: close\r\n\r\n");
  String status = tls.readStringUntil('\n');
  int code = 0;
  sscanf(status.c_str(), "HTTP/%*s %d", &code);
  if (body) {
    while (tls.connected() || tls.available()) {       // skip headers
      String h = tls.readStringUntil('\n');
      if (h == "\r" || h.length() == 0) break;
    }
    *body = "";
    uint32_t t = millis();
    while ((tls.connected() || tls.available()) && body->length() < 1500 && millis() - t < 5000) {
      if (tls.available()) *body += (char)tls.read(); else delay(5);
    }
  }
  tls.stop();
  Serial.printf("    TLS handshake took %lu ms\n", (unsigned long)handshake);
  return code;
}

static bool testInternet() {
  Serial.println("\n--- 2. Internet: HTTPS to openrouter.ai (certificate checked)");
  int code = openRouterGet("/api/v1/models?output_modalities=speech", false, nullptr);
  char d[80];
  snprintf(d, sizeof(d), code ? "HTTP %d" : "could not connect (DNS, firewall or certificate)", code);
  result("Internet", code > 0 && code < 500, d);
  return code > 0 && code < 500;
}

static bool testKey() {
  Serial.println("\n--- 3. API key: GET /api/v1/key (costs nothing)");
  String body;
  int code = openRouterGet("/api/v1/key", true, &body);
  if (code == 200) {
    // Print only the harmless fields: label, limit and usage.
    const char *fields[] = {"\"label\"", "\"limit\"", "\"limit_remaining\"", "\"usage\""};
    for (const char *f : fields) {
      int i = body.indexOf(f);
      if (i < 0) continue;
      int end = body.indexOf(',', i);
      int brace = body.indexOf('}', i);
      if (end < 0 || (brace >= 0 && brace < end)) end = brace;
      Serial.printf("    %s\n", body.substring(i, end).c_str());
    }
    result("API key", true, "OpenRouter accepted the key");
    return true;
  }
  char d[80];
  snprintf(d, sizeof(d), code == 401 ? "HTTP 401: key rejected, check secrets.h" : "HTTP %d", code);
  result("API key", false, d);
  return false;
}

// ---------------------------------------------------------------- speaker --
static void setAmpRate(uint32_t rate) {
  if (rate == ampRate) return;
  if (ampRate) ampI2S.end();
  ampI2S.setPins(PIN_AMP_BCLK, PIN_AMP_LRC, PIN_AMP_DIN);
  ampI2S.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  ampRate = rate;
}

static void playTone(float freq, uint32_t ms) {
  setAmpRate(SPK_RATE);
  static int16_t frame[512];  // 256 stereo frames
  uint32_t total = SPK_RATE * ms / 1000;
  float phase = 0, step = 2 * PI * freq / SPK_RATE;
  for (uint32_t done = 0; done < total;) {
    int n = 0;
    for (; n < 256 && done < total; n++, done++) {
      float env = 1.0f;                                        // 5 ms fade in/out, no clicks
      uint32_t edge = SPK_RATE / 200;
      if (done < edge) env = done / (float)edge;
      if (total - done < edge) env = (total - done) / (float)edge;
      int16_t s = (int16_t)(sinf(phase) * 12000 * VOLUME * env);
      phase += step;
      frame[2 * n] = s;
      frame[2 * n + 1] = s;
    }
    ampI2S.write((uint8_t *)frame, n * 4);
  }
}

static void silence(uint32_t ms) {
  static int16_t zeros[256] = {0};
  uint32_t bytes = ampRate * ms / 1000 * 4;
  while (bytes) { uint32_t n = min<uint32_t>(bytes, sizeof(zeros)); ampI2S.write((uint8_t *)zeros, n); bytes -= n; }
}

static void testSpeaker() {
  Serial.println("\n--- 4. Speaker: three rising beeps (C, E, G)");
  digitalWrite(PIN_AMP_SD, HIGH);
  led(0, 20, 0);
  playTone(523, 250); silence(80);
  playTone(659, 250); silence(80);
  playTone(784, 400); silence(150);
  digitalWrite(PIN_AMP_SD, LOW);
  led(0, 0, 0);
  Serial.println("[ ?? ] Speaker   did you hear three beeps? If not, check VIN=5V, DIN/BCLK/LRC on 7/15/16, SD on 17");
}

// -------------------------------------------------------------------- mic --
// Reads n samples, converts like the main firmware, and returns peak / RMS in 16-bit units.
static float prevX = 0, prevY = 0;
static int16_t convert(int32_t raw) {
  float x = (float)(raw >> 8);
  float y = x - prevX + 0.995f * prevY;
  prevX = x; prevY = y;
  float v = y * MIC_GAIN / 256.0f;
  if (v > 32767) v = 32767;
  if (v < -32768) v = -32768;
  return (int16_t)v;
}

static void testMic() {
  Serial.println("\n--- 5. Mic: 5 s level meter. Talk, then clap once.");
  static int32_t raw[800];  // 50 ms
  for (int i = 0; i < 6; i++) micI2S.readBytes((char *)raw, sizeof(raw));  // settle

  bool allZero = true, stuck = true;
  int32_t first = 0;
  float loudest = 0, quietest = 1e9;
  for (int block = 0; block < 50; block++) {   // 50 x 100 ms
    double sum = 0; int peak = 0;
    for (int half = 0; half < 2; half++) {
      size_t n = micI2S.readBytes((char *)raw, sizeof(raw)) / 4;
      for (size_t i = 0; i < n; i++) {
        if (block == 0 && half == 0 && i == 0) first = raw[i];
        if (raw[i] != 0) allZero = false;
        if (raw[i] != first) stuck = false;
        int16_t s = convert(raw[i]);
        sum += (double)s * s;
        if (abs(s) > peak) peak = abs(s);
      }
    }
    float rms = sqrt(sum / 1600);
    float db = rms > 1 ? 20 * log10f(rms / 32768.0f) : -90;
    if (block > 2) { loudest = max(loudest, db); quietest = min(quietest, db); }
    int bars = constrain((int)((db + 70) / 1.5f), 0, 46);
    char line[64];
    memset(line, '#', bars); line[bars] = 0;
    Serial.printf("  %6.1f dBFS |%-46s|\n", db, line);
  }

  if (allZero) {
    result("Mic", false, "only zeros: check SD->GPIO6, VDD->3V3, GND, and L/R->GND");
  } else if (stuck) {
    result("Mic", false, "data never changes: check SCK->GPIO4 and WS->GPIO5");
  } else {
    char d[120];
    snprintf(d, sizeof(d), "quietest %.0f dBFS, loudest %.0f dBFS%s", quietest, loudest,
             loudest - quietest < 10 ? " (barely moved: speak closer or check the wiring)" : "");
    result("Mic", loudest - quietest >= 10, d);
  }
}

// ---------------------------------------------------- record + play back --
static void recordAndPlay() {
  static int32_t raw[256];
  const size_t maxSamples = MIC_RATE * REC_SECONDS;
  size_t count = 0;
  led(0, 0, 24);
  for (int i = 0; i < 6; i++) micI2S.readBytes((char *)raw, sizeof(raw));
  while (digitalRead(PIN_BUTTON) == LOW && count < maxSamples) {
    size_t n = micI2S.readBytes((char *)raw, sizeof(raw)) / 4;
    for (size_t i = 0; i < n && count < maxSamples; i++) recBuf[count++] = convert(raw[i]);
  }
  Serial.printf("Recorded %.1f s, playing back...\n", count / (float)MIC_RATE);

  led(0, 24, 0);
  setAmpRate(MIC_RATE);  // play at the recording rate
  digitalWrite(PIN_AMP_SD, HIGH);
  static int16_t frame[512];
  for (size_t i = 0; i < count;) {
    int n = 0;
    for (; n < 256 && i < count; n++, i++) {
      int16_t s = (int16_t)(recBuf[i] * VOLUME);
      frame[2 * n] = s; frame[2 * n + 1] = s;
    }
    ampI2S.write((uint8_t *)frame, n * 4);
  }
  silence(120);
  digitalWrite(PIN_AMP_SD, LOW);
  led(0, 0, 0);
  while (digitalRead(PIN_BUTTON) == LOW) delay(10);
  Serial.println("Hold BOOT to record again.");
}

void setup() {
  Serial.begin(115200);
  delay(1500);  // time to open the serial monitor
  Serial.println("\n=== Voice assistant hardware test ===");
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_AMP_SD, OUTPUT);
  digitalWrite(PIN_AMP_SD, LOW);

  recBuf = (int16_t *)ps_malloc(MIC_RATE * REC_SECONDS * 2);
  Serial.printf("PSRAM: %s (%u KB free)\n", psramFound() ? "found" : "MISSING, set PSRAM to OPI",
                (unsigned)(ESP.getFreePsram() / 1024));

  micI2S.setPins(PIN_MIC_SCK, PIN_MIC_WS, -1, PIN_MIC_SD);
  bool micOk = micI2S.begin(I2S_MODE_STD, MIC_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
  if (!micOk) Serial.println("Mic I2S failed to start");

  if (testWiFi() && testInternet()) testKey();
  testSpeaker();
  if (micOk) testMic();

  Serial.println("\n=== Done. Hold BOOT to record up to 5 s, let go to hear it back. ===");
}

void loop() {
  if (digitalRead(PIN_BUTTON) == LOW && recBuf) {
    delay(30);
    if (digitalRead(PIN_BUTTON) == LOW) recordAndPlay();
  }
  delay(10);
}
