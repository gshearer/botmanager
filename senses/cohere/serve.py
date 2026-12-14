#!/usr/bin/env python3
"""
cohere-stt — Cohere Transcribe 2.0 behind whisper.cpp's /inference route.

The engine's `stt` request (llm_build_stt_body) is a multipart upload: part
`file` is the WAV, the answer is {"text": "..."}. This server takes the same
request, so either one can sit behind an `stt` registry row with no C change.

Standard library HTTP only: one client, one clip at a time, and the venv is
pinned to an unreleased transformers -- the fewer packages in it the better.

Transcripts are household speech and are never logged, only their lengths.
"""

import io
import json
import os
import re
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import numpy as np
import soundfile as sf
import torch
from transformers import AutoModelForSpeechSeq2Seq, AutoProcessor

MODEL_PATH   = os.environ["MODEL_PATH"]
PORT         = int(os.environ.get("PORT", "8004"))
DEVICE       = os.environ.get("DEVICE", "xpu")
VRAM_CAP_GIB = float(os.environ.get("VRAM_CAP_GIB", "5"))
MAX_AUDIO_S  = float(os.environ.get("MAX_AUDIO_S", "35"))   # one model window

RATE     = 16000
MAX_BODY = 8 * 2**20            # 35 s of 16 kHz PCM is ~1.1 MB

gpu_lock = threading.Lock()
proc     = None
model    = None
n_served = 0


def log(msg):
    print(msg, flush=True)      # journald stamps it


def transcribe(audio):
    inputs = proc.apply_transcription_request(
        audio, language="en", transcript_mode="verbatim").to(
            model.device, dtype=model.dtype)

    with torch.inference_mode():
        out = model.generate(**inputs)

    return proc.decode(
        out, skip_special_tokens=True,
        audio_chunk_index=inputs.get("audio_chunk_index"))[0].strip()


def wav_part(body, content_type):
    """The bytes of the multipart part named `file`. ValueError if absent."""
    m = re.search(r'boundary="?([^";]+)"?', content_type or "")

    if m is None:
        raise ValueError("expected multipart/form-data")

    # The leading CRLF belongs to the delimiter, so a WAV that happens to end
    # in one is not trimmed.
    for part in (b"\r\n" + body).split(b"\r\n--" + m.group(1).encode()):
        head, sep, data = part.partition(b"\r\n\r\n")

        if sep and re.search(rb'[; ]name="file"', head):
            return data

    raise ValueError("no `file` part")


def read_wav(data):
    try:
        audio, rate = sf.read(io.BytesIO(data), dtype="float32",
                              always_2d=True)
    except sf.LibsndfileError as e:
        raise ValueError("unreadable audio: %s" % e)

    if rate != RATE:
        raise ValueError("%d Hz audio; this service takes %d" % (rate, RATE))

    if not 0 < len(audio) <= MAX_AUDIO_S * RATE:
        raise ValueError("%.1f s of audio; the limit is %g s"
                         % (len(audio) / RATE, MAX_AUDIO_S))

    return audio.mean(axis=1)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout          = 30       # a stalled or idle peer, not a slow GPU

    def log_message(self, *args):
        pass

    def reply(self, status, doc):
        body = json.dumps(doc).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))

        if status != 200:       # the request body may be unread
            self.send_header("Connection", "close")

        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path != "/health":
            return self.reply(404, {"error": "not found"})

        self.reply(200, {"status": "ok", "served": n_served})

    def do_POST(self):
        global n_served

        if self.path != "/inference":
            return self.reply(404, {"error": "not found"})

        size = self.headers.get("Content-Length", "")

        if not size.isdecimal():
            return self.reply(411, {"error": "Content-Length required"})

        if int(size) > MAX_BODY:
            return self.reply(413, {"error": "body too large"})

        try:
            audio = read_wav(wav_part(self.rfile.read(int(size)),
                                      self.headers.get("Content-Type")))
        except ValueError as e:
            return self.reply(400, {"error": str(e)})

        try:
            with gpu_lock:
                t0   = time.perf_counter()
                text = transcribe(audio)
                ms   = (time.perf_counter() - t0) * 1000
                n_served += 1
        except Exception as e:                          # noqa: BLE001
            log("FAILED %s: %s" % (type(e).__name__, e))
            self.reply(500, {"error": type(e).__name__})

            # A lost device never comes back inside this process.
            if "DEVICE_LOST" in str(e):
                os._exit(1)

            return

        log("%.2f s audio, %.0f ms, %d chars"
            % (len(audio) / RATE, ms, len(text)))
        self.reply(200, {"text": text})


def main():
    global proc, model

    dev = getattr(torch, DEVICE)
    t0  = time.perf_counter()

    # Before any allocation: over the cap is an OOM and a 500 here, where an
    # overcommitted card is DEVICE_LOST for every service on it.
    dev.set_per_process_memory_fraction(
        VRAM_CAP_GIB * 2**30 / dev.get_device_properties(0).total_memory)

    proc  = AutoProcessor.from_pretrained(MODEL_PATH)
    model = AutoModelForSpeechSeq2Seq.from_pretrained(
        MODEL_PATH, dtype=torch.bfloat16, device_map=DEVICE).eval()

    # Kernels compile on first use (~1 s), so pay for it before the port
    # answers. The longest clip also proves the cap holds.
    rng = np.random.default_rng(0)

    for seconds in (1, 2, 3, 5, 8, MAX_AUDIO_S):
        transcribe(rng.normal(0, 0.01, int(seconds * RATE)).astype("float32"))

    log("ready in %.1f s, %.2f GiB reserved, on :%d"
        % (time.perf_counter() - t0, dev.max_memory_reserved() / 2**30, PORT))

    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()


if __name__ == "__main__":
    main()
