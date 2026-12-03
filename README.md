---
name: Cloud voice assistant
status: building
summary: ESP32-S3 push-to-talk assistant. Records your voice with an INMP441, sends it to OpenRouter's openai/gpt-audio-mini, and streams the spoken reply to a MAX98357A and speaker. Remembers the conversation and can call tools (volume, voice, timers, weather, web search, status, usage).
tags: [voice, audio, i2s, openrouter, llm]
components:
  - id: esp32-s3-devkitc-1-n16r8
    qty: 1
  - id: inmp441
    qty: 1
  - id: max98357a
    qty: 1
  - id: speaker-3525-4ohm-3w
    qty: 1
  - id: breadboard-mb102
    qty: 1
  - id: dupont-wires-10cm
    qty: 15
  - id: power-bank-10000mah
    qty: 1
  - id: heat-shrink-kit
    qty: 2
  - id: oled-096-ssd1306
    qty: 1
to_buy:
  - "Optional: a momentary push button to replace the BOOT button as push-to-talk"
  - "Optional: bulk electrolytic capacitor for the amp supply, 100-470 uF / 10 V or higher, plus a 100 nF ceramic"
---

## Goal

A simple voice assistant you can talk to:

1. Say **"Hi ESP"** (or tap BOOT), then ask your question. It stops recording after 0.8 s of silence.
2. The ESP32-S3 sends the clip to OpenRouter (`openai/gpt-audio-mini`) in a single HTTPS request.
3. The model answers with speech, streamed back as 24 kHz PCM, and the S3 plays it while it is
   still arriving. The reply's text prints on the serial monitor.

One model does listening, thinking and speaking, so there is no separate speech-to-text or
text-to-speech service. It is not a "realtime" (live, interruptible) session: each question is one
request. Press BOOT during a reply to stop it.

## Hands-free conversation

```
 SLEEPING --"Hi ESP" / tap BOOT--> LISTENING --0.8 s silence--> THINKING --> SPEAKING
    ^                                  ^                                        |
    |                                  +---- you start talking <-- FOLLOW-UP <--+
    +--------- nobody speaks for 8 s (12 s after a question): falling chime ---+
```

- Wake word: Espressif ESP-SR WakeNet9 `wn9_hiesp` ("Hi ESP"), running on the S3 from the
  `model` flash partition. Nothing leaves the board until it hears it. Rising chime on wake.
- Speech/silence: ESP-SR's audio front end with WebRTC VAD (mode 3). At least 0.3 s of voice
  counts as speech; 0.8 s of silence ends the question; 0.25 s of audio before the speech is kept.
- Follow-up: after each reply it waits 0.3 s (so it doesn't hear its own voice), then listens
  8 s (12 s if the reply ended with "?") for you to carry on without "Hi ESP". The screen shows
  a "GO AHEAD" countdown and the LED is dim blue.
- `end_conversation` tool: the model calls it, silently, for "bye / thanks, that's all" or when the
  clip is only background noise, TV or other people talking. The board then chimes and sleeps.
- BOOT: tap while sleeping to talk without the wake word; press during a reply to stop it;
  press while it's waiting for a follow-up to end the conversation.
- Memory: the conversation is kept for 5 minutes after it goes to sleep, then cleared.
- Detection is paused while it speaks (no echo cancellation), so you can't interrupt by voice.
- Timers only ring between conversations.

It remembers the last 6 exchanges (up to 60 s of your past questions are re-sent with each
new one), and it can call tools that run on the board.

## Tools

Defined in [src/voice_assistant/tools.ino](src/voice_assistant/tools.ino). When the model calls one,
the board runs it, sends the JSON result back, and the model speaks the answer (one extra
round trip on the same connection).

| Tool | Try saying | What it does |
|---|---|---|
| `set_volume(percent)` | "Set the volume to 50" | 10–100 %, no mute; saved in flash |
| `change_volume(direction, amount)` | "A bit louder", "much quieter" | relative step, default 10 points |
| `forget_conversation()` | "Forget what we talked about" | clears the remembered exchanges |
| `get_device_status()` | "How's your Wi-Fi?" | network, signal, IP, uptime, memory, volume, voice, timers |
| `get_usage()` | "How much credit have I used?" | OpenRouter `GET /api/v1/key` (free): usage and limit in USD |
| `get_weather(city, days_ahead)` | "What will the weather be tomorrow in Paris?" | Open-Meteo, no key: city search, then current + daily forecast up to 15 days |
| `web_search(query)` | "Who won the last Formula 1 race?" | Google API directly: `gemini-flash-lite-latest` (now gemini-3.5-flash-lite) with Google Search grounding, key `GEMINI_API_KEY` in `secrets.h`. If Google refuses, falls back to `google/gemini-3.5-flash-lite` on OpenRouter with its `openrouter:web_search` tool (Parallel, fast mode, 3 results) — switch off with `SEARCH_FALLBACK_OPENROUTER` |
| `set_timer(seconds, label)` | "Set a pasta timer for 9 minutes" | up to 5 timers; chimes, then the model announces it |
| `set_voice(voice)` | "Which voices do you have?", "Switch to cedar" | 13 voices (alloy, ash, ballad, cedar, coral, echo, fable, marin, nova, onyx, sage, shimmer, verse); saved in flash |

The system prompt also gives the model the local date and time (NTP, with the UTC offset for
`TIMEZONE` looked up from Open-Meteo), the current voice and volume, and the voice list.

**Board sharing:** the only ESP32-S3 is also used by the [ESP32-S3 USB webcam](https://github.com/1337Impact/esp32-s3-uvc-webcam)
project. Pause one to build the other.

## Wiring

Interactive diagram: [docs/wiring.html](docs/wiring.html) (hover a row to trace the wire).

All wires go to the left header (J1) of the DevKitC-1.

| Part pin | ESP32-S3 | Notes |
|---|---|---|
| INMP441 VDD | 3V3 | 3.3 V only, never 5 V |
| INMP441 GND | GND | |
| INMP441 SCK | GPIO4 | I2S bit clock |
| INMP441 WS | GPIO5 | I2S word select |
| INMP441 SD | GPIO6 | audio data from the mic |
| INMP441 L/R | GND | left channel |
| MAX98357A VIN | 5V | USB 5 V gives the most volume |
| MAX98357A GND | GND | |
| MAX98357A DIN | GPIO7 | audio data to the amp |
| MAX98357A BCLK | GPIO15 | I2S bit clock |
| MAX98357A LRC | GPIO16 | I2S word select |
| MAX98357A SD | GPIO17 | low = amp off between replies (no idle hiss) |
| MAX98357A GAIN | not connected | 9 dB default |
| Speaker red / black | amp + / − | cut the 1.25 mm plug, strip, screw or solder; heat-shrink solder joints |
| Talk / stop | GPIO0 (BOOT button) | onboard, no wiring; tap to talk without the wake word |
| Status light | GPIO48 (RGB LED) | onboard |
| OLED VCC | 3V3 (second 3V3 pin) | 3.3 V keeps the module's I2C pull-ups safe for the S3 |
| OLED GND | GND | |
| OLED SDA | GPIO8 | I2C data, 400 kHz, address 0x3C |
| OLED SCL | GPIO9 | I2C clock |

Pins avoided: 35–37 (octal PSRAM), 19/20 (native USB), 3/45/46 (strapping), 43/44 (serial).

## Software

Code: [src/voice_assistant/voice_assistant.ino](src/voice_assistant/voice_assistant.ino), an Arduino sketch.

1. Copy `src/voice_assistant/secrets.example.h` to `secrets.h` and fill in Wi-Fi and the
   OpenRouter key. `secrets.h` is git-ignored. Use a separate key for this device with a low
   credit limit.
2. Arduino IDE with the esp32 core 3.x. Board `ESP32S3 Dev Module`, PSRAM `OPI PSRAM`,
   Flash Size `16MB`, Partition Scheme **`ESP SR 16M (3MB APP/7MB SPIFFS/2.9MB MODEL)`**. That
   scheme also flashes the wake word model (`srmodels.bin`).
3. Upload and open the serial monitor at 115200.

Command-line build:

```bash
arduino-cli compile --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=esp_sr_16" projects/voice-assistant/src/voice_assistant
```

How it works:

- **Recording:** [ear.ino](src/voice_assistant/ear.ino) owns the mic: I2S at 16 kHz, 32-bit slots,
  left channel. Each 24-bit sample has its DC offset removed and gets ×16 gain, then goes into
  ESP-SR's audio front end. The front end's output is captured into PSRAM while a question is being
  asked (up to 15 s of speech). Quiet clips get up to 4× extra gain.
- **Request:** `POST https://openrouter.ai/api/v1/chat/completions` with `modalities: ["text","audio"]`,
  `audio: {voice: "alloy", format: "pcm16"}`, `stream: true`, and the clip as an `input_audio` WAV
  part. The base64 is streamed out in pieces, so the clip never sits in RAM twice.
- **Latency:** the TLS handshake starts in a background task as soon as speech is detected, so it
  is done by the time you stop talking.
- **Reply:** the server-sent events are parsed line by line. `delta.audio.data` is base64-decoded
  into a 512 KB PSRAM stream buffer; a playback task starts the speaker after 250 ms of audio and
  writes it to the amp as stereo. `delta.audio.transcript` is printed.
- **TLS:** verified with the root-certificate bundle built into the ESP32 core.

Settings at the top of `voice_assistant.ino`: `DEFAULT_VOICE`, `DEFAULT_VOLUME_PERCENT`,
`TIMEZONE`, `SEARCH_MODEL`, `MIC_GAIN`, `MAX_RECORD_S`, `MAX_HISTORY_TURNS`,
`MAX_HISTORY_AUDIO_S`, and for hands-free mode `END_SILENCE_MS`, `WAKE_WAIT_MS`, `FOLLOWUP_MS`,
`FOLLOWUP_QUESTION_MS`, `MEMORY_AFTER_SLEEP_MS` (and `MIN_SPEECH_MS` in `ear.ino`). The system prompt is built in `buildSystemPrompt()` in `tools.ino`.
Volume and voice changed by voice are kept in flash and override the defaults.

Status light: off = waiting for "Hi ESP", blue = listening, dim blue = waiting for a follow-up, yellow = thinking, green = speaking, red = error,
purple blinking = joining Wi-Fi.

## Cost

`openai/gpt-audio-mini` on OpenRouter (2026-11-29): $0.60 per million input tokens (audio and
text), $2.40 per million output tokens. A short question and reply should cost well under a tenth
of a cent; check the OpenRouter activity page after the first few to see the real figure.

## Open questions

- **Not yet tested on hardware or against the live API.** The sketch compiles (Arduino-ESP32
  3.3.7), but the request shape is from OpenRouter's docs, not a real run.
- **Reply sample rate:** OpenRouter's docs don't state it; OpenAI's pcm16 is 24 kHz mono. If the
  voice sounds too fast or slow, change `SPK_RATE`.
- **Mic level:** `MIC_GAIN` of 16 is a guess for speaking at arm's length.
- **No conversation memory yet:** each question is answered on its own.
- **Speaker volume / hum:** is 9 dB gain from USB 5 V loud enough, and is the bulk capacitor needed?
- **Power bank auto-off:** some banks shut off at low draw; check it stays on with an idle S3.

## Screen

0.96" 128×64 OLED, drawn by [src/voice_assistant/display.ino](src/voice_assistant/display.ino)
(U8g2 library) in its own FreeRTOS task about 10 times a second, so it keeps animating while
the main code records, streams or runs a tool. Design: [docs/screen-mockup.html](docs/screen-mockup.html).
If no OLED answers at 0x3C at start-up, the screen code switches itself off and nothing else changes.

- Status bar on every screen: Wi-Fi bars, current step (or the voice name while speaking), volume.
- Screens: start-up, idle clock (with the soonest timer on the bottom line), listening (live mic
  meter and time used), thinking (KB sent, turns remembered), tool running (which tool and what for),
  speaking (words appear at speaking pace), weather card while a weather answer plays, volume
  change, timer set, timer done (flashing), error (plain-language reason).
- Burn-in care: dims after 1 minute idle, turns off after 5 minutes (stays dimmed while a timer
  runs), clock shifts by a pixel every few minutes, lower brightness 22:00–07:00.
- Needs the U8g2 library (installed: 2.35.30).

## Log

- 2026-11-28 — Project created (planning) as a local assistant on the ROCK 5C.
- 2026-11-29 — Switched to the cloud: OpenRouter `openai/gpt-audio-mini` does speech in and
  speech out. The ROCK 5C, OLED, AHT30 and the relay stage were dropped. Wrote the firmware
  (compiles) and the wiring page.
- 2026-11-29 — Wired up and flashed `src/hw_test` over the UART port (WCH CH343, shows as
  `/dev/cu.usbmodem…`; build with `CDCOnBoot=default`). Wi-Fi on the iPhone hotspot: PASS,
  −59 dBm. HTTPS to openrouter.ai with certificate check: PASS (handshake ~1.3–1.4 s). API key
  accepted, $2 limit, $0 used. Mic is producing audio: meter moved between about −49 and
  −30 dBFS. Speaker beeps and BOOT record/playback confirmed by ear: all hardware works.
- 2026-11-29 — First real conversations work. Fixed: `NetworkClientSecure::stop()` wipes the
  certificate bundle, so every connect after the first failed; the bundle is now re-attached
  before each connect. Fixed the mic DC filter restarting at zero (spike at the start of every
  clip). Replies were a bit quiet: `VOLUME` raised from 0.6 to 1.4 with a soft limiter. More
  volume in hardware: MAX98357A GAIN pin to GND = 12 dB, through 100 kΩ to GND = 15 dB.
- 2026-11-29 — Added conversation memory and nine tools (see *Tools*). Checked the formats
  against the live API first: tool calls stream as `delta.tool_calls` fragments with no audio,
  the follow-up with the tool result is spoken; gpt-audio-mini has 13 voices; web search via
  the `openrouter:web_search` server tool works on chat completions. Needs the ArduinoJson 7
  library. Sketch split into `voice_assistant.ino`, `tools.ino` and `types.h`. Compiles; not
  yet tested on the board.
- 2026-11-29 — Speed test (`bench/provider_speed.py`, 5 runs each): gemini-3.5-flash-lite through
  OpenRouter and through the Google API directly were tied within noise (TTFT 0.88 vs 0.80 s,
  ~200 tok/s overall); OpenRouter routed to Google AI Studio itself. Google no longer offers
  gemini-2.5-flash-lite to new keys. web_search moved to the Google API with
  `gemini-flash-lite-latest` + Google Search grounding, with OpenRouter as fallback. **Open:**
  this Gemini key gets HTTP 429 (quota) on Search grounding while plain requests work, so
  until billing/quota is enabled on its Google project, searches go through the fallback.
- 2026-12-01 — Hands-free mode: "Hi ESP" wake word (ESP-SR WakeNet9, on the board), voice
  activity detection ends each question, an 8 s follow-up window after each reply (12 s after a
  question), an `end_conversation` tool, wake/sleep chimes, and a follow-up countdown on the
  screen. Needs the `esp_sr_16` partition scheme. Compiles (1.65 MB); not yet tested on the board.
