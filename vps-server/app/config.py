"""Configuração do servidor e sincronização persistente com a ESP-Mosaico."""

from __future__ import annotations

import json
import time
from pathlib import Path
from typing import Any

from pydantic import BaseModel, Field
from pydantic_settings import BaseSettings, SettingsConfigDict


class ServerSettings(BaseSettings):
    """Configurações de ambiente do servidor VPS."""

    model_config = SettingsConfigDict(env_file=".env", extra="ignore")

    host: str = "0.0.0.0"
    port: int = 8080
    device_auth_token: str = "troque-este-token-secreto"

    llm_base_url: str = "http://localhost:4000/v1"
    llm_api_key: str = "sk-local-key"
    llm_model: str = "gpt-4o-mini"

    stt_base_url: str = "http://localhost:8001/v1"
    stt_api_key: str = "sk-local-key"
    stt_model: str = "whisper-1"

    tts_base_url: str = "http://localhost:8002/v1"
    tts_api_key: str = "sk-local-key"
    tts_model: str = "tts-1"
    tts_voice: str = "alloy"

    data_dir: str = "./data"


class DeviceSyncedConfig(BaseModel):
    """Configuração sincronizável entre VPS e NVS da ESP-Mosaico (last-write-wins)."""

    version: int = 1
    updated_at: int = Field(default_factory=lambda: int(time.time()))
    llm_base_url: str = ""
    llm_api_key: str = ""
    llm_model: str = ""
    system_prompt: str = (
        "Você é o assistente pessoal da ESP-Mosaico. "
        "Responda de forma clara, natural e objetiva em português."
    )
    wake_word_enabled: bool = True
    tts_voice: str = "alloy"
    audio_volume: int = 75
    screen_brightness: int = 80
    ui_theme: str = "xiaozhi"
    upstream_mcp_servers: list[dict[str, Any]] = Field(default_factory=list)


class ConfigStore:
    """Armazena e sincroniza a configuração por versão/timestamp."""

    def __init__(self, settings: ServerSettings) -> None:
        self._settings = settings
        self._dir = Path(settings.data_dir)
        self._dir.mkdir(parents=True, exist_ok=True)
        self._file = self._dir / "device_config.json"
        self._config = self._load_or_init()

    def _load_or_init(self) -> DeviceSyncedConfig:
        if self._file.exists():
            data = json.loads(self._file.read_text(encoding="utf-8"))
            return DeviceSyncedConfig.model_validate(data)
        cfg = DeviceSyncedConfig(
            llm_base_url=self._settings.llm_base_url,
            llm_api_key=self._settings.llm_api_key,
            llm_model=self._settings.llm_model,
            tts_voice=self._settings.tts_voice,
        )
        self._persist(cfg)
        return cfg

    def _persist(self, cfg: DeviceSyncedConfig) -> None:
        self._file.write_text(
            cfg.model_dump_json(indent=2),
            encoding="utf-8",
        )

    def get(self) -> DeviceSyncedConfig:
        """Retorna a configuração atual."""
        return self._config

    def update(self, patch: dict[str, Any], source: str = "vps") -> DeviceSyncedConfig:
        """Atualiza campos da configuração e incrementa versão/timestamp."""
        current = self._config.model_dump()
        for key, value in patch.items():
            if key in current and key not in ("version", "updated_at"):
                current[key] = value
        current["version"] = self._config.version + 1
        current["updated_at"] = int(time.time())
        self._config = DeviceSyncedConfig.model_validate(current)
        self._persist(self._config)
        return self._config

    def merge_from_device(self, device_cfg: dict[str, Any]) -> tuple[str, DeviceSyncedConfig]:
        """Resolve sincronização last-write-wins entre ESP e VPS.

        Retorna ("push_to_device" | "accepted_from_device" | "in_sync", config).
        """
        dev_updated = int(device_cfg.get("updated_at", 0) or 0)
        dev_version = int(device_cfg.get("version", 0) or 0)

        if dev_updated > self._config.updated_at or (
            dev_updated == self._config.updated_at and dev_version > self._config.version
        ):
            merged = self._config.model_dump()
            for key, value in device_cfg.items():
                if key in merged and value not in (None, ""):
                    merged[key] = value
            merged["version"] = max(self._config.version + 1, dev_version)
            merged["updated_at"] = dev_updated
            self._config = DeviceSyncedConfig.model_validate(merged)
            self._persist(self._config)
            return "accepted_from_device", self._config

        if (
            self._config.updated_at > dev_updated
            or self._config.version > dev_version
        ):
            return "push_to_device", self._config

        return "in_sync", self._config
