// Screen API. The 0.96" OLED is drawn by its own task (display.ino); the rest of the
// firmware only tells it what is happening through these calls.
#pragma once
#include <Arduino.h>

enum UiMode : uint8_t { UI_BOOT, UI_IDLE, UI_LISTEN, UI_THINK, UI_TOOL };

// Updated from the audio code, read by the screen task.
extern volatile float uiMicLevel;          // 0..1, loudest mic block since the last frame
extern volatile uint32_t uiPlayedBytes;    // reply audio played so far (24 kHz mono PCM16)
extern volatile uint32_t uiReceivedBytes;  // reply audio received so far
extern volatile bool uiSpeaking;           // the speaker is playing

void uiBegin();                                      // finds the OLED and starts the screen task
bool uiPresent();
void uiMode(UiMode m);
void uiBoot(const char *item, const String &state);  // a line on the start-up screen
void uiListen(float seconds);
void uiListenWaiting(bool waiting, uint32_t endMs, uint32_t windowMs);  // countdown before speech starts
void uiThink(uint32_t sentBytes, int remembered);
void uiTool(const String &title, const String &detail, bool isSearch);
void uiNewReply();                                   // a new answer starts: clear text and cards
void uiTranscript(const String &escapedPiece);       // more of the spoken answer (JSON-escaped)
void uiWeather(const String &city, const String &isoDate, int code, float high, float low,
               int rainPct, float wind);
void uiVolumeChanged();
void uiSetVoice(const String &voice);
void uiTimerSet(const String &label, uint32_t seconds, uint32_t endMs);
void uiNextTimer(bool active, const String &label, uint32_t endMs);  // soonest running timer
void uiRing(const String &label, uint32_t seconds);
void uiRingEnd();
void uiError(const String &title, const String &detail);
