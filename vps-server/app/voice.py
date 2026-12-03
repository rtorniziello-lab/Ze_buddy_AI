"""Pipeline de voz (STT e TTS: Edge-TTS pt-BR-AntonioNeural + OpenAI-compatible)."""

from __future__ import annotations

import asyncio
import io
import struct

import edge_tts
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


_local_whisper_model = None


def _transcribe_local_sync(wav_bytes: bytes, language: str) -> str:
    global _local_whisper_model
    from faster_whisper import WhisperModel
    if _local_whisper_model is None:
        _local_whisper_model = WhisperModel("tiny", device="cpu", compute_type="int8")
    segments, _ = _local_whisper_model.transcribe(
        io.BytesIO(wav_bytes),
        language=language,
        vad_filter=True,
        beam_size=1,
    )
    return " ".join(seg.text.strip() for seg in segments).strip()


async def transcribe_audio(
    settings: ServerSettings,
    pcm_bytes: bytes,
    sample_rate: int = 16000,
    language: str = "pt",
) -> str:
    """Envia áudio PCM para /audio/transcriptions ou usa faster-whisper local como fallback."""
    wav_bytes = pcm16_to_wav(pcm_bytes, sample_rate=sample_rate)
    if settings.stt_api_key and "ollama" not in settings.stt_base_url.lower():
        try:
            url = f"{settings.stt_base_url.rstrip('/')}/audio/transcriptions"
            headers = {"Authorization": f"Bearer {settings.stt_api_key}"}
            files = {"file": ("audio.wav", io.BytesIO(wav_bytes), "audio/wav")}
            data = {"model": settings.stt_model, "language": language}
            async with httpx.AsyncClient(timeout=20.0) as client:
                resp = await client.post(url, headers=headers, files=files, data=data)
                resp.raise_for_status()
                payload = resp.json()
                text = str(payload.get("text", "")).strip()
                if text:
                    return text
        except Exception:
            pass
    return await asyncio.to_thread(_transcribe_local_sync, wav_bytes, language)


async def synthesize_speech_edge(text: str, voice: str = "pt-BR-AntonioNeural", pcm_16k: bool = False) -> bytes:
    """Sintetiza voz neural via Edge-TTS (opcionalmente convertendo MP3 -> PCM 16kHz mono)."""
    communicate = edge_tts.Communicate(text, voice=voice)
    buf = bytearray()
    async for chunk in communicate.stream():
        if chunk["type"] == "audio":
            buf.extend(chunk["data"])
    mp3_bytes = bytes(buf)
    if not pcm_16k or not mp3_bytes:
        return mp3_bytes

    proc = await asyncio.create_subprocess_exec(
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", "pipe:0", "-f", "s16le", "-acodec", "pcm_s16le", "-ar", "16000", "-ac", "1", "pipe:1",
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    pcm_out, _ = await proc.communicate(mp3_bytes)
    return pcm_out


async def synthesize_speech(
    settings: ServerSettings,
    text: str,
    voice: str | None = None,
    provider: str = "edge",
    response_format: str = "pcm",
) -> bytes:
    """Gera áudio TTS via Edge-TTS (padrão pt-BR-AntonioNeural) ou endpoint OpenAI-compatible."""
    selected_voice = voice or settings.tts_voice or "pt-BR-AntonioNeural"
    if provider == "edge" or selected_voice.endswith("Neural"):
        return await synthesize_speech_edge(text, voice=selected_voice, pcm_16k=(response_format == "pcm"))

    url = f"{settings.tts_base_url.rstrip('/')}/audio/speech"
    headers = {
        "Authorization": f"Bearer {settings.tts_api_key}",
        "Content-Type": "application/json",
    }
    body = {
        "model": settings.tts_model,
        "input": text,
        "voice": selected_voice,
        "response_format": response_format,
    }
    async with httpx.AsyncClient(timeout=30.0) as client:
        resp = await client.post(url, headers=headers, json=body)
        resp.raise_for_status()
        return resp.content
