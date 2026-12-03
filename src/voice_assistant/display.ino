// 0.96" 128x64 OLED (SSD1306/SSD1315, I2C 0x3C) on SDA = GPIO8, SCL = GPIO9.
// Layout follows docs/screen-mockup.html: a status bar (rows 0-8), a dotted line (row 10)
// and one main view below it. A separate FreeRTOS task redraws ~10 times a second, so the
// screen keeps moving while the main code is recording, streaming or running a tool.
// If no OLED answers on the bus, the task never starts and everything else still works.

#define PIN_OLED_SDA 8
#define PIN_OLED_SCL 9

static const uint32_t UI_DIM_AFTER_MS = 60UL * 1000;   // idle: dim after 1 minute
static const uint32_t UI_OFF_AFTER_MS = 300UL * 1000;  // idle: off after 5 minutes (unless a timer runs)

U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

volatile float uiMicLevel = 0;
volatile uint32_t uiPlayedBytes = 0;
volatile uint32_t uiReceivedBytes = 0;
volatile bool uiSpeaking = false;

static bool uiFound = false;
static SemaphoreHandle_t uiLock = nullptr;

// Everything below is shared with the screen task and guarded by uiLock.
static struct {
  UiMode mode = UI_BOOT;
  uint32_t modeSince = 0;
  uint32_t lastActivity = 0;
  String bootWifi = "...", bootClock = "...";
  float listenSec = 0;
  bool waiting = false;          // listening, but nobody has started talking yet
  uint32_t waitEnd = 0, waitLen = 0;
  uint32_t sentBytes = 0;
  int remembered = 0;
  String toolTitle, toolDetail;
  bool toolSearch = false;
  String text;                 // spoken answer, plain UTF-8, upper-cased
  bool weatherValid = false;
  String wCity, wDate;
  int wCode = 0, wRain = 0;
  float wHigh = 0, wLow = 0, wWind = 0;
  uint32_t volumeShownAt = 0;
  bool timerOverlay = false;
  uint32_t timerShownAt = 0, timerEnd = 0, timerLen = 0;
  String timerLabel;
  bool nextActive = false;
  String nextLabel;
  uint32_t nextEnd = 0;
  bool ringing = false;
  String ringLabel;
  uint32_t ringLen = 0;
  bool error = false;
  uint32_t errorAt = 0;
  String errTitle, errDetail;
  String voice = "ALLOY";
} ui;

static void lockUi() { if (uiLock) xSemaphoreTake(uiLock, portMAX_DELAY); }
static void unlockUi() { if (uiLock) xSemaphoreGive(uiLock); }

// ------------------------------------------------------------ public API ----
bool uiPresent() { return uiFound; }

void uiMode(UiMode m) {
  lockUi();
  if (ui.mode != m) ui.modeSince = millis();
  ui.mode = m;
  ui.lastActivity = millis();
  if (m == UI_LISTEN) ui.error = false;  // a new question clears an old error
  unlockUi();
}

void uiBoot(const char *item, const String &state) {
  lockUi();
  if (strcmp(item, "WIFI") == 0) ui.bootWifi = state; else ui.bootClock = state;
  ui.lastActivity = millis();
  unlockUi();
}

void uiListen(float seconds) { ui.listenSec = seconds; }

void uiListenWaiting(bool waiting, uint32_t endMs, uint32_t windowMs) {
  lockUi();
  ui.waiting = waiting;
  ui.waitEnd = endMs;
  ui.waitLen = windowMs;
  ui.listenSec = 0;
  unlockUi();
  uiMode(UI_LISTEN);
}

void uiThink(uint32_t sentBytes, int remembered) {
  lockUi();
  ui.sentBytes = sentBytes;
  ui.remembered = remembered;
  unlockUi();
  uiMode(UI_THINK);
}

void uiTool(const String &title, const String &detail, bool isSearch) {
  lockUi();
  ui.toolTitle = title;
  ui.toolDetail = detail;
  ui.toolSearch = isSearch;
  unlockUi();
  uiMode(UI_TOOL);
}

void uiNewReply() {
  lockUi();
  ui.text = "";
  ui.weatherValid = false;
  unlockUi();
}

// Turns a JSON-escaped piece of the transcript into plain upper-case UTF-8.
static String unescapeUpper(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '\\' && i + 1 < s.length()) {
      char e = s[++i];
      if (e == 'n' || e == 't' || e == 'r') out += ' ';
      else if (e == 'u' && i + 4 < s.length()) {
        uint32_t cp = strtoul(s.substring(i + 1, i + 5).c_str(), nullptr, 16);
        i += 4;
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0xD800 || cp > 0xDFFF) {
          out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
        }
      } else out += e;
    } else {
      out += (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
  }
  return out;
}

void uiTranscript(const String &escapedPiece) {
  String plain = unescapeUpper(escapedPiece);
  lockUi();
  ui.text += plain;
  if (ui.text.length() > 1500) {  // keep the newest part
    int cut = ui.text.indexOf(' ', ui.text.length() - 1200);
    ui.text = ui.text.substring(cut > 0 ? cut + 1 : ui.text.length() - 1200);
  }
  unlockUi();
}

void uiWeather(const String &city, const String &isoDate, int code, float high, float low, int rainPct, float wind) {
  lockUi();
  ui.weatherValid = true;
  ui.wCity = city;
  ui.wCity.toUpperCase();
  ui.wDate = isoDate;
  ui.wCode = code; ui.wHigh = high; ui.wLow = low; ui.wRain = rainPct; ui.wWind = wind;
  unlockUi();
}

void uiVolumeChanged() { lockUi(); ui.volumeShownAt = millis(); ui.lastActivity = millis(); unlockUi(); }

void uiSetVoice(const String &voice) { lockUi(); ui.voice = voice; ui.voice.toUpperCase(); unlockUi(); }

void uiTimerSet(const String &label, uint32_t seconds, uint32_t endMs) {
  lockUi();
  ui.timerOverlay = true;
  ui.timerShownAt = millis();
  ui.timerEnd = endMs;
  ui.timerLen = seconds;
  ui.timerLabel = label;
  ui.timerLabel.toUpperCase();
  ui.lastActivity = millis();
  unlockUi();
}

void uiNextTimer(bool active, const String &label, uint32_t endMs) {
  lockUi();
  ui.nextActive = active;
  ui.nextLabel = label;
  ui.nextLabel.toUpperCase();
  ui.nextEnd = endMs;
  unlockUi();
}

void uiRing(const String &label, uint32_t seconds) {
  lockUi();
  ui.ringing = true;
  ui.ringLabel = label;
  ui.ringLabel.toUpperCase();
  ui.ringLen = seconds;
  ui.lastActivity = millis();
  unlockUi();
}

void uiRingEnd() { lockUi(); ui.ringing = false; ui.lastActivity = millis(); unlockUi(); }

void uiError(const String &title, const String &detail) {
  lockUi();
  ui.error = true;
  ui.errorAt = millis();
  ui.errTitle = title;
  ui.errDetail = detail;
  ui.errTitle.toUpperCase();
  ui.errDetail.toUpperCase();
  ui.lastActivity = millis();
  unlockUi();
}

// ------------------------------------------------------------- drawing ----
static const char *IC_SPK[]   = {"...#....", "..##.#..", "####..#.", "####..#.", "####..#.", "..##.#..", "...#...."};
static const char *IC_MIC[]   = {"..###..", "..###..", "..###..", "#.###.#", "#.....#", ".#...#.", "..###..", "...#...", "..###.."};
static const char *IC_CLOCK[] = {"..#####..", ".#.....#.", "#...#...#", "#...#...#", "#...###.#", "#.......#", "#.......#", ".#.....#.", "..#####.."};
static const char *IC_X[]     = {"##.....##", ".##...##.", "..##.##..", "...###...", "..##.##..", ".##...##.", "##.....##"};
static const char *IC_FIND[]  = {"..###....", ".#...#...", "#.....#..", "#.....#..", "#.....#..", ".#...#...", "..####...", "......##.", ".......##"};
static const char *IC_BTN[]   = {".#####.", "#.....#", "#.###.#", "#.###.#", "#.....#", ".#####."};
static const char *IC_GEAR[]  = {"...#...", ".#.#.#.", "..###..", "###.###", "..###..", ".#.#.#.", "...#..."};
static const char *IC_CLOUD[] = {"......####......", "....##....##....", "..##........#...", ".#...........##.", "#..............#",
                                 "#..............#", ".##############."};
static const char *IC_SUN[]   = {".......#.......", "..#....#....#..", "...#.......#...", "......###......", ".....#...#.....",
                                 "##..#.....#..##", ".....#...#.....", "......###......", "...#.......#...", "..#....#....#..",
                                 ".......#......."};

static void rows(const char **r, int n, int x, int y) {
  for (int i = 0; i < n; i++)
    for (int j = 0; r[i][j]; j++)
      if (r[i][j] == '#') oled.drawPixel(x + j, y + i);
}
#define ROWS(icon, x, y) rows(icon, sizeof(icon) / sizeof(icon[0]), x, y)

static void fontS() { oled.setFont(u8g2_font_5x7_tf); }
static void fontM() { oled.setFont(u8g2_font_pressstart2p_8f); }
static void fontB() { oled.setFont(u8g2_font_logisoso16_tf); }

static void textA(const String &s, int x, int y, char align) {
  int w = oled.getUTF8Width(s.c_str());
  if (align == 'c') x -= w / 2;
  if (align == 'r') x -= w;
  oled.drawUTF8(x, y, s.c_str());
}
static void text(const String &s, int x, int y) { textA(s, x, y, 'l'); }

static void dotted(int y) { for (int x = 0; x < 128; x += 2) oled.drawPixel(x, y); }
static void bar(int x, int y, int w, int h, float frac) {
  frac = constrain(frac, 0.0f, 1.0f);
  oled.drawFrame(x, y, w, h);
  oled.drawBox(x + 2, y + 2, (int)((w - 4) * frac), h - 4);
}
static String two(int n) { char b[4]; snprintf(b, sizeof(b), "%02d", n); return b; }
static String mmss(uint32_t s) {
  if (s >= 3600) return String(s / 3600) + ":" + two(s % 3600 / 60) + ":" + two(s % 60);
  return two(s / 60) + ":" + two(s % 60);
}

// Splits text into lines that fit maxW pixels in the current font.
static int wrapLines(const String &s, int maxW, String *out, int maxLines) {
  int n = 0;
  String line;
  int start = 0;
  while (start < (int)s.length()) {
    int sp = s.indexOf(' ', start);
    if (sp < 0) sp = s.length();
    String word = s.substring(start, sp);
    start = sp + 1;
    if (!word.length()) continue;
    String t = line.length() ? line + " " + word : word;
    if (line.length() && oled.getUTF8Width(t.c_str()) > maxW) {
      if (n < maxLines) out[n] = line; else { for (int i = 1; i < maxLines; i++) out[i - 1] = out[i]; out[maxLines - 1] = line; }
      n++;
      line = word;
    } else line = t;
  }
  if (line.length()) {
    if (n < maxLines) out[n] = line; else { for (int i = 1; i < maxLines; i++) out[i - 1] = out[i]; out[maxLines - 1] = line; }
    n++;
  }
  return n < maxLines ? n : maxLines;  // the newest lines are kept
}

static int cachedRssi = 0;
static void statusBar(const String &center) {
  int bars = cachedRssi == 0 ? 0 : cachedRssi > -55 ? 4 : cachedRssi > -65 ? 3 : cachedRssi > -75 ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = i * 2 + 2;
    if (i < bars) oled.drawBox(i * 2, 7 - h, 1, h); else oled.drawPixel(i * 2, 6);
  }
  fontS();
  if (center.length()) textA(center, 64, 1, 'c');
  ROWS(IC_SPK, 102, 0);
  textA(String(volumePercent), 127, 1, 'r');
  dotted(10);
}

static void spinner(int y, uint32_t t) {
  oled.drawFrame(2, y, 124, 7);
  int x = (int)((t / 16) % 140) - 20;
  int x0 = max(4, x), x1 = min(122, x + 24);
  if (x1 > x0) oled.drawBox(x0, y + 2, x1 - x0, 3);
}

static bool localTm(struct tm &t) { return clockReady && getLocalTime(&t, 0); }

static void viewBoot() {
  fontS();
  textA("VOICE ASSISTANT", 64, 3, 'c');
  dotted(12);
  text("WI-FI", 2, 18); textA(ui.bootWifi, 126, 18, 'r');
  text("CLOCK", 2, 29); textA(ui.bootClock, 126, 29, 'r');
  text("MODEL", 2, 40); textA("GPT-AUDIO-MINI", 126, 40, 'r');
  spinner(53, millis());
}

static void viewIdle(uint32_t now) {
  statusBar("");
  struct tm t;
  bool have = localTm(t);
  int dx = have ? (t.tm_min % 3) - 1 : 0, dy = have ? ((t.tm_min / 3) % 3) - 1 : 0;  // burn-in shift
  oled.setFont(u8g2_font_logisoso20_tn);
  String hhmm = have ? two(t.tm_hour) + ((now / 500) % 2 ? ":" : " ") + two(t.tm_min) : String("--:--");
  if (have) {  // draw the colon slot at a fixed width so the digits don't jump
    int w = oled.getStrWidth("00:00");
    oled.drawStr(64 - w / 2 + dx, 13 + dy, (two(t.tm_hour)).c_str());
    int wc = oled.getStrWidth("00");
    if ((now / 500) % 2) oled.drawStr(64 - w / 2 + wc + dx, 13 + dy, ":");
    oled.drawStr(64 - w / 2 + oled.getStrWidth("00:") + dx, 13 + dy, two(t.tm_min).c_str());
  } else {
    textA(hhmm, 64 + dx, 13 + dy, 'c');
  }
  fontS();
  if (have) {
    char b[24];
    strftime(b, sizeof(b), "%a %d %b", &t);
    String d = b;
    d.toUpperCase();
    textA(d, 64 + dx, 38 + dy, 'c');
  }
  if (ui.nextActive) {
    uint32_t left = (int32_t)(ui.nextEnd - now) > 0 ? (ui.nextEnd - now) / 1000 : 0;
    oled.drawBox(0, 50, 128, 14);
    oled.setDrawColor(0);
    ROWS(IC_CLOCK, 4, 52);
    text(ui.nextLabel, 18, 54);
    textA(mmss(left), 124, 54, 'r');
    oled.setDrawColor(1);
  } else {
    ROWS(IC_MIC, 30, 53);
    text("SAY \"HI ESP\"", 40, 54);
  }
}

static float levels[41];
static void viewListen(uint32_t now) {
  statusBar("LISTENING");
  float l = uiMicLevel;
  uiMicLevel = 0;
  memmove(levels, levels + 1, sizeof(float) * 40);
  levels[40] = l;
  ROWS(IC_MIC, 2, 26);
  for (int i = 0; i < 41; i++) {
    int h = max(1, (int)(levels[i] * 15));
    oled.drawBox(13 + i * 3, 33 - h, 2, h * 2);
  }
  fontS();
  if (ui.waiting) {  // follow-up window: how long it keeps listening
    uint32_t left = (int32_t)(ui.waitEnd - now) > 0 ? ui.waitEnd - now : 0;
    text("GO AHEAD", 2, 55);
    bar(46, 53, 80, 9, ui.waitLen ? (float)left / ui.waitLen : 0);
  } else {
    text(String(ui.listenSec, 1) + "S", 2, 55);
    bar(26, 53, 100, 9, ui.listenSec / MAX_RECORD_S);
  }
}

static void viewThink(uint32_t now) {
  statusBar("THINKING");
  for (int i = 0; i < 3; i++) {
    float up = max(0.0f, sinf(now / 1000.0f * 6 - i * 0.9f)) * 6;
    oled.drawBox(50 + i * 12, 30 - (int)up, 5, 5);
  }
  fontS();
  if (ui.sentBytes) textA(String(ui.sentBytes / 1024) + " KB SENT", 64, 44, 'c');
  textA(ui.remembered ? String(ui.remembered) + (ui.remembered == 1 ? " TURN" : " TURNS") + " REMEMBERED"
                     : String("NEW CONVERSATION"), 64, 54, 'c');
}

static void viewTool(uint32_t now) {
  statusBar(ui.toolSearch ? "SEARCHING" : "TOOL");
  if (ui.toolSearch) ROWS(IC_FIND, 2, 14);
  else if (ui.toolTitle == "WEATHER") ROWS(IC_CLOUD, 2, 15);
  else if (ui.toolTitle == "TIMER") ROWS(IC_CLOCK, 2, 14);
  else if (ui.toolTitle == "VOLUME") ROWS(IC_SPK, 2, 15);
  else ROWS(IC_GEAR, 2, 15);
  int x = ui.toolTitle == "WEATHER" ? 22 : 14;
  if (!ui.toolSearch) { fontM(); text(ui.toolTitle, x, 14); }
  fontS();
  String lines[3];
  int n = wrapLines(ui.toolDetail, 126 - x, lines, ui.toolSearch ? 3 : 2);
  for (int i = 0; i < n && i < 3; i++) text(lines[i], x, (ui.toolSearch ? 14 : 26) + i * 9);
  spinner(45, now);
  textA(String((now - ui.modeSince) / 1000.0f, 1) + " S", 126, 55, 'r');
}

static void weatherIcon(int code, int x, int y) {
  if (code <= 1) { ROWS(IC_SUN, x, y); return; }
  ROWS(IC_CLOUD, x, y);
  bool rain = (code >= 51 && code <= 67) || (code >= 80 && code <= 82);
  bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
  if (rain) for (int i = 0; i < 4; i++) { oled.drawPixel(x + 2 + i * 4, y + 8); oled.drawPixel(x + 1 + i * 4, y + 9); oled.drawPixel(x + 3 + i * 4, y + 11); }
  if (snow) for (int i = 0; i < 4; i++) { oled.drawPixel(x + 2 + i * 4, y + 9); oled.drawPixel(x + 4 + i * 4, y + 11); }
  if (code >= 95) { oled.drawLine(x + 8, y + 7, x + 6, y + 10); oled.drawLine(x + 6, y + 10, x + 9, y + 10); oled.drawLine(x + 9, y + 10, x + 7, y + 13); }
  if (code == 45 || code == 48) { oled.drawHLine(x + 1, y + 9, 14); oled.drawHLine(x + 3, y + 11, 12); }
}

static String weekdayLabel(const String &iso) {
  struct tm t = {};
  if (sscanf(iso.c_str(), "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) != 3) return iso;
  t.tm_year -= 1900; t.tm_mon -= 1; t.tm_hour = 12;
  mktime(&t);
  char b[16];
  strftime(b, sizeof(b), "%a %d %b", &t);
  String s = b;
  s.toUpperCase();
  return s;
}

static void progressLine() {
  uint32_t rec = uiReceivedBytes;
  float f = rec ? (float)uiPlayedBytes / rec : 0;
  oled.drawBox(0, 62, (int)(128 * constrain(f, 0.0f, 1.0f)), 2);
}

static void viewWeather() {
  statusBar("SPEAKING");
  weatherIcon(ui.wCode, 2, 14);
  fontM();
  String city = ui.wCity;
  int comma = city.indexOf(',');
  if (comma > 0) city = city.substring(0, comma);
  if (city.length() > 13) city = city.substring(0, 13);
  text(city, 22, 13);
  fontS();
  text(weekdayLabel(ui.wDate), 22, 24);
  fontB();
  String hi = String((int)roundf(ui.wHigh)) + "\xC2\xB0";
  text(hi, 2, 36);
  int w = oled.getUTF8Width(hi.c_str());
  fontS();
  text("/" + String((int)roundf(ui.wLow)) + "\xC2\xB0", 4 + w, 45);
  textA("RAIN " + String(ui.wRain) + "%", 126, 37, 'r');
  textA("WIND " + String((int)roundf(ui.wWind)), 126, 47, 'r');
  progressLine();
}

static void viewSpeak() {
  statusBar(ui.voice);
  fontS();
  // Reveal the words at roughly speaking pace (about 2.7 words per second of audio played).
  float playedSec = uiPlayedBytes / (float)(SPK_RATE * 2);
  int words = (int)(playedSec * 2.7f) + 1;
  bool done = streamEnded && !uiSpeaking;
  String shown;
  int count = 0, i = 0;
  const String &s = ui.text;
  while (i < (int)s.length() && (done || count < words)) {
    int sp = s.indexOf(' ', i);
    if (sp < 0) sp = s.length();
    if (sp > i) { if (shown.length()) shown += ' '; shown += s.substring(i, sp); count++; }
    i = sp + 1;
  }
  String lines[5];
  int n = wrapLines(shown, 124, lines, 5);
  for (int k = 0; k < n; k++) text(lines[k], 2, 13 + k * 9);
  progressLine();
}

static void viewVolume() {
  statusBar("VOLUME");
  ROWS(IC_SPK, 4, 22);
  int v = (volumePercent + 5) / 10;
  for (int i = 0; i < 10; i++) {
    int h = 6 + i * 2, x = 18 + i * 9;
    if (i < v) oled.drawBox(x, 36 - h, 6, h); else oled.drawFrame(x, 36 - h, 6, h);
  }
  fontB();
  textA(String(volumePercent) + "%", 64, 44, 'c');
}

static void viewTimerSet(uint32_t now) {
  statusBar("TIMER");
  ROWS(IC_CLOCK, 2, 14);
  fontS();
  text(ui.timerLabel, 15, 16);
  uint32_t left = (int32_t)(ui.timerEnd - now) > 0 ? (ui.timerEnd - now) / 1000 : 0;
  fontB();
  textA(mmss(left), 64, 28, 'c');
  bar(2, 50, 124, 8, ui.timerLen ? (float)left / ui.timerLen : 0);
}

static void viewRing(uint32_t now) {
  ROWS(IC_CLOCK, 59, 4);
  fontM();
  textA("TIMER DONE", 64, 18, 'c');
  fontS();
  textA(ui.ringLabel + " \xC2\xB7 " + mmss(ui.ringLen), 64, 33, 'c');
  ROWS(IC_BTN, 22, 52);
  text("PRESS BOOT TO STOP", 32, 52);
  if ((now / 500) % 2 == 0) { oled.setDrawColor(2); oled.drawBox(0, 0, 128, 64); oled.setDrawColor(1); }
}

static void viewError() {
  statusBar("ERROR");
  ROWS(IC_X, 2, 15);
  fontM();
  text(ui.errTitle, 16, 15);
  fontS();
  String lines[2];
  int n = wrapLines(ui.errDetail, 124, lines, 2);
  for (int i = 0; i < n; i++) text(lines[i], 2, 29 + i * 9);
  ROWS(IC_BTN, 2, 52);
  text("SAY \"HI ESP\" TO RETRY", 12, 53);
}

// --------------------------------------------------------------- task ----
static void displayTask(void *) {
  uint32_t lastRssi = 0;
  uint8_t contrast = 0;
  bool asleep = false;
  for (;;) {
    uint32_t now = millis();
    if (now - lastRssi > 2000) { cachedRssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0; lastRssi = now; }

    lockUi();
    if (uiSpeaking) ui.lastActivity = now;
    bool idle = ui.mode == UI_IDLE && !uiSpeaking && !ui.ringing && !ui.error &&
                now - ui.volumeShownAt > 2000 && !(ui.timerOverlay && now - ui.timerShownAt < 3000);
    uint32_t quiet = now - ui.lastActivity;

    // Brightness: lower at night, dim when idle, off after a while (a running timer keeps it on).
    struct tm t;
    bool night = localTm(t) && (t.tm_hour >= 22 || t.tm_hour < 7);
    bool sleep = idle && quiet > UI_OFF_AFTER_MS && !ui.nextActive;
    uint8_t want = (idle && quiet > UI_DIM_AFTER_MS) ? 1 : night ? 40 : 255;
    if (sleep != asleep) { oled.setPowerSave(sleep); asleep = sleep; }
    if (want != contrast) { oled.setContrast(want); contrast = want; }

    if (!asleep) {
      oled.clearBuffer();
      oled.setFontPosTop();
      oled.setDrawColor(1);
      if (ui.ringing) viewRing(now);
      else if (ui.error && now - ui.errorAt < 10000) viewError();
      else if (now - ui.volumeShownAt < 2000) viewVolume();
      else if (ui.timerOverlay && now - ui.timerShownAt < 3000) viewTimerSet(now);
      else if (ui.mode == UI_TOOL) viewTool(now);
      else if (uiSpeaking && ui.weatherValid) viewWeather();
      else if (uiSpeaking) viewSpeak();
      else if (ui.mode == UI_LISTEN) viewListen(now);
      else if (ui.mode == UI_THINK) viewThink(now);
      else if (ui.mode == UI_BOOT) viewBoot();
      else viewIdle(now);
      if (ui.error && now - ui.errorAt >= 10000) ui.error = false;
      if (ui.timerOverlay && now - ui.timerShownAt >= 3000) ui.timerOverlay = false;
    }
    unlockUi();
    if (!asleep) oled.sendBuffer();
    vTaskDelay(pdMS_TO_TICKS(asleep ? 250 : 90));
  }
}

void uiBegin() {
  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL, 400000);
  Wire.beginTransmission(0x3C);
  uiFound = Wire.endTransmission() == 0;
  if (!uiFound) {
    Serial.println("No OLED found at 0x3C on SDA=GPIO8 / SCL=GPIO9 (screen disabled).");
    return;
  }
  uiLock = xSemaphoreCreateMutex();
  oled.setBusClock(400000);
  oled.begin();
  oled.setFontMode(1);
  ui.modeSince = ui.lastActivity = millis();
  xTaskCreatePinnedToCore(displayTask, "display", 6144, nullptr, 1, nullptr, 0);
  Serial.println("OLED found, screen on.");
}
