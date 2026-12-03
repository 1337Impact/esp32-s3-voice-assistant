// Tools the assistant can call, plus the system prompt that tells it about them.
//
// To add a tool: describe it in TOOLS_JSON, then handle its name in runTool().
// A tool returns a short JSON string; the model reads it and speaks the answer.

// Voices openai/gpt-audio-mini accepts (checked against the API on 2026-11-29).
static const char *VOICES[] = {"alloy", "ash", "ballad", "cedar", "coral", "echo", "fable",
                               "marin", "nova", "onyx", "sage", "shimmer", "verse"};
static const int VOICE_COUNT = sizeof(VOICES) / sizeof(VOICES[0]);

const char TOOLS_JSON[] = R"JSON([
{"type":"function","function":{"name":"set_volume","description":"Set the speaker volume to an exact level in percent. 10 is the quietest, 100 the loudest. There is no mute.","parameters":{"type":"object","properties":{"percent":{"type":"integer","minimum":10,"maximum":100}},"required":["percent"]}}},
{"type":"function","function":{"name":"change_volume","description":"Make the speaker louder or quieter than it is now, for requests like 'a bit louder' or 'much quieter'.","parameters":{"type":"object","properties":{"direction":{"type":"string","enum":["up","down"]},"amount":{"type":"integer","minimum":5,"maximum":90,"description":"Step in percentage points: 10 for 'a bit', 20 to 30 for 'a lot'."}},"required":["direction"]}}},
{"type":"function","function":{"name":"end_conversation","description":"End the hands-free conversation right away: the speaker plays a short chime and goes back to waiting for 'Hi ESP'. Call it, without saying anything, when the user says goodbye, thanks that's all, never mind, stop, or that they are done, and also when the audio has no request meant for you: silence, noise, music, TV or people talking to each other.","parameters":{"type":"object","properties":{}}}},
{"type":"function","function":{"name":"forget_conversation","description":"Erase the conversation history so the next question starts fresh.","parameters":{"type":"object","properties":{}}}},
{"type":"function","function":{"name":"get_device_status","description":"Status of this speaker: Wi-Fi network and signal, IP address, uptime, memory, volume, voice, remembered turns and running timers.","parameters":{"type":"object","properties":{}}}},
{"type":"function","function":{"name":"get_usage","description":"How much OpenRouter credit this speaker's API key has used, in US dollars, and its spending limit.","parameters":{"type":"object","properties":{}}}},
{"type":"function","function":{"name":"get_weather","description":"Weather for a city: current conditions and the forecast for a given day, up to 15 days ahead.","parameters":{"type":"object","properties":{"city":{"type":"string","description":"City name, optionally with the country, e.g. 'Paris, France'."},"days_ahead":{"type":"integer","minimum":0,"maximum":15,"description":"0 = today, 1 = tomorrow, and so on. Work it out from today's date."}},"required":["city"]}}},
{"type":"function","function":{"name":"web_search","description":"Search the web for up-to-date information: news, sports results, prices, opening hours, recent events, or any fact you are not sure about.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"A complete, specific question, e.g. 'Who won the Formula 1 race last weekend?'"}},"required":["query"]}}},
{"type":"function","function":{"name":"set_timer","description":"Start a countdown timer. When it ends, the speaker chimes and announces it.","parameters":{"type":"object","properties":{"seconds":{"type":"integer","minimum":1,"maximum":86400},"label":{"type":"string","description":"Short name, e.g. 'pasta'."}},"required":["seconds"]}}},
{"type":"function","function":{"name":"set_voice","description":"Change the voice you speak with. It takes effect from your very next sentence.","parameters":{"type":"object","properties":{"voice":{"type":"string","enum":["alloy","ash","ballad","cedar","coral","echo","fable","marin","nova","onyx","sage","shimmer","verse"]}},"required":["voice"]}}}
])JSON";

// ------------------------------------------------------------- helpers ----
String jsonEscape(const String &s) {
  String out;
  out.reserve(s.length() + 16);
  out += '"';
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if ((uint8_t)c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
        else out += c;
    }
  }
  out += '"';
  return out;
}

static String urlEncode(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else { char b[4]; snprintf(b, sizeof(b), "%%%02X", c); out += b; }
  }
  return out;
}

static String errorJson(const String &msg) {
  JsonDocument d;
  d["error"] = msg;
  String s;
  serializeJson(d, s);
  return s;
}

// Which key an HTTPS request carries.
static const int AUTH_NONE = 0, AUTH_OPENROUTER = 1, AUTH_GOOGLE = 2;

// HTTPS request with certificate checking. Returns the HTTP status, or <= 0 on failure.
static int httpsRequest(const char *method, const String &url, const String &payload, String &response,
                        int auth) {
  NetworkClientSecure client;
  client.setCACertBundle(x509_crt_bundle_start, x509_crt_bundle_end - x509_crt_bundle_start);
  HTTPClient http;
  http.setTimeout(25000);
  http.setConnectTimeout(10000);
  if (!http.begin(client, url)) return -1;
  if (auth == AUTH_OPENROUTER) {
    http.addHeader("Authorization", "Bearer " OPENROUTER_API_KEY);
    http.addHeader("X-Title", "ESP32 Voice Assistant");
  }
#ifdef GEMINI_API_KEY
  if (auth == AUTH_GOOGLE) http.addHeader("x-goog-api-key", GEMINI_API_KEY);
#endif
  int code;
  if (strcmp(method, "POST") == 0) {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(payload);
  } else {
    code = http.GET();
  }
  if (code > 0) response = http.getString();
  http.end();
  return code;
}

static String localTimeString(const char *fmt) {
  struct tm t;
  if (!clockReady || !getLocalTime(&t, 50)) return "";
  char buf[64];
  strftime(buf, sizeof(buf), fmt, &t);
  return buf;
}

static String duration(uint32_t s) {
  char b[48];
  if (s >= 3600) snprintf(b, sizeof(b), "%lu h %lu min", (unsigned long)(s / 3600), (unsigned long)(s % 3600 / 60));
  else if (s >= 60) snprintf(b, sizeof(b), "%lu min %lu s", (unsigned long)(s / 60), (unsigned long)(s % 60));
  else snprintf(b, sizeof(b), "%lu s", (unsigned long)s);
  return b;
}

// ---------------------------------------------------------------- clock ----
// Gets the current UTC offset for TIMEZONE (Open-Meteo knows daylight-saving rules),
// then sets the clock from NTP.
void syncClock() {
  long offset = 0;
  uiBoot("CLOCK", "SYNCING");
  String body;
  String url = String("https://api.open-meteo.com/v1/forecast?latitude=0&longitude=0&forecast_days=1&timezone=") +
               urlEncode(TIMEZONE);
  if (httpsRequest("GET", url, "", body, AUTH_NONE) == 200) {
    JsonDocument d;
    if (deserializeJson(d, body) == DeserializationError::Ok) offset = d["utc_offset_seconds"] | 0L;
  } else {
    Serial.println("Could not look up the time zone offset, using UTC");
  }
  configTime(offset, 0, "pool.ntp.org", "time.google.com");
  struct tm t;
  clockReady = getLocalTime(&t, 8000);
  uiBoot("CLOCK", clockReady ? localTimeString("%H:%M") : String("NOT SET"));
  Serial.printf("Clock: %s (UTC%+ld min)\n", clockReady ? localTimeString("%a %d %b %Y %H:%M").c_str() : "not set",
                offset / 60);
}

// ------------------------------------------------------- system prompt ----
String buildSystemPrompt() {
  String p =
    "You are a friendly voice assistant living in a small desk speaker built on an ESP32-S3 board. "
    "Answer in one to three short spoken sentences. Be warm and natural. "
    "Never use lists, markdown, emojis or URLs. Reply in the language the user speaks.\n";
  String now = localTimeString("%A %d %B %Y, %H:%M");
  if (now.length()) p += "The current local date and time is " + now + " (" + TIMEZONE + ").\n";
  else p += "The current date and time are unknown.\n";
  p += "Your voice is \"" + voiceName + "\". The voices you can switch to are: ";
  for (int i = 0; i < VOICE_COUNT; i++) { if (i) p += ", "; p += VOICES[i]; }
  p += ". If asked which voices you have, name them. Switch with set_voice.\n";
  p += "The speaker volume is " + String(volumePercent) + " percent (allowed range 10 to 100, there is no mute).\n";
  p += "You can call tools for: volume, your voice, timers, weather, web search, this device's status, "
       "the OpenRouter credit used, and forgetting the conversation. Use them whenever they help. "
       "For news, sports, prices, recent events or facts you are unsure of, use web_search instead of guessing. "
       "For weather use get_weather; if the user doesn't say where, ask which city. "
       "After a tool runs, tell the user the result briefly in plain spoken words.\n";
  p += "The conversation is hands-free. The user wakes you by saying \"Hi ESP\" (they may still be finishing those "
       "words at the start of the audio; ignore them). After each reply you keep listening for a few seconds, so "
       "they can carry on without the wake word. When they say goodbye, thanks that's all, never mind or that "
       "they're done, call end_conversation and say nothing. Also call end_conversation, saying nothing, when the "
       "audio contains no request meant for you: silence, noise, music, TV, or people talking to each other. "
       "Don't end your replies with offers like 'anything else?'; only ask a question when you need an answer.";
  return p;
}

// --------------------------------------------------------------- volume ----
static String setVolume(int percent) {
  volumePercent = constrain(percent, 10, 100);
  volumeGain = volumePercent / 100.0f * 2.0f;
  prefs.putInt("volume", volumePercent);
  uiVolumeChanged();
  JsonDocument d;
  d["ok"] = true;
  d["volume_percent"] = volumePercent;
  if (percent > 100) d["note"] = "100 is the maximum";
  if (percent < 10) d["note"] = "10 is the minimum, there is no mute";
  String s;
  serializeJson(d, s);
  return s;
}

// ---------------------------------------------------------------- voice ----
static String setVoice(String v) {
  v.trim();
  v.toLowerCase();
  for (int i = 0; i < VOICE_COUNT; i++) {
    if (v == VOICES[i]) {
      voiceName = v;
      prefs.putString("voice", voiceName);
      uiSetVoice(voiceName);
      return "{\"ok\":true,\"voice\":\"" + voiceName + "\",\"note\":\"Your next sentence already uses this voice.\"}";
    }
  }
  return errorJson("Unknown voice '" + v + "'.");
}

// --------------------------------------------------------------- timers ----
struct Timer { bool active = false; uint32_t endMs = 0; uint32_t seconds = 0; String label; };
static Timer timers[5];

static String setTimer(long seconds, const String &label) {
  if (seconds < 1) return errorJson("The timer needs at least 1 second.");
  for (Timer &t : timers) {
    if (t.active) continue;
    t.active = true;
    t.seconds = seconds;
    t.endMs = millis() + seconds * 1000UL;
    t.label = label.length() ? label : String("timer");
    uiTimerSet(t.label, seconds, t.endMs);
    syncNextTimer();
    JsonDocument d;
    d["ok"] = true;
    d["label"] = t.label;
    d["duration"] = duration(seconds);
    time_t ring = time(nullptr) + seconds;
    if (clockReady) {
      char b[16];
      strftime(b, sizeof(b), "%H:%M:%S", localtime(&ring));
      d["rings_at"] = b;
    }
    String s;
    serializeJson(d, s);
    return s;
  }
  return errorJson("Five timers are already running, which is the maximum.");
}

// Tells the screen which running timer ends first (shown on the clock screen).
void syncNextTimer() {
  Timer *best = nullptr;
  for (Timer &t : timers)
    if (t.active && (!best || (int32_t)(t.endMs - best->endMs) < 0)) best = &t;
  if (best) uiNextTimer(true, best->label, best->endMs);
  else uiNextTimer(false, "", 0);
}

// Called from loop() while idle: rings timers that have finished.
void checkTimers() {
  for (Timer &t : timers) {
    if (!t.active || (int32_t)(millis() - t.endMs) < 0) continue;
    t.active = false;
    Serial.printf("\n[timer] %s (%s) finished\n", t.label.c_str(), duration(t.seconds).c_str());
    uiRing(t.label, t.seconds);
    syncNextTimer();
    playChime();
    String msg = "[This is an automatic message from the speaker, not the user.] The user's timer \"" + t.label +
                 "\" for " + duration(t.seconds) + " has just finished. Tell them in one short sentence.";
    if (!runTurn(nullptr, 0, msg, false, false)) playChime();  // announcement failed: chime again
    while (!playbackIdle) delay(10);
    uiRingEnd();
    uiMode(UI_IDLE);
    while (digitalRead(PIN_BUTTON) == LOW) delay(10);  // a press that stopped it is not a new question
  }
}

// --------------------------------------------------------- device status ----
static String deviceStatus() {
  JsonDocument d;
  int rssi = WiFi.RSSI();
  d["wifi_network"] = WiFi.SSID();
  d["wifi_signal_dbm"] = rssi;
  d["wifi_signal"] = rssi > -60 ? "good" : rssi > -72 ? "ok" : "weak";
  d["ip_address"] = WiFi.localIP().toString();
  d["uptime"] = duration(millis() / 1000);
  d["free_ram_kb"] = ESP.getFreeHeap() / 1024;
  d["free_psram_kb"] = ESP.getFreePsram() / 1024;
  d["volume_percent"] = volumePercent;
  d["voice"] = voiceName;
  d["remembered_turns"] = historyCount;
  d["local_time"] = localTimeString("%H:%M");
  JsonArray arr = d["running_timers"].to<JsonArray>();
  for (Timer &t : timers) {
    if (!t.active) continue;
    JsonObject o = arr.add<JsonObject>();
    o["label"] = t.label;
    o["remaining"] = duration((t.endMs - millis()) / 1000);
  }
  d["model"] = MODEL;
  String s;
  serializeJson(d, s);
  return s;
}

// ---------------------------------------------------------------- usage ----
static String getUsage() {
  String body;
  int code = httpsRequest("GET", "https://openrouter.ai/api/v1/key", "", body, AUTH_OPENROUTER);
  if (code != 200) return errorJson("OpenRouter answered HTTP " + String(code));
  JsonDocument in;
  if (deserializeJson(in, body)) return errorJson("Could not read OpenRouter's answer");
  JsonDocument out;
  out["currency"] = "USD";
  // Copy the numbers only (the key's label is left out).
  for (JsonPair kv : in["data"].as<JsonObject>()) {
    if (kv.value().is<float>() || kv.value().is<long>()) out[kv.key()] = kv.value();
    if (kv.value().isNull() && strcmp(kv.key().c_str(), "limit") == 0) out["limit"] = "none";
  }
  String s;
  serializeJson(out, s);
  return s;
}

// -------------------------------------------------------------- weather ----
static const char *weatherText(int code) {
  switch (code) {
    case 0: return "clear sky";
    case 1: return "mainly clear";
    case 2: return "partly cloudy";
    case 3: return "overcast";
    case 45: case 48: return "fog";
    case 51: case 53: case 55: return "drizzle";
    case 56: case 57: return "freezing drizzle";
    case 61: return "light rain";
    case 63: return "rain";
    case 65: return "heavy rain";
    case 66: case 67: return "freezing rain";
    case 71: return "light snow";
    case 73: return "snow";
    case 75: return "heavy snow";
    case 77: return "snow grains";
    case 80: case 81: return "rain showers";
    case 82: return "violent rain showers";
    case 85: case 86: return "snow showers";
    case 95: return "thunderstorm";
    case 96: case 99: return "thunderstorm with hail";
    default: return "unknown";
  }
}

static String getWeather(String city, int daysAhead) {
  daysAhead = constrain(daysAhead, 0, 15);
  String name = city, hint;
  int comma = city.indexOf(',');
  if (comma >= 0) { name = city.substring(0, comma); hint = city.substring(comma + 1); }
  name.trim();
  hint.trim();
  hint.toLowerCase();
  if (!name.length()) return errorJson("No city given.");

  // 1. City -> coordinates
  String body;
  int code = httpsRequest("GET", "https://geocoding-api.open-meteo.com/v1/search?count=5&language=en&format=json&name=" +
                          urlEncode(name), "", body, AUTH_NONE);
  if (code != 200) return errorJson("The weather service's city search failed (HTTP " + String(code) + ")");
  JsonDocument geo;
  if (deserializeJson(geo, body)) return errorJson("Could not read the city search result");
  JsonObject place;
  for (JsonObject r : geo["results"].as<JsonArray>()) {
    String country = r["country"] | "", cc = r["country_code"] | "", region = r["admin1"] | "";
    country.toLowerCase(); cc.toLowerCase(); region.toLowerCase();
    if (!hint.length() || country.indexOf(hint) >= 0 || hint == cc || region.indexOf(hint) >= 0) { place = r; break; }
  }
  if (place.isNull()) return errorJson("I could not find a place called " + city);

  // 2. Forecast
  char url[512];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto&forecast_days=%d"
           "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,precipitation_sum,wind_speed_10m_max",
           (double)(place["latitude"] | 0.0), (double)(place["longitude"] | 0.0), daysAhead + 1);
  code = httpsRequest("GET", url, "", body, AUTH_NONE);
  if (code != 200) return errorJson("The weather service failed (HTTP " + String(code) + ")");
  JsonDocument wx;
  if (deserializeJson(wx, body)) return errorJson("Could not read the forecast");

  JsonDocument out;
  String where = String((const char *)(place["name"] | ""));
  if (place["admin1"].is<const char *>()) where += String(", ") + (const char *)place["admin1"];
  if (place["country"].is<const char *>()) where += String(", ") + (const char *)place["country"];
  out["place"] = where;
  out["units"] = "Celsius, km/h, mm";
  if (daysAhead == 0) {
    JsonObject c = out["now"].to<JsonObject>();
    c["time"] = wx["current"]["time"];
    c["conditions"] = weatherText(wx["current"]["weather_code"] | -1);
    c["temperature"] = wx["current"]["temperature_2m"];
    c["feels_like"] = wx["current"]["apparent_temperature"];
    c["humidity_percent"] = wx["current"]["relative_humidity_2m"];
    c["wind"] = wx["current"]["wind_speed_10m"];
  }
  JsonObject day = out["day"].to<JsonObject>();
  JsonObject daily = wx["daily"];
  day["date"] = daily["time"][daysAhead];
  day["conditions"] = weatherText(daily["weather_code"][daysAhead] | -1);
  day["high"] = daily["temperature_2m_max"][daysAhead];
  day["low"] = daily["temperature_2m_min"][daysAhead];
  day["chance_of_rain_percent"] = daily["precipitation_probability_max"][daysAhead];
  day["rain_mm"] = daily["precipitation_sum"][daysAhead];
  day["max_wind"] = daily["wind_speed_10m_max"][daysAhead];
  uiWeather(String((const char *)(place["name"] | "")), String((const char *)(daily["time"][daysAhead] | "")),
            daily["weather_code"][daysAhead] | 0, daily["temperature_2m_max"][daysAhead] | 0.0f,
            daily["temperature_2m_min"][daysAhead] | 0.0f, daily["precipitation_probability_max"][daysAhead] | 0,
            daily["wind_speed_10m_max"][daysAhead] | 0.0f);
  String s;
  serializeJson(out, s);
  return s;
}

// ----------------------------------------------------------- web search ----
// A cheap Gemini model searches the web and summarises; the voice model then speaks that.
static String searchInstructions() {
  String now = localTimeString("%A %d %B %Y");
  return String("Today is ") + (now.length() ? now : String("unknown")) +
         ". Search the web, then answer the question in two to four plain sentences that will be read aloud. "
         "Include the key facts, numbers and dates. No links, citations, markdown or lists.";
}

// Removes leftover citation tags like "[nasa.gov]".
static String cleanAnswer(String answer) {
  for (int open = answer.indexOf('['); open >= 0; open = answer.indexOf('[', open)) {
    int close = answer.indexOf(']', open);
    if (close < 0) break;
    String inside = answer.substring(open + 1, close);
    if (inside.indexOf(' ') < 0 && inside.indexOf('.') >= 0) answer.remove(open, close - open + 1);
    else open = close;
  }
  answer.trim();
  return answer;
}

// Google API: Gemini with the google_search tool (Search grounding).
// Returns the HTTP status (200 = answer filled in); err gets Google's message otherwise.
static int searchGoogle(const String &query, String &answer, String &err) {
#ifndef GEMINI_API_KEY
  err = "GEMINI_API_KEY is not set in secrets.h";
  return 0;
#else
  JsonDocument req;
  req["systemInstruction"]["parts"][0]["text"] = searchInstructions();
  JsonObject msg = req["contents"].to<JsonArray>().add<JsonObject>();
  msg["role"] = "user";
  msg["parts"][0]["text"] = query;
  req["tools"][0]["google_search"].to<JsonObject>();
  req["generationConfig"]["maxOutputTokens"] = 350;
  req["generationConfig"]["temperature"] = 0.3;
  String payload;
  serializeJson(req, payload);

  String body;
  int code = httpsRequest("POST", String("https://generativelanguage.googleapis.com/v1beta/models/") + SEARCH_MODEL +
                          ":generateContent", payload, body, AUTH_GOOGLE);
  if (code != 200) {
    JsonDocument e;
    deserializeJson(e, body);
    err = String("Google HTTP ") + code + ": " + (const char *)(e["error"]["message"] | body.substring(0, 160).c_str());
    return code;
  }
  JsonDocument filter;  // the reply also carries search metadata we don't need
  filter["candidates"][0]["content"]["parts"][0]["text"] = true;
  JsonDocument res;
  if (deserializeJson(res, body, DeserializationOption::Filter(filter))) { err = "Could not read Google's answer"; return -2; }
  answer = "";
  for (JsonObject part : res["candidates"][0]["content"]["parts"].as<JsonArray>()) answer += (const char *)(part["text"] | "");
  answer = cleanAnswer(answer);
  return 200;
#endif
}

// OpenRouter: the same model family with OpenRouter's web search tool (Parallel, fast mode).
static int searchOpenRouter(const String &query, String &answer, String &err, float &cost) {
  JsonDocument req;
  req["model"] = SEARCH_FALLBACK_MODEL;
  req["max_tokens"] = 350;
  JsonArray msgs = req["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = searchInstructions();
  JsonObject user = msgs.add<JsonObject>();
  user["role"] = "user";
  user["content"] = query;
  JsonObject tool = req["tools"].to<JsonArray>().add<JsonObject>();
  tool["type"] = "openrouter:web_search";
  tool["parameters"]["engine"] = "parallel";
  tool["parameters"]["mode"] = "fast";
  tool["parameters"]["max_results"] = 3;
  String payload;
  serializeJson(req, payload);

  String body;
  int code = httpsRequest("POST", "https://openrouter.ai/api/v1/chat/completions", payload, body, AUTH_OPENROUTER);
  if (code != 200) { err = "OpenRouter HTTP " + String(code) + ": " + body.substring(0, 160); return code; }
  JsonDocument filter;
  filter["choices"][0]["message"]["content"] = true;
  filter["usage"]["cost"] = true;
  JsonDocument res;
  if (deserializeJson(res, body, DeserializationOption::Filter(filter))) { err = "Could not read OpenRouter's answer"; return -2; }
  answer = cleanAnswer(res["choices"][0]["message"]["content"] | "");
  cost = res["usage"]["cost"] | 0.0f;
  return 200;
}

static String webSearch(const String &query) {
  if (!query.length()) return errorJson("Empty search query.");
  JsonDocument out;
  String answer, err;
  if (searchGoogle(query, answer, err) == 200) {
    out["source"] = "Google Search";
  } else {
    Serial.printf("  [search] Google failed: %s\n", err.c_str());
    String err2;
    float cost = 0;
    if (!SEARCH_FALLBACK_OPENROUTER) return errorJson("Web search failed. " + err);
    if (searchOpenRouter(query, answer, err2, cost) != 200) return errorJson("Web search failed. " + err + " / " + err2);
    Serial.println("  [search] answered through OpenRouter instead");
    out["source"] = "web search via OpenRouter";
    out["search_cost_usd"] = cost;
  }
  out["answer"] = answer.length() ? answer : String("No answer found.");
  String s;
  serializeJson(out, s);
  return s;
}

// What the screen shows while a tool runs.
void toolLabel(const String &name, const String &args, String &title, String &detail, bool &isSearch) {
  JsonDocument a;
  deserializeJson(a, args);
  isSearch = false;
  if (name == "get_weather") {
    int d = a["days_ahead"] | 0;
    title = "WEATHER";
    detail = String((const char *)(a["city"] | "")) + ", " +
             (d == 0 ? String("today") : d == 1 ? String("tomorrow") : "in " + String(d) + " days");
  } else if (name == "web_search") {
    title = "SEARCH"; detail = a["query"] | ""; isSearch = true;
  } else if (name == "set_timer") {
    title = "TIMER"; detail = String((const char *)(a["label"] | "timer")) + " " + duration(a["seconds"] | 0L);
  } else if (name == "set_volume" || name == "change_volume") {
    title = "VOLUME"; detail = name == "set_volume" ? "to " + String(a["percent"] | 0) + "%" : String((const char *)(a["direction"] | "up"));
  } else if (name == "set_voice") {
    title = "VOICE"; detail = a["voice"] | "";
  } else if (name == "get_device_status") {
    title = "STATUS"; detail = "Checking Wi-Fi and memory";
  } else if (name == "get_usage") {
    title = "CREDIT"; detail = "Asking OpenRouter";
  } else if (name == "end_conversation") {
    title = "BYE"; detail = "Going back to sleep";
  } else if (name == "forget_conversation") {
    title = "MEMORY"; detail = "Forgetting the conversation";
  } else {
    title = "TOOL"; detail = name;
  }
  detail.toUpperCase();
}

// ------------------------------------------------------------ dispatcher ----
String runTool(const String &name, const String &args) {
  JsonDocument a;
  if (args.length() && deserializeJson(a, args)) return errorJson("Arguments were not valid JSON.");

  if (name == "set_volume") return setVolume(a["percent"] | volumePercent);
  if (name == "change_volume") {
    int step = a["amount"] | 10;
    const char *dir = a["direction"] | "up";
    return setVolume(volumePercent + (strcmp(dir, "down") == 0 ? -step : step));
  }
  if (name == "end_conversation") {
    endConversationRequested = true;
    return "{\"ok\":true}";
  }
  if (name == "forget_conversation") {
    clearHistory();
    forgetRequested = true;
    return "{\"ok\":true,\"note\":\"Conversation history erased.\"}";
  }
  if (name == "get_device_status") return deviceStatus();
  if (name == "get_usage") return getUsage();
  if (name == "get_weather") return getWeather(a["city"] | "", a["days_ahead"] | 0);
  if (name == "web_search") return webSearch(a["query"] | "");
  if (name == "set_timer") return setTimer(a["seconds"] | 0L, a["label"] | "");
  if (name == "set_voice") return setVoice(a["voice"] | "");
  return errorJson("Unknown tool " + name);
}
