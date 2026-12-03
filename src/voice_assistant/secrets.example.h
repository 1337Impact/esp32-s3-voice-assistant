// Copy this file to "secrets.h" in the same folder and fill in your values.
// secrets.h is ignored by git, so your key never ends up in a commit.
//
// Tip: create a separate OpenRouter key just for this device and give it a
// low credit limit (openrouter.ai -> Keys). If the board is ever lost, your
// main key stays safe.
#pragma once

#define WIFI_SSID          "your-wifi-name"
#define WIFI_PASSWORD      "your-wifi-password"
#define OPENROUTER_API_KEY "sk-or-v1-..."

// Optional: Google AI Studio key (aistudio.google.com > Get API key) for the web_search
// tool. Google Search grounding needs billing enabled on the key's project. Without this
// line, web search goes through OpenRouter.
#define GEMINI_API_KEY     "AIza..."
