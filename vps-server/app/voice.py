"""Pipeline de voz (STT e TTS) via endpoints compatíveis com OpenAI."""

from __future__ import annotations

import io
import struct
import httpx

from .config import ServerSettings


def pcm16_to_wav(pcm_bytes: bytes, sample_rate: int = 16000, channels: int = 1) -> bytes:
    """Empacota PCM 16-bit little-endian em um cabeçalho WAV válido."""
    bits_per_sample = 16
    byte_rate = sample_rate * channels * (bits_per_sample // 8)
    block_align = channels * (bits_per_sample // 8)
    data_size = len(pcm_bytes)
    header = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_size,
        b"WAVE",
        b"fmt ",
        16,
        1,
        channels,
        sample_rate,
        byte_rate,
        block_align,
        bits_per_sample,
        b"data",
        data_size,
    )
    return header + pcm_bytes


async def transcribe_audio(
    settings: ServerSettings,
    pcm_bytes: bytes,
    sample_rate: int = 16000,
    language: str = "pt",
) -> str:
    """Envia áudio PCM para o endpoint /audio/transcriptions (Whisper/OpenAI)."""
    wav_bytes = pcm16_to_wav(pcm_bytes, sample_rate=sample_rate)
    url = f"{settings.stt_base_url.rstrip('/')}/audio/transcriptions"
    headers = {"Authorization": f"Bearer {settings.stt_api_key}"}
    files = {"file": ("audio.wav", io.BytesIO(wav_bytes), "audio/wav")}
    data = {"model": settings.stt_model, "language": language}
    async with httpx.AsyncClient(timeout=30.0) as client:
        resp = await client.post(url, headers=headers, files=files, data=data)
        resp.raise_for_status()
        payload = resp.json()
        return str(payload.get("text", "")).strip()


async def synthesize_speech(
    settings: ServerSettings,
    text: str,
    voice: str | None = None,
    response_format: str = "pcm",
) -> bytes:
    """Gera áudio TTS via /audio/speech."""
    url = f"{settings.tts_base_url.rstrip('/')}/audio/speech"
    headers = {
        "Authorization": f"Bearer {settings.tts_api_key}",
        "Content-Type": "application/json",
    }
    body = {
        "model": settings.tts_model,
        "input": text,
        "voice": voice or settings.tts_voice,
        "response_format": response_format,
    }
    async with httpx.AsyncClient(timeout=30.0) as client:
        resp = await client.post(url, headers=headers, json=body)
        resp.raise_for_status()
        return resp.content
