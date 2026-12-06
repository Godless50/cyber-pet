"""
Local Deepgram-compatible STT server (WS /v1/listen + POST /v1/listen) for CyberPet ESP32-P4.

Backends:
  1. sherpa-onnx (default, recommended for Xeon E5-2690 v4 AVX2 CPU): runs GigaAM v3/v4 ONNX
     with native Russian punctuation & capitalization in <150 ms.
  2. gigaam (PyTorch): runs Sber GigaAM-v4 (`v4_rnnt`) on CPU or AMD RX 6600 (ROCm).
  3. mock: deterministic echo/test backend for protocol verification without model weights.
"""
from __future__ import annotations

import argparse
import io
import json
import os
import time
import uuid
import wave
from typing import Protocol

import numpy as np
from fastapi import FastAPI, Query, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse
import uvicorn


class SttBackend(Protocol):
    def transcribe_pcm16(self, pcm_bytes: bytes, sample_rate: int = 16000) -> str: ...


class MockBackend:
    def transcribe_pcm16(self, pcm_bytes: bytes, sample_rate: int = 16000) -> str:
        dur = len(pcm_bytes) / float(sample_rate * 2)
        return f"Привет, Кибер! Тест локального распознавания ({dur:.1f} с)."


class SherpaOnnxGigaAmBackend:
    def __init__(self, model_dir: str, num_threads: int = 8) -> None:
        import sherpa_onnx  # type: ignore

        encoder = os.path.join(model_dir, "encoder.int8.onnx")
        if not os.path.exists(encoder):
            encoder = os.path.join(model_dir, "encoder.onnx")
        decoder = os.path.join(model_dir, "decoder.onnx")
        joiner = os.path.join(model_dir, "joiner.onnx")
        tokens = os.path.join(model_dir, "tokens.txt")

        self._recognizer = sherpa_onnx.OfflineRecognizer.from_transducer(
            encoder=encoder,
            decoder=decoder,
            joiner=joiner,
            tokens=tokens,
            num_threads=num_threads,
            sample_rate=16000,
            feature_dim=64,
            model_type="nemo_transducer",
            provider="cpu",
        )

    def transcribe_pcm16(self, pcm_bytes: bytes, sample_rate: int = 16000) -> str:
        if len(pcm_bytes) < 320:
            return ""
        samples = np.frombuffer(pcm_bytes, dtype=np.int16).astype(np.float32) / 32768.0
        stream = self._recognizer.create_stream()
        stream.accept_waveform(sample_rate, samples)
        self._recognizer.decode_stream(stream)
        return stream.result.text.strip()


class PyTorchGigaAmBackend:
    def __init__(self, model_name: str = "v4_rnnt", device: str = "cpu") -> None:
        import gigaam  # type: ignore
        import torch  # type: ignore

        if device == "cpu":
            torch.set_num_threads(int(os.environ.get("OMP_NUM_THREADS", "8")))
        self._model = gigaam.load_model(model_name, device=device)

    def transcribe_pcm16(self, pcm_bytes: bytes, sample_rate: int = 16000) -> str:
        if len(pcm_bytes) < 320:
            return ""
        import tempfile

        with tempfile.NamedTemporaryFile(suffix=".wav", delete=True) as tmp:
            with wave.open(tmp, "wb") as wf:
                wf.setnchannels(1)
                wf.setsampwidth(2)
                wf.setframerate(sample_rate)
                wf.writeframes(pcm_bytes)
            tmp.flush()
            res = self._model.transcribe(tmp.name)
            if isinstance(res, dict):
                return str(res.get("text", "")).strip()
            return str(res).strip()


def extract_pcm16_from_rest(body: bytes) -> tuple[bytes, int]:
    if len(body) >= 12 and body[:4] == b"RIFF" and body[8:12] == b"WAVE":
        with wave.open(io.BytesIO(body), "rb") as wf:
            return wf.readframes(wf.getnframes()), wf.getframerate()
    return body, 16000


def make_dg_results(transcript: str, duration_s: float, *, is_final: bool, from_finalize: bool) -> dict:
    return {
        "type": "Results",
        "is_final": is_final,
        "speech_final": is_final,
        "from_finalize": from_finalize,
        "start": 0.0,
        "duration": round(duration_s, 3),
        "channel": {
            "alternatives": [
                {
                    "transcript": transcript,
                    "confidence": 0.99 if transcript else 0.0,
                }
            ]
        },
    }


def create_app(backend: SttBackend) -> FastAPI:
    app = FastAPI(title="CyberPet Local STT Server (Deepgram-compatible)")

    @app.get("/health")
    async def health() -> dict:
        return {"status": "ok"}

    @app.post("/v1/listen")
    async def rest_listen(request: Request, model: str = Query("gigaam")) -> JSONResponse:
        body = await request.body()
        pcm, sr = extract_pcm16_from_rest(body)
        t0 = time.monotonic()
        text = backend.transcribe_pcm16(pcm, sr)
        elapsed = time.monotonic() - t0
        dur = len(pcm) / float(sr * 2)
        return JSONResponse(
            {
                "metadata": {
                    "request_id": str(uuid.uuid4()),
                    "duration": round(dur, 3),
                    "processing_ms": int(elapsed * 1000),
                    "channels": 1,
                    "models": [model],
                },
                "results": {
                    "channels": [
                        {
                            "alternatives": [
                                {"transcript": text, "confidence": 0.99 if text else 0.0}
                            ]
                        }
                    ]
                },
            }
        )

    @app.websocket("/v1/listen")
    async def ws_listen(
        websocket: WebSocket,
        sample_rate: int = Query(16000),
    ) -> None:
        await websocket.accept()
        audio_buf = bytearray()
        last_interim_bytes = 0
        sent_started = False

        try:
            while True:
                msg = await websocket.receive()
                if msg["type"] == "websocket.disconnect":
                    break

                if "bytes" in msg and msg["bytes"] is not None:
                    chunk = msg["bytes"]
                    if not sent_started and len(chunk) > 0:
                        sent_started = True
                        await websocket.send_text(
                            json.dumps({"type": "SpeechStarted", "timestamp": 0.0})
                        )
                    audio_buf.extend(chunk)
                    # Emit interim hypothesis every ~0.8 s (25600 bytes @ 16 kHz)
                    if len(audio_buf) - last_interim_bytes >= sample_rate * 2 * 4 // 5:
                        last_interim_bytes = len(audio_buf)
                        text = backend.transcribe_pcm16(bytes(audio_buf), sample_rate)
                        if text:
                            dur = len(audio_buf) / float(sample_rate * 2)
                            await websocket.send_text(
                                json.dumps(
                                    make_dg_results(text, dur, is_final=False, from_finalize=False),
                                    ensure_ascii=False,
                                )
                            )

                elif "text" in msg and msg["text"] is not None:
                    try:
                        ctrl = json.loads(msg["text"])
                    except json.JSONDecodeError:
                        continue
                    ctype = ctrl.get("type")
                    if ctype == "KeepAlive":
                        continue
                    if ctype == "Finalize":
                        text = backend.transcribe_pcm16(bytes(audio_buf), sample_rate)
                        dur = len(audio_buf) / float(sample_rate * 2)
                        await websocket.send_text(
                            json.dumps(
                                make_dg_results(text, dur, is_final=True, from_finalize=True),
                                ensure_ascii=False,
                            )
                        )
                        audio_buf.clear()
                        last_interim_bytes = 0
                    elif ctype == "CloseStream":
                        await websocket.send_text(
                            json.dumps(
                                {"type": "Metadata", "request_id": str(uuid.uuid4()), "duration": 0.0}
                            )
                        )
                        await websocket.close(code=1000)
                        break
        except WebSocketDisconnect:
            pass

    return app


def main() -> None:
    parser = argparse.ArgumentParser(description="CyberPet Local Russian STT Server")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--backend", choices=["sherpa", "gigaam", "mock"], default="sherpa")
    parser.add_argument("--model-dir", default="./models/sherpa-onnx-gigaam-v3-e2e-rnnt-int8")
    parser.add_argument("--gigaam-model", default="v4_rnnt")
    parser.add_argument("--device", default="cpu")
    parser.add_argument("--threads", type=int, default=8)
    args = parser.parse_args()

    if args.backend == "mock":
        backend: SttBackend = MockBackend()
    elif args.backend == "gigaam":
        backend = PyTorchGigaAmBackend(args.gigaam_model, args.device)
    else:
        backend = SherpaOnnxGigaAmBackend(args.model_dir, args.threads)

    uvicorn.run(create_app(backend), host=args.host, port=args.port, log_level="info")


if __name__ == "__main__":
    main()
