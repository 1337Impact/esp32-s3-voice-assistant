// The "ear": microphone + Espressif's speech front end (ESP-SR AFE).
// It listens all the time for the wake word "Hi ESP" and, while a question is being
// captured, tells speech from silence (WebRTC voice activity detection).
#pragma once
#include <Arduino.h>
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "esp_vad.h"
#include "esp_wn_iface.h"
#include "model_path.h"

bool earBegin(int16_t *recBuf, size_t recCapSamples);  // loads the models, starts the mic tasks
void earWakeword(bool on);       // listen for "Hi ESP" (off during a conversation)
bool earTakeWake();              // true once after "Hi ESP" was heard
void earRecStart(uint32_t ignoreMs);  // start capturing a question; nothing counts as speech for ignoreMs
void earRecStop();
size_t earRecSamples();          // samples captured so far
int32_t earSpeechStart();        // sample index where real speech began, -1 if none yet
uint32_t earSilenceMs();         // silence since the last speech, in ms
float earNoiseFloorDb();         // background noise level, dBFS
