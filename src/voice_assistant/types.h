// Types shared across the sketch. They live in a header because the Arduino build puts
// its generated function prototypes above everything in the .ino files.
#pragma once
#include <Arduino.h>
#include <NetworkClientSecure.h>
#include <mbedtls/base64.h>

extern NetworkClientSecure tls;
static const int MAX_CALLS = 4;

struct ToolCall { String id, name, args; };

// Writes the JSON body twice: once to count its length, once to send it.
// Small pieces are collected in a buffer so TLS sends few, large records.
struct BodyWriter {
  bool sending = false;
  bool ok = true;
  size_t len = 0;
  char buf[2048];
  size_t pos = 0;

  void flush() {
    if (sending && pos && ok && tls.write((const uint8_t *)buf, pos) != pos) ok = false;
    pos = 0;
  }
  void raw(const char *s, size_t n) {
    len += n;
    if (!sending) return;
    while (n) {
      size_t c = n < sizeof(buf) - pos ? n : sizeof(buf) - pos;
      memcpy(buf + pos, s, c);
      pos += c; s += c; n -= c;
      if (pos == sizeof(buf)) flush();
    }
  }
  void str(const char *s) { raw(s, strlen(s)); }
  void str(const String &s) { raw(s.c_str(), s.length()); }
  void b64(const uint8_t *d, size_t n) {
    if (!sending) { len += 4 * ((n + 2) / 3); return; }
    static uint8_t enc[4100];
    for (size_t off = 0; off < n && ok; off += 3072) {
      size_t c = n - off < 3072 ? n - off : 3072;
      size_t o = 0;
      mbedtls_base64_encode(enc, sizeof(enc), &o, d + off, c);
      raw((const char *)enc, o);
    }
  }
};

struct RoundResult {
  bool gotAudio = false;
  bool stopped = false;
  bool error = false;
  String transcript;  // JSON-escaped
  ToolCall calls[MAX_CALLS];
  int nCalls = 0;
};
