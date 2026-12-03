// Microphone + wake word + voice activity detection, using Espressif's ESP-SR audio
// front end (AFE) with the "Hi ESP" WakeNet model from the "model" flash partition.
//
// Two tasks:
//   feed  (core 0): reads the INMP441, removes DC, applies MIC_GAIN, feeds the AFE.
//   fetch (core 1): gets the AFE results: wake word, speech/silence, and the audio itself.
//                   While a question is being captured it appends that audio to recBuf
//                   and tracks where speech started and how long the silence has lasted.
//
// Needs the "ESP SR 16M" partition scheme (Tools > Partition Scheme), which also flashes
// srmodels.bin. The sketch includes <ESP_SR.h> only so the build copies that file.

static const uint32_t MIN_SPEECH_MS   = 300;  // this much voice counts as someone talking to it
static const uint32_t RESET_GAP_MS    = 300;  // a shorter blip than MIN_SPEECH_MS is forgotten after this
static const float    SPEECH_ABOVE_DB = 8;    // speech must be this much louder than the room's background noise

static const esp_afe_sr_iface_t *afe = nullptr;
static esp_afe_sr_data_t *afeData = nullptr;
static int feedChunk = 512, fetchChunk = 512;

static volatile bool wakeOn = true;
static volatile bool wakeFlag = false;

static int16_t *earBuf = nullptr;
static size_t earCap = 0;
static volatile bool recOn = false;
static volatile size_t recCount = 0;
static volatile int32_t speechStartIdx = -1;
static volatile uint32_t silenceMs = 0;
static int32_t candidateIdx = -1;
static uint32_t speechRunMs = 0;
static volatile uint32_t ignoreUntil = 0;  // until then nothing counts as speech (wake chime, end of "Hi ESP")
static int32_t ignoreEndIdx = -1;          // sample index where listening really started
static volatile float floorDb = -50;       // background noise level, tracked all the time
static volatile float lastDb = -90;

static void earFeedTask(void *) {
  int32_t *raw = (int32_t *)heap_caps_malloc(feedChunk * 4, MALLOC_CAP_INTERNAL);
  int16_t *pcm = (int16_t *)heap_caps_malloc(feedChunk * 2, MALLOC_CAP_INTERNAL);
  float prevX = 0, prevY = 0;
  for (;;) {
    size_t got = micI2S.readBytes((char *)raw, feedChunk * 4) / 4;
    if (got < (size_t)feedChunk) { delay(5); continue; }
    for (int i = 0; i < feedChunk; i++) {
      float x = (float)(raw[i] >> 8);         // 24-bit sample
      float y = x - prevX + 0.995f * prevY;    // remove DC offset
      prevX = x; prevY = y;
      float v = y * MIC_GAIN / 256.0f;         // 24 -> 16 bit, plus gain
      pcm[i] = (int16_t)constrain(v, -32768.0f, 32767.0f);
    }
    afe->feed(afeData, pcm);
  }
}

static void earFetchTask(void *) {
  const uint32_t chunkMs = fetchChunk * 1000 / MIC_RATE;
  for (;;) {
    afe_fetch_result_t *res = afe->fetch(afeData);
    if (!res || res->ret_value == ESP_FAIL) continue;

    if (wakeOn && res->wakeup_state == WAKENET_DETECTED) wakeFlag = true;

    int n = res->data_size / 2;
    double sum = 0;
    for (int i = 0; i < n; i++) sum += (double)res->data[i] * res->data[i];
    float rms = sqrt(sum / max(1, n));
    float db = rms > 1 ? 20 * log10f(rms / 32768.0f) : -90;
    lastDb = db;
    // Noise floor: follows quiet moments at once, rises slowly (about 0.6 dB/s) otherwise.
    floorDb = db < floorDb ? db : floorDb + 0.02f;
    if (!recOn) continue;

    bool ignoring = (int32_t)(millis() - ignoreUntil) < 0;
    bool speech = !ignoring && res->vad_state == VAD_SPEECH && db > floorDb + SPEECH_ABOVE_DB;
    size_t before = recCount;
    size_t c = min((size_t)n, earCap - before);
    if (c) {
      memcpy(earBuf + before, res->data, c * 2);
      recCount = before + c;
    }

    // Level for the screen's meter: -60..0 dBFS -> 0..1
    float lvl = (db + 60) / 60;
    lvl = constrain(lvl, 0.0f, 1.0f);
    if (lvl > uiMicLevel) uiMicLevel = lvl;

    if (ignoring) continue;
    if (ignoreEndIdx < 0) ignoreEndIdx = before;

    if (speech) {
      silenceMs = 0;
      if (candidateIdx < 0) candidateIdx = before;
      speechRunMs += chunkMs;
      if (speechStartIdx < 0 && speechRunMs >= MIN_SPEECH_MS) {
        // Already talking when listening began ("Hi ESP, what's..." in one go): keep it all.
        speechStartIdx = candidateIdx == ignoreEndIdx ? 0 : candidateIdx;
      }
    } else {
      silenceMs += chunkMs;
      if (speechStartIdx < 0 && silenceMs >= RESET_GAP_MS) { candidateIdx = -1; speechRunMs = 0; }
    }
  }
}

bool earBegin(int16_t *recBuf, size_t recCapSamples) {
  earBuf = recBuf;
  earCap = recCapSamples;
  srmodel_list_t *models = esp_srmodel_init("model");
  if (!models) {
    Serial.println("No speech models in flash. Use the \"ESP SR 16M\" partition scheme.");
    return false;
  }
  afe_config_t *cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (!cfg) return false;
  cfg->aec_init = false;          // no echo reference: detection is paused while it speaks instead
  cfg->se_init = false;           // one microphone
  cfg->ns_init = false;
  cfg->agc_init = false;
  cfg->vad_init = true;
  cfg->vad_mode = VAD_MODE_3;     // fairly strict, ignores most background noise
  cfg->vad_min_speech_ms = 128;
  cfg->vad_min_noise_ms = 256;
  cfg->wakenet_init = true;
  cfg->wakenet_mode = DET_MODE_90;
  cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
  Serial.printf("Wake word model: %s, VAD: %s\n", cfg->wakenet_model_name ? cfg->wakenet_model_name : "none",
                cfg->vad_model_name ? cfg->vad_model_name : "WebRTC");
  afe = esp_afe_handle_from_config(cfg);
  afeData = afe ? afe->create_from_config(cfg) : nullptr;
  afe_config_free(cfg);
  if (!afeData) {
    Serial.println("Could not start the speech front end");
    return false;
  }
  feedChunk = afe->get_feed_chunksize(afeData);
  fetchChunk = afe->get_fetch_chunksize(afeData);
  xTaskCreatePinnedToCore(earFeedTask, "ear feed", 4096, nullptr, 5, nullptr, 0);
  xTaskCreatePinnedToCore(earFetchTask, "ear fetch", 8192, nullptr, 5, nullptr, 1);
  Serial.printf("Listening for \"Hi ESP\" (%d-sample chunks)\n", fetchChunk);
  return true;
}

void earWakeword(bool on) {
  if (!afe) return;
  if (on && !wakeOn) afe->enable_wakenet(afeData);
  if (!on && wakeOn) afe->disable_wakenet(afeData);
  wakeOn = on;
  wakeFlag = false;
}

bool earTakeWake() {
  if (!wakeFlag) return false;
  wakeFlag = false;
  return true;
}

void earRecStart(uint32_t ignoreMs) {
  recOn = false;
  delay(40);  // let the fetch task finish the chunk it is on
  recCount = 0;
  speechStartIdx = -1;
  candidateIdx = -1;
  speechRunMs = 0;
  silenceMs = 0;
  ignoreEndIdx = ignoreMs ? -1 : 0;
  ignoreUntil = millis() + ignoreMs;
  recOn = true;
}

void earRecStop() {
  recOn = false;
  delay(40);
}

size_t earRecSamples() { return recCount; }
int32_t earSpeechStart() { return speechStartIdx; }
uint32_t earSilenceMs() { return silenceMs; }
float earNoiseFloorDb() { return floorDb; }
