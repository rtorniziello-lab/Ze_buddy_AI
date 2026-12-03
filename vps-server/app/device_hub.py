"""Gerenciador de conexões WebSocket da ESP-Mosaico e RPC bidirecional."""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import time
import uuid
from dataclasses import dataclass, field
from typing import Any

import httpx
from fastapi import WebSocket

from .config import ConfigStore, ServerSettings
from .db import Database
from .voice import synthesize_speech, transcribe_audio

logger = logging.getLogger("mosaico.hub")


@dataclass
class ConnectedDevice:
    """Representa uma placa ESP-Mosaico conectada via WebSocket."""

    device_id: str
    websocket: WebSocket
    connected_at: float = field(default_factory=time.time)
    last_seen: float = field(default_factory=time.time)
    tools: list[dict[str, Any]] = field(default_factory=list)
    firmware_version: str = ""
    audio_buffer: bytearray = field(default_factory=bytearray)
    audio_sample_rate: int = 16000


class DeviceHub:
    """Hub central de dispositivos ESP-Mosaico conectados à VPS."""

    def __init__(self, settings: ServerSettings, config_store: ConfigStore, db: Database) -> None:
        self._settings = settings
        self._config_store = config_store
        self._db = db
        self._devices: dict[str, ConnectedDevice] = {}
        self._pending_rpc: dict[str, asyncio.Future[dict[str, Any]]] = {}

    def list_devices(self) -> list[dict[str, Any]]:
        """Retorna resumo dos dispositivos conectados."""
        return [
            {
                "device_id": d.device_id,
                "connected_at": d.connected_at,
                "last_seen": d.last_seen,
                "firmware_version": d.firmware_version,
                "tools_count": len(d.tools),
                "tools": [t.get("name") for t in d.tools],
            }
            for d in self._devices.values()
        ]

    def get_default_device(self) -> ConnectedDevice | None:
        """Retorna o primeiro dispositivo conectado."""
        for dev in self._devices.values():
            return dev
        return None

    def get_device(self, device_id: str | None = None) -> ConnectedDevice | None:
        """Busca dispositivo por ID ou retorna o padrão."""
        if device_id:
            return self._devices.get(device_id)
        return self.get_default_device()

    async def register(self, device_id: str, websocket: WebSocket) -> ConnectedDevice:
        """Registra uma nova conexão WebSocket de placa."""
        old = self._devices.get(device_id)
        if old is not None and old.websocket is not websocket:
            try:
                await old.websocket.close(code=1000, reason="Replaced by new connection")
            except Exception:
                pass
        dev = ConnectedDevice(device_id=device_id, websocket=websocket)
        self._devices[device_id] = dev
        logger.info("Dispositivo conectado: %s", device_id)
        return dev

    def unregister(self, device_id: str, websocket: WebSocket) -> None:
        """Remove dispositivo quando o WebSocket é encerrado."""
        current = self._devices.get(device_id)
        if current is not None and current.websocket is websocket:
            self._devices.pop(device_id, None)
            logger.info("Dispositivo desconectado: %s", device_id)

    async def broadcast_config(self) -> int:
        """Envia a configuração atual da VPS para todos os dispositivos conectados."""
        cfg = self._config_store.get().model_dump()
        sent = 0
        for dev in list(self._devices.values()):
            try:
                await dev.websocket.send_text(
                    json.dumps({"type": "config_push", "config": cfg}, ensure_ascii=False)
                )
                sent += 1
            except Exception as exc:
                logger.warning("Falha ao enviar config para %s: %s", dev.device_id, exc)
        return sent

    async def call_device_mcp(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        device_id: str | None = None,
        timeout: float = 15.0,
    ) -> dict[str, Any]:
        """Envia requisição MCP JSON-RPC 2.0 para a placa e aguarda resposta."""
        dev = self.get_device(device_id)
        if dev is None:
            raise RuntimeError("Nenhuma ESP-Mosaico conectada no momento")

        req_id = str(uuid.uuid4())
        loop = asyncio.get_running_loop()
        fut: asyncio.Future[dict[str, Any]] = loop.create_future()
        self._pending_rpc[req_id] = fut

        tool_name = str((params or {}).get("name", ""))
        envelope = {
            "type": "mcp_request",
            "payload": {
                "jsonrpc": "2.0",
                "id": req_id,
                "method": method,
                "params": params or {},
            },
        }
        try:
            await dev.websocket.send_text(json.dumps(envelope, ensure_ascii=False))
            resp = await asyncio.wait_for(fut, timeout=timeout)
            self._db.log_mcp(dev.device_id, "vps_to_esp", method, tool_name, "error" if "error" in resp else "ok")
            return resp
        except Exception:
            self._db.log_mcp(dev.device_id, "vps_to_esp", method, tool_name, "failed")
            raise
        finally:
            self._pending_rpc.pop(req_id, None)

    async def handle_message(
        self,
        dev: ConnectedDevice,
        raw_text: str,
        mcp_router: Any,
    ) -> None:
        """Processa mensagens JSON recebidas da placa."""
        dev.last_seen = time.time()
        msg = json.loads(raw_text)
        msg_type = msg.get("type", "")

        if msg_type == "hello":
            dev.firmware_version = str(msg.get("firmware_version", ""))
            dev.tools = list(msg.get("tools", []))
            self._db.upsert_device(dev.device_id, dev.firmware_version, dev.tools)
            if "config" in msg and isinstance(msg["config"], dict):
                action, merged = self._config_store.merge_from_device(msg["config"])
                await dev.websocket.send_text(
                    json.dumps(
                        {
                            "type": "hello_ack",
                            "sync_action": action,
                            "config": merged.model_dump(),
                        },
                        ensure_ascii=False,
                    )
                )
            else:
                await dev.websocket.send_text(
                    json.dumps(
                        {
                            "type": "hello_ack",
                            "sync_action": "push_to_device",
                            "config": self._config_store.get().model_dump(),
                        },
                        ensure_ascii=False,
                    )
                )
            return

        if msg_type == "config_sync":
            action, merged = self._config_store.merge_from_device(msg.get("config", {}))
            await dev.websocket.send_text(
                json.dumps(
                    {
                        "type": "config_sync_ack",
                        "sync_action": action,
                        "config": merged.model_dump(),
                    },
                    ensure_ascii=False,
                )
            )
            return

        if msg_type == "mcp_response":
            payload = msg.get("payload", {})
            req_id = str(payload.get("id", ""))
            fut = self._pending_rpc.get(req_id)
            if fut is not None and not fut.done():
                fut.set_result(payload)
            return

        if msg_type == "mcp_request":
            payload = msg.get("payload", {})
            method = str(payload.get("method", ""))
            tool_name = str((payload.get("params") or {}).get("name", ""))
            response = await mcp_router.handle_vps_mcp(payload, device_id=dev.device_id)
            self._db.log_mcp(dev.device_id, "esp_to_vps", method, tool_name, "error" if "error" in response else "ok")
            await dev.websocket.send_text(
                json.dumps({"type": "mcp_response", "payload": response}, ensure_ascii=False)
            )
            return

        if msg_type == "audio_start":
            dev.audio_buffer.clear()
            dev.audio_sample_rate = int(msg.get("sample_rate", 16000))
            return

        if msg_type == "audio_chunk":
            chunk_b64 = msg.get("data", "")
            if chunk_b64:
                dev.audio_buffer.extend(base64.b64decode(chunk_b64))
            return

        if msg_type == "audio_end":
            pcm_bytes = bytes(dev.audio_buffer)
            dev.audio_buffer.clear()
            if not pcm_bytes:
                if msg.get("wake_check"):
                    await dev.websocket.send_text(json.dumps({"type": "wake_ignored"}))
                return
            wake_check = bool(msg.get("wake_check"))
            try:
                transcript = await transcribe_audio(
                    self._settings, pcm_bytes, sample_rate=dev.audio_sample_rate
                )
                if wake_check:
                    import unicodedata
                    norm = "".join(
                        c for c in unicodedata.normalize("NFKD", (transcript or "").lower())
                        if not unicodedata.combining(c)
                    )
                    wake_hit = any(w in norm for w in ("ze", "jarvis", "ei ", "oi "))
                    if not wake_hit:
                        await dev.websocket.send_text(json.dumps({"type": "wake_ignored"}))
                        return

                await dev.websocket.send_text(
                    json.dumps({"type": "stt_result", "text": transcript}, ensure_ascii=False)
                )
                if not transcript:
                    if wake_check:
                        await dev.websocket.send_text(json.dumps({"type": "wake_ignored"}))
                    return
                self._db.add_message(dev.device_id, "user", transcript, source="voice")

                cfg = self._config_store.get()
                llm_url = (cfg.llm_base_url or self._settings.llm_base_url).rstrip("/")
                llm_key = cfg.llm_api_key or self._settings.llm_api_key or "ollama"
                llm_model = cfg.llm_model or self._settings.llm_model

                recent = self._db.list_messages(dev.device_id, limit=8)
                messages = [{"role": "system", "content": cfg.system_prompt}]
                for m in recent:
                    messages.append({"role": m["role"], "content": m["content"]})

                tts_started = False
                full_reply = ""
                sentence_buf = ""
                chunk_size = 4096

                async def flush_tts(phrase: str) -> None:
                    nonlocal tts_started
                    phrase = phrase.strip()
                    if not phrase:
                        return
                    audio_bytes = await synthesize_speech(
                        self._settings, text=phrase, voice=cfg.tts_voice, response_format="pcm"
                    )
                    if not tts_started:
                        await dev.websocket.send_text(json.dumps({"type": "tts_start", "sample_rate": 16000}))
                        tts_started = True
                    await dev.websocket.send_text(
                        json.dumps({"type": "tts_text", "text": full_reply.strip()}, ensure_ascii=False)
                    )
                    for i in range(0, len(audio_bytes), chunk_size):
                        await dev.websocket.send_bytes(audio_bytes[i : i + chunk_size])

                async with httpx.AsyncClient(timeout=45.0) as client:
                    async with client.stream(
                        "POST",
                        f"{llm_url}/chat/completions",
                        headers={"Authorization": f"Bearer {llm_key}", "Content-Type": "application/json"},
                        json={
                            "model": llm_model,
                            "stream": True,
                            "max_tokens": 220,
                            "messages": messages,
                        },
                    ) as llm_resp:
                        llm_resp.raise_for_status()
                        async for line in llm_resp.aiter_lines():
                            if not line or not line.startswith("data:"):
                                continue
                            data_str = line[5:].strip()
                            if data_str == "[DONE]":
                                break
                            try:
                                chunk_obj = json.loads(data_str)
                            except Exception:
                                continue
                            delta = ""
                            choices = chunk_obj.get("choices") or []
                            if choices:
                                delta = str((choices[0].get("delta") or {}).get("content") or "")
                            if not delta:
                                continue
                            full_reply += delta
                            sentence_buf += delta
                            has_end = any(p in sentence_buf for p in (".", "!", "?", "\n"))
                            long_pause = (not tts_started) and len(sentence_buf) >= 55 and ("," in sentence_buf or ";" in sentence_buf)
                            if (has_end and len(sentence_buf.strip()) >= 10) or long_pause:
                                to_speak = sentence_buf
                                sentence_buf = ""
                                await flush_tts(to_speak)

                if sentence_buf.strip():
                    await flush_tts(sentence_buf)

                if full_reply.strip():
                    self._db.add_message(dev.device_id, "assistant", full_reply.strip(), source="voice")
                if tts_started:
                    await dev.websocket.send_text(json.dumps({"type": "tts_end"}))
            except Exception as exc:
                logger.exception("Erro no pipeline voz/LLM para %s", dev.device_id)
                await dev.websocket.send_text(
                    json.dumps({"type": "error", "message": f"Voice pipeline error: {exc}"})
                )
            return

        if msg_type == "tts_request":
            text = str(msg.get("text", "")).strip()
            if not text:
                return
            self._db.add_message(dev.device_id, "assistant", text, source="voice")
            voice = msg.get("voice") or self._config_store.get().tts_voice
            try:
                audio_bytes = await synthesize_speech(
                    self._settings, text=text, voice=voice, response_format="pcm"
                )
                chunk_size = 4096
                await dev.websocket.send_text(json.dumps({"type": "tts_start", "sample_rate": 16000}))
                for i in range(0, len(audio_bytes), chunk_size):
                    await dev.websocket.send_bytes(audio_bytes[i : i + chunk_size])
                await dev.websocket.send_text(json.dumps({"type": "tts_end"}))
            except Exception as exc:
                logger.exception("Erro no TTS para %s", dev.device_id)
                await dev.websocket.send_text(
                    json.dumps({"type": "error", "message": f"TTS error: {exc}"})
                )
            return

        if msg_type == "ping":
            await dev.websocket.send_text(json.dumps({"type": "pong", "ts": int(time.time())}))
