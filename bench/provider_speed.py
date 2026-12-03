#!/usr/bin/env python3
"""Compare the speed of the same Gemini model through OpenRouter and through Google AI Studio.

For each provider it streams the same prompt several times and measures:
  - time to first token (TTFT): request sent -> first text arrives (includes the TLS handshake,
    like the ESP32 pays on every new connection)
  - output tokens/s while generating: output tokens / (last text - first text)
  - overall tokens/s: output tokens / total request time
Runs alternate between providers (A, B, A, B ...) so a slow minute on the network hits both.

Keys (never printed):
  OPENROUTER_API_KEY  env var, else read from ../src/voice_assistant/secrets.h
  GEMINI_API_KEY      env var, else read from .env next to this script (GEMINI_API_KEY=...)

Examples:
  python3 provider_speed.py                      # 5 runs each, gemini-2.5-flash-lite
  python3 provider_speed.py --runs 10 --max-tokens 800
  python3 provider_speed.py --only openrouter    # test one side
  python3 provider_speed.py --gemini-model gemini-3.1-flash-lite --openrouter-model google/gemini-3.1-flash-lite
  python3 provider_speed.py --pin-ai-studio      # make OpenRouter route to Google AI Studio only

Standard library only.
"""
import argparse
import json
import os
import re
import statistics
import sys
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
SECRETS_H = os.path.join(HERE, "..", "src", "voice_assistant", "secrets.h")
DOTENV = os.path.join(HERE, ".env")

DEFAULT_PROMPT = (
    "Explain how a MEMS microphone, an I2S bus and a class-D amplifier work together in a small "
    "voice assistant. Write about 400 words in plain paragraphs."
)
SYSTEM = "You are a helpful assistant. Answer in plain text without markdown."


# ----------------------------------------------------------------- keys ----
def openrouter_key():
    if os.environ.get("OPENROUTER_API_KEY"):
        return os.environ["OPENROUTER_API_KEY"]
    try:
        m = re.search(r'OPENROUTER_API_KEY\s+"([^"]+)"', open(SECRETS_H).read())
        if m:
            return m.group(1)
    except OSError:
        pass
    sys.exit("No OpenRouter key: set OPENROUTER_API_KEY or fill in src/voice_assistant/secrets.h")


def gemini_key():
    if os.environ.get("GEMINI_API_KEY"):
        return os.environ["GEMINI_API_KEY"]
    try:
        for line in open(DOTENV):
            k, _, v = line.strip().partition("=")
            if k.strip() == "GEMINI_API_KEY" and v.strip():
                return v.strip().strip('"').strip("'")
    except OSError:
        pass
    sys.exit(f"No Gemini key: set GEMINI_API_KEY or put GEMINI_API_KEY=... in {DOTENV}")


# ------------------------------------------------------------- streaming ----
def stream_sse(url, headers, body, on_event, timeout=120):
    """POSTs body and calls on_event(dict) for each SSE data line. Returns (t_start, t_end)."""
    req = urllib.request.Request(url, data=json.dumps(body).encode(), method="POST",
                                 headers={"Content-Type": "application/json", **headers})
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            for raw in r:
                line = raw.decode("utf-8", "replace").strip()
                if not line.startswith("data:"):
                    continue
                payload = line[5:].strip()
                if payload == "[DONE]":
                    break
                on_event(json.loads(payload))
    except urllib.error.HTTPError as e:
        raise RuntimeError(f"HTTP {e.code}: {e.read().decode('utf-8', 'replace')[:300]}") from None
    return t0, time.perf_counter()


class Run:
    def __init__(self):
        self.t_first = None
        self.t_last = None
        self.text = []
        self.chunks = 0
        self.out_tokens = None
        self.thinking_tokens = 0
        self.routed_to = ""

    def got_text(self, s):
        if not s:
            return
        now = time.perf_counter()
        if self.t_first is None:
            self.t_first = now
        self.t_last = now
        self.text.append(s)
        self.chunks += 1


def run_openrouter(args, key):
    run = Run()
    body = {
        "model": args.openrouter_model,
        "stream": True,
        "max_tokens": args.max_tokens,
        "temperature": 0.7,
        "messages": [{"role": "system", "content": SYSTEM}, {"role": "user", "content": args.prompt}],
    }
    if args.pin_ai_studio:
        body["provider"] = {"order": ["google-ai-studio"], "allow_fallbacks": False}

    def on_event(ev):
        if "error" in ev:
            raise RuntimeError(json.dumps(ev["error"])[:300])
        run.routed_to = ev.get("provider") or run.routed_to
        for ch in ev.get("choices", []):
            run.got_text((ch.get("delta") or {}).get("content") or "")
        u = ev.get("usage")
        if u:
            run.out_tokens = u.get("completion_tokens")
            run.thinking_tokens = (u.get("completion_tokens_details") or {}).get("reasoning_tokens") or 0

    t0, t1 = stream_sse("https://openrouter.ai/api/v1/chat/completions",
                        {"Authorization": "Bearer " + key, "X-Title": "provider speed test"}, body, on_event)
    return finish(run, t0, t1)


def run_gemini(args, key):
    run = Run()
    run.routed_to = "Google AI Studio"
    body = {
        "systemInstruction": {"parts": [{"text": SYSTEM}]},
        "contents": [{"role": "user", "parts": [{"text": args.prompt}]}],
        "generationConfig": {"maxOutputTokens": args.max_tokens, "temperature": 0.7},
    }

    def on_event(ev):
        if "error" in ev:
            raise RuntimeError(json.dumps(ev["error"])[:300])
        for cand in ev.get("candidates", []):
            for part in (cand.get("content") or {}).get("parts", []):
                if not part.get("thought"):
                    run.got_text(part.get("text") or "")
        u = ev.get("usageMetadata")
        if u:
            run.out_tokens = u.get("candidatesTokenCount", run.out_tokens)
            run.thinking_tokens = u.get("thoughtsTokenCount", 0) or 0

    url = (f"https://generativelanguage.googleapis.com/v1beta/models/{args.gemini_model}"
           ":streamGenerateContent?alt=sse")
    t0, t1 = stream_sse(url, {"x-goog-api-key": key}, body, on_event)
    return finish(run, t0, t1)


def finish(run, t0, t1):
    text = "".join(run.text)
    estimated = run.out_tokens is None
    tokens = run.out_tokens if not estimated else max(1, len(text) // 4)
    if run.t_first is None:
        raise RuntimeError("no text came back")
    gen_time = run.t_last - run.t_first
    return {
        "ttft": run.t_first - t0,
        "total": t1 - t0,
        "tokens": tokens,
        "estimated": estimated,
        "thinking": run.thinking_tokens,
        "chunks": run.chunks,
        # with only one or two chunks the generation window is too short to measure
        "gen_tps": tokens / gen_time if run.chunks > 2 and gen_time > 0.05 else None,
        "overall_tps": tokens / (t1 - t0),
        "routed_to": run.routed_to,
    }


# ------------------------------------------------------------------ main ----
def summarise(name, results):
    def med(key):
        vals = [r[key] for r in results if r[key] is not None]
        return statistics.median(vals) if vals else None

    def fmt(v, unit, digits=0):
        return "-" if v is None else f"{v:.{digits}f}{unit}"

    routed = sorted({r["routed_to"] for r in results if r["routed_to"]})
    print(f"  {name:<11} TTFT {fmt(med('ttft'), ' s', 2):>8}   generating {fmt(med('gen_tps'), ' tok/s'):>11}"
          f"   overall {fmt(med('overall_tps'), ' tok/s'):>11}   total {fmt(med('total'), ' s', 2):>7}"
          f"   ({len(results)} runs{', served by ' + ', '.join(routed) if routed else ''})")
    return {k: med(k) for k in ("ttft", "gen_tps", "overall_tps", "total")}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--runs", type=int, default=5, help="measured runs per provider (default 5)")
    p.add_argument("--max-tokens", type=int, default=600)
    p.add_argument("--prompt", default=DEFAULT_PROMPT)
    p.add_argument("--openrouter-model", default="google/gemini-2.5-flash-lite")
    p.add_argument("--gemini-model", default="gemini-2.5-flash-lite")
    p.add_argument("--only", choices=["openrouter", "gemini"])
    p.add_argument("--pin-ai-studio", action="store_true",
                   help="make OpenRouter use Google AI Studio as its upstream (no fallback)")
    args = p.parse_args()

    providers = []
    if args.only != "gemini":
        providers.append(("OpenRouter", run_openrouter, openrouter_key()))
    if args.only != "openrouter":
        providers.append(("Google API", run_gemini, gemini_key()))

    print(f"Model: {args.openrouter_model} (OpenRouter) vs {args.gemini_model} (Google AI Studio)")
    print(f"{args.runs} runs each after one warm-up, max {args.max_tokens} output tokens, alternating providers\n")

    results = {name: [] for name, _, _ in providers}
    dropped = set()
    for i in range(args.runs + 1):
        for name, fn, key in providers:
            if name in dropped:
                continue
            try:
                r = fn(args, key)
            except Exception as e:  # keep going; report the failure
                print(f"  run {i:>2} {name:<11} FAILED: {e}")
                if i == 0:
                    print(f"           {name} failed its warm-up, so it is left out of this test.")
                    dropped.add(name)
                continue
            tag = "warm-up" if i == 0 else f"run {i:>2}"
            gen = f"{r['gen_tps']:.0f}" if r["gen_tps"] else "-"
            print(f"  {tag:<7} {name:<11} TTFT {r['ttft']:5.2f} s  gen {gen:>5} tok/s  overall {r['overall_tps']:5.0f} tok/s"
                  f"  {r['tokens']}{'~' if r['estimated'] else ''} tokens in {r['chunks']} chunks"
                  f"{'  thinking ' + str(r['thinking']) if r['thinking'] else ''}  [{r['routed_to']}]")
            if i > 0:
                results[name].append(r)

    print("\nMedians:")
    meds = {name: summarise(name, rs) for name, rs in results.items() if rs}
    if len(meds) == 2:
        (a, ma), (b, mb) = meds.items()
        print()
        for key, label, lower_better in (("ttft", "first token", True), ("overall_tps", "overall speed", False),
                                         ("total", "full answer", True)):
            if ma[key] and mb[key]:
                fast, slow = (a, b) if (ma[key] < mb[key]) == lower_better else (b, a)
                ratio = max(ma[key], mb[key]) / min(ma[key], mb[key])
                print(f"  {label:<14}: {fast} is {ratio:.2f}x {'quicker' if lower_better else 'faster'} than {slow}")
    print("\n'~' = token count estimated from text length (provider sent no usage).")


if __name__ == "__main__":
    main()
